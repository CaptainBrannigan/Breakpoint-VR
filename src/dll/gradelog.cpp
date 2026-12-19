#include "gradelog.h"
#include "culltrace.h"
#include "nvg.h"

#include "log.h"
#include "settings.h"

#include <windows.h>
#include <d3d11_1.h>
#include <dxgi.h>

#include <atomic>
#include <cstdarg>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

// COLOUR AND GRAIN LOG (2026-12-17; user: "the visuals feel muddy", then "Build them" -- the vignette toggle and this log).
// The clarity investigation read the game's tone map (HDRLighting_VIG_ps: scene * exposure + bloom, the vignette
// pow(max(1 - (du^2 + min(dv, 0)^2), 0), m_CameraParams.x), the filmic curve, then m_ColorParams -- gamma .w, offset .x,
// saturation .y (a lerp around luma), contrast .z (around 0.5) -- and vibrance m_VibranceControls) and the game's
// sharpening (SharpenCS_cs and its HDR / CAS_FILTER siblings, cb_g_Sharpen: a frame-seeded hash noise darkening pixels by
// m_Params.y / m_Params2.y / .z and the depth, then luma + m_Params.z * (c - luma)). None of the live values was known.
// So: every 5 s each pass's cb5 is copied into a staging buffer as the game draws / dispatches it (GPU copy, recorded in
// the game's own context just before its draw), read back at Present a few frames later without waiting, and logged when
// it changed or every 60 s. Read only: nothing the game reads is changed.

namespace bpvr::gradelog {
namespace {

constexpr UINT kHdrSize = 224;   // cb_g_HDR (HDRLighting*_ps)
constexpr UINT kSharpSize = 112; // cb_g_Sharpen (SharpenCS*_cs, CAS_FILTER_cs)
constexpr UINT kMaxBuffer = 1u << 20; // (an offset-bound slice of a bigger buffer: copied whole up to 1 MB)
constexpr int kHdrSlots = 2;          // (two-view draws the tone map twice a frame: both eyes)
constexpr int kSlots = kHdrSlots + 1; // + the sharpening

struct Slot
{
    ID3D11Buffer* staging = nullptr;
    UINT stagingSize = 0;
    UINT offset = 0;    // the bound range's start in the buffer (bytes)
    UINT size = 0;      // bytes of the pass's constants to read
    int state = 0;      // 0 free, 1 copy recorded (waiting to be read)
    unsigned long long frame = 0; // the Present count when it was recorded
    char name[64] = {};
};
std::mutex g_mutex;
Slot g_slots[kSlots];
std::atomic<unsigned> g_armed{0};        // bit 1 tone map, bit 2 sharpening
std::atomic<unsigned long long> g_present{0};
unsigned long long g_armedAt = 0;        // (Present thread)
unsigned long long g_nextArm = 0;        // (Present thread, ms)

// The last logged text per kind (0 tone map, 1 sharpening) and when (Present thread).
char g_lastText[2][1600] = {};
// Tone map copies read back but not logged yet (Present thread): with alternating eye the second eye's copy is a frame later.
unsigned char g_hdrRead[kHdrSlots][kHdrSize] = {};
bool g_hdrHave[kHdrSlots] = {};
char g_hdrName[kHdrSlots][64] = {};
unsigned long long g_lastLogged[2] = {};

constexpr unsigned char kSentinel = 0xFF;

// True when the range still holds the sentinel at both ends (the copy hasn't reached the buffer yet).
bool StillSentinel(const unsigned char* p, UINT size)
{
    for (UINT i = 0; i < 16 && i < size; ++i)
        if (p[i] != kSentinel || p[size - 1 - i] != kSentinel)
            return false;
    return true;
}

// A capture that couldn't be taken: logged, the first 8 times in a session.
void Failed(const char* fmt, ...)
{
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1) >= 8)
        return;
    char text[256];
    va_list a;
    va_start(a, fmt);
    vsnprintf(text, sizeof(text), fmt, a);
    va_end(a);
    BPVR_LOG("colour log: %s", text);
}

template <typename T> void SafeRelease(T*& p)
{
    if (p)
        p->Release();
    p = nullptr;
}

