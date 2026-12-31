// VULKAN CORE (vkcore.h; feature/vulkan, 2026-12-30). The object tracking every in-frame Vulkan feature port needs, the shader names
// from the game's Vulkan shader container, and the frame census (bpvr_vkcensus_N.txt). Every detour passes its call on unchanged
// (but for the feature ports' swaps: twins at vkCmdBindPipeline; 2026-12-30, the HUD's viewport / scissor per eye, vkhudeye.h).
#include "vkcore.h"
#include "vkshared.h"
#include "vkglass.h"
#include "vkao.h"
#include "vktaa.h"
#include "vkconst.h"
#include "vkhost.h"
#include "vkscope.h"
#include "featurebank.h" // (PER-VIEW FEATURE BANKS, 2026-12-30: its Present step, the image-creation tally)
#include "vkhudeye.h" // (HUD PER EYE IN THE VULKAN HOST, 2026-12-30: the HUD's viewport / scissor per eye at record time)
#include "vknvg.h"    // (NIGHT VISION IN THE VULKAN HOST, 2026-12-30: the vision, NV only through the lenses, the thermal look)
#include "vkhudcap.h" // (VULKAN HUD CAPTURE, 2026-12-31: the wrist screen's game-HUD pages -- the HUD pass recorded, its runs redrawn)
#include "vknvgcut.h" // (NVG LENS CUT IN THE VULKAN HOST, 2026-12-31: the learning, the slot pass, the mirror draws -- call-outs marked NVGCUT)

#include "log.h"
#include "perf.h"
#include "settings.h"

