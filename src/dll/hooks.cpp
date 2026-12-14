// System-DLL hooks only (no game code is patched): XInput (the game's own xinput1_3.dll) for the virtual pad, and
// IDXGISwapChain::Present (found through a throwaway swap chain) for the gate and the frame hand-off.

#include "hooks.h"

#include "game.h"

#include "readback.h"
#include "rendersize.h"
#include "scopeview.h"
#include "sharpen.h"
#include "smaa.h"
#include "hudeye.h"
#include "nvg.h"
#include "vehicle.h"
#include "suntiles.h"
#include "culltrace.h"
#include "nvgcut.h"
#include "perf.h"

#include "log.h"
#include "settings.h"
#include "stereo.h"
#include "vr_input.h"
#include "vr_runtime.h"

#include "../../third_party/minhook/include/MinHook.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <Xinput.h>
#include <intrin.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <string>
#include <cstring>
#include <mutex>
#include <thread>

namespace bpvr::hooks {
namespace {

// ---- XInput: controller 0 = the VR controllers (added to a real pad's input) ----
// Controller 0 is reported connected from the start, idle until SteamVR Input runs: a game may only look for pads
// early, and the first test showed no reaction at all once VR started. Hooked in every XInput DLL that loads
// (xinput1_3 in the game folder, xinput1_4, xinput9_1_0), including the undocumented XInputGetStateEx (ordinal 100) that
// many games read instead of XInputGetState.
using XInputGetStateFn = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
using XInputGetCapabilitiesFn = DWORD(WINAPI*)(DWORD, DWORD, XINPUT_CAPABILITIES*);
constexpr int kXInputDlls = 3;
const char* const kXInputDllNames[kXInputDlls] = {"xinput1_3.dll", "xinput1_4.dll", "xinput9_1_0.dll"};
XInputGetStateFn g_getState[kXInputDlls] = {};
XInputGetStateFn g_getStateEx[kXInputDlls] = {};
XInputGetCapabilitiesFn g_getCaps[kXInputDlls] = {};
std::atomic<long long> g_stateCalls[kXInputDlls][2] = {}; // [dll][0 = GetState, 1 = GetStateEx], user 0 only
std::atomic<unsigned short> g_lastButtons{0};

SHORT ToThumb(float v)
{
    v = v > 1.0f ? 1.0f : v < -1.0f ? -1.0f : v;
    return static_cast<SHORT>(std::lround(v * 32767.0f));
}

DWORD AddVrPad(DWORD user, XINPUT_STATE* state, DWORD result)
{
    if (user != 0 || !state)
        return result;
    if (result != ERROR_SUCCESS)
    {
        memset(state, 0, sizeof(*state));
        result = ERROR_SUCCESS;
    }
    vrinput::PadState vr;
    if (!vrinput::GetPad(&vr))
        return result;
    XINPUT_GAMEPAD& pad = state->Gamepad;
    const float full = settings::kStickFullDeflection;
    auto apply = [full](float x, float y, SHORT* outX, SHORT* outY) {
        float len = std::sqrt(x * x + y * y);
        if (len <= 0.05f)
            return;
        float scale = len / full > 1.0f ? 1.0f / len : 1.0f / full;
        *outX = ToThumb(x * scale);
        *outY = ToThumb(y * scale);
    };
    // UPPER BODY LEAN (game.cpp / stereo.cpp): leaning past the input radius adds to the left stick in that direction.
    float moveX = vr.moveX, moveY = vr.moveY, leanX = 0.0f, leanY = 0.0f;
    // (VEHICLES, 2026-12-10: in a seat, or flying the drone, the left stick is the vehicle's -- not turned to the head,
    // and no lean / Body Follows walking added to it.)
    const bool inVehicle = vehicle::Seated() || vehicle::CurrentType() == vehicle::Type::Drone;
    if (!inVehicle)
        game::MoveStick(&moveX, &moveY); // MOVEMENT FOLLOWS THE HEAD: forward = where the head looks (the lean is already)
    if (!inVehicle && game::LeanStick(&leanX, &leanY))
    {
        moveX += leanX;
        moveY += leanY;
        const float len = std::sqrt(moveX * moveX + moveY * moveY);
        if (len > 1.0f)
        {
            moveX /= len;
            moveY /= len;
        }
    }
    apply(moveX, moveY, &pad.sThumbLX, &pad.sThumbLY);
    game::NoteMoveInput(moveX, moveY); // BODY FACES MOVEMENT (Body faces 3): the way the player moves
    // CAMERA STEER (stereo.cpp): the game camera turned to the head by the right stick; else the player's turn stick.
    float steerX = 0.0f, steerY = 0.0f;
    if (stereo::CameraSteer(&steerX, &steerY))
    {
        pad.sThumbRX = ToThumb(steerX);
        pad.sThumbRY = ToThumb(steerY);
    }
    else
        apply(vr.turnX, vr.turnY, &pad.sThumbRX, &pad.sThumbRY);
    pad.wButtons |= vr.buttons;
    pad.wButtons |= game::SlotPadButtons(); // BODY SLOTS: a held slot's action
    if (vr.leftTrigger > pad.bLeftTrigger)
        pad.bLeftTrigger = vr.leftTrigger;
    if (vr.rightTrigger > pad.bRightTrigger)
        pad.bRightTrigger = vr.rightTrigger;
    // ADS FROM ALIGNMENT (game.cpp): an eye lined up with the gun's sights holds LT (the game's ADS).
    // (Not with the SHOOTER STANCE: the graph gets the shooter stance instead, game.cpp CustomAdsActive.)
    // (Not in a vehicle: LT / RT are the brake / throttle there.)
    if (!inVehicle && game::AdsWanted() && !settings::ShooterStanceOn())
        pad.bLeftTrigger = 0xFF;
    // MANUAL RELOAD (game.cpp): no firing with the magazine out; the game's reload tapped when it's pulled.
    if (!inVehicle)
    {
        bool reloadPress = false;
        if (game::ManualReloadPad(&reloadPress))
            pad.bRightTrigger = 0;
        if (reloadPress)
            pad.wButtons |= XINPUT_GAMEPAD_X;
    }
    // VEHICLES (vehicle.cpp): a held steering wheel / handlebars / flight stick sets the sticks (and the collective the
    // triggers) over the above.
    vehicle::ApplyPad(&pad);
    // SHOULDER SIDE (game.cpp): each RB press is noted, so a side change without one shows as automatic.
    {
        static bool lastRb = false;
        const bool rb = (pad.wButtons & XINPUT_GAMEPAD_RIGHT_SHOULDER) != 0;
        if (rb && !lastRb)
            game::RbPressed();
        lastRb = rb;
    }
    // BUTTON TRACE (nvg.cpp + game.cpp, diagnostics): the traced button (d-pad right = NVG, RB = shoulder swap) held back
    // 0.5 s per press while memory is snapshotted around it.
    if (const unsigned short traced = nvg::TracedButton())
    {
        if (nvg::TracedButtonOut((pad.wButtons & traced) != 0))
            pad.wButtons |= traced;
        else
            pad.wButtons &= static_cast<unsigned short>(~traced);
    }
    // NIGHT VISION (nvg.cpp): a d-pad press is logged with what it did to the game's night vision (the NVG toggle).
    {
        static unsigned short lastDpad = 0;
        const unsigned short dpad = pad.wButtons & 0x000F;
        if (const unsigned short pressed = dpad & ~lastDpad)
            nvg::OnDpad(static_cast<unsigned short>(pressed & (0u - pressed))); // (the lowest one)
        lastDpad = dpad;
    }
    // Consumers skip a packet number they've seen: bump it whenever what we report changes.
    static XINPUT_GAMEPAD last{};
    static DWORD extra = 0;
    if (memcmp(&pad, &last, sizeof(pad)) != 0)
    {
        last = pad;
        ++extra;
    }
    state->dwPacketNumber += extra;
    g_lastButtons.store(pad.wButtons, std::memory_order_relaxed);
    game::SetMoveStick(pad.sThumbLX / 32767.0f, pad.sThumbLY / 32767.0f); // CUSTOM MOVE SPEEDS: the direction blend
    return result;
}

template <int N> DWORD WINAPI HookedGetState(DWORD user, XINPUT_STATE* state)
{
    if (user == 0)
        g_stateCalls[N][0].fetch_add(1, std::memory_order_relaxed);
    return AddVrPad(user, state, g_getState[N](user, state));
}

template <int N> DWORD WINAPI HookedGetStateEx(DWORD user, XINPUT_STATE* state)
{
    if (user == 0)
        g_stateCalls[N][1].fetch_add(1, std::memory_order_relaxed);
    return AddVrPad(user, state, g_getStateEx[N](user, state));
}

template <int N> DWORD WINAPI HookedGetCaps(DWORD user, DWORD flags, XINPUT_CAPABILITIES* caps)
{
    DWORD result = g_getCaps[N](user, flags, caps);
    if (user != 0 || !caps || result == ERROR_SUCCESS)
        return result;
    memset(caps, 0, sizeof(*caps));
    caps->Type = XINPUT_DEVTYPE_GAMEPAD;
    caps->SubType = XINPUT_DEVSUBTYPE_GAMEPAD;
    caps->Gamepad.wButtons = 0xF3FF;
    caps->Gamepad.bLeftTrigger = caps->Gamepad.bRightTrigger = 0xFF;
    caps->Gamepad.sThumbLX = caps->Gamepad.sThumbLY = caps->Gamepad.sThumbRX = caps->Gamepad.sThumbRY = static_cast<SHORT>(0xFFC0);
    return ERROR_SUCCESS;
}

// XInputGetKeystroke: button press / release events, which some games read for menus instead of the state. The VR
// pad's button changes are queued as events for pad 0 and handed out before the real pad's.
using XInputGetKeystrokeFn = DWORD(WINAPI*)(DWORD, DWORD, PXINPUT_KEYSTROKE);
XInputGetKeystrokeFn g_getKeystroke[kXInputDlls] = {};
std::atomic<long long> g_keystrokeCalls[kXInputDlls] = {};

struct KeystrokeQueue
{
    std::mutex mutex;
    WORD lastButtons = 0;
    XINPUT_KEYSTROKE events[32];
    int head = 0, count = 0;
} g_keystrokes;

void QueueVrKeystrokesLocked()
{
    struct Map
    {
        WORD mask, vk;
    };
    static const Map kMap[] = {
        {XINPUT_GAMEPAD_A, VK_PAD_A}, {XINPUT_GAMEPAD_B, VK_PAD_B}, {XINPUT_GAMEPAD_X, VK_PAD_X}, {XINPUT_GAMEPAD_Y, VK_PAD_Y},
        {XINPUT_GAMEPAD_RIGHT_SHOULDER, VK_PAD_RSHOULDER}, {XINPUT_GAMEPAD_LEFT_SHOULDER, VK_PAD_LSHOULDER},
        {XINPUT_GAMEPAD_DPAD_UP, VK_PAD_DPAD_UP}, {XINPUT_GAMEPAD_DPAD_DOWN, VK_PAD_DPAD_DOWN},
        {XINPUT_GAMEPAD_DPAD_LEFT, VK_PAD_DPAD_LEFT}, {XINPUT_GAMEPAD_DPAD_RIGHT, VK_PAD_DPAD_RIGHT},
        {XINPUT_GAMEPAD_START, VK_PAD_START}, {XINPUT_GAMEPAD_BACK, VK_PAD_BACK},
        {XINPUT_GAMEPAD_LEFT_THUMB, VK_PAD_LTHUMB_PRESS}, {XINPUT_GAMEPAD_RIGHT_THUMB, VK_PAD_RTHUMB_PRESS},
    };
    vrinput::PadState vr;
    WORD now = vrinput::GetPad(&vr) ? vr.buttons : 0;
    WORD changed = now ^ g_keystrokes.lastButtons;
    g_keystrokes.lastButtons = now;
    for (const Map& m : kMap)
        if ((changed & m.mask) && g_keystrokes.count < 32)
        {
            XINPUT_KEYSTROKE& k = g_keystrokes.events[(g_keystrokes.head + g_keystrokes.count++) % 32];
            k = XINPUT_KEYSTROKE{};
            k.VirtualKey = m.vk;
            k.Flags = (now & m.mask) ? XINPUT_KEYSTROKE_KEYDOWN : XINPUT_KEYSTROKE_KEYUP;
            k.UserIndex = 0;
        }
}

template <int N> DWORD WINAPI HookedGetKeystroke(DWORD user, DWORD reserved, PXINPUT_KEYSTROKE keystroke)
{
    g_keystrokeCalls[N].fetch_add(1, std::memory_order_relaxed);
    if (keystroke && (user == 0 || user == XUSER_INDEX_ANY))
    {
        std::lock_guard<std::mutex> lock(g_keystrokes.mutex);
        QueueVrKeystrokesLocked();
        if (g_keystrokes.count > 0)
        {
            *keystroke = g_keystrokes.events[g_keystrokes.head];
            g_keystrokes.head = (g_keystrokes.head + 1) % 32;
            --g_keystrokes.count;
            return ERROR_SUCCESS;
        }
    }
    return g_getKeystroke[N](user, reserved, keystroke);
}

bool HookExport(HMODULE module, const char* label, const char* name, void* detour, void** original)
{
    void* target = reinterpret_cast<void*>(GetProcAddress(module, name));
    if (!target)
        return false;
    MH_STATUS s = MH_CreateHook(target, detour, original);
    if (s == MH_OK)
        s = MH_EnableHook(target);
    BPVR_LOG("%s hook @ %p: %s", label, target, MH_StatusToString(s));
    return s == MH_OK;
}

template <int N> bool HookXInputDll()
{
    // xinput1_3 resolves to the game folder's copy (the one the game uses); the others are system DLLs.
    HMODULE x = LoadLibraryA(kXInputDllNames[N]);
    if (!x)
        return false;
    char path[MAX_PATH] = {};
    GetModuleFileNameA(x, path, MAX_PATH);
    BPVR_LOG("XInput: %s", path);
    std::string base = kXInputDllNames[N];
    bool ok = HookExport(x, (base + " XInputGetState").c_str(), "XInputGetState", reinterpret_cast<void*>(&HookedGetState<N>),
                         reinterpret_cast<void**>(&g_getState[N]));
    HookExport(x, (base + " XInputGetStateEx (#100)").c_str(), reinterpret_cast<const char*>(100),
               reinterpret_cast<void*>(&HookedGetStateEx<N>), reinterpret_cast<void**>(&g_getStateEx[N]));
    HookExport(x, (base + " XInputGetCapabilities").c_str(), "XInputGetCapabilities", reinterpret_cast<void*>(&HookedGetCaps<N>),
               reinterpret_cast<void**>(&g_getCaps[N]));
    HookExport(x, (base + " XInputGetKeystroke").c_str(), "XInputGetKeystroke", reinterpret_cast<void*>(&HookedGetKeystroke<N>),
               reinterpret_cast<void**>(&g_getKeystroke[N]));
    return ok;
}

bool InstallXInput()
{
    bool any = HookXInputDll<0>();
    any = HookXInputDll<1>() || any;
    any = HookXInputDll<2>() || any;
    if (!any)
        BPVR_ERROR("no XInput DLL could be hooked: no virtual pad");
    return any;
}

void LogXInputUse()
{
    static unsigned long long next = 0;
    unsigned long long now = GetTickCount64();
    if (now < next)
        return;
    next = now + 10000;
    char line[256];
    int len = snprintf(line, sizeof(line), "XInput reads of pad 0 so far:");
    for (int i = 0; i < kXInputDlls; ++i)
        len += snprintf(line + len, sizeof(line) - len, " %s %lld/%lld/%lld", kXInputDllNames[i], g_stateCalls[i][0].load(),
                        g_stateCalls[i][1].load(), g_keystrokeCalls[i].load());
    BPVR_DETAIL("%s (GetState/GetStateEx/GetKeystroke)", line);
}

// ---- Present ----
using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
PresentFn g_present = nullptr;
bool g_frameStereo = false; // (FRAME TIMING: stereo ran this frame)
std::atomic<bool> g_swapChainWindowed{true}; // exclusive fullscreen keeps the real size (its buffer isn't enlarged)

void OnPresent(IDXGISwapChain* swapChain)
{
    readback::OnPresent();
    suntiles::OnPresent();
    culltrace::Frame(); // CULLING TRACE: the button and the frame steps
    nvgcut::Frame();    // NVG LENS CUT: the frame counter, the 5 s log
    stereo::OnPresent();
    nvg::Frame(); // NIGHT VISION: the d-pad log
    LogXInputUse();
    vr::FrameStamp stamp; // flat unless stereo is running
    g_frameStereo = false;
    if (!vr::IsConnected())
        return;
    stereo::StampForPresent(&stamp);
    g_frameStereo = stamp.stereo; // (FRAME TIMING: only while stereo runs)
    ID3D11Device* device = nullptr;
    ID3D11Texture2D* backBuffer = nullptr;
    if (SUCCEEDED(swapChain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&device))) &&
        SUCCEEDED(swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backBuffer))))
    {
        ID3D11DeviceContext* context = nullptr;
        device->GetImmediateContext(&context);
        smaa::Draw(device, context, backBuffer, stamp); // SMAA: before the sharpening
        sharpen::Draw(device, context, backBuffer, stamp); // VR SHARPENING: before the optic's window

        scopeview::Draw(device, context, backBuffer, stamp); // SCOPE VIEW: the optic's window into the eye half / halves
        vr::PublishEyes(device, context, backBuffer, stamp); // pairs alternating-eye frames, else as is
        if (context)
            context->Release();
    }
    if (backBuffer)
        backBuffer->Release();
    if (device)
        device->Release();
}

