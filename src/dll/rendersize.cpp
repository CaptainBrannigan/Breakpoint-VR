#include "rendersize.h"
#include "prof.h" // (SCOPE PASSES, 2026-12-24: the depth target of each bind)

#include "aerconst.h"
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

#include "dlss.h" // (DLSS / DLAA, 2026-12-18: the own-work guard, the game's target binds)

#include <atomic>
#include <cstdint>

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

// VELOCITY G-BUFFER CB2 (2026-12-18; diagnostic C of the AER same-eye motion vectors build, aerconst.cpp; user: "Fix them next",
// after "the hands and gun are a bit shimmery ... like they aren't always there" in AER with motion vectors ignored). The patch
// edits the main view's cb_g_Pass uploads on their way through the mod's upload hooks; it reaches the motion vectors only if
// the G-buffer pass's vertex shaders read such an upload. So, only while AER stereo runs (aerconst::MvDiagActive -- otherwise
// one call per G-buffer bind), read only:
//  - at each bind of the 6-target G-buffer (vrs::IsGBufferTargets, count 6) on either kind of context: the vertex shaders'
//    cb2 bound at that moment (VSGetConstantBuffers(2, 1), released at once) looked up in aerconst's table of the buffers its
//    upload hooks saw (aerconst::PassBufferStatus: the last upload a patched main view / a main view not patched / not a main
//    view / never seen); no VSSetConstantBuffers detour (this bind-time check is enough);
//  - RT5 (the velocity target, expected R16G16_FLOAT = 34): its format logged once a session; its texture kept by address only
//    (compared, never used);
//  - at the game's TAA draw (hudeye.cpp, IsTaaDraw), once per AER start: whether its t14 is RT5's texture;
//  - OnPresent: a 10 s line (event level for 30 lines, then detail; 1000 a session).
// (2026-12-18 review) The bind-time look-up sees cb2 as it is AT the bind: a pass that binds its targets first and then uploads
// and binds its pass constants reads "not main view" there, and the last-writer table can't tell which recording thread's
// upload a deferred list carries. So also, on the recording thread itself: every cb_g_Pass upload made while that thread's
// last target bind was the G-buffer (t_mvGBuffer, cleared by its next bind; aerconst.cpp's upload hook -> OnMvPassUpload),
// by its status. Both figures in the line.
std::atomic<long long> g_mvChecks{0}, g_mvPatched{0}, g_mvNotPatched{0}, g_mvNotMain{0}, g_mvNever{0}, g_mvNoCb{0};
std::atomic<long long> g_mvUpPatched{0}, g_mvUpNotPatched{0}, g_mvUpNotMain{0}; // (uploads while this thread's targets are the G-buffer)
thread_local bool t_mvGBuffer = false; // this thread's last target bind was the 6-target G-buffer (while MvDiagActive)
std::atomic<uintptr_t> g_mvRt5{0};       // RT5's texture at the last G-buffer bind (an address to compare; no reference)
std::atomic<bool> g_mvRt5Logged{false};  // (its format: once a session)
std::atomic<bool> g_mvTaaPending{false}; // the TAA draw's t14 check waits (set at each AER start)
std::atomic<int> g_mvTaaLines{0};

void MvGBufferBind(ID3D11DeviceContext* c, ID3D11RenderTargetView* const* views)
{
    g_mvChecks.fetch_add(1, std::memory_order_relaxed);
    ID3D11Buffer* cb = nullptr;
    c->VSGetConstantBuffers(2, 1, &cb);
    if (!cb)
        g_mvNoCb.fetch_add(1, std::memory_order_relaxed);
    else
    {
        switch (aerconst::PassBufferStatus(cb))
        {
        case 0: g_mvNever.fetch_add(1, std::memory_order_relaxed); break;      // (never seen)
        case 1: g_mvPatched.fetch_add(1, std::memory_order_relaxed); break;    // (main view, patched)
        case 2: g_mvNotPatched.fetch_add(1, std::memory_order_relaxed); break; // (main view, not patched)
        default: g_mvNotMain.fetch_add(1, std::memory_order_relaxed); break;   // (3: not a main-view upload)
        }
        cb->Release();
    }
    if (!views[5])
        return;
    ID3D11Resource* res = nullptr;
    views[5]->GetResource(&res);
    if (!res)
        return;
    g_mvRt5.store(reinterpret_cast<uintptr_t>(res), std::memory_order_relaxed);
    if (!g_mvRt5Logged.exchange(true))
    {
        D3D11_RENDER_TARGET_VIEW_DESC vd{};
        views[5]->GetDesc(&vd);
        D3D11_TEXTURE2D_DESC td{};
        ID3D11Texture2D* tex = nullptr;
        if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex))) && tex)
        {
            tex->GetDesc(&td);
            tex->Release();
        }
        BPVR_LOG("velocity G-buffer: RT5 (the velocity target) is %ux%u, view format %u, texture format %u (expected 34, R16G16_FLOAT)", td.Width,
                 td.Height, static_cast<unsigned>(vd.Format), static_cast<unsigned>(td.Format));
    }
    res->Release();
}

