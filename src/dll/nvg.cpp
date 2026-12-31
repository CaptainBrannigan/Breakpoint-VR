#include "nvg.h"
#include "hooks.h" // (TEXTURE CHURN, 2026-12-30: CountCreateTexture2D)
#include "texrecycle.h" // (DX11 TEXTURE RECYCLING, 2026-12-30)
#include "aerconst.h"
#include "culltrace.h"
#include "dxbc.h"
#include "game.h"
#include "glass.h" // (GLASS NEAR THE EYE, 2026-12-24: the glass shaders and the character vertex shaders noted at their creation)
#include "thermalown.h" // (THERMAL: COOL YOUR OWN BODY, 2026-12-24: the G-buffer heat shaders noted at their creation)
#include "gradelog.h"
#include "scoperender.h" // (2026-12-24, SCOPE RENDER: the SSBC AO copy per pass while our scope output is live in AER)
#include "stereo.h"
#include "vknvg.h" // (NIGHT VISION IN THE VULKAN HOST, 2026-12-30: the d-pad's learn request there)
#include "vrs.h"

#include "log.h"
#include "settings.h"

#include "../../third_party/minhook/include/MinHook.h"

#include <windows.h>
#include <intrin.h>
#include <d3d11.h>

#include "dlss.h" // (DLSS / DLAA, 2026-12-18: the own-work guard)

#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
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
// SHADER IDENTITIES WITH A REFERENCE (2026-12-15, review NVG-2). The lighting, blur and heat shaders were known by the first
// object made, with no reference: had the game released and re-made one (a graphics / HDR change, a shader reload), the
// new one was never recognised (NV detection, the lens split, the thermal fill, the blur skip all stopping silently), and
// the freed address could come back as another shader (a draw dropped, or LensSplitDraw binding a freed object). Now each
// tracked shader is AddRef'd and kept for the session -- its address can't be reused -- and a re-made one becomes the
// current (the one bound), the older ones still recognised; at most kOlder older objects per shader, later ones aren't
// tracked (logged). Track() is under g_trackMutex (the creating threads); readers only load the atomics.
constexpr int kOlder = 7;
std::mutex g_trackMutex;
std::atomic<bool> g_anyOlder{false};
std::atomic<ID3D11PixelShader*> g_lightingOld[kLighting][kOlder] = {};
// 1 = the first object, 2 = a re-made one (now current), 0 = already known, -1 = not tracked (full).
template <typename T>
int Track(std::atomic<T*>& cur, std::atomic<T*> (&older)[kOlder], T* made)
{
    if (!made)
        return 0;
    T* prev = cur.load(std::memory_order_relaxed);
    if (prev == made)
        return 0;
    for (const auto& o : older)
        if (o.load(std::memory_order_relaxed) == made)
            return 0;
    if (!prev)
    {
        made->AddRef();
        cur.store(made, std::memory_order_release);
        return 1;
    }
    for (auto& o : older)
        if (!o.load(std::memory_order_relaxed))
        {
            made->AddRef();
            o.store(prev, std::memory_order_release); // (keeps its reference: still recognised, never reused)
            cur.store(made, std::memory_order_release);
            g_anyOlder.store(true, std::memory_order_release);
            return 2;
        }
    return -1;
}
template <typename T>
bool IsOlder(const std::atomic<T*> (&older)[kOlder], const void* p)
{
    for (const auto& o : older)
    {
        const void* v = o.load(std::memory_order_relaxed);
        if (!v)
            return false;
        if (v == p)
            return true;
    }
    return false;
}
// THERMAL HEAT SHADERS (2026-12-11, user: clear the thermal glow on the player's own body, NVGs and helmet): the engine's
// heat map shaders -- heat sources added by a compute pass, the map updated and rendered -- and the thermal histogram.
// Diagnostic: which of them run per frame, with thermal on and off; if the bodies' heat comes from heat sources, the
// player's own one can be found and left out.
constexpr int kHeat = 6;
constexpr const char* kHeatNames[kHeat] = {"Heatmap_AddHeatSource", "Heatmap_UpdateHeatmap", "ComputeHistogramThermal", "Heatmap_RenderHeatmap",
                                           "PhysicSnow_Draw_ThermalVision", "Heatmap_RenderHeatmap"};
constexpr const char* kHeatKinds[kHeat] = {"cs", "cs", "cs", "ps", "ps", "vs"};
Fingerprint g_heatPrints[kHeat];
std::atomic<IUnknown*> g_heatShader[kHeat] = {}; // (2026-12-15, NVG-2: referenced, re-made ones tracked)
std::atomic<IUnknown*> g_heatOld[kHeat][kOlder] = {};
std::atomic<int> g_heatUses[kHeat] = {};

// CONVERSATION BLUR SHADERS (2026-12-13, user: the conversation's forced blur "is still the same as before" -- the vtable
// copy on the PFX_DepthRangeBlur effect found 3 objects, hooked 1, and never dropped a pass). The effect's own pixel
// shaders (the downsample, the horizontal and vertical blurs, plain / edge-aware / fog), recognised as they're made; their
// draws are skipped while "Conversation blur (depth range)" is off, and each one's target / blend state is logged (is the
// vertical pass a blend over the scene, or a target that replaces it?).
constexpr int kBlur = 14;
constexpr const char* kBlurNames[kBlur] = {"DepthRangeBlur_GenHalfTarget",          "DepthRangeBlur_GenHalfTarget_Fog",
                                           "DepthRangeBlur_Horizontal_11x11",       "DepthRangeBlur_Horizontal_11x11_Edge",
                                           "DepthRangeBlur_Horizontal_11x11_Edge_Fog", "DepthRangeBlur_Horizontal_7x7",
                                           "DepthRangeBlur_Horizontal_7x7_Edge",    "DepthRangeBlur_Horizontal_7x7_Edge_Fog",
                                           "DepthRangeBlur_Vertical_11x11",         "DepthRangeBlur_Vertical_11x11_Edge",
                                           "DepthRangeBlur_Vertical_11x11_Edge_Fog", "DepthRangeBlur_Vertical_7x7",
                                           "DepthRangeBlur_Vertical_7x7_Edge",      "DepthRangeBlur_Vertical_7x7_Edge_Fog"};
constexpr const char* kBlurKinds[kBlur] = {"ps", "ps", "ps", "ps", "ps", "ps", "ps", "ps", "ps", "ps", "ps", "ps", "ps", "ps"};
Fingerprint g_blurPrints[kBlur];
std::atomic<IUnknown*> g_blurShader[kBlur] = {}; // (2026-12-15, NVG-2: referenced, re-made ones tracked)
std::atomic<IUnknown*> g_blurOld[kBlur][kOlder] = {};
std::atomic<int> g_blurDraws[kBlur] = {};
unsigned long long g_blurLogged[kBlur] = {};

// DEPTH OF FIELD IN SCENES (2026-12-17; hudeye.cpp BokehDraw). Read from the container's export table (scratchpad name_ids):
// the passes that drew only with the dialogue camera running (third person on), never in play, never with third person off,
// are the game's bokeh depth of field -- BokehDOFWeight (t0 t_DepthBuffer, t1 t_SourceTexture0 = the scene, cb5 cb_g_DOF:
// colour * 16 * CoC, CoC = clamp(|P.x / depth + P.y| * P.z, 0.075, 64)), BokehBlur1AB (two targets) and BokehBlur2 (depth, t1,
// t2 -> the blurred colour / 16, alpha 1/16). Its own lens DoF for the dialogue shot's 13.7-15.2 deg FOV. Neither the
// PFX_DepthOfField slot-2 gate nor the depth range blur's covers it (postfx.cpp: both answered "off" in those talks). The
// shaders are recognised as they're made (the HQ variants too); hudeye.cpp replaces the last pass with the sharp scene.
constexpr int kBokeh = 5;
constexpr const char* kBokehNames[kBokeh] = {"BokehDOFWeight", "BokehBlur1AB", "BokehBlur1AB_HQ", "BokehBlur2", "BokehBlur2_HQ"};
constexpr const char* kBokehKinds[kBokeh] = {"ps", "ps", "ps", "ps", "ps"};
constexpr int kBokehStages[kBokeh] = {1, 2, 2, 3, 3}; // (BokehStage: 1 weight, 2 blur 1, 3 blur 2)
Fingerprint g_bokehPrints[kBokeh];
std::atomic<IUnknown*> g_bokehShader[kBokeh] = {}; // (referenced, re-made ones tracked: Track)
std::atomic<IUnknown*> g_bokehOld[kBokeh][kOlder] = {};

// GAME SHARPENING SHADERS (2026-12-17, gradelog.cpp): the game's sharpening pass (PFX_Sharpen) is one of these compute
// shaders (which one runs isn't known: the colour log names it). All read cb5 cb_g_Sharpen (112 bytes).
constexpr int kSharpen = 4;
constexpr const char* kSharpenNames[kSharpen] = {"SharpenCS", "SharpenCS_HDR", "SharpenCS_HDR_HIGHRES", "CAS_FILTER"};
constexpr const char* kSharpenKinds[kSharpen] = {"cs", "cs", "cs", "cs"};
Fingerprint g_sharpenPrints[kSharpen];
std::atomic<IUnknown*> g_sharpenShader[kSharpen] = {}; // (referenced, re-made ones tracked: Track)
std::atomic<IUnknown*> g_sharpenOld[kSharpen][kOlder] = {};

// SSBC AO: EYE'S FRUSTUM (2026-12-18; the code is below NoteTaaHistory): the ambient occlusion compute shader recognised by
// its fingerprint from the container file (today 13260 bytes, checksum 5021F7646BAE4FE82C28252E5E6860C0).
constexpr const char* kSsbcNames[1] = {"SSBC_ComputeAO"};
constexpr const char* kSsbcKinds[1] = {"cs"};
Fingerprint g_ssbcPrint[1];

// SHADER NAMES (2026-12-17): every engine pixel shader the container exports (sg_<name>_ps with a g_<name>_ps_size), by its
// ShaderId (the DXBC checksum's first 8 bytes) -- so the conversation summary can say what a pass is (5944C1A4341D9F70 =
// TextureMulColor_ps, a plain textured quad, was learnt as "the backdrop"). Several names with one id: the first + " (+N)".
// Written once while the file is mapped (TakePrintsFromFile, before any draw hook reads it), read only after g_namesReady.
std::unordered_map<uint64_t, std::string> g_names;
std::atomic<bool> g_namesReady{false};

// THERMAL MODES (2026-12-13, user: "add alternate heat modes, white hot and black hot"). Static (the container's shaders
// disassembled, analysis/shaders; tools/shaders/Extract-ContainerShader.ps1): thermal's last pass, DepthRangeBlur_
// ThermalVertical_* (8 variants: 7x7 / 11x11, Ansel, HDR), holds the game's own grey modes --
//   if_nz cb1[92].y                  (cb_g_Frame m_WhiteHotThermal, offset 1476)
//     z = 0.5 + 0.75 * min(1, 2 * sat(heat - 0.3));  rgb = luma * z,  or 1 - luma * z when cb5[2].y (g_BlendingConsts) != 0
//   else                             the palette: t2 t_g_ThermalLUT by heat, with noise
// (t1 = the blurred scene: x heat, y the lit luminance, written by the lighting shaders' own `if_nz cb1[82].z` thermal
// branch.) The goggles never set that flag. So each variant gets two patched copies of its own bytecode, made when the
// game makes it: the test flipped (if_nz -> if_z: the grey branch while the flag is 0), the white / black select read from
// the same flag -- `ne r1.w, 0, cb1[92].y` (false: white hot) or `eq` (true: black hot) -- and the container's checksum
// (a modified MD5 over the bytes after it) recomputed. The checksum code is checked against the game's own bytecode
// first; a variant that isn't as expected gets no copies (logged). hudeye.cpp's PSSetShader hook binds the copy for
// settings::kThermalMode in place of the game's.
constexpr int kThermalV = 8;
constexpr const char* kThermalVNames[kThermalV] = {"DepthRangeBlur_ThermalVertical_7x7",         "DepthRangeBlur_ThermalVertical_7x7_HDR",
                                                   "DepthRangeBlur_ThermalVertical_7x7_Ansel",   "DepthRangeBlur_ThermalVertical_7x7_Ansel_HDR",
                                                   "DepthRangeBlur_ThermalVertical_11x11",       "DepthRangeBlur_ThermalVertical_11x11_HDR",
                                                   "DepthRangeBlur_ThermalVertical_11x11_Ansel", "DepthRangeBlur_ThermalVertical_11x11_Ansel_HDR"};
Fingerprint g_thermalVPrints[kThermalV];
std::atomic<ID3D11PixelShader*> g_thermalVPs[kThermalV] = {};
std::atomic<ID3D11PixelShader*> g_thermalVCopy[kThermalV][2] = {}; // [0] white hot, [1] black hot
std::atomic<int> g_thermalVUses{0};                                // (the game's own thermal pass bound, per frame)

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

