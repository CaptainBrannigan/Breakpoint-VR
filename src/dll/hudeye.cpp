#include "hudeye.h"
#include "aerconst.h"
#include "culltrace.h"
#include "game.h"
#include "glass.h" // (GLASS NEAR THE EYE, 2026-12-24: the glass copy bound around a draw)
#include "thermalown.h" // (THERMAL: COOL YOUR OWN BODY, 2026-12-24: the heat copy bound around a draw, through GlassBefore)
#include "nvgcut.h"
#include "scoperender.h" // (2026-12-25: our scope view's lighting pass drawn whole -- full night vision in the optic)
#include "vrs.h"
#include "nvg.h"
#include "rendersize.h"

#include "log.h"
#include "settings.h"
#include "stereo.h"
#include "taa.h"
#include "vr_runtime.h"
#include "vr_input.h"

#include "../../third_party/minhook/include/MinHook.h"

#include <windows.h>
#include <d3d11.h>
#include <d3d11_1.h> // (SOFT MASKS PER EYE, 2026-12-23: the game's cb9 bind read / put back with its range)
#include <dxgi1_4.h>

#include "shaders/bokeh_copy_ps.h" // g_bokehCopyPs (fxc /Fh, shaders/build_bokeh_copy.cmd; after the Windows types)
#include "dlss.h"                  // (DLSS / DLAA, 2026-12-18: the own-work guard, the game's draws, its TAA draw, the list boundaries)
#include "fs.h"                    // (FRAME SYNTHESIS, 2026-12-19: the depth capture at the game's TAA draw)
#include "prof.h"                  // (GPU TIME PER VIEW, 2026-12-19: each list's view / output / target tags, a timestamp per executed list)
#include "hudcap.h"                // (GAME HUD SCREENS, 2026-12-23: the HUD's draws repeated into the mod's own texture)
#include "phoenixcensus.h"         // (PHOENIX HUD CENSUS, 2026-12-23: the HUD draws' state logged for 3 frames after the button)

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <map>
#include <set>
#include <unordered_set>
#include <thread>
#include <tuple>
#include <vector>

// HUD PER EYE (hudeye.h). Live 21:37 (first version, user: in AER "affects the eye views as well as the hud, but the hud is
// centered"): the back buffer gets ONE draw per eye half -- a 6-vertex quad (vs 00000268FE07C3B8, ps 00000268FC16D178) that
// composites the finished frame -- so the HUD is drawn into a texture of its own first and that quad lays scene and HUD
// down together; shifting it moved the whole view. Now:
//  - the UI TARGET is found from the composite: of the textures its pixel shader reads (t0..t7), the one that was a
//    render target for the most draws that frame (at least 4, not only full-screen passes) -- logged with the table;
//  - only draws into the UI target are moved (viewport + scissor), never the back buffer. A UI-target viewport of half
//    its width is that half's eye; a full-width one takes the frame's eye (alternating eye) and is left alone with two
//    views (one UI target can't tell the eyes apart there) -- except with the ROW TRIM (2026-12-18, below: kShared), where
//    every such draw gets the same vertical move in both views.
// The dump (bpvr_hud_draws.txt) lists every draw of one frame with its target, plus the composite's textures.

namespace bpvr::hudeye {
namespace {

using VSSetShaderFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11VertexShader*, ID3D11ClassInstance* const*, UINT);
using PSSetShaderFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11PixelShader*, ID3D11ClassInstance* const*, UINT);
using PSSetSrvFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11ShaderResourceView* const*);
using DrawIndexedFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, INT);
using DrawFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT);
using DrawIndexedInstancedFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT);
using DrawInstancedFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, UINT);
// (2026-12-11, GLASS HUNT: AnvilNext draws most of the world GPU-driven -- the indirect draws, optional hooks.)
using DrawIndexedInstancedIndirectFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Buffer*, UINT);
using DrawInstancedIndirectFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Buffer*, UINT);
struct IndirectOriginals
{
    DrawIndexedInstancedIndirectFn dii = nullptr;
    DrawInstancedIndirectFn di = nullptr;
};
IndirectOriginals g_origIndirect[2];
using RSSetViewportsFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, const D3D11_VIEWPORT*);
using RSSetScissorRectsFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, const D3D11_RECT*);
using ClearStateFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*);
using FinishCommandListFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, BOOL, ID3D11CommandList**);
using ExecuteCommandListFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11CommandList*, BOOL);
using OMSetRTsAndUAVsFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*, UINT,
                                                  UINT, ID3D11UnorderedAccessView* const*, const UINT*);

// One set of originals per kind of context code (immediate, deferred).
struct Originals
{
    VSSetShaderFn vs = nullptr;
    PSSetShaderFn ps = nullptr;
    PSSetSrvFn psSrv = nullptr;
    DrawIndexedFn drawIndexed = nullptr;
    DrawFn draw = nullptr;
    DrawIndexedInstancedFn drawIndexedInstanced = nullptr;
    DrawInstancedFn drawInstanced = nullptr;
    RSSetViewportsFn viewports = nullptr;
    RSSetScissorRectsFn scissors = nullptr;
    ClearStateFn clearState = nullptr;
    FinishCommandListFn finish = nullptr;
    ExecuteCommandListFn execute = nullptr;
    OMSetRTsAndUAVsFn rtsUavs = nullptr;
};
Originals g_orig[2];
// (GLASS NEAR THE EYE, 2026-12-24 review) each kind's PSSetShader code -- vtable slot 9 as HookAll<K> saw it, hooked or shared.
// The hooks are inline (MinHook), so a context's vtable keeps the D3D code addresses: PsOrigOf matches a context to its kind.
void* g_psCode[2] = {};
constexpr int kHooks = 13;

constexpr int kSrvs = 8;

// Per context: what is bound (only what the rule needs).
struct Ctx
{
    std::atomic<ID3D11DeviceContext*> key{nullptr};
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11Resource* rtRes = nullptr; // compared by pointer only (no reference held)
    // (rtRes1, the second render target, REMOVED 2026-12-15, review HE-3: written on every bind, never read)
    bool rtLayer = false; // (RETICLE LAYER: a bound render target is the layer -- checked on the view itself, not the cache)
    bool onBack = false;
    unsigned rtW = 0, rtH = 0, rtFmt = 0;
    UINT nvp = 0;
    D3D11_VIEWPORT vp[2] = {};
    UINT nsc = 0;
    D3D11_RECT sc[2] = {};
    void* vs = nullptr;
    void* ps = nullptr;
    ID3D11ShaderResourceView* srv[kSrvs] = {};
    int applied = 0; // 0 the game's viewport, 1 / 2 shifted for the left / right eye, 3 the two views' shared shift (ROW TRIM)
    float appliedDx = 0.0f, appliedDy = 0.0f;
    float appliedW = 0.0f; // (2026-12-20, COLUMN TRIM: the viewport width given, 0 = the game's)
    // SOFT MASKS PER EYE (2026-12-23; softmask below): the Phoenix soft-mask constants written on this context since its list began
    // (cb8's SoftMaskCount, cb9's 32 rows; maskGen = softmask::g_gen when written), our own cb9 copy (made once, kept for the
    // session) and, while it is bound for one draw, the game's cb9 binding (referenced) to put back.
    bool mask8Ok = false, mask9Ok = false;
    unsigned mask8Gen = 0, mask9Gen = 0;
    unsigned maskCount = 0;
    float mask9[128] = {};
    ID3D11Buffer* maskOwn = nullptr;
    bool maskOwnFailed = false;
    bool maskBound = false;
    ID3D11Buffer* maskGame = nullptr;
    ID3D11DeviceContext1* maskC1 = nullptr;
    UINT maskFirst = 0, maskNum = 0;
};
constexpr int kCtxSlots = 96;
Ctx g_ctx[kCtxSlots];

// This frame's shift, from Present: per eye, as a fraction of the eye's width / height (+ = right / down).
// (ROW TRIM, 2026-12-18) g_fracX[kShared]: the two views' shared UI target's horizontal term (the HUD offset X only -- one
// target for both eyes, no IPD term); the vertical term is g_fracY as for the eyes.
constexpr int kShared = 2;
std::atomic<bool> g_on{false};
std::atomic<float> g_fracX[3] = {}, g_fracY{0.0f};
// (2026-12-24, TRUE AIM: the drone's part of the per-eye shift in NDC, x right / y up -- 0 outside the drone; DroneShiftNdc)
std::atomic<float> g_droneNdc[2] = {};
std::atomic<int> g_aerEye{-1}; // alternating eye: the eye the frame being drawn renders (-1: two views, each half its eye)
// AER NVG EYE (2026-12-23, user: "In AER the eye that has an nvg lens turned off is receiving the nvg effect"): the same eye for the
// NVG lens cut / NV-through-the-lenses split, but NOT gated on the HUD shift being on (g_aerEye is -1 whenever "HUD placed per eye"
// is off or the in-game HUD is down -- then the lens circle's eye fell back to the GPU clear count, which in AER (one clear a frame,
// K 1) always picks the LEFT eye's lens).
std::atomic<int> g_nvAerEye{-1};
// FRAME-SEQUENTIAL (2026-12-19; stereo.cpp SetupFrameSeqLocked): the frame's one eye fills the whole back buffer -- no half-width
// UI draw is an eye's then (UiEye); the full-width rule gives the frame's eye.
std::atomic<bool> g_fullFrame{false};
std::atomic<ID3D11Resource*> g_back{nullptr};
std::atomic<unsigned> g_backW{0}, g_backH{0};
// ROW TRIM (2026-12-18, user: "Trim it next"; stereo.cpp's row trim). With two views each view now renders only the rows its
// eye shows: its rect is {x, k/H, 0.5, (H-k)/H} of the output, its frustum vb..vt with vt cut down to row k's tangent
// (stereo::ViewFrustum), and the engine should size the view's targets (the UI target and the final image included) to H-k
// rows (its size-keyed target pool; UiEye also takes an eye-height target with the view's rows as its viewport, in case it
// keeps the old size). The game lays its UI out in that shorter rect and centres it there: the HUD, menus kept in stereo and
// subtitles about 13 deg low (k/2 rows; Quest 3 at 4320: k ~694). g_twoViewShift (set at Present): every draw into the shared
// UI target that covers it is moved up by fy = 0.5 (vb + vt) / (vt - vb) of its height (= -k / (2 (H-k)): -k/2 rows, rounded
// as the game rounds its layout) plus the HUD offsets, in both views alike. Not gated on "HUD placed per eye" or on the in-game
// HUD being up: a correctness term (subtitles, menus kept in stereo, the HUD with per-eye placement off). g_trimH: the rows an
// eye's view renders (0 = no trim) -- the eye-sized checks below take it as an eye image's height next to the back buffer's.
std::atomic<bool> g_twoViewShift{false};
std::atomic<unsigned> g_trimH{0};
// (2026-12-18, the row-trim review) The UI target the shared shift last moved a draw in (BeforeDraw), cleared when the trimmed
// height changes and when the target's draws are found not to fit -- TwoViewShifting (aermark's marker correction) says yes
// only for a target that is really being shifted: never for a stale one kept across a trim switch (the engine makes new
// targets at the new size) or one whose draws don't fit, where the HUD isn't lifted and the markers must not be lowered.
std::atomic<ID3D11Resource*> g_sharedShiftRes{nullptr};
// Known limit (2026-12-18, the review; live check pending): Phoenix's stretched full-rect entries (layout modes 0 / 4, e.g. the
// reader's #59) are laid out over the whole trimmed rect and moved up with the rest, so they leave the bottom k/2 rows of the
// UI target uncovered; the draw can't be told from a centred one here (same viewport, no vertex data read). If one is a
// full-screen overlay (a fade, a damage tint) its bottom edge shows ~50 deg down -- then those draws need their own handling.
// An eye image's height: the back buffer's, or with the row trim the rows the view renders.
bool EyeTall(unsigned h, unsigned bh)
{
    if (h == bh)
        return true;
    const unsigned t = g_trimH.load(std::memory_order_relaxed);
    return t && h == t;
}
// COLUMN TRIM (2026-12-20; stereo.cpp; user: "Trim the right eye's unused columns inside two-view ... build this"). A column-trimmed
// view renders only the columns its eye shows: its rect is x0 .. x0 + Wv of its half (stereo::ViewRect), and its targets -- the UI
// target and the final image included -- are Wv wide (the size-keyed pool; "Right eye": the two views now have DIFFERENT sizes,
// so different targets). The HUD's layout comes from the Phoenix manager's screen rect, set once a frame from the MAIN view's
// pixel size (Wm = the left view's width; GRB.exe+B16880, the row trim's notes), centred there, and each view's UI pass draws it
// into its own UI target with the whole target as the viewport (NDC over the viewport). So, per view, the HUD is drawn over a
// viewport Wm wide whose centre is the half's centre (straight ahead, tangent 0 -- where it was before any trim): TopLeftX +=
// W/4 - x0 - Wm/2 and Width = Wm. "Right eye": the left view unchanged (x0 0, Wv = Wm = W/2), the right view's viewport starts
// x0 columns left of its target (a negative TopLeftX: legal, D3D11 clips) -- exactly the pixels it drew before the trim. "Both
// eyes" on a symmetric headset: Wv = Wm, so only the move -- the layout's centre back to the half's centre: +c/2 columns in the
// left view, -c/2 in the right (c the columns each left out). Which view a draw is for: the viewport / target width where the views' widths differ,
// else the context's last pass constants (aerconst::ContextView); unknown -> no horizontal term (counted). Untrimmed: nothing
// here runs (bit for bit as before). g_colX0 / g_colW: per view; g_colWm the main view's width; g_colHalfW the half's.
std::atomic<bool> g_colShift{false};
std::atomic<int> g_colX0[2] = {}, g_colW[2] = {};
std::atomic<int> g_colWm{0}, g_colHalfW{0};
std::atomic<long long> g_colNoView{0}, g_colShifted[2] = {}; // (5 s counts)
// An eye image's width: half the back buffer's, or a column-trimmed view's own width.
bool EyeWide(unsigned w, unsigned bw)
{
    if (w * 2 == bw)
        return true;
    if (!g_colShift.load(std::memory_order_relaxed))
        return false;
    return (w == static_cast<unsigned>(g_colW[0].load(std::memory_order_relaxed))) || (w == static_cast<unsigned>(g_colW[1].load(std::memory_order_relaxed)));
}
// The textures the HUD is drawn into: the finished scene image, a pair the game swaps every frame (both found from the
// back-buffer composite). The scene itself lands there as a non-indexed full-screen draw; the HUD draws are all indexed.
std::atomic<ID3D11Resource*> g_uiTarget{nullptr}, g_uiTarget2{nullptr};
// (2026-12-20, COLUMN TRIM) "Right eye": the two views have different sizes, so each has UI textures of its own -- two more picks
// of the same search (Analyse), only while the column trim is on (cleared with the others and at every trim change).
std::atomic<ID3D11Resource*> g_uiTarget3{nullptr}, g_uiTarget4{nullptr};
// STANDBY UI TARGET (2026-12-26; user: "Still having lots of hud issues, nvg's down causes it the most often"). Log 2026-12-26
// 16:15-19:24: every night vision toggle (and some menus) moves the game's HUD between two textures (025B061BFAE0 <->
// 025BBA267920, back and forth all session); the old one still took the scene lay-in (~770 non-indexed draws in 5 s) while the
// HUD's indexed draws went to the other, unknown one -- drawn unshifted in both eyes until the 5 s "nothing shifted" check
// looked again (each toggle 5-10 s of a doubled HUD). The pick a new search replaces (same render targets) is kept here, never
// shifted; its indexed draws at the size it had are counted, and with 3 frames in a row of the HUD's indexed draws going there
// and none into the current one, Present swaps the two (the game swapping back is caught the same way).
std::atomic<ID3D11Resource*> g_uiStandby{nullptr};
std::atomic<unsigned> g_uiStandbyW{0}, g_uiStandbyH{0}, g_uiW{0}, g_uiH{0};
std::atomic<unsigned> g_idxStandby{0}, g_idxCurrent{0}; // indexed draws this frame (Present reads and clears)
bool IsUiTarget(const ID3D11Resource* r)
{
    return r && (r == g_uiTarget.load(std::memory_order_relaxed) || r == g_uiTarget2.load(std::memory_order_relaxed) ||
                 r == g_uiTarget3.load(std::memory_order_relaxed) || r == g_uiTarget4.load(std::memory_order_relaxed));
}
std::atomic<bool> g_hudInGame{false};
bool g_ready = false; // every hook in place (else the shift never turns on)

// RTV -> its resource, size, format (a few recent ones; a view is created once and bound many times)
struct RtvInfo
{
    std::atomic<ID3D11RenderTargetView*> rtv{nullptr};
    ID3D11Resource* res = nullptr;
    unsigned w = 0, h = 0, fmt = 0;
};
constexpr int kRtvSlots = 128;
RtvInfo g_rtvs[kRtvSlots];
std::atomic<unsigned> g_rtvNext{0};

// DUMP
struct Rec
{
    unsigned seq;
    int slot;
    char kind; // 'I' DrawIndexed, 'D' Draw, 'i' DrawIndexedInstanced, 'd' DrawInstanced
    unsigned a0, a1, a2;
    float x, y, w, h;
    void* vs;
    void* ps;
    ID3D11Resource* rtRes;
    unsigned rtW, rtH, rtFmt;
    bool onBack;
    int shifted; // 0 no, 1 / 2 eye, 3 the two views' shared shift (ROW TRIM)
    int nsc;
    ID3D11Resource* srvRes[kSrvs]; // back-buffer draws only (the composite's textures)
    unsigned srvW[kSrvs], srvH[kSrvs], srvFmt[kSrvs];
};
constexpr unsigned kRecMax = 20000;
std::vector<Rec> g_rec(kRecMax);
std::atomic<unsigned> g_recCount{0};
std::atomic<bool> g_dumping{false};
std::atomic<unsigned> g_seq{0};

// Counters for the 5 s log.
std::atomic<long long> g_shifted{0}, g_skippedFull{0}, g_uiDraws{0}, g_uiNoEye{0};
std::atomic<long long> g_shiftedShared{0}; // (ROW TRIM: the draws given the two views' shared shift)
// AER HUD (2026-12-17; wf5 aerHud F3-F5 with its check). Per eye: the HUD draws shifted (F4: one eye's UI target unknown shows as
// 0 against the other's count); the non-indexed HUD layers shifted (F3); the frame-callback eye against Present's prediction on
// the UI draws (F5, a log-only check).
std::atomic<long long> g_shiftedEye[2] = {}, g_shiftedNonIdx{0}, g_eyeChecked{0}, g_eyeAgreed{0};
// (2026-12-17 review, F5) and against taa::AerRenderEye() -- the eye of the frame being DRAWN (the scene renderer's pose copy,
// the TAA's and VRS's own test); the frame callback's eye can already be the next frame's when the UI draws come. Sampled on
// every 8th UI draw (it reads game memory and takes taa.cpp's lock).
std::atomic<long long> g_eyeRenderChecked{0}, g_eyeRenderAgreed{0};
// F3: the scene's lay-in pixel shader(s) -- the non-indexed full-screen draws into the UI target in a frame recorded with no
// reticle layer up and no conversation / cutscene (Analyse). In AER the only non-indexed draws into the UI target left alone.
constexpr int kLayInMax = 8;
std::atomic<void*> g_layInPs[kLayInMax] = {};
std::atomic<int> g_layInCount{0};
bool IsLearntLayIn(const void* ps)
{
    if (!ps)
        return false;
    const int learnt = std::min(g_layInCount.load(std::memory_order_acquire), kLayInMax);
    for (int k = 0; k < learnt; ++k)
        if (g_layInPs[k].load(std::memory_order_relaxed) == ps)
            return true;
    return false;
}
// (2026-12-17 review, F3) THE LAY-IN'S SOURCES: the t0 of the learnt lay-in draws -- the scene's final post output laid into the
// UI target -- noted from quiet frames (no reticle layer composited in 3 s, LT not held; Analyse and NoteComposite), as
// identities only (never dereferenced). reticlelayer::NoteComposite refuses to take one for a reticle layer (a full-size RGBA8
// post output composited while LT was held was registered as one, and F3 then shifted the whole laid-in scene with the HUD),
// and NonIndexedHudLayer never shifts a draw reading one. Cleared at an RTV flush (the game re-makes its targets then).
constexpr int kLayInSrcMax = 4;
std::atomic<ID3D11Resource*> g_layInSrc[kLayInSrcMax] = {};
std::atomic<unsigned long long> g_layInSrcTick[kLayInSrcMax] = {};
bool IsLayInSource(const ID3D11Resource* r)
{
    if (r)
        for (int k = 0; k < kLayInSrcMax; ++k)
            if (g_layInSrc[k].load(std::memory_order_relaxed) == r)
                return true;
    return false;
}
void NoteLayInSource(ID3D11Resource* r)
{
    if (!r)
        return;
    const unsigned long long now = GetTickCount64();
    int slot = 0;
    unsigned long long oldest = ~0ull;
    for (int k = 0; k < kLayInSrcMax; ++k)
    {
        if (g_layInSrc[k].load(std::memory_order_relaxed) == r)
        {
            g_layInSrcTick[k].store(now, std::memory_order_relaxed);
            return;
        }
        const unsigned long long tk = g_layInSrc[k].load(std::memory_order_relaxed) ? g_layInSrcTick[k].load(std::memory_order_relaxed) : 0;
        if (tk < oldest)
        {
            oldest = tk;
            slot = k;
        }
    }
    g_layInSrc[slot].store(r, std::memory_order_relaxed);
    g_layInSrcTick[slot].store(now, std::memory_order_relaxed);
    static std::atomic<int> logs{0};
    if (logs.fetch_add(1, std::memory_order_relaxed) < 12)
        BPVR_LOG("hud per eye: scene lay-in source %d: %p -- never taken for a reticle layer, never shifted in AER", slot, static_cast<void*>(r));
}
// F4: the render-target generation (FlushRtvCache moves it on: the game re-creates its targets when stereo / AER flips) and
// the one the UI target was picked in -- a previous pick is kept as the second target only within the same generation.
std::atomic<unsigned> g_rtGen{0};
unsigned g_uiTargetGen = ~0u; // (Present thread only: Analyse)

Ctx& Get(ID3D11DeviceContext* c)
{
    for (int i = 0; i < kCtxSlots; ++i)
        if (g_ctx[i].key.load(std::memory_order_relaxed) == c)
            return g_ctx[i];
    for (int i = 0; i < kCtxSlots; ++i)
    {
        ID3D11DeviceContext* expected = nullptr;
        if (g_ctx[i].key.compare_exchange_strong(expected, c))
            return g_ctx[i];
        if (expected == c)
            return g_ctx[i];
    }
    static Ctx overflow; // more contexts than slots: shared; its target is never trusted
    overflow.rtRes = nullptr;
    return overflow;
}

int SlotOf(const Ctx& s)
{
    const ptrdiff_t i = &s - g_ctx;
    return i >= 0 && i < kCtxSlots ? static_cast<int>(i) : -1;
}

void TexInfo(ID3D11Resource* res, unsigned* w, unsigned* h, unsigned* fmt)
{
    *w = *h = *fmt = 0;
    ID3D11Texture2D* tex = nullptr;
    if (res && SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex))) && tex)
    {
        D3D11_TEXTURE2D_DESC d{};
        tex->GetDesc(&d);
        *w = d.Width;
        *h = d.Height;
        *fmt = d.Format;
        tex->Release();
    }
}

void Classify(Ctx& s, ID3D11RenderTargetView* v)
{
    s.rtRes = nullptr;
    s.rtW = s.rtH = s.rtFmt = 0;
    if (!v)
        return;
    for (int i = 0; i < kRtvSlots; ++i)
        if (g_rtvs[i].rtv.load(std::memory_order_acquire) == v)
        {
            s.rtRes = g_rtvs[i].res;
            s.rtW = g_rtvs[i].w;
            s.rtH = g_rtvs[i].h;
            s.rtFmt = g_rtvs[i].fmt;
            return;
        }
    ID3D11Resource* res = nullptr;
    v->GetResource(&res);
    if (!res)
        return;
    s.rtRes = res;
    TexInfo(res, &s.rtW, &s.rtH, &s.rtFmt);
    res->Release();
    RtvInfo& r = g_rtvs[g_rtvNext.fetch_add(1, std::memory_order_relaxed) % kRtvSlots];
    r.rtv.store(nullptr, std::memory_order_relaxed);
    r.res = s.rtRes;
    r.w = s.rtW;
    r.h = s.rtH;
    r.fmt = s.rtFmt;
    r.rtv.store(v, std::memory_order_release);
}

// RTV CACHE FLUSH (2026-12-15, review HE-3): the cache is keyed by the view's address only, and the game re-creates its
// whole render-target set at every flat <-> stereo size change -- a new view at an old address would hand back the old
// texture and size until the ring evicted it (a misclassified HUD draw). Present calls this when stereo / AER flips.
void FlushRtvCache()
{
    for (RtvInfo& r : g_rtvs)
        r.rtv.store(nullptr, std::memory_order_release);
    g_rtGen.fetch_add(1, std::memory_order_relaxed); // (F4: targets picked before this aren't kept as a second UI target)
    g_uiStandby.store(nullptr, std::memory_order_relaxed); // (2026-12-26: nor as the standby)
    for (int k = 0; k < kLayInSrcMax; ++k) // (F3 review: the lay-in's sources are re-made with the targets)
        g_layInSrc[k].store(nullptr, std::memory_order_relaxed);
}

namespace reticlelayer {
bool IsLayer(ID3D11Resource* r);
extern std::atomic<ID3D11Resource*> g_layer;
extern std::atomic<unsigned long long> g_lastComposite;
} // namespace reticlelayer

void Bind(Ctx& s, unsigned count, ID3D11RenderTargetView* const* views)
{
    if (count == D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL)
        return;
    s.rtv = count && views ? views[0] : nullptr;
    s.rtLayer = false;
    // (2026-12-15, review HE-3) The per-view layer check (GetResource + Release on every bound view, thousands of interlocked
    // pairs a frame on the shared G-buffer targets) only while a layer was composited in the last 3 s: IsLayer is false for
    // every slot otherwise (each slot's tick <= the last composite's), so skipping it changes nothing.
    if (reticlelayer::g_layer.load(std::memory_order_relaxed) && views &&
        GetTickCount64() - reticlelayer::g_lastComposite.load(std::memory_order_relaxed) < 3000)
        for (unsigned i = 0; i < count && i < 8; ++i)
            if (views[i])
            {
                ID3D11Resource* r = nullptr;
                views[i]->GetResource(&r);
                if (r)
                    r->Release();
                if (reticlelayer::IsLayer(r))
                    s.rtLayer = true;
            }
    Classify(s, s.rtv);
}

void Reset(Ctx& s)
{
    s.rtv = nullptr;
    s.rtRes = nullptr;
    s.rtLayer = false;
    s.onBack = false;
    s.rtW = s.rtH = s.rtFmt = 0;
    s.nvp = s.nsc = 0;
    s.vs = s.ps = nullptr;
    memset(s.srv, 0, sizeof(s.srv));
    s.applied = 0;
}