// FRAME TIMING (perf.h): the game's frame interval measured at each Present, the time the real Present blocked, and every
// 5 s one line with the mod's own time per frame and how long each new image stayed up in the headset.
long long g_presentCallStart = 0, g_presentCallEnd = 0;
void FrameTiming(long long tEnter)
{
    static long long lastEnter = 0, windowStart = 0, blockTicks = 0;
    static int frames = 0;
    static double sum = 0.0, sumSq = 0.0, maxMs = 0.0;
    static double intervals[1024];
    blockTicks += g_presentCallEnd - g_presentCallStart;
    if (lastEnter)
    {
        const double ms = perf::ToMs(tEnter - lastEnter);
        if (ms < 1000.0) // (not across a pause / load)
        {
            if (frames < 1024)
                intervals[frames] = ms;
            ++frames;
            sum += ms;
            sumSq += ms * ms;
            maxMs = std::fmax(maxMs, ms);
        }
    }
    lastEnter = tEnter;
    if (!windowStart)
        windowStart = tEnter;
    if (perf::ToMs(tEnter - windowStart) < 5000.0)
        return;
    const double secs = perf::ToMs(tEnter - windowStart) / 1000.0;
    double mod[perf::kBucketCount];
    for (int b = 0; b < perf::kBucketCount; ++b)
        mod[b] = perf::ToMs(perf::g_ticks[b].exchange(0, std::memory_order_relaxed));
    int held[6];
    for (int i = 0; i < 6; ++i)
        held[i] = perf::g_held[i].exchange(0, std::memory_order_relaxed);
    if (frames > 0 && settings::kLogFrameTiming && g_frameStereo)
    {
        const double avg = sum / frames, sd = std::sqrt(std::fmax(0.0, sumSq / frames - avg * avg));
        int slow = 0;
        for (int i = 0; i < frames && i < 1024; ++i)
            if (intervals[i] > 1.5 * avg)
                ++slow;
        double modTotal = 0.0;
        for (int b = 0; b < perf::kBucketCount; ++b)
            modTotal += mod[b];
        char parts[256] = "";
        size_t used = 0;
        for (int b = 0; b < perf::kBucketCount && used < sizeof(parts); ++b)
            used += static_cast<size_t>(snprintf(parts + used, sizeof(parts) - used, "%s%s %.2f", b ? ", " : "", perf::kBucketNames[b], mod[b] / frames));
        static int lines = 0;
        if (lines++ < 2000)
            BPVR_LOG("frame timing (%.1f s, AER %s): %.1f fps, frame %.1f ms avg / %.1f max, spread %.1f ms, %d of %d over 1.5x the average; "
                     "the real Present blocked %.1f ms a frame; the mod %.2f ms a frame (%s); each new image stayed up 1/2/3/4/5+ headset "
                     "frames: %d/%d/%d/%d/%d",
                     secs, settings::AerOn() ? "on" : "off", frames / secs, avg, maxMs, sd, slow, frames, perf::ToMs(blockTicks) / frames,
                     modTotal / frames, parts, held[1], held[2], held[3], held[4], held[5]);
        snprintf(settings::gFrameTimingNote, sizeof(settings::gFrameTimingNote), "%.0f fps, %.1f ms spread, mod %.2f ms", frames / secs, sd,
                 modTotal / frames);
    }
    windowStart = tEnter;
    frames = 0;
    sum = sumSq = maxMs = 0.0;
    blockTicks = 0;
}

