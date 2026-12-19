#include "overlay.h"

#include "log.h"
#include "mem.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_6.h>

#include "shaders/overlay_ps.h" // g_overlayPs (fxc /Fh: build.ps1; after the Windows types)
#include "shaders/overlay_vs.h" // g_overlayVs

#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <new>
#include <vector>

namespace bpai::overlay {

namespace {

using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
constexpr int kPresentSlot = 8; // IDXGISwapChain::Present (IUnknown 3, IDXGIObject 4, IDXGIDeviceSubObject 1)

template <typename T> void SafeRelease(T*& p)
{
    if (p)
        p->Release();
    p = nullptr;
}

// ---- install state (UI thread, except the atomics) ----
std::atomic<PresentFn> g_real{nullptr};
void** g_table = nullptr; // the swap chain class's function table (from the throwaway swap chain)
std::atomic<bool> g_installed{false}, g_stopping{false}, g_suppressed{false};
std::atomic<int> g_inPresent{0};
std::atomic<HWND> g_hwnd{nullptr};
std::atomic<ULONGLONG> g_lastPresent{0}, g_lastDrawn{0};
std::atomic<int> g_bufW{0}, g_bufH{0};
IDXGISwapChain* g_dummy = nullptr;
ID3D11Device* g_dummyDevice = nullptr;
HWND g_dummyWindow = nullptr;

// ---- the frame the UI thread hands over ----
SRWLOCK g_frameLock = SRWLOCK_INIT;
struct Frame
{
    std::vector<uint8_t> pixels;
    int w = 0, h = 0, x = 0, y = 0, cw = 0, ch = 0;
    uint64_t seq = 0;
    bool show = false;
} g_frame;
std::atomic<bool> g_ptrShow{false};
std::atomic<float> g_ptrX{0.0f}, g_ptrY{0.0f}, g_ptrSize{24.0f};

// ---- GPU objects (render thread only) ----
constexpr int kPtrSize = 32;
struct Gpu
{
    ID3D11Device* device = nullptr; // (identity only: our objects keep it alive)
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11Buffer* cb = nullptr;
    ID3D11SamplerState* sampler = nullptr;
    ID3D11BlendState* blend = nullptr;
    ID3D11RasterizerState* raster = nullptr;
    ID3D11DepthStencilState* depth = nullptr;
    ID3D11Texture2D* menuTex = nullptr;
    ID3D11ShaderResourceView* menuSrv = nullptr;
    int menuW = 0, menuH = 0;
    uint64_t menuSeq = 0;
    ID3D11Texture2D* ptrTex = nullptr;
    ID3D11ShaderResourceView* ptrSrv = nullptr;
    bool failed = false;
    // output encoding (0 plain, 1 sRGB, 2 scRGB, 3 HDR10) for the back buffer format, looked at again every 5 s
    DXGI_FORMAT encFormat = DXGI_FORMAT_UNKNOWN;
    IDXGISwapChain* encChain = nullptr;
    int encoding = 0;
    ULONGLONG encTick = 0;
    void ReleaseAll()
    {
        SafeRelease(vs);
        SafeRelease(ps);
        SafeRelease(cb);
        SafeRelease(sampler);
        SafeRelease(blend);
        SafeRelease(raster);
        SafeRelease(depth);
        SafeRelease(menuSrv);
        SafeRelease(menuTex);
        SafeRelease(ptrSrv);
        SafeRelease(ptrTex);
        device = nullptr;
        menuW = menuH = 0;
        menuSeq = 0;
        failed = false;
    }
} g_gpu;

char g_note[200] = "In-game menu: waiting for the game window";

void SetNote(const char* fmt, ...)
{
    char b[200];
    va_list a;
    va_start(a, fmt);
    vsnprintf(b, sizeof(b), fmt, a);
    va_end(a);
    AcquireSRWLockExclusive(&g_frameLock);
    memcpy(g_note, b, sizeof(g_note));
    ReleaseSRWLockExclusive(&g_frameLock);
}

// The pointer: a white arrow with a dark rim, 4x4 supersampled, straight (not premultiplied) alpha.
void MakePointer(std::vector<uint32_t>* px)
{
    static const float poly[][2] = {{1.5f, 1.5f}, {1.5f, 25.0f}, {7.5f, 19.5f}, {11.5f, 28.0f}, {15.5f, 26.3f}, {11.6f, 18.0f}, {19.5f, 18.0f}};
    const int n = static_cast<int>(sizeof(poly) / sizeof(poly[0]));
    auto inside = [&](float x, float y) {
        bool in = false;
        for (int i = 0, j = n - 1; i < n; j = i++)
            if ((poly[i][1] > y) != (poly[j][1] > y) &&
                x < (poly[j][0] - poly[i][0]) * (y - poly[i][1]) / (poly[j][1] - poly[i][1]) + poly[i][0])
                in = !in;
        return in;
    };
    auto edgeDist = [&](float x, float y) {
        float best = 1e9f;
        for (int i = 0, j = n - 1; i < n; j = i++)
        {
            const float ax = poly[j][0], ay = poly[j][1], bx = poly[i][0], by = poly[i][1];
            const float dx = bx - ax, dy = by - ay;
            float t = ((x - ax) * dx + (y - ay) * dy) / (dx * dx + dy * dy);
            t = t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
            const float ex = ax + t * dx - x, ey = ay + t * dy - y;
            best = std::fmin(best, std::sqrt(ex * ex + ey * ey));
        }
        return best;
    };
    px->assign(kPtrSize * kPtrSize, 0);
    for (int y = 0; y < kPtrSize; ++y)
        for (int x = 0; x < kPtrSize; ++x)
        {
            int fill = 0, rim = 0;
            for (int sy = 0; sy < 4; ++sy)
                for (int sx = 0; sx < 4; ++sx)
                {
                    const float fx = x + (sx + 0.5f) / 4.0f, fy = y + (sy + 0.5f) / 4.0f;
                    if (inside(fx, fy))
                        ++fill;
                    else if (edgeDist(fx, fy) < 1.6f)
                        ++rim;
                }
            const int cover = fill + rim;
            if (!cover)
                continue;
            const uint32_t a = static_cast<uint32_t>(cover * 255 / 16);
            const uint32_t c = static_cast<uint32_t>(fill * 255 / cover); // white over the dark rim
            const uint32_t dark = 20;
            const uint32_t v = c + dark * (255 - c) / 255;
            (*px)[y * kPtrSize + x] = (a << 24) | (v << 16) | (v << 8) | v; // B8G8R8A8: B, G, R, A in memory
        }
}

bool EnsureGpu(ID3D11Device* dev)
{
    if (g_gpu.device == dev)
        return !g_gpu.failed;
    if (g_gpu.device)
        BPAI_LOG("in-game menu: the game's D3D11 device changed: making the menu's objects again");
    g_gpu.ReleaseAll();
    g_gpu.device = dev;
    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = 48;
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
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
    bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
    bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    D3D11_DEPTH_STENCIL_DESC dd{};
    dd.DepthEnable = FALSE;
    dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    dd.DepthFunc = D3D11_COMPARISON_ALWAYS;
    dd.StencilEnable = FALSE;
    std::vector<uint32_t> ptr;
    MakePointer(&ptr);
    D3D11_TEXTURE2D_DESC td{};
    td.Width = td.Height = kPtrSize;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{ptr.data(), kPtrSize * 4, 0};
    const bool ok = SUCCEEDED(dev->CreateVertexShader(g_overlayVs, sizeof(g_overlayVs), nullptr, &g_gpu.vs)) &&
                    SUCCEEDED(dev->CreatePixelShader(g_overlayPs, sizeof(g_overlayPs), nullptr, &g_gpu.ps)) &&
                    SUCCEEDED(dev->CreateBuffer(&cbd, nullptr, &g_gpu.cb)) && SUCCEEDED(dev->CreateSamplerState(&sd, &g_gpu.sampler)) &&
                    SUCCEEDED(dev->CreateBlendState(&bd, &g_gpu.blend)) && SUCCEEDED(dev->CreateRasterizerState(&rd, &g_gpu.raster)) &&
                    SUCCEEDED(dev->CreateDepthStencilState(&dd, &g_gpu.depth)) && SUCCEEDED(dev->CreateTexture2D(&td, &init, &g_gpu.ptrTex)) &&
                    SUCCEEDED(dev->CreateShaderResourceView(g_gpu.ptrTex, nullptr, &g_gpu.ptrSrv));
    if (!ok)
    {
        g_gpu.ReleaseAll();
        g_gpu.device = dev;
        g_gpu.failed = true;
        BPAI_ERROR("in-game menu: its D3D11 objects could not be made on the game's device: the menu stays hidden");
        SetNote("In-game menu: not available (its D3D11 objects could not be made on the game's device)");
        return false;
    }
    BPAI_LOG("in-game menu: D3D11 objects made on the game's device (feature level 0x%X)", static_cast<unsigned>(dev->GetFeatureLevel()));
    return true;
}

// The back buffer's encoding: sRGB / scRGB formats by their format, a 10-bit buffer as HDR10 when its display is in HDR.
int Encoding(IDXGISwapChain* sc, DXGI_FORMAT f)
{
    const ULONGLONG now = GetTickCount64();
    if (f == g_gpu.encFormat && sc == g_gpu.encChain && now - g_gpu.encTick < 5000)
        return g_gpu.encoding;
    int enc = 0;
    switch (f)
    {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: enc = 1; break;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: enc = 2; break;
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    {
        IDXGIOutput* out = nullptr;
        if (SUCCEEDED(sc->GetContainingOutput(&out)) && out)
        {
            IDXGIOutput6* out6 = nullptr;
            if (SUCCEEDED(out->QueryInterface(__uuidof(IDXGIOutput6), reinterpret_cast<void**>(&out6))) && out6)
            {
                DXGI_OUTPUT_DESC1 d{};
                if (SUCCEEDED(out6->GetDesc1(&d)) && d.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020)
                    enc = 3;
                out6->Release();
            }
            out->Release();
        }
        break;
    }
    default: break;
    }
    if (enc != g_gpu.encoding || f != g_gpu.encFormat)
        BPAI_LOG("in-game menu: back buffer format %d -> %s", static_cast<int>(f),
                 enc == 3 ? "HDR10 (PQ)" : enc == 2 ? "scRGB" : enc == 1 ? "sRGB" : "plain");
    g_gpu.encFormat = f;
    g_gpu.encChain = sc;
    g_gpu.encoding = enc;
    g_gpu.encTick = now;
    return enc;
}

// Everything our draw touches, saved first and put back after (the imgui DX11 backend's list, plus the render targets,
// the hull / domain shaders and the predicate).
struct SavedState
{
    static constexpr UINT kMaxInst = 256;
    UINT scissorCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE, viewportCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_RECT scissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    D3D11_VIEWPORT viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    ID3D11RasterizerState* raster = nullptr;
    ID3D11BlendState* blend = nullptr;
    FLOAT blendFactor[4] = {};
    UINT sampleMask = 0, stencilRef = 0;
    ID3D11DepthStencilState* depth = nullptr;
    ID3D11ShaderResourceView* psSrv = nullptr;
    ID3D11SamplerState* psSampler = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11VertexShader* vs = nullptr;
    ID3D11GeometryShader* gs = nullptr;
    ID3D11HullShader* hs = nullptr;
    ID3D11DomainShader* ds = nullptr;
    UINT psInstCount = kMaxInst, vsInstCount = kMaxInst, gsInstCount = kMaxInst, hsInstCount = kMaxInst, dsInstCount = kMaxInst;
    ID3D11ClassInstance* psInst[kMaxInst] = {};
    ID3D11ClassInstance* vsInst[kMaxInst] = {};
    ID3D11ClassInstance* gsInst[kMaxInst] = {};
    ID3D11ClassInstance* hsInst[kMaxInst] = {};
    ID3D11ClassInstance* dsInst[kMaxInst] = {};
    ID3D11Buffer* vsCb = nullptr;
    ID3D11Buffer* psCb = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11InputLayout* layout = nullptr;
    ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* dsv = nullptr;
    ID3D11Predicate* predicate = nullptr;
    BOOL predicateValue = FALSE;