// A draw into the UI target: which eye's shift (0 / 1), kShared (ROW TRIM: both views' shared shift), or -1 for none.
int UiEye(const Ctx& s)
{
    if (s.nvp != 1 || !s.rtW || !s.rtH)
        return -1;
    const D3D11_VIEWPORT& v = s.vp[0];
    const float w = static_cast<float>(s.rtW), h = static_cast<float>(s.rtH);
    const int aer = g_aerEye.load(std::memory_order_relaxed);
    // (ROW TRIM, 2026-12-18) two views trimmed: a whole-target viewport is the shared shift (kShared, the same move in both views)
    const bool shared = aer < 0 && g_twoViewShift.load(std::memory_order_relaxed);
    if (std::fabs(v.Height - h) > 4.0f || std::fabs(v.TopLeftY) > 2.0f)
    {
        // (ROW TRIM) in case the engine kept an eye-height UI target and gave the view's rows as its viewport (the target's
        // bottom H-k rows, full width): the same shared shift -- the layout is relative to the viewport's top either way.
        const unsigned t = g_trimH.load(std::memory_order_relaxed);
        if (shared && t && std::fabs(v.Height - static_cast<float>(t)) <= 4.0f && std::fabs(v.TopLeftY + v.Height - h) <= 4.0f &&
            std::fabs(v.Width - w) < 2.0f && std::fabs(v.TopLeftX) < 2.0f)
        {
            static std::atomic<bool> told{false};
            if (!told.exchange(true, std::memory_order_relaxed))
                BPVR_LOG("hud per eye: row trim: the UI target is %ux%u with the view's rows as its viewport (y %.0f, %.0f rows) -- shifted as one",
                         s.rtW, s.rtH, v.TopLeftY, v.Height);
            return kShared;
        }
        return -1;
    }
    if (std::fabs(v.Width - w * 0.5f) < 2.0f)
    {
        if (g_fullFrame.load(std::memory_order_relaxed))
            return -1; // (FRAME-SEQUENTIAL: no halves in a full-frame eye)
        const int half = std::fabs(v.TopLeftX) < 2.0f ? 0 : std::fabs(v.TopLeftX - w * 0.5f) < 2.0f ? 1 : -1;
        if (half < 0)
            return -1;
        return aer >= 0 ? (half == 0 ? aer : -1) : half;
    }
    if (std::fabs(v.Width - w) < 2.0f && std::fabs(v.TopLeftX) < 2.0f)
        return aer >= 0 ? aer : shared ? kShared : -1; // one eye a frame: the frame's; two views: -1 (trimmed: the shared shift)
    // (2026-12-20, COLUMN TRIM) a viewport at the target's left edge as wide as one of the views (the right view's narrower one in
    // a wider target, or the main view's layout width over the right view's narrower target): the shared shift too, its view by
    // that width (BeforeDraw).
    if (shared && g_colShift.load(std::memory_order_relaxed) && std::fabs(v.TopLeftX) < 2.0f &&
        (std::fabs(v.Width - static_cast<float>(g_colW[0].load(std::memory_order_relaxed))) < 2.0f ||
         std::fabs(v.Width - static_cast<float>(g_colW[1].load(std::memory_order_relaxed))) < 2.0f))
        return kShared;
    return -1;
}

void Restore(ID3D11DeviceContext* c, Ctx& s, const Originals& o)
{
    if (s.nvp)
        o.viewports(c, s.nvp < 2 ? s.nvp : 2, s.vp);
    if (s.nsc)
        o.scissors(c, s.nsc < 2 ? s.nsc : 2, s.sc);
    s.applied = 0;
}

// RETICLE LAYER (2026-12-13; reticle hunt 13:41: the reticle vanished with draw #0 -- the full-screen Draw(6) that lays a
// 3840x4320 RGBA8 layer over the final image while aiming; that layer, read back, holds the reticle (a circle, four ticks,
// a dotted drop line, orange) in its colour with alpha 0). No draw writes the layer in the aiming frames recorded: it is
// rendered when ADS starts / the mode changes and reused. The layer = t0 of an aiming-time Draw(6) into the UI target
// whose t0 is a full-size RGBA8 texture; from then on a draw INTO it (its target) passes its pixel slot 32 view -- the reticle's
// material texture -- to the reticle reader (game.cpp ReticleDrawn).
namespace reticlelayer {
// (2026-12-13) The layers the game composites over the image while aiming: up to 4, each with the time of its last
// composite. A layer counts only while it was composited in the last 3 s -- the game frees and reuses these textures
// (a freed one's address came back as a buffer, 14:14), and other things can be drawn into a texture at an old layer's
// address; a stale slot is the first to be replaced.
std::atomic<ID3D11Resource*> g_layers[4] = {};
std::atomic<unsigned long long> g_layerTick[4] = {};
std::atomic<ID3D11Resource*> g_layer{nullptr};      // (any layer known yet: the draw / bind checks' gate)
std::atomic<unsigned long long> g_lastComposite{0}; // (GetTickCount64 of the last composite of a layer: the game's ADS reticle on)
int SlotOf(ID3D11Resource* r)
{
    if (r)
        for (int k = 0; k < 4; ++k)
            if (g_layers[k].load(std::memory_order_relaxed) == r)
                return k;
    return -1;
}
bool IsLayer(ID3D11Resource* r)
{
    const int k = SlotOf(r);
    return k >= 0 && GetTickCount64() - g_layerTick[k].load(std::memory_order_relaxed) < 3000;
}

void NoteComposite(Ctx& s, char kind, unsigned count)
{
    if (kind != 'D' || count != 6 || !s.srv[0])
        return;
    ID3D11Resource* r = nullptr;
    s.srv[0]->GetResource(&r);
    if (!r)
        return;
    const unsigned long long now = GetTickCount64();
    const int known = SlotOf(r);
    if (known >= 0)
    {
        g_layerTick[known].store(now, std::memory_order_relaxed);
        g_lastComposite.store(now, std::memory_order_relaxed);
        r->Release();
        return;
    }
    vrinput::PadState pad;
    const bool lt = vrinput::GetPad(&pad) && pad.leftTrigger > vrinput::kTriggerOn;
    // (2026-12-17 review, F3) the scene's lay-in -- a learnt lay-in shader in a quiet frame -- notes its source; a known lay-in
    // source is never registered as a layer (it can be a full-size RGBA8 texture too, composited while LT is held).
    const unsigned long long lastComp = g_lastComposite.load(std::memory_order_relaxed);
    if (!lt && IsLearntLayIn(s.ps) && now >= lastComp && now - lastComp >= 3000)
    {
        NoteLayInSource(r);
        r->Release();
        return;
    }
    if (IsLayInSource(r))
    {
        static std::atomic<int> refused{0};
        if (lt && refused.fetch_add(1, std::memory_order_relaxed) < 6)
            BPVR_LOG("reticle layer: %p not taken -- it is the scene's lay-in source (ps %p)", static_cast<void*>(r), s.ps);
        r->Release();
        return;
    }
    // a new one: only while LT is held -- a full-size RGBA8 texture laid over the final image
    ID3D11Texture2D* t = nullptr;
    if (lt && SUCCEEDED(r->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))) && t)
    {
        D3D11_TEXTURE2D_DESC d{};
        t->GetDesc(&d);
        if (d.Width == s.rtW && d.Height == s.rtH &&
            (d.Format == DXGI_FORMAT_R8G8B8A8_UNORM || d.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS || d.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB))
        {
            int slot = 0; // a free slot, else the one composited longest ago
            unsigned long long oldest = ~0ull;
            for (int k = 0; k < 4; ++k)
            {
                const unsigned long long tk = g_layers[k].load(std::memory_order_relaxed) ? g_layerTick[k].load(std::memory_order_relaxed) : 0;
                if (tk < oldest)
                {
                    oldest = tk;
                    slot = k;
                }
            }
            g_layers[slot].store(r, std::memory_order_relaxed);
            g_layerTick[slot].store(now, std::memory_order_relaxed);
            g_layer.store(r);
            g_lastComposite.store(now, std::memory_order_relaxed);
            static std::atomic<int> logs{0};
            if (logs.fetch_add(1) < 12)
                BPVR_LOG("reticle layer %d: %p (%ux%u f%d) -- composited over the image while aiming", slot, reinterpret_cast<void*>(r), d.Width, d.Height,
                         static_cast<int>(d.Format));
        }
    }
    if (t)
        t->Release();
    r->Release();
}

void OnDraw(ID3D11DeviceContext* c, Ctx& s, char kind, unsigned count)
{
    (void)kind;
    (void)count;
    if (!g_layer.load(std::memory_order_relaxed) || !s.rtLayer)
        return;
    // (2026-12-13, user: "remove the layer logger" -- its texture copies / DDS writes hitched the game on each new
    // reticle) only the reticle's view: pixel slot 32 (its material's texture), passed on when it changes on this thread
    ID3D11ShaderResourceView* v = nullptr;
    c->PSGetShaderResources(32, 1, &v);
    if (!v)
        return;
    static thread_local ID3D11ShaderResourceView* last = nullptr;
    if (v != last)
    {
        last = v;
        bpvr::game::ReticleDrawn(reinterpret_cast<uintptr_t>(v));
    }
    v->Release();
}
} // namespace reticlelayer

// RETICLE CHECKSUM (2026-12-13): a reticle texture's identity across sessions (addresses change every launch) = an FNV-1a
// hash of its top mip's pixels. Requested by the reader (game.cpp) per view; done at Present: one staging copy, read 2
// frames later (128x128 -- no stall worth the name), one at a time.
namespace reticlehash {
// (2026-12-13: several at once -- the reticle registry hashes every reticle-shaped texture the game makes; results can be
// dropped again (Forget) so a later view at the same address is hashed afresh; an all-zero texture hashes to kEmpty: not
// filled yet.)
constexpr uint64_t kEmpty = 1;
constexpr int kFlights = 8;
struct Flight
{
    ID3D11Texture2D* staging = nullptr;
    uintptr_t view = 0;
    int wait = 0;
    unsigned rows = 0, rowBytes = 0;
};
std::mutex g_m;
std::vector<uintptr_t> g_queue;
std::map<uintptr_t, uint64_t> g_done;
Flight g_flights[kFlights];
// HASH WORKER (2026-12-15, review RH-1: a blocking Map two Presents after the copy could wait on the GPU, and the byte-wise
// FNV over up to 1-4 MB ran on the game thread). The Map is DO_NOT_WAIT now (retried at the next Presents, blocking only
// after 30 of them), the mapped rows are copied out and hashed on a worker thread -- the same FNV-1a over the same bytes in
// the same order, so the checksums (reticle identities across sessions) are unchanged. (under g_m)
struct HashJob
{
    uintptr_t view = 0;
    std::vector<uint8_t> bytes; // the top mip's rows, packed
};
std::deque<HashJob> g_jobs;
std::set<uintptr_t> g_hashing; // views copied out, waiting for / in the worker
std::condition_variable g_jobCv;
constexpr int kMapRetries = 30; // Presents a still-drawing copy is retried without waiting

void HashWorker()
{
    for (;;)
    {
        HashJob job;
        {
            std::unique_lock<std::mutex> lock(g_m);
            g_jobCv.wait(lock, [] { return !g_jobs.empty(); });
            job = std::move(g_jobs.front());
            g_jobs.pop_front();
        }
        uint64_t h = 1469598103934665603ull;
        bool any = false;
        for (const uint8_t b : job.bytes)
        {
            h = (h ^ b) * 1099511628211ull;
            any = any || b;
        }
        std::lock_guard<std::mutex> lock(g_m);
        g_done[job.view] = !any ? kEmpty : (h <= kEmpty ? kEmpty + 1 : h);
        g_hashing.erase(job.view);
    }
}

void Request(uintptr_t view)
{
    std::lock_guard<std::mutex> lock(g_m);
    if (g_done.count(view) || g_hashing.count(view) || std::find(g_queue.begin(), g_queue.end(), view) != g_queue.end() || g_queue.size() >= 512)
        return;
    for (const Flight& f : g_flights)
        if (f.view == view)
            return;
    g_queue.push_back(view);
}
uint64_t Get(uintptr_t view)
{
    std::lock_guard<std::mutex> lock(g_m);
    const auto it = g_done.find(view);
    return it == g_done.end() ? 0 : it->second;
}
void Forget(uintptr_t view)
{
    std::lock_guard<std::mutex> lock(g_m);
    g_done.erase(view);
}

unsigned BytesPerPixel(DXGI_FORMAT f)
{
    switch (f)
    {
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return 4;
    default:
        return 0;
    }
}

void Frame(ID3D11Resource* backBuffer)
{
    if (!backBuffer)
        return;
    {
        std::lock_guard<std::mutex> lock(g_m);
        bool busy = !g_queue.empty();
        for (const Flight& f : g_flights)
            busy = busy || f.staging;
        if (!busy)
            return;
    }
    ID3D11Device* dev = nullptr;
    backBuffer->GetDevice(&dev);
    if (!dev)
        return;
    ID3D11DeviceContext* imm = nullptr;
    dev->GetImmediateContext(&imm);
    if (!imm)
    {
        dev->Release();
        return;
    }
    static std::once_flag workerOnce;
    std::call_once(workerOnce, [] { std::thread(HashWorker).detach(); });
    for (Flight& f : g_flights)
    {
        // a copy made two frames ago: read it (without waiting for the GPU while it may still be drawing), hash it on the worker
        if (f.staging && ++f.wait >= 2)
        {
            D3D11_MAPPED_SUBRESOURCE m{};
            const HRESULT hr = imm->Map(f.staging, 0, D3D11_MAP_READ, f.wait < 2 + kMapRetries ? D3D11_MAP_FLAG_DO_NOT_WAIT : 0, &m);
            if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
                continue; // (the next Present tries again)
            const bool ok = SUCCEEDED(hr) && m.pData;
            HashJob job;
            job.view = f.view;
            if (ok)
            {
                job.bytes.resize(static_cast<size_t>(f.rows) * f.rowBytes);
                for (unsigned y = 0; y < f.rows; ++y)
                    memcpy(job.bytes.data() + static_cast<size_t>(y) * f.rowBytes, static_cast<const uint8_t*>(m.pData) + static_cast<size_t>(y) * m.RowPitch,
                           f.rowBytes);
                imm->Unmap(f.staging, 0);
            }
            {
                std::lock_guard<std::mutex> lock(g_m);
                if (ok)
                {
                    g_hashing.insert(f.view);
                    g_jobs.push_back(std::move(job));
                }
                else
                    g_done[f.view] = kEmpty;
            }
            if (ok)
                g_jobCv.notify_one();
            f.staging->Release();
            f.staging = nullptr;
            f.view = 0;
        }
        if (f.staging)
            continue;
        // a free flight: the next view asked for
        uintptr_t view = 0;
        {
            std::lock_guard<std::mutex> lock(g_m);
            if (!g_queue.empty())
            {
                view = g_queue.front();
                g_queue.erase(g_queue.begin());
            }
        }
        if (!view)
            continue;
        bool started = false;
        ID3D11Resource* res = nullptr;
        reinterpret_cast<ID3D11ShaderResourceView*>(view)->GetResource(&res);
        ID3D11Texture2D* t = nullptr;
        if (res && SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))) && t)
        {
            D3D11_TEXTURE2D_DESC d{};
            t->GetDesc(&d);
            const unsigned bpp = BytesPerPixel(d.Format);
            if (bpp && d.Width <= 1024 && d.Height <= 1024 && d.SampleDesc.Count == 1)
            {
                D3D11_TEXTURE2D_DESC sd = d;
                sd.MipLevels = 1;
                sd.ArraySize = 1;
                sd.Usage = D3D11_USAGE_STAGING;
                sd.BindFlags = 0;
                sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                sd.MiscFlags = 0;
                if (SUCCEEDED(dev->CreateTexture2D(&sd, nullptr, &f.staging)) && f.staging)
                {
                    imm->CopySubresourceRegion(f.staging, 0, 0, 0, 0, t, 0, nullptr);
                    f.view = view;
                    f.rows = d.Height;
                    f.rowBytes = d.Width * bpp;
                    f.wait = 0;
                    started = true;
                }
            }
            t->Release();
        }
        if (res)
            res->Release();
        if (!started)
        {
            std::lock_guard<std::mutex> lock(g_m);
            g_done[view] = kEmpty; // (not a texture this can read: answered as empty so the asker can let it go)
        }
    }
    imm->Release();
    dev->Release();
}
} // namespace reticlehash


