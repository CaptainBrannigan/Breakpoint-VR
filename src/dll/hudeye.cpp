#include "hudeye.h"
#include "culltrace.h"
#include "game.h"
#include "nvgcut.h"
#include "vrs.h"
#include "nvg.h"

#include "log.h"
#include "settings.h"
#include "stereo.h"
#include "vr_runtime.h"
#include "vr_input.h"

#include "../../third_party/minhook/include/MinHook.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <map>
#include <set>
#include <unordered_set>
#include <thread>
#include <tuple>
#include <vector>

// HUD PER EYE (hudeye.h). Live 21:37 (first version, user: in AER "affects the eye views as well as the hud, but the hud is
// centered"): the back buffer gets ONE draw per eye half -- a 6-vertex quad (vs 00000268FE07C3B8, ps 00000268FC16D178) that
// composites the finished frame -- so the HUD is drawn into a texture of its own first and that quad lays scene and HUD
// down together; shifting it moved the whole view. Now:
//  - the UI TARGET is found from the composite: of the textures its pixel shader reads (t0..t7), the one that was a
//    render target for the most draws that frame (at least 4, not only full-screen passes) -- logged with the table;
//  - only draws into the UI target are moved (viewport + scissor), never the back buffer. A UI-target viewport of half
//    its width is that half's eye; a full-width one takes the frame's eye (alternating eye) and is left alone with two
//    views (one UI target can't tell the eyes apart there).
// The dump (bpvr_hud_draws.txt) lists every draw of one frame with its target, plus the composite's textures.

namespace bpvr::hudeye {
namespace {

using VSSetShaderFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11VertexShader*, ID3D11ClassInstance* const*, UINT);
using PSSetShaderFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11PixelShader*, ID3D11ClassInstance* const*, UINT);
using PSSetSrvFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11ShaderResourceView* const*);
using DrawIndexedFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, INT);
using DrawFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT);
using DrawIndexedInstancedFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT);
using DrawInstancedFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, UINT);
// (2026-12-11, GLASS HUNT: AnvilNext draws most of the world GPU-driven -- the indirect draws, optional hooks.)
using DrawIndexedInstancedIndirectFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Buffer*, UINT);
using DrawInstancedIndirectFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Buffer*, UINT);
struct IndirectOriginals
{
    DrawIndexedInstancedIndirectFn dii = nullptr;
    DrawInstancedIndirectFn di = nullptr;
};
IndirectOriginals g_origIndirect[2];
using RSSetViewportsFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, const D3D11_VIEWPORT*);
using RSSetScissorRectsFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, const D3D11_RECT*);
using ClearStateFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*);
using FinishCommandListFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, BOOL, ID3D11CommandList**);
using ExecuteCommandListFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11CommandList*, BOOL);
using OMSetRTsAndUAVsFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*, UINT,
                                                  UINT, ID3D11UnorderedAccessView* const*, const UINT*);

// One set of originals per kind of context code (immediate, deferred).
struct Originals
{
    VSSetShaderFn vs = nullptr;
    PSSetShaderFn ps = nullptr;
    PSSetSrvFn psSrv = nullptr;
    DrawIndexedFn drawIndexed = nullptr;
    DrawFn draw = nullptr;
    DrawIndexedInstancedFn drawIndexedInstanced = nullptr;
    DrawInstancedFn drawInstanced = nullptr;
    RSSetViewportsFn viewports = nullptr;
    RSSetScissorRectsFn scissors = nullptr;
    ClearStateFn clearState = nullptr;
    FinishCommandListFn finish = nullptr;
    ExecuteCommandListFn execute = nullptr;
    OMSetRTsAndUAVsFn rtsUavs = nullptr;
};
Originals g_orig[2];
constexpr int kHooks = 13;

constexpr int kSrvs = 8;

// Per context: what is bound (only what the rule needs).
struct Ctx
{
    std::atomic<ID3D11DeviceContext*> key{nullptr};
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11Resource* rtRes = nullptr; // compared by pointer only (no reference held)
    // (rtRes1, the second render target, REMOVED 2026-12-15, review HE-3: written on every bind, never read)
    bool rtLayer = false; // (RETICLE LAYER: a bound render target is the layer -- checked on the view itself, not the cache)
    bool onBack = false;
    unsigned rtW = 0, rtH = 0, rtFmt = 0;
    UINT nvp = 0;
    D3D11_VIEWPORT vp[2] = {};
    UINT nsc = 0;
    D3D11_RECT sc[2] = {};
    void* vs = nullptr;
    void* ps = nullptr;
    ID3D11ShaderResourceView* srv[kSrvs] = {};
    int applied = 0; // 0 the game's viewport, 1 / 2 shifted for the left / right eye
    float appliedDx = 0.0f, appliedDy = 0.0f;
};
constexpr int kCtxSlots = 96;
Ctx g_ctx[kCtxSlots];

// This frame's shift, from Present: per eye, as a fraction of the eye's width / height (+ = right / down).
std::atomic<bool> g_on{false};
std::atomic<float> g_fracX[2] = {}, g_fracY{0.0f};
std::atomic<int> g_aerEye{-1}; // alternating eye: the eye the frame being drawn renders (-1: two views, each half its eye)
std::atomic<ID3D11Resource*> g_back{nullptr};
std::atomic<unsigned> g_backW{0}, g_backH{0};
// The textures the HUD is drawn into: the finished scene image, a pair the game swaps every frame (both found from the
// back-buffer composite). The scene itself lands there as a non-indexed full-screen draw; the HUD draws are all indexed.
std::atomic<ID3D11Resource*> g_uiTarget{nullptr}, g_uiTarget2{nullptr};
std::atomic<bool> g_hudInGame{false};
bool g_ready = false; // every hook in place (else the shift never turns on)

// RTV -> its resource, size, format (a few recent ones; a view is created once and bound many times)
struct RtvInfo
{
    std::atomic<ID3D11RenderTargetView*> rtv{nullptr};
    ID3D11Resource* res = nullptr;
    unsigned w = 0, h = 0, fmt = 0;
};
constexpr int kRtvSlots = 128;
RtvInfo g_rtvs[kRtvSlots];
std::atomic<unsigned> g_rtvNext{0};

// DUMP
struct Rec
{
    unsigned seq;
    int slot;
    char kind; // 'I' DrawIndexed, 'D' Draw, 'i' DrawIndexedInstanced, 'd' DrawInstanced
    unsigned a0, a1, a2;
    float x, y, w, h;
    void* vs;
    void* ps;
    ID3D11Resource* rtRes;
    unsigned rtW, rtH, rtFmt;
    bool onBack;
    int shifted; // 0 no, 1 / 2 eye
    int nsc;
    ID3D11Resource* srvRes[kSrvs]; // back-buffer draws only (the composite's textures)
    unsigned srvW[kSrvs], srvH[kSrvs], srvFmt[kSrvs];
};
constexpr unsigned kRecMax = 20000;
std::vector<Rec> g_rec(kRecMax);
std::atomic<unsigned> g_recCount{0};
std::atomic<bool> g_dumping{false};
std::atomic<unsigned> g_seq{0};

// Counters for the 5 s log.
std::atomic<long long> g_shifted{0}, g_skippedFull{0}, g_uiDraws{0}, g_uiNoEye{0};

Ctx& Get(ID3D11DeviceContext* c)
{
    for (int i = 0; i < kCtxSlots; ++i)
        if (g_ctx[i].key.load(std::memory_order_relaxed) == c)
            return g_ctx[i];
    for (int i = 0; i < kCtxSlots; ++i)
    {
        ID3D11DeviceContext* expected = nullptr;
        if (g_ctx[i].key.compare_exchange_strong(expected, c))
            return g_ctx[i];
        if (expected == c)
            return g_ctx[i];
    }
    static Ctx overflow; // more contexts than slots: shared; its target is never trusted
    overflow.rtRes = nullptr;
    return overflow;
}

int SlotOf(const Ctx& s)
{
    const ptrdiff_t i = &s - g_ctx;
    return i >= 0 && i < kCtxSlots ? static_cast<int>(i) : -1;
}

void TexInfo(ID3D11Resource* res, unsigned* w, unsigned* h, unsigned* fmt)
{
    *w = *h = *fmt = 0;
    ID3D11Texture2D* tex = nullptr;
    if (res && SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex))) && tex)
    {
        D3D11_TEXTURE2D_DESC d{};
        tex->GetDesc(&d);
        *w = d.Width;
        *h = d.Height;
        *fmt = d.Format;
        tex->Release();
    }
}

void Classify(Ctx& s, ID3D11RenderTargetView* v)
{
    s.rtRes = nullptr;
    s.rtW = s.rtH = s.rtFmt = 0;
    if (!v)
        return;
    for (int i = 0; i < kRtvSlots; ++i)
        if (g_rtvs[i].rtv.load(std::memory_order_acquire) == v)
        {
            s.rtRes = g_rtvs[i].res;
            s.rtW = g_rtvs[i].w;
            s.rtH = g_rtvs[i].h;
            s.rtFmt = g_rtvs[i].fmt;
            return;
        }
    ID3D11Resource* res = nullptr;
    v->GetResource(&res);
    if (!res)
        return;
    s.rtRes = res;
    TexInfo(res, &s.rtW, &s.rtH, &s.rtFmt);
    res->Release();
    RtvInfo& r = g_rtvs[g_rtvNext.fetch_add(1, std::memory_order_relaxed) % kRtvSlots];
    r.rtv.store(nullptr, std::memory_order_relaxed);
    r.res = s.rtRes;
    r.w = s.rtW;
    r.h = s.rtH;
    r.fmt = s.rtFmt;
    r.rtv.store(v, std::memory_order_release);
}

// RTV CACHE FLUSH (2026-12-15, review HE-3): the cache is keyed by the view's address only, and the game re-creates its
// whole render-target set at every flat <-> stereo size change -- a new view at an old address would hand back the old
// texture and size until the ring evicted it (a misclassified HUD draw). Present calls this when stereo / AER flips.
void FlushRtvCache()
{
    for (RtvInfo& r : g_rtvs)
        r.rtv.store(nullptr, std::memory_order_release);
}

namespace reticlelayer {
bool IsLayer(ID3D11Resource* r);
extern std::atomic<ID3D11Resource*> g_layer;
extern std::atomic<unsigned long long> g_lastComposite;
} // namespace reticlelayer

