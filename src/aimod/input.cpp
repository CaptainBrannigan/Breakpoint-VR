#include "input.h"

#include "bpai_api.h"
#include "log.h"
#include "mem.h"

#define DIRECTINPUT_VERSION 0x0800
#include <windows.h>
#include <windowsx.h>
#include <dinput.h>

#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstring>

namespace bpai::input {

namespace {

HANDLE g_wake = nullptr;
SRWLOCK g_queueLock = SRWLOCK_INIT;
std::vector<Event> g_queue;
std::atomic<bool> g_capture{false}, g_block{false}, g_hotEnabled{false};
std::atomic<unsigned> g_hotVk{VK_F10}, g_hotMods{1}, g_hotDik{0x44};
std::atomic<HWND> g_hwnd{nullptr};
std::atomic<HWND> g_root{nullptr}; // its top-level window, when g_hwnd is a child
std::atomic<int> g_diTables{0};
std::atomic<long long> g_diMouseReads{0}, g_diKeyReads{0};
const wchar_t kProp[] = L"bpai_wndproc";

void Push(const Event& e)
{
    AcquireSRWLockExclusive(&g_queueLock);
    if (g_queue.size() < 1024)
        g_queue.push_back(e);
    ReleaseSRWLockExclusive(&g_queueLock);
    if (g_wake)
        SetEvent(g_wake);
}

Event Make(Event::Type t, Source s)
{
    Event e;
    e.type = t;
    e.source = s;
    return e;
}

unsigned WinMods()
{
    return (GetKeyState(VK_CONTROL) < 0 ? 1u : 0u) | (GetKeyState(VK_SHIFT) < 0 ? 2u : 0u) | (GetKeyState(VK_MENU) < 0 ? 4u : 0u);
}

// ---- the game window ----
void PushMouse(LPARAM l)
{
    Event e = Make(Event::Type::MouseAbs, Source::Window);
    e.x = static_cast<float>(GET_X_LPARAM(l));
    e.y = static_cast<float>(GET_Y_LPARAM(l));
    Push(e);
}

void PushButton(Source s, int button, bool down)
{
    Event e = Make(Event::Type::Button, s);
    e.button = button;
    e.down = down;
    Push(e);
}

void ReadRaw(LPARAM l)
{
    alignas(8) uint8_t buf[256];
    UINT size = sizeof(buf);
    if (GetRawInputData(reinterpret_cast<HRAWINPUT>(l), RID_INPUT, buf, &size, sizeof(RAWINPUTHEADER)) == static_cast<UINT>(-1) ||
        size < sizeof(RAWINPUTHEADER))
        return;
    const RAWINPUT* ri = reinterpret_cast<const RAWINPUT*>(buf);
    if (ri->header.dwType != RIM_TYPEMOUSE)
        return;
    const RAWMOUSE& m = ri->data.mouse;
    if (!(m.usFlags & MOUSE_MOVE_ABSOLUTE) && (m.lLastX || m.lLastY))
    {
        Event e = Make(Event::Type::MouseRel, Source::Raw);
        e.x = static_cast<float>(m.lLastX);
        e.y = static_cast<float>(m.lLastY);
        Push(e);
    }
    const USHORT f = m.usButtonFlags;
    if (f & RI_MOUSE_LEFT_BUTTON_DOWN)
        PushButton(Source::Raw, 0, true);
    if (f & RI_MOUSE_LEFT_BUTTON_UP)
        PushButton(Source::Raw, 0, false);
    if (f & RI_MOUSE_RIGHT_BUTTON_DOWN)
        PushButton(Source::Raw, 1, true);
    if (f & RI_MOUSE_RIGHT_BUTTON_UP)
        PushButton(Source::Raw, 1, false);
    if (f & RI_MOUSE_WHEEL)
    {
        Event e = Make(Event::Type::Wheel, Source::Raw);
        e.wheel = static_cast<SHORT>(m.usButtonData) / 120.0f;
        Push(e);
    }
}

LRESULT CALLBACK WndProcHook(HWND h, UINT msg, WPARAM w, LPARAM l)
{
    const WNDPROC orig = reinterpret_cast<WNDPROC>(GetPropW(h, kProp));
    auto pass = [&]() { return orig ? CallWindowProcW(orig, h, msg, w, l) : DefWindowProcW(h, msg, w, l); };
    // The game window closes normally (a crash never gets here): the engine removes the safe-start marker (and writes it
    // again when Subclass takes a new game window -- api::NoteGameWindow -- or 10 s later if the game still runs with
    // values in it). The top-level window counts: the subclassed one, or its top-level window when that one is subclassed
    // too (a child alone may be re-created inside).
    if (msg == WM_DESTROY && h && (h == g_root.load() || (h == g_hwnd.load() && !g_root.load())))
    {
        api::NoteCleanExit();
        return pass();
    }
    if (msg == WM_NCDESTROY)
    {
        RemovePropW(h, kProp); // (the window goes: its property with it)
        if (g_hwnd.load() == h)
            g_hwnd.store(nullptr);
        if (g_root.load() == h)
            g_root.store(nullptr);
        return pass();
    }
    // The hotkey's key is the menu's, open or closed (its release too: a plain F10 would open the window menu).
    if (g_hotEnabled.load() && w == g_hotVk.load() && (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN || msg == WM_KEYUP || msg == WM_SYSKEYUP))
    {
        if (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN)
        {
            if (WinMods() == g_hotMods.load())
            {
                if (!(l & (1 << 30))) // (not a repeat)
                    Push(Make(Event::Type::Hotkey, Source::Window));
                return 0;
            }
        }
        else if (msg == WM_SYSKEYUP)
            return 0;
    }
    if (!g_capture.load())
        return pass();
    const bool block = g_block.load();
    switch (msg)
    {
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
    {
        if (msg == WM_SYSKEYDOWN && w == VK_F4)
            break; // Alt+F4 stays the game's
        Event e = Make(Event::Type::Key, Source::Window);
        e.vk = static_cast<unsigned>(w);
        e.mods = WinMods();
        Push(e);
        if (block)
            return 0;
        break;
    }
    case WM_CHAR:
    {
        Event e = Make(Event::Type::Char, Source::Window);
        e.ch = static_cast<wchar_t>(w);
        Push(e);
        if (block)
            return 0;
        break;
    }
    case WM_MOUSEMOVE:
        PushMouse(l);
        if (block)
            return 0;
        break;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
    case WM_LBUTTONUP:
    case WM_RBUTTONDOWN:
    case WM_RBUTTONDBLCLK:
    case WM_RBUTTONUP:
    case WM_MBUTTONDOWN:
    case WM_MBUTTONDBLCLK:
    case WM_MBUTTONUP:
    {
        PushMouse(l);
        const int button = msg <= WM_LBUTTONDBLCLK ? 0 : msg <= WM_RBUTTONDBLCLK ? 1 : 2;
        const bool down = msg != WM_LBUTTONUP && msg != WM_RBUTTONUP && msg != WM_MBUTTONUP;
        PushButton(Source::Window, button, down);
        if (block)
            return 0;
        break;
    }
    case WM_XBUTTONDOWN:
    case WM_XBUTTONUP:
    case WM_XBUTTONDBLCLK:
        if (block)
            return TRUE;
        break;
    case WM_MOUSEWHEEL:
    {
        Event e = Make(Event::Type::Wheel, Source::Window);
        e.wheel = GET_WHEEL_DELTA_WPARAM(w) / 120.0f;
        Push(e);
        if (block)
            return 0;
        break;
    }
    case WM_MOUSEHWHEEL:
        if (block)
            return 0;
        break;
    case WM_INPUT:
        ReadRaw(l);
        if (block)
            return DefWindowProcW(h, msg, w, l); // (the system's clean-up of the raw input; the game doesn't see it)
        break;
    default: break;
    }
    return pass();
}

// ---- DirectInput: the device function tables of Windows' dinput8.dll ----
using GetStateFn = HRESULT(STDMETHODCALLTYPE*)(void*, DWORD, LPVOID);
using GetDataFn = HRESULT(STDMETHODCALLTYPE*)(void*, DWORD, LPDIDEVICEOBJECTDATA, LPDWORD, DWORD);
using GetInfoFn = HRESULT(STDMETHODCALLTYPE*)(void*, void*);
constexpr int kSlotState = 9, kSlotData = 10, kSlotInfo = 15; // IDirectInputDevice8 GetDeviceState / GetDeviceData / GetDeviceInfo

struct DiTable
{
    void** vt = nullptr;
    std::atomic<GetStateFn> state{nullptr};
    std::atomic<GetDataFn> data{nullptr};
    GetInfoFn info = nullptr;
    bool wide = false;
};
DiTable g_di[2]; // [0] IDirectInputDevice8A, [1] IDirectInputDevice8W

struct Device
{
    std::atomic<void*> dev{nullptr};
    int type = 0; // 1 mouse, 2 keyboard, 0 other
    uint8_t buttons = 0;
    bool hotHeld = false;
    uint8_t keys[256] = {};
};
constexpr int kDevices = 16;
Device g_devices[kDevices];
SRWLOCK g_devLock = SRWLOCK_INIT;
int g_devNext = 0;

Device* DeviceOf(int n, void* self)
{
    for (Device& d : g_devices)
        if (d.dev.load() == self)
            return &d;
    DIDEVICEINSTANCEW inst{};
    inst.dwSize = g_di[n].wide ? sizeof(DIDEVICEINSTANCEW) : sizeof(DIDEVICEINSTANCEA);
    int type = 0;
    if (g_di[n].info && SUCCEEDED(g_di[n].info(self, &inst)))
    {
        const DWORD t = GET_DIDEVICE_TYPE(inst.dwDevType);
        type = t == DI8DEVTYPE_MOUSE ? 1 : t == DI8DEVTYPE_KEYBOARD ? 2 : 0;
    }
    AcquireSRWLockExclusive(&g_devLock);
    Device* d = &g_devices[g_devNext];
    g_devNext = (g_devNext + 1) % kDevices;
    d->dev.store(nullptr);
    d->type = type;
    d->buttons = 0;
    d->hotHeld = false;
    memset(d->keys, 0, sizeof(d->keys));
    d->dev.store(self);
    ReleaseSRWLockExclusive(&g_devLock);
    BPAI_DETAIL("DirectInput: the game reads a %s (device %p, %s)", type == 1 ? "mouse" : type == 2 ? "keyboard" : "controller / other device",
                self, g_di[n].wide ? "wide" : "ANSI");
    return d;
}

bool HotkeyIn(const uint8_t* k)
{
    const unsigned dik = g_hotDik.load();
    if (!dik || dik > 255 || !(k[dik] & 0x80))
        return false;
    const unsigned m = (((k[0x1D] | k[0x9D]) & 0x80) ? 1u : 0u) | (((k[0x2A] | k[0x36]) & 0x80) ? 2u : 0u) | (((k[0x38] | k[0xB8]) & 0x80) ? 4u : 0u);
    return m == g_hotMods.load();
}

void CheckHotkey(Device* d, const uint8_t* keys)
{
    if (!g_hotEnabled.load())
    {
        d->hotHeld = false;
        return;
    }
    const bool down = HotkeyIn(keys);
    if (down && !d->hotHeld)
        Push(Make(Event::Type::Hotkey, Source::DirectInput));
    d->hotHeld = down;
}

void OnState(int n, void* self, DWORD cb, void* data)
{
    const bool mouseSize = cb == sizeof(DIMOUSESTATE) || cb == sizeof(DIMOUSESTATE2);
    if (!mouseSize && cb != 256)
        return;
    Device* d = DeviceOf(n, self);
    const bool capture = g_capture.load(), block = capture && g_block.load();
    if (mouseSize && d->type == 1)
    {
        g_diMouseReads.fetch_add(1);
        DIMOUSESTATE* s = static_cast<DIMOUSESTATE*>(data);
        uint8_t now = 0;
        for (int b = 0; b < 3; ++b)
            now |= (s->rgbButtons[b] & 0x80) ? static_cast<uint8_t>(1 << b) : 0;
        if (capture)
        {
            if (s->lX || s->lY)
            {
                Event e = Make(Event::Type::MouseRel, Source::DirectInput);
                e.x = static_cast<float>(s->lX);
                e.y = static_cast<float>(s->lY);
                Push(e);
            }
            if (s->lZ)
            {
                Event e = Make(Event::Type::Wheel, Source::DirectInput);
                e.wheel = s->lZ / 120.0f;
                Push(e);
            }
            for (int b = 0; b < 3; ++b)
                if (((now ^ d->buttons) >> b) & 1)
                    PushButton(Source::DirectInput, b, ((now >> b) & 1) != 0);
        }
        d->buttons = now;
        if (block)
        {
            s->lX = s->lY = s->lZ = 0;
            memset(s->rgbButtons, 0, cb - offsetof(DIMOUSESTATE, rgbButtons));
        }
    }
    else if (cb == 256 && d->type == 2)
    {
        g_diKeyReads.fetch_add(1);
        CheckHotkey(d, static_cast<const uint8_t*>(data));
        if (block)
            memset(data, 0, 256);
    }
}

void OnData(int n, void* self, DWORD cbObj, LPDIDEVICEOBJECTDATA rg, LPDWORD inOut)
{
    Device* d = DeviceOf(n, self);
    if (d->type != 1 && d->type != 2)
        return;
    const bool capture = g_capture.load(), block = capture && g_block.load();
    uint8_t* base = reinterpret_cast<uint8_t*>(rg);
    const DWORD count = *inOut;
    DWORD kept = 0;
    for (DWORD i = 0; i < count; ++i)
    {
        uint8_t* item = base + static_cast<size_t>(i) * cbObj;
        DWORD ofs, val;
        memcpy(&ofs, item, 4);
        memcpy(&val, item + 4, 4);
        bool keep = true;
        if (d->type == 1)
        {
            g_diMouseReads.fetch_add(1);
            if (ofs == DIMOFS_X || ofs == DIMOFS_Y)
            {
                if (capture)
                {
                    Event e = Make(Event::Type::MouseRel, Source::DirectInput);
                    (ofs == DIMOFS_X ? e.x : e.y) = static_cast<float>(static_cast<LONG>(val));
                    Push(e);
                }
                keep = !block;
            }
            else if (ofs == DIMOFS_Z)
            {
                if (capture)
                {
                    Event e = Make(Event::Type::Wheel, Source::DirectInput);
                    e.wheel = static_cast<LONG>(val) / 120.0f;
                    Push(e);
                }
                keep = !block;
            }
            else if (ofs >= DIMOFS_BUTTON0 && ofs <= DIMOFS_BUTTON7)
            {
                const int b = static_cast<int>(ofs - DIMOFS_BUTTON0);
                const bool down = (val & 0x80) != 0;
                if (b < 3)
                {
                    if (capture && (((d->buttons >> b) & 1) != 0) != down)
                        PushButton(Source::DirectInput, b, down);
                    d->buttons = static_cast<uint8_t>(down ? d->buttons | (1 << b) : d->buttons & ~(1 << b));
                }
                keep = !block || !down; // (releases still reach the game)
            }
        }
        else
        {
            g_diKeyReads.fetch_add(1);
            const bool down = (val & 0x80) != 0;
            if (ofs < 256)
            {
                d->keys[ofs] = down ? 0x80 : 0;
                CheckHotkey(d, d->keys);
            }
            keep = !block || !down;
        }
        if (keep)
        {
            if (kept != i)
                memmove(base + static_cast<size_t>(kept) * cbObj, item, cbObj);
            ++kept;
        }
    }
    *inOut = kept;
}

template <int N> HRESULT STDMETHODCALLTYPE StateHook(void* self, DWORD cb, LPVOID data)
{
    const HRESULT hr = g_di[N].state.load()(self, cb, data);
    if (SUCCEEDED(hr) && data)
        OnState(N, self, cb, data);
    return hr;
}

template <int N> HRESULT STDMETHODCALLTYPE DataHook(void* self, DWORD cbObj, LPDIDEVICEOBJECTDATA rg, LPDWORD inOut, DWORD flags)
{
    const HRESULT hr = g_di[N].data.load()(self, cbObj, rg, inOut, flags);
    if (SUCCEEDED(hr) && rg && inOut && *inOut && cbObj >= 8)
        OnData(N, self, cbObj, rg, inOut);
    return hr;
}

bool SwapSlot(void** slot, void* value)
{
    DWORD old = 0, unused = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old))
        return false;
    InterlockedExchangePointer(slot, value);
    VirtualProtect(slot, sizeof(void*), old, &unused);
    return true;
}

