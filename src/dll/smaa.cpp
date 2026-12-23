#include "smaa.h"

#include "log.h"
#include "settings.h"

#include <d3d11.h>

#include "shaders/smaa_blend_ps.h" // fxc /Fh, see shaders/build_smaa.cmd (after the Windows types)
#include "shaders/smaa_blend_vs.h"
#include "shaders/smaa_edge_ps.h"
#include "shaders/smaa_edge_vs.h"
#include "shaders/smaa_weight_ps.h"
#include "shaders/smaa_weight_vs.h"
#include "third_party/smaa/Textures/AreaTex.h"   // areaTexBytes (MIT, iryoku/smaa)
#include "third_party/smaa/Textures/SearchTex.h" // searchTexBytes

#include <cstring>

// SMAA (settings::kSmaa; 2026-12-10, user: "I guess it's worth trying SMAA" -- MSAA can't be added to the game's deferred
// renderer). At Present, before the sharpening: SMAA 1x (high preset, luma edges) on each eye half rendered this frame,
// from a copy of the back buffer back into it (shaders/smaa_passes.hlsl). Meant with the game's AA off (TAA + SMAA
// only blurs more).

namespace bpvr::smaa {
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
    bool failed = false;
    ID3D11VertexShader* vs[3] = {};
    ID3D11PixelShader* ps[3] = {};
    ID3D11Buffer* constants = nullptr;
    ID3D11SamplerState* linear = nullptr;
    ID3D11SamplerState* point = nullptr;
    ID3D11Texture2D* area = nullptr;
    ID3D11ShaderResourceView* areaView = nullptr;
    ID3D11Texture2D* search = nullptr;
    ID3D11ShaderResourceView* searchView = nullptr;
    // Sized to the back buffer:
    UINT w = 0, h = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    ID3D11Texture2D* copy = nullptr;
    ID3D11ShaderResourceView* copyView = nullptr;
    ID3D11Texture2D* edges = nullptr;
    ID3D11RenderTargetView* edgesRtv = nullptr;
    ID3D11ShaderResourceView* edgesView = nullptr;
    ID3D11Texture2D* blend = nullptr;
    ID3D11RenderTargetView* blendRtv = nullptr;
    ID3D11ShaderResourceView* blendView = nullptr;
    // (the back buffer's cached view, rtvFor / backRtv, REMOVED 2026-12-15, review BB-1: it held a reference to the swap
    // chain's buffer for the session, and DXGI's ResizeBuffers fails while one lives -- made in Draw now, released at its end)
};
Resources g_res;

void ReleaseSized()
{
    SafeRelease(g_res.copyView);
    SafeRelease(g_res.copy);
    SafeRelease(g_res.edgesView);
    SafeRelease(g_res.edgesRtv);
    SafeRelease(g_res.edges);
    SafeRelease(g_res.blendView);
    SafeRelease(g_res.blendRtv);
    SafeRelease(g_res.blend);
    g_res.w = g_res.h = 0;
}

bool MakeLookup(ID3D11Device* d, UINT w, UINT h, DXGI_FORMAT f, const void* bytes, UINT pitch, ID3D11Texture2D** tex, ID3D11ShaderResourceView** view)
{
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = f;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{bytes, pitch, 0};
    return SUCCEEDED(d->CreateTexture2D(&td, &init, tex)) && SUCCEEDED(d->CreateShaderResourceView(*tex, nullptr, view));
}

