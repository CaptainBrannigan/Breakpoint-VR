// NIGHT VISION IN THE VULKAN HOST (vknvg.h; 2026-12-30). How verified: build + src\tests\nvgtest.cpp (P1 on all 17 HDRLighting* /
// HDRDisplay* fragment shaders of the engine container in both senses, P2 on all 8 DepthRangeBlur_ThermalVertical_*, 75 + 28 pipelines
// made on the RTX 4090, the kill's pixels drawn and matched) -- untested in game. (2026-12-31, the review's three fixes -- the split
// gated on the goggles' hide, THE WATCHED PASSES, NormOut following the normal variant -- checked in a scratch harness driving this file
// through vkcore's gated call-outs; also untested in game.)
#include "vknvg.h"
#include "vknvg_spv.h"
#include "vkcore.h"  // ContainerWords, DescribePipeline, DescribeRenderPass (the watched passes)
#include "vkglass.h" // its hold table: the game's modules / layout a copy names are held while it lives
#include "vkscope.h" // CaptureSize: our scope view's lighting pass is left alone
#include "vknvgcut.h" // (2026-12-31, NVG LENS CUT IN THE VULKAN HOST: the learning, and whether the goggles have holes -- the split's gate)

#include "log.h"
#include "nvg.h"
#include "settings.h"
#include "stereo.h"
#include "taa.h" // AerRenderEye: the record-time eye checked against the renderer's pose copy (log only)

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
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

namespace bpvr::vknvg {

namespace detail {
thread_local uint64_t t_drawCb = 0;
thread_local uint64_t t_passCb = 0; // (THE WATCHED PASSES, 2026-12-31: vknvg.h)
} // namespace detail

namespace {

template <typename T>
uint64_t H64(T handle)
{
    return (uint64_t)(handle);
}

PFN_vkCreateShaderModule g_createModule = nullptr;
PFN_vkDestroyShaderModule g_destroyModule = nullptr;
PFN_vkCreateGraphicsPipelines g_createPipelines = nullptr;
PFN_vkDestroyPipeline g_destroyPipeline = nullptr;
PFN_vkCmdBindPipeline g_bindPipeline = nullptr;
PFN_vkCmdDraw g_draw = nullptr;
PFN_vkCmdSetScissor g_setScissor = nullptr;

std::atomic<bool> g_splitReady{false}; // (the vision's own readiness: detail::g_ready, vknvg.h)
char g_missing[320] = "";              // (SetReady, DllMain; read at the first present)

// ---- a graphics pipeline's create info, deep-copied (vktaa.cpp's CopyOf; no pNext anywhere) ----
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
    std::vector<uint64_t> held; // (HELD OBJECTS, vkglass.cpp: every stage module and the layout, while this copy lives)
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
    // HELD OBJECTS: every stage module and the layout (the game destroys modules right after making its pipelines, vkglass.cpp)
    for (const VkPipelineShaderStageCreateInfo& st : p->stages)
        if (st.module)
        {
            vkglass::HoldObject(H64(st.module), false);
            p->held.push_back(H64(st.module));
        }
    if (p->ci.layout)
    {
        vkglass::HoldObject(H64(p->ci.layout), true);
        p->held.push_back(H64(p->ci.layout));
    }
    return p;
}

// ---- THE PIPELINE TABLE: the game's pipeline -> what it is, open addressing, written under g_mutex, read lock-free (ForBind) ----
constexpr int kTabBits = 9, kTab = 1 << kTabBits; // (lighting: 17 variants x render passes; thermal: 8 -- dozens a session)
constexpr uint64_t kTomb = 1;                      // a forgotten pipeline's key: probes go on past it
constexpr uint32_t kKindLighting = 1u << 16, kKindThermal = 2u << 16, kKindMask = 0xFFFF0000u;
std::atomic<uint64_t> g_tabKey[kTab];
std::atomic<uint32_t> g_tabVal[kTab];     // kind | the lighting variant
std::atomic<uint64_t> g_tabTwin[kTab][2]; // a thermal pipeline's look twins: [0] white hot, [1] black hot
int g_tabUsed = 0;                         // (under g_mutex)

std::mutex g_mutex; // the records, the table's writes, the wants, the retired twins
std::condition_variable g_cv;
bool g_threadStarted = false;

size_t TabSlot(uint64_t k) { return static_cast<size_t>((k * 0x9E3779B97F4A7C15ull) >> (64 - kTabBits)); }

int TabFind(uint64_t k)
{
    if (k <= kTomb)
        return -1;
    for (size_t n = 0, i = TabSlot(k); n < kTab; ++n, i = (i + 1) & (kTab - 1))
    {
        const uint64_t cur = g_tabKey[i].load(std::memory_order_acquire);
        if (cur == k)
            return static_cast<int>(i);
        if (cur == 0)
            return -1;
    }
    return -1;
}

void TabPutLocked(uint64_t k, uint32_t val)
{
    size_t tomb = static_cast<size_t>(-1);
    for (size_t n = 0, i = TabSlot(k); n < kTab; ++n, i = (i + 1) & (kTab - 1))
    {
        const uint64_t cur = g_tabKey[i].load(std::memory_order_relaxed);
        if (cur == k)
        {
            g_tabVal[i].store(val, std::memory_order_release);
            return;
        }
        if (cur == kTomb && tomb == static_cast<size_t>(-1))
            tomb = i;
        if (cur == 0)
        {
            const size_t at = tomb != static_cast<size_t>(-1) ? tomb : i;
            if (at == i && g_tabUsed >= kTab * 3 / 4)
            {
                static int told = 0;
                if (told++ < 3)
                    BPVR_ERROR("night vision (Vulkan): the pipeline table is full (%d) -- a new lighting / thermal pipeline isn't followed", g_tabUsed);
                return;
            }
            g_tabTwin[at][0].store(0, std::memory_order_relaxed);
            g_tabTwin[at][1].store(0, std::memory_order_relaxed);
            g_tabVal[at].store(val, std::memory_order_relaxed);
            g_tabKey[at].store(k, std::memory_order_release);
            if (at == i)
                ++g_tabUsed;
            return;
        }
    }
}

void TabEraseLocked(uint64_t k)
{
    const int i = TabFind(k);
    if (i < 0)
        return;
    g_tabVal[i].store(0, std::memory_order_relaxed);
    g_tabTwin[i][0].store(0, std::memory_order_relaxed);
    g_tabTwin[i][1].store(0, std::memory_order_relaxed);
    g_tabKey[i].store(kTomb, std::memory_order_release);
}

// ---- THE WATCHED PASSES (2026-12-31; the review: vkCmdBindPipeline's call-out probed the table above for EVERY graphics bind -- ~1,300
// a frame in census 2 -- where the hard rule allows one load outside a feature's active case) ----
// A pipeline can only draw in a render pass COMPATIBLE with the one it was made for (Vulkan: the same attachment count, formats and
// sample counts -- load / store ops and layouts aside), and the game binds its lighting pipeline inside its pass (census 1 / 2: 0 of
// 1953 / 2563 graphics binds outside a render pass; the lighting bind follows the pass's viewport / scissor). So binds are looked at
// only inside a pass of a KIND some lighting / thermal pipeline was made for. The kind is coarser than compatibility -- the attachment
// count and attachments 0 / 1's formats (vkcore::DescribeRenderPass) --: two compatible passes are always of one kind; a few others may
// share it (a few more binds looked at, nothing missed). Cached per VkRenderPass (the game never destroys one: no import -- vkhudeye.cpp's
// render-pass cache). One frame in 32 every pass is looked at (THE CHECK): a lighting / thermal bind outside the watched kinds is logged.
uint64_t FormatBits(int f) // (28 bits: a core format, or an extension's 1000xxxyyy with bit 27 set)
{
    const uint32_t u = static_cast<uint32_t>(f);
    return u >= 1000000000u ? (1ull << 27) | ((u - 1000000000u) & 0x7FFFFFFull) : (u & 0x7FFFFFFull);
}

uint64_t KindOf(const vkcore::RenderPassDesc& d) // (0 = no attachment)
{
    if (!d.attachments)
        return 0;
    return (static_cast<uint64_t>((std::min)(d.attachments, 255u)) << 56) | (FormatBits(d.format[0]) << 28) | FormatBits(d.format[1]);
}

const char* FormatName(int f, char* buf, size_t n) // (the log's)
{
    switch (f)
    {
    case VK_FORMAT_UNDEFINED: return "-";
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return "RGB10A2";
    case VK_FORMAT_R16G16B16A16_SFLOAT: return "RGBA16F";
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32: return "R11G11B10F";
    case VK_FORMAT_R8G8B8A8_UNORM: return "RGBA8";
    case VK_FORMAT_B8G8R8A8_UNORM: return "BGRA8";
    case VK_FORMAT_D32_SFLOAT_S8_UINT: return "D32FS8";
    case VK_FORMAT_D32_SFLOAT: return "D32F";
    default: snprintf(buf, n, "fmt%d", f); return buf;
    }
}

constexpr int kKinds = 16; // (lighting: the main / scope pass's kind, HDRDisplay's if it differs; thermal: its blur pass's)
std::atomic<uint64_t> g_kind[kKinds];
std::atomic<int> g_kindCount{0}; // (written under g_mutex)

bool KindWatched(uint64_t k)
{
    if (!k)
        return false;
    const int n = g_kindCount.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i)
        if (g_kind[i].load(std::memory_order_relaxed) == k)
            return true;
    return false;
}

