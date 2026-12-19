// Coexistence test of the in-game overlay's Present hook with Breakpoint VR's (MinHook on the Present function's code,
// the address read from a throwaway swap chain's table -- hooks.cpp InstallPresent), in both orders:
//   coexist_test.exe vr-first : the VR mod hooks first (the order the overlay waits for when a dxgi.dll proxy is there),
//                               then the overlay changes the table entry;
//   coexist_test.exe vr-last  : the overlay changes the table first, then the VR mod reads the entry (now the overlay's
//                               function) and hooks that with MinHook.
// Either way one Present must run both: the VR mod's detour exactly once, the overlay's draw exactly once, the real
// Present once. Uses the repository's third_party\minhook (the same library the VR mod links).
// Build + run: src\aimod\tests\build_tests.ps1

#include "../overlay.h"

#include "../../../third_party/minhook/include/MinHook.h"

#include <windows.h>
#include <d3d11.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace bpai;

namespace {

int g_fail = 0, g_pass = 0;
#define CHECK(cond)                                                                                                    \
    do                                                                                                                 \
    {                                                                                                                  \
        if (cond)                                                                                                      \
            ++g_pass;                                                                                                  \
        else                                                                                                           \
        {                                                                                                              \
            ++g_fail;                                                                                                  \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                                     \
        }                                                                                                              \
    } while (0)

using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
PresentFn g_vrOriginal = nullptr;
int g_vrCalls = 0;
bool g_vrSawMenu = false;
ID3D11Device* g_dev = nullptr;
ID3D11DeviceContext* g_ctx = nullptr;

uint32_t CenterPixel(IDXGISwapChain* sc)
{
    uint32_t px = 0;
    ID3D11Texture2D* back = nullptr;
    if (FAILED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back))))
        return 0;
    D3D11_TEXTURE2D_DESC d{};
    back->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* st = nullptr;
    if (SUCCEEDED(g_dev->CreateTexture2D(&d, nullptr, &st)))
    {
        g_ctx->CopyResource(st, back);
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(g_ctx->Map(st, 0, D3D11_MAP_READ, 0, &m)))
        {
            memcpy(&px, static_cast<uint8_t*>(m.pData) + (d.Height / 2) * m.RowPitch + (d.Width / 2) * 4, 4);
            g_ctx->Unmap(st, 0);
        }
        st->Release();
    }
    back->Release();
    return px;
}

// "Breakpoint VR"'s Present detour.
HRESULT STDMETHODCALLTYPE VrPresent(IDXGISwapChain* sc, UINT sync, UINT flags)
{
    ++g_vrCalls;
    const uint32_t px = CenterPixel(sc);
    g_vrSawMenu = (px & 0xFF00) > 0x8000; // the menu's green
    return g_vrOriginal(sc, sync, flags);
}

// The VR mod's way: Present's address from a throwaway swap chain's table, hooked with MinHook.
bool VrModHook()
{
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"bpvr_dummy_test";
    RegisterClassW(&wc);
    HWND w = CreateWindowW(wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 1;
    sd.BufferDesc.Width = sd.BufferDesc.Height = 64;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = w;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    IDXGISwapChain* sc = nullptr;
    ID3D11Device* dev = nullptr;
    if (FAILED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &sd, &sc, &dev, nullptr, nullptr)) &&
        FAILED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &sd, &sc, &dev, nullptr, nullptr)))
        return false;
    void* present = (*reinterpret_cast<void***>(sc))[8];
    sc->Release();
    dev->Release();
    DestroyWindow(w);
    MH_STATUS s = MH_Initialize();
    if (s != MH_OK && s != MH_ERROR_ALREADY_INITIALIZED)
        return false;
    s = MH_CreateHook(present, reinterpret_cast<void*>(&VrPresent), reinterpret_cast<void**>(&g_vrOriginal));
    if (s == MH_OK)
        s = MH_EnableHook(present);
    printf("  VR mod's MinHook on %p: %s\n", present, MH_StatusToString(s));
    return s == MH_OK;
}

} // namespace