bool EnsureDevice(ID3D11Device* d)
{
    if (g_res.device == d)
        return !g_res.failed;
    for (int i = 0; i < 3; ++i)
    {
        SafeRelease(g_res.vs[i]);
        SafeRelease(g_res.ps[i]);
    }
    SafeRelease(g_res.constants);
    SafeRelease(g_res.linear);
    SafeRelease(g_res.point);
    SafeRelease(g_res.areaView);
    SafeRelease(g_res.area);
    SafeRelease(g_res.searchView);
    SafeRelease(g_res.search);
    ReleaseSized();
    g_res.device = d;
    D3D11_BUFFER_DESC cb{};
    cb.ByteWidth = 32;
    cb.Usage = D3D11_USAGE_DEFAULT;
    cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    D3D11_SAMPLER_DESC sp = sd;
    sp.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    bool ok = SUCCEEDED(d->CreateVertexShader(g_smaaEdgeVs, sizeof(g_smaaEdgeVs), nullptr, &g_res.vs[0])) &&
              SUCCEEDED(d->CreatePixelShader(g_smaaEdgePs, sizeof(g_smaaEdgePs), nullptr, &g_res.ps[0])) &&
              SUCCEEDED(d->CreateVertexShader(g_smaaWeightVs, sizeof(g_smaaWeightVs), nullptr, &g_res.vs[1])) &&
              SUCCEEDED(d->CreatePixelShader(g_smaaWeightPs, sizeof(g_smaaWeightPs), nullptr, &g_res.ps[1])) &&
              SUCCEEDED(d->CreateVertexShader(g_smaaBlendVs, sizeof(g_smaaBlendVs), nullptr, &g_res.vs[2])) &&
              SUCCEEDED(d->CreatePixelShader(g_smaaBlendPs, sizeof(g_smaaBlendPs), nullptr, &g_res.ps[2])) &&
              SUCCEEDED(d->CreateBuffer(&cb, nullptr, &g_res.constants)) && SUCCEEDED(d->CreateSamplerState(&sd, &g_res.linear)) &&
              SUCCEEDED(d->CreateSamplerState(&sp, &g_res.point));
    ok = ok && MakeLookup(d, AREATEX_WIDTH, AREATEX_HEIGHT, DXGI_FORMAT_R8G8_UNORM, areaTexBytes, AREATEX_PITCH, &g_res.area, &g_res.areaView) &&
         MakeLookup(d, SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT, DXGI_FORMAT_R8_UNORM, searchTexBytes, SEARCHTEX_PITCH, &g_res.search, &g_res.searchView);
    g_res.failed = !ok;
    BPVR_LOG("smaa: shaders and lookup textures %s", ok ? "made" : "FAILED -- off");
    return ok;
}

bool MakeTarget(ID3D11Device* d, UINT w, UINT h, DXGI_FORMAT f, ID3D11Texture2D** tex, ID3D11RenderTargetView** rtv, ID3D11ShaderResourceView** view)
{
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = f;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | (rtv ? D3D11_BIND_RENDER_TARGET : 0);
    if (FAILED(d->CreateTexture2D(&td, nullptr, tex)))
        return false;
    if (rtv && FAILED(d->CreateRenderTargetView(*tex, nullptr, rtv)))
        return false;
    return SUCCEEDED(d->CreateShaderResourceView(*tex, nullptr, view));
}

