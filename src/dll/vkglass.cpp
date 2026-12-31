// GLASS NEAR THE EYE IN THE VULKAN HOST (vkglass.h; 2026-12-30). How verified: build + the offline patch check (every fragment shader
// of the engine container patched and re-parsed: analysis\vulkan\spvtool) -- untested in game.
#include "vkglass.h"
#include "vkglass_spv.h"

#include "log.h"
#include "settings.h"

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

namespace bpvr::vkglass {
namespace {

using namespace bpvr::vkglass::spv; // (the shape and the patch: vkglass_spv.h)

PFN_vkCreateShaderModule g_createModule = nullptr;
PFN_vkDestroyShaderModule g_destroyModule = nullptr;
PFN_vkCreateGraphicsPipelines g_createPipelines = nullptr;
PFN_vkDestroyPipeline g_destroyPipeline = nullptr;
PFN_vkDestroyPipelineLayout g_destroyLayout = nullptr;

// HELD OBJECTS (2026-12-30, the first live run's crash: switching the mode rebuilt the twins from copies whose VERTEX module the game
// had destroyed right after making its pipeline -- the driver read freed memory). Each pipeline copy holds the game's shader modules
// and pipeline layout it names; a game destroy of a held one is put off until the last copy naming it is gone (the game never uses the
// handle again, so the delay is invisible to it). Under g_holdMutex (its own: a copy's destructor can run under g_mutex).
struct Hold
{
    int refs = 0;
    bool pending = false; // the game destroyed it: the real destroy when refs reach 0
    bool layout = false;
    VkDevice device = VK_NULL_HANDLE;
};
std::mutex g_holdMutex;
std::unordered_map<uint64_t, Hold> g_holds;
std::atomic<long long> g_heldDestroys{0};
void HoldAdd(uint64_t h, bool layout)
{
    if (!h)
        return;
    std::lock_guard<std::mutex> lock(g_holdMutex);
    Hold& x = g_holds[h];
    ++x.refs;
    x.layout = layout;
}
void HoldRelease(uint64_t h)
{
    if (!h)
        return;
    VkDevice device = VK_NULL_HANDLE;
    bool layout = false, destroy = false;
    {
        std::lock_guard<std::mutex> lock(g_holdMutex);
        auto it = g_holds.find(h);
        if (it == g_holds.end())
            return;
        if (--it->second.refs > 0)
            return;
        destroy = it->second.pending;
        device = it->second.device;
        layout = it->second.layout;
        g_holds.erase(it);
    }
    if (destroy && layout && g_destroyLayout)
        g_destroyLayout(device, reinterpret_cast<VkPipelineLayout>(h), nullptr);
    else if (destroy && !layout && g_destroyModule)
        g_destroyModule(device, reinterpret_cast<VkShaderModule>(h), nullptr);
}

template <typename T>
uint64_t H64(T handle)
{
    return (uint64_t)(handle);
}


// ---- the noted modules and pipelines ----
struct Module
{
    std::vector<uint32_t> words;
    bool lit = false;
    bool dual = false; // (a Location 0 Index 1 output: dual-source glass)
};
// Blend classes a fade can follow: 1 premultiplied (ONE, ONE_MINUS_SRC_ALPHA) and 3 additive (ONE / SRC_ALPHA, ONE): the colour
// scaled whole; 2 straight alpha (SRC_ALPHA, ONE_MINUS_SRC_ALPHA): its alpha only; 4 dual source (ONE, SRC1_COLOR -- DX11's src 2 dst
// 16, the windscreen / lens glass): the colour scaled, the transmittance toward clear. 0: not one of them (left as the game's).
int BlendClass(const VkPipelineColorBlendAttachmentState& a)
{
    if (!a.blendEnable)
        return 0;
    if (a.colorBlendOp != VK_BLEND_OP_ADD)
        return 0;
    if (a.srcColorBlendFactor == VK_BLEND_FACTOR_ONE && a.dstColorBlendFactor == VK_BLEND_FACTOR_SRC1_COLOR)
        return 4;
    if (a.srcColorBlendFactor == VK_BLEND_FACTOR_ONE && a.dstColorBlendFactor == VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA)
        return 1;
    if (a.srcColorBlendFactor == VK_BLEND_FACTOR_SRC_ALPHA && a.dstColorBlendFactor == VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA)
        return 2;
    if ((a.srcColorBlendFactor == VK_BLEND_FACTOR_ONE || a.srcColorBlendFactor == VK_BLEND_FACTOR_SRC_ALPHA) && a.dstColorBlendFactor == VK_BLEND_FACTOR_ONE)
        return 3;
    return 0;
}

// A graphics pipeline's create info, deep-copied (no pNext anywhere: such a pipeline isn't noted).
struct PipeCopy
{
    VkDevice device = VK_NULL_HANDLE;
    VkGraphicsPipelineCreateInfo ci{};
    std::vector<VkPipelineShaderStageCreateInfo> stages;
    std::vector<std::string> names;
    std::vector<VkSpecializationInfo> specs;
    std::vector<std::vector<VkSpecializationMapEntry>> specEntries;
    std::vector<std::vector<uint8_t>> specData;
    std::vector<int> specOf; // stage -> its spec index, -1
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
    uint64_t fragmentModule = 0;
    std::shared_ptr<Module> module; // (its words, kept: the game often destroys a module right after making its pipelines)
    int blend = 0;
    bool lit = false;
    // the twin (the builder thread; ForBind reads the table, not these)
    uint64_t twin = 0;
    unsigned twinGen = 0;
    bool failed = false;
    // HELD OBJECTS (above): the game's modules and layout this copy names, released when the copy goes (the builder's reference too)
    std::vector<uint64_t> held;
    ~PipeCopy()
    {
        for (uint64_t h : held)
            HoldRelease(h);
    }
};

std::mutex g_mutex; // modules, pipes, the queues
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
std::thread g_thread;
bool g_threadStarted = false;

// The twin table: the game's pipeline -> its twin, open addressing, written under g_mutex, read lock-free (ForBind).
constexpr int kTableBits = 14, kTable = 1 << kTableBits;
std::atomic<uint64_t> g_key[kTable];
std::atomic<uint64_t> g_val[kTable];
std::atomic<int> g_used{0};
size_t Slot(uint64_t k) { return static_cast<size_t>((k * 0x9E3779B97F4A7C15ull) >> (64 - kTableBits)); }
void TablePutLocked(uint64_t k, uint64_t v)
{
    for (size_t n = 0, i = Slot(k); n < kTable; ++n, i = (i + 1) & (kTable - 1))
    {
        const uint64_t cur = g_key[i].load(std::memory_order_relaxed);
        if (cur == k)
        {
            g_val[i].store(v, std::memory_order_release);
            return;
        }
        if (cur == 0)
        {
            if (g_used.load() > kTable * 3 / 4)
                return; // (full enough: no more twins -- logged by the 10 s line's count)
            g_val[i].store(v, std::memory_order_relaxed);
            g_key[i].store(k, std::memory_order_release);
            g_used.fetch_add(1);
            return;
        }
    }
}
uint64_t TableGet(uint64_t k)
{
    for (size_t n = 0, i = Slot(k); n < kTable; ++n, i = (i + 1) & (kTable - 1))
    {
        const uint64_t cur = g_key[i].load(std::memory_order_acquire);
        if (cur == k)
            return g_val[i].load(std::memory_order_acquire);
        if (cur == 0)
            return 0;
    }
    return 0;
}

// the settings the twins are made for (the present thread writes, the builder reads under g_mutex)
struct Want
{
    int mode = 0; // 0 off, 1 hidden, 2 faded
    float dist = 0.5f, keep = 0.0f;
    bool litOnly = true;
    bool operator==(const Want& o) const { return mode == o.mode && dist == o.dist && keep == o.keep && litOnly == o.litOnly; }
};
Want g_want;
unsigned g_gen = 1;
std::atomic<bool> g_active{false};
std::atomic<long long> g_swaps{0}, g_modulesNoted{0}, g_modulesSeen{0}, g_pipesNoted{0}, g_pipesSkippedBlend{0}, g_pipesSkippedNext{0}, g_twinsMade{0},
    g_twinsFailed{0}, g_patchFailed{0}, g_pipesDual{0};

bool Wanted(const PipeCopy& p, const Want& w) { return w.mode != 0 && (!w.litOnly || p.lit); }

void Builder()
{
    std::unique_lock<std::mutex> lock(g_mutex);
    for (;;)
    {
        g_cv.wait_for(lock, std::chrono::milliseconds(250));
        const unsigned long long now = GetTickCount64();
        // retired twins: freed 2 s after they stopped being handed out (two frames in flight at most use them)
        while (!g_retired.empty() && now - g_retired.front().at > 2000)
        {
            const Retired r = g_retired.front();
            g_retired.pop_front();
            lock.unlock();
            if (g_destroyPipeline)
                g_destroyPipeline(r.device, reinterpret_cast<VkPipeline>(r.pipeline), nullptr);
            lock.lock();
        }
        const Want want = g_want;
        const unsigned gen = g_gen;
        // one twin at a time, the lock let go while it is made
        for (int made = 0; made < 16; ++made)
        {
            std::shared_ptr<PipeCopy> jobRef; // (held while the lock is let go: ForgetPipeline may drop it from g_pipes meanwhile)
            uint64_t key = 0;
            for (auto& kv : g_pipes)
                if (Wanted(*kv.second, want) && kv.second->twinGen != gen && !kv.second->failed)
                {
                    jobRef = kv.second;
                    key = kv.first;
                    break;
                }
            if (!jobRef)
                break;
            PipeCopy* job = jobRef.get();
            const std::shared_ptr<Module> module = job->module;
            if (!module)
            {
                job->failed = true;
                continue;
            }
            const VkDevice device = job->device;
            VkGraphicsPipelineCreateInfo ci = job->ci; // (its pointers point into *job, kept alive by jobRef)
            std::vector<VkPipelineShaderStageCreateInfo> stages = job->stages;
            const int fs = job->fragmentStage;
            const int kind = job->blend == 2 ? kAlphaOnly : job->blend == 4 ? kDual : kWhole;
            job->twinGen = gen; // (claimed: a settings change meanwhile makes a newer gen)
            lock.unlock();
            std::vector<uint32_t> patched;
            uint64_t twin = 0;
            bool ok = Patch(module->words, want.dist, want.mode == 1 ? 0.0f : want.keep, kind, &patched);
            if (!ok)
                g_patchFailed.fetch_add(1);
            VkShaderModule pm = VK_NULL_HANDLE;
            if (ok)
            {
                VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
                mi.codeSize = patched.size() * 4;
                mi.pCode = patched.data();
                ok = g_createModule && g_createModule(device, &mi, nullptr, &pm) == VK_SUCCESS;
            }
            if (ok)
            {
                stages[fs].module = pm;
                ci.pStages = stages.data();
                VkPipeline out = VK_NULL_HANDLE;
                ok = g_createPipelines && g_createPipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &out) == VK_SUCCESS && out;
                twin = ok ? H64(out) : 0;
            }
            if (pm && g_destroyModule)
                g_destroyModule(device, pm, nullptr);
            (ok ? g_twinsMade : g_twinsFailed).fetch_add(1);
            lock.lock();
            auto still = g_pipes.find(key);
            if (still == g_pipes.end() || still->second.get() != job)
            {
                if (twin) // (the game destroyed its pipeline meanwhile)
                    g_retired.push_back(Retired{device, twin, GetTickCount64()});
                continue;
            }
            if (!ok)
            {
                job->failed = true;
                static int lines = 0;
                if (lines++ < 20)
                    BPVR_ERROR("glass (Vulkan): pipeline %llx's twin couldn't be made (%s) -- that glass stays the game's",
                               static_cast<unsigned long long>(key), patched.empty() ? "the patch" : "the pipeline");
                continue;
            }
            if (job->twin)
                g_retired.push_back(Retired{device, job->twin, GetTickCount64()});
            job->twin = twin;
            TablePutLocked(key, twin);
        }
    }
}

void StartLocked()
{
    if (g_threadStarted)
        return;
    g_threadStarted = true;
    g_thread = std::thread(Builder);
    g_thread.detach();
}

// A struct's pNext: the copy only takes plain structs
bool Plain(const void* p)
{
    return !p || !static_cast<const VkBaseInStructure*>(p)->pNext;
}

std::shared_ptr<PipeCopy> CopyOf(VkDevice device, const VkGraphicsPipelineCreateInfo& in)
{
    if (in.pNext || in.stageCount == 0 || !in.pStages || !in.pColorBlendState || !in.pColorBlendState->attachmentCount ||
        !in.pColorBlendState->pAttachments)
        return nullptr;
    const VkPipelineColorBlendStateCreateInfo* cbs = in.pColorBlendState;
    if (!Plain(in.pVertexInputState) || !Plain(in.pInputAssemblyState) || !Plain(in.pTessellationState) || !Plain(in.pViewportState) ||
        !Plain(in.pRasterizationState) || !Plain(in.pMultisampleState) || !Plain(in.pDepthStencilState) || !Plain(cbs) || !Plain(in.pDynamicState))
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
        {
            p->fragmentStage = static_cast<int>(s);
            p->fragmentModule = H64(in.pStages[s].module);
        }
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
    p->cb = *cbs;
    p->attachments.assign(cbs->pAttachments, cbs->pAttachments + cbs->attachmentCount);
    if (in.pDynamicState)
    {
        p->dy = *in.pDynamicState;
        if (p->dy.pDynamicStates)
            p->dynamics.assign(p->dy.pDynamicStates, p->dy.pDynamicStates + p->dy.dynamicStateCount);
    }
    // the pointers into this copy (it never moves: held by shared_ptr)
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
    p->cb.pAttachments = p->attachments.data();
    p->ci.pColorBlendState = &p->cb;
    if (in.pDynamicState)
    {
        p->dy.pDynamicStates = p->dynamics.empty() ? nullptr : p->dynamics.data();
        p->ci.pDynamicState = &p->dy;
    }
    return p;
}

} // namespace