template <int N> bool PatchTable(void** vt)
{
    void* const stateHook = reinterpret_cast<void*>(&StateHook<N>);
    void* const dataHook = reinterpret_cast<void*>(&DataHook<N>);
    if (vt[kSlotState] == stateHook)
        return true;
    g_di[N].vt = vt;
    g_di[N].info = reinterpret_cast<GetInfoFn>(vt[kSlotInfo]);
    g_di[N].state.store(reinterpret_cast<GetStateFn>(vt[kSlotState])); // (the originals first: a call may come at once)
    g_di[N].data.store(reinterpret_cast<GetDataFn>(vt[kSlotData]));
    if (!SwapSlot(&vt[kSlotState], stateHook))
        return false;
    if (!SwapSlot(&vt[kSlotData], dataHook))
    {
        SwapSlot(&vt[kSlotState], reinterpret_cast<void*>(g_di[N].state.load()));
        return false;
    }
    return true;
}

char g_diNote[200] = "DirectInput: not hooked yet";

} // namespace

void Init(HANDLE wake) { g_wake = wake; }

namespace {

// One window: our proc in front of its own (kept as a window property, so each subclassed window calls its own).
bool SubclassOne(HWND hwnd, std::string* note)
{
    if (reinterpret_cast<WNDPROC>(GetWindowLongPtrW(hwnd, GWLP_WNDPROC)) == &WndProcHook)
        return true;
    const LONG_PTR before = GetWindowLongPtrW(hwnd, GWLP_WNDPROC);
    SetPropW(hwnd, kProp, reinterpret_cast<HANDLE>(before));
    SetLastError(0);
    const LONG_PTR prev = SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&WndProcHook));
    if (!prev && GetLastError())
    {
        RemovePropW(hwnd, kProp);
        char b[120];
        snprintf(b, sizeof(b), "the game window could not be subclassed (error %lu)", GetLastError());
        *note = b;
        return false;
    }
    if (prev != before)
        SetPropW(hwnd, kProp, reinterpret_cast<HANDLE>(prev));
    char title[96] = "";
    GetWindowTextA(hwnd, title, sizeof(title));
    char b[200];
    snprintf(b, sizeof(b), "%swindow %p \"%s\" subclassed (%s)", note->empty() ? "game " : "; its top-level ", static_cast<void*>(hwnd), title,
             IsWindowUnicode(hwnd) ? "Unicode" : "ANSI");
    *note += b;
    return true;
}