#include "../../third_party/minhook/include/MinHook.h"

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace bpvr::vkcore {
namespace {

// ---- the shader container (Start; read-only after g_indexReady) ----
struct Blob
{
    uint32_t rva = 0;
    int name = -1;
};
std::unordered_map<uint32_t, std::vector<Blob>> g_bySize; // blob size in bytes -> the blobs of that size
std::vector<std::string> g_names;                         // "<name>_<kind>" (the export without "sg_")
std::vector<std::pair<uint32_t, uint32_t>> g_blobOf;      // name index -> its blob's rva, size (2026-12-30, ContainerWords)
const uint8_t* g_base = nullptr;                          // the container mapped as an image resource (kept for the session)
std::atomic<bool> g_indexReady{false};

// ---- the game's objects (creation / destruction detours; under g_objMutex) ----
struct ImgInfo
{
    uint32_t id = 0;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkExtent3D extent{};
    uint32_t mips = 0, layers = 0, samples = 0;
    VkImageUsageFlags usage = 0;
    VkImageCreateFlags flags = 0;
};
struct RpAttachment
{
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t samples = 0;
    VkAttachmentLoadOp load = VK_ATTACHMENT_LOAD_OP_LOAD;
    VkAttachmentStoreOp store = VK_ATTACHMENT_STORE_OP_STORE;
    VkImageLayout finalLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageLayout initialLayout = VK_IMAGE_LAYOUT_UNDEFINED; // (2026-12-30: the scope capture -- the layout before the pass)
};
struct RpInfo
{
    uint32_t id = 0, subpasses = 0;
    std::vector<RpAttachment> attachments;
};
struct FbInfo
{
    uint64_t renderPass = 0;
    uint32_t width = 0, height = 0, layers = 0;
    std::vector<uint64_t> views;
};
struct PipeInfo
{
    uint32_t id = 0;
    bool compute = false;
    int vs = -1, ps = -1, cs = -1, gs = -1;   // name indices (-1: an unnamed module)
    uint64_t vsModule = 0, psModule = 0, csModule = 0;
    uint64_t renderPass = 0;
    uint32_t subpass = 0;
    bool dynViewport = false, dynScissor = false;
    VkViewport staticViewport{};
    bool haveStaticViewport = false;
};
std::shared_mutex g_objMutex;
std::unordered_map<uint64_t, int> g_modules; // shader module -> name index (-1 unnamed)
std::unordered_map<uint64_t, PipeInfo> g_pipes;
std::unordered_map<uint64_t, RpInfo> g_rps;
std::unordered_map<uint64_t, FbInfo> g_fbs;
std::unordered_map<uint64_t, ImgInfo> g_images;
std::unordered_map<uint64_t, uint64_t> g_views; // image view -> image
std::atomic<uint32_t> g_nextImageId{1}, g_nextPipeId{1}, g_nextRpId{1};
std::atomic<long long> g_modulesMade{0}, g_modulesNamed{0}, g_pipesMade{0};
// (2026-12-30, the Vulkan scope view: the frame rate sank steadily while it rendered -- the game's allocations counted, a 10 s line)
std::atomic<long long> g_imgMade{0}, g_imgGone{0}, g_fbMade{0}, g_fbGone{0}, g_memMade{0}, g_memGone{0}, g_memBytes{0}, g_memBytesLive{0};
// (THE MAIN VIEW'S PICTURE BACK, vkscope.h: the main view's finished image by the command buffer its HUD pass was recorded in)
struct MainFinalRec
{
    uint64_t image = 0;
    int layout = 0;
    uint32_t w = 0, h = 0;
};
std::mutex g_mainFinalMutex;
std::unordered_map<uint64_t, MainFinalRec> g_mainFinalByCb;

uint64_t H(const void* handle) { return reinterpret_cast<uint64_t>(handle); }
template <typename T>
uint64_t H64(T handle)
{
    return (uint64_t)(handle); // (non-dispatchable handles: 64-bit values or pointers)
}

// ---- the census (state machine: OnPresent; recording detours only while g_state == 2) ----
enum class Ev : uint8_t
{
    BeginRp,
    EndRp,
    Pipe,
    Viewport,
    Scissor,
    Draw,
    DrawIndexed,
    DrawIndirect,
    DrawIndexedIndirect,
    Dispatch,
    DispatchIndirect,
    Copy,
    Blit,
    Clear,
    BufferToImage,
    Barrier,
    ClearDepth,
};
struct Event
{
    Ev type = Ev::Draw;
    uint32_t n = 0;        // repeat count (draws / dispatches merged with the same pipeline and arguments) or region count
    uint64_t a = 0, b = 0; // handles
    uint32_t u[4] = {};    // extents, groups, layouts
    float f[4] = {};       // viewport
};
struct CbRecord
{
    uint64_t cb = 0;
    DWORD thread = 0;
    bool begunInCensus = false, ended = false;
    uint32_t order = 0;    // begin order in the census
    uint64_t gfx = 0, cmp = 0; // the bound pipelines
    uint32_t draws = 0, dispatches = 0, passes = 0;
    std::vector<Event> ev;
};
struct SubmitRecord
{
    uint64_t queue = 0;
    DWORD thread = 0;
    uint32_t frame = 0, waits = 0, signals = 0;
    bool fence = false;
    std::vector<CbRecord*> cbs;
    std::vector<uint64_t> unknown; // command buffers submitted that weren't recorded in the census window
};
std::atomic<int> g_state{0}; // 0 idle, 1 armed (starts at the next present), 2 recording, 3 writing
std::mutex g_recMutex;       // the records below
std::unordered_map<uint64_t, CbRecord*> g_open; // command buffer -> its current record
std::vector<std::unique_ptr<CbRecord>> g_records;
std::vector<SubmitRecord> g_submits;
uint32_t g_frame = 0, g_beginOrder = 0;
// THE TIMELINE (2026-12-30, the Vulkan render pose lag: which frame update a present shows) -- presents, the game's frame updates
// (stereo.cpp's, through NoteFrameUpdate), command buffer begins and submits on one clock (perf ticks). Under g_recMutex.
enum class MarkKind : uint8_t
{
    Present,
    FrameUpdate,
    CbBegin,
    Submit,
};
struct Mark
{
    long long t = 0;
    MarkKind kind = MarkKind::Present;
    DWORD thread = 0;
    uint64_t a = 0; // present: its number in the census; frame update: its seq; cb begin: the record's order; submit: its index
    int b = 0;      // frame update: the eye (-1 none), + 10 when stereo; submit: its command buffer count
};
std::vector<Mark> g_marks;
long long g_censusStartPerf = 0;
void MarkLocked(MarkKind kind, uint64_t a, int b)
{
    if (g_marks.size() < 20000)
        g_marks.push_back(Mark{perf::Now(), kind, GetCurrentThreadId(), a, b});
}
std::atomic<long long> g_eventCount{0};
constexpr long long kMaxEvents = 600000;
std::atomic<long long> g_mapCalls{0}, g_mapBytes{0}, g_flushCalls{0}, g_unmapCalls{0};
std::atomic<unsigned> g_censusNumber{0};
unsigned long long g_censusStart = 0;
bool g_autoDone = false;
unsigned long long g_firstStereo = 0;

// (2026-12-30, retest4 review 1: recording ends by itself 2 s after it began -- state 4, finished at the next present -- so a census
// armed while the game stops presenting can't keep every render thread on g_recMutex or grow without end)
constexpr unsigned long long kMaxRecordMs = 2000;
bool g_timedOut = false; // (under g_recMutex)
bool Recording() { return g_state.load(std::memory_order_relaxed) == 2; }
// Under g_recMutex, in each recording detour: past the time limit -> state 4 and false (nothing more is recorded).
bool StillRecordingLocked()
{
    if (g_state.load(std::memory_order_relaxed) != 2)
        return false;
    if (GetTickCount64() - g_censusStart <= kMaxRecordMs)
        return true;
    g_timedOut = true;
    g_state.store(4);
    return false;
}

bool Room();

// The command buffer's record (made when it began before the census). Under g_recMutex.
CbRecord* RecordLocked(VkCommandBuffer cb)
{
    if (!StillRecordingLocked())
        return nullptr; // (the time limit passed: nothing more)
    auto it = g_open.find(H(cb));
    if (it != g_open.end())
        return it->second;
    if (!Room())
        return nullptr; // (retest4 review 1: no new record past the event cap)
    g_records.push_back(std::make_unique<CbRecord>());
    CbRecord* r = g_records.back().get();
    r->cb = H(cb);
    r->thread = GetCurrentThreadId();
    r->order = ++g_beginOrder;
    g_open[H(cb)] = r;
    return r;
}

bool Room()
{
    return g_eventCount.load(std::memory_order_relaxed) < kMaxEvents;
}

void Push(CbRecord* r, const Event& e)
{
    if (!r || !Room())
        return;
    r->ev.push_back(e);
    g_eventCount.fetch_add(1, std::memory_order_relaxed);
}

// A draw / dispatch merged with the previous event when it is the same kind with the same pipeline and arguments.
void PushRepeat(CbRecord* r, Event e)
{
    if (!r)
        return;
    if (!r->ev.empty())
    {
        Event& last = r->ev.back();
        if (last.type == e.type && last.a == e.a && memcmp(last.u, e.u, sizeof(e.u)) == 0)
        {
            ++last.n;
            return;
        }
    }
    e.n = 1;
    Push(r, e);
}

// ---- the real functions (MinHook trampolines) ----
#define BPVR_VKCORE_HOOKS(X)                                                                                                           \
    X(vkCreateShaderModule) X(vkDestroyShaderModule) X(vkCreateGraphicsPipelines) X(vkCreateComputePipelines) X(vkDestroyPipeline)      \
    X(vkCreateRenderPass) X(vkCreateFramebuffer) X(vkDestroyFramebuffer) X(vkCreateImage) X(vkDestroyImage) X(vkCreateImageView)       \
    X(vkDestroyImageView) X(vkDestroyPipelineLayout) X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkCmdBeginRenderPass) X(vkCmdEndRenderPass)                 \
    X(vkCmdBindPipeline) X(vkCmdSetViewport) X(vkCmdSetScissor) X(vkCmdDraw) X(vkCmdDrawIndexed) X(vkCmdDrawIndirect)                 \
    X(vkCmdDrawIndexedIndirect) X(vkCmdDispatch) X(vkCmdDispatchIndirect) X(vkCmdCopyImage) X(vkCmdBlitImage)                         \
    X(vkCmdClearColorImage) X(vkCmdClearDepthStencilImage) X(vkCmdCopyBufferToImage) X(vkCmdPipelineBarrier) X(vkQueueSubmit)          \
    X(vkMapMemory) X(vkUnmapMemory) X(vkFlushMappedMemoryRanges) X(vkAllocateMemory) X(vkFreeMemory) X(vkBindBufferMemory) X(vkDestroyBuffer) \
    X(vkUpdateDescriptorSets) X(vkCmdBindDescriptorSets) X(vkCmdBindVertexBuffers) X(vkCmdBindIndexBuffer) X(vkCreatePipelineLayout) X(vkCreateBuffer)

#define BPVR_VKCORE_REAL(name) PFN_##name g_real_##name = nullptr;
BPVR_VKCORE_HOOKS(BPVR_VKCORE_REAL)
#undef BPVR_VKCORE_REAL

// ---- the shader container index ----
// sg_<name>_<kind> holds the blob's address at the preferred base (or the blob itself), g_<name>_<kind>_size its size (nvg.cpp's
// ReadPrintsFrom, the DX11 container's layout; the Vulkan container exports the same names). No C++ objects to unwind here: the
// caller collects the hits. Returns the export count looked at, -1 on a fault.
struct RawBlob
{
    const char* name;
    uint32_t rva, size;
};
int ReadBlobs(const uint8_t* base, RawBlob* out, int cap, int* found)
{
    int looked = 0, n = 0;
    __try
    {
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
        const auto* ex = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + dir.VirtualAddress);
        const auto* names = reinterpret_cast<const uint32_t*>(base + ex->AddressOfNames);
        const auto* ords = reinterpret_cast<const uint16_t*>(base + ex->AddressOfNameOrdinals);
        const auto* funcs = reinterpret_cast<const uint32_t*>(base + ex->AddressOfFunctions);
        const uint64_t imageBase = nt->OptionalHeader.ImageBase;
        const uint32_t imageSize = nt->OptionalHeader.SizeOfImage;
        for (uint32_t i = 0; i < ex->NumberOfNames && n < cap; ++i)
        {
            const char* sym = reinterpret_cast<const char*>(base + names[i]);
            if (strncmp(sym, "sg_", 3) != 0)
                continue;
            ++looked;
            char sizeSym[160];
            if (snprintf(sizeSym, sizeof(sizeSym), "g_%s_size", sym + 3) >= static_cast<int>(sizeof(sizeSym)))
                continue;
            uint32_t lo = 0, hi = ex->NumberOfNames, sizeRva = 0; // (names are sorted)
            while (lo < hi)
            {
                const uint32_t mid = (lo + hi) / 2;
                const int c = strcmp(reinterpret_cast<const char*>(base + names[mid]), sizeSym);
                if (!c)
                {
                    sizeRva = funcs[ords[mid]];
                    break;
                }
                if (c < 0)
                    lo = mid + 1;
                else
                    hi = mid;
            }
            const uint32_t rva = funcs[ords[i]];
            if (!sizeRva || !rva)
                continue;
            const uint32_t size = *reinterpret_cast<const uint32_t*>(base + sizeRva);
            uint64_t dataRva = rva;
            if (*reinterpret_cast<const uint32_t*>(base + rva) != 0x07230203u) // (not the SPIR-V magic: the blob's address)
            {
                const uint64_t va = *reinterpret_cast<const uint64_t*>(base + rva);
                dataRva = va - imageBase;
            }
            if (size < 20 || (size & 3) || dataRva + size > imageSize || *reinterpret_cast<const uint32_t*>(base + dataRva) != 0x07230203u)
                continue;
            out[n].name = sym + 3;
            out[n].rva = static_cast<uint32_t>(dataRva);
            out[n].size = size;
            ++n;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return -1;
    }
    *found = n;
    return looked;
}

void BuildIndex()
{
    const std::string path = ModuleFolder() + "shadercontainer_engine_win64_f_vulkan.dll";
    HMODULE h = LoadLibraryExA(path.c_str(), nullptr, LOAD_LIBRARY_AS_IMAGE_RESOURCE | LOAD_LIBRARY_AS_DATAFILE);
    if (!h)
    {
        BPVR_ERROR("vulkan core: the Vulkan shader container couldn't be mapped (%lu): shaders stay unnamed", GetLastError());
        return;
    }
    const auto* base = reinterpret_cast<const uint8_t*>(reinterpret_cast<uintptr_t>(h) & ~static_cast<uintptr_t>(3));
    std::vector<RawBlob> raw(8192);
    int found = 0;
    const int looked = ReadBlobs(base, raw.data(), static_cast<int>(raw.size()), &found);
    if (looked < 0)
    {
        BPVR_ERROR("vulkan core: reading the Vulkan shader container's exports faulted: shaders stay unnamed");
        return;
    }
    g_names.reserve(found);
    g_blobOf.reserve(found);
    for (int i = 0; i < found; ++i)
    {
        g_names.emplace_back(raw[i].name);
        g_blobOf.emplace_back(raw[i].rva, raw[i].size);
        g_bySize[raw[i].size].push_back(Blob{raw[i].rva, static_cast<int>(g_names.size() - 1)});
    }
    g_base = base; // (kept mapped: the blobs are compared at every vkCreateShaderModule)
    g_indexReady.store(true, std::memory_order_release);
    BPVR_LOG("vulkan core: %d SPIR-V shaders indexed from the Vulkan shader container (%d sg_ exports, %zu sizes)", found, looked, g_bySize.size());
}

int NameOf(const uint32_t* code, size_t size)
{
    if (!g_indexReady.load(std::memory_order_acquire) || !code || size < 20)
        return -1;
    auto it = g_bySize.find(static_cast<uint32_t>(size));
    if (it == g_bySize.end())
        return -1;
    for (const Blob& b : it->second)
        if (memcmp(g_base + b.rva, code, size) == 0)
            return b.name;
    return -1;
}

const char* Name(int i) { return i >= 0 && i < static_cast<int>(g_names.size()) ? g_names[i].c_str() : "?"; }

// ---- creation / destruction detours (always on) ----
VkResult VKAPI_CALL HCreateShaderModule(VkDevice d, const VkShaderModuleCreateInfo* ci, const VkAllocationCallbacks* a, VkShaderModule* out)
{
    const VkResult r = g_real_vkCreateShaderModule(d, ci, a, out);
    if (r == VK_SUCCESS && out && ci)
    {
        const int name = NameOf(ci->pCode, ci->codeSize);
        g_modulesMade.fetch_add(1, std::memory_order_relaxed);
        if (name >= 0)
        {
            g_modulesNamed.fetch_add(1, std::memory_order_relaxed);
            if (strcmp(Name(name), "SSBC_ComputeAO_cs") == 0)
                vkao::NoteModule(ci, *out, vkao::kAo); // (AO: THE EYE'S FRUSTUM, 2026-12-30: the game's AO compute shader kept)
            else if (strcmp(Name(name), "DeferredLightingTilingGenRectList_cs") == 0 ||
                     strcmp(Name(name), "DeferredLightingTilingGenRectList_UseWaterTiles_cs") == 0) // (suntest.exe: these two; a sky
                                                                                                    // occlusion shader shares the shape)
                vkao::NoteModule(ci, *out, vkao::kSun); // (SUN TILES: THE EYE'S FRUSTUM, 2026-12-30: the tile classification kept)
            else if (strncmp(Name(name), "TemporalAA_", 11) == 0 && strstr(Name(name), "_ps"))
                vktaa::NoteModule(ci, *out, Name(name)); // (TAA HISTORY IN MOTION, 2026-12-30: the game's TAA pixel shaders kept)
        }
        else
        {
            vkglass::NoteShaderModule(ci, *out); // (GLASS NEAR THE EYE, 2026-12-30: a forge material module with the glass shape kept)
            vknvgcut::NoteModule(ci, *out);      // (NVGCUT, 2026-12-31: a forge module's words kept while it lives -- the kill twins')
        }
        std::unique_lock<std::shared_mutex> lock(g_objMutex);
        g_modules[H64(*out)] = name;
    }
    return r;
}

void VKAPI_CALL HDestroyShaderModule(VkDevice d, VkShaderModule m, const VkAllocationCallbacks* a)
{
    if (m)
    {
        vkglass::ForgetShaderModule(m);
        vkao::ForgetModule(m);
        vktaa::ForgetModule(m);
        vknvgcut::ForgetModule(m); // (NVGCUT, 2026-12-31)
        {
            std::unique_lock<std::shared_mutex> lock(g_objMutex);
            g_modules.erase(H64(m));
        }
        if (vkglass::DeferDestroy(d, H64(m)))
            return; // (GLASS NEAR THE EYE: a glass pipeline copy still names it -- destroyed when the last one goes)
    }
    g_real_vkDestroyShaderModule(d, m, a);
}

// (2026-12-30, GLASS NEAR THE EYE: a layout a glass pipeline copy still names is destroyed later, by vkglass)
void VKAPI_CALL HDestroyPipelineLayout(VkDevice d, VkPipelineLayout l, const VkAllocationCallbacks* a)
{
    // (2026-12-31, VULKAN HUD CAPTURE: its set-0 layout forgotten -- the game is done with it, whatever vkglass defers below)
    if (l)
        vkhudcap::ForgetPipelineLayout(l);
    if (l && vkglass::DeferDestroy(d, H64(l)))
        return;
    g_real_vkDestroyPipelineLayout(d, l, a);
}

// VULKAN HUD CAPTURE (2026-12-31; user: "Port it"; vkhudcap.h): a pipeline layout's set-0 descriptor set layout kept -- the capture
// allocates its set-0 twins (the soft-mask rows / distance-field constants remapped for the panel) with it. (A 45th detour; the game
// imports vkCreatePipelineLayout.)
VkResult VKAPI_CALL HCreatePipelineLayout(VkDevice d, const VkPipelineLayoutCreateInfo* ci, const VkAllocationCallbacks* a, VkPipelineLayout* out)
{
    const VkResult r = g_real_vkCreatePipelineLayout(d, ci, a, out);
    if (r == VK_SUCCESS && out && ci)
        vkhudcap::NotePipelineLayout(*out, ci);
    return r;
}

int ModuleName(VkShaderModule m) // (under g_objMutex)
{
    auto it = g_modules.find(H64(m));
    return it != g_modules.end() ? it->second : -1;
}

VkResult VKAPI_CALL HCreateGraphicsPipelines(VkDevice d, VkPipelineCache cache, uint32_t n, const VkGraphicsPipelineCreateInfo* ci,
                                             const VkAllocationCallbacks* a, VkPipeline* out)
{
    const VkResult r = g_real_vkCreateGraphicsPipelines(d, cache, n, ci, a, out);
    if (!out || !ci || (r != VK_SUCCESS && r != VK_PIPELINE_COMPILE_REQUIRED))
        return r;
    for (uint32_t i = 0; i < n; ++i) // (GLASS NEAR THE EYE, 2026-12-30: a pipeline from a glass-shaped module, its create info copied)
        if (out[i])
        {
            vkglass::NotePipeline(d, ci[i], out[i]);
            vktaa::NotePipeline(d, ci[i], out[i]); // (TAA HISTORY IN MOTION: a TAA pipeline's create info kept)
        }
    std::vector<vkhudeye::PhoenixInfo> phoenix; // (HUD PER EYE IN THE VULKAN HOST: noted after the lock, below)
    std::vector<std::pair<uint32_t, const char*>> nvgPipes; // (NIGHT VISION IN THE VULKAN HOST: lighting / thermal pipelines, after the lock)
    std::vector<uint32_t> forge; // (NVGCUT, 2026-12-31: pipelines with an unnamed -- forge -- vertex shader, copied after the lock)
    std::unique_lock<std::shared_mutex> lock(g_objMutex);
    for (uint32_t i = 0; i < n; ++i)
    {
        if (!out[i])
            continue;
        PipeInfo p;
        p.id = g_nextPipeId.fetch_add(1, std::memory_order_relaxed);
        p.renderPass = H64(ci[i].renderPass);
        p.subpass = ci[i].subpass;
        for (uint32_t s = 0; s < ci[i].stageCount && ci[i].pStages; ++s)
        {
            const VkPipelineShaderStageCreateInfo& st = ci[i].pStages[s];
            const int name = ModuleName(st.module);
            if (st.stage == VK_SHADER_STAGE_VERTEX_BIT)
            {
                p.vs = name;
                p.vsModule = H64(st.module);
            }
            else if (st.stage == VK_SHADER_STAGE_FRAGMENT_BIT)
            {
                p.ps = name;
                p.psModule = H64(st.module);
            }
            else if (st.stage == VK_SHADER_STAGE_GEOMETRY_BIT)
                p.gs = name;
        }
        if (ci[i].pDynamicState)
            for (uint32_t k = 0; k < ci[i].pDynamicState->dynamicStateCount; ++k)
            {
                const VkDynamicState ds = ci[i].pDynamicState->pDynamicStates[k];
                p.dynViewport |= ds == VK_DYNAMIC_STATE_VIEWPORT;
                p.dynScissor |= ds == VK_DYNAMIC_STATE_SCISSOR;
            }
        if (!p.dynViewport && ci[i].pViewportState && ci[i].pViewportState->viewportCount && ci[i].pViewportState->pViewports)
        {
            p.staticViewport = ci[i].pViewportState->pViewports[0];
            p.haveStaticViewport = true;
        }
        g_pipes[H64(out[i])] = p;
        g_pipesMade.fetch_add(1, std::memory_order_relaxed);
        if (p.vs < 0 && p.vsModule)
            forge.push_back(i);
        // HUD PER EYE IN THE VULKAN HOST (2026-12-30; vkhudeye.h): a Phoenix (UI) pipeline -- its vertex shader Phoenix_VS_* -- noted with
        // its dynamic viewport / scissor flags (the shift needs both; census 2 never printed the scissor's) after this lock is let go
        if (p.vs >= 0 && strncmp(Name(p.vs), "Phoenix_VS_", 11) == 0)
        {
            vkhudeye::PhoenixInfo x;
            x.pipeline = H64(out[i]);
            x.renderPass = p.renderPass;
            x.layout = H64(ci[i].layout); // (2026-12-31, VULKAN HUD CAPTURE: the twins' set-0 layout comes from it)
            x.id = p.id;
            x.vs = Name(p.vs);
            x.ps = p.ps >= 0 || p.psModule ? Name(p.ps) : "(none)";
            x.dynViewport = p.dynViewport;
            x.dynScissor = p.dynScissor;
            if (const VkPipelineDepthStencilStateCreateInfo* ds = ci[i].pDepthStencilState)
            {
                x.depthTest = ds->depthTestEnable ? 1 : 0;
                x.depthWrite = ds->depthWriteEnable ? 1 : 0;
                x.stencilTest = ds->stencilTestEnable ? 1 : 0;
            }
            phoenix.push_back(x);
        }
        // NIGHT VISION IN THE VULKAN HOST (2026-12-30; vknvg.h): a lighting pipeline (fragment shader HDRLighting* / HDRDisplay_*: the vision's
        // detection at its bind, an NV one's create info kept for its lens twins) or a thermal pass one (DepthRangeBlur_ThermalVertical_*:
        // the thermal look's twins) -- by the container's name of its fragment shader (g_names lives as long as the session)
        if (p.ps >= 0)
        {
            const char* fn = Name(p.ps);
            if (strncmp(fn, "HDRLighting", 11) == 0 || strncmp(fn, "HDRDisplay_", 11) == 0 || strncmp(fn, "DepthRangeBlur_ThermalVertical_", 31) == 0)
                nvgPipes.push_back({i, fn});
        }
    }
    lock.unlock();
    for (const vkhudeye::PhoenixInfo& x : phoenix)
    {
        vkhudeye::NotePhoenix(x); // (its log, its table; vkcore's lock not held: it asks for the render pass's shape)
        vkhudcap::NotePipeline(x); // (2026-12-31, VULKAN HUD CAPTURE: its layout, shader family and dynamic state -- lock-free reads)
    }
    for (const auto& x : nvgPipes)
        vknvg::NotePipeline(d, ci[x.first], out[x.first], x.second); // (its create info deep-copied while the game's is valid: in this call)
    for (uint32_t i : forge)
        vknvgcut::NotePipeline(d, ci[i], out[i]); // (NVGCUT: a goggle pipeline's kill twins are made from this copy, once learnt)
    return r;
}

VkResult VKAPI_CALL HCreateComputePipelines(VkDevice d, VkPipelineCache cache, uint32_t n, const VkComputePipelineCreateInfo* ci,
                                            const VkAllocationCallbacks* a, VkPipeline* out)
{
    const VkResult r = g_real_vkCreateComputePipelines(d, cache, n, ci, a, out);
    if (!out || !ci || (r != VK_SUCCESS && r != VK_PIPELINE_COMPILE_REQUIRED))
        return r;
    for (uint32_t i = 0; i < n; ++i) // (AO: THE EYE'S FRUSTUM: the game's SSBC_ComputeAO_cs pipeline noted)
        if (out[i])
            vkao::NotePipeline(d, ci[i], out[i]);
    std::unique_lock<std::shared_mutex> lock(g_objMutex);
    for (uint32_t i = 0; i < n; ++i)
    {
        if (!out[i])
            continue;
        PipeInfo p;
        p.id = g_nextPipeId.fetch_add(1, std::memory_order_relaxed);
        p.compute = true;
        p.cs = ModuleName(ci[i].stage.module);
        p.csModule = H64(ci[i].stage.module);
        // (NVGCUT, 2026-12-31: the culling pipelines -- a dispatch of one writes the args the slot pass reads; g_names never changes)
        if (p.cs >= 0 && (strncmp(Name(p.cs), "ClusteredInstanceCulling", 24) == 0 || strncmp(Name(p.cs), "IndexedInstanceCulling", 22) == 0 ||
                          strncmp(Name(p.cs), "FillBatchInstanceBuffer", 23) == 0))
            vknvgcut::NoteCulling(out[i]);
        g_pipes[H64(out[i])] = p;
        g_pipesMade.fetch_add(1, std::memory_order_relaxed);
    }
    return r;
}

void VKAPI_CALL HDestroyPipeline(VkDevice d, VkPipeline p, const VkAllocationCallbacks* a)
{
    if (p)
    {
        vkglass::ForgetPipeline(p); // (GLASS NEAR THE EYE: its twin retired)
        vktaa::ForgetPipeline(p);   // (TAA HISTORY IN MOTION: its twins retired)
        vkao::ForgetPipeline(p);    // (AO: THE EYE'S FRUSTUM: its copies retired)
        vkhudeye::ForgetPhoenix(p); // (HUD PER EYE IN THE VULKAN HOST: a Phoenix pipeline forgotten -- lock-free for the rest)
        vknvg::ForgetPipeline(p);   // (NIGHT VISION IN THE VULKAN HOST: a lighting / thermal pipeline's twins retired -- lock-free for the rest)
        vkhudcap::ForgetPipeline(p); // (VULKAN HUD CAPTURE, 2026-12-31: a Phoenix pipeline forgotten -- lock-free for the rest)
        vknvgcut::ForgetPipeline(p); // (NVGCUT, 2026-12-31: its copy and kill twins retired)
        std::unique_lock<std::shared_mutex> lock(g_objMutex);
        g_pipes.erase(H64(p));
    }
    g_real_vkDestroyPipeline(d, p, a);
}

VkResult VKAPI_CALL HCreateRenderPass(VkDevice d, const VkRenderPassCreateInfo* ci, const VkAllocationCallbacks* a, VkRenderPass* out)
{
    const VkResult r = g_real_vkCreateRenderPass(d, ci, a, out);
    if (r == VK_SUCCESS && out && ci)
    {
        RpInfo rp;
        rp.id = g_nextRpId.fetch_add(1, std::memory_order_relaxed);
        rp.subpasses = ci->subpassCount;
        for (uint32_t i = 0; i < ci->attachmentCount && ci->pAttachments; ++i)
        {
            const VkAttachmentDescription& at = ci->pAttachments[i];
            rp.attachments.push_back(RpAttachment{at.format, static_cast<uint32_t>(at.samples), at.loadOp, at.storeOp, at.finalLayout, at.initialLayout});
        }
        {
            std::unique_lock<std::shared_mutex> lock(g_objMutex);
            g_rps[H64(*out)] = std::move(rp);
        }
        // (2026-12-31, VULKAN HUD CAPTURE: a HUD-shaped render pass deep-copied while the game's create info is valid -- the panel's
        // redraw pass is made from it, compatible with every Phoenix pipeline; outside the object lock)
        vkhudcap::NoteRenderPass(*out, ci);
    }
    return r;
}

VkResult VKAPI_CALL HCreateFramebuffer(VkDevice d, const VkFramebufferCreateInfo* ci, const VkAllocationCallbacks* a, VkFramebuffer* out)
{
    const VkResult r = g_real_vkCreateFramebuffer(d, ci, a, out);
    if (r == VK_SUCCESS && out && ci)
    {
        FbInfo fb;
        fb.renderPass = H64(ci->renderPass);
        fb.width = ci->width;
        fb.height = ci->height;
        fb.layers = ci->layers;
        if (!(ci->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT))
            for (uint32_t i = 0; i < ci->attachmentCount && ci->pAttachments; ++i)
                fb.views.push_back(H64(ci->pAttachments[i]));
        std::unique_lock<std::shared_mutex> lock(g_objMutex);
        g_fbs[H64(*out)] = std::move(fb);
        g_fbMade.fetch_add(1, std::memory_order_relaxed);
    }
    return r;
}

void VKAPI_CALL HDestroyFramebuffer(VkDevice d, VkFramebuffer f, const VkAllocationCallbacks* a)
{
    if (f)
    {
        std::unique_lock<std::shared_mutex> lock(g_objMutex);
        g_fbs.erase(H64(f));
        g_fbGone.fetch_add(1, std::memory_order_relaxed);
    }
    g_real_vkDestroyFramebuffer(d, f, a);
}

VkResult VKAPI_CALL HCreateImage(VkDevice d, const VkImageCreateInfo* ci, const VkAllocationCallbacks* a, VkImage* out)
{
    const VkResult r = g_real_vkCreateImage(d, ci, a, out);
    if (r == VK_SUCCESS && out && ci)
    {
        ImgInfo im;
        im.id = g_nextImageId.fetch_add(1, std::memory_order_relaxed);
        im.format = ci->format;
        im.extent = ci->extent;
        im.mips = ci->mipLevels;
        im.layers = ci->arrayLayers;
        im.samples = static_cast<uint32_t>(ci->samples);
        im.usage = ci->usage;
        im.flags = ci->flags;
        // (PER-VIEW FEATURE BANKS, featurebank.h, 2026-12-30: the creation stack tallied while its setting is on and the scope output
        // live -- who still rebuilds images per view; outside the lock. Otherwise one relaxed load.)
        featurebank::NoteCreation(ci->extent.width, ci->extent.height, ci->extent.depth, static_cast<uint32_t>(ci->format), ci->usage);
        std::unique_lock<std::shared_mutex> lock(g_objMutex);
        g_images[H64(*out)] = im;
        g_imgMade.fetch_add(1, std::memory_order_relaxed);
    }
    return r;
}

void VKAPI_CALL HDestroyImage(VkDevice d, VkImage i, const VkAllocationCallbacks* a)
{
    if (i)
    {
        std::unique_lock<std::shared_mutex> lock(g_objMutex);
        g_images.erase(H64(i));
        g_imgGone.fetch_add(1, std::memory_order_relaxed);
    }
    g_real_vkDestroyImage(d, i, a);
}

VkResult VKAPI_CALL HCreateImageView(VkDevice d, const VkImageViewCreateInfo* ci, const VkAllocationCallbacks* a, VkImageView* out)
{
    const VkResult r = g_real_vkCreateImageView(d, ci, a, out);
    if (r == VK_SUCCESS && out && ci)
    {
        std::unique_lock<std::shared_mutex> lock(g_objMutex);
        g_views[H64(*out)] = H64(ci->image);
    }
    return r;
}

void VKAPI_CALL HDestroyImageView(VkDevice d, VkImageView v, const VkAllocationCallbacks* a)
{
    if (v)
    {
        std::unique_lock<std::shared_mutex> lock(g_objMutex);
        g_views.erase(H64(v));
    }
    g_real_vkDestroyImageView(d, v, a);
}

// ---- recording detours (the census only) ----
VkResult VKAPI_CALL HBeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo* bi)
{
    if (Recording())
    {
        std::lock_guard<std::mutex> lock(g_recMutex);
        if (!StillRecordingLocked() || !Room())
            return g_real_vkBeginCommandBuffer(cb, bi);
        g_records.push_back(std::make_unique<CbRecord>());
        CbRecord* r = g_records.back().get();
        r->cb = H(cb);
        r->thread = GetCurrentThreadId();
        r->begunInCensus = true;
        r->order = ++g_beginOrder;
        MarkLocked(MarkKind::CbBegin, r->order, 0);
        g_open[H(cb)] = r; // (a new recording: the old record stays with the submit that took it)
    }
    // (HUD PER EYE IN THE VULKAN HOST, 2026-12-30: the buffer's slot -- the game's viewport, scissor, pipeline and set 0 -- claimed)
    if (vkhudeye::Tracking())
        vkhudeye::OnBeginCommandBuffer(cb);
    // (VULKAN HUD CAPTURE, 2026-12-31: the buffer's slot claimed / cleared while tracking -- else one it still holds released -- and a
    // redraw recorded in its earlier recording dropped: that recording is never executed. Two relaxed loads when nothing is held.)
    // (2026-12-31, the Vulkan review: and its begin flags -- a redraw's frame slot in a buffer not begun ONE_TIME_SUBMIT is freed only
    // once the buffer is begun again)
    if (vkhudcap::Tracking() || vkhudcap::HasState())
        vkhudcap::OnBeginCommandBuffer(cb, bi ? bi->flags : 0);
    vknvg::OnCommandBufferBoundary(cb); // (NIGHT VISION IN THE VULKAN HOST, 2026-12-30: no lighting pipeline bound yet, 2026-12-31: no
                                        // watched pass open -- one thread_local load)
    vknvgcut::OnBeginCommandBuffer(cb); // (NVGCUT, 2026-12-31: tracked while learning / the cut is on -- one relaxed load otherwise)
    return g_real_vkBeginCommandBuffer(cb, bi);
}

