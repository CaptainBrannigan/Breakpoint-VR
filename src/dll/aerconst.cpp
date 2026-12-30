#include "aerconst.h"

#include "game.h"
#include "log.h"
#include "rendersize.h" // (2026-12-18, MV PER EYE diagnostic C: the uploads while the G-buffer is bound)
#include "scoperender.h" // (2026-12-24, SCOPE RENDER: AER passes named while our scope output is live, for the SSBC AO copy)
#include "settings.h"
#include "stereo.h"
#include "taa.h"

#include <windows.h>

#include "dlss.h" // (DLSS / DLAA, 2026-12-18: the TAA run's constants handed on)
#include "fs.h"   // (FRAME SYNTHESIS, 2026-12-19: the TAA run's constants for the depth capture)

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>

// AER CONSTANTS AND TEMPORAL PASSES (aerconst.h; 2026-12-17, plan wf5 aerTemp phases A / B, its checker's corrections).
// Why: in AER one view renders both eyes in turn, so everything the game keeps "from the previous frame" -- the view's
// previous-frame matrices in cb_g_Pass (the G-buffer's motion vectors), the bent-normal AO's history, water reflections'
// last colour -- is the OTHER eye's frame. The TAA alone is already per eye (taa.cpp). Phase A measures which temporal
// passes run and what their constants hold; phase B gives the user three AER-only switches to find which one ghosts.
//
// A1 CENSUS. The pass names below (prefixes of the shader container's export names, pixel and compute shaders) are read from
// shadercontainer_engine_win64_f.dll's file while nvg.cpp has it mapped (no code run): each export's bytecode id (the u64 at
// the DXBC checksum, +4) and size. Each shader the game makes with that id + size is kept in a small open-addressing table
// (object -> pass); every PSSetShader / CSSetShader of one counts. One line every 30 s (5 s after each stereo start / AER
// switch): the binds per pass and the kinds not run.
//
// A3 / B CONSTANT BUFFERS (suntiles.cpp's upload hooks call OnUpload for these sizes; layouts from the shaders' reflection,
// analysis/shaders_all):
//  - cb_g_Pass (1312 bytes): double4 m_EyePositionPrecise @0 -- matched (1 mm) against the main / second view positions this
//    mod wrote at the last frame updates (NoteViews; the float m_EyePosition @352 is only good to ~1 mm at km-scale world
//    coordinates, so it isn't used). m_PrevFrameViewProj @512, m_PrevViewNoTranslationProj @576, m_ViewProj @704,
//    m_ViewNoTranslationProj @768. Each register of a float4x4 is one OUTPUT component (dp4 against the position), so a
//    difference only in registers 0-1 (x / y) is a projection jitter.
//  - cb_g_Frame (2128): m_CurrentTime @0, m_VolumetricFog.TemporalJitter @992, m_FrameAAJitter @1424,
//    m_DynamicResolutionRatio @1440 (recognised by 0.05 < ratio <= 1).
//  - cb_g_TemporalAA_Constants (192): FullResSize @80 / Inv @88, LowResSize @96 / Inv @104 (recognised by size x inv = 1),
//    SubPixelJitter @112, MaxViewDepthParams @160, NoMotionVector @188. TemporalAA_ColorBoxYCoCg_Clip_ps: a pixel whose
//    closest depth >= .x / .z takes the reprojection matrix (per eye, taa.cpp Hook3), a nearer one the motion texture t14.
//    (2026-12-18 correction: that matrix path is only the sky; every other pixel takes the t14 velocity when it is non-zero,
//    else the camera reprojection at the closest-depth texel. FUNCTION_MAP.md "Stereo clarity".)
//    B1 (kAerTaaNoMotion): .x = 0 (and .z = 1 if it was 0 or not finite: 0 / 0 would send every pixel to the motion
//    vectors) -- every pixel reprojected with the camera. NOT NoMotionVector: that zeroes the velocity = no reprojection.
//  - cb_BentNormal (320): DynamicResolutionRatio @128 / Inv @132, Size @224, TexelSize @232, CameraFar @260 (recognised by
//    those), UseTemporalFilter @292. B3 (kAerSsbnTemporalOff): UseTemporalFilter = 0.
// Samples (8 frames, at each stereo start / AER switch after 2 s, then every 60 s): the pass constants' previous matrices
// against the last frame's current ones, cb_g_Frame's fog / AA jitter, the TAA's SubPixelJitter and MaxViewDepthParams.
// (2026-12-18) AER: MOTION VECTORS PER EYE (settings::kAerMotionPerEye): the main view's cb_g_Pass previous camera rewritten per
// eye in AER, with its two-view prediction check -- below, before PassUpload.

namespace bpvr::aerconst {
namespace {

// ======================================================================================================================
// A1: TEMPORAL PASS CENSUS
// ======================================================================================================================
constexpr int kGroups = 16;
constexpr const char* kPrefixes[kGroups] = {"TemporalAA_",           "SSBN_Compute",       "SSBC_ComputeAO",    "SSLR_RaytraceTemporal",
                                            "SSPIR_Apply",           "SSShadowMask",       "GIDynUpdateCamera", "GIDynUpdateSample",
                                            "NV_GodRayTemporalFilter", "VolumetricFog_Apply", "ScreenCloudAndFog", "CubemapCloudAndFog",
                                            "DepthReproject",        "MotionBlur",         "UpdateExposure",    "AnalyseHistogram"};
constexpr const char* kGroupNames[kGroups] = {"TAA",           "bent-normal AO (SSBN)", "AO (SSBC)",         "SSR temporal",
                                              "water reflections (SSPIR)", "screen-space shadows", "GI camera", "GI samples",
                                              "god-ray filter", "fog apply",           "screen clouds / fog", "cubemap clouds / fog",
                                              "occlusion depth reproject", "motion blur", "exposure",        "histogram"};

struct Pass
{
    uint64_t id = 0;
    uint32_t size = 0;
    int group = 0;
    int aliases = 0; // other export names with the same bytecode (counted here)
    char name[80] = {};
    std::atomic<long long> binds{0};
    std::atomic<int> objects{0};
};
constexpr int kMaxPasses = 160;
Pass g_pass[kMaxPasses];
std::atomic<int> g_passCount{0}; // written once (ReadNames, before the game makes its shaders), then read-only

struct RawHit
{
    uint64_t id;
    uint32_t size;
    int group;
    const char* name; // "TemporalAA_ps" (without "sg_"), pointing into the mapped file
};

int GroupOf(const char* name)
{
    for (int g = 0; g < kGroups; ++g)
        if (strncmp(name, kPrefixes[g], strlen(kPrefixes[g])) == 0)
            return g;
    return -1;
}

// Every export sg_<name>_ps / sg_<name>_cs of a census pass that has a g_<name>_<kind>_size; the bytecode resolved as
// nvg.cpp's ReadPrintsFrom does. No C++ objects to unwind: __try. -1 = the export table faulted.
int ReadRaw(const unsigned char* base, RawHit* out, int cap)
{
    int n = 0;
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
            const char* name = reinterpret_cast<const char*>(base + names[i]);
            const size_t len = strnlen(name, 200);
            if (len < 7 || len >= 150 || strncmp(name, "sg_", 3) != 0 ||
                (strcmp(name + len - 3, "_ps") != 0 && strcmp(name + len - 3, "_cs") != 0))
                continue;
            const int group = GroupOf(name + 3);
            if (group < 0)
                continue;
            char sizeSym[192];
            snprintf(sizeSym, sizeof(sizeSym), "g_%s_size", name + 3);
            uint32_t s = 0;
            {
                uint32_t lo = 0, hi = ex->NumberOfNames; // (names are sorted)
                while (lo < hi)
                {
                    const uint32_t mid = (lo + hi) / 2;
                    const int c = strcmp(reinterpret_cast<const char*>(base + names[mid]), sizeSym);
                    if (!c)
                    {
                        s = funcs[ords[mid]];
                        break;
                    }
                    if (c < 0)
                        lo = mid + 1;
                    else
                        hi = mid;
                }
            }
            const uint32_t p = funcs[ords[i]];
            if (!p || !s || p >= imageSize || s >= imageSize)
                continue;
            const uint32_t size = *reinterpret_cast<const uint32_t*>(base + s);
            uint64_t dataRva = p;
            if (memcmp(base + p, "DXBC", 4) != 0)
            {
                const uint64_t va = *reinterpret_cast<const uint64_t*>(base + p);
                dataRva = va - imageBase;
            }
            if (size < 20 || dataRva + size > imageSize || memcmp(base + dataRva, "DXBC", 4) != 0)
                continue;
            out[n].id = *reinterpret_cast<const uint64_t*>(base + dataRva + 4);
            out[n].size = size;
            out[n].group = group;
            out[n].name = name + 3;
            ++n;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return -1;
    }
    return n;
}

// The census passes' objects: open addressing, written under g_tableMutex (the shader-making threads), read lock-free at every
// bind (the value is stored before the key is published). A value of -1 = an address the game reused for another shader.
constexpr int kTableBits = 10, kTable = 1 << kTableBits;
std::atomic<void*> g_key[kTable];
std::atomic<int> g_val[kTable];
std::mutex g_tableMutex;
int g_tableUsed = 0;
std::atomic<bool> g_anyTracked{false};

unsigned Hash(const void* p)
{
    return static_cast<unsigned>((static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(p)) * 0x9E3779B97F4A7C15ull) >> (64 - kTableBits));
}

int Lookup(const void* p) // -2 = not in the table
{
    unsigned h = Hash(p);
    for (int i = 0; i < kTable; ++i, h = (h + 1) & (kTable - 1))
    {
        const void* k = g_key[h].load(std::memory_order_acquire);
        if (k == p)
            return g_val[h].load(std::memory_order_relaxed);
        if (!k)
            return -2;
    }
    return -2;
}

void Put(void* p, int v)
{
    std::lock_guard<std::mutex> lock(g_tableMutex);
    unsigned h = Hash(p);
    for (int i = 0; i < kTable; ++i, h = (h + 1) & (kTable - 1))
    {
        void* k = g_key[h].load(std::memory_order_relaxed);
        if (k == p)
        {
            g_val[h].store(v, std::memory_order_release);
            return;
        }
        if (!k)
        {
            if (v < 0)
                return; // (nothing to forget)
            if (g_tableUsed >= kTable * 3 / 4)
            {
                static bool told = false;
                if (!told)
                {
                    told = true;
                    BPVR_LOG("temporal passes: the census table is full (%d shader objects): later ones aren't counted", g_tableUsed);
                }
                return;
            }
            g_val[h].store(v, std::memory_order_relaxed);
            g_key[h].store(p, std::memory_order_release);
            ++g_tableUsed;
            return;
        }
    }
}

// snprintf at buf + *at, never past cap.
void Append(char* buf, int cap, int* at, const char* fmt, ...)
{
    if (*at >= cap - 1)
        return;
    va_list args;
    va_start(args, fmt);
    const int n = vsnprintf(buf + *at, static_cast<size_t>(cap - *at), fmt, args);
    va_end(args);
    if (n > 0)
        *at = (*at + n < cap - 1) ? *at + n : cap - 1;
}

// One census line: the binds since the last line (exchanged to 0).
void CensusLine(const char* why, unsigned long long ms, int framesAer, int framesTwo, int framesFlat)
{
    static int lines = 0;
    const int n = g_passCount.load(std::memory_order_acquire);
    if (lines >= 240)
    {
        for (int k = 0; k < n; ++k)
            g_pass[k].binds.store(0, std::memory_order_relaxed);
        return;
    }
    ++lines;
    if (n == 0)
    {
        BPVR_LOG("temporal passes (%.0f s): no census -- the shader container file's names weren't read", ms / 1000.0);
        return;
    }
    const int frames = framesAer + framesTwo + framesFlat > 0 ? framesAer + framesTwo + framesFlat : 1;
    char buf[1900];
    int at = 0;
    Append(buf, sizeof(buf), &at, "temporal passes (%.0f s%s%s; AER %d frames, two-view %d, flat %d):", ms / 1000.0, *why ? ", " : "", why, framesAer,
           framesTwo, framesFlat);
    bool ran[kGroups] = {}, made[kGroups] = {};
    int listed = 0;
    for (int k = 0; k < n; ++k)
    {
        const long long b = g_pass[k].binds.exchange(0, std::memory_order_relaxed);
        if (g_pass[k].objects.load(std::memory_order_relaxed) > 0)
            made[g_pass[k].group] = true;
        if (!b)
            continue;
        ran[g_pass[k].group] = true;
        Append(buf, sizeof(buf), &at, "%s %s %lld (%.2f a frame)", listed++ ? "," : "", g_pass[k].name, b, static_cast<double>(b) / frames);
    }
    if (!listed)
        Append(buf, sizeof(buf), &at, " none bound");
    Append(buf, sizeof(buf), &at, "; not run:");
    int notRun = 0;
    for (int g = 0; g < kGroups; ++g)
        if (!ran[g])
            Append(buf, sizeof(buf), &at, "%s %s%s", notRun++ ? "," : "", kGroupNames[g], made[g] ? "" : " (never made)");
    if (!notRun)
        Append(buf, sizeof(buf), &at, " -");
    BPVR_LOG("%s", buf);
}

// ======================================================================================================================
// A3 / B: CONSTANT BUFFERS
// ======================================================================================================================
constexpr unsigned kPassSize = 1312, kFrameSize = 2128, kTaaSize = 192, kBentSize = 320;

std::mutex g_mutex; // the view ring, the pass records and the sample: render threads, the game thread, Present

struct ViewPos
{
    long long seq = 0; // the frame update (NoteViews call), 0 = empty
    int view = 0;      // 0 main, 1 second
    int eye = 0;
    bool aer = false;
    double pos[3] = {};
    bool havePlayer = false; // (2026-12-18, MV PER EYE) the local player's position at this frame update (entity +0x20)
    double player[3] = {};
};
constexpr int kRing = 12;
ViewPos g_ring[kRing];
int g_ringNext = 0;
long long g_seq = 0;

// The first main-view upload of each frame's current matrices: what the next frame's previous ones are compared with.
struct PassRec
{
    long long seq = -1;
    int view = 0;
    float vp[16] = {}, vntp[16] = {};
    double t32[3] = {}; // (2026-12-18, MV PER EYE) @32.xyz m_ViewTranslationPrecise: the next frames' @64 is checked against it bit for bit
};
PassRec g_rec[8];
int g_recNext = 0;

PassRec* FindRec(long long seq, int view)
{
    for (PassRec& r : g_rec)
        if (r.seq == seq && r.view == view)
            return &r;
    return nullptr;
}

struct Sample
{
    bool active = false;
    unsigned long long startMs = 0;
    char why[40] = {};
    bool aer = false;
    // cb_g_Pass of the main view, the next 8 frames (by the frame update its eye position came from)
    long long seq = -1;
    int frames = 0, uploads = 0;
    int vp[4] = {}, ntp[4] = {}; // [0] = the last frame's current, [1] jitter terms only, [2] otherwise different, [3] no last frame
    int t64Last = 0, t64Two = 0, withinFrame = 0; // (2026-12-18) @64.xyz = the @32.xyz of seq-1 / seq-2 bit for bit (was "sameEye")
    char tags[9] = {};
    // cb_g_Frame, the next 8 frames (by m_CurrentTime)
    int frameN = 0;
    float time = -1.0f;
    float fog[8][4] = {}, aa[8][2] = {};
    // cb_g_TemporalAA_Constants, the next 8 uploads
    int taaN = 0;
    float jit[8][2] = {};
    int taaEye[8] = {};
    float maxDepth[4] = {}, fullRes[2] = {};
};
Sample g_s;
std::atomic<bool> g_sampling{false};

// This 10 s window.
std::atomic<long long> g_passSeen{0}, g_passMain{0}, g_frameSeen{0}, g_frameOk{0}, g_taaSeen{0}, g_taaOk{0}, g_taaAer{0}, g_taaChanged{0},
    g_bentSeen{0}, g_bentOk{0}, g_bentAer{0}, g_bentTemporal{0}, g_bentChanged{0};
double g_passMissBest = 1e30; // (g_mutex) the closest unmatched eye position, m

