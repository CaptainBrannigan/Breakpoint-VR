#include "binoview.h"

#include "log.h"
#include "settings.h"

#include <d3d11.h>

#include "shaders/binoculars_ps.h" // g_binocularsPs (fxc /Fh, see shaders/build_binoculars.cmd; after the Windows types)
#include "shaders/scope_view_vs.h" // g_scopeViewVs: the full-viewport triangle

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace bpvr::binoview {
namespace {

constexpr int kSetBinoculars = 3; // the game's Steam Input action set "Binoculars" (FUNCTION_MAP: GRB.exe+1D4F60's names)

std::atomic<float> g_fov{0.0f};      // the game's camera field now (rad, vertical)
std::atomic<float> g_entryFov{0.0f}; // ... when the binoculars came up (the reference of the zoom steps)
std::atomic<bool> g_active{false};

struct Resources
{
    ID3D11Device* device = nullptr;
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11Buffer* constants = nullptr;
    ID3D11SamplerState* sampler = nullptr;
    ID3D11BlendState* blend = nullptr;
    bool failed = false;
    ID3D11Texture2D* copy = nullptr;
    ID3D11ShaderResourceView* copyView = nullptr;
    UINT copyW = 0, copyH = 0;
    DXGI_FORMAT copyFormat = DXGI_FORMAT_UNKNOWN;
};
Resources g_res;

template <typename T>
void SafeRelease(T*& p)
{
    if (p)
        p->Release();
    p = nullptr;
}

bool EnsureDevice(ID3D11Device* device)
{
    if (g_res.device == device)
        return !g_res.failed;
    SafeRelease(g_res.vs);
    SafeRelease(g_res.ps);
    SafeRelease(g_res.constants);
    SafeRelease(g_res.sampler);
    SafeRelease(g_res.blend);
    SafeRelease(g_res.copyView);
    SafeRelease(g_res.copy);
    g_res.device = device;
    D3D11_BUFFER_DESC cb{};
    cb.ByteWidth = 64; // Map, Centre, Params, Unused (shaders/binoculars.hlsl)
    cb.Usage = D3D11_USAGE_DEFAULT;
    cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    D3D11_BLEND_DESC bd{};
    bd.RenderTarget[0].BlendEnable = TRUE;
    bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
    bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE; // (the back buffer's alpha left as it was)
    bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    const bool ok = SUCCEEDED(device->CreateVertexShader(g_scopeViewVs, sizeof(g_scopeViewVs), nullptr, &g_res.vs)) &&
                    SUCCEEDED(device->CreatePixelShader(g_binocularsPs, sizeof(g_binocularsPs), nullptr, &g_res.ps)) &&
                    SUCCEEDED(device->CreateBuffer(&cb, nullptr, &g_res.constants)) && SUCCEEDED(device->CreateSamplerState(&sd, &g_res.sampler)) &&
                    SUCCEEDED(device->CreateBlendState(&bd, &g_res.blend));
    g_res.failed = !ok;
    BPVR_LOG("binoculars: shaders and states %s", ok ? "made" : "FAILED -- no binocular view");
    return ok;
}

bool EnsureCopy(ID3D11Device* device, const D3D11_TEXTURE2D_DESC& bb)
{
    if (g_res.copy && g_res.copyW == bb.Width && g_res.copyH == bb.Height && g_res.copyFormat == bb.Format)
        return g_res.copyView != nullptr;
    SafeRelease(g_res.copyView);
    SafeRelease(g_res.copy);
    D3D11_TEXTURE2D_DESC d = bb;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.SampleDesc.Count = 1;
    d.SampleDesc.Quality = 0;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    d.CPUAccessFlags = 0;
    d.MiscFlags = 0;
    g_res.copyW = bb.Width;
    g_res.copyH = bb.Height;
    g_res.copyFormat = bb.Format;
    const bool ok = SUCCEEDED(device->CreateTexture2D(&d, nullptr, &g_res.copy)) &&
                    SUCCEEDED(device->CreateShaderResourceView(g_res.copy, nullptr, &g_res.copyView));
    BPVR_LOG("binoculars: back buffer copy %ux%u format %d %s", bb.Width, bb.Height, bb.Format, ok ? "made" : "FAILED");
    return ok;
}

// The immediate context's state the draw touches, taken and given back (as scopeview.cpp's).
struct SavedPipeline
{
    D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11InputLayout* layout = nullptr;
    ID3D11VertexShader* vs = nullptr;
    ID3D11GeometryShader* gs = nullptr;
    ID3D11HullShader* hs = nullptr;
    ID3D11DomainShader* ds = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    ID3D11SamplerState* sampler = nullptr;
    ID3D11Buffer* cb = nullptr;
    ID3D11RasterizerState* rs = nullptr;
    D3D11_VIEWPORT viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    UINT viewportCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* dsv = nullptr;
    ID3D11BlendState* blend = nullptr;
    float blendFactor[4] = {};
    UINT sampleMask = 0;
    ID3D11DepthStencilState* depth = nullptr;
    UINT stencilRef = 0;

    void Take(ID3D11DeviceContext* c)
    {
        c->IAGetPrimitiveTopology(&topology);
        c->IAGetInputLayout(&layout);
        c->VSGetShader(&vs, nullptr, nullptr);
        c->GSGetShader(&gs, nullptr, nullptr);
        c->HSGetShader(&hs, nullptr, nullptr);
        c->DSGetShader(&ds, nullptr, nullptr);
        c->PSGetShader(&ps, nullptr, nullptr);
        c->PSGetShaderResources(0, 1, &srv);
        c->PSGetSamplers(0, 1, &sampler);
        c->PSGetConstantBuffers(0, 1, &cb);
        c->RSGetState(&rs);
        c->RSGetViewports(&viewportCount, viewports);
        c->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, &dsv);
        c->OMGetBlendState(&blend, blendFactor, &sampleMask);
        c->OMGetDepthStencilState(&depth, &stencilRef);
    }

    void GiveBack(ID3D11DeviceContext* c)
    {
        c->IASetPrimitiveTopology(topology);
        c->IASetInputLayout(layout);
        c->VSSetShader(vs, nullptr, 0);
        c->GSSetShader(gs, nullptr, 0);
        c->HSSetShader(hs, nullptr, 0);
        c->DSSetShader(ds, nullptr, 0);
        c->PSSetShader(ps, nullptr, 0);
        c->PSSetShaderResources(0, 1, &srv);
        c->PSSetSamplers(0, 1, &sampler);
        c->PSSetConstantBuffers(0, 1, &cb);
        c->RSSetState(rs);
        c->RSSetViewports(viewportCount, viewports);
        c->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, dsv);
        c->OMSetBlendState(blend, blendFactor, sampleMask);
        c->OMSetDepthStencilState(depth, stencilRef);
        IUnknown* refs[] = {layout, vs, gs, hs, ds, ps, srv, sampler, cb, rs, dsv, blend, depth};
        for (IUnknown* r : refs)
            if (r)
                r->Release();
        for (ID3D11RenderTargetView* r : rtvs)
            if (r)
                r->Release();
    }
};

