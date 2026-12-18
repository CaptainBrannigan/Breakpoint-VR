#include "vrs.h"

#include "log.h"
#include "settings.h"
#include "stereo.h"
#include "taa.h"
#include "vr_runtime.h"

#include <windows.h>
#include <d3d11.h>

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
//    neither known: one surface covering both eyes' ellipses. Two views: the old centred surface, bit for bit.
//  - the G-buffer pass (3+ colour targets, the first R8G8B8A8_UNORM_SRGB -- rendersize.cpp's test) gets the surface and
//    viewport 0's table (NvAPI_D3D11_RSSetShadingRateResourceView / RSSetViewportsPixelShadingRates); the next target
//    change on that context, FinishCommandList or ClearState takes it off, so lighting, post effects and the HUD always
//    shade at full rate. The scene is recorded on deferred contexts: whether the driver takes these calls there is
//    logged (the return codes per context kind).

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
    int kind = 0;      // 0 centred (two views), 1 the left eye's axis, 2 the right eye's, 3 both
};
constexpr const char* kKindNames[4] = {"centred (two views)", "left eye axis", "right eye axis", "both eyes' axes"};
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
            return i;
    }
    return -1;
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
// (2026-12-17, AER: EACH EYE'S OWN AXIS) Choose also picks the axis; false = not a stereo frame (no VRS).
bool Choose(Axis* out)
{
    float fr[4];
    bool aer = false;
    if (!stereo::ViewFrustum(0, fr, &aer))
        return false;
    *out = Axis{};
    if (!aer)
        return true; // two views: the image's centre, exactly as before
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
                 td.Width, td.Height, tw, th, centre, kKindNames[axis.kind & 3], 100.0f * counts[0] / total, 100.0f * counts[1] / total,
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

void Apply(ID3D11DeviceContext* c, ID3D11NvShadingRateResourceView* view, bool on)
{
    NV_D3D11_VIEWPORT_SHADING_RATE_DESC vp[1] = {};
    vp[0].enableVariablePixelShadingRate = on;
    for (int k = 0; k < NV_MAX_PIXEL_SHADING_RATES; ++k)
        vp[0].shadingRateTable[k] = NV_PIXEL_X1_PER_RASTER_PIXEL;
    vp[0].shadingRateTable[1] = NV_PIXEL_X1_PER_2X2_RASTER_PIXELS;
    vp[0].shadingRateTable[2] = NV_PIXEL_X1_PER_4X4_RASTER_PIXELS;
    NV_D3D11_VIEWPORTS_SHADING_RATE_DESC desc{};
    desc.version = NV_D3D11_VIEWPORTS_SHADING_RATE_DESC_VER;
    desc.numViewports = on ? 1 : 0; // (0 = off for every viewport)
    desc.pViewports = vp;
    const NvAPI_Status a = NvAPI_D3D11_RSSetShadingRateResourceView(c, on ? view : nullptr);
    const NvAPI_Status b = NvAPI_D3D11_RSSetViewportsPixelShadingRates(c, &desc);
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
    const bool gbuffer = settings::kVrs && IsGBuffer(count, views) && Choose(&axis); // (STEREO FRAMES ONLY: Choose is false without stereo)
    if (!gbuffer && g_onContexts.load(std::memory_order_relaxed) == 0)
        return; // (nothing to turn off: no context lookup)
    const int slot = Slot(c, gbuffer);
    if (gbuffer)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        ID3D11NvShadingRateResourceView* view = Ready(c, views[0], axis);
        if (!view)
            return;
        Apply(c, view, true);
        ++g_onCalls;
        if (axis.kind > 0)
            g_aerOn[axis.kind & 3].fetch_add(1, std::memory_order_relaxed);
        if (slot >= 0 && !g_ctxOn[slot].exchange(true))
            ++g_onContexts;
        return;
    }
    if (slot >= 0 && g_ctxOn[slot].exchange(false))
    {
        --g_onContexts;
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
        std::lock_guard<std::mutex> lock(g_mutex);
        Apply(c, nullptr, false);
        ++g_offCalls;
    }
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
        BPVR_LOG("variable-rate shading (10 s): on for %lld G-buffer passes%s, off %lld times, %lld calls failed", on - lastOn, aerText, off - lastOff,
                 failed - lastFailed);
    }
    lastOn = on;
    lastOff = off;
    lastFailed = failed;
}

} // namespace bpvr::vrs
