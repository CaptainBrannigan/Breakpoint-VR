// VULKAN HUD CAPTURE (vkhudcap.h; 2026-12-31; user: "Port it"; analysis\vulkan\hudcap_design.md sections 4-6). How verified: build
// only -- untested in game. The machinery follows vkhudeye.cpp's (a fixed command-buffer slot table with a thread_local one-entry cache,
// a lock-free Phoenix pipeline table, the HUD pass's shape, the constant ring's Locate), copied here so the two stay apart; the only
// coupling is vkhudeye::BlockShift (its in-place soft-mask move, taken back out) and PhoenixInfo.layout.
#include "vkhudcap.h"
#include "vkconst.h"
#include "vkcore.h"
#include "vkhost.h"

#include "game.h"   // Base / ReadBytes / IsVulkanHost (the constant blocks and the ring's own pointer: reads only)
#include "hudcap.h" // the game side: VkHudDraw / VkPlan / VkNotePass / VkPresent / VkPublish / DecorRects
#include "hudeye.h" // HudInGame
#include "log.h"
#include "settings.h"

#include <d3d11.h>
#include <dxgi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace bpvr::vr {
// (vr_runtime.cpp: the slot device and the KMT import the hand-off uses -- as vkscope.cpp declares them)
ID3D11Device* SlotDeviceForVk(const vkhost::DeviceInfo& dev);
bool ImportSharedTextureVk(const vkhost::DeviceInfo& dev, HANDLE handle, VkFormat format, VkExtent2D extent, VkImage* image, VkDeviceMemory* memory,
                           char* why, size_t whySize);
} // namespace bpvr::vr