// A world point into eye e's region (0..1 uv, v down) by that eye's camera and frustum from the stamp (scopeview.cpp's Project).
bool Project(const vr::FrameStamp& st, int e, const double p[3], float uv[2])
{
    const double* c = st.camPos[e];
    const float* ax = st.camAxes[e]; // right, forward, up
    const float* t = st.camTan[e];   // hl, hr, vb, vt
    const double d[3] = {p[0] - c[0], p[1] - c[1], p[2] - c[2]};
    const double x = d[0] * ax[0] + d[1] * ax[1] + d[2] * ax[2];
    const double z = d[0] * ax[3] + d[1] * ax[4] + d[2] * ax[5];
    const double y = d[0] * ax[6] + d[1] * ax[7] + d[2] * ax[8];
    if (z < 0.005 || t[1] - t[0] < 1e-4f || t[3] - t[2] < 1e-4f)
        return false;
    const float tx = static_cast<float>(x / z), ty = static_cast<float>(y / z);
    uv[0] = (tx - t[0]) / (t[1] - t[0]);
    uv[1] = (t[3] - ty) / (t[3] - t[2]);
    return true;
}

// The magnification now: kBinoMag at the field the binoculars opened with, times the game's zoom from there.
float Magnification()
{
    const float f = g_fov.load(std::memory_order_relaxed), f0 = g_entryFov.load(std::memory_order_relaxed);
    float ratio = 1.0f;
    if (f > 0.01f && f0 > 0.01f && f < 3.0f && f0 < 3.0f)
        ratio = std::tan(0.5f * f0) / std::tan(0.5f * f);
    ratio = std::clamp(ratio, 0.25f, 20.0f);
    return std::clamp(settings::kBinoMag * ratio, 1.0f, 60.0f);
}

} // namespace

std::atomic<float> g_ourFov{0.0f}; // (the field stereo.cpp wrote last: never taken back as the game's)

void NoteOurFov(float vfovRad) { g_ourFov.store(vfovRad, std::memory_order_relaxed); }