void Bind(Ctx& s, unsigned count, ID3D11RenderTargetView* const* views)
{
    if (count == D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL)
        return;
    s.rtv = count && views ? views[0] : nullptr;
    s.rtLayer = false;
    // (2026-12-15, review HE-3) The per-view layer check (GetResource + Release on every bound view, thousands of interlocked
    // pairs a frame on the shared G-buffer targets) only while a layer was composited in the last 3 s: IsLayer is false for
    // every slot otherwise (each slot's tick <= the last composite's), so skipping it changes nothing.
    if (reticlelayer::g_layer.load(std::memory_order_relaxed) && views &&
        GetTickCount64() - reticlelayer::g_lastComposite.load(std::memory_order_relaxed) < 3000)
        for (unsigned i = 0; i < count && i < 8; ++i)
            if (views[i])
            {
                ID3D11Resource* r = nullptr;
                views[i]->GetResource(&r);
                if (r)
                    r->Release();
                if (reticlelayer::IsLayer(r))
                    s.rtLayer = true;
            }
    Classify(s, s.rtv);
}

void Reset(Ctx& s)
{
    s.rtv = nullptr;
    s.rtRes = nullptr;
    s.rtLayer = false;
    s.onBack = false;
    s.rtW = s.rtH = s.rtFmt = 0;
    s.nvp = s.nsc = 0;
    s.vs = s.ps = nullptr;
    memset(s.srv, 0, sizeof(s.srv));
    s.applied = 0;
}

// A draw into the UI target: which eye's shift (0 / 1), or -1 for none.
int UiEye(const Ctx& s)
{
    if (s.nvp != 1 || !s.rtW || !s.rtH)
        return -1;
    const D3D11_VIEWPORT& v = s.vp[0];
    const float w = static_cast<float>(s.rtW), h = static_cast<float>(s.rtH);
    const int aer = g_aerEye.load(std::memory_order_relaxed);
    if (std::fabs(v.Height - h) > 4.0f || std::fabs(v.TopLeftY) > 2.0f)
        return -1;
    if (std::fabs(v.Width - w * 0.5f) < 2.0f)
    {
        const int half = std::fabs(v.TopLeftX) < 2.0f ? 0 : std::fabs(v.TopLeftX - w * 0.5f) < 2.0f ? 1 : -1;
        if (half < 0)
            return -1;
        return aer >= 0 ? (half == 0 ? aer : -1) : half;
    }
    if (std::fabs(v.Width - w) < 2.0f && std::fabs(v.TopLeftX) < 2.0f)
        return aer; // one eye a frame: the frame's; two views: -1
    return -1;
}

void Restore(ID3D11DeviceContext* c, Ctx& s, const Originals& o)
{
    if (s.nvp)
        o.viewports(c, s.nvp < 2 ? s.nvp : 2, s.vp);
    if (s.nsc)
        o.scissors(c, s.nsc < 2 ? s.nsc : 2, s.sc);
    s.applied = 0;
}

// RETICLE LAYER (2026-12-13; reticle hunt 13:41: the reticle vanished with draw #0 -- the full-screen Draw(6) that lays a
// 3840x4320 RGBA8 layer over the final image while aiming; that layer, read back, holds the reticle (a circle, four ticks,
// a dotted drop line, orange) in its colour with alpha 0). No draw writes the layer in the aiming frames recorded: it is
// rendered when ADS starts / the mode changes and reused. The layer = t0 of an aiming-time Draw(6) into the UI target
// whose t0 is a full-size RGBA8 texture; from then on a draw INTO it (its target) passes its pixel slot 32 view -- the reticle's
// material texture -- to the reticle reader (game.cpp ReticleDrawn).
namespace reticlelayer {
// (2026-12-13) The layers the game composites over the image while aiming: up to 4, each with the time of its last
// composite. A layer counts only while it was composited in the last 3 s -- the game frees and reuses these textures
// (a freed one's address came back as a buffer, 14:14), and other things can be drawn into a texture at an old layer's
// address; a stale slot is the first to be replaced.
std::atomic<ID3D11Resource*> g_layers[4] = {};
std::atomic<unsigned long long> g_layerTick[4] = {};
std::atomic<ID3D11Resource*> g_layer{nullptr};      // (any layer known yet: the draw / bind checks' gate)
std::atomic<unsigned long long> g_lastComposite{0}; // (GetTickCount64 of the last composite of a layer: the game's ADS reticle on)
int SlotOf(ID3D11Resource* r)
{
    if (r)
        for (int k = 0; k < 4; ++k)
            if (g_layers[k].load(std::memory_order_relaxed) == r)
                return k;
    return -1;
}
bool IsLayer(ID3D11Resource* r)
{
    const int k = SlotOf(r);
    return k >= 0 && GetTickCount64() - g_layerTick[k].load(std::memory_order_relaxed) < 3000;
}

void NoteComposite(Ctx& s, char kind, unsigned count)
{
    if (kind != 'D' || count != 6 || !s.srv[0])
        return;
    ID3D11Resource* r = nullptr;
    s.srv[0]->GetResource(&r);
    if (!r)
        return;
    const unsigned long long now = GetTickCount64();
    const int known = SlotOf(r);
    if (known >= 0)
    {
        g_layerTick[known].store(now, std::memory_order_relaxed);
        g_lastComposite.store(now, std::memory_order_relaxed);
        r->Release();
        return;
    }
    // a new one: only while LT is held -- a full-size RGBA8 texture laid over the final image
    vrinput::PadState pad;
    ID3D11Texture2D* t = nullptr;
    if (vrinput::GetPad(&pad) && pad.leftTrigger > 100 && SUCCEEDED(r->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))) && t)
    {
        D3D11_TEXTURE2D_DESC d{};
        t->GetDesc(&d);
        if (d.Width == s.rtW && d.Height == s.rtH &&
            (d.Format == DXGI_FORMAT_R8G8B8A8_UNORM || d.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS || d.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB))
        {
            int slot = 0; // a free slot, else the one composited longest ago
            unsigned long long oldest = ~0ull;
            for (int k = 0; k < 4; ++k)
            {
                const unsigned long long tk = g_layers[k].load(std::memory_order_relaxed) ? g_layerTick[k].load(std::memory_order_relaxed) : 0;
                if (tk < oldest)
                {
                    oldest = tk;
                    slot = k;
                }
            }
            g_layers[slot].store(r, std::memory_order_relaxed);
            g_layerTick[slot].store(now, std::memory_order_relaxed);
            g_layer.store(r);
            g_lastComposite.store(now, std::memory_order_relaxed);
            static std::atomic<int> logs{0};
            if (logs.fetch_add(1) < 12)
                BPVR_LOG("reticle layer %d: %p (%ux%u f%d) -- composited over the image while aiming", slot, reinterpret_cast<void*>(r), d.Width, d.Height,
                         static_cast<int>(d.Format));
        }
    }
    if (t)
        t->Release();
    r->Release();
}

void OnDraw(ID3D11DeviceContext* c, Ctx& s, char kind, unsigned count)
{
    (void)kind;
    (void)count;
    if (!g_layer.load(std::memory_order_relaxed) || !s.rtLayer)
        return;
    // (2026-12-13, user: "remove the layer logger" -- its texture copies / DDS writes hitched the game on each new
    // reticle) only the reticle's view: pixel slot 32 (its material's texture), passed on when it changes on this thread
    ID3D11ShaderResourceView* v = nullptr;
    c->PSGetShaderResources(32, 1, &v);
    if (!v)
        return;
    static thread_local ID3D11ShaderResourceView* last = nullptr;
    if (v != last)
    {
        last = v;
        bpvr::game::ReticleDrawn(reinterpret_cast<uintptr_t>(v));
    }
    v->Release();
}
} // namespace reticlelayer

