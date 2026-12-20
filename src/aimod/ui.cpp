// GRB AI Tuner: the in-game overlay's thread (flat screen). It finds the game window, installs the Present hook and the
// input hooks once the game is up, and then runs the menu: the hotkey opens / closes it, the window's / DirectInput's
// mouse and keyboard and (optionally) a controller drive it, and each new image goes to the Present hook. It also starts
// the SteamVR tab's thread. Nothing here touches GRB.exe.

#include "ui.h"

#include "input.h"
#include "log.h"
#include "overlay.h"
#include "settings.h"
#include "ui_canvas.h"
#include "ui_source.h"
#include "vr_tab.h"

#include <windows.h>
#include <Xinput.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <vector>

namespace bpai::ui {

namespace {

std::atomic<bool> g_stop{false}, g_started{false};
HANDLE g_thread = nullptr, g_wake = nullptr;
SRWLOCK g_statusLock = SRWLOCK_INIT;
HostStatus g_status;

constexpr ULONGLONG kSettleMs = 5000;      // the game window up this long before the hooks go in
constexpr ULONGLONG kProxyWaitMs = 60000;  // with a dxgi.dll proxy (Breakpoint VR): wait this long for its Present hook

// ---- the game window: the largest visible top-level window of this process ----
struct FindCtx
{
    DWORD pid;
    HWND best;
    long long area;
};

BOOL CALLBACK EnumProc(HWND h, LPARAM p)
{
    FindCtx* c = reinterpret_cast<FindCtx*>(p);
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid != c->pid || !IsWindowVisible(h) || GetWindow(h, GW_OWNER))
        return TRUE;
    wchar_t cls[64] = {};
    GetClassNameW(h, cls, 64);
    if (wcscmp(cls, L"bpai_dummy") == 0 || wcscmp(cls, L"bpvr_dummy") == 0 || wcscmp(cls, L"ConsoleWindowClass") == 0)
        return TRUE;
    RECT r{};
    GetClientRect(h, &r);
    const long long area = static_cast<long long>(r.right) * r.bottom;
    if (r.right >= 640 && r.bottom >= 360 && area > c->area)
    {
        c->best = h;
        c->area = area;
    }
    return TRUE;
}

HWND FindGameWindow()
{
    FindCtx c{GetCurrentProcessId(), nullptr, 0};
    EnumWindows(EnumProc, reinterpret_cast<LPARAM>(&c));
    return c.best;
}

// A dxgi.dll that isn't Windows' own (Breakpoint VR's proxy in the game folder, or another wrapper).
bool DxgiProxy(std::string* path)
{
    HMODULE d = GetModuleHandleW(L"dxgi.dll");
    if (!d)
        return false;
    char p[MAX_PATH] = {}, sys[MAX_PATH] = {};
    GetModuleFileNameA(d, p, MAX_PATH);
    GetSystemDirectoryA(sys, MAX_PATH);
    *path = p;
    const size_t n = strlen(sys);
    return !(_strnicmp(p, sys, n) == 0 && (p[n] == '\\' || p[n] == '/'));
}

// ---- controller ----
using XInputGetStateFn = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);