// The once-per-AER-start state and the 10 s line (present thread).
void MvPresent()
{
    static bool wasActive = false;
    const bool active = aerconst::MvDiagActive();
    if (active != wasActive)
    {
        g_mvRt5.store(0, std::memory_order_relaxed); // (learnt again: the G-buffer may have been made again since)
        g_mvTaaPending.store(active, std::memory_order_relaxed);
        wasActive = active;
    }
    static unsigned long long next = 0;
    static int lines = 0;
    const unsigned long long now = GetTickCount64();
    if (!next)
        next = now + 10000;
    if (now < next)
        return;
    next = now + 10000;
    const long long checks = g_mvChecks.exchange(0), patched = g_mvPatched.exchange(0), notPatched = g_mvNotPatched.exchange(0),
                    notMain = g_mvNotMain.exchange(0), never = g_mvNever.exchange(0), noCb = g_mvNoCb.exchange(0);
    const long long upPatched = g_mvUpPatched.exchange(0), upNotPatched = g_mvUpNotPatched.exchange(0), upNotMain = g_mvUpNotMain.exchange(0);
    if ((!checks && !upPatched && !upNotPatched && !upNotMain) || lines >= 1000)
        return;
    ++lines;
    BPVR_LOG_AT(lines <= 30 ? LogLevel::Event : LogLevel::Detail,
                "velocity G-buffer cb2 (10 s): %lld checks at the bind; carried a main-view upload %lld (patched %lld), not main view %lld, never "
                "uploaded through the hooks %lld; nothing bound at cb2 %lld; pass constants uploaded while that thread's targets were the G-buffer: "
                "main view %lld (patched %lld), not main view %lld%s",
                checks, patched + notPatched, patched, notMain, never, noCb, upPatched + upNotPatched, upPatched, upNotMain,
                lines == 1000 ? " -- the last of these lines this session" : "");
}

// DLSS / DLAA (2026-12-18; dlss.cpp): a bind made inside the mod's DLSS / NGX work (dlss::InOwnWork) goes straight to D3D --
// not the game's targets (hudeye / NVG lens cut / VRS keep the game's); while dlss::Wanted(), each game bind is noted
// (dlss::NoteTargets: the render targets this list writes, for its TAA inputs).
void STDMETHODCALLTYPE ImmediateDetour(ID3D11DeviceContext* c, UINT count, ID3D11RenderTargetView* const* views,
                                       ID3D11DepthStencilView* depth)
{
    if (dlss::InOwnWork())
    {
        g_immediateOriginal(c, count, views, depth);
        return;
    }
    if (dlss::Wanted())
        dlss::NoteTargets(c, count, views, 0, nullptr); // (DLSS / DLAA)
    Note(count, views);
    prof::NoteDepth(c, depth); // (SCOPE PASSES: a depth-only bind labelled by its depth target)
    hudeye::OnSetTargets(c, 0, count, views);
    nvgcut::OnSetTargets(c, depth); // (NVG LENS CUT: a new depth target ends the circle's scope)
    vrs::OnSetTargets(c, count, views); // (VARIABLE-RATE SHADING: on for the G-buffer, off after it)
    bool mvGBuffer = false;
    if (vrs::IsGBufferTargets(count, views))
    {
        stereo::OnGBufferPass(); // (RENDER-TIME POSITION PROBE)
        if (count == 6 && aerconst::MvDiagActive())
        {
            MvGBufferBind(c, views); // (VELOCITY G-BUFFER CB2: AER only)
            mvGBuffer = true;
        }
    }
    t_mvGBuffer = mvGBuffer; // (VELOCITY G-BUFFER CB2: this thread's uploads from now to its next bind, OnMvPassUpload)
    g_immediateOriginal(c, count, views, depth);
}

