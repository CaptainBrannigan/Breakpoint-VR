#include "fs.h"

#include "dlss.h"
#include "game.h" // (VULKAN HOST, 2026-12-30: game::IsVulkanHost -- synthesis off there, Wanted)
#include "log.h"
#include "perf.h"
#include "settings.h"
#include "stereo.h"
#include "taa.h"
#include "vr_runtime.h"

#include "../vr/bp_math.h"

#include <d3d11_1.h>
#include <dxgi.h>

#include "shaders/fs_alpha_cs.h"          // g_fsAlphaCs (fxc /Fh, see shaders/build_fs.cmd; after the Windows types)
#include "shaders/fs_capture_cs.h"        // g_fsCaptureCs
#include "shaders/fs_capture_packed_cs.h" // g_fsCapturePackedCs
#include "shaders/fs_synth_cs.h"          // g_fsSynthCs
#include "shaders/fs_unpack_cs.h"         // g_fsUnpackCs

#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>

// FRAME SYNTHESIS (2026-12-19; settings::kFrameSynthesis, off by default; user: "So motion smoothing doesn't say disabled, it says
// not supported. So I would first see if we can support motion smoothing for steamvr, and if not then go ahead and create frame
// synthesis"; the design with its readers ms-code / fs-map, and the build spec fs\spec.md -- M0 measurement + M1 camera warp only).
// Why this shape (the facts it rests on):
//  - Steam Link's vrlink driver runs in driver direct mode and reports Motion Smoothing "not supported": SteamVR only passes the
//    flags to the driver, and no app call changes that. The worker (vr_runtime.cpp) re-submits the image it holds on every
//    headset frame with that image's own render pose, so SteamVR never sees a late frame -- and the headset sees a game-rate image.
//  - Every view is B * H: H the raw headset rotation (submitted with the frame, so SteamVR / the headset already correct it), B the
//    game's own part -- the stick yaw, the seat, the head bone's animation -- recovered per frame record as R(eye 1's camera) *
//    conj(H) (stereo.cpp's g_handBasisB identity). So a frame for a headset frame without a new image is the held image moved by
//    the GAME's camera motion only: B's angular velocity and the eyes' centre's velocity from the last two images' records,
//    extrapolated by the time since the image was first shown, and submitted with the image's own pose.
//  - Depth: the game's TAA draw (taa.cpp's Hook3 run, recorded on a worker's deferred context) has t14 (motion, 0 where nothing
//    wrote velocity) and t15 (LINEAR view depth in metres: dlss.cpp ClipZDecides only accepts the conversion when 1 m and 1 km
//    fall inside 0..1). Right after that draw a compute pass of ours (recorded on the same context, every state put back) writes
//    the eye's half-res NEAREST depth, negative where a pixel wrote velocity, into a capture texture on the game device; Present
//    copies it into the slot's aux texture (keyed mutex, the colour slot's keys exactly; vr_runtime.cpp) with the image.
//  - Held, not warped (M1): the player's own gun / hands / body (velocity-writing pixels nearer than FsRigDepthM -- they move
//    with the camera under stick turn and walking, so their screen place is exact), the HUD (the back buffer's alpha: M0's
//    hypothesis, checked by the one-shot alpha line) and the optic's window (scopeview's disc, projected per eye).
// How:
//  - RECORD (any game recording thread): NoteTaaConstants keeps the run's 192 TAA bytes thread-locally (the sizes); AfterTaaDraw
//    records FsCaptureCS for the run's eye (AER: the run's own eye as Hook3 took it; two-view: the run's view, from the pair stored
//    at the last two-view Present).
//  - PRESENT (the game's immediate context): the views, the back buffer's size, the capture texture (made / remade), the shared
//    R32_FLOAT test texture (M0: whether the worker device can open one with a keyed mutex -- else the aux is R8G8B8A8 bit-cast).
//  - WORKER (its own device): a pass without a new image -> FsSynthCS into one of two output textures, submitted in place of the
//    held image (vr_runtime.cpp SubmitHeld(image)). Skipped (the held image, as before) on flat / scene / recenter / gap / vehicle
//    change / too fast / no inputs / GPU busy. GPU time per synthesis by timestamp queries, never waited on.
// Off (the default): nothing is captured, copied or dispatched -- except M0's two one-shots per connection (the share test, and
// the back-buffer alpha count once, 20 s into stereo). How verified: build only -- untested in game.
// Review fixes (2026-12-19, before any test): (1) the translation searches the target ray near to far (fs.hlsl Translate) instead
// of 3 fixed-point steps from the far end, which kept near silhouettes at the background's parallax and never found a world
// disocclusion; (2) a capture counts only for the frame it was recorded in (CaptureForPublish; was "within 250 ms", which let
// one eye's older depth go out with a new colour); (3) seated in a vehicle or in Third Person every moving pixel is held
// (stamp flags kFsFlagVehicle / kFsFlagThirdPerson), and FsRigDepthM's default is 1.8 m (the own feet when looking down).

namespace bpvr::fs {
namespace {

template <typename T>
void SafeRelease(T*& p)
{
    if (p)
        p->Release();
    p = nullptr;
}

// ---- constants ----
constexpr int kTaaFloats = 48;
constexpr unsigned kTaaBytes = 192;
constexpr int kFullRes = 20, kLowRes = 24;       // cb_g_TemporalAA_Constants floats (dlss.cpp's indices): FullResSize, LowResSize
constexpr int kOutputs = 2;                      // ping-pong outputs (raise to 3 if SteamVR is seen reading one late: tearing)
constexpr int kQuerySets = 4;                    // timestamp ring (disjoint + 2 timestamps each)
constexpr int kSrvCache = 8;                     // views on the slot textures: 3 colour + 3 aux per generation
constexpr int kCounters = 8;                     // FsSynthCS outcomes (fs.hlsl)
constexpr int kAlphaUints = 76;                  // FsAlphaStatsCS's buffer (fs.hlsl)
constexpr float kFar = 1.0e4f;                   // the depth of "no data" (the sky) and of a held rig texel
constexpr float kExactPx = 0.1f;                 // under this the source pixel is copied exactly
constexpr double kMaxTurnDeg = 720.0;            // "too fast": a cut or a snap, not a turn
constexpr double kMaxSpeed = 20.0;               // m/s
constexpr double kMinInterval = 0.002, kMaxInterval = 0.1; // s between the two images' records ("gap" outside)
constexpr double kMaxTau = 0.15;                 // s: the most an eye is pushed ahead (normal views)
constexpr double kFreezeCycle = 1.0;             // s: "Freeze on one image" takes a new image this often
constexpr double kAlphaDelay = 20.0;             // s into the connection's stereo before M0's alpha count
constexpr double kAlphaWait = 2.0;               // s the alpha read-back is waited for (polled, never blocking)
constexpr double kPi = 3.14159265358979323846;

double QpcFreq()
{
    static const double f = [] {
        LARGE_INTEGER q;
        QueryPerformanceFrequency(&q);
        return static_cast<double>(q.QuadPart);
    }();
    return f;
}
double Seconds(long long ticks) { return static_cast<double>(ticks) / QpcFreq(); }
double Clamp(double v, double lo, double hi) { return v < lo ? lo : v > hi ? hi : v; }

// The dashboard note (settings::gFsNote, read by the dashboard's thread): written only when it changes.
void SetNote(const char* fmt, ...)
{
    char buf[sizeof(settings::gFsNote)];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (strcmp(buf, settings::gFsNote) != 0)
        memcpy(settings::gFsNote, buf, sizeof(buf));
}

// ---- failure (any thread) ----
std::atomic<bool> g_failed{false};
std::atomic<bool> g_failClaimed{false};
char g_failWhy[80] = ""; // written once, before g_failed is set

void NoteOff()
{
    if (g_failed.load())
        SetNote("OFF: %s", g_failWhy);
    else if (settings::kFrameSynthesis != 0 && game::IsVulkanHost())
        SetNote("not in the Vulkan build yet (needs the Vulkan depth capture)"); // (VULKAN HOST, 2026-12-30: Wanted)
    else
        SetNote("off");
}

// ---- shared between the threads (atomics only) ----
std::atomic<int> g_auxFormat{0};           // 0 undecided, 1 R32_FLOAT, 2 R8G8B8A8_UNORM (the float's bytes)
std::atomic<HANDLE> g_testHandle{nullptr}; // the shared R32_FLOAT test texture (game device), legacy handle
std::atomic<unsigned> g_bbW{0}, g_bbH{0};  // the back buffer at the last Present
std::atomic<uintptr_t> g_mainView{0}, g_secondView{0}; // the two-view pair at the last two-view Present (0 otherwise)
std::atomic<unsigned long long> g_lastWorkerTick{0};   // GetTickCount64 of the worker's last pass (the note's owner while it runs)

DXGI_FORMAT AuxFormatOf(int f) { return f == 1 ? DXGI_FORMAT_R32_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM; }

// The aux layout for a bbW x bbH back buffer: EW2 texels per eye row, AW = 2 * EW2, AH rows.
void AuxSize(unsigned bbW, unsigned bbH, unsigned* ew2, unsigned* aw, unsigned* ah)
{
    const unsigned halfW = bbW / 2;
    *ew2 = (halfW + 1) / 2;
    *aw = 2 * *ew2;
    *ah = (bbH + 1) / 2;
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

// ======================================================================================================================
// ---- GAME side: the capture texture (Present thread makes it; record threads copy + AddRef it under g_capMutex) ----
struct CaptureCb
{
    uint32_t dst[4]; // x eye * EW2, y EW2, z AH, w eye
    uint32_t src[4]; // x the end column (halfW), y H, z k = H - FullRes.y, w the first column (0; 2026-12-20, COLUMN TRIM)
    float low[4];    // x LowRes.x / FullRes.x, y LowRes.y / FullRes.y, z LowRes.x, w LowRes.y
};
static_assert(sizeof(CaptureCb) == 48, "FsCapture (fs.hlsl)");

struct Capture
{
    ID3D11Device* device = nullptr; // compared only
    ID3D11Texture2D* tex = nullptr; // AW x AH, the aux format, UAV + SRV
    ID3D11UnorderedAccessView* uav = nullptr;
    ID3D11ComputeShader* cs = nullptr; // FsCaptureCS / FsCapturePackedCS by the format
    ID3D11Buffer* cb = nullptr;        // CaptureCb, DEFAULT (UpdateSubresource, whole: legal on a deferred context)
    unsigned bbW = 0, bbH = 0;
    int format = 0;
    int gen = 0; // a capture tick counts only with the gen it was recorded with
};
std::mutex g_capMutex;
Capture g_cap;     // under g_capMutex (written by the Present thread only)
int g_capGenNext = 0; // Present thread, under g_capMutex
// Which frame each eye's capture belongs to (2026-12-19 review: was "both eyes recorded within 250 ms" -- an eye whose capture
// was skipped on a frame then went out with its previous frame's depth and rig mask, marked valid: during a turn tens of pixels
// off its colour, so the gun's edge warped as world and the world beside it held). Now per frame: the record threads count each
// eye's captures; every Present (OnPresent, first in PublishEyes) takes the counts, so a capture belongs to the frame whose
// Present follows it. CaptureForPublish wants two-view: both eyes in this frame; AER (published at the pair's right frame):
// the right eye in this frame and the left eye in the frame before, which was the pair's left frame.
std::atomic<unsigned long long> g_capSeq[2] = {}; // per eye: captures recorded so far (record threads, +1 each)
std::atomic<int> g_capTickGen[2] = {};            // per eye: the capture objects' gen its last capture went into
unsigned long long g_capSeqSeen[2] = {};          // Present thread: g_capSeq at the last Present
bool g_capThisFrame[2] = {}, g_capPrevFrame[2] = {}; // Present thread: captured in this frame / in the one before
int g_frameEye = -2, g_prevFrameEye = -2;          // Present thread: this frame's / the one before's eye (AER 0 / 1, two-view -1, flat -2)
// The 10 s capture line (C5)
std::atomic<long long> g_capCount[2] = {};
std::atomic<long long> g_skFlat{0}, g_skNoEye{0}, g_skNoConstants{0}, g_skSize{0}, g_skNoBindings{0}, g_skNoTexture{0};
std::atomic<bool> g_firstCapLogged{false};
unsigned long long g_nextCapLog = 0; // Present thread

// The shared R32_FLOAT test texture (M0; Present thread)
ID3D11Device* g_testDevice = nullptr; // compared only
ID3D11Texture2D* g_testTex = nullptr;

// ---- thread-local TAA constants (aerconst.cpp's upload hook, on the recording thread) ----
thread_local float t_taa[kTaaFloats];
thread_local unsigned long long t_taaSeq = 0; // the TAA run they were written in (taa::RunJitter::seq), 0 = none

// Under g_capMutex.
void ReleaseCaptureLocked()
{
    SafeRelease(g_cap.tex);
    SafeRelease(g_cap.uav);
    SafeRelease(g_cap.cs);
    SafeRelease(g_cap.cb);
    g_cap.device = nullptr;
    g_cap.bbW = g_cap.bbH = 0;
    g_cap.format = 0;
    g_cap.gen = ++g_capGenNext; // (ticks recorded into the old objects no longer count)
}

// Present thread: the capture objects for this device / back buffer / format (C3). A failure turns synthesis off for the session.
void EnsureCapture(ID3D11Device* device, unsigned bbW, unsigned bbH, int format)
{
    std::lock_guard<std::mutex> lock(g_capMutex);
    if (g_cap.tex && g_cap.device == device && g_cap.bbW == bbW && g_cap.bbH == bbH && g_cap.format == format)
        return;
    ReleaseCaptureLocked();
    unsigned ew2 = 0, aw = 0, ah = 0;
    AuxSize(bbW, bbH, &ew2, &aw, &ah);
    D3D11_TEXTURE2D_DESC d{};
    d.Width = aw;
    d.Height = ah;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = AuxFormatOf(format);
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    D3D11_BUFFER_DESC b{};
    b.ByteWidth = sizeof(CaptureCb);
    b.Usage = D3D11_USAGE_DEFAULT;
    b.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    const bool ok = SUCCEEDED(device->CreateTexture2D(&d, nullptr, &g_cap.tex)) &&
                    SUCCEEDED(device->CreateUnorderedAccessView(g_cap.tex, nullptr, &g_cap.uav)) &&
                    (format == 1 ? SUCCEEDED(device->CreateComputeShader(g_fsCaptureCs, sizeof(g_fsCaptureCs), nullptr, &g_cap.cs))
                                 : SUCCEEDED(device->CreateComputeShader(g_fsCapturePackedCs, sizeof(g_fsCapturePackedCs), nullptr, &g_cap.cs))) &&
                    SUCCEEDED(device->CreateBuffer(&b, nullptr, &g_cap.cb));
    BPVR_LOG("frame synthesis: capture texture %ux%u format %d %s on the game device", aw, ah, static_cast<int>(d.Format), ok ? "made" : "FAILED");
    if (!ok)
    {
        ReleaseCaptureLocked();
        Disable("the depth capture texture could not be made on the game device");
        return;
    }
    g_cap.device = device;
    g_cap.bbW = bbW;
    g_cap.bbH = bbH;
    g_cap.format = format;
    g_cap.gen = ++g_capGenNext;
}

// Present thread, once per game device (M0, whatever the setting): a 64x64 R32_FLOAT keyed-mutex texture shared the legacy way,
// for the worker's open test (C1). Its failure decides the bit-cast format at once.
void MakeTestTexture(ID3D11Device* device)
{
    if (g_testDevice == device)
        return;
    SafeRelease(g_testTex);
    g_testHandle.store(nullptr);
    g_testDevice = device;
    D3D11_TEXTURE2D_DESC d{};
    d.Width = d.Height = 64;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R32_FLOAT;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    d.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
    HRESULT hr = device->CreateTexture2D(&d, nullptr, &g_testTex);
    HANDLE h = nullptr;
    if (SUCCEEDED(hr))
    {
        IDXGIResource* r = nullptr;
        hr = g_testTex->QueryInterface(__uuidof(IDXGIResource), reinterpret_cast<void**>(&r));
        if (SUCCEEDED(hr) && r)
        {
            hr = r->GetSharedHandle(&h);
            r->Release();
        }
    }
    if (SUCCEEDED(hr) && h)
    {
        g_testHandle.store(h);
        BPVR_LOG("frame synthesis: shared R32_FLOAT test texture made on the game device (keyed mutex)");
    }
    else
    {
        if (SUCCEEDED(hr))
            hr = E_FAIL;
        SafeRelease(g_testTex);
        g_auxFormat.store(2);
        BPVR_LOG("frame synthesis: shared R32_FLOAT test texture FAILED on the game device: hr=0x%08lX -- the depth goes bit-cast into R8G8B8A8",
                 static_cast<unsigned long>(hr));
    }
}

// The record-time compute state our capture changes (taken before it, put back after it).
struct CsState
{
    ID3D11ComputeShader* cs = nullptr;
    ID3D11ClassInstance* ci[8] = {};
    UINT ciN = 8;
    ID3D11ShaderResourceView* srv[2] = {};
    ID3D11UnorderedAccessView* uav = nullptr;
    ID3D11Buffer* cb = nullptr;
    UINT cbFirst = 0, cbNum = 0; // (an 11.1 ranged bind of b0, put back as it was -- dlss.cpp DrawState's rule)

    void Take(ID3D11DeviceContext* c)
    {
        c->CSGetShader(&cs, ci, &ciN);
        if (ciN > 8)
            ciN = 8;
        c->CSGetShaderResources(0, 2, srv);
        c->CSGetUnorderedAccessViews(0, 1, &uav);
        ID3D11DeviceContext1* c1 = nullptr;
        if (SUCCEEDED(c->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&c1))) && c1)
        {
            c1->CSGetConstantBuffers1(0, 1, &cb, &cbFirst, &cbNum);
            c1->Release();
        }
        else
            c->CSGetConstantBuffers(0, 1, &cb);
    }

