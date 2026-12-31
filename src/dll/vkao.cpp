// THE EYE'S FRUSTUM FOR COMPUTE SHADERS IN THE VULKAN HOST (vkao.h; 2026-12-30): AO (SSBC_ComputeAO_cs) and, since the user's "we don't
// have the sun tile fix for light leaks", the sun-lighting tiles (DeferredLightingTilingGenRectList_cs). How verified: build + the offline
// patch checks of the engine container's shaders (analysis\vulkan\spvtool\aotest.exe / suntest.exe) -- the sun tiles untested in game.
#include "vkao.h"
#include "vkao_spv.h"
#include "vkglass.h" // (the hold on the game's pipeline layout while a twin may be made from it)

#include "log.h"
#include "settings.h"
#include "stereo.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace bpvr::vkao {
namespace {

PFN_vkCreateShaderModule g_createModule = nullptr;
PFN_vkDestroyShaderModule g_destroyModule = nullptr;
PFN_vkCreateComputePipelines g_createPipelines = nullptr;

template <typename T>
uint64_t H64(T handle)
{
    return (uint64_t)(handle);
}

constexpr uint64_t Key(uint32_t x, uint32_t y) { return static_cast<uint64_t>(x) | (static_cast<uint64_t>(y) << 32); }
constexpr uint64_t kAoGameKey = Key(0xBF800000u, 0x3F800000u); // AO's (-1, +1) = the game's own

// Each family: its shader's patched (x, y) from the eye's frustum {hl, hr, vb, vt}, its key (the floats' bits), its setting.
bool Literals(int family, const float fr[4], float* x, float* y, uint64_t* key)
{
    const float w = fr[1] - fr[0], h = fr[3] - fr[2];
    if (!(w > 1e-4f) || !(h > 1e-4f) || !std::isfinite(w) || !std::isfinite(h))
        return false;
    if (family == kAo)
    {
        // nvg.cpp's SsbcLiterals
        *x = 2.0f * fr[0] / w;
        *y = 2.0f * fr[3] / h;
    }
    else
    {
        // suntiles.cpp: the eye's tile frustum origin (hl, -vt) (tangents, up-positive)
        *x = fr[0];
        *y = -fr[3];
    }
    if (!std::isfinite(*x) || !std::isfinite(*y))
        return false;
    uint32_t bx = 0, by = 0;
    memcpy(&bx, x, 4);
    memcpy(&by, y, 4);
    *key = Key(bx, by);
    return !(family == kAo && *key == kAoGameKey);
}

bool FamilyOn(int family) { return family == kAo ? settings::kSsbcFix : settings::kSunTileFix; }
const char* FamilyName(int family) { return family == kAo ? "AO" : "sun tiles"; }

bool PatchFor(int family, const std::vector<uint32_t>& in, float x, float y, std::vector<uint32_t>* out, const char** why)
{
    return family == kAo ? spv::PatchSsbc(in, x, y, out, why) : spv::PatchSunTiles(in, x, y, out, why);
}

struct ModuleRec
{
    std::shared_ptr<std::vector<uint32_t>> words;
    int family = kAo;
};

struct Pipe
{
    int family = kAo;
    VkDevice device = VK_NULL_HANDLE;
    VkComputePipelineCreateInfo ci{};
    std::string entry;
    VkSpecializationInfo spec{};
    std::vector<VkSpecializationMapEntry> specEntries;
    std::vector<uint8_t> specData;
    std::shared_ptr<std::vector<uint32_t>> words;
    uint64_t layout = 0;
    std::vector<std::pair<uint64_t, uint64_t>> twins; // key -> twin
    std::vector<uint64_t> failedKeys;
    ~Pipe()
    {
        if (layout)
            vkglass::ReleaseObject(layout);
    }
};

std::mutex g_mutex;
std::unordered_map<uint64_t, ModuleRec> g_modules;
std::unordered_map<uint64_t, std::shared_ptr<Pipe>> g_pipes;
std::vector<std::pair<uint64_t, std::pair<float, float>>> g_keys[kFamilies]; // wanted (x, y) pairs per family, 8 a session each
struct Retired
{
    VkDevice device;
    uint64_t pipeline;
    unsigned long long at;
};
std::deque<Retired> g_retired;
std::condition_variable g_cv;
bool g_threadStarted = false;
PFN_vkDestroyPipeline g_destroyPipeline = nullptr;

// lock-free table for ForBind: (game pipeline, key) -> twin
constexpr int kSlots = 128;
struct Slot
{
    std::atomic<uint64_t> pipe{0}, key{0}, twin{0};
};
Slot g_slots[kSlots];
std::atomic<int> g_slotCount{0};
std::atomic<uint64_t> g_familyPipes[kFamilies][8];
std::atomic<long long> g_swaps[kFamilies], g_kept[kFamilies], g_twinsMade[kFamilies], g_twinsFailed[kFamilies];
const char* g_lastWhy[kFamilies] = {"", ""};

void PublishLocked(uint64_t pipe, uint64_t key, uint64_t twin)
{
    for (int i = 0, n = g_slotCount.load(); i < n; ++i)
        if (g_slots[i].pipe.load() == pipe && g_slots[i].key.load() == key)
        {
            g_slots[i].twin.store(twin, std::memory_order_release);
            return;
        }
    const int i = g_slotCount.load();
    if (i >= kSlots)
        return;
    g_slots[i].pipe.store(pipe, std::memory_order_relaxed);
    g_slots[i].key.store(key, std::memory_order_relaxed);
    g_slots[i].twin.store(twin, std::memory_order_relaxed);
    g_slotCount.store(i + 1, std::memory_order_release);
}

void Builder()
{
    std::unique_lock<std::mutex> lock(g_mutex);
    for (;;)
    {
        g_cv.wait_for(lock, std::chrono::milliseconds(250));
        const unsigned long long now = GetTickCount64();
        while (!g_retired.empty() && now - g_retired.front().at > 2000)
        {
            const Retired r = g_retired.front();
            g_retired.pop_front();
            lock.unlock();
            if (g_destroyPipeline)
                g_destroyPipeline(r.device, reinterpret_cast<VkPipeline>(r.pipeline), nullptr);
            lock.lock();
        }
        for (int made = 0; made < 8; ++made)
        {
            std::shared_ptr<Pipe> job;
            uint64_t pipeKey = 0, key = 0;
            float x = 0.0f, y = 0.0f;
            for (auto& kv : g_pipes)
            {
                for (const auto& k : g_keys[kv.second->family])
                {
                    bool have = false;
                    for (const auto& t : kv.second->twins)
                        have |= t.first == k.first;
                    for (uint64_t f : kv.second->failedKeys)
                        have |= f == k.first;
                    if (!have)
                    {
                        job = kv.second;
                        pipeKey = kv.first;
                        key = k.first;
                        x = k.second.first;
                        y = k.second.second;
                        break;
                    }
                }
                if (job)
                    break;
            }
            if (!job)
                break;
            const int family = job->family;
            job->failedKeys.push_back(key); // (claimed; a success replaces it below)
            const VkDevice device = job->device;
            VkComputePipelineCreateInfo ci = job->ci;
            const std::shared_ptr<std::vector<uint32_t>> words = job->words;
            lock.unlock();
            std::vector<uint32_t> patched;
            const char* why = "";
            bool ok = PatchFor(family, *words, x, y, &patched, &why);
            VkShaderModule pm = VK_NULL_HANDLE;
            uint64_t twin = 0;
            if (ok)
            {
                VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
                mi.codeSize = patched.size() * 4;
                mi.pCode = patched.data();
                ok = g_createModule && g_createModule(device, &mi, nullptr, &pm) == VK_SUCCESS;
                if (!ok)
                    why = "vkCreateShaderModule failed";
            }
            if (ok)
            {
                ci.stage.module = pm;
                VkPipeline p = VK_NULL_HANDLE;
                ok = g_createPipelines && g_createPipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &p) == VK_SUCCESS && p;
                twin = ok ? H64(p) : 0;
                if (!ok)
                    why = "vkCreateComputePipelines failed";
            }
            if (pm && g_destroyModule)
                g_destroyModule(device, pm, nullptr);
            (ok ? g_twinsMade[family] : g_twinsFailed[family]).fetch_add(1);
            lock.lock();
            auto still = g_pipes.find(pipeKey);
            if (still == g_pipes.end() || still->second != job)
            {
                if (twin)
                    g_retired.push_back(Retired{device, twin, GetTickCount64()});
                continue;
            }
            if (!ok)
            {
                g_lastWhy[family] = why;
                static int lines = 0;
                if (lines++ < 10)
                    BPVR_ERROR("%s (Vulkan): no eye's-frustum copy for (%.4f, %.4f) -- %s; that eye's stays the game's", FamilyName(family), x, y, why);
                continue;
            }
            for (auto it = job->failedKeys.begin(); it != job->failedKeys.end(); ++it)
                if (*it == key)
                {
                    job->failedKeys.erase(it);
                    break;
                }
            job->twins.push_back({key, twin});
            PublishLocked(pipeKey, key, twin);
            static int lines = 0;
            if (lines++ < 24)
                BPVR_LOG("%s (Vulkan): eye's-frustum copy for (%.4f, %.4f) made (pipeline %llx)", FamilyName(family), x, y,
                         static_cast<unsigned long long>(pipeKey));
        }
    }
}