void NoteGameFov(float vfovRad)
{
    // (2026-12-25: with the render zoom our own field is in the game's range -- 4x of the eyes' ~100 deg is ~30 -- so a frame where
    // the view still held ours from the last update must not become the zoom's reference: a feedback loop.)
    if (std::fabs(vfovRad - g_ourFov.load(std::memory_order_relaxed)) < 0.001f)
        return;
    if (std::isfinite(vfovRad) && vfovRad > 0.005f && vfovRad < 3.0f)
        g_fov.store(vfovRad, std::memory_order_relaxed);
}

float RenderZoom()
{
    // (VULKAN HOST, feature/vulkan: "Magnify the picture" is a Direct3D 11 Present pass -- Draw never runs there -- so the binoculars
    // zoom in the render as with method 0; the setting itself is left as it is)
    const bool magnifyPass = settings::kBinoMethod != 0 && !settings::VulkanHost();
    if (magnifyPass || !g_active.load(std::memory_order_relaxed))
        return 1.0f;
    return Magnification();
}

void Frame(int inputSet)
{
    const bool on = settings::kBino && settings::FirstPersonFeatures() && inputSet == kSetBinoculars;
    const bool was = g_active.load(std::memory_order_relaxed);
    // (2026-12-24 fix, live: the field at the rise was still the on-foot 50 deg -- the game narrows it to 40 a frame or two later --
    // so 4x opened as 5.1x. The reference follows the field for the first 0.3 s, so kBinoMag is the opening zoom.)
    static unsigned long long riseAt = 0;
    const unsigned long long nowMs = GetTickCount64();
    if (on && !was)
    {
        riseAt = nowMs;
        g_entryFov.store(g_fov.load(std::memory_order_relaxed), std::memory_order_relaxed);
        static int logs = 0;
        if (logs++ < 100)
            BPVR_LOG("binoculars: UP (the game's input set 3; its camera field %.1f deg) -- the whole view magnified, %.1fx at the opening field",
                     g_fov.load() * 57.2958f, settings::kBinoMag);
    }
    else if (on && nowMs - riseAt < 300)
        g_entryFov.store(g_fov.load(std::memory_order_relaxed), std::memory_order_relaxed);
    else if (!on && was)
    {
        static int logs = 0;
        if (logs++ < 100)
            BPVR_LOG("binoculars: down (input set %d)", inputSet);
    }
    g_active.store(on, std::memory_order_relaxed);
    // The dashboard note, and the zoom steps in the log.
    static float lastMag = 0.0f;
    if (on)
    {
        const float mag = Magnification();
        snprintf(settings::gBinoNote, sizeof(settings::gBinoNote), "up: %.1fx (the game's field %.1f deg)", mag, g_fov.load() * 57.2958f);
        if (std::fabs(mag - lastMag) > 0.05f)
        {
            static int logs = 0;
            if (lastMag > 0.0f && logs++ < 100)
                BPVR_LOG("binoculars: zoom -> %.1fx (the game's field %.1f deg, opened at %.1f)", mag, g_fov.load() * 57.2958f, g_entryFov.load() * 57.2958f);
            lastMag = mag;
        }
    }
    else
    {
        lastMag = 0.0f;
        snprintf(settings::gBinoNote, sizeof(settings::gBinoNote), "%s", !settings::kBino ? "off" : !settings::FirstPersonFeatures() ? "first person only"
                                                                                              : "waits for the binoculars (d-pad down)");
    }
}

bool Active() { return g_active.load(std::memory_order_relaxed); }