HRESULT HookedPresentBody(IDXGISwapChain* swapChain, UINT sync, UINT flags)
{
    DXGI_SWAP_CHAIN_DESC d{};
    swapChain->GetDesc(&d);
    static UINT lastW = 0, lastH = 0;
    if (d.BufferDesc.Width != lastW || d.BufferDesc.Height != lastH)
    {
        lastW = d.BufferDesc.Width;
        lastH = d.BufferDesc.Height;
        RECT client{};
        GetClientRect(d.OutputWindow, &client);
        BPVR_LOG("Present: buffer %ux%u format %d, window %ldx%ld, %s, swap effect %d", lastW, lastH, d.BufferDesc.Format,
                 client.right, client.bottom, d.Windowed ? "windowed" : "fullscreen", d.SwapEffect);
    }
    g_swapChainWindowed.store(d.Windowed != FALSE);
    stereo::NoteBackBuffer(d.BufferDesc.Width, d.BufferDesc.Height);
    rendersize::OnPresent(d.BufferDesc.Width, d.BufferDesc.Height);
    if (!(flags & DXGI_PRESENT_TEST))
    {
        perf::Scope work(perf::kPresentWork); // (FRAME TIMING: the HUD per eye and everything in OnPresent)
        // HUD PER EYE: the back buffer (compared by pointer only; the reference is dropped at once) and this frame's shift.
        ID3D11Texture2D* back = nullptr;
        if (SUCCEEDED(swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back))) && back)
        {
            hudeye::OnPresent(back, d.BufferDesc.Width, d.BufferDesc.Height);
            back->Release();
        }
        OnPresent(swapChain);
    }
    g_presentCallStart = perf::Now();
    const HRESULT hr = g_present(swapChain, sync, flags);
    g_presentCallEnd = perf::Now();
    return hr;
}

