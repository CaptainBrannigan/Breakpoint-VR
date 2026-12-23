#include "scopeview.h"

#include "log.h"
#include "settings.h"

#include <d3d11.h>

#include "shaders/scope_view_ps.h" // g_scopeViewPs (fxc /Fh, see shaders/build_scope_view.cmd; after the Windows types)
#include "shaders/scope_view_vs.h" // g_scopeViewVs

#include <cmath>
#include <cstring>

namespace bpvr::scopeview {
namespace {

// Device objects, made once per device; the back buffer's copy / views, per back buffer.
struct Resources
{
    ID3D11Device* device = nullptr;
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11Buffer* constants = nullptr;
    ID3D11SamplerState* sampler = nullptr;
    ID3D11BlendState* blend = nullptr; // alpha blending: the red dot's soft edge (the picture writes alpha 1)
    bool failed = false;
    ID3D11Texture2D* copy = nullptr; // the back buffer as it was (the magnified picture's source)
    ID3D11ShaderResourceView* copyView = nullptr;
    UINT copyW = 0, copyH = 0;
    DXGI_FORMAT copyFormat = DXGI_FORMAT_UNKNOWN;
    // (the back buffer's cached RTVs, rtvFor[3] / rtv[3], REMOVED 2026-12-15 -- BACK BUFFER VIEW PER DRAW, below)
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
    cb.ByteWidth = 128; // Map, Centre, Inverse, Reticle, Params, Centre2, Inverse2, Extra (shaders/scope_view.hlsl)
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
                    SUCCEEDED(device->CreatePixelShader(g_scopeViewPs, sizeof(g_scopeViewPs), nullptr, &g_res.ps)) &&
                    SUCCEEDED(device->CreateBuffer(&cb, nullptr, &g_res.constants)) && SUCCEEDED(device->CreateSamplerState(&sd, &g_res.sampler)) &&
                    SUCCEEDED(device->CreateBlendState(&bd, &g_res.blend));
    g_res.failed = !ok;
    BPVR_LOG("scope view: shaders and states %s", ok ? "made" : "FAILED -- no optic window");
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
    BPVR_LOG("scope view: back buffer copy %ux%u format %d %s", bb.Width, bb.Height, bb.Format, ok ? "made" : "FAILED");
    return ok;
}

// BACK BUFFER VIEW PER DRAW (2026-12-15, review BB-1). Up to 3 render target views on the swap chain's buffers were kept
// for the session; each holds a reference to its buffer, and DXGI's ResizeBuffers fails (DXGI_ERROR_INVALID_CALL) while
// any view of a buffer lives -- so after the first optic in stereo, any later game resize (an options resolution / window
// mode change, a desktop resolution change, a move to another display) failed. The view is now made in Draw and released
// at its end (a view is cheap to make; nothing of the swap chain's is held between frames).
ID3D11RenderTargetView* MakeBackBufferRtv(ID3D11Device* device, ID3D11Texture2D* bb)
{
    ID3D11RenderTargetView* rtv = nullptr;
    if (FAILED(device->CreateRenderTargetView(bb, nullptr, &rtv)))
        return nullptr;
    return rtv;
}

// The immediate context's state the draws touch, taken and given back (as the MOHW mod's lens picture).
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
    ID3D11ShaderResourceView* srv1 = nullptr; // (t1: GAME RETICLE)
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
        c->PSGetShaderResources(1, 1, &srv1);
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
        c->PSSetShaderResources(1, 1, &srv1);
        c->PSSetSamplers(0, 1, &sampler);
        c->PSSetConstantBuffers(0, 1, &cb);
        c->RSSetState(rs);
        c->RSSetViewports(viewportCount, viewports);
        c->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, dsv);
        c->OMSetBlendState(blend, blendFactor, sampleMask);
        c->OMSetDepthStencilState(depth, stencilRef);
        IUnknown* refs[] = {layout, vs, gs, hs, ds, ps, srv, srv1, sampler, cb, rs, dsv, blend, depth};
        for (IUnknown* r : refs)
            if (r)
                r->Release();
        for (ID3D11RenderTargetView* r : rtvs)
            if (r)
                r->Release();
    }
};