constexpr int kRpBits = 8, kRp = 1 << kRpBits; // (census 2: 58 render passes a session)
std::atomic<uint64_t> g_rpKey[kRp], g_rpKind[kRp];
std::mutex g_rpMutex;
int g_rpUsed = 0; // (under g_rpMutex)

size_t RpSlot(uint64_t k) { return static_cast<size_t>((k * 0x9E3779B97F4A7C15ull) >> (64 - kRpBits)); }

// A render pass's kind, cached (any thread; its first sight asks vkcore under its object lock, shared -- no lock of ours held).
uint64_t PassKind(uint64_t rp)
{
    if (!rp)
        return 0;
    for (size_t n = 0, i = RpSlot(rp); n < kRp; ++n, i = (i + 1) & (kRp - 1))
    {
        const uint64_t cur = g_rpKey[i].load(std::memory_order_acquire);
        if (cur == rp)
            return g_rpKind[i].load(std::memory_order_relaxed);
        if (cur == 0)
            break;
    }
    vkcore::RenderPassDesc d;
    const uint64_t kind = vkcore::DescribeRenderPass(rp, &d) ? KindOf(d) : 0;
    std::lock_guard<std::mutex> lock(g_rpMutex);
    for (size_t n = 0, i = RpSlot(rp); n < kRp; ++n, i = (i + 1) & (kRp - 1))
    {
        const uint64_t cur = g_rpKey[i].load(std::memory_order_relaxed);
        if (cur == rp)
            break; // (another thread placed it meanwhile)
        if (cur == 0)
        {
            if (g_rpUsed >= kRp * 3 / 4)
            {
                static bool told = false;
                if (!told)
                {
                    told = true;
                    BPVR_ERROR("night vision (Vulkan): the render pass cache is full (%d) -- a new one's kind is asked of vkcore at each begin", g_rpUsed);
                }
                break;
            }
            g_rpKind[i].store(kind, std::memory_order_relaxed);
            g_rpKey[i].store(rp, std::memory_order_release);
            ++g_rpUsed;
            break;
        }
    }
    return kind;
}

// The render pass a lighting / thermal pipeline was made for: its kind watched from now on (under g_mutex; d = vkcore's record, asked
// before the lock was taken). A line per new kind.
void WatchKindLocked(bool known, const vkcore::RenderPassDesc& d, uint64_t rp, const char* frag)
{
    const uint64_t kind = known ? KindOf(d) : 0;
    if (!kind)
    {
        static int told = 0;
        if (told++ < 4)
            BPVR_ERROR("night vision (Vulkan): %s pipeline made for a render pass vkcore doesn't know (%llx) -- its binds aren't watched", frag,
                       static_cast<unsigned long long>(rp));
        return;
    }
    const int n = g_kindCount.load(std::memory_order_relaxed);
    for (int i = 0; i < n; ++i)
        if (g_kind[i].load(std::memory_order_relaxed) == kind)
            return;
    if (n >= kKinds)
    {
        static bool told = false;
        if (!told)
        {
            told = true;
            BPVR_ERROR("night vision (Vulkan): %d render pass kinds watched already -- %s's isn't (its binds aren't seen)", n, frag);
        }
        return;
    }
    g_kind[n].store(kind, std::memory_order_relaxed);
    g_kindCount.store(n + 1, std::memory_order_release);
    char f0[24], f1[24];
    BPVR_LOG("night vision (Vulkan): binds watched in render passes like rp#%u (%u attachment(s): %s, %s) -- %s's; vkCmdBindPipeline looks "
             "pipelines up only in those (%d kind(s) now)",
             d.id, d.attachments, FormatName(d.format[0], f0, sizeof(f0)), FormatName(d.format[1], f1, sizeof(f1)), frag, n + 1);
}

// This thread's pass, while detail::t_passCb names its command buffer: watched, or only looked at (THE CHECK's sampled frame).
struct PassState
{
    bool watched = false;
    uint64_t rp = 0;
};
thread_local PassState t_pass;
std::atomic<bool> g_sampleFrame{false}; // (Frame: one frame in 32)
std::atomic<long long> g_passesWatched{0}, g_bindsLooked{0}, g_lightingBinds{0}, g_thermalBinds{0}, g_elsewhere{0};

// THE CHECK: a lighting / thermal pipeline bound in a pass that isn't watched (a sampled frame) -- counted, and said (8 lines).
void NoteElsewhere(uint64_t pipeline, uint32_t val)
{
    g_elsewhere.fetch_add(1, std::memory_order_relaxed);
    static std::atomic<int> lines{0};
    if (lines.fetch_add(1, std::memory_order_relaxed) >= 8)
        return;
    uint32_t id = 0;
    const char* vs = "?";
    const char* ps = "?";
    vkcore::DescribePipeline(pipeline, &id, &vs, &ps);
    vkcore::RenderPassDesc d;
    const bool known = vkcore::DescribeRenderPass(t_pass.rp, &d);
    char f0[24], f1[24];
    BPVR_ERROR("night vision (Vulkan): a %s pipeline pipe#%u (ps %s) bound in rp#%u (%u attachment(s): %s, %s) -- a render pass of a kind no "
               "lighting / thermal pipeline was made for: its binds there aren't watched (the vision, the split and the thermal look miss them; "
               "seen on a 1-in-32 frame)",
               (val & kKindMask) == kKindThermal ? "thermal pass" : "lighting", id, ps, known ? d.id : 0u, known ? d.attachments : 0u,
               FormatName(known ? d.format[0] : 0, f0, sizeof(f0)), FormatName(known ? d.format[1] : 0, f1, sizeof(f1)));
}

// ---- the records ----
struct NvRec // an NV lighting pipeline the game made
{
    std::shared_ptr<PipeCopy> copy;
    int variant = -1;
    std::string frag; // its fragment shader's container name ("HDRLighting_NV_ps")
    bool blends = false, dynScissor = false;
    uint64_t normFull = 0; // NormFull: the family's normal variant in this pipeline's create info
    int normWanted = -1, normUsed = -1;
    unsigned normGen = 0;                   // the want generation NormFull was last tried for (a failure isn't retried until it changes)
    uint64_t nvIn[2] = {}, normOut[2] = {}; // per eye: NVin (kill outside); NormOut (kill inside) only when the pipeline blends
    int outNormal[2] = {-1, -1};            // the normal variant (as wanted) each eye's NormOut was made from (2026-12-31, the review)
    spv::Circle circle[2];
    bool haveCircle[2] = {};
    unsigned inGen[2] = {};
};
struct ThermalRec // a DepthRangeBlur_ThermalVertical_* pipeline the game made
{
    std::shared_ptr<PipeCopy> copy;
    std::string frag;
    uint64_t twin[2] = {}; // white hot, black hot
    bool tried = false;
};
std::unordered_map<uint64_t, std::shared_ptr<NvRec>> g_nv;
std::unordered_map<uint64_t, std::shared_ptr<ThermalRec>> g_thermal;

