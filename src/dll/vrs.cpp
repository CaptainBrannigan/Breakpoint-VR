#include "vrs.h"

#include "aerconst.h" // (2026-12-20, COLUMN TRIM: the context's pass view)
#include "dxbc.h"
#include "log.h"
#include "scoperender.h" // (SCOPE RENDER, 2026-12-24: our scope view's G-buffer left at full rate)
#include "settings.h"
#include "stereo.h"
#include "taa.h"
#include "vr_runtime.h"

#include <windows.h>
#include <d3d11.h>

#include "dlss.h" // (DLSS / DLAA, 2026-12-18: the render scale)

#include "../../third_party/nvapi/nvapi.h"

#include <atomic>
#include <cmath>
#include <mutex>
#include <vector>

// VARIABLE-RATE SHADING (2026-12-14). NVAPI (third_party/nvapi, MIT) on an NVIDIA GPU that reports
// bVariablePixelRateShadingSupported:
//  - a shading rate surface (DXGI_FORMAT_R8_UINT, one texel per 16 x 16 pixels of the G-buffer) holds a table index per
//    tile: 0 full rate inside kVrsFullPct of the eye's half-size from its centre (an ellipse), 1 = 2x2 out to
//    kVrsHalfPct, 2 = 4x4 beyond. Centre = the image's centre (exact for two views' symmetric frustum; until 2026-12-17 in
//    AER too, where the eye's own axis is ~12% off it on a Quest 3 -- below).
//  - AER: EACH EYE'S OWN AXIS (2026-12-17; wf5 aerImage fix 1 with its check; user: "Steam's foveation cuts in half
//    horizontally"). AER renders each eye's exact off-centre frustum [hl, hr] x [vb, vt], so the image's centre was 15 deg
//    outward and 13 deg down from the eye's axis, and the ellipse -- a fraction of the IMAGE's half-size -- shrank in angle:
//    full rate reached only ~17 deg toward the nose and ~20 deg up (+-37 deg in two views). Now each eye gets its own surface:
//    the centre at its axis (u = -hl / (hr - hl), v = vt / (vt - vb) from the top; Quest 3: 62.1% / 40.4% left, 37.9% / 40.4%
//    right) and the radius in angle -- the scale is the two views' half-size (halfH, halfV = the largest tangents of either
//    eye, as stereo.cpp's centred frustum), so a ring sits at the same angle from the eye's axis as in two views. Picked at
//    each G-buffer bind: the eye the frame being recorded was rendered as (taa.cpp AerRenderEye, the scene renderer's copy of
//    its pose), else the latest frame update's (the frustum stereo.cpp published -- it equals that eye's tangents exactly);
//    neither known: one surface covering both eyes' ellipses. Two views: the old centred surface, bit for bit (2026-12-18:
//    untrimmed; with stereo.cpp's ROW TRIM the centre moves up to their straight-ahead row -- Choose).
//  - the G-buffer pass (3+ colour targets, the first R8G8B8A8_UNORM_SRGB -- rendersize.cpp's test) gets the surface and
//    viewport 0's table (NvAPI_D3D11_RSSetShadingRateResourceView / RSSetViewportsPixelShadingRates); the next target
//    change on that context, FinishCommandList or ClearState takes it off, so lighting, post effects and the HUD always
//    shade at full rate. The scene is recorded on deferred contexts: whether the driver takes these calls there is
//    logged (the return codes per context kind).
//  - ALPHA-TESTED AT FULL RATE (2026-12-18; settings::kVrsFullRateDiscard, on by default; the stereo clarity analysis:
//    two-view, render scale 2.0, the image crawling under head motion, blocky 4x4 stair-steps on alpha-tested ferns in the
//    periphery). Why: coarse shading runs the pixel shader once per 2x2 / 4x4 block, so a shader's discard (alpha test,
//    dissolve dither -- 339 of the 468 saved material G-buffer shaders have one) keeps or drops the WHOLE block: screen-fixed
//    blocks larger than the TAA's 3x3 clamp window, which crawl as the image moves. A mod defect, not the game's. What: every
//    pixel shader made is read (dxbc.cpp: a discard instruction, or depth / coverage written) and flagged in a lock-free
//    table (NoteShader); at each PSSetShader on a context that has the surface on (OnPixelShader, hudeye.cpp's hook), the
//    viewport's variable rate goes off for a flagged shader and back on for the next unflagged one -- the surface and table
//    stay bound (RSSetViewportsPixelShadingRates, enableVariablePixelShadingRate false / true), and NVAPI is called only
//    when that context's wanted state changes. A G-buffer bind starts from the shader already bound (PSGetShader); every
//    end (the next target change, FinishCommandList, ClearState) resets the context's state with the surface. The flag table
//    keeps no references (hundreds of streamed material shaders would be kept alive): every shader made through the hook,
//    and every copy the mod makes past it (nvg.cpp), overwrites its address's entry, so a reused address is re-judged
//    before it can be bound. How verified: the reader over analysis\shaders_all found discard in 432 of 1177 engine pixel
//    shaders and oDepth in 26, exactly what their disassembly shows; live: the 10 s line's flagged count and full / coarse
//    binds (untested in game).