// ======================================================================================================================
// TAA JITTER CHECK AND TAA SETTINGS (2026-12-18; the stereo clarity analysis, read only)
// ======================================================================================================================
// Why: the projection's jitter is baked at UpdateMatrices while the TAA's SubPixelJitter is read from the live counter when
// the TAA records -- nothing checked that the two agree per eye (taa.h RunJitter). What: for each recognised TAA constants
// upload written INSIDE a TAA run on the same thread (taa::CurrentRunJitter: the run's view, the jitter its frame was rendered
// with, in NDC), the rendered jitter in pixels -- x = ndc.x * LowResSize.x / 2, y = -ndc.y * LowResSize.y / 2, the inverse
// of GRB.exe+605280 (row 2 x += 2 jx / (c w), y -= 2 jy / (c h); c = the float at GRB.exe+52668E8, w / h = the view's
// full-res viewport, round(target +0x10 * rect w) by GRB.exe+6109C0; the TAA constants' builder GRB.exe+370E4B0 writes
// LowResSize = floor(c * FullResSize), so c w = LowResSize; the TAA works in low-res pixels: SV_Position * FullResSizeInv *
// LowResSize, then + SubPixelJitter) -- against SubPixelJitter @112: equal (within 0.01 px both ways); one pattern step off
// (= the same view's previous run's SubPixelJitter: rendered a step behind, or = its next run's: a step ahead -- resolved at
// that run); other; unknown (the upload not inside a TAA run on that thread, no scene renderer copy, the AER frame's eye not
// recognised, no low-res size). (2026-12-18 review: the first version multiplied by c AND LowResSize -- c counted twice, and
// c cached once although GRB.exe+622900 rewrites it every frame; with c below 1 every agreeing run read as a mismatch. The
// run's own LowResSize carries this frame's c.) Only the stereo views' runs (stereo::Views).
// Two-view also: whether both eyes' SubPixelJitter was the same in a frame (the two views' runs at one counter value) -- the
// game's pattern gives the same offset to both, "TAA jitter (two views)" = "Eyes differ" shouldn't. And the TAA's settings
// for the clarity work: LowResSize @96, FullResSize @80, RejectionAvoidanceMax @120 (and its inverse @124), MinLiveColorNear
// @140 / Far @144 with their distances @148 / @152 (cb_g_TemporalAA_Constants per the shaders' reflection), and cb_g_Frame's
// m_DynamicResolutionRatio @1440 -- logged at a change and every 60 s. How verified: the log lines (untested in game).
struct JitView
{
    bool havePrev = false, havePending = false, haveLast = false;
    float prev[2] = {}, pending[2] = {}, last[2] = {};
    uint32_t lastCounter = 0;
    unsigned long long lastSeq = 0;
};
JitView g_jit[2]; // (g_mutex) [0] the main view, [1] the second
std::atomic<long long> g_jcEqual{0}, g_jcBehind{0}, g_jcAhead{0}, g_jcOther{0}, g_jcNoRun{0}, g_jcNoCopy{0}, g_jcNoEye{0}, g_jcNoScale{0},
    g_jcEyesSame{0}, g_jcEyesDiffer{0};
std::atomic<int> g_jcScaleLogged{0};

bool NearPx(const float* a, const float* b) { return std::fabs(a[0] - b[0]) <= 0.01f && std::fabs(a[1] - b[1]) <= 0.01f; }

// The TAA's settings, the latest seen in a stereo view's run (g_mutex).
struct TaaVals
{
    bool have = false;
    float low[2] = {}, full[2] = {}, ram = 0.0f, ramInv = 0.0f, liveNear = 0.0f, liveFar = 0.0f, liveNearDist = 0.0f, liveFarDist = 0.0f;
};
TaaVals g_taaVals;
std::atomic<float> g_dynRatio[2] = {};

// (2026-12-18 review) NaN / inf safe: x == y covers inf == inf, two NaNs count as the same -- a non-finite field (an inverse of
// 0, a stray buffer that passed the size test) made every look "changed" and a line every 2 s up to the cap.
bool SameVals(const TaaVals& a, const TaaVals& b)
{
    auto same = [](float x, float y)
    {
        if (x == y || (std::isnan(x) && std::isnan(y)))
            return true;
        return std::fabs(x - y) <= 1e-4f * std::fmax(1.0f, std::fmax(std::fabs(x), std::fabs(y)));
    };
    return a.have == b.have && same(a.low[0], b.low[0]) && same(a.low[1], b.low[1]) && same(a.full[0], b.full[0]) && same(a.full[1], b.full[1]) &&
           same(a.ram, b.ram) && same(a.ramInv, b.ramInv) && same(a.liveNear, b.liveNear) && same(a.liveFar, b.liveFar) &&
           same(a.liveNearDist, b.liveNearDist) && same(a.liveFarDist, b.liveFarDist);
}

