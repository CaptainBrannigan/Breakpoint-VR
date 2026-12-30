#include "dlss.h"

#include "game.h"
#include "log.h"
#include "settings.h"
#include "stereo.h"
#include "taa.h"

#include <d3d11_1.h>

#include "shaders/dlss_copy_ps.h" // g_dlssCopyPs (fxc /Fh, see shaders/build_dlss.cmd; after the Windows types)
#include "shaders/dlss_copy_vs.h" // g_dlssCopyVs
#include "shaders/dlss_mv_cs.h"   // g_dlssMotionCs

// NVIDIA's NGX SDK 310.9.16 (third_party/dlss: the headers and nvsdk_ngx_s.lib, the /MT static library -- build.ps1 links it
// with advapi32.lib; nvngx_dlss.dll is loaded by NGX itself from the exe folder or the path list below). Included by path,
// like nvapi.
#include "../../third_party/dlss/include/nvsdk_ngx.h"
#include "../../third_party/dlss/include/nvsdk_ngx_helpers.h"

#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>

// DLSS / DLAA (2026-12-18; settings::kDlss, off by default; user: "have another task implementing DLSS, turned off by default" /
// "also try implementing DLAA separate, to see which has a better effect"; the design spec dlss\spec.md with the mapping's
// readers: the TAA pass, the DLSS SDK, the mod's hooks, the post chain, and the render-scale lever's check).
// Why this shape (the facts it rests on):
//  - The game's TAA is one full-screen draw per view per frame (TemporalAA_ColorBoxYCoCg_Clamp_ps), recorded inside taa.cpp's
//    Hook3 run on a worker's DEFERRED context. Its inputs: t13 the tone map's display-referred LDR image (R10G10B10A2, 0..1 --
//    DLSS's LDR mode: no IsHDR, no exposure), t14 object motion (2 x (previous - current) UV, 0 where nothing moved), t15 LINEAR
//    view depth; cb5 its 192-byte constants (sizes, ReprojectionMatrix, SubPixelJitter); RT0 its output (o0.w = t13.a).
//  - NGX's D3D11 CreateFeature / EvaluateFeature refuse deferred contexts (nvsdk_ngx.h 516-518, 656-658) and NGX isn't thread
//    safe: every create, evaluate and release runs on the immediate context's thread -- inside the hooked ExecuteCommandList
//    (hudeye.cpp), or at Present.
//  - DLSS needs a motion vector per pixel (the TAA computes the camera's itself) and device depth: the mod's compute pass
//    (shaders/dlss.hlsl MotionCS, the TAA's own maths) writes both from t14 / t15 / cb5 / cb_g_Pass clipZToViewZ.
//  - DLSS's output must be a UAV (NVSDK_NGX_Result_FAIL_RWFlagMissing): a texture of the mod's, drawn into RT0 by CopyPS, which
//    keeps t13's alpha.
// How:
//  - RECORD (the worker): per deferred context, the targets / UAVs bound since its list began (by resource; with the game's
//    copies into textures, and what a FinishCommandList(TRUE) leaves bound) and its draws / dispatches. At the TAA draw a
//    record: the run's slot (two-view: the main view = the left eye 0, the second = the right 1; AER: the run's own eye, below;
//    flat frames: none), t13 / t14 / t15 and RT0 (referenced), the viewport, this run's TAA constants and the latest
//    clipZToViewZ uploaded on this thread, the rendered jitter (taa::CurrentRunJitter), the TAA's history reset (below). If
//    none of t13 / t14 / t15 was written earlier in this list ("ready": made by earlier lists), a copy draw is recorded right
//    after the game's TAA draw (every state it touches put back), gated by a constant the immediate context sets.
//  - FINISH: the record goes with the list (a small table, by pointer, the list referenced) and its case is decided --
//    2 ready: evaluated BEFORE the list runs (its copy draw puts DLSS's image in); 1 not ready but the TAA draw was the list's
//    last draw / dispatch: evaluated AFTER the list ran, then copied on the immediate context; 3 neither: not used (the layout
//    logged). 0: the TAA drawn on the immediate context itself -- evaluated right after its draw.
//  - EXECUTE (the immediate context): inside a context state of the mod's (ID3D11DeviceContext1::SwapDeviceContextState, so the
//    game's immediate state is untouched): the motion / depth pass, the feature made if needed (kept while the render size
//    fits it: DLSS's dynamic resolution), NGX's evaluate, the copy.
//  - PRESENT: NGX starts the first time a DLSS mode is picked and shuts down when it goes back to Off; DLSS proper's
//    render-scale lever (heap writes into the game's dynamic-resolution objects, below; only while DLSS evaluates both eyes);
//    the 10 s log and the note.
// The game's TAA draw always runs: Off, or any failure, leaves its image (case 2's copy draw is gated off). A failure of NGX
// (no NVIDIA RTX, an old driver, nvngx_dlss.dll missing, an NGX error) turns DLSS off for the session with the reason in the
// note and the log. Not in this build: skipping the game's TAA draw, a texture mip bias at c < 1, GPU timing. How verified: build
// only -- untested in game.
// DLSS IN AER (2026-12-18; user: "AER ignores motion vectors and same eyes seem to have the same effect on TAA, but no effect on
// the hands and gun ghosting ... Can we get dlaa working in AER?"). AER renders ONE view, the main view, alternating eyes, at
// the eye's whole half (3840x4320, never row-trimmed) with the eye's exact frustum. taa.cpp's Hook3 takes each TAA run's eye
// from the scene renderer's pose copy and patches the view's previous blocks to THAT eye's previous render for the run, so the
// TAA constants built inside it (cb5's ReprojectionMatrix) are same-eye, and taa::CurrentRunJitter's jitter is the eye's own
// record. So in AER:
//  - a run's slot is its EYE (0 left, 1 right), taken from the run itself (RunJitter aer / eye, as Hook3 took it), never from
//    a global set at Present; in two-view it stays the view (main 0, second 1). The mode (AER or two-view) is decided per run
//    at RECORD time, so the first frame after a switch is classified by what it rendered (a run whose eye wasn't recognised
//    from the pose copy is left to the game's TAA). Each slot keeps its own feature and history; in AER each is evaluated on
//    its eye's frames, every other frame;
//  - jitter: the run's rendered jitter converted exactly as in two-view (the eye's own frames: each eye gets every other index
//    of the game's pattern -- the 10 s line shows each eye's spread; 2026-12-18 review: with the game's Halton patterns each
//    eye's x stays in one half pixel, JitterProblem flags it in the line and the note and points to "AER: jitter pattern" 7 / 8,
//    which is never written for DLSS); motion: MotionCS unchanged, from the run's cb5 and t14 -- with "AER: TAA ignores motion
//    vectors" (MaxViewDepthParams.x = 0) every pixel is the sky case, the camera's motion only (kept on purpose: that row is the
//    A/B for DLSS's motion too, and "motion vectors per eye" is documented as unused under it -- the note says so); with "AER:
//    motion vectors per eye" t14 is against the same eye's previous camera (the line says which is in force);
//  - resets: both eyes' histories at their next evaluate after a two-view <-> AER switch (a feature remade only where its size
//    no longer fits: EnsureFeature), an eye not evaluated for more than kGapPresents Presents (a skipped AER frame, a menu; two-view
//    keeps its own kGapPresentsTwoView), the
//    TAA's own reset, and an AER run Hook3 had no previous render of its own eye for (its cb5 reprojects against the other eye);
//  - the render-scale lever runs in AER too (both eyes share one c; LeverValue's per-eye ranges at AER's sizes);
//  - flat frames (menus, title, loading: no live stereo frame update -- stereo::ViewFrustum, which the teardown clears at once)
//    get no DLSS at all: the game's TAA image, the features untouched (a menu no longer remakes eye 0's feature at the flat
//    size); NGX stays initialised across them.
// Live inputs already confirmed (bpvr.log 2026-12-18 11:06): "TAA jitter check ... equal 776" (the rendered jitter = the
// TAA's SubPixelJitter in every run), "TAA settings ... LowResSize 3840x3625, FullResSize 3840x3625 ... MinLiveColor near 0.125
// / far 0.05" (c = 1: DLAA is the native case; the row trim's eye size).