void StartLocked()
{
    if (g_threadStarted)
        return;
    g_threadStarted = true;
    std::thread(Builder).detach();
}

} // namespace

bool PatchSsbcWords(const std::vector<uint32_t>& in, float x, float y, std::vector<uint32_t>* out, const char** why)
{
    return spv::PatchSsbc(in, x, y, out, why);
}

void SetRealFns(PFN_vkCreateShaderModule createModule, PFN_vkDestroyShaderModule destroyModule, PFN_vkCreateComputePipelines createPipelines)
{
    g_createModule = createModule;
    g_destroyModule = destroyModule;
    g_createPipelines = createPipelines;
}

void SetDestroyPipeline(PFN_vkDestroyPipeline destroyPipeline) { g_destroyPipeline = destroyPipeline; }

void NoteModule(const VkShaderModuleCreateInfo* ci, VkShaderModule module, int family)
{
    if (!ci || !ci->pCode || !module || (ci->codeSize & 3) || family < 0 || family >= kFamilies)
        return;
    ModuleRec rec;
    rec.words = std::make_shared<std::vector<uint32_t>>(ci->pCode, ci->pCode + ci->codeSize / 4);
    rec.family = family;
    std::lock_guard<std::mutex> lock(g_mutex);
    g_modules[H64(module)] = std::move(rec);
}