// ---- what the present thread wants made (under g_mutex) ----
bool SameCircle(const spv::Circle& a, const spv::Circle& b) { return a.cx == b.cx && a.cy == b.cy && a.r2 == b.r2 && a.invSx == b.invSx; }
struct Want
{
    bool nv = false;             // NV through the lenses on and the lighting pass's size known
    int normal[2] = {-1, -1};    // per family (0 HDRLighting_*, 1 HDRDisplay_*): the normal variant drawn around the lenses
    bool lensOn[2] = {};         // per EYE (the lens swap applied)
    spv::Circle circle[2];       // per eye
    bool thermal = false;        // a thermal look asked for (both twins made)
    bool operator==(const Want& o) const
    {
        if (nv != o.nv || thermal != o.thermal || normal[0] != o.normal[0] || normal[1] != o.normal[1])
            return false;
        for (int e = 0; e < 2; ++e)
            if (lensOn[e] != o.lensOn[e] || (lensOn[e] && !SameCircle(circle[e], o.circle[e])))
                return false;
        return true;
    }
};
Want g_want;
unsigned g_wantGen = 1;

// ---- retired twins: destroyed 2 s after they stopped being handed out (a frame or two in flight use them) ----
struct Retired
{
    VkDevice device;
    uint64_t pipeline;
    unsigned long long at;
};
std::deque<Retired> g_retired;
void RetireLocked(VkDevice d, uint64_t p)
{
    if (p)
        g_retired.push_back(Retired{d, p, GetTickCount64()});
}

// ---- the twins the draws use: copied out under their own small lock, once a frame (the NV draw) ----
struct Pub
{
    uint64_t game = 0, normFull = 0;
    bool blends = false, dynScissor = false;
    uint64_t nvIn[2] = {}, normOut[2] = {};
    spv::Circle circle[2];
};
constexpr int kPubs = 16; // (NV pipelines: a few a session -- HDRLighting_NV / _NV_ANSEL / HDRDisplay's, per render pass)
std::mutex g_pubMutex;
Pub g_pub[kPubs];
int g_pubCount = 0; // (under g_pubMutex)

void PublishLocked(uint64_t game, const NvRec& r)
{
    Pub p;
    p.game = game;
    p.normFull = r.normFull;
    p.blends = r.blends;
    p.dynScissor = r.dynScissor;
    for (int e = 0; e < 2; ++e)
    {
        p.nvIn[e] = r.haveCircle[e] ? r.nvIn[e] : 0;
        p.normOut[e] = r.haveCircle[e] ? r.normOut[e] : 0;
        p.circle[e] = r.circle[e];
    }
    std::lock_guard<std::mutex> lock(g_pubMutex);
    for (int i = 0; i < g_pubCount; ++i)
        if (g_pub[i].game == game)
        {
            g_pub[i] = p;
            return;
        }
    if (g_pubCount < kPubs)
        g_pub[g_pubCount++] = p;
}

void UnpublishLocked(uint64_t game)
{
    std::lock_guard<std::mutex> lock(g_pubMutex);
    for (int i = 0; i < g_pubCount; ++i)
        if (g_pub[i].game == game)
        {
            g_pub[i] = g_pub[--g_pubCount];
            return;
        }
}

bool FindPub(uint64_t game, Pub* out)
{
    std::lock_guard<std::mutex> lock(g_pubMutex);
    for (int i = 0; i < g_pubCount; ++i)
        if (g_pub[i].game == game)
        {
            *out = g_pub[i];
            return true;
        }
    return false;
}

// ---- counters (the 10 s line) ----
std::atomic<long long> g_nvDraws{0}, g_split[2], g_wholeNormal{0}, g_fbNotReady{0}, g_fbNoEye{0}, g_fbState{0}, g_fbBothOff{0}, g_leftAlone{0},
    g_emptyBox{0}, g_narrowed{0};
std::atomic<long long> g_twinsMade{0}, g_twinsFailed{0}, g_thermalMade{0}, g_thermalFailed{0}, g_thermalSwaps{0}, g_thermalKept{0};
std::atomic<long long> g_eyeChecked{0}, g_eyeAgreed{0}, g_lightingNoted{0}, g_nvNoted{0}, g_thermalNoted{0}, g_skipped{0};
std::atomic<long long> g_learnAsks{0};
std::atomic<int> g_thermalLook{0}; // the look bound now: 0 the game's, 1 white hot, 2 black hot
const char* g_lastWhy = "";        // (the builder's last failure; logged)

// The main lighting pass's size (the last one drawn while armed): the circles' frame. (Present thread reads; render threads write.)
std::atomic<uint32_t> g_passW{0}, g_passH{0};

// ---- container words / the normal variant ----
bool Words(const std::string& name, std::vector<uint32_t>* out)
{
    const uint32_t* w = nullptr;
    size_t n = 0;
    if (!vkcore::ContainerWords(name.c_str(), &w, &n) || !w || n < 5)
        return false;
    out->assign(w, w + n);
    return true;
}

std::string ShaderName(int variant)
{
    const char* n = nvg::LightingVariantName(variant);
    return n ? std::string(n) + "_ps" : std::string();
}

bool IsDisplay(int variant)
{
    const char* n = nvg::LightingVariantName(variant);
    return n && strncmp(n, "HDRDisplay_", 11) == 0;
}

// A LUT variant's twin without the LUT (HDRLighting_VIG_LUT -> HDRLighting_VIG), -1 when v isn't one.
int NonLut(int v)
{
    const char* n = nvg::LightingVariantName(v);
    if (!n)
        return -1;
    std::string s = n;
    const size_t at = s.find("_LUT");
    if (at == std::string::npos)
        return -1;
    s.erase(at, 4);
    return nvg::LightingVariantByName((s + "_ps").c_str());
}

// The normal variant's words that can stand in this NV pipeline: the one wanted, else its non-LUT twin (the research: LUT variants need
// set 1 bindings 3 / 4 -- which the NV shader's sets weren't written for). used = the variant taken.
bool ResolveNormal(int wanted, const std::vector<uint32_t>& nvWords, std::vector<uint32_t>* words, int* used, const char** why)
{
    const int cand[2] = {wanted, NonLut(wanted)};
    for (int c : cand)
    {
        if (c < 0)
            continue;
        if (!Words(ShaderName(c), words))
        {
            *why = "the normal variant isn't in the shader container";
            continue;
        }
        if (spv::CanStandIn(*words, nvWords, why))
        {
            *used = c;
            return true;
        }
    }
    return false;
}

// A twin: the copy's create info with its fragment stage made from `words` (the module freed right after).
VkPipeline MakeTwin(const PipeCopy& job, const std::vector<uint32_t>& words, const char** why)
{
    const std::string entry = spv::EntryName(words);
    if (entry.empty())
    {
        *why = "no entry point";
        return VK_NULL_HANDLE;
    }
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = words.size() * 4;
    mi.pCode = words.data();
    VkShaderModule m = VK_NULL_HANDLE;
    if (!g_createModule || g_createModule(job.device, &mi, nullptr, &m) != VK_SUCCESS)
    {
        *why = "vkCreateShaderModule";
        return VK_NULL_HANDLE;
    }
    VkGraphicsPipelineCreateInfo ci = job.ci;
    std::vector<VkPipelineShaderStageCreateInfo> stages = job.stages;
    stages[job.fragmentStage].module = m;
    stages[job.fragmentStage].pName = entry.c_str();
    ci.pStages = stages.data();
    VkPipeline out = VK_NULL_HANDLE;
    const bool ok = g_createPipelines && g_createPipelines(job.device, VK_NULL_HANDLE, 1, &ci, nullptr, &out) == VK_SUCCESS && out;
    if (g_destroyModule)
        g_destroyModule(job.device, m, nullptr);
    if (!ok)
    {
        *why = "vkCreateGraphicsPipelines";
        return VK_NULL_HANDLE;
    }
    return out;
}

// ---- the builder thread ----
enum class JobKind
{
    NormFull,
    NvIn,
    Thermal,
};
struct Job
{
    JobKind kind = JobKind::NormFull;
    uint64_t key = 0;
    std::shared_ptr<NvRec> nv;
    std::shared_ptr<ThermalRec> th;
    int eye = -1, normal = -1;
    spv::Circle circle;
};

