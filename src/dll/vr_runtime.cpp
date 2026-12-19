#include "vr_runtime.h"
#include "perf.h"

#include "log.h"
#include "settings.h"
#include "dashboard.h"
#include "skelview.h"
#include "slotview.h"
#include "vr_input.h"
#include "vrhud.h"

#include "../../third_party/openvr/headers/openvr.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <tlhelp32.h>

#include <atomic>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

namespace bpvr::vr {
namespace {

using PFN_InitInternal2 = uint32_t(__cdecl*)(::vr::EVRInitError* err, ::vr::EVRApplicationType type, const char* startupInfo);
using PFN_ShutdownInternal = void(__cdecl*)();
using PFN_GetGenericInterface = void*(__cdecl*)(const char* version, ::vr::EVRInitError* err);
using PFN_InitErrorText = const char*(__cdecl*)(::vr::EVRInitError err);

HMODULE g_openvr = nullptr;
PFN_InitInternal2 g_init = nullptr;
PFN_ShutdownInternal g_shutdown = nullptr;
PFN_GetGenericInterface g_getInterface = nullptr;
PFN_InitErrorText g_errorText = nullptr;

// OPENVR SESSION LOCK (2026-12-17, for the separate GRB AI Tuner mod's SteamVR tab, src\aimod vr_tab.cpp): a named mutex
// "Local\BPVR_OpenVR_<pid>" held around VR_InitInternal2 and VR_ShutdownInternal, so another module's IVROverlay calls
// (taken under the same mutex, with the session re-checked inside) don't overlap our init or shutdown. Created before
// the first VR_Init. The wait is bounded (2 s): if the other side holds it longer (a stalled SteamVR call), we log it and
// go ahead rather than hang SteamVR's teardown -- only then could its batch overlap.
HANDLE SessionLockHandle()
{
    static HANDLE h = [] {
        wchar_t name[64];
        swprintf_s(name, L"Local\\BPVR_OpenVR_%lu", GetCurrentProcessId());
        return CreateMutexW(nullptr, FALSE, name);
    }();
    return h;
}
struct SessionLock
{
    HANDLE h = SessionLockHandle();
    bool held = false;
    SessionLock()
    {
        if (h)
        {
            const DWORD r = WaitForSingleObject(h, 2000);
            held = r == WAIT_OBJECT_0 || r == WAIT_ABANDONED;
            if (!held)
                BPVR_LOG("SteamVR session lock: not taken within 2 s (another module holds it) -- going ahead");
        }
    }
    ~SessionLock()
    {
        if (held)
            ReleaseMutex(h);
    }
    SessionLock(const SessionLock&) = delete;
    SessionLock& operator=(const SessionLock&) = delete;
};
void LockedShutdown()
{
    SessionLock lock;
    g_shutdown();
}

std::atomic<bool> g_wanted{false};
std::atomic<bool> g_connected{false};

std::mutex g_headMutex;
HeadSample g_head;
HeadSample g_hands[2]; // left, right: the controllers from the same WaitGetPoses (under g_headMutex)
std::mutex g_eyeMutex;
EyeInfo g_eyes[2];
bool g_haveEyes = false;

// ---- Hand-off slots ----
constexpr int kSlots = 3;
enum class SlotState
{
    Free,      // key 0: the game may write
    Writing,   // the game is copying
    Published, // key 1: ready for the worker
    Held,      // the worker holds key 1 and submits it
    Recycling, // the worker is handing it back
};
struct Slots
{
    std::mutex mutex;
    int generation = 0;
    ID3D11Device* device = nullptr; // the game's
    D3D11_TEXTURE2D_DESC desc{};
    ID3D11Texture2D* tex[kSlots] = {};
    IDXGIKeyedMutex* km[kSlots] = {};
    HANDLE shared[kSlots] = {};
    SlotState state[kSlots] = {};
    uint64_t seq[kSlots] = {};
    FrameStamp stamp[kSlots];
    uint64_t nextSeq = 1;
    IDXGIAdapter* adapter = nullptr; // the game's GPU, for the worker's own device
    long long dropped = 0;
} g_slots;

template <typename T> void SafeRelease(T*& p)
{
    if (p)
    {
        p->Release();
        p = nullptr;
    }
}

bool VrServerRunning()
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return false;
    PROCESSENTRY32W e{};
    e.dwSize = sizeof(e);
    bool found = false;
    for (BOOL ok = Process32FirstW(snap, &e); ok && !found; ok = Process32NextW(snap, &e))
        found = _wcsicmp(e.szExeFile, L"vrserver.exe") == 0;
    CloseHandle(snap);
    return found;
}

bool LoadOpenVr()
{
    if (g_openvr)
        return true;
    std::string path = ModuleFolder() + "openvr_api.dll";
    g_openvr = LoadLibraryA(path.c_str());
    if (!g_openvr)
    {
        BPVR_ERROR("could not load %s (error %lu)", path.c_str(), GetLastError());
        return false;
    }
    g_init = reinterpret_cast<PFN_InitInternal2>(GetProcAddress(g_openvr, "VR_InitInternal2"));
    g_shutdown = reinterpret_cast<PFN_ShutdownInternal>(GetProcAddress(g_openvr, "VR_ShutdownInternal"));
    g_getInterface = reinterpret_cast<PFN_GetGenericInterface>(GetProcAddress(g_openvr, "VR_GetGenericInterface"));
    g_errorText = reinterpret_cast<PFN_InitErrorText>(GetProcAddress(g_openvr, "VR_GetVRInitErrorAsEnglishDescription"));
    if (!g_init || !g_shutdown || !g_getInterface)
    {
        BPVR_ERROR("openvr_api.dll is missing exports");
        return false;
    }
    return true;
}

// CONTROLLER TIP (2026-12-10, user: "get a vector from the wrist target to the controller tip ... place the offset from the
// wrist to a point halfway along that vector segment"): the controller render model's "tip" component (the point
// SteamVR's /pose/tip uses) in the controller's own frame (OpenVR axes), per hand, looked up every 2 s until found and
// again when the device or its model changes.
std::mutex g_tipMutex;
bool g_tipValid[2] = {};
float g_tipLocal[2][3] = {};
// CONTROLLER BASE (2026-12-12, user: the grab point "halfway the length of the controller" -- from the controller's own
// bottom end, not the hand's wrist): the render model's "base" component, looked up with the tip.
bool g_baseValid[2] = {};
float g_baseLocal[2][3] = {};

void RefreshTips(::vr::IVRSystem* system)
{
    static ::vr::IVRRenderModels* models = nullptr;
    static ::vr::IVRInput* input = nullptr;
    static unsigned long long next = 0;
    static ::vr::TrackedDeviceIndex_t lastDevice[2] = {::vr::k_unTrackedDeviceIndexInvalid, ::vr::k_unTrackedDeviceIndexInvalid};
    static std::string lastModel[2];
    const unsigned long long now = GetTickCount64();
    if (now < next || !system || !g_getInterface)
        return;
    next = now + 2000;
    ::vr::EVRInitError err = ::vr::VRInitError_None;
    if (!models)
        models = static_cast<::vr::IVRRenderModels*>(g_getInterface(::vr::IVRRenderModels_Version, &err));
    if (!input)
        input = static_cast<::vr::IVRInput*>(g_getInterface(::vr::IVRInput_Version, &err));
    if (!models || !input)
        return;
    for (int side = 0; side < 2; ++side)
    {
        const ::vr::TrackedDeviceIndex_t d = system->GetTrackedDeviceIndexForControllerRole(side ? ::vr::TrackedControllerRole_RightHand : ::vr::TrackedControllerRole_LeftHand);
        if (d >= ::vr::k_unMaxTrackedDeviceCount)
            continue;
        char name[256] = {};
        system->GetStringTrackedDeviceProperty(d, ::vr::Prop_RenderModelName_String, name, sizeof(name));
        bool have = false;
        {
            std::lock_guard<std::mutex> lock(g_tipMutex);
            have = g_tipValid[side];
        }
        if (have && d == lastDevice[side] && lastModel[side] == name)
            continue;
        ::vr::VRInputValueHandle_t source = ::vr::k_ulInvalidInputValueHandle;
        input->GetInputSourceHandle(side ? "/user/hand/right" : "/user/hand/left", &source);
        ::vr::RenderModel_ControllerMode_State_t mode{};
        ::vr::RenderModel_ComponentState_t state{};
        const bool ok = name[0] && models->GetComponentStateForDevicePath(name, "tip", source, &mode, &state);
        ::vr::RenderModel_ComponentState_t baseState{};
        const bool okBase = name[0] && models->GetComponentStateForDevicePath(name, "base", source, &mode, &baseState);
        // (2026-12-15, review SL-6: a controller model without a "tip" was looked up again every 2 s for the whole session --
        // fine, the model may load late -- and logged two lines per hand each time. Logged now only when the device, the
        // model or what was found changes.)
        static int loggedResult[2] = {-1, -1};
        const int result = (ok ? 1 : 0) | (okBase ? 2 : 0);
        const bool changed = d != lastDevice[side] || lastModel[side] != name || result != loggedResult[side];
        loggedResult[side] = result;
        lastDevice[side] = d;
        lastModel[side] = name;
        std::lock_guard<std::mutex> lock(g_tipMutex);
        g_tipValid[side] = ok;
        g_baseValid[side] = okBase;
        if (okBase)
            for (int k = 0; k < 3; ++k)
                g_baseLocal[side][k] = baseState.mTrackingToComponentLocal.m[k][3];
        if (changed)
            BPVR_LOG("controller base: %s hand: %s%.1f %.1f %.1f cm from the tracking origin", side ? "right" : "left", okBase ? "" : "NOT FOUND -- ",
                     g_baseLocal[side][0] * 100.0f, g_baseLocal[side][1] * 100.0f, g_baseLocal[side][2] * 100.0f);
        if (ok)
            for (int k = 0; k < 3; ++k)
                g_tipLocal[side][k] = state.mTrackingToComponentLocal.m[k][3];
        if (changed)
            BPVR_LOG("controller tip: %s hand (%s): %s%.1f %.1f %.1f cm from the tracking origin%s", side ? "right" : "left", name[0] ? name : "no model",
                     ok ? "" : "NOT FOUND -- ", g_tipLocal[side][0] * 100.0f, g_tipLocal[side][1] * 100.0f, g_tipLocal[side][2] * 100.0f,
                     ok ? "" : " (looked for again every 2 s; logged when that changes)");
    }
}

void RefreshEyes(::vr::IVRSystem* system)
{
    EyeInfo eyes[2];
    for (int e = 0; e < 2; ++e)
    {
        ::vr::EVREye eye = e == 0 ? ::vr::Eye_Left : ::vr::Eye_Right;
        system->GetProjectionRaw(eye, &eyes[e].tanLeft, &eyes[e].tanRight, &eyes[e].tanTop, &eyes[e].tanBottom);
        ::vr::HmdMatrix34_t m = system->GetEyeToHeadTransform(eye);
        memcpy(eyes[e].eyeToHead, m.m, sizeof(m.m));
    }
    std::lock_guard<std::mutex> lock(g_eyeMutex);
    bool changed = !g_haveEyes || memcmp(eyes, g_eyes, sizeof(eyes)) != 0;
    memcpy(g_eyes, eyes, sizeof(eyes));
    g_haveEyes = true;
    if (changed)
        BPVR_LOG("eyes: left tan %.3f %.3f %.3f %.3f, right tan %.3f %.3f %.3f %.3f, IPD %.1f mm", eyes[0].tanLeft,
                 eyes[0].tanRight, eyes[0].tanTop, eyes[0].tanBottom, eyes[1].tanLeft, eyes[1].tanRight, eyes[1].tanTop,
                 eyes[1].tanBottom, (eyes[1].eyeToHead[0][3] - eyes[0].eyeToHead[0][3]) * 1000.0f);
}

// The worker's side of the slots.
struct OwnSlots
{
    int generation = -1;
    ID3D11Device* device = nullptr;
    ID3D11Texture2D* tex[kSlots] = {};
    IDXGIKeyedMutex* km[kSlots] = {};
    int held = -1;
    uint64_t heldSeq = 0;
    FrameStamp heldStamp;
};

void ReleaseOwnTextures(OwnSlots& own)
{
    for (int i = 0; i < kSlots; ++i)
    {
        SafeRelease(own.km[i]);
        SafeRelease(own.tex[i]);
    }
    own.held = -1;
    own.heldSeq = 0;
}

// Under g_slots.mutex.
bool SyncOwnSlotsLocked(OwnSlots& own)
{
    if (own.generation == g_slots.generation)
        return own.tex[0] != nullptr;
    ReleaseOwnTextures(own);
    own.generation = g_slots.generation;
    if (!g_slots.tex[0])
        return false;
    if (!own.device && g_slots.adapter)
    {
        D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
        HRESULT hr = D3D11CreateDevice(g_slots.adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                       &level, 1, D3D11_SDK_VERSION, &own.device, nullptr, nullptr);
        BPVR_LOG("worker D3D11 device: hr=0x%08lX", hr);
        if (FAILED(hr))
            return false;
    }
    if (!own.device)
        return false;
    for (int i = 0; i < kSlots; ++i)
    {
        HRESULT hr = own.device->OpenSharedResource(g_slots.shared[i], __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&own.tex[i]));
        if (SUCCEEDED(hr))
            hr = own.tex[i]->QueryInterface(__uuidof(IDXGIKeyedMutex), reinterpret_cast<void**>(&own.km[i]));
        if (FAILED(hr))
        {
            BPVR_LOG("OpenSharedResource slot %d: hr=0x%08lX", i, hr);
            ReleaseOwnTextures(own);
            return false;
        }
    }
    BPVR_LOG("hand-off slots opened on the worker device (%ux%u, format %d)", g_slots.desc.Width, g_slots.desc.Height,
             g_slots.desc.Format);
    return true;
}