namespace bpvr::vkhudcap {
namespace {

template <typename T>
uint64_t H64(T handle)
{
    return (uint64_t)(handle); // (non-dispatchable handles: pointers on x64)
}
template <typename T>
T As(uint64_t v)
{
    return reinterpret_cast<T>(v);
}

// ---- the panel: 2x vrhud's 1024 x 576 (2x2 supersampled; the hand-off's blit averages it down) ----
constexpr uint32_t kW = static_cast<uint32_t>(hudcap::kPanelW) * 2, kH = static_cast<uint32_t>(hudcap::kPanelH) * 2;
constexpr float kPlate[3] = {10.0f / 255.0f, 12.0f / 255.0f, 16.0f / 255.0f}; // (hudcap.cpp's kPlate)
constexpr int kFrameSlots = 4;   // redraws in flight (descriptor pool + constant ring + fence each)
constexpr uint32_t kPoolSets = 256; // twins per redraw
constexpr size_t kMaxDraws = 1024;  // recorded HUD draws per command buffer
constexpr int kDrawBufs = 16;       // command buffers recording HUD draws at once
constexpr int kCbSlots = 1024;      // (vkhudeye's: census 2, 231 command buffers over two frames on 8 threads)
enum : int
{
    kFamPlain = 0, // no constants of ours: the game's set 0
    kFamMask = 1,  // Textured*: b8 SoftMaskCount, b9 SoftMaskParams (rows on FragCoord)
    kFamDf = 2,    // DistanceField* / LayersBlend: b6 (Gradient = float 13)
};
const char* FamText(int f) { return f == kFamMask ? "soft mask (b8 / b9)" : f == kFamDf ? "distance field (b6)" : "plain"; }

// ---- readiness ----
std::atomic<bool> g_needsOk{false};
char g_missing[400] = ""; // (SetReady, DllMain; read at the first present)
// (the present thread only)
bool g_told = false, g_staticReady = false, g_failed = false;
std::atomic<unsigned long long> g_frame{1}; // presents; the constant table's frame stamp (0 = never)
// Written at the first present, before any resource is made; recording threads read them only after g_resReady (acquire).
hudcap::VkLimits g_limits;
VkDeviceSize g_align = 256;

std::atomic<long long> g_cbsClaimed{0}, g_cbFull{0}, g_cbReclaimed{0}, g_hudPasses{0}, g_markers{0}, g_draws{0}, g_hidden{0}, g_notWhole{0},
    g_noBuf{0}, g_overflow{0}, g_hudCbs{0}, g_runs{0}, g_members{0}, g_redraws{0}, g_redrawDraws{0}, g_twinMask{0}, g_twinDf{0}, g_undone{0},
    g_plain{0}, g_count0{0}, g_unresolved{0}, g_fault{0}, g_noLayout{0}, g_allocFailed{0}, g_noRoom{0}, g_staticSkipped{0}, g_dynSkipped{0},
    g_slotBusy{0}, g_discarded{0}, g_fenced{0}, g_orphans{0}, g_stale{0}, g_incompatible{0}, g_passOpen{0}, g_blockFull{0}, g_blockWrites{0},
    g_shiftRace{0}, g_ringFallback{0}, g_ringMismatch{0};
std::atomic<long long> g_hoOk{0}, g_hoBusy{0}, g_hoRefused{0}, g_hoError{0}, g_hoOther{0}, g_hoFresh{0}, g_hoEmpty{0};
std::atomic<float> g_lastS{0.0f};
std::atomic<int> g_lastPage{-1};

// ---- PHOENIX PIPELINES: pipeline -> layout, family, dynamic state, names; open addressing, written under g_phxMutex, read lock-free
// (vkhudeye.cpp's table, with the record in atomics) ----
constexpr int kPhxBits = 10, kPhx = 1 << kPhxBits;
constexpr uint64_t kTomb = 1;
enum : uint32_t
{
    kPhxOn = 1u,
    kPhxDynVp = 2u,
    kPhxDynSc = 4u,
};
struct PhxSlot
{
    std::atomic<uint64_t> key{0};
    std::atomic<uint64_t> layout{0};
    std::atomic<uint32_t> flags{0}; // kPhx* | family << 4 | (depthTest + 1) << 8 | (depthWrite + 1) << 10 | (stencilTest + 1) << 12
    std::atomic<uint32_t> id{0};
    std::atomic<const char*> vs{"?"}, ps{"?"};
};
PhxSlot g_phx[kPhx];
std::mutex g_phxMutex;
int g_phxUsed = 0; // (under g_phxMutex)

struct PhxInfo
{
    uint64_t pipeline = 0, layout = 0;
    uint32_t id = 0;
    int family = kFamPlain;
    bool dynVp = false, dynSc = false;
    int depthTest = -1, depthWrite = -1, stencilTest = -1;
    const char* vs = "?";
    const char* ps = "?";
};

size_t PhxHash(uint64_t k) { return static_cast<size_t>((k * 0x9E3779B97F4A7C15ull) >> (64 - kPhxBits)); }

bool PhxFind(uint64_t p, PhxInfo* out)
{
    if (p <= kTomb)
        return false;
    for (size_t n = 0, i = PhxHash(p); n < kPhx; ++n, i = (i + 1) & (kPhx - 1))
    {
        const uint64_t cur = g_phx[i].key.load(std::memory_order_acquire);
        if (cur == 0)
            return false;
        if (cur != p)
            continue;
        const uint32_t f = g_phx[i].flags.load(std::memory_order_relaxed);
        if (!(f & kPhxOn))
            return false;
        out->pipeline = p;
        out->layout = g_phx[i].layout.load(std::memory_order_relaxed);
        out->id = g_phx[i].id.load(std::memory_order_relaxed);
        out->family = static_cast<int>((f >> 4) & 3u);
        out->dynVp = (f & kPhxDynVp) != 0;
        out->dynSc = (f & kPhxDynSc) != 0;
        out->depthTest = static_cast<int>((f >> 8) & 3u) - 1;
        out->depthWrite = static_cast<int>((f >> 10) & 3u) - 1;
        out->stencilTest = static_cast<int>((f >> 12) & 3u) - 1;
        out->vs = g_phx[i].vs.load(std::memory_order_relaxed);
        out->ps = g_phx[i].ps.load(std::memory_order_relaxed);
        return true;
    }
    return false;
}

void PhxPutLocked(const vkhudeye::PhoenixInfo& p, uint32_t flags)
{
    size_t tomb = static_cast<size_t>(-1);
    for (size_t n = 0, i = PhxHash(p.pipeline); n < kPhx; ++n, i = (i + 1) & (kPhx - 1))
    {
        const uint64_t cur = g_phx[i].key.load(std::memory_order_relaxed);
        size_t at = static_cast<size_t>(-1);
        if (cur == p.pipeline)
            at = i;
        else if (cur == kTomb && tomb == static_cast<size_t>(-1))
            tomb = i;
        else if (cur == 0)
        {
            at = tomb != static_cast<size_t>(-1) ? tomb : i;
            if (at == i && g_phxUsed >= kPhx * 3 / 4)
            {
                static int told = 0;
                if (told++ < 3)
                    BPVR_ERROR("vulkan HUD capture: the Phoenix pipeline table is full (%d) -- a new one's draws aren't captured", g_phxUsed);
                return;
            }
            if (at == i)
                ++g_phxUsed;
        }
        if (at == static_cast<size_t>(-1))
            continue;
        PhxSlot& s = g_phx[at];
        s.layout.store(p.layout, std::memory_order_relaxed);
        s.id.store(p.id, std::memory_order_relaxed);
        s.vs.store(p.vs ? p.vs : "?", std::memory_order_relaxed);
        s.ps.store(p.ps ? p.ps : "?", std::memory_order_relaxed);
        s.flags.store(flags, std::memory_order_relaxed);
        s.key.store(p.pipeline, std::memory_order_release);
        return;
    }
}

// ---- HUD-SHAPED RENDER PASSES (4.2): deep copies, published lock-free (written once before the key; never changed or freed -- the
// game never destroys a render pass) ----
struct RpCopy
{
    uint64_t handle = 0;
    VkRenderPassCreateFlags flags = 0;
    std::vector<VkAttachmentDescription> attachments;
    VkSubpassDescriptionFlags subpassFlags = 0;
    VkPipelineBindPoint bindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    std::vector<VkAttachmentReference> input, color, resolve;
    bool hasDepth = false;
    VkAttachmentReference depth{};
    std::vector<uint32_t> preserve;
    std::vector<VkSubpassDependency> dependencies;
};
constexpr int kHudRps = 16;
std::atomic<uint64_t> g_hudRpKey[kHudRps];
RpCopy g_rpCopy[kHudRps]; // (slot i written under g_rpMutex before g_hudRpKey[i]'s release store)
std::atomic<int> g_rpCompat[kHudRps]; // vs the panel's source: 0 unknown, 1 compatible, 2 not
std::mutex g_rpMutex;
int g_rpCount = 0;                    // (under g_rpMutex)
std::atomic<uint64_t> g_hudRpSeen{0}; // the first HUD pass's render pass (AfterBeginRenderPass): the panel's copy is made from it

int HudRpIndex(uint64_t rp)
{
    if (!rp)
        return -1;
    for (int i = 0; i < kHudRps; ++i)
    {
        const uint64_t k = g_hudRpKey[i].load(std::memory_order_acquire);
        if (k == rp)
            return i;
        if (!k)
            return -1;
    }
    return -1;
}

bool IsDepthFormat(VkFormat f)
{
    return f == VK_FORMAT_D16_UNORM || f == VK_FORMAT_X8_D24_UNORM_PACK32 || f == VK_FORMAT_D32_SFLOAT || f == VK_FORMAT_D16_UNORM_S8_UINT ||
           f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT || f == VK_FORMAT_S8_UINT;
}
bool HasStencil(VkFormat f)
{
    return f == VK_FORMAT_D16_UNORM_S8_UINT || f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT || f == VK_FORMAT_S8_UINT;
}
bool HasDepth(VkFormat f) { return IsDepthFormat(f) && f != VK_FORMAT_S8_UINT; }

bool SameRef(const VkAttachmentReference& a, const VkAttachmentReference& b) { return a.attachment == b.attachment; }
bool SameRefs(const std::vector<VkAttachmentReference>& a, const std::vector<VkAttachmentReference>& b)
{
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (!SameRef(a[i], b[i]))
            return false;
    return true;
}

// Render pass compatibility (the spec's rule, enough for one subpass): the same attachments' formats and samples, the same references.
bool Compatible(const RpCopy& a, const RpCopy& b)
{
    if (a.attachments.size() != b.attachments.size() || a.hasDepth != b.hasDepth || (a.hasDepth && !SameRef(a.depth, b.depth)))
        return false;
    for (size_t i = 0; i < a.attachments.size(); ++i)
        if (a.attachments[i].format != b.attachments[i].format || a.attachments[i].samples != b.attachments[i].samples)
            return false;
    return SameRefs(a.color, b.color) && SameRefs(a.input, b.input) && SameRefs(a.resolve, b.resolve);
}

// ---- other render passes: is it the rp#28 kind (one depth / stencil attachment, the mask scopes' clear)? Cached per VkRenderPass ----
constexpr int kKindBits = 9, kKinds = 1 << kKindBits;
std::atomic<uint64_t> g_kindKey[kKinds];
std::atomic<int> g_kind[kKinds]; // 1 clear-only depth / stencil, 2 other
std::mutex g_kindMutex;
int g_kindUsed = 0; // (under g_kindMutex)

size_t KindHash(uint64_t k) { return static_cast<size_t>((k * 0x9E3779B97F4A7C15ull) >> (64 - kKindBits)); }

bool StencilClearPass(uint64_t rp)
{
    if (!rp)
        return false;
    for (size_t n = 0, i = KindHash(rp); n < kKinds; ++n, i = (i + 1) & (kKinds - 1))
    {
        const uint64_t cur = g_kindKey[i].load(std::memory_order_acquire);
        if (cur == rp)
            return g_kind[i].load(std::memory_order_relaxed) == 1;
        if (cur == 0)
            break;
    }
    vkcore::RenderPassDesc d;
    const bool known = vkcore::DescribeRenderPass(rp, &d);
    const int kind = known && d.attachments == 1 && IsDepthFormat(static_cast<VkFormat>(d.format[0])) ? 1 : 2;
    std::lock_guard<std::mutex> lock(g_kindMutex);
    for (size_t n = 0, i = KindHash(rp); n < kKinds; ++n, i = (i + 1) & (kKinds - 1))
    {
        const uint64_t cur = g_kindKey[i].load(std::memory_order_relaxed);
        if (cur == rp)
            break;
        if (cur == 0)
        {
            if (g_kindUsed >= kKinds * 3 / 4)
                break; // (full: asked of vkcore again each time -- ~58 render passes a session expected)
            g_kind[i].store(kind, std::memory_order_relaxed);
            g_kindKey[i].store(rp, std::memory_order_release);
            ++g_kindUsed;
            break;
        }
    }
    return kind == 1;
}

// ---- PIPELINE LAYOUTS: layout -> its set-0 descriptor set layout (the twins' allocation) ----
std::mutex g_layoutMutex;
std::unordered_map<uint64_t, uint64_t> g_set0Of; // (under g_layoutMutex)

uint64_t Set0Layout(uint64_t layout)
{
    std::lock_guard<std::mutex> lock(g_layoutMutex);
    auto it = g_set0Of.find(layout);
    return it != g_set0Of.end() ? it->second : 0;
}

// ---- CONSTANT BLOCKS (4.4): set -> its binding 6 / 8 / 9 uniform-buffer writes this frame. A fixed open-addressing table under one leaf
// mutex, keyed by the set with a frame stamp: an entry from an earlier frame counts as empty (the engine writes fresh sets every flush,
// vk+2BC170), so nothing is ever erased or allocated per frame. ----
struct BlockEntry
{
    uint64_t set = 0;
    unsigned long long frame = 0;
    uint64_t buf[3] = {};     // [0] binding 6 (64 bytes), [1] binding 8 (16), [2] binding 9 (512)
    VkDeviceSize off[3] = {};
    uint32_t have = 0; // bit per index
};
constexpr int kBlockBits = 13, kBlocks = 1 << kBlockBits, kBlockProbe = 64;
BlockEntry g_blocks[kBlocks]; // (under g_blockMutex)
std::mutex g_blockMutex;

size_t BlockHash(uint64_t k) { return static_cast<size_t>((k * 0x9E3779B97F4A7C15ull) >> (64 - kBlockBits)); }

void PutBlockLocked(uint64_t set, int which, uint64_t buffer, VkDeviceSize offset, unsigned long long frame)
{
    for (size_t n = 0, i = BlockHash(set); n < kBlockProbe; ++n, i = (i + 1) & (kBlocks - 1))
    {
        BlockEntry& e = g_blocks[i];
        // (2026-12-31, the integration review: a call that straddles a present carries the older stamp -- a newer frame's entry is
        // occupied for it too, never overwritten; the same set's is updated in place, keeping its newer stamp)
        if (e.frame >= frame && e.set != set)
            continue;
        if (e.frame < frame)
            e = BlockEntry{set, frame}; // (an earlier frame's: free)
        e.buf[which] = buffer;
        e.off[which] = offset;
        e.have |= 1u << which;
        return;
    }
    g_blockFull.fetch_add(1, std::memory_order_relaxed);
}

// This frame's entry -- or the frame before's (a command buffer recorded across a present): a key's insert claims the FIRST slot of its
// probe sequence not of the inserting frame, so the slots before it are that frame's and later inserts only ever replace older ones
// with newer -- a sequence walked over the two newest frames' entries finds the newest one first and is never broken.
bool FindBlockLocked(uint64_t set, unsigned long long frame, BlockEntry* out)
{
    for (size_t n = 0, i = BlockHash(set); n < kBlockProbe; ++n, i = (i + 1) & (kBlocks - 1))
    {
        const BlockEntry& e = g_blocks[i];
        if (e.frame != frame && e.frame + 1 != frame)
            return false; // (an empty / older slot ends the probe sequence)
        if (e.set == set)
        {
            *out = e;
            return true;
        }
    }
    return false;
}

// THE CONSTANT RING (vkhudeye.cpp's ReadRing / Locate, copied): ring = [[vk+599AB50]+0x40]; its VkBuffer [[ring]+0x30], CPU base
// [ring+0x10]. Read once a present while tracking -- the analysed GRB_vulkan.exe build only. Reads only.
constexpr uintptr_t kVkRingGlobal = 0x599AB50;
std::atomic<uint64_t> g_ringBuffer{0}, g_ringBase{0};

void ReadRing()
{
    uint64_t buffer = 0, base = 0;
    uintptr_t g = 0, ring = 0, inner = 0;
    if (game::IsVulkanHost() && game::Read(game::Base() + kVkRingGlobal, &g) && g >= 0x10000 && game::Read(g + 0x40, &ring) && ring >= 0x10000 &&
        game::Read(ring + 0x10, &base) && base >= 0x10000 && game::Read(ring, &inner) && inner >= 0x10000 && game::Read(inner + 0x30, &buffer) && buffer)
    {
        g_ringBase.store(base, std::memory_order_relaxed);
        g_ringBuffer.store(buffer, std::memory_order_relaxed);
        return;
    }
    g_ringBase.store(0, std::memory_order_relaxed);
    g_ringBuffer.store(0, std::memory_order_relaxed);
}

// A block's CPU address: vkconst's buffer -> memory -> mapped pointer, checked against the ring's own pointer when the buffer is the
// ring's; the ring's alone when vkconst doesn't know the buffer; the two disagreeing: 0. (Reads only -- we never write these blocks.)
uintptr_t Locate(uint64_t buffer, VkDeviceSize offset, VkDeviceSize range)
{
    uint8_t* cpu = nullptr;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize memOffset = 0;
    uint32_t type = 0;
    const bool tracked = buffer && vkconst::Resolve(As<VkBuffer>(buffer), offset, range, &cpu, &memory, &memOffset, &type);
    const uint64_t ringBuffer = g_ringBuffer.load(std::memory_order_relaxed);
    if (ringBuffer && buffer == ringBuffer)
    {
        const uintptr_t r = static_cast<uintptr_t>(g_ringBase.load(std::memory_order_relaxed) + offset);
        if (tracked && r != reinterpret_cast<uintptr_t>(cpu))
        {
            g_ringMismatch.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        if (!tracked)
        {
            g_ringFallback.fetch_add(1, std::memory_order_relaxed);
            return r;
        }
    }
    return tracked ? reinterpret_cast<uintptr_t>(cpu) : 0;
}

// ---- COMMAND-BUFFER SLOTS (4.3; vkhudeye.cpp's CbSlot pattern): the game's state per command buffer being recorded. Claimed at
// vkBeginCommandBuffer while tracking, released at vkEndCommandBuffer; a fixed array (a thread's cached slot is always safe to look at:
// checked by key and generation); never-ended ones taken back after 8 presents. ----
struct DrawRec
{
    PhxInfo phx;
    uint64_t boundLayout = 0;
    uint64_t sets[4] = {};
    uint32_t setCount = 0;
    bool dynOffsets = false;
    uint64_t vb = 0, ib = 0;
    VkDeviceSize vbOff = 0, ibOff = 0;
    VkIndexType ibType = VK_INDEX_TYPE_UINT16;
    uint32_t count = 0, inst = 0, first = 0, firstInst = 0;
    int32_t vtxOff = 0;
    uint32_t marker = 0, stencil = 0, run = 0;
    uintptr_t b6 = 0, b8 = 0, b9 = 0; // the set-0 blocks' CPU addresses at record time (0: not resolved / not needed)
    // (2026-12-31, the reviews: vkhudeye's in-place move of b9, asked at the draw -- right after its BeforeDrawIndexed wrote it on this
    // thread. Asked at vkEndCommandBuffer instead, a present in between had already cleared vkhudeye's record of it while the rows in
    // memory stayed moved, and a write still in progress on another thread looked "not moved".)
    bool shifted = false;
    float shiftDx = 0.0f, shiftDy = 0.0f;
    float minDepth = 0.0f, maxDepth = 1.0f;
    bool flipY = false; // (the game's viewport y-flipped -- maintenance1's negative height, which Whole accepts: the redraw's flipped too)
};

struct CbSlot
{
    std::atomic<uint64_t> key{0};
    std::atomic<uint32_t> gen{0};
    unsigned long long frame = 0;
    VkCommandBufferUsageFlags beginFlags = 0; // (vkBeginCommandBuffer's: ONE_TIME_SUBMIT decides how its frame slot is freed)
    PhxInfo phx; // the bound pipeline's (phxOn: a Phoenix one)
    bool phxOn = false;
    // (2026-12-31, the integration review: the bound pipeline's handle only, looked up in the Phoenix table at the first HUD draw after
    // it changed -- not at every graphics bind of every command buffer)
    uint64_t pipe = 0;
    bool phxKnown = true;
    uint64_t layout = 0;
    uint64_t sets[4] = {};
    uint32_t setCount = 0;
    bool dynOffsets = false;
    uint64_t vb = 0, ib = 0;
    VkDeviceSize vbOff = 0, ibOff = 0;
    VkIndexType ibType = VK_INDEX_TYPE_UINT16;
    VkViewport vp{};
    bool haveVp = false;
    bool inHud = false, hadHud = false;
    uint32_t uiW = 0, uiH = 0;
    int hudRp = -1; // the HUD pass's render pass (HudRpIndex)
    uint32_t marker = 0, stencil = 0;
    uint64_t lastVb = 0;
    int run = -1;
    uint32_t k = 0;
    int buf = -1; // its draw-record buffer (g_drawBufs), taken at the first recorded draw
};
CbSlot g_cbs[kCbSlots];
std::mutex g_cbMutex;
std::unordered_map<uint64_t, int> g_cbIndex; // (under g_cbMutex)
std::vector<int> g_cbFree;                   // (under g_cbMutex)
std::vector<DrawRec> g_drawBufs[kDrawBufs];  // (one recording thread owns a taken one; taken / returned under g_cbMutex)
std::vector<int> g_drawFree;                 // (under g_cbMutex)
bool g_cbInit = false;                       // (under g_cbMutex)
std::atomic<unsigned long long> g_claimEpoch{1};

struct CbCache
{
    uint64_t cb = 0;
    int idx = -1;
    uint32_t gen = 0;
    unsigned long long epoch = 0;
};
thread_local CbCache t_cache;

void InitLocked()
{
    if (g_cbInit)
        return;
    g_cbInit = true;
    g_cbFree.reserve(kCbSlots);
    for (int i = kCbSlots - 1; i >= 0; --i)
        g_cbFree.push_back(i);
    g_cbIndex.reserve(kCbSlots * 2);
    g_drawFree.reserve(kDrawBufs);
    for (int i = kDrawBufs - 1; i >= 0; --i)
        g_drawFree.push_back(i);
}

CbSlot* SlotOf(VkCommandBuffer cb)
{
    const uint64_t k = H64(cb);
    CbCache& c = t_cache;
    if (k && c.cb == k)
    {
        if (c.idx >= 0)
        {
            CbSlot& s = g_cbs[c.idx];
            if (s.key.load(std::memory_order_relaxed) == k && s.gen.load(std::memory_order_relaxed) == c.gen)
                return &s;
        }
        else if (c.epoch == g_claimEpoch.load(std::memory_order_acquire))
            return nullptr;
    }
    if (!k)
        return nullptr;
    const unsigned long long epoch = g_claimEpoch.load(std::memory_order_acquire);
    if (!detail::g_live.load(std::memory_order_acquire))
    {
        c = CbCache{k, -1, 0, epoch};
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(g_cbMutex);
    auto it = g_cbIndex.find(k);
    if (it == g_cbIndex.end())
    {
        c = CbCache{k, -1, 0, g_claimEpoch.load(std::memory_order_relaxed)};
        return nullptr;
    }
    CbSlot& s = g_cbs[it->second];
    c = CbCache{k, it->second, s.gen.load(std::memory_order_relaxed), 0};
    return &s;
}

void ReleaseLocked(std::unordered_map<uint64_t, int>::iterator it)
{
    CbSlot& s = g_cbs[it->second];
    s.key.store(0, std::memory_order_relaxed);
    s.gen.fetch_add(1, std::memory_order_relaxed);
    if (s.buf >= 0)
    {
        g_drawFree.push_back(s.buf);
        s.buf = -1;
    }
    g_cbFree.push_back(it->second);
    detail::g_live.fetch_sub(1, std::memory_order_release);
}

void ReclaimLocked(unsigned long long olderThan)
{
    const unsigned long long f = g_frame.load(std::memory_order_relaxed);
    for (auto it = g_cbIndex.begin(); it != g_cbIndex.end();)
    {
        // (2026-12-31, the reviews: never one holding a draw buffer -- its recording thread may still be pushing into that vector or
        // redrawing from it without our lock, and the buffer handed to another command buffer would be written by two threads. Such a
        // slot is released by its own end or its next begin.)
        if (f > g_cbs[it->second].frame + olderThan && g_cbs[it->second].buf < 0)
        {
            ReleaseLocked(it);
            it = g_cbIndex.erase(it);
            g_cbReclaimed.fetch_add(1, std::memory_order_relaxed);
        }
        else
            ++it;
    }
}

bool TakeDrawBuf(CbSlot& s, uint64_t cb)
{
    std::lock_guard<std::mutex> lock(g_cbMutex);
    InitLocked();
    if (g_drawFree.empty() || s.key.load(std::memory_order_relaxed) != cb)
        return false; // (none free / the slot taken back meanwhile: a buffer on it would be another command buffer's to return)
    s.buf = g_drawFree.back();
    g_drawFree.pop_back();
    std::vector<DrawRec>& v = g_drawBufs[s.buf];
    v.clear();
    if (v.capacity() < kMaxDraws)
        v.reserve(kMaxDraws); // (once per buffer per session)
    return true;
}

// The game's viewport covers the HUD pass's render area (vkhudeye's Whole: +/- 2 px; a y-flipped one too).
bool Whole(const CbSlot& s)
{
    if (!s.haveVp)
        return false;
    const VkViewport& v = s.vp;
    const float W = static_cast<float>(s.uiW), H = static_cast<float>(s.uiH);
    if (std::fabs(v.x) > 2.0f || std::fabs(v.width - W) > 2.0f)
        return false;
    return (std::fabs(v.y) <= 2.0f && std::fabs(v.height - H) <= 2.0f) || (std::fabs(v.y - H) <= 2.0f && std::fabs(v.height + H) <= 2.0f);
}

// ---- FRAME SLOTS (4.5): a redraw's descriptor pool, constant ring and fence. Free -> Recorded (claimed at a command buffer's end) ->
// Submitted (its command buffer went in: an empty batch signals the fence after it) -> taken again once that fence is signalled. Never
// waited for. Orphan: its command buffer went in but the fence's batch was refused -- fenced at a later present on that queue. ----
enum class SlotState : int
{
    Free,
    Recorded,
    Submitted,
    Orphan,
};
struct FrameSlot
{
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkBuffer ring = VK_NULL_HANDLE;
    VkDeviceMemory ringMemory = VK_NULL_HANDLE;
    uint8_t* ringPtr = nullptr;
    VkDeviceSize ringSize = 0;
    VkFence fence = VK_NULL_HANDLE;
    SlotState state = SlotState::Free; // (under g_fsMutex)
    uint64_t cb = 0;
    uint64_t queue = 0;
    unsigned long long claimedAt = 0;
    // (2026-12-31, the Vulkan review: a command buffer begun without ONE_TIME_SUBMIT may be submitted again without being recorded
    // again -- that second execution reads this slot's twins and ring too, and gets no fence of ours. Such a slot is taken again only
    // once its buffer has been begun again (which proves no execution of it is pending) AND its fence has signalled.)
    bool oneTime = false; // its command buffer was begun with VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT
    bool rebegun = false; // its command buffer begun again since (any begin flags)
};
FrameSlot g_fs[kFrameSlots];
std::mutex g_fsMutex;
// The command buffer each frame slot not Free belongs to (0 when Free or once that buffer was begun again), written under g_fsMutex:
// vkBeginCommandBuffer compares lock-free
// and locks only on a match (2026-12-31, the integration review: no global lock on every begin while a redraw waits for its submit).
std::atomic<uint64_t> g_fsWatch[kFrameSlots];
std::atomic<uint64_t> g_lastHudQueue{0};   // the queue the last redraw's command buffer went in on
std::atomic<bool> g_panelSubmitted{false}; // a redraw has gone in (the panel's layout is TRANSFER_SRC from then on)
// (2026-12-31, the logic review: the capture's delivery proven -- a hand-off went in. Until then no draw is left out of the eyes: a
// panel that never reaches vrhud must not take HUD parts away from the view.)
std::atomic<bool> g_handedOff{false};
// (the present thread only) hand-offs skipped in a row for another queue; tracked time without the HUD pass recognised (ms)
int g_otherRun = 0;
unsigned long long g_noHudMs = 0, g_noHudLast = 0;

// ---- RESOURCES (4.6): made once on the present thread, kept for the session (game command buffers reference them) ----
struct Resources
{
    int srcRp = -1; // the HUD render pass copy ours is made from (HudRpIndex)
    VkFormat colorFormat = VK_FORMAT_UNDEFINED, dsFormat = VK_FORMAT_UNDEFINED;
    VkImageLayout colorLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, dsLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    VkImageAspectFlags dsAspect = 0;
    VkImage panel = VK_NULL_HANDLE, depth = VK_NULL_HANDLE;
    VkDeviceMemory panelMemory = VK_NULL_HANDLE, depthMemory = VK_NULL_HANDLE;
    VkImageView panelView = VK_NULL_HANDLE, depthView = VK_NULL_HANDLE;
    VkRenderPass rp = VK_NULL_HANDLE, decorRp = VK_NULL_HANDLE;
    VkFramebuffer fb = VK_NULL_HANDLE, decorFb = VK_NULL_HANDLE;
    // the hand-off (present thread only)
    uint32_t family = VK_QUEUE_FAMILY_IGNORED;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cb[2] = {};
    VkFence fence[2] = {};
    int next = 0;
    ID3D11Texture2D* tex = nullptr; // (kept for the session: its KMT handle must stay valid)
    HANDLE handle = nullptr;
    VkImage shared = VK_NULL_HANDLE;
    VkDeviceMemory sharedMemory = VK_NULL_HANDLE;
};
Resources g_res;                       // (written by the present thread before g_resReady; read-only for others after it)
std::atomic<bool> g_resReady{false};

VkDeviceSize AlignUp(VkDeviceSize v, VkDeviceSize a) { return a ? (v + a - 1) / a * a : v; }

// A memory type of `bits` with all of `need`, preferring one that also has `prefer`; 0xFFFFFFFF = none.
uint32_t MemoryType(const vkhost::DeviceInfo& dev, uint32_t bits, VkMemoryPropertyFlags need, VkMemoryPropertyFlags prefer)
{
    for (int pass = 0; pass < 2; ++pass)
    {
        const VkMemoryPropertyFlags want = pass == 0 ? need | prefer : need;
        for (uint32_t i = 0; i < dev.memory.memoryTypeCount; ++i)
            if ((bits & (1u << i)) && (dev.memory.memoryTypes[i].propertyFlags & want) == want)
                return i;
    }
    return 0xFFFFFFFFu;
}

// ---- logs ----
void LogPipelineOnce(const DrawRec& d)
{
    static std::atomic<uint64_t> logged[64] = {};
    static std::atomic<int> n{0};
    for (auto& l : logged)
        if (l.load(std::memory_order_relaxed) == d.phx.pipeline)
            return;
    const int i = n.fetch_add(1, std::memory_order_relaxed);
    if (i >= 64)
        return;
    logged[i].store(d.phx.pipeline, std::memory_order_relaxed);
    auto onOff = [](int v) { return v < 0 ? "-" : v ? "on" : "off"; };
    BPVR_LOG("vulkan HUD capture: pipe#%u (vs %s | ps %s) redrawn into the panel -- %s; depth test %s, depth write %s, stencil %s", d.phx.id, d.phx.vs,
             d.phx.ps, FamText(d.phx.family), onOff(d.phx.depthTest), onOff(d.phx.depthWrite), onOff(d.phx.stencilTest));
}

void LogStaticOnce(const DrawRec& d)
{
    static std::atomic<int> n{0};
    if (n.fetch_add(1, std::memory_order_relaxed) < 8)
        BPVR_ERROR("vulkan HUD capture: pipe#%u (vs %s | ps %s) has a static %s -- its draws are left out of the panel", d.phx.id, d.phx.vs, d.phx.ps,
                   !d.phx.dynVp && !d.phx.dynSc ? "viewport and scissor" : !d.phx.dynVp ? "viewport" : "scissor");
}

// ---- THE REDRAW (4.5), recorded into the game's HUD command buffer at its end ----
// A frame slot for a redraw: a free one, or a submitted one whose fence has signalled (polled, never waited) -- and whose command
// buffer, when it was not begun ONE_TIME_SUBMIT, has been begun again since. -1 = none.
int TakeSlot(const vkhost::DeviceInfo& dev, uint64_t cb, bool oneTime)
{
    std::lock_guard<std::mutex> lock(g_fsMutex);
    int pick = -1;
    for (int i = 0; i < kFrameSlots && pick < 0; ++i)
        if (g_fs[i].state == SlotState::Free)
            pick = i;
    for (int i = 0; i < kFrameSlots && pick < 0; ++i)
        if (g_fs[i].state == SlotState::Submitted && (g_fs[i].oneTime || g_fs[i].rebegun) &&
            dev.cfn.vkGetFenceStatus(dev.device, g_fs[i].fence) == VK_SUCCESS)
            pick = i;
    if (pick < 0)
        return -1;
    FrameSlot& f = g_fs[pick];
    f.state = SlotState::Recorded;
    f.cb = cb;
    f.queue = 0;
    f.claimedAt = g_frame.load(std::memory_order_relaxed);
    f.oneTime = oneTime;
    f.rebegun = false;
    g_fsWatch[pick].store(cb, std::memory_order_relaxed);
    detail::g_recorded.fetch_add(1, std::memory_order_release);
    return pick;
}

// A frame slot back to Free (under g_fsMutex).
void FreeSlotLocked(int i)
{
    g_fs[i].state = SlotState::Free;
    g_fsWatch[i].store(0, std::memory_order_relaxed);
}

struct TwinCtx
{
    const vkhost::DeviceInfo* dev = nullptr;
    FrameSlot* slot = nullptr;
    VkDeviceSize ringAt = 0;
    uint32_t sets = 0;
};

// A set-0 twin: the game's set 0's bindings `copyBindings` copied, `binding` written to `size` bytes of `data` in our ring. 0 = none
// (no room, no layout, the allocation refused) -- the draw keeps the game's set 0.
uint64_t MakeTwin(TwinCtx& t, const DrawRec& d, const void* data, VkDeviceSize size, uint32_t binding, const uint32_t* copyBindings, uint32_t copies)
{
    // (2026-12-31, the integration review: the layout the game bound the sets with first -- alive while this buffer records, and the one
    // the redraw binds with; the pipeline's creation layout may already be destroyed and forgotten)
    uint64_t layout0 = d.boundLayout ? Set0Layout(d.boundLayout) : 0;
    if (!layout0 && d.phx.layout)
        layout0 = Set0Layout(d.phx.layout);
    if (!layout0)
    {
        g_noLayout.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    const VkDeviceSize step = AlignUp(size, g_align);
    if (t.ringAt + step > t.slot->ringSize || t.sets >= kPoolSets)
    {
        g_noRoom.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    const vkhost::CaptureFns& cf = t.dev->cfn;
    VkDescriptorSetLayout l0 = As<VkDescriptorSetLayout>(layout0);
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = t.slot->pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &l0;
    VkDescriptorSet twin = VK_NULL_HANDLE;
    const VkResult r = cf.vkAllocateDescriptorSets(t.dev->device, &ai, &twin);
    if (r != VK_SUCCESS)
    {
        g_allocFailed.fetch_add(1, std::memory_order_relaxed);
        static std::atomic<int> told{0};
        if (told.fetch_add(1, std::memory_order_relaxed) < 3)
            BPVR_ERROR("vulkan HUD capture: a set-0 twin could not be allocated (%d) -- that draw keeps the game's constants", static_cast<int>(r));
        return 0;
    }
    ++t.sets;
    memcpy(t.slot->ringPtr + t.ringAt, data, static_cast<size_t>(size)); // (host-coherent; written in order, never read back)
    VkCopyDescriptorSet c[4];
    for (uint32_t i = 0; i < copies && i < 4; ++i)
    {
        c[i] = VkCopyDescriptorSet{VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET};
        c[i].srcSet = As<VkDescriptorSet>(d.sets[0]);
        c[i].srcBinding = copyBindings[i];
        c[i].dstSet = twin;
        c[i].dstBinding = copyBindings[i];
        c[i].descriptorCount = 1;
    }
    VkDescriptorBufferInfo bi{};
    bi.buffer = t.slot->ring;
    bi.offset = t.ringAt;
    bi.range = size;
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = twin;
    w.dstBinding = binding;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    w.pBufferInfo = &bi;
    cf.vkUpdateDescriptorSets(t.dev->device, 1, &w, copies < 4 ? copies : 4, c); // (the driver's: neither vkconst nor we see it)
    t.ringAt += step;
    return H64(twin);
}

// The set 0 a member draw is redrawn with: a twin with its constants mapped into the panel, or the game's own.
uint64_t Set0For(TwinCtx& t, const DrawRec& d, const hudcap::VkMap& map, std::unordered_map<uint64_t, uint64_t>& cache)
{
    const uint64_t game = d.sets[0];
    if (d.phx.family == kFamPlain || !game)
    {
        g_plain.fetch_add(1, std::memory_order_relaxed);
        return game;
    }
    auto it = cache.find(game * 4 + static_cast<uint64_t>(d.phx.family));
    if (it != cache.end())
        return it->second ? it->second : game;
    uint64_t twin = 0;
    const float s = map.s > 0.0f ? map.s : 1.0f;
    if (d.phx.family == kFamMask)
    {
        uint32_t count = 0;
        if (!d.b8 || !d.b9)
            g_unresolved.fetch_add(1, std::memory_order_relaxed);
        else if (!game::ReadBytes(d.b8, &count, sizeof(count)))
            g_fault.fetch_add(1, std::memory_order_relaxed);
        else if (count == 0)
            g_count0.fetch_add(1, std::memory_order_relaxed); // (no mask: the rows are unused -- the game's set as it is)
        else
        {
            // SoftMaskParams0 [8] @0 / Params1 [8] @128: rows 0-15 (a, b, c, w), u = a x + b y + c on FragCoord; Params2 / 3 untouched.
            // vkhudeye's in-place per-eye move (z -= a dx + b dy, once a frame) taken back out first -- as it stood at the draw
            // (DrawRec.shifted; 2026-12-31, the reviews: asked only here, a present in between had cleared vkhudeye's record while
            // the rows stayed moved). Not moved then: asked again now, before and after the read (the block may have been moved by
            // a later draw sharing it -- vkhudeye's pass not applied yet at this one), the read made again if that changed between.
            float rows[128];
            bool shifted = d.shifted;
            float dx = d.shiftDx, dy = d.shiftDy;
            bool ok = false;
            if (shifted)
                ok = game::ReadBytes(d.b9, rows, sizeof(rows));
            else
            {
                float dx2 = 0.0f, dy2 = 0.0f;
                shifted = vkhudeye::BlockShift(d.b9, &dx, &dy);
                ok = game::ReadBytes(d.b9, rows, sizeof(rows));
                const bool shifted2 = vkhudeye::BlockShift(d.b9, &dx2, &dy2);
                if (ok && shifted2 != shifted)
                {
                    g_shiftRace.fetch_add(1, std::memory_order_relaxed);
                    shifted = shifted2;
                    dx = dx2;
                    dy = dy2;
                    ok = game::ReadBytes(d.b9, rows, sizeof(rows));
                }
            }
            if (!ok)
                g_fault.fetch_add(1, std::memory_order_relaxed);
            else
            {
                if (shifted)
                {
                    g_undone.fetch_add(1, std::memory_order_relaxed);
                    for (int r = 0; r < 16; ++r)
                        rows[4 * r + 2] += rows[4 * r + 0] * dx + rows[4 * r + 1] * dy;
                }
                // our pixel p' = v + s p: (a / s, b / s, c - (a vx + b vy) / s)
                for (int r = 0; r < 16; ++r)
                {
                    float* q = rows + 4 * r;
                    const float a = q[0], b = q[1];
                    q[2] -= (a * map.vx + b * map.vy) / s;
                    q[0] = a / s;
                    q[1] = b / s;
                }
                static const uint32_t kCopy[3] = {1, 5, 8};
                twin = MakeTwin(t, d, rows, sizeof(rows), 9, kCopy, 3);
                if (twin)
                    g_twinMask.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    else
    {
        float f[16];
        if (!d.b6)
            g_unresolved.fetch_add(1, std::memory_order_relaxed);
        else if (!game::ReadBytes(d.b6, f, sizeof(f)))
            g_fault.fetch_add(1, std::memory_order_relaxed);
        else
        {
            f[13] /= s; // Gradient (byte 52): the edge band in distance units -- crisp at any size (hudcap.cpp's DX11 patch)
            static const uint32_t kCopy[2] = {1, 5};
            twin = MakeTwin(t, d, f, sizeof(f), 6, kCopy, 2);
            if (twin)
                g_twinDf.fetch_add(1, std::memory_order_relaxed);
        }
    }
    cache[game * 4 + static_cast<uint64_t>(d.phx.family)] = twin;
    return twin ? twin : game;
}

bool CompatibleWithPanel(int rpIdx)
{
    if (rpIdx < 0 || rpIdx >= kHudRps || g_res.srcRp < 0)
        return false;
    if (rpIdx == g_res.srcRp)
        return true;
    int c = g_rpCompat[rpIdx].load(std::memory_order_relaxed);
    if (!c)
    {
        c = Compatible(g_rpCopy[rpIdx], g_rpCopy[g_res.srcRp]) ? 1 : 2;
        g_rpCompat[rpIdx].store(c, std::memory_order_relaxed);
        if (c == 2)
            BPVR_ERROR("vulkan HUD capture: a HUD pass in render pass %llx isn't compatible with the panel's (made from %llx) -- its runs aren't "
                       "redrawn",
                       static_cast<unsigned long long>(g_rpCopy[rpIdx].handle), static_cast<unsigned long long>(g_rpCopy[g_res.srcRp].handle));
    }
    return c == 1;
}

void Redraw(VkCommandBuffer cb, CbSlot& s)
{
    const std::vector<DrawRec>& draws = g_drawBufs[s.buf];
    const size_t n = draws.size();
    if (!n || s.run < 0)
        return;
    g_hudCbs.fetch_add(1, std::memory_order_relaxed);
    const unsigned runs = static_cast<unsigned>(s.run) + 1;
    g_runs.fetch_add(runs, std::memory_order_relaxed);
    thread_local std::vector<hudcap::VkStep> t_steps;
    thread_local std::vector<uint8_t> t_member;
    thread_local std::vector<uint64_t> t_set0;
    thread_local std::unordered_map<uint64_t, uint64_t> t_twins;
    t_steps.resize(n);
    for (size_t i = 0; i < n; ++i)
    {
        hudcap::VkStep& st = t_steps[i];
        st.count = draws[i].count;
        st.start = draws[i].first;
        st.base = draws[i].vtxOff;
        st.run = draws[i].run;
    }
    t_member.assign(runs, 0);
    hudcap::VkMap map;
    const int m = hudcap::VkPlan(H64(cb), t_steps.data(), n, runs, s.uiW, s.uiH, g_limits, t_member.data(), &map);
    if (m <= 0 || map.page < 0)
        return;
    g_members.fetch_add(m, std::memory_order_relaxed);
    if (s.inHud)
    {
        g_passOpen.fetch_add(1, std::memory_order_relaxed); // (a render pass still open at the end: invalid use -- nothing recorded)
        return;
    }
    if (!CompatibleWithPanel(s.hudRp))
    {
        g_incompatible.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const vkhost::DeviceInfo* dev = vkhost::Device();
    if (!dev)
        return;
    const bool oneTime = (s.beginFlags & VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT) != 0;
    {
        static std::atomic<int> told{0};
        if (told.fetch_add(1, std::memory_order_relaxed) == 0)
            BPVR_LOG("vulkan HUD capture: the first redraw goes into command buffer %llx, begun with flags 0x%X (%s) -- its frame slot is taken "
                     "again %s",
                     static_cast<unsigned long long>(H64(cb)), static_cast<unsigned>(s.beginFlags), oneTime ? "one-time submit" : "NOT one-time submit",
                     oneTime ? "once its fence has signalled" : "only once the buffer is begun again and its fence has signalled");
    }
    const int fsIdx = TakeSlot(*dev, H64(cb), oneTime);
    if (fsIdx < 0)
    {
        g_slotBusy.fetch_add(1, std::memory_order_relaxed); // (every slot's redraw still in flight: this frame's skipped, never waited)
        return;
    }
    FrameSlot& f = g_fs[fsIdx];
    const vkhost::DeviceFns& fn = dev->fn;
    const vkhost::CaptureFns& cf = dev->cfn;
    // (the slot is ours alone now: its fence and pool reset outside the lock)
    fn.vkResetFences(dev->device, 1, &f.fence);
    cf.vkResetDescriptorPool(dev->device, f.pool, 0);
    TwinCtx t;
    t.dev = dev;
    t.slot = &f;
    t_twins.clear();
    t_set0.assign(n, 0);
    const DrawRec* firstMember = nullptr;
    for (size_t i = 0; i < n; ++i)
    {
        const DrawRec& d = draws[i];
        if (d.run >= runs || !t_member[d.run])
            continue;
        if (!firstMember)
            firstMember = &d;
        if (d.phx.dynVp && d.phx.dynSc && !d.dynOffsets && d.setCount && d.boundLayout)
            t_set0[i] = Set0For(t, d, map, t_twins);
    }
    if (!firstMember)
    {
        // (members with no recorded draw: the slot back unused)
        std::lock_guard<std::mutex> lock(g_fsMutex);
        FreeSlotLocked(fsIdx);
        detail::g_recorded.fetch_sub(1, std::memory_order_release);
        return;
    }
    // the panel and its depth / stencil: anything before is discarded (the hand-off's blit read it -- earlier on this queue)
    VkImageMemoryBarrier b[2] = {{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER}, {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER}};
    b[0].srcAccessMask = 0;
    b[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    b[0].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b[0].newLayout = g_res.colorLayout;
    b[0].srcQueueFamilyIndex = b[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b[0].image = g_res.panel;
    b[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    b[1] = b[0];
    // (2026-12-31, the Vulkan review: the last redraw's depth / stencil writes made available before this one's -- write after write)
    b[1].srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    b[1].dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    b[1].newLayout = g_res.dsLayout;
    b[1].image = g_res.depth;
    b[1].subresourceRange = {g_res.dsAspect, 0, 1, 0, 1};
    fn.vkCmdPipelineBarrier(cb,
                            VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                            0, 0, nullptr, 0, nullptr, 2, b);
    VkClearValue cv[2] = {};
    cv[0].color.float32[0] = kPlate[0];
    cv[0].color.float32[1] = kPlate[1];
    cv[0].color.float32[2] = kPlate[2];
    cv[0].color.float32[3] = 1.0f;
    cv[1].depthStencil.depth = 1.0f;
    cv[1].depthStencil.stencil = firstMember->stencil; // (the mask scope's clear value the first member draw ran under; 0 before any)
    VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rbi.renderPass = g_res.rp;
    rbi.framebuffer = g_res.fb;
    rbi.renderArea.extent = {kW, kH};
    rbi.clearValueCount = 2;
    rbi.pClearValues = cv;
    cf.vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    // the page rect scaled into the content area: the whole UI target's viewport mapped, the scissor = the content area
    VkViewport vp{map.vx, map.vy, map.vw, map.vh, firstMember->minDepth, firstMember->maxDepth};
    if (firstMember->flipY)
    {
        // (2026-12-31, the integration review: Whole accepts the game's y-flipped viewport (y = H, height = -H); the same flip here keeps
        // every vertex at v + s p in window pixels, the mapping the soft-mask remap assumes -- an unflipped one would draw it upside down)
        vp.y = map.vy + map.vh;
        vp.height = -map.vh;
    }
    cf.vkCmdSetViewport(cb, 0, 1, &vp);
    VkRect2D sc;
    sc.offset = {map.sc[0], map.sc[1]};
    sc.extent = {static_cast<uint32_t>(map.sc[2] > 0 ? map.sc[2] : 0), static_cast<uint32_t>(map.sc[3] > 0 ? map.sc[3] : 0)};
    cf.vkCmdSetScissor(cb, 0, 1, &sc);
    const bool stencil = HasStencil(g_res.dsFormat);
    uint32_t marker = firstMember->marker;
    uint64_t pipe = 0, layout = 0, vb = 0, ib = 0;
    VkDeviceSize vbOff = 0, ibOff = 0;
    VkIndexType ibType = VK_INDEX_TYPE_UINT16;
    uint64_t bound[4] = {};
    uint32_t boundCount = 0;
    long long drawn = 0;
    for (size_t i = 0; i < n; ++i)
    {
        const DrawRec& d = draws[i];
        if (d.run >= runs || !t_member[d.run])
            continue;
        if (!d.phx.dynVp || !d.phx.dynSc)
        {
            g_staticSkipped.fetch_add(1, std::memory_order_relaxed);
            LogStaticOnce(d);
            continue;
        }
        // (2026-12-31, the integration review: and no vertex / index buffer seen -- bound by a path the detours don't watch -- would
        // be drawn from a null handle)
        if (d.dynOffsets || !d.setCount || !d.boundLayout || !d.vb || !d.ib)
        {
            g_dynSkipped.fetch_add(1, std::memory_order_relaxed); // (dynamic offsets aren't kept / no sets bound: can't be bound again)
            continue;
        }
        if (d.marker != marker && stencil)
        {
            // a new mask scope (the game's rp#28 stencil clear between HUD passes): our stencil cleared the same way
            VkClearAttachment ca{};
            ca.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
            ca.clearValue.depthStencil.depth = 1.0f;
            ca.clearValue.depthStencil.stencil = d.stencil;
            VkClearRect cr{};
            cr.rect.extent = {kW, kH};
            cr.layerCount = 1;
            cf.vkCmdClearAttachments(cb, 1, &ca, 1, &cr);
        }
        marker = d.marker;
        if (d.phx.pipeline != pipe)
        {
            cf.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, As<VkPipeline>(d.phx.pipeline));
            pipe = d.phx.pipeline;
            LogPipelineOnce(d);
        }
        uint64_t want[4] = {t_set0[i] ? t_set0[i] : d.sets[0], d.sets[1], d.sets[2], d.sets[3]};
        const uint32_t count = d.setCount < 4 ? d.setCount : 4;
        bool same = layout == d.boundLayout && boundCount == count;
        for (uint32_t k = 0; k < count && same; ++k)
            same = bound[k] == want[k];
        if (!same)
        {
            VkDescriptorSet sets[4];
            for (uint32_t k = 0; k < count; ++k)
                sets[k] = As<VkDescriptorSet>(want[k]);
            cf.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, As<VkPipelineLayout>(d.boundLayout), 0, count, sets, 0, nullptr);
            layout = d.boundLayout;
            boundCount = count;
            for (uint32_t k = 0; k < 4; ++k)
                bound[k] = k < count ? want[k] : 0;
        }
        if (d.vb != vb || d.vbOff != vbOff)
        {
            VkBuffer buf = As<VkBuffer>(d.vb);
            const VkDeviceSize off = d.vbOff;
            cf.vkCmdBindVertexBuffers(cb, 0, 1, &buf, &off);
            vb = d.vb;
            vbOff = d.vbOff;
        }
        if (d.ib != ib || d.ibOff != ibOff || d.ibType != ibType)
        {
            cf.vkCmdBindIndexBuffer(cb, As<VkBuffer>(d.ib), d.ibOff, d.ibType);
            ib = d.ib;
            ibOff = d.ibOff;
            ibType = d.ibType;
        }
        cf.vkCmdDrawIndexed(cb, d.count, d.inst, d.first, d.vtxOff, d.firstInst);
        ++drawn;
    }
    cf.vkCmdEndRenderPass(cb);
    // the panel for the present's hand-off (TRANSFER_SRC from now on; the hand-off's barriers keep it so)
    VkImageMemoryBarrier e{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    e.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    e.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    e.oldLayout = g_res.colorLayout;
    e.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    e.srcQueueFamilyIndex = e.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    e.image = g_res.panel;
    e.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    fn.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &e);
    // (2026-12-31, the logic review: fresh only when something of the page was drawn -- else vrhud gets the plate alone with its
    // "nothing of this page is drawn now" note, as before a redraw)
    if (drawn > 0)
        hudcap::VkNotePass(map.page);
    g_redraws.fetch_add(1, std::memory_order_relaxed);
    g_redrawDraws.fetch_add(drawn, std::memory_order_relaxed);
    g_lastS.store(map.s, std::memory_order_relaxed);
    g_lastPage.store(map.page, std::memory_order_relaxed);
}

// ---- RESOURCES (4.6), the present thread ----
bool Fail(const char* step, VkResult r)
{
    g_failed = true;
    settings::gVkHudCapReady.store(false, std::memory_order_relaxed);
    detail::g_track.store(false, std::memory_order_relaxed);
    BPVR_ERROR("vulkan HUD capture: %s failed (%d) -- the wrist screen keeps the mod's own pages this session", step, static_cast<int>(r));
    return false;
}

bool MakeImage(const vkhost::DeviceInfo& dev, VkFormat format, VkImageUsageFlags usage, VkImageAspectFlags aspect, VkImage* image,
               VkDeviceMemory* memory, VkImageView* view, VkResult* res)
{
    const vkhost::DeviceFns& fn = dev.fn;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = format;
    ci.extent = {kW, kH, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = usage;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkResult r = fn.vkCreateImage(dev.device, &ci, nullptr, image);
    if (r == VK_SUCCESS)
    {
        VkMemoryRequirements req{};
        fn.vkGetImageMemoryRequirements(dev.device, *image, &req);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = MemoryType(dev, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
        r = ai.memoryTypeIndex == 0xFFFFFFFFu ? VK_ERROR_OUT_OF_DEVICE_MEMORY : fn.vkAllocateMemory(dev.device, &ai, nullptr, memory);
        if (r == VK_SUCCESS)
            r = fn.vkBindImageMemory(dev.device, *image, *memory, 0);
    }
    if (r == VK_SUCCESS)
    {
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = *image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = format;
        vi.subresourceRange = {aspect, 0, 1, 0, 1};
        r = dev.cfn.vkCreateImageView(dev.device, &vi, nullptr, view);
    }
    *res = r;
    return r == VK_SUCCESS;
}

// The panel's render pass: the HUD pass's copy with only its load / store ops and initial / final layouts changed (compatible with
// every Phoenix pipeline made for the HUD pass).
VkResult MakeRedrawPass(const vkhost::DeviceInfo& dev, const RpCopy& c, VkRenderPass* out)
{
    std::vector<VkAttachmentDescription> at = c.attachments;
    at[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    at[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    at[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    at[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    at[0].initialLayout = at[0].finalLayout = g_res.colorLayout;
    at[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    at[1].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    at[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    at[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    at[1].initialLayout = at[1].finalLayout = g_res.dsLayout;
    VkSubpassDescription sp{};
    sp.flags = c.subpassFlags;
    sp.pipelineBindPoint = c.bindPoint;
    sp.inputAttachmentCount = static_cast<uint32_t>(c.input.size());
    sp.pInputAttachments = c.input.empty() ? nullptr : c.input.data();
    sp.colorAttachmentCount = static_cast<uint32_t>(c.color.size());
    sp.pColorAttachments = c.color.empty() ? nullptr : c.color.data();
    sp.pResolveAttachments = c.resolve.empty() ? nullptr : c.resolve.data();
    sp.pDepthStencilAttachment = c.hasDepth ? &c.depth : nullptr;
    sp.preserveAttachmentCount = static_cast<uint32_t>(c.preserve.size());
    sp.pPreserveAttachments = c.preserve.empty() ? nullptr : c.preserve.data();
    VkRenderPassCreateInfo ci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    ci.flags = c.flags;
    ci.attachmentCount = static_cast<uint32_t>(at.size());
    ci.pAttachments = at.data();
    ci.subpassCount = 1;
    ci.pSubpasses = &sp;
    ci.dependencyCount = static_cast<uint32_t>(c.dependencies.size());
    ci.pDependencies = c.dependencies.empty() ? nullptr : c.dependencies.data();
    return dev.cfn.vkCreateRenderPass(dev.device, &ci, nullptr, out); // (the driver's: vkcore never records it)
}

// The decoration's pass: the panel alone, LOADed, COLOR_ATTACHMENT_OPTIMAL in and out (the hand-off's barriers move it).
VkResult MakeDecorPass(const vkhost::DeviceInfo& dev, VkRenderPass* out)
{
    VkAttachmentDescription a{};
    a.format = g_res.colorFormat;
    a.samples = VK_SAMPLE_COUNT_1_BIT;
    a.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    a.initialLayout = a.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sp{};
    sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sp.colorAttachmentCount = 1;
    sp.pColorAttachments = &ref;
    VkRenderPassCreateInfo ci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    ci.attachmentCount = 1;
    ci.pAttachments = &a;
    ci.subpassCount = 1;
    ci.pSubpasses = &sp;
    return dev.cfn.vkCreateRenderPass(dev.device, &ci, nullptr, out);
}

VkResult MakeFramebuffer(const vkhost::DeviceInfo& dev, VkRenderPass rp, const VkImageView* views, uint32_t count, VkFramebuffer* out)
{
    VkFramebufferCreateInfo ci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    ci.renderPass = rp;
    ci.attachmentCount = count;
    ci.pAttachments = views;
    ci.width = kW;
    ci.height = kH;
    ci.layers = 1;
    return dev.cfn.vkCreateFramebuffer(dev.device, &ci, nullptr, out);
}

VkResult MakeFrameSlot(const vkhost::DeviceInfo& dev, FrameSlot& f)
{
    const vkhost::CaptureFns& cf = dev.cfn;
    // (generous for every core type: whatever the engine's set-0 layout holds, a twin of it fits)
    const VkDescriptorType types[] = {VK_DESCRIPTOR_TYPE_SAMPLER,
                                      VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                      VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                                      VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                      VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER,
                                      VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER,
                                      VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                      VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC,
                                      VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC,
                                      VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT};
    VkDescriptorPoolSize sizes[11];
    sizes[0] = {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, kPoolSets * 32};
    for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); ++i)
        sizes[i + 1] = {types[i], kPoolSets * 8};
    VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pi.maxSets = kPoolSets;
    pi.poolSizeCount = 11;
    pi.pPoolSizes = sizes;
    VkResult r = cf.vkCreateDescriptorPool(dev.device, &pi, nullptr, &f.pool);
    if (r != VK_SUCCESS)
        return r;
    f.ringSize = kPoolSets * (AlignUp(64, g_align) + AlignUp(512, g_align));
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = f.ringSize;
    bi.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    r = cf.vkCreateBuffer(dev.device, &bi, nullptr, &f.ring);
    if (r != VK_SUCCESS)
        return r;
    VkMemoryRequirements req{};
    cf.vkGetBufferMemoryRequirements(dev.device, f.ring, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = MemoryType(dev, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (ai.memoryTypeIndex == 0xFFFFFFFFu)
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    r = dev.fn.vkAllocateMemory(dev.device, &ai, nullptr, &f.ringMemory);
    if (r != VK_SUCCESS)
        return r;
    r = cf.vkBindBufferMemory(dev.device, f.ring, f.ringMemory, 0);
    if (r != VK_SUCCESS)
        return r;
    void* p = nullptr;
    r = cf.vkMapMemory(dev.device, f.ringMemory, 0, VK_WHOLE_SIZE, 0, &p); // (persistently mapped; the driver's -- vkconst never sees it)
    if (r != VK_SUCCESS)
        return r;
    f.ringPtr = static_cast<uint8_t*>(p);
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    return dev.fn.vkCreateFence(dev.device, &fi, nullptr, &f.fence);
}

// The D3D11 keyed-mutex texture vrhud opens (hudcap::Frame.handle): the slot device's (the Vulkan device's LUID adapter), R8G8B8A8
// 1024 x 576, SHADER_RESOURCE, a legacy KMT handle -- vkscope.cpp's EnsureShareVk way; made once, never re-made.
bool MakeShare(const vkhost::DeviceInfo& dev, char* why, size_t n)
{
    ID3D11Device* d3d = vr::SlotDeviceForVk(dev);
    if (!d3d)
    {
        snprintf(why, n, "no slot device (the hand-off's: see its line)");
        return false;
    }
    D3D11_TEXTURE2D_DESC d{};
    d.Width = static_cast<UINT>(hudcap::kPanelW);
    d.Height = static_cast<UINT>(hudcap::kPanelH);
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    d.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
    IDXGIResource* res = nullptr;
    HRESULT hr = d3d->CreateTexture2D(&d, nullptr, &g_res.tex);
    if (SUCCEEDED(hr))
        hr = g_res.tex->QueryInterface(__uuidof(IDXGIResource), reinterpret_cast<void**>(&res));
    if (SUCCEEDED(hr))
        hr = res->GetSharedHandle(&g_res.handle);
    if (res)
        res->Release();
    if (FAILED(hr))
    {
        snprintf(why, n, "the shared texture could not be made (hr 0x%08lX)", static_cast<unsigned long>(hr));
        return false;
    }
    return vr::ImportSharedTextureVk(dev, g_res.handle, VK_FORMAT_R8G8B8A8_UNORM,
                                     VkExtent2D{static_cast<uint32_t>(hudcap::kPanelW), static_cast<uint32_t>(hudcap::kPanelH)}, &g_res.shared,
                                     &g_res.sharedMemory, why, n);
}

void EnsureResources(const vkhost::DeviceInfo& dev, uint32_t family)
{
    const int idx = HudRpIndex(g_hudRpSeen.load(std::memory_order_acquire));
    if (idx < 0 || family == VK_QUEUE_FAMILY_IGNORED)
        return; // (no HUD pass seen yet / the present queue's family unknown)
    const RpCopy& c = g_rpCopy[idx];
    // the copy's shape: exactly 2 attachments, 1 sample, colour 0 + depth / stencil 1 referenced by the one subpass
    VkImageLayout colorLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    for (const VkAttachmentReference& r : c.color)
        if (r.attachment == 0)
            colorLayout = r.layout;
    const bool shape = c.attachments.size() == 2 && c.attachments[0].samples == VK_SAMPLE_COUNT_1_BIT && c.attachments[1].samples == VK_SAMPLE_COUNT_1_BIT &&
                       colorLayout != VK_IMAGE_LAYOUT_UNDEFINED && c.hasDepth && c.depth.attachment == 1 && c.resolve.empty() && c.input.empty();
    if (!shape)
    {
        BPVR_ERROR("vulkan HUD capture: the HUD pass's render pass %llx isn't the expected shape (%zu attachments, %zu colour refs, depth %s)",
                   static_cast<unsigned long long>(c.handle), c.attachments.size(), c.color.size(), c.hasDepth ? "yes" : "no");
        Fail("the HUD render pass's shape", VK_ERROR_FORMAT_NOT_SUPPORTED);
        return;
    }
    Resources& r = g_res;
    r.srcRp = idx;
    r.colorFormat = c.attachments[0].format;
    r.dsFormat = c.attachments[1].format;
    r.colorLayout = colorLayout;
    r.dsLayout = c.depth.layout;
    r.dsAspect = (HasDepth(r.dsFormat) ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (HasStencil(r.dsFormat) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
    VkResult res = VK_SUCCESS;
    if (!MakeImage(dev, r.colorFormat, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                   VK_IMAGE_ASPECT_COLOR_BIT, &r.panel, &r.panelMemory, &r.panelView, &res))
    {
        Fail("the panel image (2048 x 1152)", res);
        return;
    }
    if (!MakeImage(dev, r.dsFormat, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, r.dsAspect, &r.depth, &r.depthMemory, &r.depthView, &res))
    {
        Fail("the panel's depth / stencil image", res);
        return;
    }
    if ((res = MakeRedrawPass(dev, c, &r.rp)) != VK_SUCCESS)
    {
        Fail("the redraw's render pass", res);
        return;
    }
    const VkImageView views[2] = {r.panelView, r.depthView};
    if ((res = MakeFramebuffer(dev, r.rp, views, 2, &r.fb)) != VK_SUCCESS)
    {
        Fail("the redraw's framebuffer", res);
        return;
    }
    if ((res = MakeDecorPass(dev, &r.decorRp)) != VK_SUCCESS || (res = MakeFramebuffer(dev, r.decorRp, &r.panelView, 1, &r.decorFb)) != VK_SUCCESS)
    {
        Fail("the decoration's render pass / framebuffer", res);
        return;
    }
    for (FrameSlot& f : g_fs)
        if ((res = MakeFrameSlot(dev, f)) != VK_SUCCESS)
        {
            Fail("a frame slot (descriptor pool / constant ring / fence)", res);
            return;
        }
    // the hand-off: BandToShare's objects (a pool on the present family, 2 command buffers, 2 fences made signalled)
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = family;
    res = dev.fn.vkCreateCommandPool(dev.device, &pci, nullptr, &r.pool);
    if (res == VK_SUCCESS)
    {
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = r.pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 2;
        res = dev.fn.vkAllocateCommandBuffers(dev.device, &ai, r.cb);
    }
    for (int i = 0; i < 2 && res == VK_SUCCESS; ++i)
    {
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        res = dev.fn.vkCreateFence(dev.device, &fi, nullptr, &r.fence[i]);
    }
    if (res != VK_SUCCESS)
    {
        Fail("the hand-off's command pool / buffers / fences", res);
        return;
    }
    r.family = family;
    char why[200] = "";
    if (!MakeShare(dev, why, sizeof(why)))
    {
        BPVR_ERROR("vulkan HUD capture: no shared texture for vrhud (%s)", why);
        Fail("the shared panel texture", VK_ERROR_INITIALIZATION_FAILED);
        return;
    }
    g_resReady.store(true, std::memory_order_release);
    BPVR_LOG("vulkan HUD capture: resources made -- the panel %ux%u (VkFormat %d) + depth / stencil (VkFormat %d), the redraw pass from the HUD's "
             "render pass %llx (%zu attachments: colour ref layout %d, depth ref layout %d; %zu dependencies), %d frame slots (%u sets, a %llu-byte "
             "constant ring each, alignment %llu), the hand-off on family %u; the shared texture 1024x576 RGBA8 handle %p",
             kW, kH, static_cast<int>(r.colorFormat), static_cast<int>(r.dsFormat), static_cast<unsigned long long>(c.handle), c.attachments.size(),
             static_cast<int>(r.colorLayout), static_cast<int>(r.dsLayout), c.dependencies.size(), kFrameSlots, kPoolSets,
             static_cast<unsigned long long>(g_fs[0].ringSize), static_cast<unsigned long long>(g_align), family, g_res.handle);
}

// ---- THE HAND-OFF (4.7 step 5), the present thread: the decoration, the 2:1 blit into the shared texture, its own keyed submit ----
void HandOff(const vkhost::DeviceInfo& dev, VkQueue queue, uint32_t family, const hudcap::VkFrameWant& want)
{
    Resources& r = g_res;
    const uint64_t hudQueue = g_lastHudQueue.load(std::memory_order_relaxed);
    if (family != r.family || (hudQueue && hudQueue != H64(queue)))
    {
        // (the HUD command buffer went in on another queue: no semaphore orders our read after its redraw -- nothing handed over)
        g_hoOther.fetch_add(1, std::memory_order_relaxed);
        static int told = 0;
        if (told++ < 3)
            BPVR_ERROR("vulkan HUD capture: the present queue %p (family %u) isn't the HUD command buffer's (%llx, the hand-off's family %u) -- "
                       "no hand-off",
                       static_cast<void*>(queue), family, static_cast<unsigned long long>(hudQueue), r.family);
        // (2026-12-31, the logic review: every hand-off skipped while the capture still says ready kept vrhud on the game-HUD pages with
        // no frame -- and the wrist page's elements hidden from the eyes. A steady run of them: the capture off for the session, vrhud
        // back on the mod's own pages.)
        if (++g_otherRun >= 60)
            Fail("the hand-off (the HUD command buffer goes in on another queue than the present's, 60 presents running)", VK_ERROR_FEATURE_NOT_PRESENT);
        return;
    }
    g_otherRun = 0;
    const vkhost::DeviceFns& fn = dev.fn;
    const vkhost::CaptureFns& cf = dev.cfn;
    const int i = r.next;
    if (!r.fence[i] || cf.vkGetFenceStatus(dev.device, r.fence[i]) != VK_SUCCESS)
    {
        g_hoBusy.fetch_add(1, std::memory_order_relaxed); // (its last hand-off still running: skipped -- vrhud keeps the frame it has)
        return;
    }
    VkCommandBuffer cb = r.cb[i];
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VkResult res = fn.vkResetCommandBuffer(cb, 0);
    if (res == VK_SUCCESS)
        res = fn.vkBeginCommandBuffer(cb, &bi);
    if (res != VK_SUCCESS)
    {
        g_hoError.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // fresh: a redraw of this page went in lately (and one ever has -- the panel is TRANSFER_SRC); else the plate alone
    const bool fresh = want.fresh && g_panelSubmitted.load(std::memory_order_relaxed);
    VkImageMemoryBarrier pb{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    pb.srcAccessMask = 0;
    pb.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    pb.oldLayout = fresh ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
    pb.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    pb.srcQueueFamilyIndex = pb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pb.image = r.panel;
    pb.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    fn.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                            0, 0, nullptr, 0, nullptr, 1, &pb);
    VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rbi.renderPass = r.decorRp;
    rbi.framebuffer = r.decorFb;
    rbi.renderArea.extent = {kW, kH};
    cf.vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    auto clear = [&](int l, int t, int rr, int b, const float* rgb) {
        l = l < 0 ? 0 : l;
        t = t < 0 ? 0 : t;
        rr = rr > static_cast<int>(kW) ? static_cast<int>(kW) : rr;
        b = b > static_cast<int>(kH) ? static_cast<int>(kH) : b;
        if (rr <= l || b <= t)
            return;
        VkClearAttachment ca{};
        ca.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ca.colorAttachment = 0;
        ca.clearValue.color.float32[0] = rgb[0];
        ca.clearValue.color.float32[1] = rgb[1];
        ca.clearValue.color.float32[2] = rgb[2];
        ca.clearValue.color.float32[3] = 1.0f;
        VkClearRect cr{};
        cr.rect.offset = {l, t};
        cr.rect.extent = {static_cast<uint32_t>(rr - l), static_cast<uint32_t>(b - t)};
        cr.layerCount = 1;
        cf.vkCmdClearAttachments(cb, 1, &ca, 1, &cr);
    };
    if (!fresh)
        clear(0, 0, static_cast<int>(kW), static_cast<int>(kH), kPlate);
    hudcap::DecorRect rects[48];
    const int nr = hudcap::DecorRects(want.page, want.decor, rects, 48);
    for (int k = 0; k < nr && k < 48; ++k)
        clear(rects[k].l * 2, rects[k].t * 2, rects[k].r * 2, rects[k].b * 2, rects[k].rgb); // (1x panel pixels -> ours)
    cf.vkCmdEndRenderPass(cb);
    VkImageMemoryBarrier b[2] = {{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER}, {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER}};
    b[0] = pb;
    b[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    b[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b[0].oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    b[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    // (the shared texture, from the D3D11 side -- BandToShare's way)
    b[1].srcAccessMask = 0;
    b[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
    b[1].dstQueueFamilyIndex = family;
    b[1].image = r.shared;
    b[1].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    fn.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                            nullptr, 0, nullptr, 2, b);
    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[1] = {static_cast<int32_t>(kW), static_cast<int32_t>(kH), 1};
    blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.dstOffsets[1] = {hudcap::kPanelW, hudcap::kPanelH, 1};
    fn.vkCmdBlitImage(cb, r.panel, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, r.shared, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
    b[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b[1].dstAccessMask = 0;
    b[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b[1].newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b[1].srcQueueFamilyIndex = family;
    b[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
    fn.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &b[1]);
    if (fn.vkEndCommandBuffer(cb) != VK_SUCCESS)
    {
        g_hoError.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // ONE keyed memory (a refused acquire of several leaves the earlier ones acquired -- vkhost.cpp): acquire 0 now or refuse, release 1
    const uint64_t acquireKey = 0, releaseKey = 1;
    const uint32_t timeout = 0;
    VkWin32KeyedMutexAcquireReleaseInfoKHR km{VK_STRUCTURE_TYPE_WIN32_KEYED_MUTEX_ACQUIRE_RELEASE_INFO_KHR};
    km.acquireCount = 1;
    km.pAcquireSyncs = &r.sharedMemory;
    km.pAcquireKeys = &acquireKey;
    km.pAcquireTimeouts = &timeout;
    km.releaseCount = 1;
    km.pReleaseSyncs = &r.sharedMemory;
    km.pReleaseKeys = &releaseKey;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.pNext = &km;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    fn.vkResetFences(dev.device, 1, &r.fence[i]);
    const VkResult sr = fn.vkQueueSubmit(queue, 1, &si, r.fence[i]); // (the driver's: vkcore's submit detour never sees it)
    if (sr == VK_SUCCESS)
    {
        r.next = i ^ 1;
        g_handedOff.store(true, std::memory_order_relaxed);
        hudcap::VkPublish(r.handle, want.page, !fresh);
        g_hoOk.fetch_add(1, std::memory_order_relaxed);
        (fresh ? g_hoFresh : g_hoEmpty).fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // (refused -- vrhud still holds the last frame, nothing consumed: our fence made signalled again, a new one; BandToShare's way)
    (sr == VK_TIMEOUT ? g_hoRefused : g_hoError).fetch_add(1, std::memory_order_relaxed);
    fn.vkDestroyFence(dev.device, r.fence[i], nullptr);
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    if (fn.vkCreateFence(dev.device, &fi, nullptr, &r.fence[i]) != VK_SUCCESS)
    {
        r.fence[i] = VK_NULL_HANDLE;
        Fail("re-making a hand-off fence after a refused submit", VK_ERROR_INITIALIZATION_FAILED);
    }
}

// The present thread: frame slots recorded but never submitted (120 presents) back; an orphan (its fence's batch refused) fenced now when
// its command buffer went in on this queue.
void TendSlots(const vkhost::DeviceInfo& dev, VkQueue queue, unsigned long long frame)
{
    int orphans[kFrameSlots];
    int no = 0;
    {
        std::lock_guard<std::mutex> lock(g_fsMutex);
        for (int i = 0; i < kFrameSlots; ++i)
        {
            FrameSlot& f = g_fs[i];
            if (f.state == SlotState::Recorded && frame > f.claimedAt + 120)
            {
                FreeSlotLocked(i);
                detail::g_recorded.fetch_sub(1, std::memory_order_release);
                g_stale.fetch_add(1, std::memory_order_relaxed);
                static int told = 0;
                if (told++ < 5)
                    BPVR_LOG("vulkan HUD capture: a redraw recorded in command buffer %llx 120 presents ago never went in -- its frame slot freed",
                             static_cast<unsigned long long>(f.cb));
            }
            else if (f.state == SlotState::Orphan && f.queue == H64(queue))
                orphans[no++] = i;
        }
    }
    for (int k = 0; k < no; ++k)
    {
        const VkResult r = dev.fn.vkQueueSubmit(queue, 0, nullptr, g_fs[orphans[k]].fence);
        if (r == VK_SUCCESS)
        {
            std::lock_guard<std::mutex> lock(g_fsMutex);
            g_fs[orphans[k]].state = SlotState::Submitted;
        }
    }
}

void Log10s(unsigned long long now, bool track, const hudcap::VkFrameWant& want)
{
    static unsigned long long next = 0;
    static long long presents = 0;
    ++presents;
    if (!next)
        next = now + 10000;
    if (now < next)
        return;
    next = now + 10000;
    const long long p = presents;
    presents = 0;
    const long long claimed = g_cbsClaimed.exchange(0), full = g_cbFull.exchange(0), reclaimed = g_cbReclaimed.exchange(0), passes = g_hudPasses.exchange(0),
                    markers = g_markers.exchange(0), draws = g_draws.exchange(0), hidden = g_hidden.exchange(0), notWhole = g_notWhole.exchange(0),
                    noBuf = g_noBuf.exchange(0), overflow = g_overflow.exchange(0), hudCbs = g_hudCbs.exchange(0), runs = g_runs.exchange(0),
                    members = g_members.exchange(0), redraws = g_redraws.exchange(0), rdDraws = g_redrawDraws.exchange(0), tMask = g_twinMask.exchange(0),
                    tDf = g_twinDf.exchange(0), undone = g_undone.exchange(0), plain = g_plain.exchange(0), c0 = g_count0.exchange(0),
                    unres = g_unresolved.exchange(0), fault = g_fault.exchange(0), noLayout = g_noLayout.exchange(0), allocF = g_allocFailed.exchange(0),
                    noRoom = g_noRoom.exchange(0), stat = g_staticSkipped.exchange(0), dyn = g_dynSkipped.exchange(0), busy = g_slotBusy.exchange(0),
                    disc = g_discarded.exchange(0), fenced = g_fenced.exchange(0), orph = g_orphans.exchange(0), stale = g_stale.exchange(0),
                    incompat = g_incompatible.exchange(0), open = g_passOpen.exchange(0), bfull = g_blockFull.exchange(0), bw = g_blockWrites.exchange(0),
                    race = g_shiftRace.exchange(0), ringFb = g_ringFallback.exchange(0), ringMis = g_ringMismatch.exchange(0);
    const long long ok = g_hoOk.exchange(0), hbusy = g_hoBusy.exchange(0), refused = g_hoRefused.exchange(0), herr = g_hoError.exchange(0),
                    other = g_hoOther.exchange(0), fresh = g_hoFresh.exchange(0), empty = g_hoEmpty.exchange(0);
    static int lines = 0;
    if (!(track || draws || ok || refused || other) || lines >= 200)
        return;
    ++lines;
    const double pf = p ? static_cast<double>(p) : 1.0;
    BPVR_LOG("vulkan HUD capture (10 s): %lld presents, tracking %s; %lld command buffers tracked (slots full %lld, taken back %lld); %lld HUD passes, "
             "%lld mask-scope markers; %lld HUD draws recorded (%.1f / frame; not whole %lld, no draw buffer %lld, past the cap %lld), %lld hidden "
             "from the eyes; %lld HUD command buffers, %lld runs, %lld member runs; %lld redraws (%lld draws; twins: soft mask %lld, distance field "
             "%lld; per-eye shifts undone %lld; the game's set 0: plain %lld, mask count 0 %lld, unresolved %lld, read faults %lld, no set-0 layout "
             "%lld, allocation refused %lld, no room %lld; left out: static viewport %lld, dynamic offsets / no sets / no buffers %lld; not compatible %lld, pass "
             "open %lld); frame slots busy %lld, dropped by a re-begin %lld, fenced %lld (orphans %lld, never submitted %lld); hand-offs ok %lld "
             "(fresh %lld / plate %lld), busy %lld, refused %lld, errors %lld, other queue %lld; s %.2f, page %d (wanted %d); constant blocks: "
             "%lld writes noted, table full %lld, ring fallback %lld / mismatch %lld, shift races %lld",
             p, track ? "on" : "off", claimed, full, reclaimed, passes, markers, draws, draws / pf, notWhole, noBuf, overflow, hidden, hudCbs, runs,
             members, redraws, rdDraws, tMask, tDf, undone, plain, c0, unres, fault, noLayout, allocF, noRoom, stat, dyn, incompat, open, busy, disc,
             fenced, orph, stale, ok, fresh, empty, hbusy, refused, herr, other, static_cast<double>(g_lastS.load(std::memory_order_relaxed)),
             g_lastPage.load(std::memory_order_relaxed), want.page, bw, bfull, ringFb, ringMis, race);
}

} // namespace

// ================================================================================================================================
void SetReady(bool ready, const char* missing)
{
    snprintf(g_missing, sizeof(g_missing), "%s", missing ? missing : "");
    g_needsOk.store(ready, std::memory_order_relaxed);
}

void NoteRenderPass(VkRenderPass rp, const VkRenderPassCreateInfo* ci)
{
    if (!rp || !ci || ci->attachmentCount < 2 || !ci->pAttachments)
        return;
    const VkAttachmentDescription& a0 = ci->pAttachments[0];
    const VkAttachmentDescription& a1 = ci->pAttachments[1];
    if (a0.format != VK_FORMAT_A2B10G10R10_UNORM_PACK32 || a0.loadOp != VK_ATTACHMENT_LOAD_OP_LOAD || !IsDepthFormat(a1.format))
        return; // (not HUD-shaped: nearly every render pass -- three compares)
    if (ci->subpassCount != 1 || !ci->pSubpasses || ci->pNext)
    {
        static int told = 0;
        if (told++ < 4)
            BPVR_ERROR("vulkan HUD capture: a HUD-shaped render pass %llx with %u subpasses%s -- not copied (the panel needs one subpass, no "
                       "extension structs)",
                       static_cast<unsigned long long>(H64(rp)), ci->subpassCount, ci->pNext ? " and a pNext chain" : "");
        return;
    }
    const VkSubpassDescription& sp = ci->pSubpasses[0];
    RpCopy c;
    c.handle = H64(rp);
    c.flags = ci->flags;
    c.attachments.assign(ci->pAttachments, ci->pAttachments + ci->attachmentCount);
    c.subpassFlags = sp.flags;
    c.bindPoint = sp.pipelineBindPoint;
    if (sp.inputAttachmentCount && sp.pInputAttachments)
        c.input.assign(sp.pInputAttachments, sp.pInputAttachments + sp.inputAttachmentCount);
    if (sp.colorAttachmentCount && sp.pColorAttachments)
        c.color.assign(sp.pColorAttachments, sp.pColorAttachments + sp.colorAttachmentCount);
    if (sp.colorAttachmentCount && sp.pResolveAttachments)
        c.resolve.assign(sp.pResolveAttachments, sp.pResolveAttachments + sp.colorAttachmentCount);
    if (sp.pDepthStencilAttachment)
    {
        c.hasDepth = true;
        c.depth = *sp.pDepthStencilAttachment;
    }
    if (sp.preserveAttachmentCount && sp.pPreserveAttachments)
        c.preserve.assign(sp.pPreserveAttachments, sp.pPreserveAttachments + sp.preserveAttachmentCount);
    if (ci->dependencyCount && ci->pDependencies)
        c.dependencies.assign(ci->pDependencies, ci->pDependencies + ci->dependencyCount);
    int at = -1;
    {
        std::lock_guard<std::mutex> lock(g_rpMutex);
        if (g_rpCount >= kHudRps)
        {
            static int told = 0;
            if (told++ < 2)
                BPVR_ERROR("vulkan HUD capture: more than %d HUD-shaped render passes -- %llx not copied", kHudRps, static_cast<unsigned long long>(c.handle));
            return;
        }
        at = g_rpCount++;
        g_rpCopy[at] = std::move(c);
        g_hudRpKey[at].store(g_rpCopy[at].handle, std::memory_order_release);
    }
    const RpCopy& k = g_rpCopy[at];
    static int lines = 0;
    if (lines++ < 8)
        BPVR_LOG("vulkan HUD capture: HUD-shaped render pass %llx copied -- %zu attachments (0: VkFormat %d, %u sample(s), load %d / store %d, %d -> %d; "
                 "1: VkFormat %d, load %d / store %d, stencil load %d / store %d, %d -> %d); subpass: %zu colour ref(s) (0 -> attachment %u, layout %d), "
                 "depth ref %s (attachment %u, layout %d), %zu input, %zu resolve, %zu preserve; %zu dependencies; flags 0x%X",
                 static_cast<unsigned long long>(k.handle), k.attachments.size(), static_cast<int>(k.attachments[0].format),
                 static_cast<unsigned>(k.attachments[0].samples), static_cast<int>(k.attachments[0].loadOp), static_cast<int>(k.attachments[0].storeOp),
                 static_cast<int>(k.attachments[0].initialLayout), static_cast<int>(k.attachments[0].finalLayout),
                 static_cast<int>(k.attachments[1].format), static_cast<int>(k.attachments[1].loadOp), static_cast<int>(k.attachments[1].storeOp),
                 static_cast<int>(k.attachments[1].stencilLoadOp), static_cast<int>(k.attachments[1].stencilStoreOp),
                 static_cast<int>(k.attachments[1].initialLayout), static_cast<int>(k.attachments[1].finalLayout), k.color.size(),
                 k.color.empty() ? 0u : k.color[0].attachment, k.color.empty() ? -1 : static_cast<int>(k.color[0].layout), k.hasDepth ? "yes" : "NO",
                 k.depth.attachment, static_cast<int>(k.depth.layout), k.input.size(), k.resolve.size(), k.preserve.size(), k.dependencies.size(),
                 static_cast<unsigned>(k.flags));
}

void NotePipeline(const vkhudeye::PhoenixInfo& p)
{
    if (!p.pipeline)
        return;
    const char* ps = p.ps ? p.ps : "?";
    // (the families -- verify_spirv.md: only the 12 Textured* pixel shaders read b8 / b9 on FragCoord; DistanceField* and LayersBlend b6)
    int family = kFamPlain;
    if (strncmp(ps, "Phoenix_Textured", 16) == 0)
        family = kFamMask;
    else if (strncmp(ps, "Phoenix_DistanceField", 21) == 0 || strncmp(ps, "Phoenix_LayersBlend", 19) == 0)
        family = kFamDf;
    auto bits2 = [](int v) { return static_cast<uint32_t>((v < -1 ? -1 : v > 1 ? 1 : v) + 1); };
    const uint32_t flags = kPhxOn | (p.dynViewport ? kPhxDynVp : 0u) | (p.dynScissor ? kPhxDynSc : 0u) | (static_cast<uint32_t>(family) << 4) |
                           (bits2(p.depthTest) << 8) | (bits2(p.depthWrite) << 10) | (bits2(p.stencilTest) << 12);
    std::lock_guard<std::mutex> lock(g_phxMutex);
    PhxPutLocked(p, flags);
}

void ForgetPipeline(VkPipeline p)
{
    const uint64_t k = H64(p);
    if (k <= kTomb)
        return;
    // (lock-free first: nearly every destroyed pipeline isn't a Phoenix one)
    bool found = false;
    for (size_t n = 0, i = PhxHash(k); n < kPhx; ++n, i = (i + 1) & (kPhx - 1))
    {
        const uint64_t cur = g_phx[i].key.load(std::memory_order_acquire);
        if (cur == k)
        {
            found = true;
            break;
        }
        if (cur == 0)
            break;
    }
    if (!found)
        return;
    std::lock_guard<std::mutex> lock(g_phxMutex);
    for (size_t n = 0, i = PhxHash(k); n < kPhx; ++n, i = (i + 1) & (kPhx - 1))
    {
        const uint64_t cur = g_phx[i].key.load(std::memory_order_relaxed);
        if (cur == k)
        {
            g_phx[i].flags.store(0, std::memory_order_relaxed);
            g_phx[i].key.store(kTomb, std::memory_order_release);
            return;
        }
        if (cur == 0)
            return;
    }
}

void NotePipelineLayout(VkPipelineLayout layout, const VkPipelineLayoutCreateInfo* ci)
{
    if (!layout || !ci || !ci->setLayoutCount || !ci->pSetLayouts || !ci->pSetLayouts[0])
        return;
    std::lock_guard<std::mutex> lock(g_layoutMutex);
    g_set0Of[H64(layout)] = H64(ci->pSetLayouts[0]);
}

void ForgetPipelineLayout(VkPipelineLayout layout)
{
    if (!layout)
        return;
    std::lock_guard<std::mutex> lock(g_layoutMutex);
    g_set0Of.erase(H64(layout));
}

void OnBeginCommandBuffer(VkCommandBuffer cb, VkCommandBufferUsageFlags flags)
{
    const uint64_t k = H64(cb);
    if (!k)
        return;
    bool watched = false;
    for (const std::atomic<uint64_t>& w : g_fsWatch)
        watched |= w.load(std::memory_order_relaxed) == k; // (lock-free: only the HUD buffer's begin takes g_fsMutex)
    if (watched)
    {
        // A frame slot of this buffer's earlier recording. Begun again = no execution of it is pending (Vulkan's rule for a begin):
        // Recorded (never submitted) -> that recording is gone, the slot freed; Submitted / Orphan -> may be taken again once its fence
        // has signalled (2026-12-31, the Vulkan review; an orphan is still fenced by TendSlots first -- it owns that submit).
        std::lock_guard<std::mutex> lock(g_fsMutex);
        for (int i = 0; i < kFrameSlots; ++i)
        {
            FrameSlot& f = g_fs[i];
            if (f.state == SlotState::Free || f.cb != k)
                continue;
            if (f.state == SlotState::Recorded)
            {
                FreeSlotLocked(i);
                detail::g_recorded.fetch_sub(1, std::memory_order_release);
                g_discarded.fetch_add(1, std::memory_order_relaxed);
            }
            else
            {
                f.rebegun = true;
                g_fsWatch[i].store(0, std::memory_order_relaxed);
            }
        }
    }
    const bool track = Tracking();
    if (!track && !detail::g_live.load(std::memory_order_acquire))
        return;
    std::lock_guard<std::mutex> lock(g_cbMutex);
    InitLocked();
    auto it = g_cbIndex.find(k);
    if (!track)
    {
        // (not tracking: a slot this buffer still holds -- begun again without an end -- released)
        if (it != g_cbIndex.end())
        {
            ReleaseLocked(it);
            g_cbIndex.erase(it);
        }
        return;
    }
    int idx = -1;
    if (it != g_cbIndex.end())
        idx = it->second; // (begun again without an end: a reset -- cleared below)
    else
    {
        if (g_cbFree.empty())
            ReclaimLocked(8);
        if (g_cbFree.empty())
        {
            g_cbFull.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        idx = g_cbFree.back();
        g_cbFree.pop_back();
        g_cbIndex[k] = idx;
        detail::g_live.fetch_add(1, std::memory_order_release);
    }
    CbSlot& s = g_cbs[idx];
    if (s.buf >= 0)
    {
        g_drawFree.push_back(s.buf);
        s.buf = -1;
    }
    s.frame = g_frame.load(std::memory_order_relaxed);
    s.beginFlags = flags;
    s.phx = PhxInfo{};
    s.phxOn = false;
    s.pipe = 0;
    s.phxKnown = true;
    s.layout = 0;
    for (uint64_t& x : s.sets)
        x = 0;
    s.setCount = 0;
    s.dynOffsets = false;
    s.vb = s.ib = 0;
    s.vbOff = s.ibOff = 0;
    s.ibType = VK_INDEX_TYPE_UINT16;
    s.vp = VkViewport{};
    s.haveVp = false;
    s.inHud = s.hadHud = false;
    s.uiW = s.uiH = 0;
    s.hudRp = -1;
    s.marker = s.stencil = 0;
    s.lastVb = 0;
    s.run = -1;
    s.k = 0;
    const uint32_t gen = s.gen.fetch_add(1, std::memory_order_relaxed) + 1;
    s.key.store(k, std::memory_order_release);
    g_claimEpoch.fetch_add(1, std::memory_order_acq_rel);
    t_cache = CbCache{k, idx, gen, 0};
    g_cbsClaimed.fetch_add(1, std::memory_order_relaxed);
}

void BeforeEndCommandBuffer(VkCommandBuffer cb)
{
    const uint64_t k = H64(cb);
    if (!k || !detail::g_live.load(std::memory_order_acquire))
        return;
    CbSlot* s = SlotOf(cb);
    if (!s)
        return;
    // (the redraw even when tracking went off mid-recording: this buffer's hidden draws were already left out of the eyes)
    if (s->buf >= 0 && !g_drawBufs[s->buf].empty() && g_resReady.load(std::memory_order_acquire))
        Redraw(cb, *s);
    std::lock_guard<std::mutex> lock(g_cbMutex);
    auto it = g_cbIndex.find(k);
    if (it == g_cbIndex.end())
        return;
    ReleaseLocked(it);
    g_cbIndex.erase(it);
}

void AfterBeginRenderPass(VkCommandBuffer cb, const VkRenderPassBeginInfo* bi)
{
    CbSlot* s = SlotOf(cb);
    if (!s || !bi)
        return;
    s->inHud = false;
    const VkRect2D& a = bi->renderArea;
    const uint32_t w = a.extent.width, h = a.extent.height;
    const uint64_t rp = H64(bi->renderPass);
    const int idx = HudRpIndex(rp);
    // the HUD pass: a HUD-shaped render pass (copied), frame-sized at 0,0, not our square scope view (vkhudeye's rule)
    if (idx >= 0 && a.offset.x == 0 && a.offset.y == 0 && w >= 512 && h >= 512 && !(w == h && w < 1500))
    {
        s->inHud = true;
        s->hadHud = true;
        s->uiW = w;
        s->uiH = h;
        s->hudRp = idx;
        uint64_t none = 0;
        g_hudRpSeen.compare_exchange_strong(none, rp, std::memory_order_acq_rel); // (the first one: the panel's copy is made from it)
        g_hudPasses.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // rp#28 after a HUD pass: a stencil clear that starts a mask scope -- a marker, with its clear value
    if (s->hadHud && StencilClearPass(rp))
    {
        ++s->marker;
        s->stencil = bi->clearValueCount >= 1 && bi->pClearValues ? bi->pClearValues[0].depthStencil.stencil : 0;
        g_markers.fetch_add(1, std::memory_order_relaxed);
    }
}

void BeforeEndRenderPass(VkCommandBuffer cb)
{
    if (CbSlot* s = SlotOf(cb))
        s->inHud = false; // (the run split carries on: an element's run may straddle a mask scope)
}

void OnBindPipeline(VkCommandBuffer cb, VkPipeline gamePipeline)
{
    CbSlot* s = SlotOf(cb);
    if (!s)
        return;
    // (2026-12-31, the integration review: the handle only -- OnDrawIndexed looks it up at the first HUD draw after it changed)
    const uint64_t p = H64(gamePipeline);
    if (p != s->pipe || !s->phxKnown)
    {
        s->pipe = p;
        s->phxKnown = false;
    }
}

void OnBindDescriptorSets(VkCommandBuffer cb, VkPipelineLayout layout, uint32_t first, uint32_t n, const VkDescriptorSet* sets, uint32_t dynCount)
{
    CbSlot* s = SlotOf(cb);
    if (!s || !sets)
        return;
    for (uint32_t i = 0; i < n && first + i < 4; ++i)
        s->sets[first + i] = H64(sets[i]);
    const uint32_t end = first + n < 4 ? first + n : 4;
    s->setCount = first == 0 ? end : (end > s->setCount ? end : s->setCount); // (the backend binds 4 from 0: vk+2C089B)
    s->layout = H64(layout);
    s->dynOffsets = dynCount > 0; // (the backend never passes any: vk+2C089B -- such a draw isn't redrawn)
}

void OnBindVertexBuffers(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer* buffers, const VkDeviceSize* offsets)
{
    if (first != 0 || !n || !buffers)
        return; // (Phoenix: one stream at binding 0)
    if (CbSlot* s = SlotOf(cb))
    {
        s->vb = H64(buffers[0]);
        s->vbOff = offsets ? offsets[0] : 0;
    }
}

void OnBindIndexBuffer(VkCommandBuffer cb, VkBuffer buffer, VkDeviceSize offset, VkIndexType type)
{
    if (CbSlot* s = SlotOf(cb))
    {
        s->ib = H64(buffer);
        s->ibOff = offset;
        s->ibType = type;
    }
}

void OnSetViewport(VkCommandBuffer cb, uint32_t first, uint32_t count, const VkViewport* v)
{
    if (!v || !count || first != 0) // (the backend sets viewport 0 alone: vk+2C090D)
        return;
    if (CbSlot* s = SlotOf(cb))
    {
        s->vp = v[0];
        s->haveVp = true;
    }
}

bool OnDrawIndexed(VkCommandBuffer cb, uint32_t count, uint32_t inst, uint32_t first, int32_t vtxOff, uint32_t firstInst)
{
    CbSlot* s = SlotOf(cb);
    if (!s || !s->inHud || !count || !g_resReady.load(std::memory_order_acquire))
        return false;
    if (!s->phxKnown)
    {
        s->phxOn = PhxFind(s->pipe, &s->phx);
        s->phxKnown = true;
    }
    if (!s->phxOn)
        return false;
    if (!Whole(*s))
    {
        g_notWhole.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // the run split: a new vertex buffer handle (each element's own, renamed every frame) or start = base = 0
    if (s->run < 0 || s->vb != s->lastVb || (first == 0 && vtxOff == 0))
    {
        ++s->run;
        s->k = 0;
    }
    else
        ++s->k;
    s->lastVb = s->vb;
    if (s->buf < 0 && !TakeDrawBuf(*s, H64(cb)))
    {
        g_noBuf.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    std::vector<DrawRec>& v = g_drawBufs[s->buf];
    if (v.size() >= kMaxDraws)
    {
        g_overflow.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    DrawRec d;
    d.phx = s->phx;
    d.boundLayout = s->layout;
    for (int i = 0; i < 4; ++i)
        d.sets[i] = s->sets[i];
    d.setCount = s->setCount;
    d.dynOffsets = s->dynOffsets;
    d.vb = s->vb;
    d.vbOff = s->vbOff;
    d.ib = s->ib;
    d.ibOff = s->ibOff;
    d.ibType = s->ibType;
    d.count = count;
    d.inst = inst;
    d.first = first;
    d.vtxOff = vtxOff;
    d.firstInst = firstInst;
    d.marker = s->marker;
    d.stencil = s->stencil;
    d.run = static_cast<uint32_t>(s->run);
    d.minDepth = s->vp.minDepth;
    d.maxDepth = s->vp.maxDepth;
    d.flipY = s->vp.height < 0.0f;
    // the set-0 blocks this pipeline's family reads, resolved NOW (their contents are read at the buffer's end, for members only)
    if (d.phx.family != kFamPlain && d.setCount && d.sets[0])
    {
        BlockEntry e;
        bool have = false;
        {
            std::lock_guard<std::mutex> lock(g_blockMutex);
            have = FindBlockLocked(d.sets[0], g_frame.load(std::memory_order_relaxed), &e);
        }
        if (have && d.phx.family == kFamMask && (e.have & 6u) == 6u)
        {
            d.b8 = Locate(e.buf[1], e.off[1], 16);
            d.b9 = Locate(e.buf[2], e.off[2], 512);
            // (vkhudeye's BeforeDrawIndexed has just moved this block in place on this thread, if it does this frame -- DrawRec.shifted)
            if (d.b9)
                d.shifted = vkhudeye::BlockShift(d.b9, &d.shiftDx, &d.shiftDy);
        }
        else if (have && d.phx.family == kFamDf && (e.have & 1u))
            d.b6 = Locate(e.buf[0], e.off[0], 64);
    }
    v.push_back(d);
    g_draws.fetch_add(1, std::memory_order_relaxed);
    // (asked for every draw -- the run state follows them all; a hide counts only once a hand-off has gone in, g_handedOff)
    const bool skip = hudcap::VkHudDraw(H64(cb), static_cast<unsigned>(s->run), s->k, s->uiW, s->uiH, count, first, vtxOff) &&
                      g_handedOff.load(std::memory_order_relaxed);
    if (skip)
        g_hidden.fetch_add(1, std::memory_order_relaxed);
    return skip;
}

void OnUpdateDescriptorSets(uint32_t count, const VkWriteDescriptorSet* writes)
{
    if (!writes || !count)
        return;
    // the pre-filter, outside any lock (~17k writes a frame pass here): uniform-buffer writes of binding 6 (64 bytes), 8 (16) or 9 (512)
    struct Hit
    {
        uint64_t set, buffer;
        VkDeviceSize offset;
        int which;
    };
    Hit hits[32];
    int n = 0;
    unsigned long long frame = 0;
    for (uint32_t i = 0; i < count; ++i)
    {
        const VkWriteDescriptorSet& w = writes[i];
        const uint32_t b = w.dstBinding;
        if ((b != 6 && b != 8 && b != 9) || w.descriptorType != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || w.dstArrayElement != 0 || !w.descriptorCount ||
            !w.pBufferInfo)
            continue;
        const int which = b == 6 ? 0 : b == 8 ? 1 : 2;
        const VkDescriptorBufferInfo& bi = w.pBufferInfo[0];
        if (bi.range != (which == 0 ? 64u : which == 1 ? 16u : 512u) || !bi.buffer)
            continue;
        hits[n++] = Hit{H64(w.dstSet), H64(bi.buffer), bi.offset, which};
        if (n == 32)
        {
            if (!frame)
                frame = g_frame.load(std::memory_order_relaxed);
            std::lock_guard<std::mutex> lock(g_blockMutex);
            for (int k = 0; k < n; ++k)
                PutBlockLocked(hits[k].set, hits[k].which, hits[k].buffer, hits[k].offset, frame);
            g_blockWrites.fetch_add(n, std::memory_order_relaxed);
            n = 0;
        }
    }
    if (n)
    {
        if (!frame)
            frame = g_frame.load(std::memory_order_relaxed);
        std::lock_guard<std::mutex> lock(g_blockMutex);
        for (int k = 0; k < n; ++k)
            PutBlockLocked(hits[k].set, hits[k].which, hits[k].buffer, hits[k].offset, frame);
        g_blockWrites.fetch_add(n, std::memory_order_relaxed);
    }
}

void AfterQueueSubmit(VkQueue queue, uint32_t submitCount, const VkSubmitInfo* submits, VkResult result)
{
    if (result != VK_SUCCESS || !submits || !submitCount)
        return;
    const vkhost::DeviceInfo* dev = vkhost::Device();
    if (!dev)
        return;
    int hit[kFrameSlots];
    int nh = 0;
    {
        std::lock_guard<std::mutex> lock(g_fsMutex);
        for (int s = 0; s < kFrameSlots; ++s)
        {
            FrameSlot& f = g_fs[s];
            if (f.state != SlotState::Recorded)
                continue;
            bool in = false;
            for (uint32_t i = 0; i < submitCount && !in; ++i)
                for (uint32_t c = 0; c < submits[i].commandBufferCount && submits[i].pCommandBuffers && !in; ++c)
                    in = H64(submits[i].pCommandBuffers[c]) == f.cb;
            if (!in)
                continue;
            f.state = SlotState::Submitted;
            f.queue = H64(queue);
            detail::g_recorded.fetch_sub(1, std::memory_order_release);
            hit[nh++] = s;
        }
    }
    if (!nh)
        return;
    // an empty batch with the slot's fence: it signals once everything submitted before it on this queue -- the HUD command buffer
    // included -- has completed. The game holds this queue for its own call (we are inside it).
    for (int k = 0; k < nh; ++k)
    {
        const VkResult r = dev->fn.vkQueueSubmit(queue, 0, nullptr, g_fs[hit[k]].fence);
        if (r == VK_SUCCESS)
            g_fenced.fetch_add(1, std::memory_order_relaxed);
        else
        {
            g_orphans.fetch_add(1, std::memory_order_relaxed);
            std::lock_guard<std::mutex> lock(g_fsMutex);
            g_fs[hit[k]].state = SlotState::Orphan; // (fenced at a later present on this queue)
        }
    }
    g_lastHudQueue.store(H64(queue), std::memory_order_relaxed);
    g_panelSubmitted.store(true, std::memory_order_relaxed);
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) == 0)
        BPVR_LOG("vulkan HUD capture: the first redraw went in on queue %p (thread %lu) -- the present's hand-off reads it on the same queue only",
                 static_cast<void*>(queue), GetCurrentThreadId());
}

void OnPresent(VkQueue queue, uint32_t family)
{
    if (!settings::VulkanHost())
        return;
    const vkhost::DeviceInfo* dev = vkhost::Device();
    if (!g_told)
    {
        // the static readiness, once: every needed detour on, the capture's functions, the hand-off's (the import extensions, LUID), limits
        g_told = true;
        const bool needs = g_needsOk.load(std::memory_order_relaxed);
        g_staticReady = needs && dev && dev->captureFns && dev->handOff;
        if (dev)
        {
            const VkPhysicalDeviceLimits& l = dev->limits;
            g_limits.maxW = static_cast<float>(l.maxViewportDimensions[0]);
            g_limits.maxH = static_cast<float>(l.maxViewportDimensions[1]);
            g_limits.boundsMin = l.viewportBoundsRange[0];
            g_limits.boundsMax = l.viewportBoundsRange[1];
            g_align = l.minUniformBufferOffsetAlignment > 64 ? l.minUniformBufferOffsetAlignment : 64;
            if (!(g_limits.maxW > 0.0f) || !(g_limits.maxH > 0.0f) || !(g_limits.boundsMax > g_limits.boundsMin))
                g_limits = hudcap::VkLimits{}; // (unread: the spec minimums' defaults)
        }
        if (g_staticReady)
            BPVR_LOG("vulkan HUD capture: ready -- the wrist screen's game-HUD pages captured in the Vulkan host (viewport max %.0f x %.0f, bounds %.0f .. "
                     "%.0f; uniform offset alignment %llu)",
                     g_limits.maxW, g_limits.maxH, g_limits.boundsMin, g_limits.boundsMax, static_cast<unsigned long long>(g_align));
        else
            BPVR_ERROR("vulkan HUD capture: NOT ready this session (%s%s%s%s) -- the wrist screen keeps the mod's own pages",
                       !needs ? "detour(s) off: " : "", !needs ? (g_missing[0] ? g_missing : "(vkhost gave up)") : "",
                       dev && !dev->captureFns ? "its device functions missing; " : "", dev && !dev->handOff ? "no keyed-mutex hand-off (extensions / LUID)" : "");
    }
    const unsigned long long frame = g_frame.fetch_add(1, std::memory_order_relaxed) + 1;
    const bool okNow = g_staticReady && !g_failed && dev;
    settings::gVkHudCapReady.store(okNow, std::memory_order_relaxed);
    hudcap::VkFrameWant want;
    hudcap::VkPresent(hudeye::HudInGame(), static_cast<unsigned>(frame), okNow, &want);
    const bool track = okNow && hudcap::Active();
    detail::g_track.store(track, std::memory_order_relaxed);
    if (track)
        ReadRing();
    else
    {
        g_ringBuffer.store(0, std::memory_order_relaxed);
        g_ringBase.store(0, std::memory_order_relaxed);
        if (detail::g_live.load(std::memory_order_acquire))
        {
            // (not tracking: slots of command buffers never ended taken back -- the begin / end call-outs then go quiet)
            std::lock_guard<std::mutex> lock(g_cbMutex);
            ReclaimLocked(8);
        }
    }
    if (dev)
        TendSlots(*dev, queue, frame);
    if (track && dev && !g_failed && !g_resReady.load(std::memory_order_relaxed))
    {
        // (2026-12-31, the logic review: the HUD pass never recognised -- its render pass not HUD-shaped / not copied, or the present's
        // family unknown -- kept vrhud on the game-HUD pages with no frame for the whole session. 30 s of tracked time without the
        // resources: the capture off, vrhud back on the mod's own pages. Only tracked time counts -- menus and loads don't.)
        const unsigned long long now = GetTickCount64();
        if (g_noHudLast)
        {
            const unsigned long long dt = now - g_noHudLast;
            g_noHudMs += dt < 200 ? dt : 200;
        }
        g_noHudLast = now;
        if (g_noHudMs >= 30000)
            Fail(g_hudRpSeen.load(std::memory_order_relaxed) ? "making the resources (the present queue's family unknown for 30 s of play)"
                                                             : "recognising the HUD pass (none in 30 s of play: its render pass not HUD-shaped / not copied)",
                 VK_ERROR_FEATURE_NOT_PRESENT);
        else
            EnsureResources(*dev, family);
    }
    else
        g_noHudLast = 0;
    if (dev && !g_failed && g_resReady.load(std::memory_order_relaxed) && want.page >= 0)
        HandOff(*dev, queue, family, want);
    Log10s(GetTickCount64(), track, want);
}

} // namespace bpvr::vkhudcap