    void GiveBack(ID3D11DeviceContext* c)
    {
        const UINT keep = static_cast<UINT>(-1); // (the UAV's hidden counter left as it is)
        c->CSSetUnorderedAccessViews(0, 1, &uav, &keep);
        c->CSSetShaderResources(0, 2, srv);
        c->CSSetShader(cs, ciN ? ci : nullptr, ciN);
        ID3D11DeviceContext1* c1 = nullptr;
        if (cb && cbFirst != 0 && SUCCEEDED(c->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&c1))) && c1)
        {
            c1->CSSetConstantBuffers1(0, 1, &cb, &cbFirst, &cbNum);
            c1->Release();
        }
        else
            c->CSSetConstantBuffers(0, 1, &cb);
        IUnknown* refs[] = {cs, srv[0], srv[1], uav, cb};
        for (IUnknown* r : refs)
            if (r)
                r->Release();
        for (UINT i = 0; i < ciN; ++i)
            if (ci[i])
                ci[i]->Release();
    }
};

// ======================================================================================================================
// ---- WORKER side (the worker thread only; its own device) ----
struct SynthCb
{
    uint32_t sizeI[4];    // x W, y H, z halfW, w EW2
    uint32_t flags[4];    // x HUD mask on, y debug view, z count the pixels, w AH
    float params[4];      // x FsRigDepthM, y exact-copy px, z ahead fraction (tint), w FAR
    float tan[2][4];      // hl, hr, vb, vt
    float rows[2][4];     // x k, y warp this eye, z translation on
    float m0[2][4];
    float m1[2][4];
    float m2[2][4];
    float dp[2][4];
    float scopeC[2][4];   // xy centre (eye uv), z on, w |st|^2 limit
    float scopeInv[2][4];
    float cols[2][4];     // (2026-12-20, COLUMN TRIM) x the first column the eye's view renders, y the end column (0, halfW = all)
};
static_assert(sizeof(SynthCb) == 336, "FsSynth (fs.hlsl)");
struct UnpackCb
{
    uint32_t size[4]; // x AW, y AH
};
static_assert(sizeof(UnpackCb) == 16, "FsUnpack (fs.hlsl)");
struct AlphaCb
{
    uint32_t size[4]; // x halfW, y H, z k, w stride
    float box[2][4];  // per eye: u0, v0, u1, v1
};
static_assert(sizeof(AlphaCb) == 48, "FsAlpha (fs.hlsl)");

// Skip reasons (3.8), in the order they are tested; the log's words.
enum Reason
{
    kFlat,
    kScene,
    kRecenter,
    kGap,
    kVehicleChange,
    kTooFast,
    kNoInputs,
    kGpuBusy,
    kReasons
};

struct TimeSet
{
    ID3D11Query* disjoint = nullptr;
    ID3D11Query* begin = nullptr;
    ID3D11Query* end = nullptr;
    bool pending = false;
};
struct SrvEntry
{
    ID3D11Texture2D* tex = nullptr; // compared only (the view references it)
    int gen = -1;
    ID3D11ShaderResourceView* srv = nullptr;
};
// A held image's record: its stamp (a copy) and sequence.
struct Record
{
    bool have = false;
    uint64_t seq = 0;
    vr::FrameStamp st;
};
// The game camera's motion between the last two records (3.2): world-frame angular velocity (axis, rate) and the eyes' centre's
// velocity; interval = the time between the two images' positions.
struct Motion
{
    bool valid = false;
    Vec3 axis = V3(0.0f, 0.0f, 1.0f);
    float rate = 0.0f; // rad/s
    Vec3 v;            // m/s
    double interval = 0.0;
};
struct Stats
{
    int newImages = 0, synthesized = 0, most = 0, clamped = 0;
    double aheadSum = 0.0, aheadMax = 0.0; // ms
    int skip[kReasons] = {};
    double gpuSum = 0.0, gpuMax = 0.0;
    int gpuN = 0, late = 0;
    double turnSum = 0.0, turnMax = 0.0, camSum = 0.0, camMax = 0.0;
    int motionN = 0;
    unsigned long long px[kCounters] = {};
};
struct Worker
{
    ID3D11Device* device = nullptr;     // compared only (vr_runtime.cpp owns it)
    ID3D11DeviceContext* ctx = nullptr; // its immediate context (referenced)
    int gen = -1;                       // OwnSlots::generation the cached views belong to
    // the synthesis objects (made the first time a synthesis or an unpack is needed on this device)
    bool synthTried = false, synthOk = false;
    ID3D11ComputeShader* synthCs = nullptr;
    ID3D11ComputeShader* unpackCs = nullptr;
    ID3D11Buffer* synthCb = nullptr;
    ID3D11Buffer* unpackCb = nullptr;
    ID3D11Buffer* counters = nullptr; // 8 uints, raw UAV
    ID3D11UnorderedAccessView* countersUav = nullptr;
    ID3D11Buffer* countersStaging[2] = {};
    bool countersPending[2] = {};
    long long nextCount = 0; // perf::Now() of the next counted synthesis (one a second)
    TimeSet times[kQuerySets];
    int lastTimes = -1;      // the set of the last synthesis (-1: it wasn't timed)
    bool lastUntimed = false; // the last synthesis found no free set
    bool busy = false;       // this pass: the last synthesis hasn't reached its end timestamp
    // M0's alpha count
    bool alphaTried = false, alphaOk = false;
    ID3D11ComputeShader* alphaCs = nullptr;
    ID3D11Buffer* alphaCb = nullptr;
    ID3D11Buffer* alphaBuf = nullptr;
    ID3D11UnorderedAccessView* alphaUav = nullptr;
    ID3D11Buffer* alphaStaging = nullptr;
    long long firstStereo = 0; // perf::Now() of this connection's first stereo, non-scene pass
    bool alphaDone = false, alphaPending = false, alphaAer = false;
    long long alphaIssued = 0;
    float alphaBox[4] = {};
    // the outputs
    ID3D11Texture2D* out[kOutputs] = {};
    ID3D11UnorderedAccessView* outUav[kOutputs] = {};
    UINT outW = 0, outH = 0;
    DXGI_FORMAT outFormat = DXGI_FORMAT_UNKNOWN;
    int nextOut = 0, lastOut = -1;
    uint64_t lastOutSeq = 0;
    bool lastOutFreeze = false;
    // the packed aux unpacked (R8G8B8A8 fallback only)
    ID3D11Texture2D* depth = nullptr;
    ID3D11ShaderResourceView* depthSrv = nullptr;
    ID3D11UnorderedAccessView* depthUav = nullptr;
    UINT depthW = 0, depthH = 0;
    uint64_t depthSeq = 0;
    // "Freeze on one image": the held colour / depth, record and motion at the cycle's start
    ID3D11Texture2D* frColour = nullptr;
    ID3D11ShaderResourceView* frColourSrv = nullptr;
    ID3D11Texture2D* frDepth = nullptr;
    ID3D11ShaderResourceView* frDepthSrv = nullptr;
    ID3D11UnorderedAccessView* frDepthUav = nullptr;
    UINT frW = 0, frH = 0, frAW = 0, frAH = 0;
    DXGI_FORMAT frFormat = DXGI_FORMAT_UNKNOWN;
    bool frHave = false;
    long long frStart = 0;
    Record frRec;
    Motion frMotion;
    // views on the slot textures
    SrvEntry srvs[kSrvCache];
    int srvNext = 0;
    // the records
    Record cur, prev;
    Motion motion;
    long long tFirst = 0; // perf::Now() of the pass that first had the current image
    int imageSynth = 0;   // syntheses made from the current image
    // logs
    bool firstLogged = false;
    int formatLogged = -1;
    Stats st;
    unsigned long long nextStats = 0;
};
Worker g_w;
ID3D11Device* g_shareTested = nullptr; // worker thread: the worker device the share test ran on (compared only)