VkResult VKAPI_CALL HEndCommandBuffer(VkCommandBuffer cb)
{
    if (Recording())
    {
        std::lock_guard<std::mutex> lock(g_recMutex);
        if (CbRecord* r = RecordLocked(cb))
            r->ended = true;
    }
    // (VULKAN HUD CAPTURE, 2026-12-31; vkhudcap.h: a command buffer with HUD draws -> the wanted page's runs redrawn into our panel at
    // its end, BEFORE vkhudeye releases its slot and before the real end -- no render pass is open here; then our slot released)
    if (vkhudcap::Tracking() || vkhudcap::HasState())
        vkhudcap::BeforeEndCommandBuffer(cb);
    vkhudeye::OnEndCommandBuffer(cb); // (HUD PER EYE: its slot released -- one relaxed load when none is held)
    vknvg::OnCommandBufferBoundary(cb); // (NIGHT VISION IN THE VULKAN HOST: one thread_local load)
    if (vknvgcut::Tracked(cb))
        vknvgcut::OnEndCommandBuffer(cb); // (NVGCUT, 2026-12-31)
    return g_real_vkEndCommandBuffer(cb);
}

void VKAPI_CALL HCmdBeginRenderPass(VkCommandBuffer cb, const VkRenderPassBeginInfo* bi, VkSubpassContents contents)
{
    if (Recording() && bi)
    {
        std::lock_guard<std::mutex> lock(g_recMutex);
        CbRecord* r = RecordLocked(cb);
        Event e;
        e.type = Ev::BeginRp;
        e.a = H64(bi->framebuffer);
        e.b = H64(bi->renderPass);
        e.u[0] = static_cast<uint32_t>(bi->renderArea.offset.x);
        e.u[1] = static_cast<uint32_t>(bi->renderArea.offset.y);
        e.u[2] = bi->renderArea.extent.width;
        e.u[3] = bi->renderArea.extent.height;
        e.n = bi->clearValueCount;
        if (r)
            ++r->passes;
        Push(r, e);
    }
    // SCOPE CAPTURE (vkscope.h, 2026-12-30; census 2): our scope view's HUD pass -- its finished image (n x n A2B10G10R10, LOAD) with a
    // depth attachment, n = our view's side this frame -- is the first of its kind in the frame: the image copied out right before it
    // (the CAS output; the HUD isn't drawn yet). Once a frame.
    // THE MAIN VIEW'S PICTURE BACK (vkscope.h): while our view is on the main output, the main view's HUD pass (a frame-sized
    // A2B10G10R10 LOAD colour attachment with a depth one) noted per command buffer; HQueueSubmit hands it on when that buffer goes in.
    if (bi && bi->framebuffer && vkscope::MainFix() && bi->renderArea.extent.width >= 512 && bi->renderArea.extent.height >= 512 &&
        !(bi->renderArea.extent.width == bi->renderArea.extent.height && bi->renderArea.extent.width < 1500)) // (not our square scope view)
    {
        std::shared_lock<std::shared_mutex> lock(g_objMutex);
        auto fb = g_fbs.find(H64(bi->framebuffer));
        auto rp = g_rps.find(H64(bi->renderPass));
        if (fb != g_fbs.end() && rp != g_rps.end() && fb->second.views.size() >= 2 && rp->second.attachments.size() >= 2 &&
            fb->second.width == bi->renderArea.extent.width && fb->second.height == bi->renderArea.extent.height)
        {
            const RpAttachment& a0 = rp->second.attachments[0];
            const VkFormat f1 = rp->second.attachments[1].format;
            const bool depth = f1 == VK_FORMAT_D32_SFLOAT_S8_UINT || f1 == VK_FORMAT_D24_UNORM_S8_UINT || f1 == VK_FORMAT_D32_SFLOAT || f1 == VK_FORMAT_D16_UNORM;
            auto v = g_views.find(fb->second.views[0]);
            if (a0.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 && a0.load == VK_ATTACHMENT_LOAD_OP_LOAD && depth && v != g_views.end())
            {
                std::lock_guard<std::mutex> l2(g_mainFinalMutex);
                g_mainFinalByCb[H(cb)] = MainFinalRec{v->second, static_cast<int>(a0.finalLayout), fb->second.width, fb->second.height};
            }
        }
    }
    if (bi && bi->framebuffer)
    {
        const int n = vkscope::CaptureSize();
        if (n >= 16 && bi->renderArea.extent.width == static_cast<uint32_t>(n) && bi->renderArea.extent.height == static_cast<uint32_t>(n))
        {
            uint64_t image = 0;
            int layout = 0;
            {
                std::shared_lock<std::shared_mutex> lock(g_objMutex);
                auto fb = g_fbs.find(H64(bi->framebuffer));
                auto rp = g_rps.find(H64(bi->renderPass));
                if (fb != g_fbs.end() && rp != g_rps.end() && fb->second.views.size() >= 2 && rp->second.attachments.size() >= 2 &&
                    fb->second.width == static_cast<uint32_t>(n) && fb->second.height == static_cast<uint32_t>(n))
                {
                    const RpAttachment& a0 = rp->second.attachments[0];
                    const VkFormat f1 = rp->second.attachments[1].format;
                    const bool depth = f1 == VK_FORMAT_D32_SFLOAT_S8_UINT || f1 == VK_FORMAT_D24_UNORM_S8_UINT || f1 == VK_FORMAT_D32_SFLOAT ||
                                       f1 == VK_FORMAT_D16_UNORM;
                    if (a0.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 && a0.load == VK_ATTACHMENT_LOAD_OP_LOAD && depth)
                    {
                        auto v = g_views.find(fb->second.views[0]);
                        if (v != g_views.end())
                        {
                            image = v->second;
                            layout = static_cast<int>(a0.initialLayout);
                        }
                    }
                }
            }
            if (image && vkscope::TakeCapture())
            {
                const bool ok = vkhost::RecordScopeCapture(cb, image, layout, static_cast<uint32_t>(n));
                if (ok)
                    vkscope::NoteCaptured(n);
                static std::atomic<int> lines{0};
                if (lines.fetch_add(1) < 5)
                    BPVR_LOG("scope render (Vulkan): our view's finished image %llx (%dx%d, layout %d) %s before its HUD pass", static_cast<unsigned long long>(image),
                             n, n, layout, ok ? "captured" : "NOT captured");
            }
        }
    }
    // (NVGCUT, 2026-12-31: the pass's kind, and -- a culling dispatch since the last one -- the slot pass, outside the render pass)
    if (vknvgcut::Tracked(cb))
        vknvgcut::BeforeBeginRenderPass(cb, bi);
    g_real_vkCmdBeginRenderPass(cb, bi, contents);
    // HUD PER EYE IN THE VULKAN HOST (2026-12-30; vkhudeye.h): a HUD-shaped pass recognised (its render pass's shape cached), the shift
    // applied when the pipeline carried over is Phoenix
    if (vkhudeye::Tracking())
        vkhudeye::AfterBeginRenderPass(cb, bi);
    // (VULKAN HUD CAPTURE, 2026-12-31; vkhudcap.h: a HUD pass recognised -- its render area, the render pass for our panel's copy -- or
    // a stencil-clear pass after one: a mask-scope marker. 2026-12-31, the integration review: also while a buffer begun when tracking
    // is still recording -- its passes kept straight to its end)
    if (vkhudcap::Tracking() || vkhudcap::HasState())
        vkhudcap::AfterBeginRenderPass(cb, bi);
    // NIGHT VISION IN THE VULKAN HOST (2026-12-30; vknvg.h): the render area for this thread's command buffer -- the lighting pass's frame.
    // (2026-12-31, THE WATCHED PASSES, the review: and whether this pass is of a kind a lighting / thermal pipeline was made for -- its
    // render pass's kind cached, one probe a pass begin -- so vkCmdBindPipeline looks pipelines up only there. One relaxed load while the
    // vision's detours aren't all on.)
    if (vknvg::Ready())
        vknvg::OnBeginRenderPass(cb, bi);
}