// TaaUpload, a recognised upload (f = its 48 floats): the jitter check and the settings sample.
void JitterCheck(const float* f, bool aer)
{
    TaaVals vals;
    vals.have = true;
    vals.low[0] = f[24];
    vals.low[1] = f[25];
    vals.full[0] = f[20];
    vals.full[1] = f[21];
    vals.ram = f[30];
    vals.ramInv = f[31];
    vals.liveNear = f[35];
    vals.liveFar = f[36];
    vals.liveNearDist = f[37];
    vals.liveFarDist = f[38];
    taa::RunJitter rj;
    if (!taa::CurrentRunJitter(&rj))
    {
        g_jcNoRun.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard<std::mutex> lock(g_mutex);
        g_taaVals = vals; // (the view can't be told: taken as it comes)
        return;
    }
    uintptr_t mainView = 0, secondView = 0;
    stereo::Views(&mainView, &secondView);
    const int k = rj.view && rj.view == mainView ? 0 : rj.view && rj.view == secondView ? 1 : -1;
    if (k < 0)
        return; // (not a stereo view's run: another output's TAA)
    // The scale: this run's LowResSize (= c x the full-res viewport, the projection's 2 / (c w); above). c itself only for the
    // log, once (a data read).
    const float spj[2] = {f[28], f[29]};
    const float w = f[24], h = f[25];
    if (g_jcScaleLogged.fetch_add(1, std::memory_order_relaxed) == 0)
    {
        float c = 0.0f;
        game::Read(game::HostAddr(0x52668E8), &c);
        BPVR_LOG("TAA jitter check: rendered jitter px = NDC x LowResSize / 2 (LowResSize %gx%g, FullResSize %gx%g; c at GRB.exe+52668E8 now %g)", w, h,
                 f[20], f[21], c);
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    g_taaVals = vals;
    JitView& v = g_jit[k];
    if (v.lastSeq == rj.seq)
        return; // (this run's constants already counted: a second upload in the same run)
    v.lastSeq = rj.seq;
    // The previous run's rendered jitter that matched nothing yet: is it this run's SubPixelJitter (a step ahead)?
    if (v.havePending)
    {
        (NearPx(v.pending, spj) ? g_jcAhead : g_jcOther).fetch_add(1, std::memory_order_relaxed);
        v.havePending = false;
    }
    if (!rj.haveNdc)
        (rj.why == 2 ? g_jcNoEye : g_jcNoCopy).fetch_add(1, std::memory_order_relaxed);
    else if (!(w >= 1.0f) || !(h >= 1.0f) || !std::isfinite(w) || !std::isfinite(h))
        g_jcNoScale.fetch_add(1, std::memory_order_relaxed);
    else
    {
        const float rendered[2] = {rj.ndc[0] * w * 0.5f, -rj.ndc[1] * h * 0.5f};
        if (NearPx(rendered, spj))
            g_jcEqual.fetch_add(1, std::memory_order_relaxed);
        else if (v.havePrev && NearPx(rendered, v.prev))
            g_jcBehind.fetch_add(1, std::memory_order_relaxed);
        else
        {
            memcpy(v.pending, rendered, sizeof(v.pending));
            v.havePending = true;
        }
    }
    memcpy(v.prev, spj, sizeof(v.prev));
    v.havePrev = true;
    // Two-view: the other view's run at the same counter value = the same frame.
    if (!aer && rj.haveCounter)
    {
        const JitView& o = g_jit[1 - k];
        if (o.haveLast && o.lastCounter == rj.counter)
            (NearPx(o.last, spj) ? g_jcEyesSame : g_jcEyesDiffer).fetch_add(1, std::memory_order_relaxed);
    }
    memcpy(v.last, spj, sizeof(v.last));
    v.lastCounter = rj.counter;
    v.haveLast = rj.haveCounter;
}

bool AerNow()
{
    float fr[4];
    bool aer = false;
    return stereo::ViewFrustum(0, fr, &aer) && aer;
}

bool Near1(float a, float inv) { return std::isfinite(a) && std::isfinite(inv) && std::fabs(a * inv - 1.0f) < 1e-3f; }

// 0 equal, 1 different only in registers 0-1 (the x / y outputs: a projection jitter), 2 different otherwise.
int CompareMatrix(const float* a, const float* b)
{
    auto same = [](float x, float y) { return std::fabs(x - y) <= 1e-5f * std::fmax(1.0f, std::fmax(std::fabs(x), std::fabs(y))); };
    bool xy = true, zw = true;
    for (int i = 0; i < 8; ++i)
        xy = xy && same(a[i], b[i]);
    for (int i = 8; i < 16; ++i)
        zw = zw && same(a[i], b[i]);
    return xy && zw ? 0 : zw ? 1 : 2;
}

// ======================================================================================================================
// AER: MOTION VECTORS PER EYE (2026-12-18; settings::kAerMotionPerEye; user, after "AER: TAA ignores motion vectors" matched
// two-view: "the hands and gun are a bit shimmery ... like they aren't always there" -- "Fix them next"; design steps 1-9
// with diagnostics A-D, checked by a second reader; FUNCTION_MAP.md)
// ======================================================================================================================
// Why: the G-buffer's motion vectors (target 5, 2 x (prevUV - curUV), 1e-5 = none) are made by the material vertex shaders from
// cb_g_Pass's previous camera, which the builder GRB.exe+6EA580 takes from the view's last frame -- in AER the OTHER eye's. So
// every vector carries the eye-to-eye parallax, the per-eye TAA history is fetched from the wrong place by it, and B1 only
// hides that by not using the vectors (the hands and gun, which move with the head, then shimmer). Two vertex shader families
// read that camera (forge extraction, 2,304 shaders): the GPU-driven one (all characters) @64 m_PrevViewTranslationPrecise
// (doubles) with @576 m_PrevViewNoTranslationProj; the per-draw one @512 m_PrevFrameViewProj (with its own cb4 @128). Water
// reads @576 / @848 into a TEXCOORD no water pixel shader uses; no pixel shader and no reprojecting pass reads them.
// What: each main-view cb_g_Pass upload (the ring above, by @0) is kept per eye (AER) / per view (two-view) -- never by the
// "current" eye: the recording threads run behind the game thread. Frames by content (@32.xyz doubles; @384 m_ViewToWorld,
// which only tells frames of different frame updates apart), up to 4; per frame up to 4 pass kinds by @640 m_ProjMatrix
// without its jitter / off-centre terms @648 / @664 (and the jitter-free registers 2-3 of @704 / @768), each with its first
// upload's @640, @704, @768. The SOURCE kind -- whose @768 the game's previous matrices come from (the builder takes
// view+0x900, the previous MAIN projection, whatever the upload's kind) -- is learnt from the game: the kind of the frame the
// game's @64 names whose @768, sheared, gives the game's @576 (AER: each eye's on the other eye's uploads; each eye keeps its own
// key; changed at once only when a frame has no kind with it, else after 8 uploads in a row fit another kind -- MvLearn).
// The write (AER, row on, "TAA history per eye" on, every check passed), into the upload's data before it reaches the GPU
// (suntiles.cpp: UpdateSubresource's stack copy -- the buffers are DEFAULT usage -- or a Map's memory before its Unmap), after
// the sample (the game's own values) and DLSS's copy (@320 only): S = the same eye's previous MAIN frame (seq-2: the newest older
// frame that has the eye's source kind, never one of the upload's own frame update -- MvPrevious, 2026-12-18), k = its
// source kind; @64.xyz = S's @32.xyz (.w kept), @848.xyz = S's @832.xyz (.w kept), @576 = shear(k's @768), @512 = shear(k's
// @704); shear = registers 0-1 += (dj / p) x register 3, dj = this upload's @648 / @664 minus k's, p = @696 (the jitter sits
// only in those two terms and @640 register 3 = (0, 0, p, 0)), in double, rounded once -- the jitter the rasteriser used and
// the eye's off-centre cancel. Untouched: @0, @32, @640, @704, @768, @844, @860, @1232, @1296.
// Value 2 ("characters follow the player"): @64.xyz = S's @32 + the player's step from S's frame update to the last one (entity
// +0x20, NoteViews; under 0.5 m), @848.xyz = that as floats. The objects' own previous transforms stay the last frame's (the
// other eye's), so one frame of their motion is left: this gives the player's body, hands and gun their translation back.
// Checks per upload (each failure counted by reason, nothing written then): (a) the game's @64.xyz bit-equals an @32.xyz of
// the OTHER eye's stored frames (the same eye's: the pair reset repeated an eye -- the game's are right already); (b) the game's
// @576 = that frame's source-kind @768 + k x register 3 in registers 0-1 (1e-6 relative, |k| <= 0.01), registers 2-3 within
// 2 ulp; (c) S exists, is under 100 ms old and within 0.5 m, has the source kind, the same frustum (|dj| <= 0.01, register 3 =
// (0, 0, p, 0) with S's p) and a forward direction within 30 deg.
// Two-view and flat: nothing written. DIAGNOSTIC A (two-view, read only, always): the same values predicted from the same
// view's last frame against the game's own. The proof: a 10 s line each (OnPresent); diagnostic C's per-buffer status
// (PassBufferStatus, while AER runs). Untested in game.
// (2026-12-18, user: "Fix both now"; session 16:05-16:15) THE ODD UPLOAD. One main-view upload per eye / view and frame update
// has another @32 (>= 0.5 m from the eye in AER) and another pass kind: it is a frame of its own, newer than the update's main
// frame, and S (then simply the newest older frame) landed on it -- AER: every upload's S rejected as stale (37443 of 37443,
// would patch 0); two-view: diagnostic A predicted only that odd upload, from its own frame update (a = 0, @576 off by 1e6-2e9
// ulp). The game's side fit the model throughout (@64 = the other eye's last @32 bit-exact in 465 of 465). Now S = the newest
// older frame with the eye's source kind outside the upload's own frame update (MvPrevious); the store keeps 8 frames (each
// frame update takes two); a stale S is counted by the check that fired, with S's age and distance; diagnostic A predicts only
// the source kind's uploads; and each finished frame update's frames beside its main one (the odd uploads: kind key, offset of
// their @32, how many) are counted and one described every 10 s (MvCloseUpdate; the "MV frames" line).
constexpr int kMvFrames = 8, kMvKinds = 4;

struct MvKind
{
    int uploads = 0;                                   // 0 = a free slot
    float m640[16] = {}, m704[16] = {}, m768[16] = {}; // its first upload's (that @640's @648 / @664 = the jitter they carry)
};
struct MvFrame
{
    bool used = false;
    long long seq = 0;            // the ring's frame update its first upload matched
    unsigned long long order = 0; // when it was first seen (orders frames of one seq)
    unsigned long long ms = 0;
    double t32[3] = {};           // @32.xyz m_ViewTranslationPrecise
    float v384[16] = {};          // @384 m_ViewToWorld
    float f832[3] = {};           // @832.xyz m_ViewTranslation
    double e0[3] = {};            // (2026-12-18) @0.xyz m_EyePositionPrecise of its first upload (one frame update's frames share it)
    int uploads = 0;              // (2026-12-18) all its uploads, every kind (beyond 4 kinds too)
    MvKind kinds[kMvKinds];
};
struct MvEye
{
    MvFrame frames[kMvFrames];
    bool haveSrc = false;
    float src640[16] = {}; // the source kind's @640 (its @648 / @664 not compared)
    int misfits = 0;       // uploads in a row whose @576 fit another kind of a frame that has the source kind (MvLearn)
    long long closedSeq = -1; // (2026-12-18) the newest frame update whose frames were counted (MvCloseUpdate)
};
MvEye g_mv[2];                     // (g_mutex) [eye] in AER, [view] in two-view
int g_mvMode = -1;                 // (g_mutex) what g_mv holds: 1 AER, 0 two-view, -1 nothing
unsigned long long g_mvOrder = 0;  // (g_mutex)
int g_mvLearnLines = 0;            // (g_mutex)
std::atomic<bool> g_mvDiag{false}; // MvDiagActive: AER stereo at the last Present

// This upload's members: step 5's inputs and the game's own previous camera.
struct MvUpd
{
    double e0[3], t32[3], t64[3]; // (e0: @0, 2026-12-18)
    float v384[16], m512[16], m576[16], m640[16], m704[16], m768[16], f832[3], f848[3], w844, w860;
};

// (2026-12-18) min / avg / max of a 10 s window's values (non-finite ones left out).
struct MvStat
{
    long long n = 0;
    double sum = 0.0, lo = 0.0, hi = 0.0;
    void Add(double v)
    {
        if (!std::isfinite(v))
            return;
        lo = n ? std::fmin(lo, v) : v;
        hi = n ? std::fmax(hi, v) : v;
        sum += v;
        ++n;
    }
};

// This 10 s window (g_mutex): step 8's counts (AER) and diagnostic A's (two-view).
struct MvCounts
{
    long long n = 0, attOther = 0, attSame = 0, attNeither = 0, found = 0, foundSeq2 = 0, foundOlder = 0, none = 0, stale = 0, rejKind = 0,
              rejFrustum = 0, rejAngle = 0, rejModel = 0, pass = 0, written = 0, after64 = 0, after576 = 0, shiftN = 0, moveN = 0, stepUsed = 0,
              stepNone = 0;
    double afterUlp = 0.0, shiftSum = 0.0, shiftMax = 0.0, moveSum = 0.0, moveMax = 0.0;
    // (2026-12-18 review) Diagnostic A's prediction error: registers 2-3 in each term's own ulps (no shear: the same bits
    // expected); registers 0-1 in ulps of the register's largest term (aXy*) -- a term near 0 is a cancelling sum (no head roll),
    // where an error far below the probe's reads thousands of its own ulps. ModelFits scales the same way.
    long long aN = 0, aExact64 = 0, aNear64 = 0, aExact848 = 0, aReg3 = 0, aZero = 0, aModel = 0, aPredicted = 0, aZw576 = 0, aZw512 = 0, aProbeN = 0;
    double aXy576 = 0.0, aXy512 = 0.0, aProbeMax = 0.0;
    long long learnt = 0, multiFit = 0, otherFit = 0, kindsFull = 0, v384Merged = 0;
    int w844n = 0, w860n = 0;
    float w844[4] = {}, w860[4] = {}; // the distinct @844.w / @860.w seen (the float-position path's switches)
    bool neitherHave = false;
    char neither[320] = {}; // one gate (a) "neither" example
    // (2026-12-18, "Fix both now") AER: a stale S by the check that fired (age >= 100 ms only, distance >= 0.5 m only, both, a
    // distance not finite), how many of those uploads weren't the source kind; S's age (ms) and distance (m) for the source
    // kind's uploads (AER and diagnostic A) and for the stale ones; "none" before the eye's source kind is known.
    long long staleAge = 0, staleDist = 0, staleBoth = 0, staleOther = 0, staleNotSrc = 0, noneNoSrc = 0;
    MvStat sAgeMs, sDistM, staleAgeMs, staleDistM;
    // Diagnostic A: another kind's uploads (not predicted): their @64 = S's @32 bit for bit, check (b).
    long long aOther = 0, aOther64 = 0, aOtherModel = 0;
    // MvCloseUpdate: finished frame updates per eye / view; those with frames beside the main one (the odd uploads), those
    // frames, their uploads (all, the most in one update) and their @32's distance from the main frame's; one described.
    long long updates[2] = {}, oddUpdates = 0, oddFrames = 0, oddUploads = 0, oddMax = 0;
    MvStat oddDistM;
    bool oddHave = false;
    char odd[480] = {};
};
MvCounts g_mvc;

void MvClearLocked()
{
    for (MvEye& m : g_mv)
        m = MvEye{};
    g_mvMode = -1;
}

void MvRead(const unsigned char* d, MvUpd* u)
{
    memcpy(u->e0, d, sizeof(u->e0));
    memcpy(u->t32, d + 32, sizeof(u->t32));
    memcpy(u->t64, d + 64, sizeof(u->t64));
    memcpy(u->v384, d + 384, sizeof(u->v384));
    memcpy(u->m512, d + 512, sizeof(u->m512));
    memcpy(u->m576, d + 576, sizeof(u->m576));
    memcpy(u->m640, d + 640, sizeof(u->m640));
    memcpy(u->m704, d + 704, sizeof(u->m704));
    memcpy(u->m768, d + 768, sizeof(u->m768));
    memcpy(u->f832, d + 832, sizeof(u->f832));
    memcpy(&u->w844, d + 844, sizeof(u->w844));
    memcpy(u->f848, d + 848, sizeof(u->f848));
    memcpy(&u->w860, d + 860, sizeof(u->w860));
}

// @640 without @648 / @664 (indices 2 and 6), bit for bit.
bool KindEq(const float* a, const float* b)
{
    return memcmp(a, b, 2 * sizeof(float)) == 0 && memcmp(a + 3, b + 3, 3 * sizeof(float)) == 0 && memcmp(a + 7, b + 7, 9 * sizeof(float)) == 0;
}

long long Ordered(float f)
{
    int32_t i = 0;
    memcpy(&i, &f, sizeof(i));
    return i >= 0 ? static_cast<long long>(i) : static_cast<long long>(INT32_MIN) - i;
}
long long UlpDiff(float a, float b)
{
    const long long d = Ordered(a) - Ordered(b);
    return d < 0 ? -d : d;
}
double UlpOf(float x)
{
    const float a = std::fabs(x);
    return static_cast<double>(std::nextafter(a, INFINITY)) - static_cast<double>(a);
}

// Registers 0-1 += (dj / p) x register 3 (the projection's x / y terms of the view z moved by dj), in double, rounded once.
void Shear(const float m[16], double dj0, double dj1, double p, float out[16])
{
    const double s0 = dj0 / p, s1 = dj1 / p;
    for (int c = 0; c < 4; ++c)
    {
        out[c] = static_cast<float>(static_cast<double>(m[c]) + s0 * static_cast<double>(m[12 + c]));
        out[4 + c] = static_cast<float>(static_cast<double>(m[4 + c]) + s1 * static_cast<double>(m[12 + c]));
    }
    memcpy(out + 8, m + 8, 8 * sizeof(float));
}

// Step 6 (b): the game's previous matrix g = m + k x register 3 in registers 0-1 (k least squares; residual <= 1e-6 of the
// register's largest term; |k| <= 0.01) and = m in registers 2-3 within 2 ulp.
bool ModelFits(const float g[16], const float m[16])
{
    for (int i = 8; i < 16; ++i)
        if (UlpDiff(g[i], m[i]) > 2)
            return false;
    double n3 = 0.0;
    for (int c = 0; c < 4; ++c)
        n3 += static_cast<double>(m[12 + c]) * static_cast<double>(m[12 + c]);
    if (!(n3 > 0.0))
        return false;
    for (int r = 0; r < 2; ++r)
    {
        double dot = 0.0, scale = 0.0;
        for (int c = 0; c < 4; ++c)
        {
            const double gv = g[r * 4 + c], mv = m[r * 4 + c];
            dot += (gv - mv) * static_cast<double>(m[12 + c]);
            scale = std::fmax(scale, std::fmax(std::fabs(gv), std::fabs(mv)));
        }
        const double k = dot / n3;
        if (!(std::fabs(k) <= 0.01) || !(scale > 0.0))
            return false;
        for (int c = 0; c < 4; ++c)
        {
            const double want = static_cast<double>(m[r * 4 + c]) + k * static_cast<double>(m[12 + c]);
            if (!(std::fabs(static_cast<double>(g[r * 4 + c]) - want) <= 1e-6 * scale))
                return false;
        }
    }
    return true;
}

// The forward directions (register 3's xyz of two @768) within 30 deg.
bool MvSameDirection(const float a[16], const float b[16])
{
    const double ax = a[12], ay = a[13], az = a[14], bx = b[12], by = b[13], bz = b[14];
    const double na = std::sqrt(ax * ax + ay * ay + az * az), nb = std::sqrt(bx * bx + by * by + bz * bz);
    if (!(na > 0.0) || !(nb > 0.0))
        return false;
    return (ax * bx + ay * by + az * bz) / (na * nb) >= 0.8660254037844386;
}

double MvDist(const double a[3], const double b[3])
{
    const double x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
    return std::sqrt(x * x + y * y + z * z);
}

// A world point through a previous no-translation matrix and its translation (the GPU-driven family's (pos - @64) x @576).
bool MvNdc(const float m[16], const double t[3], const double x[3], double ndc[2])
{
    const double v[4] = {x[0] - t[0], x[1] - t[1], x[2] - t[2], 1.0};
    double c[4];
    for (int r = 0; r < 4; ++r)
        c[r] = static_cast<double>(m[r * 4]) * v[0] + static_cast<double>(m[r * 4 + 1]) * v[1] + static_cast<double>(m[r * 4 + 2]) * v[2] +
               static_cast<double>(m[r * 4 + 3]) * v[3];
    if (!(c[3] > 1e-6))
        return false;
    ndc[0] = c[0] / c[3];
    ndc[1] = c[1] / c[3];
    return std::isfinite(ndc[0]) && std::isfinite(ndc[1]);
}

// (g_mutex) A point 0.5 m ahead of this upload's eye (along its @768's register 3) through two (previous matrix, translation)
// pairs: how far apart they put it, in the TAA's full-res pixels (FullResSize / 2 per NDC unit). -1 = not known.
double MvProbePx(const MvUpd& u, const float* ma, const double* ta, const float* mb, const double* tb)
{
    const double fx = u.m768[12], fy = u.m768[13], fz = u.m768[14];
    const double n = std::sqrt(fx * fx + fy * fy + fz * fz);
    const double w = g_taaVals.have ? g_taaVals.full[0] : 0.0, h = g_taaVals.have ? g_taaVals.full[1] : 0.0;
    if (!(n > 0.0) || !(w > 0.0) || !(h > 0.0))
        return -1.0;
    const double x[3] = {u.t32[0] + 0.5 * fx / n, u.t32[1] + 0.5 * fy / n, u.t32[2] + 0.5 * fz / n};
    double a[2], b[2];
    if (!MvNdc(ma, ta, x, a) || !MvNdc(mb, tb, x, b))
        return -1.0;
    return std::hypot((a[0] - b[0]) * w * 0.5, (a[1] - b[1]) * h * 0.5);
}

bool MvNewer(const MvFrame& a, const MvFrame& b) { return a.seq > b.seq || (a.seq == b.seq && a.order > b.order); }

const MvFrame* MvNewest(const MvEye& m)
{
    const MvFrame* best = nullptr;
    for (const MvFrame& f : m.frames)
        if (f.used && (!best || MvNewer(f, *best)))
            best = &f;
    return best;
}

// The same eye's newest frame older than cur, of any kind (until 2026-12-18 this was S; now only MvKindsText's fallback before a
// source kind is known -- S is MvPrevious, below).
const MvFrame* MvOlder(const MvEye& m, const MvFrame& cur)
{
    const MvFrame* best = nullptr;
    for (const MvFrame& f : m.frames)
        if (f.used && &f != &cur && MvNewer(cur, f) && (!best || MvNewer(f, *best)))
            best = &f;
    return best;
}

// The newest stored frame whose @32.xyz is t bit for bit.
const MvFrame* MvFindT32(const MvEye& m, const double t[3])
{
    const MvFrame* best = nullptr;
    for (const MvFrame& f : m.frames)
        if (f.used && memcmp(f.t32, t, sizeof(f.t32)) == 0 && (!best || MvNewer(f, *best)))
            best = &f;
    return best;
}

// This upload's frame: found by its @32.xyz (and @384, or the same frame update), else stored over a free / the oldest one.
MvFrame* MvFindOrPush(MvEye& m, const MvUpd& u, long long seq, unsigned long long now, bool* pushed)
{
    for (MvFrame& f : m.frames)
        if (f.used && memcmp(f.t32, u.t32, sizeof(f.t32)) == 0)
        {
            if (memcmp(f.v384, u.v384, sizeof(f.v384)) == 0)
                return &f;
            if (f.seq == seq)
            {
                ++g_mvc.v384Merged; // (one frame update, one position, another view-to-world: a pass kind, counted)
                return &f;
            }
        }
    MvFrame* v = nullptr;
    for (MvFrame& f : m.frames)
        if (!f.used)
        {
            v = &f;
            break;
        }
    if (!v)
    {
        v = &m.frames[0];
        for (MvFrame& f : m.frames)
            if (MvNewer(*v, f))
                v = &f;
    }
    *v = MvFrame{};
    v->used = true;
    v->seq = seq;
    v->order = ++g_mvOrder;
    v->ms = now;
    memcpy(v->e0, u.e0, sizeof(v->e0));
    memcpy(v->t32, u.t32, sizeof(v->t32));
    memcpy(v->v384, u.v384, sizeof(v->v384));
    memcpy(v->f832, u.f832, sizeof(v->f832));
    *pushed = true;
    return v;
}

// This upload's pass kind in its frame: @640's key and the jitter-free registers 2-3 of @704 / @768 (a kind that shared the
// projection but not the view would otherwise take another's matrices).
void MvAddKind(MvFrame& f, const MvUpd& u)
{
    ++f.uploads; // (2026-12-18: every upload, for MvCloseUpdate)
    for (MvKind& k : f.kinds)
        if (k.uploads && KindEq(k.m640, u.m640) && memcmp(k.m704 + 8, u.m704 + 8, 8 * sizeof(float)) == 0 &&
            memcmp(k.m768 + 8, u.m768 + 8, 8 * sizeof(float)) == 0)
        {
            ++k.uploads;
            return;
        }
    for (MvKind& k : f.kinds)
        if (!k.uploads)
        {
            k.uploads = 1;
            memcpy(k.m640, u.m640, sizeof(k.m640));
            memcpy(k.m704, u.m704, sizeof(k.m704));
            memcpy(k.m768, u.m768, sizeof(k.m768));
            return;
        }
    ++g_mvc.kindsFull;
}

// The frame's kind with this key (the most uploads when more share it).
const MvKind* MvFindKind(const MvFrame& f, const float key[16])
{
    const MvKind* best = nullptr;
    for (const MvKind& k : f.kinds)
        if (k.uploads && KindEq(k.m640, key) && (!best || k.uploads > best->uploads))
            best = &k;
    return best;
}

// S (2026-12-18, user: "Fix both now"; above, THE ODD UPLOAD): the same eye's previous MAIN frame -- the newest frame older
// than cur that has the eye's source kind, never one of cur's own frame update (the same seq and the same @0 bit for bit: the
// update's odd frame and its main frame share both), and for a frame without the source kind (an odd one) nothing of its seq;
// the newest seq; within it the NEWEST (insertion order) of the frames with at least half the seq's most source-kind uploads.
// A main frame of cur's seq with ANOTHER @0 stays a candidate: an earlier frame update whose first upload matched a later ring
// entry (head still within 1 mm, recorded late), which the insertion order puts first. nullptr until the eye's source kind is
// known. (2026-12-18 review, "Fix both now": the first version took the most source-kind uploads, then the newest -- after such
// a relabel the seq holds two complete main frames, the late one (update N's, labelled N+2) and update N+2's own, and the next
// update's uploads could take update N's camera (58 uploads to 57) for S: two same-eye updates old, every gate passed. Half
// the most still keeps a one-upload odd frame that shared the source key out.)
const MvFrame* MvPrevious(const MvEye& m, const MvFrame& cur)
{
    if (!m.haveSrc)
        return nullptr;
    const bool curMain = MvFindKind(cur, m.src640) != nullptr;
    const MvFrame* cand[kMvFrames] = {};
    int candN[kMvFrames] = {}, nc = 0, mostN = 0;
    long long seq = -1;
    for (const MvFrame& f : m.frames)
    {
        if (!f.used || &f == &cur || !MvNewer(cur, f))
            continue;
        if (f.seq == cur.seq && (!curMain || memcmp(f.e0, cur.e0, sizeof(f.e0)) == 0))
            continue; // (cur's own frame update)
        const MvKind* k = MvFindKind(f, m.src640);
        if (!k)
            continue; // (an odd frame: never S)
        cand[nc] = &f;
        candN[nc++] = k->uploads;
        if (f.seq > seq)
        {
            seq = f.seq;
            mostN = k->uploads;
        }
        else if (f.seq == seq)
            mostN = std::max(mostN, k->uploads);
    }
    const MvFrame* best = nullptr;
    for (int i = 0; i < nc; ++i)
        if (cand[i]->seq == seq && 2 * candN[i] >= mostN && (!best || cand[i]->order > best->order))
            best = cand[i];
    return best;
}

// (g_mutex; 2026-12-18, "Fix both now": what the odd upload is) cur began a new frame update of [e] -- no other stored frame
// has its seq -- so the newest older one is finished: its main frame (the most source-kind uploads, then the most uploads) and
// the frames beside it (each another @32: the odd uploads) counted; the window's first such frame described for the "MV frames"
// line (its kind's @640 key, whether that is the source kind's, the offset of its @32 from the main frame's, its own @0).
void MvCloseUpdate(MvEye& m, int e, bool aer, const MvFrame& cur)
{
    long long seq = -1;
    for (const MvFrame& f : m.frames)
    {
        if (!f.used || &f == &cur)
            continue;
        if (f.seq == cur.seq)
            return; // (not a new frame update)
        if (f.seq < cur.seq && f.seq > seq)
            seq = f.seq;
    }
    if (seq < 0 || seq <= m.closedSeq)
        return;
    m.closedSeq = seq;
    const MvFrame* mf = nullptr; // (the main frame)
    int mfSrc = -1;
    for (const MvFrame& f : m.frames)
    {
        if (!f.used || f.seq != seq)
            continue;
        const MvKind* k = m.haveSrc ? MvFindKind(f, m.src640) : nullptr;
        const int n = k ? k->uploads : 0;
        if (!mf || n > mfSrc || (n == mfSrc && f.uploads > mf->uploads))
        {
            mf = &f;
            mfSrc = n;
        }
    }
    if (!mf)
        return;
    ++g_mvc.updates[e & 1];
    long long odd = 0;
    for (const MvFrame& f : m.frames)
    {
        if (!f.used || f.seq != seq || &f == mf)
            continue;
        odd += f.uploads;
        ++g_mvc.oddFrames;
        const double dist = MvDist(f.t32, mf->t32);
        g_mvc.oddDistM.Add(dist);
        if (g_mvc.oddHave)
            continue;
        g_mvc.oddHave = true;
        const MvKind* big = nullptr;
        int kinds = 0;
        for (const MvKind& k : f.kinds)
            if (k.uploads)
            {
                ++kinds;
                if (!big || k.uploads > big->uploads)
                    big = &k;
            }
        char key[220] = "no kind kept";
        if (big)
        {
            const float* p = big->m640;
            snprintf(key, sizeof(key), "@640 x %g, y %g, z %g / %g, p %g, jitter / off-centre terms @648 %g @664 %g (%s; %d kind%s)", p[0], p[5], p[10],
                     p[11], p[14], p[2], p[6],
                     !m.haveSrc ? "no source kind to compare" : KindEq(p, m.src640) ? "= the source kind's key" : "NOT the source kind's key", kinds,
                     kinds == 1 ? "" : "s");
        }
        snprintf(g_mvc.odd, sizeof(g_mvc.odd),
                 "%s seq %lld: %d upload%s, %s; @32 - the main frame's @32 (%.4f %.4f %.4f) = %.4f m; |@32 - its @0| %.4f m (the main frame's "
                 "%.4f m); |@0 - the main frame's @0| %.6f m",
                 aer ? (e ? "eye R" : "eye L") : (e ? "view 1" : "view 0"), seq, f.uploads, f.uploads == 1 ? "" : "s", key, f.t32[0] - mf->t32[0],
                 f.t32[1] - mf->t32[1], f.t32[2] - mf->t32[2], dist, MvDist(f.t32, f.e0), MvDist(mf->t32, mf->e0), MvDist(f.e0, mf->e0));
    }
    if (odd > 0)
    {
        ++g_mvc.oddUpdates;
        g_mvc.oddUploads += odd;
        g_mvc.oddMax = std::max(g_mvc.oddMax, odd);
    }
}

// Step 4 / 6 (b): whether the game's @576 (g576) is owner's SOURCE kind's @768 in frame f, sheared -- that kind resolved as the
// write resolves S's (MvFindKind: its key, the most uploads), so the check and the write take the same kind of each eye. The
// source kind is each eye's own key (in the exact projection modes the eyes' projections can differ bit for bit, so a key is
// never carried across eyes). Learnt at once when f has no kind with that key (none yet, or the projection changed: an ADS
// zoom); when f HAS it but that kind doesn't fit while another does, changed only after kMvMisfits such uploads in a row.
// (2026-12-18 review: the first version re-pointed it at every upload that fit another kind -- the odd per-view kind, whose
// @576 may come from its own matrices -- and the next upload pointed it back, so the kind the other eye's write took, and the
// kind the check had passed, could differ within a frame.)
constexpr int kMvMisfits = 8;
bool MvLearn(MvEye& owner, int idx, const MvFrame& f, const float g576[16], bool aer)
{
    int fit = -1, fits = 0, kinds = 0;
    for (int i = 0; i < kMvKinds; ++i)
    {
        const MvKind& k = f.kinds[i];
        if (!k.uploads)
            continue;
        ++kinds;
        if (!ModelFits(g576, k.m768))
            continue;
        ++fits;
        if (fit < 0 || k.uploads > f.kinds[fit].uploads)
            fit = i;
    }
    if (fits > 1)
        ++g_mvc.multiFit;
    const MvKind* src = owner.haveSrc ? MvFindKind(f, owner.src640) : nullptr;
    if (src && ModelFits(g576, src->m768))
    {
        owner.misfits = 0;
        return true;
    }
    if (fit < 0)
        return false;
    if (src) // (f has the source kind; it doesn't fit, another kind does)
    {
        ++g_mvc.otherFit;
        if (KindEq(f.kinds[fit].m640, owner.src640) || ++owner.misfits < kMvMisfits)
            return false; // (the same key -- nothing to change -- or held until it keeps happening)
    }
    const bool again = owner.haveSrc;
    owner.haveSrc = true;
    owner.misfits = 0;
    memcpy(owner.src640, f.kinds[fit].m640, sizeof(owner.src640));
    ++g_mvc.learnt;
    if (g_mvLearnLines < 24)
    {
        ++g_mvLearnLines;
        const float* p = f.kinds[fit].m640;
        BPVR_LOG("MV per eye (%s): %s's source kind %s -- the game's previous matrices are its @768 sheared; its @640 x %g, y %g, z %g / %g, p %g; "
                 "%d of the frame's %d kinds fit (this one %d uploads)",
                 aer ? "AER" : "two-view", aer ? (idx ? "eye R" : "eye L") : (idx ? "view 1" : "view 0"), again ? "CHANGED" : "learnt", p[0], p[5], p[10],
                 p[11], p[14], fits, kinds, f.kinds[fit].uploads);
    }
    const MvKind* now = MvFindKind(f, owner.src640); // (its key may resolve to another kind of f: checked as the write takes it)
    return now && ModelFits(g576, now->m768);
}

// The player's step from frame update `from` to `to` (the main view's ring entries); false when either isn't there or it is
// 0.5 m or more (a teleport, a respawn).
bool MvPlayerStep(long long from, long long to, double out[3])
{
    const ViewPos *a = nullptr, *b = nullptr;
    for (const ViewPos& r : g_ring)
    {
        if (!r.seq || r.view != 0 || !r.havePlayer)
            continue;
        if (r.seq == from)
            a = &r;
        if (r.seq == to)
            b = &r;
    }
    if (!a || !b)
        return false;
    for (int k = 0; k < 3; ++k)
        out[k] = b->player[k] - a->player[k];
    return std::sqrt(out[0] * out[0] + out[1] * out[1] + out[2] * out[2]) < 0.5;
}

void MvNoteValue(float v, float* vals, int* n)
{
    for (int i = 0; i < *n; ++i)
        if (memcmp(&vals[i], &v, sizeof(v)) == 0)
            return;
    if (*n < 4)
        vals[(*n)++] = v;
}

// (2026-12-18) "min / avg / max unit" of a window's values ("-" without any).
void MvStatText(const MvStat& s, int decimals, const char* unit, char* out, size_t cap)
{
    if (!s.n)
    {
        snprintf(out, cap, "-");
        return;
    }
    snprintf(out, cap, "%.*f / %.*f / %.*f %s", decimals, s.lo, decimals, s.sum / static_cast<double>(s.n), decimals, s.hi, unit);
}

void MvValuesText(const float* v, int n, char* out, int cap)
{
    int at = 0;
    out[0] = 0;
    for (int i = 0; i < n; ++i)
        Append(out, cap, &at, "%s%g", i ? ", " : "", v[i]);
    if (!n)
        Append(out, cap, &at, "-");
}

// (g_mutex) The kinds of [e]'s last full frame (the one before its newest): "n (uploads a *b)", * = the source kind. (2026-12-18:
// the previous frame update's MAIN frame, as S is taken -- MvPrevious; before a source kind, the newest older frame.)
void MvKindsText(int e, char* out, int cap)
{
    const MvEye& m = g_mv[e];
    const MvFrame* newest = MvNewest(m);
    const MvFrame* full = newest ? (m.haveSrc ? MvPrevious(m, *newest) : MvOlder(m, *newest)) : nullptr;
    int at = 0;
    out[0] = 0;
    if (!full)
    {
        Append(out, cap, &at, "-");
        return;
    }
    int n = 0;
    for (const MvKind& k : full->kinds)
        n += k.uploads ? 1 : 0;
    Append(out, cap, &at, "%d (uploads", n);
    for (const MvKind& k : full->kinds)
        if (k.uploads)
            Append(out, cap, &at, " %s%d", m.haveSrc && KindEq(k.m640, m.src640) ? "*" : "", k.uploads);
    Append(out, cap, &at, ")");
}

// The largest |a - b| in registers 0-1, in ulps of each register's largest |term| (diagnostic A; MvCounts aXy*).
double MvRegUlp(const float a[16], const float b[16])
{
    double worst = 0.0;
    for (int r = 0; r < 2; ++r)
    {
        float big = 0.0f;
        for (int c = 0; c < 4; ++c)
            big = std::fmax(big, std::fmax(std::fabs(a[r * 4 + c]), std::fabs(b[r * 4 + c])));
        const double ulp = UlpOf(big);
        if (!(ulp > 0.0) || !std::isfinite(ulp))
            continue;
        for (int c = 0; c < 4; ++c)
            worst = std::fmax(worst, std::fabs(static_cast<double>(a[r * 4 + c]) - static_cast<double>(b[r * 4 + c])) / ulp);
    }
    return worst;
}

// DIAGNOSTIC A (two-view, read only; g_mutex): step 5's values from the same view's last frame against the game's own.
// (2026-12-18, "Fix both now") S = MvPrevious (the view's previous MAIN frame), taken after the learning (this view's key may
// have just been set); only the source kind's uploads are predicted -- another kind's (the odd upload) counted apart: whether
// the game gives it that frame's camera too (@64 bit for bit, check (b)).
void MvTwoViewCheck(MvEye& me, int e, const MvFrame& cur, const MvUpd& u, unsigned long long now)
{
    const MvFrame* f = MvFindT32(me, u.t64);
    const bool model = f && MvLearn(me, e, *f, u.m576, false); // (the source kind, from the frame the game's @64 names: the same view's last)
    const MvFrame* s = MvPrevious(me, cur);
    if (!s)
        return;
    if (!KindEq(u.m640, me.src640)) // (s: the source kind is known)
    {
        ++g_mvc.aOther;
        if (memcmp(u.t64, s->t32, sizeof(u.t64)) == 0)
            ++g_mvc.aOther64;
        if (model)
            ++g_mvc.aOtherModel;
        return;
    }
    g_mvc.sAgeMs.Add(static_cast<double>(now - s->ms));
    g_mvc.sDistM.Add(MvDist(u.t32, s->t32));
    if (model)
        ++g_mvc.aModel;
    ++g_mvc.aN;
    if (memcmp(u.t64, s->t32, sizeof(u.t64)) == 0)
        ++g_mvc.aExact64;
    else if (MvDist(u.t64, s->t32) <= 1e-4)
        ++g_mvc.aNear64;
    if (memcmp(u.f848, s->f832, sizeof(u.f848)) == 0)
        ++g_mvc.aExact848;
    if (u.m640[12] == 0.0f && u.m640[13] == 0.0f && u.m640[15] == 0.0f && u.m640[14] != 0.0f)
        ++g_mvc.aReg3;
    if (u.m640[3] == 0.0f && u.m640[7] == 0.0f) // (@652 / @668)
        ++g_mvc.aZero;
    const MvKind* sk = me.haveSrc ? MvFindKind(*s, me.src640) : nullptr;
    if (!sk || !(sk->m640[14] != 0.0f))
        return;
    ++g_mvc.aPredicted;
    const double dj0 = static_cast<double>(u.m640[2]) - static_cast<double>(sk->m640[2]);
    const double dj1 = static_cast<double>(u.m640[6]) - static_cast<double>(sk->m640[6]);
    float p576[16], p512[16];
    Shear(sk->m768, dj0, dj1, sk->m640[14], p576);
    Shear(sk->m704, dj0, dj1, sk->m640[14], p512);
    for (int i = 8; i < 16; ++i) // (registers 2-3: no shear, the same bits expected)
    {
        g_mvc.aZw576 = std::max(g_mvc.aZw576, UlpDiff(p576[i], u.m576[i]));
        g_mvc.aZw512 = std::max(g_mvc.aZw512, UlpDiff(p512[i], u.m512[i]));
    }
    g_mvc.aXy576 = std::fmax(g_mvc.aXy576, MvRegUlp(p576, u.m576));
    g_mvc.aXy512 = std::fmax(g_mvc.aXy512, MvRegUlp(p512, u.m512));
    const double px = MvProbePx(u, u.m576, u.t64, p576, s->t32);
    if (px >= 0.0)
    {
        ++g_mvc.aProbeN;
        g_mvc.aProbeMax = std::fmax(g_mvc.aProbeMax, px);
    }
}

// (g_mutex) A main-view upload in stereo (hit: its ring entry): the store, the source kind, diagnostic A in two-view; in AER
// the checks, the counts and -- row on, "TAA history per eye" on -- the write. True = d was rewritten.
bool MvUpload(unsigned char* d, const ViewPos* hit)
{
    const int mode = hit->aer ? 1 : 0;
    if (mode != g_mvMode)
    {
        MvClearLocked();
        g_mvMode = mode;
    }
    const int e = hit->aer ? hit->eye : hit->view;
    if (e < 0 || e > 1)
        return false;
    MvUpd u;
    MvRead(d, &u);
    const unsigned long long now = GetTickCount64();
    MvEye& me = g_mv[e];
    bool pushed = false;
    MvFrame* cur = MvFindOrPush(me, u, hit->seq, now, &pushed);
    MvAddKind(*cur, u);
    if (pushed)
        MvCloseUpdate(me, e, hit->aer, *cur); // (2026-12-18: a new frame update finishes the one before -- its odd uploads counted)
    MvNoteValue(u.w844, g_mvc.w844, &g_mvc.w844n);
    MvNoteValue(u.w860, g_mvc.w860, &g_mvc.w860n);
    if (!hit->aer)
    {
        MvTwoViewCheck(me, e, *cur, u, now);
        return false;
    }
    // S (2026-12-18, "Fix both now"): the eye's previous MAIN frame, never the odd upload's frame (MvPrevious). This eye's source
    // kind is learnt on the other eye's uploads (MvLearn(mo, ...) below), so it is the same before and after them.
    const MvFrame* s = MvPrevious(me, *cur);
    const bool srcUp = me.haveSrc && KindEq(u.m640, me.src640);
    // (2026-12-18 review) The frame's own seq (cur, by content) below, not this upload's ring match: an upload recorded late, with
    // the head nearly still, matches a later same-eye entry (the newest within 1 mm) and would get another frame's step.
    if (pushed) // (the player's step a frame, for the line: from the last frame update but one to the last)
    {
        double step[3];
        if (MvPlayerStep(cur->seq - 2, cur->seq - 1, step))
        {
            const double mm = 1000.0 * std::sqrt(step[0] * step[0] + step[1] * step[1] + step[2] * step[2]);
            g_mvc.moveSum += mm;
            g_mvc.moveMax = std::fmax(g_mvc.moveMax, mm);
            ++g_mvc.moveN;
        }
    }
    ++g_mvc.n;
    // (a) Whose frame the game's previous camera is.
    MvEye& mo = g_mv[e ^ 1];
    const MvFrame* fo = MvFindT32(mo, u.t64);
    if (fo)
        ++g_mvc.attOther;
    else if (MvFindT32(me, u.t64))
        ++g_mvc.attSame;
    else
    {
        ++g_mvc.attNeither;
        if (!g_mvc.neitherHave)
        {
            g_mvc.neitherHave = true;
            char other[100] = "none stored", same[100] = "none stored";
            if (const MvFrame* on = MvNewest(mo))
                snprintf(other, sizeof(other), "(%.4f %.4f %.4f) seq %lld", on->t32[0], on->t32[1], on->t32[2], on->seq);
            // (2026-12-18 review, "Fix both now") S is nullptr until this eye's source kind is known -- when "neither" happens, at
            // the AER start -- so then this eye's newest older frame of any kind, said so.
            if (const MvFrame* sl = s ? s : MvOlder(me, *cur))
                snprintf(same, sizeof(same), "(%.4f %.4f %.4f) seq %lld%s", sl->t32[0], sl->t32[1], sl->t32[2], sl->seq,
                         s ? "" : " (any kind: no source kind yet)");
            snprintf(g_mvc.neither, sizeof(g_mvc.neither), "eye %c seq %lld: the game's @64 (%.4f %.4f %.4f); the other eye's newest @32 %s, this eye's last %s",
                     e ? 'R' : 'L', hit->seq, u.t64[0], u.t64[1], u.t64[2], other, same);
        }
    }
    // (b) Whether this upload's @576 is the other eye's source kind in the frame the game used (fo), sheared -- that kind kept,
    // learnt or changed there (MvLearn). The write below takes this eye's source kind in S, resolved the same way: each eye's
    // own key, so the check and the write are the same kind of each eye's frame.
    const bool model = fo && MvLearn(mo, e ^ 1, *fo, u.m576, true);
    if (s)
    {
        ++g_mvc.found;
        ++(s->seq == cur->seq - 2 ? g_mvc.foundSeq2 : g_mvc.foundOlder);
    }
    else
    {
        ++g_mvc.none;
        if (!me.haveSrc)
            ++g_mvc.noneNoSrc;
    }
    if (!fo || !s)
        return false;
    // (c) S: fresh, near, the source kind, the same frustum, the same direction; then (b). (2026-12-18, "Fix both now") A stale S
    // counted by the check that fired, with its age and distance (the source kind's uploads: every S's too).
    const unsigned long long sAge = now - s->ms;
    const double sDist = MvDist(u.t32, s->t32);
    const bool tooOld = sAge >= 100, tooFar = !(sDist < 0.5);
    if (srcUp)
    {
        g_mvc.sAgeMs.Add(static_cast<double>(sAge));
        g_mvc.sDistM.Add(sDist);
    }
    if (tooOld || tooFar)
    {
        ++g_mvc.stale;
        ++(!std::isfinite(sDist) ? g_mvc.staleOther : tooOld && tooFar ? g_mvc.staleBoth : tooOld ? g_mvc.staleAge : g_mvc.staleDist);
        if (!srcUp)
            ++g_mvc.staleNotSrc;
        g_mvc.staleAgeMs.Add(static_cast<double>(sAge));
        g_mvc.staleDistM.Add(sDist);
        return false;
    }
    const MvKind* sk = me.haveSrc ? MvFindKind(*s, me.src640) : nullptr;
    if (!sk)
    {
        ++g_mvc.rejKind;
        return false;
    }
    const double p = sk->m640[14];
    const double dj0 = static_cast<double>(u.m640[2]) - static_cast<double>(sk->m640[2]);
    const double dj1 = static_cast<double>(u.m640[6]) - static_cast<double>(sk->m640[6]);
    if (!(std::fabs(dj0) <= 0.01) || !(std::fabs(dj1) <= 0.01) || u.m640[12] != 0.0f || u.m640[13] != 0.0f || u.m640[15] != 0.0f ||
        u.m640[14] != sk->m640[14] || !(p != 0.0))
    {
        ++g_mvc.rejFrustum;
        return false;
    }
    if (!MvSameDirection(u.m768, sk->m768))
    {
        ++g_mvc.rejAngle;
        return false;
    }
    if (!model)
    {
        ++g_mvc.rejModel;
        return false;
    }
    ++g_mvc.pass;
    // Step 5's values (value 2: the translation moved by the player's step from S's frame update to the last one).
    const int row = settings::kAerMotionPerEye;
    double n64[3] = {s->t32[0], s->t32[1], s->t32[2]};
    float n848[3] = {s->f832[0], s->f832[1], s->f832[2]};
    if (row == 2)
    {
        double step[3];
        if (MvPlayerStep(s->seq, cur->seq - 1, step))
        {
            for (int k = 0; k < 3; ++k)
            {
                n64[k] += step[k];
                n848[k] = static_cast<float>(n64[k]);
            }
            ++g_mvc.stepUsed;
        }
        else
            ++g_mvc.stepNone;
    }
    float n576[16], n512[16];
    Shear(sk->m768, dj0, dj1, p, n576);
    Shear(sk->m704, dj0, dj1, p, n512);
    const bool write = row > 0 && settings::kTaaPerEyeHistory;
    if (write)
    {
        memcpy(d + 64, n64, sizeof(n64));   // (.w at 88 kept)
        memcpy(d + 848, n848, sizeof(n848)); // (.w at 860 kept)
        memcpy(d + 576, n576, sizeof(n576));
        memcpy(d + 512, n512, sizeof(n512));
        ++g_mvc.written;
    }
    // After: what the GPU gets (the upload's data when written, else what it would get).
    double a64[3];
    float a576[16];
    memcpy(a64, write ? d + 64 : reinterpret_cast<const unsigned char*>(n64), sizeof(a64));
    memcpy(a576, write ? d + 576 : reinterpret_cast<const unsigned char*>(n576), sizeof(a576));
    if (memcmp(a64, n64, sizeof(a64)) == 0)
        ++g_mvc.after64;
    if (memcmp(a576 + 8, sk->m768 + 8, 8 * sizeof(float)) == 0)
        ++g_mvc.after576;
    for (int r = 0; r < 2; ++r)
    {
        const double k = (r ? dj1 : dj0) / p;
        for (int c = 0; c < 4; ++c)
        {
            const double exact = static_cast<double>(sk->m768[r * 4 + c]) + k * static_cast<double>(sk->m768[12 + c]);
            const double ulp = UlpOf(a576[r * 4 + c]);
            if (ulp > 0.0)
                g_mvc.afterUlp = std::fmax(g_mvc.afterUlp, std::fabs(static_cast<double>(a576[r * 4 + c]) - exact) / ulp);
        }
    }
    const double px = MvProbePx(u, u.m576, u.t64, a576, a64);
    if (px >= 0.0)
    {
        g_mvc.shiftSum += px;
        g_mvc.shiftMax = std::fmax(g_mvc.shiftMax, px);
        ++g_mvc.shiftN;
    }
    return write;
}

// VELOCITY G-BUFFER cb2 (diagnostic C; aerconst.h PassBufferStatus): each cb_g_Pass buffer's last upload, lock-free -- one word a
// slot (the buffer's address, the status in the top byte), 8 probes from its hash; when all 8 hold other buffers the first is
// taken over (an old freed address ages out that way). Written only while AER runs.
constexpr int kStatusBits = 10, kStatusSlots = 1 << kStatusBits, kStatusProbes = 8;
constexpr unsigned long long kStatusAddr = (1ull << 56) - 1;
std::atomic<unsigned long long> g_status[kStatusSlots];

unsigned StatusHash(const void* p)
{
    return static_cast<unsigned>((static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(p)) * 0x9E3779B97F4A7C15ull) >> (64 - kStatusBits));
}