namespace bpvr::vrs {
namespace {

std::mutex g_mutex;
bool g_initTried = false, g_supported = false;
std::atomic<long long> g_onCalls{0}, g_offCalls{0}, g_failed{0};
std::atomic<int> g_onContexts{0};

// (AER: EACH EYE'S OWN AXIS) Where a surface's ellipses sit: image fractions from the left / top, and the image fraction of
// the two views' half-size (the radius' unit).
struct Axis
{
    float cx = 0.5f, cy = 0.5f, sx = 0.5f, sy = 0.5f;
    float cx2 = -1.0f; // >= 0: also an ellipse at this x (both eyes' axes: the eye wasn't known)
    int kind = 0;      // 0 centred (two views), 1 the left eye's axis, 2 the right eye's, 3 both, 4 two views trimmed (ROW TRIM)
};
// (2026-12-20, COLUMN TRIM: kind 5 = two views with columns trimmed, the view not known -- both views' axes)
constexpr const char* kKindNames[6] = {"centred (two views)", "left eye axis", "right eye axis", "both eyes' axes", "two views, trimmed",
                                       "two views, column trim: both views' axes"};
bool SameAxis(const Axis& a, const Axis& b)
{
    return a.cx == b.cx && a.cy == b.cy && a.sx == b.sx && a.sy == b.sy && a.cx2 == b.cx2 && a.kind == b.kind;
}
// The surfaces made (g_mutex): one per target size, axis and rings -- two views use one, AER two (three with the fallback).
struct Surface
{
    unsigned w = 0, h = 0;
    Axis axis;
    float full = -1.0f, half = -1.0f;
    ID3D11Texture2D* tex = nullptr;
    ID3D11NvShadingRateResourceView* view = nullptr;
    unsigned long long lastUse = 0;
};
constexpr int kSurfaces = 6;
Surface g_surf[kSurfaces];
std::atomic<long long> g_aerOn[4] = {}; // G-buffer passes per axis kind (1 left, 2 right, 3 both)
std::atomic<long long> g_aerEyeDiffered{0}; // the recorded frame's eye was not the latest frame update's

// The contexts we turned it on for (a few: the immediate one and the game's deferred ones).
constexpr int kSlots = 64;
std::atomic<ID3D11DeviceContext*> g_ctx[kSlots];
std::atomic<bool> g_ctxOn[kSlots];
// (ALPHA-TESTED AT FULL RATE) The context's viewport rate is off now for a flagged shader (only meaningful while g_ctxOn; only
// the thread recording on that context touches it).
std::atomic<bool> g_ctxFull[kSlots];
std::atomic<unsigned> g_slotGen{0}; // (ALPHA-TESTED AT FULL RATE) moves on whenever a slot is given (SlotCached)

int Slot(ID3D11DeviceContext* c, bool add)
{
    for (int i = 0; i < kSlots; ++i)
        if (g_ctx[i].load(std::memory_order_relaxed) == c)
            return i;
    if (!add)
        return -1;
    for (int i = 0; i < kSlots; ++i)
    {
        ID3D11DeviceContext* empty = nullptr;
        if (g_ctx[i].compare_exchange_strong(empty, c))
        {
            g_slotGen.fetch_add(1, std::memory_order_acq_rel);
            return i;
        }
    }
    return -1;
}

// (ALPHA-TESTED AT FULL RATE) Slot() for every PSSetShader: the last context this thread asked about, cached -- also "no slot"
// (the immediate context's binds would otherwise scan the table each time). A slot once given never changes; a cached "no
// slot" is trusted only while no slot has been added since (g_slotGen, read BEFORE the scan it vouches for), so a context
// another thread just gave a slot is found.
thread_local ID3D11DeviceContext* t_slotCtx = nullptr;
thread_local int t_slot = -1;
thread_local unsigned t_slotGen = 0;
void NoteSlot(ID3D11DeviceContext* c, int s, unsigned gen)
{
    t_slotCtx = c;
    t_slot = s;
    t_slotGen = gen;
}
int SlotCached(ID3D11DeviceContext* c)
{
    const unsigned gen = g_slotGen.load(std::memory_order_acquire);
    if (c == t_slotCtx && (t_slot >= 0 || t_slotGen == gen))
        return t_slot;
    const int s = Slot(c, false);
    NoteSlot(c, s, gen);
    return s;
}

// ---- ALPHA-TESTED AT FULL RATE: the flagged pixel shaders ----
// Open addressing by the shader's address: written under g_flagMutex (the shader-making threads), read lock-free at every bind
// (the value is stored before the key is published). Value 1 = flagged, 0 = an address once flagged, now another shader.
constexpr int kFlagBits = 14, kFlagTable = 1 << kFlagBits;
std::atomic<const void*> g_flagKey[kFlagTable];
std::atomic<unsigned char> g_flagVal[kFlagTable];
std::mutex g_flagMutex;
int g_flagUsed = 0; // (g_flagMutex)
std::atomic<int> g_flagged{0};                                  // addresses flagged now
std::atomic<long long> g_madeDiscard{0}, g_madeDepth{0}, g_madeCoverage{0}, g_madeSeen{0}, g_madeUnread{0};
// (2026-12-18 review) The bind and switch counts per context slot, each slot on its own cache line. Why: one process-wide
// counter took a locked add on a line every recording thread shares at every PSSetShader of a G-buffer pass (two or more
// deferred contexts record at once; ~1,300 G-buffer passes a second). What: only the thread recording on a context writes its
// slot (as g_ctxFull), so a relaxed load + store is enough; the counts only ever grow, and Frame() sums them and keeps the
// previous sums (a read, no exchange racing the writer). How verified: the 10 s line's full / coarse / switch counts.
struct alignas(64) SlotCount
{
    std::atomic<long long> full{0}, coarse{0}, switches{0};
};
SlotCount g_slotCount[kSlots];
void Bump(std::atomic<long long>& n) { n.store(n.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed); }

unsigned FlagHash(const void* p)
{
    return static_cast<unsigned>((static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(p)) * 0x9E3779B97F4A7C15ull) >> (64 - kFlagBits));
}

bool IsFlagged(const void* p)
{
    if (!p || g_flagged.load(std::memory_order_relaxed) == 0)
        return false;
    unsigned h = FlagHash(p);
    for (int i = 0; i < kFlagTable; ++i, h = (h + 1) & (kFlagTable - 1))
    {
        const void* k = g_flagKey[h].load(std::memory_order_acquire);
        if (k == p)
            return g_flagVal[h].load(std::memory_order_relaxed) != 0;
        if (!k)
            return false;
    }
    return false;
}

// (takes g_flagMutex) The entry for p set to flag; an address not in the table is only added when flagged.
void SetFlag(const void* p, bool flag)
{
    std::lock_guard<std::mutex> lock(g_flagMutex);
    unsigned h = FlagHash(p);
    for (int i = 0; i < kFlagTable; ++i, h = (h + 1) & (kFlagTable - 1))
    {
        const void* k = g_flagKey[h].load(std::memory_order_relaxed);
        if (k == p)
        {
            const unsigned char was = g_flagVal[h].exchange(flag ? 1 : 0, std::memory_order_release);
            if (was && !flag)
                g_flagged.fetch_sub(1, std::memory_order_relaxed);
            else if (!was && flag)
                g_flagged.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (!k)
        {
            if (!flag)
                return; // (nothing to forget)
            if (g_flagUsed >= kFlagTable * 3 / 4)
            {
                static bool told = false;
                if (!told)
                {
                    told = true;
                    BPVR_LOG("variable-rate shading: the alpha-tested shader table is full (%d shaders): later ones shade at the surface's rates", g_flagUsed);
                }
                return;
            }
            g_flagVal[h].store(1, std::memory_order_relaxed);
            g_flagKey[h].store(p, std::memory_order_release);
            ++g_flagUsed;
            g_flagged.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
}

bool IsGBuffer(unsigned count, ID3D11RenderTargetView* const* views)
{
    if (count < 3 || !views || !views[0] || !views[1] || !views[2])
        return false;
    // (2026-12-15, review: the last view and its result were two atomics shared by every recording thread -- a race could
    // pair one view with another's result. One word now: the view's address with the result in bit 0 (views are aligned).)
    static std::atomic<uintptr_t> last{0};
    const uintptr_t v = reinterpret_cast<uintptr_t>(views[0]);
    const uintptr_t seen = last.load(std::memory_order_relaxed);
    if ((seen & ~uintptr_t{1}) == v)
        return (seen & 1) != 0;
    D3D11_RENDER_TARGET_VIEW_DESC vd{};
    views[0]->GetDesc(&vd);
    const bool r = vd.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    last.store(v | (r ? 1 : 0), std::memory_order_relaxed);
    return r;
}

// STEREO FRAMES ONLY (2026-12-15, review VRS-1: VRS was put on every G-buffer bind, flat frames too -- menus, the map,
// loading and flat cutscenes, which the user looks at whole on the headset's screen and the desktop window, got 2x2 / 4x4
// shading over their outer ~40%). On only while stereo is running: stereo.cpp publishes the views' frustums at every
// stereo frame update (ViewFrustum: false 250 ms after the last one), so a flat frame finds it false and a context left
// on is turned off at its next target change.
// (2026-12-17, AER: EACH EYE'S OWN AXIS) Choose also picks the axis; false = not a stereo frame (no VRS). (2026-12-18: this is
// ChooseAxis now; Choose below scales it for DLSS's render scale.)
// (2026-12-20, COLUMN TRIM; user: "Trim the right eye's unused columns inside two-view ... build this") c / targetW: the G-buffer's
// context and width -- with columns trimmed the two views render different frusta, so the axis is the bound view's: by its width
// where the views' widths differ (stereo::ViewForWidth), else by the context's last pass constants (aerconst::ContextView), else
// both views' axes on one surface (kind 5).
bool ChooseAxis(Axis* out, ID3D11DeviceContext* c, unsigned targetW)
{
    float fr[4];
    bool aer = false;
    if (!stereo::ViewFrustum(0, fr, &aer))
        return false;
    *out = Axis{};
    if (!aer && stereo::ColumnTrim())
    {
        // COLUMN TRIM (above): each view's straight-ahead column / row and the half-size in its image's fractions -- the half's
        // halfH (the whole half's, so the rings keep their angle as in the untrimmed views) over the view's own span.
        float uv[2][4], fv[2][4];
        bool ok = true;
        for (int v = 0; v < 2 && ok; ++v)
            ok = stereo::ViewRect(v, uv[v], nullptr) && stereo::ViewFrustum(v, fv[v], nullptr) && fv[v][1] - fv[v][0] > 0.1f &&
                 fv[v][3] - fv[v][2] > 0.1f && uv[v][2] - uv[v][0] > 0.1f;
        if (ok)
        {
            Axis a[2];
            for (int v = 0; v < 2; ++v)
            {
                const float hl = fv[v][0], hr = fv[v][1], vb = fv[v][2], vt = fv[v][3];
                const float fullSpan = (hr - hl) / (uv[v][2] - uv[v][0]); // (the whole half's 2 halfH)
                if (hr + hl != 0.0f)
                {
                    a[v].cx = -hl / (hr - hl);
                    a[v].sx = 0.5f * fullSpan / (hr - hl);
                }
                if (vt + vb != 0.0f)
                {
                    a[v].cy = vt / (vt - vb);
                    a[v].sy = -vb / (vt - vb);
                }
                a[v].kind = 4;
            }
            int view = stereo::ViewForWidth(static_cast<float>(targetW));
            if (view < 0)
                view = aerconst::ContextView(c);
            if (view >= 0 && view < 2)
                *out = a[view];
            else
            {
                *out = a[0];
                if (a[1].cx != a[0].cx)
                    out->cx2 = a[1].cx; // (both views' axes: the better rate of the two ellipses; same row)
                out->kind = 5;
            }
            return true;
        }
    }
    if (!aer)
    {
        // TWO VIEWS (2026-12-18, ROW TRIM; stereo.cpp; user: "Trim it next"): both views render [hl, hr] x [vb, vt] =
        // [-halfH, halfH] x [-halfV, vt]; with the top rows trimmed vt < halfV, so straight ahead (tangent 0) is no longer the
        // image's centre but vt / (vt - vb) from the top, and the two views' half-size halfV = -vb is -vb / (vt - vb) of the
        // image's height (the rings keep their angle). Horizontal stays centred (0.5, 0.5). Untrimmed (vt = -vb = halfV) these
        // would be 0.5 / 0.5 exactly; that case keeps Axis{} itself -- the centred surface, bit for bit, as before.
        const float hl = fr[0], hr = fr[1], vb = fr[2], vt = fr[3];
        if (hr - hl > 0.1f && vt - vb > 0.1f && vt + vb != 0.0f)
        {
            out->cy = vt / (vt - vb);
            out->sy = -vb / (vt - vb);
            out->kind = 4;
        }
        return true; // two views: the image's centre (untrimmed), exactly as before
    }
    // (2026-12-23, DRONE AIM AT THE VIEW CENTRE: while the drone / remote camera has the view, stereo.cpp renders AER's eyes CENTRED
    // -- [-halfH, halfH] x [-halfV, halfV], straight ahead at the image's centre, as two views untrimmed: Axis{} itself)
    if (fr[0] + fr[1] == 0.0f && fr[2] + fr[3] == 0.0f)
        return true;
    vr::EyeInfo eyes[2];
    if (!vr::GetEyes(eyes))
        return true; // (no headset tangents: the image's centre, as before)
    float halfH = 0.0f, halfV = 0.0f;
    for (const vr::EyeInfo& e : eyes)
    {
        halfH = std::fmax(halfH, std::fmax(std::fabs(e.tanLeft), std::fabs(e.tanRight)));
        halfV = std::fmax(halfV, std::fmax(std::fabs(e.tanTop), std::fabs(e.tanBottom)));
    }
    if (halfH < 0.2f || halfV < 0.2f)
        return true;
    // The latest frame update's eye: stereo.cpp gives the main view that eye's tangents exactly in AER (hl = tanLeft, hr =
    // tanRight, vb = tanTop, vt = tanBottom); a read torn between two frame updates matches neither.
    int eyeF = -1;
    for (int e = 0; e < 2 && eyeF < 0; ++e)
        if (fr[0] == eyes[e].tanLeft && fr[1] == eyes[e].tanRight && fr[2] == eyes[e].tanTop && fr[3] == eyes[e].tanBottom)
            eyeF = e;
    // The eye the frame being recorded was rendered as (taa.cpp: the scene renderer's copy of its pose): the truth when known.
    const int eyeR = taa::AerRenderEye();
    if (eyeR >= 0 && eyeF >= 0 && eyeR != eyeF)
        g_aerEyeDiffered.fetch_add(1, std::memory_order_relaxed);
    const int eye = eyeR >= 0 ? eyeR : eyeF;
    auto axisOf = [&](int e, float* cx, float* cy, float* sx, float* sy) {
        const float hl = eyes[e].tanLeft, hr = eyes[e].tanRight, vb = eyes[e].tanTop, vt = eyes[e].tanBottom;
        *cx = -hl / (hr - hl);
        *cy = vt / (vt - vb);
        *sx = halfH / (hr - hl);
        *sy = halfV / (vt - vb);
    };
    const float spanH0 = eyes[0].tanRight - eyes[0].tanLeft, spanH1 = eyes[1].tanRight - eyes[1].tanLeft;
    const float spanV0 = eyes[0].tanBottom - eyes[0].tanTop, spanV1 = eyes[1].tanBottom - eyes[1].tanTop;
    if (!(spanH0 > 0.1f && spanH1 > 0.1f && spanV0 > 0.1f && spanV1 > 0.1f))
        return true;
    if (eye >= 0)
    {
        axisOf(eye, &out->cx, &out->cy, &out->sx, &out->sy);
        out->kind = 1 + eye;
    }
    else
    {
        // Neither known: both eyes' ellipses on one surface (the same row on a headset like the Quest 3; the left eye's kept).
        float cy2, sx2, sy2;
        axisOf(0, &out->cx, &out->cy, &out->sx, &out->sy);
        axisOf(1, &out->cx2, &cy2, &sx2, &sy2);
        out->kind = 3;
    }
    return true;
}
// DLSS RENDER SCALE (2026-12-18; dlss.cpp, settings::kDlss's DLSS modes; user: "have another task implementing DLSS, turned off
// by default"). With DLSS proper the engine renders the scene into the TOP-LEFT c-rect of its full-size targets (c =
// dlss::RenderScale(), the factor the scene renders with now; the G-buffer viewport is that rect), so every image fraction above
// -- the centres (cx, cy, cx2) and the half-size (sx, sy) -- is c times as much of the target. Only while DLSS is wanted (2026-12-18
// review: DLSS off leaves VRS exactly as before -- the game's own Temporal Injection, which also moves c, included), and c
// quantised to 1/64 (that dynamic resolution moves c every frame of a ramp; each distinct value is a surface of its own,
// SameAxis). c = 1 (off, DLAA at the eye's size, and whenever the lever doesn't hold) leaves the axis untouched, bit for bit.
bool Choose(Axis* out, ID3D11DeviceContext* ctx, unsigned targetW)
{
    if (!ChooseAxis(out, ctx, targetW))
        return false;
    if (!dlss::Wanted())
        return true;
    const float c = std::floor(dlss::RenderScale() * 64.0f + 0.5f) / 64.0f;
    if (c > 0.0f && c < 1.0f)
    {
        out->cx *= c;
        out->cy *= c;
        out->sx *= c;
        out->sy *= c;
        if (out->cx2 >= 0.0f)
            out->cx2 *= c;
    }
    return true;
}

// (g_mutex held) NVAPI up, the GPU's answer, and a surface for this target size, axis and rings (null = none).
ID3D11NvShadingRateResourceView* Ready(ID3D11DeviceContext* c, ID3D11RenderTargetView* target, const Axis& axis)
{
    ID3D11Device* dev = nullptr;
    c->GetDevice(&dev);
    if (!dev)
        return nullptr;
    if (!g_initTried)
    {
        g_initTried = true;
        const NvAPI_Status st = NvAPI_Initialize();
        NV_D3D1x_GRAPHICS_CAPS caps{};
        const NvAPI_Status cs = st == NVAPI_OK ? NvAPI_D3D1x_GetGraphicsCapabilities(dev, NV_D3D1x_GRAPHICS_CAPS_VER, &caps) : st;
        g_supported = st == NVAPI_OK && cs == NVAPI_OK && caps.bVariablePixelRateShadingSupported;
        BPVR_LOG("variable-rate shading: NvAPI_Initialize %d, capabilities %d, supported %s", static_cast<int>(st), static_cast<int>(cs),
                 g_supported ? "YES" : "no");
    }
    if (!g_supported)
    {
        dev->Release();
        return nullptr;
    }
    ID3D11Resource* res = nullptr;
    target->GetResource(&res);
    D3D11_TEXTURE2D_DESC td{};
    ID3D11Texture2D* rt = nullptr;
    if (res && SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&rt))) && rt)
    {
        rt->GetDesc(&td);
        rt->Release();
    }
    if (res)
        res->Release();
    const float full = std::fmax(5.0f, settings::kVrsFullPct) * 0.01f, half = std::fmax(full * 100.0f + 1.0f, settings::kVrsHalfPct) * 0.01f;
    if (!td.Width || !td.Height)
    {
        dev->Release();
        return nullptr;
    }
    const unsigned long long now = GetTickCount64();
    for (Surface& s : g_surf)
        if (s.view && s.w == td.Width && s.h == td.Height && s.full == full && s.half == half && SameAxis(s.axis, axis))
        {
            s.lastUse = now;
            dev->Release();
            return s.view;
        }
    // A new surface: a free entry, else the one unused the longest (its view released -- as the single surface was at a size
    // or ring change before).
    Surface* slot = nullptr;
    for (Surface& s : g_surf)
        if (!s.view && !s.tex)
        {
            slot = &s;
            break;
        }
    if (!slot)
    {
        slot = &g_surf[0];
        for (Surface& s : g_surf)
            if (s.lastUse < slot->lastUse)
                slot = &s;
    }
    if (slot->view)
        slot->view->Release();
    if (slot->tex)
        slot->tex->Release();
    *slot = Surface{};
    const unsigned tw = (td.Width + NV_VARIABLE_PIXEL_SHADING_TILE_WIDTH - 1) / NV_VARIABLE_PIXEL_SHADING_TILE_WIDTH;
    const unsigned th = (td.Height + NV_VARIABLE_PIXEL_SHADING_TILE_HEIGHT - 1) / NV_VARIABLE_PIXEL_SHADING_TILE_HEIGHT;
    std::vector<unsigned char> rates(static_cast<size_t>(tw) * th);
    unsigned counts[3] = {};
    // (Centred, cx = cy = sx = sy = 0.5: the same float operations as the single centred surface before -- bit for bit.)
    const float cxPx = axis.cx * td.Width, cyPx = axis.cy * td.Height, sxPx = axis.sx * td.Width, syPx = axis.sy * td.Height;
    const float cx2Px = axis.cx2 * td.Width;
    for (unsigned y = 0; y < th; ++y)
        for (unsigned x = 0; x < tw; ++x)
        {
            const float dx = ((x + 0.5f) * NV_VARIABLE_PIXEL_SHADING_TILE_WIDTH - cxPx) / sxPx;
            const float dy = ((y + 0.5f) * NV_VARIABLE_PIXEL_SHADING_TILE_HEIGHT - cyPx) / syPx;
            const float r = std::sqrt(dx * dx + dy * dy);
            unsigned char idx = r < full ? 0 : r < half ? 1 : 2;
            if (axis.cx2 >= 0.0f) // (both eyes' axes: the better rate of the two ellipses)
            {
                const float dx2 = ((x + 0.5f) * NV_VARIABLE_PIXEL_SHADING_TILE_WIDTH - cx2Px) / sxPx;
                const float r2 = std::sqrt(dx2 * dx2 + dy * dy);
                const unsigned char idx2 = r2 < full ? 0 : r2 < half ? 1 : 2;
                if (idx2 < idx)
                    idx = idx2;
            }
            rates[static_cast<size_t>(y) * tw + x] = idx;
            ++counts[idx];
        }
    D3D11_TEXTURE2D_DESC d{};
    d.Width = tw;
    d.Height = th;
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8_UINT;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{rates.data(), tw, 0};
    NvAPI_Status vs = NVAPI_ERROR;
    if (SUCCEEDED(dev->CreateTexture2D(&d, &init, &slot->tex)) && slot->tex)
    {
        NV_D3D11_SHADING_RATE_RESOURCE_VIEW_DESC vd{};
        vd.version = NV_D3D11_SHADING_RATE_RESOURCE_VIEW_DESC_VER;
        vd.Format = DXGI_FORMAT_R8_UINT;
        vd.ViewDimension = NV_SRRV_DIMENSION_TEXTURE2D;
        vd.Texture2D.MipSlice = 0;
        vs = NvAPI_D3D11_CreateShadingRateResourceView(dev, slot->tex, &vd, &slot->view);
    }
    slot->w = td.Width;
    slot->h = td.Height;
    slot->axis = axis;
    slot->full = full;
    slot->half = half;
    slot->lastUse = now;
    static int lines = 0;
    if (lines++ < 60)
    {
        const float total = static_cast<float>(tw * th);
        char centre[64];
        if (axis.cx2 >= 0.0f)
            snprintf(centre, sizeof(centre), "%.1f%% + %.1f%% / %.1f%%", axis.cx * 100.0f, axis.cx2 * 100.0f, axis.cy * 100.0f);
        else
            snprintf(centre, sizeof(centre), "%.1f%% / %.1f%%", axis.cx * 100.0f, axis.cy * 100.0f);
        BPVR_LOG("variable-rate shading: surface for %ux%u (%ux%u tiles), centre %s (%s): full rate %.0f%%, 2x2 %.0f%%, 4x4 %.0f%% of the tiles; view %d",
                 td.Width, td.Height, tw, th, centre, kKindNames[axis.kind >= 0 && axis.kind < 6 ? axis.kind : 0], 100.0f * counts[0] / total,
                 100.0f * counts[1] / total,
                 100.0f * counts[2] / total, static_cast<int>(vs));
    }
    dev->Release();
    if (!slot->view && slot->tex) // (the view failed: nothing to bind; the entry freed for the next try)
    {
        slot->tex->Release();
        slot->tex = nullptr;
    }
    return slot->view;
}

// (ALPHA-TESTED AT FULL RATE) Viewport 0's rates: the surface's table, the variable rate on (coarse) or off (full rate for a
// flagged shader -- the surface stays bound). numViewports 0 = off for every viewport (the surface going off).
NvAPI_Status SetRates(ID3D11DeviceContext* c, bool on, bool coarse)
{
    NV_D3D11_VIEWPORT_SHADING_RATE_DESC vp[1] = {};
    vp[0].enableVariablePixelShadingRate = on && coarse;
    for (int k = 0; k < NV_MAX_PIXEL_SHADING_RATES; ++k)
        vp[0].shadingRateTable[k] = NV_PIXEL_X1_PER_RASTER_PIXEL;
    vp[0].shadingRateTable[1] = NV_PIXEL_X1_PER_2X2_RASTER_PIXELS;
    vp[0].shadingRateTable[2] = NV_PIXEL_X1_PER_4X4_RASTER_PIXELS;
    NV_D3D11_VIEWPORTS_SHADING_RATE_DESC desc{};
    desc.version = NV_D3D11_VIEWPORTS_SHADING_RATE_DESC_VER;
    desc.numViewports = on ? 1 : 0; // (0 = off for every viewport)
    desc.pViewports = vp;
    return NvAPI_D3D11_RSSetViewportsPixelShadingRates(c, &desc);
}

// coarse = false: on, but the variable rate off for now (ALPHA-TESTED AT FULL RATE: a flagged shader is bound).
void Apply(ID3D11DeviceContext* c, ID3D11NvShadingRateResourceView* view, bool on, bool coarse = true)
{
    const NvAPI_Status a = NvAPI_D3D11_RSSetShadingRateResourceView(c, on ? view : nullptr);
    const NvAPI_Status b = SetRates(c, on, coarse);
    if (a != NVAPI_OK || b != NVAPI_OK)
        ++g_failed;
    // The first answers for each kind of context (the scene is recorded on deferred ones).
    static std::atomic<int> logged[2] = {};
    const int kind = c->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED ? 1 : 0;
    if (on && logged[kind].fetch_add(1) < 2)
        BPVR_LOG("variable-rate shading: on for the G-buffer on a%s context: surface %d, rates %d", kind ? " deferred" : "n immediate", static_cast<int>(a),
                 static_cast<int>(b));
}

} // namespace