// Before every draw: the game's viewport, or the shifted one for a HUD draw.
// CONVERSATION BACKDROP (2026-12-13; dump 10:07:36): during the NPC conversation (menu page 0x17) one extra pixel shader
// draws four full-screen Draw(6) passes into the final image (the UI target, right before it goes to the back buffer),
// once per eye; in gameplay it never draws there. User: the blur "doesn't follow head rotation ... There is just a strip
// that isn't blurred", with "visible boxes". The full-screen passes drawn into the UI target outside conversations are
// learnt (the baseline); during one, a full-screen pass with a shader not in the baseline is skipped while
// settings::kConversationBackdrop is off.
// (2026-12-16, user: conversations in the head view "work ... Also the blur is still present". Five changes, below: the final
// image followed at the composite every frame (FINAL IMAGE), the skip and the baseline on it too, the baseline learnt only in
// real play 3 s after a scene, a known id skipped on any eye-sized target on the page, the UI target looked for again at a
// scene's start / end -- and a summary line per pass shader at each scene's end.)
std::atomic<bool> g_convUp{false};
std::mutex g_convMutex;
std::set<void*> g_convBase;
std::atomic<long long> g_convSkipped{0};
std::atomic<unsigned> g_presentCount{0}; // (2026-12-17) Presents so far (OnPresent): frames for the baseline's forget count, the bokeh links' age
// (2026-12-17, the 12-17 log: "drawn in gameplay -- not the backdrop: forgotten" at 10:25:24.104, 18 ms before "menu page 0x17
// up": the conversation's first frame drew while the baseline still learnt, so its pass went into the baseline too.) Every
// baseline insertion with its time (under g_convMutex): at a scene's start those of the last 1.5 s are dropped (its lead-in).
struct BaseAdd
{
    void* ps;
    bool image; // g_convBase (else g_eyeBase)
    unsigned long long at;
};
std::deque<BaseAdd> g_baseRecent;
// FINAL IMAGE (2026-12-16, conversations trace; user: "Also the blur is still present"). The skip only looked at the HUD
// pick's UI target, and that goes stale in conversations: log 2026-12-16 10:00:09-10:00:37, the back-buffer composite read
// the lighting pass's own RT0 (00000227BF3536A0) for the whole talk while the mod watched the gameplay copy BF36D5E0 (with two
// views the UI target is looked for once a minute). Now the composite itself is followed every frame: the eye-sized textures
// its Draw(6) reads (w * 2 == the back buffer's width, h == its height) are kept here -- up to 4 (the pair the game swaps,
// plus a second texture the composite may read), each with when it was last read; one counts for 2 s after that (the game
// frees and re-uses its targets). The draw path only compares pointers.
constexpr int kFinalSlots = 4;
std::atomic<ID3D11Resource*> g_finalSrc[kFinalSlots] = {};
std::atomic<unsigned long long> g_finalTick[kFinalSlots] = {};
bool IsFinalImage(ID3D11Resource* r)
{
    if (r)
        for (int j = 0; j < kFinalSlots; ++j)
            if (g_finalSrc[j].load(std::memory_order_relaxed) == r)
                return GetTickCount64() - g_finalTick[j].load(std::memory_order_relaxed) < 2000;
    return false;
}
// A Draw(6) / DrawIndexed(6) into the back buffer (the composite): its eye-sized textures noted (with two views; also the
// back buffer's size, in case AER composites a whole-width one -- "screen-sized" below). One GetResource per bound view;
// the size is asked only for a texture not already kept.
// (the baseline learning flag, below: SkipConversationBackdrop's; defined here for the gate)
std::atomic<bool> g_baseLearn{false};
// (review 2026-12-16 #0 / #4) Only while its result is used -- a conversation or cutscene, or the baseline learning -- which are
// also the times Bind keeps rtRes current; and from the context's REAL bindings (PSGetShaderResources, referenced), never the
// mirror's raw pointers: the runtime unbinds a view whose resource becomes a target, so a mirrored slot can name a freed view.
void NoteFinalImage(ID3D11DeviceContext* c, Ctx& s)
{
    if (!g_convUp.load(std::memory_order_relaxed) && !g_baseLearn.load(std::memory_order_relaxed))
        return;
    ID3D11Resource* back = g_back.load(std::memory_order_relaxed);
    const unsigned bw = g_backW.load(std::memory_order_relaxed), bh = g_backH.load(std::memory_order_relaxed);
    if (!back || s.rtRes != back || !bw || !bh)
        return;
    const unsigned long long now = GetTickCount64();
    ID3D11ShaderResourceView* views[kSrvs] = {};
    c->PSGetShaderResources(0, kSrvs, views);
    for (int k = 0; k < kSrvs; ++k)
    {
        if (!views[k])
            continue;
        ID3D11Resource* r = nullptr;
        views[k]->GetResource(&r);
        views[k]->Release();
        if (!r)
            continue;
        int slot = -1;
        for (int j = 0; j < kFinalSlots && slot < 0; ++j)
            if (g_finalSrc[j].load(std::memory_order_relaxed) == r)
                slot = j;
        if (slot >= 0)
            g_finalTick[slot].store(now, std::memory_order_relaxed);
        else
        {
            unsigned w = 0, h = 0, fmt = 0;
            TexInfo(r, &w, &h, &fmt);
            // (2026-12-16 evening, conversations.md (3): at 19:44:00 a 3840x4320 fmt 41 = R32_FLOAT texture the composite read was
            // taken as a final image -- a single-channel float target is depth / circle-of-confusion data, not the picture, and
            // 1101 of 1102 draws of another pass into it were skipped. Only colour formats now: R16G16B16A16 (9 typeless, 10
            // float), R10G10B10A2 (23, 24), R11G11B10_FLOAT (26), R8G8B8A8 (27, 28, 29 sRGB), B8G8R8A8 (87, 90, 91 sRGB) --
            // never single-channel or depth (39-41, 53-57, 60-65).)
            const bool colour = fmt == 9 || fmt == 10 || fmt == 23 || fmt == 24 || fmt == 26 || fmt == 27 || fmt == 28 || fmt == 29 || fmt == 87 || fmt == 90 ||
                                fmt == 91;
            // (an eye's size with two views; the whole back buffer's in case AER composites one; ROW TRIM, 2026-12-18: an eye's
            // image is the rows its view renders -- EyeTall)
            if (colour && (EyeWide(w, bw) || w == bw) && EyeTall(h, bh))
            {
                int oldest = 0; // a free slot, else the one read longest ago
                unsigned long long oldestTick = ~0ull;
                for (int j = 0; j < kFinalSlots; ++j)
                {
                    const unsigned long long t = g_finalSrc[j].load(std::memory_order_relaxed) ? g_finalTick[j].load(std::memory_order_relaxed) : 0;
                    if (t < oldestTick)
                    {
                        oldestTick = t;
                        oldest = j;
                    }
                }
                g_finalSrc[oldest].store(r, std::memory_order_relaxed);
                g_finalTick[oldest].store(now, std::memory_order_relaxed);
                ID3D11Resource* ui = g_uiTarget.load(std::memory_order_relaxed);
                ID3D11Resource* ui2 = g_uiTarget2.load(std::memory_order_relaxed);
                static std::atomic<int> logs{0};
                if (logs.fetch_add(1, std::memory_order_relaxed) < 24)
                    BPVR_LOG("conversation backdrop: final image %p (%ux%u fmt %u, t%d of the back-buffer composite) -- %s", static_cast<void*>(r), w, h, fmt, k,
                             r == ui || r == ui2 || IsUiTarget(r) ? "the UI target" : "NOT the UI target (followed for the backdrop skip)");
            }
            else if (!colour && (EyeWide(w, bw) || w == bw) && EyeTall(h, bh))
            {
                // (verify.md: the fmt 41 one was t0 of the composite, so what it is stays worth seeing -- logged, once per texture
                // in a row, 8 a session)
                static std::atomic<ID3D11Resource*> lastSkipped{nullptr};
                static std::atomic<int> skipLogs{0};
                if (lastSkipped.exchange(r, std::memory_order_relaxed) != r && skipLogs.fetch_add(1, std::memory_order_relaxed) < 8)
                    BPVR_LOG("conversation backdrop: screen-sized texture %p (%ux%u fmt %u, t%d of the back-buffer composite) not taken as a final image: not a "
                             "colour format",
                             static_cast<void*>(r), w, h, fmt, k);
            }
        }
        r->Release();
    }
}
// (2026-12-16) Per conversation / cutscene, for the summary line at its end: every pixel shader that drew a full-screen
// Draw(6) into an eye-sized target, where it drew, what the skip knew of it and how often it was skipped. The per-shader
// "skipped" line comes from here too (the first skip of each shader in each scene; it was logged on every change of the
// last skipped shader -- two alternating ones logged each draw).
struct ConvPass
{
    unsigned long long id = 0;
    unsigned where = 0; // 1 the watched UI target, 2 the final image (not the watched one), 4 another eye-sized target
    bool inBase = false, inEyeBase = false, known = false, onPage = false;
    long long draws = 0, skipped = 0;
};
std::map<void*, ConvPass> g_convPasses; // (under g_convMutex; 48 shaders a scene, 64 with those into the image you see)
// (2026-12-16) The real-play full-screen passes into OTHER screen-sized targets (not the UI target, not the final image): they
// count as normal too (SkipConversationBackdrop), and the summary says which set a pass is in -- a gameplay pass that lands
// in the final image in a scene because the dialogue camera changed the post chain shows as "elsewhere". (under g_convMutex)
std::set<void*> g_eyeBase;
// (2026-12-16, fix (c) and the 10:04:33 conversation: the UI target was right, yet nothing was skipped and no "new in this
// conversation" line came -- the backdrop's shader was most likely in the baseline already. The baseline learnt outside
// g_convUp, menus included (the vendor's shop page 0x18 right after that talk, the back menu), and in the 0.5 s after a page
// closed, while the backdrop fades.) Learnt only in real play now: in the world with no menu page, no back menu, no cutscene
// (game::PlayingInWorld), and the conversation / cutscene over for 3 s. Set at Present. (g_baseLearn: defined above
// NoteFinalImage, which is gated on it.)
std::atomic<int> g_skipLogs{0};
// CUTSCENES (2026-12-14, user: a cutscene at a new character's start "loaded that blurred thing we disabled previously").
// "Not in the baseline" can't decide in a cutscene: one can play before any gameplay (nothing learnt yet -- the scene's own
// final passes would be skipped), and a cutscene has passes of its own (fades). So the backdrop is also known by its
// shader's bytecode id (nvg::ShaderId), learnt in any conversation -- whichever profile it runs in -- once the baseline has
// 10 s of gameplay behind it, and kept in bpvr_backdrop.txt next to the DLL. In a cutscene only a known id is skipped (any
// profile: the cutscene itself puts Third Person in force); other passes new to the baseline are logged, not touched.
std::atomic<bool> g_convPage{false};      // the conversation page itself is up (g_convUp: or a cutscene)
std::atomic<int> g_convPlayFrames{0};     // frames of gameplay the baseline was learnt over
std::set<unsigned long long> g_backdropIds;
std::set<void*> g_sceneLogged;
// BACKDROP FILE OFF THE RENDER THREADS (2026-12-15, review: the load / save opened bpvr_backdrop.txt -- ~80 ms per open on
// this machine -- on a recording thread while holding g_convMutex, which every Draw(6) into the UI target takes). The file
// is read by a worker at Install and merged in; each save is a worker that writes the set as it is when it runs.
std::mutex g_backdropFileMutex; // (taken before g_convMutex, never inside it)
bool Learnable(unsigned long long id); // (below)
void SaveBackdropIdsAsync();           // (below)
void LoadBackdropIdsAsync()
{
    std::thread([] {
        std::set<unsigned long long> ids;
        {
            std::lock_guard<std::mutex> fileLock(g_backdropFileMutex);
            FILE* f = nullptr;
            if (fopen_s(&f, (bpvr::ModuleFolder() + "bpvr_backdrop.txt").c_str(), "r") || !f)
                return;
            unsigned long long id = 0;
            while (fscanf_s(f, "%llx", &id) == 1)
                if (id)
                    ids.insert(id);
            fclose(f);
        }
        // (2026-12-17, SHADER NAMES) a saved id that is a named engine shader other than a blur / DoF isn't a backdrop: dropped
        // (the names are read when the device is first watched, before this; waited for up to 5 s in case they aren't yet).
        for (int i = 0; i < 50 && !bpvr::nvg::ShaderNamesReady(); ++i)
            Sleep(100);
        bool dropped = false;
        for (auto it = ids.begin(); it != ids.end();)
        {
            if (!Learnable(*it))
            {
                BPVR_LOG("conversation backdrop: id %016llX is %s, an engine shader -- not a backdrop: dropped", *it, bpvr::nvg::ShaderIdName(*it));
                it = ids.erase(it);
                dropped = true;
            }
            else
                ++it;
        }
        size_t n = 0;
        {
            std::lock_guard<std::mutex> lock(g_convMutex);
            g_backdropIds.insert(ids.begin(), ids.end());
            n = g_backdropIds.size();
        }
        BPVR_LOG("conversation backdrop: %zu shader id(s) known from bpvr_backdrop.txt", n);
        if (dropped)
            SaveBackdropIdsAsync(); // (the file without them)
    }).detach();
}
void SaveBackdropIdsAsync() // (any thread; not with g_convMutex needed -- the worker takes it)
{
    std::thread([] {
        std::lock_guard<std::mutex> fileLock(g_backdropFileMutex);
        std::set<unsigned long long> ids;
        {
            std::lock_guard<std::mutex> lock(g_convMutex);
            ids = g_backdropIds;
        }
        FILE* f = nullptr;
        if (fopen_s(&f, (bpvr::ModuleFolder() + "bpvr_backdrop.txt").c_str(), "w") || !f)
            return;
        for (unsigned long long id : ids)
            fprintf(f, "%016llX\n", id);
        fclose(f);
    }).detach();
}
// TWO SIGHTINGS (2026-12-15, review HE-4: one sighting in one conversation saved an id for good -- then skipped in every
// cutscene of every later session, with no reset). A candidate is learnt only once it was seen in 2 separate conversations
// (g_convIndex counts the conversation pages); an id later drawn in normal gameplay is dropped again (the backdrop never
// draws there); the dashboard's "Forget the learnt backdrop passes" clears them all. (under g_convMutex)
std::atomic<int> g_convIndex{0};
std::map<unsigned long long, std::pair<int, int>> g_backdropSeen; // id -> (the last conversation it was seen in, conversations)
// (2026-12-17) The gameplay full-screen passes checked against the learnt ids, and in how many separate Present frames of real
// play each drew one: forgotten at kForgetFrames (it was at once, on one draw -- the 12-17 race forgot 5944C1A4341D9F70 on the
// conversation's own first frame). 256 passes.
struct PlaySeen
{
    unsigned long long id = 0;
    unsigned lastPresent = ~0u;
    int frames = 0;
    bool seenErased = false; // (its pending sighting dropped: done once)
};
std::map<void*, PlaySeen> g_playChecked;
constexpr int kForgetFrames = 30;
// (2026-12-17, SHADER NAMES) The game's own named engine shaders, other than blurs and depth of field, are never the backdrop:
// TextureMulColor_ps (a plain textured quad drawn ~8 times a frame in every conversation, blur or not) was learnt as one. Such
// a pass is neither learnt nor skipped as "new to the baseline"; an unnamed one (not in the container) still can be.
bool Learnable(unsigned long long id)
{
    const char* n = bpvr::nvg::ShaderIdName(id);
    return !n || !*n || strstr(n, "Blur") || strstr(n, "Bokeh") || strstr(n, "DOF");
}
// (2026-12-16, fixes (b) and (d)) The targets: the watched UI target AND the final image the composite reads (FINAL IMAGE
// above) -- the skip and the baseline both go by that set; other screen-sized targets only get the known-id safety net on
// the conversation page, and go into the "elsewhere" set in play. A pass counts as NORMAL when it drew full-screen into any
// screen-sized target in real play (either set): with the dialogue camera the final image is the lighting pass's own target
// (12-16, 10:00:09), so a gameplay pass that drew there -- or anywhere else -- must never be taken for the backdrop (a skipped
// tone map or copy would break the picture; the backdrop "never draws in gameplay"). Draws that aren't Draw(6) or go to other
// sizes cost two compares; the lock is taken only in real play (learning) or in a scene.
bool SkipConversationBackdrop(Ctx& s, char what, unsigned count)
{
    if (what != 'D' || count != 6 || !s.ps || !s.rtRes)
        return false;
    const bool up = g_convUp.load(std::memory_order_relaxed);
    if (!up && !g_baseLearn.load(std::memory_order_relaxed))
        return false; // (menus, loading, the 3 s after a scene: nothing learnt, nothing skipped)
    if (s.rtRes == g_back.load(std::memory_order_relaxed))
        return false; // (the composite itself: never)
    ID3D11Resource* ui = g_uiTarget.load(std::memory_order_relaxed);
    ID3D11Resource* ui2 = g_uiTarget2.load(std::memory_order_relaxed);
    const bool watched = s.rtRes == ui || s.rtRes == ui2 || IsUiTarget(s.rtRes); // (2026-12-20, COLUMN TRIM: the other view's UI textures too)
    const bool finalImg = !watched && IsFinalImage(s.rtRes);
    const unsigned bw = g_backW.load(std::memory_order_relaxed), bh = g_backH.load(std::memory_order_relaxed);
    // (screen-sized: an eye's size with two views -- the 12-16 case -- or the back buffer's, as FINAL IMAGE takes; ROW TRIM,
    // 2026-12-18: an eye's height is the rows its view renders too -- EyeTall)
    const bool eyeSized = bw && (EyeWide(s.rtW, bw) || s.rtW == bw) && EyeTall(s.rtH, bh);
    if (!watched && !finalImg && !eyeSized)
        return false;
    const bool target = watched || finalImg; // (the image you see)
    if (up && nvg::LightingVariant(static_cast<ID3D11PixelShader*>(s.ps)) >= 0) // (never the lighting)
        return false;
    std::unique_lock<std::mutex> lock(g_convMutex);
    if (!up)
    {
        std::set<void*>& base = target ? g_convBase : g_eyeBase;
        if (base.size() < 256 && base.insert(s.ps).second)
        {
            // (2026-12-17: with its time -- a scene's start drops those of its last 1.5 s, the lead-in)
            const unsigned long long nowAdd = GetTickCount64();
            while (!g_baseRecent.empty() && nowAdd - g_baseRecent.front().at > 2000)
                g_baseRecent.pop_front();
            if (g_baseRecent.size() < 512)
                g_baseRecent.push_back({s.ps, target, nowAdd});
        }
        // (TWO SIGHTINGS) a learnt id drawn in gameplay isn't the backdrop: dropped
        // (2026-12-16: drawn full-screen into any screen-sized target in real play, not only the UI target)
        // (2026-12-17: only once it drew in kForgetFrames separate Present frames of real play -- see g_playChecked)
        if (!g_backdropIds.empty())
        {
            auto pc = g_playChecked.find(s.ps);
            if (pc == g_playChecked.end() && g_playChecked.size() < 256)
            {
                PlaySeen ps;
                ps.id = bpvr::nvg::ShaderId(s.ps);
                pc = g_playChecked.emplace(s.ps, ps).first;
            }
            const unsigned present = g_presentCount.load(std::memory_order_relaxed);
            if (pc != g_playChecked.end() && pc->second.id && pc->second.lastPresent != present && pc->second.frames < kForgetFrames)
            {
                PlaySeen& ps = pc->second;
                ps.lastPresent = present;
                if (!ps.seenErased)
                {
                    ps.seenErased = true;
                    g_backdropSeen.erase(ps.id); // (a pending candidate drawn in play: its sightings start over)
                }
                if (g_backdropIds.count(ps.id) && ++ps.frames >= kForgetFrames)
                {
                    const unsigned long long id = ps.id;
                    g_backdropIds.erase(id);
                    const size_t left = g_backdropIds.size();
                    lock.unlock();
                    SaveBackdropIdsAsync();
                    BPVR_LOG("conversation backdrop: shader id %016llX (%s) drawn in %d frames of gameplay -- not the backdrop: forgotten (%zu known)", id,
                             *bpvr::nvg::ShaderIdName(id) ? bpvr::nvg::ShaderIdName(id) : "unnamed", kForgetFrames, left);
                }
            }
        }
        return false;
    }
    const bool page = g_convPage.load(std::memory_order_relaxed), cut = bpvr::game::CutsceneOn();
    const bool inImageBase = g_convBase.count(s.ps) != 0, inEyeBase = g_eyeBase.count(s.ps) != 0;
    const bool inBase = inImageBase || inEyeBase; // (NORMAL: drawn full-screen into a screen-sized target in real play)
    const unsigned long long id = bpvr::nvg::ShaderId(s.ps);
    bool known = id && g_backdropIds.count(id);
    // (f) the scene's summary record
    ConvPass* rec = nullptr;
    {
        auto it = g_convPasses.find(s.ps);
        if (it == g_convPasses.end() && (g_convPasses.size() < 48 || (target && g_convPasses.size() < 64))) // (room kept for the image you see; 2026-12-17: 24 / 40 -> 48 / 64)
            it = g_convPasses.emplace(s.ps, ConvPass{}).first;
        if (it != g_convPasses.end())
        {
            rec = &it->second;
            rec->id = id;
            rec->where |= watched ? 1u : finalImg ? 2u : 4u;
            rec->inBase = inImageBase;
            rec->inEyeBase = inEyeBase;
            rec->onPage = rec->onPage || page;
            ++rec->draws;
        }
    }
    // Learnt by watching, skipped or not: in a conversation, a pass the baseline (10 s of gameplay or more) never saw --
    // (2026-12-15, TWO SIGHTINGS) in 2 separate conversations before it is saved. (Into the image you see only.)
    // (2026-12-17: never a named engine shader other than a blur / DoF -- Learnable -- and never the bokeh DoF's own passes, which
    // BokehDraw handles: skipping its last pass here would leave its target unwritten)
    const bool bokeh = bpvr::nvg::BokehStage(s.ps) != 0;
    const bool learnable = !bokeh && Learnable(id);
    if (target && page && !inBase && !known && id && learnable && g_convPlayFrames.load(std::memory_order_relaxed) >= 600)
    {
        const int conv = g_convIndex.load(std::memory_order_relaxed);
        auto it = g_backdropSeen.find(id);
        if (it == g_backdropSeen.end() && g_backdropSeen.size() < 64)
            it = g_backdropSeen.emplace(id, std::make_pair(-1, 0)).first;
        if (it != g_backdropSeen.end() && it->second.first != conv)
        {
            it->second.first = conv;
            if (++it->second.second >= 2)
            {
                g_backdropIds.insert(id);
                g_backdropSeen.erase(it);
                known = true;
                SaveBackdropIdsAsync(); // (the worker waits for g_convMutex: it writes the set with this id)
                BPVR_LOG("conversation backdrop: shader id %016llX learnt (pixel shader %p, seen in 2 conversations; saved in bpvr_backdrop.txt, %zu known)",
                         id, s.ps, g_backdropIds.size());
            }
            else
                BPVR_LOG("conversation backdrop: shader id %016llX new in this conversation (pixel shader %p) -- learnt if it is seen in another one", id,
                         s.ps);
        }
    }
    if (rec)
        rec->known = known;
    if (target && !page && cut && !inBase && g_sceneLogged.size() < 40 && g_sceneLogged.insert(s.ps).second)
        BPVR_LOG("cutscene: full-screen pass into the final image with pixel shader %p, id %016llX -- %s", s.ps, id,
                 known ? "the known conversation backdrop" : "not a known backdrop: left alone");
    if (settings::kConversationBackdrop || bokeh)
        return false;
    // A conversation (whatever the profile: Third Person is in force there): into the image you see, a pass new to the
    // baseline or a known backdrop; (2026-12-16, fix (d), the safety net) into any other eye-sized target, a known backdrop.
    // A cutscene: whatever the profile, a known backdrop into the image you see only.
    // (2026-12-14, review: without a learnt baseline every pass is "new", so the not-in-baseline rule waits for 10 s of gameplay.)
    // (2026-12-17: "new to the baseline" only for a pass that could be a backdrop -- Learnable: not a named engine shader such as
    // TextureMulColor_ps, the quad every conversation draws; a known id saved earlier is checked the same way.)
    known = known && learnable;
    const bool skip =
        page ? (known || (target && !inBase && learnable && g_convPlayFrames.load(std::memory_order_relaxed) >= 600)) : (cut && target && known);
    if (!skip)
        return false;
    g_convSkipped.fetch_add(1, std::memory_order_relaxed);
    if (rec && rec->skipped++ == 0 && g_skipLogs.fetch_add(1, std::memory_order_relaxed) < 60)
        BPVR_LOG("conversation backdrop: full-screen pass with pixel shader %p (id %016llX) into %s skipped (%s; %s; %zu + %zu elsewhere in the "
                 "baseline)",
                 s.ps, id, watched ? "the UI target" : finalImg ? "the final image" : "another screen-sized target", page ? "conversation" : "cutscene",
                 known ? "a known backdrop" : "new to the baseline", g_convBase.size(), g_eyeBase.size());
    return true;
}

// AER: NON-INDEXED HUD LAYERS (2026-12-17, wf5 aerHud F3 with its check). A non-indexed draw into the UI target was always
// taken for the scene being laid in and left alone -- but the game composites HUD layers that way too: the ADS reticle layer
// (a full-size RGBA8 texture, a Draw(6)) stayed at the AER eye's off-centre place, about 15 deg out and 13 deg low, doubled.
// In AER, once Analyse has learnt the scene's lay-in shader(s) (nothing learnt: the old rule), a non-indexed draw into the UI
// target is shifted with the HUD when its t0 (the real binding) is a reticle layer, or -- its pixel shader not a learnt lay-in
// one -- an 8-bit RGBA / BGRA texture (DXGI 27-29, 87, 90, 91) that isn't the UI target, the back buffer or the final image,
// and the draw isn't a bokeh / lighting pass, nor in a conversation or cutscene (their backdrop and blur passes stay alone).
// Each newly shifted pixel shader is logged once (16 a session).
// (ROW TRIM, 2026-12-18) The same rule with two views trimmed (BeforeDraw: the shared shift): the layer is laid out in the
// trimmed rect like the HUD, centred k/2 rows low, so it moves up with it.
bool NonIndexedHudLayer(ID3D11DeviceContext* c, const Ctx& s)
{
    const int learnt = std::min(g_layInCount.load(std::memory_order_acquire), kLayInMax);
    if (!learnt || !s.ps)
        return false;
    // (2026-12-17 review) A learnt lay-in shader FIRST: the scene laid in is never shifted, whatever its t0 was registered as
    // (the reticle-layer test used to come first, and a lay-in source taken for a layer shifted the whole scene).
    if (IsLearntLayIn(s.ps))
        return false;
    ID3D11ShaderResourceView* v = nullptr;
    c->PSGetShaderResources(0, 1, &v);
    if (!v)
        return false;
    ID3D11Resource* r = nullptr;
    v->GetResource(&r);
    v->Release();
    if (!r)
        return false;
    if (IsLayInSource(r)) // (a known lay-in source under a shader not learnt yet: the scene too)
    {
        r->Release();
        return false;
    }
    const bool layer = reticlelayer::IsLayer(r);
    bool shift = layer;
    unsigned w = 0, h = 0, fmt = 0;
    if (!shift)
    {
        if (!g_convUp.load(std::memory_order_relaxed) && nvg::BokehStage(s.ps) == 0 &&
            nvg::LightingVariant(static_cast<ID3D11PixelShader*>(s.ps)) < 0 && r != g_uiTarget.load(std::memory_order_relaxed) &&
            r != g_uiTarget2.load(std::memory_order_relaxed) && !IsUiTarget(r) && r != g_back.load(std::memory_order_relaxed) && !IsFinalImage(r))
        {
            TexInfo(r, &w, &h, &fmt);
            // (review, as the check asked: a non-layer t0 the UI target's size is a whole-screen image -- the scene or a post
            // pass -- not a HUD layer; only the registered reticle layer of that size is shifted)
            shift = (fmt == 27 || fmt == 28 || fmt == 29 || fmt == 87 || fmt == 90 || fmt == 91) && !(w == s.rtW && h == s.rtH);
        }
    }
    if (shift)
    {
        static std::atomic<void*> logged[16] = {};
        static std::atomic<int> logs{0};
        bool seen = false;
        for (auto& l : logged)
            seen = seen || l.load(std::memory_order_relaxed) == s.ps;
        if (!seen)
        {
            const int n = logs.fetch_add(1, std::memory_order_relaxed);
            if (n < 16)
            {
                logged[n].store(s.ps, std::memory_order_relaxed);
                if (layer)
                    TexInfo(r, &w, &h, &fmt);
                BPVR_LOG("hud per eye: %s: a non-indexed draw into the UI target shifted as a HUD layer: ps %p, t0 %p (%ux%u fmt %u%s)",
                         g_aerEye.load(std::memory_order_relaxed) >= 0 ? "AER" : "two views, row trim", s.ps, static_cast<void*>(r), w, h, fmt,
                         layer ? ", the reticle layer" : "");
            }
        }
    }
    r->Release();
    return shift;
}