HRESULT STDMETHODCALLTYPE HookedPresent(IDXGISwapChain* swapChain, UINT sync, UINT flags)
{
    const long long tEnter = perf::Now();
    const HRESULT hr = HookedPresentBody(swapChain, sync, flags);
    if (!(flags & DXGI_PRESENT_TEST))
        FrameTiming(tEnter);
    return hr;
}

// ---- A swap chain buffer larger than the window (kRenderScale, windowed only) ----
// Only a request for the window's own size (or 0 = "the window's size") is enlarged, so a buffer that is already
// enlarged is never enlarged again. Windows scales the larger buffer down into the window for the desktop.
using CreateSwapChainFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
using CreateSwapChainForHwndFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
                                                             const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
using ResizeBuffersFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
CreateSwapChainFn g_createSwapChain = nullptr;
CreateSwapChainForHwndFn g_createSwapChainForHwnd = nullptr;
ResizeBuffersFn g_resizeBuffers = nullptr;

bool ScaleToWindow(HWND hwnd, UINT* w, UINT* h, const char* what)
{
    if (settings::gActiveRenderScale <= 1.0f)
        return false;
    RECT client{};
    if (!GetClientRect(hwnd, &client) || client.right <= 0 || client.bottom <= 0)
        return false;
    const UINT cw = static_cast<UINT>(client.right), ch = static_cast<UINT>(client.bottom);
    const bool windowSize = (*w == 0 && *h == 0) || (*w == cw && *h == ch);
    if (!windowSize)
    {
        BPVR_LOG("%s %ux%u: not the window's size (%ux%u), left as is", what, *w, *h, cw, ch);
        return false;
    }
    // (2026-12-14, user: "remove the render scale cap" -- the dashboard went to 2.0. Now only D3D11's 16384 px per side
    // limits it: a scale past that for this window is lowered to the largest that fits, for the whole session, instead of
    // leaving the buffer at the window's size.)
    {
        const UINT longest = cw > ch ? cw : ch;
        if (longest && static_cast<float>(longest) * settings::gActiveRenderScale > 16384.0f)
        {
            const float fit = std::floor(16384.0f / static_cast<float>(longest) * 100.0f) / 100.0f;
            BPVR_LOG("%s: render scale %.2f would need a buffer over the GPU's 16384 px per side for a %ux%u window: x%.2f used", what,
                     settings::gActiveRenderScale, cw, ch, fit);
            settings::gActiveRenderScale = fit;
        }
    }
    UINT sw = static_cast<UINT>(cw * settings::gActiveRenderScale + 0.5f) & ~1u, sh = static_cast<UINT>(ch * settings::gActiveRenderScale + 0.5f) & ~1u;
    if (sw > 16384 || sh > 16384)
        return false;
    BPVR_LOG("%s: %ux%u window -> %ux%u buffer (x%.2f)", what, cw, ch, sw, sh, settings::gActiveRenderScale);
    *w = sw;
    *h = sh;
    return true;
}