// RENDER-TIME POSITION PROBE (stereo.cpp): the same G-buffer test, whether or not VRS is on.
bool IsGBufferTargets(unsigned count, ID3D11RenderTargetView* const* views) { return IsGBuffer(count, views); }

void OnSetTargets(ID3D11DeviceContext* c, unsigned count, ID3D11RenderTargetView* const* views)
{
    if (!c || (!settings::kVrs && g_onContexts.load(std::memory_order_relaxed) == 0))
        return;
    Axis axis;
    // (2026-12-20, COLUMN TRIM: the G-buffer's width names the view where the views' widths differ -- read only while it is on)
    bool gbufferTargets = settings::kVrs && IsGBuffer(count, views);
    // SCOPE RENDER (2026-12-24; scoperender.h): our scope view's G-buffer (square, at most 1024 -- no eye's is) keeps full rate: the
    // eye's rings would coarsen the optic's picture toward its edge. Only while the scope output is live (one GetDesc per G-buffer bind).
    if (gbufferTargets && scoperender::LiveSize() > 0)
    {
        ID3D11Resource* res = nullptr;
        views[0]->GetResource(&res);
        ID3D11Texture2D* rt = nullptr;
        if (res && SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&rt))) && rt)
        {
            D3D11_TEXTURE2D_DESC td{};
            rt->GetDesc(&td);
            if (td.Width == td.Height && td.Width <= 1024)
                gbufferTargets = false;
            rt->Release();
        }
        if (res)
            res->Release();
    }
    unsigned targetW = 0;
    if (gbufferTargets && stereo::ColumnTrim())
    {
        ID3D11Resource* res = nullptr;
        views[0]->GetResource(&res);
        ID3D11Texture2D* rt = nullptr;
        if (res && SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&rt))) && rt)
        {
            D3D11_TEXTURE2D_DESC td{};
            rt->GetDesc(&td);
            targetW = td.Width;
            rt->Release();
        }
        if (res)
            res->Release();
    }
    const bool gbuffer = gbufferTargets && Choose(&axis, c, targetW); // (STEREO FRAMES ONLY: Choose is false without stereo)
    if (!gbuffer && g_onContexts.load(std::memory_order_relaxed) == 0)
        return; // (nothing to turn off: no context lookup)
    const unsigned gen = g_slotGen.load(std::memory_order_acquire);
    const int slot = Slot(c, gbuffer);
    if (slot >= 0)
        NoteSlot(c, slot, gen); // (ALPHA-TESTED AT FULL RATE: this thread's cached slot for c, fresh)
    if (gbuffer)
    {
        // ALPHA-TESTED AT FULL RATE: the pass may start with a flagged shader already bound (set before the targets).
        bool full = false;
        if (slot >= 0 && settings::kVrsFullRateDiscard)
        {
            ID3D11PixelShader* cur = nullptr;
            c->PSGetShader(&cur, nullptr, nullptr);
            if (cur)
            {
                full = IsFlagged(cur);
                cur->Release();
            }
        }
        std::lock_guard<std::mutex> lock(g_mutex);
        ID3D11NvShadingRateResourceView* view = Ready(c, views[0], axis);
        if (!view)
            return;
        Apply(c, view, true, !full);
        ++g_onCalls;
        if (axis.kind > 0 && axis.kind < 4) // (AER's kinds; 4 = two views trimmed isn't counted there)
            g_aerOn[axis.kind].fetch_add(1, std::memory_order_relaxed);
        if (slot >= 0)
        {
            g_ctxFull[slot].store(full, std::memory_order_relaxed);
            if (!g_ctxOn[slot].exchange(true))
                ++g_onContexts;
        }
        return;
    }
    if (slot >= 0 && g_ctxOn[slot].exchange(false))
    {
        --g_onContexts;
        g_ctxFull[slot].store(false, std::memory_order_relaxed);
        std::lock_guard<std::mutex> lock(g_mutex);
        Apply(c, nullptr, false);
        ++g_offCalls;
    }
}

