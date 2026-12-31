// HUD PER EYE IN THE VULKAN HOST (vkhudeye.h; 2026-12-30). How verified: build only -- untested in game. The design is the verified
// research's (scratchpad overnight\research_hud.md DESIGN 0-9) with the reviewer's corrections: all 8 Params0 / Params1 rows remapped;
// set 0 carried per command buffer (bound sets outlive render passes), not per pass; the HUD shape cached per VkRenderPass; a
// vkCmdBindDescriptorSets detour; command-buffer slots released at vkEndCommandBuffer; DroneShiftNdc computed on demand.
#include "vkhudeye.h"
#include "vkconst.h"
#include "vkcore.h"
#include "vkhost.h"

#include "game.h"   // Base / Read / ReadBytes / WriteBytes / IsVulkanHost (the constant ring's own pointer: reads only)
#include "hudeye.h" // HudInGame (HudScaleFrame sets it on the game thread in both hosts)
#include "log.h"
#include "settings.h"
#include "stereo.h"
#include "taa.h"
#include "vr_runtime.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace bpvr::vkhudeye {
namespace {

template <typename T>
uint64_t H64(T handle)
{
    return (uint64_t)(handle);
}

PFN_vkCmdSetViewport g_setViewport = nullptr;
PFN_vkCmdSetScissor g_setScissor = nullptr;
std::atomic<bool> g_ready{false};
char g_missing[320] = ""; // (SetReady, DllMain; read at the first present)

// The present count (Frame) and the game's swapchain extent (logs only: the HUD pass's area is never gated on it).
std::atomic<unsigned long long> g_frameNo{0};
std::atomic<uint32_t> g_scW{0}, g_scH{0};
std::atomic<bool> g_sampleFrame{false}; // (one frame in 32: Phoenix binds counted in the frame-sized passes that aren't HUD-shaped)

// ---- PHOENIX PIPELINES (DESIGN 1a): pipeline -> flags, open addressing, written under g_phxMutex, read lock-free ----
constexpr int kPhxBits = 10, kPhx = 1 << kPhxBits; // (census 2: ~60 Phoenix pipelines in a session)
constexpr uint64_t kTomb = 1;                      // a forgotten pipeline's key: probes go on past it
constexpr uint32_t kPhxPhoenix = 1, kPhxShiftable = 2; // shiftable = viewport and scissor both dynamic
std::atomic<uint64_t> g_phxKey[kPhx];
std::atomic<uint32_t> g_phxFlags[kPhx];
std::mutex g_phxMutex;
int g_phxUsed = 0; // keys ever placed in an empty slot (under g_phxMutex)
std::atomic<long long> g_phxNoted{0}, g_phxStaticNoted{0};

size_t PhxSlot(uint64_t k) { return static_cast<size_t>((k * 0x9E3779B97F4A7C15ull) >> (64 - kPhxBits)); }

uint32_t PhoenixFlags(uint64_t p)
{
    if (p <= kTomb)
        return 0;
    for (size_t n = 0, i = PhxSlot(p); n < kPhx; ++n, i = (i + 1) & (kPhx - 1))
    {
        const uint64_t cur = g_phxKey[i].load(std::memory_order_acquire);
        if (cur == p)
            return g_phxFlags[i].load(std::memory_order_relaxed);
        if (cur == 0)
            return 0;
    }
    return 0;
}
bool Shiftable(uint64_t p) { return (PhoenixFlags(p) & kPhxShiftable) != 0; }

void PhxPutLocked(uint64_t p, uint32_t flags)
{
    size_t tomb = static_cast<size_t>(-1);
    for (size_t n = 0, i = PhxSlot(p); n < kPhx; ++n, i = (i + 1) & (kPhx - 1))
    {
        const uint64_t cur = g_phxKey[i].load(std::memory_order_relaxed);
        if (cur == p)
        {
            g_phxFlags[i].store(flags, std::memory_order_release);
            return;
        }
        if (cur == kTomb && tomb == static_cast<size_t>(-1))
            tomb = i;
        if (cur == 0)
        {
            const size_t at = tomb != static_cast<size_t>(-1) ? tomb : i;
            if (at == i && g_phxUsed >= kPhx * 3 / 4)
            {
                static int told = 0;
                if (told++ < 3)
                    BPVR_ERROR("hud per eye (Vulkan): the Phoenix pipeline table is full (%d) -- a new one isn't shifted", g_phxUsed);
                return;
            }
            g_phxFlags[at].store(flags, std::memory_order_relaxed);
            g_phxKey[at].store(p, std::memory_order_release);
            if (at == i)
                ++g_phxUsed;
            return;
        }
    }
}

// ---- THE HUD-SHAPED RENDER PASS (DESIGN 1d): VkRenderPass -> shape, cached (the game never destroys one: no import) ----
constexpr int kRpBits = 9, kRpTable = 1 << kRpBits; // (census 2: 58 render passes in a session)
enum : int
{
    kShapeOther = 1,
    kShapeHud = 2,
};
std::atomic<uint64_t> g_rpKey[kRpTable];
std::atomic<int> g_rpShape[kRpTable];
std::mutex g_rpMutex;
int g_rpUsed = 0; // (under g_rpMutex)

size_t RpSlot(uint64_t k) { return static_cast<size_t>((k * 0x9E3779B97F4A7C15ull) >> (64 - kRpBits)); }

bool IsDepthFormat(int f)
{
    return f == VK_FORMAT_D16_UNORM || f == VK_FORMAT_X8_D24_UNORM_PACK32 || f == VK_FORMAT_D32_SFLOAT || f == VK_FORMAT_D16_UNORM_S8_UINT ||
           f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT;
}

// The HUD's render pass (census 2: rp#21): colour attachment 0 A2B10G10R10 LOADed (the finished image the HUD goes over) + a depth one.
bool HudShaped(const vkcore::RenderPassDesc& d)
{
    return d.attachments >= 2 && d.format[0] == VK_FORMAT_A2B10G10R10_UNORM_PACK32 && d.load[0] == VK_ATTACHMENT_LOAD_OP_LOAD && IsDepthFormat(d.format[1]);
}

const char* FmtText(int f, char* buf, size_t n)
{
    switch (f)
    {
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return "RGB10A2";
    case VK_FORMAT_D32_SFLOAT_S8_UINT: return "D32FS8";
    case VK_FORMAT_D24_UNORM_S8_UINT: return "D24S8";
    case VK_FORMAT_D32_SFLOAT: return "D32F";
    case VK_FORMAT_D16_UNORM: return "D16";
    case VK_FORMAT_R16G16B16A16_SFLOAT: return "RGBA16F";
    case VK_FORMAT_R8G8B8A8_UNORM: return "RGBA8";
    case VK_FORMAT_B8G8R8A8_UNORM: return "BGRA8";
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32: return "R11G11B10F";
    default: snprintf(buf, n, "fmt%d", f); return buf;
    }
}
const char* LoadText(int op) { return op == VK_ATTACHMENT_LOAD_OP_LOAD ? "load" : op == VK_ATTACHMENT_LOAD_OP_CLEAR ? "clear" : "dontcare"; }
const char* StoreText(int op) { return op == VK_ATTACHMENT_STORE_OP_STORE ? "store" : "discard"; }

// "rp#21: RGB10A2 load/store + D32FS8 load/store"
void RpText(const vkcore::RenderPassDesc& d, char* out, size_t n)
{
    char f0[16], f1[16];
    if (d.attachments >= 2)
        snprintf(out, n, "rp#%u: %s %s/%s + %s %s/%s%s", d.id, FmtText(d.format[0], f0, sizeof(f0)), LoadText(d.load[0]), StoreText(d.store[0]),
                 FmtText(d.format[1], f1, sizeof(f1)), LoadText(d.load[1]), StoreText(d.store[1]), d.attachments > 2 ? " + more" : "");
    else if (d.attachments == 1)
        snprintf(out, n, "rp#%u: %s %s/%s", d.id, FmtText(d.format[0], f0, sizeof(f0)), LoadText(d.load[0]), StoreText(d.store[0]));
    else
        snprintf(out, n, "rp#%u: no attachments", d.id);
}

int RenderPassShape(uint64_t rp, uint32_t w, uint32_t h)
{
    if (!rp)
        return kShapeOther;
    for (size_t n = 0, i = RpSlot(rp); n < kRpTable; ++n, i = (i + 1) & (kRpTable - 1))
    {
        const uint64_t cur = g_rpKey[i].load(std::memory_order_acquire);
        if (cur == rp)
            return g_rpShape[i].load(std::memory_order_relaxed);
        if (cur == 0)
            break;
    }
    // first sight of this render pass: its shape from vkcore's record (under its object lock, shared), once
    vkcore::RenderPassDesc d;
    const bool known = vkcore::DescribeRenderPass(rp, &d);
    const int shape = known && HudShaped(d) ? kShapeHud : kShapeOther;
    {
        std::lock_guard<std::mutex> lock(g_rpMutex);
        for (size_t n = 0, i = RpSlot(rp); n < kRpTable; ++n, i = (i + 1) & (kRpTable - 1))
        {
            const uint64_t cur = g_rpKey[i].load(std::memory_order_relaxed);
            if (cur == rp)
                break; // (another thread placed it meanwhile)
            if (cur == 0)
            {
                if (g_rpUsed >= kRpTable * 3 / 4)
                    break; // (full: asked of vkcore again each time -- logged by nothing, 58 a session expected)
                g_rpShape[i].store(shape, std::memory_order_relaxed);
                g_rpKey[i].store(rp, std::memory_order_release);
                ++g_rpUsed;
                break;
            }
        }
    }
    if (shape == kShapeHud)
    {
        static std::atomic<int> lines{0};
        if (lines.fetch_add(1, std::memory_order_relaxed) < 8)
        {
            char t[128];
            RpText(d, t, sizeof(t));
            BPVR_LOG("hud per eye (Vulkan): a HUD-shaped render pass %s (%llx) -- first seen %ux%u at 0,0 (the swapchain %ux%u): its Phoenix draws are moved "
                     "per eye",
                     t, static_cast<unsigned long long>(rp), w, h, g_scW.load(std::memory_order_relaxed), g_scH.load(std::memory_order_relaxed));
        }
    }
    return shape;
}

// ---- COMMAND-BUFFER SLOTS (DESIGN 2): the game's viewport / scissor, its last graphics pipeline and set 0, per command buffer being
// recorded. Claimed at vkBeginCommandBuffer, released at vkEndCommandBuffer (vkFreeCommandBuffers isn't hooked: a buffer never ended
// is taken back 8 frames on). The slots are never freed (a fixed array), so a thread's cached slot is always safe to look at: it is
// checked against the slot's key and generation. ----
struct CbSlot
{
    std::atomic<uint64_t> key{0}; // the command buffer recording with it (0 = free)
    std::atomic<uint32_t> gen{0}; // moved on at each claim / release
    unsigned long long frame = 0; // g_frameNo at the claim
    VkViewport vp{};
    VkRect2D sc{};
    bool haveVp = false, haveSc = false;
    uint64_t pipe = 0; // the game's last graphics pipeline (its own handle, never a glass / TAA twin)
    uint64_t set0 = 0; // the last graphics descriptor set 0
};
constexpr int kCbSlots = 1024; // (census 2: 231 command buffers recorded over two frames, on 8 threads)
CbSlot g_cbs[kCbSlots];
std::mutex g_cbMutex;
std::unordered_map<uint64_t, int> g_cbIndex; // command buffer -> slot (under g_cbMutex)
std::vector<int> g_cbFree;                   // (under g_cbMutex)
bool g_cbInit = false;                       // (under g_cbMutex)
std::atomic<int> g_cbLive{0};
std::atomic<unsigned long long> g_claimEpoch{1}; // moved on at each claim: a thread's cached "no slot" holds only until then
std::atomic<long long> g_cbFull{0}, g_cbReclaimed{0};

struct CbCache
{
    uint64_t cb = 0;
    int idx = -1; // -1: no slot (as of `epoch`)
    uint32_t gen = 0;
    unsigned long long epoch = 0;
};
thread_local CbCache t_cache;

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
    const unsigned long long epoch = g_claimEpoch.load(std::memory_order_acquire); // (before the live count: a claim after it moves it on)
    if (!g_cbLive.load(std::memory_order_acquire))
    {
        c = CbCache{k, -1, 0, epoch};
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(g_cbMutex);
    auto it = g_cbIndex.find(k);
    if (it == g_cbIndex.end())
    {
        c = CbCache{k, -1, 0, g_claimEpoch.load(std::memory_order_relaxed)}; // (claims move it under this lock)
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
    g_cbFree.push_back(it->second);
    g_cbLive.fetch_sub(1, std::memory_order_release);
}

// No free slot: the ones claimed 8+ frames ago and never ended (their pool freed or reset) taken back.
void ReclaimLocked()
{
    const unsigned long long f = g_frameNo.load(std::memory_order_relaxed);
    for (auto it = g_cbIndex.begin(); it != g_cbIndex.end();)
    {
        if (f > g_cbs[it->second].frame + 8)
        {
            ReleaseLocked(it);
            it = g_cbIndex.erase(it);
            g_cbReclaimed.fetch_add(1, std::memory_order_relaxed);
        }
        else
            ++it;
    }
}

// ---- THE SHIFT (DESIGN 3), once per frame update ----
struct Shift
{
    unsigned long long seq = 0, tick = 0;
    bool on = false;
    const char* why = "not worked out yet";
    int eye = -1;
    float fx = 0.0f, fy = 0.0f; // fractions of the render area's width / height (+ = right / down)
    float fr[4] = {};           // the eye's frustum hl, hr, vb, vt (tangents, up-positive)
    float droneNdc[2] = {};     // TRUE AIM: the drone part of the move in NDC (x right, y up)
    int drone = 0;              // 0 not the drone view, 1 the HUD's centre on the drone's aim, 2 that aim over 75 deg off: moved out of the eye
};
std::atomic<unsigned long long> g_updateSeq{0}; // the newest frame update (vkcore::NoteFrameUpdate)
std::mutex g_shiftMutex;
Shift g_shift; // (under g_shiftMutex)
std::atomic<float> g_eyeFx[2], g_eyeFy[2]; // each eye's last shift (the on line in DX11's format)
std::atomic<int> g_eyeKnown{0};             // bit per eye

Shift Compute(unsigned long long seq, unsigned long long now)
{
    Shift s;
    s.seq = seq;
    s.tick = now;
    if (!g_ready.load(std::memory_order_relaxed))
    {
        s.why = "a Vulkan detour it needs is off";
        return s;
    }
    if (!settings::kHudPerEye)
    {
        s.why = "\"HUD placed per eye\" off";
        return s;
    }
    if (!settings::AerOn())
    {
        s.why = "AER only";
        return s;
    }
    if (!hudeye::HudInGame())
    {
        s.why = "the in-game HUD is down";
        return s;
    }
    bool alternating = false;
    if (!stereo::ViewFrustum(0, s.fr, &alternating) || !alternating)
    {
        s.why = "no alternating-eye frame";
        return s;
    }
    const int eye = stereo::AerFrameEye();
    if (eye < 0 || eye > 1)
    {
        s.why = "the frame's eye isn't known";
        return s;
    }
    const float span = s.fr[1] - s.fr[0], vspan = s.fr[3] - s.fr[2];
    if (!(span > 0.1f) || !(vspan > 0.1f) || !std::isfinite(span) || !std::isfinite(vspan))
    {
        s.why = "no usable frustum";
        return s;
    }
    // TRUE AIM (hudeye.cpp, 2026-12-24; user: "head look moves view and ui in the drone view, but not the aim"): in the drone / remote
    // camera's view the HUD's centre goes onto the drone camera's forward, in this eye's tangents. DroneAimView asks for the frame update
    // after the presented one; at record time (Vulkan lag 0) that falls back to the newest -- the frame being recorded (stereo.cpp).
    float tx = 0.0f, ty = 0.0f;
    float dv[3] = {};
    int mode = -1;
    if (stereo::DroneAimView(dv, &mode))
    {
        if (dv[1] > 0.26f)
        {
            tx = dv[0] / dv[1];
            ty = dv[2] / dv[1];
            s.drone = 1;
        }
        else
            s.drone = 2;
    }
    // AER HUD DEPTH (settings::kHudAerDepth, hard-wired to 1 "Infinity (as normal stereo)"): each eye's HUD on its own straight-ahead,
    // no IPD term -- so the target is the eye's axis, 0 (or the drone's aim).
    s.fx = s.drone == 2 ? 2.0f : (tx - 0.5f * (s.fr[0] + s.fr[1])) / span + settings::kHudOffsetX * 0.01f; // (2 widths over: out of the eye)
    // (vertically THIS eye's vb / vt -- the exact inverse of the per-eye off-centre aermark takes out, stereo.cpp (vt + vb) / (vt - vb);
    // hudeye.cpp uses eye 0's for both, the same on a headset with symmetric vertical tangents)
    s.fy = (0.5f * (s.fr[2] + s.fr[3]) - ty) / vspan + settings::kHudOffsetY * 0.01f;
    if (s.drone == 1)
    {
        s.droneNdc[0] = 2.0f * tx / span;
        s.droneNdc[1] = 2.0f * ty / vspan;
    }
    s.on = true;
    s.eye = eye;
    s.why = "";
    g_eyeFx[eye].store(s.fx, std::memory_order_relaxed);
    g_eyeFy[eye].store(s.fy, std::memory_order_relaxed);
    g_eyeKnown.fetch_or(1 << eye, std::memory_order_relaxed);
    return s;
}

// The newest frame update's shift: worked out once (the frame's 4 HUD passes and the marker updates share it; DroneAimView's locks
// taken once a frame), again when 250 ms old (ViewFrustum / AerFrameEye's own liveness).
void GetShift(Shift* out)
{
    const unsigned long long seq = g_updateSeq.load(std::memory_order_acquire);
    const unsigned long long now = GetTickCount64();
    {
        std::lock_guard<std::mutex> lock(g_shiftMutex);
        if (seq && g_shift.seq == seq && now - g_shift.tick <= 250)
        {
            *out = g_shift;
            return;
        }
    }
    const Shift s = Compute(seq, now); // (outside the lock: it takes stereo's)
    {
        std::lock_guard<std::mutex> lock(g_shiftMutex);
        if (seq >= g_shift.seq)
            g_shift = s; // (never over a newer update's)
    }
    *out = s;
}

// ---- THE PASS BEING RECORDED (DESIGN 2): per thread -- the backend replays a batched pass begin to end on one thread ----
enum : int
{
    kPassNone = 0,
    kPassOther = 1, // a frame-sized pass that isn't HUD-shaped (sampled frames only: Phoenix binds counted)
    kPassHud = 2,
};
struct PassState
{
    uint64_t cb = 0;
    int kind = kPassNone;
    bool on = false;      // the shift is on for this HUD pass
    bool applied = false; // our viewport / scissor are in force now
    int eye = -1;
    float dx = 0.0f, dy = 0.0f; // the move in pixels
    uint32_t w = 0, h = 0;      // the render area
    uint64_t rp = 0;
    long long draws = 0, left = 0; // draws shifted / left alone (the game's viewport not the whole area, not Phoenix)
};
thread_local PassState t_pass;
// HUD passes with the shift on being recorded now (begun, not ended): Frame keeps Tracking on while one is open -- the recording detours
// are gated on it, and the pass's end must put the game's viewport back from values stored by them.
std::atomic<int> g_hudOpen{0};

void ClearPass()
{
    if (t_pass.kind == kPassHud && t_pass.on)
        g_hudOpen.fetch_sub(1, std::memory_order_relaxed);
    t_pass = PassState{};
}

std::atomic<long long> g_hudPasses{0}, g_passShifted[2], g_passOff{0}, g_passNothing{0}, g_drawsShifted[2], g_drawsLeft{0};
std::atomic<long long> g_nonPhoenix{0}, g_staticPhoenix{0}, g_phxElsewhere{0};
std::atomic<unsigned long long> g_lastShiftTick{0}; // (AerShifting: the last HUD pass the shift was applied in)
std::atomic<unsigned long long> g_hudPassSeq{0};
// AER EYE CHECK (DESIGN 6; hudeye.cpp's F5): the eye the frame's HUD passes were shifted for (-1 none yet, 2 both), against the
// presented stamp at the present; and on every 8th HUD pass against taa::AerRenderEye (the scene renderer's own pose copy).
std::atomic<int> g_frameEye{-1};
std::atomic<long long> g_eyeRenderChecked{0}, g_eyeRenderAgreed{0}, g_eyeStampChecked{0}, g_eyeStampAgreed{0};

void NoteFrameEye(int eye)
{
    int cur = g_frameEye.load(std::memory_order_relaxed);
    while (cur != eye && cur != 2)
    {
        const int next = cur < 0 ? eye : 2;
        if (g_frameEye.compare_exchange_weak(cur, next, std::memory_order_relaxed))
            break;
    }
}

bool Whole(const CbSlot& s, uint32_t w, uint32_t h)
{
    if (!s.haveVp)
        return false;
    const VkViewport& v = s.vp;
    const float W = static_cast<float>(w), H = static_cast<float>(h);
    if (std::fabs(v.x) > 2.0f || std::fabs(v.width - W) > 2.0f)
        return false;
    // (the UiEye rule: the render area +/- 2 px; a y-flipped viewport -- maintenance1's negative height -- covers the same rows)
    return (std::fabs(v.y) <= 2.0f && std::fabs(v.height - H) <= 2.0f) || (std::fabs(v.y - H) <= 2.0f && std::fabs(v.height + H) <= 2.0f);
}

// The game's scissor moved by whole pixels, inside the render area (offsets >= 0: VUID-vkCmdSetScissor-x-00595; an empty one is valid).
VkRect2D ShiftedScissor(const VkRect2D& g)
{
    const long long W = t_pass.w, H = t_pass.h;
    long long x0 = static_cast<long long>(g.offset.x) + std::llround(t_pass.dx);
    long long y0 = static_cast<long long>(g.offset.y) + std::llround(t_pass.dy);
    long long x1 = x0 + static_cast<long long>(g.extent.width), y1 = y0 + static_cast<long long>(g.extent.height);
    x0 = x0 < 0 ? 0 : x0 > W ? W : x0;
    y0 = y0 < 0 ? 0 : y0 > H ? H : y0;
    x1 = x1 < x0 ? x0 : x1 > W ? W : x1;
    y1 = y1 < y0 ? y0 : y1 > H ? H : y1;
    VkRect2D r;
    r.offset.x = static_cast<int32_t>(x0);
    r.offset.y = static_cast<int32_t>(y0);
    r.extent.width = static_cast<uint32_t>(x1 - x0);
    r.extent.height = static_cast<uint32_t>(y1 - y0);
    return r;
}

// Our viewport / scissor bound for the pass (through the real functions: the census and our own detours never see them).
void Apply(VkCommandBuffer cb, const CbSlot& s)
{
    VkViewport v = s.vp;
    v.x += t_pass.dx; // (fractional, as hudeye.cpp: aermark's maths assumes the exact move; may be negative or past the area -- legal)
    v.y += t_pass.dy;
    g_setViewport(cb, 0, 1, &v);
    if (s.haveSc)
    {
        const VkRect2D r = ShiftedScissor(s.sc);
        g_setScissor(cb, 0, 1, &r);
    }
    t_pass.applied = true;
    g_lastShiftTick.store(GetTickCount64(), std::memory_order_relaxed);
}

// The game's own back (as it set them): dynamic state outlives the pass, and the engine only re-sets what it thinks changed.
void Restore(VkCommandBuffer cb, const CbSlot* s)
{
    if (s && s->haveVp)
        g_setViewport(cb, 0, 1, &s->vp);
    if (s && s->haveSc)
        g_setScissor(cb, 0, 1, &s->sc);
    t_pass.applied = false;
}

void EndPassCounts()
{
    if (t_pass.kind != kPassHud || !t_pass.on)
        return;
    const int e = t_pass.eye & 1;
    if (t_pass.draws)
    {
        g_passShifted[e].fetch_add(1, std::memory_order_relaxed);
        g_drawsShifted[e].fetch_add(t_pass.draws, std::memory_order_relaxed);
    }
    else
        g_passNothing.fetch_add(1, std::memory_order_relaxed);
    if (t_pass.left)
        g_drawsLeft.fetch_add(t_pass.left, std::memory_order_relaxed);
}

// ---- SOFT MASKS (DESIGN 5) ----
struct SetEntry
{
    unsigned long long frame = 0;
    uint64_t buf[2] = {};     // [0] binding 8 (SoftMaskCount, 16 bytes), [1] binding 9 (the rows, 512 bytes)
    VkDeviceSize off[2] = {}; // their offsets in the buffer
    int have = 0;             // bit 0 binding 8, bit 1 binding 9
};
std::mutex g_setMutex;
std::unordered_map<uint64_t, SetEntry> g_sets;    // descriptor set -> its soft-mask writes this frame (sets are fresh per flush, vk+2BC170)
// binding-9 blocks remapped this frame (a block serves every draw until its cbuffer changes). (2026-12-31, VULKAN HUD CAPTURE; user:
// "Port it": a map with the move written into each -- vkhudcap.cpp reads the blocks at vkEndCommandBuffer and must take it back out;
// applied = the write went in. The name SeenShift: Shift is the per-frame-update shift above.)
struct SeenShift
{
    float dx = 0.0f, dy = 0.0f;
    bool applied = false;
};
std::unordered_map<uintptr_t, SeenShift> g_seen;
std::unordered_map<uintptr_t, uint32_t> g_counts; // binding-8 blocks read this frame -> SoftMaskCount (mapped reads can be uncached)
std::atomic<long long> g_maskRemapped{0}, g_maskCount0{0}, g_maskSame{0}, g_maskNone{0}, g_maskUnresolved{0}, g_maskRingFallback{0},
    g_maskRingMismatch{0}, g_maskFault{0}, g_maskFlushes{0}, g_maskFlushFailed{0}, g_setWrites{0};

// THE CONSTANT RING (DESIGN 0, static): ring = [[vk+599AB50]+0x40]; its VkBuffer [[ring]+0x30], CPU base [ring+0x10] (a block = base +
// its descriptor offset; vk+2BC6FA..2BC778). Read once a present while tracking -- the analysed GRB_vulkan.exe build only.
constexpr uintptr_t kVkRingGlobal = 0x599AB50; // (a Vulkan-only global: no GRB.exe twin, so not in vk_rva_table.h)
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

struct Located
{
    uint8_t* cpu = nullptr;
    VkDeviceMemory memory = VK_NULL_HANDLE; // (null: found by the ring's pointer -- no flush; both censuses: 0 flushes, coherent)
    VkDeviceSize memOffset = 0;
    uint32_t type = 0xFFFFFFFFu;
};

// A block's CPU address: vkconst's buffer -> memory -> mapped pointer, checked against the engine's ring pointer when the buffer is the
// ring's; the ring's alone when vkconst doesn't know the buffer. The two disagreeing: nothing (never a write to a doubtful address).
bool Locate(uint64_t buffer, VkDeviceSize offset, VkDeviceSize range, Located* out)
{
    *out = Located{};
    const bool tracked = buffer && vkconst::Resolve(reinterpret_cast<VkBuffer>(buffer), offset, range, &out->cpu, &out->memory, &out->memOffset, &out->type);
    const uint64_t ringBuffer = g_ringBuffer.load(std::memory_order_relaxed);
    if (ringBuffer && buffer == ringBuffer)
    {
        uint8_t* const r = reinterpret_cast<uint8_t*>(g_ringBase.load(std::memory_order_relaxed) + offset);
        if (tracked && r != out->cpu)
        {
            g_maskRingMismatch.fetch_add(1, std::memory_order_relaxed);
            *out = Located{};
            return false;
        }
        if (!tracked)
        {
            *out = Located{};
            out->cpu = r;
            g_maskRingFallback.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
    }
    if (!tracked)
        *out = Located{};
    return tracked;
}

// STEP B for a shifted draw: its set 0's binding-9 rows moved with it (z -= x dx + y dy -- the rows are (a, b, c) on (FragCoord.x, .y,
// 1); .w is loaded apart and never multiplied by FragCoord, scratch phx_tex_ps.txt), all 8 Params0 and Params1 rows (DX11 hudeye.cpp
// 1715: a block edited in place and deduplicated by address is reused by later draws, which may use more rows), once per block a frame.
void SoftMask(VkCommandBuffer cb)
{
    const CbSlot* s = SlotOf(cb);
    const uint64_t set = s ? s->set0 : 0;
    SetEntry e;
    bool have = false;
    if (set)
    {
        std::lock_guard<std::mutex> lock(g_setMutex);
        auto it = g_sets.find(set);
        if (it != g_sets.end() && it->second.frame == g_frameNo.load(std::memory_order_relaxed))
        {
            e = it->second;
            have = true;
        }
    }
    if (!have || (e.have & 3) != 3)
    {
        g_maskNone.fetch_add(1, std::memory_order_relaxed); // (no soft-mask constants in its set 0: an unmasked shader, e.g. DistanceField)
        return;
    }
    Located c8, c9;
    if (!Locate(e.buf[0], e.off[0], 16, &c8))
    {
        g_maskUnresolved.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    uint32_t count = 0;
    bool known = false;
    {
        std::lock_guard<std::mutex> lock(g_setMutex);
        auto it = g_counts.find(reinterpret_cast<uintptr_t>(c8.cpu));
        if (it != g_counts.end())
        {
            count = it->second;
            known = true;
        }
    }
    if (!known)
    {
        if (!game::ReadBytes(reinterpret_cast<uintptr_t>(c8.cpu), &count, sizeof(count)))
        {
            g_maskFault.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        std::lock_guard<std::mutex> lock(g_setMutex);
        g_counts[reinterpret_cast<uintptr_t>(c8.cpu)] = count;
    }
    if (count == 0)
    {
        g_maskCount0.fetch_add(1, std::memory_order_relaxed); // (no mask: the rows are unused -- hudeye.cpp 1673)
        return;
    }
    if (!Locate(e.buf[1], e.off[1], 512, &c9))
    {
        g_maskUnresolved.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const uintptr_t rowsAt = reinterpret_cast<uintptr_t>(c9.cpu);
    {
        std::lock_guard<std::mutex> lock(g_setMutex);
        if (!g_seen.emplace(rowsAt, SeenShift{t_pass.dx, t_pass.dy, false}).second)
        {
            g_maskSame.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    float rows[64]; // SoftMaskParams0 [8] @0, SoftMaskParams1 [8] @128 (spvmembers on Phoenix_TexturedAB_ps): 16 float4 rows
    if (!game::ReadBytes(rowsAt, rows, sizeof(rows)))
    {
        g_maskFault.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const float dx = t_pass.dx, dy = t_pass.dy;
    for (int r = 0; r < 16; ++r)
    {
        float* q = rows + 4 * r;
        q[2] -= q[0] * dx + q[1] * dy;
    }
    if (!game::WriteBytes(rowsAt, rows, sizeof(rows)))
    {
        g_maskFault.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    {
        // (2026-12-31, VULKAN HUD CAPTURE: the move is in the block now -- BlockShift reports it)
        std::lock_guard<std::mutex> lock(g_setMutex);
        auto it = g_seen.find(rowsAt);
        if (it != g_seen.end())
            it->second.applied = true;
    }
    // (a non-coherent memory type: the written range flushed -- vkconst's guard; the censuses saw no flush, so coherent in practice)
    const vkhost::DeviceInfo* dev = vkhost::Device();
    if (c9.memory && dev)
    {
        const int fl = vkconst::FlushIfNonCoherent(dev->device, c9.memory, c9.type, c9.memOffset, sizeof(rows));
        if (fl > 0)
            g_maskFlushes.fetch_add(1, std::memory_order_relaxed);
        else if (fl < 0)
            g_maskFlushFailed.fetch_add(1, std::memory_order_relaxed);
    }
    g_maskRemapped.fetch_add(1, std::memory_order_relaxed);
}

// ---- logs ----
void LogNonPhoenix(uint64_t p, bool staticPhoenix)
{
    static std::atomic<uint64_t> logged[16] = {};
    static std::atomic<int> n{0};
    for (auto& l : logged)
        if (l.load(std::memory_order_relaxed) == p)
            return;
    const int i = n.fetch_add(1, std::memory_order_relaxed);
    if (i >= 16)
        return;
    logged[i].store(p, std::memory_order_relaxed);
    uint32_t id = 0;
    const char* vs = "?";
    const char* ps = "?";
    vkcore::DescribePipeline(p, &id, &vs, &ps);
    BPVR_LOG("hud per eye (Vulkan): %s pipe#%u (vs %s | ps %s) bound in a HUD pass -- the game's viewport / scissor put back for its draws",
             staticPhoenix ? "a Phoenix pipeline with a static viewport / scissor," : "a non-Phoenix pipeline", id, vs, ps);
}

void LogPhoenixElsewhere(uint64_t rp, uint64_t p)
{
    static std::atomic<uint64_t> logged[8] = {};
    static std::atomic<int> n{0};
    for (auto& l : logged)
        if (l.load(std::memory_order_relaxed) == rp)
            return;
    const int i = n.fetch_add(1, std::memory_order_relaxed);
    if (i >= 8)
        return;
    logged[i].store(rp, std::memory_order_relaxed);
    vkcore::RenderPassDesc d;
    char t[128] = "not tracked";
    if (vkcore::DescribeRenderPass(rp, &d))
        RpText(d, t, sizeof(t));
    uint32_t id = 0;
    const char* vs = "?";
    const char* ps = "?";
    vkcore::DescribePipeline(p, &id, &vs, &ps);
    BPVR_LOG("hud per eye (Vulkan): Phoenix pipeline pipe#%u (ps %s) bound in a frame-sized pass that isn't HUD-shaped (%s, %llx) -- HUD draws there "
             "are NOT moved per eye (night vision / thermal / another mode's HUD pass?)",
             id, ps, t, static_cast<unsigned long long>(rp));
}

} // namespace

void SetRealFns(PFN_vkCmdSetViewport setViewport, PFN_vkCmdSetScissor setScissor)
{
    g_setViewport = setViewport;
    g_setScissor = setScissor;
}

void SetReady(bool ready, const char* missing)
{
    snprintf(g_missing, sizeof(g_missing), "%s", missing ? missing : "");
    g_ready.store(ready && g_setViewport && g_setScissor, std::memory_order_relaxed);
}

void NotePhoenix(const PhoenixInfo& p)
{
    if (!p.pipeline)
        return;
    const bool shiftable = p.dynViewport && p.dynScissor;
    {
        std::lock_guard<std::mutex> lock(g_phxMutex);
        PhxPutLocked(p.pipeline, kPhxPhoenix | (shiftable ? kPhxShiftable : 0u));
    }
    g_phxNoted.fetch_add(1, std::memory_order_relaxed);
    // the render pass it was made for (a hint: a pipeline runs in any compatible pass)
    vkcore::RenderPassDesc d;
    char t[128] = "not tracked";
    bool hud = false;
    if (p.renderPass && vkcore::DescribeRenderPass(p.renderPass, &d))
    {
        RpText(d, t, sizeof(t));
        hud = HudShaped(d);
    }
    auto onOff = [](int v) { return v < 0 ? "-" : v ? "on" : "off"; };
    if (!shiftable)
    {
        g_phxStaticNoted.fetch_add(1, std::memory_order_relaxed);
        static std::atomic<int> errors{0};
        if (errors.fetch_add(1, std::memory_order_relaxed) < 16)
            BPVR_ERROR("hud per eye (Vulkan): Phoenix pipeline pipe#%u (vs %s | ps %s) has a STATIC %s -- its draws can't be moved per eye (made for %s)",
                       p.id, p.vs, p.ps, !p.dynViewport && !p.dynScissor ? "viewport and scissor" : !p.dynViewport ? "viewport" : "scissor", t);
        return;
    }
    static std::atomic<int> lines{0};
    const int n = lines.fetch_add(1, std::memory_order_relaxed);
    if (n < 48)
        BPVR_LOG("hud per eye (Vulkan): Phoenix pipeline pipe#%u (vs %s | ps %s): viewport dynamic, scissor dynamic; depth test %s, depth write %s, "
                 "stencil %s; made for %s%s",
                 p.id, p.vs, p.ps, onOff(p.depthTest), onOff(p.depthWrite), onOff(p.stencilTest), t, hud ? " (HUD-shaped)" : " (NOT HUD-shaped)");
    else if (n == 48)
        BPVR_LOG("hud per eye (Vulkan): more Phoenix pipelines made -- not logged (the 5 s line counts static ones)");
}

void ForgetPhoenix(VkPipeline p)
{
    const uint64_t k = H64(p);
    if (!PhoenixFlags(k))
        return; // (lock-free: nearly every destroyed pipeline isn't one)
    std::lock_guard<std::mutex> lock(g_phxMutex);
    for (size_t n = 0, i = PhxSlot(k); n < kPhx; ++n, i = (i + 1) & (kPhx - 1))
    {
        const uint64_t cur = g_phxKey[i].load(std::memory_order_relaxed);
        if (cur == k)
        {
            g_phxFlags[i].store(0, std::memory_order_relaxed);
            g_phxKey[i].store(kTomb, std::memory_order_release);
            return;
        }
        if (cur == 0)
            return;
    }
}

void OnBeginCommandBuffer(VkCommandBuffer cb)
{
    const uint64_t k = H64(cb);
    if (!k)
        return;
    if (t_pass.cb == k)
        ClearPass();
    std::lock_guard<std::mutex> lock(g_cbMutex);
    if (!g_cbInit)
    {
        g_cbInit = true;
        g_cbFree.reserve(kCbSlots);
        for (int i = kCbSlots - 1; i >= 0; --i)
            g_cbFree.push_back(i);
        g_cbIndex.reserve(kCbSlots * 2);
    }
    int idx = -1;
    auto it = g_cbIndex.find(k);
    if (it != g_cbIndex.end())
        idx = it->second; // (begun again without an end: a reset -- cleared below)
    else
    {
        if (g_cbFree.empty())
            ReclaimLocked();
        if (g_cbFree.empty())
        {
            g_cbFull.fetch_add(1, std::memory_order_relaxed);
            return; // (no slot: nothing is moved in it)
        }
        idx = g_cbFree.back();
        g_cbFree.pop_back();
        g_cbIndex[k] = idx;
        g_cbLive.fetch_add(1, std::memory_order_release);
    }
    CbSlot& s = g_cbs[idx];
    s.frame = g_frameNo.load(std::memory_order_relaxed);
    s.vp = VkViewport{};
    s.sc = VkRect2D{};
    s.haveVp = s.haveSc = false;
    s.pipe = 0;
    s.set0 = 0;
    const uint32_t gen = s.gen.fetch_add(1, std::memory_order_relaxed) + 1;
    s.key.store(k, std::memory_order_release);
    g_claimEpoch.fetch_add(1, std::memory_order_acq_rel);
    t_cache = CbCache{k, idx, gen, 0};
}

void OnEndCommandBuffer(VkCommandBuffer cb)
{
    const uint64_t k = H64(cb);
    if (t_pass.cb == k && k)
        ClearPass(); // (a pass left open: invalid use -- nothing to put back)
    if (!k || !g_cbLive.load(std::memory_order_acquire))
        return;
    std::lock_guard<std::mutex> lock(g_cbMutex);
    auto it = g_cbIndex.find(k);
    if (it == g_cbIndex.end())
        return;
    ReleaseLocked(it);
    g_cbIndex.erase(it);
}

void AfterBeginRenderPass(VkCommandBuffer cb, const VkRenderPassBeginInfo* bi)
{
    ClearPass(); // (a pass begun: this thread's earlier one is over)
    if (!bi || !cb)
        return;
    const VkRect2D& a = bi->renderArea;
    const uint32_t w = a.extent.width, h = a.extent.height;
    // frame-sized: at 0,0, at least 512 wide and high, not our square scope view (vkcore.cpp's scope capture rule; its HUD pass is rp#21 too)
    if (a.offset.x != 0 || a.offset.y != 0 || w < 512 || h < 512 || (w == h && w < 1500))
        return;
    const uint64_t rp = H64(bi->renderPass);
    if (RenderPassShape(rp, w, h) != kShapeHud)
    {
        if (g_sampleFrame.load(std::memory_order_relaxed))
        {
            t_pass.cb = H64(cb);
            t_pass.kind = kPassOther;
            t_pass.rp = rp;
        }
        return;
    }
    Shift sh;
    GetShift(&sh);
    t_pass.cb = H64(cb);
    t_pass.kind = kPassHud;
    t_pass.rp = rp;
    t_pass.w = w;
    t_pass.h = h;
    g_hudPasses.fetch_add(1, std::memory_order_relaxed);
    if (!sh.on)
    {
        g_passOff.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    t_pass.on = true;
    g_hudOpen.fetch_add(1, std::memory_order_relaxed);
    t_pass.eye = sh.eye;
    t_pass.dx = sh.fx * static_cast<float>(w);
    t_pass.dy = sh.fy * static_cast<float>(h);
    NoteFrameEye(sh.eye);
    // AER EYE CHECK (log only): the record-time eye against the frame being drawn -- the scene renderer's pose copy (taa.cpp; it reads
    // game memory and takes taa's lock: every 8th HUD pass)
    if ((g_hudPassSeq.fetch_add(1, std::memory_order_relaxed) & 7) == 0)
    {
        const int rendered = taa::AerRenderEye();
        if (rendered >= 0)
        {
            g_eyeRenderChecked.fetch_add(1, std::memory_order_relaxed);
            if (rendered == sh.eye)
                g_eyeRenderAgreed.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // the pipeline carried over from before the pass (the HUD passes after the first set no viewport: it persists in the buffer)
    if (const CbSlot* s = SlotOf(cb))
        if (Shiftable(s->pipe) && Whole(*s, w, h))
            Apply(cb, *s);
}

void BeforeEndRenderPass(VkCommandBuffer cb)
{
    const uint64_t k = H64(cb);
    if (t_pass.cb != k || !k)
        return;
    if (t_pass.kind == kPassHud && t_pass.applied)
        Restore(cb, SlotOf(cb));
    EndPassCounts();
    ClearPass();
}

void AfterBindPipeline(VkCommandBuffer cb, VkPipeline gamePipeline)
{
    const uint64_t k = H64(cb), p = H64(gamePipeline);
    CbSlot* s = SlotOf(cb);
    if (s)
        s->pipe = p;
    if (t_pass.cb != k || !k)
        return;
    if (t_pass.kind == kPassOther)
    {
        if (PhoenixFlags(p))
        {
            g_phxElsewhere.fetch_add(1, std::memory_order_relaxed);
            LogPhoenixElsewhere(t_pass.rp, p);
        }
        return;
    }
    if (t_pass.kind != kPassHud || !t_pass.on)
        return;
    const uint32_t f = PhoenixFlags(p);
    if (f & kPhxShiftable)
    {
        if (!t_pass.applied && s && Whole(*s, t_pass.w, t_pass.h))
            Apply(cb, *s);
        return;
    }
    // not a Phoenix pipeline (none in either census's HUD pass), or one with a static viewport / scissor: the game's own for its draws
    (f ? g_staticPhoenix : g_nonPhoenix).fetch_add(1, std::memory_order_relaxed);
    LogNonPhoenix(p, f != 0);
    if (t_pass.applied)
        Restore(cb, s);
}

const VkViewport* ForSetViewport(VkCommandBuffer cb, uint32_t first, uint32_t count, const VkViewport* v, VkViewport* scratch, uint32_t cap)
{
    if (!v || !count || first != 0) // (the backend sets viewport 0 alone: vk+2C090D, first 0, count 1)
        return v;
    CbSlot* s = SlotOf(cb);
    if (!s)
        return v;
    s->vp = v[0];
    s->haveVp = true;
    const uint64_t k = H64(cb);
    if (t_pass.cb != k || t_pass.kind != kPassHud || !t_pass.on)
        return v;
    if (count <= cap && Shiftable(s->pipe) && Whole(*s, t_pass.w, t_pass.h))
    {
        memcpy(scratch, v, count * sizeof(VkViewport));
        scratch[0].x += t_pass.dx;
        scratch[0].y += t_pass.dy;
        if (!t_pass.applied)
        {
            if (s->haveSc)
            {
                const VkRect2D r = ShiftedScissor(s->sc);
                g_setScissor(cb, 0, 1, &r);
            }
            t_pass.applied = true;
            g_lastShiftTick.store(GetTickCount64(), std::memory_order_relaxed);
        }
        return scratch;
    }
    if (t_pass.applied)
    {
        // (the game's new viewport isn't the whole area, or no Phoenix pipeline is bound: its own goes through, its scissor back with it)
        if (s->haveSc)
            g_setScissor(cb, 0, 1, &s->sc);
        t_pass.applied = false;
    }
    return v;
}

const VkRect2D* ForSetScissor(VkCommandBuffer cb, uint32_t first, uint32_t count, const VkRect2D* r, VkRect2D* scratch, uint32_t cap)
{
    if (!r || !count || first != 0)
        return r;
    CbSlot* s = SlotOf(cb);
    if (!s)
        return r;
    s->sc = r[0];
    s->haveSc = true;
    const uint64_t k = H64(cb);
    if (t_pass.cb != k || t_pass.kind != kPassHud || !t_pass.on || !t_pass.applied || count > cap)
        return r;
    memcpy(scratch, r, count * sizeof(VkRect2D));
    scratch[0] = ShiftedScissor(r[0]);
    return scratch;
}

void BeforeDrawIndexed(VkCommandBuffer cb)
{
    const uint64_t k = H64(cb);
    if (t_pass.cb != k || !k || t_pass.kind != kPassHud || !t_pass.on)
        return;
    if (!t_pass.applied)
    {
        ++t_pass.left;
        return;
    }
    ++t_pass.draws;
    SoftMask(cb);
}

void OnBindDescriptorSets(VkCommandBuffer cb, VkDescriptorSet set0)
{
    if (CbSlot* s = SlotOf(cb))
        s->set0 = H64(set0);
}

void OnUpdateDescriptorSets(uint32_t writeCount, const VkWriteDescriptorSet* writes)
{
    if (!writes || !writeCount)
        return;
    // the pre-filter, outside any lock: binding 8 (16 bytes) / 9 (512 bytes) uniform buffers -- the Phoenix soft-mask constants (set 0,
    // spvinfo on the engine container); the backend writes every cbuffer slot of a flush into set 0 as binding = slot, one call (vk+2BCDC3)
    struct Hit
    {
        uint64_t set, buffer;
        VkDeviceSize offset;
        int which;
    };
    Hit hits[8];
    int n = 0;
    for (uint32_t i = 0; i < writeCount && n < 8; ++i)
    {
        const VkWriteDescriptorSet& w = writes[i];
        if ((w.dstBinding != 8 && w.dstBinding != 9) || w.descriptorType != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || !w.pBufferInfo || !w.descriptorCount ||
            w.dstArrayElement != 0)
            continue;
        const VkDescriptorBufferInfo& b = w.pBufferInfo[0];
        const bool nine = w.dstBinding == 9;
        if (b.range != (nine ? 512u : 16u) || !b.buffer)
            continue;
        hits[n++] = Hit{H64(w.dstSet), H64(b.buffer), b.offset, nine ? 1 : 0};
    }
    if (!n)
        return;
    const unsigned long long frame = g_frameNo.load(std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(g_setMutex);
    for (int i = 0; i < n; ++i)
    {
        SetEntry& e = g_sets[hits[i].set];
        if (e.frame != frame)
            e = SetEntry{}; // (a set from an earlier frame, its pool reset since: a new one)
        e.frame = frame;
        e.buf[hits[i].which] = hits[i].buffer;
        e.off[hits[i].which] = hits[i].offset;
        e.have |= 1 << hits[i].which;
    }
    g_setWrites.fetch_add(n, std::memory_order_relaxed);
}

void NoteFrameUpdate(unsigned long long seq) { g_updateSeq.store(seq, std::memory_order_release); }

// (2026-12-31, VULKAN HUD CAPTURE; user: "Port it"; vkhudeye.h) The move STEP B wrote into a binding-9 block this frame, if any.
bool BlockShift(uintptr_t rowsAt, float* dx, float* dy)
{
    std::lock_guard<std::mutex> lock(g_setMutex);
    auto it = g_seen.find(rowsAt);
    if (it == g_seen.end() || !it->second.applied)
        return false;
    if (dx)
        *dx = it->second.dx;
    if (dy)
        *dy = it->second.dy;
    return true;
}

void Frame(const vr::FrameStamp& stamp, uint32_t width, uint32_t height)
{
    if (!settings::VulkanHost())
        return;
    const unsigned long long frame = g_frameNo.fetch_add(1, std::memory_order_relaxed) + 1;
    g_scW.store(width, std::memory_order_relaxed);
    g_scH.store(height, std::memory_order_relaxed);
    const unsigned long long now = GetTickCount64();
    const bool ready = g_ready.load(std::memory_order_relaxed);
    {
        static bool told = false;
        if (!told)
        {
            told = true;
            if (ready)
                BPVR_LOG("hud per eye (Vulkan): ready -- every vulkan-1.dll detour it needs is on (AER: the HUD passes moved per eye at record time, "
                         "the soft masks with them; the AER world-marker fix may hook)");
            else
                BPVR_ERROR("hud per eye (Vulkan): NOT available this session -- detour(s) off: %s", g_missing[0] ? g_missing : "(vkhost gave up)");
        }
    }
    // AER EYE CHECK (DESIGN 6): the eye the HUD passes recorded since the last present were shifted for, against the presented stamp
    // (lag 0: the frame presented now is the one recorded -- nearly tautological, so taa::AerRenderEye is sampled at record time too)
    {
        const int used = g_frameEye.exchange(-1, std::memory_order_relaxed);
        if (used >= 0 && stamp.stereo && stamp.eye >= 0)
        {
            g_eyeStampChecked.fetch_add(1, std::memory_order_relaxed);
            if (used == stamp.eye)
                g_eyeStampAgreed.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // tracking for the frames recorded next. (A HUD pass with the shift on still being recorded -- never seen: every command buffer of a
    // frame is begun after the previous present -- keeps it on until that pass ends, so its detours see it through and its end puts the
    // game's viewport back from values they stored; 4 presents at most.)
    const bool track = ready && settings::kHudPerEye && settings::AerOn() && stamp.stereo;
    static int linger = 0;
    const bool open = g_hudOpen.load(std::memory_order_relaxed) > 0;
    bool trackNow = track;
    if (!track && open && linger < 4)
    {
        ++linger;
        trackNow = true;
    }
    else if (track || !open)
        linger = 0;
    detail::g_track.store(trackNow, std::memory_order_relaxed);
    g_sampleFrame.store(track && frame % 32 == 0, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(g_setMutex);
        g_sets.clear();
        g_seen.clear();
        g_counts.clear();
    }
    if (track)
        ReadRing();
    else
    {
        g_ringBuffer.store(0, std::memory_order_relaxed);
        g_ringBase.store(0, std::memory_order_relaxed);
    }
    // THE STATE: the on / off line in DX11's format (once both eyes have a shift), the drone line, the dashboard note
    Shift sh;
    GetShift(&sh);
    const bool on = track && sh.on;
    static int lastState = -1; // -1 nothing said yet, 0 off, 1 on
    static const char* lastWhy = "";
    static int stateLines = 0;
    const char* why = !ready                         ? "a Vulkan detour it needs is off"
                      : !settings::kHudPerEye        ? "\"HUD placed per eye\" off"
                      : !settings::AerOn()           ? "AER only: Splitscreen Stereo draws one shared HUD"
                      : !stamp.stereo                ? "not in stereo"
                      : sh.why[0]                    ? sh.why
                                                     : "no HUD pass yet";
    if (on)
    {
        if (lastState != 1 && (g_eyeKnown.load(std::memory_order_relaxed) & 3) == 3)
        {
            lastState = 1;
            const float fxL = g_eyeFx[0].load(std::memory_order_relaxed), fxR = g_eyeFx[1].load(std::memory_order_relaxed);
            const float fyL = g_eyeFy[0].load(std::memory_order_relaxed), fyR = g_eyeFy[1].load(std::memory_order_relaxed);
            char right[48] = "";
            if (std::fabs(fyR - fyL) > 0.0005f)
                snprintf(right, sizeof(right), " (right eye %+.1f%%)", fyR * 100.0f);
            if (stateLines++ < 200)
                BPVR_LOG("hud per eye (Vulkan): on, alternating eye (left eye %+.1f%%, right eye %+.1f%% of the eye's width; %+.1f%% of its height%s; "
                         "infinity (as two views)) -- the HUD passes' viewport / scissor moved at record time",
                         fxL * 100.0f, fxR * 100.0f, fyL * 100.0f, right);
            snprintf(settings::gHudPerEyeNote, sizeof(settings::gHudPerEyeNote), "on (Vulkan): waiting for the 5 s count");
        }
    }
    else if (lastState != 0 || strcmp(why, lastWhy) != 0)
    {
        lastState = 0;
        lastWhy = why;
        g_eyeKnown.store(0, std::memory_order_relaxed); // (the next on line: both eyes' new values)
        if (stateLines++ < 200)
            BPVR_LOG("hud per eye (Vulkan): off (%s)", why);
        snprintf(settings::gHudPerEyeNote, sizeof(settings::gHudPerEyeNote), "%s",
                 !ready                  ? "not this session: a Vulkan hook is off (log)"
                 : !settings::kHudPerEye ? "stereo: IPD for the HUD"
                 : !settings::AerOn()    ? "AER only (Vulkan build)"
                                         : "on in stereo, with the HUD up");
    }
    {
        // (TRUE AIM, as hudeye.cpp: said at each change while on)
        static int droneState = -1, droneLines = 0;
        const int st = on ? sh.drone : 0;
        if (st != droneState && droneState >= 0 && droneLines < 200)
        {
            ++droneLines;
            BPVR_LOG("hud per eye (Vulkan): %s", st == 1   ? "the drone / remote camera -- the HUD's centre follows the drone camera's forward (the game's aim)"
                                                 : st == 2 ? "the drone camera's forward is over 75 deg from the view -- the HUD moved out of the eye"
                                                           : "the HUD's centre back to the view");
        }
        droneState = st;
    }
    // THE 5 s COUNTS
    static unsigned long long nextLog = 0;
    static long long frames = 0;
    ++frames;
    if (!nextLog)
        nextLog = now + 5000;
    if (now < nextLog)
        return;
    nextLog = now + 5000;
    const long long passes = g_hudPasses.exchange(0), shL = g_passShifted[0].exchange(0), shR = g_passShifted[1].exchange(0), off = g_passOff.exchange(0),
                    nothing = g_passNothing.exchange(0), dL = g_drawsShifted[0].exchange(0), dR = g_drawsShifted[1].exchange(0), left = g_drawsLeft.exchange(0),
                    nonPhx = g_nonPhoenix.exchange(0), staticPhx = g_staticPhoenix.exchange(0), elsewhere = g_phxElsewhere.exchange(0);
    const long long mRemap = g_maskRemapped.exchange(0), m0 = g_maskCount0.exchange(0), mSame = g_maskSame.exchange(0), mNone = g_maskNone.exchange(0),
                    mUnres = g_maskUnresolved.exchange(0), mRing = g_maskRingFallback.exchange(0), mMis = g_maskRingMismatch.exchange(0),
                    mFault = g_maskFault.exchange(0), mFl = g_maskFlushes.exchange(0), mFlF = g_maskFlushFailed.exchange(0), sets = g_setWrites.exchange(0);
    const long long eRC = g_eyeRenderChecked.exchange(0), eRA = g_eyeRenderAgreed.exchange(0), eSC = g_eyeStampChecked.exchange(0),
                    eSA = g_eyeStampAgreed.exchange(0), full = g_cbFull.exchange(0), reclaimed = g_cbReclaimed.exchange(0);
    const long long framesWindow = frames;
    frames = 0;
    if (on && lastState == 1)
        snprintf(settings::gHudPerEyeNote, sizeof(settings::gHudPerEyeNote), "on (Vulkan): %lld HUD draws shifted per eye (5 s)%s", dL + dR,
                 passes ? "" : " -- no HUD pass seen");
    // (rate-limited as hudeye.cpp's: the count line 120 a session, the soft masks 120, the eye check 30)
    static int lines = 0, maskLines = 0, eyeLines = 0;
    if ((on || passes || shL || shR || nonPhx || elsewhere) && lines < 120)
    {
        ++lines;
        BPVR_LOG("hud per eye (Vulkan, 5 s): %lld HUD passes in %lld frames -- shifted: left %lld / right %lld, the shift off %lld, nothing drawn shifted "
                 "%lld; %lld draws shifted (left %lld / right %lld), %lld left alone (the game's viewport not the whole area / no Phoenix pipeline); "
                 "binds in a HUD pass: %lld not Phoenix, %lld Phoenix with a static viewport / scissor; Phoenix in other frame-sized passes %lld "
                 "(1 frame in 32); command-buffer slots full %lld, taken back %lld; Phoenix pipelines made %lld (static %lld)",
                 passes, framesWindow, shL, shR, off, nothing, dL + dR, dL, dR, left, nonPhx, staticPhx, elsewhere, full, reclaimed, g_phxNoted.load(),
                 g_phxStaticNoted.load());
    }
    if ((mRemap || m0 || mSame || mUnres || mMis || mFault) && maskLines < 120)
    {
        ++maskLines;
        BPVR_LOG("hud per eye (Vulkan, 5 s): soft masks -- %lld blocks remapped, %lld draws with count 0, %lld the same block again, %lld without "
                 "soft-mask constants in set 0; %lld not in mapped memory, %lld found by the ring's own pointer, %lld where the two disagreed (left "
                 "alone), %lld read / write faults; flushes %lld (failed %lld); binding 8 / 9 writes noted %lld",
                 mRemap, m0, mSame, mNone, mUnres, mRing, mMis, mFault, mFl, mFlF, sets);
    }
    if ((eRC || eSC) && eyeLines < 30)
    {
        ++eyeLines;
        BPVR_LOG("hud per eye (Vulkan): AER eye check (5 s): the record-time eye agreed with the frame being drawn (its renderer's pose copy) on %lld of "
                 "%lld sampled HUD passes, with the presented frame's stamp on %lld of %lld frames",
                 eRA, eRC, eSA, eSC);
    }
}

bool Ready() { return g_ready.load(std::memory_order_relaxed); }

bool AerShifting()
{
    if (!g_ready.load(std::memory_order_relaxed) || !settings::VulkanHost())
        return false;
    const unsigned long long last = g_lastShiftTick.load(std::memory_order_relaxed);
    if (!last || GetTickCount64() - last > 500)
        return false; // (the marker fix tied to a real shift: a HUD pass moved in the last 500 ms)
    Shift s;
    GetShift(&s);
    return s.on;
}

void DroneShiftNdc(float out[2])
{
    out[0] = out[1] = 0.0f;
    if (!g_ready.load(std::memory_order_relaxed) || !settings::VulkanHost())
        return;
    Shift s;
    GetShift(&s); // (on demand: the newest frame update's -- the marker update for frame N runs before frame N's HUD pass is recorded)
    if (s.on)
    {
        out[0] = s.droneNdc[0];
        out[1] = s.droneNdc[1];
    }
}

} // namespace bpvr::vkhudeye
