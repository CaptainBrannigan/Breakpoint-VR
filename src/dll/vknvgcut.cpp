// NVG LENS CUT IN THE VULKAN HOST (vknvgcut.h; 2026-12-31; user: "start the nvg work"). Design: analysis\vulkan\nvg_lenscut_design.md.
// How verified: build + the offline check src\tests\nvgcuttest.cpp (SlotsCS / GatherCS run on a standalone device against a CPU model;
// the goggles' kill twins -- a material shader with early tests, a depth-only pipeline with the generated kill shader -- made and drawn)
// -- untested in game.
#include "vknvgcut.h"
#include "vknvgcut_spv.h"
#include "vknvgcut_cs_spv.h"
#include "vkglass.h" // its hold table: the game's pipeline layout a copy names is held while it lives
#include "vkhost.h"
#include "vknvg.h" // LensCircle: the NV split's circles

#include "log.h"
#include "settings.h"
#include "stereo.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace bpvr::vknvgcut {

namespace detail {
thread_local uint64_t t_cb = 0;
thread_local int t_idx = -1;
thread_local uint64_t t_miss = 0;
thread_local uint32_t t_missAt = 0;
} // namespace detail

namespace {

template <typename T>
uint64_t H64(T handle)
{
    return (uint64_t)(handle);
}

// ---- our own device functions (driver pointers through vkhost::DeviceProc: no detour of ours sees them) ----
#define BPVR_NVGCUT_FNS(X)                                                                                                                  \
    X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) X(vkAllocateMemory) X(vkFreeMemory) X(vkBindBufferMemory)        \
    X(vkMapMemory) X(vkInvalidateMappedMemoryRanges) X(vkFlushMappedMemoryRanges) X(vkCreateBufferView) X(vkDestroyBufferView) X(vkCreateDescriptorSetLayout)            \
    X(vkCreatePipelineLayout) X(vkCreateDescriptorPool) X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) X(vkCreateShaderModule)      \
    X(vkDestroyShaderModule) X(vkCreateComputePipelines) X(vkCreateGraphicsPipelines) X(vkDestroyPipeline) X(vkCmdPipelineBarrier)         \
    X(vkCmdFillBuffer) X(vkCmdBindPipeline) X(vkCmdBindDescriptorSets) X(vkCmdPushConstants) X(vkCmdDispatch) X(vkCmdDrawIndexedIndirect)  \
    X(vkCmdDrawIndexed)
struct Fns
{
#define BPVR_NVGCUT_DECL(n) PFN_##n n = nullptr;
    BPVR_NVGCUT_FNS(BPVR_NVGCUT_DECL)
#undef BPVR_NVGCUT_DECL
};
Fns g_fn;
std::atomic<bool> g_fnReady{false};
VkDevice g_device = VK_NULL_HANDLE;
std::atomic<bool> g_ready{false};
char g_missing[320] = "";

// ---- the frame ----
std::atomic<uint32_t> g_frameW{0}, g_frameH{0}; // the swapchain extent = the eye image (vkhost, each present)
std::atomic<unsigned> g_frameNo{0};

// ---- counters (the 10 s line) ----
std::atomic<long long> g_slotPasses{0}, g_mirrorDraws{0}, g_killDraws{0}, g_noTwin{0}, g_noSlotPass{0}, g_directKills{0}, g_noEye{0},
    g_gathers{0}, g_gatherSkipped{0}, g_learnOverflow{0}, g_setsDropped{0}, g_fills{0};

// ==== THE SHADERS' WORDS (the game destroys its modules right after making its pipelines: the twins are made from kept words) ====
std::atomic<long long> g_wordBytes{0};
constexpr long long kWordCap = 384ll << 20;
struct Words
{
    std::vector<uint32_t> w;
    uint32_t model = 99;
    ~Words() { g_wordBytes.fetch_sub(static_cast<long long>(w.size() * 4), std::memory_order_relaxed); }
};
std::mutex g_modMutex; // (leaf)
std::unordered_map<uint64_t, std::shared_ptr<Words>> g_modules;
std::unordered_map<uint64_t, std::weak_ptr<Words>> g_byHash;
std::atomic<long long> g_modulesKept{0}, g_modulesShared{0};

uint64_t HashWords(const uint32_t* w, size_t n)
{
    uint64_t h = 1469598103934665603ull ^ n;
    for (size_t i = 0; i < n; ++i)
        h = (h ^ w[i]) * 1099511628211ull;
    return h;
}

// ==== THE CANDIDATES: every forge pipeline's create info (copied while the game's is valid), its shaders' words ====
struct Cand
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
    int vsStage = -1, fsStage = -1;
    std::shared_ptr<Words> vs, fs;
    uint64_t heldLayout = 0;
    ~Cand()
    {
        if (heldLayout)
            vkglass::ReleaseObject(heldLayout);
    }
};

bool Plain(const void* p) { return !p || !static_cast<const VkBaseInStructure*>(p)->pNext; }

// The copy (vknvg.cpp's CopyOf, but a depth-only pipeline is fine; only vertex + fragment stages; no tessellation).
std::shared_ptr<Cand> CopyCand(VkDevice device, const VkGraphicsPipelineCreateInfo& in)
{
    if (in.pNext || in.stageCount == 0 || in.stageCount > 2 || !in.pStages || in.pTessellationState)
        return nullptr;
    if (!Plain(in.pVertexInputState) || !Plain(in.pInputAssemblyState) || !Plain(in.pViewportState) || !Plain(in.pRasterizationState) ||
        !Plain(in.pMultisampleState) || !Plain(in.pDepthStencilState) || !Plain(in.pColorBlendState) || !Plain(in.pDynamicState))
        return nullptr;
    auto p = std::make_shared<Cand>();
    p->device = device;
    p->ci = in;
    p->ci.basePipelineHandle = VK_NULL_HANDLE;
    p->ci.basePipelineIndex = -1;
    p->ci.flags &= ~static_cast<VkPipelineCreateFlags>(VK_PIPELINE_CREATE_DERIVATIVE_BIT);
    p->stages.assign(in.pStages, in.pStages + in.stageCount);
    p->names.resize(in.stageCount);
    p->specOf.assign(in.stageCount, -1);
    p->specs.reserve(in.stageCount);
    for (uint32_t s = 0; s < in.stageCount; ++s)
    {
        if (in.pStages[s].pNext)
            return nullptr;
        p->names[s] = in.pStages[s].pName ? in.pStages[s].pName : "main";
        if (in.pStages[s].stage == VK_SHADER_STAGE_VERTEX_BIT)
            p->vsStage = static_cast<int>(s);
        else if (in.pStages[s].stage == VK_SHADER_STAGE_FRAGMENT_BIT)
            p->fsStage = static_cast<int>(s);
        else
            return nullptr;
        if (const VkSpecializationInfo* sp = in.pStages[s].pSpecializationInfo)
        {
            p->specOf[s] = static_cast<int>(p->specs.size());
            p->specs.push_back(*sp);
            p->specEntries.emplace_back(sp->pMapEntries, sp->pMapEntries + sp->mapEntryCount);
            const uint8_t* d = static_cast<const uint8_t*>(sp->pData);
            p->specData.emplace_back(d, d + sp->dataSize);
        }
    }
    if (p->vsStage < 0)
        return nullptr;
    if (in.pVertexInputState)
    {
        p->vi = *in.pVertexInputState;
        p->viBind.assign(p->vi.pVertexBindingDescriptions, p->vi.pVertexBindingDescriptions + p->vi.vertexBindingDescriptionCount);
        p->viAttr.assign(p->vi.pVertexAttributeDescriptions, p->vi.pVertexAttributeDescriptions + p->vi.vertexAttributeDescriptionCount);
    }
    if (in.pInputAssemblyState)
        p->ia = *in.pInputAssemblyState;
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
    p->ci.pTessellationState = nullptr;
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
    if (p->ci.layout)
    {
        vkglass::HoldObject(H64(p->ci.layout), true); // (HELD OBJECTS, vkglass.cpp: a game destroy of the layout put off while we name it)
        p->heldLayout = H64(p->ci.layout);
    }
    return p;
}

std::mutex g_mutex; // candidates, twins, learnt parts, mirrors, the retire list (leaf on the recording path: only ForgetPipeline)
std::condition_variable g_cv;
std::unordered_map<uint64_t, std::shared_ptr<Cand>> g_cands;
std::atomic<long long> g_candsNoted{0}, g_candsSkipped{0}, g_candsNoWords{0};

// ==== THE CULLING PIPELINES (a dispatch with one bound = the args written: the next pass begin runs the slot pass) ====
constexpr int kCullMax = 64;
std::atomic<uint64_t> g_cull[kCullMax];
std::atomic<int> g_cullCount{0};
bool IsCulling(uint64_t p)
{
    const int n = g_cullCount.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i)
        if (g_cull[i].load(std::memory_order_relaxed) == p)
            return true;
    return false;
}

// ==== THE GAME'S ARGS BUFFERS (vkCreateBuffer: size + usage, for INDIRECT ones) and our views / sets on them ====
struct BufRec
{
    VkDeviceSize size = 0;
    VkBufferUsageFlags usage = 0;
    VkBufferView view = VK_NULL_HANDLE; // our R32_UINT view (made at first need)
    VkDescriptorSet gather = VK_NULL_HANDLE;
    bool viewFailed = false;
};
std::mutex g_bufMutex; // (leaf; also the descriptor pool's)
std::unordered_map<uint64_t, BufRec> g_bufs;
std::atomic<long long> g_bufsNoted{0};
std::atomic<uint64_t> g_cutLive[2]; // the published cut buffers while the game hasn't destroyed them

// ==== OUR OBJECTS ====
constexpr uint32_t kLearnFrames = 19, kCap = 16384;                          // DX11's 19 frames; slots a frame
constexpr int kSnaps = 64; // (a recording keeps its snapshot's pointer: 64 publishes -- each a present apart at least -- before a reuse)
constexpr uint32_t kCounter = 8, kPartsBase = 64, kPartsStride = 64, kListBase = kPartsBase + kSnaps * kPartsStride; // aux words
constexpr uint32_t kAuxWords = kListBase + kLearnFrames * kCap;
constexpr uint32_t kReadWords = kLearnFrames * kCap * 5;
struct Res
{
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline slots = VK_NULL_HANDLE, gather = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkBuffer aux = VK_NULL_HANDLE, read = VK_NULL_HANDLE;
    VkDeviceMemory auxMem = VK_NULL_HANDLE, readMem = VK_NULL_HANDLE;
    uint32_t* auxMap = nullptr;
    uint32_t* readMap = nullptr;
    bool readCoherent = true;
    VkBufferView readView = VK_NULL_HANDLE;
};
Res g_res;
std::atomic<int> g_resState{0}; // 0 not tried, 1 made, -1 failed (the cut stays off: said once)
const char* g_resWhy = "";

int MemoryType(uint32_t bits, VkMemoryPropertyFlags want)
{
    const vkhost::DeviceInfo* d = vkhost::Device();
    if (!d)
        return -1;
    for (uint32_t i = 0; i < d->memory.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (d->memory.memoryTypes[i].propertyFlags & want) == want)
            return static_cast<int>(i);
    return -1;
}