void StatusPut(const void* buffer, int status)
{
    const unsigned long long a = static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(buffer)) & kStatusAddr;
    if (!a)
        return;
    const unsigned long long packed = a | (static_cast<unsigned long long>(status & 0xFF) << 56);
    const unsigned h = StatusHash(buffer);
    for (int i = 0; i < kStatusProbes; ++i)
    {
        std::atomic<unsigned long long>& slot = g_status[(h + i) & (kStatusSlots - 1)];
        unsigned long long v = slot.load(std::memory_order_relaxed);
        if (!v && slot.compare_exchange_strong(v, packed, std::memory_order_relaxed))
            return;
        if ((v & kStatusAddr) == a) // (this buffer's slot -- or another thread just put it there)
        {
            if (v != packed)
                slot.store(packed, std::memory_order_relaxed);
            return;
        }
    }
    g_status[h].store(packed, std::memory_order_relaxed);
}

int StatusGet(const void* buffer)
{
    const unsigned long long a = static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(buffer)) & kStatusAddr;
    if (!a)
        return 0;
    const unsigned h = StatusHash(buffer);
    for (int i = 0; i < kStatusProbes; ++i)
    {
        const unsigned long long v = g_status[(h + i) & (kStatusSlots - 1)].load(std::memory_order_relaxed);
        if ((v & kStatusAddr) == a)
            return static_cast<int>(v >> 56);
        if (!v)
            return 0;
    }
    return 0;
}