// Takes the newest published frame (and hands older ones back). Returns whether a frame is held.
bool TakeNewest(OwnSlots& own)
{
    int newest = -1;
    int recycle[kSlots];
    int recycleCount = 0;
    {
        std::lock_guard<std::mutex> lock(g_slots.mutex);
        if (!SyncOwnSlotsLocked(own))
            return false;
        for (int i = 0; i < kSlots; ++i)
            if (g_slots.state[i] == SlotState::Published && g_slots.seq[i] > own.heldSeq &&
                (newest < 0 || g_slots.seq[i] > g_slots.seq[newest]))
                newest = i;
        for (int i = 0; i < kSlots; ++i)
            if (g_slots.state[i] == SlotState::Published && i != newest)
            {
                g_slots.state[i] = SlotState::Recycling;
                recycle[recycleCount++] = i;
            }
    }
    for (int r = 0; r < recycleCount; ++r)
    {
        int i = recycle[r];
        bool ok = own.km[i]->AcquireSync(1, 0) == S_OK && own.km[i]->ReleaseSync(0) == S_OK;
        std::lock_guard<std::mutex> lock(g_slots.mutex);
        g_slots.state[i] = ok ? SlotState::Free : SlotState::Published;
        if (ok)
            ++g_slots.dropped;
    }
    if (newest >= 0 && own.km[newest]->AcquireSync(1, 0) == S_OK)
    {
        int previous = own.held;
        if (previous >= 0)
            own.km[previous]->ReleaseSync(0);
        std::lock_guard<std::mutex> lock(g_slots.mutex);
        if (previous >= 0)
            g_slots.state[previous] = SlotState::Free;
        g_slots.state[newest] = SlotState::Held;
        own.held = newest;
        own.heldSeq = g_slots.seq[newest];
        own.heldStamp = g_slots.stamp[newest];
    }
    else if (newest >= 0)
    {
        std::lock_guard<std::mutex> lock(g_slots.mutex);
        g_slots.state[newest] = SlotState::Published; // try again next loop
    }
    return own.held >= 0;
}