void BeforeDraw(ID3D11DeviceContext* c, int kind, char what, unsigned a0, unsigned a1, unsigned a2)
{
    const bool on = g_on.load(std::memory_order_relaxed);
    const bool dumping = g_dumping.load(std::memory_order_relaxed);
    if (!on && !dumping)
        return;
    Ctx& s = Get(c);
    ID3D11Resource* ui = g_uiTarget.load(std::memory_order_relaxed);
    ID3D11Resource* ui2 = g_uiTarget2.load(std::memory_order_relaxed);
    const bool onUi = s.rtRes && (s.rtRes == ui || s.rtRes == ui2 || IsUiTarget(s.rtRes)); // (2026-12-20, COLUMN TRIM: + targets 3 / 4)
    // (2026-12-26, STANDBY UI TARGET) the HUD's indexed draws counted per frame: into the known target(s), and into the standby at
    // the size it had (the game frees and re-uses targets: another texture at that address with another size isn't counted)
    if (on && (what == 'I' || what == 'i') && s.rtRes)
    {
        if (onUi)
        {
            g_idxCurrent.fetch_add(1, std::memory_order_relaxed);
            if (s.rtRes == ui && g_uiW.load(std::memory_order_relaxed) != s.rtW)
            {
                g_uiW.store(s.rtW, std::memory_order_relaxed);
                g_uiH.store(s.rtH, std::memory_order_relaxed);
            }
        }
        else if (s.rtRes == g_uiStandby.load(std::memory_order_relaxed) && s.rtW == g_uiStandbyW.load(std::memory_order_relaxed) &&
                 s.rtH == g_uiStandbyH.load(std::memory_order_relaxed))
            g_idxStandby.fetch_add(1, std::memory_order_relaxed);
    }
    if (!onUi && !dumping && s.applied == 0)
        return;
    int eye = -1;
    if (on && onUi)
    {
        const long long uiIdx = g_uiDraws.fetch_add(1, std::memory_order_relaxed);
        eye = UiEye(s);
        if (eye < 0)
            g_uiNoEye.fetch_add(1, std::memory_order_relaxed);
        const int aerEye = g_aerEye.load(std::memory_order_relaxed);
        // AER EYE CHECK (2026-12-17, F5, log only): Present's prediction against the eye of the frame being drawn
        // (taa::AerRenderEye, the review's comparison: the switch rule reads this one) and against the latest frame callback's.
        if (eye >= 0 && aerEye >= 0)
        {
            const int cb = stereo::AerFrameEye();
            if (cb >= 0)
            {
                g_eyeChecked.fetch_add(1, std::memory_order_relaxed);
                if (cb == eye)
                    g_eyeAgreed.fetch_add(1, std::memory_order_relaxed);
            }
            if ((uiIdx & 7) == 0)
            {
                const int rendered = taa::AerRenderEye();
                if (rendered >= 0)
                {
                    g_eyeRenderChecked.fetch_add(1, std::memory_order_relaxed);
                    if (rendered == eye)
                        g_eyeRenderAgreed.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
        // Only indexed draws are HUD: a non-indexed one is the scene laid into the same texture (moving it moves the eye view).
        // (2026-12-17, F3) In AER a non-indexed HUD layer -- the ADS reticle layer -- is shifted too (NonIndexedHudLayer).
        // (ROW TRIM, 2026-12-18) and with two views trimmed (the shared shift): the layer is laid out in the trimmed rect like the
        // HUD, so it gets the same vertical move (as in AER, where it moves with the HUD).
        const bool full = what == 'D' || what == 'd';
        if (eye >= 0 && full)
        {
            if ((aerEye >= 0 || eye == kShared) && NonIndexedHudLayer(c, s))
                g_shiftedNonIdx.fetch_add(1, std::memory_order_relaxed);
            else
            {
                g_skippedFull.fetch_add(1, std::memory_order_relaxed);
                eye = -1;
            }
        }
    }
    const Originals& o = g_orig[kind];
    if (eye >= 0)
    {
        float dx = g_fracX[eye].load(std::memory_order_relaxed) * s.vp[0].Width;
        float dy = g_fracY.load(std::memory_order_relaxed) * s.vp[0].Height;
        float newW = 0.0f; // (COLUMN TRIM: the viewport width to give, 0 = the game's)
        if (eye == kShared && g_colShift.load(std::memory_order_relaxed))
        {
            // COLUMN TRIM (2026-12-20, g_colShift above): this draw's view -- by its target's width, else its viewport's, else the
            // context's last pass constants -- and the layout's viewport for it: Wm wide, centred on the half's centre.
            const int w0 = g_colW[0].load(std::memory_order_relaxed), w1 = g_colW[1].load(std::memory_order_relaxed);
            auto byWidth = [&](float w) {
                const bool m0 = std::fabs(w - static_cast<float>(w0)) < 2.0f, m1 = std::fabs(w - static_cast<float>(w1)) < 2.0f;
                return m0 != m1 ? (m0 ? 0 : 1) : -1;
            };
            int view = byWidth(static_cast<float>(s.rtW));
            if (view < 0)
                view = byWidth(s.vp[0].Width);
            if (view < 0 && w0 == w1)
                view = aerconst::ContextView(c);
            const float wm = static_cast<float>(g_colWm.load(std::memory_order_relaxed));
            const float halfW = static_cast<float>(g_colHalfW.load(std::memory_order_relaxed));
            dx = g_fracX[kShared].load(std::memory_order_relaxed) * wm; // (the HUD offset X, of the layout's width: aermark's 0.02 / NDC)
            if (view >= 0 && wm > 0.0f)
            {
                dx += halfW * 0.5f - static_cast<float>(g_colX0[view].load(std::memory_order_relaxed)) - wm * 0.5f;
                if (std::fabs(s.vp[0].Width - wm) >= 0.5f)
                    newW = wm;
                g_colShifted[view].fetch_add(1, std::memory_order_relaxed);
            }
            else
                g_colNoView.fetch_add(1, std::memory_order_relaxed);
        }
        if (eye == kShared)
        {
            // (ROW TRIM) whole pixels: the game rounds its layout's core position ((int)(v + 0.5), GRB.exe+B165A0), so -k/2 rows
            // rounded away from zero lands the HUD on the row it had before the trim (k odd: the half row the layout gained)
            dx = std::round(dx);
            dy = std::round(dy);
        }
        if (s.applied != eye + 1 || s.appliedDx != dx || s.appliedDy != dy || s.appliedW != newW)
        {
            D3D11_VIEWPORT v = s.vp[0];
            // (COLUMN TRIM) the layout's width: NDC over Wm, so a pixel p of the game's viewport goes to x + dx + (p - x) Wm / w
            const float scaleX = newW > 0.0f && v.Width > 0.0f ? newW / v.Width : 1.0f;
            v.TopLeftX += dx;
            v.TopLeftY += dy;
            if (newW > 0.0f)
                v.Width = newW;
            o.viewports(c, 1, &v);
            if (s.nsc)
            {
                D3D11_RECT r[2];
                for (UINT k = 0; k < s.nsc && k < 2; ++k)
                {
                    r[k] = s.sc[k];
                    if (newW > 0.0f)
                    {
                        const float x0 = s.vp[0].TopLeftX;
                        r[k].left = static_cast<LONG>(std::lround(x0 + (static_cast<float>(r[k].left) - x0) * scaleX));
                        r[k].right = static_cast<LONG>(std::lround(x0 + (static_cast<float>(r[k].right) - x0) * scaleX));
                    }
                    r[k].left += static_cast<LONG>(std::lround(dx));
                    r[k].right += static_cast<LONG>(std::lround(dx));
                    r[k].top += static_cast<LONG>(std::lround(dy));
                    r[k].bottom += static_cast<LONG>(std::lround(dy));
                }
                o.scissors(c, s.nsc < 2 ? s.nsc : 2, r);
            }
            s.applied = eye + 1;
            s.appliedDx = dx;
            s.appliedDy = dy;
            s.appliedW = newW;
        }
        g_shifted.fetch_add(1, std::memory_order_relaxed);
        if (eye == kShared)
        {
            g_shiftedShared.fetch_add(1, std::memory_order_relaxed); // (ROW TRIM: both views' draws)
            if (g_sharedShiftRes.load(std::memory_order_relaxed) != s.rtRes)
                g_sharedShiftRes.store(s.rtRes, std::memory_order_relaxed); // (TwoViewShifting: this target is being shifted)
        }
        else
            g_shiftedEye[eye & 1].fetch_add(1, std::memory_order_relaxed); // (F4: per eye)
    }
    else if (s.applied)
        Restore(c, s, o);
    if (dumping)
    {
        const unsigned i = g_recCount.fetch_add(1, std::memory_order_relaxed);
        if (i < kRecMax)
        {
            Rec& r = g_rec[i];
            r.seq = g_seq.fetch_add(1, std::memory_order_relaxed);
            r.slot = SlotOf(s);
            r.kind = what;
            r.a0 = a0;
            r.a1 = a1;
            r.a2 = a2;
            r.x = s.nvp ? s.vp[0].TopLeftX : -1.0f;
            r.y = s.nvp ? s.vp[0].TopLeftY : -1.0f;
            r.w = s.nvp ? s.vp[0].Width : -1.0f;
            r.h = s.nvp ? s.vp[0].Height : -1.0f;
            r.vs = s.vs;
            r.ps = s.ps;
            r.rtRes = s.rtRes;
            r.rtW = s.rtW;
            r.rtH = s.rtH;
            r.rtFmt = s.rtFmt;
            ID3D11Resource* back = g_back.load(std::memory_order_relaxed);
            r.onBack = back && s.rtRes == back;
            r.shifted = eye + 1;
            r.nsc = static_cast<int>(s.nsc);
            for (int k = 0; k < kSrvs; ++k)
            {
                r.srvRes[k] = nullptr;
                r.srvW[k] = r.srvH[k] = r.srvFmt[k] = 0;
                if ((r.onBack || onUi) && s.srv[k]) // (2026-12-10: and the UI-target draws: which textures the world markers use)
                {
                    ID3D11Resource* res = nullptr;
                    s.srv[k]->GetResource(&res);
                    if (res)
                    {
                        r.srvRes[k] = res;
                        TexInfo(res, &r.srvW[k], &r.srvH[k], &r.srvFmt[k]);
                        res->Release();
                    }
                }
            }
        }
    }
}

// SOFT MASKS PER EYE (2026-12-23, user: "Fix it"; FUNCTION_MAP.md "The census, read" -> "Observation"). The Phoenix pixel shaders
// (TexturedAB, DistanceFieldAB, TexturedAB_AlphaTest, TexturedAdd) clip with up to 8 soft masks: cb8 = SoftMaskCount (16 bytes),
// cb9 = SoftMaskParams0..3[8] (512 bytes); Params0[i] / Params1[i] are rows (a, b, c) on (SV_Position.x, .y, 1) -> the mask's u /
// v, pixels outside 0..1 discarded. BeforeDraw moves a HUD draw by its viewport only, so SV_Position moved and the rows didn't: a
// masked draw (195 of 2921 in the census -- the objective tracker's rows) was clipped where it used to be, ~399 / 341 px off.
// Here, for a draw BeforeDraw has shifted (s.applied: per eye, AER, the row / column trim's shared shift) whose context has
// SoftMaskCount > 0 written and the Phoenix cb8 / cb9 bound: our own copy of cb9 with the rows remapped is bound for that draw
// and the game's binding put back right after it (before hudcap's replay, which reads the game's). The shift is p' = p sx + t
// (x: sx = the column trim's width ratio, tx = x0 + dx - x0 sx; y: sy = 1, ty = dy), so a row (a, b, c) becomes (a / sx, b,
// c - a tx / sx - b ty) -- hudcap's replay remap generalised. Params2 / 3 act on u / v: unchanged.
//  - THE BUFFERS: the two singletons, learnt from a shifted indexed UI-target draw's slots 8 / 9 by size (16 / 512, constant
//    buffers; a Phoenix_ pixel shader when the names are read) and re-checked every 256th shifted draw (re-made: learnt again).
//  - THEIR CONTENTS: the game writes them whole with UpdateSubresource (the census) -- copied by OnConstantsUpdate (suntiles.cpp's
//    detour) per context, valid until the context's list ends (FinishCommandList / ExecuteCommandList), else the last write on
//    any context (one deferred context a frame records the HUD; a buffer written in an earlier frame's list still holds it).
//  - OURS: one 512-byte constant buffer per context slot (made on first use), updated with UpdateSubresource on the context
//    recording the draw, right before it -- ordered with the draw in that context's command list. All of it inside a
//    dlss::Guard (the mod's own D3D work: every detour lets it straight through). Phoenix draws are DrawIndexed only (the
//    census), so only DrawIndexedDetour does this. Cost: masked + shifted draws only; the rest one bool test.
namespace softmask {
std::atomic<ID3D11Resource*> g_cb8{nullptr}, g_cb9{nullptr}; // the Phoenix pixel constants (compared only)
std::atomic<unsigned> g_gen{1};                              // moved on at each (re)learn: older copies don't count
std::atomic<unsigned> g_learnTick{0};
std::atomic<long long> g_remapped{0}, g_noCopy{0}, g_ranged{0}; // (the 10 s log)
// the last write on any context (g_anyMutex; g_anyCount lock-free: -1 = not known)
std::mutex g_anyMutex;
float g_anyRows[128] = {};
bool g_anyRowsOk = false;
std::atomic<long long> g_anyCount{-1};

bool IsCb(ID3D11Buffer* b, UINT size)
{
    D3D11_BUFFER_DESC d{};
    b->GetDesc(&d);
    return d.ByteWidth == size && (d.BindFlags & D3D11_BIND_CONSTANT_BUFFER);
}

// A shifted indexed draw into the UI target: the two buffers learnt (the first draw, then every 64th until known; every 256th
// after, in case the game re-made them).
void Learn(ID3D11DeviceContext* c, const Ctx& s)
{
    ID3D11Resource* const known9 = g_cb9.load(std::memory_order_relaxed);
    if ((g_learnTick.fetch_add(1, std::memory_order_relaxed) & (known9 ? 255u : 63u)) != 0)
        return;
    ID3D11Buffer* b[2] = {};
    c->PSGetConstantBuffers(8, 2, b);
    if (b[0] && b[1] && (static_cast<ID3D11Resource*>(b[0]) != g_cb8.load(std::memory_order_relaxed) || static_cast<ID3D11Resource*>(b[1]) != known9) &&
        IsCb(b[0], 16) && IsCb(b[1], 512))
    {
        const char* name = nvg::ShaderNamesReady() ? nvg::ShaderName(s.ps) : nullptr;
        if (!name || strncmp(name, "Phoenix_", 8) == 0)
        {
            {
                std::lock_guard<std::mutex> lock(g_anyMutex);
                g_anyRowsOk = false;
                g_anyCount.store(-1, std::memory_order_relaxed);
                g_gen.fetch_add(1, std::memory_order_relaxed);
                g_cb8.store(b[0], std::memory_order_relaxed);
                g_cb9.store(b[1], std::memory_order_relaxed);
            }
            static std::atomic<int> logs{0};
            if (logs.fetch_add(1, std::memory_order_relaxed) < 8)
                BPVR_LOG("hud per eye: soft masks: the Phoenix cb8 = %p (SoftMaskCount), cb9 = %p (mask rows)%s -- masked HUD draws get their rows "
                         "remapped for the shift",
                         static_cast<void*>(b[0]), static_cast<void*>(b[1]), known9 ? " (re-made)" : "");
        }
    }
    for (ID3D11Buffer* x : b)
        if (x)
            x->Release();
}

// The soft-mask count / rows this draw reads: this context's write in its list, else the last write anywhere.
bool CountOf(const Ctx& s, unsigned gen, unsigned* count)
{
    if (s.mask8Ok && s.mask8Gen == gen)
    {
        *count = s.maskCount;
        return true;
    }
    const long long any = g_anyCount.load(std::memory_order_relaxed);
    if (any < 0)
        return false;
    *count = static_cast<unsigned>(any);
    return true;
}
bool RowsOf(const Ctx& s, unsigned gen, float* rows)
{
    if (s.mask9Ok && s.mask9Gen == gen)
    {
        memcpy(rows, s.mask9, sizeof(s.mask9));
        return true;
    }
    std::lock_guard<std::mutex> lock(g_anyMutex);
    if (!g_anyRowsOk)
        return false;
    memcpy(rows, g_anyRows, sizeof(g_anyRows));
    return true;
}

ID3D11Buffer* Own(ID3D11DeviceContext* c, Ctx& s)
{
    if (s.maskOwn || s.maskOwnFailed)
        return s.maskOwn;
    ID3D11Device* dev = nullptr;
    c->GetDevice(&dev);
    D3D11_BUFFER_DESC d{};
    d.ByteWidth = 512;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    const HRESULT hr = dev ? dev->CreateBuffer(&d, nullptr, &s.maskOwn) : E_FAIL;
    if (dev)
        dev->Release();
    if (FAILED(hr) || !s.maskOwn)
    {
        s.maskOwn = nullptr;
        s.maskOwnFailed = true;
        BPVR_LOG("hud per eye: soft masks: our cb9 copy couldn't be made (0x%08lX) -- masked HUD draws on this context keep the game's rows",
                 static_cast<unsigned long>(hr));
    }
    return s.maskOwn;
}

// Before the game's DrawIndexed (not skipped): our remapped cb9 bound when the draw is shifted and masked. True = MaskAfter needed.
bool Before(ID3D11DeviceContext* c, Ctx& s)
{
    if (!s.applied || s.nvp < 1)
        return false;
    dlss::Guard guard; // (the mod's own D3D work: the detours let it straight through)
    Learn(c, s);
    ID3D11Resource* const c9 = g_cb9.load(std::memory_order_relaxed);
    if (!c9)
        return false;
    const unsigned gen = g_gen.load(std::memory_order_relaxed);
    unsigned count = 0;
    if (!CountOf(s, gen, &count) || count == 0)
        return false; // (no mask -- or never written since learnt: the game's rows, as before)
    ID3D11Buffer* b[2] = {};
    UINT first[2] = {}, num[2] = {};
    ID3D11DeviceContext1* c1 = nullptr;
    if (FAILED(c->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&c1))))
        c1 = nullptr;
    if (c1)
        c1->PSGetConstantBuffers1(8, 2, b, first, num);
    else
        c->PSGetConstantBuffers(8, 2, b);
    auto release = [&] {
        for (ID3D11Buffer* x : b)
            if (x)
                x->Release();
        if (c1)
            c1->Release();
    };
    if (static_cast<ID3D11Resource*>(b[0]) != g_cb8.load(std::memory_order_relaxed) || static_cast<ID3D11Resource*>(b[1]) != c9)
    {
        release(); // (not the Phoenix constants bound: not a Phoenix draw)
        return false;
    }
    if (first[1] != 0)
    {
        g_ranged.fetch_add(1, std::memory_order_relaxed); // (bound at an offset: the rows aren't where the copy has them)
        release();
        return false;
    }
    float rows[128];
    ID3D11Buffer* own = Own(c, s);
    if (!own || !RowsOf(s, gen, rows))
    {
        g_noCopy.fetch_add(1, std::memory_order_relaxed);
        release();
        return false;
    }
    // the shift BeforeDraw bound: p' = p sx + t (COLUMN TRIM: x scaled about the game's left edge x0 to the layout's width)
    const D3D11_VIEWPORT& g = s.vp[0];
    const float sx = s.appliedW > 0.0f && g.Width > 0.0f ? s.appliedW / g.Width : 1.0f;
    const float tx = g.TopLeftX + s.appliedDx - g.TopLeftX * sx;
    const float ty = s.appliedDy;
    for (int row = 0; row < 16; ++row) // (Params0 rows 0..7, Params1 rows 8..15; all 8 -- rows past the count are unused)
    {
        float* q = rows + 4 * row;
        const float a = q[0], bb = q[1];
        q[0] = a / sx;
        q[2] = q[2] - a * tx / sx - bb * ty;
    }
    c->UpdateSubresource(own, 0, nullptr, rows, 0, 0);
    c->PSSetConstantBuffers(9, 1, &own);
    s.maskBound = true;
    s.maskGame = b[1]; // (its reference kept until MaskAfter)
    s.maskC1 = c1;
    s.maskFirst = first[1];
    s.maskNum = num[1];
    if (b[0])
        b[0]->Release();
    g_remapped.fetch_add(1, std::memory_order_relaxed);
    return true;
}

// Right after the game's draw: the game's cb9 binding back (as it was bound, with its range where it had one).
void After(ID3D11DeviceContext* c, Ctx& s)
{
    if (!s.maskBound)
        return;
    dlss::Guard guard;
    ID3D11Buffer* g = s.maskGame;
    if (s.maskC1)
        s.maskC1->PSSetConstantBuffers1(9, 1, &g, &s.maskFirst, &s.maskNum);
    else
        c->PSSetConstantBuffers(9, 1, &g);
    if (s.maskGame)
        s.maskGame->Release();
    if (s.maskC1)
        s.maskC1->Release();
    s.maskGame = nullptr;
    s.maskC1 = nullptr;
    s.maskBound = false;
}

// A context's list ended (FinishCommandList) or another list ran on it (ExecuteCommandList): its own copies no longer say what
// the buffers hold when its next draws run.
void EndOfList(Ctx& s)
{
    s.mask8Ok = s.mask9Ok = false;
}
} // namespace softmask

// DEPTH OF FIELD IN SCENES (2026-12-17; nvg.cpp kBokehNames). The conversation blur in third person is the game's bokeh depth
// of field, run by the dialogue camera's shot: BokehDOFWeight (t1 = the scene) -> BokehBlur1AB (two targets) -> BokehBlur2
// (the blurred colour). The 12-17 log: third-person talks drew 19 full-screen passes (16 listed; the 3 hidden ones the bokeh by
// their draw counts), third-person-off talks 16; the 12-16 log named BokehDOFWeight_ps and BokehBlur2_ps there, never in play.
// The pass learnt as "the backdrop" (5944C1A4341D9F70) was TextureMulColor_ps, drawn in every conversation, blur or not -- so
// skipping it never helped. Here the chain is followed by resource, across contexts: the Weight's RT0 -> its t1 (the scene,
// referenced); Blur1AB's RT0 / RT1 -> the scene of its t1; Blur2's scene = the scene of its t1 (8 links, dropped after 2
// Presents). With the gate on -- in a conversation / cutscene "1st person + scenes: depth blur" off (settings::kDepthRangeBlur),
// elsewhere first person with "Depth of field" off -- Blur2's draw is skipped when it blends over its target (RT0 blend on) or
// writes the scene itself (in place); else, when its target is the scene's size with 1 sample, drawn with the mod's copy shader
// (shaders/bokeh_copy.hlsl: the scene at t0, the same pixel) -- the sharp picture where the blur would be -- and the game's pixel
// shader and t0 put back after (through the originals: the mirror stays the game's); else left, logged. Weight and Blur1AB always
// draw (their targets aren't shown). One line per pass per scene (40 a session) and a summary at each scene's end (OnPresent).
namespace bokehdof {
struct Link
{
    ID3D11Resource* out = nullptr;             // a pass's target (compared only)
    ID3D11ShaderResourceView* scene = nullptr; // the scene it came from (referenced)
    ID3D11Resource* sceneRes = nullptr;        // (kept alive by the view)
    unsigned present = 0;                      // g_presentCount when linked
};
constexpr int kLinks = 8;
const char* const kStageNames[4] = {"", "BokehDOFWeight", "BokehBlur1AB", "BokehBlur2"};
std::mutex g_mutex;
Link g_links[kLinks];
std::atomic<long long> g_draws[4] = {}; // [1] weight, [2] blur 1, [3] blur 2 -- this scene
std::atomic<long long> g_replaced{0}, g_skipped{0}, g_left{0};
std::atomic<unsigned long long> g_lastDoneAt{0}; // (RecentBokehReplaced: replaced or skipped)
std::atomic<int> g_scene{0}, g_lines{0}, g_summaries{0};
std::atomic<int> g_loggedScene[4] = {-1, -1, -1, -1};
std::atomic<ID3D11PixelShader*> g_copyPs{nullptr};
std::mutex g_createMutex;
bool g_createFailed = false;

// A bound view's resource, by pointer only (the bound view keeps it alive while the caller holds the view).
ID3D11Resource* ResOf(ID3D11View* v)
{
    if (!v)
        return nullptr;
    ID3D11Resource* r = nullptr;
    v->GetResource(&r);
    if (r)
        r->Release();
    return r;
}

bool TexDesc(ID3D11Resource* r, D3D11_TEXTURE2D_DESC* d)
{
    ID3D11Texture2D* t = nullptr;
    if (!r || FAILED(r->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))) || !t)
        return false;
    t->GetDesc(d);
    t->Release();
    return true;
}

void Describe(ID3D11Resource* r, char* out, size_t n)
{
    D3D11_TEXTURE2D_DESC d{};
    if (!r)
        snprintf(out, n, "none");
    else if (TexDesc(r, &d))
        snprintf(out, n, "%p %ux%u fmt %u x%u", static_cast<void*>(r), d.Width, d.Height, d.Format, d.SampleDesc.Count);
    else
        snprintf(out, n, "%p (not a 2D texture)", static_cast<void*>(r));
}

void AddLink(ID3D11Resource* out, ID3D11ShaderResourceView* scene, ID3D11Resource* sceneRes, unsigned present)
{
    if (!out || !scene || out == sceneRes)
        return;
    std::lock_guard<std::mutex> lock(g_mutex);
    int slot = -1;
    for (int i = 0; i < kLinks && slot < 0; ++i)
        if (g_links[i].out == out)
            slot = i;
    for (int i = 0; i < kLinks && slot < 0; ++i)
        if (!g_links[i].out)
            slot = i;
    if (slot < 0)
    {
        slot = 0; // (the oldest)
        for (int i = 1; i < kLinks; ++i)
            if (present - g_links[i].present > present - g_links[slot].present)
                slot = i;
    }
    Link& l = g_links[slot];
    scene->AddRef();
    if (l.scene)
        l.scene->Release();
    l.out = out;
    l.scene = scene;
    l.sceneRes = sceneRes;
    l.present = present;
}

// The scene a pass's input came from (its view referenced for the caller), false: not linked.
bool SceneOf(ID3D11Resource* in, ID3D11ShaderResourceView** scene, ID3D11Resource** sceneRes)
{
    if (!in)
        return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    for (Link& l : g_links)
        if (l.out == in && l.scene)
        {
            l.scene->AddRef();
            *scene = l.scene;
            *sceneRes = l.sceneRes;
            return true;
        }
    return false;
}

// At Present: links older than 2 Presents let go.
void Expire(unsigned present)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    for (Link& l : g_links)
        if (l.out && present - l.present > 2)
        {
            if (l.scene)
                l.scene->Release();
            l = Link{};
        }
}

ID3D11PixelShader* CopyPs(ID3D11DeviceContext* c)
{
    if (ID3D11PixelShader* p = g_copyPs.load(std::memory_order_acquire))
        return p;
    std::lock_guard<std::mutex> lock(g_createMutex);
    if (ID3D11PixelShader* p = g_copyPs.load(std::memory_order_acquire))
        return p;
    if (g_createFailed)
        return nullptr;
    ID3D11Device* dev = nullptr;
    c->GetDevice(&dev);
    ID3D11PixelShader* ps = nullptr;
    const HRESULT hr = dev ? dev->CreatePixelShader(g_bokehCopyPs, sizeof(g_bokehCopyPs), nullptr, &ps) : E_FAIL;
    if (dev)
        dev->Release();
    if (FAILED(hr) || !ps)
    {
        g_createFailed = true;
        BPVR_LOG("depth of field (scenes): the copy shader couldn't be made (0x%08lX) -- the bokeh is left as the game draws it", static_cast<unsigned long>(hr));
        return nullptr;
    }
    g_copyPs.store(ps, std::memory_order_release); // (kept for the session)
    return ps;
}

// A scene starts or ends (OnPresent): this scene's counts from 0, each pass logged again.
void NextScene()
{
    for (auto& d : g_draws)
        d.store(0, std::memory_order_relaxed);
    g_replaced.store(0);
    g_skipped.store(0);
    g_left.store(0);
    g_scene.fetch_add(1);
}
} // namespace bokehdof

// The game's BokehBlur2 draw made with the copy shader and the scene at t0 instead; the game's pixel shader and t0 back after.
template <int K>
bool BokehCopyDraw(ID3D11DeviceContext* c, ID3D11ShaderResourceView* scene, UINT count, UINT start)
{
    ID3D11PixelShader* ps = bokehdof::CopyPs(c);
    if (!ps)
        return false;
    ID3D11PixelShader* prevPs = nullptr;
    ID3D11ShaderResourceView* prevT0 = nullptr;
    c->PSGetShader(&prevPs, nullptr, nullptr); // (the real binding: a thermal-mode copy, if PsDetour bound one, comes back too)
    c->PSGetShaderResources(0, 1, &prevT0);
    g_orig[K].ps(c, ps, nullptr, 0);
    g_orig[K].psSrv(c, 0, 1, &scene);
    const auto nvgTok = nvgcut::BeforeOtherDraw(c);
    g_orig[K].draw(c, count, start);
    nvgcut::AfterOtherDraw(c, nvgTok);
    g_orig[K].psSrv(c, 0, 1, &prevT0);
    g_orig[K].ps(c, prevPs, nullptr, 0);
    if (prevT0)
        prevT0->Release();
    if (prevPs)
        prevPs->Release();
    return true;
}

// DrawDetour: true = the game's draw is not to be made (skipped, or the copy made in its place).
template <int K>
bool BokehDraw(ID3D11DeviceContext* c, UINT count, UINT start)
{
    using namespace bokehdof;
    Ctx& s = Get(c);
    const int stage = nvg::BokehStage(s.ps);
    if (stage <= 0 || stage > 3)
        return false;
    g_draws[stage].fetch_add(1, std::memory_order_relaxed);
    const bool inScene = settings::gConversation || bpvr::game::CutsceneOn();
    const bool gate = inScene ? !settings::kDepthRangeBlur : (settings::FirstPersonFeatures() && !settings::kDepthOfField);
    const unsigned present = g_presentCount.load(std::memory_order_relaxed);
    ID3D11RenderTargetView* rtv[2] = {};
    c->OMGetRenderTargets(2, rtv, nullptr);
    ID3D11ShaderResourceView* t1 = nullptr;
    c->PSGetShaderResources(1, 1, &t1);
    ID3D11Resource* rt0 = ResOf(rtv[0]);
    ID3D11Resource* rt1 = ResOf(rtv[1]);
    ID3D11Resource* t1Res = ResOf(t1);
    bool drop = false;
    int blend = -1;
    const char* what = "";
    if (stage == 1)
    {
        if (rt0 && t1)
        {
            AddLink(rt0, t1, t1Res, present);
            what = "linked: its t1 is the scene";
        }
        else
            what = "NOT linked (no RT0 or t1)";
    }
    else
    {
        ID3D11ShaderResourceView* sc = nullptr;
        ID3D11Resource* scRes = nullptr;
        const bool linked = SceneOf(t1Res, &sc, &scRes);
        if (stage == 2)
        {
            if (linked)
            {
                AddLink(rt0, sc, scRes, present);
                AddLink(rt1, sc, scRes, present);
                what = "linked to its t1's scene";
            }
            else
                what = "NOT linked: its t1 isn't a weight pass's target";
        }
        else
        {
            ID3D11BlendState* bs = nullptr;
            float factor[4] = {};
            UINT mask = 0;
            c->OMGetBlendState(&bs, factor, &mask);
            D3D11_BLEND_DESC bd{};
            if (bs)
            {
                bs->GetDesc(&bd);
                bs->Release();
            }
            blend = bd.RenderTarget[0].BlendEnable ? 1 : 0;
            D3D11_TEXTURE2D_DESC od{}, sd{};
            if (!gate)
            {
                what = inScene ? "left: \"1st person + scenes: depth blur\" is on" : "left: depth of field on, or not first person";
                g_left.fetch_add(1, std::memory_order_relaxed);
            }
            else if (!linked)
            {
                what = "NOT replaced: its t1 isn't linked to a scene (left)";
                g_left.fetch_add(1, std::memory_order_relaxed);
            }
            else if (blend)
            {
                drop = true;
                what = "skipped (it blends over its target)";
                g_skipped.fetch_add(1, std::memory_order_relaxed);
            }
            else if (rt0 == scRes)
            {
                drop = true;
                what = "skipped (in place: it writes the scene itself)";
                g_skipped.fetch_add(1, std::memory_order_relaxed);
            }
            else if (!rt0 || rt1 == scRes)
            {
                what = "NOT replaced: no RT0, or the scene is bound as its RT1 (left)";
                g_left.fetch_add(1, std::memory_order_relaxed);
            }
            else if (TexDesc(rt0, &od) && TexDesc(scRes, &sd) && od.Width == sd.Width && od.Height == sd.Height && od.SampleDesc.Count == 1 &&
                     sd.SampleDesc.Count == 1)
            {
                if (BokehCopyDraw<K>(c, sc, count, start))
                {
                    drop = true;
                    what = "REPLACED by the sharp scene";
                    g_replaced.fetch_add(1, std::memory_order_relaxed);
                }
                else
                {
                    what = "NOT replaced: the copy shader couldn't be made (left)";
                    g_left.fetch_add(1, std::memory_order_relaxed);
                }
            }
            else
            {
                what = "NOT replaced: its target isn't the scene's size (left)";
                g_left.fetch_add(1, std::memory_order_relaxed);
            }
            if (drop)
                g_lastDoneAt.store(GetTickCount64(), std::memory_order_relaxed);
        }
        if (sc)
            sc->Release();
    }
    // One line per pass per scene (and per play stretch between scenes), 40 a session.
    const int sceneNo = g_scene.load(std::memory_order_relaxed);
    if (g_loggedScene[stage].exchange(sceneNo) != sceneNo && g_lines.fetch_add(1, std::memory_order_relaxed) < 40)
    {
        char rtText[96], t1Text[96];
        Describe(rt0, rtText, sizeof(rtText));
        Describe(t1Res, t1Text, sizeof(t1Text));
        const char* name = nvg::ShaderName(s.ps);
        BPVR_LOG("depth of field (scenes): %s draw '%c' %u verts, RT0 %s, t1 %s, blend %d -- %s", *name ? name : kStageNames[stage], 'D', count, rtText, t1Text,
                 blend, what);
    }
    for (auto* r : rtv)
        if (r)
            r->Release();
    if (t1)
        t1->Release();
    return drop;
}

// DLSS / DLAA (2026-12-18; dlss.cpp, settings::kDlss; user: "have another task implementing DLSS, turned off by default" / "also
// try implementing DLAA separate, to see which has a better effect"). These hooks feed dlss.cpp:
//  - OWN WORK: every detour here passes a call made inside the mod's DLSS / NGX work (dlss::InOwnWork, a thread-local flag)
//    straight to D3D -- NGX's own state changes and the mod's copy draw are neither the game's state nor its draws (the context
//    state they change is put back inside that work, so Ctx stays the game's).
//  - RECORD TIME, only while dlss::Wanted() (the setting on, nothing failed): each game draw noted (NoteWork; the dispatches
//    from culltrace.cpp's hook), each target bind (NoteTargets: here OMSetRenderTargetsAndUnorderedAccessViews, rendersize.cpp's
//    OMSetRenderTargets, culltrace.cpp's CSSetUnorderedAccessViews), and the game's TAA draw (IsTaaDraw), right after which
//    dlss::AfterTaaDraw runs on its context.
//  - LIST BOUNDARIES, always (a record taken just before the setting went off is still handed on and released): ClearState,
//    a successful FinishCommandList (the list it returned), ExecuteCommandList on the immediate context (before and after the
//    list runs: NGX's evaluate happens there).
// The game's TAA draw: the context's game pixel shader (s.ps -- the game's even while the TAA history copy is bound) is one of
// the shader container's TemporalAA_*_ps exports (nvg::ShaderName, by its bytecode id), inside a TAA run on this thread (taa.cpp
// Hook3: taa::CurrentRunJitter). The run check first (a thread-local read): the name look-up takes a lock, so it runs only for
// the few draws inside a TAA run.
bool IsTaaDraw(const Ctx& s)
{
    taa::RunJitter rj;
    if (!s.ps || !taa::CurrentRunJitter(&rj))
        return false;
    return strncmp(nvg::ShaderName(s.ps), "TemporalAA_", 11) == 0;
}
// (DLSS / DLAA + FRAME SYNTHESIS, 2026-12-19) right after the game's TAA draw on its context: DLSS's record / copy draw, then the
// synthesis's depth capture (fs.h; each returns at once when not wanted).
void AfterTaaDrawAll(ID3D11DeviceContext* c)
{
    dlss::AfterTaaDraw(c);
    fs::AfterTaaDraw(c);
}
// (DLSS / DLAA) A game draw: noted while DLSS is wanted; true = it is the game's TAA draw (dlss::AfterTaaDraw after it).
// (2026-12-18, VELOCITY G-BUFFER CB2, rendersize.cpp; diagnostic C of the AER same-eye motion vectors build: once per AER start,
// the game's TAA draw reports whether its t14 is the G-buffer's RT5 -- one relaxed load per draw otherwise. Read only. 2026-12-18
// review: while it waits, the thread-local TAA run test first -- the context look-up only for the draws inside a TAA run; with
// no TAA in the session the wait never ends.)
bool DlssNoteDraw(ID3D11DeviceContext* c)
{
    if (rendersize::MvTaaCheckPending())
    {
        taa::RunJitter rj;
        if (taa::CurrentRunJitter(&rj) && IsTaaDraw(Get(c)))
            rendersize::OnMvTaaDraw(c);
    }
    if (!dlss::Wanted())
        return fs::CaptureWanted() && IsTaaDraw(Get(c)); // (FRAME SYNTHESIS, fs.h 2026-12-19: the TAA draw feeds the depth capture too)
    dlss::NoteWork(c);
    return IsTaaDraw(Get(c));
}