    void Take(ID3D11DeviceContext* c)
    {
        c->RSGetScissorRects(&scissorCount, scissors);
        c->RSGetViewports(&viewportCount, viewports);
        c->RSGetState(&raster);
        c->OMGetBlendState(&blend, blendFactor, &sampleMask);
        c->OMGetDepthStencilState(&depth, &stencilRef);
        c->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, &dsv);
        c->PSGetShaderResources(0, 1, &psSrv);
        c->PSGetSamplers(0, 1, &psSampler);
        c->PSGetShader(&ps, psInst, &psInstCount);
        c->VSGetShader(&vs, vsInst, &vsInstCount);
        c->GSGetShader(&gs, gsInst, &gsInstCount);
        c->HSGetShader(&hs, hsInst, &hsInstCount);
        c->DSGetShader(&ds, dsInst, &dsInstCount);
        c->VSGetConstantBuffers(0, 1, &vsCb);
        c->PSGetConstantBuffers(0, 1, &psCb);
        c->IAGetPrimitiveTopology(&topology);
        c->IAGetInputLayout(&layout);
        c->GetPredication(&predicate, &predicateValue);
    }

    void Restore(ID3D11DeviceContext* c)
    {
        c->RSSetScissorRects(scissorCount, scissors);
        c->RSSetViewports(viewportCount, viewports);
        c->RSSetState(raster);
        c->OMSetBlendState(blend, blendFactor, sampleMask);
        c->OMSetDepthStencilState(depth, stencilRef);
        // (only as many render target slots as were bound: binding all 8 could unbind UAVs in the higher slots)
        UINT n = 0;
        for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
            if (rtvs[i])
                n = i + 1;
        c->OMSetRenderTargets(n, rtvs, dsv);
        c->PSSetShaderResources(0, 1, &psSrv);
        c->PSSetSamplers(0, 1, &psSampler);
        c->PSSetShader(ps, psInst, psInstCount);
        c->VSSetShader(vs, vsInst, vsInstCount);
        c->GSSetShader(gs, gsInst, gsInstCount);
        c->HSSetShader(hs, hsInst, hsInstCount);
        c->DSSetShader(ds, dsInst, dsInstCount);
        c->VSSetConstantBuffers(0, 1, &vsCb);
        c->PSSetConstantBuffers(0, 1, &psCb);
        c->IASetPrimitiveTopology(topology);
        c->IASetInputLayout(layout);
        c->SetPredication(predicate, predicateValue);
        ReleaseAll();
    }