void Draw(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* backBuffer, const vr::FrameStamp& stamp)
{
    if (!device || !context || !backBuffer || !stamp.valid || !stamp.stereo || !Active() || settings::kBinoMethod == 0)
        return; // (Zoom method "In the render": the views' field narrowed instead -- RenderZoom)
    // Which eye is in which region (scopeview.cpp's): alternating eye = this frame's eye in sourceHalf; frame-sequential = the whole
    // frame; else both halves.
    int eyes[2], halves[2], n = 0;
    if (stamp.eye >= 0)
    {
        eyes[n] = stamp.eye;
        halves[n++] = stamp.sourceHalf >= 0 ? stamp.sourceHalf : stamp.eye;
    }
    else
        for (int e = 0; e < 2; ++e)
        {
            eyes[n] = e;
            halves[n++] = e;
        }
    D3D11_TEXTURE2D_DESC bb{};
    backBuffer->GetDesc(&bb);
    const float halfW = bb.Width * 0.5f, halfH = static_cast<float>(bb.Height);
    const bool full = stamp.fullFrame;
    const float mag = Magnification();
    const float k = 1.0f - 1.0f / mag;
    float constants[2][16] = {};
    D3D11_BOX boxes[2] = {};
    bool draw[2] = {}, haveBox[2] = {}, any = false;
    for (int i = 0; i < n; ++i)
    {
        const int e = eyes[i];
        if (!stamp.camValid[e])
            continue;
        const float* t = stamp.camTan[e];
        const float* ax = stamp.camAxes[e];
        // the magnification's centre: where this eye looks straight ahead
        const double ahead[3] = {stamp.camPos[e][0] + ax[3] * 100.0, stamp.camPos[e][1] + ax[4] * 100.0, stamp.camPos[e][2] + ax[5] * 100.0};
        float c[2];
        if (!Project(stamp, e, ahead, c) || t[1] - t[0] < 1e-4f || t[3] - t[2] < 1e-4f)
            continue;
        const float x0 = full ? 0.0f : 0.5f * static_cast<float>(halves[i]), w = full ? 1.0f : 0.5f;
        float* o = constants[i];
        o[0] = w / mag; // Map: the region's uv -> the copy's uv, magnified about the centre
        o[1] = 1.0f / mag;
        o[2] = x0 + w * c[0] * k;
        o[3] = c[1] * k;
        draw[i] = any = true;
        // SOURCE REGION: only the copy's area the magnified region samples -- the region's 0..1 through Map (+4 px for the filter)
        const float u0 = o[2], u1 = o[0] + o[2];
        const float v0 = o[3], v1 = o[1] + o[3];
        auto px = [](float v, UINT size, int pad) {
            const float f = std::isfinite(v) ? std::clamp(v, -1.0f, 2.0f) : 0.0f;
            const long p = static_cast<long>(pad < 0 ? std::floor(f * size) : std::ceil(f * size)) + pad;
            return static_cast<UINT>(std::clamp(p, 0L, static_cast<long>(size)));
        };
        D3D11_BOX& b = boxes[i];
        b.left = px(u0, bb.Width, -4);
        b.right = px(u1, bb.Width, 4);
        b.top = px(v0, bb.Height, -4);
        b.bottom = px(v1, bb.Height, 4);
        b.front = 0;
        b.back = 1;
        haveBox[i] = b.right > b.left && b.bottom > b.top;
    }
    if (!any || !EnsureDevice(device) || !EnsureCopy(device, bb))
        return;
    ID3D11RenderTargetView* rtv = nullptr;
    if (FAILED(device->CreateRenderTargetView(backBuffer, nullptr, &rtv)) || !rtv)
        return; // (a view per draw: none of the swap chain's held between frames -- scopeview.cpp's BACK BUFFER VIEW PER DRAW)
    for (int i = 0; i < n; ++i)
        if (draw[i] && haveBox[i])
            context->CopySubresourceRegion(g_res.copy, 0, boxes[i].left, boxes[i].top, 0, backBuffer, 0, &boxes[i]);
    SavedPipeline saved;
    saved.Take(context);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->IASetInputLayout(nullptr);
    context->VSSetShader(g_res.vs, nullptr, 0);
    context->GSSetShader(nullptr, nullptr, 0);
    context->HSSetShader(nullptr, nullptr, 0);
    context->DSSetShader(nullptr, nullptr, 0);
    context->PSSetShader(g_res.ps, nullptr, 0);
    context->PSSetSamplers(0, 1, &g_res.sampler);
    context->PSSetConstantBuffers(0, 1, &g_res.constants);
    context->PSSetShaderResources(0, 1, &g_res.copyView);
    context->RSSetState(nullptr);
    context->OMSetBlendState(g_res.blend, nullptr, 0xFFFFFFFFu);
    context->OMSetDepthStencilState(nullptr, 0);
    context->OMSetRenderTargets(1, &rtv, nullptr);
    for (int i = 0; i < n; ++i)
    {
        if (!draw[i])
            continue;
        const D3D11_VIEWPORT viewport{full ? 0.0f : halfW * halves[i], 0.0f, full ? static_cast<float>(bb.Width) : halfW, halfH, 0.0f, 1.0f};
        context->UpdateSubresource(g_res.constants, 0, nullptr, constants[i], 0, 0);
        context->RSSetViewports(1, &viewport);
        context->Draw(3, 0);
    }
    ID3D11ShaderResourceView* none = nullptr;
    context->PSSetShaderResources(0, 1, &none);
    saved.GiveBack(context);
    rtv->Release();
    static bool logged = false;
    if (!logged)
    {
        logged = true;
        BPVR_LOG("binoculars: first draw (%d eye region(s), back buffer %ux%u, %s, %.1fx)", n, bb.Width, bb.Height, full ? "full frame" : "halves", mag);
    }
}

} // namespace bpvr::binoview
