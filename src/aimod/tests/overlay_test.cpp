// Offline test of the GRB AI Tuner's in-game overlay and input layers (no game needed), on this machine's real D3D11,
// DXGI and DirectInput:
//  - a "game" swap chain whose Present table entry another hook already owns (as a stand-in for any earlier hook): the
//    overlay's Install must chain to it, draw the menu image and the pointer into the back buffer at the right place,
//    and leave the game's pipeline state exactly as it was; suppressed / hidden draws nothing; Uninstall puts the
//    earlier hook back;
//  - a subclassed window: the hotkey's key-down is taken (never the game's), and while capturing the mouse / keys are
//    queued and kept from the window's own procedure (key releases still pass); not capturing, everything passes; the
//    top-level game window's WM_DESTROY gives the engine's clean-close note (api::NoteCleanExit, the safe start) once --
//    not an earlier game window's, not a child's destroyed inside its top-level window; every window taken gives the
//    new-window note (api::NoteGameWindow), a destroyed one isn't taken;
//  - DirectInput: the device tables hooked, a mouse and a keyboard read through them (state and buffered), then put back.
// Build + run: src\aimod\tests\build_tests.ps1

#include "../input.h"
#include "../overlay.h"

#define DIRECTINPUT_VERSION 0x0800
#include <windows.h>
#include <d3d11.h>
#include <dinput.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

// The engine's clean-close and new-window notes (engine.cpp isn't part of this test): counted.
int g_cleanExits = 0, g_gameWindows = 0;
namespace bpai::api {
void NoteCleanExit() { ++g_cleanExits; }
void NoteGameWindow() { ++g_gameWindows; }
} // namespace bpai::api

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
PresentFn g_earlier = nullptr; // the "earlier hook"'s own original
int g_earlierCalls = 0;
ID3D11Device* g_dev = nullptr;
ID3D11DeviceContext* g_ctx = nullptr;
std::vector<uint32_t> g_pixels; // the back buffer as the earlier hook saw it (after the overlay drew)
UINT g_bw = 0, g_bh = 0;
// pipeline state as the earlier hook saw it
ID3D11RenderTargetView* g_seenRtv = nullptr;
D3D11_VIEWPORT g_seenVp{};
UINT g_seenVpCount = 0;
ID3D11BlendState* g_seenBlend = nullptr;

// The earlier hook: reads the back buffer and the pipeline state, then presents.
HRESULT STDMETHODCALLTYPE EarlierPresent(IDXGISwapChain* sc, UINT sync, UINT flags)
{
    ++g_earlierCalls;
    ID3D11Texture2D* back = nullptr;
    if (SUCCEEDED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back))))
    {
        D3D11_TEXTURE2D_DESC d{};
        back->GetDesc(&d);
        d.Usage = D3D11_USAGE_STAGING;
        d.BindFlags = 0;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        d.MiscFlags = 0;
        ID3D11Texture2D* staging = nullptr;
        if (SUCCEEDED(g_dev->CreateTexture2D(&d, nullptr, &staging)))
        {
            g_ctx->CopyResource(staging, back);
            D3D11_MAPPED_SUBRESOURCE m{};
            if (SUCCEEDED(g_ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m)))
            {
                g_bw = d.Width;
                g_bh = d.Height;
                g_pixels.resize(static_cast<size_t>(d.Width) * d.Height);
                for (UINT y = 0; y < d.Height; ++y)
                    memcpy(&g_pixels[static_cast<size_t>(y) * d.Width], static_cast<uint8_t*>(m.pData) + static_cast<size_t>(y) * m.RowPitch, d.Width * 4);
                g_ctx->Unmap(staging, 0);
            }
            staging->Release();
        }
        back->Release();
    }
    if (g_seenRtv)
        g_seenRtv->Release();
    g_seenRtv = nullptr;
    ID3D11DepthStencilView* dsv = nullptr;
    g_ctx->OMGetRenderTargets(1, &g_seenRtv, &dsv);
    if (dsv)
        dsv->Release();
    g_seenVpCount = 1;
    g_ctx->RSGetViewports(&g_seenVpCount, &g_seenVp);
    if (g_seenBlend)
        g_seenBlend->Release();
    g_seenBlend = nullptr;
    FLOAT f[4];
    UINT mask;
    g_ctx->OMGetBlendState(&g_seenBlend, f, &mask);
    return g_earlier(sc, sync, flags);
}