HRESULT STDMETHODCALLTYPE HookedCreateSwapChain(IDXGIFactory* factory, IUnknown* device, DXGI_SWAP_CHAIN_DESC* desc,
                                                IDXGISwapChain** out)
{
    nvg::WatchDevice(device); // NIGHT VISION: the game's shaders as they're made
    if (desc && desc->Windowed && desc->OutputWindow)
    {
        DXGI_SWAP_CHAIN_DESC copy = *desc;
        if (ScaleToWindow(copy.OutputWindow, &copy.BufferDesc.Width, &copy.BufferDesc.Height, "CreateSwapChain"))
            return g_createSwapChain(factory, device, &copy, out);
    }
    return g_createSwapChain(factory, device, desc, out);
}

HRESULT STDMETHODCALLTYPE HookedCreateSwapChainForHwnd(IDXGIFactory2* factory, IUnknown* device, HWND hwnd,
                                                       const DXGI_SWAP_CHAIN_DESC1* desc,
                                                       const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen,
                                                       IDXGIOutput* output, IDXGISwapChain1** out)
{
    nvg::WatchDevice(device); // NIGHT VISION
    if (desc && (!fullscreen || fullscreen->Windowed))
    {
        DXGI_SWAP_CHAIN_DESC1 copy = *desc;
        if (ScaleToWindow(hwnd, &copy.Width, &copy.Height, "CreateSwapChainForHwnd"))
        {
            copy.Scaling = DXGI_SCALING_STRETCH;
            return g_createSwapChainForHwnd(factory, device, hwnd, &copy, fullscreen, output, out);
        }
    }
    return g_createSwapChainForHwnd(factory, device, hwnd, desc, fullscreen, output, out);
}