// RETICLE CHECKSUM (2026-12-13): a reticle texture's identity across sessions (addresses change every launch) = an FNV-1a
// hash of its top mip's pixels. Requested by the reader (game.cpp) per view; done at Present: one staging copy, read 2
// frames later (128x128 -- no stall worth the name), one at a time.
namespace reticlehash {
// (2026-12-13: several at once -- the reticle registry hashes every reticle-shaped texture the game makes; results can be
// dropped again (Forget) so a later view at the same address is hashed afresh; an all-zero texture hashes to kEmpty: not
// filled yet.)
constexpr uint64_t kEmpty = 1;
constexpr int kFlights = 8;
struct Flight
{
    ID3D11Texture2D* staging = nullptr;
    uintptr_t view = 0;
    int wait = 0;
    unsigned rows = 0, rowBytes = 0;
};
std::mutex g_m;
std::vector<uintptr_t> g_queue;
std::map<uintptr_t, uint64_t> g_done;
Flight g_flights[kFlights];
// HASH WORKER (2026-12-15, review RH-1: a blocking Map two Presents after the copy could wait on the GPU, and the byte-wise
// FNV over up to 1-4 MB ran on the game thread). The Map is DO_NOT_WAIT now (retried at the next Presents, blocking only
// after 30 of them), the mapped rows are copied out and hashed on a worker thread -- the same FNV-1a over the same bytes in
// the same order, so the checksums (reticle identities across sessions) are unchanged. (under g_m)
struct HashJob
{
    uintptr_t view = 0;
    std::vector<uint8_t> bytes; // the top mip's rows, packed
};
std::deque<HashJob> g_jobs;
std::set<uintptr_t> g_hashing; // views copied out, waiting for / in the worker
std::condition_variable g_jobCv;
constexpr int kMapRetries = 30; // Presents a still-drawing copy is retried without waiting

void HashWorker()
{
    for (;;)
    {
        HashJob job;
        {
            std::unique_lock<std::mutex> lock(g_m);
            g_jobCv.wait(lock, [] { return !g_jobs.empty(); });
            job = std::move(g_jobs.front());
            g_jobs.pop_front();
        }
        uint64_t h = 1469598103934665603ull;
        bool any = false;
        for (const uint8_t b : job.bytes)
        {
            h = (h ^ b) * 1099511628211ull;
            any = any || b;
        }
        std::lock_guard<std::mutex> lock(g_m);
        g_done[job.view] = !any ? kEmpty : (h <= kEmpty ? kEmpty + 1 : h);
        g_hashing.erase(job.view);
    }
}

void Request(uintptr_t view)
{
    std::lock_guard<std::mutex> lock(g_m);
    if (g_done.count(view) || g_hashing.count(view) || std::find(g_queue.begin(), g_queue.end(), view) != g_queue.end() || g_queue.size() >= 512)
        return;
    for (const Flight& f : g_flights)
        if (f.view == view)
            return;
    g_queue.push_back(view);
}
uint64_t Get(uintptr_t view)
{
    std::lock_guard<std::mutex> lock(g_m);
    const auto it = g_done.find(view);
    return it == g_done.end() ? 0 : it->second;
}
void Forget(uintptr_t view)
{
    std::lock_guard<std::mutex> lock(g_m);
    g_done.erase(view);
}

unsigned BytesPerPixel(DXGI_FORMAT f)
{
    switch (f)
    {
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return 4;
    default:
        return 0;
    }
}

void Frame(ID3D11Resource* backBuffer)
{
    if (!backBuffer)
        return;
    {
        std::lock_guard<std::mutex> lock(g_m);
        bool busy = !g_queue.empty();
        for (const Flight& f : g_flights)
            busy = busy || f.staging;
        if (!busy)
            return;
    }
    ID3D11Device* dev = nullptr;
    backBuffer->GetDevice(&dev);
    if (!dev)
        return;
    ID3D11DeviceContext* imm = nullptr;
    dev->GetImmediateContext(&imm);
    if (!imm)
    {
        dev->Release();
        return;
    }
    static std::once_flag workerOnce;
    std::call_once(workerOnce, [] { std::thread(HashWorker).detach(); });
    for (Flight& f : g_flights)
    {
        // a copy made two frames ago: read it (without waiting for the GPU while it may still be drawing), hash it on the worker
        if (f.staging && ++f.wait >= 2)
        {
            D3D11_MAPPED_SUBRESOURCE m{};
            const HRESULT hr = imm->Map(f.staging, 0, D3D11_MAP_READ, f.wait < 2 + kMapRetries ? D3D11_MAP_FLAG_DO_NOT_WAIT : 0, &m);
            if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
                continue; // (the next Present tries again)
            const bool ok = SUCCEEDED(hr) && m.pData;
            HashJob job;
            job.view = f.view;
            if (ok)
            {
                job.bytes.resize(static_cast<size_t>(f.rows) * f.rowBytes);
                for (unsigned y = 0; y < f.rows; ++y)
                    memcpy(job.bytes.data() + static_cast<size_t>(y) * f.rowBytes, static_cast<const uint8_t*>(m.pData) + static_cast<size_t>(y) * m.RowPitch,
                           f.rowBytes);
                imm->Unmap(f.staging, 0);
            }
            {
                std::lock_guard<std::mutex> lock(g_m);
                if (ok)
                {
                    g_hashing.insert(f.view);
                    g_jobs.push_back(std::move(job));
                }
                else
                    g_done[f.view] = kEmpty;
            }
            if (ok)
                g_jobCv.notify_one();
            f.staging->Release();
            f.staging = nullptr;
            f.view = 0;
        }
        if (f.staging)
            continue;
        // a free flight: the next view asked for
        uintptr_t view = 0;
        {
            std::lock_guard<std::mutex> lock(g_m);
            if (!g_queue.empty())
            {
                view = g_queue.front();
                g_queue.erase(g_queue.begin());
            }
        }
        if (!view)
            continue;
        bool started = false;
        ID3D11Resource* res = nullptr;
        reinterpret_cast<ID3D11ShaderResourceView*>(view)->GetResource(&res);
        ID3D11Texture2D* t = nullptr;
        if (res && SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))) && t)
        {
            D3D11_TEXTURE2D_DESC d{};
            t->GetDesc(&d);
            const unsigned bpp = BytesPerPixel(d.Format);
            if (bpp && d.Width <= 1024 && d.Height <= 1024 && d.SampleDesc.Count == 1)
            {
                D3D11_TEXTURE2D_DESC sd = d;
                sd.MipLevels = 1;
                sd.ArraySize = 1;
                sd.Usage = D3D11_USAGE_STAGING;
                sd.BindFlags = 0;
                sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                sd.MiscFlags = 0;
                if (SUCCEEDED(dev->CreateTexture2D(&sd, nullptr, &f.staging)) && f.staging)
                {
                    imm->CopySubresourceRegion(f.staging, 0, 0, 0, 0, t, 0, nullptr);
                    f.view = view;
                    f.rows = d.Height;
                    f.rowBytes = d.Width * bpp;
                    f.wait = 0;
                    started = true;
                }
            }
            t->Release();
        }
        if (res)
            res->Release();
        if (!started)
        {
            std::lock_guard<std::mutex> lock(g_m);
            g_done[view] = kEmpty; // (not a texture this can read: answered as empty so the asker can let it go)
        }
    }
    imm->Release();
    dev->Release();
}
} // namespace reticlehash


// Before every draw: the game's viewport, or the shifted one for a HUD draw.
// CONVERSATION BACKDROP (2026-12-13; dump 10:07:36): during the NPC conversation (menu page 0x17) one extra pixel shader
// draws four full-screen Draw(6) passes into the final image (the UI target, right before it goes to the back buffer),
// once per eye; in gameplay it never draws there. User: the blur "doesn't follow head rotation ... There is just a strip
// that isn't blurred", with "visible boxes". The full-screen passes drawn into the UI target outside conversations are
// learnt (the baseline); during one, a full-screen pass with a shader not in the baseline is skipped while
// settings::kConversationBackdrop is off.
std::atomic<bool> g_convUp{false};
std::mutex g_convMutex;
std::set<void*> g_convBase;
std::atomic<long long> g_convSkipped{0};
void* g_convLogged = nullptr;
// CUTSCENES (2026-12-14, user: a cutscene at a new character's start "loaded that blurred thing we disabled previously").
// "Not in the baseline" can't decide in a cutscene: one can play before any gameplay (nothing learnt yet -- the scene's own
// final passes would be skipped), and a cutscene has passes of its own (fades). So the backdrop is also known by its
// shader's bytecode id (nvg::ShaderId), learnt in any conversation -- whichever profile it runs in -- once the baseline has
// 10 s of gameplay behind it, and kept in bpvr_backdrop.txt next to the DLL. In a cutscene only a known id is skipped (any
// profile: the cutscene itself puts Third Person in force); other passes new to the baseline are logged, not touched.
std::atomic<bool> g_convPage{false};      // the conversation page itself is up (g_convUp: or a cutscene)
std::atomic<int> g_convPlayFrames{0};     // frames of gameplay the baseline was learnt over
std::set<unsigned long long> g_backdropIds;
std::set<void*> g_sceneLogged;
// BACKDROP FILE OFF THE RENDER THREADS (2026-12-15, review: the load / save opened bpvr_backdrop.txt -- ~80 ms per open on
// this machine -- on a recording thread while holding g_convMutex, which every Draw(6) into the UI target takes). The file
// is read by a worker at Install and merged in; each save is a worker that writes the set as it is when it runs.
std::mutex g_backdropFileMutex; // (taken before g_convMutex, never inside it)
void LoadBackdropIdsAsync()
{
    std::thread([] {
        std::set<unsigned long long> ids;
        {
            std::lock_guard<std::mutex> fileLock(g_backdropFileMutex);
            FILE* f = nullptr;
            if (fopen_s(&f, (bpvr::ModuleFolder() + "bpvr_backdrop.txt").c_str(), "r") || !f)
                return;
            unsigned long long id = 0;
            while (fscanf_s(f, "%llx", &id) == 1)
                if (id)
                    ids.insert(id);
            fclose(f);
        }
        size_t n = 0;
        {
            std::lock_guard<std::mutex> lock(g_convMutex);
            g_backdropIds.insert(ids.begin(), ids.end());
            n = g_backdropIds.size();
        }
        BPVR_LOG("conversation backdrop: %zu shader id(s) known from bpvr_backdrop.txt", n);
    }).detach();
}
void SaveBackdropIdsAsync() // (any thread; not with g_convMutex needed -- the worker takes it)
{
    std::thread([] {
        std::lock_guard<std::mutex> fileLock(g_backdropFileMutex);
        std::set<unsigned long long> ids;
        {
            std::lock_guard<std::mutex> lock(g_convMutex);
            ids = g_backdropIds;
        }
        FILE* f = nullptr;
        if (fopen_s(&f, (bpvr::ModuleFolder() + "bpvr_backdrop.txt").c_str(), "w") || !f)
            return;
        for (unsigned long long id : ids)
            fprintf(f, "%016llX\n", id);
        fclose(f);
    }).detach();
}
// TWO SIGHTINGS (2026-12-15, review HE-4: one sighting in one conversation saved an id for good -- then skipped in every
// cutscene of every later session, with no reset). A candidate is learnt only once it was seen in 2 separate conversations
// (g_convIndex counts the conversation pages); an id later drawn in normal gameplay is dropped again (the backdrop never
// draws there); the dashboard's "Forget the learnt backdrop passes" clears them all. (under g_convMutex)
std::atomic<int> g_convIndex{0};
std::map<unsigned long long, std::pair<int, int>> g_backdropSeen; // id -> (the last conversation it was seen in, conversations)
std::set<void*> g_playChecked;                                     // gameplay shaders already checked against the learnt ids
bool SkipConversationBackdrop(Ctx& s, char what, unsigned count)
{
    if (what != 'D' || count != 6 || !s.ps || !s.rtRes)
        return false;
    ID3D11Resource* ui = g_uiTarget.load(std::memory_order_relaxed);
    ID3D11Resource* ui2 = g_uiTarget2.load(std::memory_order_relaxed);
    if (s.rtRes != ui && s.rtRes != ui2)
        return false;
    std::unique_lock<std::mutex> lock(g_convMutex);
    if (!g_convUp.load(std::memory_order_relaxed))
    {
        if (g_convBase.size() < 64)
            g_convBase.insert(s.ps);
        // (TWO SIGHTINGS) a learnt id drawn in gameplay isn't the backdrop: dropped (each gameplay shader checked once)
        if (!g_backdropIds.empty() && g_playChecked.size() < 256 && g_playChecked.insert(s.ps).second)
        {
            const unsigned long long id = bpvr::nvg::ShaderId(s.ps);
            g_backdropSeen.erase(id);
            if (id && g_backdropIds.erase(id))
            {
                const size_t left = g_backdropIds.size();
                lock.unlock();
                SaveBackdropIdsAsync();
                BPVR_LOG("conversation backdrop: shader id %016llX drawn in gameplay -- not the backdrop: forgotten (%zu known)", id, left);
            }
        }
        return false;
    }
    if (nvg::LightingVariant(static_cast<ID3D11PixelShader*>(s.ps)) >= 0) // (never the lighting)
        return false;
    const bool page = g_convPage.load(std::memory_order_relaxed), cut = bpvr::game::CutsceneOn();
    const bool inBase = g_convBase.count(s.ps) != 0;
    const unsigned long long id = bpvr::nvg::ShaderId(s.ps);
    bool known = id && g_backdropIds.count(id);
    // Learnt by watching, skipped or not: in a conversation, a pass the baseline (10 s of gameplay or more) never saw --
    // (2026-12-15, TWO SIGHTINGS) in 2 separate conversations before it is saved.
    if (page && !inBase && !known && id && g_convPlayFrames.load(std::memory_order_relaxed) >= 600)
    {
        const int conv = g_convIndex.load(std::memory_order_relaxed);
        auto it = g_backdropSeen.find(id);
        if (it == g_backdropSeen.end() && g_backdropSeen.size() < 64)
            it = g_backdropSeen.emplace(id, std::make_pair(-1, 0)).first;
        if (it != g_backdropSeen.end() && it->second.first != conv)
        {
            it->second.first = conv;
            if (++it->second.second >= 2)
            {
                g_backdropIds.insert(id);
                g_backdropSeen.erase(it);
                known = true;
                SaveBackdropIdsAsync(); // (the worker waits for g_convMutex: it writes the set with this id)
                BPVR_LOG("conversation backdrop: shader id %016llX learnt (pixel shader %p, seen in 2 conversations; saved in bpvr_backdrop.txt, %zu known)",
                         id, s.ps, g_backdropIds.size());
            }
            else
                BPVR_LOG("conversation backdrop: shader id %016llX new in this conversation (pixel shader %p) -- learnt if it is seen in another one", id,
                         s.ps);
        }
    }
    if (!page && cut && !inBase && g_sceneLogged.size() < 40 && g_sceneLogged.insert(s.ps).second)
        BPVR_LOG("cutscene: full-screen pass into the final image with pixel shader %p, id %016llX -- %s", s.ps, id,
                 known ? "the known conversation backdrop" : "not a known backdrop: left alone");
    if (settings::kConversationBackdrop)
        return false;
    // A conversation (whatever the profile: Third Person is in force there): a pass new to the baseline or a known backdrop.
    // A cutscene: whatever the profile, a known backdrop only.
    // (2026-12-14, review: without a learnt baseline every pass is "new", so the not-in-baseline rule waits for 10 s of gameplay.)
    const bool skip = page ? (known || (!inBase && g_convPlayFrames.load(std::memory_order_relaxed) >= 600)) : (cut && known); // (a conversation whatever the profile)
    if (!skip)
        return false;
    g_convSkipped.fetch_add(1, std::memory_order_relaxed);
    if (g_convLogged != s.ps)
    {
        g_convLogged = s.ps;
        BPVR_LOG("conversation backdrop: full-screen pass with pixel shader %p (id %016llX) skipped (%s; %zu in the baseline)", s.ps, id,
                 page ? "conversation" : "cutscene", g_convBase.size());
    }
    return true;
}

