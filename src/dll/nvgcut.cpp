#include "nvgcut.h"

#include "log.h"
#include "settings.h"
#include "stereo.h"

#include "shaders/nvg_cut_cs.h"
#include "shaders/nvg_cut_ps.h"
#include "shaders/nvg_cut_reset_cs.h"
#include "shaders/nvg_cut_tick_cs.h"
#include "shaders/nvg_cut_vs.h"
#include "shaders/nvg_cut_ps_a.h" // (FRAME-SEQUENTIAL, 2026-12-19: the circle round in angle in a full-frame eye)
#include "shaders/nvg_cut_vs_a.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

// NVG LENS CUT (2026-12-11). See nvgcut.h and shaders/nvg_cut.hlsl.
// v3 (15:49 test: the hole showed only against the sky, about every other frame, and the settings didn't move it):
// the game records its passes into deferred contexts on several threads at once, so one global "circle written" flag
// per depth target was meaningless (record order isn't GPU order), and every non-cut draw with a write-all stencil state
// wiped the circle wherever world geometry landed before the goggles (the sky draws last: the hole survived only there).
// Now:
//  - a SCOPE per context: the circle is written at that context's first cut draw into an eye target and cleared again
//    before the context changes its depth target, clears it, finishes its command list (or executes one / ClearState),
//    so no other command list ever sees our bit, and a command list runs whole on the GPU;
//  - inside a scope every other draw whose stencil state touches our bit runs with that bit masked out of its read and
//    write masks (BeforeOtherDraw / AfterOtherDraw), so nothing wipes the circle and nothing reads it;
//  - the eye: the GPU counts eye-sized stencil depth clears (TickCS after each, ResetCS at Present) and the circle's VS
//    picks the eye from that count -- record order can't name the view, GPU order does;
//  - the slot pass re-runs at the first cut draw of every command list (and after any dispatch on the context).