// (g_mutex) The sample (A3) for one main-view upload: the game's own values (before MV PER EYE writes any).
void SamplePass(const unsigned char* d, const ViewPos* hit, const PassRec* rec, bool first, const float* prev, const float* prevNtp, const float* cur)
{
    bool newFrame = false;
    if (hit->seq != g_s.seq)
    {
        if (g_s.frames >= 8)
            return;
        g_s.seq = hit->seq;
        ++g_s.frames;
        newFrame = true;
    }
    ++g_s.uploads;
    const PassRec* last = FindRec(hit->seq - 1, hit->view);
    const int c = last ? CompareMatrix(prev, last->vp) : 3;
    const int cn = last ? CompareMatrix(prevNtp, last->vntp) : 3;
    ++g_s.vp[c];
    ++g_s.ntp[cn];
    // (2026-12-18, MV PER EYE) The eye check is @64.xyz (doubles) against the @32.xyz of the last frame and the one before, bit
    // for bit: CompareMatrix can't tell the eyes apart (a pair shares its rotation; the IPD, like the jitter, moves only
    // registers 0-1) and its 1e-5 is ~3 cm at 3 km.
    if (last && memcmp(d + 64, last->t32, sizeof(last->t32)) == 0)
        ++g_s.t64Last;
    if (const PassRec* two = FindRec(hit->seq - 2, hit->view); two && memcmp(d + 64, two->t32, sizeof(two->t32)) == 0)
        ++g_s.t64Two;
    if (!first && CompareMatrix(cur, rec->vp) != 0)
        ++g_s.withinFrame;
    if (newFrame && g_s.frames <= 8)
        g_s.tags[g_s.frames - 1] = "=jx?"[c];
}

// COLUMN TRIM (2026-12-20; aerconst.h PassView / ContextView; user: "Trim the right eye's unused columns inside two-view ... build
// this"). With the views' frusta different (the column trim), the per-view fixes that act on the render threads -- the AO copy
// (culltrace.cpp, at the Dispatch), the sun tiles, VRS, the HUD -- need to know which view a pass belongs to. A cb_g_Pass upload
// recognised by its eye position (the ring above) names its view; kept per (context, buffer) -- what a later dispatch on that
// context reading that buffer sees: the last upload into it on that context (a deferred context records its own) -- and per
// context (the last recognised one there). Two-view stereo only; an upload not recognised (a shadow pass, a flat frame) clears
// its (context, buffer) entry. Small tables under their own lock; nothing in the game's data is touched.
std::mutex g_pvMutex;
struct PvEntry
{
    const void* ctx = nullptr;
    const void* buf = nullptr;
    int view = -1;
    unsigned long long seq = 0;
};
constexpr int kPvEntries = 64, kPvContexts = 32;
PvEntry g_pv[kPvEntries];             // (g_pvMutex) per (context, buffer)
PvEntry g_pvCtx[kPvContexts];         // (g_pvMutex) per context (buf unused)
unsigned long long g_pvSeq = 0;       // (g_pvMutex)
std::atomic<bool> g_pvAny{false};     // some entry was ever written (the readers' quick no)
std::atomic<long long> g_pvNoted{0};  // uploads recorded (10 s, the census line's "views" count)

PvEntry* PvSlot(PvEntry* table, int n, const void* ctx, const void* buf)
{
    PvEntry* oldest = &table[0];
    for (int i = 0; i < n; ++i)
    {
        if (table[i].ctx == ctx && table[i].buf == buf)
            return &table[i];
        if (table[i].seq < oldest->seq)
            oldest = &table[i];
    }
    return oldest;
}

// bufferOnly (2026-12-24, review: the AER scope-render labelling was documented as "buffer table only" but wrote view 0 into the
// context table and the census count too): the (context, buffer) entry alone -- the context table (ContextView) and g_pvNoted untouched.
void NotePassView(const void* ctx, const void* buf, int view, bool bufferOnly = false)
{
    if (!ctx)
        return;
    std::lock_guard<std::mutex> lock(g_pvMutex);
    ++g_pvSeq;
    if (buf)
    {
        PvEntry* e = PvSlot(g_pv, kPvEntries, ctx, buf);
        *e = PvEntry{ctx, buf, view, g_pvSeq};
    }
    if (!bufferOnly && (view == 0 || view == 1)) // (2026-12-24, SCOPE RENDER: the AER "not the eye" 2 stays out of the context table)
    {
        PvEntry* c = PvSlot(g_pvCtx, kPvContexts, ctx, nullptr);
        *c = PvEntry{ctx, nullptr, view, g_pvSeq};
        g_pvNoted.fetch_add(1, std::memory_order_relaxed);
    }
    g_pvAny.store(true, std::memory_order_relaxed);
}

