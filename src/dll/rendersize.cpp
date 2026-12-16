#include "rendersize.h"

#include "game.h"
#include "hudeye.h"
#include "nvgcut.h"
#include "vrs.h"
#include "stereo.h"
#include "log.h"
#include "settings.h"

#include "../../third_party/minhook/include/MinHook.h"

#include <windows.h>
#include <d3d11.h>

#include <atomic>

// RENDER SIZE (2026-11-26). The G-buffer is the pass that binds three or more colour targets at once (live list map:
// 6 targets, 1920x2160 R8G8B8A8_SRGB per eye at render scale 1.00 and supersampling 1.00). Its first target's size is
// the scene's real render size. OMSetRenderTargets is hooked on both kinds of context code (the scene is recorded on
// worker threads' deferred contexts); a call costs one pointer compare unless the bound target changed.
// Live 2026-11-26: the game's supersampling is per axis (2.25 at render scale 1.00: 4320x4860 per eye); render scale
// 2.00 renders 3840x4320 per eye (7680x4320 flat). The mod's supersampling override was removed after that.

namespace bpvr::rendersize {
namespace {

using OMSetRenderTargetsFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*,
                                                      ID3D11DepthStencilView*);
OMSetRenderTargetsFn g_immediateOriginal = nullptr, g_deferredOriginal = nullptr;

std::atomic<ID3D11RenderTargetView*> g_lastView{nullptr};
std::atomic<unsigned> g_width{0}, g_height{0};

void Note(UINT count, ID3D11RenderTargetView* const* views)
{
    if (count < 3 || !views || !views[0] || !views[1] || !views[2])
        return;
    if (g_lastView.load(std::memory_order_relaxed) == views[0])
        return;
    g_lastView.store(views[0], std::memory_order_relaxed);
    // Only the G-buffer's own format (the list map's 6-target pass starts with R8G8B8A8_UNORM_SRGB); other
    // multi-target passes (half-resolution ones among them) would make the size flip.
    D3D11_RENDER_TARGET_VIEW_DESC vd{};
    views[0]->GetDesc(&vd);
    if (vd.Format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)
        return;
    ID3D11Resource* res = nullptr;
    views[0]->GetResource(&res);
    if (!res)
        return;
    ID3D11Texture2D* tex = nullptr;
    if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex))) && tex)
    {
        D3D11_TEXTURE2D_DESC d{};
        tex->GetDesc(&d);
        g_width.store(d.Width, std::memory_order_relaxed);
        g_height.store(d.Height, std::memory_order_relaxed);
        tex->Release();
    }
    res->Release();
}

void STDMETHODCALLTYPE ImmediateDetour(ID3D11DeviceContext* c, UINT count, ID3D11RenderTargetView* const* views,
                                       ID3D11DepthStencilView* depth)
{
    Note(count, views);
    hudeye::OnSetTargets(c, 0, count, views);
    nvgcut::OnSetTargets(c, depth); // (NVG LENS CUT: a new depth target ends the circle's scope)
    vrs::OnSetTargets(c, count, views); // (VARIABLE-RATE SHADING: on for the G-buffer, off after it)
    if (vrs::IsGBufferTargets(count, views))
        stereo::OnGBufferPass(); // (RENDER-TIME POSITION PROBE)
    g_immediateOriginal(c, count, views, depth);
}

void STDMETHODCALLTYPE DeferredDetour(ID3D11DeviceContext* c, UINT count, ID3D11RenderTargetView* const* views,
                                      ID3D11DepthStencilView* depth)
{
    Note(count, views);
    hudeye::OnSetTargets(c, 1, count, views);
    nvgcut::OnSetTargets(c, depth); // (NVG LENS CUT)
    vrs::OnSetTargets(c, count, views); // (VARIABLE-RATE SHADING)
    if (vrs::IsGBufferTargets(count, views))
        stereo::OnGBufferPass(); // (RENDER-TIME POSITION PROBE)
    g_deferredOriginal(c, count, views, depth);
}

bool Hook(void* target, void* detour, OMSetRenderTargetsFn* original, const char* what)
{
    MH_STATUS s = MH_CreateHook(target, detour, reinterpret_cast<void**>(original));
    if (s == MH_OK)
        s = MH_EnableHook(target);
    if (s != MH_OK)
        BPVR_ERROR("render size: OMSetRenderTargets hook (%s) @ %p: %s", what, target, MH_StatusToString(s));
    return s == MH_OK;
}

} // namespace

void Install(ID3D11Device* device, ID3D11DeviceContext* immediate)
{
    if (!device || !immediate)
        return;
    void* immediateCode = (*reinterpret_cast<void***>(immediate))[33]; // ID3D11DeviceContext::OMSetRenderTargets
    Hook(immediateCode, reinterpret_cast<void*>(&ImmediateDetour), &g_immediateOriginal, "immediate");
    ID3D11DeviceContext* deferred = nullptr;
    if (SUCCEEDED(device->CreateDeferredContext(0, &deferred)) && deferred)
    {
        void* deferredCode = (*reinterpret_cast<void***>(deferred))[33];
        if (deferredCode != immediateCode) // the same code is already hooked
            Hook(deferredCode, reinterpret_cast<void*>(&DeferredDetour), &g_deferredOriginal, "deferred");
        deferred->Release();
    }
}

void OnPresent(unsigned backBufferWidth, unsigned backBufferHeight)
{
    static unsigned loggedW = 0, loggedH = 0, seenW = 0, seenH = 0;
    static int stable = 0;
    const unsigned w = g_width.load(std::memory_order_relaxed), h = g_height.load(std::memory_order_relaxed);
    // Logged once a new size has held for 30 frames (menus and stereo switches pass through others).
    if (w != seenW || h != seenH)
    {
        seenW = w;
        seenH = h;
        stable = 0;
    }
    if (!w || !h || (w == loggedW && h == loggedH) || ++stable < 30)
        return;
    loggedW = w;
    loggedH = h;
    // Against the output: in stereo each eye gets half the back buffer's width.
    const float perEyeW = backBufferWidth * 0.5f;
    BPVR_LOG("render size: the game renders the scene at %ux%u (G-buffer). Back buffer %ux%u, half of it %.0fx%u; "
             "the game's supersampling %.2f, render scale %.2f",
             w, h, backBufferWidth, backBufferHeight, perEyeW, backBufferHeight, game::CurrentSupersampling(),
             settings::gActiveRenderScale);
}

} // namespace bpvr::rendersize
