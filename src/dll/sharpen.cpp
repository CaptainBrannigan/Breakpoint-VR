#include "sharpen.h"

#include "log.h"
#include "settings.h"

#include <d3d11.h>

#include "fs.h" // (FRAME SYNTHESIS, 2026-12-19: the back buffer's alpha kept while it is wanted)

#include "shaders/sharpen_ps.h" // g_sharpenPs (fxc /Fh, see shaders/build_sharpen.cmd; after the Windows types)
#include "shaders/sharpen_vs.h" // g_sharpenVs

#include <cmath>
#include <cstring>

// VR SHARPENING (settings::kVrSharpen; 2026-12-10, user: in stereo the AA "blurs a bit too much"). At Present, before the
// frame goes to SteamVR: a copy of the back buffer, then each eye half rendered this frame drawn back through AMD CAS's
// 5-tap contrast-adaptive sharpen (shaders/sharpen.hlsl), its samples kept inside its own half. With alternating eye
// only the half rendered this frame (the other one is last frame's, already sharpened).

namespace bpvr::sharpen {
namespace {

template <typename T>
void SafeRelease(T*& p)
{
    if (p)
        p->Release();
    p = nullptr;
}

struct Resources
{
    ID3D11Device* device = nullptr;
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11Buffer* constants = nullptr;
    ID3D11SamplerState* sampler = nullptr;
    bool failed = false;
    ID3D11Texture2D* copy = nullptr;
    ID3D11ShaderResourceView* copyView = nullptr;
    UINT copyW = 0, copyH = 0;
    DXGI_FORMAT copyFormat = DXGI_FORMAT_UNKNOWN;
    // (the back buffer's cached view, rtvFor / rtv, REMOVED 2026-12-15, review BB-1: it held a reference to the swap chain's
    // buffer for the session, and DXGI's ResizeBuffers fails while one lives -- made in Draw now, released at its end)
};
Resources g_res;

bool EnsureDevice(ID3D11Device* device)
{
    if (g_res.device == device)
        return !g_res.failed;
    SafeRelease(g_res.vs);
    SafeRelease(g_res.ps);
    SafeRelease(g_res.constants);
    SafeRelease(g_res.sampler);
    SafeRelease(g_res.copyView);
    SafeRelease(g_res.copy);
    g_res.device = device;
    D3D11_BUFFER_DESC cb{};
    cb.ByteWidth = 32;
    cb.Usage = D3D11_USAGE_DEFAULT;
    cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    const bool ok = SUCCEEDED(device->CreateVertexShader(g_sharpenVs, sizeof(g_sharpenVs), nullptr, &g_res.vs)) &&
                    SUCCEEDED(device->CreatePixelShader(g_sharpenPs, sizeof(g_sharpenPs), nullptr, &g_res.ps)) &&
                    SUCCEEDED(device->CreateBuffer(&cb, nullptr, &g_res.constants)) && SUCCEEDED(device->CreateSamplerState(&sd, &g_res.sampler));
    g_res.failed = !ok;
    BPVR_LOG("vr sharpening: shaders %s", ok ? "made" : "FAILED -- off");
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
    return SUCCEEDED(device->CreateTexture2D(&d, nullptr, &g_res.copy)) && SUCCEEDED(device->CreateShaderResourceView(g_res.copy, nullptr, &g_res.copyView));
}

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

} // namespace

void Draw(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* backBuffer, const vr::FrameStamp& stamp)
{
    const float amount = settings::kVrSharpen;
    if (amount <= 0.001f || !device || !context || !backBuffer || !stamp.valid || !stamp.stereo)
        return;
    int halves[2], n = 0;
    if (stamp.eye >= 0)
        halves[n++] = stamp.sourceHalf >= 0 ? stamp.sourceHalf : stamp.eye;
    else
    {
        halves[n++] = 0;
        halves[n++] = 1;
    }
    if (!EnsureDevice(device))
        return;
    D3D11_TEXTURE2D_DESC bb{};
    backBuffer->GetDesc(&bb);
    if (bb.SampleDesc.Count != 1 || !EnsureCopy(device, bb))
        return;
    ID3D11RenderTargetView* rtv = nullptr; // (BB-1: this frame's view of the back buffer, released at the end)
    if (FAILED(device->CreateRenderTargetView(backBuffer, nullptr, &rtv)) || !rtv)
        return;
    // FRAME-SEQUENTIAL (2026-12-19; stamp.fullFrame): the one eye fills the whole back buffer -- one region, x 0..1, no half.
    const bool full = stamp.fullFrame;
    // HALF COPY (2026-12-15, review SC-1): with alternating eye only the half rendered this frame is sharpened, and the
    // shader clamps its samples to that half -- only it is copied.
    if (full)
        context->CopyResource(g_res.copy, backBuffer);
    else if (n == 1)
    {
        const UINT hw = bb.Width / 2;
        const UINT left = halves[0] == 0 ? 0 : hw, right = halves[0] == 0 ? hw : bb.Width;
        const D3D11_BOX src{left, 0, 0, right, bb.Height, 1};
        context->CopySubresourceRegion(g_res.copy, 0, left, 0, 0, backBuffer, 0, &src);
    }
    else
        context->CopyResource(g_res.copy, backBuffer);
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
    context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
    context->OMSetDepthStencilState(nullptr, 0);
    context->OMSetRenderTargets(1, &rtv, nullptr);
    const float halfW = bb.Width * 0.5f, h = static_cast<float>(bb.Height);
    if (full)
        n = 1;
    for (int i = 0; i < n; ++i)
    {
        const float texel = 1.0f / static_cast<float>(bb.Width);
        // (FRAME-SEQUENTIAL: the region x0..x1 -- the whole frame, else the half)
        const float x0 = full ? 0.0f : 0.5f * halves[i], w = full ? 1.0f : 0.5f;
        // (FRAME SYNTHESIS, 2026-12-19: Half.z = 1 keeps the back buffer's alpha -- the synthesis's HUD mask -- while it is wanted)
        const float c[8] = {texel, 1.0f / h, amount, std::fmax(0.0f, settings::kVrSharpenLimit), x0 + 0.5f * texel, x0 + w - 0.5f * texel,
                            fs::Wanted() ? 1.0f : 0.0f, 0.0f};
        context->UpdateSubresource(g_res.constants, 0, nullptr, c, 0, 0);
        const D3D11_VIEWPORT vp{full ? 0.0f : halfW * halves[i], 0.0f, full ? static_cast<float>(bb.Width) : halfW, h, 0.0f, 1.0f};
        context->RSSetViewports(1, &vp);
        context->Draw(3, 0);
    }
    ID3D11ShaderResourceView* none = nullptr;
    context->PSSetShaderResources(0, 1, &none);
    saved.GiveBack(context);
    rtv->Release(); // (BB-1)
    static bool logged = false;
    if (!logged)
    {
        logged = true;
        BPVR_LOG("vr sharpening: first pass (%.2f, %d half / halves, back buffer %ux%u)", amount, n, bb.Width, bb.Height);
    }
}

} // namespace bpvr::sharpen