HRESULT STDMETHODCALLTYPE HookedResizeBuffers(IDXGISwapChain* swapChain, UINT count, UINT w, UINT h, DXGI_FORMAT format,
                                              UINT flags)
{
    BOOL fullscreen = FALSE;
    swapChain->GetFullscreenState(&fullscreen, nullptr);
    DXGI_SWAP_CHAIN_DESC d{};
    if (!fullscreen && SUCCEEDED(swapChain->GetDesc(&d)))
        ScaleToWindow(d.OutputWindow, &w, &h, "ResizeBuffers");
    return g_resizeBuffers(swapChain, count, w, h, format, flags);
}

// THE ENGINE'S WINDOW SIZE (2026-11-24, third test: buffer 5712x2928, but the engine reset its main output to the
// 3808x1952 window every frame and drew into the buffer's top-left). Its per-frame output check (GRB.exe+2BAD80)
// reads the window rectangle through GRB.exe+76C5F0, an imported call (slot GRB.exe+4526E58) returning to
// GRB.exe+76C611. That one call -- and no other caller -- is told the scaled size, so the engine sizes its output,
// views and UI to the buffer.
using GetRectFn = BOOL(WINAPI*)(HWND, LPRECT);
GetRectFn g_getWindowRectFn = nullptr;
constexpr uintptr_t kWindowRectImport = 0x4526E58;
constexpr uintptr_t kWindowRectReturn = 0x76C611;