void VKAPI_CALL HCmdEndRenderPass(VkCommandBuffer cb)
{
    if (Recording())
    {
        std::lock_guard<std::mutex> lock(g_recMutex);
        Event e;
        e.type = Ev::EndRp;
        Push(RecordLocked(cb), e);
    }
    // (VULKAN HUD CAPTURE, 2026-12-31: the HUD pass over -- its run split carries on. The integration review: also once tracking went
    // off mid-pass, so the redraw at the buffer's end doesn't find the pass still open)
    if (vkhudcap::Tracking() || vkhudcap::HasState())
        vkhudcap::BeforeEndRenderPass(cb);
    vkhudeye::BeforeEndRenderPass(cb); // (HUD PER EYE: the game's viewport / scissor back -- one thread_local load outside a HUD pass)
    vknvg::OnEndRenderPass(cb); // (NIGHT VISION IN THE VULKAN HOST, 2026-12-31: a watched pass over -- one thread_local load outside one)
    g_real_vkCmdEndRenderPass(cb);
    if (vknvgcut::Tracked(cb))
        vknvgcut::AfterEndRenderPass(cb); // (NVGCUT, 2026-12-31: the learning's gather, outside the render pass)
}

void VKAPI_CALL HCmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p)
{
    if (Recording())
    {
        std::lock_guard<std::mutex> lock(g_recMutex);
        CbRecord* r = RecordLocked(cb);
        if (r && bp == VK_PIPELINE_BIND_POINT_COMPUTE)
            r->cmp = H64(p);
        else if (r)
        {
            r->gfx = H64(p);
            Event e;
            e.type = Ev::Pipe;
            e.a = H64(p);
            Push(r, e);
        }
    }
    // (GLASS NEAR THE EYE, 2026-12-30: the game's glass pipeline -> its twin while the feature is on; the census keeps the game's)
    // (AO: THE EYE'S FRUSTUM, 2026-12-30: the game's SSBC AO compute pipeline -> this eye's copy)
    // (TAA HISTORY IN MOTION, 2026-12-30: a TAA pipeline -> its 2x / 4x twin -- never a glass one, so the order doesn't matter)
    // (NIGHT VISION IN THE VULKAN HOST, 2026-12-30; vknvg.h: a lighting pipeline's bind is the vision's detection and, while armed, the
    // split's state for this command buffer; a thermal pass pipeline -> its white / black hot twin -- neither is a glass / TAA one.
    // 2026-12-31, THE WATCHED PASSES, the review: looked up only inside a render pass of a kind a lighting / thermal pipeline was made
    // for -- one thread_local compare for every other bind; before, a table probe for each of them.)
    VkPipeline bound = bp == VK_PIPELINE_BIND_POINT_GRAPHICS ? vktaa::ForBind(vkglass::ForBind(p)) : vkao::ForBind(p);
    if (bp == VK_PIPELINE_BIND_POINT_GRAPHICS && vknvg::BindWatched(cb))
        bound = vknvg::ForBind(cb, p, bound);
    g_real_vkCmdBindPipeline(cb, bp, bound);
    if (vknvgcut::Tracked(cb))
        vknvgcut::OnBindPipeline(cb, bp, p, bound); // (NVGCUT, 2026-12-31: the game's handle and the one bound -- ours are bound back to it)
    // (HUD PER EYE IN THE VULKAN HOST, 2026-12-30: the game's own pipeline noted for its buffer; in a HUD pass a Phoenix one gets the
    // shifted viewport / scissor, another the game's back -- after the real bind, so they are set with it in force)
    if (bp == VK_PIPELINE_BIND_POINT_GRAPHICS && vkhudeye::Tracking())
        vkhudeye::AfterBindPipeline(cb, p);
    // (VULKAN HUD CAPTURE, 2026-12-31: the game's own pipeline noted for its buffer -- a Phoenix one's draws are recorded in a HUD pass)
    if (bp == VK_PIPELINE_BIND_POINT_GRAPHICS && vkhudcap::Tracking())
        vkhudcap::OnBindPipeline(cb, p);
}

void VKAPI_CALL HCmdSetViewport(VkCommandBuffer cb, uint32_t first, uint32_t count, const VkViewport* v)
{
    if (Recording() && count && v)
    {
        std::lock_guard<std::mutex> lock(g_recMutex);
        Event e;
        e.type = Ev::Viewport;
        e.n = count;
        e.u[0] = first;
        e.f[0] = v[0].x;
        e.f[1] = v[0].y;
        e.f[2] = v[0].width;
        e.f[3] = v[0].height;
        Push(RecordLocked(cb), e);
    }
    // HUD PER EYE IN THE VULKAN HOST (2026-12-30; vkhudeye.h): the game's viewport stored for its buffer; in a HUD pass, with a Phoenix
    // pipeline bound and the viewport the whole area, handed on moved for this frame's eye (the census keeps the game's own values)
    // (NIGHT VISION IN THE VULKAN HOST, 2026-12-30: the game's viewport for this thread's command buffer -- the lighting pass sets it
    // before its bind; one relaxed load while NV through the lenses can't split)
    if (vknvg::Armed())
        vknvg::OnSetViewport(cb, first, count, v);
    // (VULKAN HUD CAPTURE, 2026-12-31: the GAME's viewport for its buffer -- before vkhudeye moves it; a HUD draw is recorded only over
    // the whole target, and the redraw maps the game's own pixels)
    if (vkhudcap::Tracking())
        vkhudcap::OnSetViewport(cb, first, count, v);
    VkViewport moved[16];
    g_real_vkCmdSetViewport(cb, first, count, vkhudeye::Tracking() ? vkhudeye::ForSetViewport(cb, first, count, v, moved, 16) : v);
}

void VKAPI_CALL HCmdSetScissor(VkCommandBuffer cb, uint32_t first, uint32_t count, const VkRect2D* s)
{
    if (Recording() && count && s)
    {
        std::lock_guard<std::mutex> lock(g_recMutex);
        Event e;
        e.type = Ev::Scissor;
        e.n = count;
        e.u[0] = static_cast<uint32_t>(s[0].offset.x);
        e.u[1] = static_cast<uint32_t>(s[0].offset.y);
        e.u[2] = s[0].extent.width;
        e.u[3] = s[0].extent.height;
        Push(RecordLocked(cb), e);
    }
    // (HUD PER EYE IN THE VULKAN HOST: the scissor the same way -- whole pixels, inside the render area)
    // (NIGHT VISION IN THE VULKAN HOST, 2026-12-30: the game's scissor -- the split narrows it to the lens circle and puts this one back)
    if (vknvg::Armed())
        vknvg::OnSetScissor(cb, first, count, s);
    VkRect2D moved[16];
    g_real_vkCmdSetScissor(cb, first, count, vkhudeye::Tracking() ? vkhudeye::ForSetScissor(cb, first, count, s, moved, 16) : s);
}

void RecordDraw(VkCommandBuffer cb, Ev type, uint32_t count, uint32_t instances)
{
    std::lock_guard<std::mutex> lock(g_recMutex);
    CbRecord* r = RecordLocked(cb);
    if (!r)
        return;
    ++r->draws;
    Event e;
    e.type = type;
    e.a = r->gfx;
    e.u[0] = 0; // (merged regardless of the element counts: their sum and the largest go in b / u[1])
    // merge with the previous draw of the same kind and pipeline
    if (!r->ev.empty() && r->ev.back().type == type && r->ev.back().a == r->gfx)
    {
        Event& last = r->ev.back();
        ++last.n;
        last.b += count;
        last.u[1] = (std::max)(last.u[1], instances);
        return;
    }
    e.n = 1;
    e.b = count;
    e.u[1] = instances;
    Push(r, e);
}

void VKAPI_CALL HCmdDraw(VkCommandBuffer cb, uint32_t vc, uint32_t ic, uint32_t fv, uint32_t fi)
{
    if (Recording())
        RecordDraw(cb, Ev::Draw, vc, ic);
    // NV ONLY THROUGH THE LENSES (vknvg.h, 2026-12-30): a lighting pipeline bound in this thread's command buffer while armed -- an NV one
    // in the main lighting pass is drawn as the normal twin + the NV twin inside this eye's lens circle (the census keeps the game's draw).
    // One thread_local compare otherwise.
    if (vknvg::DrawArmed(cb) && vknvg::OnDraw(cb, vc, ic, fv, fi))
        return;
    g_real_vkCmdDraw(cb, vc, ic, fv, fi);
}

void VKAPI_CALL HCmdDrawIndexed(VkCommandBuffer cb, uint32_t xc, uint32_t ic, uint32_t fx, int32_t vo, uint32_t fi)
{
    if (Recording())
        RecordDraw(cb, Ev::DrawIndexed, xc, ic);
    if (vkhudeye::Tracking())
        vkhudeye::BeforeDrawIndexed(cb); // (HUD PER EYE IN THE VULKAN HOST, 2026-12-30: a shifted draw's soft-mask rows moved with it)
    // VULKAN HUD CAPTURE (2026-12-31; vkhudcap.h): a Phoenix draw of a HUD pass recorded for the wrist screen's redraw; true = its
    // element is on the wrist page -- left out of the eyes (the census keeps the game's draw). After vkhudeye's: its in-place soft-mask
    // move happens for every draw, hidden or not, so a block a hidden draw used first is still moved for the visible ones sharing it.
    if (vkhudcap::Tracking() && vkhudcap::OnDrawIndexed(cb, xc, ic, fx, vo, fi))
        return;
    if (vknvgcut::Tracked(cb) && vknvgcut::OnDrawIndexed(cb, xc, ic, fx, vo, fi))
        return; // (NVGCUT, 2026-12-31: a learnt direct goggle part drawn with its kill twin)
    g_real_vkCmdDrawIndexed(cb, xc, ic, fx, vo, fi);
}

// HUD PER EYE IN THE VULKAN HOST (2026-12-30; vkhudeye.h): the graphics descriptor set 0 a command buffer has bound -- the soft masks'
// constants are found from it. Per command buffer (bound sets outlive render passes; the backend rebinds only when its descriptors are
// dirty, vk+2C089B: firstSet 0, 4 sets, no dynamic offsets). The game calls it through its import thunk vk+42C4FD4: the export sees it.
void VKAPI_CALL HCmdBindDescriptorSets(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout layout, uint32_t first, uint32_t n,
                                       const VkDescriptorSet* sets, uint32_t dn, const uint32_t* doffs)
{
    if (bp == VK_PIPELINE_BIND_POINT_GRAPHICS && first == 0 && n && sets && vkhudeye::Tracking())
        vkhudeye::OnBindDescriptorSets(cb, sets[0]);
    // (VULKAN HUD CAPTURE, 2026-12-31: the graphics sets and their layout per command buffer -- the redraw binds them again, set 0 or
    // its twin)
    if (bp == VK_PIPELINE_BIND_POINT_GRAPHICS && n && sets && vkhudcap::Tracking())
        vkhudcap::OnBindDescriptorSets(cb, layout, first, n, sets, dn);
    if (bp == VK_PIPELINE_BIND_POINT_COMPUTE && vknvgcut::Tracked(cb))
        vknvgcut::OnBindComputeSets(cb, layout, first, n, sets, dn, doffs); // (NVGCUT, 2026-12-31: bound back after our compute)
    g_real_vkCmdBindDescriptorSets(cb, bp, layout, first, n, sets, dn, doffs);
}

// VULKAN HUD CAPTURE (2026-12-31; user: "Port it"; vkhudcap.h): the vertex / index buffers a command buffer has bound -- a new vertex
// buffer handle splits the HUD pass into runs (the engine renames every Phoenix buffer each frame: vk+2D70E0), and the redraw binds
// them again. The game calls both through its import thunks (vk+2C0800's replay, types 2 / 3). The 43rd / 44th detours.
void VKAPI_CALL HCmdBindVertexBuffers(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer* b, const VkDeviceSize* o)
{
    if (vkhudcap::Tracking())
        vkhudcap::OnBindVertexBuffers(cb, first, n, b, o);
    g_real_vkCmdBindVertexBuffers(cb, first, n, b, o);
}

void VKAPI_CALL HCmdBindIndexBuffer(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkIndexType t)
{
    if (vkhudcap::Tracking())
        vkhudcap::OnBindIndexBuffer(cb, b, o, t);
    g_real_vkCmdBindIndexBuffer(cb, b, o, t);
}

void VKAPI_CALL HCmdDrawIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s)
{
    if (Recording())
        RecordDraw(cb, Ev::DrawIndirect, n, 0);
    g_real_vkCmdDrawIndirect(cb, b, o, n, s);
}

void VKAPI_CALL HCmdDrawIndexedIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s)
{
    if (Recording())
        RecordDraw(cb, Ev::DrawIndexedIndirect, n, 0);
    g_real_vkCmdDrawIndexedIndirect(cb, b, o, n, s);
    if (vknvgcut::Tracked(cb))
        vknvgcut::AfterDrawIndexedIndirect(cb, b, o, n, s); // (NVGCUT, 2026-12-31: the mirror draw, or the learning's note)
    else if (vknvgcut::Engaged())
        vknvgcut::NoteUntrackedIndirect(b); // (NVGCUT, the flicker's proof counter: a cut-buffer draw we don't follow)
}

void VKAPI_CALL HCmdDispatch(VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z)
{
    if (Recording())
    {
        std::lock_guard<std::mutex> lock(g_recMutex);
        CbRecord* r = RecordLocked(cb);
        if (r)
            ++r->dispatches;
        Event e;
        e.type = Ev::Dispatch;
        e.a = r ? r->cmp : 0;
        e.u[0] = x;
        e.u[1] = y;
        e.u[2] = z;
        PushRepeat(r, e);
    }
    if (vknvgcut::Tracked(cb))
        vknvgcut::OnDispatch(cb); // (NVGCUT, 2026-12-31: a culling dispatch -> the next pass begin's slot pass)
    g_real_vkCmdDispatch(cb, x, y, z);
}