XInputGetStateFn LoadXInput()
{
    static XInputGetStateFn fn = [] {
        const wchar_t* const names[] = {L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll"};
        for (const wchar_t* n : names)
            if (HMODULE m = LoadLibraryW(n))
                if (auto f = reinterpret_cast<XInputGetStateFn>(GetProcAddress(m, "XInputGetState")))
                    return f;
        return static_cast<XInputGetStateFn>(nullptr);
    }();
    return fn;
}

struct PadState
{
    WORD last = 0;
    ULONGLONG repeatAt[16] = {};
    ULONGLONG lastTick = 0;
    bool any = false;
};

constexpr WORD kTrigL = 0x0400, kTrigR = 0x0800; // (bits XInput leaves unused: the triggers as buttons)

bool PadNav(Menu& menu, PadState& ps)
{
    XInputGetStateFn get = LoadXInput();
    const ULONGLONG now = GetTickCount64();
    const float dt = ps.lastTick ? std::min(0.1f, (now - ps.lastTick) / 1000.0f) : 0.0f;
    ps.lastTick = now;
    XINPUT_STATE st{};
    bool got = false;
    for (DWORD i = 0; get && i < 4 && !got; ++i)
        got = get(i, &st) == ERROR_SUCCESS;
    if (!got)
    {
        ps.last = 0;
        return false;
    }
    WORD b = st.Gamepad.wButtons;
    const float lx = st.Gamepad.sThumbLX / 32767.0f, ly = st.Gamepad.sThumbLY / 32767.0f, ry = st.Gamepad.sThumbRY / 32767.0f;
    if (ly > 0.6f)
        b |= XINPUT_GAMEPAD_DPAD_UP;
    if (ly < -0.6f)
        b |= XINPUT_GAMEPAD_DPAD_DOWN;
    if (lx < -0.6f)
        b |= XINPUT_GAMEPAD_DPAD_LEFT;
    if (lx > 0.6f)
        b |= XINPUT_GAMEPAD_DPAD_RIGHT;
    if (st.Gamepad.bLeftTrigger > 128)
        b |= kTrigL;
    if (st.Gamepad.bRightTrigger > 128)
        b |= kTrigR;
    const WORD pressed = static_cast<WORD>(b & ~ps.last);
    bool acted = false;
    struct Rep
    {
        WORD bit;
        Nav nav;
    };
    const Rep reps[] = {{XINPUT_GAMEPAD_DPAD_UP, Nav::Up},     {XINPUT_GAMEPAD_DPAD_DOWN, Nav::Down}, {XINPUT_GAMEPAD_DPAD_LEFT, Nav::Left},
                        {XINPUT_GAMEPAD_DPAD_RIGHT, Nav::Right}, {kTrigL, Nav::BigLeft},              {kTrigR, Nav::BigRight}};
    for (int i = 0; i < 6; ++i)
    {
        const WORD bit = reps[i].bit;
        if (!(b & bit))
            continue;
        if (pressed & bit)
        {
            menu.Navigate(reps[i].nav);
            ps.repeatAt[i] = now + 400;
            acted = true;
        }
        else if (now >= ps.repeatAt[i])
        {
            menu.Navigate(reps[i].nav);
            ps.repeatAt[i] = now + 90;
            acted = true;
        }
    }
    if (pressed & XINPUT_GAMEPAD_A)
        menu.Navigate(Nav::Activate);
    if (pressed & XINPUT_GAMEPAD_B)
        menu.Navigate(Nav::Back);
    if (pressed & XINPUT_GAMEPAD_X)
        menu.Navigate(Nav::Reset);
    if (pressed & XINPUT_GAMEPAD_LEFT_SHOULDER)
        menu.Navigate(Nav::PrevPage);
    if (pressed & XINPUT_GAMEPAD_RIGHT_SHOULDER)
        menu.Navigate(Nav::NextPage);
    if (pressed & (XINPUT_GAMEPAD_START | XINPUT_GAMEPAD_BACK))
        menu.Navigate(Nav::Back);
    if (std::fabs(ry) > 0.25f && dt > 0.0f)
    {
        menu.Scroll(ry * 1400.0f * dt);
        acted = true;
    }
    acted = acted || pressed != 0;
    ps.last = b;
    ps.any = true;
    return acted;
}

std::string Fmt(const char* fmt, ...)
{
    char b[400];
    va_list a;
    va_start(a, fmt);
    vsnprintf(b, sizeof(b), fmt, a);
    va_end(a);
    return b;
}

// ---- the in-game menu ----
struct Flat
{
    bool open = false;
    ULONGLONG lastToggle = 0, openedAt = 0;
    // pointer, in client pixels
    float px = 0.0f, py = 0.0f;
    ULONGLONG lastAbs = 0, lastDi = 0, lastRel = 0;
    int buttonSource = -1, wheelSource = -1;
    ULONGLONG buttonTick = 0, wheelTick = 0;
    bool leftDown = false;
    // layout
    int cw = 0, ch = 0, x = 0, y = 0, w = 0, h = 0;
    float scale = 1.0f;
    std::vector<uint8_t> shown;
    int shownX = -1, shownY = -1, shownCw = 0, shownCh = 0;
};

float DesignX(const Flat& f, float px) { return (px - f.x) / f.scale; }
float DesignY(const Flat& f, float py) { return (py - f.y) / f.scale; }

// One event source acts for the buttons (and one for the wheel) at a time: the first that reports, until it has been
// quiet for 3 s -- so a click seen both as a window message and by DirectInput counts once.
bool TakeSource(int* source, ULONGLONG* tick, int s, ULONGLONG now)
{
    if (*source >= 0 && *source != s && now - *tick < 3000)
        return false;
    *source = s;
    *tick = now;
    return true;
}

void Close(Flat& f, Menu& menu)
{
    if (!f.open)
        return;
    f.open = false;
    menu.OnClosed();
    overlay::HideMenu();
    input::SetCapture(false, false);
    f.shown.clear();
    BPAI_DETAIL("in-game menu closed");
}

void Open(Flat& f, Menu& menu, HWND hwnd)
{
    f.open = true;
    f.openedAt = GetTickCount64();
    f.buttonSource = f.wheelSource = -1;
    f.leftDown = false;
    f.shown.clear();
    f.shownX = f.shownY = -1;
    menu.OnOpened();
    // The pointer starts where the system cursor is (when it is over the game), else in the middle.
    RECT cr{};
    GetClientRect(hwnd, &cr);
    POINT p{};
    if (GetCursorPos(&p) && ScreenToClient(hwnd, &p) && p.x >= 0 && p.y >= 0 && p.x < cr.right && p.y < cr.bottom)
    {
        f.px = static_cast<float>(p.x);
        f.py = static_cast<float>(p.y);
    }
    else
    {
        f.px = cr.right * 0.5f;
        f.py = cr.bottom * 0.5f;
    }
    BPAI_DETAIL("in-game menu opened");
}

DWORD WINAPI Thread(void*)
{
    Source& src = ApiSource();
    Menu menu(src, Host::Flat);
    Canvas canvas;
    Flat f;
    PadState pad;
    input::Init(g_wake);
    vrtab::Start();
    BPAI_LOG("menu: in-game menu hotkey %s (Options page / bpai_settings.ini); SteamVR tab %s", src.Hotkey().c_str(),
             src.VrTab() ? "on" : "off");

    enum class Stage
    {
        WaitWindow,
        Settle,
        WaitProxy,
        Done,
        Failed,
    } stage = Stage::WaitWindow;
    HWND found = nullptr;
    ULONGLONG windowSince = 0, preparedAt = 0, nextTry = 0, nextStatus = 0, nextSettings = 0;
    int tries = 0;
    bool proxy = false, hotHeld = false, said = false, diTried = false;
    unsigned hotVk = VK_F10, hotMods = 1;
    bool block = true, gamepad = false;
    double menuScale = 1.0;
    // (2026-12-20) the Behaviour tab's next-profile key and the short note it shows over the game
    unsigned profVk = 0, profMods = 0;
    bool profHeld = false, toastShown = false;
    ULONGLONG lastProfileKey = 0, toastUntil = 0;
    Canvas toast;
    std::string installNote = "In-game menu: waiting for the game window";
    std::vector<input::Event> events;

    while (!g_stop.load())
    {
        const ULONGLONG now = GetTickCount64();
        // ---- hooks, once the game is up ----
        if (stage == Stage::WaitWindow && now >= nextTry)
        {
            nextTry = now + 500;
            if ((found = FindGameWindow()) != nullptr)
            {
                windowSince = now;
                stage = Stage::Settle;
            }
        }
        if (stage == Stage::Settle && now - windowSince >= kSettleMs && now >= nextTry)
        {
            std::string note;
            if (!diTried)
            {
                diTried = true;
                if (input::InstallDirectInput(&note))
                    BPAI_LOG("menu: %s", note.c_str());
                else
                    BPAI_ERROR("menu: %s", note.c_str());
            }
            if (overlay::Prepare(&note))
            {
                std::string path;
                proxy = DxgiProxy(&path);
                BPAI_LOG("menu: %s%s", note.c_str(),
                         proxy ? (std::string("; dxgi.dll is a proxy (") + path + "): waiting for its own Present hook first").c_str() : "");
                preparedAt = now;
                stage = Stage::WaitProxy;
            }
            else
            {
                ++tries;
                BPAI_ERROR("menu: %s%s", note.c_str(), tries < 5 ? " (tried again in 30 s)" : " (in-game menu not available this session)");
                installNote = "In-game menu: not available (" + note + ")";
                nextTry = now + 30000;
                if (tries >= 5)
                    stage = Stage::Failed;
            }
        }
        if (stage == Stage::WaitProxy)
        {
            const bool hooked = overlay::PresentCodeHooked();
            if (!proxy || hooked || now - preparedAt > kProxyWaitMs)
            {
                std::string note;
                if (overlay::Install(&note))
                {
                    BPAI_LOG("menu: %s%s", note.c_str(), proxy && !hooked ? " (the proxy's Present hook never showed up)" : "");
                    stage = Stage::Done;
                }
                else
                {
                    BPAI_ERROR("menu: Present hook not installed: %s", note.c_str());
                    installNote = "In-game menu: not available (" + note + ")";
                    stage = Stage::Failed;
                }
            }
        }
        // The game window's input: the swap chain's window once Present has run, else the one found.
        if (stage != Stage::WaitWindow)
        {
            HWND target = overlay::Window();
            if (!target && found && IsWindow(found))
                target = found;
            if (target && target != input::Subclassed())
            {
                std::string note;
                if (input::Subclass(target, &note))
                {
                    if (!note.empty())
                        BPAI_LOG("menu: %s", note.c_str());
                }
                else if (!note.empty())
                    BPAI_ERROR("menu: %s", note.c_str());
            }
        }
        HWND hwnd = input::Subclassed();
        if (!hwnd)
            hwnd = overlay::Window(); // (not subclassed: the menu still shows, driven by DirectInput and the controller)
        bool focused = false;
        {
            const HWND fg = GetForegroundWindow();
            DWORD pid = 0;
            if (fg)
                GetWindowThreadProcessId(fg, &pid);
            focused = pid == GetCurrentProcessId();
        }

        // ---- settings (cheap, but not every pass) ----
        if (now >= nextSettings)
        {
            nextSettings = now + 250;
            unsigned vk, mods;
            if (settings::ParseHotkey(src.Hotkey(), &vk, &mods))
            {
                hotVk = vk;
                hotMods = mods;
            }
            block = src.BlockGameInput();
            gamepad = src.MenuGamepad();
            menuScale = src.MenuScale();
            if (!settings::ParseHotkey(src.ProfileHotkey(), &profVk, &profMods)) // ("None": no key)
                profVk = 0;
        }
        // With SteamVR running the menu is the AI Tuner tab in the dashboard -- but only while that tab is actually there:
        // with the tab off (or not made) the in-game menu stays the way to reach the settings, drawn into the game image.
        const bool vrActive = vrtab::VrActive(), tabShown = vrtab::TabShown();
        const bool flatOk = overlay::Installed() && overlay::LastPresent() != 0 && !tabShown && hwnd;
        overlay::SetSuppressed(tabShown);
        // (no hotkey while a value is typed or a key is being captured: those keys are the menu's)
        const bool hotkeyOn = flatOk && !menu.CapturingHotkey() && !menu.TextActive();
        input::SetHotkey(hotVk, hotMods, hotkeyOn);

        // ---- the hotkey: from the window / DirectInput, or seen pressed here (the game window in front) ----
        input::Drain(&events);
        bool toggle = false;
        for (const input::Event& e : events)
            toggle = toggle || e.type == input::Event::Type::Hotkey;
        {
            bool down = false;
            if (hotkeyOn && focused && (GetAsyncKeyState(static_cast<int>(hotVk)) & 0x8000))
            {
                const unsigned m = ((GetAsyncKeyState(VK_CONTROL) & 0x8000) ? 1u : 0u) | ((GetAsyncKeyState(VK_SHIFT) & 0x8000) ? 2u : 0u) |
                                   ((GetAsyncKeyState(VK_MENU) & 0x8000) ? 4u : 0u);
                down = m == hotMods;
            }
            if (down && !hotHeld)
                toggle = true;
            hotHeld = down;
        }
        if (toggle && now - f.lastToggle > 300)
        {
            f.lastToggle = now;
            if (f.open)
                Close(f, menu);
            else if (flatOk)
            {
                Open(f, menu, hwnd);
                pad.last = 0xFFFF; // (buttons held now act only once pressed again)
            }
            else if (!said)
            {
                said = true;
                BPAI_LOG("menu: hotkey pressed, but the in-game menu can't show yet (%s)",
                         tabShown ? "the AI Tuner tab is in the SteamVR dashboard: use it there" : installNote.c_str());
            }
        }
        // ---- (2026-12-20) the next-profile key: seen pressed with the game in front (the game sees the key too) ----
        {
            bool down = false;
            if (profVk && focused && !menu.TextActive() && !menu.CapturingHotkey() && (GetAsyncKeyState(static_cast<int>(profVk)) & 0x8000))
            {
                const unsigned m = ((GetAsyncKeyState(VK_CONTROL) & 0x8000) ? 1u : 0u) | ((GetAsyncKeyState(VK_SHIFT) & 0x8000) ? 2u : 0u) |
                                   ((GetAsyncKeyState(VK_MENU) & 0x8000) ? 4u : 0u);
                down = m == profMods && !(profVk == hotVk && profMods == hotMods);
            }
            if (down && !profHeld && now - lastProfileKey > 300)
            {
                lastProfileKey = now;
                const std::string name = src.CycleProfile(1);
                const std::string text = "Behaviour profile: " + name + (src.Enabled() ? "" : "   (AI changes are OFF)");
                if (f.open)
                    menu.Notify(text);
                else if (flatOk && hwnd)
                {
                    // A small note at the top of the game image for 2.5 s (no input is taken)
                    RECT cr{};
                    GetClientRect(hwnd, &cr);
                    const float sc = std::max(0.5f, std::min(3.0f, static_cast<float>(menuScale) * cr.bottom / 1080.0f));
                    const int tw = static_cast<int>(std::lround(560 * sc)), th = static_cast<int>(std::lround(64 * sc));
                    if (cr.right > tw && cr.bottom > th && toast.Resize(tw, th, sc))
                    {
                        toast.Fill(RectF{0, 0, 560, 64}, RGB(28, 31, 36));
                        toast.Frame(RectF{0, 0, 560, 64}, RGB(214, 170, 72), 2.0f);
                        toast.Text(text, RectF{14, 4, 546, 38}, Font::Header, RGB(230, 232, 236), DT_CENTER | DT_END_ELLIPSIS);
                        toast.Text(src.ProfileHotkey() + ": next profile   |   " + src.Hotkey() + ": AI Tuner menu",
                                   RectF{14, 36, 546, 60}, Font::Small, RGB(150, 156, 166), DT_CENTER | DT_END_ELLIPSIS);
                        toast.Flush();
                        overlay::SetPointer(false, 0, 0, 0);
                        overlay::ShowMenu(toast.Bits(), tw, th, (cr.right - tw) / 2, cr.bottom / 12, cr.right, cr.bottom);
                        toastShown = true;
                        toastUntil = now + 2500;
                    }
                }
            }
            profHeld = down;
            if (toastShown && (f.open || now >= toastUntil))
            {
                toastShown = false;
                if (!f.open)
                    overlay::HideMenu();
            }
        }
        if (f.open && !flatOk)
            Close(f, menu);
        if (f.open && now - f.openedAt > 3000 && overlay::LastDrawn() < f.openedAt)
        {
            BPAI_ERROR("menu: the in-game menu was not drawn within 3 s of opening (no DirectX 11 frames?): closed");
            Close(f, menu);
        }

        // ---- the open menu ----
        if (f.open)
        {
            RECT cr{};
            GetClientRect(hwnd, &cr);
            const bool layoutChanged = cr.right != f.cw || cr.bottom != f.ch;
            f.cw = cr.right;
            f.ch = cr.bottom;
            if (!menu.Dragging() || layoutChanged)
            {
                float s = static_cast<float>(menuScale) * f.ch / 1080.0f;
                s = std::min({s, f.cw * 0.98f / Menu::kWidth, f.ch * 0.98f / Menu::kHeight});
                s = std::max(0.3f, std::min(3.0f, s));
                f.scale = s;
            }
            f.w = static_cast<int>(std::lround(Menu::kWidth * f.scale));
            f.h = static_cast<int>(std::lround(Menu::kHeight * f.scale));
            f.x = (f.cw - f.w) / 2;
            f.y = (f.ch - f.h) / 2;
            const float speed = std::max(1.0f, f.ch / 1080.0f);
            bool moved = false;
            for (const input::Event& e : events)
            {
                const int s = static_cast<int>(e.source);
                switch (e.type)
                {
                case input::Event::Type::MouseAbs:
                    // (a game that puts the cursor back in the middle every frame: those positions aren't the pointer's)
                    if (std::fabs(e.x - f.cw / 2) <= 1.0f && std::fabs(e.y - f.ch / 2) <= 1.0f && now - f.lastRel < 300)
                        break;
                    f.px = e.x;
                    f.py = e.y;
                    f.lastAbs = now;
                    moved = true;
                    break;
                case input::Event::Type::MouseRel:
                    if (!focused)
                        break; // (another window has the mouse)
                    f.lastRel = now;
                    if (now - f.lastAbs < 300)
                        break; // (the window's own positions are moving the pointer)
                    if (e.source == input::Source::Raw && now - f.lastDi < 300)
                        break; // (DirectInput reports the same movement)
                    if (e.source == input::Source::DirectInput)
                        f.lastDi = now;
                    f.px = std::max(0.0f, std::min(static_cast<float>(f.cw - 1), f.px + e.x * speed));
                    f.py = std::max(0.0f, std::min(static_cast<float>(f.ch - 1), f.py + e.y * speed));
                    moved = true;
                    break;
                case input::Event::Type::Button:
                    if (e.button != 0 || (!focused && e.source != input::Source::Window) || !TakeSource(&f.buttonSource, &f.buttonTick, s, now))
                        break;
                    if (moved)
                    {
                        menu.MouseMove(DesignX(f, f.px), DesignY(f, f.py));
                        moved = false;
                    }
                    if (e.down && !f.leftDown)
                        menu.MouseDown(DesignX(f, f.px), DesignY(f, f.py));
                    else if (!e.down && f.leftDown)
                        menu.MouseUp(DesignX(f, f.px), DesignY(f, f.py));
                    f.leftDown = e.down;
                    break;
                case input::Event::Type::Wheel:
                    if ((focused || e.source == input::Source::Window) && TakeSource(&f.wheelSource, &f.wheelTick, s, now))
                        menu.Wheel(e.wheel, DesignX(f, f.px), DesignY(f, f.py));
                    break;
                case input::Event::Type::Key: menu.Key(e.vk, e.mods); break;
                case input::Event::Type::Char: menu.Char(e.ch); break;
                default: break;
                }
            }
            if (moved)
                menu.MouseMove(DesignX(f, f.px), DesignY(f, f.py));
            if (gamepad)
                PadNav(menu, pad);
            if (menu.TakeCloseRequest())
                Close(f, menu);
        }
        if (f.open && f.cw > 0 && f.ch > 0)
        {
            if ((menu.NeedsRedraw() || f.shownX != f.x || f.shownY != f.y || f.shownCw != f.cw || f.shownCh != f.ch) &&
                canvas.Resize(f.w, f.h, f.scale))
            {
                menu.Draw(canvas);
                const size_t bytes = static_cast<size_t>(f.w) * f.h * 4;
                const bool same = f.shown.size() == bytes && memcmp(f.shown.data(), canvas.Bits(), bytes) == 0 && f.shownX == f.x &&
                                  f.shownY == f.y && f.shownCw == f.cw && f.shownCh == f.ch;
                if (!same)
                {
                    f.shown.assign(canvas.Bits(), canvas.Bits() + bytes);
                    f.shownX = f.x;
                    f.shownY = f.y;
                    f.shownCw = f.cw;
                    f.shownCh = f.ch;
                    overlay::ShowMenu(canvas.Bits(), f.w, f.h, f.x, f.y, f.cw, f.ch);
                }
            }
            // The arrow, unless the system's own cursor is showing and moving over the game (then that one is the pointer).
            CURSORINFO ci{};
            ci.cbSize = sizeof(ci);
            const bool osCursor = GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) && now - f.lastAbs < 1000;
            overlay::SetPointer(!osCursor, f.px, f.py, 24.0f * std::max(0.75f, f.scale));
            input::SetCapture(focused && now - overlay::LastDrawn() < 500, block);
        }

        // ---- status lines for the Options pages (both menus) ----
        if (now >= nextStatus)
        {
            nextStatus = now + 1000;
            HostStatus st;
            int bw = 0, bh = 0;
            overlay::BackBufferSize(&bw, &bh);
            if (stage == Stage::Failed || (!overlay::Installed() && stage != Stage::WaitWindow && stage != Stage::Settle && stage != Stage::WaitProxy))
                st.overlay = installNote;
            else if (!overlay::Installed())
                st.overlay = stage == Stage::WaitWindow ? "In-game menu: waiting for the game window" : "In-game menu: starting (a few seconds after the game window appears)";
            else if (!overlay::LastPresent())
                st.overlay = "In-game menu: waiting for the game's first DirectX 11 frame";
            else if (tabShown)
                st.overlay = "In-game menu: hidden while the AI Tuner tab is in the SteamVR dashboard -- use the tab";
            else
            {
                const std::string n = overlay::Note();
                st.overlay = n.find("not available") != std::string::npos
                                 ? n
                             : vrActive ? Fmt("In-game menu: ready -- %s opens and closes it. SteamVR runs without the AI Tuner tab: the "
                                              "menu is drawn into the game image (readable when Breakpoint VR shows the game on its "
                                              "flat screen, e.g. in the game's own menus).",
                                              src.Hotkey().c_str())
                                        : Fmt("In-game menu: ready -- %s opens and closes it (game image %d x %d).", src.Hotkey().c_str(), bw, bh);
            }
            st.input = input::Note() + (pad.any ? " A controller is connected." : "");
            st.vr = vrtab::Note();
            AcquireSRWLockExclusive(&g_statusLock);
            g_status = st;
            ReleaseSRWLockExclusive(&g_statusLock);
            menu.SetHostStatus(st);
        }
        WaitForSingleObject(g_wake, f.open ? 8 : 33);
    }
    Close(f, menu);
    return 0;
}

} // namespace

void Start()
{
    bool expected = false;
    if (!g_started.compare_exchange_strong(expected, true))
        return;
    g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_thread = CreateThread(nullptr, 0, Thread, nullptr, 0, nullptr);
}

void Stop()
{
    if (!g_thread)
        return;
    g_stop.store(true);
    SetEvent(g_wake);
    WaitForSingleObject(g_thread, 3000);
    vrtab::Stop();
    input::Uninstall();
    overlay::Uninstall();
    BPAI_LOG("menu: stopped (hooks removed where still ours)");
}

HostStatus CurrentStatus()
{
    AcquireSRWLockShared(&g_statusLock);
    HostStatus s = g_status;
    ReleaseSRWLockShared(&g_statusLock);
    return s;
}

} // namespace bpai::ui