void STDMETHODCALLTYPE DeferredDetour(ID3D11DeviceContext* c, UINT count, ID3D11RenderTargetView* const* views,
                                      ID3D11DepthStencilView* depth)
{
    if (dlss::InOwnWork()) // (DLSS / DLAA: as above)
    {
        g_deferredOriginal(c, count, views, depth);
        return;
    }
    if (dlss::Wanted())
        dlss::NoteTargets(c, count, views, 0, nullptr); // (DLSS / DLAA)
    Note(count, views);
    prof::NoteDepth(c, depth); // (SCOPE PASSES)
    hudeye::OnSetTargets(c, 1, count, views);
    nvgcut::OnSetTargets(c, depth); // (NVG LENS CUT)
    vrs::OnSetTargets(c, count, views); // (VARIABLE-RATE SHADING)
    bool mvGBuffer = false;
    if (vrs::IsGBufferTargets(count, views))
    {
        stereo::OnGBufferPass(); // (RENDER-TIME POSITION PROBE)
        if (count == 6 && aerconst::MvDiagActive())
        {
            MvGBufferBind(c, views); // (VELOCITY G-BUFFER CB2: AER only)
            mvGBuffer = true;
        }
    }
    t_mvGBuffer = mvGBuffer; // (VELOCITY G-BUFFER CB2: as above)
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

bool MvTaaCheckPending()
{
    return g_mvTaaPending.load(std::memory_order_relaxed);
}

void OnMvPassUpload(int status)
{
    if (!t_mvGBuffer)
        return;
    switch (status)
    {
    case aerconst::kPassPatched: g_mvUpPatched.fetch_add(1, std::memory_order_relaxed); break;
    case aerconst::kPassNotPatched: g_mvUpNotPatched.fetch_add(1, std::memory_order_relaxed); break;
    default: g_mvUpNotMain.fetch_add(1, std::memory_order_relaxed); break; // (kPassNotMainView)
    }
}

void OnMvTaaDraw(ID3D11DeviceContext* c)
{
    const uintptr_t rt5 = g_mvRt5.load(std::memory_order_relaxed);
    if (!c || !rt5) // (no G-buffer bind seen since AER started: the next TAA draw)
        return;
    if (!g_mvTaaPending.exchange(false))
        return;
    ID3D11ShaderResourceView* srv = nullptr;
    c->PSGetShaderResources(14, 1, &srv);
    ID3D11Resource* res = nullptr;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    if (srv)
    {
        srv->GetResource(&res);
        srv->GetDesc(&sd);
    }
    if (g_mvTaaLines.fetch_add(1) < 20) // (once per AER start, 20 a session)
    {
        if (!srv)
            BPVR_LOG("velocity G-buffer: at the TAA draw (AER), t14 is empty");
        else
            BPVR_LOG("velocity G-buffer: at the TAA draw (AER), t14 %s (its view format %u; RT5 expected 34, R16G16_FLOAT)",
                     reinterpret_cast<uintptr_t>(res) == rt5 ? "IS the G-buffer's RT5" : "is NOT the G-buffer's RT5", static_cast<unsigned>(sd.Format));
    }
    if (res)
        res->Release();
    if (srv)
        srv->Release();
}

void OnPresent(unsigned backBufferWidth, unsigned backBufferHeight)
{
    MvPresent(); // (VELOCITY G-BUFFER CB2: the AER start, the 10 s line -- before the size log's returns)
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
             "the game's supersampling %.2f, buffer vs window x%.3f wide x%.3f tall (2026-12-23: SteamVR's per-eye size; %s)",
             w, h, backBufferWidth, backBufferHeight, perEyeW, backBufferHeight, game::CurrentSupersampling(),
             settings::gBufScaleX, settings::gBufScaleY, settings::gResolutionNote);
}

} // namespace bpvr::rendersize