// A world point into eye e's half (0..1 uv, v down) by that eye's camera and frustum from the stamp. False behind it.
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

// One eye's constants (shaders/scope_view.hlsl): false when the window isn't in front of that eye.
// box (magnified only): the copy's uv the picture can sample -- see SOURCE REGION COPY in Draw.
// (FRAME-SEQUENTIAL, 2026-12-19: the eye's region of the back buffer is x0..x0 + w in u -- a half, or the whole frame for a
// full-frame eye, whose round marks are then round in angle: its ~square field fills a 16:9 frame)
bool EyeConstants(const vr::FrameStamp& st, int e, float x0, float w, bool full, float halfPxW, float halfPxH, float out[32], bool* magnified,
                  float box[4])
{
    const vr::ScopeStamp& s = st.scope;
    double right[3], up[3];
    for (int k = 0; k < 3; ++k)
    {
        right[k] = s.lens[k] + s.lensRight[k] * s.lensRadius;
        up[k] = s.lens[k] + s.lensUp[k] * s.lensRadius;
    }
    float c[2], r[2], u[2], z[2];
    if (!Project(st, e, s.lens, c) || !Project(st, e, right, r) || !Project(st, e, up, u) || !Project(st, e, s.zero, z))
        return false;
    const float ax = r[0] - c[0], ay = r[1] - c[1], bx = u[0] - c[0], by = u[1] - c[1];
    const float det = ax * by - bx * ay;
    if (std::fabs(det) < 1e-9f)
        return false; // seen edge-on
    const float mag = s.type == 2 ? std::fmax(1.0f, s.mag) : 1.0f;
    const float k = 1.0f - 1.0f / mag;
    // Map: the half's uv -> the back buffer copy's uv, magnified about the zero point.
    out[0] = w / mag;
    out[1] = 1.0f / mag;
    out[2] = x0 + w * z[0] * k;
    out[3] = z[1] * k;
    // Centre, Inverse.
    out[4] = c[0];
    out[5] = c[1];
    out[6] = out[7] = 0.0f;
    out[8] = by / det;
    out[9] = -bx / det;
    out[10] = -ay / det;
    out[11] = ax / det;
    // Reticle: the zero point, the dot's radius (its angular size across the half's horizontal tangents).
    const float* t = st.camTan[e];
    const float dotRadius = std::tan(s.dotMoa / 60.0f * 0.5f * 0.01745329f) / (t[1] - t[0]);
    out[12] = z[0];
    out[13] = z[1];
    out[14] = dotRadius;
    out[15] = s.type == 2 ? 2.0f : 1.0f;
    // Params: uv y per uv x for a round mark; y = the objective below is on.
    out[16] = halfPxH > 0.0f ? halfPxW / halfPxH : 1.0f;
    if (full && t[3] - t[2] > 1e-4f)
        out[16] = (t[1] - t[0]) / (t[3] - t[2]); // (FRAME-SEQUENTIAL: round in angle across the whole frame)
    out[17] = out[18] = out[19] = 0.0f;
    // (Params.z / .w / Extra.x are set below, after the loop that clears 20..31)
    for (int i = 20; i < 32; ++i)
        out[i] = 0.0f;
    // SCOPE TUBE (magnified): the objective lens, tube ahead along the barrel, the same size -- its disc as this eye sees
    // it (Centre2, Inverse2); skipped when it can't be projected (the eyepiece's window still shows).
    if (s.type == 2 && s.tube > 0.001f)
    {
        double oc[3], orr[3], ou[3];
        for (int k = 0; k < 3; ++k)
        {
            oc[k] = s.lens[k] + s.lensFwd[k] * s.tube;
            orr[k] = oc[k] + s.lensRight[k] * s.lensRadius;
            ou[k] = oc[k] + s.lensUp[k] * s.lensRadius;
        }
        float c2[2], r2[2], u2[2];
        if (Project(st, e, oc, c2) && Project(st, e, orr, r2) && Project(st, e, ou, u2))
        {
            const float ax2 = r2[0] - c2[0], ay2 = r2[1] - c2[1], bx2 = u2[0] - c2[0], by2 = u2[1] - c2[1];
            const float det2 = ax2 * by2 - bx2 * ay2;
            if (std::fabs(det2) > 1e-9f)
            {
                out[17] = 1.0f;
                out[20] = c2[0];
                out[21] = c2[1];
                out[24] = by2 / det2;
                out[25] = -bx2 / det2;
                out[26] = -ay2 / det2;
                out[27] = ax2 / det2;
            }
        }
    }
    // GAME RETICLE: the game's reticle in place of the dot / crosshair -- Params.z = 1, Params.w = its half width in uv x
    // (its width in degrees across the half's horizontal tangents), Extra.x = brightness
    if (s.reticleView && s.reticleDeg > 0.01f)
    {
        out[18] = 1.0f;
        out[19] = std::tan(s.reticleDeg * 0.5f * 0.01745329f) / (t[1] - t[0]);
        out[28] = s.reticleGain;
    }
    *magnified = s.type == 2;
    // SOURCE REGION COPY (2026-12-15, review SC-1): the shader samples the copy only inside the window (clip(1 - |st|^2)),
    // at uv * Map.xy + Map.zw. The window = Centre + A * st with |st| <= 1, A's columns (ax, ay) and (bx, by): its bounding
    // box is Centre +- (sqrt(ax^2 + bx^2), sqrt(ay^2 + by^2)), and Map is increasing in both axes, so the box maps to the
    // copy's sampled area directly.
    const float ex = std::sqrt(ax * ax + bx * bx), ey = std::sqrt(ay * ay + by * by);
    box[0] = (c[0] - ex) * out[0] + out[2];
    box[2] = (c[0] + ex) * out[0] + out[2];
    box[1] = (c[1] - ey) * out[1] + out[3];
    box[3] = (c[1] + ey) * out[1] + out[3];
    return true;
}

} // namespace

