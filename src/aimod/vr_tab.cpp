#include "vr_tab.h"

#include "log.h"
#include "ui.h"
#include "ui_canvas.h"
#include "ui_menu.h"
#include "ui_source.h"

#include "../../third_party/openvr/headers/openvr.h"

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <vector>

namespace bpai::vrtab {

namespace {

using GetInterfaceFn = void*(__cdecl*)(const char* version, ::vr::EVRInitError* error);
using GetTokenFn = uint32_t(__cdecl*)();

constexpr int kWidth = 1800, kHeight = 1140, kThumb = 256;
constexpr float kScale = 1.5f; // design units -> tab pixels
constexpr const char* kKey = "bpai.aituner";

std::atomic<bool> g_stop{false}, g_active{false}, g_started{false}, g_shown{false};
HANDLE g_thread = nullptr, g_stopEvent = nullptr;
SRWLOCK g_noteLock = SRWLOCK_INIT;
std::string g_note = "SteamVR tab: SteamVR is not running in this game.";

void SetNote(const std::string& n)
{
    AcquireSRWLockExclusive(&g_noteLock);
    const bool changed = n != g_note;
    g_note = n;
    ReleaseSRWLockExclusive(&g_noteLock);
    if (changed)
        BPAI_DETAIL("%s", n.c_str());
}

// SteamVR's client DLL held loaded while we call into it (the VR mod may shut SteamVR down on its own thread).
struct Pin
{
    HMODULE h = nullptr;
    Pin() { GetModuleHandleExW(0, L"vrclient_x64.dll", &h); }
    ~Pin()
    {
        if (h)
            FreeLibrary(h);
    }
    Pin(const Pin&) = delete;
    Pin& operator=(const Pin&) = delete;
};

struct Runtime
{
    HMODULE module = nullptr;
    GetInterfaceFn get = nullptr;
    GetTokenFn token = nullptr;
    void Refresh()
    {
        HMODULE m = GetModuleHandleW(L"openvr_api.dll"); // (never loaded by us)
        if (m == module)
            return;
        module = m;
        get = m ? reinterpret_cast<GetInterfaceFn>(GetProcAddress(m, "VR_GetGenericInterface")) : nullptr;
        token = m ? reinterpret_cast<GetTokenFn>(GetProcAddress(m, "VR_GetInitToken")) : nullptr;
    }
    bool Usable() const { return get && token; }
};

// Breakpoint VR's OpenVR session lock: a mutex "Local\BPVR_OpenVR_<pid>" it creates before its first VR_Init and holds
// around VR_InitInternal2 and both of its VR_ShutdownInternal calls (vr_runtime.cpp, SessionLock: a bounded 2 s wait,
// after which it goes ahead without the lock and logs "SteamVR session lock: not taken within 2 s" -- so a batch held
// longer than 2 s could still overlap its init or shutdown, and a batch must never hold it long). Only opened here,
// never created. An older Breakpoint VR build has none: then the batches below work without it.
HANDLE OpenSessionLock()
{
    wchar_t name[64];
    swprintf_s(name, L"Local\\BPVR_OpenVR_%lu", GetCurrentProcessId());
    return OpenMutexW(SYNCHRONIZE, FALSE, name);
}

// One batch of IVROverlay calls. Every call is made inside one: SteamVR's client DLL pinned; the VR mod's session lock
// held (the VR mod's VR_Init / VR_Shutdown wait for it -- but for at most 2 s: a batch still running after that could
// overlap them, so the lock only protects batches shorter than 2 s); and the session checked right before --
// VR_GetGenericInterface takes openvr_api's own lock, so it waits while VR_Shutdown runs and gives nothing after it, and
// the init token changes after a shutdown. Inside a batch only SteamVR calls are made, a few short ones: no menu
// handler, no drawing, no log line (each of those could take long enough for the VR mod to go ahead without the lock).
// A SteamVR call that itself stalls for more than 2 s inside a batch is the remaining case. Without the VR mod's lock (an
// older build) a shutdown that starts during the batch can't be seen (openvr_api changes the token only after its
// cleanup): short batches narrow that window.
struct Batch
{
    Pin pin;
    HANDLE lock = nullptr;
    bool held = false, ok = false, busy = false, abandoned = false;
    Batch(Runtime& rt, uint32_t token, HANDLE sessionLock) : lock(sessionLock)
    {
        if (lock)
        {
            const DWORD r = WaitForSingleObject(lock, 50);
            held = r == WAIT_OBJECT_0 || r == WAIT_ABANDONED;
            busy = !held;                    // (the VR mod is starting or ending its session: not now)
            abandoned = r == WAIT_ABANDONED; // (the VR mod's thread died holding it: its session state is unknown)
            if (!held || abandoned)
                return;
        }
        ::vr::EVRInitError e = ::vr::VRInitError_None;
        ok = pin.h && rt.Usable() && rt.token() == token && rt.get(::vr::IVRSystem_Version, &e) != nullptr && rt.token() == token;
    }
    ~Batch()
    {
        if (held)
            ReleaseMutex(lock);
    }
    Batch(const Batch&) = delete;
    Batch& operator=(const Batch&) = delete;
};

void ToRgba(const ui::Canvas& c, std::vector<uint8_t>* out)
{
    const size_t n = static_cast<size_t>(c.Width()) * c.Height();
    out->resize(n * 4);
    const uint8_t* s = c.Bits();
    uint8_t* d = out->data();
    for (size_t i = 0; i < n; ++i, s += 4, d += 4)
    {
        d[0] = s[2];
        d[1] = s[1];
        d[2] = s[0];
        d[3] = 255;
    }
}

void DrawThumb(ui::Canvas& c)
{
    using ui::RectF;
    c.Fill(RectF{0, 0, kThumb, kThumb}, RGB(22, 24, 28));
    c.Text("AI", RectF{0, 50, kThumb, 140}, ui::Font::Big, RGB(214, 170, 72), DT_CENTER);
    c.Text("TUNER", RectF{0, 140, kThumb, 200}, ui::Font::Title, RGB(230, 232, 236), DT_CENTER);
    c.Flush();
}

DWORD WINAPI Thread(void*)
{
    ui::Source& src = ui::ApiSource();
    ui::Menu menu(src, ui::Host::Vr);
    ui::Canvas canvas, thumb;
    std::vector<uint8_t> rgba, last, thumbRgba;
    if (thumb.Resize(kThumb, kThumb, 1.0f))
    {
        DrawThumb(thumb);
        ToRgba(thumb, &thumbRgba);
    }
    Runtime rt;
    ::vr::IVROverlay* ov = nullptr;
    ::vr::VROverlayHandle_t main = ::vr::k_ulOverlayHandleInvalid, th = ::vr::k_ulOverlayHandleInvalid;
    uint32_t token = 0;
    bool created = false, active = false, visible = false, broken = false, saidUnlocked = false;
    HANDLE sessionLock = nullptr;
    ULONGLONG nextPoll = 0, nextCreate = 0, nextStatus = 0;
    float mouseX = -1.0f, mouseY = -1.0f;
    std::vector<::vr::VREvent_t> events; // polled inside a batch, handled after it
    events.reserve(64);
    // The tab's session is over (or can't be trusted): its handles are never used again.
    auto drop = [&](const char* why) {
        if (created)
            BPAI_LOG("SteamVR tab: %s", why);
        created = false;
        ov = nullptr;
        g_shown.store(false);
        nextCreate = GetTickCount64() + 2000;
    };
    auto abandonedLock = [&]() {
        broken = true;
        BPAI_ERROR("SteamVR tab: the VR mod's SteamVR lock was abandoned (its thread ended holding it): the tab is not used again this session");
        SetNote("SteamVR tab: off for this game session (the VR mod's SteamVR lock was abandoned).");
    };
    while (!g_stop.load())
    {
        const ULONGLONG now = GetTickCount64();
        if (now >= nextPoll)
        {
            nextPoll = now + 1000;
            rt.Refresh();
            active = false;
            if (rt.Usable())
            {
                ::vr::EVRInitError e = ::vr::VRInitError_None;
                active = rt.get(::vr::IVRSystem_Version, &e) != nullptr; // (no side effect: null until the VR mod's VR_Init)
            }
            // (after the check: the VR mod makes its lock before its first VR_Init, so an active session means it is
            // there if this Breakpoint VR build has one)
            if (!sessionLock)
                sessionLock = OpenSessionLock();
            if (active != g_active.load())
                BPAI_LOG("SteamVR %s in this game", active ? "is running" : "is not running (any more)");
            g_active.store(active);
        }
        const bool wanted = src.VrTab() && !broken;
        // The session the tab was made in ended: its overlays went with it. The old handles are never used again.
        if (created && (!active || !rt.Usable() || rt.token() != token))
            drop("its SteamVR session ended (the tab went with it)");
        if (created && !wanted)
        {
            bool busy = false, ok = false, abandoned = false;
            {
                Batch b(rt, token, sessionLock);
                busy = b.busy;
                ok = b.ok;
                abandoned = b.abandoned;
                if (ok)
                {
                    ov->DestroyOverlay(main);
                    ov->DestroyOverlay(th);
                }
            }
            if (abandoned)
                abandonedLock();
            if (!busy) // (busy: the VR mod is mid start / shutdown -- tried again next pass)
                drop(ok          ? "removed (setting off)"
                     : abandoned ? "the VR mod's SteamVR lock was abandoned: not used again"
                                 : "its SteamVR session ended (the tab went with it)");
        }
        if (!created && active && wanted && now >= nextCreate)
        {
            token = rt.token();
            bool notNow = false, abandoned = false;
            ::vr::EVRInitError e = ::vr::VRInitError_None;
            ::vr::EVROverlayError oe = ::vr::VROverlayError_None;
            {
                Batch b(rt, token, sessionLock);
                abandoned = b.abandoned;
                notNow = b.busy || !b.ok;
                ov = b.ok ? static_cast<::vr::IVROverlay*>(rt.get(::vr::IVROverlay_Version, &e)) : nullptr;
                if (ov)
                {
                    oe = ov->CreateDashboardOverlay(kKey, "AI Tuner", &main, &th);
                    if (oe == ::vr::VROverlayError_None)
                    {
                        ov->SetOverlayWidthInMeters(main, 2.5f);
                        ov->SetOverlayInputMethod(main, ::vr::VROverlayInputMethod_Mouse);
                        ::vr::HmdVector2_t scale{static_cast<float>(kWidth), static_cast<float>(kHeight)};
                        ov->SetOverlayMouseScale(main, &scale);
                        ov->SetOverlayFlag(main, ::vr::VROverlayFlags_SendVRDiscreteScrollEvents, true);
                        if (!thumbRgba.empty())
                            ov->SetOverlayRaw(th, thumbRgba.data(), kThumb, kThumb, 4);
                        created = true;
                    }
                }
            }
            // (reported after the batch: no log line or menu call inside one)
            if (abandoned)
                abandonedLock();
            else if (notNow)
                nextCreate = now + 1000;
            else if (!ov)
            {
                char b2[160];
                snprintf(b2, sizeof(b2), "SteamVR tab: SteamVR runs, but its overlay interface (%s) isn't available (error %d).",
                         ::vr::IVROverlay_Version, static_cast<int>(e));
                SetNote(b2);
                nextCreate = now + 30000;
            }
            else if (!created)
            {
                BPAI_ERROR("SteamVR tab: not made (overlay error %d); tried again in 30 s", static_cast<int>(oe));
                char b3[160];
                snprintf(b3, sizeof(b3), "SteamVR tab: could not be made (overlay error %d); trying again every 30 s.", static_cast<int>(oe));
                SetNote(b3);
                ov = nullptr;
                nextCreate = now + 30000;
            }
            else
            {
                g_shown.store(true);
                last.clear();
                menu.Invalidate();
                if (!sessionLock && !saidUnlocked)
                {
                    saidUnlocked = true;
                    BPAI_LOG("SteamVR tab: Breakpoint VR's SteamVR session lock (Local\\BPVR_OpenVR_<pid>) isn't there -- an "
                             "older Breakpoint VR build without it? If SteamVR quits while the game runs, the tab's calls "
                             "are narrowed to short checked batches but can't be fully kept out of the VR mod's shutdown");
                }
                BPAI_LOG("SteamVR tab: \"AI Tuner\" added to the dashboard%s",
                         sessionLock ? " (its calls made under Breakpoint VR's SteamVR session lock)" : "");
                SetNote(sessionLock ? "SteamVR tab: shown in the SteamVR dashboard (\"AI Tuner\"), under Breakpoint VR's SteamVR "
                                      "session lock."
                                    : "SteamVR tab: shown in the SteamVR dashboard (\"AI Tuner\"). Breakpoint VR's SteamVR session "
                                      "lock isn't there (an older Breakpoint VR build?): quit the game before you quit SteamVR.");
            }
        }
        if (!created && !broken) // (a broken tab's note stays)
        {
            if (!active)
                SetNote(rt.module ? "SteamVR tab: SteamVR is not running in this game right now."
                                  : "SteamVR tab: SteamVR is not running in this game (it needs Breakpoint VR running SteamVR).");
            else if (!wanted)
                SetNote("SteamVR tab: off (set on the in-game menu). The in-game menu shows in the game image instead.");
        }
        visible = false;
        if (created)
        {
            // 1. Events and visibility, in one short checked batch. The events are only collected there: the menu's
            //    handlers (a click can put every value back: the engine's lock, its restore pass, a settings save) run
            //    after the batch is released, never between the session check and the SteamVR calls.
            bool gone = false, busy = false, abandoned = false;
            events.clear();
            {
                Batch b(rt, token, sessionLock);
                busy = b.busy;
                gone = !b.busy && !b.ok;
                abandoned = b.abandoned;
                if (b.ok)
                {
                    ::vr::VREvent_t ev{};
                    while (events.size() < 64 && ov->PollNextOverlayEvent(main, &ev, sizeof(ev)))
                        events.push_back(ev);
                    visible = ov->IsOverlayVisible(main);
                }
            }
            if (abandoned)
                abandonedLock();
            for (const ::vr::VREvent_t& ev : events)
            {
                switch (ev.eventType)
                {
                case ::vr::VREvent_MouseMove:
                case ::vr::VREvent_MouseButtonDown:
                case ::vr::VREvent_MouseButtonUp:
                {
                    mouseX = ev.data.mouse.x / kScale;
                    mouseY = (kHeight - ev.data.mouse.y) / kScale; // (SteamVR's y grows upward)
                    if (ev.eventType == ::vr::VREvent_MouseMove)
                        menu.MouseMove(mouseX, mouseY);
                    else if (ev.data.mouse.button == ::vr::VRMouseButton_Left)
                    {
                        if (ev.eventType == ::vr::VREvent_MouseButtonDown)
                            menu.MouseDown(mouseX, mouseY);
                        else
                            menu.MouseUp(mouseX, mouseY);
                    }
                    break;
                }
                case ::vr::VREvent_ScrollDiscrete: menu.Wheel(ev.data.scroll.ydelta, mouseX, mouseY); break;
                case ::vr::VREvent_FocusLeave: menu.MouseLeave(); break;
                default: break;
                }
            }
            if (gone || broken)
                drop(broken ? "the VR mod's SteamVR lock was abandoned: not used again" : "its SteamVR session is ending (the tab goes with it)");
            // 2. The image: drawn with no SteamVR call in flight, then sent in its own checked batch.
            if (created && !busy && visible && menu.NeedsRedraw() && canvas.Resize(kWidth, kHeight, kScale))
            {
                menu.Draw(canvas);
                ToRgba(canvas, &rgba);
                if (rgba != last)
                {
                    bool sent = false, notNow = false, lost = false;
                    {
                        Batch b(rt, token, sessionLock);
                        notNow = b.busy;
                        lost = b.abandoned;
                        if (b.ok)
                        {
                            ov->SetOverlayRaw(main, rgba.data(), kWidth, kHeight, 4);
                            sent = true;
                        }
                    }
                    if (lost)
                        abandonedLock();
                    if (sent)
                        last.swap(rgba);
                    else if (!notNow)
                        drop(lost ? "the VR mod's SteamVR lock was abandoned: not used again" : "its SteamVR session is ending (the tab goes with it)");
                    else
                        menu.Invalidate(); // (sent next time)
                }
            }
            menu.TakeCloseRequest(); // (no keyboard here: the dashboard closes the tab)
        }
        if (now >= nextStatus)
        {
            nextStatus = now + 1000;
            menu.SetHostStatus(ui::CurrentStatus());
        }
        WaitForSingleObject(g_stopEvent, created ? (visible ? 15 : 250) : 250);
    }
    if (created)
    {
        bool removed = false;
        {
            Batch b(rt, token, sessionLock);
            if (b.ok)
            {
                ov->DestroyOverlay(main);
                ov->DestroyOverlay(th);
                removed = true;
            }
        }
        if (removed)
            BPAI_LOG("SteamVR tab: removed");
    }
    g_shown.store(false);
    g_active.store(false);
    if (sessionLock)
        CloseHandle(sessionLock);
    return 0;
}

} // namespace

void Start()
{
    bool expected = false;
    if (!g_started.compare_exchange_strong(expected, true))
        return;
    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_thread = CreateThread(nullptr, 0, Thread, nullptr, 0, nullptr);
}

void Stop()
{
    if (!g_thread)
        return;
    g_stop.store(true);
    SetEvent(g_stopEvent);
    WaitForSingleObject(g_thread, 3000);
}

bool VrActive() { return g_active.load(); }
bool TabShown() { return g_shown.load(); }

std::string Note()
{
    AcquireSRWLockShared(&g_noteLock);
    std::string n = g_note;
    ReleaseSRWLockShared(&g_noteLock);
    return n;
}

} // namespace bpai::vrtab