namespace bpvr::nvgcut {
namespace {

std::mutex g_m;
std::atomic<void*> g_args[2] = {};
thread_local bool t_ourDispatch = false; // (our own Dispatches reach OnDispatch through the hook: ignored)
std::atomic<unsigned> g_frame{0};

struct ArgsRes
{
    ID3D11Buffer* ours = nullptr;
    ID3D11UnorderedAccessView* gameUav = nullptr;
    ID3D11UnorderedAccessView* ourUav = nullptr;
    ID3D11Buffer* partsCb = nullptr;
    uint64_t partsHash = 0;
    unsigned slots = 0;
    bool failed = false;
};
std::map<ID3D11Buffer*, ArgsRes> g_res;

struct CtxState
{
    ID3D11DeviceContext* ctx = nullptr;
    unsigned frame = ~0u;
    bool dirty = true;
};
std::vector<CtxState> g_ctx;

thread_local bool t_own = false; // our own draws (the circle, its clearing) reach the draw hooks: ignored
std::map<std::pair<ID3D11DepthStencilState*, int>, ID3D11DepthStencilState*> g_protect; // game state -> without our bit

// Shared objects (made on the game's device at the first cut draw).
ID3D11Device* g_device = nullptr;
ID3D11ComputeShader* g_cs = nullptr;
ID3D11ComputeShader* g_tickCs = nullptr;
ID3D11ComputeShader* g_resetCs = nullptr;
ID3D11VertexShader* g_vs = nullptr;
ID3D11PixelShader* g_ps = nullptr;
ID3D11BlendState* g_noColour = nullptr;
ID3D11RasterizerState* g_rs = nullptr;
// FRAME-SEQUENTIAL (2026-12-19; stereo::FullFrameEye): the circle's pair for a full-frame eye -- its width shape.x times its height
// in pixels, round in angle (nvg_cut.hlsl CircleVSA / CirclePSA); bound only while shape.x != 1. Null = not made: the old pair.
ID3D11VertexShader* g_vsA = nullptr;
ID3D11PixelShader* g_psA = nullptr;
// (2026-12-20, COLUMN TRIM: 20 floats -- the 16 before and the per-eye horizontal frame, nvg_cut.hlsl Circle.cols)
// (2026-12-20, frame-sequential merged to master: 24 -- + shape, float 20; CircleVS / CirclePS read the first 80 bytes)
constexpr int kCircleCbFloats = 24;
constexpr int kCircleShapeX = 20;
ID3D11Buffer* g_circleCb = nullptr; // dynamic, 96 bytes
ID3D11Buffer* g_clears = nullptr;   // the GPU's eye-clear count
ID3D11UnorderedAccessView* g_clearsUav = nullptr;
ID3D11ShaderResourceView* g_clearsSrv = nullptr;
constexpr UINT kClearsSlot = 127; // (VS SRV slot the circle reads the count from)
ID3D11DepthStencilState* g_circleDss[8] = {}; // by bit (made with the shaders)
std::map<std::pair<ID3D11DepthStencilState*, int>, std::pair<ID3D11DepthStencilState*, int>> g_derived; // (game DSS, bit) -> (ours, kind)
std::atomic<bool> g_made{false};
bool g_makeFailed = false;

// Per-context scopes (a context is recorded by one thread at a time; entries are claimed once and never freed).
struct Scope
{
    std::atomic<ID3D11DeviceContext*> ctx{nullptr};
    ID3D11DepthStencilView* dsv = nullptr; // the target holding our circle (bound), null = no circle
    float cb[kCircleCbFloats] = {};
    D3D11_VIEWPORT vp{};
    int bit = 7;
    // PER-CONTEXT DIRTY FLAG (2026-12-15, review NVGCUT-2: MarkDirty locked the global g_m and scanned g_ctx on every game
    // Dispatch from every recording thread while an NVG was worn): the slot pass's "wanted" flag and frame live here,
    // lock-free (g_ctx stays only for a context past the 128 scopes).
    std::atomic<bool> dirty{true};
    std::atomic<unsigned> frame{~0u};
};
constexpr int kScopes = 128;
Scope g_scopes[kScopes];
std::atomic<int> g_open{0}; // scopes holding a circle
Scope* ScopeFor(ID3D11DeviceContext* c, bool create);

// Eye-target clears, per target (v3.1, 17:03 log: 14..18 eye-target clears a frame over 2-3 targets -- one count for all
// mixed them): each eye-sized stencil target gets a counter slot (0-7) on the GPU; per slot, the clears this frame (CPU)
// and the most common count over the last 16 frames = that target's K (the circle's eye rule).
constexpr int kSlots = 8;
ID3D11DepthStencilView* g_slotDsv[kSlots] = {}; // (under g_m)
ID3D11Buffer* g_slotCb[kSlots] = {};            // TickCS's slot constant
std::atomic<int> g_slotNow[kSlots] = {};
int g_slotHistory[kSlots][16] = {};
int g_slotHistoryAt[kSlots] = {};
std::atomic<int> g_slotK[kSlots] = {};
int g_slotMin[kSlots], g_slotMax[kSlots];
// SLOT AGING (2026-12-15, review NVGCUT-1: a slot, once given to a depth view, was never freed -- the game re-creates its
// targets at every flat / stereo size change (46 times in the 2026-12-14 session), so after enough of them SlotOf found
// all 8 taken and returned -1: circles on a dead counter (holes in the wrong eye) and NV through the lenses stopping
// silently). A slot whose target had no clear for kSlotIdleFrames frames is freed (Frame), its history and K reset.
constexpr int kSlotIdleFrames = 120;
int g_slotIdle[kSlots] = {}; // (Present thread)
// (2026-12-11, stale parts) The counter buffer: 0-7 the eye targets' clears, 8 the goggle slots the slot pass moved this
// frame (nvg_cut.hlsl), read back a few frames later; no slot moved for a while while the cut is on = the learnt parts may
// have moved in the index buffer (the goggles streamed back in after a gear change). Then a snapshot of the args slots
// (copied right after the slot pass, in the views that draw the goggles) lets culltrace.cpp find where they went.
constexpr int kCounters = 16;
ID3D11Buffer* g_countStaging[3] = {};
unsigned g_countFrame[3] = {};
bool g_countPending[3] = {};
int g_countNext = 0;
std::atomic<int> g_lastMoved{-1};
std::atomic<int> g_lensSlot{-1}; // (NV ONLY THROUGH THE LENSES) the eye target counter slot circles were last written for
unsigned long long g_zeroSince = 0;
constexpr int kSnaps = 4;
constexpr UINT kSnapBytes = 512000;
ID3D11Buffer* g_snap[kSnaps] = {};
std::atomic<int> g_snapNext{kSnaps}; // < kSnaps: copies wanted
std::atomic<unsigned> g_snapFrame[kSnaps] = {};
std::atomic<UINT> g_snapBytes[kSnaps] = {};
bool g_snapWanted = false;
unsigned g_snapAsked = 0;

// 5 s stats
std::atomic<long long> g_draws{0}, g_passes{0}, g_circles{0}, g_fallbacks{0}, g_noStencil{0}, g_cleared{0}, g_protected{0}, g_ticks{0};

uint64_t PartsHash()
{
    uint64_t h = 1469598103934665603ull ^ static_cast<uint64_t>(settings::gNvgPartCount);
    for (int i = 0; i < settings::gNvgPartCount && i < 32; ++i)
        h = ((h ^ settings::gNvgParts[i][0]) * 1099511628211ull ^ settings::gNvgParts[i][1]) * 1099511628211ull;
    return h;
}

bool MakeShared(ID3D11Device* dev)
{
    if (g_made.load() || g_makeFailed)
        return g_made.load();
    bool ok = SUCCEEDED(dev->CreateComputeShader(g_nvgSlotsCs, sizeof(g_nvgSlotsCs), nullptr, &g_cs)) &&
              SUCCEEDED(dev->CreateComputeShader(g_nvgTickCs, sizeof(g_nvgTickCs), nullptr, &g_tickCs)) &&
              SUCCEEDED(dev->CreateComputeShader(g_nvgResetCs, sizeof(g_nvgResetCs), nullptr, &g_resetCs)) &&
              SUCCEEDED(dev->CreateVertexShader(g_nvgCircleVs, sizeof(g_nvgCircleVs), nullptr, &g_vs)) &&
              SUCCEEDED(dev->CreatePixelShader(g_nvgCirclePs, sizeof(g_nvgCirclePs), nullptr, &g_ps));
    D3D11_BLEND_DESC b{};
    b.RenderTarget[0].RenderTargetWriteMask = 0;
    ok = ok && SUCCEEDED(dev->CreateBlendState(&b, &g_noColour));
    D3D11_RASTERIZER_DESC r{};
    r.FillMode = D3D11_FILL_SOLID;
    r.CullMode = D3D11_CULL_NONE;
    r.DepthClipEnable = TRUE;
    ok = ok && SUCCEEDED(dev->CreateRasterizerState(&r, &g_rs));
    // (FRAME-SEQUENTIAL, 2026-12-19: the full-frame pair, optional -- a failure keeps the old pair everywhere)
    if (ok && (FAILED(dev->CreateVertexShader(g_nvgCircleVsA, sizeof(g_nvgCircleVsA), nullptr, &g_vsA)) ||
               FAILED(dev->CreatePixelShader(g_nvgCirclePsA, sizeof(g_nvgCirclePsA), nullptr, &g_psA))))
    {
        if (g_vsA)
            g_vsA->Release();
        if (g_psA)
            g_psA->Release();
        g_vsA = nullptr;
        g_psA = nullptr;
        BPVR_LOG("nvg lens cut: the full-frame circle shaders could not be made -- frame-sequential's circles stay round in pixels");
    }
    D3D11_BUFFER_DESC cb{};
    cb.ByteWidth = kCircleCbFloats * 4; // (2026-12-20, COLUMN TRIM: 80 bytes -- the per-eye horizontal frame; + frame-sequential's shape: 96)
    cb.Usage = D3D11_USAGE_DYNAMIC;
    cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ok = ok && SUCCEEDED(dev->CreateBuffer(&cb, nullptr, &g_circleCb));
    D3D11_BUFFER_DESC cl{};
    cl.ByteWidth = 4 * kCounters;
    cl.Usage = D3D11_USAGE_DEFAULT;
    cl.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    const uint32_t zero[kCounters] = {};
    D3D11_SUBRESOURCE_DATA init{zero, 0, 0};
    ok = ok && SUCCEEDED(dev->CreateBuffer(&cl, &init, &g_clears));
    D3D11_UNORDERED_ACCESS_VIEW_DESC u{};
    u.Format = DXGI_FORMAT_R32_UINT;
    u.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    u.Buffer.NumElements = kCounters;
    ok = ok && SUCCEEDED(dev->CreateUnorderedAccessView(g_clears, &u, &g_clearsUav));
    D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = DXGI_FORMAT_R32_UINT;
    sv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    sv.Buffer.NumElements = kCounters;
    ok = ok && SUCCEEDED(dev->CreateShaderResourceView(g_clears, &sv, &g_clearsSrv));
    D3D11_BUFFER_DESC st{};
    st.ByteWidth = 4 * kCounters;
    st.Usage = D3D11_USAGE_STAGING;
    st.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    for (auto*& b : g_countStaging)
        ok = ok && SUCCEEDED(dev->CreateBuffer(&st, nullptr, &b));
    st.ByteWidth = kSnapBytes;
    for (auto*& b : g_snap)
        ok = ok && SUCCEEDED(dev->CreateBuffer(&st, nullptr, &b));
    for (int i = 0; i < kSlots && ok; ++i)
    {
        const uint32_t slot[4] = {static_cast<uint32_t>(i), 0, 0, 0};
        D3D11_BUFFER_DESC sd{};
        sd.ByteWidth = 16;
        sd.Usage = D3D11_USAGE_IMMUTABLE;
        sd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        D3D11_SUBRESOURCE_DATA si{slot, 0, 0};
        ok = SUCCEEDED(dev->CreateBuffer(&sd, &si, &g_slotCb[i]));
        g_slotK[i].store(2);
        g_slotMin[i] = 1 << 30;
        g_slotMax[i] = 0;
    }
    for (int bit = 0; bit < 8 && ok; ++bit)
    {
        D3D11_DEPTH_STENCIL_DESC d{};
        d.DepthEnable = FALSE;
        d.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        d.DepthFunc = D3D11_COMPARISON_ALWAYS;
        d.StencilEnable = TRUE;
        d.StencilReadMask = 0xFF;
        d.StencilWriteMask = static_cast<UINT8>(1u << bit);
        d.FrontFace = {D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_REPLACE, D3D11_COMPARISON_ALWAYS};
        d.BackFace = d.FrontFace;
        ok = SUCCEEDED(dev->CreateDepthStencilState(&d, &g_circleDss[bit]));
    }
    if (!ok)
    {
        g_makeFailed = true;
        BPVR_ERROR("nvg lens cut: shaders / states NOT made");
        return false;
    }
    g_device = dev;
    g_made.store(true);
    BPVR_LOG("nvg lens cut: shaders and states made");
    return true;
}

// (under g_m)
ArgsRes* ResFor(ID3D11Buffer* args)
{
    ArgsRes& r = g_res[args];
    if (r.failed)
        return nullptr;
    if (!r.ours)
    {
        D3D11_BUFFER_DESC d{};
        args->GetDesc(&d);
        ID3D11Device* dev = nullptr;
        args->GetDevice(&dev);
        bool ok = dev && MakeShared(dev);
        D3D11_BUFFER_DESC o{};
        o.ByteWidth = d.ByteWidth;
        o.Usage = D3D11_USAGE_DEFAULT;
        o.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        o.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
        ok = ok && SUCCEEDED(dev->CreateBuffer(&o, nullptr, &r.ours));
        D3D11_UNORDERED_ACCESS_VIEW_DESC u{};
        u.Format = DXGI_FORMAT_R32_UINT;
        u.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        u.Buffer.NumElements = d.ByteWidth / 4;
        ok = ok && (d.BindFlags & D3D11_BIND_UNORDERED_ACCESS) && SUCCEEDED(dev->CreateUnorderedAccessView(args, &u, &r.gameUav)) &&
             SUCCEEDED(dev->CreateUnorderedAccessView(r.ours, &u, &r.ourUav));
        if (dev)
            dev->Release();
        r.slots = d.ByteWidth / 20;
        if (!ok)
        {
            r.failed = true;
            BPVR_ERROR("nvg lens cut: args buffer %p (%u B, bind %X, misc %X): our buffer / views NOT made", static_cast<void*>(args), d.ByteWidth, d.BindFlags,
                       d.MiscFlags);
            return nullptr;
        }
        BPVR_LOG("nvg lens cut: args buffer %p (%u slots): our copy and views made", static_cast<void*>(args), r.slots);
    }
    const uint64_t h = PartsHash();
    if (!r.partsCb || r.partsHash != h)
    {
        struct
        {
            uint32_t slots, count, pad[2];
            uint32_t parts[32][4];
        } data{};
        data.slots = r.slots;
        data.count = static_cast<uint32_t>(std::min(static_cast<int>(settings::gNvgPartCount), 32));
        for (uint32_t i = 0; i < data.count; ++i)
        {
            data.parts[i][0] = settings::gNvgParts[i][0];
            data.parts[i][1] = settings::gNvgParts[i][1];
        }
        D3D11_BUFFER_DESC cb{};
        cb.ByteWidth = sizeof(data);
        cb.Usage = D3D11_USAGE_IMMUTABLE;
        cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        D3D11_SUBRESOURCE_DATA init{&data, 0, 0};
        ID3D11Buffer* fresh = nullptr;
        if (g_device && SUCCEEDED(g_device->CreateBuffer(&cb, &init, &fresh)))
        {
            if (r.partsCb)
                r.partsCb->Release();
            r.partsCb = fresh;
            r.partsHash = h;
        }
    }
    return r.partsCb ? &r : nullptr;
}

// (under g_m)
CtxState& StateFor(ID3D11DeviceContext* c)
{
    for (CtxState& s : g_ctx)
        if (s.ctx == c)
            return s;
    g_ctx.push_back(CtxState{c});
    return g_ctx.back();
}

void MarkDirty(ID3D11DeviceContext* c)
{
    if (Scope* s = ScopeFor(c, true)) // (PER-CONTEXT DIRTY FLAG: lock-free)
    {
        s->dirty.store(true, std::memory_order_relaxed);
        return;
    }
    std::lock_guard<std::mutex> lock(g_m);
    StateFor(c).dirty = true;
}

// One of our compute passes: the context's CS shader, UAVs 0-2 and CB 0 put back after.
void RunCs(ID3D11DeviceContext* c, ID3D11ComputeShader* cs, ID3D11UnorderedAccessView* const* uavs, UINT nUav, ID3D11Buffer* cb, UINT groups)
{
    ID3D11ComputeShader* oldCs = nullptr;
    ID3D11UnorderedAccessView* oldUav[3] = {};
    ID3D11Buffer* oldCb = nullptr;
    c->CSGetShader(&oldCs, nullptr, nullptr);
    c->CSGetUnorderedAccessViews(0, 3, oldUav);
    c->CSGetConstantBuffers(0, 1, &oldCb);
    const UINT keep[3] = {~0u, ~0u, ~0u}; // (append / counter UAVs keep their counts)
    ID3D11UnorderedAccessView* set[3] = {uavs[0], nUav > 1 ? uavs[1] : nullptr, nUav > 2 ? uavs[2] : nullptr};
    c->CSSetShader(cs, nullptr, 0);
    c->CSSetUnorderedAccessViews(0, 3, set, keep);
    if (cb)
        c->CSSetConstantBuffers(0, 1, &cb);
    t_ourDispatch = true;
    c->Dispatch(groups, 1, 1);
    t_ourDispatch = false;
    c->CSSetShader(oldCs, nullptr, 0);
    c->CSSetUnorderedAccessViews(0, 3, oldUav, keep);
    if (cb)
        c->CSSetConstantBuffers(0, 1, &oldCb);
    if (oldCs)
        oldCs->Release();
    for (auto* u : oldUav)
        if (u)
            u->Release();
    if (oldCb)
        oldCb->Release();
}

void RunSlots(ID3D11DeviceContext* c, const ArgsRes& r)
{
    ID3D11UnorderedAccessView* uavs[3] = {r.gameUav, r.ourUav, g_clearsUav};
    RunCs(c, g_cs, uavs, 3, r.partsCb, (r.slots + 63) / 64);
    g_passes.fetch_add(1, std::memory_order_relaxed);
}

bool HasStencil(ID3D11DepthStencilView* dsv)
{
    D3D11_DEPTH_STENCIL_VIEW_DESC d{};
    dsv->GetDesc(&d);
    return d.Format == DXGI_FORMAT_D24_UNORM_S8_UINT || d.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
}

// An eye image's depth target: stencil, at least 1024 x 1024.
bool EyeTarget(ID3D11DepthStencilView* dsv)
{
    if (!HasStencil(dsv))
        return false;
    ID3D11Resource* r = nullptr;
    dsv->GetResource(&r);
    D3D11_TEXTURE2D_DESC td{};
    ID3D11Texture2D* t = nullptr;
    if (r && SUCCEEDED(r->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))) && t)
    {
        t->GetDesc(&td);
        t->Release();
    }
    if (r)
        r->Release();
    return td.Width >= 1024 && td.Height >= 1024;
}