void OnEndOfList(ID3D11DeviceContext* c)
{
    if (!c || g_onContexts.load(std::memory_order_relaxed) == 0)
        return;
    const int slot = Slot(c, false);
    if (slot >= 0 && g_ctxOn[slot].exchange(false))
    {
        --g_onContexts;
        g_ctxFull[slot].store(false, std::memory_order_relaxed);
        std::lock_guard<std::mutex> lock(g_mutex);
        Apply(c, nullptr, false);
        ++g_offCalls;
    }
}

// ALPHA-TESTED AT FULL RATE (above): the shader-making threads.
void NoteShader(const void* code, size_t size, ID3D11PixelShader* ps)
{
    if (!ps)
        return;
    const dxbc::PsFeatures f = dxbc::ReadPsFeatures(code, size);
    g_madeSeen.fetch_add(1, std::memory_order_relaxed);
    if (!f.parsed)
        g_madeUnread.fetch_add(1, std::memory_order_relaxed); // (can't tell: left at the surface's rates)
    if (f.discard)
        g_madeDiscard.fetch_add(1, std::memory_order_relaxed);
    if (f.depthOut)
        g_madeDepth.fetch_add(1, std::memory_order_relaxed);
    if (f.coverageOut)
        g_madeCoverage.fetch_add(1, std::memory_order_relaxed);
    SetFlag(ps, f.parsed && (f.discard || f.depthOut || f.coverageOut));
}