void BeforeDraw(ID3D11DeviceContext* c, int kind, char what, unsigned a0, unsigned a1, unsigned a2)
{
    const bool on = g_on.load(std::memory_order_relaxed);
    const bool dumping = g_dumping.load(std::memory_order_relaxed);
    if (!on && !dumping)
        return;
    Ctx& s = Get(c);
    ID3D11Resource* ui = g_uiTarget.load(std::memory_order_relaxed);
    ID3D11Resource* ui2 = g_uiTarget2.load(std::memory_order_relaxed);
    const bool onUi = s.rtRes && (s.rtRes == ui || s.rtRes == ui2);
    if (!onUi && !dumping && s.applied == 0)
        return;
    int eye = -1;
    if (on && onUi)
    {
        g_uiDraws.fetch_add(1, std::memory_order_relaxed);
        eye = UiEye(s);
        if (eye < 0)
            g_uiNoEye.fetch_add(1, std::memory_order_relaxed);
        // Only indexed draws are HUD: a non-indexed one is the scene laid into the same texture (moving it moves the eye view).
        const bool full = what == 'D' || what == 'd';
        if (eye >= 0 && full)
        {
            g_skippedFull.fetch_add(1, std::memory_order_relaxed);
            eye = -1;
        }
    }
    const Originals& o = g_orig[kind];
    if (eye >= 0)
    {
        const float dx = g_fracX[eye].load(std::memory_order_relaxed) * s.vp[0].Width;
        const float dy = g_fracY.load(std::memory_order_relaxed) * s.vp[0].Height;
        if (s.applied != eye + 1 || s.appliedDx != dx || s.appliedDy != dy)
        {
            D3D11_VIEWPORT v = s.vp[0];
            v.TopLeftX += dx;
            v.TopLeftY += dy;
            o.viewports(c, 1, &v);
            if (s.nsc)
            {
                D3D11_RECT r[2];
                for (UINT k = 0; k < s.nsc && k < 2; ++k)
                {
                    r[k] = s.sc[k];
                    r[k].left += static_cast<LONG>(std::lround(dx));
                    r[k].right += static_cast<LONG>(std::lround(dx));
                    r[k].top += static_cast<LONG>(std::lround(dy));
                    r[k].bottom += static_cast<LONG>(std::lround(dy));
                }
                o.scissors(c, s.nsc < 2 ? s.nsc : 2, r);
            }
            s.applied = eye + 1;
            s.appliedDx = dx;
            s.appliedDy = dy;
        }
        g_shifted.fetch_add(1, std::memory_order_relaxed);
    }
    else if (s.applied)
        Restore(c, s, o);
    if (dumping)
    {
        const unsigned i = g_recCount.fetch_add(1, std::memory_order_relaxed);
        if (i < kRecMax)
        {
            Rec& r = g_rec[i];
            r.seq = g_seq.fetch_add(1, std::memory_order_relaxed);
            r.slot = SlotOf(s);
            r.kind = what;
            r.a0 = a0;
            r.a1 = a1;
            r.a2 = a2;
            r.x = s.nvp ? s.vp[0].TopLeftX : -1.0f;
            r.y = s.nvp ? s.vp[0].TopLeftY : -1.0f;
            r.w = s.nvp ? s.vp[0].Width : -1.0f;
            r.h = s.nvp ? s.vp[0].Height : -1.0f;
            r.vs = s.vs;
            r.ps = s.ps;
            r.rtRes = s.rtRes;
            r.rtW = s.rtW;
            r.rtH = s.rtH;
            r.rtFmt = s.rtFmt;
            ID3D11Resource* back = g_back.load(std::memory_order_relaxed);
            r.onBack = back && s.rtRes == back;
            r.shifted = eye + 1;
            r.nsc = static_cast<int>(s.nsc);
            for (int k = 0; k < kSrvs; ++k)
            {
                r.srvRes[k] = nullptr;
                r.srvW[k] = r.srvH[k] = r.srvFmt[k] = 0;
                if ((r.onBack || onUi) && s.srv[k]) // (2026-12-10: and the UI-target draws: which textures the world markers use)
                {
                    ID3D11Resource* res = nullptr;
                    s.srv[k]->GetResource(&res);
                    if (res)
                    {
                        r.srvRes[k] = res;
                        TexInfo(res, &r.srvW[k], &r.srvH[k], &r.srvFmt[k]);
                        res->Release();
                    }
                }
            }
        }
    }
}