// Returns the upload's status for diagnostic C (PassBufferStatus): 3 not a main-view upload, 1 rewritten (MV PER EYE), 2 not.
// (2026-12-20, COLUMN TRIM) *viewOut: the two-view view the upload was recognised as (0 main, 1 second), -1 otherwise.
int PassUpload(unsigned char* d, int* viewOut)
{
    *viewOut = -1;
    g_passSeen.fetch_add(1, std::memory_order_relaxed);
    double eye[3];
    memcpy(eye, d, sizeof(eye));
    if (!std::isfinite(eye[0]) || !std::isfinite(eye[1]) || !std::isfinite(eye[2]))
        return 3;
    // DLSS / DLAA (2026-12-18; dlss.cpp): the pass constants of the TAA's view, on this recording thread -- the last ones before
    // the TAA draw are its cb2 (clipZToViewZ @320 turns the TAA's linear depth back into device Z). In stereo only an upload
    // matched to a view's position below (not a shadow pass's); flat has no views to match them against: every one.
    const bool dlssWanted = dlss::Wanted();
    if (dlssWanted)
    {
        float fr[4];
        if (!stereo::ViewFrustum(0, fr, nullptr))
            dlss::NotePassConstants(d, kPassSize);
    }
    // (MV PER EYE) Where this upload is recorded: AER, two-view, or neither (flat -- the ring keeps entries from the last stereo).
    float mvFr[4];
    bool mvAer = false;
    const bool mvStereo = stereo::ViewFrustum(0, mvFr, &mvAer);
    std::lock_guard<std::mutex> lock(g_mutex);
    const ViewPos* hit = nullptr;
    for (const ViewPos& r : g_ring)
    {
        if (!r.seq)
            continue;
        const double dist = std::fmax(std::fabs(r.pos[0] - eye[0]), std::fmax(std::fabs(r.pos[1] - eye[1]), std::fabs(r.pos[2] - eye[2])));
        if (dist < 1e-3)
        {
            if (!hit || r.seq > hit->seq)
                hit = &r;
        }
        else if (dist < g_passMissBest)
            g_passMissBest = dist;
    }
    if (!hit)
        return 3;
    if (mvStereo && !mvAer && !hit->aer)
        *viewOut = hit->view; // (COLUMN TRIM: two-view, this view's pass constants)
    g_passMain.fetch_add(1, std::memory_order_relaxed);
    if (dlssWanted)
        dlss::NotePassConstants(d, kPassSize); // (DLSS / DLAA, above: a stereo view's; dlss.cpp keeps a thread-local copy, no lock)
    float prev[16], prevNtp[16], cur[16], curNtp[16];
    memcpy(prev, d + 512, sizeof(prev));
    memcpy(prevNtp, d + 576, sizeof(prevNtp));
    memcpy(cur, d + 704, sizeof(cur));
    memcpy(curNtp, d + 768, sizeof(curNtp));
    PassRec* rec = FindRec(hit->seq, hit->view);
    bool first = false;
    if (!rec)
    {
        rec = &g_rec[g_recNext];
        g_recNext = (g_recNext + 1) % 8;
        rec->seq = hit->seq;
        rec->view = hit->view;
        memcpy(rec->vp, cur, sizeof(cur));
        memcpy(rec->vntp, curNtp, sizeof(curNtp));
        memcpy(rec->t32, d + 32, sizeof(rec->t32)); // (MV PER EYE: the sample's bit-exact @64 check)
        first = true;
    }
    if (g_s.active)
        SamplePass(d, hit, rec, first, prev, prevNtp, cur);
    // AER: MOTION VECTORS PER EYE (above): after the sample and DLSS's copy; only while stereo runs in the ring entry's mode.
    if (!mvStereo || hit->aer != mvAer)
        return 2;
    return MvUpload(d, hit) ? 1 : 2;
}

void FrameUpload(const unsigned char* d)
{
    g_frameSeen.fetch_add(1, std::memory_order_relaxed);
    float t = 0.0f, ratio = 0.0f;
    memcpy(&t, d, sizeof(t));
    memcpy(&ratio, d + 1440, sizeof(ratio));
    if (!std::isfinite(t) || !(ratio > 0.05f && ratio <= 1.01f))
        return;
    g_frameOk.fetch_add(1, std::memory_order_relaxed);
    {
        float ry = 0.0f; // (TAA SETTINGS: m_DynamicResolutionRatio .x / .y)
        memcpy(&ry, d + 1444, sizeof(ry));
        g_dynRatio[0].store(ratio, std::memory_order_relaxed);
        g_dynRatio[1].store(ry, std::memory_order_relaxed);
    }
    if (!g_sampling.load(std::memory_order_relaxed))
        return;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_s.active || g_s.frameN >= 8 || t == g_s.time)
        return;
    g_s.time = t;
    memcpy(g_s.fog[g_s.frameN], d + 992, sizeof(g_s.fog[0]));
    memcpy(g_s.aa[g_s.frameN], d + 1424, sizeof(g_s.aa[0]));
    ++g_s.frameN;
}

void TaaUpload(unsigned char* d)
{
    g_taaSeen.fetch_add(1, std::memory_order_relaxed);
    float f[48];
    memcpy(f, d, sizeof(f));
    if (!(f[20] >= 16.0f && f[21] >= 16.0f && Near1(f[20], f[22]) && Near1(f[21], f[23]) && Near1(f[24], f[26]) && Near1(f[25], f[27])))
        return;
    g_taaOk.fetch_add(1, std::memory_order_relaxed);
    const bool aer = AerNow();
    if (aer)
        g_taaAer.fetch_add(1, std::memory_order_relaxed);
    JitterCheck(f, aer); // (TAA JITTER CHECK AND TAA SETTINGS: as the game wrote them, before B1 below)
    if (g_sampling.load(std::memory_order_relaxed))
    {
        const int eye = aer ? taa::AerRenderEye() : -2; // (taa.cpp's own lock: taken before ours)
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_s.active && g_s.taaN < 8)
        {
            memcpy(g_s.jit[g_s.taaN], f + 28, sizeof(g_s.jit[0]));
            g_s.taaEye[g_s.taaN] = eye;
            ++g_s.taaN;
            memcpy(g_s.maxDepth, f + 40, sizeof(g_s.maxDepth));
            memcpy(g_s.fullRes, f + 20, sizeof(g_s.fullRes));
        }
    }
    // B1: AER: TAA IGNORES MOTION VECTORS -- every pixel takes the (per-eye) camera reprojection.
    if (aer && settings::kAerTaaNoMotion)
    {
        const float zero = 0.0f;
        memcpy(d + 160, &zero, sizeof(zero));
        if (!(std::isfinite(f[42]) && f[42] != 0.0f))
        {
            const float one = 1.0f;
            memcpy(d + 168, &one, sizeof(one));
        }
        g_taaChanged.fetch_add(1, std::memory_order_relaxed);
    }
    // DLSS / DLAA (2026-12-18; dlss.cpp): the recognised TAA constants as the GPU gets them, on this recording thread -- the last
    // ones before the TAA draw are the run's: its sizes, the reprojection matrix and the sky threshold for the motion-vector pass,
    // HdrEnabled. (2026-12-18, DLSS IN AER: DLSS runs in AER too.) After B1 on purpose: with "AER: TAA ignores motion vectors" on,
    // DLSS's motion pass takes every pixel as sky -- the camera's motion only, as the game's TAA then -- so that row stays the
    // A/B for DLSS's motion as well ("AER: motion vectors per eye" is unused under it; dlss.cpp's 10 s line and note say so).
    if (dlss::Wanted())
        dlss::NoteTaaConstants(d, kTaaSize);
    if (fs::CaptureWanted())
        fs::NoteTaaConstants(d, kTaaSize); // (FRAME SYNTHESIS, fs.h 2026-12-19: the run's sizes for the depth capture)
}

// SSBN POSITIONS VS THE FRUSTUM (2026-12-18, diagnostic only; the row trim's AO check, user: "Trim it next"). Why: the
// bent-normal AO (SSBN_Compute*_cs, run instead of SSBC at the top AO settings) rebuilds view positions with a scale AND an
// offset -- `mad r3.xy, uv, ViewPosFromUV.xy, ViewPosFromUV.zw` (@160; SSBN_ComputeHigh_cs.asm 241, z = -1, times depth) and
// back with UVFromViewPos (@176; 297-298, 318-319) -- where SSBC has none (nvg.cpp's SSBC AO: EYE'S FRUSTUM patches a copy of
// that one). Whether the game fills these offsets from the view's real projection (off-centre: trimmed two-view, AER's exact
// frusta) or from a FOV (centred) isn't known -- no decompile of their builder. What: a line whenever the pair changes (by
// more than 1e-3, relative; the last two lines' values remembered, so AER's alternating eyes aren't changes; at most every
// 2 s, 40 a session), with stereo::ViewFrustum(0) {hl, hr, vb, vt} and what an off-centre projection would give, r =
// DynamicResolutionRatio @128: ViewPosFromUV = ((hr-hl)/r, -(vt-vb)/r, hl, vt), UVFromViewPos = (-r/(hr-hl), r/(vt-vb),
// -r hl/(hr-hl), r vt/(vt-vb)) -- and which the game's .zw match: the eye's frustum, a centred one (-(hr-hl)/2, (vt-vb)/2 and
// r/2, r/2), or neither (then the layout or the signs above are wrong: the raw values tell). Nothing is written: if SSBN turns
// out centred, the fix is its .zw at upload (@168 / @172, @184 / @188), as B3 rewrites @292.
struct SsbnSeen
{
    bool have = false;
    float v[8] = {};
};
std::mutex g_ssbnMutex;
SsbnSeen g_ssbnSeen[2]; // (g_ssbnMutex) the last two lines' values
int g_ssbnNext = 0, g_ssbnLines = 0;
unsigned long long g_ssbnAt = 0;

bool NearRel(float a, float b, float tol)
{
    if (a == b || (std::isnan(a) && std::isnan(b)))
        return true;
    return std::fabs(a - b) <= tol * std::fmax(1.0f, std::fmax(std::fabs(a), std::fabs(b)));
}

void SsbnPositionsLog(const float* f)
{
    float v[8]; // ViewPosFromUV @160..@175, UVFromViewPos @176..@191
    memcpy(v, f + 40, sizeof(v));
    {
        std::lock_guard<std::mutex> lock(g_ssbnMutex);
        if (g_ssbnLines >= 40)
            return;
        for (const SsbnSeen& s : g_ssbnSeen)
        {
            bool same = s.have;
            for (int i = 0; i < 8 && same; ++i)
                same = NearRel(s.v[i], v[i], 1e-3f);
            if (same)
                return;
        }
        const unsigned long long now = GetTickCount64();
        if (g_ssbnAt && now - g_ssbnAt < 2000)
            return;
        g_ssbnAt = now;
        ++g_ssbnLines;
        SsbnSeen& s = g_ssbnSeen[g_ssbnNext];
        g_ssbnNext ^= 1;
        s.have = true;
        memcpy(s.v, v, sizeof(v));
    }
    const float r = f[32];
    float fr[4] = {};
    bool aer = false;
    if (!stereo::ViewFrustum(0, fr, &aer))
    {
        BPVR_LOG("SSBN positions: ViewPosFromUV (%g %g %g %g), UVFromViewPos (%g %g %g %g), dynamic resolution %g -- no stereo frustum now", v[0], v[1], v[2],
                 v[3], v[4], v[5], v[6], v[7], r);
        return;
    }
    const float hl = fr[0], hr = fr[1], vb = fr[2], vt = fr[3], w = hr - hl, h = vt - vb;
    if (!(w > 1e-4f) || !(h > 1e-4f) || !(r > 0.0f))
        return;
    const float eye[8] = {w / r, -h / r, hl, vt, -r / w, r / h, -r * hl / w, r * vt / h};
    const float cen[4] = {-w * 0.5f, h * 0.5f, r * 0.5f, r * 0.5f}; // (the .zw of a centred frustum of the same spans)
    const bool centredNow = NearRel(hl, -w * 0.5f, 1e-4f) && NearRel(vt, h * 0.5f, 1e-4f);
    const bool isEye = NearRel(v[2], eye[2], 0.01f) && NearRel(v[3], eye[3], 0.01f) && NearRel(v[6], eye[6], 0.01f) && NearRel(v[7], eye[7], 0.01f);
    const bool isCen = NearRel(v[2], cen[0], 0.01f) && NearRel(v[3], cen[1], 0.01f) && NearRel(v[6], cen[2], 0.01f) && NearRel(v[7], cen[3], 0.01f);
    const char* verdict = centredNow ? (isEye ? "the frustum is centred now: as expected, but this can't tell (needs the trim / AER)"
                                              : "the frustum is centred now and the .zw aren't as expected: the layout or the signs differ (raw values)")
                          : isEye ? "the EYE'S (off-centre) frustum: SSBN is right"
                          : isCen ? "a CENTRED frustum: SSBN needs its .zw rewritten at upload"
                                  : "neither: the layout or the signs differ (raw values)";
    BPVR_LOG("SSBN positions (%s): ViewPosFromUV (%g %g %g %g), UVFromViewPos (%g %g %g %g), dynamic resolution %g; frustum {%g %g %g %g} -> off-centre would "
             "be (%g %g %g %g) / (%g %g %g %g); .zw match %s",
             aer ? "AER" : "two-view", v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], r, hl, hr, vb, vt, eye[0], eye[1], eye[2], eye[3], eye[4], eye[5],
             eye[6], eye[7], verdict);
}

void BentUpload(unsigned char* d)
{
    g_bentSeen.fetch_add(1, std::memory_order_relaxed);
    float f[80];
    memcpy(f, d, sizeof(f));
    if (!(Near1(f[32], f[33]) && f[56] >= 8.0f && f[57] >= 8.0f && Near1(f[56], f[58]) && Near1(f[57], f[59]) && std::isfinite(f[65]) && f[65] > 0.0f))
        return;
    g_bentOk.fetch_add(1, std::memory_order_relaxed);
    SsbnPositionsLog(f); // (SSBN POSITIONS VS THE FRUSTUM: read only, before B3 below; 2026-12-18)
    uint32_t useTemporal = 0;
    memcpy(&useTemporal, d + 292, sizeof(useTemporal));
    if (useTemporal)
        g_bentTemporal.fetch_add(1, std::memory_order_relaxed);
    const bool aer = AerNow();
    if (aer)
        g_bentAer.fetch_add(1, std::memory_order_relaxed);
    // B3: AER: BENT-NORMAL HISTORY OFF -- the AO keeps no cross-eye history (the per-eye TAA smooths its noise).
    if (aer && settings::kAerSsbnTemporalOff && useTemporal)
    {
        const uint32_t zero = 0;
        memcpy(d + 292, &zero, sizeof(zero));
        g_bentChanged.fetch_add(1, std::memory_order_relaxed);
    }
}

const char* Parity(int even, int odd) { return even && odd ? "even and odd" : even ? "even" : odd ? "odd" : "no"; }

void PrintSample(const Sample& s)
{
    static int lines = 0;
    if (lines >= 60)
        return;
    ++lines;
    // Pass constants.
    char tags[9];
    memcpy(tags, s.tags, sizeof(tags));
    for (int i = 0; i < 8; ++i)
        if (!tags[i])
            tags[i] = i < s.frames ? '?' : '.';
    tags[8] = 0;
    // (2026-12-18, MV PER EYE) Which frame the previous camera is: @64.xyz = an @32.xyz bit for bit (SamplePass) -- registers 0-1
    // differing (j) can be the jitter or, in AER, the eyes' IPD (a pair shares its rotation), so those verdicts can't tell.
    BPVR_LOG("pass constants (%s; %s, %d frames, %d main-view uploads): m_PrevFrameViewProj = the last frame's m_ViewProj in %d, registers 0-1 "
             "only (jitter%s) %d, otherwise different %d, no last frame %d; m_PrevViewNoTranslationProj vs m_ViewNoTranslationProj: = %d, registers "
             "0-1 only %d, different %d; per frame (= j x ?) %s; current matrices differing within a frame: %d uploads; @64 m_PrevViewTranslationPrecise "
             "= @32 of the last frame (seq-1%s) bit-exact in %d, of the one before (seq-2%s) in %d",
             s.why, s.aer ? "AER" : "two-view", s.frames, s.uploads, s.vp[0], s.aer ? " or the eyes' IPD" : "", s.vp[1], s.vp[2], s.vp[3], s.ntp[0], s.ntp[1],
             s.ntp[2], tags, s.withinFrame, s.aer ? ", the other eye" : "", s.t64Last, s.aer ? ", the same eye" : "", s.t64Two);
    // Frame constants: the fog jitter's period.
    char fog[400] = "", aa[260] = "";
    int fa = 0, aa2 = 0;
    for (int i = 0; i < s.frameN; ++i)
    {
        Append(fog, sizeof(fog), &fa, "%s(%.3g %.3g %.3g %.3g)", i ? " " : "", s.fog[i][0], s.fog[i][1], s.fog[i][2], s.fog[i][3]);
        Append(aa, sizeof(aa), &aa2, "%s(%.3f %.3f)", i ? " " : "", s.aa[i][0], s.aa[i][1]);
    }
    int period = 0;
    for (int p = 1; p <= 4 && !period; p *= 2)
    {
        if (s.frameN < p + 2)
            break;
        bool ok = true;
        for (int i = 0; i + p < s.frameN && ok; ++i)
            ok = memcmp(s.fog[i], s.fog[i + p], sizeof(s.fog[i])) == 0;
        if (ok)
            period = p;
    }
    char periodText[48];
    if (period == 1)
        snprintf(periodText, sizeof(periodText), "the same every frame");
    else if (period > 1)
        snprintf(periodText, sizeof(periodText), "repeats every %d frames", period);
    else
        snprintf(periodText, sizeof(periodText), "no repeat within %d frames", s.frameN);
    BPVR_LOG("frame constants (%s, %d frames): fog TemporalJitter %s -- %s; AA jitter %s", s.why, s.frameN, s.frameN ? fog : "(none seen)", periodText,
             s.frameN ? aa : "(none seen)");
    // TAA constants.
    char jit[400] = "";
    int ja = 0;
    for (int i = 0; i < s.taaN; ++i)
        Append(jit, sizeof(jit), &ja, "%s(%.3f %.3f%s)", i ? " " : "", s.jit[i][0], s.jit[i][1],
               s.taaEye[i] == 0 ? " L" : s.taaEye[i] == 1 ? " R" : s.taaEye[i] == -1 ? " ?" : "");
    const float thr = s.maxDepth[2] != 0.0f ? s.maxDepth[0] / s.maxDepth[2] : 0.0f;
    BPVR_LOG("TAA constants (%s, %d runs): MaxViewDepthParams %g %g %g %g (motion vectors only nearer than %g), full res %.0fx%.0f, SubPixelJitter %s%s", s.why,
             s.taaN, s.maxDepth[0], s.maxDepth[1], s.maxDepth[2], s.maxDepth[3], thr, s.fullRes[0], s.fullRes[1], s.taaN ? jit : "(none seen)",
             settings::kAerTaaNoMotion && s.aer ? " (as the game wrote them: \"AER: TAA ignores motion vectors\" changes .x after this)" : "");
}

} // namespace