// The flat screen for menus and loading: an overlay carrying a copy of the frame (plain shared texture, so the
// compositor never touches the keyed-mutex slots), placed in front of the head whenever the screen comes back, with
// black eye frames behind it.
struct Screen
{
    ::vr::IVROverlay* overlay = nullptr;
    ::vr::VROverlayHandle_t handle = ::vr::k_ulOverlayHandleInvalid;
    ID3D11Texture2D* copy = nullptr;
    D3D11_TEXTURE2D_DESC copyDesc{};
    ID3D11Texture2D* black = nullptr;
    bool shown = false;
    uint64_t copiedSeq = 0;                 // the held frame last copied into it
};

// RECENTER ON THE FLAT SCREEN (2026-11-27): only the stereo path consumed the Recenter press, so flat (menus, loading,
// stereo off) it did nothing. Flat, a press re-places the screen ahead of the headset, and the stereo view recentres
// when it next starts (so both share the new forward).
std::atomic<bool> g_recenterNextStereo{false};
bool ConsumeRecenterPress()
{
    const bool button = settings::ConsumeRecenterButton();
    const bool action = vrinput::ConsumeRecenter();
    return button || action;
}

void ReleaseScreen(Screen& s)
{
    if (s.overlay && s.handle != ::vr::k_ulOverlayHandleInvalid)
        s.overlay->DestroyOverlay(s.handle);
    s.handle = ::vr::k_ulOverlayHandleInvalid;
    SafeRelease(s.copy);
    SafeRelease(s.black);
    s.shown = false;
}

