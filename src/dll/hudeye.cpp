#include "hudeye.h"

#include "log.h"
#include "settings.h"
#include "stereo.h"
#include "vr_runtime.h"
#include "vr_input.h"

#include "../../third_party/minhook/include/MinHook.h"

#include <windows.h>
#include <d3d11.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <string>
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

void Bind(Ctx& s, unsigned count, ID3D11RenderTargetView* const* views)
{
    if (count == D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL)
        return;
    s.rtv = count && views ? views[0] : nullptr;
    Classify(s, s.rtv);
}

void Reset(Ctx& s)
{
    s.rtv = nullptr;
    s.rtRes = nullptr;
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

// Before every draw: the game's viewport, or the shifted one for a HUD draw.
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
    g_orig[K].ps(c, sh, ci, n);
}
template <int K>
void STDMETHODCALLTYPE PsSrvDetour(ID3D11DeviceContext* c, UINT start, UINT n, ID3D11ShaderResourceView* const* v)
{
    Ctx& s = Get(c);
    for (UINT k = 0; k < n; ++k)
        if (start + k < kSrvs)
            s.srv[start + k] = v ? v[k] : nullptr;
    g_orig[K].psSrv(c, start, n, v);
}
template <int K>
void STDMETHODCALLTYPE DrawIndexedDetour(ID3D11DeviceContext* c, UINT count, UINT start, INT base)
{
    BeforeDraw(c, K, 'I', count, start, static_cast<unsigned>(base));
    g_orig[K].drawIndexed(c, count, start, base);
}
template <int K>
void STDMETHODCALLTYPE DrawDetour(ID3D11DeviceContext* c, UINT count, UINT start)
{
    BeforeDraw(c, K, 'D', count, start, 0);
    g_orig[K].draw(c, count, start);
}
template <int K>
void STDMETHODCALLTYPE DrawIndexedInstancedDetour(ID3D11DeviceContext* c, UINT count, UINT inst, UINT start, INT base, UINT startInst)
{
    BeforeDraw(c, K, 'i', count, start, inst);
    g_orig[K].drawIndexedInstanced(c, count, inst, start, base, startInst);
}
template <int K>
void STDMETHODCALLTYPE DrawInstancedDetour(ID3D11DeviceContext* c, UINT count, UINT inst, UINT start, UINT startInst)
{
    BeforeDraw(c, K, 'd', count, start, inst);
    g_orig[K].drawInstanced(c, count, inst, start, startInst);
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
    Reset(Get(c));
    g_orig[K].clearState(c);
}
template <int K>
HRESULT STDMETHODCALLTYPE FinishDetour(ID3D11DeviceContext* c, BOOL restore, ID3D11CommandList** list)
{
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
    g_orig[K].execute(c, list, restore);
    if (!restore)
        Reset(Get(c));
}
template <int K>
void STDMETHODCALLTYPE RtsUavsDetour(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* v, ID3D11DepthStencilView* d, UINT us, UINT un,
                                     ID3D11UnorderedAccessView* const* u, const UINT* ui)
{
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
    const std::string path = ModuleFolder() + "bpvr_hud_draws.txt";
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "a") != 0 || !f)
        return;
    SYSTEMTIME tm;
    GetLocalTime(&tm);
    fprintf(f, "===== %02d:%02d:%02d HUD draw dump: %u draws in one frame (back buffer %ux%u %p); shift left eye %+.4f, right eye %+.4f of the eye's "
               "width, %+.4f of its height; UI target %p.\n",
            tm.wHour, tm.wMinute, tm.wSecond, n, bw, bh, static_cast<void*>(back), fx[0], fx[1], fy, static_cast<void*>(g_uiTarget.load()));
    fprintf(f, "-- targets (draws, non-indexed <= 6 vertex draws from 0, indexed):\n");
    for (const Target& t : targets)
        fprintf(f, "   %p %ux%u fmt %u: %u draws, %u small non-indexed, %u indexed%s%s\n", static_cast<void*>(t.res), t.w, t.h, t.fmt, t.draws, t.fullOnly,
                t.indexed, t.res == back ? "  BACK BUFFER" : "", (t.res == g_uiTarget.load() || t.res == g_uiTarget2.load()) ? "  UI TARGET" : "");
    fprintf(f, "-- draws: kind (I DrawIndexed, D Draw, i / d instanced) count start [base / instances] | viewport | shaders | target | scissors | "
               "shifted for eye (1 left, 2 right)\n");
    for (unsigned i = 0; i < n; ++i)
    {
        const Rec& r = g_rec[i];
        fprintf(f, "%5u ctx %2d %c %6u %6u %4u | vp %6.0f %5.0f %6.0f x %5.0f | vs %p ps %p | rt %p %ux%u fmt %u%s | sc %d | eye %d\n", r.seq, r.slot,
                r.kind, r.a0, r.a1, r.a2, r.x, r.y, r.w, r.h, r.vs, r.ps, static_cast<void*>(r.rtRes), r.rtW, r.rtH, r.rtFmt, r.onBack ? " BACK" : "",
                r.nsc, r.shifted);
        if (r.onBack || r.srvRes[0] || r.srvRes[1])
            for (int k = 0; k < kSrvs; ++k)
                if (r.srvRes[k])
                    fprintf(f, "        t%d = %p %ux%u fmt %u\n", k, static_cast<void*>(r.srvRes[k]), r.srvW[k], r.srvH[k], r.srvFmt[k]);
    }
    fclose(f);
    BPVR_LOG("hud per eye: %u draws written to %s", n, path.c_str());
}

} // namespace