// R8G8B8A8 in memory: R, G, B, A -> as uint32 little endian 0xAABBGGRR.
void Rgb(uint32_t p, int* r, int* g, int* b)
{
    *r = p & 0xFF;
    *g = (p >> 8) & 0xFF;
    *b = (p >> 16) & 0xFF;
}

bool Near(uint32_t p, int r, int g, int b, int tol)
{
    int pr, pg, pb;
    Rgb(p, &pr, &pg, &pb);
    return std::abs(pr - r) <= tol && std::abs(pg - g) <= tol && std::abs(pb - b) <= tol;
}

int g_origCalls = 0;
UINT g_origLast = 0;
LRESULT CALLBACK OrigProc(HWND h, UINT msg, WPARAM w, LPARAM l)
{
    if (msg >= WM_KEYFIRST && msg <= WM_MOUSELAST)
    {
        ++g_origCalls;
        g_origLast = msg;
    }
    return DefWindowProcW(h, msg, w, l);
}

int Count(const std::vector<input::Event>& ev, input::Event::Type t)
{
    int n = 0;
    for (const input::Event& e : ev)
        n += e.type == t ? 1 : 0;
    return n;
}

} // namespace

int main()
{
    // ---- the "game": a window, a device, a swap chain ----
    WNDCLASSW wc{};
    wc.lpfnWndProc = OrigProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"bpai_test_game";
    RegisterClassW(&wc);
    HWND game = CreateWindowW(wc.lpszClassName, L"test game", WS_POPUP, 0, 0, 640, 400, nullptr, nullptr, wc.hInstance, nullptr);
    CHECK(game != nullptr);
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 1;
    sd.BufferDesc.Width = 640;
    sd.BufferDesc.Height = 400;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = game;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    IDXGISwapChain* sc = nullptr;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &sd, &sc, &g_dev,
                                               nullptr, &g_ctx);
    if (FAILED(hr))
        hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &sd, &sc, &g_dev, nullptr,
                                           &g_ctx);
    CHECK(SUCCEEDED(hr) && sc && g_dev && g_ctx);
    if (!sc)
        return 1;

    // The earlier hook takes the table entry first.
    void** vt = *reinterpret_cast<void***>(sc);
    DWORD old = 0;
    VirtualProtect(&vt[8], sizeof(void*), PAGE_READWRITE, &old);
    g_earlier = reinterpret_cast<PresentFn>(vt[8]);
    vt[8] = reinterpret_cast<void*>(&EarlierPresent);
    VirtualProtect(&vt[8], sizeof(void*), old, &old);

    std::string note;
    CHECK(overlay::Prepare(&note));
    printf("prepare: %s\n", note.c_str());
    CHECK(overlay::Install(&note));
    printf("install: %s\n", note.c_str());
    CHECK(vt[8] != reinterpret_cast<void*>(&EarlierPresent)); // ours now
    CHECK(overlay::Installed());

    // The game's own state at Present.
    ID3D11Texture2D* back = nullptr;
    sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back));
    ID3D11RenderTargetView* gameRtv = nullptr;
    g_dev->CreateRenderTargetView(back, nullptr, &gameRtv);
    back->Release();
    D3D11_BLEND_DESC bd{};
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED;
    ID3D11BlendState* gameBlend = nullptr;
    g_dev->CreateBlendState(&bd, &gameBlend);
    auto gameFrame = [&]() {
        const float clear[4] = {0.0f, 0.0f, 1.0f, 1.0f}; // blue
        g_ctx->OMSetRenderTargets(1, &gameRtv, nullptr);
        g_ctx->ClearRenderTargetView(gameRtv, clear);
        D3D11_VIEWPORT vp{5.0f, 6.0f, 100.0f, 50.0f, 0.0f, 1.0f};
        g_ctx->RSSetViewports(1, &vp);
        const float f[4] = {0, 0, 0, 0};
        g_ctx->OMSetBlendState(gameBlend, f, 0xFFFFFFFF);
        return sc->Present(0, 0);
    };

    // 1) No menu: the frame passes through untouched, Present is seen.
    gameFrame();
    CHECK(g_earlierCalls == 1);
    CHECK(overlay::LastPresent() != 0);
    CHECK(overlay::LastDrawn() == 0);
    CHECK(overlay::Window() == game);
    CHECK(g_pixels.size() == 640u * 400u && Near(g_pixels[200 * 640 + 300], 0, 0, 255, 2));

    // 2) The menu: a green 200 x 100 image at (100, 50) of a 640 x 400 client, the pointer at (400, 300).
    std::vector<uint8_t> img(200 * 100 * 4);
    for (size_t i = 0; i < img.size(); i += 4)
    {
        img[i] = 30;      // B
        img[i + 1] = 200; // G
        img[i + 2] = 10;  // R
        img[i + 3] = 0;   // (GDI's 4th byte: ignored)
    }
    overlay::ShowMenu(img.data(), 200, 100, 100, 50, 640, 400);
    overlay::SetPointer(true, 400.0f, 300.0f, 24.0f);
    gameFrame();
    CHECK(overlay::LastDrawn() != 0);
    // 97% opaque over blue: R 10, G 194, B 37
    CHECK(Near(g_pixels[100 * 640 + 200], 10, 194, 37, 4));
    CHECK(Near(g_pixels[51 * 640 + 101], 10, 194, 37, 6));
    CHECK(Near(g_pixels[148 * 640 + 298], 10, 194, 37, 6));
    CHECK(Near(g_pixels[45 * 640 + 200], 0, 0, 255, 2));  // above
    CHECK(Near(g_pixels[100 * 640 + 305], 0, 0, 255, 2)); // right of it
    // the pointer: white inside the arrow (a few pixels in from its tip), blue far from it
    CHECK(Near(g_pixels[(300 + 8) * 640 + (400 + 3)], 255, 255, 255, 30));
    CHECK(Near(g_pixels[(300 + 2) * 640 + (400 + 20)], 0, 0, 255, 2));
    // the game's state as it was
    CHECK(g_seenRtv == gameRtv);
    CHECK(g_seenVpCount == 1 && g_seenVp.TopLeftX == 5.0f && g_seenVp.TopLeftY == 6.0f && g_seenVp.Width == 100.0f && g_seenVp.Height == 50.0f);
    CHECK(g_seenBlend == gameBlend);

    // 3) A back buffer twice the client size (the VR mod's render scale): the menu lands at twice the coordinates.
    overlay::ShowMenu(img.data(), 200, 100, 50, 25, 320, 200);
    overlay::SetPointer(false, 0, 0, 24);
    gameFrame();
    CHECK(Near(g_pixels[(50 + 10) * 640 + (100 + 10)], 10, 194, 37, 6));  // (50,25) x2 = (100,50)
    CHECK(Near(g_pixels[(50 + 190) * 640 + (100 + 390)], 10, 194, 37, 6)); // 200 x 100 x2 = 400 x 200
    CHECK(Near(g_pixels[(50 + 205) * 640 + 300], 0, 0, 255, 2));

    // 4) Suppressed (SteamVR running) and hidden: nothing drawn.
    overlay::SetSuppressed(true);
    const ULONGLONG drawn = overlay::LastDrawn();
    Sleep(20);
    gameFrame();
    CHECK(Near(g_pixels[100 * 640 + 200], 0, 0, 255, 2));
    overlay::SetSuppressed(false);
    overlay::HideMenu();
    gameFrame();
    CHECK(Near(g_pixels[100 * 640 + 200], 0, 0, 255, 2));
    CHECK(overlay::LastDrawn() == drawn);

    // 5) Uninstall: the earlier hook's entry is back.
    overlay::Uninstall();
    CHECK(vt[8] == reinterpret_cast<void*>(&EarlierPresent));
    const int calls = g_earlierCalls;
    gameFrame();
    CHECK(g_earlierCalls == calls + 1);

    // ---- the window ----
    HANDLE wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    input::Init(wake);
    CHECK(input::Subclass(game, &note));
    printf("subclass: %s\n", note.c_str());
    CHECK(input::Subclassed() == game);
    std::vector<input::Event> ev;
    // Not capturing: everything reaches the window.
    g_origCalls = 0;
    SendMessageW(game, WM_MOUSEMOVE, 0, MAKELPARAM(10, 20));
    SendMessageW(game, WM_KEYDOWN, 'W', 0);
    CHECK(g_origCalls == 2);
    input::Drain(&ev);
    CHECK(ev.empty());
    // The hotkey (Ctrl+F10): Ctrl down in this thread's key state.
    input::SetHotkey(VK_F10, 1, true);
    BYTE keys[256] = {};
    GetKeyboardState(keys);
    keys[VK_CONTROL] = 0x80;
    SetKeyboardState(keys);
    g_origCalls = 0;
    SendMessageW(game, WM_KEYDOWN, VK_F10, 0);
    SendMessageW(game, WM_KEYDOWN, VK_F10, 1 << 30); // a repeat: taken, but no second event
    CHECK(g_origCalls == 0);
    input::Drain(&ev);
    CHECK(Count(ev, input::Event::Type::Hotkey) == 1);
    keys[VK_CONTROL] = 0;
    SetKeyboardState(keys);
    SendMessageW(game, WM_KEYDOWN, VK_F10, 0); // F10 without Ctrl: the game's
    CHECK(g_origCalls == 1);
    input::Drain(&ev);
    CHECK(Count(ev, input::Event::Type::Hotkey) == 0);
    // Capturing and blocking: queued, kept from the window; releases pass.
    input::SetCapture(true, true);
    g_origCalls = 0;
    SendMessageW(game, WM_MOUSEMOVE, 0, MAKELPARAM(30, 40));
    SendMessageW(game, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(31, 41));
    SendMessageW(game, WM_LBUTTONUP, 0, MAKELPARAM(31, 41));
    SendMessageW(game, WM_MOUSEWHEEL, MAKEWPARAM(0, static_cast<WORD>(-240)), MAKELPARAM(31, 41));
    SendMessageW(game, WM_KEYDOWN, VK_DOWN, 0);
    SendMessageW(game, WM_CHAR, L'5', 0);
    CHECK(g_origCalls == 0);
    SendMessageW(game, WM_KEYUP, VK_DOWN, 0);
    CHECK(g_origCalls == 1 && g_origLast == WM_KEYUP);
    input::Drain(&ev);
    CHECK(Count(ev, input::Event::Type::MouseAbs) == 3); // move, down, up (the wheel has no position)
    CHECK(Count(ev, input::Event::Type::Button) == 2);
    CHECK(Count(ev, input::Event::Type::Wheel) == 1);
    CHECK(Count(ev, input::Event::Type::Key) == 1);
    CHECK(Count(ev, input::Event::Type::Char) == 1);
    for (const input::Event& e : ev)
    {
        if (e.type == input::Event::Type::Wheel)
            CHECK(std::fabs(e.wheel + 2.0f) < 1e-6f);
        if (e.type == input::Event::Type::Char)
            CHECK(e.ch == L'5');
        if (e.type == input::Event::Type::Key)
            CHECK(e.vk == VK_DOWN);
    }
    // Capturing without blocking: queued and passed on.
    input::SetCapture(true, false);
    g_origCalls = 0;
    SendMessageW(game, WM_MOUSEMOVE, 0, MAKELPARAM(50, 60));
    CHECK(g_origCalls == 1);
    input::Drain(&ev);
    CHECK(Count(ev, input::Event::Type::MouseAbs) == 1);
    input::SetCapture(false, false);

    // A normal close of the game window: the engine's clean-close note (safe start), once, for the top-level game window
    // only -- not for a window that is no longer the game's, not for a child destroyed inside its top-level window.
    {
        HWND other = CreateWindowW(wc.lpszClassName, L"old game window", WS_POPUP, 0, 0, 100, 100, nullptr, nullptr, wc.hInstance, nullptr);
        HWND top = CreateWindowW(wc.lpszClassName, L"top", WS_OVERLAPPEDWINDOW, 0, 0, 300, 200, nullptr, nullptr, wc.hInstance, nullptr);
        HWND child = top ? CreateWindowW(wc.lpszClassName, L"child", WS_CHILD | WS_VISIBLE, 0, 0, 100, 100, top, nullptr, wc.hInstance, nullptr)
                         : nullptr;
        CHECK(other && top && child);
        g_cleanExits = 0;
        g_gameWindows = 0;
        CHECK(input::Subclass(other, &note));
        CHECK(input::Subclass(child, &note)); // the game window now: a child (its top-level window subclassed too)
        CHECK(input::Subclassed() == child);
        CHECK(g_gameWindows == 2); // (each window taken: the engine's new-window note, which re-arms the safe start)
        DestroyWindow(other); // (still ours, but no longer the game window)
        CHECK(g_cleanExits == 0);
        DestroyWindow(top); // the top-level window closes, the child with it: one note
        CHECK(g_cleanExits == 1);
        CHECK(input::Subclassed() == nullptr);
        CHECK(!input::Subclass(child, &note) && g_gameWindows == 2); // (a destroyed window isn't taken: no new-window note)
        // A child re-created inside its top-level window: no note; the top-level window's close: one.
        HWND top2 = CreateWindowW(wc.lpszClassName, L"top 2", WS_OVERLAPPEDWINDOW, 0, 0, 300, 200, nullptr, nullptr, wc.hInstance, nullptr);
        HWND child2 = top2 ? CreateWindowW(wc.lpszClassName, L"child 2", WS_CHILD | WS_VISIBLE, 0, 0, 100, 100, top2, nullptr, wc.hInstance,
                                           nullptr)
                           : nullptr;
        CHECK(top2 && child2 && input::Subclass(child2, &note));
        DestroyWindow(child2);
        CHECK(g_cleanExits == 1);
        DestroyWindow(top2);
        CHECK(g_cleanExits == 2);
        // A top-level game window after a child one whose top-level window still exists (that one isn't kept as the game's
        // top-level window): the new window's close is noted, the old one's isn't.
        HWND top4 = CreateWindowW(wc.lpszClassName, L"top 4", WS_OVERLAPPEDWINDOW, 0, 0, 300, 200, nullptr, nullptr, wc.hInstance, nullptr);
        HWND child4 = top4 ? CreateWindowW(wc.lpszClassName, L"child 4", WS_CHILD | WS_VISIBLE, 0, 0, 100, 100, top4, nullptr, wc.hInstance,
                                           nullptr)
                           : nullptr;
        HWND top3 = CreateWindowW(wc.lpszClassName, L"top 3", WS_POPUP, 0, 0, 100, 100, nullptr, nullptr, wc.hInstance, nullptr);
        CHECK(child4 && top3 && input::Subclass(child4, &note) && input::Subclass(top3, &note));
        DestroyWindow(top3);
        CHECK(g_cleanExits == 3 && input::Subclassed() == nullptr);
        DestroyWindow(top4);
        CHECK(g_cleanExits == 3);
        // Not subclassed: nothing.
        HWND plain = CreateWindowW(wc.lpszClassName, L"plain", WS_POPUP, 0, 0, 100, 100, nullptr, nullptr, wc.hInstance, nullptr);
        DestroyWindow(plain);
        CHECK(g_cleanExits == 3);
        // Back to the test's game window (no clean-close note for it so far).
        CHECK(input::Subclass(game, &note) && input::Subclassed() == game);
        CHECK(g_gameWindows == 6); // (other, child, child 2, child 4, top 3, game)
    }

    // ---- DirectInput ----
    CHECK(input::InstallDirectInput(&note));
    printf("directinput: %s\n", note.c_str());
    IDirectInput8W* di = nullptr;
    CHECK(SUCCEEDED(DirectInput8Create(GetModuleHandleW(nullptr), DIRECTINPUT_VERSION, IID_IDirectInput8W, reinterpret_cast<void**>(&di), nullptr)));
    IDirectInputDevice8W* mouse = nullptr;
    IDirectInputDevice8W* keyboard = nullptr;
    if (di)
    {
        CHECK(SUCCEEDED(di->CreateDevice(GUID_SysMouse, &mouse, nullptr)));
        CHECK(SUCCEEDED(di->CreateDevice(GUID_SysKeyboard, &keyboard, nullptr)));
    }
    if (mouse && keyboard)
    {
        DIPROPDWORD buf{};
        buf.diph.dwSize = sizeof(buf);
        buf.diph.dwHeaderSize = sizeof(buf.diph);
        buf.diph.dwHow = DIPH_DEVICE;
        buf.dwData = 64;
        mouse->SetDataFormat(&c_dfDIMouse2);
        mouse->SetProperty(DIPROP_BUFFERSIZE, &buf.diph);
        mouse->SetCooperativeLevel(game, DISCL_NONEXCLUSIVE | DISCL_BACKGROUND);
        keyboard->SetDataFormat(&c_dfDIKeyboard);
        keyboard->SetProperty(DIPROP_BUFFERSIZE, &buf.diph);
        keyboard->SetCooperativeLevel(game, DISCL_NONEXCLUSIVE | DISCL_BACKGROUND);
        mouse->Acquire();
        keyboard->Acquire();
        const std::string before = input::Note();
        input::SetCapture(true, true);
        DIMOUSESTATE2 ms{};
        BYTE ks[256] = {};
        bool readOk = true;
        for (int i = 0; i < 5; ++i)
        {
            readOk = readOk && SUCCEEDED(mouse->GetDeviceState(sizeof(ms), &ms));
            readOk = readOk && SUCCEEDED(keyboard->GetDeviceState(sizeof(ks), ks));
            DIDEVICEOBJECTDATA items[16];
            DWORD n = 16;
            mouse->GetDeviceData(sizeof(DIDEVICEOBJECTDATA), items, &n, 0);
            n = 16;
            keyboard->GetDeviceData(sizeof(DIDEVICEOBJECTDATA), items, &n, 0);
            Sleep(5);
        }
        CHECK(readOk);
        // blocked: the state the "game" sees is empty
        bool zero = ms.lX == 0 && ms.lY == 0 && ms.lZ == 0;
        for (BYTE b : ms.rgbButtons)
            zero = zero && b == 0;
        for (BYTE k : ks)
            zero = zero && k == 0;
        CHECK(zero);
        const std::string after = input::Note();
        printf("%s\n", after.c_str());
        CHECK(after != before); // (the read counters moved)
        input::SetCapture(false, false);
        mouse->Unacquire();
        keyboard->Unacquire();
    }

    // ---- everything put back ----
    void** mvt = mouse ? *reinterpret_cast<void***>(mouse) : nullptr;
    void* const stateBefore = mvt ? mvt[9] : nullptr;
    input::Uninstall();
    if (mvt)
        CHECK(mvt[9] != stateBefore); // (the original entry is back)
    CHECK(reinterpret_cast<WNDPROC>(GetWindowLongPtrW(game, GWLP_WNDPROC)) == &OrigProc);
    if (mouse)
        mouse->Release();
    if (keyboard)
        keyboard->Release();
    if (di)
        di->Release();
    gameRtv->Release();
    gameBlend->Release();
    if (g_seenRtv)
        g_seenRtv->Release();
    if (g_seenBlend)
        g_seenBlend->Release();
    sc->Release();
    g_ctx->Release();
    g_dev->Release();
    DestroyWindow(game);
    printf("overlay / input test: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