// GAME HUD SCREENS (hudcap.h; 2026-12-23, user: "We need to find the actual hud object and use those panels to populate our wrist
// screen, not what we're currently doing"). PER-ELEMENT REPLAY: an indexed draw into the UI target whose game viewport is the whole
// target (the HUD's; hudeye's own shift may be bound -- hudcap reads the bound state and puts it back) goes to hudcap BEFORE the
// game's draw: kHudSkip = an element shown on the wrist screen with "Hide those parts in the view" (the game's draw left out of
// the eyes), kHudReplay = drawn once more into the wrist panel right after (hudcap::Replay, inside its own dlss::Guard: the rest of
// the mod's detours let its calls straight through). Off: one atomic. (The first build's duplicate-everything capture, the scene
// lay-in's save and the composite's copy-back are gone.)
unsigned GameHudDraw(ID3D11DeviceContext* c, unsigned count, unsigned start, int base)
{
    Ctx& s = Get(c);
    if (!s.rtRes || !IsUiTarget(s.rtRes) || s.nvp != 1 || !s.rtW || !s.rtH)
        return 0;
    const D3D11_VIEWPORT& v = s.vp[0];
    if (std::fabs(v.Width - static_cast<float>(s.rtW)) > 2.0f || std::fabs(v.Height - static_cast<float>(s.rtH)) > 2.0f || std::fabs(v.TopLeftX) > 2.0f ||
        std::fabs(v.TopLeftY) > 2.0f)
    {
        hudcap::NoteNotWhole();
        return 0;
    }
    return hudcap::OnHudDraw(c, s.rtW, s.rtH, count, start, base);
}

// PHOENIX HUD CENSUS (2026-12-23, phoenixcensus.h; Diagnostics "Phoenix HUD census"): while a census runs (one atomic otherwise),
// the draw with what this context has bound -- the census keeps the UI-target indexed draws and the Phoenix_* ones. After
// BeforeDraw (the bound viewport is the shifted one; the context's own is passed as the game's).
void CensusDraw(ID3D11DeviceContext* c, char kind, unsigned count, unsigned start, int base, unsigned inst)
{
    if (!phoenixcensus::Capturing())
        return;
    Ctx& s = Get(c);
    phoenixcensus::OnDraw(c, SlotOf(s), kind, count, start, base, inst, s.vs, s.ps, s.rtRes, IsUiTarget(s.rtRes), s.rtW, s.rtH, s.rtFmt,
                          s.nvp ? &s.vp[0] : nullptr);
}

template <int K>
void STDMETHODCALLTYPE VsDetour(ID3D11DeviceContext* c, ID3D11VertexShader* sh, ID3D11ClassInstance* const* ci, UINT n)
{
    if (dlss::InOwnWork()) // (DLSS / DLAA: the mod's own work, straight to D3D)
    {
        g_orig[K].vs(c, sh, ci, n);
        return;
    }
    Get(c).vs = sh;
    g_orig[K].vs(c, sh, ci, n);
}
template <int K>
void STDMETHODCALLTYPE PsDetour(ID3D11DeviceContext* c, ID3D11PixelShader* sh, ID3D11ClassInstance* const* ci, UINT n)
{
    if (dlss::InOwnWork()) // (DLSS / DLAA: the mod's own work, straight to D3D)
    {
        g_orig[K].ps(c, sh, ci, n);
        return;
    }
    Get(c).ps = sh;
    nvg::OnPixelShader(sh); // NIGHT VISION: the game's NV shader in use
    aerconst::OnShaderBound(sh); // (AER CONSTANTS: temporal pass census)
    vrs::OnPixelShader(c, sh); // (VRS: ALPHA-TESTED AT FULL RATE, 2026-12-18: the viewport rate per bound shader, G-buffer contexts only)
    // TAA HISTORY IN MOTION (settings::kTaaMotionHistory, 2026-12-18): the TAA shader's patched copy (its motion weight halved /
    // quartered) in place of the game's; the context keeps the game's as bound (s.ps above), as the vignette's twin does.
    if (settings::kTaaMotionHistory)
        if (ID3D11PixelShader* copy = nvg::TaaHistoryShader(sh))
        {
            g_orig[K].ps(c, copy, ci, n);
            return;
        }
    // THERMAL MODES (settings::kThermalMode): the thermal pass's white / black hot copy in place of the game's shader.
    if (settings::kThermalMode)
        if (ID3D11PixelShader* copy = nvg::ThermalModeShader(sh))
        {
            g_orig[K].ps(c, copy, ci, n);
            return;
        }
    // VIGNETTE (settings::kVignette off, 2026-12-17): the tone map's plain twin in place of its vignette variant. The
    // context keeps the game's shader as the one bound (s.ps above), so the lighting pass log and NV split still see it.
    if (!settings::kVignette)
        if (ID3D11PixelShader* plain = nvg::NoVignetteShader(sh))
        {
            g_orig[K].ps(c, plain, ci, n);
            return;
        }
    g_orig[K].ps(c, sh, ci, n);
}
std::atomic<uintptr_t> g_srvVtable{0};
template <int K>
void STDMETHODCALLTYPE PsSrvDetour(ID3D11DeviceContext* c, UINT start, UINT n, ID3D11ShaderResourceView* const* v)
{
    if (dlss::InOwnWork()) // (DLSS / DLAA: the mod's own work, straight to D3D)
    {
        g_orig[K].psSrv(c, start, n, v);
        return;
    }
    if (!g_srvVtable.load(std::memory_order_relaxed) && v && n && v[0])
        g_srvVtable.store(*reinterpret_cast<uintptr_t*>(v[0])); // (MATERIAL SEARCH: tells a shader view apart in game memory)
    Ctx& s = Get(c);
    for (UINT k = 0; k < n; ++k)
        if (start + k < kSrvs)
            s.srv[start + k] = v ? v[k] : nullptr;
    g_orig[K].psSrv(c, start, n, v);
}
// GLASS NEAR THE EYE (glass.h; 2026-12-24, user: "Also try to see if you can narrow down the glass shader for things like the
// optics, sunglasses, etc. If we can either hide that pass or make it more transparent we don't have to worry about hiding the
// optic mesh to see through its"): right before the game's draw, the patched copy of its glass pixel shader bound with the
// original PSSetShader (the context keeps the game's as bound: s.ps); GlassAfter binds the game's back right after the draw.
// Draw time, not PSSetShader time: the scope test needs the vertex shader, which may be bound after the pixel shader. One int
// test while the setting is off. A context past kCtxSlots (the shared overflow Ctx) is left as the game's.
// (2026-12-24, review: bound with the PSSetShader original of the CONTEXT's own code, not g_orig[K] -- a draw slot whose code
// both vtables share runs Detour<0> for a deferred context too, whose PSSetShader may be its own; neither kind's = left, counted.)
PSSetShaderFn PsOrigOf(ID3D11DeviceContext* c)
{
    void* const code = (*reinterpret_cast<void* const* const*>(c))[9];
    for (int k = 0; k < 2; ++k)
        if (code && code == g_psCode[k])
            return g_orig[k].ps;
    return nullptr;
}
// (2026-12-24, THERMAL: COOL YOUR OWN BODY -- thermalown.h: chained here, so its copy rides every path the glass copy does, the
// NVG lens cut's draw included. Glass first, then the heat copy when glass had none: a shader is never both -- glass = 1-2
// targets, heat = the 5-6 target G-buffer -- so one copy per draw. One int test + one atomic load while both are off.)
template <int K>
ID3D11PixelShader* GlassBefore(ID3D11DeviceContext* c, char kind)
{
    const bool glassOn = settings::kGlassNearMode != 0, ownOn = thermalown::Active();
    if ((!glassOn && !ownOn) || !g_orig[K].ps)
        return nullptr;
    Ctx& s = Get(c);
    if (SlotOf(s) < 0)
        return nullptr; // (2026-12-24: the shared overflow Ctx -- its .ps may be another context's, so GlassAfter couldn't bind the game's back)
    ID3D11PixelShader* copy = glassOn ? glass::ForDraw(c, s.vs, s.ps, kind) : nullptr;
    if (!copy && ownOn)
        copy = thermalown::ForDraw(c, s.vs, s.ps, kind);
    if (!copy)
        return nullptr;
    const PSSetShaderFn bind = PsOrigOf(c);
    if (!bind)
    {
        static std::atomic<long long> unmatched{0};
        const long long n = unmatched.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n == 1 || n == 1000 || n == 100000)
            BPVR_LOG("glass / thermal own: a context's PSSetShader (%p) is neither kind's hooked code (%p / %p) -- its swapped draws left as the game's (%lld so far)",
                     (*reinterpret_cast<void* const* const*>(c))[9], g_psCode[0], g_psCode[1], n);
        return nullptr;
    }
    bind(c, copy, nullptr, 0);
    return copy;
}
template <int K>
void GlassAfter(ID3D11DeviceContext* c, ID3D11PixelShader* copy)
{
    if (copy)
        if (const PSSetShaderFn bind = PsOrigOf(c)) // (the same one GlassBefore bound the copy with)
            bind(c, static_cast<ID3D11PixelShader*>(Get(c).ps), nullptr, 0);
}
// (2026-12-24: GLASS NEAR THE EYE on the NVG LENS CUT path -- nvgcut::Draw calls this around the game's own draw; state = the copy)
template <int K>
void GlassAroundCut(ID3D11DeviceContext* c, int phase, void* state)
{
    ID3D11PixelShader** copy = static_cast<ID3D11PixelShader**>(state);
    if (phase == 0)
        *copy = GlassBefore<K>(c, 'X');
    else
    {
        GlassAfter<K>(c, *copy);
        *copy = nullptr;
    }
}
template <int K>
void STDMETHODCALLTYPE DrawIndexedDetour(ID3D11DeviceContext* c, UINT count, UINT start, INT base)
{
    if (dlss::InOwnWork()) // (DLSS / DLAA: the mod's own work, straight to D3D)
    {
        g_orig[K].drawIndexed(c, count, start, base);
        return;
    }
    prof::OnDraw(c, count); // (GPU TIME PER VIEW, prof.h 2026-12-19: the list's tags; TWO IMAGES: a capture before a composite)
    const bool dlssTaa = DlssNoteDraw(c); // (DLSS / DLAA: the draw noted; the TAA's is expected non-indexed, checked here too)
    if (count == 6)
        NoteFinalImage(c, Get(c)); // (FINAL IMAGE: a 6-index quad into the back buffer is a composite too)
    reticlelayer::OnDraw(c, Get(c), 'I', count); // (RETICLE LAYER: its draws)
    BeforeDraw(c, K, 'I', count, start, static_cast<unsigned>(base));
    CensusDraw(c, 'I', count, start, base, 1); // (PHOENIX HUD CENSUS)
    if (nvg::SkipBlurDraw(c, static_cast<ID3D11PixelShader*>(Get(c).ps), count, 'I'))
        return; // CONVERSATION BLUR
    if (const int lv = nvg::LightingVariant(static_cast<ID3D11PixelShader*>(Get(c).ps)); lv >= 0)
        nvg::OnLightingDraw(c, lv, count, 'I');
    // (GAME HUD SCREENS, 2026-12-23: a HUD element's draw -- left out of the eyes when its page is on the wrist screen with "Hide
    // those parts in the view", and drawn once more into the wrist panel when its page is shown)
    const unsigned hud = hudcap::Active() ? GameHudDraw(c, count, start, base) : 0u;
    if (!(hud & hudcap::kHudSkip))
    {
        // (SOFT MASKS PER EYE, 2026-12-23: a shifted, soft-masked HUD draw gets its mask rows remapped for the shift; the game's cb9
        // binding back before hudcap's replay reads it)
        Ctx& ms = Get(c);
        const bool masked = ms.applied && softmask::Before(c, ms);
        const auto nvgTok = nvgcut::BeforeOtherDraw(c); // (NVG LENS CUT: our stencil bit masked out inside a circle's scope)
        ID3D11PixelShader* const glassPs = GlassBefore<K>(c, 'I'); // (GLASS NEAR THE EYE, 2026-12-24)
        g_orig[K].drawIndexed(c, count, start, base);
        GlassAfter<K>(c, glassPs);
        nvgcut::AfterOtherDraw(c, nvgTok);
        if (masked)
            softmask::After(c, ms);
    }
    if (hud & hudcap::kHudReplay)
        hudcap::Replay(c, count, start, base);
    if (dlssTaa)
        AfterTaaDrawAll(c); // (DLSS / DLAA: right after the game's TAA draw, on its context)
}
template <int K>
void STDMETHODCALLTYPE DrawDetour(ID3D11DeviceContext* c, UINT count, UINT start)
{
    if (dlss::InOwnWork()) // (DLSS / DLAA: the mod's own work -- its copy draw included -- straight to D3D)
    {
        g_orig[K].draw(c, count, start);
        return;
    }
    prof::OnDraw(c, count); // (GPU TIME PER VIEW, prof.h 2026-12-19: the list's tags; TWO IMAGES: a capture before a composite)
    const bool dlssTaa = DlssNoteDraw(c); // (DLSS / DLAA: the draw noted; true = the game's TAA draw)
    {
        Ctx& rs = Get(c);
        ID3D11Resource* uiT = g_uiTarget.load(std::memory_order_relaxed);
        if (rs.rtRes && rs.rtRes == uiT)
            reticlelayer::NoteComposite(rs, 'D', count); // (RETICLE LAYER: find it)
        if (count == 6)
            NoteFinalImage(c, rs); // (FINAL IMAGE: the back-buffer composite's eye-sized textures, for the conversation backdrop)
        reticlelayer::OnDraw(c, rs, 'D', count);   // (RETICLE LAYER: its draws)
    }
    BeforeDraw(c, K, 'D', count, start, 0);
    CensusDraw(c, 'D', count, start, 0, 1); // (PHOENIX HUD CENSUS)
    if (SkipConversationBackdrop(Get(c), 'D', count))
        return; // CONVERSATION BACKDROP
    if (BokehDraw<K>(c, count, start))
        return; // DEPTH OF FIELD IN SCENES: the bokeh's last pass skipped, or the sharp scene drawn in its place
    if (nvg::SkipBlurDraw(c, static_cast<ID3D11PixelShader*>(Get(c).ps), count, 'D'))
        return; // CONVERSATION BLUR: the depth range blur's pass dropped
    if (const int lv = nvg::LightingVariant(static_cast<ID3D11PixelShader*>(Get(c).ps)); lv >= 0)
    {
        nvg::OnLightingDraw(c, lv, count, 'D'); // (LIGHTING PASS LOG)
        // (2026-12-25; user: "for the scopes, if nvg's are on can we use the whole nvg affect on them or do we have to have the cut outs
        // of lenses?") OUR SCOPE VIEW's lighting pass -- its target the scope output's size, a square no eye has -- is drawn whole as
        // the game draws it: the full night vision / thermal in the optic, no lens circles (they are the eyes').
        const int scopePx = scoperender::LiveSize();
        const bool scopePass = scopePx > 0 && Get(c).rtW == static_cast<unsigned>(scopePx) && Get(c).rtH == static_cast<unsigned>(scopePx);
        // NV ONLY THROUGH THE LENSES: the NV / thermal lighting inside the lens circles, the normal lighting around them
        if (!scopePass && settings::kNvgLensView && nvg::IsLensVariant(lv) &&
            nvgcut::LensSplitDraw(c, nvg::NormalFor(lv), nullptr, count, start, g_orig[K].draw, g_nvAerEye.load(std::memory_order_relaxed)))
            return;
        // THERMAL COLOUR FILL: the scene rendered normally (thermal flag cleared), the thermal palette inside the lenses
        if (settings::gThermalWanted && nvg::IsFillVariant(lv) &&
            nvgcut::LensSplitDraw(c, nullptr, nvg::ThermalFor(lv), count, start, g_orig[K].draw, g_nvAerEye.load(std::memory_order_relaxed)))
            return;
    }
    const auto nvgTok = nvgcut::BeforeOtherDraw(c);
    g_orig[K].draw(c, count, start);
    nvgcut::AfterOtherDraw(c, nvgTok);
    if (dlssTaa)
        AfterTaaDrawAll(c); // (DLSS / DLAA: right after the game's TAA draw, on its context -- the record, and the copy draw
                            // into its output when the list's inputs were made before it; FRAME SYNTHESIS: then its depth capture)
}
template <int K>
void STDMETHODCALLTYPE DrawIndexedInstancedDetour(ID3D11DeviceContext* c, UINT count, UINT inst, UINT start, INT base, UINT startInst)
{
    if (dlss::InOwnWork()) // (DLSS / DLAA: the mod's own work, straight to D3D)
    {
        g_orig[K].drawIndexedInstanced(c, count, inst, start, base, startInst);
        return;
    }
    prof::OnDraw(c, count); // (GPU TIME PER VIEW, prof.h 2026-12-19)
    const bool dlssTaa = DlssNoteDraw(c); // (DLSS / DLAA: the draw noted; the TAA's is expected non-indexed, checked here too)
    reticlelayer::OnDraw(c, Get(c), 'i', count); // (RETICLE LAYER: its draws)
    BeforeDraw(c, K, 'i', count, start, inst);
    CensusDraw(c, 'i', count, start, base, inst); // (PHOENIX HUD CENSUS)
    const auto nvgTok = nvgcut::BeforeOtherDraw(c);
    ID3D11PixelShader* const glassPs = GlassBefore<K>(c, 'i'); // (GLASS NEAR THE EYE, 2026-12-24)
    g_orig[K].drawIndexedInstanced(c, count, inst, start, base, startInst);
    GlassAfter<K>(c, glassPs);
    nvgcut::AfterOtherDraw(c, nvgTok);
    // (GAME HUD SCREENS: Phoenix draws its HUD with DrawIndexed only -- the census, 2026-12-23 -- so nothing here)
    if (dlssTaa)
        AfterTaaDrawAll(c); // (DLSS / DLAA: right after the game's TAA draw)
}
template <int K>
void STDMETHODCALLTYPE DrawInstancedDetour(ID3D11DeviceContext* c, UINT count, UINT inst, UINT start, UINT startInst)
{
    if (dlss::InOwnWork()) // (DLSS / DLAA: the mod's own work, straight to D3D)
    {
        g_orig[K].drawInstanced(c, count, inst, start, startInst);
        return;
    }
    prof::OnDraw(c, count); // (GPU TIME PER VIEW, prof.h 2026-12-19)
    const bool dlssTaa = DlssNoteDraw(c); // (DLSS / DLAA: the draw noted; the TAA's is expected non-instanced, checked here too)
    reticlelayer::OnDraw(c, Get(c), 'd', count); // (RETICLE LAYER: its draws)
    BeforeDraw(c, K, 'd', count, start, inst);
    CensusDraw(c, 'd', count, start, 0, inst); // (PHOENIX HUD CENSUS)
    if (nvg::SkipBlurDraw(c, static_cast<ID3D11PixelShader*>(Get(c).ps), count, 'd'))
        return; // CONVERSATION BLUR
    if (const int lv = nvg::LightingVariant(static_cast<ID3D11PixelShader*>(Get(c).ps)); lv >= 0)
        nvg::OnLightingDraw(c, lv, count, 'd');
    const auto nvgTok = nvgcut::BeforeOtherDraw(c);
    g_orig[K].drawInstanced(c, count, inst, start, startInst);
    nvgcut::AfterOtherDraw(c, nvgTok);
    if (dlssTaa)
        AfterTaaDrawAll(c); // (DLSS / DLAA: right after the game's TAA draw)
}
template <int K>
void STDMETHODCALLTYPE DrawIndexedInstancedIndirectDetour(ID3D11DeviceContext* c, ID3D11Buffer* args, UINT off)
{
    if (dlss::InOwnWork()) // (DLSS / DLAA: the mod's own work, straight to D3D)
    {
        g_origIndirect[K].dii(c, args, off);
        return;
    }
    prof::OnDraw(c, 0); // (GPU TIME PER VIEW, prof.h 2026-12-19; the count is in the args buffer)
    if (dlss::Wanted())
        dlss::NoteWork(c); // (DLSS / DLAA: a game draw in this list)
    culltrace::OnIndirectDraw(c, args, off); // (CULLING TRACE: the frame's args slots, while a trace runs)
    reticlelayer::OnDraw(c, Get(c), 'X', off); // (RETICLE LAYER: an indirect draw into it -- the count is in the args buffer; the offset logged)
    if (nvgcut::Active() && nvgcut::IsCutBuffer(args))
    {
        // NVG LENS CUT: the slot pass, the lens circle, the game's draw and ours
        // (GLASS NEAR THE EYE, 2026-12-24, live: "using night vision broke the connection" -- with goggles worn every gear draw came
        // here and none was changed. Now the glass copy is bound around the game's draw inside nvgcut::Draw, after its own slot /
        // circle passes, and the game's shader put back right after it.)
        ID3D11PixelShader* glassPs = nullptr;
        nvgcut::Draw(c, args, off, g_origIndirect[K].dii, g_nvAerEye.load(std::memory_order_relaxed), // (AER NVG EYE, 2026-12-23)
                     &GlassAroundCut<K>, &glassPs);
        return;
    }
    const auto nvgTok = nvgcut::BeforeOtherDraw(c);
    ID3D11PixelShader* const glassPs = GlassBefore<K>(c, 'X'); // (GLASS NEAR THE EYE, 2026-12-24: the GPU-driven lists)
    g_origIndirect[K].dii(c, args, off);
    GlassAfter<K>(c, glassPs);
    nvgcut::AfterOtherDraw(c, nvgTok);
}
template <int K>
void STDMETHODCALLTYPE DrawInstancedIndirectDetour(ID3D11DeviceContext* c, ID3D11Buffer* args, UINT off)
{
    if (dlss::InOwnWork()) // (DLSS / DLAA: the mod's own work, straight to D3D)
    {
        g_origIndirect[K].di(c, args, off);
        return;
    }
    prof::OnDraw(c, 0); // (GPU TIME PER VIEW, prof.h 2026-12-19; the count is in the args buffer)
    if (dlss::Wanted())
        dlss::NoteWork(c); // (DLSS / DLAA: a game draw in this list)
    reticlelayer::OnDraw(c, Get(c), 'Y', off); // (RETICLE LAYER: an indirect draw into it)
    const auto nvgTok = nvgcut::BeforeOtherDraw(c);
    g_origIndirect[K].di(c, args, off);
    nvgcut::AfterOtherDraw(c, nvgTok);
}
template <int K>
void STDMETHODCALLTYPE ViewportsDetour(ID3D11DeviceContext* c, UINT n, const D3D11_VIEWPORT* v)
{
    if (dlss::InOwnWork()) // (DLSS / DLAA: the mod's own work, straight to D3D -- the game's viewport is put back inside it)
    {
        g_orig[K].viewports(c, n, v);
        return;
    }
    Ctx& s = Get(c);
    const bool wasShifted = s.applied != 0;
    s.nvp = v ? (n < 2 ? n : 2) : 0;
    if (s.nvp)
        memcpy(s.vp, v, s.nvp * sizeof(D3D11_VIEWPORT));
    if (n > 2)
        s.nvp = 3; // more than we keep: never a HUD draw (UiEye wants exactly one)
    g_orig[K].viewports(c, n, v);
    if (wasShifted)
    {
        if (s.nsc) // our shifted scissor may still be bound
            g_orig[K].scissors(c, s.nsc < 2 ? s.nsc : 2, s.sc);
        s.applied = 0;
    }
}
template <int K>
void STDMETHODCALLTYPE ScissorsDetour(ID3D11DeviceContext* c, UINT n, const D3D11_RECT* r)
{
    if (dlss::InOwnWork()) // (DLSS / DLAA: the mod's own work, straight to D3D)
    {
        g_orig[K].scissors(c, n, r);
        return;
    }
    Ctx& s = Get(c);
    s.nsc = r ? (n < 2 ? n : 2) : 0;
    if (s.nsc)
        memcpy(s.sc, r, s.nsc * sizeof(D3D11_RECT));
    g_orig[K].scissors(c, n, r);
    if (s.applied)
    {
        if (s.nvp)
            g_orig[K].viewports(c, s.nvp < 2 ? s.nvp : 2, s.vp);
        s.applied = 0;
    }
}
template <int K>
void STDMETHODCALLTYPE ClearStateDetour(ID3D11DeviceContext* c)
{
    if (dlss::InOwnWork()) // (DLSS / DLAA: the mod's own work, straight to D3D)
    {
        g_orig[K].clearState(c);
        return;
    }
    dlss::OnClearState(c);   // (DLSS / DLAA: always -- see IsTaaDraw)
    nvgcut::OnClearState(c); // (NVG LENS CUT)
    vrs::OnEndOfList(c);       // (VARIABLE-RATE SHADING: off before the state is cleared)
    Reset(Get(c));
    g_orig[K].clearState(c);
}
template <int K>
HRESULT STDMETHODCALLTYPE FinishDetour(ID3D11DeviceContext* c, BOOL restore, ID3D11CommandList** list)
{
    if (dlss::InOwnWork()) // (DLSS / DLAA: the mod's own work, straight to D3D)
        return g_orig[K].finish(c, restore, list);
    nvgcut::OnFinish(c); // (NVG LENS CUT: the circle cleared before the list ends)
    vrs::OnEndOfList(c); // (VARIABLE-RATE SHADING: off before the list ends)
    Ctx& s = Get(c);
    if (s.applied) // our shift must not leak into the list's end state
        Restore(c, s, g_orig[K]);
    const HRESULT hr = g_orig[K].finish(c, restore, list);
    softmask::EndOfList(s); // (SOFT MASKS PER EYE, 2026-12-23: this list's constant copies end with it)
    if (SUCCEEDED(hr) && list && *list)
    {
        dlss::OnFinish(c, restore, *list); // (DLSS / DLAA, always: this list's TAA record, if it has one, goes with the list)
        prof::OnFinish(c, *list);          // (GPU TIME PER VIEW, prof.h 2026-12-19: the list's tags go with it, to its Execute)
    }
    if (!restore)
        Reset(s);
    return hr;
}
template <int K>
void STDMETHODCALLTYPE ExecuteDetour(ID3D11DeviceContext* c, ID3D11CommandList* list, BOOL restore)
{
    if (dlss::InOwnWork()) // (DLSS / DLAA: the mod's own work, straight to D3D)
    {
        g_orig[K].execute(c, list, restore);
        return;
    }
    // (DLSS / DLAA, always) NGX's evaluate runs on the immediate context only, before or after the list with the TAA draw. The
    // deferred-only detour (K = 1) never sees the immediate context; the shared one can see both (one slot's code is shared
    // by the two kinds of context), so it asks.
    const bool immediate = K == 0 && c->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE;
    nvgcut::OnExecute(c); // (NVG LENS CUT)
    // (GPU TIME PER VIEW, prof.h 2026-12-19: the list's record taken -- TWO IMAGES: the right eye captured here, before DLSS's work,
    // at the switch from our second output's lists to the main output's -- a timestamp before the list (review: idle apart) and
    // after the list and DLSS's work for it.)
    if (immediate)
        prof::BeforeExecute(c, list);
    if (immediate)
        dlss::BeforeExecute(c, list); // (its TAA inputs made in earlier lists: evaluated now, the list's own copy draw puts it in)
    g_orig[K].execute(c, list, restore);
    if (immediate)
        dlss::AfterExecute(c, list); // (its TAA draw the list's last: evaluated now, copied into the TAA's output)
    if (immediate)
        prof::AfterExecute(c, list);
    softmask::EndOfList(Get(c)); // (SOFT MASKS PER EYE, 2026-12-23: the list may have written the constants -- this context's copies are old)
    if (!restore)
        Reset(Get(c));
}
template <int K>
void STDMETHODCALLTYPE RtsUavsDetour(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* v, ID3D11DepthStencilView* d, UINT us, UINT un,
                                     ID3D11UnorderedAccessView* const* u, const UINT* ui)
{
    if (dlss::InOwnWork()) // (DLSS / DLAA: the mod's own work, straight to D3D)
    {
        g_orig[K].rtsUavs(c, n, v, d, us, un, u, ui);
        return;
    }
    if (dlss::Wanted()) // (DLSS / DLAA: the targets / UAVs this list writes; a KEEP count binds nothing new)
    {
        const bool keepRt = n == D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL, keepUav = un == D3D11_KEEP_UNORDERED_ACCESS_VIEWS;
        dlss::NoteTargets(c, keepRt ? 0 : n, keepRt ? nullptr : v, keepUav ? 0 : un, keepUav ? nullptr : u);
    }
    if (n != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL)
    {
        prof::NoteDepth(c, d); // (SCOPE PASSES: a depth-only bind labelled by its depth target)
        prof::OnSetTargets(c, n, v); // (GPU TIME PER VIEW, prof.h 2026-12-19: render target 0, G-buffer binds, the list's tags)
    }
    if (n != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL)
        nvgcut::OnSetTargets(c, d); // (NVG LENS CUT: a new depth target ends the circle's scope)
    if (n != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL)
        vrs::OnSetTargets(c, n, v); // (VARIABLE-RATE SHADING)
    // (2026-12-15, review HE-3: gated as OnSetTargets is -- this path ran Bind on every call, shift on or off)
    // (2026-12-16: and in a conversation / cutscene or while the backdrop baseline learns -- with the HUD per eye off, as in a
    // cutscene with the HUD hidden, the targets weren't followed and the backdrop skip compared a stale one.)
    if (g_on.load(std::memory_order_relaxed) || g_dumping.load(std::memory_order_relaxed) || reticlelayer::g_layer.load(std::memory_order_relaxed) ||
        g_convUp.load(std::memory_order_relaxed) || g_baseLearn.load(std::memory_order_relaxed) || hudcap::Active()) // (GAME HUD SCREENS, 2026-12-23)
        Bind(Get(c), n, v);
    g_orig[K].rtsUavs(c, n, v, d, us, un, u, ui);
}