    void ReleaseAll()
    {
        SafeRelease(raster);
        SafeRelease(blend);
        SafeRelease(depth);
        for (ID3D11RenderTargetView*& r : rtvs)
            SafeRelease(r);
        SafeRelease(dsv);
        SafeRelease(psSrv);
        SafeRelease(psSampler);
        SafeRelease(ps);
        SafeRelease(vs);
        SafeRelease(gs);
        SafeRelease(hs);
        SafeRelease(ds);
        for (UINT i = 0; i < psInstCount; ++i)
            SafeRelease(psInst[i]);
        for (UINT i = 0; i < vsInstCount; ++i)
            SafeRelease(vsInst[i]);
        for (UINT i = 0; i < gsInstCount; ++i)
            SafeRelease(gsInst[i]);
        for (UINT i = 0; i < hsInstCount; ++i)
            SafeRelease(hsInst[i]);
        for (UINT i = 0; i < dsInstCount; ++i)
            SafeRelease(dsInst[i]);
        SafeRelease(vsCb);
        SafeRelease(psCb);
        SafeRelease(layout);
        SafeRelease(predicate);
    }
};

bool DrawQuad(ID3D11DeviceContext* ctx, ID3D11ShaderResourceView* srv, float x0, float y0, float x1, float y1, float bufW, float bufH,
              float opacity, bool texAlpha, int encoding)
{
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx->Map(g_gpu.cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
        return false;
    float* c = static_cast<float*>(m.pData);
    c[0] = x0 / bufW * 2.0f - 1.0f;
    c[1] = 1.0f - y0 / bufH * 2.0f;
    c[2] = x1 / bufW * 2.0f - 1.0f;
    c[3] = 1.0f - y1 / bufH * 2.0f;
    c[4] = 0.0f;
    c[5] = 0.0f;
    c[6] = 1.0f;
    c[7] = 1.0f;
    c[8] = opacity;
    c[9] = texAlpha ? 1.0f : 0.0f;
    c[10] = static_cast<float>(encoding);
    c[11] = 200.0f; // HDR paper white (nits)
    ctx->Unmap(g_gpu.cb, 0);
    ctx->PSSetShaderResources(0, 1, &srv);
    ctx->Draw(4, 0);
    return true;
}

void DrawMenu(IDXGISwapChain* sc, ID3D11Device* dev, ID3D11DeviceContext* ctx)
{
    // The latest menu image, uploaded when it changed.
    int fx = 0, fy = 0, fw = 0, fh = 0, cw = 0, ch = 0;
    bool show = false;
    AcquireSRWLockShared(&g_frameLock);
    show = g_frame.show && g_frame.w > 0 && g_frame.h > 0;
    if (show)
    {
        fx = g_frame.x;
        fy = g_frame.y;
        fw = g_frame.w;
        fh = g_frame.h;
        cw = g_frame.cw;
        ch = g_frame.ch;
        if (g_frame.seq != g_gpu.menuSeq || !g_gpu.menuTex)
        {
            if (!g_gpu.menuTex || g_gpu.menuW != fw || g_gpu.menuH != fh)
            {
                SafeRelease(g_gpu.menuSrv);
                SafeRelease(g_gpu.menuTex);
                D3D11_TEXTURE2D_DESC td{};
                td.Width = static_cast<UINT>(fw);
                td.Height = static_cast<UINT>(fh);
                td.MipLevels = td.ArraySize = 1;
                td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                td.SampleDesc.Count = 1;
                td.Usage = D3D11_USAGE_DYNAMIC;
                td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                if (FAILED(dev->CreateTexture2D(&td, nullptr, &g_gpu.menuTex)) ||
                    FAILED(dev->CreateShaderResourceView(g_gpu.menuTex, nullptr, &g_gpu.menuSrv)))
                {
                    SafeRelease(g_gpu.menuSrv);
                    SafeRelease(g_gpu.menuTex);
                    ReleaseSRWLockShared(&g_frameLock);
                    return;
                }
                g_gpu.menuW = fw;
                g_gpu.menuH = fh;
            }
            D3D11_MAPPED_SUBRESOURCE m{};
            if (SUCCEEDED(ctx->Map(g_gpu.menuTex, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
            {
                const uint8_t* src = g_frame.pixels.data();
                uint8_t* dst = static_cast<uint8_t*>(m.pData);
                for (int row = 0; row < fh; ++row)
                    memcpy(dst + static_cast<size_t>(row) * m.RowPitch, src + static_cast<size_t>(row) * fw * 4, static_cast<size_t>(fw) * 4);
                ctx->Unmap(g_gpu.menuTex, 0);
                g_gpu.menuSeq = g_frame.seq;
            }
        }
    }
    ReleaseSRWLockShared(&g_frameLock);
    if (!show || !g_gpu.menuSrv || cw <= 0 || ch <= 0)
        return;

    ID3D11Texture2D* back = nullptr;
    if (FAILED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back))) || !back)
        return;
    D3D11_TEXTURE2D_DESC bd{};
    back->GetDesc(&bd);
    ID3D11RenderTargetView* rtv = nullptr;
    if (FAILED(dev->CreateRenderTargetView(back, nullptr, &rtv)) || !rtv)
    {
        static bool said = false;
        if (!said)
        {
            said = true;
            BPAI_ERROR("in-game menu: no render target view on the back buffer (format %d): the menu stays hidden", static_cast<int>(bd.Format));
        }
        back->Release();
        return;
    }
    const int encoding = Encoding(sc, bd.Format);
    const float bw = static_cast<float>(bd.Width), bh = static_cast<float>(bd.Height);
    const float sx = bw / cw, sy = bh / ch;

    SavedState* saved = new (std::nothrow) SavedState();
    if (!saved)
    {
        rtv->Release();
        back->Release();
        return;
    }
    saved->Take(ctx);
    D3D11_VIEWPORT vp{0.0f, 0.0f, bw, bh, 0.0f, 1.0f};
    const float blendFactor[4] = {0, 0, 0, 0};
    ctx->RSSetViewports(1, &vp);
    ctx->RSSetState(g_gpu.raster);
    ctx->OMSetRenderTargets(1, &rtv, nullptr);
    ctx->OMSetBlendState(g_gpu.blend, blendFactor, 0xFFFFFFFF);
    ctx->OMSetDepthStencilState(g_gpu.depth, 0);
    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ctx->VSSetShader(g_gpu.vs, nullptr, 0);
    ctx->GSSetShader(nullptr, nullptr, 0);
    ctx->HSSetShader(nullptr, nullptr, 0);
    ctx->DSSetShader(nullptr, nullptr, 0);
    ctx->PSSetShader(g_gpu.ps, nullptr, 0);
    ctx->VSSetConstantBuffers(0, 1, &g_gpu.cb);
    ctx->PSSetConstantBuffers(0, 1, &g_gpu.cb);
    ctx->PSSetSamplers(0, 1, &g_gpu.sampler);
    ctx->SetPredication(nullptr, FALSE);
    bool drawn = DrawQuad(ctx, g_gpu.menuSrv, fx * sx, fy * sy, (fx + fw) * sx, (fy + fh) * sy, bw, bh, 0.97f, false, encoding);
    if (g_ptrShow.load())
    {
        const float px = g_ptrX.load(), py = g_ptrY.load(), size = g_ptrSize.load();
        DrawQuad(ctx, g_gpu.ptrSrv, px * sx, py * sy, (px + size) * sx, (py + size) * sy, bw, bh, 1.0f, true, encoding);
    }
    ID3D11ShaderResourceView* none = nullptr;
    ctx->PSSetShaderResources(0, 1, &none);
    saved->Restore(ctx);
    delete saved;
    rtv->Release();
    back->Release();
    if (drawn)
    {
        static bool first = true;
        if (first)
        {
            first = false;
            BPAI_LOG("in-game menu: first drawn into the back buffer (%ux%u, format %d)", bd.Width, bd.Height, static_cast<int>(bd.Format));
        }
        g_lastDrawn.store(GetTickCount64());
    }
}

void OnPresent(IDXGISwapChain* sc)
{
    const ULONGLONG now = GetTickCount64();
    if (!g_lastPresent.load())
        BPAI_LOG("in-game menu: the game's frames reach the overlay (Present)");
    g_lastPresent.store(now);
    DXGI_SWAP_CHAIN_DESC d{};
    if (FAILED(sc->GetDesc(&d)))
        return;
    g_hwnd.store(d.OutputWindow);
    g_bufW.store(static_cast<int>(d.BufferDesc.Width));
    g_bufH.store(static_cast<int>(d.BufferDesc.Height));
    if (g_suppressed.load())
        return;
    bool show;
    AcquireSRWLockShared(&g_frameLock);
    show = g_frame.show;
    ReleaseSRWLockShared(&g_frameLock);
    if (!show)
        return;
    ID3D11Device* dev = nullptr;
    if (FAILED(sc->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&dev))) || !dev)
    {
        static bool said = false;
        if (!said)
        {
            said = true;
            BPAI_ERROR("in-game menu: the swap chain has no D3D11 device: the menu can't be drawn");
            SetNote("In-game menu: not available (the game's swap chain is not DirectX 11)");
        }
        return;
    }
    ID3D11DeviceContext* ctx = nullptr;
    dev->GetImmediateContext(&ctx);
    if (ctx && EnsureGpu(dev))
        DrawMenu(sc, dev, ctx);
    SafeRelease(ctx);
    dev->Release();
}

