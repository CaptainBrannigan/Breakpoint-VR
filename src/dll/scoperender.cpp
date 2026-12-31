#include "scoperender.h"

#include "dlss.h" // (2026-12-24, review: dlss::Guard around our copies -- the d3d11 detours pass them straight through, as CaptureSecondImage's)
#include "log.h"
#include "settings.h"
#include "vkscope.h" // (VULKAN HOST, 2026-12-30: ForStamp / NoteDrawn answered from our hidden window's image there)

#include <windows.h>
#include <d3d11.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>

// SCOPE RENDER, the image side (scoperender.h; 2026-12-24, user: "would adding a render call at a low resolution keep the
// performance hit down while giving us enough resolution to magnify long distances?"). How verified: build only -- untested in game.
namespace bpvr::scoperender {
namespace {

std::atomic<int> g_liveSize{0};
std::atomic<uintptr_t> g_output{0}, g_view{0}, g_sr{0};
std::atomic<ID3D11Resource*> g_imageId{nullptr};

struct State
{
    ID3D11Texture2D* image = nullptr; // O3's (AddRef'd)
    ID3D11Device* device = nullptr;   // its device (AddRef'd)
    ID3D11Texture2D* tex[2] = {};
    ID3D11ShaderResourceView* srv[2] = {};
    UINT w = 0, h = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    int write = 0;          // the capture texture the next capture goes into (never the shown one)
    int shown = -1;         // the adopted one, -1 none
    bool captured = false;  // a capture into tex[write] since the last Present
    // the adopted image's camera and episode
    double pos[3] = {};
    float axes[9] = {};
    float tan = 0.0f;
    unsigned episode = 0, index = 0;
    bool everCaptured = false;  // a capture at the switch this session (the fallback below stays off once one came)
    int renderedNoCapture = 0;  // rendered frames in a row without a capture
    // 10 s counters
    long long captures = 0, adopted = 0, droppedSkipped = 0, droppedNotLive = 0, missed = 0, fallbackCopies = 0;
    long long drawnScope = 0, drawnEye = 0, presentsLive = 0;
    unsigned long long nextLog = 0;
    int lines = 0;
};
std::mutex g_mutex;
State g_s;

template <typename T>
void SafeRelease(T*& p)
{
    if (p)
        p->Release();
    p = nullptr;
}

void ReleaseTexturesLocked()
{
    for (int i = 0; i < 2; ++i)
    {
        SafeRelease(g_s.srv[i]);
        SafeRelease(g_s.tex[i]);
    }
    g_s.w = g_s.h = 0;
    g_s.format = DXGI_FORMAT_UNKNOWN;
    g_s.shown = -1;
    g_s.write = 0;
    g_s.captured = false;
}

// The capture textures' format and their views' (8-bit RGBA / BGRA and 10:10:10:2: the typeless twin, viewed UNORM -- the image's
// encoded values as they are, the way the eye's own pixels are sampled from the back buffer copy; else the image's own format).
void Formats(DXGI_FORMAT f, DXGI_FORMAT* tex, DXGI_FORMAT* view)
{
    switch (f)
    {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        *tex = DXGI_FORMAT_R8G8B8A8_TYPELESS;
        *view = DXGI_FORMAT_R8G8B8A8_UNORM;
        return;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        *tex = DXGI_FORMAT_B8G8R8A8_TYPELESS;
        *view = DXGI_FORMAT_B8G8R8A8_UNORM;
        return;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        *tex = DXGI_FORMAT_R10G10B10A2_TYPELESS;
        *view = DXGI_FORMAT_R10G10B10A2_UNORM;
        return;
    default:
        *tex = f;
        *view = f;
        return;
    }
}

bool MakeTexturesLocked(const D3D11_TEXTURE2D_DESC& src)
{
    D3D11_TEXTURE2D_DESC d{};
    d.Width = src.Width;
    d.Height = src.Height;
    d.MipLevels = 1;
    d.ArraySize = 1;
    DXGI_FORMAT viewFormat = DXGI_FORMAT_UNKNOWN;
    Formats(src.Format, &d.Format, &viewFormat);
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SHADER_RESOURCE_VIEW_DESC v{};
    v.Format = viewFormat;
    v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    v.Texture2D.MipLevels = 1;
    bool ok = src.SampleDesc.Count == 1 && src.ArraySize == 1;
    for (int i = 0; i < 2 && ok; ++i)
        ok = SUCCEEDED(g_s.device->CreateTexture2D(&d, nullptr, &g_s.tex[i])) && SUCCEEDED(g_s.device->CreateShaderResourceView(g_s.tex[i], &v, &g_s.srv[i]));
    if (!ok)
    {
        ReleaseTexturesLocked();
        BPVR_ERROR("scope render: capture textures %ux%u (DXGI %u -> %u, %u sample(s)) could not be made -- the eye's pixels are used", src.Width, src.Height,
                   static_cast<unsigned>(src.Format), static_cast<unsigned>(d.Format), src.SampleDesc.Count);
        snprintf(settings::gScopeRenderNote, sizeof(settings::gScopeRenderNote), "capture textures failed: eye pixels used");
        return false;
    }
    g_s.w = src.Width;
    g_s.h = src.Height;
    g_s.format = src.Format;
    BPVR_LOG("scope render: capture textures made, 2 x %ux%u DXGI %u (viewed as %u)", src.Width, src.Height, static_cast<unsigned>(d.Format),
             static_cast<unsigned>(viewFormat));
    return true;
}

void Log10sLocked()
{
    const unsigned long long now = GetTickCount64();
    if (now < g_s.nextLog)
        return;
    const bool first = g_s.nextLog == 0;
    g_s.nextLog = now + 10000;
    if (first || g_s.presentsLive == 0)
    {
        g_s.captures = g_s.adopted = g_s.droppedSkipped = g_s.droppedNotLive = g_s.missed = g_s.fallbackCopies = 0;
        g_s.drawnScope = g_s.drawnEye = g_s.presentsLive = 0;
        return;
    }
    BPVR_LOG_AT(g_s.lines++ < 120 ? LogLevel::Event : LogLevel::Detail,
                "scope render (10 s, Present): %lld Presents aiming; captures at the switch %lld, adopted %lld, dropped (frame skipped) %lld, "
                "dropped (not aiming) %lld; rendered frames without a capture %lld; fallback copies at Present %lld; optic windows drawn from "
                "the scope image %lld, from the eye's pixels %lld (%ux%u, shown %d)",
                g_s.presentsLive, g_s.captures, g_s.adopted, g_s.droppedSkipped, g_s.droppedNotLive, g_s.missed, g_s.fallbackCopies, g_s.drawnScope,
                g_s.drawnEye, g_s.w, g_s.h, g_s.shown);
    g_s.captures = g_s.adopted = g_s.droppedSkipped = g_s.droppedNotLive = g_s.missed = g_s.fallbackCopies = 0;
    g_s.drawnScope = g_s.drawnEye = g_s.presentsLive = 0;
}

} // namespace

void SetImage(ID3D11Texture2D* image)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (image == g_s.image)
        return;
    SafeRelease(g_s.image);
    g_imageId.store(image, std::memory_order_relaxed);
    if (!image)
    {
        ReleaseTexturesLocked();
        SafeRelease(g_s.device);
        return;
    }
    image->AddRef();
    g_s.image = image;
    D3D11_TEXTURE2D_DESC d{};
    image->GetDesc(&d);
    ID3D11Device* dev = nullptr;
    image->GetDevice(&dev);
    const bool sameDevice = dev && dev == g_s.device;
    if (!sameDevice)
    {
        ReleaseTexturesLocked();
        SafeRelease(g_s.device);
        g_s.device = dev; // (GetDevice's reference)
    }
    else if (dev)
        dev->Release();
    if (!g_s.device)
        return;
    if (g_s.tex[0] && g_s.w == d.Width && g_s.h == d.Height && g_s.format == d.Format)
        return; // (the same size / format: the textures and the shown image kept)
    ReleaseTexturesLocked();
    MakeTexturesLocked(d);
}