VkMemoryPropertyFlags TypeFlags(int t)
{
    const vkhost::DeviceInfo* d = vkhost::Device();
    return d && t >= 0 ? d->memory.memoryTypes[t].propertyFlags : 0;
}

// A buffer of ours with memory: the first memory type with each flag set in `tries` in turn. False: nothing made (all freed).
bool MakeBuffer(VkDeviceSize size, VkBufferUsageFlags usage, std::initializer_list<VkMemoryPropertyFlags> tries, VkBuffer* b, VkDeviceMemory* m,
                VkMemoryPropertyFlags* got)
{
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size;
    bi.usage = usage;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (g_fn.vkCreateBuffer(g_device, &bi, nullptr, b) != VK_SUCCESS)
        return false;
    VkMemoryRequirements req{};
    g_fn.vkGetBufferMemoryRequirements(g_device, *b, &req);
    int type = -1;
    for (VkMemoryPropertyFlags f : tries)
        if ((type = MemoryType(req.memoryTypeBits, f)) >= 0)
            break;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = static_cast<uint32_t>(type);
    if (type < 0 || g_fn.vkAllocateMemory(g_device, &ai, nullptr, m) != VK_SUCCESS)
    {
        g_fn.vkDestroyBuffer(g_device, *b, nullptr);
        *b = VK_NULL_HANDLE;
        return false;
    }
    if (g_fn.vkBindBufferMemory(g_device, *b, *m, 0) != VK_SUCCESS)
    {
        g_fn.vkDestroyBuffer(g_device, *b, nullptr);
        g_fn.vkFreeMemory(g_device, *m, nullptr);
        *b = VK_NULL_HANDLE;
        *m = VK_NULL_HANDLE;
        return false;
    }
    if (got)
        *got = TypeFlags(type);
    return true;
}

VkBufferView MakeView(VkBuffer b)
{
    VkBufferViewCreateInfo vi{VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO};
    vi.buffer = b;
    vi.format = VK_FORMAT_R32_UINT;
    vi.offset = 0;
    vi.range = VK_WHOLE_SIZE;
    VkBufferView v = VK_NULL_HANDLE;
    return g_fn.vkCreateBufferView(g_device, &vi, nullptr, &v) == VK_SUCCESS ? v : VK_NULL_HANDLE;
}

VkPipeline MakeCompute(const uint32_t* words, size_t bytes, const char* entry)
{
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = bytes;
    mi.pCode = words;
    VkShaderModule m = VK_NULL_HANDLE;
    if (g_fn.vkCreateShaderModule(g_device, &mi, nullptr, &m) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = m;
    ci.stage.pName = entry;
    ci.layout = g_res.layout;
    VkPipeline p = VK_NULL_HANDLE;
    if (g_fn.vkCreateComputePipelines(g_device, VK_NULL_HANDLE, 1, &ci, nullptr, &p) != VK_SUCCESS)
        p = VK_NULL_HANDLE;
    g_fn.vkDestroyShaderModule(g_device, m, nullptr);
    return p;
}

// Present thread, once: the layouts, the two compute pipelines, the pool, the aux (host-coherent) and readback (host-visible, cached if
// the device has it) buffers. Failure = the cut off for the session (one line).
bool EnsureRes()
{
    const int s = g_resState.load();
    if (s)
        return s > 0;
    auto fail = [](const char* why) {
        g_resWhy = why;
        g_resState.store(-1);
        BPVR_ERROR("nvg lens cut (Vulkan): our objects couldn't be made (%s) -- the lens cut stays off this session; \"NVG: hide the goggles "
                   "while night vision is on\" still stands in",
                   why);
        return false;
    };
    VkDescriptorSetLayoutBinding b[3] = {};
    for (uint32_t i = 0; i < 3; ++i)
    {
        b[i].binding = i;
        b[i].descriptorCount = 1;
        b[i].descriptorType = i < 2 ? VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dl.bindingCount = 3;
    dl.pBindings = b;
    if (g_fn.vkCreateDescriptorSetLayout(g_device, &dl, nullptr, &g_res.dsl) != VK_SUCCESS)
        return fail("vkCreateDescriptorSetLayout");
    VkPushConstantRange pc{VK_SHADER_STAGE_COMPUTE_BIT, 0, 32};
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &g_res.dsl;
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &pc;
    if (g_fn.vkCreatePipelineLayout(g_device, &pl, nullptr, &g_res.layout) != VK_SUCCESS)
        return fail("vkCreatePipelineLayout");
    g_res.slots = MakeCompute(g_nvgVkSlotsCs, sizeof(g_nvgVkSlotsCs), "SlotsCS");
    g_res.gather = MakeCompute(g_nvgVkGatherCs, sizeof(g_nvgVkGatherCs), "GatherCS");
    if (!g_res.slots || !g_res.gather)
        return fail("the slot pass / gather compute pipelines");
    VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, 1024}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 512}};
    VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dp.maxSets = 512;
    dp.poolSizeCount = 2;
    dp.pPoolSizes = sizes;
    if (g_fn.vkCreateDescriptorPool(g_device, &dp, nullptr, &g_res.pool) != VK_SUCCESS)
        return fail("vkCreateDescriptorPool");
    const VkMemoryPropertyFlags vis = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, coh = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                cached = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    VkMemoryPropertyFlags got = 0;
    if (!MakeBuffer(kAuxWords * 4ull, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, {vis | coh}, &g_res.aux, &g_res.auxMem, &got))
        return fail("the aux buffer (host-coherent)");
    void* p = nullptr;
    if (g_fn.vkMapMemory(g_device, g_res.auxMem, 0, VK_WHOLE_SIZE, 0, &p) != VK_SUCCESS || !p)
        return fail("mapping the aux buffer");
    g_res.auxMap = static_cast<uint32_t*>(p);
    memset(g_res.auxMap, 0, kAuxWords * 4ull);
    // (the readback is read by the CPU: HOST_CACHED -- write-combined memory reads at ~90 MB/s; the Vulkan port's scan lesson)
    if (!MakeBuffer(kReadWords * 4ull, VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT, {vis | coh | cached, vis | cached, vis | coh}, &g_res.read,
                    &g_res.readMem, &got))
        return fail("the learning's readback buffer");
    g_res.readCoherent = (got & coh) != 0;
    p = nullptr;
    if (g_fn.vkMapMemory(g_device, g_res.readMem, 0, VK_WHOLE_SIZE, 0, &p) != VK_SUCCESS || !p)
        return fail("mapping the readback buffer");
    g_res.readMap = static_cast<uint32_t*>(p);
    g_res.readView = MakeView(g_res.read);
    if (!g_res.readView)
        return fail("the readback's texel view");
    g_resState.store(1);
    BPVR_LOG("nvg lens cut (Vulkan): our objects made -- slot pass + gather compute, aux %u KB host-coherent, readback %u KB (%s)", kAuxWords / 256,
             kReadWords / 256, (got & cached) ? "host-cached" : "NOT host-cached: the learning's read is slow");
    return true;
}