int main(int argc, char** argv)
{
    const bool vrFirst = argc < 2 || strcmp(argv[1], "vr-last") != 0;
    printf("coexistence, %s:\n", vrFirst ? "Breakpoint VR hooks first" : "the AI Tuner changes the table first");
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"bpai_coexist_game";
    RegisterClassW(&wc);
    HWND game = CreateWindowW(wc.lpszClassName, L"game", WS_POPUP, 0, 0, 320, 200, nullptr, nullptr, wc.hInstance, nullptr);
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 1;
    sd.BufferDesc.Width = 320;
    sd.BufferDesc.Height = 200;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = game;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    IDXGISwapChain* sc = nullptr;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &sd, &sc, &g_dev, nullptr, &g_ctx);
    if (FAILED(hr))
        hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &sd, &sc, &g_dev, nullptr, &g_ctx);
    CHECK(SUCCEEDED(hr));
    if (!sc)
        return 1;
    std::string note;
    if (vrFirst)
    {
        CHECK(VrModHook());
        CHECK(overlay::Prepare(&note));
        CHECK(overlay::PresentCodeHooked()); // (what the UI thread waits for when dxgi.dll is a proxy)
        CHECK(overlay::Install(&note));
    }
    else
    {
        CHECK(overlay::Prepare(&note));
        CHECK(!overlay::PresentCodeHooked());
        CHECK(overlay::Install(&note));
        CHECK(VrModHook()); // reads the table: now the overlay's function, and hooks that
    }
    printf("  %s\n", note.c_str());
    std::vector<uint8_t> img(64 * 64 * 4);
    for (size_t i = 0; i < img.size(); i += 4)
    {
        img[i] = 0;
        img[i + 1] = 255;
        img[i + 2] = 0;
    }
    overlay::ShowMenu(img.data(), 64, 64, 128, 68, 320, 200); // over the centre
    for (int frame = 0; frame < 3; ++frame)
    {
        ID3D11Texture2D* back = nullptr;
        sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back));
        ID3D11RenderTargetView* rtv = nullptr;
        g_dev->CreateRenderTargetView(back, nullptr, &rtv);
        const float black[4] = {0, 0, 0, 1};
        g_ctx->ClearRenderTargetView(rtv, black);
        rtv->Release();
        back->Release();
        const ULONGLONG drawnBefore = overlay::LastDrawn();
        const int vrBefore = g_vrCalls;
        Sleep(20); // (GetTickCount64 moves in ~16 ms steps)
        CHECK(SUCCEEDED(sc->Present(0, 0)));
        CHECK(g_vrCalls == vrBefore + 1);           // the VR mod's Present work ran, once
        CHECK(overlay::LastDrawn() > drawnBefore);  // the menu was drawn, once per frame
        if (vrFirst)
            CHECK(g_vrSawMenu); // (overlay first, then the VR mod's detour: it sees the menu in the image)
    }
    // Uninstall: vr-first puts the table entry back (the VR mod's hook is on dxgi's code); vr-last leaves it (the VR mod
    // hooked our function's code -- putting dxgi's Present back would cut its detour out). Either way the VR mod's detour
    // keeps running every frame and the menu no longer draws.
    overlay::Uninstall();
    for (int frame = 0; frame < 2; ++frame)
    {
        const ULONGLONG drawnBefore = overlay::LastDrawn();
        const int vrBefore = g_vrCalls;
        Sleep(20);
        CHECK(SUCCEEDED(sc->Present(0, 0)));
        CHECK(g_vrCalls == vrBefore + 1);          // the VR mod's Present work still runs, once
        CHECK(overlay::LastDrawn() == drawnBefore); // the menu passes straight through
    }
    MH_DisableHook(MH_ALL_HOOKS);
    MH_Uninitialize();
    sc->Release();
    g_ctx->Release();
    g_dev->Release();
    DestroyWindow(game);
    printf("  %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