template <int K>
void STDMETHODCALLTYPE VsDetour(ID3D11DeviceContext* c, ID3D11VertexShader* sh, ID3D11ClassInstance* const* ci, UINT n)
{
    Get(c).vs = sh;
    g_orig[K].vs(c, sh, ci, n);
}
template <int K>
void STDMETHODCALLTYPE PsDetour(ID3D11DeviceContext* c, ID3D11PixelShader* sh, ID3D11ClassInstance* const* ci, UINT n)
{
    Get(c).ps = sh;
    nvg::OnPixelShader(sh); // NIGHT VISION: the game's NV shader in use
    // THERMAL MODES (settings::kThermalMode): the thermal pass's white / black hot copy in place of the game's shader.
    if (settings::kThermalMode)
        if (ID3D11PixelShader* copy = nvg::ThermalModeShader(sh))
        {
            g_orig[K].ps(c, copy, ci, n);
            return;
        }
    g_orig[K].ps(c, sh, ci, n);
}
std::atomic<uintptr_t> g_srvVtable{0};
template <int K>
void STDMETHODCALLTYPE PsSrvDetour(ID3D11DeviceContext* c, UINT start, UINT n, ID3D11ShaderResourceView* const* v)
{
    if (!g_srvVtable.load(std::memory_order_relaxed) && v && n && v[0])
        g_srvVtable.store(*reinterpret_cast<uintptr_t*>(v[0])); // (MATERIAL SEARCH: tells a shader view apart in game memory)
    Ctx& s = Get(c);
    for (UINT k = 0; k < n; ++k)
        if (start + k < kSrvs)
            s.srv[start + k] = v ? v[k] : nullptr;
    g_orig[K].psSrv(c, start, n, v);
}
template <int K>
void STDMETHODCALLTYPE DrawIndexedDetour(ID3D11DeviceContext* c, UINT count, UINT start, INT base)
{
    reticlelayer::OnDraw(c, Get(c), 'I', count); // (RETICLE LAYER: its draws)
    BeforeDraw(c, K, 'I', count, start, static_cast<unsigned>(base));
    if (nvg::SkipBlurDraw(c, static_cast<ID3D11PixelShader*>(Get(c).ps), count, 'I'))
        return; // CONVERSATION BLUR
    if (const int lv = nvg::LightingVariant(static_cast<ID3D11PixelShader*>(Get(c).ps)); lv >= 0)
        nvg::OnLightingDraw(c, lv, count, 'I');
    const auto nvgTok = nvgcut::BeforeOtherDraw(c); // (NVG LENS CUT: our stencil bit masked out inside a circle's scope)
    g_orig[K].drawIndexed(c, count, start, base);
    nvgcut::AfterOtherDraw(c, nvgTok);
}
template <int K>
void STDMETHODCALLTYPE DrawDetour(ID3D11DeviceContext* c, UINT count, UINT start)
{
    {
        Ctx& rs = Get(c);
        ID3D11Resource* uiT = g_uiTarget.load(std::memory_order_relaxed);
        if (rs.rtRes && rs.rtRes == uiT)
            reticlelayer::NoteComposite(rs, 'D', count); // (RETICLE LAYER: find it)
        reticlelayer::OnDraw(c, rs, 'D', count);   // (RETICLE LAYER: its draws)
    }
    BeforeDraw(c, K, 'D', count, start, 0);
    if (SkipConversationBackdrop(Get(c), 'D', count))
        return; // CONVERSATION BACKDROP
    if (nvg::SkipBlurDraw(c, static_cast<ID3D11PixelShader*>(Get(c).ps), count, 'D'))
        return; // CONVERSATION BLUR: the depth range blur's pass dropped
    if (const int lv = nvg::LightingVariant(static_cast<ID3D11PixelShader*>(Get(c).ps)); lv >= 0)
    {
        nvg::OnLightingDraw(c, lv, count, 'D'); // (LIGHTING PASS LOG)
        // NV ONLY THROUGH THE LENSES: the NV / thermal lighting inside the lens circles, the normal lighting around them
        if (settings::kNvgLensView && nvg::IsLensVariant(lv) &&
            nvgcut::LensSplitDraw(c, nvg::NormalFor(lv), nullptr, count, start, g_orig[K].draw, g_aerEye.load(std::memory_order_relaxed)))
            return;
        // THERMAL COLOUR FILL: the scene rendered normally (thermal flag cleared), the thermal palette inside the lenses
        if (settings::gThermalWanted && nvg::IsFillVariant(lv) &&
            nvgcut::LensSplitDraw(c, nullptr, nvg::ThermalFor(lv), count, start, g_orig[K].draw, g_aerEye.load(std::memory_order_relaxed)))
            return;
    }
    const auto nvgTok = nvgcut::BeforeOtherDraw(c);
    g_orig[K].draw(c, count, start);
    nvgcut::AfterOtherDraw(c, nvgTok);
}
template <int K>
void STDMETHODCALLTYPE DrawIndexedInstancedDetour(ID3D11DeviceContext* c, UINT count, UINT inst, UINT start, INT base, UINT startInst)
{
    reticlelayer::OnDraw(c, Get(c), 'i', count); // (RETICLE LAYER: its draws)
    BeforeDraw(c, K, 'i', count, start, inst);
    const auto nvgTok = nvgcut::BeforeOtherDraw(c);
    g_orig[K].drawIndexedInstanced(c, count, inst, start, base, startInst);
    nvgcut::AfterOtherDraw(c, nvgTok);
}
template <int K>
void STDMETHODCALLTYPE DrawInstancedDetour(ID3D11DeviceContext* c, UINT count, UINT inst, UINT start, UINT startInst)
{
    reticlelayer::OnDraw(c, Get(c), 'd', count); // (RETICLE LAYER: its draws)
    BeforeDraw(c, K, 'd', count, start, inst);
    if (nvg::SkipBlurDraw(c, static_cast<ID3D11PixelShader*>(Get(c).ps), count, 'd'))
        return; // CONVERSATION BLUR
    if (const int lv = nvg::LightingVariant(static_cast<ID3D11PixelShader*>(Get(c).ps)); lv >= 0)
        nvg::OnLightingDraw(c, lv, count, 'd');
    const auto nvgTok = nvgcut::BeforeOtherDraw(c);
    g_orig[K].drawInstanced(c, count, inst, start, startInst);
    nvgcut::AfterOtherDraw(c, nvgTok);
}
template <int K>
void STDMETHODCALLTYPE DrawIndexedInstancedIndirectDetour(ID3D11DeviceContext* c, ID3D11Buffer* args, UINT off)
{
    culltrace::OnIndirectDraw(c, args, off); // (CULLING TRACE: the frame's args slots, while a trace runs)
    reticlelayer::OnDraw(c, Get(c), 'X', off); // (RETICLE LAYER: an indirect draw into it -- the count is in the args buffer; the offset logged)
    if (nvgcut::Active() && nvgcut::IsCutBuffer(args))
    {
        // NVG LENS CUT: the slot pass, the lens circle, the game's draw and ours
        nvgcut::Draw(c, args, off, g_origIndirect[K].dii, g_aerEye.load(std::memory_order_relaxed));
        return;
    }
    const auto nvgTok = nvgcut::BeforeOtherDraw(c);
    g_origIndirect[K].dii(c, args, off);
    nvgcut::AfterOtherDraw(c, nvgTok);
}
template <int K>
void STDMETHODCALLTYPE DrawInstancedIndirectDetour(ID3D11DeviceContext* c, ID3D11Buffer* args, UINT off)
{
    reticlelayer::OnDraw(c, Get(c), 'Y', off); // (RETICLE LAYER: an indirect draw into it)
    const auto nvgTok = nvgcut::BeforeOtherDraw(c);
    g_origIndirect[K].di(c, args, off);
    nvgcut::AfterOtherDraw(c, nvgTok);
}
template <int K>
void STDMETHODCALLTYPE ViewportsDetour(ID3D11DeviceContext* c, UINT n, const D3D11_VIEWPORT* v)
{
    Ctx& s = Get(c);
    const bool wasShifted = s.applied != 0;
    s.nvp = v ? (n < 2 ? n : 2) : 0;
    if (s.nvp)
        memcpy(s.vp, v, s.nvp * sizeof(D3D11_VIEWPORT));
    if (n > 2)
        s.nvp = 3; // more than we keep: never a HUD draw (UiEye wants exactly one)
    g_orig[K].viewports(c, n, v);
    if (wasShifted)
    {
        if (s.nsc) // our shifted scissor may still be bound
            g_orig[K].scissors(c, s.nsc < 2 ? s.nsc : 2, s.sc);
        s.applied = 0;
    }
}
template <int K>
void STDMETHODCALLTYPE ScissorsDetour(ID3D11DeviceContext* c, UINT n, const D3D11_RECT* r)
{
    Ctx& s = Get(c);
    s.nsc = r ? (n < 2 ? n : 2) : 0;
    if (s.nsc)
        memcpy(s.sc, r, s.nsc * sizeof(D3D11_RECT));
    g_orig[K].scissors(c, n, r);
    if (s.applied)
    {
        if (s.nvp)
            g_orig[K].viewports(c, s.nvp < 2 ? s.nvp : 2, s.vp);
        s.applied = 0;
    }
}
template <int K>
void STDMETHODCALLTYPE ClearStateDetour(ID3D11DeviceContext* c)
{
    nvgcut::OnClearState(c); // (NVG LENS CUT)
    vrs::OnEndOfList(c);       // (VARIABLE-RATE SHADING: off before the state is cleared)
    Reset(Get(c));
    g_orig[K].clearState(c);
}
template <int K>
HRESULT STDMETHODCALLTYPE FinishDetour(ID3D11DeviceContext* c, BOOL restore, ID3D11CommandList** list)
{
    nvgcut::OnFinish(c); // (NVG LENS CUT: the circle cleared before the list ends)
    vrs::OnEndOfList(c); // (VARIABLE-RATE SHADING: off before the list ends)
    Ctx& s = Get(c);
    if (s.applied) // our shift must not leak into the list's end state
        Restore(c, s, g_orig[K]);
    const HRESULT hr = g_orig[K].finish(c, restore, list);
    if (!restore)
        Reset(s);
    return hr;
}
template <int K>
void STDMETHODCALLTYPE ExecuteDetour(ID3D11DeviceContext* c, ID3D11CommandList* list, BOOL restore)
{
    nvgcut::OnExecute(c); // (NVG LENS CUT)
    g_orig[K].execute(c, list, restore);
    if (!restore)
        Reset(Get(c));
}
template <int K>
void STDMETHODCALLTYPE RtsUavsDetour(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* v, ID3D11DepthStencilView* d, UINT us, UINT un,
                                     ID3D11UnorderedAccessView* const* u, const UINT* ui)
{
    if (n != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL)
        nvgcut::OnSetTargets(c, d); // (NVG LENS CUT: a new depth target ends the circle's scope)
    if (n != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL)
        vrs::OnSetTargets(c, n, v); // (VARIABLE-RATE SHADING)
    // (2026-12-15, review HE-3: gated as OnSetTargets is -- this path ran Bind on every call, shift on or off)
    if (g_on.load(std::memory_order_relaxed) || g_dumping.load(std::memory_order_relaxed) || reticlelayer::g_layer.load(std::memory_order_relaxed))
        Bind(Get(c), n, v);
    g_orig[K].rtsUavs(c, n, v, d, us, un, u, ui);
}

template <typename F>
bool HookOne(void* target, void* detour, F* original, const char* what, int kind)
{
    MH_STATUS st = MH_CreateHook(target, detour, reinterpret_cast<void**>(original));
    if (st == MH_OK)
        st = MH_EnableHook(target);
    if (st != MH_OK && !(kind && st == MH_ERROR_ALREADY_CREATED))
        BPVR_ERROR("hud per eye: %s hook (%s) @ %p: %s", what, kind ? "deferred" : "immediate", target, MH_StatusToString(st));
    return st == MH_OK;
}

constexpr int kSlots[kHooks] = {8, 9, 11, 12, 13, 20, 21, 34, 44, 45, 58, 110, 114};

// Only the slots whose code isn't already hooked (the deferred context may share some with the immediate one).
template <int K>
int HookAll(void** vt, void** skipSame)
{
    auto need = [&](int slot) { return !skipSame || vt[slot] != skipSame[slot]; };
    int ok = 0;
    if (need(8)) ok += HookOne(vt[8], reinterpret_cast<void*>(&PsSrvDetour<K>), &g_orig[K].psSrv, "PSSetShaderResources", K);
    if (need(9)) ok += HookOne(vt[9], reinterpret_cast<void*>(&PsDetour<K>), &g_orig[K].ps, "PSSetShader", K);
    if (need(11)) ok += HookOne(vt[11], reinterpret_cast<void*>(&VsDetour<K>), &g_orig[K].vs, "VSSetShader", K);
    if (need(12)) ok += HookOne(vt[12], reinterpret_cast<void*>(&DrawIndexedDetour<K>), &g_orig[K].drawIndexed, "DrawIndexed", K);
    if (need(13)) ok += HookOne(vt[13], reinterpret_cast<void*>(&DrawDetour<K>), &g_orig[K].draw, "Draw", K);
    if (need(20)) ok += HookOne(vt[20], reinterpret_cast<void*>(&DrawIndexedInstancedDetour<K>), &g_orig[K].drawIndexedInstanced, "DrawIndexedInstanced", K);
    if (need(21)) ok += HookOne(vt[21], reinterpret_cast<void*>(&DrawInstancedDetour<K>), &g_orig[K].drawInstanced, "DrawInstanced", K);
    if (need(34)) ok += HookOne(vt[34], reinterpret_cast<void*>(&RtsUavsDetour<K>), &g_orig[K].rtsUavs, "OMSetRenderTargetsAndUnorderedAccessViews", K);
    if (need(44)) ok += HookOne(vt[44], reinterpret_cast<void*>(&ViewportsDetour<K>), &g_orig[K].viewports, "RSSetViewports", K);
    if (need(45)) ok += HookOne(vt[45], reinterpret_cast<void*>(&ScissorsDetour<K>), &g_orig[K].scissors, "RSSetScissorRects", K);
    if (need(58)) ok += HookOne(vt[58], reinterpret_cast<void*>(&ExecuteDetour<K>), &g_orig[K].execute, "ExecuteCommandList", K);
    if (need(110)) ok += HookOne(vt[110], reinterpret_cast<void*>(&ClearStateDetour<K>), &g_orig[K].clearState, "ClearState", K);
    if (need(114)) ok += HookOne(vt[114], reinterpret_cast<void*>(&FinishDetour<K>), &g_orig[K].finish, "FinishCommandList", K);
    return ok;
}