// Records a copy of the bound constant buffer `b` (range from `first` constants, `num` constants; num 0 = unknown: the
// whole buffer from 0) into slot s. Under g_mutex. True when recorded.
bool Record(ID3D11DeviceContext* c, Slot& s, ID3D11Buffer* b, UINT first, UINT num, UINT want, const char* name)
{
    D3D11_BUFFER_DESC d{};
    b->GetDesc(&d);
    const UINT offset = first * 16;
    if (d.ByteWidth > kMaxBuffer || offset >= d.ByteWidth)
    {
        Failed("%s's cb5 is a buffer of %u bytes bound from %u -- not read", name, d.ByteWidth, offset);
        return false;
    }
    const UINT avail = d.ByteWidth - offset;
    const UINT bound = num ? (num * 16 < avail ? num * 16 : avail) : avail;
    if (bound < want)
    {
        Failed("%s's cb5 is %u bytes from %u (buffer %u bytes), expected %u -- not read", name, bound, offset, d.ByteWidth, want);
        return false;
    }
    if (!s.staging || s.stagingSize != d.ByteWidth)
    {
        SafeRelease(s.staging);
        ID3D11Device* dev = nullptr;
        c->GetDevice(&dev);
        if (!dev)
            return false;
        D3D11_BUFFER_DESC sd{};
        sd.ByteWidth = d.ByteWidth;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE;
        // (review: a copy recorded on a deferred context exists for the GPU only once the game executes that command list;
        // until then a DO_NOT_WAIT map succeeds on old contents. So the buffer starts as, and is put back to, all 0xFF --
        // NaN floats, a pattern the game's constants never are -- and a read still showing it is waited for.)
        std::vector<unsigned char> fill(d.ByteWidth, kSentinel);
        D3D11_SUBRESOURCE_DATA init{};
        init.pSysMem = fill.data();
        const HRESULT hr = dev->CreateBuffer(&sd, &init, &s.staging);
        dev->Release();
        if (FAILED(hr) || !s.staging)
        {
            Failed("the staging buffer for %s couldn't be made (%08lX)", name, static_cast<unsigned long>(hr));
            s.staging = nullptr;
            s.stagingSize = 0;
            return false;
        }
        s.stagingSize = d.ByteWidth;
    }
    // (review: the mod's own copy goes straight to D3D, not through the terrain readback hold's per-thread pairing)
    culltrace::SetOwnCopy(true);
    c->CopyResource(s.staging, b); // (whole buffer: same size, no box -- valid for any constant buffer)
    culltrace::SetOwnCopy(false);
    s.offset = offset;
    s.size = want;
    s.state = 1;
    s.frame = g_present.load(std::memory_order_relaxed);
    strncpy_s(s.name, name ? name : "", _TRUNCATE);
    return true;
}

// The buffer bound at slot 5 of a stage, with its range when the context can say (11.1 offsets).
template <typename Get, typename Get1>
ID3D11Buffer* BoundCb5(ID3D11DeviceContext* c, Get get, Get1 get1, UINT* first, UINT* num)
{
    *first = 0;
    *num = 0;
    ID3D11Buffer* b = nullptr;
    ID3D11DeviceContext1* c1 = nullptr;
    if (SUCCEEDED(c->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&c1))) && c1)
    {
        get1(c1, &b, first, num);
        c1->Release();
    }
    else
        get(c, &b);
    return b;
}

void Text(char* out, size_t n, const char* fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    vsnprintf(out, n, fmt, a);
    va_end(a);
}

// Formats a read tone map constant block (224 bytes) without the screen size (so both eyes compare).
void FormatHdr(const unsigned char* p, char* out, size_t n, float* vignette)
{
    float f[52];
    int nvgModes[4];
    memcpy(f, p, sizeof(f));
    memcpy(nvgModes, p + 208, sizeof(nvgModes));
    *vignette = f[4];
    Text(out, n,
         "vignette strength %.3f (camera %.3f %.3f %.3f); colour LUT %.3f %.3f %.3f %.3f; after the tone curve: offset %.4f, "
         "saturation %.3f, contrast %.3f, gamma %.3f; vibrance %.3f %.3f %.3f %.3f; lighting %.3f %.3f %.3f %.3f; UV max %.3f %.3f; "
         "NV modes %d %d %d %d",
         f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11], f[44], f[45], f[46], f[47], f[48], f[49], f[50], f[51], f[0], f[1], f[2], f[3], f[40],
         f[41], nvgModes[0], nvgModes[1], nvgModes[2], nvgModes[3]);
}