void SubmitBlack(::vr::IVRCompositor* compositor, OwnSlots& own, Screen& screen)
{
    if (!screen.black && own.device)
    {
        D3D11_TEXTURE2D_DESC d{};
        d.Width = d.Height = 16;
        d.MipLevels = d.ArraySize = 1;
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        static const unsigned int zeros[16 * 16] = {};
        D3D11_SUBRESOURCE_DATA init{zeros, 16 * 4, 0};
        own.device->CreateTexture2D(&d, &init, &screen.black);
    }
    if (!screen.black)
        return;
    ::vr::Texture_t tex{screen.black, ::vr::TextureType_DirectX, ::vr::ColorSpace_Auto};
    compositor->Submit(::vr::Eye_Left, &tex);
    compositor->Submit(::vr::Eye_Right, &tex);
}

void ShowScreen(::vr::IVRCompositor* compositor, OwnSlots& own, Screen& s, const ::vr::TrackedDevicePose_t& hmd)
{
    if (!s.overlay || !own.device || own.held < 0)
        return;
    if (s.handle == ::vr::k_ulOverlayHandleInvalid)
    {
        ::vr::EVROverlayError e = s.overlay->CreateOverlay("bpvr.screen", "Breakpoint", &s.handle);
        BPVR_LOG("menu screen overlay: %d", e);
        if (e != ::vr::VROverlayError_None)
        {
            s.overlay = nullptr;
            return;
        }
        s.overlay->SetOverlayWidthInMeters(s.handle, 3.0f);
        // ALPHA (2026-11-24, fourth test): the back buffer's alpha is 0 wherever the game composited 3D content (the
        // menus' character previews, the brightness / gamma symbols, the world behind a conversation), and SteamVR
        // blends overlays by texture alpha -- those areas showed the black void behind the screen. The screen is opaque.
        const ::vr::EVROverlayError fe = s.overlay->SetOverlayFlag(s.handle, ::vr::VROverlayFlags_IgnoreTextureAlpha, true);
        BPVR_LOG("menu screen: ignore texture alpha: %d", fe);
    }
    // FRAME LAYOUT (2026-12-14): the region shown is the held frame's own (stereo.cpp: FLAT AT WINDOW SIZE's top-left
    // 1 / render scale, or all of it), and only that region is copied, once per new frame -- it was the whole 7680x4320
    // slot on every loop (120 a second) with the region set as the overlay's bounds, and SteamVR kept a full-size copy.
    D3D11_TEXTURE2D_DESC desc;
    own.tex[own.held]->GetDesc(&desc);
    const float u = std::fmin(1.0f, std::fmax(0.05f, own.heldStamp.screenU));
    const float v = std::fmin(1.0f, std::fmax(0.05f, own.heldStamp.screenV));
    const UINT w = std::max<UINT>(1, static_cast<UINT>(std::lround(desc.Width * u)));
    const UINT h = std::max<UINT>(1, static_cast<UINT>(std::lround(desc.Height * v)));
    if (!s.copy || s.copyDesc.Width != w || s.copyDesc.Height != h || s.copyDesc.Format != desc.Format)
    {
        SafeRelease(s.copy);
        D3D11_TEXTURE2D_DESC d = desc;
        d.Width = w;
        d.Height = h;
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        if (FAILED(own.device->CreateTexture2D(&d, nullptr, &s.copy)))
            return;
        s.copyDesc = d;
        s.copiedSeq = 0;
    }
    if (s.copiedSeq != own.heldSeq)
    {
        ID3D11DeviceContext* ctx = nullptr;
        own.device->GetImmediateContext(&ctx);
        const D3D11_BOX box{0, 0, 0, w, h, 1};
        ctx->CopySubresourceRegion(s.copy, 0, 0, 0, 0, own.tex[own.held], 0, &box);
        ctx->Flush();
        ctx->Release();
        ::vr::Texture_t tex{s.copy, ::vr::TextureType_DirectX, ::vr::ColorSpace_Auto};
        s.overlay->SetOverlayTexture(s.handle, &tex);
        s.copiedSeq = own.heldSeq;
    }
    if (s.shown && hmd.bPoseIsValid && ConsumeRecenterPress())
    {
        s.shown = false; // placed again just below, ahead of the headset
        g_recenterNextStereo.store(true);
        BPVR_LOG("recentred the flat screen (the stereo view recentres when it starts)");
    }
    if (!s.shown && hmd.bPoseIsValid)
    {
        // 2.5 m ahead of where the head faces, level, at head height.
        const float(*m)[4] = hmd.mDeviceToAbsoluteTracking.m;
        float fx = -m[0][2], fz = -m[2][2];
        float len = std::sqrt(fx * fx + fz * fz);
        if (len < 0.1f)
        {
            fx = 0;
            fz = -1;
            len = 1;
        }
        fx /= len;
        fz /= len;
        ::vr::HmdMatrix34_t t{};
        // Columns: right = (-fz, 0, fx), up = (0, 1, 0), back = (-fx, 0, -fz).
        t.m[0][0] = -fz; t.m[0][1] = 0; t.m[0][2] = -fx; t.m[0][3] = m[0][3] + fx * 2.5f;
        t.m[1][0] = 0;   t.m[1][1] = 1; t.m[1][2] = 0;   t.m[1][3] = m[1][3];
        t.m[2][0] = fx;  t.m[2][1] = 0; t.m[2][2] = -fz; t.m[2][3] = m[2][3] + fz * 2.5f;
        s.overlay->SetOverlayTransformAbsolute(s.handle, compositor->GetTrackingSpace(), &t);
        s.overlay->ShowOverlay(s.handle);
        s.shown = true;
        BPVR_LOG("menu screen shown");
    }
    SubmitBlack(compositor, own, s);
}