void NoteLive(int sizePx, uintptr_t output, uintptr_t view, uintptr_t sceneRenderer)
{
    g_liveSize.store(sizePx, std::memory_order_relaxed);
    g_output.store(sizePx > 0 ? output : 0, std::memory_order_relaxed);
    g_view.store(sizePx > 0 ? view : 0, std::memory_order_relaxed);
    g_sr.store(sizePx > 0 ? sceneRenderer : 0, std::memory_order_relaxed);
}

int LiveSize() { return g_liveSize.load(std::memory_order_relaxed); }
uintptr_t Output() { return g_output.load(std::memory_order_relaxed); }
uintptr_t View() { return g_view.load(std::memory_order_relaxed); }
uintptr_t SceneRenderer() { return g_sr.load(std::memory_order_relaxed); }
ID3D11Resource* ImageIdentity() { return g_imageId.load(std::memory_order_relaxed); }

void CaptureAtSwitch(ID3D11DeviceContext* immediate)
{
    if (!immediate)
        return;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_s.image || !g_s.tex[g_s.write])
        return;
    {
        dlss::Guard guard; // (not a game copy: culltrace / readback leave it alone)
        immediate->CopyResource(g_s.tex[g_s.write], g_s.image);
    }
    g_s.captured = true;
    g_s.everCaptured = true;
    ++g_s.captures;
}