template <typename F>
bool HookOne(void* target, void* detour, F* original, const char* what, int kind)
{
    MH_STATUS st = MH_CreateHook(target, detour, reinterpret_cast<void**>(original));
    if (st == MH_OK)
        st = MH_EnableHook(target);
    if (st != MH_OK && !(kind && st == MH_ERROR_ALREADY_CREATED))
        BPVR_ERROR("hud per eye: %s hook (%s) @ %p: %s", what, kind ? "deferred" : "immediate", target, MH_StatusToString(st));
    return st == MH_OK;
}

constexpr int kSlots[kHooks] = {8, 9, 11, 12, 13, 20, 21, 34, 44, 45, 58, 110, 114};

// Only the slots whose code isn't already hooked (the deferred context may share some with the immediate one).
template <int K>
int HookAll(void** vt, void** skipSame)
{
    auto need = [&](int slot) { return !skipSame || vt[slot] != skipSame[slot]; };
    g_psCode[K] = vt[9]; // (GLASS NEAR THE EYE: PsOrigOf -- kept for a shared slot too, whose original Install copies over)
    int ok = 0;
    if (need(8)) ok += HookOne(vt[8], reinterpret_cast<void*>(&PsSrvDetour<K>), &g_orig[K].psSrv, "PSSetShaderResources", K);
    if (need(9)) ok += HookOne(vt[9], reinterpret_cast<void*>(&PsDetour<K>), &g_orig[K].ps, "PSSetShader", K);
    if (need(11)) ok += HookOne(vt[11], reinterpret_cast<void*>(&VsDetour<K>), &g_orig[K].vs, "VSSetShader", K);
    if (need(12)) ok += HookOne(vt[12], reinterpret_cast<void*>(&DrawIndexedDetour<K>), &g_orig[K].drawIndexed, "DrawIndexed", K);
    if (need(13)) ok += HookOne(vt[13], reinterpret_cast<void*>(&DrawDetour<K>), &g_orig[K].draw, "Draw", K);
    if (need(20)) ok += HookOne(vt[20], reinterpret_cast<void*>(&DrawIndexedInstancedDetour<K>), &g_orig[K].drawIndexedInstanced, "DrawIndexedInstanced", K);
    if (need(21)) ok += HookOne(vt[21], reinterpret_cast<void*>(&DrawInstancedDetour<K>), &g_orig[K].drawInstanced, "DrawInstanced", K);
    if (need(34)) ok += HookOne(vt[34], reinterpret_cast<void*>(&RtsUavsDetour<K>), &g_orig[K].rtsUavs, "OMSetRenderTargetsAndUnorderedAccessViews", K);
    if (need(44)) ok += HookOne(vt[44], reinterpret_cast<void*>(&ViewportsDetour<K>), &g_orig[K].viewports, "RSSetViewports", K);
    if (need(45)) ok += HookOne(vt[45], reinterpret_cast<void*>(&ScissorsDetour<K>), &g_orig[K].scissors, "RSSetScissorRects", K);
    if (need(58)) ok += HookOne(vt[58], reinterpret_cast<void*>(&ExecuteDetour<K>), &g_orig[K].execute, "ExecuteCommandList", K);
    if (need(110)) ok += HookOne(vt[110], reinterpret_cast<void*>(&ClearStateDetour<K>), &g_orig[K].clearState, "ClearState", K);
    if (need(114)) ok += HookOne(vt[114], reinterpret_cast<void*>(&FinishDetour<K>), &g_orig[K].finish, "FinishCommandList", K);
    return ok;
}

// From one frame's draws: the UI target (logged with the candidates) and, the first times, the full list.
void Analyse(unsigned n, unsigned bw, unsigned bh, const float fx[2], float fy, bool writeFile)
{
    n = std::min(n, kRecMax);
    // Draws per render target this frame.
    struct Target
    {
        ID3D11Resource* res;
        unsigned w, h, fmt, draws, fullOnly, indexed;
    };
    std::vector<Target> targets;
    for (unsigned i = 0; i < n; ++i)
    {
        const Rec& r = g_rec[i];
        if (!r.rtRes)
            continue;
        auto it = std::find_if(targets.begin(), targets.end(), [&](const Target& t) { return t.res == r.rtRes; });
        if (it == targets.end())
        {
            targets.push_back({r.rtRes, r.rtW, r.rtH, r.rtFmt, 0, 0, 0});
            it = targets.end() - 1;
        }
        ++it->draws;
        if ((r.kind == 'D' || r.kind == 'd') && r.a0 <= 6 && r.a1 == 0)
            ++it->fullOnly;
        if (r.kind == 'I' || r.kind == 'i')
            ++it->indexed;
    }
    auto drawsOn = [&](ID3D11Resource* res) -> const Target* {
        for (const Target& t : targets)
            if (t.res == res)
                return &t;
        return nullptr;
    };
    // The composite's textures and the pick.
    ID3D11Resource* back = g_back.load(std::memory_order_relaxed);
    ID3D11Resource* pick = nullptr;
    ID3D11Resource* pick2 = nullptr;
    ID3D11Resource* pick3 = nullptr; // (COLUMN TRIM)
    ID3D11Resource* pick4 = nullptr;
    char cand[900];
    size_t u = 0;
    cand[0] = 0;
    int composites = 0;
    for (unsigned i = 0; i < n; ++i)
    {
        const Rec& r = g_rec[i];
        if (!r.onBack)
            continue;
        ++composites;
        for (int k = 0; k < kSrvs; ++k)
        {
            if (!r.srvRes[k] || r.srvRes[k] == back)
                continue;
            const Target* t = drawsOn(r.srvRes[k]);
            const unsigned d = t ? t->draws : 0, real = t ? t->indexed : 0;
            if (u + 120 < sizeof(cand))
                u += snprintf(cand + u, sizeof(cand) - u, "%s t%d %p %ux%u fmt %u: %u draws into it (%u indexed)", u ? ";" : "", k, r.srvRes[k],
                              r.srvW[k], r.srvH[k], r.srvFmt[k], d, real);
            // (2026-12-06: also an eye-sized texture with any indexed draw -- a nearly empty HUD, e.g. in Erewhon, drew only 2 into it
            // and the 4-draw minimum never picked it, so the HUD stayed unshifted all session.)
            // (ROW TRIM, 2026-12-18: an eye's height is the rows its view renders with two views trimmed -- EyeTall)
            // (COLUMN TRIM, 2026-12-20: or a column-trimmed view's width -- EyeWide; "Right eye" gives each view its own UI textures:
            // two more picks, pick3 / pick4, while the column trim is on)
            const bool eyeSized = bw && EyeWide(r.srvW[k], bw) && EyeTall(r.srvH[k], bh);
            if ((real >= 4 || (eyeSized && real >= 1)) && r.srvRes[k] != pick && r.srvRes[k] != pick2 && r.srvRes[k] != pick3 && r.srvRes[k] != pick4)
            {
                if (!pick)
                    pick = r.srvRes[k];
                else if (!pick2)
                    pick2 = r.srvRes[k];
                else if (g_colShift.load(std::memory_order_relaxed) && !pick3)
                    pick3 = r.srvRes[k];
                else if (g_colShift.load(std::memory_order_relaxed) && !pick4)
                    pick4 = r.srvRes[k];
            }
        }
    }
    ID3D11Resource* old = g_uiTarget.load(std::memory_order_relaxed);
    const bool aerNow = g_aerEye.load(std::memory_order_relaxed) >= 0;
    const unsigned gen = g_rtGen.load(std::memory_order_relaxed);
    if (pick)
    {
        g_uiTarget.store(pick, std::memory_order_relaxed);
        if (pick2 && pick2 != pick)
            g_uiTarget2.store(pick2, std::memory_order_relaxed);
        else if (aerNow && old && old != pick && g_uiTargetGen == gen && drawsOn(old) && drawsOn(old)->indexed >= 1)
        {
            // (2026-12-17, F4) AER: a new pick and no second one in the recorded frames -- the previous pick kept as the second
            // (the game swaps a pair of UI textures, b49226b), but only one picked since the game last re-made its targets and
            // still drawn into (indexed) in the recorded frames: alive and in use, never a stale address.
            g_uiTarget2.store(old, std::memory_order_relaxed);
            static int keepLogs = 0;
            if (keepLogs++ < 10)
                BPVR_LOG("hud per eye: AER: UI target %p found, the previous one %p kept as the second (same render targets)", static_cast<void*>(pick),
                         static_cast<void*>(old));
        }
        else if (g_uiTarget2.load() == pick)
            g_uiTarget2.store(old != pick ? old : nullptr, std::memory_order_relaxed);
        // (2026-12-26, STANDBY UI TARGET) the pick this one replaces, picked since the game last re-made its targets and not kept
        // as the second: the standby, at the size it was drawn at
        if (old && old != pick && g_uiTargetGen == gen && g_uiTarget2.load(std::memory_order_relaxed) != old && g_uiW.load(std::memory_order_relaxed))
        {
            g_uiStandbyW.store(g_uiW.load(std::memory_order_relaxed), std::memory_order_relaxed);
            g_uiStandbyH.store(g_uiH.load(std::memory_order_relaxed), std::memory_order_relaxed);
            g_uiStandby.store(old, std::memory_order_relaxed);
            static int standbyLogs = 0;
            if (standbyLogs++ < 40)
                BPVR_LOG("hud per eye: UI target %p found; the previous one %p kept on standby (%ux%u) -- the HUD moving back to it is followed at once",
                         static_cast<void*>(pick), static_cast<void*>(old), g_uiStandbyW.load(), g_uiStandbyH.load());
        }
        else if (g_uiStandby.load(std::memory_order_relaxed) == pick)
            g_uiStandby.store(nullptr, std::memory_order_relaxed);
        g_uiW.store(0, std::memory_order_relaxed); // (the new pick's size, from its first indexed draw)
        g_uiTargetGen = gen;
        // (COLUMN TRIM, 2026-12-20) the other view's UI textures ("Right eye": its own size), only while the column trim is on
        if (g_colShift.load(std::memory_order_relaxed))
        {
            g_uiTarget3.store(pick3, std::memory_order_relaxed);
            g_uiTarget4.store(pick4, std::memory_order_relaxed);
            if (pick3)
            {
                static int colPickLogs = 0;
                if (colPickLogs++ < 20)
                    BPVR_LOG("hud per eye: column trim: UI textures %p, %p, %p, %p (the views have their own sizes)", static_cast<void*>(pick),
                             static_cast<void*>(pick2), static_cast<void*>(pick3), static_cast<void*>(pick4));
            }
        }
        else
        {
            g_uiTarget3.store(nullptr, std::memory_order_relaxed);
            g_uiTarget4.store(nullptr, std::memory_order_relaxed);
        }
    }
    // (2026-12-17, F3) THE SCENE'S LAY-IN: the pixel shaders of the non-indexed full-screen draws (3 or 6 vertices from 0, the
    // whole target as the viewport) into the UI target in this frame -- learnt only with no reticle layer composited in the
    // last 3 s and no conversation / cutscene, and never a draw whose t0 is a reticle layer. In AER they are the only
    // non-indexed draws into the UI target left alone (NonIndexedHudLayer); until one is learnt, all are (the old rule).
    {
        ID3D11Resource* ui = g_uiTarget.load(std::memory_order_relaxed);
        ID3D11Resource* ui2 = g_uiTarget2.load(std::memory_order_relaxed);
        // (2026-12-17 review: and LT not held -- before its first composite registers it, an ADS reticle layer's composite would
        // otherwise be learnt as a lay-in here, and its t0 noted as a lay-in source)
        vrinput::PadState ltPad;
        const bool ltHeld = vrinput::GetPad(&ltPad) && ltPad.leftTrigger > vrinput::kTriggerOn;
        const bool quiet = GetTickCount64() - reticlelayer::g_lastComposite.load(std::memory_order_relaxed) >= 3000 && !g_convUp.load(std::memory_order_relaxed) &&
                           !ltHeld;
        for (unsigned i = 0; i < n && quiet && ui; ++i)
        {
            const Rec& r = g_rec[i];
            if ((r.kind != 'D' && r.kind != 'd') || r.a1 != 0 || (r.a0 != 3 && r.a0 != 6) || !r.ps || !r.rtRes || (r.rtRes != ui && r.rtRes != ui2 && !IsUiTarget(r.rtRes)))
                continue;
            if (std::fabs(r.x) > 2.0f || std::fabs(r.y) > 2.0f || std::fabs(r.w - static_cast<float>(r.rtW)) > 2.0f || std::fabs(r.h - static_cast<float>(r.rtH)) > 2.0f)
                continue;
            if (r.srvRes[0] && reticlelayer::IsLayer(r.srvRes[0]))
                continue;
            const int count = std::min(g_layInCount.load(std::memory_order_relaxed), kLayInMax);
            bool known = false;
            for (int k = 0; k < count && !known; ++k)
                known = g_layInPs[k].load(std::memory_order_relaxed) == r.ps;
            if (known || count < kLayInMax)
                NoteLayInSource(r.srvRes[0]); // (2026-12-17 review: its t0 too -- never a reticle layer, never shifted)
            if (known)
                continue;
            if (count >= kLayInMax)
            {
                static int fullLogs = 0;
                if (fullLogs++ < 3)
                    BPVR_LOG("hud per eye: scene lay-in: %d shaders known already, ps %p not learnt", kLayInMax, r.ps);
                continue;
            }
            g_layInPs[count].store(r.ps, std::memory_order_relaxed);
            g_layInCount.store(count + 1, std::memory_order_release);
            BPVR_LOG("hud per eye: scene lay-in into the UI target: ps %p (vs %p, '%c' %u verts) -- in AER the only non-indexed draw there left alone",
                     r.ps, r.vs, r.kind, r.a0);
        }
    }
    BPVR_LOG("hud per eye: %u draws this frame on %zu targets, %d back-buffer composite draw(s); their textures:%s -> UI target %p + %p%s", n,
             targets.size(), composites, u ? cand : " none", pick ? static_cast<void*>(pick) : static_cast<void*>(old),
             static_cast<void*>(g_uiTarget2.load()),
             pick ? (pick == old ? " (same)" : " (found)") : old ? " (kept)" : " (NONE found: the HUD isn't moved)");
    if (!writeFile)
        return;
    // DUMP ON A WORKER (2026-12-15, review HE-1: the fopen / ~4000 fprintf / fclose here ran at Present on the game thread,
    // 80-95 ms each in the 2026-12-14 log). What the file needs is copied now (the records, the targets, the UI targets and
    // the time) and a worker thread formats and writes it; dumps from one session go to the file in order (one mutex).
    struct Dump
    {
        std::vector<Rec> recs;
        std::vector<Target> targets;
        ID3D11Resource *back, *ui, *ui2;
        unsigned bw, bh;
        float fx0, fx1, fy;
        SYSTEMTIME tm;
    };
    auto dump = std::make_shared<Dump>();
    dump->recs.assign(g_rec.begin(), g_rec.begin() + n);
    dump->targets = targets;
    dump->back = back;
    dump->ui = g_uiTarget.load();
    dump->ui2 = g_uiTarget2.load();
    dump->bw = bw;
    dump->bh = bh;
    dump->fx0 = fx[0];
    dump->fx1 = fx[1];
    dump->fy = fy;
    GetLocalTime(&dump->tm);
    std::thread([dump] {
        static std::mutex fileMutex;
        // (2026-12-14: it had grown to 506 MB over the sessions -- started fresh at each session's first dump now)
        static bool firstThisSession = true;
        std::lock_guard<std::mutex> lock(fileMutex);
        const std::string path = ModuleFolder() + "bpvr_hud_draws.txt";
        FILE* f = nullptr;
        if (fopen_s(&f, path.c_str(), firstThisSession ? "w" : "a") != 0 || !f)
            return;
        firstThisSession = false;
        const Dump& d = *dump;
        const unsigned n = static_cast<unsigned>(d.recs.size());
        fprintf(f, "===== %02d:%02d:%02d HUD draw dump: %u draws in one frame (back buffer %ux%u %p); shift left eye %+.4f, right eye %+.4f of the eye's "
                   "width, %+.4f of its height; UI target %p.\n",
                d.tm.wHour, d.tm.wMinute, d.tm.wSecond, n, d.bw, d.bh, static_cast<void*>(d.back), d.fx0, d.fx1, d.fy, static_cast<void*>(d.ui));
        fprintf(f, "-- targets (draws, non-indexed <= 6 vertex draws from 0, indexed):\n");
        for (const Target& t : d.targets)
            fprintf(f, "   %p %ux%u fmt %u: %u draws, %u small non-indexed, %u indexed%s%s\n", static_cast<void*>(t.res), t.w, t.h, t.fmt, t.draws, t.fullOnly,
                    t.indexed, t.res == d.back ? "  BACK BUFFER" : "", (t.res == d.ui || t.res == d.ui2) ? "  UI TARGET" : "");
        fprintf(f, "-- draws: kind (I DrawIndexed, D Draw, i / d instanced) count start [base / instances] | viewport | shaders | target | scissors | "
                   "shifted for eye (1 left, 2 right, 3 both: two views' row trim)\n");
        for (const Rec& r : d.recs)
        {
            fprintf(f, "%5u ctx %2d %c %6u %6u %4u | vp %6.0f %5.0f %6.0f x %5.0f | vs %p ps %p | rt %p %ux%u fmt %u%s | sc %d | eye %d\n", r.seq, r.slot,
                    r.kind, r.a0, r.a1, r.a2, r.x, r.y, r.w, r.h, r.vs, r.ps, static_cast<void*>(r.rtRes), r.rtW, r.rtH, r.rtFmt, r.onBack ? " BACK" : "",
                    r.nsc, r.shifted);
            if (r.onBack || r.srvRes[0] || r.srvRes[1])
                for (int k = 0; k < kSrvs; ++k)
                    if (r.srvRes[k])
                        fprintf(f, "        t%d = %p %ux%u fmt %u\n", k, static_cast<void*>(r.srvRes[k]), r.srvW[k], r.srvH[k], r.srvFmt[k]);
        }
        fclose(f);
        BPVR_LOG("hud per eye: %u draws written to %s (by the dump worker)", n, path.c_str());
    }).detach();
}

} // namespace

void Install(ID3D11Device* device, ID3D11DeviceContext* immediate)
{
    if (!device || !immediate)
        return;
    void** vi = *reinterpret_cast<void***>(immediate);
    const int ok = HookAll<0>(vi, nullptr);
    // (GLASS HUNT, optional: not part of the HUD's "every hook in place")
    HookOne(vi[39], reinterpret_cast<void*>(&DrawIndexedInstancedIndirectDetour<0>), &g_origIndirect[0].dii, "DrawIndexedInstancedIndirect", 0);
    HookOne(vi[40], reinterpret_cast<void*>(&DrawInstancedIndirectDetour<0>), &g_origIndirect[0].di, "DrawInstancedIndirect", 0);
    ID3D11DeviceContext* deferred = nullptr;
    int okd = 0, shared = 0;
    bool deferredOk = true;
    if (SUCCEEDED(device->CreateDeferredContext(0, &deferred)) && deferred)
    {
        void** vd = *reinterpret_cast<void***>(deferred);
        for (int s : kSlots)
            shared += vd[s] == vi[s];
        if (shared < kHooks)
        {
            // A slot whose code differs gets its own detour; a shared slot's detour is the immediate one, and the
            // deferred originals take the same code's trampoline.
            okd = HookAll<1>(vd, vi);
            if (vd[39] != vi[39])
                HookOne(vd[39], reinterpret_cast<void*>(&DrawIndexedInstancedIndirectDetour<1>), &g_origIndirect[1].dii, "DrawIndexedInstancedIndirect", 1);
            if (vd[40] != vi[40])
                HookOne(vd[40], reinterpret_cast<void*>(&DrawInstancedIndirectDetour<1>), &g_origIndirect[1].di, "DrawInstancedIndirect", 1);
            Originals& a = g_orig[0];
            Originals& b = g_orig[1];
            if (vd[8] == vi[8]) b.psSrv = a.psSrv;
            if (vd[9] == vi[9]) b.ps = a.ps;
            if (vd[11] == vi[11]) b.vs = a.vs;
            if (vd[12] == vi[12]) b.drawIndexed = a.drawIndexed;
            if (vd[13] == vi[13]) b.draw = a.draw;
            if (vd[20] == vi[20]) b.drawIndexedInstanced = a.drawIndexedInstanced;
            if (vd[21] == vi[21]) b.drawInstanced = a.drawInstanced;
            if (vd[34] == vi[34]) b.rtsUavs = a.rtsUavs;
            if (vd[44] == vi[44]) b.viewports = a.viewports;
            if (vd[45] == vi[45]) b.scissors = a.scissors;
            if (vd[58] == vi[58]) b.execute = a.execute;
            if (vd[110] == vi[110]) b.clearState = a.clearState;
            if (vd[114] == vi[114]) b.finish = a.finish;
            deferredOk = b.psSrv && b.vs && b.ps && b.drawIndexed && b.draw && b.drawIndexedInstanced && b.drawInstanced && b.viewports && b.scissors &&
                         b.clearState && b.finish && b.execute && b.rtsUavs;
        }
        deferred->Release();
    }
    g_ready = ok == kHooks && deferredOk;
    BPVR_LOG("hud per eye: d3d11 hooks %d / %d immediate, %d deferred (%d slots share the immediate code)%s", ok, kHooks, okd, shared,
             g_ready ? "" : " -- NOT all in place: the HUD shift stays off");
    static std::once_flag backdropOnce;
    std::call_once(backdropOnce, [] { LoadBackdropIdsAsync(); }); // (CONVERSATION BACKDROP: the learnt ids, read by a worker)
}

void OnSetTargets(ID3D11DeviceContext* c, int /*kind*/, unsigned count, ID3D11RenderTargetView* const* views)
{
    prof::OnSetTargets(c, count, views); // (GPU TIME PER VIEW, prof.h 2026-12-19: rendersize.cpp's OMSetRenderTargets detours, after their DLSS guard)
    if (!g_on.load(std::memory_order_relaxed) && !g_dumping.load(std::memory_order_relaxed) && !reticlelayer::g_layer.load(std::memory_order_relaxed) &&
        !g_convUp.load(std::memory_order_relaxed) && !g_baseLearn.load(std::memory_order_relaxed) && !hudcap::Active()) // (+ GAME HUD SCREENS)
        return; // bound again many times a frame: picked up once the shift / dump is on (or the conversation backdrop needs them)
    Bind(Get(c), count, views);
}



bool GameReticleDrawn() { return GetTickCount64() - reticlelayer::g_lastComposite.load() < 400; }
bool RecentBokehReplaced()
{
    const unsigned long long t = bokehdof::g_lastDoneAt.load(std::memory_order_relaxed);
    return t && GetTickCount64() - t < 2000;
}
void RequestReticleHash(uintptr_t view) { reticlehash::Request(view); }
uint64_t ReticleHash(uintptr_t view) { return reticlehash::Get(view); }
void ForgetReticleHash(uintptr_t view) { reticlehash::Forget(view); }
uintptr_t SrvVtable() { return g_srvVtable.load(); }
void SetHudInGame(bool on)
{
    g_hudInGame.store(on, std::memory_order_relaxed);
}
bool HudInGame() { return g_hudInGame.load(std::memory_order_relaxed); } // (2026-12-30: vkhudeye.cpp, the Vulkan host's HUD per eye)