void VKAPI_CALL HCmdDispatchIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o)
{
    if (Recording())
    {
        std::lock_guard<std::mutex> lock(g_recMutex);
        CbRecord* r = RecordLocked(cb);
        if (r)
            ++r->dispatches;
        Event e;
        e.type = Ev::DispatchIndirect;
        e.a = r ? r->cmp : 0;
        PushRepeat(r, e);
    }
    if (vknvgcut::Tracked(cb))
        vknvgcut::OnDispatch(cb); // (NVGCUT, 2026-12-31)
    g_real_vkCmdDispatchIndirect(cb, b, o);
}

void VKAPI_CALL HCmdCopyImage(VkCommandBuffer cb, VkImage src, VkImageLayout sl, VkImage dst, VkImageLayout dl, uint32_t n, const VkImageCopy* reg)
{
    if (Recording())
    {
        std::lock_guard<std::mutex> lock(g_recMutex);
        Event e;
        e.type = Ev::Copy;
        e.a = H64(src);
        e.b = H64(dst);
        e.n = n;
        if (n && reg)
        {
            e.u[0] = reg[0].extent.width;
            e.u[1] = reg[0].extent.height;
            e.u[2] = reg[0].extent.depth;
        }
        Push(RecordLocked(cb), e);
    }
    g_real_vkCmdCopyImage(cb, src, sl, dst, dl, n, reg);
}

void VKAPI_CALL HCmdBlitImage(VkCommandBuffer cb, VkImage src, VkImageLayout sl, VkImage dst, VkImageLayout dl, uint32_t n, const VkImageBlit* reg,
                              VkFilter filter)
{
    if (Recording())
    {
        std::lock_guard<std::mutex> lock(g_recMutex);
        Event e;
        e.type = Ev::Blit;
        e.a = H64(src);
        e.b = H64(dst);
        e.n = n;
        if (n && reg)
        {
            e.u[0] = static_cast<uint32_t>(reg[0].dstOffsets[1].x - reg[0].dstOffsets[0].x);
            e.u[1] = static_cast<uint32_t>(reg[0].dstOffsets[1].y - reg[0].dstOffsets[0].y);
            e.u[2] = reg[0].dstSubresource.mipLevel;
            e.u[3] = static_cast<uint32_t>(filter);
        }
        Push(RecordLocked(cb), e);
    }
    g_real_vkCmdBlitImage(cb, src, sl, dst, dl, n, reg, filter);
}

void VKAPI_CALL HCmdClearColorImage(VkCommandBuffer cb, VkImage i, VkImageLayout l, const VkClearColorValue* c, uint32_t n,
                                    const VkImageSubresourceRange* r)
{
    if (Recording())
    {
        std::lock_guard<std::mutex> lock(g_recMutex);
        Event e;
        e.type = Ev::Clear;
        e.a = H64(i);
        e.n = n;
        Push(RecordLocked(cb), e);
    }
    g_real_vkCmdClearColorImage(cb, i, l, c, n, r);
}

void VKAPI_CALL HCmdClearDepthStencilImage(VkCommandBuffer cb, VkImage i, VkImageLayout l, const VkClearDepthStencilValue* c, uint32_t n,
                                           const VkImageSubresourceRange* r)
{
    if (Recording())
    {
        std::lock_guard<std::mutex> lock(g_recMutex);
        Event e;
        e.type = Ev::ClearDepth;
        e.a = H64(i);
        e.n = n;
        Push(RecordLocked(cb), e);
    }
    g_real_vkCmdClearDepthStencilImage(cb, i, l, c, n, r);
}

void VKAPI_CALL HCmdCopyBufferToImage(VkCommandBuffer cb, VkBuffer b, VkImage i, VkImageLayout l, uint32_t n, const VkBufferImageCopy* reg)
{
    if (Recording())
    {
        std::lock_guard<std::mutex> lock(g_recMutex);
        Event e;
        e.type = Ev::BufferToImage;
        e.b = H64(i);
        e.n = n;
        if (n && reg)
        {
            e.u[0] = reg[0].imageExtent.width;
            e.u[1] = reg[0].imageExtent.height;
        }
        Push(RecordLocked(cb), e);
    }
    g_real_vkCmdCopyBufferToImage(cb, b, i, l, n, reg);
}

void VKAPI_CALL HCmdPipelineBarrier(VkCommandBuffer cb, VkPipelineStageFlags src, VkPipelineStageFlags dst, VkDependencyFlags dep, uint32_t nm,
                                    const VkMemoryBarrier* m, uint32_t nb, const VkBufferMemoryBarrier* b, uint32_t ni,
                                    const VkImageMemoryBarrier* im)
{
    if (Recording() && ni && im)
    {
        std::lock_guard<std::mutex> lock(g_recMutex);
        CbRecord* r = RecordLocked(cb);
        for (uint32_t i = 0; i < ni && i < 8; ++i)
        {
            Event e;
            e.type = Ev::Barrier;
            e.a = H64(im[i].image);
            e.u[0] = static_cast<uint32_t>(im[i].oldLayout);
            e.u[1] = static_cast<uint32_t>(im[i].newLayout);
            e.u[2] = im[i].subresourceRange.baseMipLevel;
            e.n = ni;
            Push(r, e);
        }
    }
    g_real_vkCmdPipelineBarrier(cb, src, dst, dep, nm, m, nb, b, ni, im);
}

VkResult VKAPI_CALL HQueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo* si, VkFence fence)
{
    // (THE MAIN VIEW'S PICTURE BACK, vkscope.h: a command buffer with the main view's HUD pass going in -- its image is this frame's)
    if (si)
    {
        std::lock_guard<std::mutex> lock(g_mainFinalMutex);
        if (!g_mainFinalByCb.empty())
            for (uint32_t i = 0; i < n; ++i)
                for (uint32_t c = 0; c < si[i].commandBufferCount && si[i].pCommandBuffers; ++c)
                {
                    auto it = g_mainFinalByCb.find(H(si[i].pCommandBuffers[c]));
                    if (it != g_mainFinalByCb.end())
                    {
                        vkscope::NoteMainFinal(it->second.image, it->second.layout, it->second.w, it->second.h);
                        g_mainFinalByCb.erase(it);
                    }
                }
    }
    if (Recording() && si)
    {
        std::lock_guard<std::mutex> lock(g_recMutex);
        for (uint32_t i = 0; i < n && StillRecordingLocked() && g_submits.size() < 4096; ++i)
        {
            SubmitRecord s;
            s.queue = H(q);
            s.thread = GetCurrentThreadId();
            s.frame = g_frame;
            s.waits = si[i].waitSemaphoreCount;
            s.signals = si[i].signalSemaphoreCount;
            s.fence = fence != VK_NULL_HANDLE && i + 1 == n;
            for (uint32_t c = 0; c < si[i].commandBufferCount && si[i].pCommandBuffers; ++c)
            {
                auto it = g_open.find(H(si[i].pCommandBuffers[c]));
                if (it != g_open.end())
                    s.cbs.push_back(it->second);
                else
                    s.unknown.push_back(H(si[i].pCommandBuffers[c]));
            }
            MarkLocked(MarkKind::Submit, g_submits.size() + 1, static_cast<int>(s.cbs.size() + s.unknown.size()));
            g_submits.push_back(std::move(s));
        }
    }
    const VkResult r = g_real_vkQueueSubmit(q, n, si, fence);
    // (VULKAN HUD CAPTURE, 2026-12-31; vkhudcap.h: a command buffer holding a recorded redraw went in -> an empty batch with its frame
    // slot's fence on the same queue, while the game still holds it; one relaxed load when none is recorded)
    if (vkhudcap::HasRecordedSlots())
        vkhudcap::AfterQueueSubmit(q, n, si, r);
    return r;
}

VkResult VKAPI_CALL HMapMemory(VkDevice d, VkDeviceMemory m, VkDeviceSize o, VkDeviceSize s, VkMemoryMapFlags f, void** pp)
{
    if (Recording())
    {
        g_mapCalls.fetch_add(1, std::memory_order_relaxed);
        if (s != VK_WHOLE_SIZE)
            g_mapBytes.fetch_add(static_cast<long long>(s), std::memory_order_relaxed);
    }
    const VkResult r = g_real_vkMapMemory(d, m, o, s, f, pp);
    if (r == VK_SUCCESS && pp)
        vkconst::NoteMap(m, o, *pp); // (THE GAME'S CONSTANT BUFFERS: where this memory sits in the address space)
    return r;
}

void VKAPI_CALL HUnmapMemory(VkDevice d, VkDeviceMemory m)
{
    if (Recording())
        g_unmapCalls.fetch_add(1, std::memory_order_relaxed);
    vkconst::NoteUnmap(m);
    g_real_vkUnmapMemory(d, m);
}

VkResult VKAPI_CALL HFlushMappedMemoryRanges(VkDevice d, uint32_t n, const VkMappedMemoryRange* r)
{
    if (Recording())
        g_flushCalls.fetch_add(1, std::memory_order_relaxed);
    return g_real_vkFlushMappedMemoryRanges(d, n, r);
}

// ---- THE GAME'S CONSTANT BUFFERS (vkconst.h, 2026-12-30): memory, buffers and their descriptors, for the AER constant fixes ----
// ---- MEMORY RECYCLING WHILE THE SCOPE VIEW RUNS (2026-12-30; user: "try recycling") ----
// With our scope view's output live the engine's device-wide, size-keyed render-target pool destroys and recreates both views' targets
// every frame (live: ~14,000 images, ~1,600 allocations = 66 GB per 10 s, 91 -> 66 fps): the big frees are followed at once by
// allocations of the same size and type, each one new, cleared memory from the driver. While recycling is on (vkscope::Recycle: the scope
// output live, then 3 s), a free of a large (>= 1 MB) device-local, not host-visible block that this hook allocated plain (no pNext but a
// dedicated-allocation struct, which is dropped so the block can carry any image) is kept instead; an allocation of the same size and
// memory type gets a kept block back. Kept blocks are freed for real when recycling stops, and beyond a 6 GB cap. Every recycled block is
// freed and allocated in vkconst's books as usual.
// (2026-12-30, research_pool.md, checked by disassembly: the churn isn't the descriptor-keyed pool -- its sets persist -- but ~8 single-slot
// "Ensure" caches shared by every view, each re-made when the view's size differs from its own. featurebank.cpp's per-view banks remove
// most of it at its source while "Scope render: keep per-view feature buffers" is on; this recycling stays as it is, the fallback -- for the
// images no bank covers yet, the full-resolution RGBA16F storage image (~72 MB at 2900 x 3104) above all, and with that setting off.)
struct RecycleKey
{
    VkDeviceSize size;
    uint32_t type;
    bool operator<(const RecycleKey& o) const { return size != o.size ? size < o.size : type < o.type; }
};
std::mutex g_recMemMutex;
std::unordered_map<uint64_t, RecycleKey> g_recyclable;     // our plain allocations that may be kept (under g_recMemMutex)
std::map<RecycleKey, std::vector<VkDeviceMemory>> g_kept; // freed by the game, kept (under g_recMemMutex)
VkDeviceSize g_keptBytes = 0;
VkDevice g_recDevice = VK_NULL_HANDLE;
std::atomic<long long> g_recHits{0}, g_recKept{0}, g_recMisses{0};
constexpr VkDeviceSize kRecycleMin = 1ull << 20, kRecycleCap = 6ull << 30;