// ALPHA-TESTED AT FULL RATE: every PSSetShader, the recording thread of c.
void OnPixelShader(ID3D11DeviceContext* c, ID3D11PixelShader* ps)
{
    if (!c || g_onContexts.load(std::memory_order_relaxed) == 0)
        return;
    const int slot = SlotCached(c);
    if (slot < 0 || !g_ctxOn[slot].load(std::memory_order_relaxed))
        return;
    // (2026-12-18 review) The setting off and nothing to undo: no counting either (the on / off fps comparison then measures
    // the whole feature). A context left at full rate when it went off is put back to coarse by its next bind.
    if (!settings::kVrsFullRateDiscard && !g_ctxFull[slot].load(std::memory_order_relaxed))
        return;
    const bool full = settings::kVrsFullRateDiscard && IsFlagged(ps);
    SlotCount& count = g_slotCount[slot];
    Bump(full ? count.full : count.coarse);
    if (g_ctxFull[slot].load(std::memory_order_relaxed) == full)
        return; // (the wanted state already: no NVAPI call)
    g_ctxFull[slot].store(full, std::memory_order_relaxed);
    NvAPI_Status st;
    {
        std::lock_guard<std::mutex> lock(g_mutex); // (every NVAPI call of this file is under it, as before)
        st = SetRates(c, true, !full);
    }
    if (st != NVAPI_OK)
        ++g_failed;
    Bump(count.switches);
}