// ---- A1 ----
void ReadNames(const unsigned char* base)
{
    if (!base || g_passCount.load() > 0)
        return;
    static RawHit hits[512];
    const int n = ReadRaw(base, hits, 512);
    if (n < 0)
    {
        BPVR_LOG("temporal passes: reading the shader container file's exports faulted -- no census");
        return;
    }
    int count = 0, aliases = 0;
    int perGroup[kGroups] = {};
    for (int i = 0; i < n; ++i)
    {
        int same = -1;
        for (int k = 0; k < count && same < 0; ++k)
            if (g_pass[k].id == hits[i].id && g_pass[k].size == hits[i].size)
                same = k;
        if (same >= 0)
        {
            ++g_pass[same].aliases;
            ++aliases;
            continue;
        }
        if (count >= kMaxPasses)
            break;
        Pass& p = g_pass[count++];
        p.id = hits[i].id;
        p.size = hits[i].size;
        p.group = hits[i].group;
        strncpy_s(p.name, hits[i].name, _TRUNCATE);
        ++perGroup[p.group];
    }
    g_passCount.store(count, std::memory_order_release);
    char groups[600] = "";
    int at = 0;
    for (int g = 0; g < kGroups; ++g)
        Append(groups, sizeof(groups), &at, "%s%s %d", g ? ", " : "", kGroupNames[g], perGroup[g]);
    BPVR_LOG("temporal passes: %d census shaders named from the container file (%d more names share their bytecode): %s", count, aliases, groups);
}

void OnShaderMade(const void* code, size_t size, void* shader)
{
    if (!shader)
        return;
    const int n = g_passCount.load(std::memory_order_acquire);
    int idx = -1;
    if (n > 0 && code && size >= 20)
    {
        uint64_t id = 0;
        memcpy(&id, static_cast<const unsigned char*>(code) + 4, sizeof(id));
        for (int k = 0; k < n && idx < 0; ++k)
            if (g_pass[k].id == id && g_pass[k].size == size)
                idx = k;
    }
    if (idx >= 0)
    {
        Put(shader, idx);
        const int made = g_pass[idx].objects.fetch_add(1, std::memory_order_relaxed) + 1;
        g_anyTracked.store(true, std::memory_order_release);
        static std::atomic<int> logged{0};
        if (logged.fetch_add(1, std::memory_order_relaxed) < 120)
            BPVR_DETAIL("temporal passes: %s made (%p)%s", g_pass[idx].name, shader, made > 1 ? " -- again" : "");
    }
    else if (g_anyTracked.load(std::memory_order_relaxed) && Lookup(shader) >= 0)
        Put(shader, -1); // (another shader at an address a census pass had: no longer counted as it)
}

void OnShaderBound(void* shader)
{
    if (!shader || !g_anyTracked.load(std::memory_order_relaxed))
        return;
    const int v = Lookup(shader);
    if (v >= 0)
        g_pass[v].binds.fetch_add(1, std::memory_order_relaxed);
}

// TAA HISTORY IN MOTION (aerconst.h): group 0 = the "TemporalAA_" prefix; only its pixel shaders.
const char* TaaPixelShaderName(const void* code, size_t size)
{
    const int n = g_passCount.load(std::memory_order_acquire);
    if (n <= 0 || !code || size < 20)
        return nullptr;
    uint64_t id = 0;
    memcpy(&id, static_cast<const unsigned char*>(code) + 4, sizeof(id));
    for (int k = 0; k < n; ++k)
        if (g_pass[k].group == 0 && g_pass[k].id == id && g_pass[k].size == size)
        {
            const size_t len = strnlen(g_pass[k].name, sizeof(g_pass[k].name));
            return len > 3 && strcmp(g_pass[k].name + len - 3, "_ps") == 0 ? g_pass[k].name : nullptr;
        }
    return nullptr;
}

// ---- A3 / B ----
bool Watches(unsigned byteWidth) { return byteWidth == kPassSize || byteWidth == kFrameSize || byteWidth == kTaaSize || byteWidth == kBentSize; }

void OnUpload(unsigned byteWidth, void* data, const void* dst, const void* ctx)
{
    if (!data)
        return;
    unsigned char* d = static_cast<unsigned char*>(data);
    switch (byteWidth)
    {
    case kPassSize:
    {
        int view = -1;
        const int status = PassUpload(d, &view);
        // COLUMN TRIM (2026-12-20, above): which view this context's copy of this buffer now holds -- only while the column trim is
        // on (the only time the per-view fixes ask; an entry left from an earlier trim is overwritten by the first uploads after it).
        if (ctx && stereo::ColumnTrim())
            NotePassView(ctx, dst, view);
        // SCOPE RENDER (2026-12-24, review: "every SSBC dispatch is given the main eye's off-centre AO shader copy. That includes the
        // scope view's AO pass") In AER while our scope output is live: this buffer's pass named for the SSBC AO copy -- 0 an upload
        // matched to the AER eye (status 1 / 2), 2 any other (our scope view's, centred: the game's own AO). Buffer table only
        // (bufferOnly): the context table (ContextView: hudeye / suntiles / vrs) and the census count stay the column trim's.
        else if (ctx && scoperender::LiveSize() > 0)
        {
            float fr[4];
            bool aer = false;
            if (stereo::ViewFrustum(0, fr, &aer) && aer)
                NotePassView(ctx, dst, status == 3 ? 2 : 0, true);
        }
        if (g_mvDiag.load(std::memory_order_relaxed)) // (MV PER EYE, diagnostic C, while AER runs: this buffer's last upload; an
        {                                             // upload while this thread's targets are the G-buffer, rendersize.cpp)
            if (dst)
                StatusPut(dst, status);
            rendersize::OnMvPassUpload(status);
        }
        break;
    }
    case kFrameSize: FrameUpload(d); break;
    case kTaaSize: TaaUpload(d); break;
    case kBentSize: BentUpload(d); break;
    default: break;
    }
}

void NoteViews(uintptr_t mainView, uintptr_t secondView, bool aer, int eye)
{
    double p[3] = {}, q[3] = {}, pl[3] = {};
    const bool okMain = mainView && game::ReadBytes(mainView + game::kViewPose, p, sizeof(p));
    const bool okSecond = !aer && secondView && game::ReadBytes(secondView + game::kViewPose, q, sizeof(q));
    // (2026-12-18, MV PER EYE value 2 and its line) the local player's position this frame update: entity +0x20, as stereo.cpp
    // reads it (game thread, a data read).
    const uintptr_t lp = game::ReadGate().localPlayer;
    const bool okPlayer = lp && game::ReadBytes(lp + 0x20, pl, sizeof(pl)) && std::isfinite(pl[0]) && std::isfinite(pl[1]) && std::isfinite(pl[2]);
    std::lock_guard<std::mutex> lock(g_mutex);
    ++g_seq;
    if (okMain)
    {
        ViewPos& r = g_ring[g_ringNext];
        g_ringNext = (g_ringNext + 1) % kRing;
        r.seq = g_seq;
        r.view = 0;
        r.eye = aer ? eye : 0;
        r.aer = aer;
        memcpy(r.pos, p, sizeof(p));
        r.havePlayer = okPlayer;
        memcpy(r.player, pl, sizeof(pl));
    }
    if (okSecond)
    {
        ViewPos& r = g_ring[g_ringNext];
        g_ringNext = (g_ringNext + 1) % kRing;
        r.seq = g_seq;
        r.view = 1;
        r.eye = 1;
        r.aer = false;
        memcpy(r.pos, q, sizeof(q));
        r.havePlayer = okPlayer;
        memcpy(r.player, pl, sizeof(pl));
    }
}

