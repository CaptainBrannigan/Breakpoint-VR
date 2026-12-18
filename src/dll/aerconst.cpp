#include "aerconst.h"

#include "game.h"
#include "log.h"
#include "settings.h"
#include "stereo.h"
#include "taa.h"

#include <windows.h>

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
//    B1 (kAerTaaNoMotion): .x = 0 (and .z = 1 if it was 0 or not finite: 0 / 0 would send every pixel to the motion
//    vectors) -- every pixel reprojected with the camera. NOT NoMotionVector: that zeroes the velocity = no reprojection.
//  - cb_BentNormal (320): DynamicResolutionRatio @128 / Inv @132, Size @224, TexelSize @232, CameraFar @260 (recognised by
//    those), UseTemporalFilter @292. B3 (kAerSsbnTemporalOff): UseTemporalFilter = 0.
// Samples (8 frames, at each stereo start / AER switch after 2 s, then every 60 s): the pass constants' previous matrices
// against the last frame's current ones, cb_g_Frame's fog / AA jitter, the TAA's SubPixelJitter and MaxViewDepthParams.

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
    int sameEye = 0, withinFrame = 0;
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

void PassUpload(const unsigned char* d)
{
    g_passSeen.fetch_add(1, std::memory_order_relaxed);
    double eye[3];
    memcpy(eye, d, sizeof(eye));
    if (!std::isfinite(eye[0]) || !std::isfinite(eye[1]) || !std::isfinite(eye[2]))
        return;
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
        return;
    g_passMain.fetch_add(1, std::memory_order_relaxed);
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
        first = true;
    }
    if (!g_s.active)
        return;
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
    if (hit->aer)
        if (const PassRec* two = FindRec(hit->seq - 2, hit->view); two && CompareMatrix(prev, two->vp) == 0)
            ++g_s.sameEye;
    if (!first && CompareMatrix(cur, rec->vp) != 0)
        ++g_s.withinFrame;
    if (newFrame && g_s.frames <= 8)
        g_s.tags[g_s.frames - 1] = "=jx?"[c];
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
}

void BentUpload(unsigned char* d)
{
    g_bentSeen.fetch_add(1, std::memory_order_relaxed);
    float f[80];
    memcpy(f, d, sizeof(f));
    if (!(Near1(f[32], f[33]) && f[56] >= 8.0f && f[57] >= 8.0f && Near1(f[56], f[58]) && Near1(f[57], f[59]) && std::isfinite(f[65]) && f[65] > 0.0f))
        return;
    g_bentOk.fetch_add(1, std::memory_order_relaxed);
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
    char sameEye[80] = "";
    if (s.aer)
        snprintf(sameEye, sizeof(sameEye), " (= the same eye's last, two frames back, in %d)", s.sameEye);
    BPVR_LOG("pass constants (%s; %s, %d frames, %d main-view uploads): m_PrevFrameViewProj = the last frame's m_ViewProj%s in %d, its jitter terms "
             "only %d, otherwise different %d, no last frame %d%s; m_PrevViewNoTranslationProj vs m_ViewNoTranslationProj: = %d, jitter only %d, "
             "different %d; per frame (= j x ?) %s; current matrices differing within a frame: %d uploads",
             s.why, s.aer ? "AER" : "two-view", s.frames, s.uploads, s.aer ? " (the other eye's)" : "", s.vp[0], s.vp[1], s.vp[2], s.vp[3], sameEye,
             s.ntp[0], s.ntp[1], s.ntp[2], tags, s.withinFrame);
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

// ---- A3 / B ----
bool Watches(unsigned byteWidth) { return byteWidth == kPassSize || byteWidth == kFrameSize || byteWidth == kTaaSize || byteWidth == kBentSize; }

void OnUpload(unsigned byteWidth, void* data)
{
    if (!data)
        return;
    unsigned char* d = static_cast<unsigned char*>(data);
    switch (byteWidth)
    {
    case kPassSize: PassUpload(d); break;
    case kFrameSize: FrameUpload(d); break;
    case kTaaSize: TaaUpload(d); break;
    case kBentSize: BentUpload(d); break;
    default: break;
    }
}

void NoteViews(uintptr_t mainView, uintptr_t secondView, bool aer, int eye)
{
    double p[3] = {}, q[3] = {};
    const bool okMain = mainView && game::ReadBytes(mainView + game::kViewPose, p, sizeof(p));
    const bool okSecond = !aer && secondView && game::ReadBytes(secondView + game::kViewPose, q, sizeof(q));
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
    }
}

void OnPresent()
{
    const unsigned long long now = GetTickCount64();
    float fr[4];
    bool aer = false;
    const bool stereoOn = stereo::ViewFrustum(0, fr, &aer);
    aer = stereoOn && aer;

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

} // namespace bpvr::aerconst