// A descriptor set {game view, ours, aux} (under g_bufMutex: the pool is externally synchronised). Never updated after: no hazard with
// command buffers in flight.
VkDescriptorSet MakeSetLocked(VkBufferView game, VkBufferView ours)
{
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = g_res.pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &g_res.dsl;
    VkDescriptorSet s = VK_NULL_HANDLE;
    if (g_fn.vkAllocateDescriptorSets(g_device, &ai, &s) != VK_SUCCESS)
    {
        static int told = 0;
        if (told++ < 3)
            BPVR_ERROR("nvg lens cut (Vulkan): our descriptor pool is used up -- a buffer can't be read");
        return VK_NULL_HANDLE;
    }
    VkDescriptorBufferInfo aux{g_res.aux, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet w[3] = {};
    for (int i = 0; i < 3; ++i)
    {
        w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[i].dstSet = s;
        w[i].dstBinding = static_cast<uint32_t>(i);
        w[i].descriptorCount = 1;
        w[i].descriptorType = i < 2 ? VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    }
    w[0].pTexelBufferView = &game;
    w[1].pTexelBufferView = &ours;
    w[2].pBufferInfo = &aux;
    g_fn.vkUpdateDescriptorSets(g_device, 3, w, 0, nullptr);
    return s;
}

// The game buffer's own record, its view made at first need (under g_bufMutex). Null: not an args buffer we know, or no texel usage.
BufRec* GameViewLocked(uint64_t buffer)
{
    auto it = g_bufs.find(buffer);
    if (it == g_bufs.end())
        return nullptr;
    BufRec& r = it->second;
    if (!r.view && !r.viewFailed)
    {
        // (the culling shaders write the args as RWBuffer<uint> -- spvinfo: g_BatchRenderIndirect UniformConstant -- so STORAGE_TEXEL usage
        // is expected; checked, never assumed: our view on a buffer without it would be invalid)
        const bool texel = (r.usage & VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT) != 0;
        r.view = texel && r.size >= 20 && r.size / 4 <= (1ull << 27) ? MakeView(reinterpret_cast<VkBuffer>(buffer)) : VK_NULL_HANDLE;
        r.viewFailed = !r.view;
        static int told = 0;
        if (told++ < 16)
            BPVR_LOG("nvg lens cut (Vulkan): args buffer %llx (%llu B, usage 0x%X): %s", static_cast<unsigned long long>(buffer),
                     static_cast<unsigned long long>(r.size), r.usage,
                     r.view ? "our R32_UINT texel view made" : !texel ? "NO storage-texel usage -- it can't be read / cut" : "the view couldn't be made");
    }
    return r.view ? &r : nullptr;
}

// ==== THE MIRRORS (one per cut buffer: device-local, the game buffer's size, indirect + texel usage) ====
struct Mirror
{
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkBufferView view = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE; // {the game's view, the mirror's, aux}
    unsigned madeFrame = 0;
    uint32_t strideW = 0, phaseW = 0, stampW = 0; // (the slot layout it was made for; the stamps' first word)
    uint32_t slots = 0;
};
std::map<uint64_t, Mirror> g_mirrors; // (under g_mutex; present thread makes them)

// ==== THE RETIRED (destroyed 2 s after the last snapshot naming them: the builder thread) ====
struct Retired
{
    int kind = 0; // 0 pipeline, 1 buffer view, 2 buffer, 3 memory
    uint64_t handle = 0;
    unsigned long long at = 0;
};
std::deque<Retired> g_retired; // (under g_mutex)
void RetireLocked(int kind, uint64_t h)
{
    if (h)
        g_retired.push_back(Retired{kind, h, GetTickCount64()});
}

// ==== THE KILL TWINS (the learnt goggle pipelines, per eye) ====
struct Circ
{
    float c[4] = {};
    bool operator==(const Circ& o) const { return memcmp(c, o.c, sizeof(c)) == 0; }
};
struct TwinRec
{
    uint64_t kill[2] = {};
    Circ circle[2];
    unsigned tried[2] = {}; // the want generation last tried (a failure waits for a change)
    bool failed[2] = {};
};
std::unordered_map<uint64_t, TwinRec> g_twins; // game pipeline -> its twins (under g_mutex)
struct TwinWant
{
    std::vector<uint64_t> pipes;
    bool on[2] = {};
    Circ circle[2];
};
TwinWant g_twinWant;
unsigned g_twinGen = 1;
std::atomic<long long> g_twinsMade{0}, g_twinsFailed{0}, g_earlyStripped{0};
const char* g_twinWhy = "";
bool g_threadStarted = false;

VkPipeline MakeKillTwin(const Cand& c, const Circ& circ, const char** why)
{
    vknvg::spv::Circle circle;
    circle.cx = circ.c[0];
    circle.cy = circ.c[1];
    circle.r2 = circ.c[2];
    circle.invSx = circ.c[3];
    std::vector<uint32_t> patched;
    int early = 0;
    if (!c.vs || !spv::GoggleKill(c.fs ? &c.fs->w : nullptr, circle, &patched, &early, why))
    {
        if (!c.vs)
            *why = "no vertex words kept";
        return VK_NULL_HANDLE;
    }
    if (early)
        g_earlyStripped.fetch_add(1, std::memory_order_relaxed);
    const std::string entry = vknvg::spv::EntryName(patched);
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    VkShaderModule vsm = VK_NULL_HANDLE, fsm = VK_NULL_HANDLE;
    mi.codeSize = c.vs->w.size() * 4;
    mi.pCode = c.vs->w.data();
    if (g_fn.vkCreateShaderModule(c.device, &mi, nullptr, &vsm) != VK_SUCCESS)
    {
        *why = "the vertex module";
        return VK_NULL_HANDLE;
    }
    mi.codeSize = patched.size() * 4;
    mi.pCode = patched.data();
    if (g_fn.vkCreateShaderModule(c.device, &mi, nullptr, &fsm) != VK_SUCCESS)
    {
        g_fn.vkDestroyShaderModule(c.device, vsm, nullptr);
        *why = "the kill fragment module";
        return VK_NULL_HANDLE;
    }
    VkGraphicsPipelineCreateInfo ci = c.ci;
    std::vector<VkPipelineShaderStageCreateInfo> stages = c.stages;
    stages[c.vsStage].module = vsm;
    if (c.fsStage >= 0)
    {
        stages[c.fsStage].module = fsm;
        stages[c.fsStage].pName = entry.c_str();
    }
    else
    {
        // (a depth-only goggle pipeline: our kill shader added -- no colour attachment in its subpass, so no blend state is needed)
        VkPipelineShaderStageCreateInfo fs{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        fs.stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        fs.module = fsm;
        fs.pName = entry.c_str();
        stages.push_back(fs);
    }
    ci.stageCount = static_cast<uint32_t>(stages.size());
    ci.pStages = stages.data();
    VkPipeline out = VK_NULL_HANDLE;
    if (g_fn.vkCreateGraphicsPipelines(c.device, VK_NULL_HANDLE, 1, &ci, nullptr, &out) != VK_SUCCESS)
    {
        out = VK_NULL_HANDLE;
        *why = "vkCreateGraphicsPipelines";
    }
    g_fn.vkDestroyShaderModule(c.device, vsm, nullptr);
    g_fn.vkDestroyShaderModule(c.device, fsm, nullptr);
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
            switch (r.kind)
            {
            case 0: g_fn.vkDestroyPipeline(g_device, reinterpret_cast<VkPipeline>(r.handle), nullptr); break;
            case 1: g_fn.vkDestroyBufferView(g_device, reinterpret_cast<VkBufferView>(r.handle), nullptr); break;
            case 2: g_fn.vkDestroyBuffer(g_device, reinterpret_cast<VkBuffer>(r.handle), nullptr); break;
            default: g_fn.vkFreeMemory(g_device, reinterpret_cast<VkDeviceMemory>(r.handle), nullptr); break;
            }
            lock.lock();
        }
        for (int made = 0; made < 8; ++made)
        {
            // the next twin wanted: a goggle pipeline's eye whose twin is missing or for another circle, not tried for this generation
            uint64_t key = 0;
            int eye = -1;
            for (uint64_t p : g_twinWant.pipes)
            {
                TwinRec& t = g_twins[p];
                for (int e = 0; e < 2 && eye < 0; ++e)
                    if (g_twinWant.on[e] && t.tried[e] != g_twinGen && (!t.kill[e] || !(t.circle[e] == g_twinWant.circle[e])))
                        eye = e, key = p;
                if (eye >= 0)
                    break;
            }
            if (eye < 0)
                break;
            TwinRec& t = g_twins[key];
            t.tried[eye] = g_twinGen;
            auto cand = g_cands.find(key);
            if (cand == g_cands.end())
            {
                t.failed[eye] = true;
                continue;
            }
            const std::shared_ptr<Cand> c = cand->second;
            const Circ circ = g_twinWant.circle[eye];
            lock.unlock();
            const char* why = "";
            const VkPipeline twin = MakeKillTwin(*c, circ, &why);
            (twin ? g_twinsMade : g_twinsFailed).fetch_add(1, std::memory_order_relaxed);
            lock.lock();
            auto still = g_cands.find(key);
            if (!twin || still == g_cands.end() || still->second != c)
            {
                RetireLocked(0, H64(twin));
                if (!twin)
                {
                    g_twins[key].failed[eye] = true;
                    g_twinWhy = why;
                    static int lines = 0;
                    if (lines++ < 20)
                        BPVR_ERROR("nvg lens cut (Vulkan): goggle pipeline %llx's %s eye kill twin couldn't be made (%s) -- the goggles stay whole in "
                                   "its draws",
                                   static_cast<unsigned long long>(key), eye ? "right" : "left", why);
                }
                continue;
            }
            TwinRec& tr = g_twins[key];
            RetireLocked(0, tr.kill[eye]);
            tr.kill[eye] = H64(twin);
            tr.circle[eye] = circ;
            tr.failed[eye] = false;
            static int lines = 0;
            if (lines++ < 40)
                BPVR_LOG("nvg lens cut (Vulkan): goggle pipeline %llx (%s) -- the %s eye's kill twin: circle %.1f, %.1f r %.1f px", static_cast<unsigned long long>(key),
                         c->fsStage >= 0 ? "its fragment shader killed inside, early tests stripped" : "depth only: our kill shader added",
                         eye ? "right" : "left", circ.c[0], circ.c[1], std::sqrt(circ.c[2]));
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

// ==== THE SNAPSHOT (published at the present, latched per command buffer at its begin) ====
struct CutBuf
{
    uint64_t buffer = 0;
    VkBuffer mirror = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    uint32_t slots = 0, strideW = 0, phaseW = 0, stampW = 0;
    unsigned fillUntil = 0; // the mirror zero-filled in every slot pass while g_frameNo < this (no garbage args ever drawn)
};
constexpr int kMaxTwins = 64, kMaxParts = 32;
struct Snap
{
    bool active = false;
    int nCut = 0;
    CutBuf cut[2];
    uint32_t partsBase = 0, nParts = 0;
    int nDirect = 0;
    uint32_t direct[kMaxParts][2];
    int nTwins = 0;
    uint64_t twinGame[kMaxTwins];
    uint64_t twinKill[kMaxTwins][2];
    uint32_t eyeW = 0, eyeH = 0;
};
Snap g_snaps[kSnaps];
int g_snapNext = 0;
std::atomic<const Snap*> g_snap{nullptr};
std::atomic<bool> g_holes{false};

const uint64_t* KillFor(const Snap* s, uint64_t game)
{
    for (int i = 0; i < s->nTwins; ++i)
        if (s->twinGame[i] == game)
            return s->twinKill[i];
    return nullptr;
}

// ==== THE COMMAND BUFFER BEING RECORDED (per thread; a few open at once) ====
struct SetCall
{
    VkPipelineLayout layout = VK_NULL_HANDLE;
    uint32_t first = 0, n = 0, dn = 0;
    VkDescriptorSet sets[8] = {};
    uint32_t offs[16] = {};
};
struct LearnCall
{
    uint64_t buffer, offset, pipeline;
    uint32_t count, stride;
};
struct DirectRec
{
    uint32_t index, first;
    uint64_t pipeline;
};
struct CbState
{
    uint64_t cb = 0;
    std::atomic<unsigned> began{0}; // (read by another thread's reclaim: atomic; set again at its release, so a fresh claim never looks old)
    uint32_t seq = 0; // (this recording's stamp: SlotsCS keeps a 0-instance slot's mirror only when this recording moved it)
    unsigned learnRun = 0;
    const Snap* snap = nullptr;
    int learnFrame = -1;
    bool inPass = false, eyePass = false;
    uint64_t gfxGame = 0, gfxBound = 0, cmpBound = 0;
    bool cmpCulling = false, dirty = false, slotDone = false;
    bool noCompute = false; // (a compute bind we couldn't record for replay: no more compute of ours in this command buffer)
    DWORD beganOn = 0;      // (the thread that began it: an end on another one counted -- the flicker's evidence)
    std::vector<SetCall> sets;
    std::vector<LearnCall> calls;
    std::vector<DirectRec> directs;
};
// THE TRACKED COMMAND BUFFERS (2026-12-31, the flicker; vknvgcut.h detail::g_cbKey): one table for the process. A buffer's state is
// touched only by the thread recording it (Vulkan's external synchronisation), so the states need no lock -- only the keys are atomic.
CbState g_states[detail::kCbTable];
std::atomic<int> g_learnRec{-1}; // the learn frame the command buffers begun now belong to (-1 none)
std::atomic<uint32_t> g_cbSeq{0};    // (each tracked recording's stamp)
std::atomic<unsigned> g_learnRun{0}; // (each learning's number: a late recording of an older run writes nothing)
bool g_learnOpen = false;            // (under g_learnMutex: the slot tables may be written)
std::atomic<long long> g_cbBegun{0}, g_cbEnded{0}, g_cbEndedElsewhere{0}, g_cbTableFull{0}, g_cbReclaimed{0}, g_cbSlowHits{0}, g_cbMisses{0},
    g_untrackedCut{0};

size_t CbHash(uint64_t c) { return static_cast<size_t>(((c >> 4) * 0x9E3779B97F4A7C15ull) >> 55) & (detail::kCbTable - 1); }

int FindCb(uint64_t c)
{
    for (size_t n = 0, i = CbHash(c); n < static_cast<size_t>(detail::kCbTable); ++n, i = (i + 1) & (detail::kCbTable - 1))
        if (detail::g_cbKey[i].load(std::memory_order_acquire) == c)
            return static_cast<int>(i);
    return -1;
}

CbState& Cur() { return g_states[detail::t_idx]; }

void Release(int i)
{
    const uint64_t c = g_states[i].cb;
    if (!c)
        return;
    if (detail::t_cb == c)
    {
        detail::t_cb = 0;
        detail::t_idx = -1;
    }
    g_states[i].cb = 0;
    g_states[i].snap = nullptr;
    g_states[i].began.store(g_frameNo.load(std::memory_order_relaxed), std::memory_order_relaxed); // (the next claim's first instant looks new)
    detail::g_cbKey[i].store(0, std::memory_order_release);
    detail::g_cbOpen.fetch_sub(1, std::memory_order_relaxed);
}

const VkPipelineStageFlags kComputeish = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;

void Barrier(VkCommandBuffer cb, VkPipelineStageFlags src, VkAccessFlags srcA, VkPipelineStageFlags dst, VkAccessFlags dstA)
{
    VkMemoryBarrier m{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    m.srcAccessMask = srcA;
    m.dstAccessMask = dstA;
    g_fn.vkCmdPipelineBarrier(cb, src, dst, 0, 1, &m, 0, nullptr, 0, nullptr);
}

// The game's compute state back after ours: its pipeline (the handle vkcore actually bound) and its descriptor-set binds, replayed in order.
void RestoreCompute(VkCommandBuffer cb, const CbState& s)
{
    if (s.cmpBound)
        g_fn.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, reinterpret_cast<VkPipeline>(s.cmpBound));
    for (const SetCall& c : s.sets)
        g_fn.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c.layout, c.first, c.n, c.sets, c.dn, c.dn ? c.offs : nullptr);
}

// THE SLOT PASS (before the real vkCmdBeginRenderPass; outside any render pass): every cut buffer's goggle slots into its mirror.
void SlotPass(VkCommandBuffer cb, CbState& s)
{
    const Snap* sn = s.snap;
    int live = 0;
    for (int k = 0; k < sn->nCut; ++k)
        live += sn->cut[k].buffer == g_cutLive[k].load(std::memory_order_relaxed);
    if (!live)
        return;
    const unsigned frame = g_frameNo.load(std::memory_order_relaxed);
    // the culling's writes (and earlier indirect reads of both buffers) before ours
    Barrier(cb, kComputeish, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    bool filled = false;
    for (int k = 0; k < sn->nCut; ++k)
        if (sn->cut[k].buffer == g_cutLive[k].load(std::memory_order_relaxed) && frame < sn->cut[k].fillUntil)
        {
            g_fn.vkCmdFillBuffer(cb, sn->cut[k].mirror, 0, VK_WHOLE_SIZE, 0);
            filled = true;
        }
    if (filled)
    {
        g_fills.fetch_add(1, std::memory_order_relaxed);
        Barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    }
    g_fn.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_res.slots);
    for (int k = 0; k < sn->nCut; ++k)
    {
        const CutBuf& c = sn->cut[k];
        if (c.buffer != g_cutLive[k].load(std::memory_order_relaxed))
            continue;
        g_fn.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_res.layout, 0, 1, &c.set, 0, nullptr);
        const uint32_t push[8] = {c.slots, sn->nParts, sn->partsBase, c.strideW, c.phaseW, kCounter, c.stampW, s.seq};
        g_fn.vkCmdPushConstants(cb, g_res.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), push);
        g_fn.vkCmdDispatch(cb, (c.slots + 63) / 64, 1, 1);
    }
    // ours before the draws' indirect reads, the game's later culling / copies
    Barrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
            VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT |
                VK_ACCESS_TRANSFER_WRITE_BIT);
    RestoreCompute(cb, s);
    s.slotDone = true;
    g_slotPasses.fetch_add(1, std::memory_order_relaxed);
}