bool NextJobLocked(Job* j)
{
    if (g_want.nv)
        for (auto& kv : g_nv)
        {
            NvRec& r = *kv.second;
            const int want = g_want.normal[IsDisplay(r.variant) ? 1 : 0];
            if (want >= 0 && (r.normWanted != want || !r.normFull) && r.normGen != g_wantGen)
            {
                r.normGen = g_wantGen; // (claimed: a failure waits for the next change of what is wanted)
                j->kind = JobKind::NormFull;
                j->key = kv.first;
                j->nv = kv.second;
                j->normal = want;
                return true;
            }
            // (2026-12-31, the review: a blending pipeline's NormOut is the normal variant too -- made again when that changes, as NormFull
            // is; before, the old variant stayed around the lens until the circle next changed)
            for (int e = 0; e < 2; ++e)
                if (g_want.lensOn[e] && want >= 0 &&
                    (!r.nvIn[e] || !r.haveCircle[e] || !SameCircle(r.circle[e], g_want.circle[e]) ||
                     (r.blends && (!r.normOut[e] || r.outNormal[e] != want))) &&
                    r.inGen[e] != g_wantGen)
                {
                    r.inGen[e] = g_wantGen;
                    j->kind = JobKind::NvIn;
                    j->key = kv.first;
                    j->nv = kv.second;
                    j->eye = e;
                    j->normal = want;
                    j->circle = g_want.circle[e];
                    return true;
                }
        }
    if (g_want.thermal)
        for (auto& kv : g_thermal)
            if (!kv.second->tried)
            {
                kv.second->tried = true;
                j->kind = JobKind::Thermal;
                j->key = kv.first;
                j->th = kv.second;
                return true;
            }
    return false;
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
            Job j;
            if (!NextJobLocked(&j))
                break;
            lock.unlock();
            // (the work without the lock: patches and the driver's compiles)
            const char* why = "";
            uint64_t t0 = 0, t1 = 0;
            int used = -1;
            VkDevice device = VK_NULL_HANDLE;
            if (j.kind == JobKind::Thermal)
            {
                device = j.th->copy->device;
                std::vector<uint32_t> words, patched;
                if (!Words(j.th->frag, &words))
                    why = "not in the shader container";
                else
                    for (int m = 0; m < 2; ++m)
                    {
                        if (!spv::PatchThermalLook(words, m + 1, &patched, &why))
                            break;
                        (m ? t1 : t0) = H64(MakeTwin(*j.th->copy, patched, &why));
                        if (!(m ? t1 : t0))
                            break;
                    }
                (t0 && t1 ? g_thermalMade : g_thermalFailed).fetch_add(1, std::memory_order_relaxed);
            }
            else
            {
                device = j.nv->copy->device;
                std::vector<uint32_t> nvWords, normal, patched;
                if (!Words(j.nv->frag, &nvWords))
                    why = "the NV shader isn't in the shader container";
                else if (j.kind == JobKind::NormFull)
                {
                    if (ResolveNormal(j.normal, nvWords, &normal, &used, &why))
                        t0 = H64(MakeTwin(*j.nv->copy, normal, &why));
                }
                else
                {
                    if (spv::PatchLensKill(nvWords, j.circle, spv::kKillOutside, &patched, &why))
                        t0 = H64(MakeTwin(*j.nv->copy, patched, &why));
                    if (t0 && j.nv->blends) // (the complementary pair: the normal variant killed inside the same circle)
                    {
                        if (ResolveNormal(j.normal, nvWords, &normal, &used, &why) && spv::PatchLensKill(normal, j.circle, spv::kKillInside, &patched, &why))
                            t1 = H64(MakeTwin(*j.nv->copy, patched, &why));
                    }
                }
                const bool ok = t0 && (j.kind != JobKind::NvIn || !j.nv->blends || t1);
                (ok ? g_twinsMade : g_twinsFailed).fetch_add(1, std::memory_order_relaxed);
            }
            lock.lock();
            if (j.kind == JobKind::Thermal)
            {
                auto still = g_thermal.find(j.key);
                const int slot = TabFind(j.key);
                if (still == g_thermal.end() || still->second != j.th || slot < 0 || !t0 || !t1)
                {
                    RetireLocked(device, t0);
                    RetireLocked(device, t1);
                    if (!t0 || !t1)
                    {
                        g_lastWhy = why;
                        static int lines = 0;
                        if (lines++ < 20)
                            BPVR_ERROR("thermal look (Vulkan): %s's white / black hot twins couldn't be made (%s) -- that pass keeps the game's palette",
                                       j.th->frag.c_str(), why);
                    }
                    continue;
                }
                j.th->twin[0] = t0;
                j.th->twin[1] = t1;
                g_tabTwin[slot][0].store(t0, std::memory_order_release);
                g_tabTwin[slot][1].store(t1, std::memory_order_release);
                static int lines = 0;
                if (lines++ < 20)
                    BPVR_LOG("thermal look (Vulkan): %s pipeline %llx -> white hot %llx, black hot %llx", j.th->frag.c_str(),
                             static_cast<unsigned long long>(j.key), static_cast<unsigned long long>(t0), static_cast<unsigned long long>(t1));
                continue;
            }
            auto still = g_nv.find(j.key);
            const bool ok = t0 && (j.kind != JobKind::NvIn || !j.nv->blends || t1);
            if (still == g_nv.end() || still->second != j.nv || !ok)
            {
                RetireLocked(device, t0);
                RetireLocked(device, t1);
                if (!ok)
                {
                    g_lastWhy = why;
                    static int lines = 0;
                    if (lines++ < 20)
                        BPVR_ERROR("nv through the lenses (Vulkan): %s's %s couldn't be made (%s) -- the game's own NV lighting there", j.nv->frag.c_str(),
                                   j.kind == JobKind::NormFull ? "normal twin" : j.eye == 0 ? "left eye's lens twin" : "right eye's lens twin", why);
                }
                continue;
            }
            NvRec& r = *j.nv;
            if (j.kind == JobKind::NormFull)
            {
                RetireLocked(device, r.normFull);
                r.normFull = t0;
                r.normWanted = j.normal;
                const bool changed = r.normUsed != used;
                r.normUsed = used;
                static int lines = 0;
                if (changed && lines++ < 20)
                    BPVR_LOG("nv through the lenses (Vulkan): %s pipeline %llx -- its normal twin from %s%s", r.frag.c_str(),
                             static_cast<unsigned long long>(j.key), ShaderName(used).c_str(),
                             used != j.normal ? " (the game's last normal variant has a LUT the NV pipeline's sets don't hold: its plain twin)" : "");
            }
            else
            {
                RetireLocked(device, r.nvIn[j.eye]);
                RetireLocked(device, r.normOut[j.eye]);
                r.nvIn[j.eye] = t0;
                r.normOut[j.eye] = t1;
                r.outNormal[j.eye] = j.normal;
                r.circle[j.eye] = j.circle;
                r.haveCircle[j.eye] = true;
                static int lines = 0;
                if (lines++ < 40)
                    BPVR_LOG("nv through the lenses (Vulkan): %s pipeline %llx -- the %s eye's lens twin: circle centre %.2f, %.2f, radius %.2f px, %.3fx "
                             "wide%s",
                             r.frag.c_str(), static_cast<unsigned long long>(j.key), j.eye == 0 ? "left" : "right", j.circle.cx, j.circle.cy,
                             std::sqrt(j.circle.r2), 1.0f / j.circle.invSx, r.blends ? " (+ the normal variant killed inside: the pipeline blends)" : "");
            }
            PublishLocked(j.key, r);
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

// Every NV twin retired and unpublished (NV through the lenses turned off: a new generation builds them again).
void RetireAllNvLocked()
{
    for (auto& kv : g_nv)
    {
        NvRec& r = *kv.second;
        const VkDevice d = r.copy->device;
        RetireLocked(d, r.normFull);
        r.normFull = 0;
        r.normWanted = r.normUsed = -1;
        for (int e = 0; e < 2; ++e)
        {
            RetireLocked(d, r.nvIn[e]);
            RetireLocked(d, r.normOut[e]);
            r.nvIn[e] = r.normOut[e] = 0;
            r.outNormal[e] = -1;
            r.haveCircle[e] = false;
        }
        UnpublishLocked(kv.first);
    }
}

// ---- the command buffer being recorded, per thread (the backend records a pass begin to end on one thread) ----
struct CbState
{
    uint64_t cb = 0;
    VkViewport vp{};
    VkRect2D sc{}, area{};
    bool haveVp = false, haveSc = false, haveArea = false;
    uint64_t game = 0, bound = 0; // the game's lighting pipeline bound, and what vkcore actually bound for it
    int variant = -1;
};
thread_local CbState t_st;

CbState& StateFor(uint64_t cb)
{
    if (t_st.cb != cb)
    {
        t_st = CbState{};
        t_st.cb = cb;
    }
    return t_st;
}

// The main lighting pass: frame-sized at 0,0, sides >= 1024, not our square scope view, the game's viewport the whole area (+/- 2 px; a
// y-flipped one covers the same rows). Its size out.
bool MainPass(const CbState& s, uint32_t* w, uint32_t* h)
{
    if (!s.haveArea || !s.haveVp)
        return false;
    const VkRect2D& a = s.area;
    const uint32_t W = a.extent.width, H = a.extent.height;
    if (a.offset.x != 0 || a.offset.y != 0 || W < 1024 || H < 1024 || (W == H && W < 1500))
        return false;
    const int scope = vkscope::CaptureSize();
    if (scope > 0 && W == static_cast<uint32_t>(scope) && H == static_cast<uint32_t>(scope))
        return false;
    const VkViewport& v = s.vp;
    const float fw = static_cast<float>(W), fh = static_cast<float>(H);
    if (std::fabs(v.x) > 2.0f || std::fabs(v.width - fw) > 2.0f)
        return false;
    const bool up = std::fabs(v.y) <= 2.0f && std::fabs(v.height - fh) <= 2.0f;
    const bool flipped = std::fabs(v.y - fh) <= 2.0f && std::fabs(v.height + fh) <= 2.0f;
    if (!up && !flipped)
        return false;
    *w = W;
    *h = H;
    return true;
}

bool LensOn(int lens)
{
    return lens == 0 ? settings::kNvgLensLeft && settings::kNvgLensRadiusL > 0.0f : settings::kNvgLensRight && settings::kNvgLensRadiusR > 0.0f;
}

float Round64(float x) { return std::round(x * 64.0f) / 64.0f; }

// DX11 FillCircle / CircleVSA's maths for a W x H pass at 0,0 (AER: no row / column trim): centre (W (0.5 + X %), H (0.5 - Y %)), radius
// R % of H; sx = the eye's pixels per tangent across over its pixels per tangent up (a full-frame eye: round in angle), else 1. Rounded
// (1/64 px, 1/4096) so frame-to-frame float noise never asks for a new twin.
bool CircleFor(int lens, uint32_t W, uint32_t H, spv::Circle* c)
{
    if (!LensOn(lens) || !W || !H)
        return false;
    const float R = lens == 0 ? settings::kNvgLensRadiusL : settings::kNvgLensRadiusR;
    const float X = lens == 0 ? settings::kNvgLensXL : settings::kNvgLensXR;
    const float Y = lens == 0 ? settings::kNvgLensYL : settings::kNvgLensYR;
    const float fw = static_cast<float>(W), fh = static_cast<float>(H);
    float sx = 1.0f, fr[4] = {};
    if (stereo::FullFrameEye() && stereo::ViewFrustum(0, fr, nullptr) && fr[1] - fr[0] > 0.01f && fr[3] - fr[2] > 0.01f)
    {
        const float s = (fw / (fr[1] - fr[0])) / (fh / (fr[3] - fr[2]));
        if (std::isfinite(s) && s > 0.1f && s < 10.0f)
            sx = s;
    }
    const float r = Round64(R * 0.01f * fh);
    c->cx = Round64(fw * (0.5f + X * 0.01f));
    c->cy = Round64(fh * (0.5f - Y * 0.01f));
    c->r2 = r * r;
    c->invSx = std::round(4096.0f / sx) / 4096.0f;
    return c->invSx > 0.0f;
}

// The circle's box in pixels inside the game's scissor and the pass: the NV twin's draw is scissored to it (outside it every fragment
// would be killed anyway). False = the game's scissor isn't known (no narrowing); an empty box = the circle is off the image.
bool CircleBox(const CbState& s, const spv::Circle& c, uint32_t W, uint32_t H, VkRect2D* out)
{
    if (!s.haveSc)
        return false;
    const float r = std::sqrt(c.r2), rx = r / c.invSx;
    long long x0 = static_cast<long long>(std::floor(c.cx - rx)) - 1, x1 = static_cast<long long>(std::ceil(c.cx + rx)) + 1;
    long long y0 = static_cast<long long>(std::floor(c.cy - r)) - 1, y1 = static_cast<long long>(std::ceil(c.cy + r)) + 1;
    const long long gx0 = s.sc.offset.x, gy0 = s.sc.offset.y;
    const long long gx1 = gx0 + static_cast<long long>(s.sc.extent.width), gy1 = gy0 + static_cast<long long>(s.sc.extent.height);
    x0 = (std::max)(x0, (std::max)(gx0, 0ll));
    y0 = (std::max)(y0, (std::max)(gy0, 0ll));
    x1 = (std::min)(x1, (std::min)(gx1, static_cast<long long>(W)));
    y1 = (std::min)(y1, (std::min)(gy1, static_cast<long long>(H)));
    *out = VkRect2D{};
    if (x1 > x0 && y1 > y0)
    {
        out->offset.x = static_cast<int32_t>(x0);
        out->offset.y = static_cast<int32_t>(y0);
        out->extent.width = static_cast<uint32_t>(x1 - x0);
        out->extent.height = static_cast<uint32_t>(y1 - y0);
    }
    return true;
}

// The creation line: what the research's NV census asks about the lighting pipelines (made at load or on first use, blend state,
// layout handle against the normal pipeline's, dynamic viewport / scissor).
void LogLighting(const VkGraphicsPipelineCreateInfo& ci, VkPipeline p, const char* frag, bool nv)
{
    static std::atomic<int> lines{0};
    const int n = lines.fetch_add(1, std::memory_order_relaxed);
    if (n >= 48)
        return;
    uint32_t id = 0;
    const char* vs = "?";
    const char* ps = "?";
    vkcore::DescribePipeline(H64(p), &id, &vs, &ps);
    bool dv = false, dsc = false;
    if (ci.pDynamicState)
        for (uint32_t k = 0; k < ci.pDynamicState->dynamicStateCount; ++k)
        {
            dv |= ci.pDynamicState->pDynamicStates[k] == VK_DYNAMIC_STATE_VIEWPORT;
            dsc |= ci.pDynamicState->pDynamicStates[k] == VK_DYNAMIC_STATE_SCISSOR;
        }
    const bool blend = ci.pColorBlendState && ci.pColorBlendState->attachmentCount && ci.pColorBlendState->pAttachments &&
                       ci.pColorBlendState->pAttachments[0].blendEnable;
    BPVR_LOG("night vision (Vulkan): lighting pipeline pipe#%u %s made (vs %s): layout %llx, render pass %llx, %u colour attachment(s), attachment 0 "
             "blend %s, viewport %s, scissor %s%s",
             id, frag, vs, static_cast<unsigned long long>(H64(ci.layout)), static_cast<unsigned long long>(H64(ci.renderPass)),
             ci.pColorBlendState ? ci.pColorBlendState->attachmentCount : 0u, blend ? "ON" : "off", dv ? "dynamic" : "STATIC", dsc ? "dynamic" : "STATIC",
             nv ? " -- an NV pipeline: its lens twins are made" : "");
    if (n == 47)
        BPVR_LOG("night vision (Vulkan): more lighting pipelines made -- not logged");
}

} // namespace

