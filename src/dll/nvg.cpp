#include "nvg.h"
#include "culltrace.h"

#include "log.h"
#include "settings.h"

#include "../../third_party/minhook/include/MinHook.h"

#include <windows.h>
#include <d3d11.h>


#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// NIGHT VISION (nvg.h). Static, 2026-12-10: GRB.exe+79CE70 (FUN_7ff617c5ce70) registers every engine shader from the
// shader container DLL (loaded by GRB.exe+708AF0 with the DLL's name, each export fetched by name): bytecode pointer =
// *export("sg_<name>_ps"), size = *(uint32*)export("g_<name>_ps_size"), the engine shader object made by GRB.exe+75D7A0.
// Live, not yet: whether the engine makes the D3D shader right then (before our first swap chain?) or later.

namespace bpvr::nvg {
namespace {

using CreatePixelShaderFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11PixelShader**);
CreatePixelShaderFn g_createPs = nullptr;
std::atomic<ID3D11PixelShader*> g_nvPs{nullptr}, g_thermalPs{nullptr};
std::atomic<unsigned long long> g_nvTick{0}, g_thermalTick{0};
std::atomic<int> g_nvUses{0}, g_nvUsesLast{0}; // (NV passes per frame: 2 in two-view if both views get it)
std::atomic<long long> g_created{0};

struct Bytecode
{
    const void* data = nullptr;
    uint32_t size = 0;
};

bool Export(const char* name, Bytecode* out)
{
    HMODULE m = GetModuleHandleA("shadercontainer_engine_win64_f.dll");
    if (!m)
        return false;
    char sym[96], sizeSym[96];
    snprintf(sym, sizeof(sym), "sg_%s_ps", name);
    snprintf(sizeSym, sizeof(sizeSym), "g_%s_ps_size", name);
    const char* p = reinterpret_cast<const char*>(GetProcAddress(m, sym));
    const uint32_t* s = reinterpret_cast<const uint32_t*>(GetProcAddress(m, sizeSym));
    if (!p || !s)
        return false;
    // The game passes *export as the bytecode (GRB.exe+79CE70); if the export is the bytecode itself, take it as is.
    const void* data = nullptr;
    uint32_t size = 0;
    __try
    {
        data = memcmp(p, "DXBC", 4) == 0 ? static_cast<const void*>(p) : *reinterpret_cast<const void* const*>(p);
        size = *s;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
    if (!data || !size)
        return false;
    out->data = data;
    out->size = size;
    return true;
}

// The same bytecode: the size and the DXBC container's checksum (bytes 4..19), else every byte.
bool Same(const void* a, SIZE_T n, const Bytecode& b)
{
    if (!a || !b.data || n != b.size || n < 20)
        return false;
    __try
    {
        if (memcmp(a, "DXBC", 4) == 0 && memcmp(b.data, "DXBC", 4) == 0)
            return memcmp(static_cast<const char*>(a) + 4, static_cast<const char*>(b.data) + 4, 16) == 0;
        return memcmp(a, b.data, n) == 0;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

constexpr int kLighting = 15;
// LIGHTING SHADER FINGERPRINTS (2026-12-11; static: GRB.exe+79CE70 registers each engine shader while the container DLL is
// loaded and calls CreatePixelShader with NO output -- a validation only (GRB.exe+2AE550, vtable +0x78, last argument 0)
// -- then GRB.exe+708AF0's caller frees the DLL; the real D3D shaders come later, from another copy. So the old match
// (the export's memory / a lookup while the DLL is loaded, only on calls WITH an output) never fired. Now: on every call
// while the DLL is loaded, each HDR lighting variant's size and DXBC checksum are copied; later shaders are matched by
// them. Every variant is kept -- the normal one the game uses is needed to draw it again outside the lenses.)
constexpr const char* kLightingNames[kLighting] = {"HDRLighting", "HDRLightingGammaOnly", "HDRLighting_LUT", "HDRLighting_VIG", "HDRLighting_VIG_LUT",
                                                    "HDRLighting_NV", "HDRLighting_NV_ANSEL", "HDRLighting_THERMAL", "HDRDisplay_HDRLighting",
                                                    "HDRDisplay_HDRLightingGammaOnly", "HDRDisplay_HDRLighting_LUT", "HDRDisplay_HDRLighting_VIG",
                                                    "HDRDisplay_HDRLighting_VIG_LUT", "HDRDisplay_HDRLighting_NV", "HDRDisplay_HDRLighting_THERMAL"};
struct Fingerprint
{
    uint32_t size = 0;
    uint8_t sum[16] = {};
    bool have = false;
};
Fingerprint g_prints[kLighting];
std::atomic<ID3D11PixelShader*> g_lightingPs[kLighting] = {};
std::atomic<int> g_printsHave{0};
// THERMAL HEAT SHADERS (2026-12-11, user: clear the thermal glow on the player's own body, NVGs and helmet): the engine's
// heat map shaders -- heat sources added by a compute pass, the map updated and rendered -- and the thermal histogram.
// Diagnostic: which of them run per frame, with thermal on and off; if the bodies' heat comes from heat sources, the
// player's own one can be found and left out.
constexpr int kHeat = 6;
constexpr const char* kHeatNames[kHeat] = {"Heatmap_AddHeatSource", "Heatmap_UpdateHeatmap", "ComputeHistogramThermal", "Heatmap_RenderHeatmap",
                                           "PhysicSnow_Draw_ThermalVision", "Heatmap_RenderHeatmap"};
constexpr const char* kHeatKinds[kHeat] = {"cs", "cs", "cs", "ps", "ps", "vs"};
Fingerprint g_heatPrints[kHeat];
std::atomic<void*> g_heatShader[kHeat] = {};
std::atomic<int> g_heatUses[kHeat] = {};

bool IsNv(int i) { return strstr(kLightingNames[i], "_NV") != nullptr; }
bool IsThermal(int i) { return strstr(kLightingNames[i], "_THERMAL") != nullptr; }

// While the container DLL is loaded: copy the fingerprints not yet copied.
void TakePrints()
{
    if (g_printsHave.load(std::memory_order_relaxed) >= kLighting || !GetModuleHandleA("shadercontainer_engine_win64_f.dll"))
        return;
    int have = 0;
    for (int i = 0; i < kLighting; ++i)
    {
        if (!g_prints[i].have)
        {
            Bytecode b;
            if (Export(kLightingNames[i], &b) && b.size >= 20)
            {
                __try
                {
                    if (memcmp(b.data, "DXBC", 4) == 0)
                    {
                        memcpy(g_prints[i].sum, static_cast<const char*>(b.data) + 4, 16);
                        g_prints[i].size = b.size;
                        g_prints[i].have = true;
                    }
                }
                __except (EXCEPTION_EXECUTE_HANDLER)
                {
                }
            }
        }
        have += g_prints[i].have;
    }
    if (have != g_printsHave.load())
    {
        g_printsHave.store(have);
        BPVR_LOG("night vision: %d of %d HDR lighting shader fingerprints taken from the container DLL", have, kLighting);
    }
}

// (2026-12-11, 19:07 log: no fingerprint was ever taken -- the game loads, uses and frees the container DLL before our
// hook goes in at the first swap chain; "isn't loaded yet" really meant "already gone".) So the fingerprints are read
// from the file itself: mapped as an image resource (no code run, no relocations, its own mapping -- the game's own
// LoadLibrary isn't affected), the exports looked up in its export table; sg_<name>_ps holds the bytecode's address at
// the DLL's preferred base, g_<name>_ps_size its size (dumpbin: both exported for every lighting variant).
int ReadPrintsFrom(const uint8_t* base, const char* const* list, const char* const* kinds, int count, Fingerprint* out) // (no C++ objects to unwind: __try)
{
    int have = 0;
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
        auto rvaOf = [&](const char* sym) -> uint32_t {
            uint32_t lo = 0, hi = ex->NumberOfNames; // (names are sorted)
            while (lo < hi)
            {
                const uint32_t mid = (lo + hi) / 2;
                const int c = strcmp(reinterpret_cast<const char*>(base + names[mid]), sym);
                if (!c)
                    return funcs[ords[mid]];
                if (c < 0)
                    lo = mid + 1;
                else
                    hi = mid;
            }
            return 0;
        };
        for (int i = 0; i < count; ++i)
        {
            char sym[96], sizeSym[96];
            const char* kind = kinds ? kinds[i] : "ps";
            snprintf(sym, sizeof(sym), "sg_%s_%s", list[i], kind);
            snprintf(sizeSym, sizeof(sizeSym), "g_%s_%s_size", list[i], kind);
            const uint32_t p = rvaOf(sym), s = rvaOf(sizeSym);
            if (!p || !s)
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
            memcpy(out[i].sum, base + dataRva + 4, 16);
            out[i].size = size;
            out[i].have = true;
            ++have;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return -1;
    }
    return have;
}

void TakePrintsFromFile()
{
    char path[MAX_PATH] = {};
    const DWORD len = GetModuleFileNameA(nullptr, path, MAX_PATH);
    char* slash = len ? strrchr(path, '\\') : nullptr;
    if (!slash)
        return;
    strcpy_s(slash + 1, MAX_PATH - (slash + 1 - path), "shadercontainer_engine_win64_f.dll");
    HMODULE h = LoadLibraryExA(path, nullptr, LOAD_LIBRARY_AS_IMAGE_RESOURCE | LOAD_LIBRARY_AS_DATAFILE);
    if (!h)
    {
        BPVR_LOG("night vision: the shader container file couldn't be mapped (%lu): no lighting fingerprints", GetLastError());
        return;
    }
    const auto* base = reinterpret_cast<const uint8_t*>(reinterpret_cast<uintptr_t>(h) & ~static_cast<uintptr_t>(3));
    const int have = ReadPrintsFrom(base, kLightingNames, nullptr, kLighting, g_prints);
    const int heat = ReadPrintsFrom(base, kHeatNames, kHeatKinds, kHeat, g_heatPrints);
    FreeLibrary(h);
    if (have < 0)
    {
        BPVR_LOG("night vision: reading the shader container file's exports faulted");
        return;
    }
    g_printsHave.store(have);
    std::string sizes;
    for (int i = 0; i < kLighting; ++i)
        if (g_prints[i].have)
            sizes += std::string(" ") + kLightingNames[i] + "=" + std::to_string(g_prints[i].size);
    BPVR_LOG("night vision: %d of %d HDR lighting shader fingerprints read from the container file:%s", have, kLighting, sizes.c_str());
    BPVR_LOG("thermal: %d of %d heat shader fingerprints read (heat map / thermal histogram)", heat, kHeat);
}

// A made shader: which lighting variant (by its DXBC size and checksum), -1 = none.
int MatchPrint(const void* code, SIZE_T n)
{
    if (!code || n < 20 || g_printsHave.load(std::memory_order_relaxed) <= 0)
        return -1;
    __try
    {
        if (memcmp(code, "DXBC", 4) != 0)
            return -1;
        for (int i = 0; i < kLighting; ++i)
            if (g_prints[i].have && g_prints[i].size == n && memcmp(static_cast<const char*>(code) + 4, g_prints[i].sum, 16) == 0)
                return i;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
    return -1;
}


// THERMAL HEAT SHADERS: a made shader of this kind -> its entry, -1 = none.
int MatchHeat(const void* code, SIZE_T n, const char* kind)
{
    if (!code || n < 20)
        return -1;
    __try
    {
        if (memcmp(code, "DXBC", 4) != 0)
            return -1;
        for (int i = 0; i < kHeat; ++i)
            if (g_heatPrints[i].have && strcmp(kHeatKinds[i], kind) == 0 && g_heatPrints[i].size == n &&
                memcmp(static_cast<const char*>(code) + 4, g_heatPrints[i].sum, 16) == 0)
                return i;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
    return -1;
}

void NoteHeatShader(int i, void* shader, long long made)
{
    if (i < 0 || g_heatShader[i].load())
        return;
    g_heatShader[i].store(shader);
    BPVR_LOG("thermal: heat shader %s_%s made (%p, shader #%lld)", kHeatNames[i], kHeatKinds[i], shader, made);
}

using CreateComputeShaderFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11ComputeShader**);
CreateComputeShaderFn g_createCs = nullptr;
std::atomic<long long> g_createdCs{0};

HRESULT STDMETHODCALLTYPE HookedCreateComputeShader(ID3D11Device* d, const void* code, SIZE_T n, ID3D11ClassLinkage* link, ID3D11ComputeShader** out)
{
    const HRESULT hr = g_createCs(d, code, n, link, out);
    const long long made = g_createdCs.fetch_add(1, std::memory_order_relaxed) + 1;
    if (SUCCEEDED(hr) && out && *out)
        NoteHeatShader(MatchHeat(code, n, "cs"), *out, made);
    return hr;
}
HRESULT STDMETHODCALLTYPE HookedCreatePixelShader(ID3D11Device* d, const void* code, SIZE_T n, ID3D11ClassLinkage* link, ID3D11PixelShader** out)
{
    TakePrints(); // (validation calls too: the DLL is only loaded during them)
    const HRESULT hr = g_createPs(d, code, n, link, out);
    g_created.fetch_add(1, std::memory_order_relaxed);
    if (SUCCEEDED(hr) && out && *out)
    {
        NoteHeatShader(MatchHeat(code, n, "ps"), *out, g_created.load()); // (THERMAL HEAT SHADERS)
        const int i = MatchPrint(code, n);
        if (i < 0 && g_printsHave.load(std::memory_order_relaxed) > 0)
        {
            // (a near miss: a shader the size of a lighting variant but other bytes -- the game's copy differs from the file's)
            static std::atomic<int> nearLogged{0};
            for (int k = 0; k < kLighting; ++k)
                if (g_prints[k].have && g_prints[k].size == n && nearLogged.fetch_add(1) < 20)
                {
                    BPVR_LOG("night vision: pixel shader #%lld has %s's size (%zu bytes) but not its checksum", g_created.load(), kLightingNames[k],
                             static_cast<size_t>(n));
                    break;
                }
        }
        if (i >= 0 && !g_lightingPs[i].load())
        {
            g_lightingPs[i].store(*out);
            if (IsNv(i) && !g_nvPs.load())
                g_nvPs.store(*out);
            if (IsThermal(i) && !g_thermalPs.load())
                g_thermalPs.store(*out);
            BPVR_LOG("night vision: lighting shader %s made (%p, %zu bytes, pixel shader #%lld)", kLightingNames[i], reinterpret_cast<void*>(*out),
                     static_cast<size_t>(n), g_created.load());
        }
    }
    return hr;
}

// LIGHTING PASS LOG (2026-12-11, toward NV only through the lenses): which HDR lighting variant draws each frame, and
// once per variant per 10 s its draw's state (targets, viewport, bound inputs) -- what drawing it again needs.
std::atomic<unsigned> g_lightingSeen{0}; // this frame's variants (bits)
std::atomic<int> g_lightingDraws[kLighting] = {};
unsigned long long g_lightingLogged[kLighting] = {};
std::mutex g_lightingLogMutex;

void DescribeView(ID3D11View* v, char* out, size_t n)
{
    out[0] = 0;
    if (!v)
    {
        snprintf(out, n, "none");
        return;
    }
    ID3D11Resource* r = nullptr;
    v->GetResource(&r);
    ID3D11Texture2D* t = nullptr;
    if (r && SUCCEEDED(r->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))) && t)
    {
        D3D11_TEXTURE2D_DESC d{};
        t->GetDesc(&d);
        snprintf(out, n, "%p %ux%u fmt %u", static_cast<void*>(r), d.Width, d.Height, d.Format);
        t->Release();
    }
    else
        snprintf(out, n, "%p (not 2D)", static_cast<void*>(r));
    if (r)
        r->Release();
}

// D-PAD LOG: a press, checked again ~1 s later (the NVG flips down first).
std::atomic<unsigned short> g_dpadButton{0};
std::atomic<unsigned long long> g_dpadAt{0};
std::atomic<int> g_dpadBefore{0};

const char* DpadName(unsigned short b)
{
    switch (b)
    {
    case 0x0001: return "up";
    case 0x0002: return "down";
    case 0x0004: return "left";
    case 0x0008: return "right";
    default: return "?";
    }
}

} // namespace

void WatchDevice(IUnknown* unknown)
{
    static std::atomic<bool> done{false};
    if (!unknown || done.exchange(true))
        return;
    ID3D11Device* device = nullptr;
    if (FAILED(unknown->QueryInterface(__uuidof(ID3D11Device), reinterpret_cast<void**>(&device))) || !device)
    {
        done.store(false);
        return;
    }
    void** vt = *reinterpret_cast<void***>(device);
    TakePrintsFromFile(); // (the game's DLL is already gone by now: read the file)
    if (MH_CreateHook(vt[18], reinterpret_cast<void*>(&HookedCreateComputeShader), reinterpret_cast<void**>(&g_createCs)) == MH_OK)
        MH_EnableHook(vt[18]); // (THERMAL HEAT SHADERS: CreateComputeShader)
    MH_STATUS st = MH_CreateHook(vt[15], reinterpret_cast<void*>(&HookedCreatePixelShader), reinterpret_cast<void**>(&g_createPs));
    if (st == MH_OK)
        st = MH_EnableHook(vt[15]);
    const bool loaded = GetModuleHandleA("shadercontainer_engine_win64_f.dll") != nullptr;
    BPVR_LOG("night vision: CreatePixelShader watch %s; the shader container DLL %s", st == MH_OK ? "on" : MH_StatusToString(st),
             loaded ? "is ALREADY loaded (shaders made before now are missed)" : "isn't loaded yet (good: its shaders come after)");
    device->Release();
}

// BUTTON TRACE (settings::kTraceButton: d-pad right = NVG, RB = shoulder swap; diagnostics 2026-12-10 night; user: "look for the actual code that
// triggers the nvg change"). A d-pad right press is held back from the game for 0.5 s (stage 1), then let through for
// 150 ms (stage 2 lasts 1.5 s): game.cpp's NVG STATE SEARCH snapshots the player's memory in both stages to find the
// dword the toggle flips, and guard-watches it on a later press for the instruction that writes it.
namespace {
enum TracePhase { kIdle = 0, kBefore = 1, kAfter = 2 };
std::atomic<int> g_phase{kIdle};
std::atomic<unsigned long long> g_t0{0};
std::atomic<unsigned> g_presses{0};
bool g_waitRelease = false;
} // namespace

int TraceStage() { return g_phase.load(); }
unsigned long long TraceStageMs() { return GetTickCount64() - g_t0.load(); }
unsigned TracePresses() { return g_presses.load(); }

unsigned short TracedButton()
{
    return settings::kTraceButton == 1 ? 0x0008 /* d-pad right */ : settings::kTraceButton == 2 ? 0x0200 /* RB */ : 0;
}

bool TracedButtonOut(bool real)
{
    const unsigned long long now = GetTickCount64();
    static bool lastReal = false;
    const bool rising = real && !lastReal;
    lastReal = real;
    const int phase = g_phase.load();
    if (phase == kIdle)
    {
        if (g_waitRelease)
        {
            if (!real)
                g_waitRelease = false;
            return false;
        }
        if (!TracedButton())
            return real;
        if (rising)
        {
            g_t0.store(now);
            g_presses.fetch_add(1);
            g_phase.store(kBefore);
            BPVR_LOG("button trace: %s press %u held back 0.5 s", settings::kTraceButtonNames[settings::kTraceButton], g_presses.load());
        }
        return false;
    }
    if (phase == kBefore && now - g_t0.load() >= 500)
    {
        g_t0.store(now); // (the press reaches the game now)
        g_phase.store(kAfter);
        return true;
    }
    if (phase == kAfter && now - g_t0.load() < 150)
        return true;
    if (phase == kAfter && now - g_t0.load() >= 3500)
    {
        g_phase.store(kIdle);
        g_waitRelease = real;
    }
    return false;
}

void OnPixelShaderNv(ID3D11PixelShader* ps);

void OnPixelShader(ID3D11PixelShader* ps)
{
    OnPixelShaderNv(ps);
}

void OnPixelShaderNv(ID3D11PixelShader* ps)
{
    // (2026-12-11: night vision / thermal on now come from their lighting draws -- OnLightingDraw)
    if (!ps)
        return;
    for (int k = 0; k < kHeat; ++k) // (THERMAL HEAT SHADERS: binds per frame)
        if (g_heatShader[k].load(std::memory_order_relaxed) == ps)
            g_heatUses[k].fetch_add(1, std::memory_order_relaxed);
}

bool NightVisionOn() { return GetTickCount64() - g_nvTick.load(std::memory_order_relaxed) < 250; }
bool ThermalOn() { return GetTickCount64() - g_thermalTick.load(std::memory_order_relaxed) < 250; }

void OnDpad(unsigned short button)
{
    g_dpadButton.store(button);
    g_dpadBefore.store((NightVisionOn() ? 1 : 0) | (ThermalOn() ? 2 : 0));
    g_dpadAt.store(GetTickCount64());
    if (button == 0x0008) // d-pad right: the NVG flips down / cycles -- learn its parts then, if not known yet
        culltrace::RequestLearn(GetTickCount64() + 1500);
}


int LightingVariant(ID3D11PixelShader* ps)
{
    if (!ps)
        return -1;
    for (int i = 0; i < kLighting; ++i)
        if (g_lightingPs[i].load(std::memory_order_relaxed) == ps)
            return i;
    return -1;
}

// NV ONLY THROUGH THE LENSES (2026-12-11): the normal variant the game drew last, per family (0 HDRLighting_*, 1
// HDRDisplay_*) -- drawn around the lenses while the NV / thermal one is on.
namespace {
std::atomic<int> g_lastNormal[2] = {-1, -1};
bool IsDisplay(int i) { return strncmp(kLightingNames[i], "HDRDisplay_", 11) == 0; }
bool IsGamma(int i) { return strstr(kLightingNames[i], "GammaOnly") != nullptr; }
} // namespace

// (2026-12-11, user: thermal looked no different -- the scene itself is rendered as heat when a view's thermal flag is
// on, so the normal lighting pass outside the lenses still shows heat: only NV is split)
bool IsLensVariant(int v) { return v >= 0 && v < kLighting && IsNv(v); }

ID3D11PixelShader* NormalFor(int v)
{
    if (v < 0 || v >= kLighting)
        return nullptr;
    const int family = IsDisplay(v) ? 1 : 0;
    int n = g_lastNormal[family].load(std::memory_order_relaxed);
    if (n < 0)
        n = family ? 8 : 0; // (HDRDisplay_HDRLighting / HDRLighting: never seen this session)
    return g_lightingPs[n].load(std::memory_order_relaxed);
}

// THERMAL HEAT SHADERS: every CSSetShader (culltrace.cpp's hook).
void OnComputeShader(void* cs)
{
    if (!cs)
        return;
    for (int k = 0; k < kHeat; ++k)
        if (g_heatShader[k].load(std::memory_order_relaxed) == cs)
            g_heatUses[k].fetch_add(1, std::memory_order_relaxed);
}

// THERMAL COLOUR FILL (2026-12-11): the scene's lighting variants (not GammaOnly, NV or thermal) and the thermal variant
// of the same family.
bool IsFillVariant(int v) { return v >= 0 && v < kLighting && !IsNv(v) && !IsThermal(v) && !IsGamma(v); }

ID3D11PixelShader* ThermalFor(int v)
{
    if (v < 0 || v >= kLighting)
        return nullptr;
    return g_lightingPs[IsDisplay(v) ? 14 : 7].load(std::memory_order_relaxed); // (HDRDisplay_HDRLighting_THERMAL / HDRLighting_THERMAL)
}

void OnLightingDraw(ID3D11DeviceContext* c, int v, unsigned count, char kind)
{
    if (v < 0 || v >= kLighting)
        return;
    // (2026-12-11: night vision / thermal on = their lighting variant drawn -- the PSSetShader check followed only the
    // first NV variant made, HDRDisplay_..._NV, which the game doesn't use in SDR)
    if (IsNv(v))
    {
        g_nvUses.fetch_add(1, std::memory_order_relaxed);
        g_nvTick.store(GetTickCount64(), std::memory_order_relaxed);
    }
    else if (IsThermal(v))
        g_thermalTick.store(GetTickCount64(), std::memory_order_relaxed);
    else if (!IsGamma(v))
        g_lastNormal[IsDisplay(v) ? 1 : 0].store(v, std::memory_order_relaxed);
    g_lightingSeen.fetch_or(1u << v, std::memory_order_relaxed);
    g_lightingDraws[v].fetch_add(1, std::memory_order_relaxed);
    const unsigned long long now = GetTickCount64();
    {
        std::lock_guard<std::mutex> lock(g_lightingLogMutex);
        if (now < g_lightingLogged[v])
            return;
        g_lightingLogged[v] = now + 10000;
    }
    ID3D11RenderTargetView* rtv[2] = {};
    ID3D11DepthStencilView* dsv = nullptr;
    c->OMGetRenderTargets(2, rtv, &dsv);
    char rt0[96], rt1[96], ds[96];
    DescribeView(rtv[0], rt0, sizeof(rt0));
    DescribeView(rtv[1], rt1, sizeof(rt1));
    DescribeView(dsv, ds, sizeof(ds));
    D3D11_VIEWPORT vp{};
    UINT nvp = 1;
    c->RSGetViewports(&nvp, &vp);
    ID3D11ShaderResourceView* srv[16] = {};
    c->PSGetShaderResources(0, 16, srv);
    ID3D11Buffer* cb[14] = {};
    c->PSGetConstantBuffers(0, 14, cb);
    char srvs[64] = "", cbs[48] = "";
    for (int i = 0; i < 16; ++i)
    {
        strncat_s(srvs, srv[i] ? "x" : ".", _TRUNCATE);
        if (srv[i])
            srv[i]->Release();
    }
    for (int i = 0; i < 14; ++i)
    {
        strncat_s(cbs, cb[i] ? "x" : ".", _TRUNCATE);
        if (cb[i])
            cb[i]->Release();
    }
    ID3D11DepthStencilState* dss = nullptr;
    UINT ref = 0;
    c->OMGetDepthStencilState(&dss, &ref);
    D3D11_DEPTH_STENCIL_DESC dd{};
    if (dss)
    {
        dss->GetDesc(&dd);
        dss->Release();
    }
    BPVR_LOG("night vision: lighting pass %s: draw '%c' %u verts, %s context, RT0 %s, RT1 %s, depth %s (depth test %d, stencil %d), viewport %.0f,%.0f "
             "%.0fx%.0f, PS SRVs 0-15 [%s], PS CBs 0-13 [%s]",
             kLightingNames[v], kind, count, c->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE ? "immediate" : "deferred", rt0, rt1, ds, dd.DepthEnable,
             dd.StencilEnable, vp.TopLeftX, vp.TopLeftY, vp.Width, vp.Height, srvs, cbs);
    for (auto* r : rtv)
        if (r)
            r->Release();
    if (dsv)
        dsv->Release();
}
void Frame()
{
    // (NV passes in the frame just presented; logged every 5 s while night vision is on -- with two views, 1 = only one
    // view (the left?) gets the night vision: user 2026-12-10, "the first nvg shader was only shown in the left eye")
    g_nvUsesLast.store(g_nvUses.exchange(0, std::memory_order_relaxed), std::memory_order_relaxed);
    {
        // (LIGHTING PASS LOG: the variants drawn last frame, logged when the set changes)
        static unsigned last = ~0u;
        const unsigned seen = g_lightingSeen.exchange(0, std::memory_order_relaxed);
        int draws[kLighting];
        for (int i = 0; i < kLighting; ++i)
            draws[i] = g_lightingDraws[i].exchange(0, std::memory_order_relaxed);
        static int logs = 0;
        if (seen != last && logs < 80)
        {
            ++logs;
            last = seen;
            char list[256] = "";
            for (int i = 0; i < kLighting; ++i)
                if (seen & (1u << i))
                {
                    char one[64];
                    snprintf(one, sizeof(one), " %s x%d", kLightingNames[i], draws[i]);
                    strncat_s(list, one, _TRUNCATE);
                }
            BPVR_LOG("night vision: lighting pass this frame:%s", seen ? list : " none caught");
        }
    }
    {
        // (THERMAL HEAT SHADERS: which ran last frame, logged when the set changes -- with thermal on or off)
        static unsigned last = ~0u;
        static int logs = 0;
        unsigned seen = 0;
        int uses[kHeat];
        for (int k = 0; k < kHeat; ++k)
        {
            uses[k] = g_heatUses[k].exchange(0, std::memory_order_relaxed);
            if (uses[k])
                seen |= 1u << k;
        }
        if (seen != last && logs < 80)
        {
            ++logs;
            last = seen;
            char list[256] = "";
            for (int k = 0; k < kHeat; ++k)
                if (uses[k])
                {
                    char one[80];
                    snprintf(one, sizeof(one), " %s_%s x%d", kHeatNames[k], kHeatKinds[k], uses[k]);
                    strncat_s(list, one, _TRUNCATE);
                }
            BPVR_LOG("thermal: heat shaders bound last frame (thermal %s):%s", ThermalOn() ? "on" : settings::gThermalWanted ? "on, colour fill" : "off",
                     seen ? list : " none");
        }
    }
    {
        static unsigned long long next = 0;
        static int logs = 0;
        if ((NightVisionOn() || ThermalOn()) && GetTickCount64() >= next && logs < 40)
        {
            ++logs;
            next = GetTickCount64() + 5000;
            BPVR_LOG("night vision: on, %d NV pass(es) in the last frame%s", g_nvUsesLast.load(), ThermalOn() ? " (thermal on)" : "");
        }
    }
    // (the d-pad log: what a press did to the night vision, ~1.2 s later -- the NVG flips down first)
    const unsigned long long at = g_dpadAt.load();
    if (!at || GetTickCount64() - at <= 1200)
        return;
    g_dpadAt.store(0);
    static int logs = 0;
    const int before = g_dpadBefore.load(), after = (NightVisionOn() ? 1 : 0) | (ThermalOn() ? 2 : 0);
    if (logs++ < 60)
        BPVR_LOG("night vision: d-pad %s pressed: night vision %s -> %s (%d pass(es) a frame), thermal %s -> %s%s", DpadName(g_dpadButton.load()), before & 1 ? "on" : "off",
                 after & 1 ? "on" : "off", g_nvUsesLast.load(), before & 2 ? "on" : "off", after & 2 ? "on" : "off",
                 g_nvPs.load() ? "" : " (the NV shader was never caught: can't tell)");
    if (!g_nvPs.load() && logs <= 60)
        BPVR_LOG("night vision: pixel shaders made so far: %lld", g_created.load());
}

} // namespace bpvr::nvg