// Some lens on for this draw's eye(s): alternating eye -- the frame's eye; two views -- either.
bool AnyLensOn(int aerEye)
{
    if (aerEye >= 0)
    {
        const int eye = aerEye ^ (settings::kNvgLensSwapEyes ? 1 : 0);
        return eye == 0 ? settings::kNvgLensLeft : settings::kNvgLensRight;
    }
    return settings::kNvgLensLeft || settings::kNvgLensRight;
}

ID3D11DepthStencilState* CircleDss(int bit) { return g_circleDss[std::clamp(bit, 0, 7)]; }

// (under g_m) An eye target's counter slot: assigned at its first clear or cut draw; -1 when all 8 are taken.
int SlotOf(ID3D11DepthStencilView* dsv)
{
    for (int i = 0; i < kSlots; ++i)
        if (g_slotDsv[i] == dsv)
            return i;
    for (int i = 0; i < kSlots; ++i)
        if (!g_slotDsv[i])
        {
            g_slotDsv[i] = dsv;
            return i;
        }
    return -1;
}

// The circle's constants: the viewport, both lenses, the eye (known, or -1 = the GPU's count of this target's clears),
// swap, this target's clears a frame (K) and its counter slot.
// COLUMN TRIM (2026-12-20; stereo.cpp; user: "Trim the right eye's unused columns inside two-view ... build this"). A column-
// trimmed view renders only part of its half's width, so its viewport here is that narrower image, and the circles (x as % of the
// viewport from its centre, nvg_cut.hlsl CircleVS) would move toward the kept columns' centre. Each eye's circle is placed in its
// virtual full-half frame instead, horizontally: the constants carry per eye (cols, .xy left / .zw right) the frame's left edge
// and width as fractions of the viewport -- -u0 / (u1 - u0) and 1 / (u1 - u0), u0..u1 = the columns the view renders
// (stereo::ViewRect); 0, 1 untrimmed -- and the shader takes the frame of the eye it picked (BEFORE the lens swap: the frame is the
// view's, the swap only exchanges the lens settings). Per eye in the shader because two views' circles are picked on the GPU (the
// view counter). (Vertically the row trim's CircleFrame, unchanged.) targetW: the depth / lighting target's width -- where the
// two views' widths differ ("Right eye") each view has targets of its own size, whose clear count no longer tells the eyes
// apart (one view's clears only), so the eye is the view of that width (stereo::ViewForWidth), passed as known.
void FillCircle(float cb[kCircleCbFloats], const D3D11_VIEWPORT& vp, int aerEye, int slot, unsigned targetW)
{
    const int s = std::clamp(slot, 0, kSlots - 1);
    float cols[4] = {0.0f, 1.0f, 0.0f, 1.0f};
    int eyeKnown = aerEye;
    if (aerEye < 0 && stereo::ColumnTrim())
    {
        for (int v = 0; v < 2; ++v)
        {
            float uv[4];
            if (stereo::ViewRect(v, uv, nullptr) && uv[2] - uv[0] > 0.1f)
            {
                cols[2 * v] = -uv[0] / (uv[2] - uv[0]);
                cols[2 * v + 1] = 1.0f / (uv[2] - uv[0]);
            }
        }
        if (targetW)
            eyeKnown = stereo::ViewForWidth(static_cast<float>(targetW));
    }
    // FRAME-SEQUENTIAL (2026-12-19): shape.x -- 1 (round in pixels) except for a full-frame eye (stereo::FullFrameEye), whose ~square
    // field fills a 16:9 frame: there the circle is widened by the eye's pixels per tangent across over its pixels per tangent up, so
    // it is round in angle -- (vp.Width / (hr - hl)) / (vp.Height / (vt - vb)) from ViewFrustum(0).
    float shapeX = 1.0f;
    float fr[4] = {};
    if (stereo::FullFrameEye() && stereo::ViewFrustum(0, fr, nullptr) && fr[1] - fr[0] > 0.01f && fr[3] - fr[2] > 0.01f && vp.Width > 0.0f &&
        vp.Height > 0.0f)
    {
        const float sx = (vp.Width / (fr[1] - fr[0])) / (vp.Height / (fr[3] - fr[2]));
        if (std::isfinite(sx) && sx > 0.1f && sx < 10.0f)
            shapeX = sx;
    }
    const float data[kCircleCbFloats] = {vp.TopLeftX, vp.TopLeftY, vp.Width, vp.Height,
                                         settings::kNvgLensXL, settings::kNvgLensYL, settings::kNvgLensRadiusL, settings::kNvgLensLeft ? 1.0f : 0.0f,
                                         settings::kNvgLensXR, settings::kNvgLensYR, settings::kNvgLensRadiusR, settings::kNvgLensRight ? 1.0f : 0.0f,
                                         eyeKnown >= 0 ? static_cast<float>(eyeKnown) : -1.0f, settings::kNvgLensSwapEyes ? 1.0f : 0.0f,
                                         static_cast<float>(g_slotK[s].load(std::memory_order_relaxed)), static_cast<float>(s),
                                         cols[0], cols[1], cols[2], cols[3],
                                         shapeX, 0.0f, 0.0f, 0.0f};
    memcpy(cb, data, sizeof(data));
}