void FormatSharp(const unsigned char* p, char* out, size_t n)
{
    uint32_t t[4], k[12];
    float pr[4], r[4], p2[4];
    memcpy(t, p, 16);
    memcpy(pr, p + 16, 16);
    memcpy(r, p + 32, 16);
    memcpy(p2, p + 48, 16);
    memcpy(k, p + 64, 48);
    // (review: params .x and params2 .x are the noise's per-frame seeds -- left out, or every capture would differ)
    Text(out, n,
         "size/toggle %u %u %u %u; params y %.4f z %.4f w %.4f (z = the saturation it applies, 1 = none); range %.3f %.3f %.3f %.3f; "
         "params2 y %.4f z %.4f w %.4f (y, z: its noise); CAS consts %08X %08X %08X %08X %08X %08X %08X %08X",
         t[0], t[1], t[2], t[3], pr[1], pr[2], pr[3], r[0], r[1], r[2], r[3], p2[1], p2[2], p2[3], k[0], k[1], k[2], k[3], k[4], k[5], k[6], k[7]);
}

// Logs kind 0 / 1 when the text changed or 60 s passed (Present thread).
void Emit(int kind, const char* head, const char* text)
{
    const unsigned long long now = GetTickCount64();
    if (strcmp(text, g_lastText[kind]) == 0 && now < g_lastLogged[kind] + 60000)
        return;
    strncpy_s(g_lastText[kind], text, _TRUNCATE);
    g_lastLogged[kind] = now;
    BPVR_LOG("colour log: %s: %s", head, text);
}

} // namespace

void OnLightingDraw(ID3D11DeviceContext* c, int variant, const char* name, bool scene)
{
    (void)variant;
    if (!c || !scene || !(g_armed.load(std::memory_order_relaxed) & 1u))
        return;
    std::lock_guard<std::mutex> lock(g_mutex);
    Slot* s = nullptr;
    for (int i = 0; i < kHdrSlots; ++i)
        if (g_slots[i].state == 0)
        {
            s = &g_slots[i];
            break;
        }
    if (!s)
    {
        g_armed.fetch_and(~1u, std::memory_order_relaxed);
        return;
    }
    UINT first = 0, num = 0;
    ID3D11Buffer* b = BoundCb5(
        c, [](ID3D11DeviceContext* x, ID3D11Buffer** o) { x->PSGetConstantBuffers(5, 1, o); },
        [](ID3D11DeviceContext1* x, ID3D11Buffer** o, UINT* f, UINT* n) { x->PSGetConstantBuffers1(5, 1, o, f, n); }, &first, &num);
    if (!b)
    {
        Failed("%s drew with no cb5 bound -- not read", name ? name : "the tone map");
        return;
    }
    Record(c, *s, b, first, num, kHdrSize, name);
    b->Release();
    bool full = true;
    for (int i = 0; i < kHdrSlots; ++i)
        full = full && g_slots[i].state != 0;
    if (full)
        g_armed.fetch_and(~1u, std::memory_order_relaxed);
}

void OnDispatch(ID3D11DeviceContext* c)
{
    if (!c || !(g_armed.load(std::memory_order_relaxed) & 2u))
        return;
    ID3D11ComputeShader* cs = nullptr;
    c->CSGetShader(&cs, nullptr, nullptr);
    if (!cs)
        return;
    const int which = nvg::SharpenShader(cs);
    cs->Release();
    if (which < 0)
        return;
    std::lock_guard<std::mutex> lock(g_mutex);
    Slot& s = g_slots[kHdrSlots];
    if (s.state != 0)
        return;
    UINT first = 0, num = 0;
    ID3D11Buffer* b = BoundCb5(
        c, [](ID3D11DeviceContext* x, ID3D11Buffer** o) { x->CSGetConstantBuffers(5, 1, o); },
        [](ID3D11DeviceContext1* x, ID3D11Buffer** o, UINT* f, UINT* n) { x->CSGetConstantBuffers1(5, 1, o, f, n); }, &first, &num);
    if (!b)
    {
        Failed("%s ran with no cb5 bound -- not read", nvg::SharpenName(which));
        return;
    }
    if (Record(c, s, b, first, num, kSharpSize, nvg::SharpenName(which)))
        g_armed.fetch_and(~2u, std::memory_order_relaxed);
    b->Release();
}