// VIDEO MEMORY (2026-12-13, user: Windows reported "out of video memory" during a cutscene video 70 minutes into a session,
// then the game crashed; no leak found in the mod's own resources -- all fixed pools -- and the log had nothing to show
// where it went): the adapter's memory in use against its budget, every 10 s (at once when it passes 90 % of the budget
// or jumps by 500 MB), with the change since the first reading and the peak. Shows a creep over a session or a jump.
void VideoMemoryFrame(ID3D11Resource* backBuffer)
{
    static unsigned long long next = 0, first = 0, peak = 0, lastUse = 0;
    static bool haveFirst = false;
    const unsigned long long now = GetTickCount64();
    static unsigned long long nextSample = 0;
    if (!backBuffer || now < nextSample)
        return;
    nextSample = now + 1000;
    ID3D11Device* dev = nullptr;
    backBuffer->GetDevice(&dev);
    if (!dev)
        return;
    IDXGIDevice* dx = nullptr;
    IDXGIAdapter* ad = nullptr;
    IDXGIAdapter3* ad3 = nullptr;
    if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dx))) && dx && SUCCEEDED(dx->GetAdapter(&ad)) && ad &&
        SUCCEEDED(ad->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&ad3))) && ad3)
    {
        DXGI_QUERY_VIDEO_MEMORY_INFO local{}, shared{};
        ad3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local);
        ad3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &shared);
        const unsigned long long use = local.CurrentUsage >> 20, budget = local.Budget >> 20;
        if (!haveFirst)
        {
            first = use;
            haveFirst = true;
        }
        peak = std::max(peak, use);
        const bool nearBudget = budget && use * 10 >= budget * 9;
        const bool jump = use > lastUse + 500 || lastUse > use + 500;
        if (now >= next || jump || (nearBudget && now + 8000 >= next))
        {
            next = now + 10000;
            lastUse = use;
            BPVR_LOG("video memory: %llu MB in use of a %llu MB budget (%.0f%%)%s, shared %llu MB; %+lld MB since the first reading, peak %llu MB",
                     use, budget, budget ? 100.0 * static_cast<double>(use) / static_cast<double>(budget) : 0.0, nearBudget ? " -- NEAR THE BUDGET" : "",
                     static_cast<unsigned long long>(shared.CurrentUsage >> 20), static_cast<long long>(use) - static_cast<long long>(first), peak);
        }
    }
    if (ad3)
        ad3->Release();
    if (ad)
        ad->Release();
    if (dx)
        dx->Release();
    dev->Release();
}

void OnPresent(ID3D11Resource* backBuffer, unsigned width, unsigned height)
{
    bpvr::game::ReticleCreatedFrame(); // RETICLE REGISTRY: the views the game made, matched to the known reticles
    reticlehash::Frame(backBuffer);  // RETICLE CHECKSUM
    VideoMemoryFrame(backBuffer);    // VIDEO MEMORY: use against the budget, logged
    g_back.store(backBuffer, std::memory_order_relaxed);
    g_backW.store(width, std::memory_order_relaxed);
    g_backH.store(height, std::memory_order_relaxed);
    bokehdof::Expire(g_presentCount.fetch_add(1, std::memory_order_relaxed) + 1); // (2026-12-17: the frame count; DEPTH OF FIELD IN SCENES' old links let go)
    // GAME HUD SCREENS (hudcap.h, 2026-12-23): the frame count, the wrist panel handed to vrhud (per-element replay), notes, logs
    hudcap::OnPresent(backBuffer, g_hudInGame.load(std::memory_order_relaxed), g_presentCount.load(std::memory_order_relaxed));
    const unsigned long long now = GetTickCount64();
    // (SOFT MASKS PER EYE, 2026-12-23) every 10 s while any: the shifted soft-masked HUD draws given remapped rows, and those left
    // with the game's (no copy of the constants yet / bound at an offset)
    {
        static unsigned long long maskLogAt = 0;
        if (!maskLogAt)
            maskLogAt = now;
        if (now - maskLogAt >= 10000)
        {
            maskLogAt = now;
            const long long n = softmask::g_remapped.exchange(0), nc = softmask::g_noCopy.exchange(0), nr = softmask::g_ranged.exchange(0);
            static int maskLines = 0;
            if ((n || nc || nr) && maskLines < 360)
            {
                ++maskLines;
                if (nc || nr)
                    BPVR_LOG("hud per eye: %lld soft-masked draws remapped (10 s); %lld left with the game's rows (%lld no copy of cb9 / no buffer, %lld "
                             "bound at an offset)",
                             n, nc + nr, nc, nr);
                else
                    BPVR_LOG("hud per eye: %lld soft-masked draws remapped (10 s)", n);
            }
        }
    }
    float fr[4] = {};
    bool alternating = false;
    const bool stereo = stereo::ViewFrustum(0, fr, &alternating);
    float fl[4] = {};
    const bool stereo1 = stereo && stereo::ViewFrustum(1, fl, &alternating);
    const bool hud = g_hudInGame.load(std::memory_order_relaxed);
    // The shift per eye. A view's frustum hl..hr maps onto its eye's width; its centre (hl + hr) / 2 is where the HUD's
    // centre is drawn. Target: a point straight ahead of the head at the HUD distance -- in the left eye at +ipd / 2 / d,
    // the right eye -ipd / 2 / d -- plus the offsets. ALTERNATING EYE: one eye a frame (the main view); the stamp
    // presented now says which eye this back buffer holds, the frame drawn next is the other one. Its frustum: the
    // stamp's centred half-extent where an axis is centred (kProjectionMode 0 / 1), else the eye's own tangents (exact).
    vr::FrameStamp stamp;
    const bool haveStamp = stereo::StampForPresent(&stamp);
    const bool aer = alternating && haveStamp && stamp.eye >= 0;
    vr::EyeInfo eyes[2];
    const bool haveEyes = vr::GetEyes(eyes);
    if (aer && haveEyes)
    {
        float* f[2] = {fr, fl};
        for (int e = 0; e < 2; ++e)
        {
            f[e][0] = stamp.tanHalfH > 0.0f ? -stamp.tanHalfH : eyes[e].tanLeft;
            f[e][1] = stamp.tanHalfH > 0.0f ? stamp.tanHalfH : eyes[e].tanRight;
            f[e][2] = stamp.tanHalfV > 0.0f ? -stamp.tanHalfV : eyes[e].tanTop;    // down (SteamVR "top" is the downward one)
            f[e][3] = stamp.tanHalfV > 0.0f ? stamp.tanHalfV : eyes[e].tanBottom; // up
        }
    }
    // ROW TRIM (2026-12-18, g_twoViewShift above): two views with each view rendering only its eye's rows. fr is the main view's
    // trimmed frustum (vt = row k's tangent; both views share it vertically, horizontally centred), so the shift's fy below is
    // -k / (2 (H-k)) of the rect's height plus the HUD offset Y -- the term the per-eye shift computes from fr too. trimH: the
    // rows each view renders (H = the back buffer's height: stereo keeps the main output at its size).
    float topFrac = 0.0f;
    const bool trimmed = stereo && stereo1 && !alternating && stereo::RowTrim(&topFrac) && topFrac > 0.0f && topFrac < 0.5f;
    const unsigned trimH =
        trimmed && height ? static_cast<unsigned>(std::lround(static_cast<double>(height) * (1.0 - static_cast<double>(topFrac)))) : 0u;
    // COLUMN TRIM (2026-12-20, g_colShift above): two views with some view's columns trimmed -- each view's place in its half and
    // width, the main view's width (the layout's) -- turns the shared shift on too (its horizontal term per view, BeforeDraw).
    bool colShift = false;
    int colX0[2] = {}, colW[2] = {};
    if (stereo && stereo1 && !alternating && stereo::ColumnTrim() && width > 0)
    {
        float uv[2][4];
        int px[2][2];
        colShift = stereo::ViewRect(0, uv[0], px[0]) && stereo::ViewRect(1, uv[1], px[1]) && px[0][0] > 16 && px[1][0] > 16;
        for (int v = 0; v < 2 && colShift; ++v)
        {
            colX0[v] = static_cast<int>(std::lround(static_cast<double>(uv[v][0]) * (width / 2)));
            colW[v] = px[v][0];
        }
    }
    const bool shift2 = g_ready && (trimmed || colShift) && width > 0 && fr[3] - fr[2] > 0.1f;
    // (COLUMN TRIM) the per-eye shift below maps each eye's whole half: the views' trimmed frusta widened back to it
    if (colShift)
    {
        float* f[2] = {fr, fl};
        for (int v = 0; v < 2; ++v)
        {
            float uv[4];
            if (stereo::ViewRect(v, uv, nullptr) && uv[2] - uv[0] > 0.1f)
            {
                const float full = (f[v][1] - f[v][0]) / (uv[2] - uv[0]);
                f[v][0] -= uv[0] * full;
                f[v][1] = f[v][0] + full;
            }
        }
    }
    bool on = false;
    float fx[2] = {}, fy = 0.0f;
    if (g_ready && settings::kHudPerEye && stereo && (aer ? haveEyes : stereo1 && !alternating) && hud && width > 0)
    {
        float ipd = 0.064f;
        if (haveEyes)
        {
            const float d = eyes[1].eyeToHead[0][3] - eyes[0].eyeToHead[0][3];
            if (d > 0.04f && d < 0.09f)
                ipd = d;
        }
        ipd += settings::kIpdOffsetMm * 0.001f;
        const float dist = std::fmax(0.3f, settings::kHudDistanceM);
        // TRUE AIM (2026-12-24; user: "head look moves view and ui in the drone view, but not the aim"): in the drone / remote camera's
        // stereo view the HUD's centre goes onto the drone camera's forward -- the game's aim, where its reticle belongs -- in this
        // eye's tangents (stereo::DroneAimView: the aim of the frame drawn AFTER this Present -- whose UI draws use this shift -- in
        // the rotation that frame renders with; review drone-aim fix round 2 [1], 2026-12-24), not
        // the view centre. "Drone: head look" Off: 0 (the view is the camera). Shift only (the head's roll against the camera isn't
        // taken out). Past ~75 deg off (behind you) the HUD is moved out of the eye instead. aermark.cpp takes the same shift back
        // out of the world markers (g_droneNdc).
        // (2026-12-24, review drone-aim[2]) AER only, as documented: in two views (Stereo) the HUD is shared and aermark's two-view
        // correction never takes the shift back out of the world markers, so the whole HUD -- enemy and objective marks included --
        // would sit off its targets. There the true aim is the VR HUD's centre dot alone.
        float droneTx = 0.0f, droneTy = 0.0f;
        bool drone = false, droneHide = false;
        {
            float dv[3];
            int dm = -1;
            if (aer && stereo::DroneAimView(dv, &dm))
            {
                drone = true;
                if (dv[1] > 0.26f)
                {
                    droneTx = dv[0] / dv[1];
                    droneTy = dv[2] / dv[1];
                }
                else
                    droneHide = true;
            }
        }
        const float* f[2] = {fr, fl};
        float spanSum = 0.0f;
        int spanN = 0;
        for (int e = 0; e < 2; ++e)
        {
            const float hl = f[e][0], hr = f[e][1];
            const float span = hr - hl;
            if (span < 0.1f)
                continue;
            // AER HUD DEPTH (2026-12-17, settings::kHudAerDepth): "Infinity (as normal stereo)" -- each eye's HUD on its own
            // straight-ahead, no IPD term: the depth normal stereo's shared HUD target has. "HUD distance": converged there.
            const float target = aer && settings::kHudAerDepth == 1 ? 0.0f : (e == 0 ? 0.5f : -0.5f) * ipd / dist;
            fx[e] = (target + droneTx - 0.5f * (hl + hr)) / span + settings::kHudOffsetX * 0.01f;
            if (droneHide)
                fx[e] = 2.0f; // (two widths over: out of the eye)
            spanSum += span;
            ++spanN;
        }
        // Vertically the same in both eyes: the HUD's centre to eye level (vb..vt up-positive; screen y grows down).
        const float vb = fr[2], vt = fr[3];
        if (vt - vb > 0.1f)
            fy = (0.5f * (vb + vt) - droneTy) / (vt - vb) + settings::kHudOffsetY * 0.01f;
        on = true;
        // (TRUE AIM: the drone's part of the shift in NDC, right / up -- aermark's marker correction, AER only as its correction is)
        const bool droneShift = drone && !droneHide && aer && spanN > 0 && vt - vb > 0.1f;
        g_droneNdc[0].store(droneShift ? 2.0f * droneTx / (spanSum / spanN) : 0.0f, std::memory_order_relaxed);
        g_droneNdc[1].store(droneShift ? 2.0f * droneTy / (vt - vb) : 0.0f, std::memory_order_relaxed);
        static int droneState = -1, droneLines = 0;
        const int st = !drone ? 0 : droneHide ? 2 : 1;
        if (st != droneState && droneLines < 200)
        {
            ++droneLines;
            BPVR_LOG("hud per eye: %s", st == 1   ? "the drone / remote camera -- the HUD's centre follows the drone camera's forward (the game's aim)"
                                        : st == 2 ? "the drone camera's forward is over 75 deg from the view -- the HUD moved out of the eye"
                                                  : "the HUD's centre back to the view");
        }
        droneState = st;
    }
    else
    {
        g_droneNdc[0].store(0.0f, std::memory_order_relaxed);
        g_droneNdc[1].store(0.0f, std::memory_order_relaxed);
    }
    // ROW TRIM: the shared shift, on its own -- "HUD placed per eye" off or no in-game HUD (menus kept in stereo, subtitles)
    // included. Vertically the same fy as above; a draw with a half-width viewport (no per-eye shift this frame) gets the HUD
    // offsets only, as the shared target does (UiEye: kShared).
    if (shift2)
    {
        const float vb = fr[2], vt = fr[3];
        fy = (0.5f * (vb + vt)) / (vt - vb) + settings::kHudOffsetY * 0.01f;
        if (!on)
            fx[0] = fx[1] = settings::kHudOffsetX * 0.01f;
        on = true;
    }
    g_fracX[0].store(fx[0], std::memory_order_relaxed);
    g_fracX[1].store(fx[1], std::memory_order_relaxed);
    g_fracX[kShared].store(shift2 ? settings::kHudOffsetX * 0.01f : 0.0f, std::memory_order_relaxed);
    g_fracY.store(fy, std::memory_order_relaxed);
    g_aerEye.store(on && aer ? (stamp.eye ^ 1) : -1, std::memory_order_relaxed);
    g_nvAerEye.store(aer ? (stamp.eye ^ 1) : -1, std::memory_order_relaxed); // (AER NVG EYE: with or without the HUD shift)
    // (FRAME-SEQUENTIAL, BOTH EYES PER FRAME, 2026-12-20: the main output holds the left eye whole too -- no half-width UI draw is an
    // eye's; the right eye renders in our second output, which has no game HUD)
    g_fullFrame.store(on && (aer || (haveStamp && stamp.bothEyes)) && stamp.fullFrame, std::memory_order_relaxed); // (FRAME-SEQUENTIAL)
    g_trimH.store(trimH, std::memory_order_relaxed);
    for (int v = 0; v < 2; ++v) // (COLUMN TRIM: before the flag, so a reader that sees it on finds the values)
    {
        g_colX0[v].store(colX0[v], std::memory_order_relaxed);
        g_colW[v].store(colW[v], std::memory_order_relaxed);
    }
    g_colWm.store(colW[0], std::memory_order_relaxed);
    g_colHalfW.store(static_cast<int>(width / 2), std::memory_order_relaxed);
    g_colShift.store(colShift && shift2, std::memory_order_relaxed);
    g_twoViewShift.store(shift2, std::memory_order_relaxed);
    g_on.store(on, std::memory_order_relaxed);
    // SHARED UI TARGET (2026-12-15, review HE-2): with two views the game draws its HUD into ONE eye-sized texture at full
    // width and lays it into both halves, so no draw has an eye and nothing can be shifted (0 shifted all session in the
    // 2026-12-14 log) -- while the 5 s check took that for a lost target and recorded + analysed a frame every 5 s for the
    // whole session. Latched here (no 5 s re-looks, one look a minute in case the HUD moves to a per-eye target) and shown
    // in the dashboard row's note; cleared when the mode or the on state changes.
    static bool sharedTarget = false;
    static unsigned long long sharedRelookAt = 0;
    static bool lastOn = false, lastAer = false;
    // ANALYSIS state (below; declared here since 2026-12-17 so the AER switch can reset it -- F4).
    static int state = 0;      // 0 waiting, 1 recording, 2 stopped: read at this Present
    static int recordLeft = 0; // (F4) Presents still to record: 2 in AER (both eyes' frames, so both UI targets of a swapped pair)
    static int analysedAer = -1; // (F4) the mode of the last analysis: 1 AER, 0 two views, -1 none yet
    static bool lostTarget = false;
    static unsigned long long inGameSince = 0, nextTry = 0;
    static int passes = 0, files = 0;
    static int lines = 0, totalLines = 0; // (the 5 s line: 40, +10 at each AER switch, 400 a session)
    static int lastDepth = -1;
    static bool lastShift2 = false; // (ROW TRIM)
    const int depthMode = on && aer ? settings::kHudAerDepth : -1;
    if (on != lastOn || (on && aer != lastAer) || depthMode != lastDepth || shift2 != lastShift2)
    {
        char depth[48];
        if (on && aer && settings::kHudAerDepth == 1)
            snprintf(depth, sizeof(depth), "infinity (as two views)");
        else
            snprintf(depth, sizeof(depth), "distance %.2f m", settings::kHudDistanceM);
        // (ROW TRIM, 2026-12-18) the two views' shared shift (the same in both views: no IPD term on the shared target)
        char trim[160] = "";
        if (shift2)
            snprintf(trim, sizeof(trim), "; two views, row trim: each view renders %u of %u rows -- the shared UI target moved %+.1f%% of its height, %+.1f%% "
                     "of its width", trimH ? trimH : height, height, fy * 100.0f, settings::kHudOffsetX);
        if (colShift) // (2026-12-20, COLUMN TRIM)
            BPVR_LOG("hud per eye: two views, column trim: the left view renders columns %d..%d of its half, the right %d..%d (%u) -- the HUD laid out %d "
                     "wide (the main view's) and drawn over a viewport that wide centred on each half's centre: left %+d, right %+d columns",
                     colX0[0], colX0[0] + colW[0], colX0[1], colX0[1] + colW[1], width / 2, colW[0], static_cast<int>(width / 4) - colX0[0] - colW[0] / 2,
                     static_cast<int>(width / 4) - colX0[1] - colW[0] / 2);
        BPVR_LOG("hud per eye: %s%s (left eye %+.1f%%, right eye %+.1f%% of the eye's width; %+.1f%% of its height; %s)%s", on ? "on" : "off",
                 on ? (aer ? ", alternating eye" : ", two views") : "", fx[0] * 100.0f, fx[1] * 100.0f, fy * 100.0f, depth, trim);
        // (2026-12-17, F4) The HUD up in the other mode than the last UI-target search ran in (AER switched with the HUD up, or
        // stereo came back in the other mode): the target is looked for again (up to 3 more searches; no more than 20 in all
        // otherwise), and the 5 s line gets 10 more lines.
        if (on && analysedAer >= 0 && (aer ? 1 : 0) != analysedAer)
        {
            passes = std::min(passes, 17);
            nextTry = now + 1500;
            lines = std::min(lines, 30);
            static int switchLogs = 0;
            if (switchLogs++ < 20)
                BPVR_LOG("hud per eye: now %s, the UI target was found in %s: looking for it again in 1.5 s", aer ? "alternating eye" : "two views",
                         analysedAer ? "alternating eye" : "two views");
        }
        lastOn = on;
        lastAer = aer;
        lastDepth = depthMode;
        lastShift2 = shift2;
        sharedTarget = false;
        if (shift2)
            snprintf(settings::gHudPerEyeNote, sizeof(settings::gHudPerEyeNote), "%s; two views, row trim: looking for the HUD's target",
                     settings::kHudPerEye ? "on" : "off");
        else
            snprintf(settings::gHudPerEyeNote, sizeof(settings::gHudPerEyeNote), "%s",
                     !settings::kHudPerEye ? "stereo: IPD for the HUD" : on ? "on: looking for the HUD's target" : "on in stereo, with the HUD up");
    }
    // RTV CACHE FLUSH (2026-12-15, review HE-3): the game re-creates its render targets when stereo / AER starts or stops.
    // (ROW TRIM, 2026-12-18: and when the rows a view renders change -- the view's pixel size, so its targets, change with
    // them; with the shift on the UI target is looked for again in 1.5 s, as at an AER switch.)
    {
        static bool lastStereo = false, lastAlt = false;
        static unsigned lastTrimH = 0;
        // (2026-12-20, COLUMN TRIM: and the views' widths -- a change of them is handled as a row-trim change: the views' targets
        // are re-made at the new sizes, the UI targets looked for again)
        static int lastColW[2] = {};
        const bool colChanged = colW[0] != lastColW[0] || colW[1] != lastColW[1];
        if (stereo != lastStereo || alternating != lastAlt || trimH != lastTrimH || colChanged)
        {
            FlushRtvCache();
            if (colChanged)
            {
                g_sharedShiftRes.store(nullptr, std::memory_order_relaxed);
                g_uiTarget3.store(nullptr, std::memory_order_relaxed);
                g_uiTarget4.store(nullptr, std::memory_order_relaxed);
                if (lastStereo && stereo)
                {
                    g_uiTarget.store(nullptr, std::memory_order_relaxed);
                    g_uiTarget2.store(nullptr, std::memory_order_relaxed);
                    g_uiStandby.store(nullptr, std::memory_order_relaxed);
                }
                if (on)
                {
                    passes = std::min(passes, 17);
                    nextTry = now + 1500;
                    static int colLogs = 0;
                    if (colLogs++ < 20)
                        BPVR_LOG("hud per eye: column trim now %d / %d columns (left / right view; was %d / %d): looking for the UI target again in 1.5 s",
                                 colW[0], colW[1], lastColW[0], lastColW[1]);
                }
                lastColW[0] = colW[0];
                lastColW[1] = colW[1];
            }
            if (trimH != lastTrimH)
            {
                // (2026-12-18, the review) No target counts as shifted until a draw at the new height is (TwoViewShifting). A change
                // while stereo stays up from one Present to the next (the trim switched in the dashboard) also forgets the UI target
                // itself: the view's targets are re-made at the new size, and a stale pointer -- or a new texture at its address --
                // would take the shared shift until the search below. (Not at a stereo start / stop -- an AER switch's re-setup
                // included: the pool hands the eye's targets back, and the AER switch has its own look, F4 above.)
                g_sharedShiftRes.store(nullptr, std::memory_order_relaxed);
                if (lastStereo && stereo)
                {
                    g_uiTarget.store(nullptr, std::memory_order_relaxed);
                    g_uiTarget2.store(nullptr, std::memory_order_relaxed);
                    g_uiStandby.store(nullptr, std::memory_order_relaxed);
                }
            }
            if (trimH != lastTrimH && on)
            {
                passes = std::min(passes, 17);
                nextTry = now + 1500;
                static int trimLogs = 0;
                if (trimLogs++ < 20)
                    BPVR_LOG("hud per eye: row trim now %u rows a view (was %u): looking for the UI target again in 1.5 s", trimH, lastTrimH);
            }
            lastStereo = stereo;
            lastAlt = alternating;
            lastTrimH = trimH;
        }
    }
    // STANDBY UI TARGET (2026-12-26, above g_uiStandby): 3 frames in a row with the HUD's indexed draws only in the standby -> the
    // two swapped (the shift follows from the next frame on, not 5-10 s later).
    {
        static int standbyRun = 0;
        const unsigned cur = g_idxCurrent.exchange(0, std::memory_order_relaxed), sb = g_idxStandby.exchange(0, std::memory_order_relaxed);
        ID3D11Resource* const standby = g_uiStandby.load(std::memory_order_relaxed);
        standbyRun = on && standby && cur == 0 && sb > 0 ? standbyRun + 1 : 0;
        if (standbyRun >= 3)
        {
            standbyRun = 0;
            ID3D11Resource* const was = g_uiTarget.load(std::memory_order_relaxed);
            const unsigned ww = g_uiW.load(std::memory_order_relaxed), wh = g_uiH.load(std::memory_order_relaxed);
            g_uiW.store(g_uiStandbyW.load(std::memory_order_relaxed), std::memory_order_relaxed);
            g_uiH.store(g_uiStandbyH.load(std::memory_order_relaxed), std::memory_order_relaxed);
            g_uiTarget.store(standby, std::memory_order_relaxed);
            if (was && ww)
            {
                g_uiStandbyW.store(ww, std::memory_order_relaxed);
                g_uiStandbyH.store(wh, std::memory_order_relaxed);
                g_uiStandby.store(was, std::memory_order_relaxed);
            }
            else
                g_uiStandby.store(nullptr, std::memory_order_relaxed);
            static int swapLogs = 0;
            if (swapLogs++ < 200)
                BPVR_LOG("hud per eye: the HUD moved to the standby UI target %p (%u indexed draws there last frame, none in %p) -- swapped (night vision %s)",
                         static_cast<void*>(standby), sb, static_cast<void*>(was), nvg::NightVisionOn() ? "on" : "off");
        }
    }
    // ANALYSIS: one frame recorded (Present to Present) 3 s into each in-game stretch (the UI target looked for again;
    // up to 20), the first 3 also written out (with HUD draw dumps on); while no UI target is known, again every 10 s.
    // (2026-12-15, review HE-2 / HE-1: the Sleep(1) at Present between stopping the recording and reading it went -- the
    // recording stops at one Present (state 2) and is read at the next, so no in-flight writer is still filling it.)
    // (2026-12-17, F4: in AER two frames are recorded -- recordLeft -- one per eye, so both textures of a swapped UI-target pair
    // show up as the composites' t0. The state's statics are declared above the mode-change block.)
    // (2026-12-10, user: "AER hud is not offsetting per eye" -- live 11:40: shifting worked, then the game moved its HUD to
    // another texture and only full-screen draws reached the known one, 0 shifted from then on) A 5 s window with the HUD on
    // and nothing shifted looks for the UI target again at once (lostTarget).
    // WORLD MARKERS (2026-12-09, user: the world markers aren't IPD-offset; they "appear when in ADS and pressing A a single
    // time"): 0.6 s after an A press in game, one frame is recorded and written out too (3 at most) -- against the
    // ordinary dumps, the marker's draws and the target they go to.
    // (2026-12-15, review HE-1: every one of these dump triggers only with settings::kHudDrawDumps -- each dump froze the game
    // thread 80-95 ms -- and each source counts its own dumps; markerWhy names it in the log: one shared counter had logged
    // a reticle frame as "WORLD MARKER frame 4 of 3".)
    static bool aWas = false, markerFrame = false;
    static unsigned long long markerAt = 0;
    static int markerDumps = 0, aDumps = 0;
    static const char* markerWhy = "";
    {
        vrinput::PadState pad;
        const bool a = vrinput::GetPad(&pad) && (pad.buttons & 0x1000) != 0; // XINPUT_GAMEPAD_A
        if (a && !aWas && on && aDumps < 3 && !markerAt && settings::kHudDrawDumps)
        {
            markerAt = now + 600;
            ++aDumps;
            markerWhy = "WORLD MARKER frame (0.6 s after an A press)";
        }
        aWas = a;
    }
    // RETICLE FRAMES (2026-12-13, user: none of the captured HUD textures is the reticle -- it may be a vector shape or go
    // to another target). One frame recorded 1.2 s into a held LT (the game's ADS, its reticle up) and one 1.5 s after
    // letting go, into bpvr_hud_draws.txt (2 pairs a session): the draws only in the aiming frame are the reticle's.
    {
        static unsigned long long ltSince = 0, ltReleasedAt = 0;
        static int adsDumps = 0;
        static bool armedAfter = false;
        vrinput::PadState pad;
        const bool lt = vrinput::GetPad(&pad) && pad.leftTrigger > vrinput::kTriggerOn;
        if (lt)
        {
            if (!ltSince)
                ltSince = now;
            ltReleasedAt = 0;
            if (now - ltSince > 1200 && !markerAt && state == 0 && adsDumps < 2 && !armedAfter && settings::kHudDrawDumps)
            {
                markerAt = now;
                armedAfter = true;
                ++adsDumps;
                markerWhy = "RETICLE FRAME (aiming)";
                BPVR_LOG("hud per eye: RETICLE FRAME %d -- aiming (LT held 1.2 s), recorded now", adsDumps);
            }
        }
        else
        {
            if (ltSince && !ltReleasedAt)
                ltReleasedAt = now;
            ltSince = 0;
            if (armedAfter && ltReleasedAt && now - ltReleasedAt > 1500 && !markerAt && state == 0)
            {
                armedAfter = false;
                if (settings::kHudDrawDumps)
                {
                    markerAt = now;
                    markerWhy = "RETICLE FRAME (not aiming)";
                    BPVR_LOG("hud per eye: RETICLE FRAME %d -- not aiming (1.5 s after LT), recorded now", adsDumps);
                }
            }
        }
    }
    // CONVERSATION BACKDROP (2026-12-13, user: the conversation's blur "doesn't move with the camera ... I can see visible
    // boxes, almost like someone made a false blur texture"; log: no depth range blur draw during page 0x17, while the UI
    // target took ~170 draws a frame instead of 6-16). 1.5 s after the conversation page comes up, one frame is recorded
    // and written out (each conversation, 3 at most) -- the UI target's draws with their textures, to find the backdrop.
    // (2026-12-16, fix (e)) The UI target looked for again 1 s after a conversation / cutscene starts and 0.5 s after it ends:
    // the dialogue camera's post chain lays the image down elsewhere (the 10:00:09 talk: the lighting's own RT0), and with two
    // views the next look was up to a minute away -- for the HUD per eye too.
    static unsigned long long convRelookAt = 0;
    {
        static bool convWas = false;
        static int convDumps = 0;
        const bool conv = bpvr::game::MenuPageId() == 0x17 || settings::gConversation; // (gConversation: held through the page's short drops)
        // (CUTSCENES, 2026-12-14: a cutscene counts too -- log 09:23: a cutscene drew the same blurred backdrop outside page 0x17,
        // where its pass was LEARNT as normal. No learning during one; in first person with Cutscenes = Off it is skipped.)
        const bool convOrCut = conv || bpvr::game::CutsceneOn();
        g_convPage.store(conv);
        // (2026-12-16, fix (c): the baseline learns only in real play, the scene over for 3 s -- g_baseLearn above)
        static unsigned long long convOffSince = 0;
        static bool sawPage = false;
        if (convOrCut)
            convOffSince = 0;
        else if (!convOffSince)
            convOffSince = now;
        const bool learn = !convOrCut && now - convOffSince >= 3000 && bpvr::game::PlayingInWorld() && !bpvr::game::BackMenuOpen();
        g_baseLearn.store(learn, std::memory_order_relaxed);
        if (learn && g_convPlayFrames.load() < 100000)
            g_convPlayFrames.fetch_add(1); // (the baseline's gameplay time)
        if (convOrCut != g_convUp.load())
        {
            g_convUp.store(convOrCut);
            convRelookAt = now + (convOrCut ? 1000 : 500);
            if (convOrCut)
            {
                sawPage = false;
                size_t base = 0, eyeBase = 0, known = 0;
                int leadIn = 0;
                {
                    std::lock_guard<std::mutex> lock(g_convMutex);
                    g_convPasses.clear();
                    // (2026-12-17) the passes the baseline took in the 1.5 s before this scene: its lead-in, not normal play
                    for (const BaseAdd& a : g_baseRecent)
                        if (now - a.at <= 1500)
                            leadIn += static_cast<int>((a.image ? g_convBase : g_eyeBase).erase(a.ps));
                    g_baseRecent.clear();
                    base = g_convBase.size();
                    eyeBase = g_eyeBase.size();
                    known = g_backdropIds.size();
                }
                bokehdof::NextScene(); // (DEPTH OF FIELD IN SCENES: this scene's counts and lines)
                static int leadLogs = 0;
                if (leadIn && leadLogs++ < 40)
                    BPVR_LOG("conversation backdrop: %d pass(es) first seen in the 1.5 s before this scene dropped from the baseline (its lead-in)", leadIn);
                static int startLogs = 0;
                if (startLogs++ < 100)
                    BPVR_LOG("conversation backdrop: a %s began -- watching UI target %p + %p, final image %p / %p / %p / %p; baseline %zu shader(s) "
                             "(+%zu elsewhere) over %d frames of play, %zu known backdrop id(s)",
                             conv ? "conversation" : "cutscene", static_cast<void*>(g_uiTarget.load()), static_cast<void*>(g_uiTarget2.load()),
                             static_cast<void*>(g_finalSrc[0].load()), static_cast<void*>(g_finalSrc[1].load()), static_cast<void*>(g_finalSrc[2].load()),
                             static_cast<void*>(g_finalSrc[3].load()), base, eyeBase, g_convPlayFrames.load(), known);
            }
            else
            {
                // (f) THE SUMMARY: one line per pixel shader that drew a full-screen Draw(6) into a screen-sized target in it -- where,
                // whether real play had it (into the image you see / elsewhere: either makes it normal), whether it is a known
                // backdrop id, how often it was skipped. If the blur stays, its pass is the one "on the conversation page" into the
                // final image with 0 skipped; a "YES" under normal in play says why it was left alone.
                std::vector<std::pair<void*, ConvPass>> scenePasses;
                {
                    std::lock_guard<std::mutex> lock(g_convMutex);
                    scenePasses.assign(g_convPasses.begin(), g_convPasses.end());
                    g_convPasses.clear();
                }
                // (the image you see first, then the conversation page's, then the most drawn: the 16 lines keep the backdrop's)
                std::sort(scenePasses.begin(), scenePasses.end(), [](const std::pair<void*, ConvPass>& a, const std::pair<void*, ConvPass>& b) {
                    const bool at = (a.second.where & 3u) != 0, bt = (b.second.where & 3u) != 0;
                    if (at != bt)
                        return at;
                    if (a.second.onPage != b.second.onPage)
                        return a.second.onPage;
                    return a.second.draws > b.second.draws;
                });
                static int summaryLines = 0;
                const long long skipped = g_convSkipped.exchange(0);
                if (summaryLines < 400)
                {
                    ++summaryLines;
                    BPVR_LOG("conversation backdrop: that %s is over -- %zu full-screen pass shader(s) into screen-sized targets, %lld draw(s) skipped%s",
                             sawPage ? "conversation" : "cutscene", scenePasses.size(), skipped,
                             settings::kConversationBackdrop ? " (Conversation backdrop is ON: nothing is skipped)" : "");
                    int lines = 0;
                    for (const auto& p : scenePasses)
                    {
                        if (lines++ >= 40 || summaryLines >= 400) // (2026-12-17: 16 -> 40 -- the 12-17 third-person talks' 3 bokeh passes were cut off)
                            break;
                        ++summaryLines;
                        const ConvPass& c = p.second;
                        char where[96];
                        snprintf(where, sizeof(where), "%s%s%s", (c.where & 1u) ? " the UI target" : "", (c.where & 2u) ? " the final image" : "",
                                 (c.where & 4u) ? " another screen-sized target" : "");
                        const char* name = nvg::ShaderIdName(c.id); // (SHADER NAMES)
                        BPVR_LOG("conversation backdrop:   pixel shader %p id %016llX (%s) into%s: %lld draw(s), %lld skipped; %s; normal in play: into "
                                 "the image you see %s, elsewhere %s; known backdrop id %s",
                                 p.first, c.id, *name ? name : "unnamed", where, c.draws, c.skipped, c.onPage ? "on the conversation page" : "outside the page",
                                 c.inBase ? "YES" : "no", c.inEyeBase ? "YES" : "no", c.known ? "YES" : "no");
                    }
                    // (2026-12-17) What this scene drew that the last one didn't, and the other way round -- by name (the bokeh passes
                    // show up between a third-person talk and a third-person-off one).
                    static std::set<unsigned long long> lastIds;
                    static bool haveLast = false;
                    static const char* lastKind = "";
                    std::set<unsigned long long> ids;
                    for (const auto& p : scenePasses)
                        if (p.second.id)
                            ids.insert(p.second.id);
                    auto list = [](const std::set<unsigned long long>& a, const std::set<unsigned long long>& b) {
                        std::string out;
                        for (unsigned long long id : a)
                        {
                            if (b.count(id))
                                continue;
                            if (out.size() > 600)
                            {
                                out += ", ...";
                                break;
                            }
                            const char* n = nvg::ShaderIdName(id);
                            char hex[24];
                            snprintf(hex, sizeof(hex), "%016llX", id);
                            out += (out.empty() ? "" : ", ") + std::string(*n ? n : hex);
                        }
                        return out.empty() ? std::string("none") : out;
                    };
                    if (haveLast && summaryLines < 400)
                    {
                        ++summaryLines;
                        BPVR_LOG("conversation backdrop: new since the last %s: %s; gone: %s", lastKind, list(ids, lastIds).c_str(), list(lastIds, ids).c_str());
                    }
                    lastIds.swap(ids);
                    haveLast = true;
                    lastKind = sawPage ? "conversation" : "cutscene";
                }
                // DEPTH OF FIELD IN SCENES: this scene's bokeh, one line (100 a session); then the play stretch counts on its own.
                {
                    using namespace bokehdof;
                    const long long w = g_draws[1].load(), b1 = g_draws[2].load(), b2 = g_draws[3].load();
                    const long long rep = g_replaced.load(), skp = g_skipped.load(), left = g_left.load();
                    if (g_summaries.fetch_add(1) < 100)
                    {
                        char why[160];
                        if (!b2)
                            snprintf(why, sizeof(why), "no bokeh last pass in it");
                        else
                            snprintf(why, sizeof(why), "%lld skipped, %lld left; \"1st person + scenes: depth blur\" %s%s", skp, left,
                                     settings::kDepthRangeBlur ? "on: the game's blur" : "off", left ? " -- see the depth of field lines" : "");
                        BPVR_LOG("depth of field (scenes): that %s's bokeh: weight %lld, blur1 %lld, blur2 %lld draws; %lld replaced (%s)",
                                 sawPage ? "conversation" : "cutscene", w, b1, b2, rep, why);
                    }
                    NextScene();
                }
            }
        }
        if (conv)
            sawPage = true;
        if (conv && !convWas)
            g_convIndex.fetch_add(1, std::memory_order_relaxed); // (TWO SIGHTINGS: a new conversation)
        if (conv && !convWas && convDumps < 3 && !markerAt && settings::kHudDrawDumps)
        {
            markerAt = now + 1500;
            ++convDumps;
            markerWhy = "NPC conversation frame";
            BPVR_LOG("hud per eye: NPC conversation up -- recording a frame in 1.5 s (bpvr_hud_draws.txt)");
        }
        convWas = conv;
        // FORGET THE CONVERSATION BACKDROP (dashboard button, 2026-12-15 review HE-4)
        if (settings::ConsumeForgetBackdropButton())
        {
            size_t n = 0;
            {
                std::lock_guard<std::mutex> lock(g_convMutex);
                n = g_backdropIds.size();
                g_backdropIds.clear();
                g_backdropSeen.clear();
                g_playChecked.clear();
            }
            SaveBackdropIdsAsync();
            BPVR_LOG("conversation backdrop: %zu learnt shader id(s) forgotten (dashboard); bpvr_backdrop.txt emptied", n);
        }
    }
    if (state == 2)
    {
        // (the recording stopped at the last Present: read it now)
        const bool write = settings::kHudDrawDumps && (files < 3 || markerFrame);
        if (markerFrame && write)
            BPVR_LOG("hud per eye: %s (dump %d) -- in bpvr_hud_draws.txt", markerWhy, markerDumps);
        Analyse(g_recCount.load(), width, height, fx, fy, write);
        if (files < 3 && !markerFrame)
            ++files;
        if (on)
            analysedAer = aer ? 1 : 0; // (F4: the mode this search ran in)
        markerFrame = false;
        state = 0;
        nextTry = ~0ull; // (2026-12-06: no timed retry -- the next look is when the HUD shows again, below)
    }
    if (state == 1)
    {
        // (2026-12-17, F4) AER: one more Present recorded -- the other eye's frame -- before the recording stops.
        if (--recordLeft <= 0)
        {
            g_dumping.store(false, std::memory_order_relaxed);
            state = 2;
        }
    }
    if (state == 0 && markerAt && now >= markerAt)
    {
        markerAt = 0;
        ++markerDumps;
        markerFrame = true;
        g_recCount.store(0, std::memory_order_relaxed);
        g_seq.store(0, std::memory_order_relaxed);
        g_dumping.store(true, std::memory_order_relaxed);
        state = 1;
        recordLeft = on && aer ? 2 : 1;
    }
    if (on)
    {
        if (!inGameSince)
        {
            inGameSince = now;
            nextTry = now + 3000;
        }
    }
    else
        inGameSince = 0;
    // (2026-12-06, user: seek when a menu closes or the HUD is shown again, if not found yet): a look 3 s after each time the
    // in-game HUD comes back (a menu closed, the HUD shown) while no target is known; once found, 20 looks in all.
    if (convRelookAt && on && state == 0 && now >= convRelookAt)
    {
        convRelookAt = 0; // (CONVERSATION BACKDROP, fix (e): the scene started / ended -- one look now; waits while the shift is off)
        nextTry = now;
        passes = std::min(passes, 19);
    }
    if (sharedTarget && on && state == 0 && now >= sharedRelookAt)
    {
        sharedRelookAt = now + 60000; // (SHARED UI TARGET: one quiet look a minute, in case the HUD moved to a per-eye target)
        nextTry = now;
        passes = std::min(passes, 19);
    }
    if (lostTarget && state == 0 && on)
    {
        lostTarget = false;
        nextTry = now;
        passes = std::min(passes, 19);
        static int relooks = 0;
        if (relooks++ < 30)
            BPVR_LOG("hud per eye: nothing shifted for 5 s with the HUD on: looking for the UI target again");
    }
    if (state == 0 && on && (passes < 20 || !g_uiTarget.load()) && now >= nextTry)
    {
        g_recCount.store(0, std::memory_order_relaxed);
        g_seq.store(0, std::memory_order_relaxed);
        g_dumping.store(true, std::memory_order_relaxed);
        state = 1;
        recordLeft = aer ? 2 : 1;
        ++passes;
    }
    static unsigned long long nextLog = 0;
    if (now >= nextLog)
    {
        nextLog = now + 5000;
        const long long sh = g_shifted.exchange(0), full = g_skippedFull.exchange(0), ud = g_uiDraws.exchange(0), ne = g_uiNoEye.exchange(0);
        const long long shL = g_shiftedEye[0].exchange(0), shR = g_shiftedEye[1].exchange(0), nonIdx = g_shiftedNonIdx.exchange(0);
        const long long eyeChecked = g_eyeChecked.exchange(0), eyeAgreed = g_eyeAgreed.exchange(0);
        const long long eyeRChecked = g_eyeRenderChecked.exchange(0), eyeRAgreed = g_eyeRenderAgreed.exchange(0);
        const long long shS = g_shiftedShared.exchange(0); // (ROW TRIM: the two views' shared shift)
        const char* const perEye = settings::kHudPerEye ? "on" : "off"; // (the row's own state, ahead of the row trim's note)
        if (on && sh == 0)
        {
            // SHARED UI TARGET (above): two views, draws reached the target and none had an eye -- the one full-width target;
            // anything else (nothing reached it, or AER with only full-screen draws: the HUD moved, 2026-12-10) looks again.
            // (ROW TRIM, 2026-12-18) With the shared shift on, every draw covering the target has the shared "eye" -- none with
            // one means the target's draws don't fit it (not the whole target, nor its bottom trimmed rows): said once, latched
            // the same way. The scene's lay-in reaching the target with it (full) and no HUD draw: the HUD is hidden -- the
            // target is right, nothing to look for.
            if (!aer && ud > 0 && ne == ud)
            {
                if (!sharedTarget)
                {
                    sharedTarget = true;
                    sharedRelookAt = now + 60000;
                    g_sharedShiftRes.store(nullptr, std::memory_order_relaxed); // (the review: nothing lifted -- no marker correction)
                    static int told = 0;
                    if (told++ < 5)
                    {
                        if (shift2)
                            BPVR_LOG("hud per eye: two views, row trim: none of the %lld draws into the UI target covers it (viewport not the whole "
                                     "target, nor its bottom %u rows): the HUD can't be moved up -- it sits about %.0f deg low; one look a minute",
                                     ud, trimH, std::atan(-0.5f * (fr[2] + fr[3])) * 57.29578f);
                        else
                            BPVR_LOG("hud per eye: two views draw the HUD into one shared full-width UI target (%lld draws, none with an eye): nothing "
                                     "can be shifted per eye in this mode (it works with alternating eye) -- no 5 s re-looks now, one a minute",
                                     ud);
                    }
                    if (shift2)
                        snprintf(settings::gHudPerEyeNote, sizeof(settings::gHudPerEyeNote), "%s; two views, row trim: the HUD target's draws don't fit, no shift",
                                 perEye);
                    else
                        snprintf(settings::gHudPerEyeNote, sizeof(settings::gHudPerEyeNote), "two views: one shared HUD target, no shift (AER only)");
                }
            }
            else if (shift2 && !hud)
            {
                // (2026-12-18, the row-trim review) Only with the in-game HUD down: with it up, the lay-in alone reaching the target
                // is the 2026-12-10 case (the game moved its HUD to another texture) and looks again below, as in AER -- the shared
                // shift keeps `on` across HUD show / hide, so the "3 s after the HUD comes back" look no longer covers it. HUD down
                // and nothing reaching the target (a stereo page that doesn't lay into it, a stale target): one look a minute, not
                // one every 5 s (each look records and analyses a frame).
                static unsigned long long hiddenRelookAt = 0;
                if (ud > 0 && full > 0)
                {
                    sharedTarget = false;
                    snprintf(settings::gHudPerEyeNote, sizeof(settings::gHudPerEyeNote), "%s; two views, row trim: target found, no HUD drawn (5 s)", perEye);
                }
                else if (now >= hiddenRelookAt)
                {
                    hiddenRelookAt = now + 60000;
                    lostTarget = true;
                    if (!sharedTarget)
                        snprintf(settings::gHudPerEyeNote, sizeof(settings::gHudPerEyeNote), "%s; two views, row trim: looking for the HUD's target", perEye);
                }
            }
            else
            {
                lostTarget = true;
                g_sharedShiftRes.store(nullptr, std::memory_order_relaxed); // (the review: nothing lifted for 5 s with the HUD up)
                if (!sharedTarget && shift2)
                    snprintf(settings::gHudPerEyeNote, sizeof(settings::gHudPerEyeNote), "%s; two views, row trim: looking for the HUD's target", perEye);
                else if (!sharedTarget)
                    snprintf(settings::gHudPerEyeNote, sizeof(settings::gHudPerEyeNote), "on: looking for the HUD's target");
            }
        }
        else if (on && sh > 0)
        {
            sharedTarget = false;
            if (shift2)
                snprintf(settings::gHudPerEyeNote, sizeof(settings::gHudPerEyeNote), "%s; two views, row trim: %lld HUD draws moved %+.1f%% of the height (5 s)",
                         perEye, sh, fy * 100.0f);
            else
                snprintf(settings::gHudPerEyeNote, sizeof(settings::gHudPerEyeNote), "on: %lld HUD draws shifted per eye (5 s)", sh);
            // (2026-12-17, F4) AER: one eye's HUD shifted and not the other's -- that eye's frames draw their HUD into a texture
            // not known as the UI target (a swapped pair half found): looked for again (10 times a session at most).
            if (aer && (shL == 0) != (shR == 0))
            {
                static int oneEye = 0;
                if (oneEye++ < 10)
                {
                    lostTarget = true;
                    BPVR_LOG("hud per eye: AER: only the %s eye's HUD was shifted (%lld / %lld) -- looking for the other eye's UI target",
                             shL ? "left" : "right", shL ? shL : shR, shL ? shR : shL);
                }
            }
        }
        // (2026-12-26, diagnostic; user: "the hud connection keeps getting lost so it appears in each eye. Seems to happen when nvg's
        // are turned on most of the time" -- the 5 s line below stops at its cap, so a later loss never showed.) Each change of what
        // the shift did in the last 5 s: off / nothing shifted with the HUD on / one eye only / both eyes, with night vision's state.
        {
            static int lastShiftState = -1, stateLogs = 0;
            const int st = !on ? 0 : sh == 0 ? 1 : (aer && (shL == 0) != (shR == 0)) ? 2 : 3;
            if (st != lastShiftState && stateLogs < 300)
            {
                ++stateLogs;
                static const char* const kNames[4] = {"off", "NOTHING shifted (HUD on)", "ONE EYE only", "both eyes"};
                BPVR_LOG("hud per eye: shift now %s (5 s: %lld draws into the UI target, left %lld / right %lld; UI target %p + %p; night vision %s%s)",
                         kNames[st], ud, shL, shR, static_cast<void*>(g_uiTarget.load()), static_cast<void*>(g_uiTarget2.load()),
                         nvg::NightVisionOn() ? "ON" : "off", nvg::ThermalOn() ? ", thermal ON" : "");
                lastShiftState = st;
            }
        }
        if (on && lines < 40 && totalLines < 400)
        {
            ++lines;
            ++totalLines;
            BPVR_LOG("hud per eye: %lld draws into the UI target, %lld shifted (left %lld / right %lld / both views %lld: row trim), %lld without an eye "
                     "(viewport not a half / whole), %lld full-screen left alone, %lld non-indexed shifted (5 s)",
                     ud, sh, shL, shR, shS, ne, full, nonIdx);
        }
        // (2026-12-20, COLUMN TRIM) the shared-shift draws given their view's horizontal term, and those whose view wasn't known
        {
            const long long c0 = g_colShifted[0].exchange(0), c1 = g_colShifted[1].exchange(0), cn = g_colNoView.exchange(0);
            static int colLines = 0;
            if (on && (c0 || c1 || cn) && colLines < 60)
            {
                ++colLines;
                BPVR_LOG("hud per eye: column trim (5 s): %lld HUD draws placed for the left view, %lld for the right, %lld with the view unknown (no "
                         "horizontal term)",
                         c0, c1, cn);
            }
        }
        // (2026-12-17, F5, log only) Present's prediction (stamp.eye ^ 1) on the UI draws against the eye of the frame being drawn
        // (taa::AerRenderEye, sampled 1 in 8 -- the comparison the switch rule reads; review) and the latest frame callback's (can
        // already be the next frame's when the render thread runs a frame behind).
        static int eyeLines = 0;
        if (on && aer && (eyeChecked || eyeRChecked) && eyeLines < 30)
        {
            ++eyeLines;
            BPVR_LOG("hud per eye: AER eye check (5 s): Present's prediction agreed with the frame being drawn (its renderer's pose copy) on %lld of %lld "
                     "sampled UI draws, with the latest frame callback on %lld of %lld",
                     eyeRAgreed, eyeRChecked, eyeAgreed, eyeChecked);
        }
    }
}