// COLUMN TRIM: a depth view's texture width (0 when not a 2D texture).
unsigned DsvWidth(ID3D11DepthStencilView* dsv)
{
    ID3D11Resource* r = nullptr;
    dsv->GetResource(&r);
    D3D11_TEXTURE2D_DESC td{};
    ID3D11Texture2D* t = nullptr;
    if (r && SUCCEEDED(r->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))) && t)
    {
        t->GetDesc(&td);
        t->Release();
    }
    if (r)
        r->Release();
    return td.Width;
}

bool SameViewport(const D3D11_VIEWPORT& a, const D3D11_VIEWPORT& b)
{
    return a.TopLeftX == b.TopLeftX && a.TopLeftY == b.TopLeftY && a.Width == b.Width && a.Height == b.Height && a.MinDepth == b.MinDepth &&
           a.MaxDepth == b.MaxDepth;
}

// ROW TRIM (2026-12-18, user: "Trim it next"; stereo.cpp's row trim). With two views trimmed each eye's view renders only the
// rows its eye shows -- the bottom (1 - topFrac) of what it rendered before, at the same pixel size and positions -- so its
// viewport here is that shorter image, and the lens circles, placed as % of the viewport (nvg_cut.hlsl CircleVS: centre
// vp.y + vp.h (0.5 - y%), radius r% of vp.h), would move ~13 deg down and shrink to (1 - topFrac) of their angular size. They
// are placed in the eye's virtual full-half frame instead: height Hf = h / (1 - topFrac), top t = Hf - h rows above the
// rendered image (a negative TopLeftY: legal, D3D11 clips to the target) -- the user's tuned circles at the same tangents and
// angular radius as before the trim (scale-free: a dynamic-resolution viewport keeps its ratio). The shader maps the circle to
// NDC against the same constants it centres it with, so the rasterizer's viewport must be this frame too: WriteCircle sets the
// circle's viewport for its one draw whenever it differs from the bound one (and puts the game's back), so the frame goes in
// as both -- no shader change. AER is never trimmed (RowTrim false): the viewport as it is. (RowTrim is the latest stereo
// frame's; the render runs a frame behind -- a trim switched on / off is a setting change, one frame off at most.)
D3D11_VIEWPORT CircleFrame(const D3D11_VIEWPORT& vp)
{
    float topFrac = 0.0f;
    if (!stereo::RowTrim(&topFrac) || !(topFrac > 0.0f) || topFrac >= 0.5f || !(vp.Height > 0.0f))
        return vp;
    D3D11_VIEWPORT f = vp;
    f.Height = vp.Height / (1.0f - topFrac);
    f.TopLeftY = vp.TopLeftY - (f.Height - vp.Height);
    return f;
}

// The lens circle into the bound stencil target (set: our bit on inside it; else off again): our VS / PS, colour writes
// off; the game's state put back. The viewport is the one the circle was made for.
void WriteCircle(ID3D11DeviceContext* c, const float cbData[kCircleCbFloats], const D3D11_VIEWPORT& circleVp, int bit, bool set)
{
    ID3D11DepthStencilState* dss = CircleDss(bit);
    if (!dss || !g_circleCb || !g_clearsSrv)
        return;
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(c->Map(g_circleCb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)) || !m.pData)
        return;
    memcpy(m.pData, cbData, kCircleCbFloats * 4);
    // (FRAME-SEQUENTIAL, 2026-12-19: the full-frame pair while shape.x != 1; else the old pair, as always)
    const bool shaped = cbData[kCircleShapeX] != 1.0f && g_vsA && g_psA;
    c->Unmap(g_circleCb, 0);
    // save
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11GeometryShader* gs = nullptr;
    ID3D11HullShader* hs = nullptr;
    ID3D11DomainShader* ds = nullptr;
    ID3D11InputLayout* il = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY topo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11BlendState* bs = nullptr;
    float factor[4] = {};
    UINT mask = 0;
    ID3D11DepthStencilState* oldDss = nullptr;
    UINT ref = 0;
    ID3D11RasterizerState* rs = nullptr;
    ID3D11Buffer* vsCb = nullptr;
    ID3D11ShaderResourceView* vsSrv = nullptr;
    D3D11_VIEWPORT vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    UINT nvp = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    c->VSGetShader(&vs, nullptr, nullptr);
    c->PSGetShader(&ps, nullptr, nullptr);
    c->GSGetShader(&gs, nullptr, nullptr);
    c->HSGetShader(&hs, nullptr, nullptr);
    c->DSGetShader(&ds, nullptr, nullptr);
    c->IAGetInputLayout(&il);
    c->IAGetPrimitiveTopology(&topo);
    c->OMGetBlendState(&bs, factor, &mask);
    c->OMGetDepthStencilState(&oldDss, &ref);
    c->RSGetState(&rs);
    c->VSGetConstantBuffers(13, 1, &vsCb);
    c->VSGetShaderResources(kClearsSlot, 1, &vsSrv);
    c->RSGetViewports(&nvp, vps);
    const bool moveVp = !nvp || !SameViewport(vps[0], circleVp);
    // draw
    c->VSSetShader(shaped ? g_vsA : g_vs, nullptr, 0);
    c->PSSetShader(shaped ? g_psA : g_ps, nullptr, 0);
    c->GSSetShader(nullptr, nullptr, 0);
    c->HSSetShader(nullptr, nullptr, 0);
    c->DSSetShader(nullptr, nullptr, 0);
    c->IASetInputLayout(nullptr);
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->OMSetBlendState(g_noColour, nullptr, 0xFFFFFFFF);
    c->OMSetDepthStencilState(dss, set ? (1u << bit) : 0u);
    c->RSSetState(g_rs);
    c->VSSetConstantBuffers(13, 1, &g_circleCb);
    c->VSSetShaderResources(kClearsSlot, 1, &g_clearsSrv);
    if (moveVp)
        c->RSSetViewports(1, &circleVp);
    t_own = true;
    c->Draw(6, 0);
    t_own = false;
    // put back
    if (moveVp)
        c->RSSetViewports(nvp, vps);
    c->VSSetShader(vs, nullptr, 0);
    c->PSSetShader(ps, nullptr, 0);
    c->GSSetShader(gs, nullptr, 0);
    c->HSSetShader(hs, nullptr, 0);
    c->DSSetShader(ds, nullptr, 0);
    c->IASetInputLayout(il);
    c->IASetPrimitiveTopology(topo);
    c->OMSetBlendState(bs, factor, mask);
    c->OMSetDepthStencilState(oldDss, ref);
    c->RSSetState(rs);
    c->VSSetConstantBuffers(13, 1, &vsCb);
    c->VSSetShaderResources(kClearsSlot, 1, &vsSrv);
    for (IUnknown* u : std::initializer_list<IUnknown*>{vs, ps, gs, hs, ds, il, bs, oldDss, rs, vsCb, vsSrv})
        if (u)
            u->Release();
    (set ? g_circles : g_cleared).fetch_add(1, std::memory_order_relaxed);
}