void ForgetModule(VkShaderModule module)
{
    if (!module)
        return;
    std::lock_guard<std::mutex> lock(g_mutex);
    g_modules.erase(H64(module));
}

void NotePipeline(VkDevice device, const VkComputePipelineCreateInfo& ci, VkPipeline pipeline)
{
    if (!pipeline || ci.pNext || ci.stage.pNext)
        return;
    ModuleRec rec;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_modules.find(H64(ci.stage.module));
        if (it == g_modules.end())
            return;
        rec = it->second;
    }
    auto p = std::make_shared<Pipe>();
    p->family = rec.family;
    p->device = device;
    p->ci = ci;
    p->ci.basePipelineHandle = VK_NULL_HANDLE;
    p->ci.basePipelineIndex = -1;
    p->ci.flags &= ~static_cast<VkPipelineCreateFlags>(VK_PIPELINE_CREATE_DERIVATIVE_BIT);
    p->entry = ci.stage.pName ? ci.stage.pName : "main";
    p->ci.stage.pName = p->entry.c_str();
    if (ci.stage.pSpecializationInfo)
    {
        p->spec = *ci.stage.pSpecializationInfo;
        p->specEntries.assign(p->spec.pMapEntries, p->spec.pMapEntries + p->spec.mapEntryCount);
        const uint8_t* d = static_cast<const uint8_t*>(p->spec.pData);
        p->specData.assign(d, d + p->spec.dataSize);
        p->spec.pMapEntries = p->specEntries.data();
        p->spec.pData = p->specData.data();
        p->ci.stage.pSpecializationInfo = &p->spec;
    }
    p->words = rec.words;
    p->layout = H64(ci.layout);
    if (p->layout)
        vkglass::HoldObject(p->layout, true);
    std::lock_guard<std::mutex> lock(g_mutex);
    g_pipes[H64(pipeline)] = p;
    for (auto& s : g_familyPipes[rec.family])
    {
        uint64_t empty = 0;
        if (s.compare_exchange_strong(empty, H64(pipeline)))
            break;
    }
    BPVR_LOG("%s (Vulkan): the game's pipeline %llx noted", FamilyName(rec.family), static_cast<unsigned long long>(H64(pipeline)));
    StartLocked();
    g_cv.notify_one();
}