bool AerShifting()
{
    return g_on.load(std::memory_order_relaxed) && g_aerEye.load(std::memory_order_relaxed) >= 0 && g_uiTarget.load(std::memory_order_relaxed);
}

void DroneShiftNdc(float out[2])
{
    out[0] = g_droneNdc[0].load(std::memory_order_relaxed);
    out[1] = g_droneNdc[1].load(std::memory_order_relaxed);
}

// ROW TRIM (2026-12-18): the two views' shared shift on (two views trimmed, every hook in place) and a UI target known.
// (2026-12-18, the review) And that target really being shifted (g_sharedShiftRes: a draw in it got the shared shift since the
// last trim change, latch or 5 s without one with the HUD up) -- the markers are lowered only where the HUD is lifted. Not a time
// window: the HUD shown again after a while then still has its markers corrected in its first frame.
bool TwoViewShifting()
{
    if (!g_on.load(std::memory_order_relaxed) || !g_twoViewShift.load(std::memory_order_relaxed))
        return false;
    ID3D11Resource* const shifted = g_sharedShiftRes.load(std::memory_order_relaxed);
    ID3D11Resource* const ui = g_uiTarget.load(std::memory_order_relaxed);
    return ui && shifted && (shifted == ui || IsUiTarget(shifted)); // (2026-12-20, COLUMN TRIM: any of the UI textures)
}

// PHOENIX HUD CENSUS (2026-12-23): the UI textures known now (for the census file's header; pointers only).
void UiTargets(void* out[4])
{
    out[0] = g_uiTarget.load(std::memory_order_relaxed);
    out[1] = g_uiTarget2.load(std::memory_order_relaxed);
    out[2] = g_uiTarget3.load(std::memory_order_relaxed);
    out[3] = g_uiTarget4.load(std::memory_order_relaxed);
}

// SOFT MASKS PER EYE (2026-12-23; softmask above): the game's writes of the Phoenix cb8 / cb9, copied for this context's list and
// as the last write on any context. Once the buffers are learnt, whether the shift is on or not (a write made before the shift
// came on is still what the buffer holds); before that, one atomic.
void OnConstantsUpdate(ID3D11DeviceContext* c, ID3D11Resource* dst, const D3D11_BOX* box, const void* src)
{
    ID3D11Resource* const c9 = softmask::g_cb9.load(std::memory_order_relaxed);
    if (!c9 || !dst || !c)
        return;
    const bool nine = dst == c9;
    if (!nine && dst != softmask::g_cb8.load(std::memory_order_relaxed))
        return;
    const unsigned gen = softmask::g_gen.load(std::memory_order_relaxed);
    Ctx& s = Get(c);
    const UINT size = nine ? 512u : 16u;
    if (!src || (box && (box->left != 0 || box->right < size)))
    {
        // (a partial write -- the census saw none: the copies no longer say what the buffer holds)
        (nine ? s.mask9Ok : s.mask8Ok) = false;
        std::lock_guard<std::mutex> lock(softmask::g_anyMutex);
        if (nine)
            softmask::g_anyRowsOk = false;
        else
            softmask::g_anyCount.store(-1, std::memory_order_relaxed);
        return;
    }
    if (nine)
    {
        memcpy(s.mask9, src, 512);
        s.mask9Ok = true;
        s.mask9Gen = gen;
        std::lock_guard<std::mutex> lock(softmask::g_anyMutex);
        memcpy(softmask::g_anyRows, src, 512);
        softmask::g_anyRowsOk = true;
    }
    else
    {
        uint32_t n = 0;
        memcpy(&n, src, 4);
        s.maskCount = n;
        s.mask8Ok = true;
        s.mask8Gen = gen;
        softmask::g_anyCount.store(static_cast<long long>(n), std::memory_order_relaxed);
    }
}

} // namespace bpvr::hudeye