void OnPresent()
{
    const unsigned long long now = GetTickCount64();
    float fr[4];
    bool aer = false;
    const bool stereoOn = stereo::ViewFrustum(0, fr, &aer);
    aer = stereoOn && aer;
    g_mvDiag.store(aer, std::memory_order_relaxed); // (MV PER EYE: MvDiagActive -- diagnostic C and the status table run only in AER)

    // ---- A1: the census window ----
    static int framesAer = 0, framesTwo = 0, framesFlat = 0;
    ++(stereoOn ? (aer ? framesAer : framesTwo) : framesFlat);
    static unsigned long long windowFrom = 0, censusAt = 0;
    static char censusWhy[40] = "";
    static bool wasStereo = false, wasAer = false;
    static unsigned long long sampleAt = 0, lastSample = 0;
    static char sampleWhy[40] = "";
    static int samples = 0;
    if (!windowFrom)
    {
        windowFrom = now;
        censusAt = now + 30000;
    }
    if (stereoOn && (!wasStereo || aer != wasAer))
    {
        const char* why = !wasStereo ? (aer ? "stereo started, AER" : "stereo started, two-view") : aer ? "AER switched on" : "AER switched off";
        // The running window is logged as it is (its frame counts say what it covered); the new one 5 s from now.
        if (now - windowFrom >= 3000)
            CensusLine("before the switch", now - windowFrom, framesAer, framesTwo, framesFlat);
        else
            for (int k = 0, n = g_passCount.load(); k < n; ++k)
                g_pass[k].binds.store(0, std::memory_order_relaxed);
        framesAer = framesTwo = framesFlat = 0;
        windowFrom = now;
        censusAt = now + 5000;
        snprintf(censusWhy, sizeof(censusWhy), "%s", why);
        snprintf(sampleWhy, sizeof(sampleWhy), "%s", why);
        sampleAt = now + 2000;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            MvClearLocked(); // (MV PER EYE: a stereo start / AER switch begins the store anew)
        }
    }
    wasStereo = stereoOn;
    wasAer = aer;
    if (now >= censusAt)
    {
        CensusLine(censusWhy, now - windowFrom, framesAer, framesTwo, framesFlat);
        framesAer = framesTwo = framesFlat = 0;
        windowFrom = now;
        censusAt = now + 30000;
        censusWhy[0] = 0;
    }

    // ---- A3: samples ----
    if (stereoOn && !sampleAt && !g_sampling.load() && lastSample && now - lastSample >= 60000)
    {
        sampleAt = now;
        snprintf(sampleWhy, sizeof(sampleWhy), "every 60 s");
    }
    if (sampleAt && now >= sampleAt && !g_sampling.load())
    {
        sampleAt = 0;
        if (stereoOn && samples < 60)
        {
            ++samples;
            lastSample = now;
            std::lock_guard<std::mutex> lock(g_mutex);
            g_s = Sample{};
            g_s.active = true;
            g_s.startMs = now;
            g_s.aer = aer;
            snprintf(g_s.why, sizeof(g_s.why), "%s", sampleWhy);
            g_sampling.store(true);
        }
    }
    if (g_sampling.load())
    {
        Sample s;
        bool done = false;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            done = (g_s.frames >= 8 && g_s.frameN >= 8 && g_s.taaN >= 8) || now - g_s.startMs > 4000;
            if (done)
            {
                s = g_s;
                g_s.active = false;
                g_sampling.store(false);
            }
        }
        if (done)
            PrintSample(s);
    }

    // ---- TAA SETTINGS (2026-12-18): at a change (looked at once a second, at most a line every 2 s) and every 60 s, in stereo ----
    {
        static unsigned long long nextLook = 0, lastLine = 0;
        static TaaVals logged;
        static float loggedRatio[2] = {-1.0f, -1.0f};
        static int lines = 0;
        if (stereoOn && now >= nextLook && lines < 400)
        {
            nextLook = now + 1000;
            TaaVals cur;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                cur = g_taaVals;
            }
            const float ratio[2] = {g_dynRatio[0].load(std::memory_order_relaxed), g_dynRatio[1].load(std::memory_order_relaxed)};
            const bool changed = cur.have && (!SameVals(cur, logged) || std::fabs(ratio[0] - loggedRatio[0]) > 1e-4f || std::fabs(ratio[1] - loggedRatio[1]) > 1e-4f);
            const bool periodic = cur.have && (!lastLine || now - lastLine >= 60000);
            if ((changed && (!lastLine || now - lastLine >= 2000)) || periodic)
            {
                ++lines;
                lastLine = now;
                logged = cur;
                loggedRatio[0] = ratio[0];
                loggedRatio[1] = ratio[1];
                BPVR_LOG("TAA settings (%s, %s): LowResSize %.0fx%.0f, FullResSize %.0fx%.0f, RejectionAvoidanceMax %g (inv %g), MinLiveColor near %g / "
                         "far %g (distances %g / %g), cb_g_Frame m_DynamicResolutionRatio %g %g%s",
                         changed ? "changed" : "every 60 s", aer ? "AER" : "two-view", cur.low[0], cur.low[1], cur.full[0], cur.full[1], cur.ram,
                         cur.ramInv, cur.liveNear, cur.liveFar, cur.liveNearDist, cur.liveFarDist, ratio[0], ratio[1],
                         lines == 400 ? " -- the last of these lines this session" : "");
            }
        }
    }

    // ---- TAA JITTER CHECK (2026-12-18): every 10 s in stereo (two-view and AER) ----
    {
        static unsigned long long nextCheck = 0;
        static int checkLines = 0;
        if (!nextCheck)
            nextCheck = now + 10000;
        if (now >= nextCheck)
        {
            nextCheck = now + 10000;
            const long long eq = g_jcEqual.exchange(0), behind = g_jcBehind.exchange(0), ahead = g_jcAhead.exchange(0), other = g_jcOther.exchange(0),
                            noRun = g_jcNoRun.exchange(0), noCopy = g_jcNoCopy.exchange(0), noEye = g_jcNoEye.exchange(0),
                            noScale = g_jcNoScale.exchange(0), same = g_jcEyesSame.exchange(0), differ = g_jcEyesDiffer.exchange(0);
            int pending = 0;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                for (const JitView& v : g_jit)
                    pending += v.havePending ? 1 : 0;
            }
            if (stereoOn && checkLines < 1000 && eq + behind + ahead + other + noRun + noCopy + noEye + noScale > 0)
            {
                ++checkLines;
                char eyes[120] = "", waiting[64] = "";
                if (!aer)
                    snprintf(eyes, sizeof(eyes), "; both eyes' TAA jitter the same in %lld of %lld frames", same, same + differ);
                if (pending)
                    snprintf(waiting, sizeof(waiting), " (+%d waiting for their view's next run)", pending);
                BPVR_LOG("TAA jitter check (10 s, %s): the jitter each run's frame was rendered with vs the TAA's SubPixelJitter: equal %lld, one "
                         "pattern step off %lld (rendered with the previous step's %lld, the next step's %lld), other %lld%s; unknown %lld (the TAA "
                         "constants not written inside a TAA run on that thread %lld, no scene renderer copy %lld, the AER frame's eye not "
                         "recognised %lld, no low-res size %lld)%s%s",
                         aer ? "AER" : "two-view", eq, behind + ahead, behind, ahead, other, waiting, noRun + noCopy + noEye + noScale, noRun, noCopy,
                         noEye, noScale, eyes, checkLines == 1000 ? " -- the last of these lines this session" : "");
            }
        }
    }

    // ---- AER: MOTION VECTORS PER EYE (2026-12-18): every 10 s step 8's proof line (AER; Event for 30 lines, then Detail, at most
    // 1000) and diagnostic A's (two-view, at most 60); the row's note every frame (it follows the settings at once) ----
    {
        static unsigned long long nextMv = 0;
        static int aerLines = 0, twoLines = 0, framesLines = 0;
        static long long noteN = -1, noteWritten = 0; // the last window's, -1 = it wasn't AER
        if (!nextMv)
            nextMv = now + 10000;
        if (now >= nextMv)
        {
            nextMv = now + 10000;
            MvCounts c;
            char kinds[2][64] = {};
            bool src[2] = {};
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                c = g_mvc;
                g_mvc = MvCounts{};
                for (int e = 0; e < 2; ++e)
                {
                    MvKindsText(e, kinds[e], sizeof(kinds[e]));
                    src[e] = g_mv[e].haveSrc;
                }
            }
            noteN = aer ? c.n : -1;
            noteWritten = c.written;
            char w844[64], w860[64];
            MvValuesText(c.w844, c.w844n, w844, sizeof(w844));
            MvValuesText(c.w860, c.w860n, w860, sizeof(w860));
            if (c.n > 0 && aerLines < 1000)
            {
                ++aerLines;
                const int row = settings::kAerMotionPerEye;
                const char* how = !row                            ? "off: would patch"
                                  : !settings::kTaaPerEyeHistory ? (row == 2 ? "Same eye + player, 'TAA history per eye' off: would patch"
                                                                             : "Same eye, 'TAA history per eye' off: would patch")
                                  : row == 2                      ? "Same eye + player"
                                                                  : "Same eye";
                char passed[48] = "", shift[64] = "-", move[64] = "-", step[96] = "", neither[360] = "";
                if (c.written && c.written != c.pass)
                    snprintf(passed, sizeof(passed), "; %lld passed the checks", c.pass);
                if (c.shiftN)
                    snprintf(shift, sizeof(shift), "avg %.1f / max %.1f px", c.shiftSum / c.shiftN, c.shiftMax);
                if (c.moveN)
                    snprintf(move, sizeof(move), "avg %.1f / max %.1f mm", c.moveSum / c.moveN, c.moveMax);
                if (c.stepUsed || c.stepNone)
                    snprintf(step, sizeof(step), "; the player's step added in %lld, not known in %lld", c.stepUsed, c.stepNone);
                if (c.neitherHave)
                    snprintf(neither, sizeof(neither), "; neither, e.g. %s", c.neither);
                const long long shown = c.written ? c.written : c.pass;
                BPVR_LOG_AT(aerLines <= 30 ? LogLevel::Event : LogLevel::Detail,
                            "MV per eye (10 s, AER, %s): main-view pass constants %lld; the game's previous = the other eye's last frame (@64 bit-exact) %lld, "
                            "already the same eye %lld, neither %lld; same-eye frame found %lld (seq-2 %lld, older %lld), none %lld (no source kind yet "
                            "%lld), stale %lld (age >= 100 ms %lld, distance >= 0.5 m %lld, both %lld, other %lld; not the source kind %lld), kind / "
                            "frustum / angle / model rejects %lld / %lld / %lld / %lld; %s %lld (%.1f %%)%s; after: @64 = the same eye's @32%s bit-exact %lld, "
                            "@576 registers 2-3 = the same eye's last @768 bitwise %lld with the recovered shear = this frame's jitter step (max err %.2f ulp); "
                            "shift removed at 0.5 m ahead %s; player moved %s per frame%s; source kind learnt: eye L %s, eye R %s (%lld learnt / changed, "
                            "%lld uploads with more kinds fitting, %lld fitting only another kind than the source); kinds in the last full frame (* = source): "
                            "L %s, R %s (%lld uploads beyond 4 kinds, %lld view-to-world changes within a frame); @844.w {%s}, @860.w {%s}%s%s",
                            how, c.n, c.attOther, c.attSame, c.attNeither, c.found, c.foundSeq2, c.foundOlder, c.none, c.noneNoSrc, c.stale, c.staleAge,
                            c.staleDist, c.staleBoth, c.staleOther, c.staleNotSrc, c.rejKind, c.rejFrustum,
                            c.rejAngle, c.rejModel, c.written ? "patched" : "would patch", shown, 100.0 * static_cast<double>(shown) / static_cast<double>(c.n),
                            passed, row == 2 ? " + the player's step" : "", c.after64, c.after576, c.afterUlp, shift, move, step, src[0] ? "yes" : "no",
                            src[1] ? "yes" : "no", c.learnt, c.multiFit, c.otherFit, kinds[0], kinds[1], c.kindsFull, c.v384Merged, w844, w860, neither,
                            aerLines == 1000 ? " -- the last of these lines this session" : "");
            }
            if (stereoOn && !aer && c.aN + c.aOther > 0 && twoLines < 60)
            {
                ++twoLines;
                char probe[48] = "-";
                if (c.aProbeN)
                    snprintf(probe, sizeof(probe), "%.4f px", c.aProbeMax);
                // (2026-12-18, "Fix both now") N = the source kind's uploads, each with its view's previous MAIN frame (MvPrevious);
                // another kind's (the odd upload) apart, not predicted.
                BPVR_LOG("MV prediction (10 s, two-view%s): the source kind's uploads with the same view's last main frame %lld (another kind's %lld: @64 "
                         "= that frame's @32 bit-exact %lld, check b %lld); @64.xyz = last @32.xyz bit-exact %lld, within 0.1 mm "
                         "otherwise %lld; @848.xyz bit-exact %lld; the game's @576 = the source kind's @768 sheared (check b) in %lld; predicted (the source "
                         "kind in that frame) %lld: @576 registers 2-3 max %lld ulp, registers 0-1 max %.2f ulp of the register's largest term; @512 %lld / "
                         "%.2f ulp; probe error at 0.5 m max %s (the pass figure); @640 register 3 = (0,0,p,0) in %lld; @652 / @668 = 0 in %lld; kinds per "
                         "frame (* = source, uploads each): view 0 %s, view 1 %s (%lld uploads beyond 4 kinds, %lld view-to-world changes within a frame); "
                         "source kind learnt: view 0 %s, view 1 %s (%lld learnt / changed, %lld uploads with more kinds fitting, %lld fitting only another "
                         "kind than the source); @844.w values {%s}, @860.w values {%s}%s",
                         settings::kTwoViewJitter ? ", 'TAA jitter (two views)' isn't the game's: the check wants it" : "", c.aN, c.aOther, c.aOther64,
                         c.aOtherModel, c.aExact64, c.aNear64,
                         c.aExact848, c.aModel, c.aPredicted, c.aZw576, c.aXy576, c.aZw512, c.aXy512, probe, c.aReg3, c.aZero, kinds[0], kinds[1],
                         c.kindsFull, c.v384Merged, src[0] ? "yes" : "no", src[1] ? "yes" : "no", c.learnt, c.multiFit, c.otherFit, w844, w860,
                         twoLines == 60 ? " -- the last of these lines this session" : "");
            }
            // (2026-12-18, user: "Fix both now") THE FRAMES LINE (AER and two-view, every 10 s with any; Event for 30 lines, then Detail,
            // at most 1000): S's age and distance -- every S of the source kind's uploads and, in AER, the stale ones -- and what the odd
            // upload is: the finished frame updates' frames beside their main one (MvCloseUpdate), how many, their @32's offset, one
            // described (its @640 key, whether that is the source kind's, its @32 against its own @0).
            if (stereoOn && (c.updates[0] + c.updates[1] > 0 || c.sAgeMs.n > 0 || c.staleAgeMs.n > 0) && framesLines < 1000)
            {
                ++framesLines;
                char sAge[64], sDist[80], stAge[64], stDist[80], oddDist[80], stale[200] = "";
                MvStatText(c.sAgeMs, 0, "ms", sAge, sizeof(sAge));
                MvStatText(c.sDistM, 4, "m", sDist, sizeof(sDist));
                MvStatText(c.staleAgeMs, 0, "ms", stAge, sizeof(stAge));
                MvStatText(c.staleDistM, 4, "m", stDist, sizeof(stDist));
                MvStatText(c.oddDistM, 4, "m", oddDist, sizeof(oddDist));
                if (aer)
                    snprintf(stale, sizeof(stale), "; the stale ones (%lld): age %s, distance %s", c.stale, stAge, stDist);
                const long long upd = c.updates[0] + c.updates[1];
                BPVR_LOG_AT(framesLines <= 30 ? LogLevel::Event : LogLevel::Detail,
                            "MV frames (10 s, %s): S = the same %s's previous main frame (the newest older frame with the source kind, outside the "
                            "upload's own frame update); for the source kind's uploads S's age min / avg / max %s, distance %s%s; frame updates finished: "
                            "%s %lld, %s %lld; beside their main frame (another @32: the odd uploads) %lld frames in %lld updates, %lld uploads (%.2f per "
                            "update, at most %lld in one), their @32 from the main frame's min / avg / max %s%s%s%s",
                            aer ? "AER" : "two-view", aer ? "eye" : "view", sAge, sDist, stale, aer ? "eye L" : "view 0", c.updates[0], aer ? "eye R" : "view 1",
                            c.updates[1], c.oddFrames, c.oddUpdates, c.oddUploads, upd ? static_cast<double>(c.oddUploads) / static_cast<double>(upd) : 0.0,
                            c.oddMax, oddDist, c.oddHave ? "; e.g. " : "", c.oddHave ? c.odd : "",
                            framesLines == 1000 ? " -- the last of these lines this session" : "");
            }
        }
        char note[96];
        const int row = settings::kAerMotionPerEye;
        if (!row)
            snprintf(note, sizeof(note), "the other eye's vectors (AER only)");
        else if (!settings::kTaaPerEyeHistory)
            snprintf(note, sizeof(note), "needs 'TAA history per eye'");
        else if (!aer)
            snprintf(note, sizeof(note), "on; acts in AER only");
        else if (settings::kAerTaaNoMotion)
            snprintf(note, sizeof(note), "hidden: 'TAA ignores motion vectors' is on");
        else if (noteN < 0)
            snprintf(note, sizeof(note), "on; counted every 10 s");
        else if (noteWritten > 0)
            snprintf(note, sizeof(note), "on: %lld of %lld passes / 10 s", noteWritten, noteN);
        else
            snprintf(note, sizeof(note), "on: nothing patched (see log)");
        if (strcmp(note, settings::gAerMvNote) != 0)
            snprintf(settings::gAerMvNote, sizeof(settings::gAerMvNote), "%s", note);
    }

    // ---- the 10 s counts and the dashboard notes ----
    static unsigned long long countsAt = 0;
    static int countLines = 0;
    if (!countsAt)
        countsAt = now + 10000;
    if (now < countsAt)
        return;
    countsAt = now + 10000;
    const long long passSeen = g_passSeen.exchange(0), passMain = g_passMain.exchange(0), frameSeen = g_frameSeen.exchange(0),
                    frameOk = g_frameOk.exchange(0), taaSeen = g_taaSeen.exchange(0), taaOk = g_taaOk.exchange(0), taaAer = g_taaAer.exchange(0),
                    taaChanged = g_taaChanged.exchange(0), bentSeen = g_bentSeen.exchange(0), bentOk = g_bentOk.exchange(0),
                    bentAer = g_bentAer.exchange(0), bentTemporal = g_bentTemporal.exchange(0), bentChanged = g_bentChanged.exchange(0);
    double miss = 1e30;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        miss = g_passMissBest;
        g_passMissBest = 1e30;
    }
    // Notes.
    if (!settings::kAerTaaNoMotion)
        snprintf(settings::gAerTaaNote, sizeof(settings::gAerTaaNote), "ghosting test; AER only");
    else if (settings::kAerMotionPerEye) // (2026-12-18, MV PER EYE: no pixel takes the vectors then -- the row can't show)
        snprintf(settings::gAerTaaNote, sizeof(settings::gAerTaaNote), "hides 'motion vectors per eye' -- turn off");
    else if (!aer)
        snprintf(settings::gAerTaaNote, sizeof(settings::gAerTaaNote), "on; acts in AER only");
    else if (!taaOk)
        snprintf(settings::gAerTaaNote, sizeof(settings::gAerTaaNote), "on; no TAA constants seen (AA off?)");
    else
        snprintf(settings::gAerTaaNote, sizeof(settings::gAerTaaNote), "on: %lld TAA runs changed in 10 s", taaChanged);
    if (!settings::kAerSsbnTemporalOff)
        snprintf(settings::gAerSsbnNote, sizeof(settings::gAerSsbnNote), "interior AO test; AER only");
    else if (!aer)
        snprintf(settings::gAerSsbnNote, sizeof(settings::gAerSsbnNote), "on; acts in AER only");
    else if (!bentOk)
        snprintf(settings::gAerSsbnNote, sizeof(settings::gAerSsbnNote), "on; bent-normal AO not seen (AO setting?)");
    else if (!bentChanged)
        snprintf(settings::gAerSsbnNote, sizeof(settings::gAerSsbnNote), "on; the game's history was already off");
    else
        snprintf(settings::gAerSsbnNote, sizeof(settings::gAerSsbnNote), "on: history off in %lld passes / 10 s", bentChanged);
    if (!passSeen && !frameSeen && !taaSeen && !bentSeen)
        return;
    if (countLines >= 1000)
        return;
    ++countLines;
    char missText[96] = "";
    if (passSeen && !passMain)
        snprintf(missText, sizeof(missText), " (none matched the views' positions%s%.1f mm off)", miss < 1e29 ? ": the closest " : "", miss < 1e29 ? miss * 1000.0 : 0.0);
    BPVR_LOG_AT(countLines <= 30 ? LogLevel::Event : LogLevel::Detail,
                "AER constants (10 s, %s): TAA constants %lld written (%lld recognised, %lld in AER), motion vectors ignored in %lld; bent normals %lld (%lld "
                "recognised, %lld in AER, the game's temporal filter on in %lld), history off in %lld; pass constants %lld, main view %lld%s; frame "
                "constants %lld (%lld recognised)%s",
                aer ? "AER" : stereoOn ? "two-view" : "flat", taaSeen, taaOk, taaAer, taaChanged, bentSeen, bentOk, bentAer, bentTemporal, bentChanged, passSeen,
                passMain, missText, frameSeen, frameOk, countLines == 1000 ? " -- the last of these lines this session" : "");
}

// ---- AER: MOTION VECTORS PER EYE, diagnostic C (2026-12-18) ----
int PassBufferStatus(const void* buffer) { return buffer ? StatusGet(buffer) : 0; }

bool MvDiagActive() { return g_mvDiag.load(std::memory_order_relaxed); }

// ---- COLUMN TRIM (2026-12-20): the view a pass's constants belong to ----
int PassView(const void* ctx, const void* buffer)
{
    if (!g_pvAny.load(std::memory_order_relaxed))
        return -1;
    std::lock_guard<std::mutex> lock(g_pvMutex);
    if (ctx && buffer)
        for (const PvEntry& e : g_pv)
            if (e.ctx == ctx && e.buf == buffer && e.seq)
                return e.view;
    // (no upload into it on this context: the newest one into that buffer anywhere -- an immediate-context upload a deferred list
    // reads -- else the context's last view)
    const PvEntry* best = nullptr;
    if (buffer)
        for (const PvEntry& e : g_pv)
            if (e.buf == buffer && e.seq && (!best || e.seq > best->seq))
                best = &e;
    if (best)
        return best->view;
    if (ctx)
        for (const PvEntry& e : g_pvCtx)
            if (e.ctx == ctx && e.seq)
                return e.view;
    return -1;
}

int ContextView(const void* ctx)
{
    if (!ctx || !g_pvAny.load(std::memory_order_relaxed))
        return -1;
    std::lock_guard<std::mutex> lock(g_pvMutex);
    for (const PvEntry& e : g_pvCtx)
        if (e.ctx == ctx && e.seq)
            return e.view;
    return -1;
}

} // namespace bpvr::aerconst