void ReleaseSrvs()
{
    for (SrvEntry& s : g_w.srvs)
    {
        SafeRelease(s.srv);
        s.tex = nullptr;
        s.gen = -1;
    }
    g_w.srvNext = 0;
}

void ReleaseOutputs()
{
    Worker& w = g_w;
    for (int i = 0; i < kOutputs; ++i)
    {
        SafeRelease(w.outUav[i]);
        SafeRelease(w.out[i]);
    }
    w.outW = w.outH = 0;
    w.outFormat = DXGI_FORMAT_UNKNOWN;
    w.nextOut = 0;
    w.lastOut = -1;
    w.lastOutSeq = 0;
    w.lastOutFreeze = false;
}

void ReleaseDepth()
{
    Worker& w = g_w;
    SafeRelease(w.depthUav);
    SafeRelease(w.depthSrv);
    SafeRelease(w.depth);
    w.depthW = w.depthH = 0;
    w.depthSeq = 0;
}

void ReleaseFreeze()
{
    Worker& w = g_w;
    SafeRelease(w.frColourSrv);
    SafeRelease(w.frColour);
    SafeRelease(w.frDepthUav);
    SafeRelease(w.frDepthSrv);
    SafeRelease(w.frDepth);
    w.frW = w.frH = w.frAW = w.frAH = 0;
    w.frFormat = DXGI_FORMAT_UNKNOWN;
    w.frHave = false;
}

void ReleaseSynthObjects()
{
    Worker& w = g_w;
    SafeRelease(w.synthCs);
    SafeRelease(w.unpackCs);
    SafeRelease(w.synthCb);
    SafeRelease(w.unpackCb);
    SafeRelease(w.countersUav);
    SafeRelease(w.counters);
    for (int i = 0; i < 2; ++i)
    {
        SafeRelease(w.countersStaging[i]);
        w.countersPending[i] = false;
    }
    for (TimeSet& t : w.times)
    {
        SafeRelease(t.disjoint);
        SafeRelease(t.begin);
        SafeRelease(t.end);
        t.pending = false;
    }
    w.lastTimes = -1;
    w.lastUntimed = false;
    w.busy = false;
    w.synthTried = w.synthOk = false;
}

void ReleaseAlphaObjects()
{
    Worker& w = g_w;
    SafeRelease(w.alphaCs);
    SafeRelease(w.alphaCb);
    SafeRelease(w.alphaUav);
    SafeRelease(w.alphaBuf);
    SafeRelease(w.alphaStaging);
    w.alphaTried = w.alphaOk = false;
}

// FS off: the big textures go (the shaders stay: small).
void ReleaseHeavy()
{
    ReleaseOutputs();
    ReleaseDepth();
    ReleaseFreeze();
}

void ReleaseWorkerObjects()
{
    ReleaseHeavy();
    ReleaseSrvs();
    ReleaseSynthObjects();
    ReleaseAlphaObjects();
    SafeRelease(g_w.ctx);
    g_w.device = nullptr;
}

// A view on a slot texture of this generation (kept until the generation changes; at most 6 per generation, so a cached view a
// pass is still using is never the one replaced).
ID3D11ShaderResourceView* SrvFor(ID3D11Texture2D* tex)
{
    Worker& w = g_w;
    if (!tex)
        return nullptr;
    for (SrvEntry& s : w.srvs)
        if (s.srv && s.tex == tex && s.gen == w.gen)
            return s.srv;
    int slot = -1;
    for (int i = 0; i < kSrvCache && slot < 0; ++i)
        if (!w.srvs[i].srv)
            slot = i;
    if (slot < 0)
    {
        slot = w.srvNext;
        w.srvNext = (w.srvNext + 1) % kSrvCache;
    }
    SrvEntry& s = w.srvs[slot];
    SafeRelease(s.srv);
    s.tex = nullptr;
    s.gen = -1;
    if (FAILED(w.device->CreateShaderResourceView(tex, nullptr, &s.srv)) || !s.srv)
    {
        s.srv = nullptr;
        return nullptr;
    }
    s.tex = tex;
    s.gen = w.gen;
    return s.srv;
}

void UnbindCompute()
{
    ID3D11DeviceContext* c = g_w.ctx;
    ID3D11ShaderResourceView* noSrv[2] = {};
    ID3D11UnorderedAccessView* noUav[2] = {};
    const UINT keep[2] = {static_cast<UINT>(-1), static_cast<UINT>(-1)};
    c->CSSetShaderResources(0, 2, noSrv);
    c->CSSetUnorderedAccessViews(0, 2, noUav, keep);
    ID3D11Buffer* noCb = nullptr;
    c->CSSetConstantBuffers(0, 1, &noCb);
    c->CSSetShader(nullptr, nullptr, 0);
}

bool MakeRawBuffer(UINT uints, ID3D11Buffer** buf, ID3D11UnorderedAccessView** uav, ID3D11Buffer** staging0, ID3D11Buffer** staging1)
{
    ID3D11Device* d = g_w.device;
    D3D11_BUFFER_DESC b{};
    b.ByteWidth = uints * 4;
    b.Usage = D3D11_USAGE_DEFAULT;
    b.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    b.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    if (FAILED(d->CreateBuffer(&b, nullptr, buf)))
        return false;
    D3D11_UNORDERED_ACCESS_VIEW_DESC u{};
    u.Format = DXGI_FORMAT_R32_TYPELESS;
    u.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    u.Buffer.FirstElement = 0;
    u.Buffer.NumElements = uints;
    u.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
    if (FAILED(d->CreateUnorderedAccessView(*buf, &u, uav)))
        return false;
    D3D11_BUFFER_DESC s{};
    s.ByteWidth = uints * 4;
    s.Usage = D3D11_USAGE_STAGING;
    s.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(d->CreateBuffer(&s, nullptr, staging0)))
        return false;
    return !staging1 || SUCCEEDED(d->CreateBuffer(&s, nullptr, staging1));
}