BOOL WINAPI HookedEngineWindowRect(HWND hwnd, LPRECT rect)
{
    BOOL ok = g_getWindowRectFn(hwnd, rect);
    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (ok && rect && settings::gActiveRenderScale > 1.0f && g_swapChainWindowed.load() && reinterpret_cast<uintptr_t>(_ReturnAddress()) == base + kWindowRectReturn)
    {
        const LONG w = rect->right - rect->left, h = rect->bottom - rect->top;
        if (w > 0 && h > 0)
        {
            rect->right = rect->left + static_cast<LONG>(static_cast<UINT>(w * settings::gActiveRenderScale + 0.5f) & ~1u);
            rect->bottom = rect->top + static_cast<LONG>(static_cast<UINT>(h * settings::gActiveRenderScale + 0.5f) & ~1u);
        }
    }
    return ok;
}

void InstallEngineWindowRectHook()
{
    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    void* target = nullptr;
    __try
    {
        target = *reinterpret_cast<void* const*>(base + kWindowRectImport);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        target = nullptr;
    }
    HMODULE user32 = GetModuleHandleA("user32.dll");
    const char* name = target == reinterpret_cast<void*>(GetProcAddress(user32, "GetClientRect"))   ? "GetClientRect"
                       : target == reinterpret_cast<void*>(GetProcAddress(user32, "GetWindowRect")) ? "GetWindowRect"
                                                                                                    : nullptr;
    if (!name)
    {
        BPVR_LOG("engine window-size import (GRB.exe+%IX) is %p: not GetClientRect / GetWindowRect, not hooked", kWindowRectImport,
                 target);
        return;
    }
    MH_STATUS s = MH_CreateHook(target, reinterpret_cast<void*>(&HookedEngineWindowRect), reinterpret_cast<void**>(&g_getWindowRectFn));
    if (s == MH_OK)
        s = MH_EnableHook(target);
    BPVR_LOG("engine window size: %s hook @ %p: %s (scaled only for the call returning to GRB.exe+%IX)", name, target,
             MH_StatusToString(s), kWindowRectReturn);
}

bool HookAt(void* target, void* detour, void** original, const char* name)
{
    if (!target)
        return false;
    MH_STATUS s = MH_CreateHook(target, detour, original);
    if (s == MH_OK)
        s = MH_EnableHook(target);
    BPVR_LOG("%s hook @ %p: %s", name, target, MH_StatusToString(s));
    return s == MH_OK;
}