void UnsubclassOne(HWND h)
{
    if (h && IsWindow(h) && reinterpret_cast<WNDPROC>(GetWindowLongPtrW(h, GWLP_WNDPROC)) == &WndProcHook)
    {
        const LONG_PTR orig = reinterpret_cast<LONG_PTR>(GetPropW(h, kProp));
        if (orig)
            SetWindowLongPtrW(h, GWLP_WNDPROC, orig);
    }
    // (otherwise a later subclass calls ours: it stays in place and passes everything through)
}

} // namespace

bool Subclass(HWND hwnd, std::string* note)
{
    if (!hwnd || !IsWindow(hwnd))
        return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != GetCurrentProcessId())
        return false;
    note->clear();
    if (!SubclassOne(hwnd, note))
        return false;
    g_hwnd.store(hwnd);
    // A child window (the swap chain's) gets the mouse, but the keys go to the focused top-level window: that one too.
    // (g_root: this window's top-level one, or none -- never one left from an earlier window.)
    const HWND root = GetAncestor(hwnd, GA_ROOT);
    g_root.store(root && root != hwnd && SubclassOne(root, note) ? root : nullptr);
    // The safe start: a game window taken after the clean-close note means the game lives on in a new window -- the
    // engine writes bpai_session.lock again at once when values are in the game (else nothing).
    api::NoteGameWindow();
    return true;
}