namespace bpvr::dlss {
namespace {

template <typename T>
void SafeRelease(T*& p)
{
    if (p)
        p->Release();
    p = nullptr;
}

// ---- constants ----
// 0 the left eye, 1 the right eye: two-view the main / the second view, AER the main view's left / right frames (by the run's own
// eye, 2026-12-18); flat frames have none
constexpr int kSlots = 2;
// (2026-12-18, DLSS IN AER) An eye not evaluated for more than this many Presents starts its DLSS history again: AER evaluates
// each eye every other Present, so more than 3 is a skipped AER frame or more (a menu, a pause). (2026-12-18 review) Two-view
// evaluates each eye every Present and keeps its own > 2 (as before AER): a gap of 3 there is two of the eye's frames left to
// the game's TAA, while the next run's motion (cb5 / t14) covers one frame only -- its kept history would be misregistered.
constexpr unsigned kGapPresents = 3;
constexpr unsigned kGapPresentsTwoView = 2;
// cb_g_TemporalAA_Constants as 48 floats (TemporalAA_ColorBoxYCoCg_Clamp_ps.asm header 357-384)
constexpr int kTaaFloats = 48;
constexpr int kFullRes = 20, kFullResInv = 22, kLowRes = 24, kSubPixelJitter = 28, kMinLiveNear = 35, kMinLiveFar = 36, kMaxViewDepth = 40,
              kHdrEnabled = 44, kNoMotion = 47;
constexpr unsigned kTaaBytes = 192;
constexpr unsigned kClipZOffset = 320; // cb_g_Pass reverseProjParams.clipZToViewZ (the TAA's cb2[20])
constexpr unsigned kPassBytes = 1312;
// DLSS proper's render-scale lever (GRB.exe+X; the lever research's check): all heap objects, validated by their vtables
constexpr uintptr_t kDynResScale = 0x52668E8;   // float c, the scene's render scale (image .data: READ only; written by GRB.exe+622900)
constexpr uintptr_t kDynResObject = 0x5991BF8;  // S = [ ]: the live dynamic-resolution settings (0x2A0, getter GRB.exe+511BD0)
constexpr uintptr_t kDynResVtable = 0x45D7C98;  // *S
constexpr uintptr_t kDynResSubVtable = 0x45D3508; // *(S+0x138)
constexpr uintptr_t kDynResTable = 0x5991C00;   // T = [ ]: the records S is copied from (rec = T+0x18 + [T+0x10] x 0x2A0)
constexpr uintptr_t kPostFxVtable = 0x45D9E40;  // *X, X = [main output +0x40] (the post-FX block, 0x10C0)
constexpr uintptr_t kAaBlockVtable = 0x45D3568; // *(X+0x980), its TAA sub-block
constexpr uintptr_t kOutputPostFx = 0x40;
constexpr uintptr_t kXAaMode = 0x990;  // int: 2 = TAA (1 / 2 take the adaptive branch)
constexpr uintptr_t kXScale = 0x9A8;   // float: c in the non-adaptive branch (1.0)
constexpr uintptr_t kSMin = 0x190, kSMax = 0x194; // floats: the adaptive clamp
constexpr uintptr_t kSEnable = 0x1AB;  // u8: dynamic resolution on (what the game's "Temporal Injection" sets)
constexpr uintptr_t kTIndex = 0x10, kTRecords = 0x18, kRecordSize = 0x2A0;
constexpr int kRecordCount = 17;
// A GUID-like project id of the mod's own (NVSDK_NGX_ENGINE_TYPE_CUSTOM: the driver checks only the form)
constexpr const char* kProjectId = "6b1e3c52-8f4d-4a7e-9c21-5d0b7a93e4f8";

// ---- own work, state ----
thread_local int t_own = 0;
std::atomic<bool> g_failed{false};  // off for the session (the reason in g_reason)
std::mutex g_reasonMutex;
char g_reason[200] = "";
// (2026-12-18, DLSS IN AER: the Present-time "AER: not yet" flag that turned DLSS off is gone -- each run's own mode decides.)
// The two-view pair's views (Present: set while two-view is live, 0 at every other Present -- 2026-12-18 review, OnPresent):
// two-view runs go by view, AER runs by their eye.
std::atomic<uintptr_t> g_mainView{0}, g_secondView{0};
std::atomic<ID3D11DeviceContext*> g_immCtx{nullptr};   // the game's immediate context (compared only)
std::atomic<unsigned> g_present{0};
std::atomic<unsigned> g_epoch{1};   // bumped when Wanted() changes: lists recorded across it missed some of their binds
bool g_wasWanted = false;           // (Present thread)
std::atomic<bool> g_leverPinned{false}; // the render-scale lever holds c (Present thread writes; a feature is then made at the run's size)

int Mode()
{
    const int m = settings::kDlss;
    return m >= 0 && m <= 4 ? m : 0;
}
// (the log's names for settings::kDlss / kDlssPreset's values -- the dashboard's own lists stay in settings.h)
const char* ModeName(int m)
{
    static const char* const kNames[5] = {"off", "DLAA", "DLSS Quality", "DLSS Balanced", "DLSS Performance"};
    return kNames[m >= 0 && m <= 4 ? m : 0];
}
int Preset()
{
    const int p = settings::kDlssPreset;
    return p >= 0 && p <= 4 ? p : 0;
}
const char* PresetName(int p)
{
    static const char* const kNames[5] = {"DLSS's default", "J", "K", "L", "M"};
    return kNames[p >= 0 && p <= 4 ? p : 0];
}
const wchar_t* ResultText(NVSDK_NGX_Result r)
{
    const wchar_t* s = GetNGXResultAsString(r);
    return s ? s : L"?";
}

// Any failure that ends DLSS for the session: logged once with its reason, the note shows it (Present).
void Fail(const char* fmt, ...)
{
    char buf[200];
    va_list a;
    va_start(a, fmt);
    vsnprintf(buf, sizeof(buf), fmt, a);
    va_end(a);
    if (g_failed.exchange(true))
        return;
    {
        std::lock_guard<std::mutex> lock(g_reasonMutex);
        snprintf(g_reason, sizeof(g_reason), "%s", buf);
    }
    BPVR_ERROR("DLSS: off for this session -- %s (the game's TAA image stays)", buf);
}

// ---- counters (the 10 s log) ----
struct SlotStats
{
    std::atomic<long long> evaluates{0}, failed{0}, resets{0}, made{0};
    // (2026-12-18, DLSS IN AER) why the resets: 0 a new feature or a two-view <-> AER switch, 1 the TAA's own, 2 a gap of more
    // than kGapPresents, 3 an AER run without its own eye's previous render
    std::atomic<long long> resetWhy[4] = {};
    std::atomic<long long> cases[4] = {}; // 0 immediate, 1 after its list, 2 before its list, 3 not used
    std::atomic<unsigned> lowW{0}, lowH{0}, fullW{0}, fullH{0};
    std::atomic<unsigned> lastEval{0}; // the Present of the eye's latest successful evaluate (0: none yet; not reset by the log)
};

// The dashboard note (Present thread): the state, the reason when off, the evaluates per eye in the last 10 s and where (where:
// " (two-view)", " (AER)", " (two-view, AER)" or "" -- 2026-12-18, DLSS IN AER; the old "AER: not yet" state is gone). warn
// (2026-12-18 review; null: none): what limits DLSS's input in the window -- its jitter (JitterProblem) or "AER: TAA ignores
// motion vectors" (camera motion only) -- in a shorter form so it fits the note.
void WriteNote(int mode, bool ngxReady, long long left, long long right, long long hdr, long long unusable, bool scaled, float c, const char* where,
               const char* warn = nullptr)
{
    char* note = settings::gDlssNote;
    const size_t size = sizeof(settings::gDlssNote);
    if (g_failed.load())
    {
        std::lock_guard<std::mutex> lock(g_reasonMutex);
        snprintf(note, size, "OFF: %s", g_reason);
    }
    else if (mode == 0)
        snprintf(note, size, "off: the game's TAA");
    else if (!ngxReady)
        snprintf(note, size, "starting NVIDIA NGX...");
    else if (left || right)
    {
        char scale[32] = "";
        if (scaled)
            snprintf(scale, sizeof(scale), ", c %.3f", c);
        if (warn && *warn)
            snprintf(note, size, "%s%s: %lld / %lld per eye%s; %s", ModeName(mode), where ? where : "", left, right, scale, warn);
        else
            snprintf(note, size, "%s%s: %lld / %lld evaluates per eye in 10 s%s", ModeName(mode), where ? where : "", left, right, scale);
    }
    else if (hdr)
        snprintf(note, size, "HDR output on: not supported (the game's TAA)");
    else if (unusable)
        snprintf(note, size, "the game's TAA lists not usable (bpvr.log)");
    else
        snprintf(note, size, "waiting for stereo gameplay (menus keep the game's TAA)");
}
SlotStats g_stats[kSlots];
std::atomic<long long> g_otherView{0}, g_noConstants{0}, g_hdr{0}, g_badSize{0}, g_noBindings{0}, g_notPlain{0}, g_notReady{0},
    g_dropped{0}, g_expired{0}, g_noClipZ{0}, g_noOut{0}, g_jitterFromTaa{0}, g_outOfRange{0};
std::atomic<long long> g_stretchRuns{0}; // (2026-12-20) AER runs whose objects' own motion MotionCS stretched (DlssAerStretch)
std::atomic<long long> g_outOfRangeAll{0}; // (2026-12-18) the same refusals, never reset by the log: the lever's check of its v (LeverFrame)
// (2026-12-18, DLSS IN AER) Runs not used: flat frames (no live stereo frame update: menus, title, loading), AER runs whose eye
// wasn't recognised from the pose copy; evaluates per mode (0 two-view, 1 AER) and two-view <-> AER switches seen at evaluate.
std::atomic<long long> g_flatRuns{0}, g_aerNoEye{0}, g_switches{0};
std::atomic<long long> g_evalKind[2] = {};
std::atomic<int> g_caseLogged{0}; // bit per case: its first record logged
// The last unused list (case 3) for the log: slot, draws after its TAA draw, its inputs written in it (bits t13 / t14 / t15).
std::atomic<int> g_layoutSlot{-1}, g_layoutWritten{0}, g_layoutCleared{0};
std::atomic<long long> g_layoutAfter{0};

// ---- thread-local constants (aerconst.cpp's upload hooks, on the recording thread) ----
thread_local float t_taa[kTaaFloats];
thread_local unsigned long long t_taaSeq = 0; // the TAA run they were written in (taa::RunJitter::seq), 0 = none
thread_local float t_clipZ[4];
thread_local bool t_clipZOk = false;
std::mutex g_clipMutex;
float g_clipZ[4] = {}; // the last plausible clipZToViewZ seen (any thread; same near / far for both eyes)
bool g_haveClipZ = false;

// clipZToViewZ: Z(d) = (cz.y - cz.x d) / (cz.z d - cz.w) (the TAA's asm 512-514). Plausible when 1 m and 1 km land inside
// 0..1 and apart; *inverted: near = 1 (DLSS's DepthInverted).
bool ClipZDecides(const float cz[4], bool* inverted)
{
    auto z = [&](float d) { return (cz[1] - cz[0] * d) / (cz[2] * d - cz[3]); };
    const float a = z(1.0f), b = z(1000.0f);
    if (!std::isfinite(a) || !std::isfinite(b) || a < -0.01f || a > 1.01f || b < -0.01f || b > 1.01f || std::fabs(a - b) < 1e-6f)
        return false;
    if (inverted)
        *inverted = a > b;
    return true;
}

bool IsSrgb(DXGI_FORMAT f)
{
    return f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
}

bool TexDesc(ID3D11Resource* r, D3D11_TEXTURE2D_DESC* d)
{
    if (!r)
        return false;
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    r->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
        return false;
    static_cast<ID3D11Texture2D*>(r)->GetDesc(d);
    return true;
}

// ---- the copy's shaders and DLSS's output textures (any thread: made at record time too; g_resMutex) ----
struct OutTex
{
    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    ID3D11UnorderedAccessView* uav = nullptr;
    ID3D11Buffer* cb = nullptr; // CopyPS's constants (sizes + the gate): written on the immediate context only
    unsigned w = 0, h = 0;
    void AddRefAll() const
    {
        IUnknown* refs[] = {tex, srv, uav, cb};
        for (IUnknown* r : refs)
            if (r)
                r->AddRef();
    }
    void ReleaseAll()
    {
        SafeRelease(tex);
        SafeRelease(srv);
        SafeRelease(uav);
        SafeRelease(cb);
        w = h = 0;
    }
};
struct Shared
{
    ID3D11Device* device = nullptr; // compared only
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    bool failed = false;
    DXGI_FORMAT outFormat = DXGI_FORMAT_UNKNOWN;
    OutTex out[kSlots];
};
std::mutex g_resMutex;
Shared g_shared;

// The slot's output texture at w x h (made or remade), referenced into *ref, with the copy's shaders (kept for the session).
bool GetOut(ID3D11Device* dev, int slot, unsigned w, unsigned h, OutTex* ref, ID3D11VertexShader** vs, ID3D11PixelShader** ps)
{
    std::lock_guard<std::mutex> lock(g_resMutex);
    Shared& s = g_shared;
    if (s.device != dev)
    {
        for (OutTex& o : s.out)
            o.ReleaseAll();
        SafeRelease(s.vs);
        SafeRelease(s.ps);
        s.device = dev;
        s.failed = false;
        s.outFormat = DXGI_FORMAT_UNKNOWN;
    }
    if (s.failed)
        return false;
    if (!s.vs || !s.ps)
    {
        if (FAILED(dev->CreateVertexShader(g_dlssCopyVs, sizeof(g_dlssCopyVs), nullptr, &s.vs)) ||
            FAILED(dev->CreatePixelShader(g_dlssCopyPs, sizeof(g_dlssCopyPs), nullptr, &s.ps)))
        {
            SafeRelease(s.vs);
            SafeRelease(s.ps);
            s.failed = true;
            BPVR_ERROR("DLSS: the copy shaders couldn't be made -- DLSS's image can't be put into the TAA's output");
            return false;
        }
    }
    if (s.outFormat == DXGI_FORMAT_UNKNOWN)
    {
        // The TAA's own format (R10G10B10A2) when it takes typed UAV stores (NGX writes it as a UAV), else 16-bit float.
        UINT support = 0;
        const bool tenBit = SUCCEEDED(dev->CheckFormatSupport(DXGI_FORMAT_R10G10B10A2_UNORM, &support)) &&
                            (support & D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW) && (support & D3D11_FORMAT_SUPPORT_SHADER_LOAD);
        s.outFormat = tenBit ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R16G16B16A16_FLOAT;
    }
    OutTex& o = s.out[slot];
    if (!o.cb)
    {
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = 32;
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        const unsigned zero[8] = {}; // (the gate closed until the immediate context opens it)
        D3D11_SUBRESOURCE_DATA init{zero, 0, 0};
        if (FAILED(dev->CreateBuffer(&bd, &init, &o.cb)))
        {
            o.cb = nullptr;
            return false;
        }
    }
    if (!o.tex || o.w != w || o.h != h)
    {
        SafeRelease(o.srv);
        SafeRelease(o.uav);
        SafeRelease(o.tex);
        D3D11_TEXTURE2D_DESC d{};
        d.Width = w;
        d.Height = h;
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = s.outFormat;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        if (FAILED(dev->CreateTexture2D(&d, nullptr, &o.tex)) || FAILED(dev->CreateShaderResourceView(o.tex, nullptr, &o.srv)) ||
            FAILED(dev->CreateUnorderedAccessView(o.tex, nullptr, &o.uav)))
        {
            SafeRelease(o.srv);
            SafeRelease(o.uav);
            SafeRelease(o.tex);
            o.w = o.h = 0;
            BPVR_ERROR("DLSS: eye %d's output texture %ux%u (format %d) couldn't be made", slot, w, h, static_cast<int>(s.outFormat));
            return false;
        }
        o.w = w;
        o.h = h;
    }
    *ref = o;
    ref->AddRefAll();
    if (vs)
        *vs = s.vs;
    if (ps)
        *ps = s.ps;
    return true;
}

// The gate and sizes CopyPS reads (DlssCopy: FullResSizeInv, LowResSize, gate) -- the immediate context only, so a list's copy
// draw sees the value set right before the list runs.
void SetGate(ID3D11DeviceContext* imm, ID3D11Buffer* cb, const float* taa, bool open)
{
    if (!cb)
        return;
    unsigned data[8] = {};
    memcpy(data, taa + kFullResInv, 2 * sizeof(float));
    memcpy(data + 2, taa + kLowRes, 2 * sizeof(float));
    data[4] = open ? 1u : 0u;
    imm->UpdateSubresource(cb, 0, nullptr, data, 0, 0);
}

// ---- records ----
struct Record
{
    int slot = -1;
    int kase = 3; // 0 the TAA drawn on the immediate context, 1 evaluated after its list, 2 before it (its copy draw), 3 not used
    ID3D11ShaderResourceView* srv[3] = {}; // t13 colour, t14 motion, t15 depth (referenced)
    ID3D11Resource* res[3] = {};           // their textures (referenced; the colour's goes to NGX)
    ID3D11RenderTargetView* rt0 = nullptr; // the TAA's output (referenced)
    const void* rt0Res = nullptr;          // its texture (compared only: rt0 keeps it alive)
    D3D11_VIEWPORT vp{};
    float taa[kTaaFloats] = {};
    float clipZ[4] = {};
    bool clipZOk = false;
    float jitter[2] = {}; // the jitter the frame was rendered with, render pixels, +y down (= the TAA's SubPixelJitter)
    bool reset = false;   // the TAA threw its history away this run (MinLiveColor near / far both forced to 1)
    bool aer = false;     // (2026-12-18) an AER run (slot = its eye), else two-view (slot = its view) -- decided at record time
    bool ownPrev = true;  // (AER) Hook3 patched in the eye's own previous render (false: cb5 reprojects against the other eye's)
    int written = 0;      // bits 1 / 2 / 4: t13 / t14 / t15 bound as a target / UAV earlier in this list
    bool copied = false;  // the copy draw recorded after the TAA draw (case 2)
    OutTex out;           // (copied: the output texture and gate the list's copy draw uses -- referenced)
    long long workAt = 0, after = 0;
    long long touched = 0; // game copies after the TAA draw into its inputs or out of its output (they count as work after it)
    ~Record()
    {
        for (auto*& v : srv)
            SafeRelease(v);
        for (auto*& r : res)
            SafeRelease(r);
        SafeRelease(rt0);
        out.ReleaseAll();
    }
};

// ---- per deferred context: what its list wrote so far (the worker recording it; heap, made on first use) ----
// Written = bound as a render target / UAV (hudeye's and rendersize's OMSetRenderTargets*, culltrace's CSSetUnorderedAccessViews),
// a game copy's destination texture (culltrace's CopyResource / CopySubresourceRegion -> NoteGameCopy), and -- after a
// FinishCommandList(TRUE), which carries the context's state into the next list -- the targets / UAVs still bound then
// (SeedBound). Not seen (2026-12-18 review): clears (ClearRenderTargetView / ClearUnorderedAccessView* aren't hooked),
// ResolveSubresource and UpdateSubresource into a texture -- a TAA input made only by one of those in the TAA's own list would
// count as ready. Its inputs are drawn ones (the tone map's image, the objects' motion, the linear depth pass), each bound to be
// drawn into, so the bind is seen wherever the clear is.
constexpr int kTracks = 64;
constexpr unsigned kSetSize = 2048; // (a power of two; 3/4 full = "overflow": nothing counts as ready then)
constexpr int kPendingMax = 4;
struct Track
{
    unsigned epoch = 0;
    unsigned gen = 1;      // the list's number: set entries of other numbers are empty
    bool complete = false; // seen from its list's start (a FinishCommandList before, within this epoch)
    bool overflow = false;
    bool cleared = false;  // ClearState after a TAA draw in this list (the layout log)
    unsigned filled = 0;
    long long work = 0;    // the game's draws / dispatches in this list
    int pending = 0;
    Record* rec[kPendingMax] = {};
    struct Entry
    {
        const void* res;
        unsigned gen;
    } set[kSetSize] = {};
};
std::atomic<ID3D11DeviceContext*> g_trackKey[kTracks] = {};
std::atomic<Track*> g_track[kTracks] = {};
std::atomic<int> g_tracksMade{0};
std::atomic<int> g_pendingTotal{0};
thread_local ID3D11DeviceContext* t_trackCtx = nullptr;
thread_local Track* t_track = nullptr;

void DropPending(Track* t)
{
    for (int i = 0; i < t->pending; ++i)
    {
        delete t->rec[i];
        t->rec[i] = nullptr;
        g_pendingTotal.fetch_sub(1, std::memory_order_relaxed);
        g_dropped.fetch_add(1, std::memory_order_relaxed);
    }
    t->pending = 0;
}

// A new list starts (complete: from its beginning) -- the set emptied by its generation.
void Restart(Track* t, bool complete)
{
    DropPending(t);
    if (++t->gen == 0)
    {
        for (Track::Entry& e : t->set)
            e = Track::Entry{};
        t->gen = 1;
    }
    t->filled = 0;
    t->overflow = false;
    t->cleared = false;
    t->work = 0;
    t->complete = complete;
    t->epoch = g_epoch.load(std::memory_order_relaxed);
}

Track* TrackOf(ID3D11DeviceContext* c, bool create)
{
    Track* t = nullptr;
    if (t_trackCtx == c && t_track)
        t = t_track;
    else
    {
        for (int i = 0; i < kTracks && !t; ++i)
            if (g_trackKey[i].load(std::memory_order_acquire) == c)
                t = g_track[i].load(std::memory_order_acquire);
        if (!t && create)
            for (int i = 0; i < kTracks && !t; ++i)
            {
                ID3D11DeviceContext* expected = nullptr;
                if (g_trackKey[i].load(std::memory_order_relaxed) == nullptr && g_trackKey[i].compare_exchange_strong(expected, c))
                {
                    t = new Track();
                    t->epoch = g_epoch.load(std::memory_order_relaxed); // (its list's start not seen: incomplete)
                    g_track[i].store(t, std::memory_order_release);
                    g_tracksMade.fetch_add(1, std::memory_order_relaxed);
                }
            }
        if (!t)
            return nullptr;
        t_trackCtx = c;
        t_track = t;
    }
    if (t->epoch != g_epoch.load(std::memory_order_relaxed))
        Restart(t, false); // (DLSS went off / on mid-list: what this list wrote before isn't known)
    return t;
}

unsigned HashOf(const void* p) { return static_cast<unsigned>(((reinterpret_cast<uintptr_t>(p) >> 4) * 0x9E3779B97F4A7C15ull) >> 40) & (kSetSize - 1); }

void Insert(Track* t, const void* r)
{
    if (t->overflow)
        return;
    unsigned h = HashOf(r);
    for (unsigned i = 0; i < kSetSize; ++i, h = (h + 1) & (kSetSize - 1))
    {
        Track::Entry& e = t->set[h];
        if (e.gen != t->gen)
        {
            if (t->filled >= kSetSize * 3 / 4)
            {
                t->overflow = true;
                return;
            }
            e.res = r;
            e.gen = t->gen;
            ++t->filled;
            return;
        }
        if (e.res == r)
            return;
    }
    t->overflow = true;
}

bool Contains(const Track* t, const void* r)
{
    unsigned h = HashOf(r);
    for (unsigned i = 0; i < kSetSize; ++i, h = (h + 1) & (kSetSize - 1))
    {
        const Track::Entry& e = t->set[h];
        if (e.gen != t->gen)
            return false;
        if (e.res == r)
            return true;
    }
    return false;
}

// The resource behind each view, into the list's written set.
template <typename View> void InsertViews(Track* t, UINT n, View* const* views)
{
    if (!views)
        return;
    for (UINT i = 0; i < n; ++i)
        if (views[i])
        {
            ID3D11Resource* r = nullptr;
            views[i]->GetResource(&r);
            if (r)
            {
                Insert(t, r);
                r->Release();
            }
        }
}

// The UAV slots the device has (feature level 11.1: 64, else 8) -- what a Get of them may ask for.
UINT UavSlots(ID3D11DeviceContext* c)
{
    static std::atomic<UINT> slots{0};
    UINT n = slots.load(std::memory_order_relaxed);
    if (!n)
    {
        ID3D11Device* dev = nullptr;
        c->GetDevice(&dev);
        n = dev && dev->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_1 ? D3D11_1_UAV_SLOT_COUNT : D3D11_PS_CS_UAV_REGISTER_COUNT;
        if (dev)
            dev->Release();
        slots.store(n, std::memory_order_relaxed);
    }
    return n;
}

// (2026-12-18 review) FinishCommandList(TRUE) keeps the deferred context's state for its next list: the targets and UAVs still
// bound are written by that list's draws / dispatches without a bind of their own, so they go into its set from the start.
void SeedBound(ID3D11DeviceContext* c, Track* t)
{
    const UINT nUav = UavSlots(c);
    ID3D11RenderTargetView* rtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11UnorderedAccessView* uav[D3D11_1_UAV_SLOT_COUNT] = {};
    c->OMGetRenderTargetsAndUnorderedAccessViews(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtv, nullptr, 0, nUav, uav);
    InsertViews(t, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtv);
    InsertViews(t, nUav, uav);
    for (ID3D11RenderTargetView*& v : rtv)
        SafeRelease(v);
    for (UINT i = 0; i < nUav; ++i)
        SafeRelease(uav[i]);
    c->CSGetUnorderedAccessViews(0, nUav, uav);
    InsertViews(t, nUav, uav);
    for (UINT i = 0; i < nUav; ++i)
        SafeRelease(uav[i]);
}

bool IsImmediate(ID3D11DeviceContext* c)
{
    if (ID3D11DeviceContext* imm = g_immCtx.load(std::memory_order_relaxed))
        return c == imm;
    return c->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE;
}

// A two-view run's slot by its view (AER runs go by their eye: AfterTaaDraw).
int SlotOf(uintptr_t view)
{
    if (!view)
        return -1;
    if (view == g_mainView.load(std::memory_order_relaxed))
        return 0;
    const uintptr_t second = g_secondView.load(std::memory_order_relaxed);
    return second && view == second ? 1 : -1;
}

// ---- the command-list table (a list -> its records; the list referenced until it runs or 4 Presents pass) ----
constexpr int kTable = 64;
constexpr int kPerList = 4;
struct ListEntry
{
    ID3D11CommandList* list = nullptr;
    Record* rec[kPerList] = {};
    int n = 0;
    unsigned present = 0;
};
std::mutex g_tableMutex;
ListEntry g_table[kTable];
std::atomic<int> g_tableUsed{0};

void Attach(ID3D11CommandList* list, Record* r)
{
    std::lock_guard<std::mutex> lock(g_tableMutex);
    ListEntry* e = nullptr;
    for (ListEntry& x : g_table)
        if (x.list == list)
        {
            e = &x;
            break;
        }
    if (!e)
        for (ListEntry& x : g_table)
            if (!x.list)
            {
                e = &x;
                e->list = list;
                list->AddRef();
                e->present = g_present.load(std::memory_order_relaxed);
                g_tableUsed.fetch_add(1, std::memory_order_relaxed);
                break;
            }
    if (!e || e->n >= kPerList)
    {
        delete r;
        g_dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    e->rec[e->n++] = r;
}

int Take(ID3D11CommandList* list, Record** out)
{
    ID3D11CommandList* ref = nullptr;
    int n = 0;
    {
        std::lock_guard<std::mutex> lock(g_tableMutex);
        for (ListEntry& x : g_table)
            if (x.list == list)
            {
                n = x.n;
                for (int i = 0; i < n; ++i)
                    out[i] = x.rec[i];
                ref = x.list;
                x = ListEntry{};
                g_tableUsed.fetch_sub(1, std::memory_order_relaxed);
                break;
            }
    }
    if (ref)
        ref->Release(); // (the game holds its own while it executes the list)
    return n;
}

// Present: lists never executed in 4 Presents let go (their copy draws, if run later, find the gate closed).
void Expire(unsigned present)
{
    if (!g_tableUsed.load(std::memory_order_relaxed))
        return;
    ListEntry old[kTable];
    int n = 0;
    {
        std::lock_guard<std::mutex> lock(g_tableMutex);
        for (ListEntry& x : g_table)
            if (x.list && present - x.present > 4)
            {
                old[n++] = x;
                x = ListEntry{};
                g_tableUsed.fetch_sub(1, std::memory_order_relaxed);
            }
    }
    for (int i = 0; i < n; ++i)
    {
        for (int k = 0; k < old[i].n; ++k)
            delete old[i].rec[k];
        g_expired.fetch_add(old[i].n, std::memory_order_relaxed);
        old[i].list->Release();
    }
}

// ---- the deferred context's state the copy draw changes (taken before it, put back after it) ----
struct DrawState
{
    D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11InputLayout* layout = nullptr;
    ID3D11VertexShader* vs = nullptr;
    ID3D11ClassInstance* vsCi[8] = {};
    UINT vsCiN = 8;
    ID3D11GeometryShader* gs = nullptr;
    ID3D11HullShader* hs = nullptr;
    ID3D11DomainShader* ds = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11ClassInstance* psCi[8] = {};
    UINT psCiN = 8;
    ID3D11ShaderResourceView* srv[2] = {};
    ID3D11Buffer* cb = nullptr;
    UINT cbFirst = 0, cbNum = 0; // (an 11.1 ranged bind of b0: PSSetConstantBuffers1's offset / size, put back as they were)
    ID3D11RasterizerState* rs = nullptr;
    D3D11_VIEWPORT vp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    UINT nvp = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    ID3D11RenderTargetView* rtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* dsv = nullptr;
    ID3D11BlendState* blend = nullptr;
    float factor[4] = {};
    UINT mask = 0;
    ID3D11DepthStencilState* depth = nullptr;
    UINT ref = 0;

    void Take(ID3D11DeviceContext* c)
    {
        c->IAGetPrimitiveTopology(&topology);
        c->IAGetInputLayout(&layout);
        c->VSGetShader(&vs, vsCi, &vsCiN);
        c->GSGetShader(&gs, nullptr, nullptr);
        c->HSGetShader(&hs, nullptr, nullptr);
        c->DSGetShader(&ds, nullptr, nullptr);
        c->PSGetShader(&ps, psCi, &psCiN); // (the bound one: the TAA history copy when PsDetour bound it)
        c->PSGetShaderResources(0, 2, srv);
        ID3D11DeviceContext1* c1 = nullptr;
        if (SUCCEEDED(c->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&c1))) && c1)
        {
            c1->PSGetConstantBuffers1(0, 1, &cb, &cbFirst, &cbNum);
            c1->Release();
        }
        else
            c->PSGetConstantBuffers(0, 1, &cb);
        c->RSGetState(&rs);
        c->RSGetViewports(&nvp, vp);
        c->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtv, &dsv);
        c->OMGetBlendState(&blend, factor, &mask);
        c->OMGetDepthStencilState(&depth, &ref);
        if (vsCiN > 8)
            vsCiN = 8;
        if (psCiN > 8)
            psCiN = 8;
    }