Scope* ScopeFor(ID3D11DeviceContext* c, bool create)
{
    for (int i = 0; i < kScopes; ++i)
    {
        ID3D11DeviceContext* v = g_scopes[i].ctx.load(std::memory_order_acquire);
        if (v == c)
            return &g_scopes[i];
        if (!v)
        {
            if (!create)
                return nullptr;
            ID3D11DeviceContext* expected = nullptr;
            if (g_scopes[i].ctx.compare_exchange_strong(expected, c) || expected == c)
                return &g_scopes[i];
        }
    }
    return nullptr;
}

// The context's circle gone: cleared from its (still bound) target first, unless the target is about to be cleared.
void EndScope(ID3D11DeviceContext* c, Scope* s, bool clearCircle)
{
    if (!s || !s->dsv)
        return;
    if (clearCircle)
        WriteCircle(c, s->cb, s->vp, s->bit, false);
    s->dsv = nullptr;
    g_open.fetch_sub(1, std::memory_order_relaxed);
}

void EndScopeOf(ID3D11DeviceContext* c, bool clearCircle)
{
    if (g_open.load(std::memory_order_relaxed) <= 0)
        return;
    Scope* s = ScopeFor(c, false);
    if (s && s->dsv)
        EndScope(c, s, clearCircle);
}

// The game's state with our bit out of its stencil read and write masks; null when it doesn't touch our bit.
ID3D11DepthStencilState* ProtectFor(ID3D11DepthStencilState* game, int bit)
{
    struct Key
    {
        ID3D11DepthStencilState* s;
        int bit;
        bool operator==(const Key& o) const { return s == o.s && bit == o.bit; }
    };
    struct Hash
    {
        size_t operator()(const Key& k) const { return std::hash<void*>()(k.s) ^ static_cast<size_t>(k.bit); }
    };
    thread_local std::unordered_map<Key, ID3D11DepthStencilState*, Hash> cache;
    const Key key{game, bit};
    const auto hit = cache.find(key);
    if (hit != cache.end())
        return hit->second;
    ID3D11DepthStencilState* p = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_m);
        const auto gk = std::make_pair(game, bit);
        auto it = g_protect.find(gk);
        if (it == g_protect.end())
        {
            D3D11_DEPTH_STENCIL_DESC d{};
            game->GetDesc(&d);
            const UINT8 b = static_cast<UINT8>(1u << bit);
            ID3D11DepthStencilState* made = nullptr;
            if (d.StencilEnable && ((d.StencilWriteMask | d.StencilReadMask) & b) && g_device)
            {
                d.StencilWriteMask = static_cast<UINT8>(d.StencilWriteMask & ~b);
                d.StencilReadMask = static_cast<UINT8>(d.StencilReadMask & ~b);
                g_device->CreateDepthStencilState(&d, &made);
            }
            it = g_protect.emplace(gk, made).first;
        }
        p = it->second;
    }
    cache.emplace(key, p);
    return p;
}

// (under g_m) The game's depth-stencil state with our test added: (state, ref) or (null) when it can't be combined.
// kind: 1 game stencil off, 2 game ALWAYS, 3 game EQUAL.
ID3D11DepthStencilState* Derived(ID3D11DepthStencilState* game, UINT gameRef, int bit, UINT* ref)
{
    if (!game)
        return nullptr;
    const auto key = std::make_pair(game, bit);
    auto it = g_derived.find(key);
    int kind = 0;
    ID3D11DepthStencilState* ours = nullptr;
    D3D11_DEPTH_STENCIL_DESC d{};
    game->GetDesc(&d);
    if (it != g_derived.end())
    {
        ours = it->second.first;
        kind = it->second.second;
    }
    else
    {
        const UINT8 b = static_cast<UINT8>(1u << bit);
        D3D11_DEPTH_STENCIL_DESC o = d;
        auto same = [](const D3D11_DEPTH_STENCILOP_DESC& f, D3D11_COMPARISON_FUNC fn) { return f.StencilFunc == fn; };
        if (!d.StencilEnable)
        {
            kind = 1;
            o.StencilEnable = TRUE;
            o.StencilReadMask = b;
            o.StencilWriteMask = 0;
            o.FrontFace = {D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_COMPARISON_EQUAL};
            o.BackFace = o.FrontFace;
        }
        else if (same(d.FrontFace, D3D11_COMPARISON_ALWAYS) && same(d.BackFace, D3D11_COMPARISON_ALWAYS))
        {
            kind = 2;
            o.StencilReadMask = b;
            o.StencilWriteMask = static_cast<UINT8>(d.StencilWriteMask & ~b);
            o.FrontFace.StencilFunc = o.BackFace.StencilFunc = D3D11_COMPARISON_EQUAL;
        }
        else if (same(d.FrontFace, D3D11_COMPARISON_EQUAL) && same(d.BackFace, D3D11_COMPARISON_EQUAL))
        {
            kind = 3;
            o.StencilReadMask = static_cast<UINT8>(d.StencilReadMask | b);
            o.StencilWriteMask = static_cast<UINT8>(d.StencilWriteMask & ~b);
        }
        if (kind && FAILED(g_device->CreateDepthStencilState(&o, &ours)))
            ours = nullptr, kind = 0;
        g_derived[key] = {ours, kind};
        static int logged = 0;
        if (logged++ < 12)
            BPVR_LOG("nvg lens cut: game depth-stencil state %p: depth %d write %d func %d, stencil %d (read %02X write %02X, front func %d pass op %d, back func %d) "
                     "-> %s",
                     static_cast<void*>(game), d.DepthEnable, d.DepthWriteMask, d.DepthFunc, d.StencilEnable, d.StencilReadMask, d.StencilWriteMask,
                     d.FrontFace.StencilFunc, d.FrontFace.StencilPassOp, d.BackFace.StencilFunc,
                     kind == 1 ? "test added" : kind == 2 ? "ALWAYS -> EQUAL on our bit" : kind == 3 ? "our bit added to its EQUAL" : "can't combine: no cut");
    }
    if (!ours)
        return nullptr;
    const UINT b = 1u << bit;
    *ref = kind == 1 ? 0u : (gameRef & ~b);
    return ours;
}

} // namespace

void SetArgsBuffers(void* a, void* b)
{
    g_args[0].store(a);
    g_args[1].store(b);
}

bool Active()
{
    return settings::kNvgLensCut && !settings::gNvgLearning && settings::gNvgPartCount > 0 && settings::gNvgModelKey &&
           (g_args[0].load() || g_args[1].load());
}

bool IsCutBuffer(ID3D11Buffer* args)
{
    void* p = args;
    return p && (p == g_args[0].load(std::memory_order_relaxed) || p == g_args[1].load(std::memory_order_relaxed));
}

void OnDispatch(ID3D11DeviceContext* c)
{
    if (t_ourDispatch)
        return;
    MarkDirty(c);
}