HWND Subclassed() { return g_hwnd.load(); }

bool InstallDirectInput(std::string* note)
{
    if (g_diTables.load())
        return true;
    wchar_t sys[MAX_PATH] = {};
    const UINT n = GetSystemDirectoryW(sys, MAX_PATH);
    if (!n || n >= MAX_PATH - 16)
        return false;
    HMODULE di = LoadLibraryW((std::wstring(sys) + L"\\dinput8.dll").c_str()); // (kept loaded: its tables point at us)
    using CreateFn = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
    CreateFn create = di ? reinterpret_cast<CreateFn>(GetProcAddress(di, "DirectInput8Create")) : nullptr;
    if (!create)
    {
        *note = "DirectInput: dinput8.dll not available";
        snprintf(g_diNote, sizeof(g_diNote), "%s", note->c_str());
        return false;
    }
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&InstallDirectInput), &self);
    int patched = 0;
    void** first = nullptr;
    for (int wide = 0; wide < 2; ++wide)
    {
        IUnknown* dinput = nullptr;
        if (FAILED(create(self, DIRECTINPUT_VERSION, wide ? IID_IDirectInput8W : IID_IDirectInput8A, reinterpret_cast<LPVOID*>(&dinput), nullptr)) ||
            !dinput)
            continue;
        IUnknown* dev = nullptr;
        HRESULT hr;
        if (wide)
            hr = static_cast<IDirectInput8W*>(static_cast<void*>(dinput))->CreateDevice(GUID_SysMouse, reinterpret_cast<LPDIRECTINPUTDEVICE8W*>(&dev), nullptr);
        else
            hr = static_cast<IDirectInput8A*>(static_cast<void*>(dinput))->CreateDevice(GUID_SysMouse, reinterpret_cast<LPDIRECTINPUTDEVICE8A*>(&dev), nullptr);
        if (SUCCEEDED(hr) && dev)
        {
            void** vt = *reinterpret_cast<void***>(dev);
            HMODULE owner = nullptr;
            const bool inModule = GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                                     reinterpret_cast<LPCSTR>(vt), &owner) &&
                                  owner && owner != GetModuleHandleW(nullptr);
            g_di[wide].wide = wide != 0;
            if (inModule && vt != first && (wide ? PatchTable<1>(vt) : PatchTable<0>(vt)))
            {
                ++patched;
                if (!first)
                    first = vt;
            }
            dev->Release();
        }
        dinput->Release();
    }
    g_diTables.store(patched);
    snprintf(g_diNote, sizeof(g_diNote), patched ? "DirectInput: %d device table(s) hooked (mouse and keyboard reads seen while the menu is open)"
                                                 : "DirectInput: NOT hooked (%d)",
             patched);
    *note = g_diNote;
    return patched > 0;
}