void Frame(IDXGISwapChain* swapChain)
{
    const unsigned long long present = g_present.fetch_add(1, std::memory_order_relaxed) + 1;
    const unsigned long long now = GetTickCount64();
    // Arm every 5 s (the copies come with the next draws / dispatches); a capture not taken within 3 frames is dropped.
    if (g_armed.load(std::memory_order_relaxed) && present > g_armedAt + 3)
        g_armed.store(0, std::memory_order_relaxed);
    bool waiting = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (const Slot& s : g_slots)
            waiting = waiting || s.state != 0;
    }
    if (!waiting && now >= g_nextArm)
    {
        g_nextArm = now + 5000;
        g_armedAt = present;
        g_armed.store(3u, std::memory_order_relaxed);
        return;
    }
    if (!waiting || !swapChain)
        return;
    ID3D11Device* dev = nullptr;
    if (FAILED(swapChain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&dev))) || !dev)
        return;
    ID3D11DeviceContext* ic = nullptr;
    dev->GetImmediateContext(&ic);
    dev->Release();
    if (!ic)
        return;
    unsigned char sharp[kSharpSize] = {};
    bool haveSharp = false;
    char sharpName[64] = {};
    bool hdrPending = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (int i = 0; i < kSlots; ++i)
        {
            Slot& s = g_slots[i];
            if (s.state != 1 || present < s.frame + 3)
            {
                hdrPending = hdrPending || (i < kHdrSlots && s.state == 1);
                continue;
            }
            D3D11_MAPPED_SUBRESOURCE m{};
            const HRESULT hr = ic->Map(s.staging, 0, D3D11_MAP_READ_WRITE, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
            if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
            {
                if (present > s.frame + 120)
                    s.state = 0; // (never finished: dropped)
                hdrPending = hdrPending || (i < kHdrSlots && s.state == 1);
                continue;
            }
            if (FAILED(hr) || !m.pData)
            {
                s.state = 0;
                continue;
            }
            unsigned char* p = static_cast<unsigned char*>(m.pData) + s.offset;
            if (StillSentinel(p, s.size))
            {
                // (the game hasn't executed the command list with the copy yet: wait, at most 120 frames)
                ic->Unmap(s.staging, 0);
                if (present > s.frame + 120)
                {
                    s.state = 0;
                    Failed("a %s copy never arrived in 120 frames -- dropped", i < kHdrSlots ? "tone map" : "sharpening");
                }
                hdrPending = hdrPending || (i < kHdrSlots && s.state == 1);
                continue;
            }
            if (i < kHdrSlots)
            {
                memcpy(g_hdrRead[i], p, kHdrSize);
                g_hdrHave[i] = true;
                strncpy_s(g_hdrName[i], s.name, _TRUNCATE);
            }
            else
            {
                memcpy(sharp, p, kSharpSize);
                haveSharp = true;
                strncpy_s(sharpName, s.name, _TRUNCATE);
            }
            memset(p, kSentinel, s.size); // (back to the sentinel for the next capture)
            ic->Unmap(s.staging, 0);
            s.state = 0;
        }
    }
    ic->Release();
    if (haveSharp)
    {
        char text[768];
        FormatSharp(sharp, text, sizeof(text));
        char head[96];
        Text(head, sizeof(head), "game sharpening (%s)", *sharpName ? sharpName : "?");
        Emit(1, head, text);
    }
    if (hdrPending || (!g_hdrHave[0] && !g_hdrHave[1]))
        return; // (both eyes' copies logged together)
    const bool haveHdr[kHdrSlots] = {g_hdrHave[0], g_hdrHave[1]};
    const unsigned char (&hdr)[kHdrSlots][kHdrSize] = g_hdrRead;
    const char (&hdrName)[kHdrSlots][64] = g_hdrName;
    g_hdrHave[0] = g_hdrHave[1] = false;
    char a[768] = {}, b[768] = {};
    float vigA = 0.0f, vigB = 0.0f;
    if (haveHdr[0])
        FormatHdr(hdr[0], a, sizeof(a), &vigA);
    if (haveHdr[1])
        FormatHdr(hdr[1], b, sizeof(b), &vigB);
    char text[1600];
    if (haveHdr[0] && haveHdr[1] && strcmp(a, b) != 0)
        Text(text, sizeof(text), "first draw: %s || second draw: %s", a, b);
    else
        Text(text, sizeof(text), "%s%s", haveHdr[0] ? a : b, haveHdr[0] && haveHdr[1] ? " (both draws the same)" : "");
    char head[128];
    Text(head, sizeof(head), "tone map (%s)", *hdrName[0] ? hdrName[0] : hdrName[1]);
    Emit(0, head, text);
    // The dashboard note under "Vignette": the measured strength, and what it leaves at the top corners (0.5^k).
    const float k = haveHdr[0] ? vigA : vigB;
    if (std::isfinite(k))
        snprintf(settings::gVignetteNote, sizeof(settings::gVignetteNote), "strength %.2f, corners x%.2f", k,
                 std::pow(0.5f, k > 0.0f ? k : 0.0f));
}

} // namespace bpvr::gradelog