void Draw(ID3D11DeviceContext* c, ID3D11Buffer* args, UINT offset, IndirectFn original, int aerEye, AroundFn around, void* state)
{
    std::unique_lock<std::mutex> lock(g_m);
    ArgsRes* r = ResFor(args);
    if (!r)
    {
        lock.unlock();
        if (around)
            around(c, 0, state);
        original(c, args, offset);
        if (around)
            around(c, 1, state);
        return;
    }
    const unsigned frame = g_frame.load();
    bool slots = false;
    if (Scope* sc = ScopeFor(c, true)) // (PER-CONTEXT DIRTY FLAG; both exchanged: `|`, not `||`)
        slots = sc->dirty.exchange(false, std::memory_order_relaxed) | (sc->frame.exchange(frame, std::memory_order_relaxed) != frame);
    else
    {
        CtxState& st = StateFor(c);
        slots = st.dirty || st.frame != frame;
        st.dirty = false;
        st.frame = frame;
    }
    ID3D11Buffer* our = r->ours;
    const ArgsRes res = *r;
    lock.unlock();
    if (slots)
    {
        RunSlots(c, res); // (the context's first cut draw of this command list, or after a dispatch on it)
        // (stale parts) a snapshot wanted: this view's args slots, right after the culling that wrote them
        if (g_snapNext.load(std::memory_order_relaxed) < kSnaps)
        {
            const int i = g_snapNext.fetch_add(1);
            if (i < kSnaps && g_snap[i])
            {
                const UINT bytes = std::min<UINT>(res.slots * 20, kSnapBytes);
                const D3D11_BOX box{0, 0, 0, bytes, 1, 1};
                c->CopySubresourceRegion(g_snap[i], 0, 0, 0, 0, args, 0, &box);
                g_snapBytes[i].store(bytes);
                g_snapFrame[i].store(frame);
            }
        }
    }
    // This context's circle in the bound eye target, once per scope.
    int bit = std::clamp(settings::kNvgStencilBit, 0, 7);
    bool circle = false;
    ID3D11DepthStencilView* dsv = nullptr;
    c->OMGetRenderTargets(0, nullptr, &dsv);
    if (dsv)
    {
        if (HasStencil(dsv))
        {
            Scope* s = ScopeFor(c, true);
            if (s && s->dsv == dsv)
            {
                circle = true;
                bit = s->bit;
            }
            else if (s && EyeTarget(dsv) && AnyLensOn(aerEye))
            {
                if (s->dsv) // (a target change we didn't see: that circle can't be reached any more)
                    EndScope(c, s, false);
                D3D11_VIEWPORT vp{};
                UINT nvp = 1;
                c->RSGetViewports(&nvp, &vp);
                int slot = 0;
                {
                    std::lock_guard<std::mutex> slotLock(g_m);
                    slot = SlotOf(dsv);
                }
                if (slot < 0) // (SLOT AGING: should not happen now -- said, not silent)
                {
                    static std::atomic<int> told{0};
                    if (told.fetch_add(1) < 5)
                        BPVR_LOG("nvg lens cut: all %d eye-target counter slots taken (depth view %p): this circle's eye can't be picked on the GPU", kSlots,
                                 static_cast<void*>(dsv));
                }
                if (nvp && vp.Width > 0 && vp.Height > 0)
                {
                    // (ROW TRIM, 2026-12-18: the circle in the eye's full-half frame -- CircleFrame; kept with the scope, so its
                    // clearing at the scope's end draws the same circle)
                    const D3D11_VIEWPORT cvp = CircleFrame(vp);
                    FillCircle(s->cb, cvp, aerEye, slot, DsvWidth(dsv)); // (COLUMN TRIM: the target's width)
                    s->vp = cvp;
                    s->bit = bit;
                    WriteCircle(c, s->cb, s->vp, bit, true);
                    g_lensSlot.store(slot, std::memory_order_relaxed); // (NV ONLY THROUGH THE LENSES: the eye target's counter)
                    s->dsv = dsv;
                    g_open.fetch_add(1, std::memory_order_relaxed);
                    circle = true;
                }
            }
        }
        else
            g_noStencil.fetch_add(1, std::memory_order_relaxed);
        dsv->Release();
    }
    // The game's draw -- the goggles' slots have no instances -- with its stencil kept off our bit.
    ID3D11DepthStencilState* game = nullptr;
    UINT gameRef = 0;
    c->OMGetDepthStencilState(&game, &gameRef);
    ID3D11DepthStencilState* protect = circle && game ? ProtectFor(game, bit) : nullptr;
    if (protect)
        c->OMSetDepthStencilState(protect, gameRef & ~(1u << bit));
    if (around)
        around(c, 0, state); // (GLASS NEAR THE EYE: its copy bound for the game's draw only)
    original(c, args, offset);
    if (around)
        around(c, 1, state);
    if (protect)
        c->OMSetDepthStencilState(game, gameRef);
    // Ours: only the goggles' slots have instances; the stencil test keeps them out of the circle.
    ID3D11DepthStencilState* ours = nullptr;
    UINT ref = 0;
    if (circle)
    {
        lock.lock();
        ours = Derived(game, gameRef, bit, &ref);
        lock.unlock();
        if (!ours)
            g_fallbacks.fetch_add(1, std::memory_order_relaxed);
    }
    if (ours)
        c->OMSetDepthStencilState(ours, ref);
    original(c, our, offset);
    if (ours)
        c->OMSetDepthStencilState(game, gameRef);
    if (game)
        game->Release();
    g_draws.fetch_add(1, std::memory_order_relaxed);
}

void OnClearDsv(ID3D11DeviceContext* c, ID3D11DepthStencilView* dsv, UINT flags)
{
    if (t_own)
        return; // (our own stencil target's clear: NV ONLY THROUGH THE LENSES)
    if (!dsv)
        return;
    if (g_open.load(std::memory_order_relaxed) > 0)
    {
        Scope* s = ScopeFor(c, false);
        if (s && s->dsv == dsv)
            EndScope(c, s, !(flags & D3D11_CLEAR_STENCIL)); // (a stencil clear wipes it anyway)
    }
    // (2026-12-15, review NVGCUT-2: the eye-target test and the tick pass ran on every eye-target clear forever after the
    // first NVG use; now only while the cut can draw -- cut on and an NVG worn, LensSplitDraw's own gate)
    if (!g_made.load(std::memory_order_relaxed) || !settings::kNvgLensCut || !settings::gNvgModelKey || !EyeTarget(dsv))
        return;
    int slot = -1;
    {
        std::lock_guard<std::mutex> lock(g_m);
        slot = SlotOf(dsv);
    }
    if (slot < 0)
        return;
    g_slotNow[slot].fetch_add(1, std::memory_order_relaxed);
    ID3D11UnorderedAccessView* u = g_clearsUav;
    RunCs(c, g_tickCs, &u, 1, g_slotCb[slot], 1); // (the GPU's count for this target: this view's clear)
    g_ticks.fetch_add(1, std::memory_order_relaxed);
}

void OnSetTargets(ID3D11DeviceContext* c, ID3D11DepthStencilView* dsv)
{
    if (t_own)
        return; // (NV ONLY THROUGH THE LENSES: our stencil target bound for one draw)
    if (g_open.load(std::memory_order_relaxed) <= 0)
        return;
    Scope* s = ScopeFor(c, false);
    if (s && s->dsv && s->dsv != dsv)
        EndScope(c, s, true);
}

void OnFinish(ID3D11DeviceContext* c)
{
    EndScopeOf(c, true);
    if (g_made.load(std::memory_order_relaxed))
        MarkDirty(c); // (the next command list starts with a slot pass)
}

void OnExecute(ID3D11DeviceContext* c)
{
    EndScopeOf(c, true);
    if (g_made.load(std::memory_order_relaxed))
        MarkDirty(c);
}

void OnClearState(ID3D11DeviceContext* c)
{
    EndScopeOf(c, true);
    if (g_made.load(std::memory_order_relaxed))
        MarkDirty(c);
}

OtherDraw BeforeOtherDraw(ID3D11DeviceContext* c)
{
    if (t_own || g_open.load(std::memory_order_relaxed) <= 0)
        return {};
    Scope* s = ScopeFor(c, false);
    if (!s || !s->dsv)
        return {};
    ID3D11DepthStencilState* dss = nullptr;
    UINT ref = 0;
    c->OMGetDepthStencilState(&dss, &ref);
    if (!dss)
        return {};
    ID3D11DepthStencilState* p = ProtectFor(dss, s->bit);
    if (!p)
    {
        dss->Release();
        return {};
    }
    c->OMSetDepthStencilState(p, ref & ~(1u << s->bit));
    g_protected.fetch_add(1, std::memory_order_relaxed);
    return {dss, ref};
}