void Uninstall()
{
    g_capture.store(false);
    g_hotEnabled.store(false);
    for (int n = 0; n < 2; ++n)
    {
        void** vt = g_di[n].vt;
        if (!vt)
            continue;
        void* const stateHook = n ? reinterpret_cast<void*>(&StateHook<1>) : reinterpret_cast<void*>(&StateHook<0>);
        void* const dataHook = n ? reinterpret_cast<void*>(&DataHook<1>) : reinterpret_cast<void*>(&DataHook<0>);
        // Only while still ours and nobody hooked our code (a detour placed on our function would be cut out): otherwise
        // the entry stays and passes straight through (capture and the hotkey are off).
        if (vt[kSlotState] == stateHook && !mem::CodeLooksHooked(stateHook))
            SwapSlot(&vt[kSlotState], reinterpret_cast<void*>(g_di[n].state.load()));
        if (vt[kSlotData] == dataHook && !mem::CodeLooksHooked(dataHook))
            SwapSlot(&vt[kSlotData], reinterpret_cast<void*>(g_di[n].data.load()));
    }
    UnsubclassOne(g_hwnd.load());
    UnsubclassOne(g_root.load());
}

void SetCapture(bool capture, bool block)
{
    g_block.store(block);
    g_capture.store(capture);
}

void SetHotkey(unsigned vk, unsigned mods, bool enabled)
{
    if (vk != g_hotVk.load() || mods != g_hotMods.load())
    {
        const UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC_EX);
        g_hotDik.store((sc & 0xFF) | ((sc & 0xFF00) == 0xE000 ? 0x80u : 0u));
        g_hotMods.store(mods);
        g_hotVk.store(vk);
    }
    g_hotEnabled.store(enabled);
}

void Drain(std::vector<Event>* out)
{
    out->clear();
    AcquireSRWLockExclusive(&g_queueLock);
    out->swap(g_queue);
    ReleaseSRWLockExclusive(&g_queueLock);
}

std::string Note()
{
    char b[400];
    snprintf(b, sizeof(b), "Input: %s; %s (reads so far: mouse %lld, keyboard %lld).",
             g_hwnd.load() ? "game window subclassed" : "game window not subclassed yet", g_diNote, g_diMouseReads.load(), g_diKeyReads.load());
    return b;
}

} // namespace bpai::input
