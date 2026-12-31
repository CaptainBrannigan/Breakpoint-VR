// TAA HISTORY IN MOTION IN THE VULKAN HOST (vktaa.h; 2026-12-30). How verified: build + the offline patch check
// (analysis\vulkan\spvtool\taatest.exe: every TemporalAA_*_ps of the engine container patched, re-scanned, made by the driver) -- untested in
// game.
#include "vktaa.h"
#include "vktaa_spv.h"

#include "log.h"
#include "settings.h"
#include "vkglass.h" // (its hold table: the game's modules / layout a copy names are held while it lives)

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace bpvr::vktaa {
namespace {

PFN_vkCreateShaderModule g_createModule = nullptr;
PFN_vkDestroyShaderModule g_destroyModule = nullptr;
PFN_vkCreateGraphicsPipelines g_createPipelines = nullptr;
PFN_vkDestroyPipeline g_destroyPipeline = nullptr;

template <typename T>
uint64_t H64(T handle)
{
    return (uint64_t)(handle);
}

struct Module
{
    std::vector<uint32_t> words;
    std::string name;
};

// A graphics pipeline's create info, deep-copied (vkglass.cpp's CopyOf; no pNext anywhere).
struct PipeCopy
{
    VkDevice device = VK_NULL_HANDLE;
    VkGraphicsPipelineCreateInfo ci{};
    std::vector<VkPipelineShaderStageCreateInfo> stages;
    std::vector<std::string> names;
    std::vector<VkSpecializationInfo> specs;
    std::vector<std::vector<VkSpecializationMapEntry>> specEntries;
    std::vector<std::vector<uint8_t>> specData;
    std::vector<int> specOf;
    VkPipelineVertexInputStateCreateInfo vi{};
    std::vector<VkVertexInputBindingDescription> viBind;
    std::vector<VkVertexInputAttributeDescription> viAttr;
    VkPipelineInputAssemblyStateCreateInfo ia{};
    VkPipelineTessellationStateCreateInfo ts{};
    VkPipelineViewportStateCreateInfo vp{};
    std::vector<VkViewport> viewports;
    std::vector<VkRect2D> scissors;
    VkPipelineRasterizationStateCreateInfo rs{};
    VkPipelineMultisampleStateCreateInfo ms{};
    std::vector<VkSampleMask> sampleMask;
    VkPipelineDepthStencilStateCreateInfo ds{};
    VkPipelineColorBlendStateCreateInfo cb{};
    std::vector<VkPipelineColorBlendAttachmentState> attachments;
    VkPipelineDynamicStateCreateInfo dy{};
    std::vector<VkDynamicState> dynamics;
    int fragmentStage = -1;
    std::shared_ptr<Module> module;
    uint64_t twin[2] = {}; // [0] 2x, [1] 4x
    bool tried = false, failed = false;
    std::vector<uint64_t> held;
    ~PipeCopy()
    {
        for (uint64_t h : held)
            vkglass::ReleaseObject(h);
    }
};

bool Plain(const void* p) { return !p || !static_cast<const VkBaseInStructure*>(p)->pNext; }

std::shared_ptr<PipeCopy> CopyOf(VkDevice device, const VkGraphicsPipelineCreateInfo& in)
{
    if (in.pNext || in.stageCount == 0 || !in.pStages)
        return nullptr;
    if (!Plain(in.pVertexInputState) || !Plain(in.pInputAssemblyState) || !Plain(in.pTessellationState) || !Plain(in.pViewportState) ||
        !Plain(in.pRasterizationState) || !Plain(in.pMultisampleState) || !Plain(in.pDepthStencilState) || !Plain(in.pColorBlendState) ||
        !Plain(in.pDynamicState))
        return nullptr;
    auto p = std::make_shared<PipeCopy>();
    p->device = device;
    p->ci = in;
    p->ci.basePipelineHandle = VK_NULL_HANDLE;
    p->ci.basePipelineIndex = -1;
    p->ci.flags &= ~static_cast<VkPipelineCreateFlags>(VK_PIPELINE_CREATE_DERIVATIVE_BIT);
    p->stages.assign(in.pStages, in.pStages + in.stageCount);
    p->names.resize(in.stageCount);
    p->specOf.assign(in.stageCount, -1);
    for (uint32_t s = 0; s < in.stageCount; ++s)
    {
        if (in.pStages[s].pNext)
            return nullptr;
        p->names[s] = in.pStages[s].pName ? in.pStages[s].pName : "main";
        if (in.pStages[s].stage == VK_SHADER_STAGE_FRAGMENT_BIT)
            p->fragmentStage = static_cast<int>(s);
        if (const VkSpecializationInfo* sp = in.pStages[s].pSpecializationInfo)
        {
            p->specOf[s] = static_cast<int>(p->specs.size());
            p->specs.push_back(*sp);
            p->specEntries.emplace_back(sp->pMapEntries, sp->pMapEntries + sp->mapEntryCount);
            const uint8_t* d = static_cast<const uint8_t*>(sp->pData);
            p->specData.emplace_back(d, d + sp->dataSize);
        }
    }
    if (p->fragmentStage < 0)
        return nullptr;
    if (in.pVertexInputState)
    {
        p->vi = *in.pVertexInputState;
        p->viBind.assign(p->vi.pVertexBindingDescriptions, p->vi.pVertexBindingDescriptions + p->vi.vertexBindingDescriptionCount);
        p->viAttr.assign(p->vi.pVertexAttributeDescriptions, p->vi.pVertexAttributeDescriptions + p->vi.vertexAttributeDescriptionCount);
    }
    if (in.pInputAssemblyState)
        p->ia = *in.pInputAssemblyState;
    if (in.pTessellationState)
        p->ts = *in.pTessellationState;
    if (in.pViewportState)
    {
        p->vp = *in.pViewportState;
        if (p->vp.pViewports)
            p->viewports.assign(p->vp.pViewports, p->vp.pViewports + p->vp.viewportCount);
        if (p->vp.pScissors)
            p->scissors.assign(p->vp.pScissors, p->vp.pScissors + p->vp.scissorCount);
    }
    if (in.pRasterizationState)
        p->rs = *in.pRasterizationState;
    if (in.pMultisampleState)
    {
        p->ms = *in.pMultisampleState;
        if (p->ms.pSampleMask)
            p->sampleMask.assign(p->ms.pSampleMask, p->ms.pSampleMask + ((p->ms.rasterizationSamples + 31) / 32));
    }
    if (in.pDepthStencilState)
        p->ds = *in.pDepthStencilState;
    if (in.pColorBlendState)
    {
        p->cb = *in.pColorBlendState;
        if (p->cb.pAttachments)
            p->attachments.assign(p->cb.pAttachments, p->cb.pAttachments + p->cb.attachmentCount);
    }
    if (in.pDynamicState)
    {
        p->dy = *in.pDynamicState;
        if (p->dy.pDynamicStates)
            p->dynamics.assign(p->dy.pDynamicStates, p->dy.pDynamicStates + p->dy.dynamicStateCount);
    }
    for (uint32_t s = 0; s < in.stageCount; ++s)
    {
        p->stages[s].pName = p->names[s].c_str();
        if (p->specOf[s] >= 0)
        {
            VkSpecializationInfo& sp = p->specs[p->specOf[s]];
            sp.pMapEntries = p->specEntries[p->specOf[s]].data();
            sp.pData = p->specData[p->specOf[s]].data();
            p->stages[s].pSpecializationInfo = &sp;
        }
    }
    p->ci.pStages = p->stages.data();
    if (in.pVertexInputState)
    {
        p->vi.pVertexBindingDescriptions = p->viBind.data();
        p->vi.pVertexAttributeDescriptions = p->viAttr.data();
        p->ci.pVertexInputState = &p->vi;
    }
    p->ci.pInputAssemblyState = in.pInputAssemblyState ? &p->ia : nullptr;
    p->ci.pTessellationState = in.pTessellationState ? &p->ts : nullptr;
    if (in.pViewportState)
    {
        p->vp.pViewports = p->viewports.empty() ? nullptr : p->viewports.data();
        p->vp.pScissors = p->scissors.empty() ? nullptr : p->scissors.data();
        p->ci.pViewportState = &p->vp;
    }
    p->ci.pRasterizationState = in.pRasterizationState ? &p->rs : nullptr;
    if (in.pMultisampleState)
    {
        p->ms.pSampleMask = p->sampleMask.empty() ? nullptr : p->sampleMask.data();
        p->ci.pMultisampleState = &p->ms;
    }
    p->ci.pDepthStencilState = in.pDepthStencilState ? &p->ds : nullptr;
    if (in.pColorBlendState)
    {
        p->cb.pAttachments = p->attachments.empty() ? nullptr : p->attachments.data();
        p->ci.pColorBlendState = &p->cb;
    }
    if (in.pDynamicState)
    {
        p->dy.pDynamicStates = p->dynamics.empty() ? nullptr : p->dynamics.data();
        p->ci.pDynamicState = &p->dy;
    }
    return p;
}

std::mutex g_mutex;
std::unordered_map<uint64_t, std::shared_ptr<Module>> g_modules;
std::unordered_map<uint64_t, std::shared_ptr<PipeCopy>> g_pipes;
struct Retired
{
    VkDevice device;
    uint64_t pipeline;
    unsigned long long at;
};
std::deque<Retired> g_retired;
std::condition_variable g_cv;
bool g_threadStarted = false;

// the twin table: the game's pipeline -> its twins (2x, 4x); written under g_mutex, read lock-free
constexpr int kTable = 512;
std::atomic<uint64_t> g_key[kTable];
std::atomic<uint64_t> g_val[kTable][2];
size_t Slot(uint64_t k) { return static_cast<size_t>((k * 0x9E3779B97F4A7C15ull) >> 55) & (kTable - 1); }
void TablePutLocked(uint64_t k, uint64_t v2, uint64_t v4)
{
    for (size_t n = 0, i = Slot(k); n < kTable; ++n, i = (i + 1) & (kTable - 1))
    {
        const uint64_t cur = g_key[i].load(std::memory_order_relaxed);
        if (cur == k || cur == 0)
        {
            g_val[i][0].store(v2, std::memory_order_relaxed);
            g_val[i][1].store(v4, std::memory_order_relaxed);
            g_key[i].store(k, std::memory_order_release);
            return;
        }
    }
}
uint64_t TableGet(uint64_t k, int which)
{
    for (size_t n = 0, i = Slot(k); n < kTable; ++n, i = (i + 1) & (kTable - 1))
    {
        const uint64_t cur = g_key[i].load(std::memory_order_acquire);
        if (cur == k)
            return g_val[i][which].load(std::memory_order_relaxed);
        if (cur == 0)
            return 0;
    }
    return 0;
}

std::atomic<int> g_want{0}; // 0 off, 1 2x, 2 4x (the setting)
std::atomic<bool> g_active{false};
std::atomic<long long> g_modulesNoted{0}, g_pipesNoted{0}, g_pipesSkipped{0}, g_twinsMade{0}, g_twinsFailed{0}, g_patchFailed{0}, g_swaps{0};
const char* g_lastWhy = "";

VkPipeline MakeTwin(PipeCopy& job, float scale, const char** why)
{
    std::vector<uint32_t> patched;
    if (!spv::PatchMotion(job.module->words, scale, &patched, why))
    {
        g_patchFailed.fetch_add(1);
        return VK_NULL_HANDLE;
    }
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = patched.size() * 4;
    mi.pCode = patched.data();
    VkShaderModule pm = VK_NULL_HANDLE;
    if (!g_createModule || g_createModule(job.device, &mi, nullptr, &pm) != VK_SUCCESS)
    {
        *why = "vkCreateShaderModule";
        return VK_NULL_HANDLE;
    }
    VkGraphicsPipelineCreateInfo ci = job.ci;
    std::vector<VkPipelineShaderStageCreateInfo> stages = job.stages;
    stages[job.fragmentStage].module = pm;
    ci.pStages = stages.data();
    VkPipeline out = VK_NULL_HANDLE;
    const bool ok = g_createPipelines && g_createPipelines(job.device, VK_NULL_HANDLE, 1, &ci, nullptr, &out) == VK_SUCCESS && out;
    if (g_destroyModule)
        g_destroyModule(job.device, pm, nullptr);
    if (!ok)
    {
        *why = "vkCreateGraphicsPipelines";
        return VK_NULL_HANDLE;
    }
    return out;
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
        if (g_want.load() == 0)
            continue; // (twins only once the setting asks: none made while it is off)
        for (int made = 0; made < 8; ++made)
        {
            std::shared_ptr<PipeCopy> jobRef;
            uint64_t key = 0;
            for (auto& kv : g_pipes)
                if (!kv.second->tried)
                {
                    jobRef = kv.second;
                    key = kv.first;
                    break;
                }
            if (!jobRef)
                break;
            PipeCopy* job = jobRef.get();
            job->tried = true;
            lock.unlock();
            const char* why = "";
            const VkPipeline t2 = MakeTwin(*job, 0.5f, &why);
            const VkPipeline t4 = t2 ? MakeTwin(*job, 0.25f, &why) : VK_NULL_HANDLE;
            const bool ok = t2 && t4;
            (ok ? g_twinsMade : g_twinsFailed).fetch_add(1);
            lock.lock();
            auto still = g_pipes.find(key);
            if (still == g_pipes.end() || still->second.get() != job || !ok)
            {
                if (t2)
                    g_retired.push_back(Retired{job->device, H64(t2), GetTickCount64()});
                if (t4)
                    g_retired.push_back(Retired{job->device, H64(t4), GetTickCount64()});
                if (!ok)
                {
                    job->failed = true;
                    g_lastWhy = why;
                    static int lines = 0;
                    if (lines++ < 20)
                        BPVR_ERROR("TAA history in motion (Vulkan): %s's twins couldn't be made (%s) -- that TAA stays the game's",
                                   job->module ? job->module->name.c_str() : "?", why);
                }
                continue;
            }
            job->twin[0] = H64(t2);
            job->twin[1] = H64(t4);
            TablePutLocked(key, job->twin[0], job->twin[1]);
            static int lines = 0;
            if (lines++ < 40)
                BPVR_LOG("TAA history in motion (Vulkan): %s pipeline %llx -> twins 2x %p, 4x %p", job->module ? job->module->name.c_str() : "?",
                         static_cast<unsigned long long>(key), static_cast<void*>(t2), static_cast<void*>(t4));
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

void SetRealFns(PFN_vkCreateShaderModule createModule, PFN_vkDestroyShaderModule destroyModule, PFN_vkCreateGraphicsPipelines createPipelines,
                PFN_vkDestroyPipeline destroyPipeline)
{
    g_createModule = createModule;
    g_destroyModule = destroyModule;
    g_createPipelines = createPipelines;
    g_destroyPipeline = destroyPipeline;
}

void NoteModule(const VkShaderModuleCreateInfo* ci, VkShaderModule module, const char* name)
{
    if (!ci || !ci->pCode || ci->codeSize < 20 || (ci->codeSize & 3) || !module || !name)
        return;
    auto m = std::make_shared<Module>();
    m->words.assign(ci->pCode, ci->pCode + ci->codeSize / 4);
    m->name = name;
    std::lock_guard<std::mutex> lock(g_mutex);
    g_modules[H64(module)] = std::move(m);
    g_modulesNoted.fetch_add(1, std::memory_order_relaxed);
}

void ForgetModule(VkShaderModule module)
{
    if (!module)
        return;
    std::lock_guard<std::mutex> lock(g_mutex);
    g_modules.erase(H64(module));
}

void NotePipeline(VkDevice device, const VkGraphicsPipelineCreateInfo& ci, VkPipeline pipeline)
{
    if (!pipeline || !ci.pStages)
        return;
    uint64_t fragment = 0;
    for (uint32_t s = 0; s < ci.stageCount; ++s)
        if (ci.pStages[s].stage == VK_SHADER_STAGE_FRAGMENT_BIT)
            fragment = H64(ci.pStages[s].module);
    if (!fragment)
        return;
    std::shared_ptr<Module> module;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto m = g_modules.find(fragment);
        if (m == g_modules.end())
            return;
        module = m->second;
    }
    std::shared_ptr<PipeCopy> copy = CopyOf(device, ci);
    if (!copy)
    {
        g_pipesSkipped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    copy->module = std::move(module);
    for (const VkPipelineShaderStageCreateInfo& st : copy->stages)
        if (st.module)
        {
            vkglass::HoldObject(H64(st.module), false);
            copy->held.push_back(H64(st.module));
        }
    if (copy->ci.layout)
    {
        vkglass::HoldObject(H64(copy->ci.layout), true);
        copy->held.push_back(H64(copy->ci.layout));
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    g_pipes[H64(pipeline)] = std::move(copy);
    g_pipesNoted.fetch_add(1, std::memory_order_relaxed);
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
    for (uint64_t t : it->second->twin)
        if (t)
            g_retired.push_back(Retired{it->second->device, t, GetTickCount64()});
    TablePutLocked(H64(pipeline), 0, 0);
    g_pipes.erase(it);
}

VkPipeline ForBind(VkPipeline p)
{
    if (!g_active.load(std::memory_order_relaxed) || !p)
        return p;
    const int w = g_want.load(std::memory_order_relaxed);
    const uint64_t t = TableGet(H64(p), w == 2 ? 1 : 0);
    if (!t)
        return p;
    g_swaps.fetch_add(1, std::memory_order_relaxed);
    return reinterpret_cast<VkPipeline>(t);
}

void Frame()
{
    const int w = settings::kTaaMotionHistory >= 1 && settings::kTaaMotionHistory <= 2 ? settings::kTaaMotionHistory : 0;
    if (g_want.exchange(w) != w && w != 0)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        StartLocked();
        g_cv.notify_one();
    }
    g_active.store(w != 0 && settings::FirstPersonFeatures(), std::memory_order_relaxed);
    static unsigned long long next = 0;
    const unsigned long long now = GetTickCount64();
    if (now < next)
        return;
    next = now + 10000;
    static int lines = 0;
    if (w != 0 && lines++ < 60)
        BPVR_LOG("TAA history in motion (Vulkan, 10 s): %s; TAA shaders noted %lld, pipelines %lld (skipped %lld), twins made %lld, failed %lld "
                 "(patch %lld%s%s); binds swapped %lld",
                 w == 2 ? "4x longer" : "2x longer", g_modulesNoted.load(), g_pipesNoted.load(), g_pipesSkipped.load(), g_twinsMade.load(),
                 g_twinsFailed.load(), g_patchFailed.load(), g_lastWhy[0] ? ": " : "", g_lastWhy, g_swaps.exchange(0));
}

} // namespace bpvr::vktaa