void HideScreen(Screen& s)
{
    if (s.shown && s.overlay && s.handle != ::vr::k_ulOverlayHandleInvalid)
    {
        s.overlay->HideOverlay(s.handle);
        BPVR_LOG("menu screen hidden (stereo)");
    }
    s.shown = false;
}

void SubmitHeld(::vr::IVRCompositor* compositor, OwnSlots& own)
{
    const FrameStamp& s = own.heldStamp;
    EyeInfo eyes[2];
    {
        std::lock_guard<std::mutex> lock(g_eyeMutex);
        memcpy(eyes, g_eyes, sizeof(eyes));
    }
    auto clamp01 = [](float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; };
    for (int e = 0; e < 2; ++e)
    {
        // Per axis: a centred axis has each eye's exact tangents cropped out of it; an off-centre (exact) axis is
        // submitted whole (stereo.cpp kProjectionMode).
        float u0 = 0.0f, u1 = 1.0f, v0 = 0.0f, v1 = 1.0f;
        if (s.tanHalfH > 0.0f)
        {
            u0 = clamp01((eyes[e].tanLeft / s.tanHalfH + 1.0f) * 0.5f);
            u1 = clamp01((eyes[e].tanRight / s.tanHalfH + 1.0f) * 0.5f);
        }
        if (s.tanHalfV > 0.0f)
        {
            // SteamVR raw tangents: "bottom" is the UPWARD one (Valve's ComposeProjection maps it to the top of the
            // screen; Quest 3: bottom 0.966 = 44 deg up, top -1.428 = 55 deg down). Texture v grows downward.
            v0 = clamp01((1.0f - eyes[e].tanBottom / s.tanHalfV) * 0.5f);
            v1 = clamp01((1.0f - eyes[e].tanTop / s.tanHalfV) * 0.5f);
        }
        ::vr::VRTextureBounds_t bounds;
        bounds.uMin = e * 0.5f + u0 * 0.5f;
        bounds.uMax = e * 0.5f + u1 * 0.5f;
        // The right eye may render a couple of rows shorter (separate TAA history): its image ends that much higher.
        const float h = e == 1 && s.rightHeight > 0.5f ? s.rightHeight : 1.0f;
        bounds.vMin = v0 * h;
        bounds.vMax = v1 * h;
        ::vr::VRTextureWithPose_t tex{};
        tex.handle = own.tex[own.held];
        tex.eType = ::vr::TextureType_DirectX;
        tex.eColorSpace = ::vr::ColorSpace_Auto;
        memcpy(tex.mDeviceToAbsoluteTracking.m, s.head, sizeof(s.head));
        const bool withPose = settings::kSubmitWithPose && s.valid;
        ::vr::EVRCompositorError err = compositor->Submit(e == 0 ? ::vr::Eye_Left : ::vr::Eye_Right, &tex, &bounds,
                                                          withPose ? ::vr::Submit_TextureWithPose : ::vr::Submit_Default);
        static int lastErr[2] = {-1, -1};
        if (err != lastErr[e])
        {
            BPVR_LOG("Submit(%s) = %d, bounds u %.3f-%.3f v %.3f-%.3f", e == 0 ? "left" : "right", err, bounds.uMin, bounds.uMax,
                     bounds.vMin, bounds.vMax);
            lastErr[e] = err;
        }
    }
}