void AfterOtherDraw(ID3D11DeviceContext* c, const OtherDraw& t)
{
    if (!t.game)
        return;
    c->OMSetDepthStencilState(t.game, t.ref);
    t.game->Release();
}

// NV ONLY THROUGH THE LENSES (2026-12-11; user: "rendering only that through our custom lens"). The game's lighting pass
// (one full-screen draw per eye image, no depth target bound -- 20:09 log) switches to its _NV / _THERMAL variant with the
// NVG down. That draw is split: the lens circles written into a stencil target of our own (the eye picked on the GPU like
// the lens cut's), then the normal variant drawn where the stencil is clear and the NV variant inside the circles -- both
// from the same untouched inputs, so any blending the pass does stays right. The game's own draw is not made.
struct SplitDs
{
    ID3D11Texture2D* tex = nullptr;
    ID3D11DepthStencilView* dsv = nullptr;
};
std::map<std::pair<UINT, UINT>, SplitDs> g_splitDs; // by size (under g_m)
ID3D11DepthStencilState* g_splitDss = nullptr;      // depth off, stencil EQUAL on bit 0, no writes
std::atomic<long long> g_splits{0};

ID3D11DepthStencilView* SplitDsv(UINT w, UINT h)
{
    std::lock_guard<std::mutex> lock(g_m);
    SplitDs& s = g_splitDs[{w, h}];
    if (s.dsv || !g_device)
        return s.dsv;
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    if (FAILED(g_device->CreateTexture2D(&d, nullptr, &s.tex)) || !s.tex || FAILED(g_device->CreateDepthStencilView(s.tex, nullptr, &s.dsv)))
    {
        BPVR_ERROR("nv through the lenses: a %ux%u stencil target NOT made", w, h);
        return nullptr;
    }
    if (!g_splitDss)
    {
        D3D11_DEPTH_STENCIL_DESC ds{};
        ds.DepthEnable = FALSE;
        ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        ds.DepthFunc = D3D11_COMPARISON_ALWAYS;
        ds.StencilEnable = TRUE;
        ds.StencilReadMask = 1;
        ds.StencilWriteMask = 0;
        ds.FrontFace = {D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_COMPARISON_EQUAL};
        ds.BackFace = ds.FrontFace;
        g_device->CreateDepthStencilState(&ds, &g_splitDss);
    }
    BPVR_LOG("nv through the lenses: %ux%u stencil target made", w, h);
    return s.dsv;
}


bool LensSplitDraw(ID3D11DeviceContext* c, ID3D11PixelShader* outside, ID3D11PixelShader* inside, UINT count, UINT start, DrawFn original, int aerEye)
{
    if ((!outside && !inside) || !original || !g_made.load(std::memory_order_relaxed) || !settings::kNvgLensCut || !settings::gNvgModelKey)
        return false;
    // AER, THIS EYE'S LENS OFF (2026-12-23, user: "In AER the eye that has an nvg lens turned off is receiving the nvg effect"). One eye a
    // frame: with this frame's eye's lens off, the split was skipped -- and the game's own draw is the NV variant over the whole eye. In
    // two views the split runs whenever either lens is on and the off eye's circle has radius 0 (normal lighting everywhere); here the
    // same: the normal variant over the whole eye while the other eye's lens is on. (Both lenses off: the game's draw, as before.
    // The thermal fill -- outside null -- is the normal scene already: nothing to do.)
    if (!AnyLensOn(aerEye))
    {
        if (aerEye < 0 || !outside || !AnyLensOn(-1))
            return false;
        ID3D11PixelShader* nvPs = nullptr;
        c->PSGetShader(&nvPs, nullptr, nullptr);
        c->PSSetShader(outside, nullptr, 0);
        original(c, count, start); // the whole eye: the normal lighting
        c->PSSetShader(nvPs, nullptr, 0);
        if (nvPs)
            nvPs->Release();
        static std::atomic<bool> toldOff{false};
        if (!toldOff.exchange(true))
            BPVR_LOG("nv through the lenses: AER -- the %s eye's lens is off: its lighting pass drawn normal over the whole eye (2026-12-23)",
                     (aerEye ^ (settings::kNvgLensSwapEyes ? 1 : 0)) == 0 ? "left" : "right");
        g_splits.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    const int slot = g_lensSlot.load(std::memory_order_relaxed);
    if (aerEye < 0 && slot < 0)
        return false; // (two views: no circle written yet -- the eye can't be picked)
    ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* oldDsv = nullptr;
    c->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, &oldDsv);
    auto releaseTargets = [&] {
        for (auto* r : rtvs)
            if (r)
                r->Release();
        if (oldDsv)
            oldDsv->Release();
    };
    D3D11_VIEWPORT vp{};
    UINT nvp = 1;
    c->RSGetViewports(&nvp, &vp);
    UINT w = 0, h = 0;
    if (rtvs[0])
    {
        ID3D11Resource* r = nullptr;
        rtvs[0]->GetResource(&r);
        ID3D11Texture2D* t = nullptr;
        if (r && SUCCEEDED(r->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))) && t)
        {
            D3D11_TEXTURE2D_DESC td{};
            t->GetDesc(&td);
            w = td.Width;
            h = td.Height;
            t->Release();
        }
        if (r)
            r->Release();
    }
    ID3D11DepthStencilView* dsv = (w && h && nvp && vp.Width > 0) ? SplitDsv(w, h) : nullptr;
    if (!dsv || !g_splitDss)
    {
        releaseTargets();
        return false;
    }
    ID3D11PixelShader* nv = nullptr;
    c->PSGetShader(&nv, nullptr, nullptr);
    ID3D11DepthStencilState* gameDss = nullptr;
    UINT gameRef = 0;
    c->OMGetDepthStencilState(&gameDss, &gameRef);
    t_own = true;
    c->ClearDepthStencilView(dsv, D3D11_CLEAR_STENCIL, 1.0f, 0);
    UINT n = 0;
    while (n < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT && rtvs[n])
        ++n;
    c->OMSetRenderTargets(n, rtvs, dsv);
    float cb[kCircleCbFloats];
    const D3D11_VIEWPORT cvp = CircleFrame(vp); // (ROW TRIM, 2026-12-18: the circles in the eye's full-half frame, as the lens cut's)
    FillCircle(cb, cvp, aerEye, std::max(slot, 0), w); // (COLUMN TRIM: the target's width)
    WriteCircle(c, cb, cvp, 0, true); // (bit 0 on inside the lens circles)
    t_own = true;
    c->OMSetDepthStencilState(g_splitDss, 0);
    c->PSSetShader(outside ? outside : nv, nullptr, 0);
    original(c, count, start); // outside the lenses: the normal lighting
    c->OMSetDepthStencilState(g_splitDss, 1);
    c->PSSetShader(inside ? inside : nv, nullptr, 0);
    original(c, count, start); // inside: the game's NV / thermal
    c->OMSetDepthStencilState(gameDss, gameRef);
    c->OMSetRenderTargets(n, rtvs, oldDsv);
    // (2026-12-15, review LS-1: the THERMAL COLOUR FILL call ends on its `inside` shader -- HDRLighting_THERMAL stayed bound
    // into the game's next draws on this context, and hudeye's PSSetShader hook recorded it as the context's shader)
    if (inside && inside != nv)
        c->PSSetShader(nv, nullptr, 0);
    t_own = false;
    if (nv)
        nv->Release();
    if (gameDss)
        gameDss->Release();
    releaseTargets();
    static std::atomic<bool> told{false};
    if (!told.exchange(true))
        BPVR_LOG("nv through the lenses: first split lighting pass (%ux%u, %u target(s), eye from %s)", w, h, n, aerEye >= 0 ? "the alternating eye" : "the GPU view counter");
    g_splits.fetch_add(1, std::memory_order_relaxed);
    return true;
}

// (stale parts, 2026-12-11) The cut is on but no goggle slot was moved for 1.5 s.
bool Stale()
{
    return Active() && g_zeroSince && GetTickCount64() - g_zeroSince >= 1500;
}

int LastMoved()
{
    return g_lastMoved.load();
}