HRESULT STDMETHODCALLTYPE PresentHook(IDXGISwapChain* sc, UINT sync, UINT flags)
{
    g_inPresent.fetch_add(1);
    if (!(flags & DXGI_PRESENT_TEST) && !g_stopping.load())
        OnPresent(sc);
    const PresentFn real = g_real.load();
    const HRESULT hr = real(sc, sync, flags);
    g_inPresent.fetch_sub(1);
    return hr;
}

std::string ModuleOf(const void* p, uintptr_t* offset)
{
    HMODULE m = nullptr;
    char path[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCSTR>(p), &m) && m)
        GetModuleFileNameA(m, path, MAX_PATH);
    if (offset)
        *offset = m ? reinterpret_cast<uintptr_t>(p) - reinterpret_cast<uintptr_t>(m) : 0;
    return path;
}

void ReleaseDummy()
{
    SafeRelease(g_dummy);
    SafeRelease(g_dummyDevice);
    if (g_dummyWindow)
    {
        DestroyWindow(g_dummyWindow);
        g_dummyWindow = nullptr;
    }
}

} // namespace

bool Prepare(std::string* note)
{
    if (g_table)
        return true;
    HMODULE d3d11 = GetModuleHandleW(L"d3d11.dll");
    using CreateFn = HRESULT(WINAPI*)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT,
                                      const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
    CreateFn create = d3d11 ? reinterpret_cast<CreateFn>(GetProcAddress(d3d11, "D3D11CreateDeviceAndSwapChain")) : nullptr;
    if (!create)
    {
        *note = "d3d11.dll isn't loaded in the game (Vulkan mode?): no in-game menu";
        return false;
    }
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"bpai_dummy";
    RegisterClassW(&wc);
    g_dummyWindow = CreateWindowW(wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);
    if (!g_dummyWindow)
    {
        *note = "no window for the throwaway swap chain";
        return false;
    }
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 1;
    sd.BufferDesc.Width = 64;
    sd.BufferDesc.Height = 64;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = g_dummyWindow;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    const HRESULT hr = create(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &sd, &g_dummy, &g_dummyDevice, nullptr, nullptr);
    if (FAILED(hr) || !g_dummy)
    {
        char b[96];
        snprintf(b, sizeof(b), "the throwaway D3D11 swap chain failed (0x%08lX)", static_cast<unsigned long>(hr));
        *note = b;
        ReleaseDummy();
        return false;
    }
    void** table = *reinterpret_cast<void***>(g_dummy);
    // The table must be in a loaded module (dxgi.dll or a wrapper), never in GRB.exe.
    HMODULE owner = nullptr;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCSTR>(table), &owner) ||
        !owner || owner == GetModuleHandleW(nullptr))
    {
        *note = "the swap chain's function table is not in a DXGI module: left alone";
        ReleaseDummy();
        return false;
    }
    g_table = table;
    uintptr_t off = 0;
    const std::string mod = ModuleOf(table, &off);
    *note = "swap chain function table found in " + mod;
    return true;
}