void OnPresent(ID3D11DeviceContext* context, const vr::FrameStamp& stamp)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    const vr::ScopeStamp& s = stamp.scope;
    const bool live = stamp.valid && stamp.stereo && s.srLive;
    if (live)
        ++g_s.presentsLive;
    if (!live)
    {
        if (g_s.captured)
            ++g_s.droppedNotLive;
        g_s.captured = false;
        g_s.renderedNoCapture = 0;
        Log10sLocked();
        return;
    }
    bool adopt = false;
    if (g_s.captured)
    {
        if (s.srRendered)
            adopt = true;
        else
            ++g_s.droppedSkipped; // (O3's lists ran on a frame its view was skipped: output-level work -- not this stamp's image)
    }
    else if (s.srRendered)
    {
        ++g_s.missed;
        ++g_s.renderedNoCapture;
        // FALLBACK: no capture at the switch at all this session after 60 rendered frames in a row (prof.cpp's tags not finding O3's
        // lists): O3's image copied here. With the deferred present it may already hold the NEXT frame's render (one frame early; the
        // reprojection uses this stamp's camera) -- logged, so the capture path can be looked at.
        if (!g_s.everCaptured && g_s.renderedNoCapture >= 60 && context && g_s.image && g_s.tex[g_s.write])
        {
            {
                dlss::Guard guard; // (not a game copy: culltrace / readback leave it alone)
                context->CopyResource(g_s.tex[g_s.write], g_s.image);
            }
            ++g_s.fallbackCopies;
            adopt = true;
            static int logged = 0;
            if (logged++ == 0)
                BPVR_LOG("scope render: no capture at the switch in 60 rendered frames -- O3's image is copied at Present instead (it may be one "
                         "frame early; look at prof's 'scope render' lists line)");
        }
    }
    if (adopt)
    {
        g_s.shown = g_s.write;
        g_s.write ^= 1;
        memcpy(g_s.pos, s.srPos, sizeof(g_s.pos));
        memcpy(g_s.axes, s.srAxes, sizeof(g_s.axes));
        g_s.tan = s.srTan;
        g_s.episode = s.srEpisode;
        g_s.index = s.srIndex;
        g_s.renderedNoCapture = 0;
        ++g_s.adopted;
    }
    g_s.captured = false;
    Log10sLocked();
}

bool ForStamp(const vr::FrameStamp& stamp, Shown* out)
{
    const vr::ScopeStamp& s = stamp.scope;
    if (!out || !s.srLive || s.type != 2)
        return false;
    if (settings::VulkanHost())
        return vkscope::ForStamp(stamp, out); // (the SteamVR worker: our hidden window's image -- vkscope.h)
    std::lock_guard<std::mutex> lock(g_mutex);
    // (an image of this aiming episode only, and from its 2nd rendered frame on: the view's first frame after an unskip carries the
    // last episode's TAA history)
    if (g_s.shown < 0 || !g_s.srv[g_s.shown] || g_s.episode != s.srEpisode || g_s.index < 2 || !(g_s.tan > 0.0f))
        return false;
    out->srv = g_s.srv[g_s.shown];
    out->srv->AddRef();
    memcpy(out->pos, g_s.pos, sizeof(out->pos));
    memcpy(out->axes, g_s.axes, sizeof(out->axes));
    out->tan = g_s.tan;
    return true;
}

void NoteDrawn(bool fromScopeImage)
{
    if (settings::VulkanHost())
    {
        vkscope::NoteDrawn(fromScopeImage);
        return;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    if (fromScopeImage)
        ++g_s.drawnScope;
    else
        ++g_s.drawnEye;
}

} // namespace bpvr::scoperender
