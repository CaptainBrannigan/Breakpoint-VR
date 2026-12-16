#include "vrs.h"

#include "log.h"
#include "settings.h"
#include "stereo.h"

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
//    kVrsHalfPct, 2 = 4x4 beyond. Centre = the image's centre (exact for two views' symmetric frustum; in AER the eye's
//    own axis is ~12% off it on a Quest 3).
//  - the G-buffer pass (3+ colour targets, the first R8G8B8A8_UNORM_SRGB -- rendersize.cpp's test) gets the surface and
//    viewport 0's table (NvAPI_D3D11_RSSetShadingRateResourceView / RSSetViewportsPixelShadingRates); the next target
//    change on that context, FinishCommandList or ClearState takes it off, so lighting, post effects and the HUD always
//    shade at full rate. The scene is recorded on deferred contexts: whether the driver takes these calls there is
//    logged (the return codes per context kind).

namespace bpvr::vrs {
namespace {

std::mutex g_mutex;
bool g_initTried = false, g_supported = false;
ID3D11Texture2D* g_tex = nullptr;
ID3D11NvShadingRateResourceView* g_view = nullptr;
unsigned g_w = 0, g_h = 0;
float g_full = -1.0f, g_half = -1.0f;
std::atomic<long long> g_onCalls{0}, g_offCalls{0}, g_failed{0};
std::atomic<int> g_onContexts{0};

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
bool StereoNow()
{
    float f[4];
    return stereo::ViewFrustum(0, f, nullptr);
}

// (g_mutex held) NVAPI up, the GPU's answer, and a surface for this target size and these rings.
bool Ready(ID3D11DeviceContext* c, ID3D11RenderTargetView* target)
{
    ID3D11Device* dev = nullptr;
    c->GetDevice(&dev);
    if (!dev)
        return false;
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
        return false;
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
    if (td.Width && td.Height && (td.Width != g_w || td.Height != g_h || full != g_full || half != g_half || !g_view))
    {
        if (g_view)
            g_view->Release();
        if (g_tex)
            g_tex->Release();
        g_view = nullptr;
        g_tex = nullptr;
        const unsigned tw = (td.Width + NV_VARIABLE_PIXEL_SHADING_TILE_WIDTH - 1) / NV_VARIABLE_PIXEL_SHADING_TILE_WIDTH;
        const unsigned th = (td.Height + NV_VARIABLE_PIXEL_SHADING_TILE_HEIGHT - 1) / NV_VARIABLE_PIXEL_SHADING_TILE_HEIGHT;
        std::vector<unsigned char> rates(static_cast<size_t>(tw) * th);
        unsigned counts[3] = {};
        for (unsigned y = 0; y < th; ++y)
            for (unsigned x = 0; x < tw; ++x)
            {
                const float dx = ((x + 0.5f) * NV_VARIABLE_PIXEL_SHADING_TILE_WIDTH - 0.5f * td.Width) / (0.5f * td.Width);
                const float dy = ((y + 0.5f) * NV_VARIABLE_PIXEL_SHADING_TILE_HEIGHT - 0.5f * td.Height) / (0.5f * td.Height);
                const float r = std::sqrt(dx * dx + dy * dy);
                const unsigned char idx = r < full ? 0 : r < half ? 1 : 2;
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
        if (SUCCEEDED(dev->CreateTexture2D(&d, &init, &g_tex)) && g_tex)
        {
            NV_D3D11_SHADING_RATE_RESOURCE_VIEW_DESC vd{};
            vd.version = NV_D3D11_SHADING_RATE_RESOURCE_VIEW_DESC_VER;
            vd.Format = DXGI_FORMAT_R8_UINT;
            vd.ViewDimension = NV_SRRV_DIMENSION_TEXTURE2D;
            vd.Texture2D.MipSlice = 0;
            vs = NvAPI_D3D11_CreateShadingRateResourceView(dev, g_tex, &vd, &g_view);
        }
        g_w = td.Width;
        g_h = td.Height;
        g_full = full;
        g_half = half;
        const float total = static_cast<float>(tw * th);
        BPVR_LOG("variable-rate shading: surface for %ux%u (%ux%u tiles): full rate %.0f%%, 2x2 %.0f%%, 4x4 %.0f%% of the tiles; view %d", td.Width, td.Height,
                 tw, th, 100.0f * counts[0] / total, 100.0f * counts[1] / total, 100.0f * counts[2] / total, static_cast<int>(vs));
    }
    dev->Release();
    return g_view != nullptr;
}

void Apply(ID3D11DeviceContext* c, bool on)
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
    const NvAPI_Status a = NvAPI_D3D11_RSSetShadingRateResourceView(c, on ? g_view : nullptr);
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
    const bool gbuffer = settings::kVrs && IsGBuffer(count, views) && StereoNow(); // (STEREO FRAMES ONLY)
    if (!gbuffer && g_onContexts.load(std::memory_order_relaxed) == 0)
        return; // (nothing to turn off: no context lookup)
    const int slot = Slot(c, gbuffer);
    if (gbuffer)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!Ready(c, views[0]))
            return;
        Apply(c, true);
        ++g_onCalls;
        if (slot >= 0 && !g_ctxOn[slot].exchange(true))
            ++g_onContexts;
        return;
    }
    if (slot >= 0 && g_ctxOn[slot].exchange(false))
    {
        --g_onContexts;
        std::lock_guard<std::mutex> lock(g_mutex);
        Apply(c, false);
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
        Apply(c, false);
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
            snprintf(settings::gVrsNote, sizeof(settings::gVrsNote), "%lld G-buffer passes in 10 s%s", on - lastOn, failed != lastFailed ? ", some FAILED" : "");
        BPVR_LOG("variable-rate shading (10 s): on for %lld G-buffer passes, off %lld times, %lld calls failed", on - lastOn, off - lastOff, failed - lastFailed);
    }
    lastOn = on;
    lastOff = off;
    lastFailed = failed;
}

} // namespace bpvr::vrs