bool PresentCodeHooked()
{
    if (!g_table)
        return false;
    return mem::CodeLooksHooked(g_table[kPresentSlot]);
}

bool Install(std::string* note)
{
    if (g_installed.load())
        return true;
    if (!g_table)
    {
        *note = "not prepared";
        return false;
    }
    void** slot = &g_table[kPresentSlot];
    void* current = *slot;
    if (current == reinterpret_cast<void*>(&PresentHook))
    {
        g_installed.store(true);
        return true;
    }
    uintptr_t off = 0;
    const std::string target = ModuleOf(current, &off);
    const bool hooked = PresentCodeHooked();
    DWORD old = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old))
    {
        char b[160];
        snprintf(b, sizeof(b), "the swap chain table could not be made writable (error %lu)", GetLastError());
        *note = b;
        ReleaseDummy();
        return false;
    }
    g_real.store(reinterpret_cast<PresentFn>(current));
    InterlockedExchangePointer(slot, reinterpret_cast<void*>(&PresentHook));
    DWORD unused = 0;
    VirtualProtect(slot, sizeof(void*), old, &unused);
    g_installed.store(true);
    char b[400];
    snprintf(b, sizeof(b), "Present: table entry -> the menu's draw, then the previous entry %s+0x%llX%s", target.c_str(),
             static_cast<unsigned long long>(off), hooked ? " (its code starts with a jump: hooked by another mod, e.g. Breakpoint VR -- it still runs)" : "");
    *note = b;
    ReleaseDummy();
    SetNote("In-game menu: waiting for the first DirectX 11 frame");
    return true;
}