    void GiveBack(ID3D11DeviceContext* c)
    {
        // The targets first (as many as were bound: a longer list could collide with output-merger UAV slots), then the rest.
        UINT n = 0;
        for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
            if (rtv[i])
                n = i + 1;
        c->OMSetRenderTargets(n, n ? rtv : nullptr, dsv);
        c->OMSetBlendState(blend, factor, mask);
        c->OMSetDepthStencilState(depth, ref);
        c->IASetPrimitiveTopology(topology);
        c->IASetInputLayout(layout);
        c->VSSetShader(vs, vsCiN ? vsCi : nullptr, vsCiN);
        c->GSSetShader(gs, nullptr, 0);
        c->HSSetShader(hs, nullptr, 0);
        c->DSSetShader(ds, nullptr, 0);
        c->PSSetShader(ps, psCiN ? psCi : nullptr, psCiN);
        c->PSSetShaderResources(0, 2, srv);
        // b0 as it was: a ranged bind (an offset into its buffer) through ID3D11DeviceContext1, a whole one as before.
        ID3D11DeviceContext1* c1 = nullptr;
        if (cb && cbFirst != 0 && SUCCEEDED(c->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&c1))) && c1)
        {
            c1->PSSetConstantBuffers1(0, 1, &cb, &cbFirst, &cbNum);
            c1->Release();
        }
        else
            c->PSSetConstantBuffers(0, 1, &cb);
        c->RSSetState(rs);
        c->RSSetViewports(nvp, vp);
        IUnknown* refs[] = {layout, vs, gs, hs, ds, ps, srv[0], srv[1], cb, rs, dsv, blend, depth};
        for (IUnknown* r : refs)
            if (r)
                r->Release();
        for (ID3D11RenderTargetView* r : rtv)
            if (r)
                r->Release();
        for (UINT i = 0; i < vsCiN; ++i)
            if (vsCi[i])
                vsCi[i]->Release();
        for (UINT i = 0; i < psCiN; ++i)
            if (psCi[i])
                psCi[i]->Release();
    }
};

// Case 2, on the game's deferred context right after its TAA draw: CopyPS into RT0 at the TAA's viewport, the gate read when
// the list runs. Every state it sets is put back.
bool RecordCopy(ID3D11DeviceContext* c, Record* r)
{
    ID3D11Device* dev = nullptr;
    c->GetDevice(&dev);
    if (!dev)
        return false;
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    const bool ok = GetOut(dev, r->slot, static_cast<unsigned>(r->taa[kFullRes]), static_cast<unsigned>(r->taa[kFullRes + 1]), &r->out, &vs, &ps);
    dev->Release();
    if (!ok)
    {
        g_noOut.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    DrawState saved;
    saved.Take(c);
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->IASetInputLayout(nullptr);
    c->VSSetShader(vs, nullptr, 0);
    c->GSSetShader(nullptr, nullptr, 0);
    c->HSSetShader(nullptr, nullptr, 0);
    c->DSSetShader(nullptr, nullptr, 0);
    c->PSSetShader(ps, nullptr, 0);
    ID3D11ShaderResourceView* views[2] = {r->out.srv, r->srv[0]};
    c->PSSetShaderResources(0, 2, views);
    c->PSSetConstantBuffers(0, 1, &r->out.cb);
    c->RSSetState(nullptr);
    c->RSSetViewports(1, &r->vp);
    c->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
    c->OMSetDepthStencilState(nullptr, 0);
    c->OMSetRenderTargets(1, &r->rt0, nullptr);
    c->Draw(3, 0);
    saved.GiveBack(c);
    return true;
}

// ---- NGX and the per-eye features (the immediate context's thread / Present; g_ngxMutex) ----
struct Slot
{
    NVSDK_NGX_Handle* feature = nullptr;
    int mode = 0, preset = 0;
    unsigned createW = 0, createH = 0; // the feature's render size at its creation: the largest it takes without NGX reallocating
    unsigned minW = 0, minH = 0;       // the smallest its evaluate takes (NGX's range; DLAA's feature: the output size only)
    unsigned fullW = 0, fullH = 0;
    bool inverted = false;
    struct Range // NGX_DLSS_GET_OPTIMAL_SETTINGS' render-size range for a quality value at an output size (cached)
    {
        int perf = -1;
        unsigned fullW = 0, fullH = 0, minW = 0, minH = 0, maxW = 0, maxH = 0;
        bool known = false;
    } range;
    bool resetNext = true;
    bool switched = false; // (2026-12-18) a two-view <-> AER switch since this eye's last evaluate: its history starts again
    unsigned lastPresent = 0;
    int resetRun = 0; // runs in a row the TAA reported a history reset
    ID3D11Texture2D* mv = nullptr;
    ID3D11UnorderedAccessView* mvUav = nullptr;
    ID3D11Texture2D* depth = nullptr;
    ID3D11UnorderedAccessView* depthUav = nullptr;
    unsigned texW = 0, texH = 0;
};
struct Ngx
{
    bool ready = false;
    ID3D11Device* device = nullptr;          // referenced while ready
    ID3D11DeviceContext* imm = nullptr;      // referenced
    ID3D11DeviceContext1* imm1 = nullptr;    // referenced
    ID3DDeviceContextState* state = nullptr; // the mod's own context state (SwapDeviceContextState)
    NVSDK_NGX_Parameter* params = nullptr;   // GetCapabilityParameters' map: capabilities, creates and evaluates
    ID3D11ComputeShader* cs = nullptr;
    ID3D11Buffer* cbMotion = nullptr;        // DlssMotion: the TAA's 12 registers + clipZToViewZ
    Slot slot[kSlots];
    int kind = -1;                           // (2026-12-18) the latest evaluate's mode: 0 two-view, 1 AER (-1 none since NGX started)
};
std::mutex g_ngxMutex;
Ngx g_ngx; // (ready / device: written on the Present thread only, under g_ngxMutex; read there freely, elsewhere under it)

// (2026-12-18, DLSS IN AER) The jitter each eye's evaluates passed to DLSS (after the sign choice), render pixels, for the 10 s
// line: an eye whose jitter doesn't move can't be resolved by its feature (AER: each eye gets every other index of the game's
// pattern). g_ngxMutex.
struct JitterSpread
{
    long long n = 0, same = 0; // evaluates in the window; of them, with the eye's previous evaluate's jitter
    float minX = 0.0f, maxX = 0.0f, minY = 0.0f, maxY = 0.0f;
    float lastX = 0.0f, lastY = 0.0f; // (kept across windows)
    bool haveLast = false;
    void Add(float x, float y)
    {
        if (!n)
        {
            minX = maxX = x;
            minY = maxY = y;
        }
        else
        {
            minX = std::fmin(minX, x);
            maxX = std::fmax(maxX, x);
            minY = std::fmin(minY, y);
            maxY = std::fmax(maxY, y);
        }
        ++n;
        if (haveLast && x == lastX && y == lastY)
            ++same;
        lastX = x;
        lastY = y;
        haveLast = true;
    }
};
JitterSpread g_jit[kSlots];

// (2026-12-18 review) What an eye's jitter in the window can't give DLSS (the 10 s line and the note): 0 nothing found (or too
// few evaluates to tell), 1 none -- it doesn't move (two-view: "TAA jitter (two views)" Off), 2 x or y kept on ONE side of 0 --
// half of every pixel never sampled on that axis (AER with the game's Halton patterns: each eye gets every other index, and
// Halton's base 2 puts the odd indices in one x half, the even in the other -- bpvr.log 22:26:42 SubPixelJitter R x 0.469 /
// 0.000 / 0.250 / 0.125, L x -0.484 / -0.250 / -0.375 / -0.125; "AER: jitter pattern" 7 or 8 splits the samples evenly). Read only:
// the pattern is the user's row, never written for DLSS.
int JitterProblem(const JitterSpread& j)
{
    if (j.n < 8)
        return 0;
    if (j.maxX - j.minX < 1e-3f && j.maxY - j.minY < 1e-3f)
        return 1;
    if (j.minX >= 0.0f || j.maxX <= 0.0f || j.minY >= 0.0f || j.maxY <= 0.0f)
        return 2;
    return 0;
}
std::atomic<bool> g_resetSignOff{false};
std::wstring g_folderW, g_dataW; // (kept for the session: NGX may keep the path pointers)

void NVSDK_CONV NgxLog(const char* message, NVSDK_NGX_Logging_Level, NVSDK_NGX_Feature)
{
    // NGX's own lines (any thread): the first ones at the event level (start-up and its reasons), later ones at detail, capped.
    static std::atomic<int> lines{0};
    const int n = lines.fetch_add(1, std::memory_order_relaxed);
    if (!message || n >= 400)
        return;
    char buf[400];
    snprintf(buf, sizeof(buf), "%s", message);
    size_t len = strlen(buf);
    while (len && (buf[len - 1] == '\n' || buf[len - 1] == '\r'))
        buf[--len] = 0;
    if (n < 60)
        BPVR_LOG("NGX: %s", buf);
    else
        BPVR_DETAIL("NGX: %s", buf);
}

void ReleaseSlot(Slot& s)
{
    if (s.feature)
        NVSDK_NGX_D3D11_ReleaseFeature(s.feature);
    SafeRelease(s.mvUav);
    SafeRelease(s.mv);
    SafeRelease(s.depthUav);
    SafeRelease(s.depth);
    s = Slot{};
}

// Present thread, g_ngxMutex held: everything NGX and the execute side hold let go (the copy's output textures too -- lists
// still in flight keep their own references). Never from a game worker thread; no DLL-unload path (dllmain.cpp pins the DLL,
// so the game process ends with it -- NGX's driver side cleans up with the process).
void ShutdownLocked(const char* why)
{
    const bool wasReady = g_ngx.ready;
    for (Slot& s : g_ngx.slot)
        ReleaseSlot(s);
    if (g_ngx.params)
        NVSDK_NGX_D3D11_DestroyParameters(g_ngx.params);
    g_ngx.params = nullptr;
    if (g_ngx.device && wasReady)
        NVSDK_NGX_D3D11_Shutdown1(g_ngx.device);
    SafeRelease(g_ngx.cs);
    SafeRelease(g_ngx.cbMotion);
    SafeRelease(g_ngx.state);
    SafeRelease(g_ngx.imm1);
    SafeRelease(g_ngx.imm);
    SafeRelease(g_ngx.device);
    g_ngx.ready = false;
    g_ngx.kind = -1; // (2026-12-18: the next start's first evaluate sets the mode without a switch)
    for (SlotStats& st : g_stats)
        st.lastEval.store(0); // (the lever waits for a new start's evaluates)
    {
        std::lock_guard<std::mutex> lock(g_resMutex);
        for (OutTex& o : g_shared.out)
            o.ReleaseAll();
    }
    if (wasReady)
        BPVR_LOG("DLSS: NGX shut down (%s); the game's TAA image as before", why);
}

// Present thread: NGX started for the game's device, DLSS's availability checked, the mod's context state and motion pass made.
void InitNgx(IDXGISwapChain* sc)
{
    ID3D11Device* dev = nullptr;
    if (FAILED(sc->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&dev))) || !dev)
        return; // (not a D3D11 swap chain: tried again at the next Present)
    Guard guard;
    std::lock_guard<std::mutex> lock(g_ngxMutex);
    if (g_ngx.ready)
    {
        dev->Release();
        return;
    }
    g_ngx.device = dev; // (the reference GetDevice took)
    if (g_folderW.empty())
    {
        const std::string& folder = ModuleFolder();
        const int n = MultiByteToWideChar(CP_ACP, 0, folder.c_str(), -1, nullptr, 0);
        if (n > 1)
        {
            g_folderW.resize(static_cast<size_t>(n - 1));
            MultiByteToWideChar(CP_ACP, 0, folder.c_str(), -1, &g_folderW[0], n);
        }
        g_dataW = g_folderW + L"bpvr_ngx";
        CreateDirectoryW(g_dataW.c_str(), nullptr); // (NGX's logs and temporary files; it needs write access there)
    }
    static const wchar_t* paths[1] = {};
    paths[0] = g_folderW.c_str();
    NVSDK_NGX_FeatureCommonInfo info{};
    info.PathListInfo.Path = paths;
    info.PathListInfo.Length = 1;
    info.LoggingInfo.LoggingCallback = NgxLog;
    info.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_ON;
    info.LoggingInfo.DisableOtherLoggingSinks = false;
    NVSDK_NGX_Result res = NVSDK_NGX_D3D11_Init_with_ProjectID(kProjectId, NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0", g_dataW.c_str(), dev, &info);
    if (NVSDK_NGX_FAILED(res))
    {
        SafeRelease(g_ngx.device);
        Fail("NGX didn't start: 0x%08X %ls (no NVIDIA RTX GPU, an old driver, or nvngx_dlss.dll not next to dxgi.dll)",
             static_cast<unsigned>(res), ResultText(res));
        return;
    }
    g_ngx.ready = true; // (from here ShutdownLocked shuts NGX down again)
    res = NVSDK_NGX_D3D11_GetCapabilityParameters(&g_ngx.params);
    if (NVSDK_NGX_FAILED(res) || !g_ngx.params)
    {
        g_ngx.params = nullptr;
        ShutdownLocked("its capabilities couldn't be read");
        Fail("NGX's capabilities couldn't be read: 0x%08X %ls", static_cast<unsigned>(res), ResultText(res));
        return;
    }
    int available = 0, needsDriver = 0, initResult = 0;
    unsigned major = 0, minor = 0;
    NVSDK_NGX_Parameter_GetI(g_ngx.params, NVSDK_NGX_Parameter_SuperSampling_Available, &available);
    NVSDK_NGX_Parameter_GetI(g_ngx.params, NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &needsDriver);
    NVSDK_NGX_Parameter_GetUI(g_ngx.params, NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMajor, &major);
    NVSDK_NGX_Parameter_GetUI(g_ngx.params, NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMinor, &minor);
    NVSDK_NGX_Parameter_GetI(g_ngx.params, NVSDK_NGX_Parameter_SuperSampling_FeatureInitResult, &initResult);
    if (!available)
    {
        ShutdownLocked("DLSS isn't available");
        if (needsDriver)
            Fail("DLSS needs a newer NVIDIA driver (%u.%u or later)", major, minor);
        else
            Fail("DLSS isn't available on this GPU / driver (feature init 0x%08X %ls)", static_cast<unsigned>(initResult),
                 ResultText(static_cast<NVSDK_NGX_Result>(initResult)));
        return;
    }
    // A released feature's memory freed at once (guide s3.14; two eyes' features at the headset's size, VRAM VR needs): a
    // feature is remade only when the mode, preset, output size or depth direction changes or the render size leaves its range
    // (EnsureFeature), not per frame, so NGX's cache for a quick re-create isn't worth holding a second feature's memory.
    NVSDK_NGX_Parameter_SetI(g_ngx.params, NVSDK_NGX_Parameter_FreeMemOnReleaseFeature, 1);
    // The mod's context state: the immediate context's state swapped for it around the mod's work, the game's swapped back.
    ID3D11Device1* dev1 = nullptr;
    HRESULT hr = dev->QueryInterface(__uuidof(ID3D11Device1), reinterpret_cast<void**>(&dev1));
    if (SUCCEEDED(hr) && dev1)
    {
        const D3D_FEATURE_LEVEL level = dev->GetFeatureLevel();
        const UINT flags = (dev->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED) ? D3D11_1_CREATE_DEVICE_CONTEXT_STATE_SINGLETHREADED : 0;
        hr = dev1->CreateDeviceContextState(flags, &level, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device), nullptr, &g_ngx.state);
        dev1->Release();
    }
    dev->GetImmediateContext(&g_ngx.imm);
    if (g_ngx.imm)
        g_ngx.imm->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&g_ngx.imm1));
    if (FAILED(hr) || !g_ngx.state || !g_ngx.imm1)
    {
        ShutdownLocked("no context state of its own");
        Fail("no ID3D11DeviceContext1 / context state (0x%08lX): the game's immediate state couldn't be kept apart", static_cast<unsigned long>(hr));
        return;
    }
    g_immCtx.store(g_ngx.imm);
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = 224; // (2026-12-20: + Stretch)
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(dev->CreateComputeShader(g_dlssMotionCs, sizeof(g_dlssMotionCs), nullptr, &g_ngx.cs)) || FAILED(dev->CreateBuffer(&bd, nullptr, &g_ngx.cbMotion)))
    {
        ShutdownLocked("its motion pass couldn't be made");
        Fail("the motion-vector pass couldn't be made");
        return;
    }
    BPVR_LOG("DLSS: NGX ready -- DLSS available (driver minimum %u.%u), data folder %ls; device feature level 0x%X%s", major, minor,
             g_dataW.c_str(), static_cast<unsigned>(dev->GetFeatureLevel()),
             (dev->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED) ? ", single-threaded" : "");
}