// SHADER NAMES: every export sg_<name>_ps that has a g_<name>_ps_size, its bytecode resolved as ReadPrintsFrom does, the id =
// the u64 at the bytecode + 4. The names point into the mapped file (copied by the caller before it is freed). No C++ objects
// to unwind: __try. -1: the export table faulted.
struct NameHit
{
    uint64_t id;
    const char* name; // without "sg_"
};
int ReadNamesRaw(const uint8_t* base, NameHit* out, int cap)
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
        for (uint32_t i = 0; i < ex->NumberOfNames && n < cap; ++i)
        {
            const char* name = reinterpret_cast<const char*>(base + names[i]);
            const size_t len = strnlen(name, 200);
            if (len < 7 || len >= 160 || strncmp(name, "sg_", 3) != 0 || strcmp(name + len - 3, "_ps") != 0)
                continue;
            char sizeSym[192];
            snprintf(sizeSym, sizeof(sizeSym), "g_%s_size", name + 3);
            const uint32_t p = funcs[ords[i]], s = rvaOf(sizeSym);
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

void ReadNamesFrom(const uint8_t* base)
{
    if (g_namesReady.load(std::memory_order_acquire))
        return; // (written once: readers never see it change)
    std::vector<NameHit> hits(16384);
    const int n = ReadNamesRaw(base, hits.data(), static_cast<int>(hits.size()));
    if (n < 0)
    {
        BPVR_LOG("shader names: reading the shader container file's exports faulted -- passes stay unnamed");
        return;
    }
    std::unordered_map<uint64_t, std::pair<std::string, int>> byId;
    for (int i = 0; i < n; ++i)
    {
        auto it = byId.find(hits[i].id);
        if (it == byId.end())
            byId.emplace(hits[i].id, std::make_pair(std::string(hits[i].name), 1));
        else
            ++it->second.second;
    }
    int shared = 0;
    for (auto& p : byId)
    {
        std::string s = p.second.first;
        if (p.second.second > 1)
        {
            ++shared;
            s += " (+" + std::to_string(p.second.second - 1) + ")";
        }
        g_names.emplace(p.first, std::move(s));
    }
    g_namesReady.store(true, std::memory_order_release);
    BPVR_LOG("shader names: %d engine pixel shaders named from the container file (%d ids shared by more names)", n, shared);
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
    const int blur = ReadPrintsFrom(base, kBlurNames, kBlurKinds, kBlur, g_blurPrints); // (CONVERSATION BLUR SHADERS)
    const int thermalV = ReadPrintsFrom(base, kThermalVNames, nullptr, kThermalV, g_thermalVPrints); // (THERMAL MODES)
    const int bokeh = ReadPrintsFrom(base, kBokehNames, kBokehKinds, kBokeh, g_bokehPrints); // (DEPTH OF FIELD IN SCENES)
    const int sharpen = ReadPrintsFrom(base, kSharpenNames, kSharpenKinds, kSharpen, g_sharpenPrints); // (GAME SHARPENING SHADERS)
    const int ssbc = ReadPrintsFrom(base, kSsbcNames, kSsbcKinds, 1, g_ssbcPrint); // (SSBC AO: EYE'S FRUSTUM)
    ReadNamesFrom(base); // (SHADER NAMES: before the file is freed -- the names point into it)
    aerconst::ReadNames(base); // (AER CONSTANTS: the temporal pass census's ids, pixel and compute shaders)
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
    BPVR_LOG("conversation blur: %d of %d depth range blur shader fingerprints read", blur, kBlur);
    BPVR_LOG("thermal modes: %d of %d thermal pass shader fingerprints read", thermalV, kThermalV);
    BPVR_LOG("depth of field (scenes): %d of %d bokeh shader fingerprints read", bokeh, kBokeh);
    BPVR_LOG("colour log: %d of %d game sharpening shader fingerprints read", sharpen, kSharpen);
    if (ssbc > 0)
        BPVR_LOG("AO (SSBC) eye's frustum: SSBC_ComputeAO_cs fingerprint read (%u bytes)", g_ssbcPrint[0].size);
    else
        BPVR_LOG("AO (SSBC) eye's frustum: no SSBC_ComputeAO_cs export in the container file -- the AO stays the game's");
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

int MatchBlur(const void* code, SIZE_T n)
{
    if (!code || n < 20)
        return -1;
    __try
    {
        if (memcmp(code, "DXBC", 4) != 0)
            return -1;
        for (int i = 0; i < kBlur; ++i)
            if (g_blurPrints[i].have && g_blurPrints[i].size == n && memcmp(static_cast<const char*>(code) + 4, g_blurPrints[i].sum, 16) == 0)
                return i;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
    return -1;
}

// DEPTH OF FIELD IN SCENES: a made shader -> its bokeh entry, -1 = none.
int MatchBokeh(const void* code, SIZE_T n)
{
    if (!code || n < 20)
        return -1;
    __try
    {
        if (memcmp(code, "DXBC", 4) != 0)
            return -1;
        for (int i = 0; i < kBokeh; ++i)
            if (g_bokehPrints[i].have && g_bokehPrints[i].size == n && memcmp(static_cast<const char*>(code) + 4, g_bokehPrints[i].sum, 16) == 0)
                return i;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
    return -1;
}

// GAME SHARPENING SHADERS: a made compute shader -> its entry, -1 = none.
int MatchSharpen(const void* code, SIZE_T n)
{
    if (!code || n < 20)
        return -1;
    __try
    {
        if (memcmp(code, "DXBC", 4) != 0)
            return -1;
        for (int i = 0; i < kSharpen; ++i)
            if (g_sharpenPrints[i].have && g_sharpenPrints[i].size == n && memcmp(static_cast<const char*>(code) + 4, g_sharpenPrints[i].sum, 16) == 0)
                return i;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
    return -1;
}

// SSBC AO: EYE'S FRUSTUM: a made compute shader is SSBC_ComputeAO_cs (its size and DXBC checksum).
bool MatchSsbc(const void* code, SIZE_T n)
{
    if (!code || n < 20 || !g_ssbcPrint[0].have || g_ssbcPrint[0].size != n)
        return false;
    __try
    {
        return memcmp(code, "DXBC", 4) == 0 && memcmp(static_cast<const char*>(code) + 4, g_ssbcPrint[0].sum, 16) == 0;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
    return false;
}

void NoteHeatShader(int i, IUnknown* shader, long long made)
{
    if (i < 0 || !shader)
        return;
    int r = 0;
    {
        std::lock_guard<std::mutex> lock(g_trackMutex);
        r = Track(g_heatShader[i], g_heatOld[i], shader); // (SHADER IDENTITIES WITH A REFERENCE)
    }
    if (r == 1)
        BPVR_LOG("thermal: heat shader %s_%s made (%p, shader #%lld)", kHeatNames[i], kHeatKinds[i], static_cast<void*>(shader), made);
    else if (r == 2)
        BPVR_LOG("thermal: heat shader %s_%s made again (%p, shader #%lld): the new one is current, the older one still recognised", kHeatNames[i],
                 kHeatKinds[i], static_cast<void*>(shader), made);
    else if (r < 0)
        BPVR_LOG("thermal: heat shader %s_%s made again (%p) -- more than %d times: not tracked", kHeatNames[i], kHeatKinds[i], static_cast<void*>(shader),
                 kOlder + 1);
}

using CreateComputeShaderFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11ComputeShader**);
CreateComputeShaderFn g_createCs = nullptr;
std::atomic<long long> g_createdCs{0};

// RETICLE REGISTRY (game.cpp, 2026-12-13): every shader view the game makes is offered to the reticle finder -- the
// reticle textures are caught as they are created (ID3D11Device::CreateShaderResourceView, vtable slot 7).
using CreateSrvFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, ID3D11Resource*, const D3D11_SHADER_RESOURCE_VIEW_DESC*, ID3D11ShaderResourceView**);
CreateSrvFn g_createSrv = nullptr;
// DLSS / DLAA (2026-12-18; dlss.cpp): every device hook here (shader views, compute / pixel shaders, the allocation watch) passes
// a call made inside the mod's DLSS / NGX work (dlss::InOwnWork: NGX's own resources and shaders, the mod's DLSS textures)
// straight to D3D -- not offered to the reticle registry, the census, VRS's shader flags or the allocation counts.
HRESULT STDMETHODCALLTYPE HookedCreateSrv(ID3D11Device* d, ID3D11Resource* res, const D3D11_SHADER_RESOURCE_VIEW_DESC* desc, ID3D11ShaderResourceView** out)
{
    if (dlss::InOwnWork())
        return g_createSrv(d, res, desc, out);
    const HRESULT hr = g_createSrv(d, res, desc, out);
    if (SUCCEEDED(hr) && res && out && *out)
        bpvr::game::ReticleViewCreated(res, *out);
    return hr;
}

// THERMAL MODES: MD5's block step (RFC 1321) and the DXBC container's checksum over the bytes after it (offset 20 on) --
// every full 64-byte block, then the last block with the bit count FIRST, the rest of the bytes, 0x80, and
// (bits >> 2) | 1 as its last dword (56 or more bytes left: they get their own padded block, then one with only the two
// counts); the MD5 state itself is the checksum (no MD5 finish).
void Md5Block(uint32_t st[4], const uint8_t* p)
{
    static const int kS[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20,
                               4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
    static uint32_t kK[64];
    static std::once_flag once;
    std::call_once(once, [] {
        for (int i = 0; i < 64; ++i)
            kK[i] = static_cast<uint32_t>(static_cast<long long>(std::floor(std::fabs(std::sin(static_cast<double>(i + 1))) * 4294967296.0)));
    });
    uint32_t m[16];
    memcpy(m, p, sizeof(m));
    uint32_t a = st[0], b = st[1], c = st[2], d = st[3];
    for (int i = 0; i < 64; ++i)
    {
        uint32_t f;
        int g;
        if (i < 16)
        {
            f = (b & c) | (~b & d);
            g = i;
        }
        else if (i < 32)
        {
            f = (d & b) | (~d & c);
            g = (5 * i + 1) % 16;
        }
        else if (i < 48)
        {
            f = b ^ c ^ d;
            g = (3 * i + 5) % 16;
        }
        else
        {
            f = c ^ (b | ~d);
            g = (7 * i) % 16;
        }
        const uint32_t t = d, x = a + f + kK[i] + m[g];
        d = c;
        c = b;
        b = b + ((x << kS[i]) | (x >> (32 - kS[i])));
        a = t;
    }
    st[0] += a;
    st[1] += b;
    st[2] += c;
    st[3] += d;
}

void DxbcChecksum(const uint8_t* data, size_t n, uint8_t out[16])
{
    uint32_t st[4] = {0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u};
    const uint8_t* p = data + 20;
    const size_t size = n - 20, full = size & ~static_cast<size_t>(63), last = size - full;
    const uint32_t bits = static_cast<uint32_t>(size * 8), tail = (bits >> 2) | 1u;
    for (size_t o = 0; o < full; o += 64)
        Md5Block(st, p + o);
    uint8_t blk[64] = {};
    if (last >= 56)
    {
        memcpy(blk, p + full, last);
        blk[last] = 0x80;
        Md5Block(st, blk);
        memset(blk, 0, sizeof(blk));
        memcpy(blk, &bits, 4);
    }
    else
    {
        memcpy(blk, &bits, 4);
        memcpy(blk + 4, p + full, last);
        blk[4 + last] = 0x80;
    }
    memcpy(blk + 60, &tail, 4);
    Md5Block(st, blk);
    memcpy(out, st, 16);
}

int FindTokens(const std::vector<uint8_t>& d, const uint32_t* seq, int count, size_t from)
{
    const size_t bytes = 4 * static_cast<size_t>(count);
    for (size_t o = from; o + bytes <= d.size(); o += 4)
        if (memcmp(d.data() + o, seq, bytes) == 0)
            return static_cast<int>(o);
    return -1;
}

// THERMAL MODES: one variant's bytecode patched into its white hot (black = false) or black hot copy; false = the two
// instructions aren't where / what they should be.
bool PatchThermalV(std::vector<uint8_t>& d, bool black)
{
    static const uint32_t kIf[4] = {0x0404001Fu, 0x0020801Au, 1u, 92u};                                               // if_nz cb1[92].y
    static const uint32_t kNe[11] = {0x0B000039u, 0x00100082u, 1u, 0x00004002u, 0u, 0u, 0u, 0u, 0x0020801Au, 5u, 2u}; // ne r1.w, l(0,0,0,0), cb5[2].y
    const int a = FindTokens(d, kIf, 4, 0);
    const int b = a < 0 ? -1 : FindTokens(d, kNe, 11, static_cast<size_t>(a));
    if (a < 0 || b < 0)
        return false;
    const uint32_t ifz = 0x0400001Fu, op = black ? 0x0B000018u : 0x0B000039u, cb = 1u, el = 92u; // if_z; eq / ne; cb1[92]
    memcpy(d.data() + a, &ifz, 4);
    memcpy(d.data() + b, &op, 4);
    memcpy(d.data() + b + 36, &cb, 4);
    memcpy(d.data() + b + 40, &el, 4);
    DxbcChecksum(d.data(), d.size(), d.data() + 4);
    return true;
}

int MatchThermalV(const void* code, SIZE_T n)
{
    if (!code || n < 20)
        return -1;
    __try
    {
        if (memcmp(code, "DXBC", 4) != 0)
            return -1;
        for (int i = 0; i < kThermalV; ++i)
            if (g_thermalVPrints[i].have && g_thermalVPrints[i].size == n && memcmp(static_cast<const char*>(code) + 4, g_thermalVPrints[i].sum, 16) == 0)
                return i;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
    return -1;
}

// THERMAL MODES: the game made one of the thermal pass's variants -- its two copies are made (once per variant).
void NoteThermalV(ID3D11Device* d, int i, const void* code, SIZE_T n, ID3D11PixelShader* made)
{
    if (i < 0 || i >= kThermalV)
        return;
    g_thermalVPs[i].store(made);
    if (g_thermalVCopy[i][0].load() || g_thermalVCopy[i][1].load())
        return;
    std::vector<uint8_t> own(static_cast<const uint8_t*>(code), static_cast<const uint8_t*>(code) + n);
    uint8_t sum[16];
    DxbcChecksum(own.data(), own.size(), sum);
    if (memcmp(sum, own.data() + 4, 16) != 0)
    {
        BPVR_LOG("thermal modes: %s made (%p), but our checksum of its bytecode isn't the game's -- no white / black hot copies", kThermalVNames[i],
                 static_cast<void*>(made));
        return;
    }
    int ok = 0;
    HRESULT hrs[2] = {E_FAIL, E_FAIL};
    for (int m = 0; m < 2; ++m)
    {
        std::vector<uint8_t> copy = own;
        if (!PatchThermalV(copy, m == 1))
            continue;
        ID3D11PixelShader* ps = nullptr;
        hrs[m] = g_createPs(d, copy.data(), copy.size(), nullptr, &ps);
        if (SUCCEEDED(hrs[m]) && ps)
        {
            vrs::NoteShader(copy.data(), copy.size(), ps); // (VRS: ALPHA-TESTED AT FULL RATE: made past the hook -- its address re-judged)
            g_thermalVCopy[i][m].store(ps);
            ++ok;
        }
    }
    BPVR_LOG("thermal modes: %s made (%p, %zu bytes): %d of 2 copies made (white hot %08lX, black hot %08lX)", kThermalVNames[i], static_cast<void*>(made),
             static_cast<size_t>(n), ok, static_cast<unsigned long>(hrs[0]), static_cast<unsigned long>(hrs[1]));
}

// TAA HISTORY IN MOTION (2026-12-18; settings::kTaaMotionHistory; the stereo clarity analysis: two-view at render scale 2.0,
// ~37 fps, the image shimmering under head motion). Why: every TemporalAA_*_ps variant weights the current frame by at least
//   m = pow(min(0.025 * |motion in full-res px|, 1), 0.8)   (TemporalAA_ColorBoxYCoCg_Clamp_ps.asm ~720-725; lerp to 1 by m at
//                                                            ~919-938)
// and at 37 fps a 10-30 deg/s head turn is 6-19 px a frame: m = 0.25-0.75, so almost no history is kept and the raw jittered
// frames show. The static world's reprojection is right per eye (motion vectors and previous matrices checked in two-view),
// so more history is safe there (moving objects and the weapon may trail). What: when the game makes a TAA pixel shader (the
// census names it: aerconst::TaaPixelShaderName, a TemporalAA_*_ps export by id + size), two patched copies of ITS bytecode
// are made: the 0.025 literal (0x3CCCCCCD) found as the program's only immediate operand with that value (dxbc.cpp; not
// exactly one = no copies, logged), scaled by 0.5 (2x longer: 0.0125) / 0.25 (4x longer: 0.00625) -- the same weight then
// needs 2x / 4x the motion; the container's checksum recomputed (DxbcChecksum, itself checked against the game's bytecode
// first); made through the ORIGINAL CreatePixelShader (g_createPs). The game's object is AddRef'd and kept (as Track does:
// its address can't come back as another shader while we'd swap it); a re-made object of the same bytecode reuses the
// copies. hudeye.cpp's PSSetShader hook binds the copy for the setting in place of the game's (the context keeps the game's
// as bound). Two-view and AER alike (a bind-time swap). How verified: offline, the reader found exactly one 0x3CCCCCCD
// immediate in each of the 17 TemporalAA_*_ps in analysis\shaders_all (at 0x4BDC / 0x4C18 / 0x4BAC, the only such dword in
// each file); live: "TAA history in motion" lines (untested in game).
constexpr int kTaaEntries = 32;
constexpr uint32_t kTaaMotionLiteral = 0x3CCCCCCDu; // 0.025f
struct TaaHistory
{
    std::atomic<ID3D11PixelShader*> game{nullptr};
    std::atomic<ID3D11PixelShader*> copy[2] = {}; // [0] 2x longer, [1] 4x longer
    uint64_t id = 0;
    uint32_t size = 0;
    const char* name = "";
};
TaaHistory g_taaHist[kTaaEntries];
std::atomic<int> g_taaHistCount{0}; // (entries are filled in order under g_taaHistMutex, then published)
std::mutex g_taaHistMutex;
std::atomic<long long> g_taaHistBinds{0}, g_taaHistSwaps{0};
std::atomic<int> g_taaHistPatched{0}, g_taaHistSkipped{0};

void NoteTaaHistory(ID3D11Device* d, const void* code, SIZE_T n, ID3D11PixelShader* made)
{
    const char* name = made ? aerconst::TaaPixelShaderName(code, n) : nullptr;
    if (!name)
        return;
    std::lock_guard<std::mutex> lock(g_taaHistMutex);
    const int count = g_taaHistCount.load(std::memory_order_relaxed);
    for (int k = 0; k < count; ++k)
        if (g_taaHist[k].game.load(std::memory_order_relaxed) == made)
            return;
    if (count >= kTaaEntries)
    {
        static bool told = false;
        if (!told)
        {
            told = true;
            BPVR_LOG("TAA history in motion: %s made (%p) -- more than %d TAA shader objects: not swapped", name, static_cast<void*>(made), kTaaEntries);
        }
        return;
    }
    TaaHistory& e = g_taaHist[count];
    memcpy(&e.id, static_cast<const uint8_t*>(code) + 4, sizeof(e.id));
    e.size = static_cast<uint32_t>(n);
    e.name = name;
    // The same bytecode made again (another object): its copies.
    for (int k = 0; k < count; ++k)
        if (g_taaHist[k].id == e.id && g_taaHist[k].size == e.size && g_taaHist[k].copy[0].load() && g_taaHist[k].copy[1].load())
        {
            e.copy[0].store(g_taaHist[k].copy[0].load());
            e.copy[1].store(g_taaHist[k].copy[1].load());
            break;
        }
    if (!e.copy[0].load())
    {
        std::vector<uint8_t> own(static_cast<const uint8_t*>(code), static_cast<const uint8_t*>(code) + n);
        uint8_t sum[16];
        DxbcChecksum(own.data(), own.size(), sum);
        size_t offs[4] = {};
        const int hits = memcmp(sum, own.data() + 4, 16) == 0 ? dxbc::FindImmediate32(own.data(), own.size(), kTaaMotionLiteral, offs, 4) : -2;
        if (hits != 1)
        {
            g_taaHistSkipped.fetch_add(1, std::memory_order_relaxed);
            BPVR_LOG("TAA history in motion: %s made (%p, %zu bytes) -- SKIPPED: %s; the game's shader stays", name, static_cast<void*>(made),
                     static_cast<size_t>(n),
                     hits == -2   ? "our checksum of its bytecode isn't the game's"
                     : hits == -1 ? "its instructions couldn't be walked"
                     : hits == 0  ? "no 0.025 motion literal among its immediates"
                                  : "the 0.025 literal is there more than once (which one is the motion weight isn't known)");
        }
        else
        {
            float lit = 0.0f;
            memcpy(&lit, own.data() + offs[0], sizeof(lit));
            HRESULT hrs[2] = {E_FAIL, E_FAIL};
            for (int m = 0; m < 2; ++m)
            {
                std::vector<uint8_t> copy = own;
                const float scaled = lit * (m == 0 ? 0.5f : 0.25f); // (a power of two: exact)
                memcpy(copy.data() + offs[0], &scaled, sizeof(scaled));
                DxbcChecksum(copy.data(), copy.size(), copy.data() + 4);
                ID3D11PixelShader* ps = nullptr;
                hrs[m] = g_createPs(d, copy.data(), copy.size(), nullptr, &ps);
                if (SUCCEEDED(hrs[m]) && ps)
                {
                    vrs::NoteShader(copy.data(), copy.size(), ps); // (made past the hook: its address re-judged)
                    e.copy[m].store(ps);
                }
            }
            if (e.copy[0].load() && e.copy[1].load())
                g_taaHistPatched.fetch_add(1, std::memory_order_relaxed);
            BPVR_LOG("TAA history in motion: %s made (%p, %zu bytes): the motion literal %g at byte 0x%zX -> copies %g (2x longer) %s, %g (4x longer) %s "
                     "(%08lX / %08lX)",
                     name, static_cast<void*>(made), static_cast<size_t>(n), lit, offs[0], lit * 0.5f, e.copy[0].load() ? "made" : "FAILED", lit * 0.25f,
                     e.copy[1].load() ? "made" : "FAILED", static_cast<unsigned long>(hrs[0]), static_cast<unsigned long>(hrs[1]));
        }
    }
    else
        BPVR_LOG("TAA history in motion: %s made again (%p): the earlier copies serve it", name, static_cast<void*>(made));
    made->AddRef(); // (kept for the session: its address can't become another shader we'd swap)
    e.game.store(made, std::memory_order_release);
    g_taaHistCount.store(count + 1, std::memory_order_release);
}

// SSBC AO: EYE'S FRUSTUM (2026-12-18; settings::kSsbcFix, dashboard "AO: eye's frustum"; the row trim, user: "Trim it next").
// Why: the game's screen-space AO, SSBC_ComputeAO_cs, rebuilds each pixel's view position as
//   pos = depth * (ndc * ProjFoVScale, -1),  ndc = mad(uv, (2, -2), (-1, 1))   (SSBC_ComputeAO_cs.asm 476-480 the centre pixel,
//                                                                               507-509 the samples, there in .zw)
// -- a CENTRED frustum: no offset term, and cb_g_SSBC has no offset member (ProjFoVScale @72 is a scale only), so it can't be
// fixed in its constants as the sun tiles are. A view whose frustum is off-centre -- two-view with the row trim (vertical
// [-halfV, vtTrim]) or AER's exact frusta -- gets its positions sheared against the (correct) view-space normals: the slight
// AO lighting artifact of projection mode 1 (2026-11-25, the same in both eyes). What: the mads' add literals moved by the
// frustum's centre -- for [hl, hr] x [vb, vt] (up-positive) x = 2 hl / (hr - hl) (-1 centred), y = 2 vt / (vt - vb) (+1
// centred; = 1 + the view's off-centre y at +0x4C) -- so with ProjFoVScale = the half spans, u = 0 lands on hl, u = 1 on hr,
// v = 0 on vt, v = 1 on vb. As the TAA history copies above: at the game's creation its bytecode is copied (the container DLL
// is freed later), our checksum of it checked against the game's, and the two sites found STRICTLY -- the dword runs
//   A = {imm, 2, -2, 0, 0, imm, -1, 1, 0, 0}  (the centre pixel's mad: x / y at A + 24 / + 28)
//   B = {imm, 0, 0, 2, -2, imm, 0, 0, -1, 1}  (the samples' mad: z / w at B + 32 / + 36)
// each exactly once, the dword 5 before each the mad's opcode token (0x0F000032, length 15), the instruction right after
// each the mul by cb5[4].zwzz (0x08000038 with 00208AE6 5 4 at +20..+28: ProjFoVScale); anything else = no copies, logged.
// The game's device and object are kept (the object AddRef'd: its address can't become another shader we'd swap, and it
// holds its device). The copies are made OFF the render threads -- PrepareSsbc, on the game thread at stereo's frame update,
// with this frame's frusta -- through the ORIGINAL CreateComputeShader (g_createCs), one per literal pair (at most
// kSsbcCopies, never released; a failure is kept too: logged once, not tried again, the game's shader stays).
// culltrace.cpp's CSSetShader hook binds the copy for stereo::ViewFrustum(0) in place of the game's object (the context's
// bookkeeping -- the heat shaders, the census, the culling trace -- keeps the game's). Two-view: one copy serves both views
// (horizontal centred, the trim common to both eyes); the bind can't tell the views apart, so when their frusta differ it
// binds the game's. AER: the main view renders this frame's eye (ViewFrustum(0)), the same assumption the sun tile fix
// makes. Both sides take the literals from SsbcLiterals: the same floats give the same key bits. How verified: offline,
// analysis\shaders_all\SSBC_ComputeAO_cs.cso (13260 bytes, checksum 5021F7646BAE4FE82C28252E5E6860C0, byte-identical to the
// installed container's export): A once at byte 0x2B34 (x 0x2B4C, y 0x2B50), B once at 0x2EE0 (z 0x2F00, w 0x2F04), both
// guards as above (a PowerShell dword search, 2026-12-18). Untested in game; exact only if the game's ProjFoVScale.y is
// (vt - vb) / 2 for the view (the mod's vertical FOV is 2 atan((vt - vb) / 2), so it should be).
constexpr int kSsbcObjects = 8; // the game's SSBC objects (a re-made one is another object of the same bytecode)
constexpr int kSsbcCopies = 8;  // literal pairs (frusta) per session
std::mutex g_ssbcMutex;               // the source and the copies' writers (the shader-making thread, the game thread)
std::vector<uint8_t> g_ssbcBytes;     // (g_ssbcMutex; fixed once set) our copy of the game's bytecode
size_t g_ssbcSite[2] = {};            // (the same) the byte offsets of A and B
ID3D11Device* g_ssbcDevice = nullptr; // (the same) the device the game made it on
std::atomic<bool> g_ssbcReady{false}; // the source is kept and both sites found
std::atomic<int> g_ssbcState{0};      // 0 not made yet, 1 ready, -1 not as expected (no copies)
std::atomic<ID3D11ComputeShader*> g_ssbcGame[kSsbcObjects] = {};
std::atomic<int> g_ssbcGameCount{0}; // (entries filled in order under g_ssbcMutex, then published)
struct SsbcCopy
{
    std::atomic<uint64_t> key{0};                    // the literals' bits: x low, y high
    std::atomic<ID3D11ComputeShader*> copy{nullptr}; // null = making it failed (not tried again)
};
SsbcCopy g_ssbcCopy[kSsbcCopies];
std::atomic<int> g_ssbcCopyCount{0}; // (entries filled in order under g_ssbcMutex, then published)
std::atomic<long long> g_ssbcBindsCopy{0}, g_ssbcBindsGame{0}, g_ssbcBindsNoCopy{0}, g_ssbcBindsDiffer{0};
std::atomic<uint64_t> g_ssbcLastKey{0}; // the literals of the last bind with a copy

constexpr uint64_t SsbcKey(uint32_t x, uint32_t y) { return static_cast<uint64_t>(x) | (static_cast<uint64_t>(y) << 32); }
constexpr uint64_t kSsbcGameKey = SsbcKey(0xBF800000u, 0x3F800000u); // (-1, +1): the game's own literals, a centred frustum

// The add literals for a frustum {hl, hr, vb, vt} (tangents, up-positive) and their key. False = degenerate.
bool SsbcLiterals(const float fr[4], float* x, float* y, uint64_t* key)
{
    const float w = fr[1] - fr[0], h = fr[3] - fr[2];
    if (!(w > 1e-4f) || !(h > 1e-4f) || !std::isfinite(w) || !std::isfinite(h))
        return false;
    *x = 2.0f * fr[0] / w;
    *y = 2.0f * fr[3] / h;
    if (!std::isfinite(*x) || !std::isfinite(*y))
        return false;
    uint32_t bx = 0, by = 0;
    memcpy(&bx, x, sizeof(bx));
    memcpy(&by, y, sizeof(by));
    *key = SsbcKey(bx, by);
    return true;
}

// The copy entry for a key (made or failed), -1 = none. Lock-free: the entries below the published count are complete.
int FindSsbcCopy(uint64_t key)
{
    const int count = g_ssbcCopyCount.load(std::memory_order_acquire);
    for (int i = 0; i < count; ++i)
        if (g_ssbcCopy[i].key.load(std::memory_order_relaxed) == key)
            return i;
    return -1;
}

// The two sites, strictly (above): site[0] = A, site[1] = B (byte offsets of each run's first dword). False + why = not as
// expected.
bool FindSsbcSites(const std::vector<uint8_t>& d, size_t site[2], const char** why)
{
    static const uint32_t kA[10] = {0x00004002u, 0x40000000u, 0xC0000000u, 0u, 0u, 0x00004002u, 0xBF800000u, 0x3F800000u, 0u, 0u};
    static const uint32_t kB[10] = {0x00004002u, 0u, 0u, 0x40000000u, 0xC0000000u, 0x00004002u, 0u, 0u, 0xBF800000u, 0x3F800000u};
    const uint32_t* const seq[2] = {kA, kB};
    for (int s = 0; s < 2; ++s)
    {
        const int hit = FindTokens(d, seq[s], 10, 0);
        if (hit < 0)
        {
            *why = s ? "the samples' mad literals (B) aren't there" : "the centre pixel's mad literals (A) aren't there";
            return false;
        }
        if (FindTokens(d, seq[s], 10, static_cast<size_t>(hit) + 4) >= 0)
        {
            *why = s ? "the samples' mad literals (B) are there more than once" : "the centre pixel's mad literals (A) are there more than once";
            return false;
        }
        const size_t h = static_cast<size_t>(hit);
        if (h < 20 || h + 72 > d.size()) // (the mad's opcode 20 bytes before, the mul's 8 dwords from h + 40)
        {
            *why = "a site is too near the bytecode's start or end";
            return false;
        }
        uint32_t mad = 0, mul = 0, ops[3] = {};
        memcpy(&mad, d.data() + h - 20, sizeof(mad));
        memcpy(&mul, d.data() + h + 40, sizeof(mul));
        memcpy(ops, d.data() + h + 60, sizeof(ops));
        if (mad != 0x0F000032u)
        {
            *why = "a site isn't a mad's immediates (the token 5 dwords before isn't 0x0F000032)";
            return false;
        }
        if (mul != 0x08000038u || ops[0] != 0x00208AE6u || ops[1] != 5u || ops[2] != 4u)
        {
            *why = "the instruction after a site isn't the mul by cb5[4].zwzz (ProjFoVScale)";
            return false;
        }
        site[s] = h;
    }
    return true;
}

// The game made SSBC_ComputeAO_cs (HookedCreateComputeShader, the shader-making thread): the source kept the first time (its
// bytecode, the device, the sites), every object kept (AddRef'd) for the bind's check.
void NoteSsbc(ID3D11Device* d, const void* code, SIZE_T n, ID3D11ComputeShader* made)
{
    if (!made || !d || !MatchSsbc(code, n))
        return;
    std::lock_guard<std::mutex> lock(g_ssbcMutex);
    const int count = g_ssbcGameCount.load(std::memory_order_relaxed);
    for (int k = 0; k < count; ++k)
        if (g_ssbcGame[k].load(std::memory_order_relaxed) == made)
            return;
    if (g_ssbcDevice && d != g_ssbcDevice)
    {
        static bool told = false;
        if (!told)
        {
            told = true;
            BPVR_LOG("AO (SSBC) eye's frustum: SSBC_ComputeAO_cs made (%p) on another device (%p; the copies are for %p) -- not swapped", static_cast<void*>(made),
                     static_cast<void*>(d), static_cast<void*>(g_ssbcDevice));
        }
        return;
    }
    if (count >= kSsbcObjects)
    {
        static bool told = false;
        if (!told)
        {
            told = true;
            BPVR_LOG("AO (SSBC) eye's frustum: SSBC_ComputeAO_cs made (%p) -- more than %d SSBC objects: not swapped", static_cast<void*>(made), kSsbcObjects);
        }
        return;
    }
    if (!g_ssbcDevice)
    {
        g_ssbcDevice = d;
        g_ssbcBytes.assign(static_cast<const uint8_t*>(code), static_cast<const uint8_t*>(code) + n);
        uint8_t sum[16];
        DxbcChecksum(g_ssbcBytes.data(), g_ssbcBytes.size(), sum);
        const char* why = nullptr;
        if (memcmp(sum, g_ssbcBytes.data() + 4, 16) != 0)
            why = "our checksum of its bytecode isn't the game's";
        else if (!FindSsbcSites(g_ssbcBytes, g_ssbcSite, &why) && !why)
            why = "the sites weren't found";
        if (why)
        {
            g_ssbcState.store(-1);
            BPVR_LOG("AO (SSBC) eye's frustum: SSBC_ComputeAO_cs made (%p, %zu bytes) -- SKIPPED: %s; no copies, the game's AO stays", static_cast<void*>(made),
                     static_cast<size_t>(n), why);
        }
        else
        {
            g_ssbcState.store(1);
            g_ssbcReady.store(true, std::memory_order_release);
            BPVR_LOG("AO (SSBC) eye's frustum: SSBC_ComputeAO_cs made (%p, %zu bytes): its (-1, 1) literals at bytes 0x%zX / 0x%zX (centre pixel x / y) and "
                     "0x%zX / 0x%zX (samples z / w); a copy is made per off-centre frustum",
                     static_cast<void*>(made), static_cast<size_t>(n), g_ssbcSite[0] + 24, g_ssbcSite[0] + 28, g_ssbcSite[1] + 32, g_ssbcSite[1] + 36);
        }
    }
    else
        BPVR_LOG("AO (SSBC) eye's frustum: SSBC_ComputeAO_cs made again (%p): %s", static_cast<void*>(made),
                 g_ssbcReady.load() ? "the earlier copies serve it" : "no copies (skipped above)");
    made->AddRef(); // (kept for the session: its address can't become another shader we'd swap; it holds its device)
    g_ssbcGame[count].store(made, std::memory_order_release);
    g_ssbcGameCount.store(count + 1, std::memory_order_release);
}

// A copy for these literals (g_ssbcMutex held, the source ready; the game thread): the four dwords set, the container's
// checksum recomputed, made through the original CreateComputeShader on the game's device. A failure is kept (no retry).
void MakeSsbcCopy(uint64_t key, float x, float y)
{
    if (FindSsbcCopy(key) >= 0)
        return; // (made meanwhile)
    const int count = g_ssbcCopyCount.load(std::memory_order_relaxed);
    if (count >= kSsbcCopies)
    {
        static bool told = false;
        if (!told)
        {
            told = true;
            BPVR_LOG("AO (SSBC) eye's frustum: more than %d frusta this session -- x %.6f y %.6f gets no copy (the game's AO for it)", kSsbcCopies, x, y);
        }
        return;
    }
    std::vector<uint8_t> copy = g_ssbcBytes;
    memcpy(copy.data() + g_ssbcSite[0] + 24, &x, sizeof(x));
    memcpy(copy.data() + g_ssbcSite[0] + 28, &y, sizeof(y));
    memcpy(copy.data() + g_ssbcSite[1] + 32, &x, sizeof(x));
    memcpy(copy.data() + g_ssbcSite[1] + 36, &y, sizeof(y));
    DxbcChecksum(copy.data(), copy.size(), copy.data() + 4);
    ID3D11ComputeShader* cs = nullptr;
    const unsigned long long t0 = GetTickCount64();
    const HRESULT hr = g_createCs && g_ssbcDevice ? g_createCs(g_ssbcDevice, copy.data(), copy.size(), nullptr, &cs) : E_FAIL;
    const unsigned long long ms = GetTickCount64() - t0;
    ID3D11ComputeShader* made = SUCCEEDED(hr) ? cs : nullptr;
    SsbcCopy& e = g_ssbcCopy[count];
    e.key.store(key, std::memory_order_relaxed);
    e.copy.store(made, std::memory_order_relaxed);
    g_ssbcCopyCount.store(count + 1, std::memory_order_release);
    BPVR_LOG("AO (SSBC) eye's frustum: copy %d for x %.6f y %.6f (%08X %08X) %s (%08lX, %llu ms)", count + 1, x, y, static_cast<unsigned>(key & 0xFFFFFFFFu),
             static_cast<unsigned>(key >> 32), made ? "made" : "FAILED -- the game's AO for this frustum, not tried again", static_cast<unsigned long>(hr), ms);
}

// THERMAL SHADERS (settings::kSaveThermalShaders; 2026-12-13, toward no thermal glow on the player's own body). Static
// (analysis/shaders): the lighting shaders' thermal branch (`if_nz cb1[82].z`, cb_g_Frame m_ThermalVision) takes heat
// from the G-buffer -- sat(albedo.r * sat(depth * 5000)) + the emissive's luminance * 10000 -- so the material shaders
// must write a heat value into the albedo's red while that flag is set. They aren't in the engine's container: every pixel
// shader the game makes whose code reads cb1[82] .z is saved, once, to bpvr_thermal\<size>_<checksum>.dxbc (at most
// 600), to be disassembled offline (where a material's heat comes from: a constant, a texture, vertex data).
std::mutex g_thermalSaveMutex;
std::unordered_set<uint64_t> g_thermalSaved; // (under the mutex)
std::atomic<int> g_thermalSavedCount{0}, g_thermalSeen{0};

bool ReadsThermalFlag(const void* code, SIZE_T n)
{
    if (n < 64 || (n & 3))
        return false;
    const auto* t = static_cast<const uint32_t*>(code);
    const size_t count = n / 4;
    for (size_t i = 0; i + 3 < count; ++i)
    {
        const uint32_t op = t[i];
        if ((op & 0x003FF000u) != 0x00208000u) // (a constant buffer operand with two indices)
            continue;
        const size_t at = (op & 0x80000000u) ? i + 2 : i + 1; // (an extended operand: one more token before the indices)
        if (at + 1 >= count || t[at] != 1u || t[at + 1] != 82u)
            continue;
        const uint32_t mode = (op >> 2) & 3u;
        if (mode == 2u && ((op >> 4) & 3u) == 2u) // select one: z
            return true;
        if (mode == 1u) // a swizzle: any z
            for (int k = 0; k < 4; ++k)
                if (((op >> (4 + 2 * k)) & 3u) == 2u)
                    return true;
    }
    return false;
}

bool ThermalCandidate(const void* code, SIZE_T n) // (no C++ objects to unwind: __try)
{
    __try
    {
        return memcmp(code, "DXBC", 4) == 0 && ReadsThermalFlag(code, n);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

// THERMAL SHADER FILES ON A WORKER (2026-12-15, review NVG-1: CreateDirectory + CreateFile(CREATE_ALWAYS) + WriteFile +
// CloseHandle ran inside the game's CreatePixelShader, ~76 ms a file on its loading / streaming threads, and every launch
// rewrote the same 600 files). The shader-making thread now only checks the bytecode and queues a copy; a worker thread
// lists bpvr_thermal once (files already there are skipped) and writes the rest. (queue under g_thermalSaveMutex)
struct ThermalJob
{
    std::string name; // "<size>_<checksum>.dxbc"
    std::vector<uint8_t> code;
};
std::deque<ThermalJob> g_thermalJobs;
std::condition_variable g_thermalCv;
std::atomic<int> g_thermalSkipped{0};

void ThermalSaveWorker()
{
    const std::string dir = ModuleFolder() + "bpvr_thermal";
    CreateDirectoryA(dir.c_str(), nullptr);
    std::unordered_set<std::string> have; // (the files already written, any session)
    WIN32_FIND_DATAA fd{};
    const HANDLE find = FindFirstFileA((dir + "\\*.dxbc").c_str(), &fd);
    if (find != INVALID_HANDLE_VALUE)
    {
        do
            have.insert(fd.cFileName);
        while (FindNextFileA(find, &fd));
        FindClose(find);
    }
    BPVR_LOG("thermal shaders: %zu file(s) already in bpvr_thermal\\ (skipped when made again)", have.size());
    for (;;)
    {
        ThermalJob job;
        {
            std::unique_lock<std::mutex> lock(g_thermalSaveMutex);
            g_thermalCv.wait(lock, [] { return !g_thermalJobs.empty(); });
            job = std::move(g_thermalJobs.front());
            g_thermalJobs.pop_front();
        }
        int saved = g_thermalSavedCount.load(std::memory_order_relaxed);
        if (!have.insert(job.name).second)
            g_thermalSkipped.fetch_add(1, std::memory_order_relaxed);
        else
        {
            const HANDLE f = CreateFileA((dir + "\\" + job.name).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (f == INVALID_HANDLE_VALUE)
                continue;
            DWORD wrote = 0;
            WriteFile(f, job.code.data(), static_cast<DWORD>(job.code.size()), &wrote, nullptr);
            CloseHandle(f);
            saved = g_thermalSavedCount.fetch_add(1, std::memory_order_relaxed) + 1;
            if (saved == 1 || saved == 10 || saved % 100 == 0)
                BPVR_LOG("thermal shaders: %d pixel shader(s) with a thermal branch saved to bpvr_thermal\\ (%d seen, %d already there)", saved,
                         g_thermalSeen.load(), g_thermalSkipped.load());
        }
        snprintf(settings::gThermalSaveNote, sizeof(settings::gThermalSaveNote), "%d saved, %d already there (bpvr_thermal)", saved,
                 g_thermalSkipped.load(std::memory_order_relaxed));
    }
}

void SaveThermalShader(const void* code, SIZE_T n)
{
    if (!settings::kSaveThermalShaders || !code || n < 20)
        return;
    if (!ThermalCandidate(code, n))
        return;
    g_thermalSeen.fetch_add(1, std::memory_order_relaxed);
    uint64_t key = 0;
    memcpy(&key, static_cast<const char*>(code) + 4, sizeof(key));
    key ^= static_cast<uint64_t>(n) << 40;
    {
        std::lock_guard<std::mutex> lock(g_thermalSaveMutex);
        if (g_thermalSaved.size() >= 600 || !g_thermalSaved.insert(key).second)
            return;
        static bool started = false;
        if (!started)
        {
            started = true;
            std::thread(ThermalSaveWorker).detach();
        }
        const auto* sum = static_cast<const uint8_t*>(code) + 4;
        char name[64];
        snprintf(name, sizeof(name), "%zu_%02X%02X%02X%02X%02X%02X.dxbc", static_cast<size_t>(n), sum[0], sum[1], sum[2], sum[3], sum[4], sum[5]);
        ThermalJob job;
        job.name = name;
        job.code.assign(static_cast<const uint8_t*>(code), static_cast<const uint8_t*>(code) + n);
        g_thermalJobs.push_back(std::move(job));
    }
    g_thermalCv.notify_one();
}

// PREVIOUS-CAMERA SHADER SCAN (2026-12-18; diagnostic D of the AER same-eye motion vectors build, aerconst.cpp; user: "Fix them
// next", after "the hands and gun are a bit shimmery ... like they aren't always there" in AER with motion vectors ignored).
// The patch writes the same eye's previous camera into cb_g_Pass (cb2) rows 4-5 (@64 m_PrevViewTranslationPrecise), 32-35
// (@512 m_PrevFrameViewProj), 36-39 (@576 m_PrevViewNoTranslationProj) and 53 (@848 m_PrevViewTranslation). The offline scans
// (the engine container, the forge extraction) found only vertex shaders reading them -- but the extraction matched 68 of 100
// live pixel shaders, so every shader the game really makes is read here (dxbc::ReadsCbRows): CreateVertexShader (device slot
// 12, hooked for this; read only), CreatePixelShader and CreateComputeShader. Each bytecode once (its checksum, size and
// stage); a vertex shader also says whether a TEXCOORD output (or SV_Position: a pass drawn with the previous camera) is
// written from those rows. Frame(): a line every 30 s while the counts change (40 a session) -- expected VS n, PS/CS 0.
// (2026-12-18, user: "Fix both now") cb2 is cb_g_Pass only when the shader's own reflection says so: the session of 16:05-16:15
// failed the k = 0 pass on two compute shaders (CS 522FF70E73B43AF4 15188 B, CS B89143F39F838C22 16324 B) whose cb2 can be any
// constant buffer. A shader reading cb2's rows (or indexing cb2 by a register) is counted only when its RDEF names the buffer at
// register b2 cb_g_Pass (dxbc::CbNameAt); another name is counted apart and logged with the shader, a shader without an RDEF
// (stripped) or none at b2 too -- so the pass criterion counts the previous camera's readers, not every cb2. (Checked offline,
// a scratch build: CbNameAt = the disassembler's reflection on all 2,423 engine container shaders -- 977 cb_g_Pass, 3
// cb_g_Matrix, 1,443 none at b2; but 481 of the 600 live material pixel shaders in bpvr_thermal have NO RDEF, so the material
// VS families mostly land in "not named": their TEXCOORD / SV_Position figures are kept there, the unnamed PS / CS listed.)
// (2026-12-18 review) The pass is k + u = 0 + 0: u = PS / CS reading the rows with cb2 NOT named -- a stripped CS (likely the
// two above: not container shaders) is unknown, never a pass by dropping out of k; its bytecode is the next step then.
constexpr uint32_t kPrevCameraRows[] = {4, 5, 32, 33, 34, 35, 36, 37, 38, 39, 53};
constexpr int kPrevCameraRowCount = static_cast<int>(sizeof(kPrevCameraRows) / sizeof(kPrevCameraRows[0]));
std::mutex g_prevCamMutex;
std::unordered_set<uint64_t> g_prevCamSeen; // (each bytecode once)
// The first of each kind, "CS 522FF70E73B43AF4 15188 B[: cb2 = name]" (under g_prevCamMutex): [0] PS / CS cb_g_Pass readers (4),
// [1] VS writing SV_Position (2; an unnamed one tagged), [2] PS / CS with another buffer at cb2 (4), [3] VS with another buffer
// at cb2 (2), [4] PS / CS with cb2 not named -- no RDEF, or none at b2 (4).
constexpr int kPrevCamLists = 5;
constexpr int kPrevCamListCap[kPrevCamLists] = {4, 2, 4, 2, 4};
std::string g_prevCamFirst[kPrevCamLists];
int g_prevCamFirstCount[kPrevCamLists] = {};
std::atomic<int> g_prevCamScanned[3] = {}; // [0] VS, [1] PS, [2] CS: bytecodes read
std::atomic<int> g_prevCamReaders[3] = {}; // ... that read one of the rows (cb2 = cb_g_Pass)
std::atomic<int> g_prevCamDynamic[3] = {}; // ... that read none directly but index cb2 by a register (rows unknown; cb2 = cb_g_Pass)
std::atomic<int> g_prevCamOtherCb[3] = {}; // (2026-12-18) ... reading cb2 there (or indexing it), cb2 another buffer: not counted
std::atomic<int> g_prevCamNoName[3] = {};  // (2026-12-18) ... reading cb2 there (or indexing it), cb2 not named: no RDEF / none at b2
// (2026-12-18 review, "Fix both now") ... of those, reading one of the rows directly: a PS / CS here is part of the pass figure
// (k named + u not named, expected 0 + 0) -- a stripped shader's cb2 is unknown, so it can't pass the criterion by dropping out.
std::atomic<int> g_prevCamNoNameReaders[3] = {};
std::atomic<int> g_prevCamNoNameTexcoord{0}, g_prevCamNoNamePosition{0}; // (2026-12-18) unnamed VS reading the rows: a TEXCOORD / SV_Position from them
std::atomic<int> g_prevCamTexcoord{0}, g_prevCamPosition{0}, g_prevCamUnread{0}; // VS readers writing a TEXCOORD / SV_Position from them; bytecode not walked

void PrevCamListAdd(int list, const char* one)
{
    std::lock_guard<std::mutex> lock(g_prevCamMutex);
    if (g_prevCamFirstCount[list] < kPrevCamListCap[list])
    {
        if (g_prevCamFirstCount[list]++)
            g_prevCamFirst[list] += ", ";
        g_prevCamFirst[list] += one;
    }
}

void ScanPrevCamera(int stage, const void* code, SIZE_T n)
{
    if (!code || n < 20 || stage < 0 || stage > 2)
        return;
    uint64_t sum[2] = {};
    memcpy(sum, static_cast<const uint8_t*>(code) + 4, sizeof(sum)); // (the DXBC checksum; sum[0] = the SHADER IDS id)
    const uint64_t key = (sum[0] ^ (sum[1] * 0x9E3779B97F4A7C15ull) ^ (static_cast<uint64_t>(n) << 32)) + static_cast<uint64_t>(stage);
    {
        std::lock_guard<std::mutex> lock(g_prevCamMutex);
        if (g_prevCamSeen.size() >= 100000 || !g_prevCamSeen.insert(key).second)
            return;
    }
    const dxbc::CbRowReads r = dxbc::ReadsCbRows(code, n, 2, kPrevCameraRows, kPrevCameraRowCount, stage == 0);
    g_prevCamScanned[stage].fetch_add(1, std::memory_order_relaxed);
    if (!r.parsed)
    {
        g_prevCamUnread.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (r.reads <= 0 && r.dynamic <= 0)
        return;
    // The shader, as named in the line ("PS name size B" / "CS id size B").
    char who[80];
    const char* name = stage == 1 ? ShaderIdName(sum[0]) : "";
    const char* kind = stage == 0 ? "VS" : stage == 1 ? "PS" : "CS";
    if (*name)
        snprintf(who, sizeof(who), "%s %s %zu B", kind, name, static_cast<size_t>(n));
    else
        snprintf(who, sizeof(who), "%s %016llX %zu B", kind, static_cast<unsigned long long>(sum[0]), static_cast<size_t>(n));
    // (2026-12-18) Counted only when the shader's RDEF names the buffer at b2 cb_g_Pass (above); else counted apart, named.
    char cbName[48] = "";
    const int named = dxbc::CbNameAt(code, n, 2, cbName, sizeof(cbName));
    if (named != 1 || strcmp(cbName, "cb_g_Pass") != 0)
    {
        char one[176];
        if (named == 1)
        {
            g_prevCamOtherCb[stage].fetch_add(1, std::memory_order_relaxed);
            snprintf(one, sizeof(one), "%s: cb2 = %s", who, cbName[0] ? cbName : "(empty name)");
            PrevCamListAdd(stage == 0 ? 3 : 2, one);
        }
        else
        {
            g_prevCamNoName[stage].fetch_add(1, std::memory_order_relaxed);
            if (r.reads > 0)
                g_prevCamNoNameReaders[stage].fetch_add(1, std::memory_order_relaxed);
            if (stage == 0) // (a VS: its outputs still followed -- the material families are mostly stripped)
            {
                if (r.reads > 0 && r.texcoordFrom)
                    g_prevCamNoNameTexcoord.fetch_add(1, std::memory_order_relaxed);
                if (r.reads > 0 && r.positionFrom)
                {
                    g_prevCamNoNamePosition.fetch_add(1, std::memory_order_relaxed);
                    snprintf(one, sizeof(one), "%s (cb2 not named)", who);
                    PrevCamListAdd(1, one);
                }
            }
            else
            {
                snprintf(one, sizeof(one), "%s: %s, %s", who, named == 0 ? "its RDEF has no constant buffer at b2" : "no RDEF",
                         r.reads > 0 ? "rows read" : "cb2 indexed");
                PrevCamListAdd(4, one);
            }
        }
        return;
    }
    if (r.reads <= 0)
    {
        g_prevCamDynamic[stage].fetch_add(1, std::memory_order_relaxed);
        return;
    }
    g_prevCamReaders[stage].fetch_add(1, std::memory_order_relaxed);
    if (stage == 0)
    {
        if (r.texcoordFrom)
            g_prevCamTexcoord.fetch_add(1, std::memory_order_relaxed);
        if (r.positionFrom)
            g_prevCamPosition.fetch_add(1, std::memory_order_relaxed);
        if (!r.positionFrom)
            return; // (expected: the velocity families)
    }
    // Unexpected (a pixel / compute shader; a vertex shader placing its vertices with the previous camera -- best effort, see
    // dxbc.cpp): named in the line.
    PrevCamListAdd(stage == 0 ? 1 : 0, who);
}

using CreateVertexShaderFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11VertexShader**);
CreateVertexShaderFn g_createVs = nullptr;
HRESULT STDMETHODCALLTYPE HookedCreateVertexShader(ID3D11Device* d, const void* code, SIZE_T n, ID3D11ClassLinkage* link, ID3D11VertexShader** out)
{
    if (dlss::InOwnWork()) // (DLSS / DLAA: the mod's own work, straight to D3D)
        return g_createVs(d, code, n, link, out);
    const HRESULT hr = g_createVs(d, code, n, link, out);
    if (SUCCEEDED(hr) && out && *out)
    {
        ScanPrevCamera(0, code, n); // (PREVIOUS-CAMERA SHADER SCAN)
        glass::NoteVertexShader(code, n, *out); // (GLASS NEAR THE EYE, 2026-12-24: the character vertex shaders, by address)
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE HookedCreateComputeShader(ID3D11Device* d, const void* code, SIZE_T n, ID3D11ClassLinkage* link, ID3D11ComputeShader** out)
{
    if (dlss::InOwnWork()) // (DLSS / DLAA: the mod's own work, straight to D3D)
        return g_createCs(d, code, n, link, out);
    const HRESULT hr = g_createCs(d, code, n, link, out);
    const long long made = g_createdCs.fetch_add(1, std::memory_order_relaxed) + 1;
    if (SUCCEEDED(hr) && out && *out)
    {
        ScanPrevCamera(2, code, n); // (PREVIOUS-CAMERA SHADER SCAN, 2026-12-18)
        NoteHeatShader(MatchHeat(code, n, "cs"), *out, made);
        aerconst::OnShaderMade(code, n, *out); // (AER CONSTANTS: temporal pass census)
        NoteSsbc(d, code, n, *out); // (SSBC AO: EYE'S FRUSTUM: the AO shader's bytecode, device and object kept, 2026-12-18)
        if (const int si = MatchSharpen(code, n); si >= 0) // (GAME SHARPENING SHADERS)
        {
            int r = 0;
            {
                std::lock_guard<std::mutex> lock(g_trackMutex);
                r = Track(g_sharpenShader[si], g_sharpenOld[si], static_cast<IUnknown*>(*out));
            }
            if (r == 1)
                BPVR_LOG("colour log: game sharpening shader %s_cs made (%p)", kSharpenNames[si], reinterpret_cast<void*>(*out));
            else if (r != 0)
                BPVR_LOG("colour log: game sharpening shader %s_cs made again (%p)%s", kSharpenNames[si], reinterpret_cast<void*>(*out),
                         r > 0 ? ": the new one is current, the older one still recognised" : " -- too many times: not tracked");
        }
    }
    return hr;
}
// SHADER IDS (2026-12-14, for hudeye.cpp's conversation / cutscene backdrop): each pixel shader's own id -- the first 8
// bytes of its bytecode's DXBC checksum (bytes 4..11) -- by the shader object, so a pass can be recognised in any session.
std::mutex g_psIdMutex;
std::unordered_map<void*, uint64_t> g_psId;
HRESULT STDMETHODCALLTYPE HookedCreatePixelShader(ID3D11Device* d, const void* code, SIZE_T n, ID3D11ClassLinkage* link, ID3D11PixelShader** out)
{
    if (dlss::InOwnWork()) // (DLSS / DLAA: the mod's own work, straight to D3D)
        return g_createPs(d, code, n, link, out);
    TakePrints(); // (validation calls too: the DLL is only loaded during them)
    const HRESULT hr = g_createPs(d, code, n, link, out);
    g_created.fetch_add(1, std::memory_order_relaxed);
    if (SUCCEEDED(hr) && out && *out)
    {
        if (n >= 20) // (SHADER IDS)
        {
            uint64_t id = 0;
            memcpy(&id, static_cast<const uint8_t*>(code) + 4, 8);
            std::lock_guard<std::mutex> lock(g_psIdMutex);
            g_psId[*out] = id;
        }
        NoteHeatShader(MatchHeat(code, n, "ps"), *out, g_created.load()); // (THERMAL HEAT SHADERS)
        ScanPrevCamera(1, code, n); // (PREVIOUS-CAMERA SHADER SCAN, 2026-12-18)
        aerconst::OnShaderMade(code, n, *out); // (AER CONSTANTS: temporal pass census)
        vrs::NoteShader(code, n, *out); // (VRS: ALPHA-TESTED AT FULL RATE: discard / depth / coverage flagged, 2026-12-18)
        NoteTaaHistory(d, code, n, *out); // (TAA HISTORY IN MOTION: the patched copies of a TAA shader, 2026-12-18)
        glass::NotePixelShader(d, code, n, *out, g_createPs); // (GLASS NEAR THE EYE, 2026-12-24: a glass shader's bytecode kept)
        thermalown::NotePixelShader(d, code, n, *out, g_createPs); // (THERMAL: COOL YOUR OWN BODY, 2026-12-24: a G-buffer heat shader's bytecode kept)
        NoteThermalV(d, MatchThermalV(code, n), code, n, *out); // (THERMAL MODES: white hot / black hot copies)
        SaveThermalShader(code, n); // (THERMAL SHADERS: the ones with a thermal branch, for offline reading)
        if (const int bi = MatchBlur(code, n); bi >= 0)
        {
            int r = 0;
            {
                std::lock_guard<std::mutex> lock(g_trackMutex);
                r = Track(g_blurShader[bi], g_blurOld[bi], static_cast<IUnknown*>(*out)); // (CONVERSATION BLUR SHADERS; NVG-2)
            }
            if (r == 1)
                BPVR_LOG("conversation blur: shader %s made (%p)", kBlurNames[bi], reinterpret_cast<void*>(*out));
            else if (r != 0)
                BPVR_LOG("conversation blur: shader %s made again (%p)%s", kBlurNames[bi], reinterpret_cast<void*>(*out),
                         r > 0 ? ": the new one is current, the older one still recognised" : " -- too many times: not tracked");
        }
        if (const int ki = MatchBokeh(code, n); ki >= 0)
        {
            int r = 0;
            {
                std::lock_guard<std::mutex> lock(g_trackMutex);
                r = Track(g_bokehShader[ki], g_bokehOld[ki], static_cast<IUnknown*>(*out)); // (DEPTH OF FIELD IN SCENES)
            }
            if (r == 1)
                BPVR_LOG("depth of field (scenes): shader %s made (%p)", kBokehNames[ki], reinterpret_cast<void*>(*out));
            else if (r != 0)
                BPVR_LOG("depth of field (scenes): shader %s made again (%p)%s", kBokehNames[ki], reinterpret_cast<void*>(*out),
                         r > 0 ? ": the new one is current, the older one still recognised" : " -- too many times: not tracked");
        }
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
        if (i >= 0)
        {
            int r = 0;
            {
                std::lock_guard<std::mutex> lock(g_trackMutex);
                r = Track(g_lightingPs[i], g_lightingOld[i], *out); // (SHADER IDENTITIES WITH A REFERENCE, NVG-2)
            }
            if (r == 1)
            {
                if (IsNv(i) && !g_nvPs.load())
                    g_nvPs.store(*out);
                if (IsThermal(i) && !g_thermalPs.load())
                    g_thermalPs.store(*out);
                BPVR_LOG("night vision: lighting shader %s made (%p, %zu bytes, pixel shader #%lld)", kLightingNames[i], reinterpret_cast<void*>(*out),
                         static_cast<size_t>(n), g_created.load());
            }
            else if (r != 0)
                BPVR_LOG("night vision: lighting shader %s made again (%p, pixel shader #%lld)%s", kLightingNames[i], reinterpret_cast<void*>(*out),
                         g_created.load(), r > 0 ? ": the new one is drawn with, the older one still recognised" : " -- too many times: not tracked");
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

// ALLOCATION WATCH (2026-12-14, user: "It's not the readbacks causing huge hitches"; log 15:29:33-15:30:40, a scripted
// conversation: video memory climbed ~3.8 GB a second to 16-18 GB and fell back to ~3 GB every 4-5 s, each fall a slow
// frame). Every 2D texture and buffer the device creates is counted with its size and its creator (the caller's module
// and offset: GRB.exe, the mod, a runtime DLL); a second with over 200 MB created is logged with its biggest kinds.
using CreateTexture2DFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_TEXTURE2D_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Texture2D**);
using CreateBufferFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_BUFFER_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Buffer**);
CreateTexture2DFn g_createTex2d = nullptr;
CreateBufferFn g_createBuf = nullptr;
struct AllocKind
{
    unsigned w = 0, h = 0, fmt = 0, arr = 0;
    uintptr_t caller = 0;
    long long count = 0, bytes = 0;
};
std::mutex g_allocMutex;
AllocKind g_allocKinds[48];
int g_allocKindCount = 0;
long long g_allocTex = 0, g_allocTexBytes = 0, g_allocBuf = 0, g_allocBufBytes = 0;
unsigned long long g_allocWindow = 0;

unsigned BytesPerPixel(DXGI_FORMAT f)
{
    switch (f)
    {
    case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R32G32B32A32_TYPELESS: return 16;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM: case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32_TYPELESS: case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return 8;
    case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R8_UINT: case DXGI_FORMAT_R8_TYPELESS: case DXGI_FORMAT_A8_UNORM: return 1;
    case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R16_UNORM: case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_D16_UNORM: return 2;
    case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB: case DXGI_FORMAT_BC4_UNORM: case DXGI_FORMAT_BC1_TYPELESS: return 1; // (0.5, rounded up)
    case DXGI_FORMAT_BC2_UNORM: case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC3_UNORM_SRGB: case DXGI_FORMAT_BC5_UNORM: case DXGI_FORMAT_BC7_UNORM:
    case DXGI_FORMAT_BC7_UNORM_SRGB: case DXGI_FORMAT_BC6H_UF16: case DXGI_FORMAT_BC3_TYPELESS: case DXGI_FORMAT_BC7_TYPELESS: return 1;
    default: return 4;
    }
}

void AllocLog(unsigned long long now)
{
    // (g_allocMutex held)
    const long long total = g_allocTexBytes + g_allocBufBytes;
    if (total > 200ll * 1024 * 1024)
    {
        std::sort(g_allocKinds, g_allocKinds + g_allocKindCount, [](const AllocKind& a, const AllocKind& b) { return a.bytes > b.bytes; });
        char kinds[640] = "";
        size_t used = 0;
        const uintptr_t game = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
        const uintptr_t mod = reinterpret_cast<uintptr_t>(&AllocLog);
        for (int i = 0; i < g_allocKindCount && i < 6 && used < sizeof(kinds); ++i)
        {
            const AllocKind& k = g_allocKinds[i];
            HMODULE m = nullptr;
            char name[64] = "?";
            if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCSTR>(k.caller), &m) && m)
            {
                char path[MAX_PATH] = "";
                GetModuleFileNameA(m, path, MAX_PATH);
                const char* base = strrchr(path, '\\');
                snprintf(name, sizeof(name), "%s+%llX", base ? base + 1 : path, static_cast<unsigned long long>(k.caller - reinterpret_cast<uintptr_t>(m)));
            }
            (void)game;
            (void)mod;
            used += static_cast<size_t>(snprintf(kinds + used, sizeof(kinds) - used, "%s %ux%u fmt %u x%u: %lld made, %lld MB (by %s)", i ? ";" : "", k.w, k.h, k.fmt,
                                                 k.arr, k.count, k.bytes >> 20, name));
        }
        static int lines = 0;
        if (lines++ < 300)
            BPVR_LOG("allocation watch (1 s): %lld textures %lld MB, %lld buffers %lld MB -- biggest:%s", g_allocTex, g_allocTexBytes >> 20, g_allocBuf,
                     g_allocBufBytes >> 20, kinds);
    }
    g_allocKindCount = 0;
    g_allocTex = g_allocTexBytes = g_allocBuf = g_allocBufBytes = 0;
    g_allocWindow = now;
}

void NoteAlloc(unsigned w, unsigned h, unsigned fmt, unsigned arr, long long bytes, uintptr_t caller, bool buffer)
{
    const unsigned long long now = GetTickCount64();
    std::lock_guard<std::mutex> lock(g_allocMutex);
    if (!g_allocWindow)
        g_allocWindow = now;
    if (now - g_allocWindow >= 1000)
        AllocLog(now);
    if (buffer)
    {
        ++g_allocBuf;
        g_allocBufBytes += bytes;
    }
    else
    {
        ++g_allocTex;
        g_allocTexBytes += bytes;
    }
    for (int i = 0; i < g_allocKindCount; ++i)
    {
        AllocKind& k = g_allocKinds[i];
        if (k.w == w && k.h == h && k.fmt == fmt && k.arr == arr && k.caller == caller)
        {
            ++k.count;
            k.bytes += bytes;
            return;
        }
    }
    if (g_allocKindCount < 48)
    {
        AllocKind& k = g_allocKinds[g_allocKindCount++];
        k.w = w;
        k.h = h;
        k.fmt = fmt;
        k.arr = arr;
        k.caller = caller;
        k.count = 1;
        k.bytes = bytes;
    }
}

HRESULT STDMETHODCALLTYPE HookedCreateTexture2D(ID3D11Device* d, const D3D11_TEXTURE2D_DESC* desc, const D3D11_SUBRESOURCE_DATA* init, ID3D11Texture2D** out)
{
    if (dlss::InOwnWork()) // (DLSS / DLAA: the mod's own work, straight to D3D)
        return g_createTex2d(d, desc, init, out);
    hooks::CountCreateTexture2D(desc); // (TEXTURE CHURN, hooks.cpp: the game's texture creation counted)
    // (DX11 TEXTURE RECYCLING, texrecycle.h: while the scope output runs, a kept target of this description nobody holds any more)
    if (texrecycle::Take(desc, init, out))
        return S_OK;
    const HRESULT hr = g_createTex2d(d, desc, init, out);
    if (SUCCEEDED(hr) && out && *out)
        texrecycle::Note(desc, init, *out);
    if (SUCCEEDED(hr) && desc && out)
    {
        long long px = 0;
        unsigned mw = desc->Width, mh = desc->Height;
        for (unsigned m = 0; m < (desc->MipLevels ? desc->MipLevels : 1); ++m)
        {
            px += static_cast<long long>(mw) * mh;
            mw = mw > 1 ? mw / 2 : 1;
            mh = mh > 1 ? mh / 2 : 1;
        }
        const long long bytes = px * BytesPerPixel(desc->Format) * (desc->ArraySize ? desc->ArraySize : 1) * (desc->SampleDesc.Count ? desc->SampleDesc.Count : 1);
        NoteAlloc(desc->Width, desc->Height, desc->Format, desc->ArraySize, bytes, reinterpret_cast<uintptr_t>(_ReturnAddress()), false);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE HookedCreateBuffer(ID3D11Device* d, const D3D11_BUFFER_DESC* desc, const D3D11_SUBRESOURCE_DATA* init, ID3D11Buffer** out)
{
    if (dlss::InOwnWork()) // (DLSS / DLAA: the mod's own work, straight to D3D)
        return g_createBuf(d, desc, init, out);
    const HRESULT hr = g_createBuf(d, desc, init, out);
    if (SUCCEEDED(hr) && desc && out)
        NoteAlloc(desc->ByteWidth, 1, 0, 1, desc->ByteWidth, reinterpret_cast<uintptr_t>(_ReturnAddress()), true);
    return hr;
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
    {
        // PREVIOUS-CAMERA SHADER SCAN (2026-12-18): CreateVertexShader (vtable 12), read only.
        MH_STATUS vs = MH_CreateHook(vt[12], reinterpret_cast<void*>(&HookedCreateVertexShader), reinterpret_cast<void**>(&g_createVs));
        if (vs == MH_OK)
            vs = MH_EnableHook(vt[12]);
        BPVR_LOG("previous-camera shader scan: CreateVertexShader watch %s", vs == MH_OK ? "on" : MH_StatusToString(vs));
    }
    {
        MH_STATUS ss = MH_CreateHook(vt[7], reinterpret_cast<void*>(&HookedCreateSrv), reinterpret_cast<void**>(&g_createSrv));
        if (ss == MH_OK)
            ss = MH_EnableHook(vt[7]);
        BPVR_LOG("reticle registry: CreateShaderResourceView watch %s", ss == MH_OK ? "on" : MH_StatusToString(ss));
    }
    // ALLOCATION WATCH: CreateTexture2D (vtable 5) and CreateBuffer (3).
    if (MH_CreateHook(vt[5], reinterpret_cast<void*>(&HookedCreateTexture2D), reinterpret_cast<void**>(&g_createTex2d)) == MH_OK)
        MH_EnableHook(vt[5]);
    if (MH_CreateHook(vt[3], reinterpret_cast<void*>(&HookedCreateBuffer), reinterpret_cast<void**>(&g_createBuf)) == MH_OK)
        MH_EnableHook(vt[3]);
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

// THERMAL MODES: the shader to bind in place of the game's thermal pass (null = the game's own) -- its white / black hot
// copy while settings::kThermalMode is set. Every PSSetShader while a mode is set (hudeye.cpp).
ID3D11PixelShader* ThermalModeShader(ID3D11PixelShader* ps)
{
    const int mode = settings::kThermalMode;
    if (!ps || mode < 1 || mode > 2)
        return nullptr;
    for (int i = 0; i < kThermalV; ++i)
        if (g_thermalVPs[i].load(std::memory_order_relaxed) == ps)
        {
            ID3D11PixelShader* copy = g_thermalVCopy[i][mode - 1].load(std::memory_order_relaxed);
            static std::atomic<int> logged{0};
            const int key = (i + 1) * 4 + mode + (copy ? 0 : 64);
            if (logged.exchange(key) != key)
                BPVR_LOG("thermal modes: %s bound -> %s", kThermalVNames[i],
                         copy ? (mode == 1 ? "its white hot copy" : "its black hot copy") : "NO copy for this variant: the game's palette stays");
            g_thermalVUses.fetch_add(1, std::memory_order_relaxed);
            return copy;
        }
    return nullptr;
}

// (GLASS NEAR THE EYE, 2026-12-24: glass.cpp's copies) The DXBC container checksum, the one the thermal / TAA / SSBC copies use.
void ContainerChecksum(const unsigned char* data, size_t n, unsigned char out[16])
{
    if (data && out && n >= 20)
        DxbcChecksum(data, n, out);
}

// TAA HISTORY IN MOTION (2026-12-18): the patched copy to bind in place of the game's TAA shader (null = the game's own) while
// settings::kTaaMotionHistory is set. Every PSSetShader while it is set (hudeye.cpp), any thread.
ID3D11PixelShader* TaaHistoryShader(ID3D11PixelShader* ps)
{
    const int mode = settings::kTaaMotionHistory;
    if (!ps || mode < 1 || mode > 2)
        return nullptr;
    const int count = g_taaHistCount.load(std::memory_order_acquire);
    for (int k = 0; k < count; ++k)
        if (g_taaHist[k].game.load(std::memory_order_relaxed) == ps)
        {
            ID3D11PixelShader* copy = g_taaHist[k].copy[mode - 1].load(std::memory_order_relaxed);
            g_taaHistBinds.fetch_add(1, std::memory_order_relaxed);
            if (copy)
                g_taaHistSwaps.fetch_add(1, std::memory_order_relaxed);
            return copy;
        }
    return nullptr;
}

// SSBC AO: EYE'S FRUSTUM (2026-12-18): the game thread, every frame update (stereo.cpp) -- the copies for these frusta made if
// missing (cheap when they are there: a lock-free look-up per frustum). Not while the setting is off.
void PrepareSsbc(const float frusta[][4], int count)
{
    if (!settings::kSsbcFix || !frusta || count <= 0 || !g_ssbcReady.load(std::memory_order_acquire))
        return;
    for (int i = 0; i < count; ++i)
    {
        float x = 0.0f, y = 0.0f;
        uint64_t key = 0;
        if (!SsbcLiterals(frusta[i], &x, &y, &key) || key == kSsbcGameKey || FindSsbcCopy(key) >= 0)
            continue; // (degenerate; centred: the game's own; or made / tried already)
        std::lock_guard<std::mutex> lock(g_ssbcMutex);
        MakeSsbcCopy(key, x, y);
    }
}

// SSBC AO: EYE'S FRUSTUM: every CSSetShader while the setting is on (culltrace.cpp), any thread -- the copy for the frustum
// rendering now in place of the game's SSBC object, null = bind the game's.
// (2026-12-20, COLUMN TRIM; user: "Trim the right eye's unused columns inside two-view ... build this") view: -1 at the bind
// (CSSetShader), 0 / 1 at the Dispatch once culltrace.cpp has named the view from the bound cb_g_Pass (aerconst::PassView). At
// the bind, two views whose frusta differ (the column trim: the right view off-centre across, or mirrored with "Both eyes") set
// *perView and get the game's object for now -- the view is decided at the Dispatch. A view < 0 at the Dispatch (not known):
// the game's AO for that pass (counted: "the two views' frusta differ").
bool IsSsbc(ID3D11ComputeShader* cs)
{
    if (!cs)
        return false;
    const int objects = g_ssbcGameCount.load(std::memory_order_acquire);
    for (int k = 0; k < objects; ++k)
        if (g_ssbcGame[k].load(std::memory_order_relaxed) == cs)
            return true;
    return false;
}

std::atomic<long long> g_ssbcBindsPerView[2] = {}; // (COLUMN TRIM: copies bound at the Dispatch, per view)

ID3D11ComputeShader* SsbcShader(ID3D11ComputeShader* cs, int view, bool* perView)
{
    if (perView)
        *perView = false;
    if (!cs || !settings::kSsbcFix || !IsSsbc(cs))
        return nullptr;
    float fr[4] = {}, x = 0.0f, y = 0.0f;
    bool aer = false;
    uint64_t key = 0;
    if (!g_ssbcReady.load(std::memory_order_acquire) || !stereo::ViewFrustum(0, fr, &aer))
    {
        g_ssbcBindsGame.fetch_add(1, std::memory_order_relaxed); // (no copies at all, no stereo)
        return nullptr;
    }
    if (!aer)
    {
        float fr1[4] = {}, x1 = 0.0f, y1 = 0.0f;
        uint64_t key0 = 0, key1 = 0;
        const bool ok0 = SsbcLiterals(fr, &x, &y, &key0);
        const bool ok1 = stereo::ViewFrustum(1, fr1, nullptr) && SsbcLiterals(fr1, &x1, &y1, &key1);
        if (!ok0 || !ok1)
        {
            g_ssbcBindsGame.fetch_add(1, std::memory_order_relaxed);
            return nullptr;
        }
        if (key1 != key0)
        {
            // Two-view, the frusta differ: the view decides (COLUMN TRIM, above).
            if (view < 0)
            {
                if (perView)
                    *perView = true;
                else
                    g_ssbcBindsDiffer.fetch_add(1, std::memory_order_relaxed);
                return nullptr;
            }
            if (view > 1)
            {
                g_ssbcBindsDiffer.fetch_add(1, std::memory_order_relaxed);
                return nullptr;
            }
            key = view == 0 ? key0 : key1;
            x = view == 0 ? x : x1;
            y = view == 0 ? y : y1;
        }
        else
            key = key0;
    }
    else if (scoperender::LiveSize() > 0 && view != 0)
    {
        // SCOPE RENDER (2026-12-24, review: "every SSBC dispatch is given the main eye's off-centre AO shader copy. That includes the
        // scope view's AO pass") AER while our scope output is live: the pass decides, as the column trim's -- at the bind the game's
        // object (perView), at the Dispatch the eye's copy for a pass aerconst.cpp named the eye's (0), the game's for any other
        // (our scope view's is centred) or one not named.
        if (view < 0 && perView)
        {
            *perView = true;
            return nullptr;
        }
        g_ssbcBindsDiffer.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    else if (!SsbcLiterals(fr, &x, &y, &key))
    {
        g_ssbcBindsGame.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    if (key == kSsbcGameKey)
    {
        g_ssbcBindsGame.fetch_add(1, std::memory_order_relaxed); // (a centred frustum: the game's own)
        return nullptr;
    }
    const int i = FindSsbcCopy(key);
    ID3D11ComputeShader* copy = i >= 0 ? g_ssbcCopy[i].copy.load(std::memory_order_relaxed) : nullptr;
    if (!copy)
    {
        g_ssbcBindsNoCopy.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    g_ssbcBindsCopy.fetch_add(1, std::memory_order_relaxed);
    if (view >= 0 && view < 2)
        g_ssbcBindsPerView[view].fetch_add(1, std::memory_order_relaxed); // (COLUMN TRIM: swapped in at the Dispatch)
    g_ssbcLastKey.store(key, std::memory_order_relaxed);
    return copy;
}

void OnPixelShader(ID3D11PixelShader* ps)
{
    OnPixelShaderNv(ps);
}

void OnPixelShaderNv(ID3D11PixelShader* ps)
{
    // (2026-12-11: night vision / thermal on now come from their lighting draws -- OnLightingDraw)
    if (!ps)
        return;
    const bool older = g_anyOlder.load(std::memory_order_relaxed); // (NVG-2: re-made ones)
    for (int k = 0; k < kHeat; ++k) // (THERMAL HEAT SHADERS: binds per frame)
        if (g_heatShader[k].load(std::memory_order_relaxed) == ps || (older && IsOlder(g_heatOld[k], ps)))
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
    {
        // NIGHT VISION IN THE VULKAN HOST (2026-12-30; the verified research's Phase 0 1d): culltrace's learning needs the D3D11 device
        // (culltrace.cpp g_learnDevice) and the lens cut it feeds isn't ported -- the Vulkan host's request goes to vknvg (a no-op, said
        // once in the log) instead of a culltrace request no frame there would ever run.
        if (settings::VulkanHost())
            vknvg::RequestLearn();
        else
            culltrace::RequestLearn(GetTickCount64() + 1500);
    }
}

uint64_t ShaderId(void* ps)
{
    std::lock_guard<std::mutex> lock(g_psIdMutex);
    const auto it = g_psId.find(ps);
    return it == g_psId.end() ? 0 : it->second;
}

// SHADER NAMES: the container's name for this id ("" = not an engine shader the file names, or not read).
const char* ShaderIdName(unsigned long long id)
{
    if (!id || !g_namesReady.load(std::memory_order_acquire))
        return "";
    const auto it = g_names.find(id);
    return it == g_names.end() ? "" : it->second.c_str();
}

const char* ShaderName(void* ps)
{
    return ps ? ShaderIdName(ShaderId(ps)) : "";
}

bool ShaderNamesReady()
{
    return g_namesReady.load(std::memory_order_acquire);
}

// DEPTH OF FIELD IN SCENES: which bokeh pass a bound pixel shader is (1 weight, 2 blur 1, 3 blur 2; 0 none).
int BokehStage(void* ps)
{
    if (!ps)
        return 0;
    for (int i = 0; i < kBokeh; ++i)
        if (g_bokehShader[i].load(std::memory_order_relaxed) == ps)
            return kBokehStages[i];
    if (g_anyOlder.load(std::memory_order_relaxed)) // (a re-made one's older objects)
        for (int i = 0; i < kBokeh; ++i)
            if (IsOlder(g_bokehOld[i], ps))
                return kBokehStages[i];
    return 0;
}


int LightingVariant(ID3D11PixelShader* ps)
{
    if (!ps)
        return -1;
    for (int i = 0; i < kLighting; ++i)
        if (g_lightingPs[i].load(std::memory_order_relaxed) == ps)
            return i;
    if (g_anyOlder.load(std::memory_order_relaxed)) // (NVG-2: a re-made variant's older objects are still that variant)
        for (int i = 0; i < kLighting; ++i)
            if (IsOlder(g_lightingOld[i], ps))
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

// VIGNETTE (2026-12-17): a vignette variant's plain twin -- HDRLighting_VIG -> HDRLighting, _VIG_LUT -> _LUT and the same
// for HDRDisplay_ (the analysis' disassembly: each pair declares the same inputs, samplers, constant buffers and output;
// only the vignette's few instructions differ) -- or -1 when v isn't one.
int PlainTwin(int v)
{
    switch (v)
    {
    case 3: return 0;   // HDRLighting_VIG -> HDRLighting
    case 4: return 2;   // HDRLighting_VIG_LUT -> HDRLighting_LUT
    case 11: return 8;  // HDRDisplay_HDRLighting_VIG -> HDRDisplay_HDRLighting
    case 12: return 10; // HDRDisplay_HDRLighting_VIG_LUT -> HDRDisplay_HDRLighting_LUT
    default: return -1;
    }
}

// (2026-12-30, NIGHT VISION IN THE VULKAN HOST: the variant itself -- vknvg.cpp builds its twin from the variant's SPIR-V. The research's
// Phase 0: WITHOUT the vignette branch in the Vulkan host -- "Vignette" is a Direct3D 11-only row there (settings.cpp Direct3D11OnlyRow:
// the game's VIG variants are bound as they are) and the user's ini has Vignette=0, so the plain twin would take the vignette away
// outside the lenses only while NV is on.)
int NormalVariant(int v)
{
    if (v < 0 || v >= kLighting)
        return -1;
    const int family = IsDisplay(v) ? 1 : 0;
    int n = g_lastNormal[family].load(std::memory_order_relaxed);
    if (n < 0)
        n = family ? 8 : 0; // (HDRDisplay_HDRLighting / HDRLighting: never seen this session)
    if (!settings::VulkanHost() && !settings::kVignette) // (VIGNETTE off: the plain twin around the lenses too, when the game made it)
        if (const int t = PlainTwin(n); t >= 0 && g_lightingPs[t].load(std::memory_order_relaxed))
            return t;
    return n;
}

ID3D11PixelShader* NormalFor(int v)
{
    const int n = NormalVariant(v);
    return n >= 0 ? g_lightingPs[n].load(std::memory_order_relaxed) : nullptr;
}

ID3D11PixelShader* NoVignetteShader(ID3D11PixelShader* ps)
{
    if (settings::kVignette || !ps)
        return nullptr;
    const int v = LightingVariant(ps);
    const int t = PlainTwin(v);
    if (t < 0)
        return nullptr;
    ID3D11PixelShader* plain = g_lightingPs[t].load(std::memory_order_relaxed);
    static std::atomic<int> logged{0};
    const int key = (v + 1) * 2 + (plain ? 0 : 1);
    if (logged.exchange(key) != key)
        BPVR_LOG("vignette: %s bound -> %s", kLightingNames[v],
                 plain ? kLightingNames[t] : "NO plain twin made by the game yet: the vignette stays");
    return plain;
}

int SharpenShader(void* cs)
{
    if (!cs)
        return -1;
    for (int i = 0; i < kSharpen; ++i)
        if (g_sharpenShader[i].load(std::memory_order_relaxed) == cs)
            return i;
    if (g_anyOlder.load(std::memory_order_relaxed))
        for (int i = 0; i < kSharpen; ++i)
            if (IsOlder(g_sharpenOld[i], cs))
                return i;
    return -1;
}

const char* SharpenName(int i)
{
    return i >= 0 && i < kSharpen ? kSharpenNames[i] : "";
}

// THERMAL HEAT SHADERS: every CSSetShader (culltrace.cpp's hook).
void OnComputeShader(void* cs)
{
    if (!cs)
        return;
    const bool older = g_anyOlder.load(std::memory_order_relaxed); // (NVG-2: re-made ones)
    for (int k = 0; k < kHeat; ++k)
        if (g_heatShader[k].load(std::memory_order_relaxed) == cs || (older && IsOlder(g_heatOld[k], cs)))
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
    gradelog::OnLightingDraw(c, v, kLightingNames[v], IsFillVariant(v)); // (COLOUR AND GRAIN LOG: the tone map's constants, every 5 s)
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

// NIGHT VISION IN THE VULKAN HOST (2026-12-30; the verified research's Phase 0 1a, scratchpad overnight\research_nvg.md; vknvg.h): GRB_vulkan.exe
// has no D3D11 draws to watch -- vknvg.cpp's vkCmdBindPipeline call-out hands over the lighting variant of every lighting pipeline bound
// (one bind per lighting pass, as one draw in GRB.exe). Only OnLightingDraw's ticks, the family's last normal variant and the per-frame
// counts (FrameVk's lines): never gradelog, which reads a D3D11 context. Any thread.
void NoteLightingVariantVk(int v)
{
    if (v < 0 || v >= kLighting)
        return;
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
}

// (the same, 2026-12-30) The Vulkan shader container names its modules "<name>_ps" (vkcore.cpp): the variant of one, -1 when it isn't
// one of the 15; and a variant's name without "_ps" (null when out of range).
int LightingVariantByName(const char* shaderName)
{
    if (!shaderName)
        return -1;
    const size_t n = strlen(shaderName);
    if (n < 4 || strcmp(shaderName + n - 3, "_ps") != 0)
        return -1;
    for (int i = 0; i < kLighting; ++i)
        if (strlen(kLightingNames[i]) == n - 3 && strncmp(kLightingNames[i], shaderName, n - 3) == 0)
            return i;
    return -1;
}

const char* LightingVariantName(int v) { return v >= 0 && v < kLighting ? kLightingNames[v] : nullptr; }

// CONVERSATION BLUR SHADERS: a draw with one of the blur's pixel shaders bound -- counted, logged once per shader per 10 s
// (its targets and blending), and skipped while the setting is off.
bool SkipBlurDraw(ID3D11DeviceContext* c, ID3D11PixelShader* ps, unsigned count, char kind)
{
    if (!ps)
        return false;
    int v = -1;
    for (int i = 0; i < kBlur && v < 0; ++i)
        if (g_blurShader[i].load(std::memory_order_relaxed) == ps)
            v = i;
    if (v < 0 && g_anyOlder.load(std::memory_order_relaxed)) // (NVG-2: a re-made blur shader's older objects)
        for (int i = 0; i < kBlur && v < 0; ++i)
            if (IsOlder(g_blurOld[i], ps))
                v = i;
    if (v < 0)
        return false;
    g_blurDraws[v].fetch_add(1, std::memory_order_relaxed);
    const bool skip = !settings::kDepthRangeBlur && (settings::FirstPersonFeatures() || bpvr::game::CutsceneOn() || settings::gConversation); // (first person; cutscenes and conversations whatever the profile)
    const unsigned long long now = GetTickCount64();
    {
        std::lock_guard<std::mutex> lock(g_lightingLogMutex);
        if (now < g_blurLogged[v])
            return skip;
        g_blurLogged[v] = now + 10000;
    }
    ID3D11RenderTargetView* rtv[2] = {};
    ID3D11DepthStencilView* dsv = nullptr;
    c->OMGetRenderTargets(2, rtv, &dsv);
    char rt0[96], rt1[96];
    DescribeView(rtv[0], rt0, sizeof(rt0));
    DescribeView(rtv[1], rt1, sizeof(rt1));
    ID3D11BlendState* bs = nullptr;
    float factor[4];
    UINT mask = 0;
    c->OMGetBlendState(&bs, factor, &mask);
    D3D11_BLEND_DESC bd{};
    if (bs)
    {
        bs->GetDesc(&bd);
        bs->Release();
    }
    BPVR_LOG("conversation blur: %s draw '%c' %u verts, RT0 %s, RT1 %s, blend %d (src %d dst %d) -- %s", kBlurNames[v], kind, count, rt0, rt1,
             bd.RenderTarget[0].BlendEnable, bd.RenderTarget[0].SrcBlend, bd.RenderTarget[0].DestBlend, skip ? "SKIPPED" : "drawn");
    for (auto* r : rtv)
        if (r)
            r->Release();
    if (dsv)
        dsv->Release();
    return skip;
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
    {
        // TAA HISTORY IN MOTION (2026-12-18): every 10 s while set (400 lines a session); the row's note.
        static unsigned long long next = 0;
        static int logs = 0;
        const unsigned long long now = GetTickCount64();
        if (now >= next)
        {
            next = now + 10000;
            const long long binds = g_taaHistBinds.exchange(0), swaps = g_taaHistSwaps.exchange(0);
            const int mode = settings::kTaaMotionHistory, objects = g_taaHistCount.load(), patched = g_taaHistPatched.load(),
                      skipped = g_taaHistSkipped.load();
            if (mode >= 1 && mode <= 2 && logs < 400)
            {
                ++logs;
                BPVR_LOG("TAA history in motion (10 s): %s -- %lld TAA binds, %lld swapped to the patched copy (%d TAA shader objects known, %d bytecodes "
                         "patched, %d skipped)%s",
                         settings::kTaaMotionHistoryNames[mode], binds, swaps, objects, patched, skipped,
                         logs == 400 ? " -- the last of these lines this session" : "");
            }
            if (mode < 1 || mode > 2)
                snprintf(settings::gTaaMotionNote, sizeof(settings::gTaaMotionNote), "%d TAA shaders patched (ready)", patched);
            else
                snprintf(settings::gTaaMotionNote, sizeof(settings::gTaaMotionNote), "%lld of %lld TAA binds swapped / 10 s", swaps, binds);
        }
    }
    {
        // SSBC AO: EYE'S FRUSTUM (2026-12-18): every 10 s while set and the AO ran (one more line when it stops; 400 lines a
        // session); the row's note.
        static unsigned long long next = 0;
        static int logs = 0;
        static bool ran = false;
        const unsigned long long now = GetTickCount64();
        if (now >= next)
        {
            next = now + 10000;
            const long long withCopy = g_ssbcBindsCopy.exchange(0), withGame = g_ssbcBindsGame.exchange(0), noCopy = g_ssbcBindsNoCopy.exchange(0),
                            differ = g_ssbcBindsDiffer.exchange(0);
            const long long binds = withCopy + withGame + noCopy + differ;
            const uint64_t key = g_ssbcLastKey.load(std::memory_order_relaxed);
            const uint32_t bx = static_cast<uint32_t>(key), by = static_cast<uint32_t>(key >> 32);
            float x = 0.0f, y = 0.0f;
            memcpy(&x, &bx, sizeof(x));
            memcpy(&y, &by, sizeof(y));
            const int state = g_ssbcState.load(), entries = g_ssbcCopyCount.load(std::memory_order_acquire);
            int copies = 0; // (the entries whose copy was made; the rest failed)
            for (int i = 0; i < entries; ++i)
                copies += g_ssbcCopy[i].copy.load(std::memory_order_relaxed) ? 1 : 0;
            if (settings::kSsbcFix && (binds > 0 || ran) && logs < 400)
            {
                ++logs;
                char lit[48] = "";
                if (withCopy > 0)
                    snprintf(lit, sizeof(lit), " (x %.4f y %.4f)", x, y);
                BPVR_LOG("AO (SSBC) eye's frustum (10 s): %lld binds with the copy%s, %lld with the game's (%lld no stereo / a centred frustum, %lld no copy for "
                         "the frustum, %lld the two views' frusta differ); %d copies made this session, %d failed%s",
                         withCopy, lit, withGame + noCopy + differ, withGame, noCopy, differ, copies, entries - copies,
                         logs == 400 ? " -- the last of these lines this session" : "");
            // (2026-12-20, COLUMN TRIM) the copies chosen per view at the Dispatch (the views' frusta differ)
            const long long pv0 = g_ssbcBindsPerView[0].exchange(0), pv1 = g_ssbcBindsPerView[1].exchange(0);
            if (settings::kSsbcFix && (pv0 || pv1 || differ) && logs < 400)
                BPVR_LOG("AO (SSBC) eye's frustum, column trim (10 s): the views' frusta differ -- copy chosen at the Dispatch by the bound cb_g_Pass: left view "
                         "%lld, right view %lld; view unknown (the game's AO) %lld",
                         pv0, pv1, differ);
            }
            ran = binds > 0;
            char* note = settings::gSsbcNote;
            const size_t cap = sizeof(settings::gSsbcNote);
            if (!g_ssbcPrint[0].have)
                snprintf(note, cap, "no SSBC AO shader in the container");
            else if (state == 0)
                snprintf(note, cap, "AO shader not made yet");
            else if (state < 0)
                snprintf(note, cap, "AO shader not as expected: the game's");
            else if (!settings::kSsbcFix)
                snprintf(note, cap, "off (%d copies made)", copies);
            else if (withCopy > 0)
                snprintf(note, cap, "copy: %lld of %lld AO binds / 10 s (y %.3f)", withCopy, binds, y);
            else if (noCopy > 0)
                snprintf(note, cap, "no copy for this frustum: the game's");
            else if (differ > 0)
                snprintf(note, cap, "the two views' frusta differ: the game's");
            else if (binds > 0)
                snprintf(note, cap, "no off-centre frustum now");
            else
                snprintf(note, cap, "SSBC AO not running (%d copies made)", copies);
        }
    }
    {
        // PREVIOUS-CAMERA SHADER SCAN (2026-12-18; diagnostic D): every 30 s while the counts changed (40 lines a session).
        static unsigned long long next = 0;
        static int lastScanned = 0, logs = 0;
        const unsigned long long now = GetTickCount64();
        if (now >= next)
        {
            next = now + 30000;
            int scanned[3], readers[3], dynamic[3], otherCb[3], noName[3], noNameReaders[3];
            for (int k = 0; k < 3; ++k)
            {
                scanned[k] = g_prevCamScanned[k].load(std::memory_order_relaxed);
                readers[k] = g_prevCamReaders[k].load(std::memory_order_relaxed);
                dynamic[k] = g_prevCamDynamic[k].load(std::memory_order_relaxed);
                otherCb[k] = g_prevCamOtherCb[k].load(std::memory_order_relaxed);
                noName[k] = g_prevCamNoName[k].load(std::memory_order_relaxed);
                noNameReaders[k] = g_prevCamNoNameReaders[k].load(std::memory_order_relaxed);
            }
            const int all = scanned[0] + scanned[1] + scanned[2];
            if (all != lastScanned && logs < 40)
            {
                lastScanned = all;
                ++logs;
                std::string first[kPrevCamLists];
                {
                    std::lock_guard<std::mutex> lock(g_prevCamMutex);
                    for (int k = 0; k < kPrevCamLists; ++k)
                        first[k] = g_prevCamFirst[k];
                }
                // (2026-12-18, "Fix both now") Every count is of shaders whose RDEF names the buffer at b2 cb_g_Pass; the others apart.
                // (2026-12-18 review) Except the pass figure: PS / CS reading the rows with cb2 NOT named are in it too ("k + u", expected
                // 0 + 0) -- a stripped shader's cb2 is unknown, so the two failing CS can't pass by dropping out of k.
                BPVR_LOG("runtime shaders reading the previous camera (cb_g_Pass rows 4-5, 32-39, 53, only where the shader's RDEF names cb2 cb_g_Pass; "
                         "30 s): VS %d of %d made (%d write a TEXCOORD from them, %d SV_Position%s%s -- best effort), PS/CS %d + %d with cb2 not named "
                         "(expected 0 + 0; PS %d + %d of %d, CS %d + %d of %d)%s%s; cb2 indexed by a register, rows unknown: VS %d, PS %d, CS %d; cb2 "
                         "another constant buffer (not counted): VS %d, PS %d, CS %d%s%s%s%s; cb2 not named (no RDEF, or none at b2; VS not counted): "
                         "VS %d (%d a TEXCOORD from the rows, %d SV_Position), PS %d, CS %d%s%s; bytecode not readable %d%s",
                         readers[0], scanned[0], g_prevCamTexcoord.load(), g_prevCamPosition.load(), first[1].empty() ? "" : ": ", first[1].c_str(),
                         readers[1] + readers[2], noNameReaders[1] + noNameReaders[2], readers[1], noNameReaders[1], scanned[1], readers[2],
                         noNameReaders[2], scanned[2], first[0].empty() ? "" : ": first ", first[0].c_str(),
                         dynamic[0], dynamic[1], dynamic[2], otherCb[0], otherCb[1], otherCb[2], first[2].empty() ? "" : ": first ", first[2].c_str(),
                         first[3].empty() ? "" : (first[2].empty() ? ": first " : ", "), first[3].c_str(), noName[0], g_prevCamNoNameTexcoord.load(),
                         g_prevCamNoNamePosition.load(), noName[1], noName[2], first[4].empty() ? "" : ": first ", first[4].c_str(), g_prevCamUnread.load(),
                         logs == 40 ? " -- the last of these lines this session" : "");
            }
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

// NIGHT VISION IN THE VULKAN HOST (2026-12-30; vknvg.h): Frame() above minus every Direct3D 11 part, at each present of GRB_vulkan.exe
// (vknvg::Frame) -- the NV passes per frame, the lighting variants bound (logged when the set changes; frames whose lighting pass wasn't
// recorded by their present aren't), "on" every 5 s, and the d-pad line ~1.2 s after a press (what it did to the vision).
void FrameVk()
{
    g_nvUsesLast.store(g_nvUses.exchange(0, std::memory_order_relaxed), std::memory_order_relaxed);
    {
        static unsigned last = 0;
        static int logs = 0;
        const unsigned seen = g_lightingSeen.exchange(0, std::memory_order_relaxed);
        int binds[kLighting];
        for (int i = 0; i < kLighting; ++i)
            binds[i] = g_lightingDraws[i].exchange(0, std::memory_order_relaxed);
        if (seen && seen != last && logs < 80)
        {
            ++logs;
            last = seen;
            char list[256] = "";
            for (int i = 0; i < kLighting; ++i)
                if (seen & (1u << i))
                {
                    char one[64];
                    snprintf(one, sizeof(one), " %s x%d", kLightingNames[i], binds[i]);
                    strncat_s(list, one, _TRUNCATE);
                }
            BPVR_LOG("night vision (Vulkan): lighting pass this frame (pipeline binds):%s", list);
        }
    }
    {
        static unsigned long long next = 0;
        static int logs = 0;
        if ((NightVisionOn() || ThermalOn() || settings::gThermalViewVk) && GetTickCount64() >= next && logs < 40)
        {
            ++logs;
            next = GetTickCount64() + 5000;
            BPVR_LOG("night vision (Vulkan): %s, %d NV lighting pass(es) in the last frame (the scope view's counts too)",
                     NightVisionOn() ? "night vision on" : "thermal on", g_nvUsesLast.load());
        }
    }
    const unsigned long long at = g_dpadAt.load();
    if (!at || GetTickCount64() - at <= 1200)
        return;
    g_dpadAt.store(0);
    static int logs = 0;
    const int before = g_dpadBefore.load(), after = (NightVisionOn() ? 1 : 0) | (ThermalOn() ? 2 : 0);
    if (logs++ < 60)
        BPVR_LOG("night vision (Vulkan): d-pad %s pressed: night vision %s -> %s (%d pass(es) a frame), thermal %s -> %s (the lighting pipelines' "
                 "binds; the main view's thermal flag %s)",
                 DpadName(g_dpadButton.load()), before & 1 ? "on" : "off", after & 1 ? "on" : "off", g_nvUsesLast.load(), before & 2 ? "on" : "off",
                 after & 2 ? "on" : "off", settings::gThermalViewVk ? "set" : "clear");
}

} // namespace bpvr::nvg