bool RecyclableType(uint32_t type)
{
    const vkhost::DeviceInfo* dev = vkhost::Device();
    if (!dev || type >= dev->memory.memoryTypeCount)
        return false;
    const VkMemoryPropertyFlags f = dev->memory.memoryTypes[type].propertyFlags;
    return (f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) && !(f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
}

// The pNext chain: only a dedicated-allocation struct (dropped) -- else not recyclable.
bool PlainChain(const VkMemoryAllocateInfo* ai)
{
    for (const VkBaseInStructure* p = static_cast<const VkBaseInStructure*>(ai->pNext); p; p = p->pNext)
        if (p->sType != VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO)
            return false;
    return true;
}

// Present thread (OnPresent): recycling off -> every kept block freed for real.
void RecycleFlush()
{
    std::vector<VkDeviceMemory> all;
    VkDevice dev = VK_NULL_HANDLE;
    {
        std::lock_guard<std::mutex> lock(g_recMemMutex);
        if (g_kept.empty())
            return;
        for (auto& kv : g_kept)
            all.insert(all.end(), kv.second.begin(), kv.second.end());
        g_kept.clear();
        g_keptBytes = 0;
        dev = g_recDevice;
    }
    for (VkDeviceMemory m : all)
        g_real_vkFreeMemory(dev, m, nullptr);
    BPVR_LOG("memory recycling: off -- %zu kept block(s) freed", all.size());
}

VkResult VKAPI_CALL HAllocateMemory(VkDevice d, const VkMemoryAllocateInfo* ai, const VkAllocationCallbacks* a, VkDeviceMemory* m)
{
    // (only while recycling is on: the game's own allocations otherwise untouched -- dedicated ones stay dedicated)
    const bool candidate = ai && m && !a && ai->allocationSize >= kRecycleMin && vkscope::Recycle() && PlainChain(ai) && RecyclableType(ai->memoryTypeIndex);
    if (candidate)
    {
        std::lock_guard<std::mutex> lock(g_recMemMutex);
        auto it = g_kept.find(RecycleKey{ai->allocationSize, ai->memoryTypeIndex});
        if (it != g_kept.end() && !it->second.empty())
        {
            *m = it->second.back();
            it->second.pop_back();
            g_keptBytes -= ai->allocationSize;
            g_recyclable[H64(*m)] = RecycleKey{ai->allocationSize, ai->memoryTypeIndex};
            g_recHits.fetch_add(1, std::memory_order_relaxed);
            vkconst::NoteAllocate(*m, ai);
            return VK_SUCCESS;
        }
        g_recMisses.fetch_add(1, std::memory_order_relaxed);
    }
    VkResult r;
    if (candidate)
    {
        // (plain: the dedicated struct dropped, so a kept block can carry any image of its size later)
        VkMemoryAllocateInfo plain = *ai;
        plain.pNext = nullptr;
        r = g_real_vkAllocateMemory(d, &plain, a, m);
    }
    else
        r = g_real_vkAllocateMemory(d, ai, a, m);
    if (r == VK_SUCCESS && m)
    {
        vkconst::NoteAllocate(*m, ai);
        g_memMade.fetch_add(1, std::memory_order_relaxed);
        g_memBytes.fetch_add(ai ? static_cast<long long>(ai->allocationSize) : 0, std::memory_order_relaxed);
        if (candidate)
        {
            std::lock_guard<std::mutex> lock(g_recMemMutex);
            g_recyclable[H64(*m)] = RecycleKey{ai->allocationSize, ai->memoryTypeIndex};
            g_recDevice = d;
        }
    }
    return r;
}

void VKAPI_CALL HFreeMemory(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks* a)
{
    if (m)
        g_memGone.fetch_add(1, std::memory_order_relaxed);
    vkconst::NoteFree(m);
    if (m && !a)
    {
        std::lock_guard<std::mutex> lock(g_recMemMutex);
        auto it = g_recyclable.find(H64(m));
        if (it != g_recyclable.end())
        {
            const RecycleKey k = it->second;
            g_recyclable.erase(it);
            if (vkscope::Recycle() && g_keptBytes + k.size <= kRecycleCap)
            {
                g_kept[k].push_back(m);
                g_keptBytes += k.size;
                g_recKept.fetch_add(1, std::memory_order_relaxed);
                return; // (kept: handed back at the next allocation of its size and type)
            }
        }
    }
    g_real_vkFreeMemory(d, m, a);
}

VkResult VKAPI_CALL HBindBufferMemory(VkDevice d, VkBuffer b, VkDeviceMemory m, VkDeviceSize o)
{
    const VkResult r = g_real_vkBindBufferMemory(d, b, m, o);
    if (r == VK_SUCCESS)
        vkconst::NoteBindBuffer(b, m, o);
    return r;
}

void VKAPI_CALL HDestroyBuffer(VkDevice d, VkBuffer b, const VkAllocationCallbacks* a)
{
    vkconst::NoteDestroyBuffer(b);
    vknvgcut::ForgetBuffer(b); // (NVGCUT, 2026-12-31: an args buffer's views / mirror retired, no more slot passes on it)
    g_real_vkDestroyBuffer(d, b, a);
}

// NVG LENS CUT IN THE VULKAN HOST (2026-12-31; vknvgcut.h; the 43rd detour): an indirect-args buffer's size and usage -- whether our
// compute may read it through a storage texel view is settled here, never assumed. Passed on unchanged.
VkResult VKAPI_CALL HCreateBuffer(VkDevice d, const VkBufferCreateInfo* ci, const VkAllocationCallbacks* a, VkBuffer* out)
{
    const VkResult r = g_real_vkCreateBuffer(d, ci, a, out);
    if (r == VK_SUCCESS && out && ci)
        vknvgcut::NoteBuffer(*out, ci);
    return r;
}

void VKAPI_CALL HUpdateDescriptorSets(VkDevice d, uint32_t wn, const VkWriteDescriptorSet* w, uint32_t cn, const VkCopyDescriptorSet* c)
{
    vkconst::OnUpdateDescriptorSets(d, wn, w); // (the constant blocks are written by now; the GPU reads them after the submit)
    if (vkhudeye::Tracking())
        vkhudeye::OnUpdateDescriptorSets(wn, w); // (HUD PER EYE IN THE VULKAN HOST, 2026-12-30: the soft-mask blocks of each set noted)
    if (vkhudcap::Tracking())
        vkhudcap::OnUpdateDescriptorSets(wn, w); // (VULKAN HUD CAPTURE, 2026-12-31: binding 6 / 8 / 9 blocks of each set, this frame)
    g_real_vkUpdateDescriptorSets(d, wn, w, cn, c);
}

// ---- the hook table ----
struct Hook
{
    const char* name;
    void* detour;
    void** real;
    void* target = nullptr;
    MH_STATUS created = MH_UNKNOWN;
    bool on = false;
};
#define BPVR_VKCORE_ENTRY(api, detour) {#api, reinterpret_cast<void*>(&detour), reinterpret_cast<void**>(&g_real_##api)}
Hook g_hooks[] = {
    BPVR_VKCORE_ENTRY(vkCreateShaderModule, HCreateShaderModule),
    BPVR_VKCORE_ENTRY(vkDestroyShaderModule, HDestroyShaderModule),
    BPVR_VKCORE_ENTRY(vkCreateGraphicsPipelines, HCreateGraphicsPipelines),
    BPVR_VKCORE_ENTRY(vkCreateComputePipelines, HCreateComputePipelines),
    BPVR_VKCORE_ENTRY(vkDestroyPipeline, HDestroyPipeline),
    BPVR_VKCORE_ENTRY(vkDestroyPipelineLayout, HDestroyPipelineLayout),
    BPVR_VKCORE_ENTRY(vkCreateRenderPass, HCreateRenderPass),
    BPVR_VKCORE_ENTRY(vkCreateFramebuffer, HCreateFramebuffer),
    BPVR_VKCORE_ENTRY(vkDestroyFramebuffer, HDestroyFramebuffer),
    BPVR_VKCORE_ENTRY(vkCreateImage, HCreateImage),
    BPVR_VKCORE_ENTRY(vkDestroyImage, HDestroyImage),
    BPVR_VKCORE_ENTRY(vkCreateImageView, HCreateImageView),
    BPVR_VKCORE_ENTRY(vkDestroyImageView, HDestroyImageView),
    BPVR_VKCORE_ENTRY(vkBeginCommandBuffer, HBeginCommandBuffer),
    BPVR_VKCORE_ENTRY(vkEndCommandBuffer, HEndCommandBuffer),
    BPVR_VKCORE_ENTRY(vkCmdBeginRenderPass, HCmdBeginRenderPass),
    BPVR_VKCORE_ENTRY(vkCmdEndRenderPass, HCmdEndRenderPass),
    BPVR_VKCORE_ENTRY(vkCmdBindPipeline, HCmdBindPipeline),
    BPVR_VKCORE_ENTRY(vkCmdSetViewport, HCmdSetViewport),
    BPVR_VKCORE_ENTRY(vkCmdSetScissor, HCmdSetScissor),
    BPVR_VKCORE_ENTRY(vkCmdDraw, HCmdDraw),
    BPVR_VKCORE_ENTRY(vkCmdDrawIndexed, HCmdDrawIndexed),
    BPVR_VKCORE_ENTRY(vkCmdDrawIndirect, HCmdDrawIndirect),
    BPVR_VKCORE_ENTRY(vkCmdDrawIndexedIndirect, HCmdDrawIndexedIndirect),
    BPVR_VKCORE_ENTRY(vkCmdDispatch, HCmdDispatch),
    BPVR_VKCORE_ENTRY(vkCmdDispatchIndirect, HCmdDispatchIndirect),
    BPVR_VKCORE_ENTRY(vkCmdCopyImage, HCmdCopyImage),
    BPVR_VKCORE_ENTRY(vkCmdBlitImage, HCmdBlitImage),
    BPVR_VKCORE_ENTRY(vkCmdClearColorImage, HCmdClearColorImage),
    BPVR_VKCORE_ENTRY(vkCmdClearDepthStencilImage, HCmdClearDepthStencilImage),
    BPVR_VKCORE_ENTRY(vkCmdCopyBufferToImage, HCmdCopyBufferToImage),
    BPVR_VKCORE_ENTRY(vkCmdPipelineBarrier, HCmdPipelineBarrier),
    BPVR_VKCORE_ENTRY(vkQueueSubmit, HQueueSubmit),
    BPVR_VKCORE_ENTRY(vkMapMemory, HMapMemory),
    BPVR_VKCORE_ENTRY(vkUnmapMemory, HUnmapMemory),
    BPVR_VKCORE_ENTRY(vkFlushMappedMemoryRanges, HFlushMappedMemoryRanges),
    BPVR_VKCORE_ENTRY(vkAllocateMemory, HAllocateMemory),
    BPVR_VKCORE_ENTRY(vkFreeMemory, HFreeMemory),
    BPVR_VKCORE_ENTRY(vkBindBufferMemory, HBindBufferMemory),
    BPVR_VKCORE_ENTRY(vkDestroyBuffer, HDestroyBuffer),
    BPVR_VKCORE_ENTRY(vkUpdateDescriptorSets, HUpdateDescriptorSets),
    BPVR_VKCORE_ENTRY(vkCmdBindDescriptorSets, HCmdBindDescriptorSets), // (HUD PER EYE IN THE VULKAN HOST, 2026-12-30: 41 -> 42)
    // (VULKAN HUD CAPTURE, 2026-12-31: 42 -> 45)
    BPVR_VKCORE_ENTRY(vkCmdBindVertexBuffers, HCmdBindVertexBuffers),
    BPVR_VKCORE_ENTRY(vkCmdBindIndexBuffer, HCmdBindIndexBuffer),
    BPVR_VKCORE_ENTRY(vkCreatePipelineLayout, HCreatePipelineLayout),
    BPVR_VKCORE_ENTRY(vkCreateBuffer, HCreateBuffer), // (NVG LENS CUT IN THE VULKAN HOST, 2026-12-31: 42 -> 43)
};
#undef BPVR_VKCORE_ENTRY
constexpr int kHookCount = static_cast<int>(sizeof(g_hooks) / sizeof(g_hooks[0]));

// ---- writing the census (its own thread; the recording is over: g_state 3) ----
const char* FormatName(VkFormat f)
{
    switch (f)
    {
    case VK_FORMAT_UNDEFINED: return "UNDEFINED";
    case VK_FORMAT_R8_UNORM: return "R8";
    case VK_FORMAT_R8G8_UNORM: return "RG8";
    case VK_FORMAT_R8G8B8A8_UNORM: return "RGBA8";
    case VK_FORMAT_R8G8B8A8_SRGB: return "RGBA8_SRGB";
    case VK_FORMAT_B8G8R8A8_UNORM: return "BGRA8";
    case VK_FORMAT_B8G8R8A8_SRGB: return "BGRA8_SRGB";
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return "RGB10A2";
    case VK_FORMAT_R16_SFLOAT: return "R16F";
    case VK_FORMAT_R16G16_SFLOAT: return "RG16F";
    case VK_FORMAT_R16G16B16A16_SFLOAT: return "RGBA16F";
    case VK_FORMAT_R16G16B16A16_UNORM: return "RGBA16";
    case VK_FORMAT_R32_SFLOAT: return "R32F";
    case VK_FORMAT_R32_UINT: return "R32U";
    case VK_FORMAT_R32G32_SFLOAT: return "RG32F";
    case VK_FORMAT_R32G32B32A32_SFLOAT: return "RGBA32F";
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32: return "R11G11B10F";
    case VK_FORMAT_D16_UNORM: return "D16";
    case VK_FORMAT_D32_SFLOAT: return "D32F";
    case VK_FORMAT_D24_UNORM_S8_UINT: return "D24S8";
    case VK_FORMAT_D32_SFLOAT_S8_UINT: return "D32FS8";
    case VK_FORMAT_R8_UINT: return "R8U";
    case VK_FORMAT_R16_UNORM: return "R16";
    case VK_FORMAT_R16G16_UNORM: return "RG16";
    case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: return "BC1";
    case VK_FORMAT_BC3_UNORM_BLOCK: return "BC3";
    case VK_FORMAT_BC5_UNORM_BLOCK: return "BC5";
    case VK_FORMAT_BC7_UNORM_BLOCK: return "BC7";
    default: return nullptr;
    }
}

std::string Fmt(VkFormat f)
{
    const char* n = FormatName(f);
    char b[24];
    if (n)
        return n;
    snprintf(b, sizeof(b), "fmt%d", static_cast<int>(f));
    return b;
}

// An image as "img#id WxH fmt" (under a shared g_objMutex); the ids seen are collected for the image table.
std::string ImgText(uint64_t image, std::map<uint32_t, std::pair<uint64_t, ImgInfo>>* seen)
{
    char b[96];
    auto it = g_images.find(image);
    if (it == g_images.end())
    {
        snprintf(b, sizeof(b), "img(%llx, not the game's or gone)", static_cast<unsigned long long>(image));
        return b;
    }
    const ImgInfo& im = it->second;
    (*seen)[im.id] = {image, im};
    if (im.extent.depth > 1 || im.layers > 1)
        snprintf(b, sizeof(b), "img#%u %ux%ux%u%s %s", im.id, im.extent.width, im.extent.height, (std::max)(im.extent.depth, im.layers),
                 im.layers > 1 ? "L" : "D", Fmt(im.format).c_str());
    else
        snprintf(b, sizeof(b), "img#%u %ux%u %s", im.id, im.extent.width, im.extent.height, Fmt(im.format).c_str());
    return b;
}

std::string PipeText(uint64_t pipe)
{
    char b[400];
    auto it = g_pipes.find(pipe);
    if (!pipe)
        return "(no pipeline)";
    if (it == g_pipes.end())
    {
        snprintf(b, sizeof(b), "pipe(%llx, not tracked)", static_cast<unsigned long long>(pipe));
        return b;
    }
    const PipeInfo& p = it->second;
    if (p.compute)
        snprintf(b, sizeof(b), "pipe#%u cs %s", p.id, Name(p.cs));
    else
        snprintf(b, sizeof(b), "pipe#%u vs %s | ps %s%s%s", p.id, Name(p.vs), p.ps >= 0 || p.psModule ? Name(p.ps) : "(none)",
                 p.dynViewport ? "" : " [static viewport]", p.gs >= 0 ? " +gs" : "");
    return b;
}

// printf into a string (the census text built under g_objMutex, written to the file after it is let go)
void Appendf(std::string& s, const char* fmt, ...)
{
    char b[1024];
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    if (n > 0)
        s.append(b, static_cast<size_t>(n) < sizeof(b) ? static_cast<size_t>(n) : sizeof(b) - 1);
}

void WriteCensus(unsigned number, std::vector<SubmitRecord> submits, std::vector<std::unique_ptr<CbRecord>> records, std::vector<Mark> marks,
                 long long startPerf, long long events, long long maps, long long mapBytes, long long unmaps, long long flushes, unsigned long long ms)
{
    char fname[64];
    snprintf(fname, sizeof(fname), "bpvr_vkcensus_%u.txt", number);
    const std::string path = ModuleFolder() + fname;
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "w") || !f)
    {
        BPVR_ERROR("vulkan census %u: %s couldn't be written", number, fname);
        g_state.store(0);
        return;
    }
    std::map<uint32_t, std::pair<uint64_t, ImgInfo>> seenImages;
    std::map<uint64_t, std::pair<long long, long long>> pipeUse; // pipeline -> draws, dispatches
    long long draws = 0, dispatches = 0, passes = 0;
    {
        // (the object maps are read under g_objMutex per section, never for the whole write: the game's creation detours wait on it)
        std::shared_lock<std::shared_mutex> lock(g_objMutex);
        fprintf(f, "Vulkan frame census %u: 2 frames (vkQueuePresentKHR to vkQueuePresentKHR, %llu ms), %zu submits, %zu command buffers "
                   "recorded, %lld events%s\n",
                number, ms, submits.size(), records.size(), events, events >= kMaxEvents ? " (TRUNCATED: the event cap was reached)" : "");
        fprintf(f, "shaders: %lld modules made, %lld named from the Vulkan shader container; %lld pipelines made this session; tracked now: "
                   "%zu pipelines, %zu images, %zu framebuffers, %zu render passes\n",
                g_modulesMade.load(), g_modulesNamed.load(), g_pipesMade.load(), g_pipes.size(), g_images.size(), g_fbs.size(), g_rps.size());
        fprintf(f, "mapped memory in the census: vkMapMemory %lld (%lld bytes with a size), vkUnmapMemory %lld, vkFlushMappedMemoryRanges %lld\n\n",
                maps, mapBytes, unmaps, flushes);
        lock.unlock();
        fprintf(f, "== SUBMITS in order (frame = presents since the census began)\n");
        int si = 0;
        for (const SubmitRecord& s : submits)
        {
            fprintf(f, "submit %d: frame %u, queue %llx, thread %lu, %zu recorded + %zu other command buffer(s), waits %u, signals %u%s\n", ++si,
                    s.frame, static_cast<unsigned long long>(s.queue), s.thread, s.cbs.size(), s.unknown.size(), s.waits, s.signals,
                    s.fence ? ", fence" : "");
            for (const CbRecord* r : s.cbs)
                fprintf(f, "    cb %llx (#%u, thread %lu%s): %u render passes, %u draws, %u dispatches, %zu events\n",
                        static_cast<unsigned long long>(r->cb), r->order, r->thread, r->begunInCensus ? "" : ", begun before the census",
                        r->passes, r->draws, r->dispatches, r->ev.size());
        }
        // THE TIMELINE: which frame update a present shows -- a present shows the frame whose command buffers were begun after that
        // update's line and submitted before the present (cb begins one line each; runs of them on one thread folded)
        fprintf(f, "\n== TIMELINE (ms since the first present; thread)\n");
        for (size_t i = 0; i < marks.size(); ++i)
        {
            const Mark& m = marks[i];
            const double t = perf::ToMs(m.t - startPerf);
            switch (m.kind)
            {
            case MarkKind::Present:
                fprintf(f, "%8.3f [%5lu] PRESENT %llu\n", t, m.thread, static_cast<unsigned long long>(m.a));
                break;
            case MarkKind::FrameUpdate:
                fprintf(f, "%8.3f [%5lu] FRAME UPDATE seq %llu (%s, eye %d)\n", t, m.thread, static_cast<unsigned long long>(m.a),
                        m.b >= 9 ? "stereo" : "flat", m.b >= 9 ? m.b - 10 : m.b);
                break;
            case MarkKind::Submit:
                fprintf(f, "%8.3f [%5lu] submit %llu (%d command buffers)\n", t, m.thread, static_cast<unsigned long long>(m.a), m.b);
                break;
            case MarkKind::CbBegin:
            {
                size_t j = i;
                while (j + 1 < marks.size() && marks[j + 1].kind == MarkKind::CbBegin && marks[j + 1].thread == m.thread)
                    ++j;
                if (j > i)
                    fprintf(f, "%8.3f [%5lu] cb begins #%llu..#%llu (%zu, last at %.3f)\n", t, m.thread, static_cast<unsigned long long>(m.a),
                            static_cast<unsigned long long>(marks[j].a), j - i + 1, perf::ToMs(marks[j].t - startPerf));
                else
                    fprintf(f, "%8.3f [%5lu] cb begin #%llu\n", t, m.thread, static_cast<unsigned long long>(m.a));
                i = j;
                break;
            }
            }
        }
        fprintf(f, "\n== COMMAND BUFFERS in submit order (draw lines: count x the kind, elements summed, max instances)\n");
        std::vector<const CbRecord*> done;
        for (const SubmitRecord& s : submits)
            for (const CbRecord* r : s.cbs)
            {
                if (std::find(done.begin(), done.end(), r) != done.end())
                    continue;
                done.push_back(r);
                fprintf(f, "\n-- cb %llx (#%u, thread %lu, submit frame %u)\n", static_cast<unsigned long long>(r->cb), r->order, r->thread, s.frame);
                std::shared_lock<std::shared_mutex> cbLock(g_objMutex);
                std::string text; // (this command buffer's lines, built under cbLock)
                int depth = 0;
                for (const Event& e : r->ev)
                {
                    const char* ind = depth ? "      " : "  ";
                    switch (e.type)
                    {
                    case Ev::BeginRp:
                    {
                        ++passes;
                        auto fb = g_fbs.find(e.a);
                        auto rp = g_rps.find(e.b);
                        Appendf(text, "  RENDER PASS rp#%u fb %llx area %u,%u %ux%u, clears %u:", rp != g_rps.end() ? rp->second.id : 0,
                                static_cast<unsigned long long>(e.a), e.u[0], e.u[1], e.u[2], e.u[3], e.n);
                        if (fb != g_fbs.end())
                            for (size_t k = 0; k < fb->second.views.size(); ++k)
                            {
                                auto v = g_views.find(fb->second.views[k]);
                                std::string load;
                                if (rp != g_rps.end() && k < rp->second.attachments.size())
                                {
                                    const RpAttachment& at = rp->second.attachments[k];
                                    load = at.load == VK_ATTACHMENT_LOAD_OP_CLEAR ? " clear" : at.load == VK_ATTACHMENT_LOAD_OP_DONT_CARE ? " dontcare" : " load";
                                    load += at.store == VK_ATTACHMENT_STORE_OP_STORE ? "/store" : "/discard";
                                }
                                Appendf(text, " [%s%s]", v != g_views.end() ? ImgText(v->second, &seenImages).c_str() : "view(gone)", load.c_str());
                            }
                        else
                            Appendf(text, " (framebuffer not tracked)");
                        Appendf(text, "\n");
                        depth = 1;
                        break;
                    }
                    case Ev::EndRp:
                        Appendf(text, "  END PASS\n");
                        depth = 0;
                        break;
                    case Ev::Pipe:
                        Appendf(text, "%sbind %s\n", ind, PipeText(e.a).c_str());
                        break;
                    case Ev::Viewport:
                        Appendf(text, "%sviewport%s %.1f %.1f %.1f x %.1f%s\n", ind, e.n > 1 ? "s" : "", e.f[0], e.f[1], e.f[2], e.f[3],
                                e.n > 1 ? " (first of several)" : "");
                        break;
                    case Ev::Scissor:
                        Appendf(text, "%sscissor %d %d %u x %u\n", ind, static_cast<int>(e.u[0]), static_cast<int>(e.u[1]), e.u[2], e.u[3]);
                        break;
                    case Ev::Draw:
                    case Ev::DrawIndexed:
                    case Ev::DrawIndirect:
                    case Ev::DrawIndexedIndirect:
                    {
                        const char* k = e.type == Ev::Draw ? "draw" : e.type == Ev::DrawIndexed ? "drawIndexed" : e.type == Ev::DrawIndirect ? "drawIndirect"
                                                                                                                                      : "drawIndexedIndirect";
                        Appendf(text, "%s%u x %s (%llu, inst max %u)\n", ind, e.n, k, static_cast<unsigned long long>(e.b), e.u[1]);
                        draws += e.n;
                        pipeUse[e.a].first += e.n;
                        break;
                    }
                    case Ev::Dispatch:
                    case Ev::DispatchIndirect:
                        if (e.type == Ev::Dispatch)
                            Appendf(text, "%s%u x dispatch %u,%u,%u %s\n", ind, e.n, e.u[0], e.u[1], e.u[2], PipeText(e.a).c_str());
                        else
                            Appendf(text, "%s%u x dispatchIndirect %s\n", ind, e.n, PipeText(e.a).c_str());
                        dispatches += e.n;
                        pipeUse[e.a].second += e.n;
                        break;
                    case Ev::Copy:
                        Appendf(text, "%scopy %s -> %s (%u regions, %ux%ux%u)\n", ind, ImgText(e.a, &seenImages).c_str(), ImgText(e.b, &seenImages).c_str(),
                                e.n, e.u[0], e.u[1], e.u[2]);
                        break;
                    case Ev::Blit:
                        Appendf(text, "%sblit %s -> %s (%u regions, dst %ux%u mip %u, filter %u)\n", ind, ImgText(e.a, &seenImages).c_str(),
                                ImgText(e.b, &seenImages).c_str(), e.n, e.u[0], e.u[1], e.u[2], e.u[3]);
                        break;
                    case Ev::Clear:
                        Appendf(text, "%sclear colour %s (%u ranges)\n", ind, ImgText(e.a, &seenImages).c_str(), e.n);
                        break;
                    case Ev::ClearDepth:
                        Appendf(text, "%sclear depth %s (%u ranges)\n", ind, ImgText(e.a, &seenImages).c_str(), e.n);
                        break;
                    case Ev::BufferToImage:
                        Appendf(text, "%sbuffer -> %s (%u regions, %ux%u)\n", ind, ImgText(e.b, &seenImages).c_str(), e.n, e.u[0], e.u[1]);
                        break;
                    case Ev::Barrier:
                        Appendf(text, "%sbarrier %s layout %u -> %u (mip %u; %u images in the call)\n", ind, ImgText(e.a, &seenImages).c_str(), e.u[0],
                                e.u[1], e.u[2], e.n);
                        break;
                    }
                }
                cbLock.unlock(); // (retest4 review 2: the text built under the lock, written without it)
                fputs(text.c_str(), f);
            }
        fprintf(f, "\n== PIPELINES used (draws, dispatches)\n");
        std::vector<std::pair<uint64_t, std::pair<long long, long long>>> use(pipeUse.begin(), pipeUse.end());
        std::sort(use.begin(), use.end(), [](const auto& x, const auto& y) { return x.second.first + x.second.second > y.second.first + y.second.second; });
        lock.lock();
        for (const auto& u : use)
            fprintf(f, "%6lld draws %5lld dispatches  %s\n", u.second.first, u.second.second, PipeText(u.first).c_str());
        lock.unlock();
        fprintf(f, "\n== IMAGES referenced (id: handle, size, format, mips, layers, samples, usage, flags)\n");
        for (const auto& im : seenImages)
        {
            const ImgInfo& i = im.second.second;
            fprintf(f, "img#%u: %llx %ux%ux%u %s mips %u layers %u samples %u usage 0x%X flags 0x%X\n", im.first,
                    static_cast<unsigned long long>(im.second.first), i.extent.width, i.extent.height, i.extent.depth, Fmt(i.format).c_str(), i.mips,
                    i.layers, i.samples, i.usage, i.flags);
        }
    }
    fclose(f);
    BPVR_LOG("vulkan census %u: %s written -- %zu submits, %zu command buffers, %lld render passes, %lld draws, %lld dispatches (%lld events%s); "
             "mapped memory: %lld maps, %lld flushes",
             number, fname, submits.size(), records.size(), passes, draws, dispatches, events, events >= kMaxEvents ? ", TRUNCATED" : "", maps, flushes);
    snprintf(settings::gVkCensusNote, sizeof(settings::gVkCensusNote), "census %u written: %s", number, fname);
    g_state.store(0);
}