void ForgetPipeline(VkPipeline pipeline)
{
    if (!pipeline)
        return;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_pipes.find(H64(pipeline));
    if (it == g_pipes.end())
        return;
    for (auto& s : g_familyPipes[it->second->family])
    {
        uint64_t mine = H64(pipeline);
        s.compare_exchange_strong(mine, 0);
    }
    for (const auto& t : it->second->twins)
    {
        PublishLocked(H64(pipeline), t.first, 0);
        g_retired.push_back(Retired{it->second->device, t.second, GetTickCount64()});
    }
    g_pipes.erase(it);
}

void Prepare(const float frusta[][4], int count)
{
    if (!settings::VulkanHost())
        return;
    std::lock_guard<std::mutex> lock(g_mutex);
    bool added = false;
    for (int family = 0; family < kFamilies; ++family)
    {
        if (!FamilyOn(family))
            continue;
        for (int i = 0; i < count && i < 2; ++i)
        {
            float x = 0.0f, y = 0.0f;
            uint64_t key = 0;
            if (!Literals(family, frusta[i], &x, &y, &key))
                continue;
            bool have = false;
            for (const auto& k : g_keys[family])
                have |= k.first == key;
            if (have || g_keys[family].size() >= 8)
                continue;
            g_keys[family].push_back({key, {x, y}});
            added = true;
        }
    }
    if (added && !g_pipes.empty())
    {
        StartLocked();
        g_cv.notify_one();
    }
}

VkPipeline ForBind(VkPipeline p)
{
    if (!p)
        return p;
    const uint64_t h = H64(p);
    int family = -1;
    for (int f = 0; f < kFamilies && family < 0; ++f)
        for (const auto& s : g_familyPipes[f])
            if (s.load(std::memory_order_relaxed) == h)
            {
                family = f;
                break;
            }
    if (family < 0 || !FamilyOn(family))
        return p;
    float fr[4] = {}, x = 0.0f, y = 0.0f;
    bool aer = false;
    uint64_t key = 0;
    if (!stereo::ViewFrustum(0, fr, &aer) || !aer || !Literals(family, fr, &x, &y, &key))
    {
        g_kept[family].fetch_add(1, std::memory_order_relaxed);
        return p;
    }
    for (int i = 0, n = g_slotCount.load(std::memory_order_acquire); i < n; ++i)
        if (g_slots[i].pipe.load(std::memory_order_relaxed) == h && g_slots[i].key.load(std::memory_order_relaxed) == key)
        {
            const uint64_t t = g_slots[i].twin.load(std::memory_order_acquire);
            if (t)
            {
                g_swaps[family].fetch_add(1, std::memory_order_relaxed);
                return reinterpret_cast<VkPipeline>(t);
            }
        }
    g_kept[family].fetch_add(1, std::memory_order_relaxed);
    return p;
}

void Frame()
{
    static unsigned long long next = 0;
    const unsigned long long now = GetTickCount64();
    if (now < next)
        return;
    next = now + 10000;
    static int lines = 0;
    for (int f = 0; f < kFamilies; ++f)
    {
        const long long swaps = g_swaps[f].exchange(0), kept = g_kept[f].exchange(0);
        if ((swaps || kept) && lines++ < 120)
            BPVR_LOG("%s (Vulkan, 10 s): %lld binds with the eye's-frustum copy, %lld with the game's (no copy for the frustum yet / not AER%s); "
                     "copies made %lld, failed %lld%s%s",
                     FamilyName(f), swaps, kept, f == kAo ? " / centred" : "", g_twinsMade[f].load(), g_twinsFailed[f].load(),
                     g_lastWhy[f][0] ? " -- last failure: " : "", g_lastWhy[f]);
    }
}

} // namespace bpvr::vkao