// NGX's render-size range for a quality value at an output size (NGX_DLSS_GET_OPTIMAL_SETTINGS' min / max, inclusive; guide
// s3.2.2), cached per slot (g_ngxMutex held). False: NGX gave none.
bool RangeOf(Slot& s, int slot, NVSDK_NGX_PerfQuality_Value perf, unsigned fullW, unsigned fullH, Slot::Range* out)
{
    Slot::Range& g = s.range;
    if (g.perf != static_cast<int>(perf) || g.fullW != fullW || g.fullH != fullH)
    {
        g = Slot::Range{};
        g.perf = static_cast<int>(perf);
        g.fullW = fullW;
        g.fullH = fullH;
        unsigned optW = 0, optH = 0;
        float sharpness = 0.0f;
        const NVSDK_NGX_Result res =
            NGX_DLSS_GET_OPTIMAL_SETTINGS(g_ngx.params, fullW, fullH, perf, &optW, &optH, &g.maxW, &g.maxH, &g.minW, &g.minH, &sharpness);
        g.known = NVSDK_NGX_SUCCEED(res) && g.minW && g.minH && g.maxW >= g.minW && g.maxH >= g.minH;
        BPVR_LOG("DLSS: eye %d's render-size range for NGX quality value %d at %ux%u -- %s: optimal %ux%u, %ux%u .. %ux%u (0x%08X)", slot,
                 static_cast<int>(perf), fullW, fullH, g.known ? "dynamic resolution" : "NOT given", optW, optH, g.minW, g.minH, g.maxW, g.maxH,
                 static_cast<unsigned>(res));
    }
    *out = g;
    return g.known;
}