// ==== THE LEARNING (present thread state; recording threads fill the frame's slots) ====
struct LearnSlot
{
    uint64_t buffer = 0, pipeline = 0, callOffset = 0;
    uint32_t stride = 0;
};
std::vector<LearnSlot> g_slotInfo[kLearnFrames]; // (sized kCap at the start; distinct indices written lock-free)
std::atomic<uint32_t> g_learnUsed[kLearnFrames];
std::mutex g_learnMutex; // (leaf) the direct draws
std::vector<DirectRec> g_direct[kLearnFrames];
std::atomic<long long> g_directSeen[kLearnFrames];

// After an eye pass (learning): its direct draws kept; its indirect draws' slots gathered into the readback by our compute.
void LearnFlush(VkCommandBuffer cb, CbState& s)
{
    const int f = s.learnFrame;
    if (f < 0 || f >= static_cast<int>(kLearnFrames))
        return;
    if (!s.directs.empty())
    {
        std::lock_guard<std::mutex> lock(g_learnMutex);
        if (g_learnOpen && s.learnRun == g_learnRun.load(std::memory_order_relaxed) && g_direct[f].size() < 65536)
            g_direct[f].insert(g_direct[f].end(), s.directs.begin(), s.directs.end());
        g_directSeen[f].fetch_add(static_cast<long long>(s.directs.size()), std::memory_order_relaxed);
        s.directs.clear();
    }
    if (s.calls.empty() || !g_res.readMap)
        return;
    // per source buffer: its gather set, its slots' places in this frame's readback, its list in aux
    struct Batch
    {
        VkDescriptorSet set;
        uint32_t base, n;
    };
    std::vector<Batch> batches;
    std::vector<uint64_t> done;
    for (const LearnCall& c0 : s.calls)
    {
        if (std::find(done.begin(), done.end(), c0.buffer) != done.end())
            continue;
        done.push_back(c0.buffer);
        VkDescriptorSet set = VK_NULL_HANDLE;
        {
            std::lock_guard<std::mutex> lock(g_bufMutex);
            if (BufRec* r = GameViewLocked(c0.buffer))
            {
                if (!r->gather)
                    r->gather = MakeSetLocked(r->view, g_res.readView);
                set = r->gather;
            }
        }
        uint32_t n = 0;
        for (const LearnCall& c : s.calls)
            if (c.buffer == c0.buffer)
                n += c.count;
        if (!set || !n)
        {
            g_gatherSkipped.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        // (under g_learnMutex: the analysis frees the slot tables under it -- a late recording of an older run writes nothing)
        std::lock_guard<std::mutex> lock(g_learnMutex);
        if (!g_learnOpen || s.learnRun != g_learnRun.load(std::memory_order_relaxed))
            break;
        uint32_t base = g_learnUsed[f].fetch_add(n, std::memory_order_relaxed);
        if (base >= kCap)
        {
            g_learnOverflow.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        n = (std::min)(n, kCap - base);
        uint32_t i = 0;
        for (const LearnCall& c : s.calls)
        {
            if (c.buffer != c0.buffer)
                continue;
            for (uint32_t d = 0; d < c.count && i < n; ++d, ++i)
            {
                const uint64_t off = c.offset + static_cast<uint64_t>(d) * c.stride;
                g_res.auxMap[kListBase + f * kCap + base + i] = static_cast<uint32_t>(off / 4);
                LearnSlot& ls = g_slotInfo[f][base + i];
                ls.buffer = c.buffer;
                ls.pipeline = c.pipeline;
                ls.callOffset = c.offset;
                ls.stride = c.stride;
            }
        }
        batches.push_back(Batch{set, base, n});
    }
    s.calls.clear();
    if (batches.empty())
        return;
    Barrier(cb, kComputeish, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    g_fn.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_res.gather);
    for (const Batch& b : batches)
    {
        g_fn.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_res.layout, 0, 1, &b.set, 0, nullptr);
        const uint32_t push[8] = {b.n, kListBase + f * kCap + b.base, f * kCap + b.base, 0, 0, 0, 0, 0};
        g_fn.vkCmdPushConstants(cb, g_res.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), push);
        g_fn.vkCmdDispatch(cb, (b.n + 63) / 64, 1, 1);
        g_gathers.fetch_add(1, std::memory_order_relaxed);
    }
    // (our reads of the game's buffers before its next culling writes; our readback writes made available to the host)
    Barrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
            VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_ACCESS_HOST_READ_BIT);
    RestoreCompute(cb, s);
}

struct Learnt
{
    std::vector<std::array<uint32_t, 2>> parts, direct;
    uint64_t buf[2] = {};
    uint32_t strideW[2] = {}, phaseW[2] = {};
    std::vector<uint64_t> pipes;
};
std::map<unsigned long long, Learnt> g_learnt; // (present thread)
std::set<unsigned long long> g_relearn;
std::atomic<unsigned long long> g_learnAt{0};
std::atomic<bool> g_learnForced{false};
int g_learnFrame = -1, g_learnWait = 0;
unsigned long long g_learnKey = 0;
std::atomic<long long> g_learnAsks{0};