bool EnsureSized(ID3D11Device* d, const D3D11_TEXTURE2D_DESC& bb)
{
    if (g_res.w != bb.Width || g_res.h != bb.Height || g_res.format != bb.Format || !g_res.copy)
    {
        ReleaseSized();
        g_res.format = bb.Format;
        const bool ok = MakeTarget(d, bb.Width, bb.Height, bb.Format, &g_res.copy, nullptr, &g_res.copyView) &&
                        MakeTarget(d, bb.Width, bb.Height, DXGI_FORMAT_R8G8_UNORM, &g_res.edges, &g_res.edgesRtv, &g_res.edgesView) &&
                        MakeTarget(d, bb.Width, bb.Height, DXGI_FORMAT_R8G8B8A8_UNORM, &g_res.blend, &g_res.blendRtv, &g_res.blendView);
        BPVR_LOG("smaa: targets %ux%u (format %d) %s", bb.Width, bb.Height, bb.Format, ok ? "made" : "FAILED");
        if (!ok)
        {
            ReleaseSized();
            return false;
        }
        g_res.w = bb.Width;
        g_res.h = bb.Height;
    }
    return true;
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
    if (!settings::kSmaa || !device || !context || !backBuffer || !stamp.valid || !stamp.stereo)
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
    if (bb.SampleDesc.Count != 1 || !EnsureSized(device, bb))
        return;
    ID3D11RenderTargetView* backRtv = nullptr; // (BB-1: this frame's view of the back buffer, released at the end)
    if (FAILED(device->CreateRenderTargetView(backBuffer, nullptr, &backRtv)) || !backRtv)
        return;
    // FRAME-SEQUENTIAL (2026-12-19; stamp.fullFrame): the one eye fills the whole back buffer -- the whole copy, one region u 0..1.
    const bool full = stamp.fullFrame;
    if (full)
        n = 1;
    // HALF COPY (2026-12-15, review SC-1): with alternating eye only the half rendered this frame is processed -- only it
    // is copied, with 64 pixels of the other half (the edge search / blend read a little across the seam, as before).
    if (full)
        context->CopyResource(g_res.copy, backBuffer);
    else if (n == 1)
    {
        const UINT hw = bb.Width / 2, margin = hw < 64 ? hw : 64;
        const UINT left = halves[0] == 0 ? 0 : hw - margin, right = halves[0] == 0 ? hw + margin : bb.Width;
        const D3D11_BOX src{left, 0, 0, right, bb.Height, 1};
        context->CopySubresourceRegion(g_res.copy, 0, left, 0, 0, backBuffer, 0, &src);
    }
    else
        context->CopyResource(g_res.copy, backBuffer);
    SavedPipeline saved;
    saved.Take(context);
    const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    context->ClearRenderTargetView(g_res.edgesRtv, zero);
    context->ClearRenderTargetView(g_res.blendRtv, zero);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->IASetInputLayout(nullptr);
    context->GSSetShader(nullptr, nullptr, 0);
    context->HSSetShader(nullptr, nullptr, 0);
    context->DSSetShader(nullptr, nullptr, 0);
    ID3D11SamplerState* samplers[2] = {g_res.linear, g_res.point};
    context->PSSetSamplers(0, 2, samplers);
    context->VSSetConstantBuffers(0, 1, &g_res.constants);
    context->PSSetConstantBuffers(0, 1, &g_res.constants);
    context->RSSetState(nullptr);
    context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
    context->OMSetDepthStencilState(nullptr, 0);
    const float halfW = bb.Width * 0.5f, h = static_cast<float>(bb.Height);
    ID3D11ShaderResourceView* none[5] = {};
    for (int i = 0; i < n; ++i)
    {
        // (FRAME-SEQUENTIAL: u 0..1 and the whole width for a full-frame eye)
        const float c[8] = {1.0f / bb.Width, 1.0f / bb.Height, static_cast<float>(bb.Width), static_cast<float>(bb.Height),
                            full ? 0.0f : 0.5f * halves[i], full ? 1.0f : 0.5f * halves[i] + 0.5f, 0.0f, 0.0f};
        context->UpdateSubresource(g_res.constants, 0, nullptr, c, 0, 0);
        const D3D11_VIEWPORT vp{full ? 0.0f : halfW * halves[i], 0.0f, full ? static_cast<float>(bb.Width) : halfW, h, 0.0f, 1.0f};
        context->RSSetViewports(1, &vp);
        // 1 edges
        context->PSSetShaderResources(0, 5, none);
        context->OMSetRenderTargets(1, &g_res.edgesRtv, nullptr);
        context->VSSetShader(g_res.vs[0], nullptr, 0);
        context->PSSetShader(g_res.ps[0], nullptr, 0);
        context->PSSetShaderResources(0, 1, &g_res.copyView);
        context->Draw(3, 0);
        // 2 weights
        context->OMSetRenderTargets(1, &g_res.blendRtv, nullptr);
        ID3D11ShaderResourceView* weightIn[4] = {nullptr, g_res.edgesView, g_res.areaView, g_res.searchView};
        context->PSSetShaderResources(0, 4, weightIn);
        context->VSSetShader(g_res.vs[1], nullptr, 0);
        context->PSSetShader(g_res.ps[1], nullptr, 0);
        context->Draw(3, 0);
        // 3 blend into the back buffer
        context->OMSetRenderTargets(1, &backRtv, nullptr);
        ID3D11ShaderResourceView* blendIn[5] = {g_res.copyView, nullptr, nullptr, nullptr, g_res.blendView};
        context->PSSetShaderResources(0, 5, blendIn);
        context->VSSetShader(g_res.vs[2], nullptr, 0);
        context->PSSetShader(g_res.ps[2], nullptr, 0);
        context->Draw(3, 0);
    }
    context->PSSetShaderResources(0, 5, none);
    ID3D11Buffer* noCb = nullptr;
    context->VSSetConstantBuffers(0, 1, &noCb);
    saved.GiveBack(context);
    backRtv->Release(); // (BB-1)
    static bool logged = false;
    if (!logged)
    {
        logged = true;
        BPVR_LOG("smaa: first pass (%d half / halves, back buffer %ux%u)", n, bb.Width, bb.Height);
    }
}

} // namespace bpvr::smaa