// The DLSS feature of a slot for this run (g_ngxMutex held, the mod's context state active). (2026-12-18 review: it was remade
// at every render-size change -- a create plus a history reset each frame while the game's own dynamic resolution moves c.)
// DLSS takes a render size that changes from frame to frame with the output fixed (guide s3.2.2: InRenderSubrectDimensions
// per evaluate, inside NGX_DLSS_GET_OPTIMAL_SETTINGS' [min, max]; only an output size change needs a new feature), so the
// feature is kept while the run's render size fits it -- no larger than its creation size (larger: NGX reallocates its
// buffers, a hitch, s3.2.2.1 item 3), no smaller than its minimum -- and remade (with InReset) when the mode, preset, output
// size or depth direction changes or the render size leaves it. What is made:
//  - render = output size (DLAA; a DLSS mode at c = 1: the lever starting, the camera override's cinematics): DLAA's quality
//    value at the output size (s3.2.1 item 5), which takes that size only;
//  - a reduced size: the mode's quality value (DLAA picked at a reduced size, e.g. the game's own Temporal Injection on:
//    Quality's), its range from NGX. Created at the run's own size while the lever holds c (presets L / M cost what the
//    creation size costs, s3.2.2.1 item 3), else at the range's maximum (the game's own dynamic resolution moving c: one
//    feature for all of it -- a later run at the output size fits it too when the maximum is the output size).
// *inRange false: the run's size is outside NGX's range for the mode (its evaluate would fail, s3.2.2) -- left to the game's TAA.
bool EnsureFeature(ID3D11DeviceContext* imm, Slot& s, int slot, int mode, int preset, unsigned lowW, unsigned lowH, unsigned fullW, unsigned fullH,
                   bool inverted, bool* inRange)
{
    *inRange = true;
    if (s.feature && s.mode == mode && s.preset == preset && s.fullW == fullW && s.fullH == fullH && s.inverted == inverted && lowW <= s.createW &&
        lowH <= s.createH && lowW >= s.minW && lowH >= s.minH)
        return true;
    const bool native = lowW == fullW && lowH == fullH;
    NVSDK_NGX_PerfQuality_Value perf = NVSDK_NGX_PerfQuality_Value_DLAA;
    unsigned createW = fullW, createH = fullH, minW = fullW, minH = fullH;
    Slot::Range range;
    if (!native)
    {
        perf = mode == 3 ? NVSDK_NGX_PerfQuality_Value_Balanced : mode == 4 ? NVSDK_NGX_PerfQuality_Value_MaxPerf : NVSDK_NGX_PerfQuality_Value_MaxQuality;
        const bool known = RangeOf(s, slot, perf, fullW, fullH, &range);
        if (known && (lowW < range.minW || lowH < range.minH || lowW > range.maxW || lowH > range.maxH))
        {
            *inRange = false;
            g_outOfRange.fetch_add(1, std::memory_order_relaxed);
            g_outOfRangeAll.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        const bool pinned = g_leverPinned.load(std::memory_order_relaxed) || !known;
        createW = pinned ? lowW : range.maxW;
        createH = pinned ? lowH : range.maxH;
        minW = known ? range.minW : 1;
        minH = known ? range.minH : 1;
    }
    if (s.feature)
    {
        NVSDK_NGX_D3D11_ReleaseFeature(s.feature);
        s.feature = nullptr;
    }
    // The preset hint for every mode's key (so whichever NGX picks for this quality value takes it; 0 = DLSS's own default).
    static const unsigned kPresetValue[5] = {NVSDK_NGX_DLSS_Hint_Render_Preset_Default, NVSDK_NGX_DLSS_Hint_Render_Preset_J,
                                             NVSDK_NGX_DLSS_Hint_Render_Preset_K, NVSDK_NGX_DLSS_Hint_Render_Preset_L,
                                             NVSDK_NGX_DLSS_Hint_Render_Preset_M};
    const unsigned hint = kPresetValue[preset];
    NVSDK_NGX_Parameter_SetUI(g_ngx.params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, hint);
    NVSDK_NGX_Parameter_SetUI(g_ngx.params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, hint);
    NVSDK_NGX_Parameter_SetUI(g_ngx.params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, hint);
    NVSDK_NGX_Parameter_SetUI(g_ngx.params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance, hint);
    NVSDK_NGX_Parameter_SetUI(g_ngx.params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance, hint);
    NVSDK_NGX_Parameter_SetUI(g_ngx.params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality, hint);
    // Created at the render size chosen above (each run's own size goes per evaluate), output = the TAA's full res;
    // render-resolution motion vectors (DLSS dilates them), not jittered; the depth direction from clipZToViewZ; LDR colour (no
    // IsHDR: the tone map's gamma image), so no exposure input.
    const int flags = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | (inverted ? NVSDK_NGX_DLSS_Feature_Flags_DepthInverted : 0);
    NVSDK_NGX_DLSS_Create_Params cp{};
    cp.Feature.InWidth = createW;
    cp.Feature.InHeight = createH;
    cp.Feature.InTargetWidth = fullW;
    cp.Feature.InTargetHeight = fullH;
    cp.Feature.InPerfQualityValue = perf;
    cp.InFeatureCreateFlags = flags;
    cp.InEnableOutputSubrects = false;
    const NVSDK_NGX_Result res = NGX_D3D11_CREATE_DLSS_EXT(imm, &s.feature, g_ngx.params, &cp);
    if (NVSDK_NGX_FAILED(res) || !s.feature)
    {
        s.feature = nullptr;
        g_stats[slot].failed.fetch_add(1, std::memory_order_relaxed);
        Fail("eye %d's DLSS feature (render %ux%u -> %ux%u, %s, preset %s) couldn't be made: 0x%08X %ls", slot, createW, createH, fullW, fullH,
             ModeName(mode), PresetName(preset), static_cast<unsigned>(res), ResultText(res));
        return false;
    }
    s.mode = mode;
    s.preset = preset;
    s.createW = createW;
    s.createH = createH;
    s.minW = minW;
    s.minH = minH;
    s.fullW = fullW;
    s.fullH = fullH;
    s.inverted = inverted;
    s.resetNext = true;
    g_stats[slot].made.fetch_add(1, std::memory_order_relaxed);
    BPVR_LOG("DLSS: eye %d's feature made -- render %ux%u (takes %ux%u .. %ux%u; this run %ux%u) -> %ux%u, %s (NGX quality value %d), preset %s, "
             "depth %s, flags 0x%X",
             slot, createW, createH, minW, minH, createW, createH, lowW, lowH, fullW, fullH, ModeName(mode), static_cast<int>(perf), PresetName(preset),
             inverted ? "inverted (near = 1)" : "near = 0", static_cast<unsigned>(flags));
    return true;
}

// The slot's motion-vector (R16G16_FLOAT) and device-depth (R32_FLOAT) textures at its feature's creation size (each run writes
// its own render size into their top-left, the rectangle NGX reads: InRenderSubrectDimensions, bases 0).
bool EnsureMotionTextures(Slot& s, unsigned w, unsigned h)
{
    if (s.mv && s.depth && s.texW == w && s.texH == h)
        return true;
    SafeRelease(s.mvUav);
    SafeRelease(s.mv);
    SafeRelease(s.depthUav);
    SafeRelease(s.depth);
    s.texW = s.texH = 0;
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    d.Format = DXGI_FORMAT_R16G16_FLOAT;
    if (FAILED(g_ngx.device->CreateTexture2D(&d, nullptr, &s.mv)) || FAILED(g_ngx.device->CreateUnorderedAccessView(s.mv, nullptr, &s.mvUav)))
        return false;
    d.Format = DXGI_FORMAT_R32_FLOAT;
    if (FAILED(g_ngx.device->CreateTexture2D(&d, nullptr, &s.depth)) || FAILED(g_ngx.device->CreateUnorderedAccessView(s.depth, nullptr, &s.depthUav)))
        return false;
    s.texW = w;
    s.texH = h;
    return true;
}

// One run through DLSS on the immediate context (its thread; a Guard held by the caller): the motion / depth pass, NGX's
// evaluate into the output texture, and with copyNow the copy into the TAA's RT0 -- all inside the mod's context state.
// False: nothing was written (RT0 keeps the game's TAA image).
bool Evaluate(ID3D11DeviceContext* imm, Record* r, bool copyNow)
{
    SlotStats& st = g_stats[r->slot];
    std::lock_guard<std::mutex> lock(g_ngxMutex);
    const int mode = Mode();
    if (!g_ngx.ready || g_failed.load() || !mode || imm != g_ngx.imm)
    {
        g_notReady.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    bool inverted = false;
    if (!r->clipZOk || !ClipZDecides(r->clipZ, &inverted))
    {
        g_noClipZ.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const unsigned lowW = static_cast<unsigned>(r->taa[kLowRes]), lowH = static_cast<unsigned>(r->taa[kLowRes + 1]);
    const unsigned fullW = static_cast<unsigned>(r->taa[kFullRes]), fullH = static_cast<unsigned>(r->taa[kFullRes + 1]);
    // DLSS's output: the record's own (its list's copy draw reads it) or the slot's current one.
    OutTex out;
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    if (r->copied)
    {
        out = r->out;
        out.AddRefAll();
    }
    else if (!GetOut(g_ngx.device, r->slot, fullW, fullH, &out, &vs, &ps))
    {
        g_noOut.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    Slot& s = g_ngx.slot[r->slot];
    const unsigned present = g_present.load(std::memory_order_relaxed);
    // (2026-12-18, DLSS IN AER) A two-view <-> AER switch, seen at the first evaluate of the other mode (each run's mode was
    // decided at record time): both eyes' histories start again at their next evaluate -- their features are kept while their
    // sizes fit (EnsureFeature: AER's 3840x4320 eyes against two-view's trimmed ones remake them).
    const int kind = r->aer ? 1 : 0;
    if (g_ngx.kind != kind)
    {
        if (g_ngx.kind >= 0)
        {
            g_switches.fetch_add(1, std::memory_order_relaxed);
            static int switchLines = 0;
            if (switchLines++ < 200)
                BPVR_LOG("DLSS: %s -> %s (eye %d's run first, render %.0fx%.0f -> %.0fx%.0f) -- both eyes' DLSS histories reset at their next "
                         "evaluate; a feature is remade only where its size no longer fits", g_ngx.kind ? "AER" : "two-view", kind ? "AER" : "two-view",
                         r->slot, r->taa[kLowRes], r->taa[kLowRes + 1], r->taa[kFullRes], r->taa[kFullRes + 1]);
        }
        g_ngx.kind = kind;
        for (Slot& x : g_ngx.slot)
            x.switched = true;
    }
    // The history reset: the TAA's own (unless it shows in every run: then it isn't one), a new feature, a two-view <-> AER switch
    // (above), a gap of more than kGapPresents (AER) / kGapPresentsTwoView Presents since this eye's last evaluate (a menu, a pause, a skipped frame: its
    // history is stale), or (AER) a run Hook3 had no previous render of its own eye for (its cb5 reprojects against the other's).
    bool taaReset = false;
    if (r->reset && !g_resetSignOff.load())
    {
        if (++s.resetRun > 30)
        {
            g_resetSignOff.store(true);
            BPVR_LOG("DLSS: the TAA's MinLiveColor near / far were 1 / 1 in %d runs in a row -- not taken as its history reset from now on",
                     s.resetRun);
        }
        else
            taaReset = true;
    }
    else if (!r->reset)
        s.resetRun = 0;
    ID3DDeviceContextState* prev = nullptr;
    g_ngx.imm1->SwapDeviceContextState(g_ngx.state, &prev);
    NVSDK_NGX_Result res = NVSDK_NGX_Result_Success;
    bool inRange = true; // (false: the run's size outside NGX's range -- skipped, not a failure)
    bool ok = EnsureFeature(imm, s, r->slot, mode, Preset(), lowW, lowH, fullW, fullH, inverted, &inRange);
    bool texOk = true;
    if (ok && !EnsureMotionTextures(s, s.createW, s.createH))
        ok = texOk = false;
    if (ok)
    {
        // The motion / depth pass (shaders/dlss.hlsl MotionCS): t14 / t15 in, the run's TAA constants and clipZToViewZ.
        float cb[56] = {};
        memcpy(cb, r->taa, kTaaBytes);
        memcpy(cb + 48, r->clipZ, sizeof(r->clipZ));
        // (2026-12-20, DLSS IN AER: STRETCH OBJECT MOTION, settings.h) only where the camera part already spans the eye's own gap.
        const bool stretch = settings::kDlssAerStretch && r->aer && r->ownPrev && settings::kAerMotionPerEye != 0 && !settings::kAerTaaNoMotion;
        cb[52] = stretch ? 2.0f : 0.0f;
        cb[53] = 0.25f;
        if (stretch)
            g_stretchRuns.fetch_add(1, std::memory_order_relaxed);
        imm->UpdateSubresource(g_ngx.cbMotion, 0, nullptr, cb, 0, 0);
        imm->CSSetShader(g_ngx.cs, nullptr, 0);
        imm->CSSetConstantBuffers(0, 1, &g_ngx.cbMotion);
        ID3D11ShaderResourceView* in[2] = {r->srv[1], r->srv[2]};
        imm->CSSetShaderResources(0, 2, in);
        ID3D11UnorderedAccessView* uavs[2] = {s.mvUav, s.depthUav};
        imm->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
        imm->Dispatch((lowW + 7) / 8, (lowH + 7) / 8, 1);
        ID3D11ShaderResourceView* noSrv[2] = {};
        ID3D11UnorderedAccessView* noUav[2] = {};
        imm->CSSetShaderResources(0, 2, noSrv);
        imm->CSSetUnorderedAccessViews(0, 2, noUav, nullptr);
        // The jitter as DLSS takes it (settings::kDlssJitterSign; 0 = negated, the expected one: DLSS wants the projection's
        // offset, the TAA's SubPixelJitter is the sample's).
        const int sign = settings::kDlssJitterSign;
        const float jx = (sign == 1 || sign == 3) ? r->jitter[0] : -r->jitter[0];
        const float jy = (sign == 1 || sign == 2) ? r->jitter[1] : -r->jitter[1];
        const bool gap = present - s.lastPresent > (r->aer ? kGapPresents : kGapPresentsTwoView);
        const bool noPrev = r->aer && !r->ownPrev;
        const bool reset = s.resetNext || s.switched || taaReset || gap || noPrev;
        const int resetWhy = (s.resetNext || s.switched) ? 0 : taaReset ? 1 : gap ? 2 : 3;
        NVSDK_NGX_D3D11_DLSS_Eval_Params e{};
        e.Feature.pInColor = r->res[0];
        e.Feature.pInOutput = out.tex;
        e.pInDepth = s.depth;
        e.pInMotionVectors = s.mv;
        e.InJitterOffsetX = jx;
        e.InJitterOffsetY = jy;
        e.InRenderSubrectDimensions.Width = lowW; // (the colour's top-left rectangle: the engine renders c x its full size there)
        e.InRenderSubrectDimensions.Height = lowH;
        e.InReset = reset ? 1 : 0;
        e.InMVScaleX = 1.0f;
        e.InMVScaleY = 1.0f;
        res = NGX_D3D11_EVALUATE_DLSS_EXT(imm, s.feature, g_ngx.params, &e);
        if (NVSDK_NGX_FAILED(res))
            ok = false;
        else
        {
            s.resetNext = false;
            s.switched = false;
            s.lastPresent = present;
            st.lastEval.store(present ? present : 1u, std::memory_order_relaxed); // (the lever's check: DLSS working on this eye)
            if (reset)
            {
                st.resets.fetch_add(1, std::memory_order_relaxed);
                st.resetWhy[resetWhy].fetch_add(1, std::memory_order_relaxed);
            }
            g_jit[r->slot].Add(jx, jy); // (2026-12-18: the 10 s line's per-eye jitter spread, as DLSS got it)
            g_evalKind[kind].fetch_add(1, std::memory_order_relaxed);
            if (copyNow && vs && ps)
            {
                // The copy into RT0 (cases 0 / 1): the same shaders as the list's copy draw, the gate opened for it alone.
                SetGate(imm, out.cb, r->taa, true);
                imm->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                imm->VSSetShader(vs, nullptr, 0);
                imm->PSSetShader(ps, nullptr, 0);
                ID3D11ShaderResourceView* views[2] = {out.srv, r->srv[0]};
                imm->PSSetShaderResources(0, 2, views);
                imm->PSSetConstantBuffers(0, 1, &out.cb);
                imm->RSSetViewports(1, &r->vp);
                imm->OMSetRenderTargets(1, &r->rt0, nullptr);
                imm->Draw(3, 0);
                SetGate(imm, out.cb, r->taa, false);
            }
        }
    }
    g_ngx.imm1->ClearState(); // (the mod's state holds nothing of the game's afterwards)
    g_ngx.imm1->SwapDeviceContextState(prev, nullptr);
    if (prev)
        prev->Release();
    out.ReleaseAll();
    st.lowW.store(lowW);
    st.lowH.store(lowH);
    st.fullW.store(fullW);
    st.fullH.store(fullH);
    if (!texOk)
    {
        g_stats[r->slot].failed.fetch_add(1, std::memory_order_relaxed);
        Fail("eye %d's motion-vector / depth textures %ux%u couldn't be made", r->slot, s.createW, s.createH);
        return false;
    }
    if (NVSDK_NGX_FAILED(res))
    {
        st.failed.fetch_add(1, std::memory_order_relaxed);
        HRESULT removed = g_ngx.device->GetDeviceRemovedReason();
        Fail("eye %d's DLSS evaluate failed: 0x%08X %ls%s (render %ux%u -> %ux%u)", r->slot, static_cast<unsigned>(res), ResultText(res),
             FAILED(removed) ? " -- the device was removed" : "", lowW, lowH, fullW, fullH);
        return false;
    }
    if (ok)
        st.evaluates.fetch_add(1, std::memory_order_relaxed);
    return ok;
}

// The first record of each case: what the game's command lists look like around its TAA draw (milestone 0's question).
void NoteCase(const Record* r, const Track* t)
{
    SlotStats& st = g_stats[r->slot];
    st.cases[r->kase].fetch_add(1, std::memory_order_relaxed);
    if (r->kase == 3)
    {
        g_layoutSlot.store(r->slot);
        g_layoutAfter.store(r->after);
        g_layoutWritten.store(r->written);
        g_layoutCleared.store(t && t->cleared ? 1 : 0);
    }
    if (g_caseLogged.fetch_or(1 << r->kase) & (1 << r->kase))
        return;
    switch (r->kase)
    {
    case 0: BPVR_LOG("DLSS: eye %d's TAA draw is on the immediate context -- evaluated right after it, copied into its output", r->slot); break;
    case 1:
        BPVR_LOG("DLSS: eye %d's TAA draw was its command list's last (its inputs made in that list: colour %s, motion %s, depth %s) -- "
                 "evaluated after the list runs, then copied into its output",
                 r->slot, (r->written & 1) ? "yes" : "no", (r->written & 2) ? "yes" : "no", (r->written & 4) ? "yes" : "no");
        break;
    case 2: BPVR_LOG("DLSS: eye %d's TAA inputs were made by earlier command lists -- evaluated before its list runs, its copy draw puts it in", r->slot); break;
    default:
        BPVR_LOG("DLSS: eye %d's TAA list NOT usable -- %lld game draws / dispatches (or copies touching its views) after its TAA draw, its inputs made in the same list: "
                 "colour %s, motion %s, depth %s%s (the game's TAA image stays for such lists)",
                 r->slot, r->after, (r->written & 1) ? "yes" : "no", (r->written & 2) ? "yes" : "no", (r->written & 4) ? "yes" : "no",
                 (t && t->overflow) ? "; the list bound too many targets to tell" : (t && !t->complete) ? "; its start not seen" : "");
        break;
    }
}

// The first record of a slot in each mode (two-view, AER -- 2026-12-18): the formats and sizes (log, once each).
void LogFirstRecord(const Record* r, bool immediate, bool renderedJitter)
{
    static std::atomic<int> logged{0};
    const int bit = 1 << (r->slot + (r->aer ? kSlots : 0));
    if (logged.fetch_or(bit) & bit)
        return;
    D3D11_TEXTURE2D_DESC d[3] = {}, o{};
    for (int k = 0; k < 3; ++k)
        TexDesc(r->res[k], &d[k]);
    ID3D11Resource* rt = nullptr;
    r->rt0->GetResource(&rt);
    TexDesc(rt, &o);
    if (rt)
        rt->Release();
    unsigned noMotion = 0;
    memcpy(&noMotion, r->taa + kNoMotion, sizeof(noMotion));
    bool inverted = false;
    const bool cz = r->clipZOk && ClipZDecides(r->clipZ, &inverted);
    BPVR_LOG("DLSS: eye %d's first %s TAA run -- %s context; colour fmt %d %ux%u, motion fmt %d %ux%u, depth fmt %d %ux%u, output fmt %d %ux%u; render "
             "%.0fx%.0f of %.0fx%.0f; jitter %s (%.3f %.3f px); MaxViewDepthParams %g %g %g %g, NoMotionVector %u; clipZToViewZ %g %g %g %g (%s)",
             r->slot, r->aer ? "AER" : "two-view", immediate ? "the IMMEDIATE" : "a deferred", static_cast<int>(d[0].Format), d[0].Width, d[0].Height, static_cast<int>(d[1].Format),
             d[1].Width, d[1].Height, static_cast<int>(d[2].Format), d[2].Width, d[2].Height, static_cast<int>(o.Format), o.Width, o.Height,
             r->taa[kLowRes], r->taa[kLowRes + 1], r->taa[kFullRes], r->taa[kFullRes + 1], renderedJitter ? "as rendered" : "the TAA's SubPixelJitter",
             r->jitter[0], r->jitter[1], r->taa[kMaxViewDepth], r->taa[kMaxViewDepth + 1], r->taa[kMaxViewDepth + 2], r->taa[kMaxViewDepth + 3], noMotion,
             r->clipZ[0], r->clipZ[1], r->clipZ[2], r->clipZ[3], !cz ? "NOT usable" : inverted ? "depth inverted: near = 1" : "near = 0, far = 1");
}

// Inputs DLSS / the copy can take as they are: plain 2D views of mip 0 (no array slice, no MSAA), no sRGB view (the copy writes
// the raw values back), the colour at least the render size, RT0 the output size, and the TAA's viewport exactly the output
// (the TAA sets it from its output's size, GRB.exe+3708F10: the copy and DLSS's output texture are made that size).
bool PlainInputs(const Record* r)
{
    if (r->vp.TopLeftX != 0.0f || r->vp.TopLeftY != 0.0f || r->vp.Width != r->taa[kFullRes] || r->vp.Height != r->taa[kFullRes + 1])
        return false;
    for (int k = 0; k < 3; ++k)
    {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        r->srv[k]->GetDesc(&sd);
        if (sd.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D || sd.Texture2D.MostDetailedMip != 0 || (k == 0 && IsSrgb(sd.Format)))
            return false;
    }
    D3D11_RENDER_TARGET_VIEW_DESC rd{};
    r->rt0->GetDesc(&rd);
    if (rd.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D || rd.Texture2D.MipSlice != 0 || IsSrgb(rd.Format))
        return false;
    D3D11_TEXTURE2D_DESC cd{}, od{};
    ID3D11Resource* rt = nullptr;
    r->rt0->GetResource(&rt);
    const bool outOk = TexDesc(rt, &od);
    if (rt)
        rt->Release();
    return TexDesc(r->res[0], &cd) && outOk && cd.SampleDesc.Count == 1 && od.SampleDesc.Count == 1 &&
           static_cast<float>(cd.Width) >= r->taa[kLowRes] && static_cast<float>(cd.Height) >= r->taa[kLowRes + 1] &&
           static_cast<float>(od.Width) >= r->taa[kFullRes] && static_cast<float>(od.Height) >= r->taa[kFullRes + 1];
}

// ---- execute side, the immediate context's thread ----
thread_local ID3D11CommandList* t_afterList = nullptr;
thread_local Record* t_after[kPerList] = {};
thread_local int t_afterN = 0;

// ---- DLSS proper: the render-scale lever (Present thread) ----
// What (the lever research's verdict "works with caveats", re-derived from the decompiles): GRB.exe+622900 writes c (the
// scene's render scale, GRB.exe+52668E8) once per window-output present, on the Present thread right AFTER the swap chain's
// Present returns -- so writes made in the mod's Present hook decide the next frame's c. Its adaptive branch (taken when the
// AA mode X+0x990 is 1 / 2 and S+0x1AB is set) clamps c to [S+0x190, S+0x194]; its non-adaptive one takes X+0x9A8. With
// S+0x190 = S+0x194 = v, S+0x1AB = 1 and X+0x9A8 = v, c = v either way (except under the camera override GRB.exe+13FCE80:
// cinematics, c = 1). LowResSize = floor(c x FullResSize), the scene drawn in the top-left of the full-size targets -- the
// engine's own dynamic resolution (consoles; the PC's "Temporal Injection"). Heap writes only (S and X are heap objects,
// checked by their vtables and outside GRB.exe's image); c itself is never written, no game function called. While a DLSS
// (not DLAA) mode runs in stereo gameplay (two-view; AER since 2026-12-18, below); stopped (mode off / DLAA / stereo off / menus / a failure):
// S's three fields back from the game's current record (read fresh: the menu or photo mode may have changed it) and X+0x9A8
// back to its saved value. DLSS is always sized from the run's LowResSize / FullResSize, never from v.
// (2026-12-18 review) Only while DLSS actually evaluates both eyes: the lever starts at c = 1 (DLSS then runs with DLAA's
// quality value) once both eyes evaluated within kLeverGrace Presents, and stops when they no longer do -- a run skipped (HDR
// output, unusable lists, no depth conversion) must not leave the game rendering below the eye's size with only its own TAA
// to upscale it; after such a stop it waits kLeverRetryMs before trying again (a loading screen: back after it). A stop's
// restores are owed until they succeed -- S from the game's record whenever S is recognised, X's scale whenever that block
// is -- and retried every Present, Off included; X's saved value is never re-read from a block the lever wrote and didn't put
// back.
// (2026-12-18, "Fix both now") A stop with runs refused as outside NGX's range since v was written drops the cached v -- the
// retry worked out afresh, a pixel higher on each axis per such stop (kLeverLiftMax at most), not the v that was refused.
// (2026-12-18, DLSS IN AER; "Can we get dlaa working in AER?") In AER too: its one view renders both eyes, so both share one c;
// the eyes are 3840x4320 (never row-trimmed) and LeverValue's per-eye ranges take those sizes from the evaluates as in two-view
// (each eye is evaluated every other Present there, well inside kLeverGrace). Stopped and restored exactly as in two-view when
// stereo stops (a menu; an AER <-> two-view switch's own teardown frame) -- LeverFrame's stereoKind is two-view or AER live; after
// a switch it starts again only once both eyes have evaluated in the new mode (2026-12-18 review, LeverFrame).
constexpr unsigned kLeverGrace = 45;
constexpr unsigned long long kLeverRetryMs = 10000;
constexpr unsigned kLeverLiftMax = 4;
struct Lever
{
    bool active = false;
    bool owesS = false, owesX = false; // a stop's restores not done yet (the objects weren't recognised then)
    unsigned long long retryAt = 0;    // (GetTickCount64) after a stop because DLSS stopped evaluating: not before this
    uintptr_t x = 0;      // the post-FX block whose scale was saved (kept while its restore is owed)
    float saved = 1.0f;   // its X+0x9A8 before the first write
    float asked = 1.0f;
    int cacheMode = -1;   // (-1: v worked out again at the next write)
    unsigned cacheW[kSlots] = {}, cacheH[kSlots] = {}; // both eyes' output sizes v was worked out for
    float cacheV = 1.0f;
    int liftMode = -1;       // the mode lift belongs to (another mode: back to 0)
    unsigned lift = 0;       // pixels over NGX's optimal size per axis: one more per stop with refused runs
    long long refusedAt = 0; // g_outOfRangeAll when the current v was first written
    int whyLogged = 0;    // bit per reason the writes couldn't start (logged once)
    float cMin = 2.0f, cMax = 0.0f; // c seen in the 10 s window
    int liveKind = -1;      // (2026-12-18 review) the stereo kind last seen live at a Present: 0 two-view, 1 AER (-1 none yet)
    unsigned kindSince = 0; // the Present a two-view <-> AER switch was seen at (0: none): both eyes must evaluate after it
};
Lever g_lever;

uintptr_t ImageEnd()
{
    static const uintptr_t end = [] {
        const uintptr_t b = game::Base();
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(b);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(b + dos->e_lfanew);
        return b + nt->OptionalHeader.SizeOfImage;
    }();
    return end;
}
bool OutsideImage(uintptr_t p) { return p >= 0x10000 && (p < game::Base() || p >= ImageEnd()) && (p & 7) == 0; }

// The two objects, each looked up and checked by its vtables on its own (a stop restores whichever is recognised).
struct LeverObjects
{
    uintptr_t s = 0, x = 0; // 0: not recognised
    int aaMode = -1;
    int why = 0; // the first not recognised: 1 no main output, 2 the post-FX block, 3 the dynamic-resolution object (0: both found)
};
void FindLeverObjects(LeverObjects* o)
{
    const uintptr_t b = game::Base();
    uintptr_t output = 0, x = 0, s = 0, vt = 0, sub = 0;
    if (!game::Read(game::HostAddr(game::kMainOutput), &output) || !output)
        o->why = 1;
    else if (!game::Read(output + kOutputPostFx, &x) || !OutsideImage(x) || !game::Read(x, &vt) || vt != game::HostAddr(kPostFxVtable) ||
             !game::Read(x + 0x980, &sub) || sub != game::HostAddr(kAaBlockVtable))
        o->why = 2;
    else
    {
        o->x = x;
        game::Read(x + kXAaMode, &o->aaMode);
    }
    if (game::Read(game::HostAddr(kDynResObject), &s) && OutsideImage(s) && game::Read(s, &vt) && vt == game::HostAddr(kDynResVtable) && game::Read(s + 0x138, &sub) &&
        sub == game::HostAddr(kDynResSubVtable))
        o->s = s;
    else if (!o->why)
        o->why = 3;
}

// S's three fields back from the game's current record (read fresh). False: the record couldn't be read or written.
bool RestoreDynRes(uintptr_t s, int* index, float* mn, float* mx, uint8_t* enable)
{
    const uintptr_t b = game::Base();
    uintptr_t table = 0;
    if (!game::Read(game::HostAddr(kDynResTable), &table) || !OutsideImage(table) || !game::Read(table + kTIndex, index) || *index < 0 || *index >= kRecordCount)
        return false;
    const uintptr_t rec = table + kTRecords + static_cast<uintptr_t>(*index) * kRecordSize;
    return game::Read(rec + kSMin, mn) && game::Read(rec + kSMax, mx) && game::Read(rec + kSEnable, enable) && game::Write(s + kSMin, *mn) &&
           game::Write(s + kSMax, *mx) && game::Write(s + kSEnable, *enable);
}

// DLSS evaluating both eyes (a successful evaluate each within kLeverGrace Presents).
bool EvaluatingBothEyes(unsigned present)
{
    for (const SlotStats& st : g_stats)
    {
        const unsigned last = st.lastEval.load(std::memory_order_relaxed);
        if (!last || present - last > kLeverGrace)
            return false;
    }
    return true;
}

// (2026-12-18 review) Both eyes evaluated at or after Present `since` (0: no switch to wait for). lastEval is the Present count
// at the evaluate, so an evaluate after Present P has lastEval >= P and one before it < P.
bool BothEvaluatedSince(unsigned since)
{
    if (!since)
        return true;
    for (const SlotStats& st : g_stats)
        if (st.lastEval.load(std::memory_order_relaxed) < since)
            return false;
    return true;
}

// The rows (or columns) the engine renders at c for an output size: its LowResSize = floor(c x FullResSize), per axis.
unsigned LowResOf(float c, unsigned full) { return static_cast<unsigned>(std::floor(c * static_cast<float>(full))); }

// The smallest c whose LowResOf reaches px: a quarter pixel over, so floor() lands on it, not one below it by rounding (the
// output size itself: 1).
float ScaleFor(unsigned px, unsigned full) { return px >= full ? 1.0f : (static_cast<float>(px) + 0.25f) / static_cast<float>(full); }

// v for the mode (2026-12-18, "Fix both now"). It was worked out from the width alone: Performance at 3840x3625 had v =
// (1920 + 0.25) / 3840 = 0.500065, floor(3625 x v) = 1812 rows, one under NGX's minimum 1813 -- every run refused, the lever
// stopped, DLAA left at the eye's size under the Performance label. Now: the v at which LowResOf reaches NGX's optimal render
// size (plus the lift after refused runs, kept inside the range) on both axes of both eyes -- their output sizes can differ --
// then every axis of every eye checked as the engine floors it against NGX's [min, max] for the mode, v raised to the smallest
// that reaches each minimum. No v fits every eye: 1 (the eye's size -- DLSS runs DLAA's quality value, nothing refused). The
// standard ratios while NGX gives no settings. Worked out (and logged) once per mode / eyes' sizes, cached; a stop with refused
// runs and a two-view <-> AER switch drop the cache (LeverFrame).
float LeverValue(int mode)
{
    static const float kDefault[5] = {1.0f, 1.0f, 0.6667f, 0.58f, 0.5f};
    Lever& L = g_lever;
    if (L.liftMode != mode)
    {
        L.lift = 0;
        L.liftMode = mode;
    }
    unsigned fw[kSlots] = {}, fh[kSlots] = {};
    bool any = false, cached = L.cacheMode == mode;
    for (int k = 0; k < kSlots; ++k)
    {
        fw[k] = g_stats[k].fullW.load();
        fh[k] = g_stats[k].fullH.load();
        any = any || (fw[k] && fh[k]);
        cached = cached && L.cacheW[k] == fw[k] && L.cacheH[k] == fh[k];
    }
    if (cached)
        return L.cacheV;
    float v = kDefault[mode];
    if (!any)
        return v; // (no eye's size known yet: not cached, asked again)
    {
        Guard guard;
        std::lock_guard<std::mutex> lock(g_ngxMutex);
        if (!g_ngx.ready || !g_ngx.params)
            return v; // (NGX not ready yet: not cached, asked again)
        const NVSDK_NGX_PerfQuality_Value perf =
            mode == 3 ? NVSDK_NGX_PerfQuality_Value_Balanced : mode == 4 ? NVSDK_NGX_PerfQuality_Value_MaxPerf : NVSDK_NGX_PerfQuality_Value_MaxQuality;
        struct Eye
        {
            bool seen = false;  // its output size known and NGX's settings given for it
            bool range = false; // NGX's [min, max] given (not: 1 .. the output size, what EnsureFeature takes then)
            unsigned optW = 0, optH = 0, minW = 0, minH = 0, maxW = 0, maxH = 0;
        } eye[kSlots];
        bool given = true;
        for (int k = 0; k < kSlots; ++k)
        {
            if (!fw[k] || !fh[k])
                continue;
            Eye& e = eye[k];
            float sharpness = 0.0f;
            const NVSDK_NGX_Result res =
                NGX_DLSS_GET_OPTIMAL_SETTINGS(g_ngx.params, fw[k], fh[k], perf, &e.optW, &e.optH, &e.maxW, &e.maxH, &e.minW, &e.minH, &sharpness);
            if (!NVSDK_NGX_SUCCEED(res) || !e.optW || !e.optH)
            {
                given = false;
                BPVR_LOG("DLSS render scale: %s -- NGX's optimal settings not given for eye %d's %ux%u (0x%08X %ls): the standard %.4f", ModeName(mode), k,
                         fw[k], fh[k], static_cast<unsigned>(res), ResultText(res), v);
                break;
            }
            e.seen = true;
            e.range = e.minW && e.minH && e.maxW >= e.minW && e.maxH >= e.minH;
            if (!e.range)
            {
                e.minW = e.minH = 1;
                e.maxW = fw[k];
                e.maxH = fh[k];
            }
        }
        if (given)
        {
            // Aimed at NGX's optimal size (plus the lift, kept inside the range) on every axis of every eye: the largest v of them.
            v = 0.0f;
            for (int k = 0; k < kSlots; ++k)
            {
                const Eye& e = eye[k];
                if (!e.seen)
                    continue;
                unsigned w = e.optW + L.lift, h = e.optH + L.lift;
                w = w < e.minW ? e.minW : w > e.maxW ? e.maxW : w;
                h = h < e.minH ? e.minH : h > e.maxH ? e.maxH : h;
                v = std::fmax(v, std::fmax(ScaleFor(w, fw[k]), ScaleFor(h, fh[k])));
            }
            // Checked as the engine floors it: an axis under its eye's minimum raises v to the smallest that reaches it (v only
            // goes up: a few passes settle every eye); then every axis inside its eye's [min, max], or no v fits every eye.
            for (int pass = 0; pass < 4; ++pass)
            {
                bool raised = false;
                for (int k = 0; k < kSlots; ++k)
                {
                    const Eye& e = eye[k];
                    if (!e.seen)
                        continue;
                    if (LowResOf(v, fw[k]) < e.minW)
                    {
                        v = std::fmax(v, ScaleFor(e.minW, fw[k]));
                        raised = true;
                    }
                    if (LowResOf(v, fh[k]) < e.minH)
                    {
                        v = std::fmax(v, ScaleFor(e.minH, fh[k]));
                        raised = true;
                    }
                }
                if (!raised)
                    break;
            }
            bool fits = v <= 1.0f;
            for (int k = 0; k < kSlots; ++k)
            {
                const Eye& e = eye[k];
                const unsigned w = LowResOf(v, fw[k]), h = LowResOf(v, fh[k]);
                if (e.seen && (w < e.minW || w > e.maxW || h < e.minH || h > e.maxH))
                    fits = false;
            }
            if (!fits)
                v = 1.0f;
            // The chosen v, each eye's render size at it and NGX's range (once per change: the cache holds it until then).
            char text[kSlots][200] = {};
            for (int k = 0; k < kSlots; ++k)
            {
                const Eye& e = eye[k];
                if (!e.seen)
                    snprintf(text[k], sizeof(text[k]), "eye %d's size not known yet", k);
                else
                    snprintf(text[k], sizeof(text[k]), "eye %d %ux%u -> %ux%u (NGX's optimal %ux%u, range %ux%u .. %ux%u%s)", k, fw[k], fh[k],
                             LowResOf(v, fw[k]), LowResOf(v, fh[k]), e.optW, e.optH, e.minW, e.minH, e.maxW, e.maxH, e.range ? "" : " -- NOT given");
            }
            char lift[96] = "";
            if (L.lift)
                snprintf(lift, sizeof(lift), "; aimed %u px over NGX's optimal size (runs refused before)", L.lift);
            BPVR_LOG("DLSS render scale: %s -- v %.4f%s: %s; %s%s", ModeName(mode), v,
                     fits ? "" : " (NO v fits every eye's range: the eye's size, DLAA's quality value)", text[0], text[1], lift);
        }
    }
    if (!(v >= 0.33f && v <= 1.0f))
        v = kDefault[mode];
    L.cacheMode = mode;
    for (int k = 0; k < kSlots; ++k)
    {
        L.cacheW[k] = fw[k];
        L.cacheH[k] = fh[k];
    }
    L.cacheV = v;
    return v;
}

bool LeverIdle() { return !g_lever.active && !g_lever.owesS && !g_lever.owesX; }

// stereoKind: 0 two-view live, 1 AER live, -1 neither (flat, a teardown frame).
// (2026-12-18 review, DLSS IN AER) A two-view <-> AER switch: the eyes' sizes change (AER 3840x4320, two-view's row trim
// 3840x3625), but EvaluatingBothEyes still held from the old mode's evaluates and LeverValue's cache (and g_stats' sizes, set
// only by evaluates) still held the old mode's v -- written again at the first live Present of the new mode. AER Performance's
// v 0.500065 on two-view's 3625 rows gives 1812, under NGX's 1813: both eyes' runs refused (the game's TAA upscaling from half
// size) until a refused evaluate updated the sizes. Now the switch drops the cache and the lever waits until both eyes have
// evaluated in the new mode (at the game's own c after the stop: their new sizes known) -- that wait is no failure: no
// kLeverRetryMs, no lift.
void LeverFrame(int mode, int stereoKind, unsigned present)
{
    Lever& L = g_lever;
    const unsigned long long now = GetTickCount64();
    const bool stereoOn = stereoKind >= 0;
    if (stereoOn && L.liveKind >= 0 && stereoKind != L.liveKind)
    {
        L.kindSince = present ? present : 1u;
        L.cacheMode = -1;
        if (mode >= 2)
        {
            static int lines = 0;
            if (lines++ < 100)
                BPVR_LOG("DLSS render scale: %s -> %s -- v worked out again once both eyes have evaluated in %s (the game's own scale until then)",
                         L.liveKind ? "AER" : "two-view", stereoKind ? "AER" : "two-view", stereoKind ? "AER" : "two-view");
        }
    }
    if (stereoOn)
        L.liveKind = stereoKind;
    const bool settled = BothEvaluatedSince(L.kindSince);
    const bool evaluating = EvaluatingBothEyes(present) && settled;
    const bool want = mode >= 2 && stereoOn && !g_failed.load() && evaluating && (L.active || now >= L.retryAt);
    if (!want && LeverIdle())
        return;
    LeverObjects o;
    FindLeverObjects(&o);
    if (want && o.s && o.x && (o.aaMode == 1 || o.aaMode == 2))
    {
        const float v = LeverValue(mode);
        if (!L.active || L.x != o.x)
        {
            // The first write (or a new post-FX block): its own scale saved first -- unless it is the block a stop couldn't put
            // back yet (it holds our v: the value saved before stays); the values the game had, for the log.
            const bool owedHere = L.owesX && L.x == o.x;
            float saved = owedHere ? L.saved : 1.0f, mn = 0.0f, mx = 0.0f, c = 0.0f;
            uint8_t enable = 0;
            if (!owedHere)
                game::Read(o.x + kXScale, &saved);
            game::Read(o.s + kSMin, &mn);
            game::Read(o.s + kSMax, &mx);
            game::Read(o.s + kSEnable, &enable);
            game::Read(game::HostAddr(kDynResScale), &c);
            BPVR_LOG("DLSS render scale: writing v %.4f for %s (S %p: min %g max %g dynamic %u; X %p: AA mode %d, scale %g%s; c now %g)", v, ModeName(mode),
                     reinterpret_cast<void*>(o.s), mn, mx, enable, reinterpret_cast<void*>(o.x), o.aaMode, saved, owedHere ? " (saved before)" : "", c);
            L.x = o.x;
            L.saved = saved;
        }
        game::Write(o.s + kSMin, v);
        game::Write(o.s + kSMax, v);
        game::Write(o.s + kSEnable, static_cast<uint8_t>(1));
        game::Write(o.x + kXScale, v);
        if (!L.active || L.asked != v)
            L.refusedAt = g_outOfRangeAll.load(std::memory_order_relaxed); // (refusals counted from this v's first write: a stop's check)
        L.active = true;
        L.owesS = L.owesX = false; // (what an earlier stop couldn't put back is the next stop's now)
        L.asked = v;
        g_leverPinned.store(true, std::memory_order_relaxed);
        return;
    }
    const bool stopping = L.active;
    const char* why = "";
    if (stopping)
    {
        // Stop: both restores owed until they succeed (tried now, then at every Present).
        why = mode == 0 ? "DLSS off" : mode == 1 ? "DLAA" : g_failed.load() ? "a failure" : !stereoOn ? "stereo off" :
              !settled ? "a two-view <-> AER switch: back once both eyes have evaluated in the new mode" :
              !evaluating ? "DLSS not evaluating both eyes" : (!o.s || !o.x) ? "the game's objects not recognised" : "the game's AA not TAA";
        if (mode >= 2 && stereoOn && !evaluating && settled) // (2026-12-18 review: a switch's wait is no failure -- no delay)
            L.retryAt = now + kLeverRetryMs;
        // (2026-12-18) Runs refused as outside NGX's range since this v was written: not reused at the retry (it would be
        // refused again) -- worked out afresh, a pixel higher on each axis. (Not for a switch: its refusals were the old
        // mode's v on the new eyes, and the switch dropped the cache already.)
        const long long refused = g_outOfRangeAll.load(std::memory_order_relaxed) - L.refusedAt;
        if (refused > 0 && mode >= 2 && stereoOn && !evaluating && settled)
        {
            L.cacheMode = -1;
            if (L.lift < kLeverLiftMax)
                ++L.lift;
            BPVR_LOG("DLSS render scale: %lld runs refused as outside NGX's range at v %.4f -- the retry works v out again, aimed %u px over NGX's "
                     "optimal size", refused, L.asked, L.lift);
        }
        L.active = false;
        L.owesS = L.owesX = true;
        L.asked = 1.0f;
        g_leverPinned.store(false, std::memory_order_relaxed);
    }
    if (L.owesS || L.owesX)
    {
        int index = -1;
        float mn = 1.0f, mx = 1.0f;
        uint8_t enable = 0;
        bool putS = false, putX = false, xGone = false;
        if (L.owesS && o.s && RestoreDynRes(o.s, &index, &mn, &mx, &enable))
        {
            L.owesS = false;
            putS = true;
        }
        if (L.owesX && o.x)
        {
            if (o.x != L.x)
                xGone = true; // (another post-FX block now: the one written is gone, the new one holds the game's own scale)
            else
                putX = game::Write(o.x + kXScale, L.saved);
            L.owesX = !(putX || xGone);
        }
        if (!L.owesX)
            L.x = 0;
        if (stopping)
            BPVR_LOG("DLSS render scale: stopped (%s) -- the game's dynamic resolution %s (record %d: min %g max %g dynamic %u), its scale %s (%g)%s", why,
                     putS ? "back" : "NOT back yet", index, mn, mx, enable, putX ? "back" : xGone ? "not put back (another block now)" : "NOT back yet", L.saved,
                     (L.owesS || L.owesX) ? " -- tried again each Present until the game's objects are recognised" : "");
        else if (putS || putX || xGone)
            BPVR_LOG("DLSS render scale: put back after the stop -- %s%s%s (record %d: min %g max %g dynamic %u; scale %g)", putS ? "the dynamic resolution " : "",
                     putX ? "the scale " : "", xGone ? "(another post-FX block now) " : "", index, mn, mx, enable, L.saved);
    }
    if (!want)
        return;
    // Wanted but not started: why, once per reason.
    const int bit = !o.x ? o.why : !o.s ? 3 : 4;
    if (!(L.whyLogged & (1 << bit)))
    {
        L.whyLogged |= 1 << bit;
        BPVR_LOG("DLSS render scale: not written -- %s", bit == 1 ? "no main output" : bit == 2 ? "the post-FX block not recognised by its vtables" :
                 bit == 3 ? "the dynamic-resolution object not recognised by its vtables" : "the game's AA mode isn't TAA (X+0x990 not 1 / 2)");
    }
}

} // namespace

// ======================================================================================================================
// The API
// ======================================================================================================================

bool InOwnWork() { return t_own != 0; }
Guard::Guard() { ++t_own; }
Guard::~Guard() { --t_own; }

// (2026-12-18, DLSS IN AER: AER no longer turns it off -- each run's own mode and liveness decide at AfterTaaDraw. Flat frames
// keep the record-time tracking, which is cheap, so a list that spans the start of stereo is still seen from its beginning.)
bool Wanted() { return settings::kDlss != 0 && !g_failed.load(std::memory_order_relaxed); }

void NoteTaaConstants(const void* d, unsigned size)
{
    if (!d || size < kTaaBytes || !Wanted())
        return;
    memcpy(t_taa, d, kTaaBytes);
    taa::RunJitter rj;
    t_taaSeq = taa::CurrentRunJitter(&rj) ? rj.seq : 0; // (the run they belong to: a record takes only its own run's)
}

void NotePassConstants(const void* d, unsigned size)
{
    if (!d || size < kPassBytes || !Wanted())
        return;
    float cz[4];
    memcpy(cz, static_cast<const unsigned char*>(d) + kClipZOffset, sizeof(cz));
    t_clipZOk = ClipZDecides(cz, nullptr);
    if (t_clipZOk)
        memcpy(t_clipZ, cz, sizeof(cz));
}

void NoteTargets(ID3D11DeviceContext* c, UINT nRtv, ID3D11RenderTargetView* const* rtvs, UINT nUav, ID3D11UnorderedAccessView* const* uavs)
{
    if (!c || t_own || !Wanted() || IsImmediate(c))
        return;
    Track* t = TrackOf(c, true);
    if (!t)
        return;
    if (rtvs)
        for (UINT i = 0; i < nRtv && i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
            if (rtvs[i])
            {
                ID3D11Resource* r = nullptr;
                rtvs[i]->GetResource(&r);
                if (r)
                {
                    Insert(t, r);
                    r->Release();
                }
            }
    if (uavs)
        for (UINT i = 0; i < nUav && i < D3D11_1_UAV_SLOT_COUNT; ++i)
            if (uavs[i])
            {
                ID3D11Resource* r = nullptr;
                uavs[i]->GetResource(&r);
                if (r)
                {
                    Insert(t, r);
                    r->Release();
                }
            }
}

void NoteWork(ID3D11DeviceContext* c)
{
    if (!c || t_own || !Wanted() || IsImmediate(c))
        return;
    if (Track* t = TrackOf(c, true))
        ++t->work;
}

void AfterTaaDraw(ID3D11DeviceContext* c)
{
    if (!c || t_own || !Wanted())
        return;
    taa::RunJitter rj;
    if (!taa::CurrentRunJitter(&rj))
        return;
    // (2026-12-18, DLSS IN AER) The run's mode and slot from the run itself, at record time. Flat frames first: no live stereo
    // frame update (menus, title, loading -- the teardown clears it at once) -> the game's TAA image, no record, the features
    // untouched. Then AER: the alternating view's run (as Hook3 took it, the same test its previous-frame patch used, so cb5 is
    // that eye's) -> slot = the eye it was rendered as; an eye from the callback's fallback, not the pose copy, isn't trusted
    // (another eye's image into this eye's history). Else two-view: slot = the view, from the pair stored at the last Present
    // only while two-view was live (2026-12-18 review: a flat or teardown frame's run recorded after the next frame update
    // finds no view, OnPresent).
    {
        float frustum[4];
        if (!stereo::ViewFrustum(0, frustum, nullptr))
        {
            g_flatRuns.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    int slot = -1;
    if (rj.aer)
    {
        if (!rj.eyeDetected || rj.eye < 0 || rj.eye >= kSlots)
        {
            g_aerNoEye.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        slot = rj.eye;
    }
    else
        slot = SlotOf(rj.view);
    if (slot < 0)
    {
        g_otherView.fetch_add(1, std::memory_order_relaxed); // (another output's view, a view of a new stereo set-up not seen at Present
                                                             //  yet, or a flat / teardown frame's run recorded after the next frame update)
        return;
    }
    if (!t_taaSeq || t_taaSeq != rj.seq)
    {
        g_noConstants.fetch_add(1, std::memory_order_relaxed); // (this run's TAA constants weren't seen on this thread)
        return;
    }
    const float* f = t_taa;
    const float fullW = f[kFullRes], fullH = f[kFullRes + 1], lowW = f[kLowRes], lowH = f[kLowRes + 1];
    if (!(fullW >= 64.0f && fullH >= 32.0f && fullW <= 16384.0f && fullH <= 16384.0f && lowW >= 32.0f && lowH >= 16.0f && lowW <= fullW && lowH <= fullH) ||
        fullW != std::floor(fullW) || fullH != std::floor(fullH) || lowW != std::floor(lowW) || lowH != std::floor(lowH))
    {
        g_badSize.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    unsigned hdr = 0;
    memcpy(&hdr, f + kHdrEnabled, sizeof(hdr));
    if (hdr)
    {
        g_hdr.fetch_add(1, std::memory_order_relaxed); // (HDR output: the TAA writes PQ itself -- not DLSS's LDR input)
        return;
    }
    Guard guard;
    std::unique_ptr<Record> r(new Record);
    r->slot = slot;
    r->aer = rj.aer;
    r->ownPrev = !rj.aer || rj.ownPrev;
    memcpy(r->taa, f, sizeof(r->taa));
    c->PSGetShaderResources(13, 3, r->srv);
    c->OMGetRenderTargets(1, &r->rt0, nullptr);
    D3D11_VIEWPORT vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    UINT nvp = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    c->RSGetViewports(&nvp, vps);
    if (!r->srv[0] || !r->srv[1] || !r->srv[2] || !r->rt0 || nvp < 1)
    {
        g_noBindings.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    r->vp = vps[0];
    for (int k = 0; k < 3; ++k)
        r->srv[k]->GetResource(&r->res[k]);
    {
        ID3D11Resource* rt = nullptr;
        r->rt0->GetResource(&rt);
        r->rt0Res = rt; // (compared only: the referenced view keeps it)
        if (rt)
            rt->Release();
    }
    if (!r->res[0] || !r->res[1] || !r->res[2] || !PlainInputs(r.get()))
    {
        g_notPlain.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // The jitter the frame was rendered with (taa.cpp: the projection's off-centre terms minus the unjittered ones, NDC) in
    // render pixels, +y down -- aerconst.cpp's jitter check found it equal to the TAA's SubPixelJitter in every run; that is
    // the fallback when the renderer's copy isn't readable. (AER, 2026-12-18: the unjittered terms are the run's eye's own
    // record, so this is that eye's jitter -- the same conversion as two-view; the live check "TAA jitter check (10 s, AER):
    // equal 581 ... the AER frame's eye not recognised 0".)
    const bool rendered = rj.haveNdc && std::isfinite(rj.ndc[0]) && std::isfinite(rj.ndc[1]);
    if (rendered)
    {
        r->jitter[0] = rj.ndc[0] * lowW * 0.5f;
        r->jitter[1] = -rj.ndc[1] * lowH * 0.5f;
    }
    else
    {
        r->jitter[0] = f[kSubPixelJitter];
        r->jitter[1] = f[kSubPixelJitter + 1];
        g_jitterFromTaa.fetch_add(1, std::memory_order_relaxed);
    }
    // The TAA's history reset: its constants builder (GRB.exe+370E4B0) forces MinLiveColorNear / Far (@140 / @144) to 1.0
    // when the reset flag +0x19C is set (live otherwise 0.125 / 0.05).
    r->reset = f[kMinLiveNear] == 1.0f && f[kMinLiveFar] == 1.0f;
    // clipZToViewZ: this thread's latest cb_g_Pass upload (the TAA's cb2), else the last plausible one seen.
    {
        std::lock_guard<std::mutex> lock(g_clipMutex);
        if (t_clipZOk)
        {
            memcpy(r->clipZ, t_clipZ, sizeof(r->clipZ));
            memcpy(g_clipZ, t_clipZ, sizeof(g_clipZ));
            g_haveClipZ = true;
        }
        else if (g_haveClipZ)
            memcpy(r->clipZ, g_clipZ, sizeof(r->clipZ));
        r->clipZOk = t_clipZOk || g_haveClipZ;
    }
    const bool immediate = IsImmediate(c);
    LogFirstRecord(r.get(), immediate, rendered);
    if (immediate)
    {
        // Case 0: the TAA on the immediate context (this thread drives it): evaluated and copied right after its draw.
        r->kase = 0;
        NoteCase(r.get(), nullptr);
        Evaluate(c, r.get(), true);
        return;
    }
    Track* t = TrackOf(c, true);
    if (!t)
    {
        g_dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    for (int k = 0; k < 3; ++k)
        if (Contains(t, r->res[k]))
            r->written |= 1 << k;
    r->workAt = t->work;
    if (t->complete && !t->overflow && r->written == 0)
        r->copied = RecordCopy(c, r.get()); // (case 2: its inputs made by earlier lists)
    if (t->pending >= kPendingMax)
    {
        g_dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    t->rec[t->pending++] = r.release();
    g_pendingTotal.fetch_add(1, std::memory_order_relaxed);
}

void NoteGameCopy(ID3D11DeviceContext* c, ID3D11Resource* dst, ID3D11Resource* src)
{
    if (!c || !dst || t_own || !Wanted() || IsImmediate(c))
        return;
    Track* t = TrackOf(c, true);
    if (!t)
        return;
    // Into a texture: written in this list, as a bind is (buffers aren't TAA inputs -- they'd only fill the set).
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    dst->GetType(&dim);
    if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D)
        Insert(t, dst);
    // After a TAA draw in this list: a copy into its inputs (DLSS after the list would read them changed) or out of its output
    // (the copy keeps the game's TAA image) counts as work after it -- the list can't be the evaluated-after-it case.
    for (int i = 0; i < t->pending; ++i)
    {
        Record* r = t->rec[i];
        if (dst == r->res[0] || dst == r->res[1] || dst == r->res[2] || (src && src == r->rt0Res))
            ++r->touched;
    }
}

void OnFinish(ID3D11DeviceContext* c, BOOL restore, ID3D11CommandList* list)
{
    if (!c || t_own)
        return;
    if ((!Wanted() && g_pendingTotal.load(std::memory_order_relaxed) == 0) || g_tracksMade.load(std::memory_order_relaxed) == 0 || IsImmediate(c))
        return;
    Track* t = TrackOf(c, false); // (a stale epoch drops its records inside)
    if (!t)
        return;
    Guard guard;
    const bool wanted = Wanted();
    for (int i = 0; i < t->pending; ++i)
    {
        Record* r = t->rec[i];
        t->rec[i] = nullptr;
        g_pendingTotal.fetch_sub(1, std::memory_order_relaxed);
        r->after = t->work - r->workAt + r->touched;
        r->kase = r->copied ? 2 : r->after == 0 ? 1 : 3;
        NoteCase(r, t);
        if (r->kase == 3 || !list || !wanted)
            delete r;
        else
            Attach(list, r);
    }
    t->pending = 0;
    Restart(t, wanted); // (the next list starts now: every bind from here is seen -- while DLSS is wanted, else nothing is)
    // (2026-12-18 review) RestoreDeferredContextState TRUE: the context keeps its state into the next list, so what is still
    // bound there is written by that list without a bind of its own (SeedBound).
    if (restore && wanted)
        SeedBound(c, t);
}

void OnClearState(ID3D11DeviceContext* c)
{
    // A ClearState on a deferred context doesn't end its list (FinishCommandList does): only noted for the layout log when it
    // comes after a TAA draw in the list.
    if (!c || t_own || g_pendingTotal.load(std::memory_order_relaxed) == 0 || IsImmediate(c))
        return;
    if (Track* t = TrackOf(c, false))
        if (t->pending)
            t->cleared = true;
}

void BeforeExecute(ID3D11DeviceContext* imm, ID3D11CommandList* list)
{
    if (!imm || !list || t_own || g_tableUsed.load(std::memory_order_relaxed) == 0)
        return;
    Record* recs[kPerList] = {};
    const int n = Take(list, recs);
    if (!n)
        return;
    Guard guard;
    if (t_afterN)
    {
        // (an AfterExecute missed: its records' gates closed, let go)
        for (int i = 0; i < t_afterN; ++i)
        {
            if (t_after[i]->kase == 2)
                SetGate(imm, t_after[i]->out.cb, t_after[i]->taa, false);
            delete t_after[i];
        }
        t_afterN = 0;
    }
    t_afterList = list;
    for (int i = 0; i < n; ++i)
    {
        Record* r = recs[i];
        if (r->kase == 2)
        {
            // Its inputs are in place now: evaluated before the list; the list's copy draw puts it in -- or, the gate closed,
            // leaves the TAA's image.
            const bool ok = Wanted() && Evaluate(imm, r, false);
            SetGate(imm, r->out.cb, r->taa, ok);
        }
        if ((r->kase == 1 || r->kase == 2) && t_afterN < kPerList)
            t_after[t_afterN++] = r;
        else
            delete r;
    }
}

void AfterExecute(ID3D11DeviceContext* imm, ID3D11CommandList* list)
{
    if (!imm || t_own || !t_afterN)
        return;
    Guard guard;
    const bool same = list == t_afterList;
    for (int i = 0; i < t_afterN; ++i)
    {
        Record* r = t_after[i];
        if (r->kase == 2)
            SetGate(imm, r->out.cb, r->taa, false); // (closed again: a later run of the list without us copies nothing)
        else if (r->kase == 1 && same && Wanted())
            Evaluate(imm, r, true); // (its TAA draw was the list's last: evaluated now, copied into its output)
        delete r;
        t_after[i] = nullptr;
    }
    t_afterN = 0;
    t_afterList = nullptr;
}

void OnPresent(IDXGISwapChain* sc)
{
    const int mode = Mode();
    const unsigned present = g_present.fetch_add(1, std::memory_order_relaxed) + 1;
    const bool failed = g_failed.load();
    static unsigned long long nextLog = 0;
    const unsigned long long now = GetTickCount64();
    const bool logNow = now >= nextLog;
    if (logNow)
        nextLog = now + 10000;
    // The note at once when the mode changes (else every 10 s with the log).
    static int noteMode = -1;
    const bool modeChanged = mode != noteMode;
    noteMode = mode;
    // Off (or failed) and nothing left over: the note only.
    if ((mode == 0 || failed) && !g_ngx.ready && LeverIdle() && !g_wasWanted && g_tableUsed.load(std::memory_order_relaxed) == 0 &&
        g_pendingTotal.load(std::memory_order_relaxed) == 0)
    {
        if (logNow || modeChanged)
            WriteNote(mode, false, 0, 0, 0, 0, false, 1.0f, "");
        return;
    }
    // The two-view pair's views (2026-12-18, DLSS IN AER): two-view runs go by these, AER runs by their own eye. (Flat frames --
    // menus, title, loading -- no longer get DLSS: the camera system's main view was slot 0 there, and each menu remade eye 0's
    // feature at the flat size and back.)
    // (2026-12-18 review) Stored only at a Present with two-view live, 0 at every other (AER, flat, a teardown), as before AER.
    // AfterTaaDraw's liveness test is the LATEST frame update's, not the run's own frame: a flat frame's run (or an AER ->
    // two-view switch's teardown frame, rendered with the restored projection) recorded after the next frame update had set
    // two-view up would pass it and, with the pair kept from before, be taken as eye 0 -- a menu's last 3840x2160 run remaking
    // eye 0's feature at the flat size and again at the eye's (two creates of ~40 ms), or the teardown frame becoming eye 0's
    // history. With the pair cleared at those Presents such a run finds no view ("other views") and keeps the game's TAA; the
    // first two-view frame's runs come after the Present that stores the pair (the frame update -> Present lag of one), and a
    // run before it would only have been reset anyway. (AER runs prove their frame by the pose copy: taa.cpp EyeOfFrame.)
    float frustum[4];
    bool aer = false;
    const bool stereoLive = stereo::ViewFrustum(0, frustum, &aer);
    uintptr_t mainView = 0, secondView = 0;
    const bool twoView = stereoLive && !aer && stereo::Views(&mainView, &secondView);
    const bool aerLive = stereoLive && aer;
    if (!twoView)
        mainView = secondView = 0; // (Views fills the main view even when the second is missing)
    g_mainView.store(mainView);
    g_secondView.store(secondView);
    // Wanted()'s changes: lists being recorded across one saw only part of their binds.
    const bool wanted = Wanted();
    if (wanted != g_wasWanted)
    {
        g_epoch.fetch_add(1);
        g_wasWanted = wanted;
    }
    if (!g_immCtx.load())
    {
        ID3D11Device* dev = nullptr;
        if (SUCCEEDED(sc->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&dev))) && dev)
        {
            ID3D11DeviceContext* imm = nullptr;
            dev->GetImmediateContext(&imm);
            if (imm)
            {
                g_immCtx.store(imm); // (compared only)
                imm->Release();
            }
            dev->Release();
        }
    }
    // NGX: started for a DLSS mode, shut down when it goes back to Off (or a failure).
    if (mode != 0 && !failed && !g_ngx.ready)
        InitNgx(sc);
    else if ((mode == 0 || failed) && g_ngx.ready)
    {
        Guard guard;
        std::lock_guard<std::mutex> lock(g_ngxMutex);
        ShutdownLocked(mode == 0 ? "DLSS set to off" : "a failure");
    }
    // DLSS proper's render scale (two-view or AER stereo gameplay), and c as the game rendered with.
    LeverFrame(mode, twoView ? 0 : aerLive ? 1 : -1, present);
    float c = 1.0f;
    if (game::Read(game::HostAddr(kDynResScale), &c) && c > 0.0f && c <= 2.0f)
    {
        g_lever.cMin = std::fmin(g_lever.cMin, c);
        g_lever.cMax = std::fmax(g_lever.cMax, c);
    }
    Expire(present);
    if (!logNow)
    {
        if (modeChanged)
            WriteNote(mode, g_ngx.ready, 0, 0, 0, 0, false, 1.0f, "");
        return;
    }
    // ---- the 10 s log and the note ----
    long long ev[kSlots] = {}, cs[kSlots][4] = {}, fl[kSlots] = {}, rs[kSlots] = {}, mk[kSlots] = {}, rw[kSlots][4] = {};
    for (int k = 0; k < kSlots; ++k)
    {
        ev[k] = g_stats[k].evaluates.exchange(0);
        for (int i = 0; i < 4; ++i)
        {
            cs[k][i] = g_stats[k].cases[i].exchange(0);
            rw[k][i] = g_stats[k].resetWhy[i].exchange(0);
        }
        fl[k] = g_stats[k].failed.exchange(0);
        rs[k] = g_stats[k].resets.exchange(0);
        mk[k] = g_stats[k].made.exchange(0);
    }
    const long long other = g_otherView.exchange(0), noConst = g_noConstants.exchange(0), hdr = g_hdr.exchange(0), badSize = g_badSize.exchange(0),
                    noBind = g_noBindings.exchange(0), notPlain = g_notPlain.exchange(0), notReady = g_notReady.exchange(0),
                    dropped = g_dropped.exchange(0), expired = g_expired.exchange(0), noClip = g_noClipZ.exchange(0), noOut = g_noOut.exchange(0),
                    fromTaa = g_jitterFromTaa.exchange(0), outOfRange = g_outOfRange.exchange(0);
    // (2026-12-18, DLSS IN AER) Where DLSS ran in the window (by the evaluates' own mode), the runs flat frames / unrecognised AER
    // eyes left to the game's TAA, the switches, and each eye's jitter spread as DLSS got it.
    const long long evTwo = g_evalKind[0].exchange(0), evAer = g_evalKind[1].exchange(0), flat = g_flatRuns.exchange(0),
                    noEye = g_aerNoEye.exchange(0), switches = g_switches.exchange(0);
    JitterSpread jit[kSlots];
    {
        std::lock_guard<std::mutex> lock(g_ngxMutex);
        for (int k = 0; k < kSlots; ++k)
        {
            jit[k] = g_jit[k];
            g_jit[k].n = g_jit[k].same = 0;
        }
    }
    const char* where = evTwo && evAer ? "two-view and AER (switched)" : evAer ? "AER" : evTwo ? "two-view" : aerLive ? "AER (no evaluates)"
                        : twoView ? "two-view (no evaluates)" : "no stereo (flat frames keep the game's TAA)";
    const char* noteWhere = evTwo && evAer ? " (two-view, AER)" : evAer ? " (AER)" : evTwo ? " (two-view)" : "";
    static const char* const kSign[4] = {"negated", "as the game's", "X negated", "Y negated"};
    const int sign = settings::kDlssJitterSign >= 0 && settings::kDlssJitterSign <= 3 ? settings::kDlssJitterSign : 0;
    // (2026-12-18 review) Each eye's jitter checked (JitterProblem): the worst of the two -- 1 none, 2 one-sided -- for the 10 s
    // line's hint and the note. Read only: the jitter rows are the user's.
    int jp[kSlots] = {};
    for (int k = 0; k < kSlots; ++k)
        jp[k] = JitterProblem(jit[k]);
    const int jworst = (jp[0] == 1 || jp[1] == 1) ? 1 : (jp[0] == 2 || jp[1] == 2) ? 2 : 0;
    // The note's warning (short): "AER: TAA ignores motion vectors" first (DLSS's motion the camera's only -- the hands and gun
    // ghost), then the jitter.
    const char* noteWarn = nullptr;
    if (evAer && settings::kAerTaaNoMotion)
        noteWarn = "camera motion only: 'AER: TAA ignores motion vectors' on";
    else if (jworst == 1)
        noteWarn = !evAer && settings::kTwoViewJitter == 2 ? "no jitter: 'TAA jitter (two views)' is Off" : "no jitter (an eye's offset never moves)";
    else if (jworst == 2)
        noteWarn = evAer ? "half-pixel jitter per eye: 'AER: jitter pattern' 7/8" : "half-pixel jitter per eye";
    if (mode != 0 || ev[0] || ev[1] || cs[0][3] || cs[1][3])
    {
        char eyes[2][560];
        for (int k = 0; k < kSlots; ++k)
        {
            char jt[240];
            if (jit[k].n)
            {
                const bool xOne = jit[k].minX >= 0.0f || jit[k].maxX <= 0.0f, yOne = jit[k].minY >= 0.0f || jit[k].maxY <= 0.0f;
                snprintf(jt, sizeof(jt), "jitter x %.3f .. %.3f, y %.3f .. %.3f px (%lld of %lld the same as the eye's previous)%s%s", jit[k].minX,
                         jit[k].maxX, jit[k].minY, jit[k].maxY, jit[k].same, jit[k].n,
                         jp[k] == 1 ? " -- NOT MOVING: no sub-pixel detail for DLSS" : jp[k] == 2 ? " -- kept on one side of 0 on " : "",
                         jp[k] == 2 ? (xOne && yOne ? "x and y (half of each pixel never sampled)" : xOne ? "x (half of each pixel never sampled)"
                                                                                            : "y (half of each pixel never sampled)")
                                    : "");
            }
            else
                snprintf(jt, sizeof(jt), "no jitter (no evaluates)");
            snprintf(eyes[k], sizeof(eyes[k]),
                     "eye %d: %lld evaluates (TAA lists: immediate %lld, evaluated after %lld, before %lld, not usable %lld), %lld failed, %lld resets (new "
                     "feature / switch %lld, the TAA's %lld, a gap %lld, AER without its own previous frame %lld), %lld features made, render %ux%u -> %ux%u, %s",
                     k, ev[k], cs[k][0], cs[k][1], cs[k][2], cs[k][3], fl[k], rs[k], rw[k][0], rw[k][1], rw[k][2], rw[k][3], mk[k], g_stats[k].lowW.load(),
                     g_stats[k].lowH.load(), g_stats[k].fullW.load(), g_stats[k].fullH.load(), jt);
        }
        // AER: which motion the evaluates got (the settings read, never written): "AER: TAA ignores motion vectors" sets cb5's
        // MaxViewDepthParams.x = 0 before DLSS copies it, so MotionCS takes every pixel as sky -- the camera's motion only;
        // "AER: motion vectors per eye" makes t14 same-eye; neither: t14 is against the OTHER eye's previous frame.
        char motion[200] = "";
        if (evAer || aerLive)
        {
            const int mvRow = settings::kAerMotionPerEye;
            if (settings::kAerTaaNoMotion)
                snprintf(motion, sizeof(motion), " | AER motion: the camera's only ('AER: TAA ignores motion vectors' on%s)",
                         mvRow ? "; 'motion vectors per eye' hidden by it" : "");
            else if (mvRow)
                snprintf(motion, sizeof(motion), " | AER motion: the objects' vectors per eye ('AER: motion vectors per eye' = %s%s); objects' own motion stretched x2 in %lld runs",
                         mvRow >= 0 && mvRow <= 2 ? settings::kAerMotionPerEyeNames[mvRow] : "?",
                         settings::kTaaPerEyeHistory ? "" : "; it needs 'TAA history per eye', which is off", g_stretchRuns.exchange(0));
            else
                snprintf(motion, sizeof(motion), " | AER motion: the objects' vectors against the OTHER eye's previous frame (neither AER motion row on)");
        }
        // (2026-12-18 review) The jitter check's hint: which row decides it (nothing is changed for DLSS).
        char jhint[240] = "";
        if (jworst == 1)
            snprintf(jhint, sizeof(jhint), " | jitter: an eye's jitter doesn't move, DLSS can't rebuild sub-pixel detail (%s)",
                     evAer ? "AER: the pattern gives the eye one offset -- 'AER: jitter pattern' 7 or 8 splits the samples evenly"
                     : settings::kTwoViewJitter == 2 ? "'TAA jitter (two views)' is Off" : "the game's jitter off?");
        else if (jworst == 2)
            snprintf(jhint, sizeof(jhint), " | jitter: an eye's jitter stays on one side of 0 (%s)",
                     evAer ? "AER: each eye gets every other index of the pattern -- 'AER: jitter pattern' 7 or 8 splits the samples evenly"
                           : "two-view: the eye's pattern");
        BPVR_LOG("DLSS (10 s): %s in %s, preset %s, jitter %s (%lld runs took the TAA's SubPixelJitter); %s; %s | runs not used: flat frames %lld, AER eye "
                 "not recognised %lld, other views %lld, without this run's TAA constants %lld, HDR output %lld, odd sizes %lld, bindings missing %lld, inputs "
                 "not plain 2D %lld, NGX not ready %lld, no depth conversion %lld, no output texture %lld, render size outside DLSS's range %lld, dropped %lld, "
                 "lists never executed %lld | evaluates two-view %lld, AER %lld; two-view <-> AER switches %lld%s%s",
                 ModeName(mode), where, PresetName(Preset()), kSign[sign], fromTaa, eyes[0], eyes[1], flat, noEye, other, noConst, hdr, badSize, noBind,
                 notPlain, notReady, noClip, noOut, outOfRange, dropped, expired, evTwo, evAer, switches, motion, jhint);
        if (cs[0][3] || cs[1][3])
        {
            const int w = g_layoutWritten.load();
            BPVR_LOG("DLSS (10 s): last unusable TAA list (eye %d): %lld game draws / dispatches / copies after its TAA draw; its inputs made in it: colour %s, "
                     "motion %s, depth %s%s",
                     g_layoutSlot.load(), g_layoutAfter.load(), (w & 1) ? "yes" : "no", (w & 2) ? "yes" : "no", (w & 4) ? "yes" : "no",
                     g_layoutCleared.load() ? "; a ClearState after the TAA draw" : "");
        }
        if (mode >= 2 || g_lever.active)
            BPVR_LOG("DLSS render scale (10 s): asked %.4f%s, got c %.4f .. %.4f (the game's camera override keeps 1.0 in cinematics)", g_lever.asked,
                     g_lever.active ? "" : " (not writing)", g_lever.cMin <= g_lever.cMax ? g_lever.cMin : 0.0f, g_lever.cMax);
    }
    const float cLow = g_lever.cMin <= g_lever.cMax ? g_lever.cMin : 1.0f; // (the window's lowest c, for the note)
    g_lever.cMin = 2.0f;
    g_lever.cMax = 0.0f;
    WriteNote(mode, g_ngx.ready, ev[0], ev[1], hdr, cs[0][3] + cs[1][3], g_lever.active, cLow, noteWhere, noteWarn);
}

float RenderScale()
{
    float c = 1.0f;
    if (!game::Read(game::HostAddr(kDynResScale), &c) || !(c > 0.05f && c <= 1.0f))
        return 1.0f;
    return c;
}

} // namespace bpvr::dlss