// ==== vkcore.cpp ====

void SetRealFns(PFN_vkCreateShaderModule createModule, PFN_vkDestroyShaderModule destroyModule, PFN_vkCreateGraphicsPipelines createPipelines,
                PFN_vkDestroyPipeline destroyPipeline, PFN_vkCmdBindPipeline bindPipeline, PFN_vkCmdDraw draw, PFN_vkCmdSetScissor setScissor)
{
    g_createModule = createModule;
    g_destroyModule = destroyModule;
    g_createPipelines = createPipelines;
    g_destroyPipeline = destroyPipeline;
    g_bindPipeline = bindPipeline;
    g_draw = draw;
    g_setScissor = setScissor;
}

void SetReady(bool detection, bool split, const char* missing)
{
    snprintf(g_missing, sizeof(g_missing), "%s", missing ? missing : "");
    const bool fns = g_createModule && g_destroyModule && g_createPipelines && g_destroyPipeline;
    detail::g_ready.store(detection, std::memory_order_relaxed); // (2026-12-31: vkCmdBeginRenderPass's gate too -- the watched passes)
    g_splitReady.store(detection && split && fns && g_bindPipeline && g_draw && g_setScissor, std::memory_order_relaxed);
}

void NotePipeline(VkDevice device, const VkGraphicsPipelineCreateInfo& ci, VkPipeline pipeline, const char* fragmentName)
{
    if (!pipeline || !fragmentName)
        return;
    const uint64_t key = H64(pipeline);
    // THE WATCHED PASSES (2026-12-31): the render pass it was made for -- vkcore's record, asked before our lock (its object lock, shared)
    const bool thermal = strncmp(fragmentName, "DepthRangeBlur_ThermalVertical_", 31) == 0;
    if (!thermal && nvg::LightingVariantByName(fragmentName) < 0)
        return;
    vkcore::RenderPassDesc rpd;
    const bool rpKnown = vkcore::DescribeRenderPass(H64(ci.renderPass), &rpd);
    if (thermal)
    {
        // PHASE 2: a thermal pass pipeline -- its look twins made once "Thermal look" asks
        std::shared_ptr<PipeCopy> copy = CopyOf(device, ci);
        std::lock_guard<std::mutex> lock(g_mutex);
        WatchKindLocked(rpKnown, rpd, H64(ci.renderPass), fragmentName);
        TabPutLocked(key, kKindThermal);
        g_thermalNoted.fetch_add(1, std::memory_order_relaxed);
        if (!copy)
        {
            g_skipped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        auto r = std::make_shared<ThermalRec>();
        r->copy = std::move(copy);
        r->frag = fragmentName;
        g_thermal[key] = std::move(r);
        if (g_want.thermal)
        {
            StartLocked();
            g_cv.notify_one();
        }
        return;
    }
    const int v = nvg::LightingVariantByName(fragmentName);
    // PHASE 0: every lighting pipeline into the table (its binds are the vision's detection) -- and its render pass's kind watched
    const bool nv = nvg::IsLensVariant(v);
    std::shared_ptr<PipeCopy> copy = nv ? CopyOf(device, ci) : nullptr;
    LogLighting(ci, pipeline, fragmentName, nv && copy);
    std::lock_guard<std::mutex> lock(g_mutex);
    WatchKindLocked(rpKnown, rpd, H64(ci.renderPass), fragmentName);
    TabPutLocked(key, kKindLighting | static_cast<uint32_t>(v));
    g_lightingNoted.fetch_add(1, std::memory_order_relaxed);
    if (!nv)
        return;
    // PHASE 1: an NV pipeline -- its create info kept for the twins
    g_nvNoted.fetch_add(1, std::memory_order_relaxed);
    if (!copy)
    {
        g_skipped.fetch_add(1, std::memory_order_relaxed);
        static int told = 0;
        if (told++ < 4)
            BPVR_ERROR("nv through the lenses (Vulkan): %s pipeline %llx has extension structs -- not copied, the game's NV lighting stays there",
                       fragmentName, static_cast<unsigned long long>(key));
        return;
    }
    auto r = std::make_shared<NvRec>();
    r->variant = v;
    r->frag = fragmentName;
    r->blends = !copy->attachments.empty() && copy->attachments[0].blendEnable;
    for (VkDynamicState d : copy->dynamics)
        r->dynScissor |= d == VK_DYNAMIC_STATE_SCISSOR;
    r->copy = std::move(copy);
    g_nv[key] = std::move(r);
    StartLocked();
    g_cv.notify_one(); // (made now if the circles are known: the first NV frame already splits when the game makes it at load)
}

void ForgetPipeline(VkPipeline pipeline)
{
    const uint64_t key = H64(pipeline);
    if (TabFind(key) < 0)
        return; // (lock-free: nearly every destroyed pipeline isn't one of ours)
    std::lock_guard<std::mutex> lock(g_mutex);
    auto nv = g_nv.find(key);
    if (nv != g_nv.end())
    {
        NvRec& r = *nv->second;
        const VkDevice d = r.copy->device;
        RetireLocked(d, r.normFull);
        for (int e = 0; e < 2; ++e)
        {
            RetireLocked(d, r.nvIn[e]);
            RetireLocked(d, r.normOut[e]);
        }
        UnpublishLocked(key);
        g_nv.erase(nv);
    }
    auto th = g_thermal.find(key);
    if (th != g_thermal.end())
    {
        RetireLocked(th->second->copy->device, th->second->twin[0]);
        RetireLocked(th->second->copy->device, th->second->twin[1]);
        g_thermal.erase(th);
    }
    TabEraseLocked(key);
}

VkPipeline ForBind(VkCommandBuffer cb, VkPipeline game, VkPipeline bound)
{
    const uint64_t c = H64(cb);
    if (!c || detail::t_passCb != c)
        return bound; // (THE WATCHED PASSES, 2026-12-31: vkcore calls it only inside one -- BindWatched)
    const int i = TabFind(H64(game));
    const uint32_t val = i >= 0 ? g_tabVal[i].load(std::memory_order_acquire) : 0u;
    if (!t_pass.watched)
    {
        // THE CHECK (a sampled frame's pass of another kind): only looked at -- never the vision, the split or a twin, so nothing flickers
        if (val & kKindMask)
            NoteElsewhere(H64(game), val);
        return bound;
    }
    g_bindsLooked.fetch_add(1, std::memory_order_relaxed);
    if ((val & kKindMask) == kKindLighting)
    {
        g_lightingBinds.fetch_add(1, std::memory_order_relaxed);
        const int v = static_cast<int>(val & 0xFFFFu);
        nvg::NoteLightingVariantVk(v); // (PHASE 0: the NV / thermal ticks, the family's last normal variant)
        if (Armed())
        {
            CbState& s = StateFor(c);
            s.game = H64(game);
            s.bound = H64(bound);
            s.variant = v;
            detail::t_drawCb = c; // (PHASE 1: its draw looked at)
            return bound;
        }
    }
    if (detail::t_drawCb == c)
        detail::t_drawCb = 0; // (another pipeline bound in this command buffer: its draws aren't ours)
    if ((val & kKindMask) == kKindThermal)
    {
        // PHASE 2: the thermal look's twin for this pass while "Thermal look" asks for one
        g_thermalBinds.fetch_add(1, std::memory_order_relaxed);
        const int look = g_thermalLook.load(std::memory_order_relaxed);
        if (look == 1 || look == 2)
        {
            const uint64_t t = g_tabTwin[i][look - 1].load(std::memory_order_acquire);
            if (t)
            {
                g_thermalSwaps.fetch_add(1, std::memory_order_relaxed);
                return reinterpret_cast<VkPipeline>(t);
            }
            g_thermalKept.fetch_add(1, std::memory_order_relaxed);
        }
    }
    return bound;
}

void OnSetViewport(VkCommandBuffer cb, uint32_t first, uint32_t count, const VkViewport* v)
{
    if (!v || !count || first != 0) // (the backend sets viewport 0 alone)
        return;
    CbState& s = StateFor(H64(cb));
    s.vp = v[0];
    s.haveVp = true;
}

void OnSetScissor(VkCommandBuffer cb, uint32_t first, uint32_t count, const VkRect2D* r)
{
    if (!r || !count || first != 0)
        return;
    CbState& s = StateFor(H64(cb));
    s.sc = r[0];
    s.haveSc = true;
}

void OnBeginRenderPass(VkCommandBuffer cb, const VkRenderPassBeginInfo* bi)
{
    // THE WATCHED PASSES (2026-12-31): this pass's kind (cached per VkRenderPass) against the kinds lighting / thermal pipelines were made
    // for -- binds are looked at only in such a pass (vkcore's BindWatched), and in every pass on 1 frame in 32 (THE CHECK)
    const uint64_t c = H64(cb);
    detail::t_passCb = 0; // (a pass begun: this thread's earlier one is over, and its lighting bind's draw with it)
    detail::t_drawCb = 0;
    if (!bi || !c)
        return;
    const uint64_t rp = H64(bi->renderPass);
    const bool watched = KindWatched(PassKind(rp));
    if (!watched && !g_sampleFrame.load(std::memory_order_relaxed))
        return;
    detail::t_passCb = c;
    t_pass.watched = watched;
    t_pass.rp = rp;
    if (!watched)
        return;
    g_passesWatched.fetch_add(1, std::memory_order_relaxed);
    if (Armed()) // (NV THROUGH THE LENSES: the render area for this command buffer -- the lighting pass's frame)
    {
        CbState& s = StateFor(c);
        s.area = bi->renderArea;
        s.haveArea = true;
    }
}

bool OnDraw(VkCommandBuffer cb, uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex, uint32_t firstInstance)
{
    const uint64_t c = H64(cb);
    CbState& s = t_st;
    if (s.cb != c || s.variant < 0)
        return false;
    const bool nv = nvg::IsLensVariant(s.variant);
    uint32_t W = 0, H = 0;
    const bool mainPass = MainPass(s, &W, &H);
    if (mainPass)
    {
        g_passW.store(W, std::memory_order_relaxed); // (the circles' frame: the next present plans the twins from it)
        g_passH.store(H, std::memory_order_relaxed);
    }
    if (!nv)
        return false; // (a normal lighting draw: only its size noted)
    g_nvDraws.fetch_add(1, std::memory_order_relaxed);
    if (!mainPass)
    {
        if (!s.haveArea || !s.haveVp)
            g_fbState.fetch_add(1, std::memory_order_relaxed); // (this command buffer's viewport / pass weren't seen: tracking began mid-way)
        else
            g_leftAlone.fetch_add(1, std::memory_order_relaxed); // (our scope view, or not frame-sized: full NV, as DX11)
        return false;
    }
    const int eye = stereo::AerFrameEye(); // (Vulkan render pose lag 0: the frame being recorded is the newest frame update's)
    if (eye < 0 || eye > 1)
    {
        g_fbNoEye.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const int lens = eye ^ (settings::kNvgLensSwapEyes ? 1 : 0);
    const bool lensOn = LensOn(lens), otherOn = LensOn(lens ^ 1);
    if (!lensOn && !otherOn)
    {
        g_fbBothOff.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    Pub p;
    if (!FindPub(s.game, &p) || !p.normFull || (lensOn && (!p.nvIn[eye] || (p.blends && !p.normOut[eye]))))
    {
        g_fbNotReady.fetch_add(1, std::memory_order_relaxed); // (the twins are being made: the game's NV this frame)
        return false;
    }
    // AER EYE CHECK (log only, as vkhudeye's): the record-time eye against the scene renderer's pose copy
    {
        const int rendered = taa::AerRenderEye();
        if (rendered >= 0)
        {
            g_eyeChecked.fetch_add(1, std::memory_order_relaxed);
            if (rendered == eye)
                g_eyeAgreed.fetch_add(1, std::memory_order_relaxed);
        }
    }
    const VkPipelineBindPoint gfx = VK_PIPELINE_BIND_POINT_GRAPHICS;
    if (!lensOn)
    {
        // AER, THIS EYE'S LENS OFF (DX11 LensSplitDraw, 2026-12-23): the normal lighting over the whole eye
        g_bindPipeline(cb, gfx, reinterpret_cast<VkPipeline>(p.normFull));
        g_draw(cb, vertexCount, instanceCount, firstVertex, firstInstance);
        g_bindPipeline(cb, gfx, reinterpret_cast<VkPipeline>(s.bound));
        g_wholeNormal.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    // outside the lens: the normal lighting (over the whole eye, or -- the pipeline blends -- killed inside the circle)
    g_bindPipeline(cb, gfx, reinterpret_cast<VkPipeline>(p.blends ? p.normOut[eye] : p.normFull));
    g_draw(cb, vertexCount, instanceCount, firstVertex, firstInstance);
    // inside it: the game's NV, killed outside the circle; scissored to the circle's box when the scissor is dynamic and known
    VkRect2D box{};
    const bool narrow = p.dynScissor && CircleBox(s, p.circle[eye], W, H, &box);
    if (narrow && (!box.extent.width || !box.extent.height))
        g_emptyBox.fetch_add(1, std::memory_order_relaxed); // (the circle is off the image: nothing of NV to draw)
    else
    {
        if (narrow)
        {
            g_setScissor(cb, 0, 1, &box);
            g_narrowed.fetch_add(1, std::memory_order_relaxed);
        }
        g_bindPipeline(cb, gfx, reinterpret_cast<VkPipeline>(p.nvIn[eye]));
        g_draw(cb, vertexCount, instanceCount, firstVertex, firstInstance);
        if (narrow)
            g_setScissor(cb, 0, 1, &s.sc); // (the game's back: dynamic state outlives the pass)
    }
    g_bindPipeline(cb, gfx, reinterpret_cast<VkPipeline>(s.bound)); // (the game's own bound again for whatever it records next)
    g_split[eye].fetch_add(1, std::memory_order_relaxed);
    return true;
}

void Frame(bool stereo)
{
    if (!settings::VulkanHost())
        return;
    nvg::FrameVk(); // (PHASE 0: the lighting pass / night vision / d-pad logs, as nvg::Frame does in GRB.exe)
    const unsigned long long now = GetTickCount64();
    const bool detect = detail::g_ready.load(std::memory_order_relaxed), split = g_splitReady.load(std::memory_order_relaxed);
    // THE CHECK (2026-12-31, the watched passes): one frame in 32 every render pass's binds are looked at -- a lighting / thermal one
    // outside the watched kinds is logged
    {
        static unsigned frameNo = 0;
        g_sampleFrame.store(detect && (++frameNo % 32) == 0, std::memory_order_relaxed);
    }
    {
        static bool told = false;
        if (!told)
        {
            told = true;
            if (split)
                BPVR_LOG("night vision (Vulkan): ready -- the vision from the lighting pipelines' binds; NV only through the lenses by pipeline twins at "
                         "the lighting draw; the thermal look by twins at the bind");
            else if (detect)
                BPVR_ERROR("night vision (Vulkan): the vision is detected, but NV through the lenses is NOT available this session -- detour(s) off: %s",
                           g_missing[0] ? g_missing : "(vkhost gave up)");
            else
                BPVR_ERROR("night vision (Vulkan): NOT available this session -- detour(s) off: %s", g_missing[0] ? g_missing : "(vkhost gave up)");
        }
    }
    // THE GATE for the frames recorded next (as DX11 LensSplitDraw: the lens view and the lens cut on, an NVG worn; AER only, stereo)
    // (2026-12-31, the review: AND "NVG: hide the goggles while night vision is on". DX11's split runs only with the lens cut's machinery
    // made -- nvgcut.cpp g_made, LensSplitDraw's first gate -- and the cut isn't ported here: with the goggles in view the circles hold
    // their tubes, NV-lit, and the rest of each eye the normal lighting, dark at night -- worse than the game's full-screen NV this host
    // showed before. With the shipped defaults -- the lens view and the cut on, the hide off -- that was every session's NV. So until
    // Phase 3 the hide stands in for the holes: off = the game's own NV everywhere, as before this port.)
    const bool feature = settings::kNvgLensView && settings::kNvgLensCut;
    // (2026-12-31, NVG LENS CUT IN THE VULKAN HOST; user: "start the nvg work": the goggles out of the circles' way = the hide on, OR the
    // lens cut drawing their holes now -- vknvgcut::Holes, its state at the last present; DX11's split likewise runs with the cut's machinery)
    const bool goggles = settings::kNvgHideGogglesVk || vknvgcut::Holes();
    const bool anyLens = LensOn(0) || LensOn(1);
    const bool worn = settings::gNvgModelKey != 0;
    const bool aer = stereo && settings::AerOn();
    const bool armed = split && feature && goggles && anyLens && worn && aer;
    detail::g_armed.store(armed, std::memory_order_relaxed);
    // THE TWINS WANTED: the circles from the main lighting pass's size, the normal variant per family (the size is noted only while
    // armed, so with the hide never on no twin is made; turned off later, the twins made stay -- the split is back at once with it)
    const uint32_t W = g_passW.load(std::memory_order_relaxed), H = g_passH.load(std::memory_order_relaxed);
    Want w;
    w.nv = split && feature && W && H;
    if (w.nv)
    {
        w.normal[0] = nvg::NormalVariant(nvg::LightingVariantByName("HDRLighting_NV_ps"));
        w.normal[1] = nvg::NormalVariant(nvg::LightingVariantByName("HDRDisplay_HDRLighting_NV_ps"));
        for (int e = 0; e < 2; ++e)
            w.lensOn[e] = CircleFor(e ^ (settings::kNvgLensSwapEyes ? 1 : 0), W, H, &w.circle[e]);
    }
    const int look = settings::kThermalMode >= 1 && settings::kThermalMode <= 2 ? settings::kThermalMode : 0;
    w.thermal = detect && look != 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!(w == g_want))
        {
            if (g_want.nv && !w.nv)
                RetireAllNvLocked(); // (NV through the lenses off: its twins go; turned on again, they are made again)
            g_want = w;
            ++g_wantGen;
            StartLocked();
            g_cv.notify_one();
        }
    }
    g_thermalLook.store(detect ? look : 0, std::memory_order_relaxed);
    // THE NOTES ("Lens holes in the goggles" gates the split here, as in DX11's LensSplitDraw; 2026-12-31: its note is vknvgcut.cpp's now
    // -- the holes are ported)
    static long long noteSplits = -1, noteDraws = 0; // (the last 10 s with NV lighting draws; -1 = none yet)
    const char* why = !split     ? "not this session: a Vulkan hook is off (log)"
                      : !feature ? "off"
                      : !goggles ? "needs the lens holes (learn: d-pad right) or 'NVG: hide the goggles...'"
                      : !worn    ? "no NVG on (put it on in the menu)"
                      : !anyLens ? "both lenses off (NVG profile)"
                      : !aer     ? "AER only (Vulkan build)"
                                 : "";
    if (why[0])
        snprintf(settings::gNvgLensViewNote, sizeof(settings::gNvgLensViewNote), "%s", why);
    else if (noteSplits < 0)
        snprintf(settings::gNvgLensViewNote, sizeof(settings::gNvgLensViewNote), "on (Vulkan): waiting for night vision");
    else
        snprintf(settings::gNvgLensViewNote, sizeof(settings::gNvgLensViewNote), "on (Vulkan): %lld of %lld NV lighting draws split (10 s)", noteSplits,
                 noteDraws);
    // THE 10 s LINE
    static unsigned long long next = 0;
    if (!next)
        next = now + 10000;
    if (now < next)
        return;
    next = now + 10000;
    const long long draws = g_nvDraws.exchange(0), sL = g_split[0].exchange(0), sR = g_split[1].exchange(0), whole = g_wholeNormal.exchange(0),
                    notReady = g_fbNotReady.exchange(0), noEye = g_fbNoEye.exchange(0), state = g_fbState.exchange(0), bothOff = g_fbBothOff.exchange(0),
                    alone = g_leftAlone.exchange(0), empty = g_emptyBox.exchange(0), narrowed = g_narrowed.exchange(0), eC = g_eyeChecked.exchange(0),
                    eA = g_eyeAgreed.exchange(0), tSw = g_thermalSwaps.exchange(0), tKept = g_thermalKept.exchange(0), learn = g_learnAsks.exchange(0);
    noteSplits = draws ? sL + sR + whole : -1;
    noteDraws = draws;
    // THE WATCHED PASSES' 10 s LINE (2026-12-31): the first minute, then whenever THE CHECK saw a lighting / thermal bind outside them
    {
        const long long wp = g_passesWatched.exchange(0), wb = g_bindsLooked.exchange(0), wl = g_lightingBinds.exchange(0),
                        wt = g_thermalBinds.exchange(0), we = g_elsewhere.exchange(0);
        static int watchLines = 0;
        if (detect && (watchLines < 6 || we) && watchLines < 60)
        {
            ++watchLines;
            BPVR_LOG("night vision (Vulkan, 10 s): binds looked up only in the render passes lighting / thermal pipelines were made for (%d kind(s)): "
                     "%lld passes, %lld binds looked up (lighting %lld, thermal %lld); outside them %lld lighting / thermal bind(s) (every pass looked "
                     "at 1 frame in 32)",
                     g_kindCount.load(std::memory_order_relaxed), wp, wb, wl, wt, we);
        }
    }
    static int lines = 0, thermalLines = 0;
    if ((draws || learn) && lines < 120)
    {
        ++lines;
        int nvPipes = 0, normalUsed[2] = {-1, -1};
        spv::Circle cl[2];
        bool haveCl[2] = {};
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            nvPipes = static_cast<int>(g_nv.size());
            for (const auto& kv : g_nv)
            {
                const int fam = IsDisplay(kv.second->variant) ? 1 : 0;
                if (kv.second->normUsed >= 0)
                    normalUsed[fam] = kv.second->normUsed;
                for (int e = 0; e < 2; ++e)
                    if (kv.second->haveCircle[e])
                    {
                        cl[e] = kv.second->circle[e];
                        haveCl[e] = true;
                    }
            }
        }
        char circles[160] = "";
        for (int e = 0; e < 2; ++e)
        {
            char one[80];
            if (haveCl[e])
                snprintf(one, sizeof(one), "%s %s (%.1f, %.1f) r %.1f px x%.2f wide", e ? "," : "", e ? "right" : "left", cl[e].cx, cl[e].cy,
                         std::sqrt(cl[e].r2), 1.0f / cl[e].invSx);
            else
                snprintf(one, sizeof(one), "%s %s none", e ? "," : "", e ? "right" : "left");
            strncat_s(circles, one, _TRUNCATE);
        }
        BPVR_LOG("nv through the lenses (Vulkan, 10 s): %s; %lld NV lighting draws -- split: left %lld / right %lld (scissored to the circle %lld, the "
                 "circle off the image %lld), the normal lighting over the whole eye %lld (that eye's lens off); the game's own: twins not ready %lld, "
                 "no AER eye %lld, the pass not seen whole %lld, both lenses off %lld, our scope view / not frame-sized %lld; NV pipelines %d, twins "
                 "made %lld, failed %lld%s%s; normal twin %s; circles%s; AER eye check: the record-time eye agreed with the renderer's pose copy on "
                 "%lld of %lld; d-pad learn asks %lld (vknvgcut.cpp)",
                 armed ? "armed" : why[0] ? why : "not armed", draws, sL, sR, narrowed, empty, whole, notReady, noEye, state, bothOff, alone, nvPipes,
                 g_twinsMade.load(), g_twinsFailed.load(), g_lastWhy[0] ? " -- last failure: " : "", g_lastWhy,
                 normalUsed[0] >= 0 ? ShaderName(normalUsed[0]).c_str() : normalUsed[1] >= 0 ? ShaderName(normalUsed[1]).c_str() : "none yet", circles, eA,
                 eC, learn);
    }
    if ((look || tSw || tKept) && thermalLines < 60)
    {
        ++thermalLines;
        size_t thermalPipes = 0;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            thermalPipes = g_thermal.size();
        }
        BPVR_LOG("thermal look (Vulkan, 10 s): %s; thermal pass pipelines %zu (%lld noted, %lld skipped), twins made %lld, failed %lld; binds swapped "
                 "%lld, kept the game's (no twin yet) %lld",
                 settings::kThermalModeNames[look], thermalPipes, g_thermalNoted.load(), g_skipped.load(), g_thermalMade.load(), g_thermalFailed.load(), tSw,
                 tKept);
    }
}

void RequestLearn()
{
    g_learnAsks.fetch_add(1, std::memory_order_relaxed);
    // (2026-12-31, NVG LENS CUT IN THE VULKAN HOST; user: "start the nvg work": the learning is ported -- vknvgcut.cpp, 1.5 s after the
    // tap as culltrace::RequestLearn is called in GRB.exe, so the goggles have flipped down)
    vknvgcut::RequestLearn(GetTickCount64() + 1500);
}

bool LensCircle(int eye, uint32_t W, uint32_t H, float circle4[4])
{
    spv::Circle c;
    if (eye < 0 || eye > 1 || !circle4 || !CircleFor(eye ^ (settings::kNvgLensSwapEyes ? 1 : 0), W, H, &c))
        return false;
    circle4[0] = c.cx;
    circle4[1] = c.cy;
    circle4[2] = c.r2;
    circle4[3] = c.invSx;
    return true;
}

} // namespace bpvr::vknvg