void Arm(const char* why)
{
    int idle = 0;
    if (g_state.compare_exchange_strong(idle, 1))
    {
        BPVR_LOG("vulkan census: armed (%s) -- two frames from the next present", why);
        snprintf(settings::gVkCensusNote, sizeof(settings::gVkCensusNote), "armed: two frames from the next present");
    }
}

} // namespace

int CreateHooks(HMODULE vulkan)
{
    int queued = 0;
    for (Hook& h : g_hooks)
    {
        h.target = vulkan ? reinterpret_cast<void*>(GetProcAddress(vulkan, h.name)) : nullptr;
        h.created = h.target ? MH_CreateHook(h.target, h.detour, h.real) : MH_ERROR_FUNCTION_NOT_FOUND;
        if (h.created != MH_OK)
        {
            *h.real = h.target; // (not hooked: the export itself is the real function)
            continue;
        }
        if (MH_QueueEnableHook(h.target) == MH_OK)
            ++queued;
    }
    // (GLASS NEAR THE EYE, 2026-12-30: its twins are made / freed with the real functions -- the trampolines, or the exports unhooked)
    vkglass::SetRealFns(g_real_vkCreateShaderModule, g_real_vkDestroyShaderModule, g_real_vkCreateGraphicsPipelines, g_real_vkDestroyPipeline,
                        g_real_vkDestroyPipelineLayout);
    vkao::SetRealFns(g_real_vkCreateShaderModule, g_real_vkDestroyShaderModule, g_real_vkCreateComputePipelines);
    vkao::SetDestroyPipeline(g_real_vkDestroyPipeline);
    vktaa::SetRealFns(g_real_vkCreateShaderModule, g_real_vkDestroyShaderModule, g_real_vkCreateGraphicsPipelines, g_real_vkDestroyPipeline);
    vkconst::SetRealFns(g_real_vkFlushMappedMemoryRanges);
    vkhudeye::SetRealFns(g_real_vkCmdSetViewport, g_real_vkCmdSetScissor); // (HUD PER EYE: its own viewport / scissor calls, unseen by us)
    // (NIGHT VISION IN THE VULKAN HOST, 2026-12-30: its twins made / freed and its split's binds / draws / scissors recorded with the real
    // functions -- no detour of ours sees them, the census keeps the game's own)
    vknvg::SetRealFns(g_real_vkCreateShaderModule, g_real_vkDestroyShaderModule, g_real_vkCreateGraphicsPipelines, g_real_vkDestroyPipeline,
                      g_real_vkCmdBindPipeline, g_real_vkCmdDraw, g_real_vkCmdSetScissor);
    return queued;
}