void Draw(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* backBuffer, const vr::FrameStamp& stamp)
{
    if (!device || !context || !backBuffer || !stamp.valid || !stamp.stereo || stamp.scope.type <= 0)
        return;
    // Which eye is in which half: alternating eye = this frame's eye in sourceHalf (the main view's); else both.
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
    // FRAME-SEQUENTIAL (2026-12-19; stamp.fullFrame): the frame's one eye over the whole back buffer -- region u 0..1, not a half.
    const bool full = stamp.fullFrame;
    float x0s[2] = {}, ws[2] = {};
    for (int i = 0; i < n; ++i)
    {
        x0s[i] = full ? 0.0f : 0.5f * static_cast<float>(halves[i]);
        ws[i] = full ? 1.0f : 0.5f;
    }
    float constants[2][32];
    float boxes[2][4] = {};
    bool any = false, anyMagnified = false, draw[2] = {}, mag[2] = {};
    for (int i = 0; i < n; ++i)
    {
        bool magnified = false;
        if (stamp.camValid[eyes[i]] &&
            EyeConstants(stamp, eyes[i], x0s[i], ws[i], full, full ? static_cast<float>(bb.Width) : halfW, halfH, constants[i], &magnified, boxes[i]))
        {
            draw[i] = true;
            mag[i] = magnified;
            any = true;
            anyMagnified |= magnified;
        }
    }
    if (!any || !EnsureDevice(device))
        return;
    if (anyMagnified && !EnsureCopy(device, bb))
        return;
    ID3D11RenderTargetView* rtv = MakeBackBufferRtv(device, backBuffer); // (BACK BUFFER VIEW PER DRAW: released below)
    if (!rtv)
        return;
    // The picture's source: the frame as the game drew it. SOURCE REGION COPY (2026-12-15, review SC-1: the whole 7680x4320
    // back buffer, ~133 MB read + written, was copied every scoped frame) -- only each magnified eye's sampled box, plus 4
    // pixels for the bilinear filter and the 2x2 quads at the window's edge; the rest of the copy is never sampled.
    for (int i = 0; i < n; ++i)
    {
        if (!draw[i] || !mag[i])
            continue;
        float b[4];
        for (int k = 0; k < 4; ++k) // (kept in range before the conversion: a window near the eye projects huge)
            b[k] = std::isfinite(boxes[i][k]) ? std::fmin(2.0f, std::fmax(-1.0f, boxes[i][k])) : (k < 2 ? -1.0f : 2.0f);
        const LONG x0 = static_cast<LONG>(std::floor(b[0] * bb.Width)) - 4, x1 = static_cast<LONG>(std::ceil(b[2] * bb.Width)) + 4;
        const LONG y0 = static_cast<LONG>(std::floor(b[1] * bb.Height)) - 4, y1 = static_cast<LONG>(std::ceil(b[3] * bb.Height)) + 4;
        const UINT left = static_cast<UINT>(x0 < 0 ? 0 : x0), top = static_cast<UINT>(y0 < 0 ? 0 : y0);
        const UINT right = x1 < 0 ? 0u : (static_cast<UINT>(x1) > bb.Width ? bb.Width : static_cast<UINT>(x1));
        const UINT bottom = y1 < 0 ? 0u : (static_cast<UINT>(y1) > bb.Height ? bb.Height : static_cast<UINT>(y1));
        if (right <= left || bottom <= top)
            continue; // (the window's picture is all outside the image: nothing it samples)
        const D3D11_BOX src{left, top, 0, right, bottom, 1};
        context->CopySubresourceRegion(g_res.copy, 0, left, top, 0, backBuffer, 0, &src);
    }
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
    ID3D11ShaderResourceView* source = anyMagnified ? g_res.copyView : nullptr;
    ID3D11ShaderResourceView* views[2] = {source, reinterpret_cast<ID3D11ShaderResourceView*>(stamp.scope.reticleView)};
    context->PSSetShaderResources(0, 2, views); // (t1: GAME RETICLE, the game's own view -- null = the dot / crosshair)
    context->RSSetState(nullptr);
    context->OMSetBlendState(g_res.blend, nullptr, 0xFFFFFFFFu);
    context->OMSetDepthStencilState(nullptr, 0);
    context->OMSetRenderTargets(1, &rtv, nullptr);
    for (int i = 0; i < n; ++i)
    {
        if (!draw[i])
            continue;
        // (FRAME-SEQUENTIAL: the region x0..x0 + w of the back buffer)
        const D3D11_VIEWPORT viewport{full ? 0.0f : halfW * halves[i], 0.0f, full ? static_cast<float>(bb.Width) : halfW, halfH, 0.0f, 1.0f};
        context->UpdateSubresource(g_res.constants, 0, nullptr, constants[i], 0, 0);
        context->RSSetViewports(1, &viewport);
        context->Draw(3, 0);
    }
    ID3D11ShaderResourceView* none[2] = {};
    context->PSSetShaderResources(0, 2, none);
    saved.GiveBack(context);
    rtv->Release(); // (BACK BUFFER VIEW PER DRAW: no view of the swap chain's buffer outlives the frame)
    static bool logged = false;
    if (!logged)
    {
        logged = true;
        BPVR_LOG("scope view: first draw (%s, %d eye half / halves, back buffer %ux%u)", stamp.scope.type == 2 ? "magnified" : "holographic", n, bb.Width,
                 bb.Height);
    }
}

} // namespace bpvr::scopeview