bool Installed() { return g_installed.load(); }

void Uninstall()
{
    if (!g_installed.load() || !g_table)
    {
        ReleaseDummy();
        return;
    }
    g_stopping.store(true);
    void** slot = &g_table[kPresentSlot];
    // Another module hooked our function's code (e.g. Breakpoint VR read our table entry after us and MinHooked it): the
    // entry stays, or its detour would be cut out of every frame. Ours passes straight through (g_stopping).
    const bool ourCodeHooked = mem::CodeLooksHooked(reinterpret_cast<const void*>(&PresentHook));
    if (*slot == reinterpret_cast<void*>(&PresentHook) && !ourCodeHooked)
    {
        DWORD old = 0, unused = 0;
        if (VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old))
        {
            InterlockedExchangePointer(slot, reinterpret_cast<void*>(g_real.load()));
            VirtualProtect(slot, sizeof(void*), old, &unused);
            g_installed.store(false);
        }
    }
    // (else another mod read our entry after us and calls us, or hooked our code: ours stays in place, passing straight
    // through)
    for (int i = 0; i < 100 && g_inPresent.load() > 0; ++i)
        Sleep(2);
    // The GPU objects are left alone: releasing them here could race the game's own use of its device; the module is
    // pinned, so nothing dangles.
}

void ShowMenu(const uint8_t* bgrx, int w, int h, int x, int y, int clientW, int clientH)
{
    AcquireSRWLockExclusive(&g_frameLock);
    g_frame.pixels.assign(bgrx, bgrx + static_cast<size_t>(w) * h * 4);
    g_frame.w = w;
    g_frame.h = h;
    g_frame.x = x;
    g_frame.y = y;
    g_frame.cw = clientW;
    g_frame.ch = clientH;
    g_frame.show = true;
    ++g_frame.seq;
    ReleaseSRWLockExclusive(&g_frameLock);
}

void HideMenu()
{
    AcquireSRWLockExclusive(&g_frameLock);
    g_frame.show = false;
    ReleaseSRWLockExclusive(&g_frameLock);
    g_ptrShow.store(false);
}

void SetPointer(bool show, float x, float y, float size)
{
    g_ptrX.store(x);
    g_ptrY.store(y);
    g_ptrSize.store(size);
    g_ptrShow.store(show);
}

void SetSuppressed(bool on) { g_suppressed.store(on); }
HWND Window() { return g_hwnd.load(); }
ULONGLONG LastPresent() { return g_lastPresent.load(); }
ULONGLONG LastDrawn() { return g_lastDrawn.load(); }

void BackBufferSize(int* w, int* h)
{
    *w = g_bufW.load();
    *h = g_bufH.load();
}

std::string Note()
{
    AcquireSRWLockShared(&g_frameLock);
    std::string n = g_note;
    ReleaseSRWLockShared(&g_frameLock);
    return n;
}

} // namespace bpai::overlay