void Frame()
{
    static unsigned long long next = 0;
    const unsigned long long now = GetTickCount64();
    if (now < next)
        return;
    next = now + 10000;
    static long long lastOn = 0, lastOff = 0, lastFailed = 0;
    const long long on = g_onCalls.load(), off = g_offCalls.load(), failed = g_failed.load();
    if (settings::kVrs || on != lastOn)
    {
        if (!g_initTried)
            snprintf(settings::gVrsNote, sizeof(settings::gVrsNote), "waiting for the scene");
        else if (!g_supported)
            snprintf(settings::gVrsNote, sizeof(settings::gVrsNote), "not supported on this GPU / driver");
        else
            snprintf(settings::gVrsNote, sizeof(settings::gVrsNote), "%lld G-buffer passes in 10 s%s; AER: each eye's own axis", on - lastOn,
                     failed != lastFailed ? ", some FAILED" : "");
        // (AER: EACH EYE'S OWN AXIS) which surfaces the G-buffer passes got in AER.
        const long long left = g_aerOn[1].exchange(0), right = g_aerOn[2].exchange(0), both = g_aerOn[3].exchange(0), differed = g_aerEyeDiffered.exchange(0);
        char aerText[200] = "";
        if (left || right || both)
            snprintf(aerText, sizeof(aerText), " (AER: left eye axis %lld, right %lld, both eyes' axes %lld; the recorded frame's eye differed from the latest "
                     "frame update's in %lld)", left, right, both, differed);
        // (ALPHA-TESTED AT FULL RATE) the flagged shaders and what the G-buffer binds got.
        long long sumFull = 0, sumCoarse = 0, sumSwitches = 0;
        for (const SlotCount& n : g_slotCount)
        {
            sumFull += n.full.load(std::memory_order_relaxed);
            sumCoarse += n.coarse.load(std::memory_order_relaxed);
            sumSwitches += n.switches.load(std::memory_order_relaxed);
        }
        static long long lastFull = 0, lastCoarse = 0, lastSwitches = 0;
        const long long switches = sumSwitches - lastSwitches, full = sumFull - lastFull, coarse = sumCoarse - lastCoarse;
        lastFull = sumFull;
        lastCoarse = sumCoarse;
        lastSwitches = sumSwitches;
        char fullText[300];
        snprintf(fullText, sizeof(fullText),
                 "; alpha-tested at full rate %s: %d flagged pixel shaders known (of %lld made: discard %lld, depth out %lld, coverage out %lld, "
                 "unreadable %lld), %lld rate switches, pixel shader binds at full rate %lld / coarse %lld",
                 settings::kVrsFullRateDiscard ? "ON" : "off", g_flagged.load(), g_madeSeen.load(), g_madeDiscard.load(), g_madeDepth.load(),
                 g_madeCoverage.load(), g_madeUnread.load(), switches, full, coarse);
        BPVR_LOG("variable-rate shading (10 s): on for %lld G-buffer passes%s, off %lld times, %lld calls failed%s", on - lastOn, aerText, off - lastOff,
                 failed - lastFailed, fullText);
        if (!settings::kVrsFullRateDiscard)
            snprintf(settings::gVrsDiscardNote, sizeof(settings::gVrsDiscardNote), "off: foliage shaded in 2x2 / 4x4 blocks");
        else if (full + coarse > 0)
            snprintf(settings::gVrsDiscardNote, sizeof(settings::gVrsDiscardNote), "%d shaders; %.0f%% of scene binds full rate", g_flagged.load(),
                     100.0 * static_cast<double>(full) / static_cast<double>(full + coarse));
        else
            snprintf(settings::gVrsDiscardNote, sizeof(settings::gVrsDiscardNote), "%d alpha-tested shaders known", g_flagged.load());
    }
    lastOn = on;
    lastOff = off;
    lastFailed = failed;
}

} // namespace bpvr::vrs