// From one frame's draws: the UI target (logged with the candidates) and, the first times, the full list.
void Analyse(unsigned n, unsigned bw, unsigned bh, const float fx[2], float fy, bool writeFile)
{
    n = std::min(n, kRecMax);
    // Draws per render target this frame.
    struct Target
    {
        ID3D11Resource* res;
        unsigned w, h, fmt, draws, fullOnly, indexed;
    };
    std::vector<Target> targets;
    for (unsigned i = 0; i < n; ++i)
    {
        const Rec& r = g_rec[i];
        if (!r.rtRes)
            continue;
        auto it = std::find_if(targets.begin(), targets.end(), [&](const Target& t) { return t.res == r.rtRes; });
        if (it == targets.end())
        {
            targets.push_back({r.rtRes, r.rtW, r.rtH, r.rtFmt, 0, 0, 0});
            it = targets.end() - 1;
        }
        ++it->draws;
        if ((r.kind == 'D' || r.kind == 'd') && r.a0 <= 6 && r.a1 == 0)
            ++it->fullOnly;
        if (r.kind == 'I' || r.kind == 'i')
            ++it->indexed;
    }
    auto drawsOn = [&](ID3D11Resource* res) -> const Target* {
        for (const Target& t : targets)
            if (t.res == res)
                return &t;
        return nullptr;
    };
    // The composite's textures and the pick.
    ID3D11Resource* back = g_back.load(std::memory_order_relaxed);
    ID3D11Resource* pick = nullptr;
    ID3D11Resource* pick2 = nullptr;
    char cand[900];
    size_t u = 0;
    cand[0] = 0;
    int composites = 0;
    for (unsigned i = 0; i < n; ++i)
    {
        const Rec& r = g_rec[i];
        if (!r.onBack)
            continue;
        ++composites;
        for (int k = 0; k < kSrvs; ++k)
        {
            if (!r.srvRes[k] || r.srvRes[k] == back)
                continue;
            const Target* t = drawsOn(r.srvRes[k]);
            const unsigned d = t ? t->draws : 0, real = t ? t->indexed : 0;
            if (u + 120 < sizeof(cand))
                u += snprintf(cand + u, sizeof(cand) - u, "%s t%d %p %ux%u fmt %u: %u draws into it (%u indexed)", u ? ";" : "", k, r.srvRes[k],
                              r.srvW[k], r.srvH[k], r.srvFmt[k], d, real);
            // (2026-12-06: also an eye-sized texture with any indexed draw -- a nearly empty HUD, e.g. in Erewhon, drew only 2 into it
            // and the 4-draw minimum never picked it, so the HUD stayed unshifted all session.)
            const bool eyeSized = bw && r.srvW[k] * 2 == bw && r.srvH[k] == bh;
            if ((real >= 4 || (eyeSized && real >= 1)) && r.srvRes[k] != pick && r.srvRes[k] != pick2)
            {
                if (!pick)
                    pick = r.srvRes[k];
                else if (!pick2)
                    pick2 = r.srvRes[k];
            }
        }
    }
    ID3D11Resource* old = g_uiTarget.load(std::memory_order_relaxed);
    if (pick)
    {
        g_uiTarget.store(pick, std::memory_order_relaxed);
        if (pick2 && pick2 != pick)
            g_uiTarget2.store(pick2, std::memory_order_relaxed);
        else if (g_uiTarget2.load() == pick)
            g_uiTarget2.store(old != pick ? old : nullptr, std::memory_order_relaxed);
    }
    BPVR_LOG("hud per eye: %u draws this frame on %zu targets, %d back-buffer composite draw(s); their textures:%s -> UI target %p + %p%s", n,
             targets.size(), composites, u ? cand : " none", pick ? static_cast<void*>(pick) : static_cast<void*>(old),
             static_cast<void*>(g_uiTarget2.load()),
             pick ? (pick == old ? " (same)" : " (found)") : old ? " (kept)" : " (NONE found: the HUD isn't moved)");
    if (!writeFile)
        return;
    // DUMP ON A WORKER (2026-12-15, review HE-1: the fopen / ~4000 fprintf / fclose here ran at Present on the game thread,
    // 80-95 ms each in the 2026-12-14 log). What the file needs is copied now (the records, the targets, the UI targets and
    // the time) and a worker thread formats and writes it; dumps from one session go to the file in order (one mutex).
    struct Dump
    {
        std::vector<Rec> recs;
        std::vector<Target> targets;
        ID3D11Resource *back, *ui, *ui2;
        unsigned bw, bh;
        float fx0, fx1, fy;
        SYSTEMTIME tm;
    };
    auto dump = std::make_shared<Dump>();
    dump->recs.assign(g_rec.begin(), g_rec.begin() + n);
    dump->targets = targets;
    dump->back = back;
    dump->ui = g_uiTarget.load();
    dump->ui2 = g_uiTarget2.load();
    dump->bw = bw;
    dump->bh = bh;
    dump->fx0 = fx[0];
    dump->fx1 = fx[1];
    dump->fy = fy;
    GetLocalTime(&dump->tm);
    std::thread([dump] {
        static std::mutex fileMutex;
        // (2026-12-14: it had grown to 506 MB over the sessions -- started fresh at each session's first dump now)
        static bool firstThisSession = true;
        std::lock_guard<std::mutex> lock(fileMutex);
        const std::string path = ModuleFolder() + "bpvr_hud_draws.txt";
        FILE* f = nullptr;
        if (fopen_s(&f, path.c_str(), firstThisSession ? "w" : "a") != 0 || !f)
            return;
        firstThisSession = false;
        const Dump& d = *dump;
        const unsigned n = static_cast<unsigned>(d.recs.size());
        fprintf(f, "===== %02d:%02d:%02d HUD draw dump: %u draws in one frame (back buffer %ux%u %p); shift left eye %+.4f, right eye %+.4f of the eye's "
                   "width, %+.4f of its height; UI target %p.\n",
                d.tm.wHour, d.tm.wMinute, d.tm.wSecond, n, d.bw, d.bh, static_cast<void*>(d.back), d.fx0, d.fx1, d.fy, static_cast<void*>(d.ui));
        fprintf(f, "-- targets (draws, non-indexed <= 6 vertex draws from 0, indexed):\n");
        for (const Target& t : d.targets)
            fprintf(f, "   %p %ux%u fmt %u: %u draws, %u small non-indexed, %u indexed%s%s\n", static_cast<void*>(t.res), t.w, t.h, t.fmt, t.draws, t.fullOnly,
                    t.indexed, t.res == d.back ? "  BACK BUFFER" : "", (t.res == d.ui || t.res == d.ui2) ? "  UI TARGET" : "");
        fprintf(f, "-- draws: kind (I DrawIndexed, D Draw, i / d instanced) count start [base / instances] | viewport | shaders | target | scissors | "
                   "shifted for eye (1 left, 2 right)\n");
        for (const Rec& r : d.recs)
        {
            fprintf(f, "%5u ctx %2d %c %6u %6u %4u | vp %6.0f %5.0f %6.0f x %5.0f | vs %p ps %p | rt %p %ux%u fmt %u%s | sc %d | eye %d\n", r.seq, r.slot,
                    r.kind, r.a0, r.a1, r.a2, r.x, r.y, r.w, r.h, r.vs, r.ps, static_cast<void*>(r.rtRes), r.rtW, r.rtH, r.rtFmt, r.onBack ? " BACK" : "",
                    r.nsc, r.shifted);
            if (r.onBack || r.srvRes[0] || r.srvRes[1])
                for (int k = 0; k < kSrvs; ++k)
                    if (r.srvRes[k])
                        fprintf(f, "        t%d = %p %ux%u fmt %u\n", k, static_cast<void*>(r.srvRes[k]), r.srvW[k], r.srvH[k], r.srvFmt[k]);
        }
        fclose(f);
        BPVR_LOG("hud per eye: %u draws written to %s (by the dump worker)", n, path.c_str());
    }).detach();
}

} // namespace

void Install(ID3D11Device* device, ID3D11DeviceContext* immediate)
{
    if (!device || !immediate)
        return;
    void** vi = *reinterpret_cast<void***>(immediate);
    const int ok = HookAll<0>(vi, nullptr);
    // (GLASS HUNT, optional: not part of the HUD's "every hook in place")
    HookOne(vi[39], reinterpret_cast<void*>(&DrawIndexedInstancedIndirectDetour<0>), &g_origIndirect[0].dii, "DrawIndexedInstancedIndirect", 0);
    HookOne(vi[40], reinterpret_cast<void*>(&DrawInstancedIndirectDetour<0>), &g_origIndirect[0].di, "DrawInstancedIndirect", 0);
    ID3D11DeviceContext* deferred = nullptr;
    int okd = 0, shared = 0;
    bool deferredOk = true;
    if (SUCCEEDED(device->CreateDeferredContext(0, &deferred)) && deferred)
    {
        void** vd = *reinterpret_cast<void***>(deferred);
        for (int s : kSlots)
            shared += vd[s] == vi[s];
        if (shared < kHooks)
        {
            // A slot whose code differs gets its own detour; a shared slot's detour is the immediate one, and the
            // deferred originals take the same code's trampoline.
            okd = HookAll<1>(vd, vi);
            if (vd[39] != vi[39])
                HookOne(vd[39], reinterpret_cast<void*>(&DrawIndexedInstancedIndirectDetour<1>), &g_origIndirect[1].dii, "DrawIndexedInstancedIndirect", 1);
            if (vd[40] != vi[40])
                HookOne(vd[40], reinterpret_cast<void*>(&DrawInstancedIndirectDetour<1>), &g_origIndirect[1].di, "DrawInstancedIndirect", 1);
            Originals& a = g_orig[0];
            Originals& b = g_orig[1];
            if (vd[8] == vi[8]) b.psSrv = a.psSrv;
            if (vd[9] == vi[9]) b.ps = a.ps;
            if (vd[11] == vi[11]) b.vs = a.vs;
            if (vd[12] == vi[12]) b.drawIndexed = a.drawIndexed;
            if (vd[13] == vi[13]) b.draw = a.draw;
            if (vd[20] == vi[20]) b.drawIndexedInstanced = a.drawIndexedInstanced;
            if (vd[21] == vi[21]) b.drawInstanced = a.drawInstanced;
            if (vd[34] == vi[34]) b.rtsUavs = a.rtsUavs;
            if (vd[44] == vi[44]) b.viewports = a.viewports;
            if (vd[45] == vi[45]) b.scissors = a.scissors;
            if (vd[58] == vi[58]) b.execute = a.execute;
            if (vd[110] == vi[110]) b.clearState = a.clearState;
            if (vd[114] == vi[114]) b.finish = a.finish;
            deferredOk = b.psSrv && b.vs && b.ps && b.drawIndexed && b.draw && b.drawIndexedInstanced && b.drawInstanced && b.viewports && b.scissors &&
                         b.clearState && b.finish && b.execute && b.rtsUavs;
        }
        deferred->Release();
    }
    g_ready = ok == kHooks && deferredOk;
    BPVR_LOG("hud per eye: d3d11 hooks %d / %d immediate, %d deferred (%d slots share the immediate code)%s", ok, kHooks, okd, shared,
             g_ready ? "" : " -- NOT all in place: the HUD shift stays off");
    static std::once_flag backdropOnce;
    std::call_once(backdropOnce, [] { LoadBackdropIdsAsync(); }); // (CONVERSATION BACKDROP: the learnt ids, read by a worker)
}