void AfterApply(bool keep)
{
    for (Hook& h : g_hooks)
    {
        if (h.created != MH_OK)
            continue;
        if (!keep)
        {
            MH_QueueDisableHook(h.target); // (vkhost's next MH_ApplyQueued takes them off with its own)
            h.on = false;
            continue;
        }
        // the one pass's result per hook: enabled now when MH_EnableHook says so (MH_ERROR_ENABLED), else enabled here, else queued off
        const MH_STATUS s = MH_EnableHook(h.target);
        h.on = s == MH_OK || s == MH_ERROR_ENABLED;
        if (!h.on)
            MH_QueueDisableHook(h.target);
    }
    // HUD PER EYE IN THE VULKAN HOST (2026-12-30; vkhudeye.h): every detour it needs on -- the shader names (Phoenix), the render passes'
    // shapes, the pipelines, the recording of the HUD's passes, the descriptor sets -- else it stays off for the session (hudeye.cpp's
    // g_ready). Stored only (DllMain); vkhudeye says it at the first present.
    static const char* const kHudNeeds[] = {"vkCreateShaderModule", "vkCreateRenderPass", "vkCreateGraphicsPipelines", "vkDestroyPipeline",
                                            "vkBeginCommandBuffer", "vkEndCommandBuffer", "vkCmdBeginRenderPass", "vkCmdEndRenderPass",
                                            "vkCmdBindPipeline", "vkCmdSetViewport", "vkCmdSetScissor", "vkCmdDrawIndexed",
                                            "vkCmdBindDescriptorSets", "vkUpdateDescriptorSets"};
    char missing[320] = "";
    size_t used = 0;
    for (const char* name : kHudNeeds)
    {
        bool on = false;
        for (const Hook& h : g_hooks)
            if (strcmp(h.name, name) == 0)
                on = h.on;
        if (!on && used + strlen(name) + 3 < sizeof(missing))
            used += static_cast<size_t>(snprintf(missing + used, sizeof(missing) - used, "%s%s", used ? ", " : "", name));
    }
    vkhudeye::SetReady(keep && !missing[0], missing);
    // VULKAN HUD CAPTURE (2026-12-31; user: "Port it"; vkhudcap.h): the wrist screen's game-HUD pages need the shader names (Phoenix),
    // the render passes (the HUD pass's copy), the pipelines and their layouts, the whole recording of the HUD pass (command buffers,
    // passes, binds of pipelines / sets / vertex and index buffers, the viewport, the draws), the descriptor writes and vkconst's
    // buffer -> mapped memory resolver (allocate / map / bind), and the submits (the redraw's fence). Stored only (DllMain); vkhudcap
    // says it at the first present.
    static const char* const kHudCapNeeds[] = {"vkCreateShaderModule", "vkCreateRenderPass", "vkCreateGraphicsPipelines", "vkDestroyPipeline",
                                               "vkCreatePipelineLayout", "vkDestroyPipelineLayout", "vkBeginCommandBuffer", "vkEndCommandBuffer",
                                               "vkCmdBeginRenderPass", "vkCmdEndRenderPass", "vkCmdBindPipeline", "vkCmdSetViewport",
                                               "vkCmdDrawIndexed", "vkCmdBindDescriptorSets", "vkCmdBindVertexBuffers", "vkCmdBindIndexBuffer",
                                               "vkUpdateDescriptorSets", "vkQueueSubmit", "vkAllocateMemory", "vkMapMemory", "vkBindBufferMemory"};
    char capMissing[400] = "";
    size_t capUsed = 0;
    for (const char* name : kHudCapNeeds)
    {
        bool on = false;
        for (const Hook& h : g_hooks)
            if (strcmp(h.name, name) == 0)
                on = h.on;
        if (!on && capUsed + strlen(name) + 3 < sizeof(capMissing))
            capUsed += static_cast<size_t>(snprintf(capMissing + capUsed, sizeof(capMissing) - capUsed, "%s%s", capUsed ? ", " : "", name));
    }
    vkhudcap::SetReady(keep && !capMissing[0], capMissing);
    // NIGHT VISION IN THE VULKAN HOST (2026-12-30; vknvg.h): the vision needs the shader names, the pipelines' creation / destruction,
    // their binds and the holds on the game's modules / layouts its copies name; NV through the lenses also the recording of the lighting
    // pass (command buffers, viewport, scissor, draw). Stored only (DllMain); vknvg says it at the first present. (2026-12-31, THE WATCHED
    // PASSES: the vision also the render passes' records and their begin / end -- binds are looked up only inside the watched ones.)
    static const char* const kNvgDetect[] = {"vkCreateShaderModule", "vkDestroyShaderModule", "vkCreateGraphicsPipelines", "vkDestroyPipeline",
                                             "vkDestroyPipelineLayout", "vkCmdBindPipeline", "vkCreateRenderPass", "vkCmdBeginRenderPass",
                                             "vkCmdEndRenderPass"};
    static const char* const kNvgSplit[] = {"vkBeginCommandBuffer", "vkEndCommandBuffer", "vkCmdSetViewport", "vkCmdSetScissor", "vkCmdDraw"};
    char nvgMissing[320] = "";
    size_t nvgUsed = 0;
    auto allOn = [&](const char* const* names, size_t count) {
        bool all = true;
        for (size_t k = 0; k < count; ++k)
        {
            bool on = false;
            for (const Hook& h : g_hooks)
                if (strcmp(h.name, names[k]) == 0)
                    on = h.on;
            if (on)
                continue;
            all = false;
            if (nvgUsed + strlen(names[k]) + 3 < sizeof(nvgMissing))
                nvgUsed += static_cast<size_t>(snprintf(nvgMissing + nvgUsed, sizeof(nvgMissing) - nvgUsed, "%s%s", nvgUsed ? ", " : "", names[k]));
        }
        return all;
    };
    const bool nvgDetect = allOn(kNvgDetect, sizeof(kNvgDetect) / sizeof(kNvgDetect[0]));
    const bool nvgSplit = allOn(kNvgSplit, sizeof(kNvgSplit) / sizeof(kNvgSplit[0]));
    vknvg::SetReady(keep && nvgDetect, keep && nvgSplit, nvgMissing);
    // NVG LENS CUT IN THE VULKAN HOST (2026-12-31; vknvgcut.h): the forge modules / pipelines, the args buffers, the recording it changes or
    // reads -- all on, else it stays off (one line at the first present; the hide stands in). Stored only (DllMain).
    static const char* const kCutNeeds[] = {"vkCreateShaderModule", "vkDestroyShaderModule", "vkCreateGraphicsPipelines", "vkCreateComputePipelines",
                                            "vkDestroyPipeline", "vkDestroyPipelineLayout", "vkCreateBuffer", "vkDestroyBuffer", "vkBeginCommandBuffer",
                                            "vkEndCommandBuffer", "vkCmdBeginRenderPass", "vkCmdEndRenderPass", "vkCmdBindPipeline",
                                            "vkCmdBindDescriptorSets", "vkCmdDispatch", "vkCmdDispatchIndirect", "vkCmdDrawIndexed",
                                            "vkCmdDrawIndexedIndirect"};
    nvgMissing[0] = 0;
    nvgUsed = 0;
    const bool cutOn = allOn(kCutNeeds, sizeof(kCutNeeds) / sizeof(kCutNeeds[0]));
    vknvgcut::SetReady(keep && cutOn, nvgMissing);
}

void NoteFrameUpdate(unsigned long long seq, int eye, bool stereo)
{
    vkhudeye::NoteFrameUpdate(seq); // (HUD PER EYE IN THE VULKAN HOST: the newest update's number -- its shift is worked out once for it)
    if (!Recording())
        return;
    std::lock_guard<std::mutex> lock(g_recMutex);
    if (StillRecordingLocked())
        MarkLocked(MarkKind::FrameUpdate, seq, eye + (stereo ? 10 : 0));
}

void* DetourFor(const char* name)
{
    if (!name)
        return nullptr;
    for (const Hook& h : g_hooks)
        if (h.on && strcmp(h.name, name) == 0)
            return h.detour;
    return nullptr;
}

// HUD PER EYE IN THE VULKAN HOST (2026-12-30; vkcore.h): the render pass / pipeline records, read for vkhudeye's shape cache and logs.
bool DescribeRenderPass(uint64_t renderPass, RenderPassDesc* out)
{
    if (!out)
        return false;
    *out = RenderPassDesc{};
    std::shared_lock<std::shared_mutex> lock(g_objMutex);
    auto it = g_rps.find(renderPass);
    if (it == g_rps.end())
        return false;
    out->id = it->second.id;
    out->attachments = static_cast<uint32_t>(it->second.attachments.size());
    for (size_t i = 0; i < 2 && i < it->second.attachments.size(); ++i)
    {
        const RpAttachment& a = it->second.attachments[i];
        out->format[i] = static_cast<int>(a.format);
        out->load[i] = static_cast<int>(a.load);
        out->store[i] = static_cast<int>(a.store);
    }
    return true;
}

// NIGHT VISION IN THE VULKAN HOST (2026-12-30; vkcore.h): a shader's SPIR-V by its container name -- the container stays mapped for the
// session (g_base) and its blobs are the game's modules byte for byte (NameOf matches them exactly). g_names / g_blobOf never change after
// the index is built.
bool ContainerWords(const char* name, const uint32_t** words, size_t* count)
{
    if (!name || !words || !count || !g_indexReady.load(std::memory_order_acquire))
        return false;
    for (size_t i = 0; i < g_names.size() && i < g_blobOf.size(); ++i)
        if (g_names[i] == name)
        {
            *words = reinterpret_cast<const uint32_t*>(g_base + g_blobOf[i].first);
            *count = g_blobOf[i].second / 4;
            return true;
        }
    return false;
}

bool DescribePipeline(uint64_t pipeline, uint32_t* id, const char** vs, const char** ps)
{
    std::shared_lock<std::shared_mutex> lock(g_objMutex);
    auto it = g_pipes.find(pipeline);
    if (it == g_pipes.end())
        return false;
    const PipeInfo& p = it->second;
    if (id)
        *id = p.id;
    if (vs)
        *vs = Name(p.compute ? p.cs : p.vs); // (the names live as long as the session: g_names never changes after the index is built)
    if (ps)
        *ps = p.compute ? "-" : p.ps >= 0 || p.psModule ? Name(p.ps) : "(none)";
    return true;
}

void Start()
{
    int on = 0;
    std::string off;
    for (const Hook& h : g_hooks)
    {
        if (h.on)
            ++on;
        else
            off += std::string(off.empty() ? "" : ", ") + h.name;
    }
    BPVR_LOG("vulkan core: %d of %d vulkan-1.dll recording / object detours on%s%s", on, kHookCount, off.empty() ? "" : " -- NOT: ", off.c_str());
    BuildIndex();
}

void OnPresent(bool stereo)
{
    vkglass::Frame(); // (GLASS NEAR THE EYE: the settings / first-person gate, the twins' generation, its 10 s line)
    vkao::Frame();    // (AO: THE EYE'S FRUSTUM: its 10 s line)
    vktaa::Frame();   // (TAA HISTORY IN MOTION: the setting, its 10 s line)
    vkconst::Frame(); // (THE GAME'S CONSTANT BUFFERS: the frame boundary, its 10 s line)
    {
        // (PER-VIEW FEATURE BANKS, featurebank.h, 2026-12-30: the setting -> install / uninstall request, its 10 s lines; the device's
        // identity -- a new one drops every bank)
        const vkhost::DeviceInfo* dev = vkhost::Device();
        featurebank::Frame(dev ? H(dev->device) : 0);
    }
    vknvg::Frame(stereo); // (NIGHT VISION IN THE VULKAN HOST: its gate for the frames recorded next, the twins wanted, the logs and notes)
    vknvgcut::Frame(stereo); // (NVGCUT, 2026-12-31: the learning's steps, the snapshot for the frames recorded next, its logs / notes)
    const unsigned long long now = GetTickCount64();
    if (!vkscope::Recycle())
        RecycleFlush(); // (MEMORY RECYCLING: off -> the kept blocks freed for real)
    {
        // (2026-12-30: the game's allocations, every 10 s while any happened -- the Vulkan scope view's steady slowdown)
        static unsigned long long nextAlloc = 0;
        if (!nextAlloc)
            nextAlloc = now + 10000;
        else if (now >= nextAlloc)
        {
            nextAlloc = now + 10000;
            const long long im = g_imgMade.exchange(0), ig = g_imgGone.exchange(0), fm = g_fbMade.exchange(0), fg = g_fbGone.exchange(0),
                            mm = g_memMade.exchange(0), mg = g_memGone.exchange(0), mb = g_memBytes.exchange(0);
            size_t liveImages = 0, liveFbs = 0;
            {
                std::shared_lock<std::shared_mutex> lock(g_objMutex);
                liveImages = g_images.size();
                liveFbs = g_fbs.size();
            }
            const long long hits = g_recHits.exchange(0), kept = g_recKept.exchange(0), misses = g_recMisses.exchange(0);
            VkDeviceSize keptBytes = 0;
            {
                std::lock_guard<std::mutex> lock(g_recMemMutex);
                keptBytes = g_keptBytes;
            }
            static int lines = 0;
            if ((im || ig || fm || fg || mm || mg || hits || kept) && lines++ < 300)
                BPVR_LOG("vulkan core (10 s): the game's images made %lld / destroyed %lld (%zu live), framebuffers %lld / %lld (%zu live), memory "
                         "allocations %lld (%.1f MB) / frees %lld; recycling %s: kept %lld, handed back %lld, not found %lld, %.1f MB kept now",
                         im, ig, liveImages, fm, fg, liveFbs, mm, mb / 1048576.0, mg, vkscope::Recycle() ? "on" : "off", kept, hits, misses,
                         keptBytes / 1048576.0);
        }
    }
    if (settings::ConsumeVkCensusButton())
        Arm("the dashboard's button");
    static unsigned long long delayedAt = 0;
    if (settings::ConsumeVkCensusDelayButton())
    {
        delayedAt = now + 5000;
        snprintf(settings::gVkCensusNote, sizeof(settings::gVkCensusNote), "armed: starts in 5 s -- close the dashboard");
    }
    if (delayedAt && now >= delayedAt)
    {
        delayedAt = 0;
        Arm("the dashboard's 5 s button");
    }
    // the automatic first census: 20 s into the first stereo session
    if (stereo && !g_autoDone)
    {
        if (!g_firstStereo)
            g_firstStereo = now;
        else if (now - g_firstStereo > 20000)
        {
            g_autoDone = true;
            Arm("automatic, 20 s into the first stereo session");
        }
    }
    const int state = g_state.load();
    if (state == 1)
    {
        std::lock_guard<std::mutex> lock(g_recMutex);
        g_open.clear();
        g_records.clear();
        g_submits.clear();
        g_frame = 0;
        g_beginOrder = 0;
        g_eventCount.store(0);
        g_mapCalls.store(0);
        g_mapBytes.store(0);
        g_unmapCalls.store(0);
        g_flushCalls.store(0);
        g_censusStart = now;
        g_timedOut = false;
        g_marks.clear();
        g_censusStartPerf = perf::Now();
        MarkLocked(MarkKind::Present, 0, 0); // (THE TIMELINE: the present the census starts at)
        g_state.store(2);
        snprintf(settings::gVkCensusNote, sizeof(settings::gVkCensusNote), "recording two frames ...");
        return;
    }
    if (state != 2 && state != 4)
        return;
    if (state == 4)
    {
        // (the 2 s limit ended the recording in a detour: written now, as far as it got)
        BPVR_LOG("vulkan census: the recording stopped after %llu ms (the 2 s limit) -- written as far as it got", now - g_censusStart);
        g_state.store(3);
    }
    else
    {
        std::lock_guard<std::mutex> lock(g_recMutex);
        MarkLocked(MarkKind::Present, g_frame + 1, 0);
        ++g_frame;
        if (g_frame < 2)
            return;
        g_state.store(3);
    }
    // (no recording detour adds anything now: g_state 3; one that passed its check just before still holds g_recMutex -- taken below)
    std::vector<SubmitRecord> submits;
    std::vector<std::unique_ptr<CbRecord>> records;
    std::vector<Mark> marks;
    {
        std::lock_guard<std::mutex> lock(g_recMutex);
        submits.swap(g_submits);
        records.swap(g_records);
        marks.swap(g_marks);
        g_open.clear();
    }
    const unsigned number = ++g_censusNumber;
    const long long events = g_eventCount.load(), maps = g_mapCalls.load(), mapBytes = g_mapBytes.load(), unmaps = g_unmapCalls.load(),
                    flushes = g_flushCalls.load();
    const unsigned long long ms = now - g_censusStart;
    snprintf(settings::gVkCensusNote, sizeof(settings::gVkCensusNote), "writing census %u ...", number);
    std::thread(WriteCensus, number, std::move(submits), std::move(records), std::move(marks), g_censusStartPerf, events, maps, mapBytes, unmaps,
                flushes, ms)
        .detach();
}

} // namespace bpvr::vkcore