void SetRealFns(PFN_vkCreateShaderModule createModule, PFN_vkDestroyShaderModule destroyModule, PFN_vkCreateGraphicsPipelines createPipelines,
                PFN_vkDestroyPipeline destroyPipeline, PFN_vkDestroyPipelineLayout destroyLayout)
{
    g_createModule = createModule;
    g_destroyModule = destroyModule;
    g_createPipelines = createPipelines;
    g_destroyPipeline = destroyPipeline;
    g_destroyLayout = destroyLayout;
}

void HoldObject(uint64_t handle, bool layout) { HoldAdd(handle, layout); }
void ReleaseObject(uint64_t handle) { HoldRelease(handle); }

bool DeferDestroy(VkDevice device, uint64_t handle)
{
    if (!handle)
        return false;
    std::lock_guard<std::mutex> lock(g_holdMutex);
    auto it = g_holds.find(handle);
    if (it == g_holds.end() || it->second.refs <= 0)
        return false;
    it->second.pending = true;
    it->second.device = device;
    g_heldDestroys.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void NoteShaderModule(const VkShaderModuleCreateInfo* ci, VkShaderModule module)
{
    if (!ci || !ci->pCode || ci->codeSize < 20 || (ci->codeSize & 3) || !module)
        return;
    g_modulesSeen.fetch_add(1, std::memory_order_relaxed);
    Walk k;
    if (!WalkModule(ci->pCode, ci->codeSize / 4, &k))
        return;
    const Shape s = ShapeOf(k);
    if (!s.ok)
        return;
    auto m = std::make_shared<Module>();
    m->words.assign(ci->pCode, ci->pCode + ci->codeSize / 4);
    m->lit = s.lit;
    m->dual = s.dual;
    std::lock_guard<std::mutex> lock(g_mutex);
    g_modules[H64(module)] = std::move(m);
    g_modulesNoted.fetch_add(1, std::memory_order_relaxed);
}

void ForgetShaderModule(VkShaderModule module)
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
    const bool lit = module->lit;
    const int blend = ci.pColorBlendState && ci.pColorBlendState->attachmentCount && ci.pColorBlendState->pAttachments
                          ? BlendClass(ci.pColorBlendState->pAttachments[0])
                          : 0;
    // (dual-source glass needs the dual-source blend, and only it -- the patch scales its Index 1 output as a transmittance)
    if (!blend || (blend == 4) != module->dual)
    {
        g_pipesSkippedBlend.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    std::shared_ptr<PipeCopy> copy = CopyOf(device, ci);
    if (!copy)
    {
        g_pipesSkippedNext.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    copy->blend = blend;
    copy->lit = lit;
    copy->module = std::move(module);
    // HELD OBJECTS: every stage's module and the layout, while this copy lives (the fragment one only for its handle's sake: the twin
    // uses the kept words)
    for (const VkPipelineShaderStageCreateInfo& st : copy->stages)
        if (st.module)
        {
            HoldAdd(H64(st.module), false);
            copy->held.push_back(H64(st.module));
        }
    if (copy->ci.layout)
    {
        HoldAdd(H64(copy->ci.layout), true);
        copy->held.push_back(H64(copy->ci.layout));
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    g_pipes[H64(pipeline)] = std::move(copy);
    g_pipesNoted.fetch_add(1, std::memory_order_relaxed);
    if (blend == 4)
        g_pipesDual.fetch_add(1, std::memory_order_relaxed);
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
    if (it->second->twin)
        g_retired.push_back(Retired{it->second->device, it->second->twin, GetTickCount64()});
    TablePutLocked(H64(pipeline), 0);
    g_pipes.erase(it);
}

VkPipeline ForBind(VkPipeline p)
{
    if (!g_active.load(std::memory_order_relaxed) || !p)
        return p;
    const uint64_t t = TableGet(H64(p));
    if (!t)
        return p;
    g_swaps.fetch_add(1, std::memory_order_relaxed);
    return reinterpret_cast<VkPipeline>(t);
}

void Frame()
{
    Want w;
    w.mode = settings::kGlassNearMode >= 1 && settings::kGlassNearMode <= 2 ? settings::kGlassNearMode : 0;
    w.dist = settings::kGlassNearDist;
    w.keep = settings::kGlassNearFadePct / 100.0f;
    w.litOnly = settings::kGlassLitOnly;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!(w == g_want))
        {
            // a settings change: new twins (the old ones serve until replaced; while off, none is handed out)
            g_want = w;
            ++g_gen;
            for (auto& kv : g_pipes)
                kv.second->failed = false;
            if (w.mode == 0)
                for (auto& kv : g_pipes)
                    if (kv.second->twin)
                    {
                        g_retired.push_back(Retired{kv.second->device, kv.second->twin, GetTickCount64()});
                        kv.second->twin = 0;
                        TablePutLocked(kv.first, 0);
                    }
            StartLocked();
            g_cv.notify_one();
        }
    }
    g_active.store(w.mode != 0 && settings::FirstPersonFeatures(), std::memory_order_relaxed);
    static unsigned long long next = 0;
    const unsigned long long now = GetTickCount64();
    if (now < next)
        return;
    next = now + 10000;
    static int lines = 0;
    if (w.mode != 0 && lines++ < 60)
        BPVR_LOG("glass (Vulkan, 10 s): %s within %.2f m, kept %.0f%%%s; shader modules seen %lld, glass-shaped %lld; pipelines noted %lld (%lld "
                 "dual-source; skipped: %lld other blends, %lld with extensions); twins made %lld, failed %lld (patch %lld); binds swapped %lld; game "
                 "destroys held back %lld",
                 w.mode == 1 ? "hidden" : "faded", w.dist, w.keep * 100.0f, w.litOnly ? ", lit only" : "", g_modulesSeen.load(), g_modulesNoted.load(),
                 g_pipesNoted.load(), g_pipesDual.load(), g_pipesSkippedBlend.load(), g_pipesSkippedNext.load(), g_twinsMade.load(), g_twinsFailed.load(),
                 g_patchFailed.load(), g_swaps.exchange(0), g_heldDestroys.load());
}

} // namespace bpvr::vkglass