void OnSetTargets(ID3D11DeviceContext* c, int /*kind*/, unsigned count, ID3D11RenderTargetView* const* views)
{
    if (!g_on.load(std::memory_order_relaxed) && !g_dumping.load(std::memory_order_relaxed) && !reticlelayer::g_layer.load(std::memory_order_relaxed))
        return; // bound again many times a frame: picked up once the shift / dump is on
    Bind(Get(c), count, views);
}



bool GameReticleDrawn() { return GetTickCount64() - reticlelayer::g_lastComposite.load() < 400; }
void RequestReticleHash(uintptr_t view) { reticlehash::Request(view); }
uint64_t ReticleHash(uintptr_t view) { return reticlehash::Get(view); }
void ForgetReticleHash(uintptr_t view) { reticlehash::Forget(view); }
uintptr_t SrvVtable() { return g_srvVtable.load(); }
void SetHudInGame(bool on)
{
    g_hudInGame.store(on, std::memory_order_relaxed);
}

// VIDEO MEMORY (2026-12-13, user: Windows reported "out of video memory" during a cutscene video 70 minutes into a session,
// then the game crashed; no leak found in the mod's own resources -- all fixed pools -- and the log had nothing to show
// where it went): the adapter's memory in use against its budget, every 10 s (at once when it passes 90 % of the budget
// or jumps by 500 MB), with the change since the first reading and the peak. Shows a creep over a session or a jump.
void VideoMemoryFrame(ID3D11Resource* backBuffer)
{
    static unsigned long long next = 0, first = 0, peak = 0, lastUse = 0;
    static bool haveFirst = false;
    const unsigned long long now = GetTickCount64();
    static unsigned long long nextSample = 0;
    if (!backBuffer || now < nextSample)
        return;
    nextSample = now + 1000;
    ID3D11Device* dev = nullptr;
    backBuffer->GetDevice(&dev);
    if (!dev)
        return;
    IDXGIDevice* dx = nullptr;
    IDXGIAdapter* ad = nullptr;
    IDXGIAdapter3* ad3 = nullptr;
    if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dx))) && dx && SUCCEEDED(dx->GetAdapter(&ad)) && ad &&
        SUCCEEDED(ad->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&ad3))) && ad3)
    {
        DXGI_QUERY_VIDEO_MEMORY_INFO local{}, shared{};
        ad3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local);
        ad3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &shared);
        const unsigned long long use = local.CurrentUsage >> 20, budget = local.Budget >> 20;
        if (!haveFirst)
        {
            first = use;
            haveFirst = true;
        }
        peak = std::max(peak, use);
        const bool nearBudget = budget && use * 10 >= budget * 9;
        const bool jump = use > lastUse + 500 || lastUse > use + 500;
        if (now >= next || jump || (nearBudget && now + 8000 >= next))
        {
            next = now + 10000;
            lastUse = use;
            BPVR_LOG("video memory: %llu MB in use of a %llu MB budget (%.0f%%)%s, shared %llu MB; %+lld MB since the first reading, peak %llu MB",
                     use, budget, budget ? 100.0 * static_cast<double>(use) / static_cast<double>(budget) : 0.0, nearBudget ? " -- NEAR THE BUDGET" : "",
                     static_cast<unsigned long long>(shared.CurrentUsage >> 20), static_cast<long long>(use) - static_cast<long long>(first), peak);
        }
    }
    if (ad3)
        ad3->Release();
    if (ad)
        ad->Release();
    if (dx)
        dx->Release();
    dev->Release();
}