void RunSession()
{
    ::vr::EVRInitError err = ::vr::VRInitError_None;
    {
        SessionLock lock; // (OPENVR SESSION LOCK)
        g_init(&err, ::vr::VRApplication_Scene, nullptr);
    }
    if (err != ::vr::VRInitError_None)
    {
        BPVR_ERROR("VR_Init failed: %d %s", err, g_errorText ? g_errorText(err) : "");
        return;
    }
    auto system = static_cast<::vr::IVRSystem*>(g_getInterface(::vr::IVRSystem_Version, &err));
    auto compositor = static_cast<::vr::IVRCompositor*>(g_getInterface(::vr::IVRCompositor_Version, &err));
    auto input = static_cast<::vr::IVRInput*>(g_getInterface(::vr::IVRInput_Version, &err));
    Screen screen;
    screen.overlay = static_cast<::vr::IVROverlay*>(g_getInterface(::vr::IVROverlay_Version, &err));
    if (!system || !compositor)
    {
        BPVR_ERROR("IVRSystem / IVRCompositor unavailable (%d)", err);
        LockedShutdown(); // (OPENVR SESSION LOCK)
        return;
    }
    {
        // The eye size SteamVR asks for (its own resolution setting included): what "Render scale" should reach, since
        // each eye gets half the back buffer.
        uint32_t w = 0, h = 0;
        system->GetRecommendedRenderTargetSize(&w, &h);
        BPVR_LOG("SteamVR connected: it recommends %ux%u per eye", w, h);
    {
        // MOTION SMOOTHING CHECK (2026-12-14, user: Steam Link has motion smoothing disabled -- can it be forced on?). For
        // drivers in driver direct mode (wireless streaming) SteamVR only passes the motion smoothing state to the driver
        // (openvr.h VRCompositor_ReprojectionMotion_Enabled / _ForcedOn: "drivers to optionally respond to"); whether this
        // headset path supports it is the compositor's own answer.
        char driver[128] = "?", model[128] = "?";
        ::vr::ETrackedPropertyError pe = ::vr::TrackedProp_Success;
        system->GetStringTrackedDeviceProperty(::vr::k_unTrackedDeviceIndex_Hmd, ::vr::Prop_TrackingSystemName_String, driver, sizeof(driver), &pe);
        system->GetStringTrackedDeviceProperty(::vr::k_unTrackedDeviceIndex_Hmd, ::vr::Prop_ModelNumber_String, model, sizeof(model), &pe);
        const bool throttling = system->GetBoolTrackedDeviceProperty(::vr::k_unTrackedDeviceIndex_Hmd, ::vr::Prop_Hmd_SupportsAppThrottling_Bool, &pe);
        const float hz = system->GetFloatTrackedDeviceProperty(::vr::k_unTrackedDeviceIndex_Hmd, ::vr::Prop_DisplayFrequency_Float, &pe);
        BPVR_LOG("SteamVR: headset driver \"%s\", model \"%s\", %.0f Hz; motion smoothing supported %s, enabled %s; app throttling supported %s", driver, model, hz,
                 compositor->IsMotionSmoothingSupported() ? "YES" : "no", compositor->IsMotionSmoothingEnabled() ? "yes" : "no", throttling ? "yes" : "no");
    }
    }
    RefreshEyes(system);
    vrinput::Init(input, system);
    vrinput::SetRenderModels(static_cast<::vr::IVRRenderModels*>(g_getInterface(::vr::IVRRenderModels_Version, &err))); // (VR HUD report)
    dashboard::Start(screen.overlay);
    skelview::Start(screen.overlay, system);
    slotview::Start(screen.overlay, compositor); // BODY SLOTS view
    vrhud::Start(screen.overlay, system, compositor); // VR HUD (vrhud.h): its panels on the controllers
    g_connected.store(true);

    OwnSlots own;
    ::vr::TrackedDevicePose_t poses[::vr::k_unMaxTrackedDeviceCount];
    unsigned long long nextEyes = GetTickCount64() + 2000, nextStats = GetTickCount64() + 5000;
    uint64_t sequence = 0, submitted = 0;
    bool quit = false;
    while (g_wanted.load() && !quit)
    {
        ::vr::EVRCompositorError werr = compositor->WaitGetPoses(poses, ::vr::k_unMaxTrackedDeviceCount, nullptr, 0);
        if (werr != ::vr::VRCompositorError_None)
            Sleep(5);
        const ::vr::TrackedDevicePose_t& hmd = poses[::vr::k_unTrackedDeviceIndex_Hmd];
        {
            std::lock_guard<std::mutex> lock(g_headMutex);
            g_head.valid = werr == ::vr::VRCompositorError_None && hmd.bPoseIsValid;
            if (g_head.valid)
                memcpy(g_head.m, hmd.mDeviceToAbsoluteTracking.m, sizeof(g_head.m));
            g_head.sequence = ++sequence;
            for (int side = 0; side < 2; ++side)
            {
                const ::vr::TrackedDeviceIndex_t d = system->GetTrackedDeviceIndexForControllerRole(
                    side ? ::vr::TrackedControllerRole_RightHand : ::vr::TrackedControllerRole_LeftHand);
                g_hands[side].valid = werr == ::vr::VRCompositorError_None && d < ::vr::k_unMaxTrackedDeviceCount && poses[d].bPoseIsValid;
                if (g_hands[side].valid)
                    memcpy(g_hands[side].m, poses[d].mDeviceToAbsoluteTracking.m, sizeof(g_hands[side].m));
                g_hands[side].sequence = sequence;
            }
        }
        RefreshTips(system); // CONTROLLER TIP
        vrinput::Update();
        const uint64_t seqBefore = own.heldSeq;
        const bool have = TakeNewest(own);
        {
            // FRAME TIMING (perf.h): how many headset frames the previous image stayed up, counted when a new one comes.
            static int upFor = 0;
            ++upFor;
            if (own.heldSeq != seqBefore)
            {
                if (seqBefore)
                    perf::NoteHeld(upFor);
                upFor = 0;
            }
        }
        if (have && own.heldStamp.stereo)
        {
            // Only take the overlay mutex when there is a screen to hide: HideScreen does nothing once it is hidden, and
            // the dashboard tab's upload holds this mutex (render review DASH-1). screen is local to this thread.
            if (screen.shown)
            {
                std::lock_guard<std::mutex> lock(dashboard::OverlayMutex());
                HideScreen(screen);
            }
            SubmitHeld(compositor, own);
            ++submitted;
        }
        else if (have)
        {
            std::lock_guard<std::mutex> lock(dashboard::OverlayMutex());
            ShowScreen(compositor, own, screen, hmd); // menus, loading: the flat game on a screen
        }
        else
            SubmitBlack(compositor, own, screen);
        // VR HUD report (review L6, 2026-12-16): after this frame's Submit, so its IVRInput / render model IPC calls land in
        // the wait for the next frame, not before a Submit; IVRInput stays on this thread.
        vrinput::ServiceReport();

        ::vr::VREvent_t ev;
        while (system->PollNextEvent(&ev, sizeof(ev)))
            if (ev.eventType == ::vr::VREvent_Quit)
            {
                BPVR_LOG("SteamVR asked the app to quit: disconnecting");
                quit = true;
            }
        unsigned long long now = GetTickCount64();
        if (now >= nextEyes)
        {
            nextEyes = now + 2000;
            RefreshEyes(system);
        }
        if (now >= nextStats)
        {
            nextStats = now + 5000;
            long long dropped;
            {
                std::lock_guard<std::mutex> lock(g_slots.mutex);
                dropped = g_slots.dropped;
            }
            {
                static unsigned long long nextStats30 = 0;
                static ::vr::Compositor_CumulativeStats last{};
                if (now >= nextStats30)
                {
                    nextStats30 = now + 30000;
                    ::vr::Compositor_CumulativeStats cs{};
                    compositor->GetCumulativeStats(&cs, sizeof(cs));
                    ::vr::Compositor_FrameTiming ft{};
                    ft.m_nSize = sizeof(ft);
                    const bool haveFt = compositor->GetFrameTiming(&ft, 0);
                    BPVR_LOG("SteamVR compositor (30 s): %u presents, %u re-shown old frames, %u reprojected; last frame flags %08X (motion smoothing %s)",
                             cs.m_nNumFramePresents - last.m_nNumFramePresents, cs.m_nNumDroppedFrames - last.m_nNumDroppedFrames,
                             cs.m_nNumReprojectedFrames - last.m_nNumReprojectedFrames, haveFt ? ft.m_nReprojectionFlags : 0u,
                             haveFt && (ft.m_nReprojectionFlags & ::vr::VRCompositor_ReprojectionMotion) ? "ran" : "did not run");
                    last = cs;
                }
            }
            BPVR_DETAIL("worker: %llu loops, %llu submits, %lld frames dropped so far", static_cast<unsigned long long>(sequence),
                     static_cast<unsigned long long>(submitted), dropped);
        }
    }

    // Hand every slot back and disconnect.
    {
        std::lock_guard<std::mutex> lock(g_slots.mutex);
        if (own.held >= 0 && own.km[own.held])
        {
            own.km[own.held]->ReleaseSync(0);
            g_slots.state[own.held] = SlotState::Free;
        }
        own.held = -1;
    }
    ReleaseOwnTextures(own);
    skelview::Stop();
    vrhud::Stop(); // (VR HUD: its panels destroyed before the slot view's)
    slotview::Stop();
    dashboard::Stop();
    {
        std::lock_guard<std::mutex> lock(dashboard::OverlayMutex());
        ReleaseScreen(screen);
    }
    SafeRelease(own.device);
    g_connected.store(false);
    {
        std::lock_guard<std::mutex> lock(g_headMutex);
        g_head.valid = false;
    }
    vrinput::Shutdown();
    LockedShutdown(); // (OPENVR SESSION LOCK)
    BPVR_LOG("SteamVR disconnected%s", quit ? " (SteamVR quit)" : "");
    if (quit)
        Sleep(10000);
}