void Install(ID3D11Device* device, ID3D11DeviceContext* immediate)
{
    if (!device || !immediate)
        return;
    void** vi = *reinterpret_cast<void***>(immediate);
    const int ok = HookAll<0>(vi, nullptr);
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
}

void OnSetTargets(ID3D11DeviceContext* c, int /*kind*/, unsigned count, ID3D11RenderTargetView* const* views)
{
    if (!g_on.load(std::memory_order_relaxed) && !g_dumping.load(std::memory_order_relaxed))
        return; // bound again many times a frame: picked up once the shift / dump is on
    Bind(Get(c), count, views);
}

void SetHudInGame(bool on)
{
    g_hudInGame.store(on, std::memory_order_relaxed);
}

void OnPresent(ID3D11Resource* backBuffer, unsigned width, unsigned height)
{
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
    static bool lastOn = false, lastAer = false;
    if (on != lastOn || (on && aer != lastAer))
    {
        BPVR_LOG("hud per eye: %s%s (left eye %+.1f%%, right eye %+.1f%% of the eye's width; %+.1f%% of its height; distance %.2f m)", on ? "on" : "off",
                 on ? (aer ? ", alternating eye" : ", two views") : "", fx[0] * 100.0f, fx[1] * 100.0f, fy * 100.0f, settings::kHudDistanceM);
        lastOn = on;
        lastAer = aer;
    }
    // ANALYSIS: one frame recorded (Present to Present) 3 s into each in-game stretch (the UI target looked for again;
    // up to 20), the first 3 also written out; while no UI target is known, again every 10 s.
    static int state = 0; // 0 waiting, 1 recording
    // (2026-12-10, user: "AER hud is not offsetting per eye" -- live 11:40: shifting worked, then the game moved its HUD to
    // another texture and only full-screen draws reached the known one, 0 shifted from then on) A 5 s window with the HUD on
    // and nothing shifted looks for the UI target again at once.
    static bool lostTarget = false;
    static unsigned long long inGameSince = 0, nextTry = 0;
    static int passes = 0, files = 0;
    // WORLD MARKERS (2026-12-09, user: the world markers aren't IPD-offset; they "appear when in ADS and pressing A a single
    // time"): 0.6 s after an A press in game, one frame is recorded and written out too (3 at most) -- against the
    // ordinary dumps, the marker's draws and the target they go to.
    static bool aWas = false, markerFrame = false;
    static unsigned long long markerAt = 0;
    static int markerDumps = 0;
    {
        vrinput::PadState pad;
        const bool a = vrinput::GetPad(&pad) && (pad.buttons & 0x1000) != 0; // XINPUT_GAMEPAD_A
        if (a && !aWas && on && markerDumps < 3 && !markerAt)
            markerAt = now + 600;
        aWas = a;
    }
    if (state == 1)
    {
        g_dumping.store(false, std::memory_order_relaxed);
        Sleep(1);
        if (markerFrame)
            BPVR_LOG("hud per eye: WORLD MARKER frame (0.6 s after an A press, %d of 3) -- in bpvr_hud_draws.txt", markerDumps);
        Analyse(g_recCount.load(), width, height, fx, fy, files < 3 || markerFrame);
        if (files < 3 && !markerFrame)
            ++files;
        markerFrame = false;
        state = 0;
        nextTry = ~0ull; // (2026-12-06: no timed retry -- the next look is when the HUD shows again, below)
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
            lostTarget = true;
        static int lines = 0;
        if (on && lines++ < 40)
            BPVR_LOG("hud per eye: %lld draws into the UI target, %lld shifted, %lld without an eye (viewport not a half / whole), %lld full-screen left "
                     "alone (5 s)",
                     ud, sh, ne, full);
    }
}

} // namespace bpvr::hudeye