// The 19 frames read back and voted (DX11 LearnAnalyse's thresholds); a known NVG's parts / buffers / pipelines.
void LearnAnalyse()
{
    {
        std::lock_guard<std::mutex> lock(g_learnMutex);
        g_learnOpen = false; // (no recording writes the tables from here on)
    }
    if (!g_res.readCoherent)
    {
        VkMappedMemoryRange r{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
        r.memory = g_res.readMem;
        r.size = VK_WHOLE_SIZE;
        g_fn.vkInvalidateMappedMemoryRanges(g_device, 1, &r);
    }
    using Part = std::array<uint32_t, 2>;
    std::set<Part> parts[kLearnFrames], dparts[kLearnFrames];
    std::map<Part, std::map<uint64_t, int>> srcOf;
    std::map<Part, std::set<uint64_t>> pipesOf, dpipesOf;
    std::map<uint64_t, std::set<std::pair<uint32_t, uint32_t>>> layoutOf; // buffer -> (stride, offset % stride) over its calls
    std::string counts, dcounts;
    long long unwritten = 0;
    for (uint32_t f = 0; f < kLearnFrames; ++f)
    {
        const uint32_t n = (std::min)(g_learnUsed[f].load(), kCap);
        for (uint32_t i = 0; i < n; ++i)
        {
            const uint32_t* a = g_res.readMap + static_cast<size_t>(f * kCap + i) * 5;
            const LearnSlot& ls = g_slotInfo[f][i];
            if (ls.stride)
                layoutOf[ls.buffer].insert({ls.stride, static_cast<uint32_t>(ls.callOffset % ls.stride)});
            if (a[0] == 0xFFFFFFFFu)
            {
                ++unwritten; // (its command buffer never ran, or not yet)
                continue;
            }
            if (!a[0] || !a[1])
                continue;
            const Part p{a[0], a[2]};
            parts[f].insert(p);
            ++srcOf[p][ls.buffer];
            pipesOf[p].insert(ls.pipeline);
        }
        {
            std::lock_guard<std::mutex> lock(g_learnMutex);
            for (const DirectRec& d : g_direct[f])
            {
                const Part p{d.index, d.first};
                dparts[f].insert(p);
                dpipesOf[p].insert(d.pipeline);
            }
        }
        counts += std::to_string(parts[f].size()) + (f + 1 < kLearnFrames ? "," : "");
        dcounts += std::to_string(dparts[f].size()) + (f + 1 < kLearnFrames ? "," : "");
    }
    auto vote = [](const std::set<Part>* per, std::vector<Part>* out) {
        std::map<Part, std::array<int, 3>> votes;
        for (int f : {0, 1, 2, 3, 4})
            for (const Part& p : per[f])
                ++votes[p][0];
        for (int f : {7, 8, 9, 10, 11, 12})
            for (const Part& p : per[f])
                ++votes[p][1];
        for (int f : {15, 16, 17, 18})
            for (const Part& p : per[f])
                ++votes[p][2];
        for (const auto& kv : votes)
            if (kv.second[0] >= 4 && kv.second[2] >= 3 && kv.second[1] <= 1)
                out->push_back(kv.first);
    };
    Learnt l;
    vote(parts, &l.parts);
    vote(dparts, &l.direct);
    std::map<uint64_t, int> srcVotes;
    std::set<uint64_t> pipes;
    for (const Part& p : l.parts)
    {
        for (const auto& s : srcOf[p])
            srcVotes[s.first] += s.second;
        pipes.insert(pipesOf[p].begin(), pipesOf[p].end());
    }
    for (const Part& p : l.direct)
        pipes.insert(dpipesOf[p].begin(), dpipesOf[p].end());
    pipes.erase(0);
    l.pipes.assign(pipes.begin(), pipes.end());
    std::string bufs;
    for (int k = 0; k < 2; ++k)
    {
        int most = 0;
        for (const auto& kv : srcVotes)
            if (kv.second > most && kv.first != l.buf[0])
                most = kv.second, l.buf[k] = kv.first;
        if (!l.buf[k])
            continue;
        // one stride and phase over every call on it (the slot pass walks its slots from the phase), texel usage
        const auto& lay = layoutOf[l.buf[k]];
        bool usable = false;
        {
            std::lock_guard<std::mutex> lock(g_bufMutex);
            usable = GameViewLocked(l.buf[k]) != nullptr;
        }
        const bool one = lay.size() == 1 && lay.begin()->first >= 20 && lay.begin()->first % 4 == 0 && lay.begin()->second % 4 == 0;
        char b[200];
        snprintf(b, sizeof(b), " %llx (%d votes; %s)", static_cast<unsigned long long>(l.buf[k]), most,
                 !usable ? "NOT usable: no storage-texel view -- its goggle draws stay whole"
                 : !one  ? "NOT usable: its draws use more than one stride / phase -- its goggle draws stay whole"
                         : "cut");
        bufs += b;
        if (usable && one)
        {
            l.strideW[k] = lay.begin()->first / 4;
            l.phaseW[k] = lay.begin()->second / 4;
        }
        else
            l.buf[k] = 0;
    }
    if (!l.buf[0] && l.buf[1])
    {
        std::swap(l.buf[0], l.buf[1]);
        std::swap(l.strideW[0], l.strideW[1]);
        std::swap(l.phaseW[0], l.phaseW[1]);
    }
    std::string list, dlist;
    for (const Part& p : l.parts)
        list += " " + std::to_string(p[0]) + "/" + std::to_string(p[1]);
    for (const Part& p : l.direct)
        dlist += " " + std::to_string(p[0]) + "/" + std::to_string(p[1]);
    std::string used;
    for (uint32_t f = 0; f < kLearnFrames; ++f)
        used += std::to_string((std::min)(g_learnUsed[f].load(), kCap)) + (f + 1 < kLearnFrames ? "," : "");
    BPVR_LOG("nvg learn (Vulkan): model %016llX: %zu indirect part(s) [%s], %zu direct part(s) [%s]; args slots read per frame %s (%lld not "
             "written); parts per frame indirect %s / direct %s; args buffers:%s; %zu goggle pipeline(s)",
             g_learnKey, l.parts.size(), list.c_str(), l.direct.size(), dlist.c_str(), used.c_str(), unwritten, counts.c_str(), dcounts.c_str(),
             bufs.empty() ? " none" : bufs.c_str(), l.pipes.size());
    for (int f = 0; f < static_cast<int>(kLearnFrames); ++f)
    {
        g_slotInfo[f].clear();
        g_slotInfo[f].shrink_to_fit();
        std::lock_guard<std::mutex> lock(g_learnMutex);
        g_direct[f].clear();
        g_direct[f].shrink_to_fit();
    }
    const size_t total = l.parts.size() + l.direct.size();
    if (!total || total > 48 || l.parts.size() > kMaxParts || l.direct.size() > kMaxParts || (l.parts.size() && !l.buf[0] && l.direct.empty()))
    {
        const char* why = !total ? "nothing learnt" : total > 48 || l.parts.size() > kMaxParts || l.direct.size() > kMaxParts ? "too many parts" : "its args buffer can't be cut";
        snprintf(settings::gNvgLearnNote, sizeof(settings::gNvgLearnNote), "%s (%zu parts): look at the lowered NVG and try again", why, total);
        BPVR_LOG("nvg learn (Vulkan): %s -- the lens cut stays off for this NVG (the hide stands in); the next d-pad press tries again", why);
        return;
    }
    g_learnt[g_learnKey] = l;
    g_relearn.erase(g_learnKey);
    settings::NoteNvgLearnt(g_learnKey); // (NVG PROFILES: a known NVG now, as culltrace.cpp does)
    snprintf(settings::gNvgLearnNote, sizeof(settings::gNvgLearnNote), "learnt %zu parts of this NVG", total);
}

// The learning's frame steps (DX11 culltrace LearnFrame): start, the blink, the read 10 presents after the last frame.
void LearnStep(unsigned long long now, bool canRun)
{
    const unsigned long long key = settings::gNvgModelKey;
    if (settings::ConsumeNvgLearnButton())
    {
        g_learnForced.store(true);
        g_learnAt.store(now);
    }
    if (g_learnFrame < 0)
    {
        const unsigned long long at = g_learnAt.load();
        if (!at || now < at)
            return;
        g_learnAt.store(0);
        const bool forced = g_learnForced.exchange(false);
        if (settings::gNvgAddedCount <= 0 || !key)
        {
            if (forced)
                snprintf(settings::gNvgLearnNote, sizeof(settings::gNvgLearnNote), "no NVG known: take it off and on in the menu first");
            return;
        }
        if (!forced && (!settings::kNvgLearn || (g_learnt.count(key) && !g_relearn.count(key))))
            return;
        if (!canRun)
        {
            snprintf(settings::gNvgLearnNote, sizeof(settings::gNvgLearnNote), "can't learn: %s", g_resState.load() < 0 ? g_resWhy : "the lens cut isn't available (log)");
            BPVR_LOG("nvg learn (Vulkan): asked, but the lens cut can't run this session (%s)", g_resState.load() < 0 ? g_resWhy : g_missing[0] ? g_missing : "not ready");
            return;
        }
        {
            std::lock_guard<std::mutex> lock(g_learnMutex);
            g_learnRun.fetch_add(1);
            g_learnOpen = true;
            for (uint32_t f = 0; f < kLearnFrames; ++f)
            {
                g_slotInfo[f].assign(kCap, LearnSlot{});
                g_learnUsed[f].store(0);
                g_directSeen[f].store(0);
                g_direct[f].clear();
            }
        }
        memset(g_res.readMap, 0xFF, kReadWords * 4ull); // (0xFFFFFFFF = a slot not written: its command buffer never ran)
        if (!g_res.readCoherent) // (cached but not coherent: the marks written back before any gather can land)
        {
            VkMappedMemoryRange r{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
            r.memory = g_res.readMem;
            r.size = VK_WHOLE_SIZE;
            g_fn.vkFlushMappedMemoryRanges(g_device, 1, &r);
        }
        g_learnKey = key;
        g_learnFrame = 0;
        g_learnRec.store(0);
        settings::gNvgLearning = true;
        snprintf(settings::gNvgLearnNote, sizeof(settings::gNvgLearnNote), "learning (the goggles blink)...");
        BPVR_LOG("nvg learn (Vulkan): started (model %016llX%s)", key, forced ? ", from the button" : ", after the d-pad");
        return;
    }
    if (g_learnFrame < static_cast<int>(kLearnFrames))
    {
        if (g_learnFrame == 4)
            settings::gNvgForceHide = true;
        if (g_learnFrame == 12)
            settings::gNvgForceHide = false;
        ++g_learnFrame;
        g_learnRec.store(g_learnFrame < static_cast<int>(kLearnFrames) ? g_learnFrame : -1);
        g_learnWait = 10; // (no fence waits: the frames recorded are long on the GPU by then)
        return;
    }
    if (g_learnWait > 0)
    {
        --g_learnWait;
        return;
    }
    settings::gNvgForceHide = false;
    LearnAnalyse();
    g_learnFrame = -1;
    settings::gNvgLearning = false;
}

// ==== the per-frame publish ====
unsigned long long g_publishedSig = 0;

} // namespace

// ==== vkcore.cpp / vkhost.cpp call-outs ====

bool detail::SwitchTo(uint64_t cb)
{
    const uint32_t claims = g_cbClaims.load(std::memory_order_acquire); // (read before the probe: a claim during it voids the cached answer)
    const int i = FindCb(cb);
    if (i < 0)
    {
        g_cbMisses.fetch_add(1, std::memory_order_relaxed);
        t_miss = cb;
        t_missAt = claims;
        return false;
    }
    g_cbSlowHits.fetch_add(1, std::memory_order_relaxed);
    t_idx = i;
    t_cb = cb;
    return true;
}

void NoteUntrackedIndirect(VkBuffer buffer)
{
    const uint64_t b = H64(buffer);
    if (b && (b == g_cutLive[0].load(std::memory_order_relaxed) || b == g_cutLive[1].load(std::memory_order_relaxed)))
        g_untrackedCut.fetch_add(1, std::memory_order_relaxed);
}

void SetReady(bool ready, const char* missing)
{
    snprintf(g_missing, sizeof(g_missing), "%s", missing ? missing : "");
    g_ready.store(ready, std::memory_order_relaxed);
}

void NoteFrameSize(uint32_t width, uint32_t height)
{
    g_frameW.store(width, std::memory_order_relaxed);
    g_frameH.store(height, std::memory_order_relaxed);
}

void NoteModule(const VkShaderModuleCreateInfo* ci, VkShaderModule module)
{
    if (!ci || !ci->pCode || ci->codeSize < 20 || (ci->codeSize & 3) || !module || !g_ready.load(std::memory_order_relaxed))
        return;
    const size_t n = ci->codeSize / 4;
    const uint32_t model = spv::ExecutionModel(ci->pCode, n);
    if (model != 0 && model != 4) // (vertex / fragment only)
        return;
    const uint64_t h = HashWords(ci->pCode, n);
    std::lock_guard<std::mutex> lock(g_modMutex);
    std::shared_ptr<Words> w;
    auto it = g_byHash.find(h);
    if (it != g_byHash.end())
    {
        w = it->second.lock();
        if (w && (w->w.size() != n || memcmp(w->w.data(), ci->pCode, ci->codeSize) != 0))
            w.reset();
    }
    if (w)
        g_modulesShared.fetch_add(1, std::memory_order_relaxed);
    else
    {
        if (g_wordBytes.load(std::memory_order_relaxed) + static_cast<long long>(ci->codeSize) > kWordCap)
        {
            static bool told = false;
            if (!told)
            {
                told = true;
                BPVR_ERROR("nvg lens cut (Vulkan): %lld MB of shader words kept -- no more (pipelines made from here on can't get kill twins)",
                           kWordCap >> 20);
            }
            return;
        }
        w = std::make_shared<Words>();
        w->w.assign(ci->pCode, ci->pCode + n);
        w->model = model;
        g_wordBytes.fetch_add(static_cast<long long>(ci->codeSize), std::memory_order_relaxed);
        g_byHash[h] = w;
        g_modulesKept.fetch_add(1, std::memory_order_relaxed);
        if (g_byHash.size() > 2 * g_modules.size() + 4096) // (the hash index swept of words nobody holds)
            for (auto i = g_byHash.begin(); i != g_byHash.end();)
                i = i->second.expired() ? g_byHash.erase(i) : std::next(i);
    }
    g_modules[H64(module)] = std::move(w);
}

void ForgetModule(VkShaderModule module)
{
    if (!module)
        return;
    std::lock_guard<std::mutex> lock(g_modMutex);
    g_modules.erase(H64(module));
}

void NotePipeline(VkDevice device, const VkGraphicsPipelineCreateInfo& ci, VkPipeline pipeline)
{
    if (!pipeline || !ci.pStages || !g_ready.load(std::memory_order_relaxed))
        return;
    std::shared_ptr<Words> vs, fs;
    {
        std::lock_guard<std::mutex> lock(g_modMutex);
        for (uint32_t s = 0; s < ci.stageCount; ++s)
        {
            auto it = g_modules.find(H64(ci.pStages[s].module));
            if (it == g_modules.end())
                continue;
            if (ci.pStages[s].stage == VK_SHADER_STAGE_VERTEX_BIT && it->second->model == 0)
                vs = it->second;
            else if (ci.pStages[s].stage == VK_SHADER_STAGE_FRAGMENT_BIT && it->second->model == 4)
                fs = it->second;
        }
    }
    bool hasFs = false;
    for (uint32_t s = 0; s < ci.stageCount; ++s)
        hasFs |= ci.pStages[s].stage == VK_SHADER_STAGE_FRAGMENT_BIT;
    if (!vs || (hasFs && !fs))
    {
        g_candsNoWords.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    std::shared_ptr<Cand> c = CopyCand(device, ci);
    if (!c)
    {
        g_candsSkipped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    c->vs = std::move(vs);
    c->fs = std::move(fs);
    std::lock_guard<std::mutex> lock(g_mutex);
    g_cands[H64(pipeline)] = std::move(c);
    g_candsNoted.fetch_add(1, std::memory_order_relaxed);
}

void NoteCulling(VkPipeline pipeline)
{
    if (!pipeline)
        return;
    std::lock_guard<std::mutex> lock(g_bufMutex);
    const int n = g_cullCount.load();
    if (n >= kCullMax)
        return;
    g_cull[n].store(H64(pipeline), std::memory_order_relaxed);
    g_cullCount.store(n + 1, std::memory_order_release);
}

void ForgetPipeline(VkPipeline pipeline)
{
    if (!pipeline)
        return;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto t = g_twins.find(H64(pipeline));
    if (t != g_twins.end())
    {
        RetireLocked(0, t->second.kill[0]);
        RetireLocked(0, t->second.kill[1]);
        g_twins.erase(t);
    }
    g_cands.erase(H64(pipeline));
}

void NoteBuffer(VkBuffer buffer, const VkBufferCreateInfo* ci)
{
    if (!buffer || !ci || !(ci->usage & VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT))
        return;
    std::lock_guard<std::mutex> lock(g_bufMutex);
    BufRec& r = g_bufs[H64(buffer)];
    r = BufRec{};
    r.size = ci->size;
    r.usage = ci->usage;
    g_bufsNoted.fetch_add(1, std::memory_order_relaxed);
}

void ForgetBuffer(VkBuffer buffer)
{
    if (!buffer)
        return;
    const uint64_t b = H64(buffer);
    VkBufferView view = VK_NULL_HANDLE;
    {
        std::lock_guard<std::mutex> lock(g_bufMutex);
        auto it = g_bufs.find(b);
        if (it == g_bufs.end())
            return;
        view = it->second.view;
        g_bufs.erase(it);
    }
    for (auto& c : g_cutLive)
    {
        uint64_t expected = b;
        c.compare_exchange_strong(expected, 0); // (no slot pass / mirror draw on it from now on)
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    RetireLocked(1, H64(view));
    auto m = g_mirrors.find(b);
    if (m != g_mirrors.end())
    {
        RetireLocked(1, H64(m->second.view));
        RetireLocked(2, H64(m->second.buffer));
        RetireLocked(3, H64(m->second.memory));
        g_mirrors.erase(m);
    }
}

void OnBeginCommandBuffer(VkCommandBuffer cb)
{
    const bool engaged = detail::g_engaged.load(std::memory_order_relaxed);
    if (!engaged && detail::g_cbOpen.load(std::memory_order_relaxed) <= 0)
        return;
    const uint64_t c = H64(cb);
    if (!c)
        return;
    if (detail::g_cbOpen.load(std::memory_order_relaxed) > 0)
    {
        const int old = FindCb(c);
        if (old >= 0)
            Release(old); // (a new recording of it -- vkBeginCommandBuffer resets it: whatever it had is over)
    }
    if (!engaged)
        return;
    const Snap* snap = g_snap.load(std::memory_order_acquire);
    const int learn = g_learnRec.load(std::memory_order_relaxed);
    if ((!snap || !snap->active) && learn < 0)
        return;
    const unsigned now = g_frameNo.load(std::memory_order_relaxed);
    int i = -1;
    for (int pass = 0; pass < 2 && i < 0; ++pass)
        for (size_t n = 0, k = CbHash(c); n < static_cast<size_t>(detail::kCbTable); ++n, k = (k + 1) & (detail::kCbTable - 1))
        {
            uint64_t cur = detail::g_cbKey[k].load(std::memory_order_acquire);
            // (2nd pass: an entry begun 240+ presents ago was reset / freed without vkEndCommandBuffer -- nobody records it any more)
            // (taken over through a reserved key 1, so no other claimer can slip in between)
            const unsigned b = g_states[k].began.load(std::memory_order_relaxed);
            if (pass == 1 && cur > 1 && b && now - b > 240 && detail::g_cbKey[k].compare_exchange_strong(cur, 1)) // (b 0: never released --
                                                                                                                // possibly being set up)
            {
                g_states[k].cb = 0;
                detail::g_cbOpen.fetch_sub(1, std::memory_order_relaxed);
                g_cbReclaimed.fetch_add(1, std::memory_order_relaxed);
                detail::g_cbKey[k].store(c, std::memory_order_release);
                i = static_cast<int>(k);
                break;
            }
            uint64_t expected = 0;
            if (!cur && detail::g_cbKey[k].compare_exchange_strong(expected, c))
            {
                i = static_cast<int>(k);
                break;
            }
        }
    if (i < 0)
    {
        // (the table full: this buffer isn't tracked -- its own culling feeds its own draws, the goggles whole there; never a live one
        // pushed out)
        g_cbTableFull.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    detail::g_cbOpen.fetch_add(1, std::memory_order_relaxed);
    detail::g_cbClaims.fetch_add(1, std::memory_order_release); // (every thread's cached "not tracked" answer void)
    g_cbBegun.fetch_add(1, std::memory_order_relaxed);
    CbState& s = g_states[i];
    s.beganOn = GetCurrentThreadId();
    s.cb = c;
    s.began.store(g_frameNo.load(std::memory_order_relaxed), std::memory_order_relaxed);
    s.seq = g_cbSeq.fetch_add(1, std::memory_order_relaxed) + 1;
    s.learnRun = g_learnRun.load(std::memory_order_relaxed);
    s.snap = snap && snap->active ? snap : nullptr;
    s.learnFrame = s.snap ? -1 : learn; // (never both: learning has the cut off)
    s.inPass = s.eyePass = false;
    s.gfxGame = s.gfxBound = s.cmpBound = 0;
    s.cmpCulling = s.dirty = s.slotDone = s.noCompute = false;
    s.sets.clear();
    s.calls.clear();
    s.directs.clear();
    detail::t_cb = c;
    detail::t_idx = i;
}

void OnEndCommandBuffer(VkCommandBuffer cb)
{
    if (!Tracked(cb))
        return;
    g_cbEnded.fetch_add(1, std::memory_order_relaxed);
    if (Cur().beganOn != GetCurrentThreadId())
        g_cbEndedElsewhere.fetch_add(1, std::memory_order_relaxed);
    Release(detail::t_idx);
}

void BeforeBeginRenderPass(VkCommandBuffer cb, const VkRenderPassBeginInfo* bi)
{
    CbState& s = Cur();
    const uint32_t W = g_frameW.load(std::memory_order_relaxed), H = g_frameH.load(std::memory_order_relaxed);
    // AN EYE PASS: the render area exactly the eye image (census 2: render areas don't follow the attachments -- 2900x3104 over a 128x128
    // depth target -- so this is the test; a kill twin in a smaller target never reaches its circle anyway; shadow maps differ in size)
    s.eyePass = bi && W >= 512 && H >= 512 && bi->renderArea.offset.x == 0 && bi->renderArea.offset.y == 0 && bi->renderArea.extent.width == W &&
                bi->renderArea.extent.height == H;
    s.inPass = true;
    s.calls.clear();
    s.directs.clear();
    if (s.snap && s.dirty && s.snap->nCut && !s.noCompute)
    {
        SlotPass(cb, s);
        s.dirty = false;
    }
}

void AfterEndRenderPass(VkCommandBuffer cb)
{
    CbState& s = Cur();
    if (s.learnFrame >= 0 && s.inPass && s.eyePass && (!s.calls.empty() || !s.directs.empty()))
        LearnFlush(cb, s);
    s.inPass = s.eyePass = false;
}

void OnBindPipeline(VkCommandBuffer, VkPipelineBindPoint bp, VkPipeline game, VkPipeline bound)
{
    CbState& s = Cur();
    if (bp == VK_PIPELINE_BIND_POINT_GRAPHICS)
    {
        s.gfxGame = H64(game);
        s.gfxBound = H64(bound);
    }
    else if (bp == VK_PIPELINE_BIND_POINT_COMPUTE)
    {
        s.cmpBound = H64(bound);
        s.cmpCulling = IsCulling(H64(game));
    }
}

void OnBindComputeSets(VkCommandBuffer, VkPipelineLayout layout, uint32_t first, uint32_t n, const VkDescriptorSet* sets, uint32_t dn,
                       const uint32_t* doffs)
{
    CbState& s = Cur();
    if (!n || !sets || n > 8 || dn > 16)
    {
        // (can't be replayed: our compute would leave its sets off -- so none of ours in this command buffer from now on: no slot pass
        // -- its later culled goggles are then drawn by the game, the mirror's on top: no hole, nothing lost -- and no learning gather)
        g_setsDropped.fetch_add(1, std::memory_order_relaxed);
        s.noCompute = true;
        s.calls.clear();
        s.learnFrame = -1;
        return;
    }
    // a bind of sets [first, first + n) supersedes earlier ones wholly inside that range when it starts at 0
    if (first == 0)
        s.sets.erase(std::remove_if(s.sets.begin(), s.sets.end(), [&](const SetCall& c) { return c.first + c.n <= n; }), s.sets.end());
    if (s.sets.size() >= 16)
        s.sets.erase(s.sets.begin());
    SetCall c;
    c.layout = layout;
    c.first = first;
    c.n = n;
    c.dn = dn;
    memcpy(c.sets, sets, n * sizeof(VkDescriptorSet));
    if (dn && doffs)
        memcpy(c.offs, doffs, dn * sizeof(uint32_t));
    else
        c.dn = 0;
    s.sets.push_back(c);
}

void OnDispatch(VkCommandBuffer)
{
    CbState& s = Cur();
    if (s.cmpCulling)
        s.dirty = true;
}

void AfterDrawIndexedIndirect(VkCommandBuffer cb, VkBuffer buffer, VkDeviceSize offset, uint32_t count, uint32_t stride)
{
    CbState& s = Cur();
    const uint64_t b = H64(buffer);
    if (s.learnFrame >= 0)
    {
        if (s.inPass && s.eyePass && count && s.calls.size() < 4096)
            s.calls.push_back(LearnCall{b, offset, s.gfxGame, (std::min)(count, 4096u), stride ? stride : 20u});
        return;
    }
    const Snap* sn = s.snap;
    if (!sn)
        return;
    int k = -1;
    for (int i = 0; i < sn->nCut; ++i)
        if (sn->cut[i].buffer == b && g_cutLive[i].load(std::memory_order_relaxed) == b)
            k = i;
    if (k < 0)
        return;
    if (!s.slotDone)
    {
        g_noSlotPass.fetch_add(1, std::memory_order_relaxed); // (the game's args as they are: whole goggles there)
        return;
    }
    const VkBuffer mirror = sn->cut[k].mirror;
    if (s.eyePass)
    {
        const int eye = stereo::AerFrameEye(); // (the frame being recorded: Vulkan render pose lag 0, as vknvg.cpp's split)
        const uint64_t* kill = eye >= 0 && eye <= 1 ? KillFor(sn, s.gfxGame) : nullptr;
        if (eye < 0 || eye > 1)
            g_noEye.fetch_add(1, std::memory_order_relaxed);
        if (kill && kill[eye])
        {
            g_fn.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, reinterpret_cast<VkPipeline>(kill[eye]));
            g_fn.vkCmdDrawIndexedIndirect(cb, mirror, offset, count, stride);
            g_fn.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, reinterpret_cast<VkPipeline>(s.gfxBound));
            g_killDraws.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        g_noTwin.fetch_add(1, std::memory_order_relaxed);
    }
    // (another view -- shadows, the scope view -- or no twin for this pipeline: the goggles whole, as the game draws them)
    g_fn.vkCmdDrawIndexedIndirect(cb, mirror, offset, count, stride);
    g_mirrorDraws.fetch_add(1, std::memory_order_relaxed);
}

bool OnDrawIndexed(VkCommandBuffer cb, uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex, int32_t vertexOffset, uint32_t firstInstance)
{
    CbState& s = Cur();
    if (!s.inPass || !s.eyePass || !instanceCount)
        return false;
    if (s.learnFrame >= 0)
    {
        if (s.directs.size() < 8192)
            s.directs.push_back(DirectRec{indexCount, firstIndex, s.gfxGame});
        return false;
    }
    const Snap* sn = s.snap;
    if (!sn || !sn->nDirect)
        return false;
    bool match = false;
    for (int i = 0; i < sn->nDirect && !match; ++i)
        match = sn->direct[i][0] == indexCount && sn->direct[i][1] == firstIndex;
    if (!match)
        return false;
    const int eye = stereo::AerFrameEye();
    const uint64_t* kill = eye >= 0 && eye <= 1 ? KillFor(sn, s.gfxGame) : nullptr;
    if (!kill || !kill[eye])
    {
        g_noTwin.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    g_fn.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, reinterpret_cast<VkPipeline>(kill[eye]));
    g_fn.vkCmdDrawIndexed(cb, indexCount, instanceCount, firstIndex, vertexOffset, firstInstance);
    g_fn.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, reinterpret_cast<VkPipeline>(s.gfxBound));
    g_directKills.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void RequestLearn(unsigned long long atTick)
{
    g_learnAsks.fetch_add(1, std::memory_order_relaxed);
    if (g_learnFrame < 0)
        g_learnAt.store(atTick);
}

bool Holes() { return g_holes.load(std::memory_order_relaxed); }

void Frame(bool stereo)
{
    if (!settings::VulkanHost())
        return;
    const unsigned frame = g_frameNo.fetch_add(1, std::memory_order_relaxed) + 1;
    const unsigned long long now = GetTickCount64();
    const bool ready = g_ready.load(std::memory_order_relaxed);
    {
        static bool told = false;
        if (!told)
        {
            told = true;
            if (ready)
                BPVR_LOG("nvg lens cut (Vulkan): ready -- the goggles' parts learnt on the d-pad (a compute gather of the args), cut by a slot pass "
                         "into our mirror and drawn again with kill twins");
            else
                BPVR_ERROR("nvg lens cut (Vulkan): NOT available this session -- detour(s) off: %s; \"NVG: hide the goggles while night vision is on\" "
                           "stands in",
                           g_missing[0] ? g_missing : "(vkhost gave up)");
        }
    }
    // our device functions, once the game's device is known
    if (ready && !g_fnReady.load(std::memory_order_relaxed) && vkhost::Device())
    {
        Fns f;
        bool all = true;
        std::string missing;
#define BPVR_NVGCUT_LOAD(n)                                                                                                                 \
    f.n = reinterpret_cast<PFN_##n>(vkhost::DeviceProc(#n));                                                                                \
    if (!f.n)                                                                                                                               \
        all = false, missing += std::string(missing.empty() ? "" : ", ") + #n;
        BPVR_NVGCUT_FNS(BPVR_NVGCUT_LOAD)
#undef BPVR_NVGCUT_LOAD
        static bool tried = false;
        if (all)
        {
            g_fn = f;
            g_device = vkhost::Device()->device;
            g_fnReady.store(true, std::memory_order_release);
        }
        else if (!tried)
        {
            tried = true;
            g_resState.store(-1);
            g_resWhy = "device functions missing";
            BPVR_ERROR("nvg lens cut (Vulkan): device function(s) not found: %s -- the lens cut stays off this session", missing.c_str());
        }
    }
    const bool canRun = ready && g_fnReady.load(std::memory_order_relaxed) && EnsureRes();
    LearnStep(now, canRun);
    const bool learning = g_learnFrame >= 0;
    // THE CUT for the frames recorded next (DX11 nvgcut::Active: the cut on, not learning, the NVG's parts known; + AER stereo here: the
    // eye is the frame's)
    const unsigned long long key = settings::gNvgModelKey;
    auto lit = key ? g_learnt.find(key) : g_learnt.end();
    const Learnt* l = lit != g_learnt.end() ? &lit->second : nullptr;
    const bool aer = stereo && settings::AerOn();
    const bool active = canRun && settings::kNvgLensCut && !learning && l && aer;
    const uint32_t W = g_frameW.load(std::memory_order_relaxed), H = g_frameH.load(std::memory_order_relaxed);
    Snap s;
    memset(&s, 0, sizeof(s));
    int twinsWanted = 0, twinsReady = 0, twinsFailed = 0;
    if (active)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        // the twins wanted: the goggle pipelines, each eye whose lens is on, its circle in this eye image
        TwinWant w;
        w.pipes = l->pipes;
        for (int e = 0; e < 2; ++e)
            w.on[e] = vknvg::LensCircle(e, W, H, w.circle[e].c);
        bool same = w.pipes == g_twinWant.pipes;
        for (int e = 0; e < 2; ++e)
            same = same && w.on[e] == g_twinWant.on[e] && (!w.on[e] || w.circle[e] == g_twinWant.circle[e]);
        if (!same)
        {
            g_twinWant = w;
            ++g_twinGen;
            StartLocked();
            g_cv.notify_one();
        }
        // the mirrors of the cut buffers
        for (int k = 0; k < 2; ++k)
        {
            const uint64_t b = l->buf[k];
            if (!b)
                continue;
            auto m = g_mirrors.find(b);
            if (m != g_mirrors.end() && (m->second.strideW != l->strideW[k] || m->second.phaseW != l->phaseW[k]))
            {
                // (learnt again with another slot layout: a new mirror -- the old one retired once no frame names it)
                RetireLocked(1, H64(m->second.view));
                RetireLocked(2, H64(m->second.buffer));
                RetireLocked(3, H64(m->second.memory));
                g_mirrors.erase(m);
                m = g_mirrors.end();
            }
            if (m == g_mirrors.end())
            {
                Mirror mr;
                VkDeviceSize size = 0;
                VkBufferView gameView = VK_NULL_HANDLE;
                {
                    std::lock_guard<std::mutex> bl(g_bufMutex);
                    if (BufRec* r = GameViewLocked(b))
                    {
                        size = r->size;
                        gameView = r->view;
                    }
                }
                const uint32_t stride = l->strideW[k], phase = l->phaseW[k];
                mr.strideW = stride;
                mr.phaseW = phase;
                mr.slots = size && stride && size / 4 > phase + 5 ? static_cast<uint32_t>((size / 4 - phase - 5) / stride + 1) : 0;
                // (the game's words, then one stamp per slot: which command buffer's slot pass moved it -- SlotsCS)
                mr.stampW = static_cast<uint32_t>((size + 3) / 4);
                const VkDeviceSize mirrorSize = (static_cast<VkDeviceSize>(mr.stampW) + mr.slots) * 4;
                bool ok = mr.slots && MakeBuffer(mirrorSize, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                                 {VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT}, &mr.buffer, &mr.memory, nullptr);
                mr.view = ok ? MakeView(mr.buffer) : VK_NULL_HANDLE;
                if (mr.view)
                {
                    std::lock_guard<std::mutex> bl(g_bufMutex);
                    mr.set = MakeSetLocked(gameView, mr.view);
                }
                mr.madeFrame = frame;
                if (!mr.set || !mr.slots)
                {
                    RetireLocked(1, H64(mr.view));
                    RetireLocked(2, H64(mr.buffer));
                    RetireLocked(3, H64(mr.memory));
                    static int told = 0;
                    if (told++ < 6)
                        BPVR_ERROR("nvg lens cut (Vulkan): the mirror of args buffer %llx (%llu B) couldn't be made -- its goggle draws stay whole",
                                   static_cast<unsigned long long>(b), static_cast<unsigned long long>(size));
                    mr = Mirror{};
                    mr.strideW = stride; // (not tried again for this layout: a new learning with another one tries again)
                    mr.phaseW = phase;
                }
                else
                    BPVR_LOG("nvg lens cut (Vulkan): mirror of args buffer %llx made -- %u slots of %u words (phase %u)", static_cast<unsigned long long>(b),
                             mr.slots, stride, phase);
                m = g_mirrors.emplace(b, mr).first;
            }
            if (!m->second.set)
                continue;
            CutBuf& c = s.cut[s.nCut++];
            c.buffer = b;
            c.mirror = m->second.buffer;
            c.set = m->second.set;
            c.slots = m->second.slots;
            c.strideW = l->strideW[k];
            c.phaseW = l->phaseW[k];
            c.fillUntil = m->second.madeFrame + 8;
            c.stampW = m->second.stampW;
        }
        // the twins made so far
        for (uint64_t p : l->pipes)
        {
            auto t = g_twins.find(p);
            for (int e = 0; e < 2; ++e)
                if (g_twinWant.on[e])
                {
                    ++twinsWanted;
                    if (t != g_twins.end() && t->second.kill[e] && t->second.circle[e] == g_twinWant.circle[e])
                        ++twinsReady;
                    else if (t != g_twins.end() && t->second.failed[e] && t->second.tried[e] == g_twinGen)
                        ++twinsFailed;
                }
            if (t == g_twins.end() || s.nTwins >= kMaxTwins)
                continue;
            s.twinGame[s.nTwins] = p;
            for (int e = 0; e < 2; ++e)
                s.twinKill[s.nTwins][e] = t->second.circle[e] == g_twinWant.circle[e] ? t->second.kill[e] : 0;
            ++s.nTwins;
        }
    }
    s.active = active && (s.nCut || !l->direct.empty());
    if (s.active)
    {
        s.nParts = static_cast<uint32_t>((std::min)(l->parts.size(), static_cast<size_t>(kMaxParts)));
        s.nDirect = static_cast<int>((std::min)(l->direct.size(), static_cast<size_t>(kMaxParts)));
        for (int i = 0; i < s.nDirect; ++i)
        {
            s.direct[i][0] = l->direct[i][0];
            s.direct[i][1] = l->direct[i][1];
        }
        s.eyeW = W;
        s.eyeH = H;
    }
    // published only when it changed (a hash of its fields; the parts table goes into its own ring slot of aux)
    uint64_t sig = 1469598103934665603ull;
    auto mix = [&](uint64_t v) { sig = (sig ^ v) * 1099511628211ull; };
    mix(s.active);
    mix(static_cast<uint64_t>(s.nCut));
    for (int k = 0; k < s.nCut; ++k)
        mix(s.cut[k].buffer), mix(H64(s.cut[k].mirror)), mix(s.cut[k].slots);
    for (uint32_t i = 0; s.active && i < s.nParts; ++i)
        mix((static_cast<uint64_t>(l->parts[i][0]) << 32) | l->parts[i][1]);
    for (int i = 0; i < s.nDirect; ++i)
        mix((static_cast<uint64_t>(s.direct[i][0]) << 32) | s.direct[i][1]);
    for (int i = 0; i < s.nTwins; ++i)
        mix(s.twinGame[i]), mix(s.twinKill[i][0]), mix(s.twinKill[i][1]);
    mix((static_cast<uint64_t>(W) << 32) | H);
    if (sig != g_publishedSig)
    {
        g_publishedSig = sig;
        const int slot = g_snapNext;
        g_snapNext = (g_snapNext + 1) % kSnaps;
        s.partsBase = kPartsBase + static_cast<uint32_t>(slot) * kPartsStride;
        if (s.active && g_res.auxMap) // (host-coherent: visible to every command buffer submitted after this)
            for (uint32_t i = 0; i < s.nParts; ++i)
            {
                g_res.auxMap[s.partsBase + 2 * i] = l->parts[i][0];
                g_res.auxMap[s.partsBase + 2 * i + 1] = l->parts[i][1];
            }
        g_snaps[slot] = s;
        for (int k = 0; k < 2; ++k)
            g_cutLive[k].store(k < s.nCut ? s.cut[k].buffer : 0, std::memory_order_relaxed);
        g_snap.store(&g_snaps[slot], std::memory_order_release);
        static int lines = 0;
        if (lines++ < 40)
            BPVR_LOG("nvg lens cut (Vulkan): %s -- %d cut buffer(s), %u indirect / %d direct part(s), kill twins %d of %d made (%d failed), eye image %ux%u",
                     s.active ? "on" : "off", s.nCut, s.nParts, s.nDirect, twinsReady, twinsWanted, twinsFailed, W, H);
    }
    const bool holes = s.active && twinsWanted && twinsReady + twinsFailed >= twinsWanted && twinsReady > 0;
    g_holes.store(holes, std::memory_order_relaxed);
    settings::gNvgCutVk = holes;
    detail::g_engaged.store(s.active || g_learnRec.load(std::memory_order_relaxed) >= 0, std::memory_order_relaxed);
    // (2026-12-31, the tracked command buffers' table: an entry begun 240+ presents ago and never ended -- reset or freed without
    // vkEndCommandBuffer -- taken back every second, so the table drains and Tracked's gate closes once the cut is off)
    {
        static unsigned sweptAt = 0;
        if (frame - sweptAt >= 60)
        {
            sweptAt = frame;
            for (int k = 0; k < detail::kCbTable; ++k)
            {
                uint64_t cur = detail::g_cbKey[k].load(std::memory_order_acquire);
                const unsigned b = g_states[k].began.load(std::memory_order_relaxed);
                if (cur > 1 && b && frame - b > 240 && detail::g_cbKey[k].compare_exchange_strong(cur, 1))
                {
                    g_states[k].cb = 0;
                    detail::g_cbOpen.fetch_sub(1, std::memory_order_relaxed);
                    g_cbReclaimed.fetch_add(1, std::memory_order_relaxed);
                    detail::g_cbKey[k].store(0, std::memory_order_release);
                }
            }
        }
    }
    // STALE PARTS (DX11 nvgcut Stale, simplified): the cut on but no goggle slot moved for 1.5 s -> the next d-pad press learns again
    {
        static uint32_t lastMoved = 0;
        static unsigned long long since = 0;
        static bool told = false;
        const uint32_t moved = g_res.auxMap ? g_res.auxMap[kCounter] : 0;
        if (!s.active || !s.nCut || moved != lastMoved)
        {
            since = now;
            told = false;
        }
        else if (now - since > 1500 && !told && key)
        {
            told = true;
            g_relearn.insert(key);
            BPVR_LOG("nvg lens cut (Vulkan): no goggle slot moved for 1.5 s (NVG raised / out of view, or its parts moved in the index buffer) -- the "
                     "next d-pad press learns them again");
        }
        lastMoved = moved;
    }
    // THE NOTE ("Lens holes in the goggles") and THE 10 s LINE
    const char* why = !ready                     ? "not this session: a Vulkan hook is off (log)"
                      : g_resState.load() < 0    ? "not this session: our objects failed (log)"
                      : !settings::kNvgLensCut   ? "off"
                      : learning                 ? "learning (the goggles blink)"
                      : !key                     ? "no NVG on (put it on in the menu)"
                      : !l                       ? "learn the NVG's parts first (d-pad right)"
                      : !aer                     ? "AER stereo only (Vulkan)"
                      : !s.active                ? "its args can't be cut (log)"
                      : !twinsReady              ? "making the kill twins..."
                                                 : "";
    static long long noteKills = 0;
    if (why[0])
        snprintf(settings::gNvgCutNote, sizeof(settings::gNvgCutNote), "%s", why);
    else
        snprintf(settings::gNvgCutNote, sizeof(settings::gNvgCutNote), "on (Vulkan): %d of %d twins, %lld cut draws (10 s)", twinsReady, twinsWanted, noteKills);
    if (key && l && settings::gNvgLearnNote[0] == 'l' && strncmp(settings::gNvgLearnNote, "lower", 5) == 0)
        snprintf(settings::gNvgLearnNote, sizeof(settings::gNvgLearnNote), "this NVG's parts are known");
    static unsigned long long next = 0;
    if (!next)
        next = now + 10000;
    if (now < next)
        return;
    next = now + 10000;
    const long long sp = g_slotPasses.exchange(0), md = g_mirrorDraws.exchange(0), kd = g_killDraws.exchange(0), nt = g_noTwin.exchange(0),
                    nsp = g_noSlotPass.exchange(0), dk = g_directKills.exchange(0), ne = g_noEye.exchange(0), ga = g_gathers.exchange(0),
                    gs = g_gatherSkipped.exchange(0), lo = g_learnOverflow.exchange(0), sd = g_setsDropped.exchange(0),
                    fi = g_fills.exchange(0), asks = g_learnAsks.exchange(0);
    // (2026-12-31, the flicker's proof: the tracked command buffers -- begun, ended, ended on another thread than they began on, not tracked
    // because the table was full, taken back after 240 presents unended, open now; the table's probes; and draws from a cut buffer in a
    // command buffer we don't track -- each of those draws its goggle slots with the instances a slot pass may have zeroed: must stay 0)
    const long long cbB = g_cbBegun.exchange(0), cbE = g_cbEnded.exchange(0), cbX = g_cbEndedElsewhere.exchange(0), cbF = g_cbTableFull.exchange(0),
                    cbR = g_cbReclaimed.exchange(0), cbS = g_cbSlowHits.exchange(0), cbM = g_cbMisses.exchange(0), unt = g_untrackedCut.exchange(0);
    noteKills = kd + dk;
    static int lines = 0;
    if ((s.active || ga || asks) && lines++ < 120)
        BPVR_LOG("nvg lens cut (Vulkan, 10 s): %s; slot passes %lld (mirror zero-fills %lld); goggle draws cut in eye passes %lld indirect + %lld "
                 "direct, whole in other views %lld; whole for want of: a twin %lld, an AER eye %lld, a slot pass in their command buffer %lld; "
                 "cut-buffer draws in untracked command buffers %lld; moved slots (all time) %u; kill twins %d of %d (%d failed%s%s, early tests "
                 "stripped %lld); learning gathers %lld (skipped %lld, overflow %lld); command buffers tracked: begun %lld, ended %lld (%lld on "
                 "another thread), table full %lld, taken back unended %lld, open now %d; probes %lld hit / %lld missed; compute binds not "
                 "replayable %lld; forge pipelines kept %lld (no words %lld, skipped %lld), shader words %lld MB; args buffers noted %lld; d-pad "
                 "asks %lld",
                 s.active ? "on" : why[0] ? why : "off", sp, fi, kd, dk, md, nt, ne, nsp, unt, g_res.auxMap ? g_res.auxMap[kCounter] : 0u, twinsReady,
                 twinsWanted, twinsFailed, g_twinWhy[0] ? " -- last: " : "", g_twinWhy, g_earlyStripped.load(), ga, gs, lo, cbB, cbE, cbX, cbF, cbR,
                 detail::g_cbOpen.load(), cbS, cbM, sd, g_candsNoted.load(), g_candsNoWords.load(), g_candsSkipped.load(), g_wordBytes.load() >> 20,
                 g_bufsNoted.load(), asks);
}

} // namespace bpvr::vknvgcut