void WorkerThread()
{
    unsigned long long nextWaitLog = 0;
    for (;;)
    {
        if (!g_wanted.load())
        {
            Sleep(100);
            continue;
        }
        if (!VrServerRunning())
        {
            unsigned long long now = GetTickCount64();
            if (now >= nextWaitLog)
            {
                nextWaitLog = now + 10000;
                BPVR_LOG("VR wanted, but SteamVR (vrserver.exe) isn't running: waiting for it");
            }
            Sleep(1000);
            continue;
        }
        if (!LoadOpenVr())
        {
            Sleep(5000);
            continue;
        }
        RunSession();
        if (g_wanted.load())
            Sleep(3000); // a failed or interrupted session: try again shortly
    }
}

} // namespace

void Start()
{
    static std::once_flag once;
    std::call_once(once, [] { std::thread(WorkerThread).detach(); });
}

void SetWanted(bool wanted)
{
    if (g_wanted.exchange(wanted) != wanted)
        BPVR_LOG("VR %s", wanted ? "wanted (the game is presenting)" : "not wanted");
}

bool IsConnected()
{
    return g_connected.load();
}

bool LatestHead(HeadSample* out)
{
    std::lock_guard<std::mutex> lock(g_headMutex);
    *out = g_head;
    return g_head.valid;
}

// CONTROLLER TIP (above): the tip in the controller's own frame (OpenVR axes, m); false until found.
bool ControllerTip(int side, float out[3])
{
    std::lock_guard<std::mutex> lock(g_tipMutex);
    if (side < 0 || side > 1 || !g_tipValid[side])
        return false;
    memcpy(out, g_tipLocal[side], sizeof(g_tipLocal[side]));
    return true;
}
bool ControllerBase(int side, float out[3])
{
    std::lock_guard<std::mutex> lock(g_tipMutex);
    if (side < 0 || side > 1 || !g_baseValid[side])
        return false;
    memcpy(out, g_baseLocal[side], sizeof(g_baseLocal[side]));
    return true;
}


bool LatestHands(HeadSample out[2])
{
    std::lock_guard<std::mutex> lock(g_headMutex);
    out[0] = g_hands[0];
    out[1] = g_hands[1];
    return g_hands[0].valid || g_hands[1].valid;
}

bool LatestHeadAndHands(HeadSample* head, HeadSample hands[2])
{
    std::lock_guard<std::mutex> lock(g_headMutex);
    *head = g_head;
    hands[0] = g_hands[0];
    hands[1] = g_hands[1];
    return g_head.valid && (g_hands[0].valid || g_hands[1].valid);
}

bool GetEyes(EyeInfo out[2])
{
    std::lock_guard<std::mutex> lock(g_eyeMutex);
    if (!g_haveEyes)
        return false;
    memcpy(out, g_eyes, sizeof(g_eyes));
    return true;
}

bool ConsumeRecenter()
{
    const bool press = ConsumeRecenterPress();
    const bool fromFlat = g_recenterNextStereo.exchange(false); // pressed on the flat screen
    return press || fromFlat;
}