void RequestSnapshot()
{
    if (!g_made.load() || g_snapAsked)
        return;
    for (auto& b : g_snapBytes)
        b.store(0);
    g_snapAsked = g_frame.load();
    g_snapWanted = true;
    g_snapNext.store(0);
}

// Present thread: the args slots {index count, start index} (count > 0) of the views drawn after RequestSnapshot, once
// the copies have reached the GPU and back; false until then.
bool TakeSnapshot(std::vector<std::array<uint32_t, 2>>* out)
{
    if (!g_snapAsked || !g_device)
        return false;
    const unsigned f = g_frame.load();
    if (g_snapNext.load() < kSnaps)
    {
        if (f - g_snapAsked < 90)
            return false;
        g_snapNext.store(kSnaps); // (fewer views than wanted: what was copied)
    }
    for (int i = 0; i < kSnaps; ++i)
        if (g_snapBytes[i].load() && f - g_snapFrame[i].load() < 3)
            return false;
    ID3D11DeviceContext* imm = nullptr;
    g_device->GetImmediateContext(&imm);
    if (!imm)
        return false;
    std::vector<std::array<uint32_t, 2>> slots;
    bool busy = false;
    for (int i = 0; i < kSnaps && !busy; ++i)
    {
        const UINT bytes = g_snapBytes[i].load();
        if (!bytes)
            continue;
        D3D11_MAPPED_SUBRESOURCE m{};
        const HRESULT hr = imm->Map(g_snap[i], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
        {
            busy = true;
            break;
        }
        if (FAILED(hr))
            continue;
        const auto* a = static_cast<const uint32_t*>(m.pData);
        for (UINT s = 0; (s + 1) * 20 <= bytes; ++s)
            if (a[s * 5])
                slots.push_back({a[s * 5], a[s * 5 + 2]});
        imm->Unmap(g_snap[i], 0);
    }
    imm->Release();
    if (busy)
        return false;
    g_snapAsked = 0;
    std::sort(slots.begin(), slots.end());
    slots.erase(std::unique(slots.begin(), slots.end()), slots.end());
    *out = std::move(slots);
    return true;
}

void Frame()
{
    g_frame.fetch_add(1);
    // Last frame's clears per eye target; its K = the most common count of its last 16 frames (the circle's eye rule).
    unsigned idleMask = 0; // (SLOT AGING)
    for (int t = 0; t < kSlots; ++t)
    {
        const int n = g_slotNow[t].exchange(0);
        if (n <= 0)
        {
            if (++g_slotIdle[t] >= kSlotIdleFrames)
                idleMask |= 1u << t;
            continue;
        }
        g_slotIdle[t] = 0;
        g_slotHistory[t][g_slotHistoryAt[t]++ % 16] = n;
        g_slotMin[t] = std::min(g_slotMin[t], n);
        g_slotMax[t] = std::max(g_slotMax[t], n);
        int best = 0, bestCount = 0;
        for (int a : g_slotHistory[t])
        {
            if (a <= 0)
                continue;
            int count = 0;
            for (int b : g_slotHistory[t])
                count += a == b;
            if (count > bestCount)
                best = a, bestCount = count;
        }
        if (best > 0)
            g_slotK[t].store(best);
    }
    // SLOT AGING (above): the slots idle for kSlotIdleFrames freed -- the depth view forgotten, its history and K reset.
    if (idleMask)
    {
        int freed = 0;
        {
            std::lock_guard<std::mutex> lock(g_m);
            for (int t = 0; t < kSlots; ++t)
            {
                if (!(idleMask & (1u << t)))
                    continue;
                g_slotIdle[t] = 0;
                if (!g_slotDsv[t])
                    continue;
                g_slotDsv[t] = nullptr;
                memset(g_slotHistory[t], 0, sizeof(g_slotHistory[t]));
                g_slotHistoryAt[t] = 0;
                g_slotK[t].store(2);
                g_slotMin[t] = 1 << 30;
                g_slotMax[t] = 0;
                int expected = t;
                g_lensSlot.compare_exchange_strong(expected, -1); // (NV ONLY THROUGH THE LENSES: the next circle names its slot again)
                ++freed;
            }
        }
        static int told = 0;
        if (freed && told++ < 20)
            BPVR_LOG("nvg lens cut: %d eye-target counter slot(s) freed (no clear for %d frames: the game re-made its targets, or no NVG)", freed,
                     kSlotIdleFrames);
    }
    // The immediate context: its circle gone, the GPU's view counters back to 0 for the next frame.
    if (g_made.load() && g_device)
    {
        ID3D11DeviceContext* imm = nullptr;
        g_device->GetImmediateContext(&imm);
        if (imm)
        {
            EndScopeOf(imm, true);
            const unsigned f = g_frame.load();
            const unsigned long long t = GetTickCount64();
            // (stale parts) this frame's moved-slot count, copied every 8th frame, read 3+ frames later
            for (int k = 0; k < 3; ++k)
            {
                if (!g_countPending[k] || f - g_countFrame[k] < 3)
                    continue;
                D3D11_MAPPED_SUBRESOURCE m{};
                if (FAILED(imm->Map(g_countStaging[k], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m)))
                    continue;
                const int moved = static_cast<int>(static_cast<const uint32_t*>(m.pData)[8]);
                imm->Unmap(g_countStaging[k], 0);
                g_countPending[k] = false;
                g_lastMoved.store(moved);
                if (moved > 0 || !Active())
                    g_zeroSince = 0;
                else if (!g_zeroSince)
                    g_zeroSince = t;
            }
            if (f % 8 == 0 && !g_countPending[g_countNext] && g_countStaging[g_countNext])
            {
                imm->CopyResource(g_countStaging[g_countNext], g_clears);
                g_countPending[g_countNext] = true;
                g_countFrame[g_countNext] = f;
                g_countNext = (g_countNext + 1) % 3;
            }
            if (g_snapWanted && g_snapNext.load() >= kSnaps)
                g_snapWanted = false; // (all copies recorded: TakeSnapshot reads them)
            ID3D11UnorderedAccessView* u = g_clearsUav;
            RunCs(imm, g_resetCs, &u, 1, nullptr, 1);
            imm->Release();
        }
    }
    static unsigned long long next = 0;
    const unsigned long long now = GetTickCount64();
    if (now < next)
        return;
    next = now + 5000;
    const long long draws = g_draws.exchange(0), passes = g_passes.exchange(0), circles = g_circles.exchange(0), fallbacks = g_fallbacks.exchange(0),
                    noStencil = g_noStencil.exchange(0), cleared = g_cleared.exchange(0), protectedDraws = g_protected.exchange(0),
                    ticks = g_ticks.exchange(0);
    std::string targets;
    for (int t = 0; t < kSlots; ++t)
    {
        if (g_slotMax[t] > 0)
            targets += " | target " + std::to_string(t) + ": " + std::to_string(g_slotMin[t]) + ".." + std::to_string(g_slotMax[t]) + " a frame (K " +
                       std::to_string(g_slotK[t].load()) + ")";
        g_slotMin[t] = 1 << 30;
        g_slotMax[t] = 0;
    }
    if (!Active())
    {
        snprintf(settings::gNvgCutNote, sizeof(settings::gNvgCutNote), "%s",
                 !settings::kNvgLensCut ? "off" : settings::gNvgPartCount <= 0 ? "learn the NVG's parts first (d-pad right)" : "waiting for the draws");
        return;
    }
    snprintf(settings::gNvgCutNote, sizeof(settings::gNvgCutNote), "on: %lld circles, %lld cut draws in 5 s%s", circles, draws,
             fallbacks ? " (some draws not combinable)" : "");
    if (draws)
        BPVR_LOG("nvg lens cut (5 s): %lld cut draws, %lld slot passes, %lld circles written / %lld cleared at scope end, %lld other draws kept off our "
                 "bit, %lld not combinable, %lld on depth targets without stencil; %lld eye-target clears%s; %d scope(s) open; goggle slots cut in the last read frame: %d; NV lighting passes split at the lenses: %lld",
                 draws, passes, circles, cleared, protectedDraws, fallbacks, noStencil, ticks, targets.c_str(), g_open.load(), g_lastMoved.load(), g_splits.exchange(0));
}

} // namespace bpvr::nvgcut