bool InstallPresent()
{
    // A throwaway device + swap chain on a hidden window, only to find Present's address in dxgi.dll.
    WNDCLASSA wc{};
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.lpszClassName = "bpvr_dummy";
    RegisterClassA(&wc);
    HWND hwnd = CreateWindowA(wc.lpszClassName, "", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 1;
    sd.BufferDesc.Width = 64;
    sd.BufferDesc.Height = 64;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    IDXGISwapChain* sc = nullptr;
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                               &sd, &sc, &dev, nullptr, &ctx);
    void* present = nullptr;
    void* resizeBuffers = nullptr;
    void* createSwapChain = nullptr;
    void* createSwapChainForHwnd = nullptr;
    if (SUCCEEDED(hr) && sc)
    {
        present = (*reinterpret_cast<void***>(sc))[8];
        resizeBuffers = (*reinterpret_cast<void***>(sc))[13];
        // The factory's swap chain creation: IDXGIFactory slot 10, IDXGIFactory2 slot 15.
        IDXGIDevice* dxgiDevice = nullptr;
        IDXGIAdapter* adapter = nullptr;
        IDXGIFactory* factory = nullptr;
        if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDevice))) &&
            SUCCEEDED(dxgiDevice->GetAdapter(&adapter)) &&
            SUCCEEDED(adapter->GetParent(__uuidof(IDXGIFactory), reinterpret_cast<void**>(&factory))))
        {
            createSwapChain = (*reinterpret_cast<void***>(factory))[10];
            IDXGIFactory2* factory2 = nullptr;
            if (SUCCEEDED(factory->QueryInterface(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&factory2))))
            {
                createSwapChainForHwnd = (*reinterpret_cast<void***>(factory2))[15];
                factory2->Release();
            }
        }
        if (factory)
            factory->Release();
        if (adapter)
            adapter->Release();
        if (dxgiDevice)
            dxgiDevice->Release();
    }
    if (ctx && dev)
        readback::Install(ctx); // Map's code is d3d11's, shared with the game's device (the AER pop-in fix)
        rendersize::Install(dev, ctx); // OMSetRenderTargets: the scene's real render size, logged when it changes
        hudeye::Install(dev, ctx);     // HUD PER EYE: viewport / scissor / draw calls (the HUD moved per eye in stereo)
        suntiles::Install(dev, ctx);   // Unmap / UpdateSubresource: the sun tile classification constants (mode 2 fix)
        culltrace::Install(dev, ctx);  // CULLING TRACE: CS bindings, Dispatch, buffer copies (only work while a trace runs)
        nvg::WatchDevice(dev);         // NIGHT VISION: CreatePixelShader hooked now, before the game makes its device and engine shaders
                                       // (2026-12-11: at the swap chain was too late -- the lighting shaders were already made)
    if (ctx)
        ctx->Release();
    if (sc)
        sc->Release();
    if (dev)
        dev->Release();
    DestroyWindow(hwnd);
    UnregisterClassA(wc.lpszClassName, wc.hInstance);
    if (!present)
    {
        BPVR_ERROR("dummy swap chain FAILED (hr=0x%08lX): no Present hook", hr);
        return false;
    }
    MH_STATUS s = MH_CreateHook(present, reinterpret_cast<void*>(&HookedPresent), reinterpret_cast<void**>(&g_present));
    if (s == MH_OK)
        s = MH_EnableHook(present);
    BPVR_LOG("Present hook @ %p: %s", present, MH_StatusToString(s));
    if (settings::gActiveRenderScale > 1.0f)
    {
        HookAt(resizeBuffers, reinterpret_cast<void*>(&HookedResizeBuffers), reinterpret_cast<void**>(&g_resizeBuffers), "ResizeBuffers");
        HookAt(createSwapChain, reinterpret_cast<void*>(&HookedCreateSwapChain), reinterpret_cast<void**>(&g_createSwapChain),
               "CreateSwapChain");
        HookAt(createSwapChainForHwnd, reinterpret_cast<void*>(&HookedCreateSwapChainForHwnd),
               reinterpret_cast<void**>(&g_createSwapChainForHwnd), "CreateSwapChainForHwnd");
        InstallEngineWindowRectHook();
    }
    return s == MH_OK;
}

} // namespace

void InstallAll()
{
    MH_STATUS s = MH_Initialize();
    if (s != MH_OK && s != MH_ERROR_ALREADY_INITIALIZED)
    {
        BPVR_LOG("MH_Initialize: %s", MH_StatusToString(s));
        return;
    }
    InstallXInput();
    InstallPresent();
    vr::Start();
}

unsigned short LastPadButtons() { return g_lastButtons.load(std::memory_order_relaxed); }

} // namespace bpvr::hooks