// The synthesis' shaders, constants, counters and timestamp queries (once per worker device). A failure turns FS off.
bool EnsureSynthObjects()
{
    Worker& w = g_w;
    if (w.synthTried)
        return w.synthOk;
    w.synthTried = true;
    ID3D11Device* d = w.device;
    D3D11_BUFFER_DESC b{};
    b.Usage = D3D11_USAGE_DEFAULT;
    b.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    b.ByteWidth = sizeof(SynthCb);
    D3D11_BUFFER_DESC ub = b;
    ub.ByteWidth = sizeof(UnpackCb);
    bool ok = SUCCEEDED(d->CreateComputeShader(g_fsSynthCs, sizeof(g_fsSynthCs), nullptr, &w.synthCs)) &&
              SUCCEEDED(d->CreateComputeShader(g_fsUnpackCs, sizeof(g_fsUnpackCs), nullptr, &w.unpackCs)) &&
              SUCCEEDED(d->CreateBuffer(&b, nullptr, &w.synthCb)) && SUCCEEDED(d->CreateBuffer(&ub, nullptr, &w.unpackCb)) &&
              MakeRawBuffer(kCounters, &w.counters, &w.countersUav, &w.countersStaging[0], &w.countersStaging[1]);
    if (ok)
    {
        // (GPU time: no queries is no timing, not a failure)
        D3D11_QUERY_DESC qd{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
        D3D11_QUERY_DESC qt{D3D11_QUERY_TIMESTAMP, 0};
        for (TimeSet& t : w.times)
            if (FAILED(d->CreateQuery(&qd, &t.disjoint)) || FAILED(d->CreateQuery(&qt, &t.begin)) || FAILED(d->CreateQuery(&qt, &t.end)))
            {
                SafeRelease(t.disjoint);
                SafeRelease(t.begin);
                SafeRelease(t.end);
            }
    }
    else
    {
        ReleaseSynthObjects();
        w.synthTried = true;
        Disable("the synthesis shaders could not be made on the worker device");
        return false;
    }
    w.synthOk = true;
    return true;
}

// Two outputs like the slot (W x H, its format), UAV + SRV, shared the legacy way when the driver allows it (C6).
bool EnsureOutputs(const D3D11_TEXTURE2D_DESC& cd)
{
    Worker& w = g_w;
    if (w.out[0] && w.outW == cd.Width && w.outH == cd.Height && w.outFormat == cd.Format)
        return true;
    ReleaseOutputs();
    D3D11_TEXTURE2D_DESC d{};
    d.Width = cd.Width;
    d.Height = cd.Height;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = cd.Format;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    d.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
    auto make = [&]() {
        HRESULT hr = S_OK;
        for (int i = 0; i < kOutputs && SUCCEEDED(hr); ++i)
        {
            hr = w.device->CreateTexture2D(&d, nullptr, &w.out[i]);
            if (SUCCEEDED(hr))
                hr = w.device->CreateUnorderedAccessView(w.out[i], nullptr, &w.outUav[i]);
        }
        return hr;
    };
    bool shared = true;
    HRESULT hr = make();
    if (FAILED(hr))
    {
        ReleaseOutputs();
        d.MiscFlags = 0;
        shared = false;
        hr = make();
    }
    if (FAILED(hr))
    {
        ReleaseOutputs();
        BPVR_LOG("frame synthesis: outputs FAILED on the worker device: %d x %ux%u format %d (hr=0x%08lX)", kOutputs, cd.Width, cd.Height,
                 static_cast<int>(cd.Format), static_cast<unsigned long>(hr));
        Disable("the output textures could not be made on the worker device");
        return false;
    }
    w.outW = cd.Width;
    w.outH = cd.Height;
    w.outFormat = cd.Format;
    BPVR_LOG("frame synthesis: outputs made on the worker device: %d x %ux%u format %d (%s)", kOutputs, cd.Width, cd.Height,
             static_cast<int>(cd.Format), shared ? "shared" : "not shared: shared creation failed");
    return true;
}

bool MakeDepthTexture(UINT aw, UINT ah, ID3D11Texture2D** tex, ID3D11ShaderResourceView** srv, ID3D11UnorderedAccessView** uav)
{
    D3D11_TEXTURE2D_DESC d{};
    d.Width = aw;
    d.Height = ah;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R32_FLOAT;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    return SUCCEEDED(g_w.device->CreateTexture2D(&d, nullptr, tex)) && SUCCEEDED(g_w.device->CreateShaderResourceView(*tex, nullptr, srv)) &&
           SUCCEEDED(g_w.device->CreateUnorderedAccessView(*tex, nullptr, uav));
}

bool EnsureDepthLocal(UINT aw, UINT ah)
{
    Worker& w = g_w;
    if (w.depth && w.depthW == aw && w.depthH == ah)
        return true;
    ReleaseDepth();
    if (!MakeDepthTexture(aw, ah, &w.depth, &w.depthSrv, &w.depthUav))
    {
        ReleaseDepth();
        return false;
    }
    w.depthW = aw;
    w.depthH = ah;
    return true;
}

bool EnsureFreeze(const D3D11_TEXTURE2D_DESC& cd, UINT aw, UINT ah)
{
    Worker& w = g_w;
    if (w.frColour && w.frW == cd.Width && w.frH == cd.Height && w.frFormat == cd.Format && w.frAW == aw && w.frAH == ah)
        return true;
    ReleaseFreeze();
    D3D11_TEXTURE2D_DESC d{};
    d.Width = cd.Width;
    d.Height = cd.Height;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = cd.Format;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    const bool ok = SUCCEEDED(w.device->CreateTexture2D(&d, nullptr, &w.frColour)) &&
                    SUCCEEDED(w.device->CreateShaderResourceView(w.frColour, nullptr, &w.frColourSrv)) &&
                    MakeDepthTexture(aw, ah, &w.frDepth, &w.frDepthSrv, &w.frDepthUav);
    if (!ok)
    {
        ReleaseFreeze();
        BPVR_LOG("frame synthesis: the freeze view's copies FAILED (%ux%u, %ux%u)", cd.Width, cd.Height, aw, ah);
        return false;
    }
    w.frW = cd.Width;
    w.frH = cd.Height;
    w.frFormat = cd.Format;
    w.frAW = aw;
    w.frAH = ah;
    return true;
}

// The packed aux (R8G8B8A8, the float's bytes) back to R32_FLOAT.
void Unpack(ID3D11ShaderResourceView* src, ID3D11UnorderedAccessView* dst, UINT aw, UINT ah)
{
    Worker& w = g_w;
    const UnpackCb cb{{aw, ah, 0, 0}};
    ID3D11DeviceContext* c = w.ctx;
    c->UpdateSubresource(w.unpackCb, 0, nullptr, &cb, 0, 0);
    c->CSSetShader(w.unpackCs, nullptr, 0);
    c->CSSetConstantBuffers(0, 1, &w.unpackCb);
    c->CSSetShaderResources(0, 1, &src);
    const UINT keep = static_cast<UINT>(-1);
    c->CSSetUnorderedAccessViews(0, 1, &dst, &keep);
    c->Dispatch((aw + 7) / 8, (ah + 7) / 8, 1);
    UnbindCompute();
}

// ---- the maths (3.2 - 3.6) ----
Quat CamRot(const vr::FrameStamp& s, int e)
{
    const float* a = s.camAxes[e]; // right, forward, up (world): camera-local x / y / z
    return FromBasis(V3(a[0], a[1], a[2]), V3(a[3], a[4], a[5]), V3(a[6], a[7], a[8]));
}

// B = R(eye 1) * conj(H): the game's part of the view (stick yaw, seat, head bone), every profile (stereo.cpp g_handBasisB).
Quat GameRot(const vr::FrameStamp& s) { return NormalizeQ(Mul(CamRot(s, 1), Conjugate(PoseFromOpenVR(s.head).rotation))); }

Motion ComputeMotion(const Record& r, const Record& p)
{
    Motion m;
    if (!r.have || !p.have)
        return m;
    const vr::FrameStamp& a = r.st;
    const vr::FrameStamp& b = p.st;
    if (!a.valid || !b.valid || !a.stereo || !b.stereo || !a.fsTime || !b.fsTime || !a.camValid[1] || !b.camValid[1])
        return m;
    const double dtRot = Seconds(a.fsEyeRotTime[1] - b.fsEyeRotTime[1]);
    const double dtPos = Seconds(a.fsEyePosTime[1] - b.fsEyePosTime[1]);
    if (!(dtRot > 1e-4) || !(dtPos > 1e-4))
        return m;
    Quat dq = NormalizeQ(Mul(GameRot(a), Conjugate(GameRot(b))));
    if (dq.w < 0.0f)
        dq = Q(-dq.x, -dq.y, -dq.z, -dq.w);
    const float s = std::sqrt(dq.x * dq.x + dq.y * dq.y + dq.z * dq.z);
    const float angle = 2.0f * std::atan2(s, dq.w);
    m.axis = s > 1e-7f ? V3(dq.x / s, dq.y / s, dq.z / s) : V3(0.0f, 0.0f, 1.0f);
    m.rate = static_cast<float>(angle / dtRot);
    m.v = V3(static_cast<float>((a.fsCentre[1][0] - b.fsCentre[1][0]) / dtPos), static_cast<float>((a.fsCentre[1][1] - b.fsCentre[1][1]) / dtPos),
             static_cast<float>((a.fsCentre[1][2] - b.fsCentre[1][2]) / dtPos));
    m.interval = dtPos;
    m.valid = std::isfinite(m.rate) && std::isfinite(m.v.x) && std::isfinite(m.v.y) && std::isfinite(m.v.z);
    return m;
}

// The record's own skip reasons (3.8's first six), or -1.
int RecordReason(const Record& r, const Record& p, const Motion& m)
{
    const vr::FrameStamp& a = r.st;
    if (!r.have || !a.valid || !a.stereo || a.fsTime == 0)
        return kFlat;
    const uint32_t flags = a.fsFlags | (p.have ? p.st.fsFlags : 0u);
    if (flags & vr::kFsFlagScene)
        return kScene;
    if (flags & vr::kFsFlagRecenter)
        return kRecenter;
    if (!p.have || !p.st.valid || !p.st.stereo || p.st.fsTime == 0 || (a.eye >= 0) != (p.st.eye >= 0) || !m.valid || m.interval < kMinInterval ||
        m.interval > kMaxInterval || (flags & vr::kFsFlagTeleport))
        return kGap;
    if ((flags & vr::kFsFlagVehicleTransition) || ((a.fsFlags ^ p.st.fsFlags) & vr::kFsFlagVehicle))
        return kVehicleChange;
    if (static_cast<double>(m.rate) * 180.0 / kPi > kMaxTurnDeg || static_cast<double>(Length(m.v)) > kMaxSpeed)
        return kTooFast;
    return -1;
}

// The held image's inputs (3.8 "no inputs"): the slot format, the aux (held at key 1), both eyes' cameras, the aux's size. -1 = all
// there (*ad = the aux's desc).
int InputsReason(const WorkerInput& in, const vr::FrameStamp& s, const D3D11_TEXTURE2D_DESC& cd, D3D11_TEXTURE2D_DESC* ad)
{
    Worker& w = g_w;
    if (cd.Format != DXGI_FORMAT_R8G8B8A8_UNORM)
    {
        if (w.formatLogged != static_cast<int>(cd.Format))
        {
            w.formatLogged = static_cast<int>(cd.Format);
            BPVR_LOG("frame synthesis: the back buffer format %d isn't supported (R8G8B8A8_UNORM only) -- no synthesis", static_cast<int>(cd.Format));
        }
        SetNote("back buffer format %d not supported", static_cast<int>(cd.Format));
        return kNoInputs;
    }
    if (!in.aux)
    {
        SetNote("on: waiting for the depth textures");
        return kNoInputs;
    }
    if (!s.camValid[0] || !s.camValid[1])
        return kNoInputs;
    in.aux->GetDesc(ad);
    unsigned ew2 = 0, aw = 0, ah = 0;
    AuxSize(cd.Width, cd.Height, &ew2, &aw, &ah);
    if (ad->Width != aw || ad->Height != ah || (ad->Format != DXGI_FORMAT_R32_FLOAT && ad->Format != DXGI_FORMAT_R8G8B8A8_UNORM))
        return kNoInputs;
    return -1;
}

// The depth view for the held image: the aux itself (R32_FLOAT), or its unpacked copy (made once per image).
ID3D11ShaderResourceView* DepthFor(const WorkerInput& in, const D3D11_TEXTURE2D_DESC& ad)
{
    Worker& w = g_w;
    if (ad.Format == DXGI_FORMAT_R32_FLOAT)
        return SrvFor(in.aux);
    if (!EnsureSynthObjects() || !EnsureDepthLocal(ad.Width, ad.Height))
        return nullptr;
    if (w.depthSeq != in.seq)
    {
        ID3D11ShaderResourceView* src = SrvFor(in.aux);
        if (!src)
            return nullptr;
        Unpack(src, w.depthUav, ad.Width, ad.Height);
        w.depthSeq = in.seq;
    }
    return w.depthSrv;
}

// A world point into eye e's half (0..1 uv, v down) by that eye's camera and frustum (scopeview.cpp Project, verbatim).
bool Project(const vr::FrameStamp& st, int e, const double p[3], float uv[2])
{
    const double* c = st.camPos[e];
    const float* ax = st.camAxes[e]; // right, forward, up
    const float* t = st.camTan[e];   // hl, hr, vb, vt
    const double d[3] = {p[0] - c[0], p[1] - c[1], p[2] - c[2]};
    const double x = d[0] * ax[0] + d[1] * ax[1] + d[2] * ax[2];
    const double z = d[0] * ax[3] + d[1] * ax[4] + d[2] * ax[5];
    const double y = d[0] * ax[6] + d[1] * ax[7] + d[2] * ax[8];
    if (z < 0.005 || t[1] - t[0] < 1e-4f || t[3] - t[2] < 1e-4f)
        return false;
    const float tx = static_cast<float>(x / z), ty = static_cast<float>(y / z);
    uv[0] = (tx - t[0]) / (t[1] - t[0]);
    uv[1] = (t[3] - ty) / (t[3] - t[2]);
    return true;
}

// Eye e's optic window (3.6), held: magnified = the eyepiece disc (scopeview EyeConstants' Centre / Inverse, 5% wider); holographic
// = a circle around the dot only (the world through the window warps). Off when it can't be projected. AER: eye 0's optic is the
// pair's left frame's.
void EyeScope(const vr::FrameStamp& s, int e, unsigned halfW, unsigned H, SynthCb* cb)
{
    for (int i = 0; i < 4; ++i)
    {
        cb->scopeC[e][i] = 0.0f;
        cb->scopeInv[e][i] = 0.0f;
    }
    const vr::ScopeStamp& sc = e == 0 && s.fsHaveScopeLeft ? s.fsScopeLeft : s.scope;
    const float* t = s.camTan[e];
    if (sc.type == 2 && sc.lensRadius > 0.0f)
    {
        double right[3], up[3];
        for (int k = 0; k < 3; ++k)
        {
            right[k] = sc.lens[k] + sc.lensRight[k] * sc.lensRadius;
            up[k] = sc.lens[k] + sc.lensUp[k] * sc.lensRadius;
        }
        float c[2], r[2], u[2];
        if (!Project(s, e, sc.lens, c) || !Project(s, e, right, r) || !Project(s, e, up, u))
            return;
        const float ax = r[0] - c[0], ay = r[1] - c[1], bx = u[0] - c[0], by = u[1] - c[1];
        const float det = ax * by - bx * ay;
        if (std::fabs(det) < 1e-9f)
            return; // (seen edge-on)
        cb->scopeC[e][0] = c[0];
        cb->scopeC[e][1] = c[1];
        cb->scopeC[e][2] = 1.0f;
        cb->scopeC[e][3] = 1.05f * 1.05f;
        cb->scopeInv[e][0] = by / det;
        cb->scopeInv[e][1] = -bx / det;
        cb->scopeInv[e][2] = -ay / det;
        cb->scopeInv[e][3] = ax / det;
    }
    else if (sc.type == 1 && t[1] - t[0] > 1e-4f && halfW > 0)
    {
        float z[2];
        if (!Project(s, e, sc.zero, z))
            return;
        const float dotRadius = std::tan(sc.dotMoa / 60.0f * 0.5f * 0.01745329f) / (t[1] - t[0]);
        float rU = 4.0f * dotRadius;
        if (sc.reticleView && sc.reticleDeg > 0.01f)
            rU = std::fmax(rU, std::tan(sc.reticleDeg * 0.5f * 0.01745329f) / (t[1] - t[0]));
        if (!(rU > 1e-5f))
            return;
        cb->scopeC[e][0] = z[0];
        cb->scopeC[e][1] = z[1];
        cb->scopeC[e][2] = 1.0f;
        cb->scopeC[e][3] = 1.0f;
        cb->scopeInv[e][0] = 1.0f / rU;
        cb->scopeInv[e][3] = static_cast<float>(H) / (rU * static_cast<float>(halfW));
    }
}

// Eye e's warp (3.4): the target camera = the record's turned by turn = dB(axis, rate * tauRot) * extra in the world frame about
// the eyes' centre, moved by v * tauPos. M = R^T turn R (a target-camera direction -> the source camera's), Dp = the target eye's
// position in source camera axes. False = nothing moves (the eye is copied, unless force).
bool EyeWarp(const vr::FrameStamp& s, int e, const Motion& m, double tauRot, double tauPos, const Quat& extra, bool extraOn, bool force, unsigned k,
             SynthCb* cb)
{
    const Quat R = CamRot(s, e);
    const float ang = m.rate * static_cast<float>(tauRot);
    const Quat dB = ang > 1e-6f ? FromAxisAngle(m.axis, ang) : Quat{};
    const Quat turn = extraOn ? NormalizeQ(Mul(dB, extra)) : dB;
    Vec3 off = V3(static_cast<float>(s.camPos[e][0] - s.fsCentre[e][0]), static_cast<float>(s.camPos[e][1] - s.fsCentre[e][1]),
                  static_cast<float>(s.camPos[e][2] - s.fsCentre[e][2]));
    if (!(Length(off) < 0.5f))
        off = V3(0.0f, 0.0f, 0.0f); // (an eye is ~3 cm from the centre: anything else isn't a centre -- turned about the eye itself)
    const Vec3 dP = m.v * static_cast<float>(tauPos) + (Rotate(turn, off) - off);
    const Quat qM = NormalizeQ(Mul(Mul(Conjugate(R), turn), R));
    const Vec3 c0 = Rotate(qM, V3(1.0f, 0.0f, 0.0f)), c1 = Rotate(qM, V3(0.0f, 1.0f, 0.0f)), c2 = Rotate(qM, V3(0.0f, 0.0f, 1.0f));
    const float m0[4] = {c0.x, c1.x, c2.x, 0.0f}, m1[4] = {c0.y, c1.y, c2.y, 0.0f}, m2[4] = {c0.z, c1.z, c2.z, 0.0f};
    memcpy(cb->m0[e], m0, sizeof(m0));
    memcpy(cb->m1[e], m1, sizeof(m1));
    memcpy(cb->m2[e], m2, sizeof(m2));
    const Vec3 Dp = Rotate(Conjugate(R), dP);
    const float dp[4] = {Dp.x, Dp.y, Dp.z, 0.0f};
    memcpy(cb->dp[e], dp, sizeof(dp));
    memcpy(cb->tan[e], s.camTan[e], sizeof(cb->tan[e]));
    const bool translate = Length(Dp) > 1e-4f;
    const bool moves = ang > 1e-6f || extraOn || translate;
    const float rows[4] = {static_cast<float>(k), moves || force ? 1.0f : 0.0f, translate ? 1.0f : 0.0f, 0.0f};
    memcpy(cb->rows[e], rows, sizeof(rows));
    return moves;
}

// ---- GPU time / busy and the pixel counters (polled every pass, never waited on) ----
void PollTimes()
{
    Worker& w = g_w;
    for (TimeSet& t : w.times)
    {
        if (!t.pending)
            continue;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
        if (w.ctx->GetData(t.disjoint, &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
            continue;
        UINT64 a = 0, b = 0;
        if (w.ctx->GetData(t.begin, &a, sizeof(a), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
            w.ctx->GetData(t.end, &b, sizeof(b), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK && !dj.Disjoint && dj.Frequency && b >= a)
        {
            const double ms = static_cast<double>(b - a) * 1000.0 / static_cast<double>(dj.Frequency);
            w.st.gpuSum += ms;
            if (ms > w.st.gpuMax)
                w.st.gpuMax = ms;
            ++w.st.gpuN;
        }
        t.pending = false;
    }
    // GPU busy (late): the previous synthesis not at its end timestamp yet.
    bool busy = false;
    if (w.lastTimes >= 0)
    {
        TimeSet& t = w.times[w.lastTimes];
        busy = t.pending && w.ctx->GetData(t.end, nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_FALSE;
    }
    else if (w.lastUntimed)
    {
        // (it found every set in flight: busy while they all still are; no queries at all -- not made -- can't tell, so never busy)
        bool any = false, allPending = true;
        for (const TimeSet& t : w.times)
            if (t.disjoint)
            {
                any = true;
                if (!t.pending)
                    allPending = false;
            }
        busy = any && allPending;
    }
    w.busy = busy;
    if (busy)
        ++w.st.late;
}

void PollCounters()
{
    Worker& w = g_w;
    for (int i = 0; i < 2; ++i)
    {
        if (!w.countersPending[i])
            continue;
        D3D11_MAPPED_SUBRESOURCE m{};
        const HRESULT hr = w.ctx->Map(w.countersStaging[i], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == S_OK)
        {
            uint32_t v[kCounters];
            memcpy(v, m.pData, sizeof(v));
            w.ctx->Unmap(w.countersStaging[i], 0);
            for (int k = 0; k < kCounters; ++k)
                w.st.px[k] += v[k];
            w.countersPending[i] = false;
        }
        else if (hr != DXGI_ERROR_WAS_STILL_DRAWING)
            w.countersPending[i] = false;
    }
}

// One synthesis into the next output (3.5 / 3.6): colour + depth with record s's cameras, each eye pushed tauRot / tauPos ahead by
// m (and turned by extra on top: the freeze view's headset correction). Returns the output's index.
int Synthesize(ID3D11ShaderResourceView* colour, ID3D11ShaderResourceView* depth, const D3D11_TEXTURE2D_DESC& cd, UINT ah, const vr::FrameStamp& s,
               const Motion& m, const double tauRot[2], const double tauPos[2], const Quat& extra, bool extraOn, int view, float ahead, bool count)
{
    Worker& w = g_w;
    const unsigned W = cd.Width, H = cd.Height, halfW = W / 2, ew2 = (halfW + 1) / 2;
    unsigned k = 0;
    if (s.eye < 0 && s.fsTrimTop > 0.0f)
    {
        const long rows = std::lround(static_cast<double>(s.fsTrimTop) * H);
        k = rows > 0 && static_cast<unsigned long>(rows) < H ? static_cast<unsigned>(rows) : 0u;
    }
    int counterSlot = -1;
    if (count)
        for (int i = 0; i < 2 && counterSlot < 0; ++i)
            if (!w.countersPending[i])
                counterSlot = i;
    SynthCb cb{};
    const uint32_t sizeI[4] = {W, H, halfW, ew2};
    const uint32_t flags[4] = {settings::kFsHudMask == 1 ? 1u : 0u, static_cast<uint32_t>(view), counterSlot >= 0 ? 1u : 0u, ah};
    // The rig's depth limit (2026-12-19 review): seated in a vehicle or in Third Person EVERY moving pixel is held -- the vehicle's
    // body / the player's own character move with the camera at any depth (a car's hood 2.5 m away warped as world at 15 m/s:
    // ~29 px of judder at the image rate). Moving NPCs then are held too (they shear on turns): M3's object motion.
    const bool holdMoving = (s.fsFlags & (vr::kFsFlagVehicle | vr::kFsFlagThirdPerson)) != 0;
    const float params[4] = {holdMoving ? 1.0e30f : settings::kFsRigDepthM, kExactPx, ahead, kFar};
    memcpy(cb.sizeI, sizeI, sizeof(sizeI));
    memcpy(cb.flags, flags, sizeof(flags));
    memcpy(cb.params, params, sizeof(params));
    for (int e = 0; e < 2; ++e)
    {
        EyeWarp(s, e, m, tauRot[e], tauPos[e], extra, extraOn, view != 0, k, &cb);
        EyeScope(s, e, halfW, H, &cb);
        // COLUMN TRIM (2026-12-20; stereo.cpp; user: "Trim the right eye's unused columns inside two-view ... build this"): the
        // columns this eye's view rendered (two-view; the rest of its half is stale, as the rows above k): only those are warped
        // and sampled, the edge clamp at the rectangle's sides -- as the row trim's k at its top.
        float c0 = 0.0f, c1 = static_cast<float>(halfW);
        if (s.eye < 0)
        {
            const long a = std::lround(static_cast<double>(s.fsTrimCols[e][0]) * halfW), b = std::lround(static_cast<double>(s.fsTrimCols[e][1]) * halfW);
            if (a >= 0 && b <= static_cast<long>(halfW) && b - a >= 16)
            {
                c0 = static_cast<float>(a);
                c1 = static_cast<float>(b);
            }
        }
        const float cols[4] = {c0, c1, 0.0f, 0.0f};
        memcpy(cb.cols[e], cols, sizeof(cols));
    }
    const int idx = w.nextOut;
    w.nextOut = (w.nextOut + 1) % kOutputs;
    int ts = -1;
    for (int i = 0; i < kQuerySets && ts < 0; ++i)
        if (!w.times[i].pending && w.times[i].disjoint)
            ts = i;
    ID3D11DeviceContext* c = w.ctx;
    c->UpdateSubresource(w.synthCb, 0, nullptr, &cb, 0, 0);
    if (counterSlot >= 0)
    {
        const UINT zero[4] = {};
        c->ClearUnorderedAccessViewUint(w.countersUav, zero);
    }
    c->CSSetShader(w.synthCs, nullptr, 0);
    c->CSSetConstantBuffers(0, 1, &w.synthCb);
    ID3D11ShaderResourceView* srvs[2] = {colour, depth};
    c->CSSetShaderResources(0, 2, srvs);
    ID3D11UnorderedAccessView* uavs[2] = {w.outUav[idx], w.countersUav};
    const UINT keep[2] = {static_cast<UINT>(-1), static_cast<UINT>(-1)};
    c->CSSetUnorderedAccessViews(0, 2, uavs, keep);
    if (ts >= 0)
    {
        c->Begin(w.times[ts].disjoint);
        c->End(w.times[ts].begin);
    }
    c->Dispatch((halfW + 7) / 8, (H + 7) / 8, 2);
    if (ts >= 0)
    {
        c->End(w.times[ts].end);
        c->End(w.times[ts].disjoint);
        w.times[ts].pending = true;
    }
    w.lastTimes = ts;
    w.lastUntimed = ts < 0;
    UnbindCompute();
    if (counterSlot >= 0)
    {
        c->CopyResource(w.countersStaging[counterSlot], w.counters);
        w.countersPending[counterSlot] = true;
    }
    c->Flush();
    return idx;
}

void NoteSynthesis(const WorkerInput& in, const vr::FrameStamp& s, const Motion& m, double delta, bool clamped, bool count)
{
    Worker& w = g_w;
    ++w.st.synthesized;
    ++w.imageSynth;
    const double ms = delta * 1000.0;
    w.st.aheadSum += ms;
    if (ms > w.st.aheadMax)
        w.st.aheadMax = ms;
    if (clamped)
        ++w.st.clamped;
    if (count)
        w.nextCount = in.now + static_cast<long long>(QpcFreq());
    if (!w.firstLogged)
    {
        w.firstLogged = true;
        BPVR_LOG("frame synthesis: first synthesized frame (%s, ahead %.1f ms, turn %.0f deg/s, camera %.2f m/s)", s.eye >= 0 ? "AER" : "two-view", ms,
                 static_cast<double>(m.rate) * 180.0 / kPi, static_cast<double>(Length(m.v)));
    }
}

// Per eye, how far its rotation and position are pushed (3.3): AER with "both eyes at one moment" moves both to the right frame's
// time + delta (the right eye's rotation is the pair's left frame's too); else delta.
void EyeTimes(const vr::FrameStamp& s, double delta, bool align, double maxTau, double tauRot[2], double tauPos[2])
{
    for (int e = 0; e < 2; ++e)
    {
        const double r = align ? Seconds(s.fsEyePosTime[1] - s.fsEyeRotTime[e]) + delta : delta;
        const double p = align ? Seconds(s.fsEyePosTime[1] - s.fsEyePosTime[e]) + delta : delta;
        tauRot[e] = Clamp(r, 0.0, maxTau);
        tauPos[e] = Clamp(p, 0.0, maxTau);
    }
}

// "Freeze on one image" (3.9, debug view 4): every second the held colour + depth, record and motion are copied; every pass of the
// cycle is synthesized from that copy, pushed (now - cycle start) ahead, tinted, and returned even on new images. The output goes
// out with the CURRENT held image's pose (vr_runtime.cpp SubmitHeld), so the frozen view is turned by B_f H_now conj(H_f) conj(B_f)
// on top: the headset's own turn since the frozen image stays the headset's (a debug view: the head's position isn't corrected).
Submit FreezePass(const WorkerInput& in, const vr::FrameStamp& st, const D3D11_TEXTURE2D_DESC& cd, ID3D11Texture2D** out)
{
    Worker& w = g_w;
    const bool restart = !w.frHave || Seconds(in.now - w.frStart) >= kFreezeCycle || (w.frRec.st.eye >= 0) != (st.eye >= 0) || w.frW != cd.Width ||
                         w.frH != cd.Height || w.frFormat != cd.Format;
    if (restart)
    {
        w.frHave = false;
        int reason = RecordReason(w.cur, w.prev, w.motion);
        D3D11_TEXTURE2D_DESC ad{};
        if (reason < 0)
            reason = InputsReason(in, st, cd, &ad);
        if (reason < 0 && (!EnsureSynthObjects() || !EnsureFreeze(cd, ad.Width, ad.Height)))
            reason = kNoInputs;
        if (reason < 0)
        {
            if (ad.Format == DXGI_FORMAT_R32_FLOAT)
                w.ctx->CopyResource(w.frDepth, in.aux);
            else if (ID3D11ShaderResourceView* src = SrvFor(in.aux))
                Unpack(src, w.frDepthUav, ad.Width, ad.Height);
            else
                reason = kNoInputs;
        }
        if (reason >= 0)
        {
            ++w.st.skip[reason];
            return Submit::Held;
        }
        w.ctx->CopyResource(w.frColour, in.colour);
        w.frRec = w.cur;
        w.frMotion = w.motion;
        w.frStart = in.now;
        w.frHave = true;
    }
    if (w.busy)
    {
        ++w.st.skip[kGpuBusy];
        if (w.lastOut >= 0 && w.lastOutFreeze)
        {
            *out = w.out[w.lastOut];
            return Submit::Output;
        }
        return Submit::Held;
    }
    if (!EnsureOutputs(cd))
        return Submit::Held;
    const vr::FrameStamp& fsSt = w.frRec.st;
    const double delta = Clamp(Seconds(in.now - w.frStart), 0.0, kFreezeCycle);
    const bool align = fsSt.eye >= 0 && settings::kFsAerAlignEyes;
    double tauRot[2], tauPos[2];
    EyeTimes(fsSt, delta, align, kFreezeCycle + kMaxTau, tauRot, tauPos);
    const Quat bF = GameRot(fsSt);
    const Quat hF = PoseFromOpenVR(fsSt.head).rotation, hNow = PoseFromOpenVR(st.head).rotation;
    const Quat extra = NormalizeQ(Mul(Mul(bF, Mul(hNow, Conjugate(hF))), Conjugate(bF)));
    const bool count = in.now >= w.nextCount;
    const int idx = Synthesize(w.frColourSrv, w.frDepthSrv, cd, w.frAH, fsSt, w.frMotion, tauRot, tauPos, extra, true, 4,
                               static_cast<float>(delta / kFreezeCycle), count);
    if (idx < 0)
        return Submit::Held;
    NoteSynthesis(in, fsSt, w.frMotion, delta, false, count);
    w.lastOut = idx;
    w.lastOutSeq = w.frRec.seq;
    w.lastOutFreeze = true;
    *out = w.out[idx];
    return Submit::Output;
}

// ---- M0: the back buffer's alpha, once per connection ----
bool EnsureAlphaObjects()
{
    Worker& w = g_w;
    if (w.alphaTried)
        return w.alphaOk;
    w.alphaTried = true;
    D3D11_BUFFER_DESC b{};
    b.Usage = D3D11_USAGE_DEFAULT;
    b.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    b.ByteWidth = sizeof(AlphaCb);
    w.alphaOk = SUCCEEDED(w.device->CreateComputeShader(g_fsAlphaCs, sizeof(g_fsAlphaCs), nullptr, &w.alphaCs)) &&
                SUCCEEDED(w.device->CreateBuffer(&b, nullptr, &w.alphaCb)) &&
                MakeRawBuffer(kAlphaUints, &w.alphaBuf, &w.alphaUav, &w.alphaStaging, nullptr);
    if (!w.alphaOk)
    {
        ReleaseAlphaObjects();
        w.alphaTried = true;
        BPVR_LOG("frame synthesis: back-buffer alpha check: its shader / buffers FAILED on the worker device -- skipped");
    }
    return w.alphaOk;
}

void LogAlpha(const uint32_t s[kAlphaUints])
{
    Worker& w = g_w;
    const float* b = w.alphaBox;
    const double boxPct = std::fmax(0.0, static_cast<double>(b[2] - b[0])) * std::fmax(0.0, static_cast<double>(b[3] - b[1])) * 100.0;
    auto pct = [](double n, double d) { return d > 0.0 ? n * 100.0 / d : 0.0; };
    for (int e = 0; e < 2; ++e)
    {
        const uint32_t* c = s + e * 6; // in the box 0 / 1 / other, outside 0 / 1 / other
        const double in = static_cast<double>(c[0]) + c[1] + c[2], outside = static_cast<double>(c[3]) + c[4] + c[5], all = in + outside;
        char area[128] = "";
        size_t len = 0;
        for (int cell = 0; cell < 16 && len < sizeof(area); ++cell)
        {
            const uint32_t n = s[12 + e * 16 + cell], nz = s[44 + e * 16 + cell];
            const int perMille = n ? static_cast<int>(static_cast<double>(nz) * 1000.0 / n + 0.5) : 0;
            const int wrote = snprintf(area + len, sizeof(area) - len, cell == 0 ? "%d" : (cell % 4 == 0 ? " / %d" : " %d"), perMille);
            if (wrote < 0)
                break;
            len += static_cast<size_t>(wrote);
        }
        BPVR_LOG("frame synthesis: back-buffer alpha (%s eye, one %s image; HUD per eye %s, SMAA %s, sharpening %s, alpha kept %s): 0 %.1f%%, 1 %.1f%%, other "
                 "%.1f%%; in the HUD box (%.0f%% of the eye) 0 %.1f%% / 1 %.1f%% / other %.1f%%; outside 0 %.1f%% / 1 %.1f%% / other %.1f%%; non-zero by "
                 "area (per mille, 4x4, rows top to bottom): %s",
                 e == 0 ? "left" : "right", w.alphaAer ? "AER" : "two-view", settings::kHudPerEye ? "on" : "off", settings::kSmaa ? "on" : "off",
                 settings::kVrSharpen > 0.0f ? "on" : "off", settings::kVrSharpen > 0.0f && !Wanted() ? "no" : "yes",
                 pct(static_cast<double>(c[0]) + c[3], all), pct(static_cast<double>(c[1]) + c[4], all), pct(static_cast<double>(c[2]) + c[5], all), boxPct,
                 pct(c[0], in), pct(c[1], in), pct(c[2], in), pct(c[3], outside), pct(c[4], outside), pct(c[5], outside), area);
    }
}

void AlphaCheck(const WorkerInput& in, const vr::FrameStamp& st, const D3D11_TEXTURE2D_DESC& cd)
{
    Worker& w = g_w;
    if (w.alphaDone)
        return;
    if (w.alphaPending)
    {
        D3D11_MAPPED_SUBRESOURCE m{};
        const HRESULT hr = w.ctx->Map(w.alphaStaging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == S_OK)
        {
            uint32_t s[kAlphaUints];
            memcpy(s, m.pData, sizeof(s));
            w.ctx->Unmap(w.alphaStaging, 0);
            LogAlpha(s);
        }
        else if (hr == DXGI_ERROR_WAS_STILL_DRAWING && Seconds(in.now - w.alphaIssued) < kAlphaWait)
            return;
        else
            BPVR_LOG("frame synthesis: back-buffer alpha check: no read-back within %.0f s (hr=0x%08lX)", kAlphaWait, static_cast<unsigned long>(hr));
        w.alphaPending = false;
        w.alphaDone = true;
        ReleaseAlphaObjects();
        w.alphaTried = true; // (once per connection)
        return;
    }
    if (!st.valid || !st.stereo || st.fsTime == 0 || (st.fsFlags & vr::kFsFlagScene))
        return;
    if (!w.firstStereo)
    {
        w.firstStereo = in.now;
        return;
    }
    if (Seconds(in.now - w.firstStereo) < kAlphaDelay)
        return;
    w.alphaDone = true; // (from here on it ends with one line or one reason)
    if (!EnsureAlphaObjects())
        return;
    ID3D11ShaderResourceView* srv = SrvFor(in.colour);
    if (!srv)
    {
        BPVR_LOG("frame synthesis: back-buffer alpha check: no view on the held image (format %d) -- skipped", static_cast<int>(cd.Format));
        return;
    }
    const unsigned halfW = cd.Width / 2, H = cd.Height;
    unsigned k = 0;
    if (st.eye < 0 && st.fsTrimTop > 0.0f)
    {
        const long rows = std::lround(static_cast<double>(st.fsTrimTop) * H);
        k = rows > 0 && static_cast<unsigned long>(rows) < H ? static_cast<unsigned>(rows) : 0u;
    }
    if (halfW < 4 || H <= k + 4)
        return;
    // The HUD box per eye (an approximation of hudeye's per-eye shift, for the statistic only): centred at 0.5 + the offsets, kHudScale
    // wide and high.
    const float cx = 0.5f + settings::kHudOffsetX / 100.0f, cy = 0.5f + settings::kHudOffsetY / 100.0f, half = settings::kHudScale * 0.5f;
    auto c01 = [](float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; };
    const float box[4] = {c01(cx - half), c01(cy - half), c01(cx + half), c01(cy + half)};
    memcpy(w.alphaBox, box, sizeof(box));
    AlphaCb cb{};
    const uint32_t size[4] = {halfW, H, k, 4};
    memcpy(cb.size, size, sizeof(size));
    memcpy(cb.box[0], box, sizeof(box));
    memcpy(cb.box[1], box, sizeof(box));
    ID3D11DeviceContext* c = w.ctx;
    const UINT zero[4] = {};
    c->ClearUnorderedAccessViewUint(w.alphaUav, zero);
    c->UpdateSubresource(w.alphaCb, 0, nullptr, &cb, 0, 0);
    c->CSSetShader(w.alphaCs, nullptr, 0);
    c->CSSetConstantBuffers(0, 1, &w.alphaCb);
    c->CSSetShaderResources(0, 1, &srv);
    const UINT keep = static_cast<UINT>(-1);
    c->CSSetUnorderedAccessViews(0, 1, &w.alphaUav, &keep);
    c->Dispatch((halfW / 4 + 7) / 8, ((H - k) / 4 + 7) / 8, 2);
    UnbindCompute();
    c->CopyResource(w.alphaStaging, w.alphaBuf);
    c->Flush();
    w.alphaPending = true;
    w.alphaDone = false;
    w.alphaIssued = in.now;
    w.alphaAer = st.eye >= 0;
}

// ---- the 5 s line (C8) and the note ----
void MaybeLogStats(const vr::FrameStamp& st, int view)
{
    Worker& w = g_w;
    const unsigned long long now = GetTickCount64();
    if (now < w.nextStats)
        return;
    w.nextStats = now + 5000;
    Stats& s = w.st;
    if (w.imageSynth > s.most)
        s.most = w.imageSynth;
    if (s.newImages > 0)
    {
        unsigned long long all = 0;
        for (unsigned long long v : s.px)
            all += v;
        auto pct = [all](unsigned long long n) { return all ? static_cast<double>(n) * 100.0 / static_cast<double>(all) : 0.0; };
        const int mode = settings::kFrameSynthesis < 0 ? 0 : settings::kFrameSynthesis > 1 ? 1 : settings::kFrameSynthesis;
        const double perImage = static_cast<double>(s.synthesized) / s.newImages;
        const double gpuAvg = s.gpuN ? s.gpuSum / s.gpuN : 0.0;
        BPVR_LOG("frame synthesis (5 s, %s, %s): %d new images, %d synthesized (%.2f per image, %d most); ahead %.1f ms avg / %.1f max, %d clamped; "
                 "skipped: flat %d, scene %d, recenter %d, gap %d, vehicle change %d, too fast %d, no inputs %d, GPU busy %d; GPU %.2f ms avg / %.2f max "
                 "(%d timed), late %d; game turn %.0f deg/s avg / %.0f max, camera %.2f m/s avg / %.2f max; pixels (one synthesis a second): rig %.1f%%, "
                 "HUD %.1f%%, scope %.1f%%, holes %.2f%% (unfilled %.2f%%), out of frame %.2f%%",
                 view == 4 ? "Freeze on one image" : settings::kFrameSynthesisNames[mode], st.eye >= 0 ? "AER" : "two-view", s.newImages, s.synthesized,
                 perImage, s.most, s.synthesized ? s.aheadSum / s.synthesized : 0.0, s.aheadMax, s.clamped, s.skip[kFlat], s.skip[kScene],
                 s.skip[kRecenter], s.skip[kGap], s.skip[kVehicleChange], s.skip[kTooFast], s.skip[kNoInputs], s.skip[kGpuBusy], gpuAvg, s.gpuMax,
                 s.gpuN, s.late, s.motionN ? s.turnSum / s.motionN : 0.0, s.turnMax, s.motionN ? s.camSum / s.motionN : 0.0, s.camMax, pct(s.px[2]),
                 pct(s.px[3]), pct(s.px[4]), pct(s.px[5] + s.px[6]), pct(s.px[6]), pct(s.px[7]));
        SetNote("%.2f per image, GPU %.2f ms, %d late (5 s)", perImage, gpuAvg, s.late);
    }
    s = Stats{};
}

} // namespace

// ======================================================================================================================

// (FRAME-SEQUENTIAL, 2026-12-19: not with Stereo method "Frame-sequential" -- its pairs go to SteamVR as two textures, which
// synthesis doesn't handle in this build)
bool Wanted()
{
    // (FRAME-SEQUENTIAL, BOTH EYES PER FRAME, 2026-12-20: Stereo method 3 hands two textures over too -- FrameSeqWanted covers both)
    // (VULKAN HOST, 2026-12-30; analysis\vulkan\handoff.md 4.4: off in GRB_vulkan.exe -- synthesis needs the Vulkan depth capture, which
    // doesn't exist yet: the capture is recorded at the game's TAA draw through the d3d11 hooks. So no aux slots (AuxDesc), no capture,
    // and the worker submits the held image as with synthesis off.)
    return settings::kFrameSynthesis != 0 && !g_failed.load(std::memory_order_relaxed) && !settings::FrameSeqWanted() && !game::IsVulkanHost();
}

bool CaptureWanted() { return Wanted() && vr::IsConnected(); }

void Disable(const char* why)
{
    bool expected = false;
    if (!g_failClaimed.compare_exchange_strong(expected, true))
        return;
    snprintf(g_failWhy, sizeof(g_failWhy), "%s", why && *why ? why : "unknown");
    g_failed.store(true);
    BPVR_LOG("frame synthesis: OFF for the session -- %s", g_failWhy);
    SetNote("OFF: %s", g_failWhy);
}

// ---- RECORD ----

void NoteTaaConstants(const void* d, unsigned size)
{
    if (!d || size < kTaaBytes || !CaptureWanted())
        return;
    memcpy(t_taa, d, kTaaBytes);
    taa::RunJitter rj;
    t_taaSeq = taa::CurrentRunJitter(&rj) ? rj.seq : 0; // (the run they belong to: a capture takes only its own run's)
}

void AfterTaaDraw(ID3D11DeviceContext* c)
{
    if (!c || dlss::InOwnWork() || !CaptureWanted())
        return;
    taa::RunJitter rj;
    if (!taa::CurrentRunJitter(&rj))
        return;
    {
        float frustum[4];
        if (!stereo::ViewFrustum(0, frustum, nullptr))
        {
            g_skFlat.fetch_add(1, std::memory_order_relaxed); // (no live stereo frame update: menus, title, loading)
            return;
        }
    }
    // The run's eye (3.7): AER the run's own eye as Hook3 took it from the pose copy (dlss.cpp's rule: the callback's fallback isn't
    // trusted); two-view the run's view, from the pair stored at the last two-view Present.
    int eye = -1;
    if (rj.aer)
    {
        if (rj.eyeDetected && rj.eye >= 0 && rj.eye < 2)
            eye = rj.eye;
    }
    else if (rj.view)
    {
        const uintptr_t mainView = g_mainView.load(std::memory_order_relaxed), secondView = g_secondView.load(std::memory_order_relaxed);
        if (mainView && rj.view == mainView)
            eye = 0;
        else if (secondView && rj.view == secondView)
            eye = 1;
    }
    if (eye < 0)
    {
        g_skNoEye.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (!t_taaSeq || t_taaSeq != rj.seq)
    {
        g_skNoConstants.fetch_add(1, std::memory_order_relaxed); // (this run's TAA constants weren't seen on this thread)
        return;
    }
    // The sizes: the TAA's rectangle must be the eye's rendered rows (FullRes = halfW x (H - k)), LowRes inside it.
    const unsigned bbW = g_bbW.load(std::memory_order_relaxed), bbH = g_bbH.load(std::memory_order_relaxed);
    const unsigned halfW = bbW / 2, H = bbH;
    const float fullW = t_taa[kFullRes], fullH = t_taa[kFullRes + 1], lowW = t_taa[kLowRes], lowH = t_taa[kLowRes + 1];
    const bool finite = std::isfinite(fullW) && std::isfinite(fullH) && std::isfinite(lowW) && std::isfinite(lowH);
    // COLUMN TRIM (2026-12-20; stereo.cpp; user: "Trim the right eye's unused columns inside two-view ... build this"): a
    // column-trimmed view's TAA rectangle is its kept columns c0..c1 of the half (stereo::ViewRect), not the whole half: its width is
    // checked against those, and the capture maps eye pixel x to the TAA's x - c0 (FsCaptureCS Src.w). Untrimmed: 0, halfW as before.
    unsigned c0 = 0, c1 = halfW;
    if (!rj.aer)
    {
        float uv[4];
        if (stereo::ColumnTrim() && stereo::ViewRect(eye, uv, nullptr))
        {
            const long a = std::lround(static_cast<double>(uv[0]) * halfW), b = std::lround(static_cast<double>(uv[2]) * halfW);
            if (a >= 0 && b <= static_cast<long>(halfW) && b - a >= 16)
            {
                c0 = static_cast<unsigned>(a);
                c1 = static_cast<unsigned>(b);
            }
        }
    }
    if (!finite || halfW < 16 || H < 16 || fullW < 16.0f || fullH < 16.0f || lowW < 16.0f || lowH < 16.0f ||
        std::fabs(fullW - static_cast<float>(c1 - c0)) > 1.0f || fullH > static_cast<float>(H) || lowW > fullW || lowH > fullH)
    {
        g_skSize.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    dlss::Guard guard;
    Capture cap;
    {
        ID3D11Device* dev = nullptr;
        c->GetDevice(&dev);
        std::lock_guard<std::mutex> lock(g_capMutex);
        if (dev && g_cap.tex && g_cap.device == dev && g_cap.bbW == bbW && g_cap.bbH == bbH)
        {
            cap = g_cap;
            IUnknown* refs[] = {cap.tex, cap.uav, cap.cs, cap.cb};
            for (IUnknown* r : refs)
                r->AddRef();
        }
        if (dev)
            dev->Release();
    }
    if (!cap.tex)
    {
        g_skNoTexture.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    ID3D11ShaderResourceView* in[2] = {};
    c->PSGetShaderResources(14, 2, in); // t14 motion, t15 linear depth (the TAA's own bindings at its draw)
    D3D11_TEXTURE2D_DESC td[2] = {};
    bool bound = in[0] && in[1];
    for (int k = 0; k < 2 && bound; ++k)
    {
        ID3D11Resource* r = nullptr;
        in[k]->GetResource(&r);
        bound = TexDesc(r, &td[k]);
        if (r)
            r->Release();
    }
    if (bound)
    {
        unsigned ew2 = 0, aw = 0, ah = 0;
        AuxSize(bbW, bbH, &ew2, &aw, &ah);
        const unsigned k = H - static_cast<unsigned>(fullH);
        CaptureCb cb{};
        const uint32_t dst[4] = {static_cast<uint32_t>(eye) * ew2, ew2, ah, static_cast<uint32_t>(eye)};
        const uint32_t src[4] = {c1, H, k, c0}; // (COLUMN TRIM: the end and first columns; halfW, 0 untrimmed)
        const float low[4] = {lowW / fullW, lowH / fullH, lowW, lowH};
        memcpy(cb.dst, dst, sizeof(dst));
        memcpy(cb.src, src, sizeof(src));
        memcpy(cb.low, low, sizeof(low));
        CsState saved;
        saved.Take(c);
        c->CSSetShader(cap.cs, nullptr, 0);
        c->CSSetShaderResources(0, 2, in);
        const UINT keep = static_cast<UINT>(-1);
        c->CSSetUnorderedAccessViews(0, 1, &cap.uav, &keep);
        c->UpdateSubresource(cap.cb, 0, nullptr, &cb, 0, 0);
        c->CSSetConstantBuffers(0, 1, &cap.cb);
        c->Dispatch((ew2 + 7) / 8, (ah + 7) / 8, 1);
        saved.GiveBack(c);
        g_capTickGen[eye].store(cap.gen, std::memory_order_relaxed);
        g_capSeq[eye].fetch_add(1, std::memory_order_relaxed); // (this frame's: CaptureForPublish)
        g_capCount[eye].fetch_add(1, std::memory_order_relaxed);
        bool expected = false;
        if (g_firstCapLogged.compare_exchange_strong(expected, true))
            BPVR_LOG("frame synthesis: first depth capture at the TAA draw (%s, eye %d): low %.0fx%.0f, full %.0fx%.0f, rows above %u; t14 format %d %ux%u, "
                     "t15 format %d %ux%u",
                     rj.aer ? "AER" : "two-view", eye, lowW, lowH, fullW, fullH, k, static_cast<int>(td[0].Format), td[0].Width, td[0].Height,
                     static_cast<int>(td[1].Format), td[1].Width, td[1].Height);
    }
    else
        g_skNoBindings.fetch_add(1, std::memory_order_relaxed);
    for (ID3D11ShaderResourceView* v : in)
        if (v)
            v->Release();
    IUnknown* refs[] = {cap.tex, cap.uav, cap.cs, cap.cb};
    for (IUnknown* r : refs)
        if (r)
            r->Release();
}

// ---- PRESENT ----

void OnPresent(ID3D11Device* device, const vr::FrameStamp& stamp, unsigned bbW, unsigned bbH)
{
    // The frame boundary for the captures (above g_capSeq): what each eye got in the frame this Present ends, and the frame before.
    for (int e = 0; e < 2; ++e)
    {
        const unsigned long long n = g_capSeq[e].load(std::memory_order_relaxed);
        g_capPrevFrame[e] = g_capThisFrame[e];
        g_capThisFrame[e] = n != g_capSeqSeen[e];
        g_capSeqSeen[e] = n;
    }
    g_prevFrameEye = g_frameEye;
    g_frameEye = !stamp.stereo ? -2 : stamp.eye >= 0 ? (stamp.eye > 0 ? 1 : 0) : -1;
    // The two-view pair (stored only at a two-view Present, 0 at every other: dlss.cpp's rule -- a flat or teardown frame's run
    // recorded after the next frame update finds no view).
    uintptr_t mainView = 0, secondView = 0;
    if (!(stamp.stereo && stamp.eye < 0 && stereo::Views(&mainView, &secondView) && mainView && secondView))
        mainView = secondView = 0;
    g_mainView.store(mainView, std::memory_order_relaxed);
    g_secondView.store(secondView, std::memory_order_relaxed);
    g_bbW.store(bbW, std::memory_order_relaxed);
    g_bbH.store(bbH, std::memory_order_relaxed);
    if (!device)
        return;
    dlss::Guard guard;
    MakeTestTexture(device); // (M0, whatever the setting: once per device)
    const int format = g_auxFormat.load();
    if (CaptureWanted() && format > 0 && bbW >= 64 && bbH >= 32)
        EnsureCapture(device, bbW, bbH, format);
    else if (g_cap.tex) // (Present thread: the only writer)
    {
        std::lock_guard<std::mutex> lock(g_capMutex);
        ReleaseCaptureLocked(); // (off: nothing kept)
    }
    const unsigned long long now = GetTickCount64();
    if (now >= g_nextCapLog)
    {
        g_nextCapLog = now + 10000;
        const long long left = g_capCount[0].exchange(0), right = g_capCount[1].exchange(0), flat = g_skFlat.exchange(0), noEye = g_skNoEye.exchange(0),
                        noConst = g_skNoConstants.exchange(0), size = g_skSize.exchange(0), noBind = g_skNoBindings.exchange(0),
                        noTex = g_skNoTexture.exchange(0);
        if (left || right || flat || noEye || noConst || size || noBind || noTex)
            BPVR_DETAIL("frame synthesis: depth captures (10 s): left %lld, right %lld; skipped: flat %lld, no eye %lld, no constants %lld, size %lld, "
                        "no bindings %lld, no texture %lld",
                        left, right, flat, noEye, noConst, size, noBind, noTex);
    }
    // The note while the worker isn't passing stereo images (menus, loading, stereo off): the worker writes it otherwise.
    if (settings::kFrameSynthesis != 0 && settings::FrameSeqWanted() && !g_failed.load())
        SetNote("not with AER / Stereo (two textures)"); // (FRAME-SEQUENTIAL, 2026-12-19: Wanted above; 2026-12-23: method names)
    else if (now - g_lastWorkerTick.load(std::memory_order_relaxed) > 1000)
    {
        if (!Wanted())
            NoteOff();
        else
            SetNote("on: waiting for stereo");
    }
}

bool AuxDesc(unsigned bbW, unsigned bbH, D3D11_TEXTURE2D_DESC* out)
{
    const int format = g_auxFormat.load();
    if (!out || !Wanted() || format <= 0 || bbW < 64 || bbH < 32)
        return false;
    unsigned ew2 = 0, aw = 0, ah = 0;
    AuxSize(bbW, bbH, &ew2, &aw, &ah);
    D3D11_TEXTURE2D_DESC d{};
    d.Width = aw;
    d.Height = ah;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = AuxFormatOf(format);
    d.SampleDesc.Count = 1;
    d.SampleDesc.Quality = 0;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    d.CPUAccessFlags = 0;
    d.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
    *out = d;
    return true;
}

ID3D11Texture2D* CaptureForPublish(ID3D11Device* device, unsigned bbW, unsigned bbH)
{
    if (!Wanted() || !device)
        return nullptr;
    std::lock_guard<std::mutex> lock(g_capMutex);
    if (!g_cap.tex || g_cap.device != device || g_cap.bbW != bbW || g_cap.bbH != bbH || g_cap.format != g_auxFormat.load())
        return nullptr;
    // Both eyes captured for THIS image, into these objects (above g_capSeq): two-view both in this frame; AER the right eye in
    // this frame and the left in the pair's left frame, the Present before. Else nothing: the stamp's fsAuxValid stays false and
    // the image isn't synthesized ("no inputs") -- never one eye's older depth beside this colour.
    const bool fresh = g_frameEye == -1   ? g_capThisFrame[0] && g_capThisFrame[1]
                       : g_frameEye == 1 ? g_capThisFrame[1] && g_capPrevFrame[0] && g_prevFrameEye == 0
                                         : false;
    if (!fresh)
        return nullptr;
    for (int e = 0; e < 2; ++e)
        if (g_capTickGen[e].load(std::memory_order_relaxed) != g_cap.gen)
            return nullptr;
    return g_cap.tex;
}

// ---- WORKER ----

void WorkerShareTest(ID3D11Device* worker)
{
    if (!worker || worker == g_shareTested)
        return;
    if (g_auxFormat.load() == 2 && !g_testHandle.load())
    {
        g_shareTested = worker; // (decided by the game side: its test texture couldn't be made)
        return;
    }
    const HANDLE h = g_testHandle.load();
    if (!h)
        return; // (the game side hasn't made it yet: the next call)
    dlss::Guard guard;
    ID3D11Texture2D* t = nullptr;
    const HRESULT hr = worker->OpenSharedResource(h, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t));
    const bool opened = SUCCEEDED(hr) && t;
    bool keyed = false;
    if (opened)
    {
        IDXGIKeyedMutex* km = nullptr;
        if (SUCCEEDED(t->QueryInterface(__uuidof(IDXGIKeyedMutex), reinterpret_cast<void**>(&km))) && km)
        {
            keyed = km->AcquireSync(0, 0) == S_OK && km->ReleaseSync(0) == S_OK;
            km->Release();
        }
    }
    SafeRelease(t);
    const bool r32 = opened && keyed;
    g_auxFormat.store(r32 ? 1 : 2);
    g_shareTested = worker;
    BPVR_LOG("frame synthesis: shared R32_FLOAT test: opened on the worker device %s (hr=0x%08lX), keyed mutex %s -- the depth textures will be %s",
             opened ? "yes" : "NO", static_cast<unsigned long>(hr), keyed ? "ok" : "FAILED", r32 ? "R32_FLOAT" : "R8G8B8A8 (bit-cast)");
}

Submit WorkerPass(const WorkerInput& in, ID3D11Texture2D** out)
{
    if (out)
        *out = nullptr;
    if (!out || !in.device || !in.stamp || !in.colour)
        return Submit::Held;
    dlss::Guard guard;
    Worker& w = g_w;
    g_lastWorkerTick.store(GetTickCount64(), std::memory_order_relaxed);
    if (w.device != in.device)
    {
        ReleaseWorkerObjects();
        w.device = in.device;
        in.device->GetImmediateContext(&w.ctx);
    }
    if (!w.ctx)
        return Submit::Held;
    if (w.gen != in.generation)
    {
        ReleaseSrvs(); // (the slot textures changed: the views on the old ones go)
        w.gen = in.generation;
        w.depthSeq = 0;
    }
    WorkerShareTest(in.device); // (also here: the slots' first sync may come before the game side's test texture)
    const vr::FrameStamp& st = *in.stamp;
    D3D11_TEXTURE2D_DESC cd{};
    in.colour->GetDesc(&cd);
    AlphaCheck(in, st, cd); // (M0, whatever the setting: once per connection)
    PollTimes();
    PollCounters();
    if (!Wanted())
    {
        ReleaseHeavy();
        w.cur.have = w.prev.have = false;
        w.imageSynth = 0;
        NoteOff();
        return Submit::Held;
    }
    const int view = settings::kFsDebugView < 0 ? 0 : settings::kFsDebugView > 4 ? 4 : settings::kFsDebugView;

    // A new image: its record and the motion against the previous one (3.2), once.
    if (!w.cur.have || in.seq != w.cur.seq)
    {
        if (w.imageSynth > w.st.most)
            w.st.most = w.imageSynth;
        w.imageSynth = 0;
        w.prev = w.cur;
        w.cur.have = true;
        w.cur.seq = in.seq;
        w.cur.st = st;
        w.tFirst = in.now;
        w.motion = ComputeMotion(w.cur, w.prev);
        ++w.st.newImages;
        if (w.motion.valid)
        {
            const double turn = static_cast<double>(w.motion.rate) * 180.0 / kPi, cam = static_cast<double>(Length(w.motion.v));
            w.st.turnSum += turn;
            w.st.camSum += cam;
            if (turn > w.st.turnMax)
                w.st.turnMax = turn;
            if (cam > w.st.camMax)
                w.st.camMax = cam;
            ++w.st.motionN;
        }
    }
    MaybeLogStats(st, view);
    if (view != 4 && (w.frColour || w.frHave))
        ReleaseFreeze();
    if (view == 4)
        return FreezePass(in, st, cd, out);

    // Skip rules (3.8), in order: the record's own, then its inputs.
    int reason = RecordReason(w.cur, w.prev, w.motion);
    D3D11_TEXTURE2D_DESC ad{};
    if (reason < 0)
        reason = InputsReason(in, st, cd, &ad);
    if (reason >= 0)
    {
        if (reason == kFlat)
            SetNote("on: waiting for stereo");
        ++w.st.skip[reason];
        return Submit::Held;
    }
    // How far ahead (3.3): the time since this image was first shown, at most FsMaxAheadMs and one image interval.
    double delta = Seconds(in.now - w.tFirst);
    if (delta < 0.0)
        delta = 0.0;
    const double maxAhead = settings::kFsMaxAheadMs > 0.0f ? static_cast<double>(settings::kFsMaxAheadMs) / 1000.0 : 0.0;
    const double deltaMax = maxAhead < w.motion.interval ? maxAhead : w.motion.interval;
    bool clamped = false;
    if (delta > deltaMax)
    {
        delta = deltaMax;
        clamped = true;
    }
    const bool align = st.eye >= 0 && settings::kFsAerAlignEyes;
    if (delta < 0.0005 && !align && view == 0)
        return Submit::Held; // (a new two-view image, or FsMaxAheadMs 0: nothing to move)
    if (w.busy)
    {
        // The previous synthesis is still on the GPU: its output again when it was made from this image (no step back), else the
        // held image.
        ++w.st.skip[kGpuBusy];
        if (w.lastOut >= 0 && w.lastOutSeq == in.seq && !w.lastOutFreeze)
        {
            *out = w.out[w.lastOut];
            return Submit::Output;
        }
        return Submit::Held;
    }
    ID3D11ShaderResourceView* colour = SrvFor(in.colour);
    ID3D11ShaderResourceView* depth = colour ? DepthFor(in, ad) : nullptr;
    if (!colour || !depth)
    {
        ++w.st.skip[kNoInputs];
        return Submit::Held;
    }
    if (!EnsureSynthObjects() || !EnsureOutputs(cd))
        return Submit::Held;
    double tauRot[2], tauPos[2];
    EyeTimes(st, delta, align, kMaxTau, tauRot, tauPos);
    const float ahead = view == 3 ? static_cast<float>(Clamp(delta / (maxAhead > 0.001 ? maxAhead : 0.001), 0.0, 1.0)) : 0.0f;
    const bool count = in.now >= w.nextCount;
    const int idx = Synthesize(colour, depth, cd, ad.Height, st, w.motion, tauRot, tauPos, Quat{}, false, view, ahead, count);
    if (idx < 0)
        return Submit::Held;
    NoteSynthesis(in, st, w.motion, delta, clamped, count);
    w.lastOut = idx;
    w.lastOutSeq = in.seq;
    w.lastOutFreeze = false;
    *out = w.out[idx];
    return Submit::Output;
}

void AfterSubmit()
{
    if (!g_w.ctx)
        return;
    dlss::Guard guard;
    g_w.ctx->Flush();
}

void WorkerShutdown()
{
    dlss::Guard guard;
    ReleaseWorkerObjects();
    g_w = Worker{}; // (per connection: the records, the one-shots, the statistics)
    g_shareTested = nullptr;
}

} // namespace bpvr::fs