void OnPresent(ID3D11Resource* backBuffer, unsigned width, unsigned height)
{
    bpvr::game::ReticleCreatedFrame(); // RETICLE REGISTRY: the views the game made, matched to the known reticles
    reticlehash::Frame(backBuffer);  // RETICLE CHECKSUM
    VideoMemoryFrame(backBuffer);    // VIDEO MEMORY: use against the budget, logged
    g_back.store(backBuffer, std::memory_order_relaxed);
    g_backW.store(width, std::memory_order_relaxed);
    g_backH.store(height, std::memory_order_relaxed);
    const unsigned long long now = GetTickCount64();
    float fr[4] = {};
    bool alternating = false;
    const bool stereo = stereo::ViewFrustum(0, fr, &alternating);
    float fl[4] = {};
    const bool stereo1 = stereo && stereo::ViewFrustum(1, fl, &alternating);
    const bool hud = g_hudInGame.load(std::memory_order_relaxed);
    // The shift per eye. A view's frustum hl..hr maps onto its eye's width; its centre (hl + hr) / 2 is where the HUD's
    // centre is drawn. Target: a point straight ahead of the head at the HUD distance -- in the left eye at +ipd / 2 / d,
    // the right eye -ipd / 2 / d -- plus the offsets. ALTERNATING EYE: one eye a frame (the main view); the stamp
    // presented now says which eye this back buffer holds, the frame drawn next is the other one. Its frustum: the
    // stamp's centred half-extent where an axis is centred (kProjectionMode 0 / 1), else the eye's own tangents (exact).
    vr::FrameStamp stamp;
    const bool haveStamp = stereo::StampForPresent(&stamp);
    const bool aer = alternating && haveStamp && stamp.eye >= 0;
    vr::EyeInfo eyes[2];
    const bool haveEyes = vr::GetEyes(eyes);
    if (aer && haveEyes)
    {
        float* f[2] = {fr, fl};
        for (int e = 0; e < 2; ++e)
        {
            f[e][0] = stamp.tanHalfH > 0.0f ? -stamp.tanHalfH : eyes[e].tanLeft;
            f[e][1] = stamp.tanHalfH > 0.0f ? stamp.tanHalfH : eyes[e].tanRight;
            f[e][2] = stamp.tanHalfV > 0.0f ? -stamp.tanHalfV : eyes[e].tanTop;    // down (SteamVR "top" is the downward one)
            f[e][3] = stamp.tanHalfV > 0.0f ? stamp.tanHalfV : eyes[e].tanBottom; // up
        }
    }
    bool on = false;
    float fx[2] = {}, fy = 0.0f;
    if (g_ready && settings::kHudPerEye && stereo && (aer ? haveEyes : stereo1 && !alternating) && hud && width > 0)
    {
        float ipd = 0.064f;
        if (haveEyes)
        {
            const float d = eyes[1].eyeToHead[0][3] - eyes[0].eyeToHead[0][3];
            if (d > 0.04f && d < 0.09f)
                ipd = d;
        }
        ipd += settings::kIpdOffsetMm * 0.001f;
        const float dist = std::fmax(0.3f, settings::kHudDistanceM);
        const float* f[2] = {fr, fl};
        for (int e = 0; e < 2; ++e)
        {
            const float hl = f[e][0], hr = f[e][1];
            const float span = hr - hl;
            if (span < 0.1f)
                continue;
            const float target = (e == 0 ? 0.5f : -0.5f) * ipd / dist;
            fx[e] = (target - 0.5f * (hl + hr)) / span + settings::kHudOffsetX * 0.01f;
        }
        // Vertically the same in both eyes: the HUD's centre to eye level (vb..vt up-positive; screen y grows down).
        const float vb = fr[2], vt = fr[3];
        if (vt - vb > 0.1f)
            fy = (0.5f * (vb + vt)) / (vt - vb) + settings::kHudOffsetY * 0.01f;
        on = true;
    }
    g_fracX[0].store(fx[0], std::memory_order_relaxed);
    g_fracX[1].store(fx[1], std::memory_order_relaxed);
    g_fracY.store(fy, std::memory_order_relaxed);
    g_aerEye.store(on && aer ? (stamp.eye ^ 1) : -1, std::memory_order_relaxed);
    g_on.store(on, std::memory_order_relaxed);
    // SHARED UI TARGET (2026-12-15, review HE-2): with two views the game draws its HUD into ONE eye-sized texture at full
    // width and lays it into both halves, so no draw has an eye and nothing can be shifted (0 shifted all session in the
    // 2026-12-14 log) -- while the 5 s check took that for a lost target and recorded + analysed a frame every 5 s for the
    // whole session. Latched here (no 5 s re-looks, one look a minute in case the HUD moves to a per-eye target) and shown
    // in the dashboard row's note; cleared when the mode or the on state changes.
    static bool sharedTarget = false;
    static unsigned long long sharedRelookAt = 0;
    static bool lastOn = false, lastAer = false;
    if (on != lastOn || (on && aer != lastAer))
    {
        BPVR_LOG("hud per eye: %s%s (left eye %+.1f%%, right eye %+.1f%% of the eye's width; %+.1f%% of its height; distance %.2f m)", on ? "on" : "off",
                 on ? (aer ? ", alternating eye" : ", two views") : "", fx[0] * 100.0f, fx[1] * 100.0f, fy * 100.0f, settings::kHudDistanceM);
        lastOn = on;
        lastAer = aer;
        sharedTarget = false;
        snprintf(settings::gHudPerEyeNote, sizeof(settings::gHudPerEyeNote), "%s",
                 !settings::kHudPerEye ? "stereo: IPD for the HUD" : on ? "on: looking for the HUD's target" : "on in stereo, with the HUD up");
    }
    // RTV CACHE FLUSH (2026-12-15, review HE-3): the game re-creates its render targets when stereo / AER starts or stops.
    {
        static bool lastStereo = false, lastAlt = false;
        if (stereo != lastStereo || alternating != lastAlt)
        {
            FlushRtvCache();
            lastStereo = stereo;
            lastAlt = alternating;
        }
    }
    // ANALYSIS: one frame recorded (Present to Present) 3 s into each in-game stretch (the UI target looked for again;
    // up to 20), the first 3 also written out (with HUD draw dumps on); while no UI target is known, again every 10 s.
    // (2026-12-15, review HE-2 / HE-1: the Sleep(1) at Present between stopping the recording and reading it went -- the
    // recording stops at one Present (state 2) and is read at the next, so no in-flight writer is still filling it.)
    static int state = 0; // 0 waiting, 1 recording, 2 stopped: read at this Present
    // (2026-12-10, user: "AER hud is not offsetting per eye" -- live 11:40: shifting worked, then the game moved its HUD to
    // another texture and only full-screen draws reached the known one, 0 shifted from then on) A 5 s window with the HUD on
    // and nothing shifted looks for the UI target again at once.
    static bool lostTarget = false;
    static unsigned long long inGameSince = 0, nextTry = 0;
    static int passes = 0, files = 0;
    // WORLD MARKERS (2026-12-09, user: the world markers aren't IPD-offset; they "appear when in ADS and pressing A a single
    // time"): 0.6 s after an A press in game, one frame is recorded and written out too (3 at most) -- against the
    // ordinary dumps, the marker's draws and the target they go to.
    // (2026-12-15, review HE-1: every one of these dump triggers only with settings::kHudDrawDumps -- each dump froze the game
    // thread 80-95 ms -- and each source counts its own dumps; markerWhy names it in the log: one shared counter had logged
    // a reticle frame as "WORLD MARKER frame 4 of 3".)
    static bool aWas = false, markerFrame = false;
    static unsigned long long markerAt = 0;
    static int markerDumps = 0, aDumps = 0;
    static const char* markerWhy = "";
    {
        vrinput::PadState pad;
        const bool a = vrinput::GetPad(&pad) && (pad.buttons & 0x1000) != 0; // XINPUT_GAMEPAD_A
        if (a && !aWas && on && aDumps < 3 && !markerAt && settings::kHudDrawDumps)
        {
            markerAt = now + 600;
            ++aDumps;
            markerWhy = "WORLD MARKER frame (0.6 s after an A press)";
        }
        aWas = a;
    }
    // RETICLE FRAMES (2026-12-13, user: none of the captured HUD textures is the reticle -- it may be a vector shape or go
    // to another target). One frame recorded 1.2 s into a held LT (the game's ADS, its reticle up) and one 1.5 s after
    // letting go, into bpvr_hud_draws.txt (2 pairs a session): the draws only in the aiming frame are the reticle's.
    {
        static unsigned long long ltSince = 0, ltReleasedAt = 0;
        static int adsDumps = 0;
        static bool armedAfter = false;
        vrinput::PadState pad;
        const bool lt = vrinput::GetPad(&pad) && pad.leftTrigger > 100;
        if (lt)
        {
            if (!ltSince)
                ltSince = now;
            ltReleasedAt = 0;
            if (now - ltSince > 1200 && !markerAt && state == 0 && adsDumps < 2 && !armedAfter && settings::kHudDrawDumps)
            {
                markerAt = now;
                armedAfter = true;
                ++adsDumps;
                markerWhy = "RETICLE FRAME (aiming)";
                BPVR_LOG("hud per eye: RETICLE FRAME %d -- aiming (LT held 1.2 s), recorded now", adsDumps);
            }
        }
        else
        {
            if (ltSince && !ltReleasedAt)
                ltReleasedAt = now;
            ltSince = 0;
            if (armedAfter && ltReleasedAt && now - ltReleasedAt > 1500 && !markerAt && state == 0)
            {
                armedAfter = false;
                if (settings::kHudDrawDumps)
                {
                    markerAt = now;
                    markerWhy = "RETICLE FRAME (not aiming)";
                    BPVR_LOG("hud per eye: RETICLE FRAME %d -- not aiming (1.5 s after LT), recorded now", adsDumps);
                }
            }
        }
    }
    // CONVERSATION BACKDROP (2026-12-13, user: the conversation's blur "doesn't move with the camera ... I can see visible
    // boxes, almost like someone made a false blur texture"; log: no depth range blur draw during page 0x17, while the UI
    // target took ~170 draws a frame instead of 6-16). 1.5 s after the conversation page comes up, one frame is recorded
    // and written out (each conversation, 3 at most) -- the UI target's draws with their textures, to find the backdrop.
    {
        static bool convWas = false;
        static int convDumps = 0;
        const bool conv = bpvr::game::MenuPageId() == 0x17 || settings::gConversation; // (gConversation: held through the page's short drops)
        // (CUTSCENES, 2026-12-14: a cutscene counts too -- log 09:23: a cutscene drew the same blurred backdrop outside page 0x17,
        // where its pass was LEARNT as normal. No learning during one; in first person with Cutscenes = Off it is skipped.)
        const bool convOrCut = conv || bpvr::game::CutsceneOn();
        g_convPage.store(conv);
        if (!convOrCut && bpvr::game::PlayingInWorld() && g_convPlayFrames.load() < 100000)
            g_convPlayFrames.fetch_add(1); // (the baseline's gameplay time)
        if (convOrCut != g_convUp.load())
        {
            g_convUp.store(convOrCut);
            if (!convOrCut && g_convSkipped.load())
                BPVR_LOG("conversation backdrop: %lld full-screen passes skipped in that conversation", g_convSkipped.exchange(0));
        }
        if (conv && !convWas)
            g_convIndex.fetch_add(1, std::memory_order_relaxed); // (TWO SIGHTINGS: a new conversation)
        if (conv && !convWas && convDumps < 3 && !markerAt && settings::kHudDrawDumps)
        {
            markerAt = now + 1500;
            ++convDumps;
            markerWhy = "NPC conversation frame";
            BPVR_LOG("hud per eye: NPC conversation up -- recording a frame in 1.5 s (bpvr_hud_draws.txt)");
        }
        convWas = conv;
        // FORGET THE CONVERSATION BACKDROP (dashboard button, 2026-12-15 review HE-4)
        if (settings::ConsumeForgetBackdropButton())
        {
            size_t n = 0;
            {
                std::lock_guard<std::mutex> lock(g_convMutex);
                n = g_backdropIds.size();
                g_backdropIds.clear();
                g_backdropSeen.clear();
                g_playChecked.clear();
            }
            SaveBackdropIdsAsync();
            BPVR_LOG("conversation backdrop: %zu learnt shader id(s) forgotten (dashboard); bpvr_backdrop.txt emptied", n);
        }
    }
    if (state == 2)
    {
        // (the recording stopped at the last Present: read it now)
        const bool write = settings::kHudDrawDumps && (files < 3 || markerFrame);
        if (markerFrame && write)
            BPVR_LOG("hud per eye: %s (dump %d) -- in bpvr_hud_draws.txt", markerWhy, markerDumps);
        Analyse(g_recCount.load(), width, height, fx, fy, write);
        if (files < 3 && !markerFrame)
            ++files;
        markerFrame = false;
        state = 0;
        nextTry = ~0ull; // (2026-12-06: no timed retry -- the next look is when the HUD shows again, below)
    }
    if (state == 1)
    {
        g_dumping.store(false, std::memory_order_relaxed);
        state = 2;
    }
    if (state == 0 && markerAt && now >= markerAt)
    {
        markerAt = 0;
        ++markerDumps;
        markerFrame = true;
        g_recCount.store(0, std::memory_order_relaxed);
        g_seq.store(0, std::memory_order_relaxed);
        g_dumping.store(true, std::memory_order_relaxed);
        state = 1;
    }
    if (on)
    {
        if (!inGameSince)
        {
            inGameSince = now;
            nextTry = now + 3000;
        }
    }
    else
        inGameSince = 0;
    // (2026-12-06, user: seek when a menu closes or the HUD is shown again, if not found yet): a look 3 s after each time the
    // in-game HUD comes back (a menu closed, the HUD shown) while no target is known; once found, 20 looks in all.
    if (sharedTarget && on && state == 0 && now >= sharedRelookAt)
    {
        sharedRelookAt = now + 60000; // (SHARED UI TARGET: one quiet look a minute, in case the HUD moved to a per-eye target)
        nextTry = now;
        passes = std::min(passes, 19);
    }
    if (lostTarget && state == 0 && on)
    {
        lostTarget = false;
        nextTry = now;
        passes = std::min(passes, 19);
        static int relooks = 0;
        if (relooks++ < 30)
            BPVR_LOG("hud per eye: nothing shifted for 5 s with the HUD on: looking for the UI target again");
    }
    if (state == 0 && on && (passes < 20 || !g_uiTarget.load()) && now >= nextTry)
    {
        g_recCount.store(0, std::memory_order_relaxed);
        g_seq.store(0, std::memory_order_relaxed);
        g_dumping.store(true, std::memory_order_relaxed);
        state = 1;
        ++passes;
    }
    static unsigned long long nextLog = 0;
    if (now >= nextLog)
    {
        nextLog = now + 5000;
        const long long sh = g_shifted.exchange(0), full = g_skippedFull.exchange(0), ud = g_uiDraws.exchange(0), ne = g_uiNoEye.exchange(0);
        if (on && sh == 0)
        {
            // SHARED UI TARGET (above): two views, draws reached the target and none had an eye -- the one full-width target;
            // anything else (nothing reached it, or AER with only full-screen draws: the HUD moved, 2026-12-10) looks again.
            if (!aer && ud > 0 && ne == ud)
            {
                if (!sharedTarget)
                {
                    sharedTarget = true;
                    sharedRelookAt = now + 60000;
                    static int told = 0;
                    if (told++ < 5)
                        BPVR_LOG("hud per eye: two views draw the HUD into one shared full-width UI target (%lld draws, none with an eye): nothing can be "
                                 "shifted per eye in this mode (it works with alternating eye) -- no 5 s re-looks now, one a minute",
                                 ud);
                    snprintf(settings::gHudPerEyeNote, sizeof(settings::gHudPerEyeNote), "two views: one shared HUD target, no shift (AER only)");
                }
            }
            else
            {
                lostTarget = true;
                if (!sharedTarget)
                    snprintf(settings::gHudPerEyeNote, sizeof(settings::gHudPerEyeNote), "on: looking for the HUD's target");
            }
        }
        else if (on && sh > 0)
        {
            sharedTarget = false;
            snprintf(settings::gHudPerEyeNote, sizeof(settings::gHudPerEyeNote), "on: %lld HUD draws shifted per eye (5 s)", sh);
        }
        static int lines = 0;
        if (on && lines++ < 40)
            BPVR_LOG("hud per eye: %lld draws into the UI target, %lld shifted, %lld without an eye (viewport not a half / whole), %lld full-screen left "
                     "alone (5 s)",
                     ud, sh, ne, full);
    }
}

} // namespace bpvr::hudeye