void PublishFrame(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* backBuffer, const FrameStamp& stamp)
{
    if (!g_connected.load() || !device || !context || !backBuffer)
        return;
    D3D11_TEXTURE2D_DESC desc;
    backBuffer->GetDesc(&desc);
    int slot = -1;
    {
        std::lock_guard<std::mutex> lock(g_slots.mutex);
        bool remake = !g_slots.tex[0] || g_slots.device != device || g_slots.desc.Width != desc.Width ||
                      g_slots.desc.Height != desc.Height || g_slots.desc.Format != desc.Format;
        if (remake)
        {
            for (int i = 0; i < kSlots; ++i)
            {
                SafeRelease(g_slots.km[i]);
                SafeRelease(g_slots.tex[i]);
                g_slots.shared[i] = nullptr;
                g_slots.state[i] = SlotState::Free;
                g_slots.seq[i] = 0;
            }
            if (g_slots.device != device)
            {
                SafeRelease(g_slots.adapter);
                IDXGIDevice* dxgiDevice = nullptr;
                if (SUCCEEDED(device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDevice))))
                {
                    dxgiDevice->GetAdapter(&g_slots.adapter);
                    dxgiDevice->Release();
                }
            }
            g_slots.device = device;
            g_slots.desc = desc;
            D3D11_TEXTURE2D_DESC d = desc;
            d.MipLevels = 1;
            d.ArraySize = 1;
            d.SampleDesc.Count = 1;
            d.SampleDesc.Quality = 0;
            d.Usage = D3D11_USAGE_DEFAULT;
            d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            d.CPUAccessFlags = 0;
            d.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
            bool ok = true;
            for (int i = 0; i < kSlots && ok; ++i)
            {
                ok = SUCCEEDED(device->CreateTexture2D(&d, nullptr, &g_slots.tex[i])) &&
                     SUCCEEDED(g_slots.tex[i]->QueryInterface(__uuidof(IDXGIKeyedMutex), reinterpret_cast<void**>(&g_slots.km[i])));
                IDXGIResource* res = nullptr;
                if (ok && SUCCEEDED(g_slots.tex[i]->QueryInterface(__uuidof(IDXGIResource), reinterpret_cast<void**>(&res))))
                {
                    ok = SUCCEEDED(res->GetSharedHandle(&g_slots.shared[i]));
                    res->Release();
                }
            }
            ++g_slots.generation;
            BPVR_LOG("hand-off slots %s: %ux%u format %d (back buffer)", ok ? "made" : "FAILED", desc.Width, desc.Height, desc.Format);
            if (!ok)
            {
                for (int i = 0; i < kSlots; ++i)
                {
                    SafeRelease(g_slots.km[i]);
                    SafeRelease(g_slots.tex[i]);
                }
                return;
            }
        }
        for (int i = 0; i < kSlots && slot < 0; ++i)
            if (g_slots.state[i] == SlotState::Free)
                slot = i;
        if (slot < 0)
        {
            ++g_slots.dropped;
            return;
        }
        g_slots.state[slot] = SlotState::Writing;
    }
    bool ok = g_slots.km[slot]->AcquireSync(0, 0) == S_OK;
    if (ok)
    {
        context->CopyResource(g_slots.tex[slot], backBuffer);
        ok = g_slots.km[slot]->ReleaseSync(1) == S_OK;
    }
    std::lock_guard<std::mutex> lock(g_slots.mutex);
    if (ok)
    {
        g_slots.state[slot] = SlotState::Published;
        g_slots.seq[slot] = g_slots.nextSeq++;
        g_slots.stamp[slot] = stamp;
    }
    else
        g_slots.state[slot] = SlotState::Free;
}

// ALTERNATING EYE pairs (Present thread). SteamVR on Steam Link applies eye 0's submitted pose to BOTH eyes and
// ignores eye 1's (MOHW, live 2026-09-25), so the two eyes must reach it as one pair rendered from one head pose: the
// left frame's half waits in this texture until its pair's right half arrives, then the pair is published as an
// ordinary side-by-side frame.
namespace {
struct PairBuffer
{
    ID3D11Device* device = nullptr;
    ID3D11Texture2D* tex = nullptr;
    D3D11_TEXTURE2D_DESC desc{};
    uint64_t leftPair = 0;
    bool haveLeft = false;
    long long pairs = 0, broken = 0;
};
PairBuffer g_pair;
} // namespace

void PublishEyes(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* backBuffer, const FrameStamp& stamp)
{
    if (!stamp.stereo || stamp.eye < 0 || !device || !context || !backBuffer)
    {
        g_pair.haveLeft = false;
        PublishFrame(device, context, backBuffer, stamp);
        return;
    }
    D3D11_TEXTURE2D_DESC desc;
    backBuffer->GetDesc(&desc);
    if (!g_pair.tex || g_pair.device != device || g_pair.desc.Width != desc.Width || g_pair.desc.Height != desc.Height ||
        g_pair.desc.Format != desc.Format)
    {
        SafeRelease(g_pair.tex);
        D3D11_TEXTURE2D_DESC d = desc;
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.SampleDesc.Count = 1;
        d.SampleDesc.Quality = 0;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        d.CPUAccessFlags = 0;
        d.MiscFlags = 0;
        const bool ok = SUCCEEDED(device->CreateTexture2D(&d, nullptr, &g_pair.tex));
        g_pair.device = device;
        g_pair.desc = desc;
        g_pair.haveLeft = false;
        BPVR_LOG("alternating eye: pair texture %s (%ux%u)", ok ? "made" : "FAILED", desc.Width, desc.Height);
        if (!ok)
            return;
    }
    const UINT half = desc.Width / 2;
    const UINT src = (stamp.sourceHalf >= 0 ? stamp.sourceHalf : stamp.eye) == 0 ? 0 : half;
    const UINT dst = stamp.eye == 0 ? 0 : half;
    D3D11_BOX box{src, 0, 0, src + half, desc.Height, 1};
    context->CopySubresourceRegion(g_pair.tex, 0, dst, 0, 0, backBuffer, 0, &box);
    // The window (the TV) would otherwise show the left half swapping between the eyes every frame and a stale right
    // half: before the game's Present it gets both eyes from this texture instead, each in its own half (one GPU copy;
    // the frame pacing stays the game's -- MOHW skipped the right-eye Presents instead).
    context->CopyResource(backBuffer, g_pair.tex);
    if (stamp.eye == 0)
    {
        g_pair.leftPair = stamp.pairId;
        g_pair.haveLeft = true;
        return;
    }
    if (g_pair.haveLeft && g_pair.leftPair == stamp.pairId)
    {
        PublishFrame(device, context, g_pair.tex, stamp);
        ++g_pair.pairs;
    }
    else
        ++g_pair.broken;
    g_pair.haveLeft = false;
    static unsigned long long nextLog = 0;
    const unsigned long long now = GetTickCount64();
    if (now >= nextLog)
    {
        nextLog = now + 10000;
        BPVR_DETAIL("alternating eye: %lld pairs published, %lld right eyes without their left (in 10 s)", g_pair.pairs, g_pair.broken);
        g_pair.pairs = g_pair.broken = 0;
    }
}

} // namespace bpvr::vr
