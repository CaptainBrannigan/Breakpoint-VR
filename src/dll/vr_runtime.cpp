#include "vr_runtime.h"
#include "perf.h"

#include "log.h"
#include "settings.h"
#include "dashboard.h"
#include "skelview.h"
#include "slotview.h"
#include "vr_input.h"
#include "vrhud.h"
#include "fs.h"   // (FRAME SYNTHESIS, 2026-12-19: the aux slots, the worker's pass)
#include "dlss.h" // (FRAME SYNTHESIS: dlss::Guard around the aux slots' D3D calls -- the d3d11 detours pass them straight through)
#include "game.h"     // (VULKAN HOST, 2026-12-30: game::IsVulkanHost)
#include "vkshared.h" // (VULKAN HOST: the game side's Vulkan twins, at the end of this file)
#include "vkhost.h"   // (VULKAN HOST, verify round 2026-12-30: vkhost::WaitAllHookFences)
#include "scopeview.h" // (VULKAN HOST, 2026-12-30: the scope view drawn on the worker's pair -- DrawScopeOnPairVk)
#include "vkscope.h"   // (VULKAN HOST, 2026-12-30: the scope render image from our hidden window)

#include "../../third_party/openvr/headers/openvr.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <tlhelp32.h>

#include <atomic>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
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
// RESOLUTION FROM STEAMVR'S REQUEST (2026-12-23, vr_runtime.h): SteamVR's recommended per-eye size as last read, and the size
// the swap chain was latched at (0 = not latched / the fallback).
std::atomic<uint32_t> g_recW{0}, g_recH{0};
std::atomic<uint32_t> g_sizedW{0}, g_sizedH{0};
std::atomic<bool> g_sizedSet{false};

// (RESOLUTION FROM STEAMVR'S REQUEST) every 2 s: SteamVR's recommended size read again; a change against the latched size
// (the user moved SteamVR's resolution slider) is logged once and said in the dashboard -- the buffer stays (restart).
void CheckRecommendedSize(::vr::IVRSystem* system)
{
    uint32_t w = 0, h = 0;
    system->GetRecommendedRenderTargetSize(&w, &h);
    if (!w || !h)
        return;
    const uint32_t oldW = g_recW.exchange(w), oldH = g_recH.exchange(h);
    if (!g_sizedSet.load())
        return;
    const uint32_t sw = g_sizedW.load(), sh = g_sizedH.load();
    static uint32_t notedW = 0, notedH = 0;
    if (!sw || !sh)
    {
        // (the session was sized by the fallback, window x Render scale: SteamVR came too late -- say once that a restart uses it)
        if (w != notedW || h != notedH)
        {
            notedW = w;
            notedH = h;
            BPVR_LOG("resolution: SteamVR recommends %ux%u per eye, but this session's swap chain used the fallback: restart the game to apply it", w, h);
            snprintf(settings::gResolutionNote, sizeof(settings::gResolutionNote),
                     "FALLBACK this session; SteamVR asks %ux%u per eye: restart to apply SteamVR's resolution", w, h);
            settings::gResolutionRestart = true; // (RESTART BANNER, 2026-12-23)
        }
        return;
    }
    if (w != sw || h != sh)
    {
        if (w != notedW || h != notedH)
        {
            notedW = w;
            notedH = h;
            BPVR_LOG("resolution: SteamVR now recommends %ux%u per eye (the swap chain was sized for %ux%u): restart the game to apply it", w, h,
                     sw, sh);
            snprintf(settings::gResolutionNote, sizeof(settings::gResolutionNote),
                     "%ux%u per eye now; SteamVR asks %ux%u: restart to apply SteamVR's new resolution", sw, sh, w, h);
            settings::gResolutionRestart = true; // (RESTART BANNER, 2026-12-23)
        }
    }
    else if ((oldW != w || oldH != h) && (notedW || notedH))
    {
        notedW = notedH = 0;
        settings::gResolutionRestart = false; // (RESTART BANNER: back to the session's size)
        BPVR_LOG("resolution: SteamVR recommends %ux%u per eye again (the swap chain's size)", w, h);
        snprintf(settings::gResolutionNote, sizeof(settings::gResolutionNote), "%ux%u per eye (SteamVR's resolution; restart after changing it)", sw, sh);
    }
}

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
    // FRAME SYNTHESIS (fs.h, 2026-12-19; user: "So motion smoothing doesn't say disabled, it says not supported. So I would first
    // see if we can support motion smoothing for steamvr, and if not then go ahead and create frame synthesis"). Per colour slot, an
    // aux texture (fs::AuxDesc: half-res depth, both eyes) made in the same remake (same generation) and keyed like its colour
    // slot: the game copies it only inside the colour's key-0 window and releases it to key 1; the stamp's fsAuxValid says it sits
    // at key 1 for this image. None while synthesis is off (aux[0] null).
    ID3D11Texture2D* aux[kSlots] = {};
    IDXGIKeyedMutex* auxKm[kSlots] = {};
    HANDLE auxShared[kSlots] = {};
    D3D11_TEXTURE2D_DESC auxDesc{};
    bool auxFailed = false; // making them failed for these slots (not tried again until the slots are remade)
    // FRAME-SEQUENTIAL (2026-12-19; user: "Build it so the split screen call path is completely disabled and we get two render
    // targets, one for each eye, at the game's native 4k resolution"): per slot, the right eye's texture of a published pair (tex =
    // the left eye's), the colour slot's desc, keyed and shared the same way and handed over with it (the stamp's twoTextures says
    // it holds this image). Made only once a pair is published (PublishFramePair) -- two views, AER and two images never make them.
    ID3D11Texture2D* tex2[kSlots] = {};
    IDXGIKeyedMutex* km2[kSlots] = {};
    HANDLE shared2[kSlots] = {};
    bool pairFailed = false; // making them failed for these slots (not tried again until the slots are remade)
    // (VULKAN HOST, re-review 2026-12-30, fix_review.md minor) The next ClaimSlotLocked remakes the slots: a slot taken out of the rotation
    // (a texture held by the Vulkan side after a failed submit, left Writing) comes back only with new textures -- two of them retired and
    // the hand-off froze for the session. Set only by the Vulkan host (ImportsGoVk, once due), present thread only; never in GRB.exe.
    bool forceRemake = false;
} g_slots;
// TWO IMAGES (2026-12-19; user: "Get started on the stereo branch, I'll worry about the performance comparisons"; spec
// twoout/spec.md 3.2): the vtable of an ID3D11Texture2D on the game's device, for stereo.cpp's search of our second output's final
// colour target (Texture2DVtable). A texture the device MADE (the hand-off slots, CreateTexture2D like the engine's own targets) is
// preferred over the back buffer's, in case the swap chain's buffers are another class. Plain data reads, no D3D call.
std::atomic<uintptr_t> g_tex2dVtMade{0}, g_tex2dVtBack{0};
// FRAME-SEQUENTIAL (2026-12-19): counts for the 10 s headset line (RunSession) -- eyes presented (PublishEyes), pairs published,
// right eyes without their left, pairs dropped for want of a slot (PublishFramePair), pairs the worker couldn't submit (SubmitHeld).
std::atomic<long long> g_fsqPresented[2] = {}, g_fsqPairs{0}, g_fsqBroken{0}, g_fsqSlotDrops{0}, g_fsqSkipped{0};
std::atomic<bool> g_fsqSeen{false}; // a frame-sequential eye was presented since the last 10 s line
std::atomic<bool> g_fsqBothSeen{false}; // (2026-12-20) ... of them a both-eyes-per-frame pair (Stereo method 3): named in that line
// FRAME-SEQUENTIAL (2026-12-19 review: no fallback when the right-eye textures are missing -- stereo stayed "on" with nothing reaching
// SteamVR): 1 = the right-eye textures could not be made on the game's device, 2 = not opened on the worker's. stereo.cpp takes it
// (TakeFrameSeqUnusable) and goes flat with an error line instead of a frozen headset image. (VULKAN HOST, verify round 2026-12-30,
// vr_runtime review F4: 3 = the Vulkan hand-off can't be used -- no slot device, the imports, the eye image, no slot format for the
// swapchain's -- each said by an error line first; stereo.cpp has its own text for it.)
std::atomic<int> g_fsqUnusable{0};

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

// LENS-HIDDEN CORNER (2026-12-30; user: "Use a corner the headset lens masks out ... let's try this first"): SteamVR's hidden-area mesh
// (k_eHiddenAreaMesh_Standard: triangles over the pixels the lens never shows, in the eye texture's UV, v = 0 at the top) of both eyes,
// rasterised once onto a kHiddenGrid x kHiddenGrid cell grid: a cell is hidden when its four corners and centre lie in a triangle of
// BOTH eyes' meshes (an AER frame is either eye's whole image at the same pixels). Read again when the eyes change.
std::mutex g_hiddenMutex;
std::vector<unsigned char> g_hiddenCells; // (under g_hiddenMutex) kHiddenGrid^2, row-major from the top-left
bool g_hiddenHave = false;
int g_hiddenVersion = 0;

void HiddenPoints(const ::vr::HiddenAreaMesh_t& mesh, std::vector<unsigned char>& pts, int g2)
{
    // pts: (2G+1)^2 sample points (cell corners and centres) at half-cell steps; 1 = inside a triangle
    const int n = g2 + 1;
    for (uint32_t t = 0; t < mesh.unTriangleCount; ++t)
    {
        const ::vr::HmdVector2_t* v = mesh.pVertexData + 3 * t;
        const float x0 = v[0].v[0], y0 = v[0].v[1], x1 = v[1].v[0], y1 = v[1].v[1], x2 = v[2].v[0], y2 = v[2].v[1];
        const float area = (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0);
        if (std::fabs(area) < 1e-12f)
            continue;
        const int ix0 = std::max(0, static_cast<int>(std::floor(std::min({x0, x1, x2}) * g2))), ix1 = std::min(g2, static_cast<int>(std::ceil(std::max({x0, x1, x2}) * g2)));
        const int iy0 = std::max(0, static_cast<int>(std::floor(std::min({y0, y1, y2}) * g2))), iy1 = std::min(g2, static_cast<int>(std::ceil(std::max({y0, y1, y2}) * g2)));
        for (int iy = iy0; iy <= iy1; ++iy)
            for (int ix = ix0; ix <= ix1; ++ix)
            {
                if (pts[iy * n + ix])
                    continue;
                const float px = static_cast<float>(ix) / g2, py = static_cast<float>(iy) / g2;
                const float w0 = ((x1 - px) * (y2 - py) - (x2 - px) * (y1 - py)) / area;
                const float w1 = ((x2 - px) * (y0 - py) - (x0 - px) * (y2 - py)) / area;
                const float w2 = 1.0f - w0 - w1;
                const float eps = -1e-5f;
                if (w0 >= eps && w1 >= eps && w2 >= eps)
                    pts[iy * n + ix] = 1;
            }
    }
}

void RefreshHidden(::vr::IVRSystem* system, bool eyesChanged)
{
    static bool tried = false;
    if (tried && !eyesChanged)
        return;
    tried = true;
    const int g2 = kHiddenGrid * 2, n = g2 + 1;
    std::vector<unsigned char> both(static_cast<size_t>(n) * n, 1);
    uint32_t tris[2] = {};
    for (int e = 0; e < 2; ++e)
    {
        const ::vr::HiddenAreaMesh_t mesh = system->GetHiddenAreaMesh(e == 0 ? ::vr::Eye_Left : ::vr::Eye_Right, ::vr::k_eHiddenAreaMesh_Standard);
        tris[e] = mesh.pVertexData ? mesh.unTriangleCount : 0;
        std::vector<unsigned char> pts(static_cast<size_t>(n) * n, 0);
        if (tris[e])
            HiddenPoints(mesh, pts, g2);
        for (size_t i = 0; i < pts.size(); ++i)
            both[i] = both[i] && pts[i];
    }
    std::vector<unsigned char> cells(static_cast<size_t>(kHiddenGrid) * kHiddenGrid, 0);
    int hidden = 0;
    for (int cy = 0; cy < kHiddenGrid; ++cy)
        for (int cx = 0; cx < kHiddenGrid; ++cx)
        {
            bool all = true;
            for (int dy = 0; dy <= 2 && all; ++dy)
                for (int dx = 0; dx <= 2 && all; ++dx)
                    all = both[(2 * cy + dy) * n + (2 * cx + dx)] != 0;
            cells[cy * kHiddenGrid + cx] = all ? 1 : 0;
            hidden += all ? 1 : 0;
        }
    {
        std::lock_guard<std::mutex> lock(g_hiddenMutex);
        g_hiddenCells.swap(cells);
        g_hiddenHave = tris[0] > 0 && tris[1] > 0;
        ++g_hiddenVersion;
    }
    BPVR_LOG("lens-hidden area: left eye %u triangles, right eye %u; hidden in both eyes %.1f%% of the eye's image (%d of %d cells)", tris[0], tris[1],
             100.0 * hidden / (kHiddenGrid * kHiddenGrid), hidden, kHiddenGrid * kHiddenGrid);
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
    RefreshHidden(system, changed); // (LENS-HIDDEN CORNER: once, and again when the eyes change)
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
    // FRAME SYNTHESIS (fs.h): the aux slots opened here (none while synthesis is off), and whether the worker holds the held
    // slot's aux at key 1 (then fs gets it as WorkerInput::aux).
    ID3D11Texture2D* auxTex[kSlots] = {};
    IDXGIKeyedMutex* auxKm[kSlots] = {};
    bool heldAux = false;
    // FRAME-SEQUENTIAL (2026-12-19): the right-eye textures opened here (none until a pair was published), and whether the worker holds
    // the held slot's at key 1 (then SubmitHeld submits it as the right eye).
    ID3D11Texture2D* tex2[kSlots] = {};
    IDXGIKeyedMutex* km2[kSlots] = {};
    bool heldPair = false;
};

// FRAME-SEQUENTIAL (above)
void ReleaseOwnPair(OwnSlots& own)
{
    for (int i = 0; i < kSlots; ++i)
    {
        SafeRelease(own.km2[i]);
        SafeRelease(own.tex2[i]);
    }
    own.heldPair = false;
}

void ReleaseOwnAux(OwnSlots& own)
{
    for (int i = 0; i < kSlots; ++i)
    {
        SafeRelease(own.auxKm[i]);
        SafeRelease(own.auxTex[i]);
    }
    own.heldAux = false;
}

void ReleaseOwnTextures(OwnSlots& own)
{
    for (int i = 0; i < kSlots; ++i)
    {
        SafeRelease(own.km[i]);
        SafeRelease(own.tex[i]);
    }
    ReleaseOwnAux(own); // (FRAME SYNTHESIS: the aux slots go with their colour slots)
    ReleaseOwnPair(own); // (FRAME-SEQUENTIAL: the right-eye textures too)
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
    // FRAME SYNTHESIS (fs.h, 2026-12-19): the shared-format test (once per worker device; it decides the aux slots' format).
    fs::WorkerShareTest(own.device);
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
    // FRAME SYNTHESIS (fs.h, 2026-12-19): the aux slots of this generation, opened the same way. A failure turns synthesis off
    // for the session; the colour slots stay.
    if (g_slots.aux[0])
    {
        dlss::Guard guard;
        for (int i = 0; i < kSlots; ++i)
        {
            HRESULT hr = g_slots.auxShared[i] ? own.device->OpenSharedResource(g_slots.auxShared[i], __uuidof(ID3D11Texture2D),
                                                                               reinterpret_cast<void**>(&own.auxTex[i]))
                                              : E_POINTER;
            if (SUCCEEDED(hr))
                hr = own.auxTex[i]->QueryInterface(__uuidof(IDXGIKeyedMutex), reinterpret_cast<void**>(&own.auxKm[i]));
            if (FAILED(hr))
            {
                BPVR_LOG("frame synthesis: aux slot %d could not be opened on the worker device: hr=0x%08lX -- synthesis off", i, hr);
                ReleaseOwnAux(own);
                fs::Disable("the depth textures could not be opened on the worker device");
                break;
            }
        }
        if (own.auxKm[kSlots - 1])
            BPVR_LOG("frame synthesis: aux slots opened on the worker device (%ux%u, format %d)", g_slots.auxDesc.Width, g_slots.auxDesc.Height,
                     g_slots.auxDesc.Format);
    }
    // FRAME-SEQUENTIAL (2026-12-19): the right-eye textures of this generation, opened the same way. A failure leaves them closed
    // (pair images are then not submitted); the colour slots stay.
    if (g_slots.shared2[0])
    {
        for (int i = 0; i < kSlots; ++i)
        {
            HRESULT hr = g_slots.shared2[i] ? own.device->OpenSharedResource(g_slots.shared2[i], __uuidof(ID3D11Texture2D),
                                                                             reinterpret_cast<void**>(&own.tex2[i]))
                                            : E_POINTER;
            if (SUCCEEDED(hr))
                hr = own.tex2[i]->QueryInterface(__uuidof(IDXGIKeyedMutex), reinterpret_cast<void**>(&own.km2[i]));
            if (FAILED(hr))
            {
                BPVR_LOG("frame-sequential: right-eye texture %d could not be opened on the worker device: hr=0x%08lX -- pairs not submitted", i, hr);
                ReleaseOwnPair(own);
                g_fsqUnusable.store(2, std::memory_order_relaxed); // (stereo.cpp goes flat: TakeFrameSeqUnusable)
                break;
            }
        }
        if (own.km2[kSlots - 1])
            BPVR_LOG("frame-sequential: right-eye textures opened on the worker device");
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
    // FRAME SYNTHESIS (fs.h, 2026-12-19): per slot, whether its aux sits at key 1 for its image (read with the slot's state; the
    // aux keys follow the colour keys -- recycled after the colour, taken after the colour, the previous one's handed back first).
    bool auxValid[kSlots] = {};
    bool pairValid[kSlots] = {}; // (FRAME-SEQUENTIAL, 2026-12-19: its right-eye texture sits at key 1 for its image -- the aux pattern)
    // (verify round, 2026-12-30, vr_runtime review P1 -- both hosts: the generation these indices belong to. The keyed-mutex calls below run
    // outside the lock, and the present thread's remake -- milliseconds under it: new textures, all Free, generation + 1 -- can land in that
    // gap; then index i names the NEW generation's slot, and writing its state (Held / Free / Published from the old textures' keys) would
    // lose a slot until the next remake, or publish one with seq 0. So each later section writes states only for this generation.)
    int gen = -1;
    {
        std::lock_guard<std::mutex> lock(g_slots.mutex);
        if (!SyncOwnSlotsLocked(own))
            return false;
        gen = own.generation;
        for (int i = 0; i < kSlots; ++i)
        {
            auxValid[i] = g_slots.stamp[i].fsAuxValid;
            pairValid[i] = g_slots.stamp[i].twoTextures;
        }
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
        if (ok && auxValid[i] && own.auxKm[i] && own.auxKm[i]->AcquireSync(1, 0) == S_OK) // (FRAME SYNTHESIS: its aux back to key 0)
            own.auxKm[i]->ReleaseSync(0);
        if (ok && pairValid[i] && own.km2[i] && own.km2[i]->AcquireSync(1, 0) == S_OK) // (FRAME-SEQUENTIAL: its right eye back to key 0)
            own.km2[i]->ReleaseSync(0);
        std::lock_guard<std::mutex> lock(g_slots.mutex);
        if (g_slots.generation != gen)
            continue; // (verify round, P1: remade meanwhile -- index i is the new generation's; the old textures go at the next sync)
        g_slots.state[i] = ok ? SlotState::Free : SlotState::Published;
        if (ok)
            ++g_slots.dropped;
    }
    if (newest >= 0 && own.km[newest]->AcquireSync(1, 0) == S_OK)
    {
        int previous = own.held;
        const bool previousHeldAux = own.heldAux; // (FRAME SYNTHESIS)
        own.heldAux = auxValid[newest] && own.auxKm[newest] && own.auxKm[newest]->AcquireSync(1, 0) == S_OK;
        if (previous >= 0 && previousHeldAux && own.auxKm[previous])
            own.auxKm[previous]->ReleaseSync(0);
        const bool previousHeldPair = own.heldPair; // (FRAME-SEQUENTIAL: as the aux)
        own.heldPair = pairValid[newest] && own.km2[newest] && own.km2[newest]->AcquireSync(1, 0) == S_OK;
        if (previous >= 0 && previousHeldPair && own.km2[previous])
            own.km2[previous]->ReleaseSync(0);
        if (previous >= 0)
            own.km[previous]->ReleaseSync(0);
        std::lock_guard<std::mutex> lock(g_slots.mutex);
        if (g_slots.generation != gen)
        {
            // (verify round, P1: remade meanwhile -- the keys just taken are the old generation's textures, which go with them at the next
            // sync, and the previous one's are handed back already; no state of the new generation is written, nothing is held this pass)
            own.held = -1;
            own.heldAux = own.heldPair = false;
            return false;
        }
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
        if (g_slots.generation == gen) // (verify round, P1: only for the generation it was taken from)
            g_slots.state[newest] = SlotState::Published; // try again next loop
    }
    return own.held >= 0;
}

// SCOPE VIEW IN THE VULKAN HOST (2026-12-30; user: "add both glass and scope"; analysis\vulkan\feature_port_plan.md phase 1). In GRB.exe
// scopeview::Draw runs at the DXGI Present on the back buffer, the eye's own pixels magnified inside the optic's window. GRB_vulkan.exe
// has no D3D11 back buffer -- but each AER pair reaches this worker as two D3D11 textures (the hand-off slots, render target + shader
// resource, held here at key 1) with the pair's stamp (each eye's camera; the right frame's optic in scope, the left frame's in
// fsScopeLeft). So the same Draw runs here, once per newly taken pair, on the worker's own device: the left texture with eye 0 and the
// left frame's optic, the right with eye 1 and the right's. Before the pair's first Submit (the compositor's copy follows on this
// device's context). No game reticle (its view is a GRB.exe D3D11 one: the dot / crosshair is drawn) and no scope render image (its
// capture is D3D11 too) -- both forced off in the copies.
void DrawScopeOnPairVk(OwnSlots& own)
{
    if (!settings::VulkanHost() || own.held < 0 || !own.heldPair || !own.device)
        return;
    // (SCOPE RENDER IN THE VULKAN HOST, vkscope.h, 2026-12-30: our window's newest image taken at key 1 first, for scoperender::ForStamp)
    vkscope::WorkerPoll(own.device);
    const FrameStamp& st = own.heldStamp;
    if (!st.valid || !st.stereo || !st.twoTextures)
        return;
    const bool left = st.fsHaveScopeLeft ? st.fsScopeLeft.type > 0 : st.scope.type > 0;
    if (!left && st.scope.type <= 0)
        return;
    ID3D11DeviceContext* ctx = nullptr;
    own.device->GetImmediateContext(&ctx);
    if (!ctx)
        return;
    FrameStamp eye[2] = {st, st};
    for (int e = 0; e < 2; ++e)
    {
        eye[e].eye = e;
        eye[e].sourceHalf = -1;
        eye[e].fullFrame = true;
        eye[e].bothEyes = false;
    }
    if (st.fsHaveScopeLeft)
        eye[0].scope = st.fsScopeLeft;
    for (int e = 0; e < 2; ++e)
    {
        eye[e].scope.reticleView = 0;
        // (2026-12-30: the scope render's image comes from our hidden window's swapchain now -- vkscope.h -- so the stamp's srLive stands
        // while the Vulkan scope render is on; scoperender::ForStamp answers from vkscope)
        eye[e].scope.srLive = eye[e].scope.srLive && settings::kVkScopeEngineTest;
    }
    ID3D11Texture2D* tex[2] = {own.tex[own.held], own.tex2[own.held]};
    for (int e = 0; e < 2; ++e)
        if (tex[e] && eye[e].scope.type > 0)
            scopeview::Draw(own.device, ctx, tex[e], eye[e]);
    ctx->Flush();
    ctx->Release();
    static bool logged = false;
    if (!logged)
    {
        logged = true;
        BPVR_LOG("scope view (Vulkan): drawn on the worker's pair (left %s, right %s)", eye[0].scope.type == 2 ? "magnified" : eye[0].scope.type == 1 ? "holographic" : "none",
                 eye[1].scope.type == 2 ? "magnified" : eye[1].scope.type == 1 ? "holographic" : "none");
    }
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

// (FRAME SYNTHESIS, fs.h 2026-12-19: image = a synthesized frame of the held image -- same size, layout, bounds and pose -- in its
// place; nullptr = the held image)
void SubmitHeld(::vr::IVRCompositor* compositor, OwnSlots& own, ID3D11Texture2D* image = nullptr)
{
    const FrameStamp& s = own.heldStamp;
    EyeInfo eyes[2];
    {
        std::lock_guard<std::mutex> lock(g_eyeMutex);
        memcpy(eyes, g_eyes, sizeof(eyes));
    }
    auto clamp01 = [](float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; };
    // FRAME-SEQUENTIAL (2026-12-19; user: "... we get two render targets, one for each eye, at the game's native 4k resolution"): a
    // pair of whole-frame eyes -- the left eye is the slot's texture, the right its second texture, each submitted on its own with
    // its own render pose and the whole texture (exact frusta: tanHalf 0 -> bounds 0..1 / 0..1). No synthesized image here.
    if (s.twoTextures)
    {
        if (!own.heldPair || own.held < 0 || !own.tex2[own.held] || image)
        {
            // (2026-12-19 review) right-eye textures not opened on this device for this generation (they aren't tried again until the
            // slots are remade): stereo.cpp goes flat (TakeFrameSeqUnusable) instead of a frozen headset image.
            if (!image && own.held >= 0 && !own.tex2[own.held])
                g_fsqUnusable.store(2, std::memory_order_relaxed);
            g_fsqSkipped.fetch_add(1, std::memory_order_relaxed);
            static int skippedLines = 0;
            if (skippedLines++ < 20)
                BPVR_LOG("frame-sequential: a pair not submitted (its right-eye texture isn't held on the worker device)");
            return;
        }
        for (int e = 0; e < 2; ++e)
        {
            float u0 = 0.0f, u1 = 1.0f, v0 = 0.0f, v1 = 1.0f;
            if (s.tanHalfH > 0.0f)
            {
                u0 = clamp01((eyes[e].tanLeft / s.tanHalfH + 1.0f) * 0.5f);
                u1 = clamp01((eyes[e].tanRight / s.tanHalfH + 1.0f) * 0.5f);
            }
            if (s.tanHalfV > 0.0f)
            {
                v0 = clamp01((1.0f - eyes[e].tanBottom / s.tanHalfV) * 0.5f);
                v1 = clamp01((1.0f - eyes[e].tanTop / s.tanHalfV) * 0.5f);
            }
            ::vr::VRTextureBounds_t bounds;
            bounds.uMin = u0;
            bounds.uMax = u1;
            bounds.vMin = v0;
            bounds.vMax = v1;
            ::vr::VRTextureWithPose_t tex{};
            tex.handle = e == 0 ? own.tex[own.held] : own.tex2[own.held];
            tex.eType = ::vr::TextureType_DirectX;
            tex.eColorSpace = ::vr::ColorSpace_Auto;
            memcpy(tex.mDeviceToAbsoluteTracking.m, s.eyeHead[e], sizeof(s.eyeHead[e]));
            const bool withPose = settings::kSubmitWithPose && s.valid;
            ::vr::EVRCompositorError err = compositor->Submit(e == 0 ? ::vr::Eye_Left : ::vr::Eye_Right, &tex, &bounds,
                                                              withPose ? ::vr::Submit_TextureWithPose : ::vr::Submit_Default);
            static int lastErr[2] = {-1, -1};
            if (err != lastErr[e])
            {
                BPVR_LOG("Submit(%s) = %d, bounds u %.3f-%.3f v %.3f-%.3f (own texture)", e == 0 ? "left" : "right", err, bounds.uMin, bounds.uMax,
                         bounds.vMin, bounds.vMax);
                lastErr[e] = err;
            }
        }
        return;
    }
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
        tex.handle = image ? image : own.tex[own.held];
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
        // (RESOLUTION FROM STEAMVR'S REQUEST, 2026-12-23: published at once -- the swap chain's creation may be waiting for it)
        CheckRecommendedSize(system);
    {
        // MOTION SMOOTHING CHECK (2026-12-14, user: Steam Link has motion smoothing disabled -- can it be forced on?). For
        // drivers in driver direct mode (wireless streaming) SteamVR only passes the motion smoothing state to the driver
        // (openvr.h VRCompositor_ReprojectionMotion_Enabled / _ForcedOn: "drivers to optionally respond to"); whether this
        // headset path supports it is the compositor's own answer.
        // (FRAME SYNTHESIS M0, 2026-12-19: + the registered device type -- "vrlink/..." is Steam Link, "oculus/..." Meta's Link; the tracking system name says "oculus" for both)
        char driver[128] = "?", model[128] = "?", regType[128] = "?";
        ::vr::ETrackedPropertyError pe = ::vr::TrackedProp_Success;
        system->GetStringTrackedDeviceProperty(::vr::k_unTrackedDeviceIndex_Hmd, ::vr::Prop_TrackingSystemName_String, driver, sizeof(driver), &pe);
        system->GetStringTrackedDeviceProperty(::vr::k_unTrackedDeviceIndex_Hmd, ::vr::Prop_ModelNumber_String, model, sizeof(model), &pe);
        system->GetStringTrackedDeviceProperty(::vr::k_unTrackedDeviceIndex_Hmd, ::vr::Prop_RegisteredDeviceType_String, regType, sizeof(regType), &pe);
        const bool throttling = system->GetBoolTrackedDeviceProperty(::vr::k_unTrackedDeviceIndex_Hmd, ::vr::Prop_Hmd_SupportsAppThrottling_Bool, &pe);
        const float hz = system->GetFloatTrackedDeviceProperty(::vr::k_unTrackedDeviceIndex_Hmd, ::vr::Prop_DisplayFrequency_Float, &pe);
        BPVR_LOG("SteamVR: headset driver \"%s\" (registered type \"%s\"), model \"%s\", %.0f Hz; motion smoothing supported %s, enabled %s; app throttling supported %s",
                 driver, regType, model, hz, compositor->IsMotionSmoothingSupported() ? "YES" : "no", compositor->IsMotionSmoothingEnabled() ? "yes" : "no",
                 throttling ? "yes" : "no");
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
    uint64_t synthesized = 0, unsubmitted = 0; // (FRAME SYNTHESIS / RESUBMIT HELD: the worker line's counts)
    // FRAME-SEQUENTIAL (2026-12-19): the 10 s headset line's worker counts -- pairs submitted new / again, image age per eye (ms)
    long long fsqNew = 0, fsqAgain = 0;
    double fsqAgeSum[2] = {}, fsqAgeMax[2] = {};
    long long fsqAgeN[2] = {};
    unsigned long long fsqNext = GetTickCount64() + 10000;
    int fsqLines = 0;
    // FRAME TIMINGS (FRAME SYNTHESIS M0, 2026-12-19; user: "So motion smoothing doesn't say disabled, it says not supported. So I would
    // first see if we can support motion smoothing for steamvr, and if not then go ahead and create frame synthesis"). SteamVR's own
    // per-frame timings, read every second (GetFrameTimings: the newest frames, oldest first; each frame counted once by its
    // index) and summed into a line every 30 s: what the compositor's frame looks like -- the app loop, Submit, when the poses
    // come, the compositor's GPU and idle time, the transfer to the headset, frames shown again.
    std::unique_ptr<::vr::Compositor_FrameTiming[]> timings(new ::vr::Compositor_FrameTiming[128]);
    uint32_t lastTimingIndex = 0;
    unsigned long long nextTimings = GetTickCount64() + 1000;
    struct TimingSum
    {
        uint32_t frames = 0;
        double intervalSum = 0.0, submitSum = 0.0, waitCalledSum = 0.0, posesReadySum = 0.0, gpuSum = 0.0, idleSum = 0.0, transferSum = 0.0;
        float submitMax = 0.0f, gpuMax = 0.0f, transferMax = 0.0f;
        uint32_t misPresented = 0, dropped = 0, shownAgain = 0;
    } timingSum;
    bool quit = false;
    while (g_wanted.load() && !quit)
    {
        ::vr::EVRCompositorError werr = compositor->WaitGetPoses(poses, ::vr::k_unMaxTrackedDeviceCount, nullptr, 0);
        const long long passStart = perf::Now(); // (FRAME SYNTHESIS: this pass's time)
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
        if (have && own.heldSeq != seqBefore)
            DrawScopeOnPairVk(own); // (VULKAN HOST, 2026-12-30: the scope view on the newly taken pair -- GRB.exe draws it at Present)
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
            // FRAME SYNTHESIS (fs.h, 2026-12-19; user: "So motion smoothing doesn't say disabled, it says not supported. So I would first
            // see if we can support motion smoothing for steamvr, and if not then go ahead and create frame synthesis") + RESUBMIT HELD
            // (settings::kResubmitHeld): on a pass without a new image, a synthesized frame when fs makes one, else the held image
            // again (ResubmitHeld on, as always) or nothing.
            fs::WorkerInput in;
            in.device = own.device;
            in.generation = own.generation;
            in.colour = own.tex[own.held];
            in.aux = own.heldAux ? own.auxTex[own.held] : nullptr;
            in.seq = own.heldSeq;
            in.stamp = &own.heldStamp;
            in.newImage = own.heldSeq != seqBefore;
            in.now = passStart;
            ID3D11Texture2D* synth = nullptr;
            if (own.heldStamp.twoTextures)
            {
                // FRAME-SEQUENTIAL (2026-12-19): two textures -- no frame synthesis on them in this build; the held pair again
                // (ResubmitHeld) or nothing. Each new pair's image age (its frame callback -> this Submit) per eye, for the 10 s line.
                if (in.newImage || settings::kResubmitHeld)
                {
                    const long long skippedBefore = g_fsqSkipped.load(std::memory_order_relaxed);
                    SubmitHeld(compositor, own);
                    if (g_fsqSkipped.load(std::memory_order_relaxed) == skippedBefore)
                    {
                        ++submitted;
                        if (in.newImage)
                        {
                            ++fsqNew;
                            const long long nowTicks = perf::Now();
                            for (int e = 0; e < 2; ++e)
                                if (own.heldStamp.fsEyePosTime[e])
                                {
                                    const double age = perf::ToMs(nowTicks - own.heldStamp.fsEyePosTime[e]);
                                    fsqAgeSum[e] += age;
                                    fsqAgeMax[e] = std::max(fsqAgeMax[e], age);
                                    ++fsqAgeN[e];
                                }
                        }
                        else
                            ++fsqAgain;
                    }
                }
                else
                    ++unsubmitted;
            }
            else if (fs::WorkerPass(in, &synth) == fs::Submit::Output && synth)
            {
                SubmitHeld(compositor, own, synth);
                fs::AfterSubmit();
                ++submitted;
                ++synthesized;
            }
            else if (in.newImage || settings::kResubmitHeld)
            {
                SubmitHeld(compositor, own);
                ++submitted;
            }
            else
                ++unsubmitted;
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
        if (now >= nextTimings)
        {
            // FRAME TIMINGS (above): the frames since the last read, into the 30 s sums.
            nextTimings = now + 1000;
            timings[0] = {};
            timings[0].m_nSize = sizeof(::vr::Compositor_FrameTiming);
            const uint32_t n = compositor->GetFrameTimings(timings.get(), 128);
            // (2026-12-19 review: the newest two frames are still being filled -- the one being composited and the one before,
            // whose presents can still grow -- so only frames at least two older are summed, each once)
            const uint32_t newest = n > 0 ? timings[std::min<uint32_t>(n, 128) - 1].m_nFrameIndex : 0;
            const uint32_t settled = newest > 2 ? newest - 2 : 0;
            for (uint32_t k = 0; k < n && k < 128; ++k)
            {
                const ::vr::Compositor_FrameTiming& t = timings[k];
                if (t.m_nFrameIndex > settled || (lastTimingIndex != 0 && t.m_nFrameIndex <= lastTimingIndex))
                    continue;
                TimingSum& s = timingSum;
                ++s.frames;
                s.intervalSum += t.m_flClientFrameIntervalMs;
                s.submitSum += t.m_flSubmitFrameMs;
                s.submitMax = std::max(s.submitMax, t.m_flSubmitFrameMs);
                s.waitCalledSum += t.m_flWaitGetPosesCalledMs;
                s.posesReadySum += t.m_flNewPosesReadyMs;
                s.gpuSum += t.m_flCompositorRenderGpuMs;
                s.gpuMax = std::max(s.gpuMax, t.m_flCompositorRenderGpuMs);
                s.idleSum += t.m_flCompositorIdleCpuMs;
                s.transferSum += t.m_flTransferLatencyMs;
                s.transferMax = std::max(s.transferMax, t.m_flTransferLatencyMs);
                s.misPresented += t.m_nNumMisPresented;
                s.dropped += t.m_nNumDroppedFrames;
                s.shownAgain += t.m_nNumFramePresents > 1 ? 1u : 0u;
            }
            if (settled > lastTimingIndex)
                lastTimingIndex = settled;
        }
        if (now >= nextEyes)
        {
            nextEyes = now + 2000;
            RefreshEyes(system);
            CheckRecommendedSize(system); // (RESOLUTION FROM STEAMVR'S REQUEST: the slider moved -> "restart to apply")
        }
        // FRAME-SEQUENTIAL (2026-12-19; user: "... two render targets, one for each eye ..."): every 10 s while frame-sequential eyes
        // were presented -- the eyes presented a second, the pairs published (broken, dropped), the pairs submitted, and how old each
        // eye's image was at its Submit (its frame callback -> Submit; both QPC). Event for 300 lines a session, then Detail.
        if (now >= fsqNext)
        {
            const double secs = 10.0 + static_cast<double>(now - fsqNext) / 1000.0;
            fsqNext = now + 10000;
            if (g_fsqSeen.exchange(false))
            {
                const long long l = g_fsqPresented[0].exchange(0), r = g_fsqPresented[1].exchange(0);
                const long long pairs = g_fsqPairs.exchange(0), broken = g_fsqBroken.exchange(0), drops = g_fsqSlotDrops.exchange(0);
                const long long skipped = g_fsqSkipped.exchange(0);
                // (2026-12-20, both eyes per frame: left = right = pairs = the game's fps; "without their left" counts frames whose
                // right eye from our second output wasn't usable)
                BPVR_LOG_AT(fsqLines++ < 300 ? LogLevel::Event : LogLevel::Detail,
                            "frame-sequential%s (10 s, headset): eyes presented %.1f/s (left %.1f, right %.1f), pairs published %lld (%lld right eyes "
                            "without their left, %lld slot drops), submitted %lld new + %lld again (%lld not submitted: no right-eye texture), image "
                            "age at submit (frame callback -> Submit) left %.1f ms avg / %.1f max, right %.1f / %.1f",
                            g_fsqBothSeen.exchange(false) ? ", both eyes per frame" : "", (l + r) / secs, l / secs, r / secs, pairs, broken, drops,
                            fsqNew, fsqAgain, skipped,
                            fsqAgeN[0] ? fsqAgeSum[0] / fsqAgeN[0] : 0.0, fsqAgeMax[0], fsqAgeN[1] ? fsqAgeSum[1] / fsqAgeN[1] : 0.0, fsqAgeMax[1]);
            }
            else
            {
                for (auto& c : g_fsqPresented)
                    c.store(0);
                g_fsqPairs.store(0);
                g_fsqBroken.store(0);
                g_fsqSlotDrops.store(0);
                g_fsqSkipped.store(0);
            }
            fsqNew = fsqAgain = 0;
            fsqAgeSum[0] = fsqAgeSum[1] = fsqAgeMax[0] = fsqAgeMax[1] = 0.0;
            fsqAgeN[0] = fsqAgeN[1] = 0;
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
                    // FRAME TIMINGS (above): the 30 s sums, then started over.
                    const TimingSum& s = timingSum;
                    if (s.frames > 0)
                    {
                        const double f = static_cast<double>(s.frames);
                        BPVR_LOG("SteamVR frame timings (30 s, %s, %u frames): app loop %.1f ms avg; Submit %.2f ms avg / %.2f max; WaitGetPoses called %.1f ms "
                                 "and new poses ready %.1f ms after the vsync (avg); compositor GPU %.2f ms avg / %.2f max, idle CPU %.2f ms avg; transfer "
                                 "latency %.1f ms avg / %.1f max; mis-presented %u, dropped %u, frames shown more than once %u; resubmit every headset frame %s",
                                 !own.heldStamp.stereo ? "flat" : own.heldStamp.twoTextures ? "frame-sequential" : own.heldStamp.eye >= 0 ? "AER" : "two-view",
                                 s.frames, s.intervalSum / f, s.submitSum / f,
                                 s.submitMax, s.waitCalledSum / f, s.posesReadySum / f, s.gpuSum / f, s.gpuMax, s.idleSum / f, s.transferSum / f,
                                 s.transferMax, s.misPresented, s.dropped, s.shownAgain, settings::kResubmitHeld ? "on" : "off");
                    }
                    timingSum = TimingSum{};
                }
            }
            BPVR_DETAIL("worker: %llu loops, %llu submits (%llu synthesized, %llu passes without a submit), %lld frames dropped so far",
                        static_cast<unsigned long long>(sequence), static_cast<unsigned long long>(submitted),
                        static_cast<unsigned long long>(synthesized), static_cast<unsigned long long>(unsubmitted), dropped);
        }
    }

    // Hand every slot back and disconnect.
    {
        std::lock_guard<std::mutex> lock(g_slots.mutex);
        if (own.held >= 0 && own.km[own.held])
        {
            if (own.heldAux && own.auxKm[own.held]) // (FRAME SYNTHESIS: its aux back to key 0 first)
                own.auxKm[own.held]->ReleaseSync(0);
            own.heldAux = false;
            if (own.heldPair && own.km2[own.held]) // (FRAME-SEQUENTIAL: its right eye back to key 0 too)
                own.km2[own.held]->ReleaseSync(0);
            own.heldPair = false;
            own.km[own.held]->ReleaseSync(0);
            // (verify round, 2026-12-30, P1's twin at the disconnect: own.held indexes the generation the worker last synced -- after a
            // remake since, that index is the new generation's slot, perhaps Published at key 1, and setting it Free would let the next
            // claim fail on its key every frame. Only the worker's own generation's state is written.)
            if (own.generation == g_slots.generation)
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
    fs::WorkerShutdown(); // (FRAME SYNTHESIS: its worker-device objects released, the connection's state reset)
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

// RESOLUTION FROM STEAMVR'S REQUEST (2026-12-23, vr_runtime.h). VR is otherwise wanted from the first Present (stereo.cpp), which
// comes after the swap chain is made; the swap chain needs SteamVR's per-eye size first, so its creation wants the connection.
void WantForResolution()
{
    if (!g_wanted.exchange(true))
        BPVR_LOG("VR wanted early: SteamVR's per-eye size is needed to size the swap chain");
}

bool RecommendedEyeSize(uint32_t* w, uint32_t* h)
{
    const uint32_t rw = g_recW.load(), rh = g_recH.load();
    if (!rw || !rh)
        return false;
    *w = rw;
    *h = rh;
    return true;
}

void SetSizedEyeSize(uint32_t w, uint32_t h)
{
    g_sizedW.store(w);
    g_sizedH.store(h);
    g_sizedSet.store(true);
}

void ClearSizedEyeSize()
{
    g_sizedSet.store(false);
}

// ONE POSE SAMPLE PER GAME FRAME (2026-12-30; user, from a Tarkov VR mod: the headset read first each frame, "head/hands all get placed
// at the same time ... Aiming and leaning feels smoother than ever"). The game thread's frame runs the pose solve (hand IK, the head
// bone), then its frame callback (stereo.cpp HookSlot10: the eyes / camera), and each read "the newest sample" at its own moment -- the
// headset polls at its own rate, so one game frame could place the camera and the hands from different samples. A game frame = from
// the end of one frame callback to the end of the next (FramePoseCallback). On the game thread, with settings::kPoseOneSample on, the
// first read of a frame takes the newest head + hands sample and every later read of that frame gets the same one; other threads (the
// SteamVR worker, the VR HUD) read live. Measured either way: the frames whose game-thread reads saw more than one sample (10 s line).
std::atomic<DWORD> g_gameThread{0};
std::atomic<uint64_t> g_poseEpoch{1};
uint64_t g_snapEpoch = 0; // (under g_headMutex)
HeadSample g_snapHead, g_snapHands[2];
struct PoseFrameStats
{
    uint64_t epoch = 0, firstSeq = 0;
    int distinct = 0;
    bool inCallback = false;
    long long frames = 0, mixed = 0, distinctSum = 0, reads = 0, readsBefore = 0, readsInCallback = 0, otherThreadReads = 0, maxDistinct = 0;
    uint64_t lastSeq = 0;
    unsigned long long nextLog = 0;
} g_pfs; // (under g_headMutex)
std::atomic<bool> g_inFrameCallback{false};

// Under g_headMutex: what a read gets -- the frame's snapshot on the game thread with the setting on, else the live sample.
void ReadPoses(HeadSample* head, HeadSample hands[2])
{
    const bool game = GetCurrentThreadId() == g_gameThread.load(std::memory_order_relaxed);
    if (!game)
    {
        ++g_pfs.otherThreadReads;
        if (head)
            *head = g_head;
        if (hands)
        {
            hands[0] = g_hands[0];
            hands[1] = g_hands[1];
        }
        return;
    }
    const uint64_t ep = g_poseEpoch.load(std::memory_order_relaxed);
    // (the measurement, on the LIVE sample: what each game-thread read would get without the snapshot)
    PoseFrameStats& s = g_pfs;
    if (s.epoch != ep)
    {
        if (s.epoch)
        {
            ++s.frames;
            s.distinctSum += s.distinct;
            if (s.distinct > 1)
                ++s.mixed;
            if (s.distinct > s.maxDistinct)
                s.maxDistinct = s.distinct;
        }
        s.epoch = ep;
        s.distinct = 1;
        s.lastSeq = g_head.sequence;
    }
    else if (g_head.sequence != s.lastSeq)
    {
        ++s.distinct;
        s.lastSeq = g_head.sequence;
    }
    ++s.reads;
    ++(g_inFrameCallback.load(std::memory_order_relaxed) ? s.readsInCallback : s.readsBefore);
    const unsigned long long now = GetTickCount64();
    if (!s.nextLog)
        s.nextLog = now + 10000;
    else if (now >= s.nextLog)
    {
        s.nextLog = now + 10000;
        static int lines = 0;
        if (s.frames > 0 && lines++ < 200)
            BPVR_LOG("poses per game frame (10 s, %s): %lld frames; reads on the game thread %lld (%lld before the frame callback, %lld in it), "
                     "other threads %lld; frames whose reads saw more than one headset sample %lld (%.0f%%), samples a frame %.2f avg / %lld max",
                     settings::kPoseOneSample ? "one sample per frame ON -- the counts are what the live reads would have seen" : "live reads",
                     s.frames, s.reads, s.readsBefore, s.readsInCallback, s.otherThreadReads, s.mixed, 100.0 * s.mixed / s.frames,
                     static_cast<double>(s.distinctSum) / s.frames, s.maxDistinct);
        s.frames = s.mixed = s.distinctSum = s.reads = s.readsBefore = s.readsInCallback = s.otherThreadReads = s.maxDistinct = 0;
    }
    if (settings::kPoseOneSample)
    {
        if (g_snapEpoch != ep)
        {
            g_snapEpoch = ep;
            g_snapHead = g_head;
            g_snapHands[0] = g_hands[0];
            g_snapHands[1] = g_hands[1];
        }
        if (head)
            *head = g_snapHead;
        if (hands)
        {
            hands[0] = g_snapHands[0];
            hands[1] = g_snapHands[1];
        }
        return;
    }
    if (head)
        *head = g_head;
    if (hands)
    {
        hands[0] = g_hands[0];
        hands[1] = g_hands[1];
    }
}

void FramePoseCallback(bool begin)
{
    if (begin)
    {
        g_gameThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
        g_inFrameCallback.store(true, std::memory_order_relaxed);
        return;
    }
    g_inFrameCallback.store(false, std::memory_order_relaxed);
    g_poseEpoch.fetch_add(1, std::memory_order_relaxed); // (the next game frame's reads start here)
}

bool LatestHead(HeadSample* out)
{
    std::lock_guard<std::mutex> lock(g_headMutex);
    ReadPoses(out, nullptr);
    return out->valid;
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
    ReadPoses(nullptr, out);
    return out[0].valid || out[1].valid;
}

bool LatestHeadAndHands(HeadSample* head, HeadSample hands[2])
{
    std::lock_guard<std::mutex> lock(g_headMutex);
    ReadPoses(head, hands);
    return head->valid && (hands[0].valid || hands[1].valid);
}

bool HiddenBothCells(std::vector<unsigned char>* cells, int* version)
{
    std::lock_guard<std::mutex> lock(g_hiddenMutex);
    if (!g_hiddenHave)
        return false;
    if (version && *version == g_hiddenVersion)
        return true; // (unchanged: the caller's copy stands)
    *cells = g_hiddenCells;
    if (version)
        *version = g_hiddenVersion;
    return true;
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

namespace {
// (FRAME-SEQUENTIAL, 2026-12-19: PublishFrame's claim -- the slots made / remade when needed, a free one taken -- as a function of
// its own, for PublishFramePair too; PublishFrame's behaviour is unchanged through it.) Under g_slots.mutex. wantPair: the right-eye
// textures are wanted with the slots -- made in a remake once wanted, and kept through later remakes. The slot taken is Writing;
// -1 = none (dropped, failed, or a pair publish without right-eye textures).
int ClaimSlotLocked(ID3D11Device* device, const D3D11_TEXTURE2D_DESC& desc, bool wantAux, const D3D11_TEXTURE2D_DESC& auxWant, bool wantPair)
{
    int slot = -1;
    {
        bool remake = g_slots.forceRemake || !g_slots.tex[0] || g_slots.device != device || g_slots.desc.Width != desc.Width ||
                      g_slots.desc.Height != desc.Height || g_slots.desc.Format != desc.Format ||
                      (wantAux && !g_slots.auxFailed &&
                       (!g_slots.aux[0] || g_slots.auxDesc.Width != auxWant.Width || g_slots.auxDesc.Height != auxWant.Height ||
                        g_slots.auxDesc.Format != auxWant.Format)) ||
                      (wantPair && !g_slots.tex2[0] && !g_slots.pairFailed); // (FRAME-SEQUENTIAL: the right-eye textures wanted)
        if (remake)
        {
            const bool makePair = wantPair || g_slots.tex2[0] != nullptr; // (FRAME-SEQUENTIAL)
            for (int i = 0; i < kSlots; ++i)
            {
                SafeRelease(g_slots.km2[i]); // (FRAME-SEQUENTIAL: the right-eye textures with them)
                SafeRelease(g_slots.tex2[i]);
                g_slots.shared2[i] = nullptr;
                SafeRelease(g_slots.km[i]);
                SafeRelease(g_slots.tex[i]);
                g_slots.shared[i] = nullptr;
                g_slots.state[i] = SlotState::Free;
                g_slots.seq[i] = 0;
                SafeRelease(g_slots.auxKm[i]); // (FRAME SYNTHESIS: the aux slots with them)
                SafeRelease(g_slots.aux[i]);
                g_slots.auxShared[i] = nullptr;
            }
            g_slots.auxFailed = false;
            g_slots.pairFailed = false;
            g_slots.forceRemake = false; // (VULKAN HOST: a retired slot's remake done)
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
                return -1;
            }
            // (TWO IMAGES) (VULKAN HOST, 2026-12-30: not there -- these are the mod's slot device's textures, and the game has no D3D11
            // texture for stereo.cpp's O2 / O3 searches to find: Texture2DVtable stays 0 there, so they never scan)
            if (!game::IsVulkanHost())
                g_tex2dVtMade.store(*reinterpret_cast<const uintptr_t*>(g_slots.tex[0]), std::memory_order_relaxed);
            // FRAME-SEQUENTIAL (2026-12-19): the right-eye textures, in this same remake (this generation), exactly like the colour
            // slots. A failure leaves them out until the slots are remade (pairs then aren't published); the colour slots stay.
            if (makePair)
            {
                bool pairOk = true;
                for (int i = 0; i < kSlots && pairOk; ++i)
                {
                    pairOk = SUCCEEDED(device->CreateTexture2D(&d, nullptr, &g_slots.tex2[i])) &&
                             SUCCEEDED(g_slots.tex2[i]->QueryInterface(__uuidof(IDXGIKeyedMutex), reinterpret_cast<void**>(&g_slots.km2[i])));
                    IDXGIResource* res = nullptr;
                    if (pairOk && SUCCEEDED(g_slots.tex2[i]->QueryInterface(__uuidof(IDXGIResource), reinterpret_cast<void**>(&res))))
                    {
                        pairOk = SUCCEEDED(res->GetSharedHandle(&g_slots.shared2[i]));
                        res->Release();
                    }
                    else
                        pairOk = false;
                }
                if (pairOk)
                    BPVR_LOG("hand-off slots made: %ux%u format %d + right-eye textures (frame-sequential: two textures a pair)", desc.Width, desc.Height,
                             desc.Format);
                else
                {
                    for (int i = 0; i < kSlots; ++i)
                    {
                        SafeRelease(g_slots.km2[i]);
                        SafeRelease(g_slots.tex2[i]);
                        g_slots.shared2[i] = nullptr;
                    }
                    g_slots.pairFailed = true;
                    g_fsqUnusable.store(1, std::memory_order_relaxed); // (stereo.cpp goes flat: TakeFrameSeqUnusable)
                    BPVR_ERROR("hand-off slots: the right-eye textures could not be made (%ux%u format %d): frame-sequential pairs not published",
                               desc.Width, desc.Height, desc.Format);
                }
            }
            // FRAME SYNTHESIS (fs.h, 2026-12-19): the aux slots, in this same remake (this generation), keyed and shared like the
            // colour slots. A failure turns synthesis off for the session; the colour slots stay.
            if (wantAux)
            {
                dlss::Guard guard;
                bool auxOk = true;
                for (int i = 0; i < kSlots && auxOk; ++i)
                {
                    auxOk = SUCCEEDED(device->CreateTexture2D(&auxWant, nullptr, &g_slots.aux[i])) &&
                            SUCCEEDED(g_slots.aux[i]->QueryInterface(__uuidof(IDXGIKeyedMutex), reinterpret_cast<void**>(&g_slots.auxKm[i])));
                    IDXGIResource* res = nullptr;
                    if (auxOk && SUCCEEDED(g_slots.aux[i]->QueryInterface(__uuidof(IDXGIResource), reinterpret_cast<void**>(&res))))
                    {
                        auxOk = SUCCEEDED(res->GetSharedHandle(&g_slots.auxShared[i]));
                        res->Release();
                    }
                    else
                        auxOk = false;
                }
                BPVR_LOG("frame synthesis: aux slots %s: %ux%u format %d (half-res depth, keyed mutex)", auxOk ? "made" : "FAILED", auxWant.Width,
                         auxWant.Height, auxWant.Format);
                if (auxOk)
                    g_slots.auxDesc = auxWant;
                else
                {
                    for (int i = 0; i < kSlots; ++i)
                    {
                        SafeRelease(g_slots.auxKm[i]);
                        SafeRelease(g_slots.aux[i]);
                        g_slots.auxShared[i] = nullptr;
                    }
                    g_slots.auxFailed = true;
                    fs::Disable("the depth textures could not be made");
                }
            }
        }
        if (wantPair && !g_slots.tex2[0])
            return -1; // (FRAME-SEQUENTIAL: no right-eye textures -- they failed)
        for (int i = 0; i < kSlots && slot < 0; ++i)
            if (g_slots.state[i] == SlotState::Free)
                slot = i;
        if (slot < 0)
        {
            ++g_slots.dropped;
            return -1;
        }
        g_slots.state[slot] = SlotState::Writing;
    }
    return slot;
}
} // namespace

void PublishFrame(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* backBuffer, const FrameStamp& stamp)
{
    if (!g_connected.load() || !device || !context || !backBuffer)
        return;
    D3D11_TEXTURE2D_DESC desc;
    backBuffer->GetDesc(&desc);
    g_tex2dVtBack.store(*reinterpret_cast<const uintptr_t*>(backBuffer), std::memory_order_relaxed); // (TWO IMAGES: Texture2DVtable)
    // FRAME SYNTHESIS (fs.h, 2026-12-19): the aux slots this back buffer wants (none while synthesis is off or its format is
    // undecided). Wanted and missing / different: the slots are remade with them (turning it on mid-session remakes them once).
    D3D11_TEXTURE2D_DESC auxWant{};
    const bool wantAux = fs::AuxDesc(desc.Width, desc.Height, &auxWant);
    int slot = -1;
    {
        std::lock_guard<std::mutex> lock(g_slots.mutex);
        slot = ClaimSlotLocked(device, desc, wantAux, auxWant, false); // (FRAME-SEQUENTIAL, 2026-12-19: the claim as it was, factored)
    }
    if (slot < 0)
        return;
    bool ok = g_slots.km[slot]->AcquireSync(0, 0) == S_OK;
    bool auxOk = false; // (FRAME SYNTHESIS: this slot's aux holds this image's depth, released to key 1)
    if (ok)
    {
        context->CopyResource(g_slots.tex[slot], backBuffer);
        // FRAME SYNTHESIS (fs.h, 2026-12-19): the depth capture into this slot's aux, only inside the colour's key-0 window (the
        // slot is Writing: the worker can't hold it, so an aux left at key 1 -- no hand-back -- is taken at key 1 too).
        if (g_slots.aux[slot] && g_slots.auxKm[slot])
        {
            dlss::Guard guard;
            if (ID3D11Texture2D* cap = fs::CaptureForPublish(device, desc.Width, desc.Height))
            {
                D3D11_TEXTURE2D_DESC cd{};
                cap->GetDesc(&cd);
                IDXGIKeyedMutex* akm = g_slots.auxKm[slot];
                if (cd.Width == g_slots.auxDesc.Width && cd.Height == g_slots.auxDesc.Height && cd.Format == g_slots.auxDesc.Format &&
                    (akm->AcquireSync(0, 0) == S_OK || akm->AcquireSync(1, 0) == S_OK))
                {
                    context->CopyResource(g_slots.aux[slot], cap);
                    auxOk = akm->ReleaseSync(1) == S_OK;
                }
            }
        }
        ok = g_slots.km[slot]->ReleaseSync(1) == S_OK;
    }
    std::lock_guard<std::mutex> lock(g_slots.mutex);
    if (ok)
    {
        g_slots.state[slot] = SlotState::Published;
        g_slots.seq[slot] = g_slots.nextSeq++;
        g_slots.stamp[slot] = stamp;
        g_slots.stamp[slot].fsAuxValid = auxOk;
    }
    else
        g_slots.state[slot] = SlotState::Free;
}

void PublishFramePair(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* left, ID3D11Texture2D* right,
                      const FrameStamp& stamp)
{
    // FRAME-SEQUENTIAL (2026-12-19; user: "Build it so the split screen call path is completely disabled and we get two render targets,
    // one for each eye, at the game's native 4k resolution"): both eyes of a pair into one hand-off slot, each into its own keyed
    // texture (the slot's colour = left, its right-eye texture = right), published together with the pair's stamp. Never waits.
    if (!g_connected.load() || !device || !context || !left || !right)
        return;
    D3D11_TEXTURE2D_DESC desc;
    left->GetDesc(&desc);
    const D3D11_TEXTURE2D_DESC noAux{};
    int slot = -1;
    {
        std::lock_guard<std::mutex> lock(g_slots.mutex);
        slot = ClaimSlotLocked(device, desc, false, noAux, true);
        if (g_slots.pairFailed) // (2026-12-19 review: not made for these slots -- stereo.cpp goes flat, TakeFrameSeqUnusable)
            g_fsqUnusable.store(1, std::memory_order_relaxed);
    }
    if (slot < 0)
    {
        g_fsqSlotDrops.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    bool ok = g_slots.km[slot]->AcquireSync(0, 0) == S_OK;
    // (the slot is Writing: the worker can't hold it, so a right-eye texture left at key 1 -- a recycle that couldn't hand it back --
    // is taken at key 1 too, as the aux is)
    IDXGIKeyedMutex* km2 = g_slots.km2[slot];
    bool ok2 = ok && km2 && (km2->AcquireSync(0, 0) == S_OK || km2->AcquireSync(1, 0) == S_OK);
    if (ok && !ok2)
    {
        g_slots.km[slot]->ReleaseSync(0);
        ok = false;
    }
    if (ok)
    {
        context->CopyResource(g_slots.tex[slot], left);
        context->CopyResource(g_slots.tex2[slot], right);
        ok2 = km2->ReleaseSync(1) == S_OK;
        ok = g_slots.km[slot]->ReleaseSync(1) == S_OK && ok2;
    }
    std::lock_guard<std::mutex> lock(g_slots.mutex);
    if (ok)
    {
        g_slots.state[slot] = SlotState::Published;
        g_slots.seq[slot] = g_slots.nextSeq++;
        g_slots.stamp[slot] = stamp;
        g_slots.stamp[slot].twoTextures = true;
        g_slots.stamp[slot].fsAuxValid = false;
        g_fsqPairs.fetch_add(1, std::memory_order_relaxed);
    }
    else
    {
        g_slots.state[slot] = SlotState::Free;
        ++g_slots.dropped;
        g_fsqSlotDrops.fetch_add(1, std::memory_order_relaxed);
    }
}

// ALTERNATING EYE pairs (Present thread). SteamVR on Steam Link applies eye 0's submitted pose to BOTH eyes and
// ignores eye 1's (MOHW, live 2026-09-25), so the two eyes must reach it as one pair rendered from one head pose.
// (2026-12-20, frame-sequential merged to master; user: "I would like to remove the two view AER and the two image (experimental),
// and merge in the sequential frame rendering to master": two-view AER's half-texture pairing -- PairBuffer, each frame's eye half
// collected into a side-by-side pair texture -- removed with it. Frame-sequential pairs whole-frame eyes in EyeImages below.)
namespace {

// FRAME SYNTHESIS (fs.h, 2026-12-19): the pair's left eye kept with the right frame's stamp (its camera, times, optic). (FRAME-
// SEQUENTIAL, 2026-12-19: a function of its own, for both pairings; the AER path's merge unchanged.)
void MergeLeft(FrameStamp& merged, const FrameStamp& l)
{
    merged.camValid[0] = l.camValid[0];
    memcpy(merged.camPos[0], l.camPos[0], sizeof(merged.camPos[0]));
    memcpy(merged.camAxes[0], l.camAxes[0], sizeof(merged.camAxes[0]));
    memcpy(merged.camTan[0], l.camTan[0], sizeof(merged.camTan[0]));
    memcpy(merged.fsCentre[0], l.fsCentre[0], sizeof(merged.fsCentre[0]));
    merged.fsEyeRotTime[0] = l.fsEyeRotTime[0];
    merged.fsEyePosTime[0] = l.fsEyePosTime[0];
    merged.fsFlags |= l.fsFlags;
    merged.fsScopeLeft = l.scope;
    merged.fsHaveScopeLeft = true;
}

// (VULKAN HOST, 2026-12-30: the frame-sequential pairing bookkeeping -- which eye each eye texture holds, from which pair, with which
// stamp -- as a struct of its own, shared by PublishEyes and its Vulkan twin PublishEyesVk; PublishEyes' behaviour is unchanged.)
struct EyePairState
{
    bool have[2] = {};
    // (2026-12-19 review: a right eye without its left showed the right eye on the TV for that frame) the left eye's texture holds a left
    // eye -- the latest, from this pair or an earlier one -- for the window's copy; only a remake clears it (have[0] is the pairing's).
    bool tvLeft = false;
    uint64_t pair[2] = {};
    FrameStamp st[2];
    // eye e of this stamp now sits whole in its eye texture
    void Wrote(int e, const FrameStamp& stamp)
    {
        have[e] = true;
        pair[e] = stamp.pairId;
        st[e] = stamp;
        if (e == 0)
            tvLeft = true;
    }
    // A right eye's stamp: whether it completes a pair with the held left eye (the same pairId), and that pair's stamp -- the right
    // frame's with the left frame's merged in (MergeLeft), two textures, each eye with its own render pose.
    bool PairFor(const FrameStamp& right, FrameStamp* merged) const
    {
        if (!have[0] || pair[0] != right.pairId)
            return false;
        *merged = right;
        MergeLeft(*merged, st[0]);
        merged->twoTextures = true;
        memcpy(merged->eyeHead[0], st[0].head, sizeof(merged->eyeHead[0]));
        memcpy(merged->eyeHead[1], right.head, sizeof(merged->eyeHead[1]));
        return true;
    }
    void Reset()
    {
        have[0] = have[1] = false;
        tvLeft = false;
    }
};

// (VULKAN HOST: shared) A frame-sequential eye presented -- the 10 s headset line's counts.
void CountEyePresented(int e)
{
    g_fsqPresented[e].fetch_add(1, std::memory_order_relaxed);
    g_fsqSeen.store(true, std::memory_order_relaxed);
}

// (VULKAN HOST: shared) (2026-12-20, merged to master: an eye-of-a-pair stamp in a half -- two-view AER's -- is no longer made,
// stereo.cpp; one that still came would not be a whole frame: not shown, logged once)
void NoteHalfEyeStamp()
{
    static bool logged = false;
    if (!logged)
    {
        logged = true;
        BPVR_LOG("hand-off: a one-eye stamp without a full frame (two-view AER, removed) -- not shown");
    }
}

// FRAME-SEQUENTIAL (2026-12-19; user: "Build it so the split screen call path is completely disabled and we get two render targets,
// one for each eye, at the game's native 4k resolution"): the two per-eye render targets -- each frame's back buffer (that eye,
// whole) copied into its eye's texture at Present; the latest of each kept, a matched pair published as two textures.
struct EyeImages
{
    ID3D11Device* device = nullptr;
    ID3D11Texture2D* tex[2] = {};
    D3D11_TEXTURE2D_DESC desc{};
    EyePairState pairs; // (have / tvLeft / pair / st -- VULKAN HOST, 2026-12-30: a struct of their own, shared with PublishEyesVk)
    // FRAME-SEQUENTIAL, BOTH EYES PER FRAME (2026-12-20): BeginBothEyes put this Present's left eye into tex[0] (PublishEyes takes it)
    bool bothLeft = false;
};
EyeImages g_eyes2;

// (2026-12-20: a function of its own, for both frame-sequential methods; the one-eye path's behaviour unchanged) The two eye textures
// at the back buffer's desc (SRV only, as the pair texture), remade on a device / size / format change. False = none.
bool EnsureEyeImages(ID3D11Device* device, const D3D11_TEXTURE2D_DESC& desc)
{
    EyeImages& ei = g_eyes2;
    if (ei.tex[0] && ei.tex[1] && ei.device == device && ei.desc.Width == desc.Width && ei.desc.Height == desc.Height &&
        ei.desc.Format == desc.Format)
        return true;
    SafeRelease(ei.tex[0]);
    SafeRelease(ei.tex[1]);
    D3D11_TEXTURE2D_DESC d = desc;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.SampleDesc.Count = 1;
    d.SampleDesc.Quality = 0;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    d.CPUAccessFlags = 0;
    d.MiscFlags = 0;
    const bool ok = SUCCEEDED(device->CreateTexture2D(&d, nullptr, &ei.tex[0])) && SUCCEEDED(device->CreateTexture2D(&d, nullptr, &ei.tex[1]));
    ei.device = device;
    ei.desc = desc;
    ei.pairs.Reset();
    ei.bothLeft = false;
    BPVR_LOG("frame-sequential: eye textures %s %ux%u (format %d)", ok ? "made" : "FAILED", desc.Width, desc.Height, desc.Format);
    if (!ok)
    {
        SafeRelease(ei.tex[0]);
        SafeRelease(ei.tex[1]);
    }
    return ok;
}
} // namespace

void PublishEyes(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* backBuffer, const FrameStamp& stamp)
{
    {
        // FRAME SYNTHESIS (fs.h, 2026-12-19): the views, the back buffer's size and the capture texture, every Present
        D3D11_TEXTURE2D_DESC bd{};
        if (backBuffer)
            backBuffer->GetDesc(&bd);
        fs::OnPresent(device, stamp, backBuffer ? bd.Width : 0, backBuffer ? bd.Height : 0);
    }
    // FRAME-SEQUENTIAL (above, EyeImages): one eye, the whole back buffer -> that eye's own texture; the right eye of a matched pair
    // publishes both as two textures. The window (the TV) keeps showing the left eye. A full-frame stamp without an eye (no head
    // pose yet) isn't shown.
    // FRAME-SEQUENTIAL, BOTH EYES PER FRAME (2026-12-20; user: "For frame sequential can you easily add both eyes rendered in the same
    // frame? That was my original intention"): BeginBothEyes kept this frame's left eye (after its passes) in tex[0] and put our second
    // output's image -- the right eye, from the same frame and pose -- over the back buffer, where its passes ran. Here: the right eye
    // into tex[1], the left eye back over the back buffer (the window / TV shows the left eye), and both handed over as two textures
    // with the frame's one head pose. Nothing waits for a next frame: every frame is a pair.
    if (stamp.stereo && stamp.bothEyes)
    {
        EyeImages& ei = g_eyes2;
        const bool left = ei.bothLeft;
        ei.bothLeft = false;
        if (!left || !device || !context || !backBuffer || !ei.tex[0] || !ei.tex[1] || ei.device != device)
        {
            g_fsqBroken.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        context->CopyResource(ei.tex[1], backBuffer);
        context->CopyResource(backBuffer, ei.tex[0]);
        ei.pairs.tvLeft = true;
        g_fsqPresented[0].fetch_add(1, std::memory_order_relaxed);
        g_fsqPresented[1].fetch_add(1, std::memory_order_relaxed);
        g_fsqSeen.store(true, std::memory_order_relaxed);
        g_fsqBothSeen.store(true, std::memory_order_relaxed);
        FrameStamp m = stamp;
        m.twoTextures = true;
        memcpy(m.eyeHead[0], stamp.head, sizeof(m.eyeHead[0]));
        memcpy(m.eyeHead[1], stamp.head, sizeof(m.eyeHead[1]));
        PublishFramePair(device, context, ei.tex[0], ei.tex[1], m);
        return;
    }
    if (stamp.stereo && stamp.fullFrame)
    {
        if (stamp.eye < 0 || stamp.eye > 1 || !device || !context || !backBuffer)
            return;
        D3D11_TEXTURE2D_DESC desc;
        backBuffer->GetDesc(&desc);
        EyeImages& ei = g_eyes2;
        if (!EnsureEyeImages(device, desc))
            return;
        const int e = stamp.eye;
        context->CopyResource(ei.tex[e], backBuffer);
        ei.pairs.Wrote(e, stamp); // (VULKAN HOST, 2026-12-30: the pairing bookkeeping shared with PublishEyesVk -- unchanged)
        CountEyePresented(e);
        if (e == 1)
        {
            if (ei.pairs.tvLeft)
                context->CopyResource(backBuffer, ei.tex[0]); // (the window / TV keeps showing the left eye, the latest one)
            FrameStamp m;
            if (ei.pairs.PairFor(stamp, &m))
                PublishFramePair(device, context, ei.tex[0], ei.tex[1], m);
            else
                g_fsqBroken.fetch_add(1, std::memory_order_relaxed);
            ei.pairs.have[0] = false;
        }
        return;
    }
    // (2026-12-20, merged to master: an eye-of-a-pair stamp in a half -- two-view AER's -- is no longer made, stereo.cpp; one that
    // still came would not be a whole frame: not shown, logged once)
    if (stamp.stereo && stamp.eye >= 0)
    {
        NoteHalfEyeStamp();
        return;
    }
    PublishFrame(device, context, backBuffer, stamp);
}

// TWO IMAGES (2026-12-19; user: "Get started on the stereo branch, I'll worry about the performance comparisons"; earlier: "a
// generic addition of a second render call stereo, so that we can see if the game will perform better at 4k with 2 render calls
// than 1 call at 8k"; spec twoout/spec.md 3.2-3.4)
// What: with "Stereo method" = two images the right eye's view renders alone in our off-screen output O2 (stereo.cpp), which finds
// O2's final colour target and hands it over here (SetSecondImage). At Present that image goes into the back buffer's right half,
// rows k.. -- exactly where two-view's right view renders (ComposeSecondImage) -- before SMAA, the sharpening, the optic's window
// and PublishEyes, so all of them, the hand-off slot copy, the worker's crop and the TV work unchanged (spec 0.8).
// Why a hold texture (spec 0.9): the graph renders O2 first, the main output after it; the window output presents in its
// PostRenderer or, with the deferred-present byte GRB.exe+59B8312 set, in the NEXT frame's PreRenderer -- after that frame's O2
// lists have drawn O2's target again. prof.cpp copies the image into the hold at the switch from O2's command lists to the main
// output's (CaptureSecondImage: this frame's right eye); the compose takes the hold when one was captured since the last
// compose, else O2's image itself. An image that isn't copy-compatible with the back buffer is logged and not composed (no blit
// in this build); (2026-12-19 review) such frames, and frames without an image, aren't shown, and two images hand over to two views
// (TakeSecondImageUnusable) -- never a frozen right eye. How verified: not yet live -- the 10 s "two images" line counts both paths, and the one-time image check (3.4)
// compares the two halves and writes small BMPs of both next to the DLL.
// (2026-12-20, merged to master: two images itself -- the compose into the right half -- is REMOVED; this machinery is now frame-
// sequential both eyes per frame's right eye only: SetSecondImage, the hold / CaptureSecondImage, BeginBothEyes, the image check.)
namespace {
struct SecondImage
{
    std::mutex m;
    ID3D11Texture2D* image = nullptr; // O2's final colour target (AddRef'd)
    ID3D11Texture2D* hold = nullptr;  // its copy taken at the switch (same desc, DEFAULT, no bind flags)
    ID3D11Device* device = nullptr;   // the image's device (identity only: no reference kept -- the image keeps it alive)
    D3D11_TEXTURE2D_DESC desc{};
    bool holdFresh = false;           // the hold was captured since the last compose
    // (10 s line #13)
    int composed = 0, fromHold = 0, direct = 0, noSource = 0, captures = 0;
    unsigned long long nextLog = 0;
    int consecutiveNoSource = 0;      // two-image stereo frames in a row without a source (13b)
    uintptr_t incompatibleFor = 0;    // the image the "not copy-compatible" line was written for
    bool deviceMismatchLogged = false;
    // IMAGE CHECK (3.4)
    uintptr_t checkedImage = 0;       // the image the check ran / runs for (identity only)
    ID3D11Texture2D* check[2] = {};   // STAGING copies of the composed rectangle: [0] the left eye's, [1] the right eye's
    int checkTries = 0;
    UINT checkW = 0, checkH = 0;
    bool checkBgra = false;
    // FRAME-SEQUENTIAL, BOTH EYES PER FRAME (2026-12-20; BeginBothEyes): the check runs for that method (left = the left eye's own
    // texture), its lines and note named after it; and the 10 s line's counters there
    bool checkBoth = false;
    int bothTaken = 0, bothFromHold = 0, bothDirect = 0, bothNoSource = 0, bothSize = 0;
    int bothConsecutive = 0; // (frames in a row without a usable right eye: ComposeSecondImage's own count is two images')
    unsigned long long bothNextLog = 0;
    bool bothSizeLogged = false;
};
SecondImage g_second;
const char* CheckName() { return g_second.checkBoth ? "Stereo" : "two images"; } // (2026-12-23: method names)
// (2026-12-19 review: a frozen right eye instead of a fallback) 1 / 2 = no usable right eye (TakeSecondImageUnusable), 0 none.
std::atomic<int> g_secondUnusable{0};

// Copy-compatible for CopySubresourceRegion: the same format, or the same typeless family.
int FormatFamily(DXGI_FORMAT f)
{
    const int v = static_cast<int>(f);
    if (v >= 27 && v <= 29)
        return 1; // R8G8B8A8
    if (v == 87 || v == 90 || v == 91)
        return 2; // B8G8R8A8
    if (v >= 23 && v <= 25)
        return 3; // R10G10B10A2
    if (v >= 9 && v <= 14)
        return 4; // R16G16B16A16
    return 0;
}

bool CopyCompatible(const D3D11_TEXTURE2D_DESC& src, const D3D11_TEXTURE2D_DESC& dst)
{
    if (src.SampleDesc.Count != dst.SampleDesc.Count)
        return false;
    if (src.Format == dst.Format)
        return true;
    const int a = FormatFamily(src.Format);
    return a != 0 && a == FormatFamily(dst.Format);
}

// IMAGE CHECK: a mapped 8-bit RGBA / BGRA copy, every 8th pixel each way: the mean R, G, B and the % of pixels lit (any channel
// over 8).
struct CheckStats
{
    double mean[3] = {};
    double lit = 0.0;
};
CheckStats SampleCheck(const D3D11_MAPPED_SUBRESOURCE& map, UINT w, UINT h, bool bgra)
{
    CheckStats s;
    double sum[3] = {};
    long long n = 0, lit = 0;
    for (UINT y = 0; y < h; y += 8)
    {
        const unsigned char* row = static_cast<const unsigned char*>(map.pData) + static_cast<size_t>(y) * map.RowPitch;
        for (UINT x = 0; x < w; x += 8)
        {
            const unsigned char* p = row + static_cast<size_t>(x) * 4;
            const unsigned r = bgra ? p[2] : p[0], g = p[1], b = bgra ? p[0] : p[2];
            sum[0] += r;
            sum[1] += g;
            sum[2] += b;
            if (r > 8 || g > 8 || b > 8)
                ++lit;
            ++n;
        }
    }
    if (n)
    {
        for (int k = 0; k < 3; ++k)
            s.mean[k] = sum[k] / static_cast<double>(n);
        s.lit = 100.0 * static_cast<double>(lit) / static_cast<double>(n);
    }
    return s;
}

// IMAGE CHECK: every 4th pixel each way as a 24-bit BMP (bottom-up rows), from the same mapped copy.
bool WriteCheckBmp(const std::string& path, const D3D11_MAPPED_SUBRESOURCE& map, UINT w, UINT h, bool bgra)
{
    const UINT ow = (w + 3) / 4, oh = (h + 3) / 4;
    const UINT stride = (ow * 3 + 3) & ~3u;
    const uint32_t pixelBytes = stride * oh;
    unsigned char header[54] = {};
    auto put32 = [&](int at, uint32_t v) { memcpy(header + at, &v, 4); };
    auto put16 = [&](int at, uint16_t v) { memcpy(header + at, &v, 2); };
    header[0] = 'B';
    header[1] = 'M';
    put32(2, 54 + pixelBytes); // file size
    put32(10, 54);             // pixel data offset
    put32(14, 40);             // BITMAPINFOHEADER
    put32(18, ow);
    put32(22, oh);             // positive: bottom-up
    put16(26, 1);
    put16(28, 24);
    put32(34, pixelBytes);
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "wb") != 0 || !f)
        return false;
    std::unique_ptr<unsigned char[]> row(new unsigned char[stride]());
    bool ok = fwrite(header, 1, sizeof(header), f) == sizeof(header);
    for (UINT r = 0; r < oh && ok; ++r)
    {
        const UINT y = (oh - 1 - r) * 4;
        const unsigned char* src = static_cast<const unsigned char*>(map.pData) + static_cast<size_t>(y) * map.RowPitch;
        for (UINT c = 0; c < ow; ++c)
        {
            const unsigned char* p = src + static_cast<size_t>(c) * 16; // (every 4th pixel, 4 bytes each)
            row[c * 3 + 0] = bgra ? p[0] : p[2]; // B
            row[c * 3 + 1] = p[1];               // G
            row[c * 3 + 2] = bgra ? p[2] : p[0]; // R
        }
        ok = fwrite(row.get(), 1, stride, f) == stride;
    }
    fclose(f);
    return ok;
}

// Under g_second.m.
void EndImageCheck()
{
    SafeRelease(g_second.check[0]);
    SafeRelease(g_second.check[1]);
    g_second.checkTries = 0;
}

// IMAGE CHECK (spec 3.4), under g_second.m, right after the first compose of an image: the composed right-eye rectangle and the
// left eye's at the same rows copied into two STAGING textures; read back by ImageCheckStep at the next Presents without waiting.
// (2026-12-20, FRAME-SEQUENTIAL, BOTH EYES PER FRAME: leftSrc -- the left eye's rectangle from that texture at (0, y) instead of the
// back buffer's; both = the check is that method's)
void StartImageCheck(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* backBuffer, const D3D11_TEXTURE2D_DESC& bd,
                     UINT x, UINT y, UINT w, UINT h, ID3D11Texture2D* leftSrc = nullptr, bool both = false)
{
    g_second.checkedImage = reinterpret_cast<uintptr_t>(g_second.image); // (once per image, whatever the outcome)
    EndImageCheck();
    g_second.checkBoth = both;
    const int family = FormatFamily(bd.Format);
    if ((family != 1 && family != 2) || bd.SampleDesc.Count != 1 || !w || !h)
    {
        BPVR_LOG("%s: image check skipped (the back buffer is DXGI %u, not 8-bit RGBA / BGRA)", CheckName(), static_cast<unsigned>(bd.Format));
        snprintf(settings::gStereoMethodNote, sizeof(settings::gStereoMethodNote), "%s: right eye %ux%u, check %s", CheckName(), w, h, "skipped");
        return;
    }
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = bd.Format;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    dlss::Guard guard;
    for (int i = 0; i < 2; ++i)
        if (FAILED(device->CreateTexture2D(&d, nullptr, &g_second.check[i])))
        {
            g_second.check[i] = nullptr;
            BPVR_LOG("%s: image check: the staging copies (%ux%u) could not be made", CheckName(), w, h);
            EndImageCheck();
            return;
        }
    const D3D11_BOX left{0, y, 0, w, y + h, 1};
    const D3D11_BOX right{x, y, 0, x + w, y + h, 1};
    context->CopySubresourceRegion(g_second.check[0], 0, 0, 0, 0, leftSrc ? leftSrc : backBuffer, 0, &left);
    context->CopySubresourceRegion(g_second.check[1], 0, 0, 0, 0, backBuffer, 0, &right);
    g_second.checkW = w;
    g_second.checkH = h;
    g_second.checkBgra = family == 2;
}

// IMAGE CHECK, under g_second.m, every Present while a check is pending: both copies mapped without waiting (120 tries), then the
// means, the pictures and the verdict -- plausible when the right eye is lit over at least 20% of its samples and each of its
// mean channels is within 0.5x - 2x of the left eye's (both under 4: dark alike).
void ImageCheckStep(ID3D11DeviceContext* context)
{
    if (!g_second.check[0] || !g_second.check[1])
        return;
    dlss::Guard guard;
    D3D11_MAPPED_SUBRESOURCE m[2] = {};
    const bool mapped0 = context->Map(g_second.check[0], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m[0]) == S_OK;
    const bool mapped1 = mapped0 && context->Map(g_second.check[1], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m[1]) == S_OK;
    if (!mapped1)
    {
        if (mapped0)
            context->Unmap(g_second.check[0], 0);
        if (++g_second.checkTries >= 120)
        {
            BPVR_LOG("%s: image check gave up (the copies weren't ready within 120 Presents)", CheckName());
            snprintf(settings::gStereoMethodNote, sizeof(settings::gStereoMethodNote), "%s: right eye %ux%u, check %s", CheckName(), g_second.checkW,
                     g_second.checkH, "not read");
            EndImageCheck();
        }
        return;
    }
    const UINT w = g_second.checkW, h = g_second.checkH;
    const bool bgra = g_second.checkBgra;
    const CheckStats L = SampleCheck(m[0], w, h, bgra), R = SampleCheck(m[1], w, h, bgra);
    const bool bmpL = WriteCheckBmp(ModuleFolder() + "bpvr_twoimages_left.bmp", m[0], w, h, bgra);
    const bool bmpR = WriteCheckBmp(ModuleFolder() + "bpvr_twoimages_right.bmp", m[1], w, h, bgra);
    context->Unmap(g_second.check[1], 0);
    context->Unmap(g_second.check[0], 0);
    EndImageCheck();
    auto within = [](double r, double l) { return (l < 4.0 && r < 4.0) || (r >= 0.5 * l && r <= 2.0 * l); };
    const bool plausible = R.lit >= 20.0 && within(R.mean[0], L.mean[0]) && within(R.mean[1], L.mean[1]) && within(R.mean[2], L.mean[2]);
    const char* verdict = plausible ? "plausible" : "SUSPECT";
    BPVR_LOG("%s: image check: right eye mean %.0f %.0f %.0f, %.0f%% lit; left eye mean %.0f %.0f %.0f, %.0f%% lit -- %s; pictures "
             "bpvr_twoimages_left.bmp / bpvr_twoimages_right.bmp%s",
             CheckName(), R.mean[0], R.mean[1], R.mean[2], R.lit, L.mean[0], L.mean[1], L.mean[2], L.lit, verdict,
             bmpL && bmpR ? "" : " (NOT all written)");
    snprintf(settings::gStereoMethodNote, sizeof(settings::gStereoMethodNote), "%s: right eye %ux%u, check %s", CheckName(), w, h, verdict);
}
} // namespace

void SetSecondImage(ID3D11Texture2D* image)
{
    std::lock_guard<std::mutex> lock(g_second.m);
    if (image == g_second.image)
        return;
    const bool had = g_second.image != nullptr;
    g_second.bothConsecutive = 0; // (FRAME-SEQUENTIAL, BOTH EYES PER FRAME, 2026-12-20: counted again for a new / no image)
    SafeRelease(g_second.hold);
    SafeRelease(g_second.image);
    g_second.device = nullptr;
    g_second.holdFresh = false;
    if (!image)
    {
        if (had)
            BPVR_LOG("two images: right eye source cleared");
        return;
    }
    image->AddRef();
    g_second.image = image;
    image->GetDesc(&g_second.desc);
    ID3D11Device* dev = nullptr;
    image->GetDevice(&dev);
    HRESULT hr = E_FAIL;
    if (dev)
    {
        g_second.device = dev;
        D3D11_TEXTURE2D_DESC d = g_second.desc;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = 0;
        d.CPUAccessFlags = 0;
        d.MiscFlags = 0;
        {
            dlss::Guard guard;
            hr = dev->CreateTexture2D(&d, nullptr, &g_second.hold);
        }
        dev->Release(); // (identity only from here: the image holds its device)
    }
    if (FAILED(hr))
        g_second.hold = nullptr;
    char holdText[96];
    if (SUCCEEDED(hr))
        snprintf(holdText, sizeof(holdText), "made");
    else
        snprintf(holdText, sizeof(holdText), "FAILED (0x%08lX): composed straight from O2's image", static_cast<unsigned long>(hr));
    BPVR_LOG("two images: right eye source %p (%ux%u DXGI %u), hold texture %s", static_cast<void*>(image), g_second.desc.Width,
             g_second.desc.Height, static_cast<unsigned>(g_second.desc.Format), holdText);
}

int TakeSecondImageUnusable() { return g_secondUnusable.exchange(0, std::memory_order_relaxed); }
int TakeFrameSeqUnusable() { return g_fsqUnusable.exchange(0, std::memory_order_relaxed); } // (FRAME-SEQUENTIAL, above)

uintptr_t Texture2DVtable()
{
    const uintptr_t made = g_tex2dVtMade.load(std::memory_order_relaxed);
    return made ? made : g_tex2dVtBack.load(std::memory_order_relaxed);
}

void CaptureSecondImage(ID3D11DeviceContext* immediate)
{
    if (!immediate)
        return;
    std::lock_guard<std::mutex> lock(g_second.m);
    if (!g_second.image || !g_second.hold)
        return;
    ID3D11Device* dev = nullptr;
    immediate->GetDevice(&dev);
    if (dev)
        dev->Release();
    if (dev != g_second.device)
        return; // (another device's context: never a cross-device copy)
    {
        dlss::Guard guard;
        immediate->CopyResource(g_second.hold, g_second.image);
    }
    g_second.holdFresh = true;
    ++g_second.captures;
}

// (2026-12-20, frame-sequential merged to master; user: "I would like to remove the two view AER and the two image (experimental), and
// merge in the sequential frame rendering to master": two images' ComposeSecondImage -- O2's image into the back buffer's right half
// -- removed with the method. What both eyes per frame shares of it stays: SetSecondImage, the hold and its capture, the image check
// stepped here every Present.)
void SecondImageCheckStep(ID3D11DeviceContext* context)
{
    if (!context)
        return;
    std::lock_guard<std::mutex> lock(g_second.m);
    ImageCheckStep(context); // (a pending image check, at any Present)
}

// FRAME-SEQUENTIAL, BOTH EYES PER FRAME (2026-12-20; user: "For frame sequential can you easily add both eyes rendered in the same
// frame? That was my original intention. But frame sequential AER performs better than two view AER by nearly 10 fps")
// What: Stereo method 3's right eye. The main view rendered the left eye over the whole back buffer (frame-sequential, no split
// screen) and the right eye's view rendered alone in our second output O2 in the same game frame, O2 at the back buffer's size
// (stereo.cpp SetupFrameSeqLocked). Its image comes through two images' machinery unchanged: found by stereo.cpp FindSecondImage,
// copied into the hold at the switch from O2's command lists to the main output's (prof.cpp, CaptureSecondImage). Here, after the
// left eye's Present-side passes: the left eye kept in its own texture (EyeImages tex[0]), the right eye copied over the whole back
// buffer -- the same size and copy family, so one CopyResource -- for its own passes (hooks.cpp), then PublishEyes.
// A frame without a usable right eye isn't shown (the back buffer stays the left eye; never a stale right eye); 30 in a row and
// stereo.cpp falls back to frame-sequential one eye a frame for the session (TakeSecondImageUnusable). How verified: build only --
// the "frame-sequential both eyes (10 s, Present)" line and the one-time image check (bpvr_twoimages_left / _right.bmp).
bool BeginBothEyes(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* backBuffer, const FrameStamp& stamp)
{
    if (!(stamp.stereo && stamp.bothEyes))
        return true;
    g_eyes2.bothLeft = false;
    if (!device || !context || !backBuffer)
        return false;
    // (the texture vtable for FindSecondImage's look: two images stores it in its compose, the hand-off slots once a pair is published
    // -- here neither has happened before the first right eye is found)
    g_tex2dVtBack.store(*reinterpret_cast<const uintptr_t*>(backBuffer), std::memory_order_relaxed);
    D3D11_TEXTURE2D_DESC bd{};
    backBuffer->GetDesc(&bd);
    std::lock_guard<std::mutex> lock(g_second.m);
    ID3D11Texture2D* src = g_second.holdFresh && g_second.hold ? g_second.hold : g_second.image;
    if (src && g_second.device != device)
    {
        if (!g_second.deviceMismatchLogged)
        {
            g_second.deviceMismatchLogged = true;
            BPVR_LOG("frame-sequential both eyes: O2's image is on device %p, the swap chain's is %p -- no right eye", static_cast<void*>(g_second.device),
                     static_cast<void*>(device));
        }
        src = nullptr;
    }
    const D3D11_TEXTURE2D_DESC& sd = g_second.desc;
    // Not the back buffer's size (O2 follows the main output's size a frame late, stereo.cpp EnsureO2Size) or format family: not now.
    const bool sizeOk = src && sd.Width == bd.Width && sd.Height == bd.Height && CopyCompatible(sd, bd);
    if (src && !sizeOk)
    {
        ++g_second.bothSize;
        if (!g_second.bothSizeLogged)
        {
            g_second.bothSizeLogged = true;
            BPVR_LOG("frame-sequential both eyes: O2's image is %ux%u DXGI %u, the back buffer %ux%u DXGI %u -- not taken while they differ",
                     sd.Width, sd.Height, static_cast<unsigned>(sd.Format), bd.Width, bd.Height, static_cast<unsigned>(bd.Format));
        }
    }
    if (!sizeOk)
    {
        ++g_second.bothNoSource;
        if (g_second.bothConsecutive == 30)
        {
            BPVR_LOG("frame-sequential both eyes: no usable right-eye image for %d frames -- %s: one eye a frame from here",
                     g_second.bothConsecutive, !g_second.image ? "O2's image not found" : src ? "O2's image isn't the back buffer's size / format"
                                                                                              : "O2's image is on another device");
            g_secondUnusable.store(src ? 2 : 1, std::memory_order_relaxed);
        }
        ++g_second.bothConsecutive;
        return false;
    }
    g_second.bothConsecutive = 0;
    if (!EnsureEyeImages(device, bd))
        return false;
    const bool fromHold = src == g_second.hold;
    {
        dlss::Guard guard;
        context->CopyResource(g_eyes2.tex[0], backBuffer); // the left eye, after its passes
        context->CopyResource(backBuffer, src);            // the right eye, whole, for its passes
    }
    g_eyes2.bothLeft = true;
    g_second.holdFresh = false;
    ++g_second.bothTaken;
    ++(fromHold ? g_second.bothFromHold : g_second.bothDirect);
    if (g_second.checkedImage != reinterpret_cast<uintptr_t>(g_second.image))
        StartImageCheck(device, context, backBuffer, bd, 0, 0, bd.Width, bd.Height, g_eyes2.tex[0], true);
    const unsigned long long now = GetTickCount64();
    if (now >= g_second.bothNextLog)
    {
        static int lines = 0;
        if (g_second.bothNextLog && lines < 600)
            BPVR_LOG_AT(lines++ < 300 ? LogLevel::Event : LogLevel::Detail,
                        "frame-sequential both eyes (10 s, Present): right eye from O2 in %d frames (%d from the capture at the switch, %d straight "
                        "from O2 at Present), %d frames without one (%d of them a size / format mismatch), %d capture copies; each eye %ux%u",
                        g_second.bothTaken, g_second.bothFromHold, g_second.bothDirect, g_second.bothNoSource, g_second.bothSize, g_second.captures,
                        bd.Width, bd.Height);
        g_second.bothNextLog = now + 10000;
        g_second.bothTaken = g_second.bothFromHold = g_second.bothDirect = g_second.bothNoSource = g_second.bothSize = g_second.captures = 0;
    }
    return true;
}

// ======================================================================================================================================
// VULKAN HOST (feature/vulkan, 2026-12-30; analysis\vulkan\handoff.md design (A), 4.1-4.8): the game side of the hand-off in
// GRB_vulkan.exe. There is no game D3D11 device. The slots are made by ClaimSlotLocked -- unchanged -- on a mod-owned, persistent D3D11
// "slot device" on the game's GPU (the DXGI adapter with the Vulkan device's LUID, so g_slots.adapter puts the worker's own device on the
// same GPU); each slot texture is IMPORTED into the game's VkDevice once per generation (its legacy KMT handle,
// VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_KMT_BIT, a dedicated allocation) and written by vkCmdCopyImage in the one extra
// vkQueueSubmit vkhost.cpp makes at the present, which acquires its keyed mutex at key 0 and releases it to key 1 -- the keys the D3D11
// path's AcquireSync(0) / ReleaseSync(1) use. So the worker (SyncOwnSlotsLocked, TakeNewest, SubmitHeld) runs unchanged: it opens the
// slot device's handles exactly as it opens the game device's in GRB.exe. Measured (handoff.md 2, probe_handoff.exe on this machine):
// pixel-exact imports at every size / format tried, no CPU blocking in either direction, AER pairs 600/600 with the window copy-back
// 599/599, ~0.03 ms CPU a frame. Not run inside the game yet.
namespace {

// The swapchain's VkFormat -> the slots' DXGI format (the same texels: vkCmdCopyImage needs the same format on both sides). The game's
// SDR swapchain is B8G8R8A8_UNORM (44, vk+2D9F80's default); its HDR choices 64 / 97 would reach SteamVR with wrong tones (handoff.md 4.9:
// keep the game's HDR off); the two SRGB forms only in case the driver offers the game one first.
DXGI_FORMAT DxgiFormatOfVk(VkFormat f)
{
    switch (f)
    {
    case VK_FORMAT_B8G8R8A8_UNORM:
        return DXGI_FORMAT_B8G8R8A8_UNORM; // 44 -> 87
    case VK_FORMAT_R8G8B8A8_UNORM:
        return DXGI_FORMAT_R8G8B8A8_UNORM; // 37 -> 28
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
        return DXGI_FORMAT_R10G10B10A2_UNORM; // 64 -> 24
    case VK_FORMAT_R16G16B16A16_SFLOAT:
        return DXGI_FORMAT_R16G16B16A16_FLOAT; // 97 -> 10
    case VK_FORMAT_B8G8R8A8_SRGB:
        return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB; // 50 -> 91
    case VK_FORMAT_R8G8B8A8_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB; // 43 -> 29
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

// THE SLOT DEVICE: what "the game's device" is to ClaimSlotLocked in GRB.exe (g_slots.device, and through it g_slots.adapter for the
// worker), made like the worker's (D3D11CreateDevice(adapter, UNKNOWN, BGRA_SUPPORT, 11_0)) on the adapter whose LUID is the game's
// VkDevice's (VkPhysicalDeviceIDProperties::deviceLUID). Made at the first hand-off, kept for the session; one try -- no such adapter or
// no device on it, and there is no hand-off this session (frame-sequential goes flat with an error line: TakeFrameSeqUnusable).
// Present thread only.
struct SlotDeviceVkState
{
    ID3D11Device* device = nullptr;
    bool tried = false;
};
SlotDeviceVkState g_slotDeviceVk;

ID3D11Device* SlotDeviceVk(const vkhost::DeviceInfo& dev)
{
    SlotDeviceVkState& s = g_slotDeviceVk;
    if (s.device || s.tried)
        return s.device;
    s.tried = true;
    // DXGI from System32 by its full path: a base-name load could bind to the game folder's passive dxgi.dll copy, which the engine's
    // adapter survey loads (entry_interception.md 1.3) -- it would only forward, but this way there is no such hop
    wchar_t path[MAX_PATH] = {};
    const UINT len = GetSystemDirectoryW(path, MAX_PATH);
    HMODULE dxgi = len && len < MAX_PATH - 16 && wcscat_s(path, L"\\dxgi.dll") == 0 ? LoadLibraryW(path) : nullptr;
    using CreateFactoryFn = HRESULT(WINAPI*)(REFIID, void**);
    const auto create = dxgi ? reinterpret_cast<CreateFactoryFn>(GetProcAddress(dxgi, "CreateDXGIFactory1")) : nullptr;
    IDXGIFactory1* factory = nullptr;
    HRESULT hr = create ? create(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory)) : E_NOINTERFACE;
    IDXGIAdapter1* adapter = nullptr;
    DXGI_ADAPTER_DESC1 desc{};
    for (UINT i = 0; factory && !adapter; ++i)
    {
        IDXGIAdapter1* a = nullptr;
        if (factory->EnumAdapters1(i, &a) != S_OK)
            break;
        DXGI_ADAPTER_DESC1 d{};
        if (SUCCEEDED(a->GetDesc1(&d)) && memcmp(&d.AdapterLuid, dev.luid, sizeof(LUID)) == 0)
        {
            adapter = a;
            desc = d;
        }
        else
            a->Release();
    }
    SafeRelease(factory);
    uint32_t luidLow = 0, luidHigh = 0; // (LUID = LowPart, HighPart: printed high:low, as DXGI's)
    memcpy(&luidLow, dev.luid, 4);
    memcpy(&luidHigh, dev.luid + 4, 4);
    if (!adapter)
    {
        BPVR_ERROR("hand-off (Vulkan): no DXGI adapter has the game's VkDevice's LUID %08X:%08X (factory hr=0x%08lX) -- no hand-off this session",
                   luidHigh, luidLow, static_cast<unsigned long>(hr));
        g_fsqUnusable.store(3, std::memory_order_relaxed); // (verify round, F4: the Vulkan hand-off's own code)
        return nullptr;
    }
    D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, &level, 1, D3D11_SDK_VERSION, &s.device,
                           nullptr, nullptr);
    adapter->Release();
    char name[128] = {};
    WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, static_cast<int>(sizeof(name)), nullptr, nullptr);
    BPVR_LOG("hand-off slot device (Vulkan host): D3D11 on \"%s\" (LUID %08X:%08X, the game's VkDevice's): hr=0x%08lX", name, luidHigh, luidLow,
             static_cast<unsigned long>(hr));
    if (FAILED(hr))
    {
        s.device = nullptr;
        BPVR_ERROR("hand-off (Vulkan): the slot device could not be made -- no hand-off this session");
        g_fsqUnusable.store(3, std::memory_order_relaxed); // (verify round, F4)
    }
    return s.device;
}

// The slot textures imported into the game's VkDevice: each slot's (and each right-eye texture once they exist), once per
// g_slots.generation. Under g_slots.mutex like the slots; recorded into on the present thread while their slot is Writing, outside the
// lock, as the D3D11 path uses g_slots.tex (remakes happen on that thread only).
struct SlotImportsVk
{
    int generation = -1;       // the generation imported (-1: none)
    int failedGeneration = -1; // importing this generation's colour slots failed: not tried again until the slots are remade
    // (verify round, 2026-12-30, vr_runtime review F1) importing this generation's RIGHT-EYE textures failed: pairs aren't published, the
    // colour slots stay (flat goes on, as GRB.exe keeps its colour slots when the right-eye textures fail); not tried again until a remake
    int pairFailedGeneration = -1;
    VkImage tex[kSlots] = {}, tex2[kSlots] = {};
    VkDeviceMemory mem[kSlots] = {}, mem2[kSlots] = {};
};
SlotImportsVk g_slotsVk;

// One D3D11 slot texture into the game's VkDevice (handoff.md 4.1): an image with VkExternalMemoryImageCreateInfo{D3D11_TEXTURE_KMT},
// usage TRANSFER_SRC | DST; its memory imported from the KMT handle as a dedicated allocation (the import is dedicated-only here), the
// type in both the image's requirements and vkGetMemoryWin32HandlePropertiesKHR's bits, device-local first (measured: bits 0x3 / 0x2,
// type 1). A KMT handle is a global share handle: never closed. False = failed, *why says where.
bool ImportSlotTextureVk(const vkhost::DeviceInfo& dev, HANDLE handle, VkFormat format, VkExtent2D extent, VkImage* image, VkDeviceMemory* memory,
                         uint32_t* typeOut, VkDeviceSize* sizeOut, char* why, size_t whySize)
{
    const vkhost::DeviceFns& f = dev.fn;
    *image = VK_NULL_HANDLE;
    *memory = VK_NULL_HANDLE;
    if (!handle)
    {
        snprintf(why, whySize, "no shared handle");
        return false;
    }
    VkExternalMemoryImageCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_KMT_BIT;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.pNext = &external;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = format;
    ci.extent = {extent.width, extent.height, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkResult r = f.vkCreateImage(dev.device, &ci, nullptr, image);
    if (r != VK_SUCCESS)
    {
        *image = VK_NULL_HANDLE;
        snprintf(why, whySize, "vkCreateImage(external D3D11 KMT) = %d", static_cast<int>(r));
        return false;
    }
    VkMemoryRequirements req{};
    f.vkGetImageMemoryRequirements(dev.device, *image, &req);
    VkMemoryWin32HandlePropertiesKHR props{VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};
    const VkResult pr = f.vkGetMemoryWin32HandlePropertiesKHR(dev.device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_KMT_BIT, handle, &props);
    const uint32_t bits = req.memoryTypeBits & (pr == VK_SUCCESS && props.memoryTypeBits ? props.memoryTypeBits : 0xFFFFFFFFu);
    uint32_t type = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < dev.memory.memoryTypeCount && type == 0xFFFFFFFFu; ++i)
        if ((bits & (1u << i)) && (dev.memory.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
            type = i;
    for (uint32_t i = 0; i < dev.memory.memoryTypeCount && type == 0xFFFFFFFFu; ++i)
        if (bits & (1u << i))
            type = i;
    if (type == 0xFFFFFFFFu)
    {
        snprintf(why, whySize, "no memory type (image bits 0x%X, handle bits 0x%X: %d)", req.memoryTypeBits, props.memoryTypeBits, static_cast<int>(pr));
        f.vkDestroyImage(dev.device, *image, nullptr);
        *image = VK_NULL_HANDLE;
        return false;
    }
    VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    dedicated.image = *image;
    VkImportMemoryWin32HandleInfoKHR imported{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR};
    imported.pNext = &dedicated;
    imported.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_KMT_BIT;
    imported.handle = handle;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.pNext = &imported;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    r = f.vkAllocateMemory(dev.device, &ai, nullptr, memory);
    if (r == VK_SUCCESS)
        r = f.vkBindImageMemory(dev.device, *image, *memory, 0);
    else
        *memory = VK_NULL_HANDLE;
    if (r != VK_SUCCESS)
    {
        snprintf(why, whySize, "vkAllocateMemory / vkBindImageMemory (import, memory type %u, %llu bytes) = %d", type,
                 static_cast<unsigned long long>(req.size), static_cast<int>(r));
        f.vkDestroyImage(dev.device, *image, nullptr);
        if (*memory)
            f.vkFreeMemory(dev.device, *memory, nullptr);
        *image = VK_NULL_HANDLE;
        *memory = VK_NULL_HANDLE;
        return false;
    }
    *typeOut = type;
    *sizeOut = req.size;
    return true;
}

// Under g_slots.mutex; the hook's submits that used them are finished (WaitHookIdleVk).
void FreeSlotImportsVkLocked(const vkhost::DeviceInfo& dev)
{
    SlotImportsVk& v = g_slotsVk;
    for (int i = 0; i < kSlots; ++i)
    {
        VkImage* images[2] = {&v.tex[i], &v.tex2[i]};
        VkDeviceMemory* memories[2] = {&v.mem[i], &v.mem2[i]};
        for (int k = 0; k < 2; ++k)
        {
            if (*images[k])
                dev.fn.vkDestroyImage(dev.device, *images[k], nullptr);
            if (*memories[k])
                dev.fn.vkFreeMemory(dev.device, *memories[k], nullptr);
            *images[k] = VK_NULL_HANDLE;
            *memories[k] = VK_NULL_HANDLE;
        }
    }
    v.generation = -1;
}

// Every hook fence of EVERY live game swapchain (each signalled, or pending on an earlier submit), before something those submits copy
// into is freed: the slot imports at a remake, the eye image at a size / format change. (verify round, 2026-12-30, vr_runtime review F3:
// those are device-wide, not the presenting swapchain's -- a hook submit made for another live swapchain may still copy into them;
// vkhost::WaitAllHookFences waits them all under vkhost's lock.) Bounded (2 s; ~1 frame in practice).
void WaitHookIdleVk()
{
    if (vkhost::WaitAllHookFences())
        return;
    static int lines = 0;
    if (lines++ < 10)
        BPVR_ERROR("hand-off (Vulkan): the hook's earlier copies didn't finish within 2 s -- freeing their targets anyway");
}

// Before ClaimSlotLocked: whether it is about to remake the slots that are imported now (its own condition; no aux slots in this host --
// no frame synthesis). Then the old imports go FIRST (handoff.md 4.7): the hook's copies into them waited for here, BEFORE g_slots.mutex
// is taken (the worker takes it every loop: never behind a GPU wait), and the Vulkan memory freed under it before ClaimSlotLocked releases
// the D3D11 textures. (Only this thread remakes the slots or the imports, so what is read here without the lock is current.)
// (re-review 2026-12-30, fix_review.md minor) Slots taken out of the rotation since the last remake (RetireSlotVk), and when the forced
// remake that brings them back is due: at once, or 1 s after the previous forced remake -- a failure that repeats can't remake the slots
// every frame. Present thread only.
int g_retiredVk = 0;
unsigned long long g_remakeDueVk = 0, g_lastForcedRemakeVk = 0;

// A slot left Writing (a texture held by the Vulkan side): the next claim once due remakes the slots (ImportsGoVk -> g_slots.forceRemake).
void RetireSlotVk()
{
    if (!g_retiredVk++)
        g_remakeDueVk = (std::max)(GetTickCount64(), g_lastForcedRemakeVk + 1000);
}

bool ImportsGoVk(ID3D11Device* device, const D3D11_TEXTURE2D_DESC& desc, bool wantPair)
{
    if (g_retiredVk && GetTickCount64() >= g_remakeDueVk)
        g_slots.forceRemake = true; // (read by ClaimSlotLocked on this thread, under g_slots.mutex; it clears it in the remake)
    const bool remake = g_slots.forceRemake || !g_slots.tex[0] || g_slots.device != device || g_slots.desc.Width != desc.Width ||
                        g_slots.desc.Height != desc.Height || g_slots.desc.Format != desc.Format ||
                        (wantPair && !g_slots.tex2[0] && !g_slots.pairFailed);
    if (remake && g_retiredVk)
    {
        // (any remake brings them back -- a resize as well as the forced one)
        static int lines = 0;
        if (lines++ < 10)
            BPVR_LOG("hand-off (Vulkan): remaking the slots -- brings back %d slot(s) taken out of the rotation", g_retiredVk);
        g_retiredVk = 0;
        g_lastForcedRemakeVk = GetTickCount64();
    }
    if (!remake || g_slotsVk.generation < 0)
        return false;
    WaitHookIdleVk();
    return true;
}

// Right after ClaimSlotLocked, under g_slots.mutex: this generation's textures imported -- the colour slots and, once they exist, the
// right-eye textures. A failure frees what was imported, says so, and sets the frame-sequential unusable flag (stereo.cpp goes flat with
// an error line, as when the D3D11 path can't make the right-eye textures). False = no imports for this generation.
// (verify round, 2026-12-30, vr_runtime review F1: the right-eye textures fail ON THEIR OWN -- only their imports go, pairFailedGeneration;
// the colour slots stay, so the flat fallback stereo.cpp takes is still handed over. Before, any failure blocked the whole generation, and
// the worker, which had let the previous generation go, showed black until a resize remade the slots.)
bool SyncVkSlotsLocked(const vkhost::PublishContext& ctx)
{
    SlotImportsVk& v = g_slotsVk;
    const vkhost::DeviceInfo& dev = *ctx.dev;
    if (!g_slots.tex[0] || v.failedGeneration == g_slots.generation)
        return false;
    const bool wantPair = g_slots.shared2[0] != nullptr;
    if (v.generation == g_slots.generation && (!wantPair || v.tex2[0] || v.pairFailedGeneration == g_slots.generation))
        return true;
    if (v.generation >= 0 && v.generation != g_slots.generation)
    {
        // (a remake ImportsGoVk didn't foresee: the imports go now, under the lock -- each memory object keeps its texture's allocation
        // alive until it is freed)
        WaitHookIdleVk();
        FreeSlotImportsVkLocked(dev);
    }
    char why[200] = "";
    uint32_t type = 0;
    VkDeviceSize bytes = 0;
    bool ok = true;
    for (int i = 0; i < kSlots && ok; ++i)
        if (!v.tex[i])
            ok = ImportSlotTextureVk(dev, g_slots.shared[i], ctx.format, ctx.extent, &v.tex[i], &v.mem[i], &type, &bytes, why, sizeof(why));
    if (!ok)
    {
        FreeSlotImportsVkLocked(dev);
        v.failedGeneration = g_slots.generation;
        g_fsqUnusable.store(3, std::memory_order_relaxed); // (verify round, F4: the Vulkan hand-off's own code -- stereo.cpp's text for it)
        BPVR_ERROR("hand-off (Vulkan): the slot textures (generation %d, %ux%u VkFormat %d, DXGI %d) could not be imported into the game's "
                   "VkDevice: %s -- no hand-off with them",
                   g_slots.generation, g_slots.desc.Width, g_slots.desc.Height, static_cast<int>(ctx.format), static_cast<int>(g_slots.desc.Format), why);
        return false;
    }
    bool pairNow = false;
    if (wantPair && !v.tex2[0] && v.pairFailedGeneration != g_slots.generation)
    {
        bool pairOk = true;
        for (int i = 0; i < kSlots && pairOk; ++i)
            if (!v.tex2[i])
                pairOk = ImportSlotTextureVk(dev, g_slots.shared2[i], ctx.format, ctx.extent, &v.tex2[i], &v.mem2[i], &type, &bytes, why, sizeof(why));
        if (pairOk)
            pairNow = true;
        else
        {
            for (int i = 0; i < kSlots; ++i) // (only the right-eye imports go)
            {
                if (v.tex2[i])
                    dev.fn.vkDestroyImage(dev.device, v.tex2[i], nullptr);
                if (v.mem2[i])
                    dev.fn.vkFreeMemory(dev.device, v.mem2[i], nullptr);
                v.tex2[i] = VK_NULL_HANDLE;
                v.mem2[i] = VK_NULL_HANDLE;
            }
            v.pairFailedGeneration = g_slots.generation;
            g_fsqUnusable.store(3, std::memory_order_relaxed); // (stereo.cpp goes flat -- and flat still reaches SteamVR through the colour slots)
            BPVR_ERROR("hand-off (Vulkan): the right-eye textures (generation %d) could not be imported into the game's VkDevice: %s -- pairs not "
                       "published; the colour slots stay (flat goes on)",
                       g_slots.generation, why);
        }
    }
    const bool fresh = v.generation != g_slots.generation;
    v.generation = g_slots.generation;
    if (fresh || pairNow)
        BPVR_LOG("hand-off slots imported into the game's VkDevice (generation %d): %d x %ux%u VkFormat %d = DXGI %d%s; KMT handles, dedicated "
                 "allocations, memory type %u, %llu bytes each",
                 g_slots.generation, kSlots, g_slots.desc.Width, g_slots.desc.Height, static_cast<int>(ctx.format), static_cast<int>(g_slots.desc.Format),
                 pairNow ? (fresh ? " + the right-eye textures" : " -- the right-eye textures now") : "", type, static_cast<unsigned long long>(bytes));
    return true;
}

// AER's LEFT EYE (handoff.md 4.8; EnsureEyeImages' twin): a plain device-local image on the game's device (no sharing), TRANSFER_SRC | DST,
// the presented image's extent and format; between frames it rests in TRANSFER_SRC_OPTIMAL. The right eye needs no image of its own: it
// goes straight from the swapchain into its slot texture (4 copies a pair against the D3D11 path's 5). Present thread only.
struct EyeImageVk
{
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkExtent2D extent{};
    bool written = false; // a submitted copy wrote it (TRANSFER_SRC_OPTIMAL; before, UNDEFINED) -- set at the commit
    bool failed = false;  // making it failed for this extent / format
    EyePairState pairs;   // the pairing bookkeeping, shared with PublishEyes
};
EyeImageVk g_eyeVk;

void FreeEyeImageVk(const vkhost::DeviceInfo& dev)
{
    EyeImageVk& e = g_eyeVk;
    if (e.image)
        dev.fn.vkDestroyImage(dev.device, e.image, nullptr);
    if (e.memory)
        dev.fn.vkFreeMemory(dev.device, e.memory, nullptr);
    e.image = VK_NULL_HANDLE;
    e.memory = VK_NULL_HANDLE;
    e.written = false;
    e.pairs.Reset();
}

// Made / remade on an extent or format change (the pairing reset, as EnsureEyeImages does). A swapchain recreated at the same size and
// format keeps it. False = none (a failure sets the frame-sequential unusable flag: stereo.cpp goes flat with an error line).
bool EnsureEyeImageVk(const vkhost::PublishContext& ctx)
{
    EyeImageVk& e = g_eyeVk;
    const vkhost::DeviceInfo& dev = *ctx.dev;
    if (e.format == ctx.format && e.extent.width == ctx.extent.width && e.extent.height == ctx.extent.height && (e.image || e.failed))
        return e.image != VK_NULL_HANDLE;
    if (e.image)
    {
        WaitHookIdleVk(); // (the hook's earlier submits -- any live swapchain's -- may still read or write it)
        FreeEyeImageVk(dev);
    }
    e.format = ctx.format;
    e.extent = ctx.extent;
    e.written = false;
    e.failed = false;
    e.pairs.Reset();
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = ctx.format;
    ci.extent = {ctx.extent.width, ctx.extent.height, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkResult r = dev.fn.vkCreateImage(dev.device, &ci, nullptr, &e.image);
    VkDeviceSize bytes = 0;
    if (r == VK_SUCCESS)
    {
        VkMemoryRequirements req{};
        dev.fn.vkGetImageMemoryRequirements(dev.device, e.image, &req);
        bytes = req.size;
        uint32_t type = 0xFFFFFFFFu;
        for (uint32_t i = 0; i < dev.memory.memoryTypeCount && type == 0xFFFFFFFFu; ++i)
            if ((req.memoryTypeBits & (1u << i)) && (dev.memory.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
                type = i;
        VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        dedicated.image = e.image;
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.pNext = &dedicated;
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = type;
        r = type == 0xFFFFFFFFu ? VK_ERROR_OUT_OF_DEVICE_MEMORY : dev.fn.vkAllocateMemory(dev.device, &ai, nullptr, &e.memory);
        if (r == VK_SUCCESS)
            r = dev.fn.vkBindImageMemory(dev.device, e.image, e.memory, 0);
        else
            e.memory = VK_NULL_HANDLE; // (verify round, 2026-12-30, F2: undefined after a failed allocation -- never freed below)
    }
    else
        e.image = VK_NULL_HANDLE;
    BPVR_LOG("frame-sequential (Vulkan): the left eye's image %s %ux%u (VkFormat %d, %llu bytes, device-local): %d", r == VK_SUCCESS ? "made" : "FAILED",
             ctx.extent.width, ctx.extent.height, static_cast<int>(ctx.format), static_cast<unsigned long long>(bytes), static_cast<int>(r));
    if (r != VK_SUCCESS)
    {
        FreeEyeImageVk(dev);
        e.failed = true;
        g_fsqUnusable.store(3, std::memory_order_relaxed); // (verify round, F4)
        return false;
    }
    return true;
}

// ---- recording into the present detour's command buffer ----
void BarrierVk(const vkhost::PublishContext& ctx, VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags srcAccess, VkAccessFlags dstAccess,
               VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage, uint32_t srcFamily = VK_QUEUE_FAMILY_IGNORED,
               uint32_t dstFamily = VK_QUEUE_FAMILY_IGNORED)
{
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = srcAccess;
    b.dstAccessMask = dstAccess;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = srcFamily;
    b.dstQueueFamilyIndex = dstFamily;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    ctx.dev->fn.vkCmdPipelineBarrier(ctx.cb, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

// The whole image (the presented extent): TRANSFER_SRC_OPTIMAL -> TRANSFER_DST_OPTIMAL.
void CopyWholeVk(const vkhost::PublishContext& ctx, VkImage src, VkImage dst)
{
    VkImageCopy c{};
    c.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    c.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    c.extent = {ctx.extent.width, ctx.extent.height, 1};
    ctx.dev->fn.vkCmdCopyImage(ctx.cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
}

// A slot texture: acquired from VK_QUEUE_FAMILY_EXTERNAL in UNDEFINED (all of it is written) ...
void AcquireSlotVk(const vkhost::PublishContext& ctx, VkImage slot)
{
    BarrierVk(ctx, slot, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
              VK_PIPELINE_STAGE_TRANSFER_BIT, VK_QUEUE_FAMILY_EXTERNAL, ctx.queueFamily);
}

// ... and released to it in GENERAL, the layout a D3D11-shared image is handed over in (handoff.md 5: the spec path; every release layout
// and family-transfer variant measured right).
void ReleaseSlotVk(const vkhost::PublishContext& ctx, VkImage slot)
{
    BarrierVk(ctx, slot, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_WRITE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT,
              VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, ctx.queueFamily, VK_QUEUE_FAMILY_EXTERNAL);
}

void AddKeyedVk(vkhost::PublishContext& ctx, VkDeviceMemory memory)
{
    if (ctx.keyedCount < vkhost::kMaxKeyedMemories)
        ctx.keyed[ctx.keyedCount++] = memory;
}

// What this frame's recording publishes once the submit went in (CommitPublishVk). Present thread only.
struct PendingVk
{
    int slot = -1;     // the slot claimed this frame (Writing)
    bool pair = false; // ... for a pair: both its textures written
    FrameStamp stamp;  // the stamp it is published with
    int eye = -1;      // the eye copied into the AER eye image (0: the left), counted as held there only once submitted
    FrameStamp eyeStamp;
};
PendingVk g_pendingVk;

// The slot's D3D11 descriptor from the presented image (ClaimSlotLocked's input; it sets usage, binds and the keyed mutex itself).
bool SlotDescVk(const vkhost::PublishContext& ctx, D3D11_TEXTURE2D_DESC* desc)
{
    const DXGI_FORMAT format = DxgiFormatOfVk(ctx.format);
    if (format == DXGI_FORMAT_UNKNOWN)
    {
        static bool logged = false;
        if (!logged)
        {
            logged = true;
            BPVR_ERROR("hand-off (Vulkan): the swapchain's VkFormat %d has no D3D11 slot format in this build -- no hand-off", static_cast<int>(ctx.format));
        }
        g_fsqUnusable.store(3, std::memory_order_relaxed); // (verify round, F4: e.g. the game's HDR format 58 -- not "the right-eye textures")
        return false;
    }
    *desc = D3D11_TEXTURE2D_DESC{};
    desc->Width = ctx.extent.width;
    desc->Height = ctx.extent.height;
    desc->MipLevels = 1;
    desc->ArraySize = 1;
    desc->Format = format;
    desc->SampleDesc.Count = 1;
    desc->Usage = D3D11_USAGE_DEFAULT;
    return true;
}

// PublishFrame's twin: the presented image -- a flat frame, or two views side by side -- whole into a free slot (no aux in this host).
// False = nothing recorded (no free slot -- counted dropped inside the claim, as in GRB.exe -- or no imports).
bool PublishFrameVk(vkhost::PublishContext& ctx, ID3D11Device* device, const FrameStamp& stamp)
{
    if (!g_connected.load())
        return false;
    D3D11_TEXTURE2D_DESC desc;
    if (!SlotDescVk(ctx, &desc))
        return false;
    const D3D11_TEXTURE2D_DESC noAux{};
    const bool importsGo = ImportsGoVk(device, desc, false);
    int slot = -1;
    {
        std::lock_guard<std::mutex> lock(g_slots.mutex);
        if (importsGo)
            FreeSlotImportsVkLocked(*ctx.dev);
        slot = ClaimSlotLocked(device, desc, false, noAux, false);
        if (slot >= 0 && !SyncVkSlotsLocked(ctx))
        {
            g_slots.state[slot] = SlotState::Free;
            slot = -1;
        }
    }
    if (slot < 0)
        return false;
    const VkImage target = g_slotsVk.tex[slot];
    AcquireSlotVk(ctx, target);
    CopyWholeVk(ctx, ctx.image, target);
    ReleaseSlotVk(ctx, target);
    AddKeyedVk(ctx, g_slotsVk.mem[slot]);
    g_pendingVk.slot = slot;
    g_pendingVk.pair = false;
    g_pendingVk.stamp = stamp;
    g_pendingVk.stamp.fsAuxValid = false;
    return true;
}

// PublishFramePair's twin (handoff.md 4.8, the right eye's frame): one slot's two textures in the same submit -- the right eye straight
// from the presented image into the right-eye texture, the left eye from the eye image into the slot's texture; acquireCount 2 /
// releaseCount 2 in the submit (probe 'aer': 600/600 pairs right). False = nothing recorded.
// (verify round, 2026-12-30, e2e defect 1: the right-eye texture is NOT always back at key 0 -- a worker that couldn't open the right-eye
// textures, SyncOwnSlotsLocked, frees the slot with it left at key 1 -- and a refused two-memory submit isn't harmless: NVIDIA 621.01 then
// leaves the memories listed before the unavailable one acquired by the Vulkan side, D3D11 gets neither key, every later submit on the
// slot fails with -3 and the hand-off was dead for the session, flat frames included (e2e run J; test\probe_refuse.cpp). So both keys are
// brought to 0 from the slot device before anything is recorded, and the right eye's memory is listed first.)
bool PublishFramePairVk(vkhost::PublishContext& ctx, ID3D11Device* device, VkImage left, const FrameStamp& stamp)
{
    if (!g_connected.load())
        return false;
    D3D11_TEXTURE2D_DESC desc;
    if (!SlotDescVk(ctx, &desc))
        return false;
    const D3D11_TEXTURE2D_DESC noAux{};
    const bool importsGo = ImportsGoVk(device, desc, true);
    int slot = -1;
    {
        std::lock_guard<std::mutex> lock(g_slots.mutex);
        if (importsGo)
            FreeSlotImportsVkLocked(*ctx.dev);
        slot = ClaimSlotLocked(device, desc, false, noAux, true);
        if (g_slots.pairFailed) // (not made for these slots -- stereo.cpp goes flat, TakeFrameSeqUnusable)
            g_fsqUnusable.store(1, std::memory_order_relaxed);
        if (slot >= 0 && (!SyncVkSlotsLocked(ctx) || !g_slotsVk.tex2[slot]))
        {
            g_slots.state[slot] = SlotState::Free;
            slot = -1;
        }
    }
    if (slot < 0)
    {
        g_fsqSlotDrops.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // (verify round, 2026-12-30, e2e defect 1 -- the verified fix, e2e\fix_defect1.diff, runs J2 / G2: 58 right-eye textures left at key 1,
    // 0 refused, 295 pairs) No key that isn't at 0 reaches the pair's submit: each texture, the right eye's first, at key 0 -- or at key 1 and
    // handed back to key 0 from the slot device, PublishFramePair's "taken at key 1 too" (the slot is Writing: nothing else holds its keys).
    // Two CPU keyed-mutex round trips a pair on the slot device (hook 0.106 ms a frame in J2, against 0.07-0.08). A texture at NEITHER key is
    // held by the Vulkan side after a submit that failed: that slot is taken out of the rotation until the next remake (the e2e report's
    // optional hardening; CommitPublishVk does the same after a failed submit) instead of being re-claimed and failing every frame.
    {
        IDXGIKeyedMutex* const kms[2] = {g_slots.km2[slot], g_slots.km[slot]};
        for (IDXGIKeyedMutex* km : kms)
        {
            if (km && (km->AcquireSync(0, 0) == S_OK || km->AcquireSync(1, 0) == S_OK))
            {
                km->ReleaseSync(0);
                continue;
            }
            {
                std::lock_guard<std::mutex> lock(g_slots.mutex);
                if (!km)
                    g_slots.state[slot] = SlotState::Free; // (no keyed mutex: only this frame dropped)
                // else: left Writing -- neither ClaimSlotLocked nor the worker takes it; the next remake makes new textures, all Free
                ++g_slots.dropped; // (as PublishFramePair counts a pair that couldn't be written)
            }
            if (km)
                RetireSlotVk(); // (re-review: the remake that brings it back, at the next claim once due)
            g_fsqSlotDrops.fetch_add(1, std::memory_order_relaxed);
            static int lines = 0;
            if (km && lines++ < 10)
                BPVR_ERROR("hand-off (Vulkan): slot %d's %s texture answers neither key from the slot device -- held by the Vulkan side after a "
                           "failed submit: the slot is out of the rotation until the slots are remade",
                           slot, km == g_slots.km2[slot] ? "right-eye" : "left-eye");
            return false;
        }
    }
    const VkImage leftSlot = g_slotsVk.tex[slot], rightSlot = g_slotsVk.tex2[slot];
    AcquireSlotVk(ctx, rightSlot);
    AcquireSlotVk(ctx, leftSlot);
    CopyWholeVk(ctx, ctx.image, rightSlot);
    CopyWholeVk(ctx, left, leftSlot);
    ReleaseSlotVk(ctx, rightSlot);
    ReleaseSlotVk(ctx, leftSlot);
    AddKeyedVk(ctx, g_slotsVk.mem2[slot]); // (verify round, e2e defect 1: the right eye -- the one a worker can leave at key 1 -- listed first)
    AddKeyedVk(ctx, g_slotsVk.mem[slot]);
    g_pendingVk.slot = slot;
    g_pendingVk.pair = true;
    g_pendingVk.stamp = stamp;
    g_pendingVk.stamp.twoTextures = true;
    g_pendingVk.stamp.fsAuxValid = false;
    return true;
}

// Stereo method 3 (both eyes a frame) has no Vulkan twin yet: its right eye is our second output O2's final colour target, which here is
// a VkImage needing image and layout tracking (handoff.md 4.3). Each such frame counts as one without a usable right eye, exactly as
// BeginBothEyes counts it, so after 30 in a row TakeSecondImageUnusable makes stereo.cpp fall back to one eye a frame (AER) for the
// session; until then the frames aren't handed over (as BeginBothEyes' failures aren't shown).
void BothEyesUnavailableVk()
{
    std::lock_guard<std::mutex> lock(g_second.m);
    ++g_second.bothNoSource;
    if (g_second.bothConsecutive == 30)
    {
        BPVR_LOG("frame-sequential both eyes: no right-eye image in the Vulkan build yet (O2's image is a VkImage) for %d frames -- one eye a "
                 "frame from here",
                 g_second.bothConsecutive);
        g_secondUnusable.store(1, std::memory_order_relaxed);
    }
    ++g_second.bothConsecutive;
}
} // namespace

// SCOPE RENDER IN THE VULKAN HOST (vkscope.h, 2026-12-30): the hand-off's slot device, KMT import and format map for the scope window's
// shared texture. Present thread (the slot device is made there).
ID3D11Device* SlotDeviceForVk(const vkhost::DeviceInfo& dev) { return SlotDeviceVk(dev); }

bool ImportSharedTextureVk(const vkhost::DeviceInfo& dev, HANDLE handle, VkFormat format, VkExtent2D extent, VkImage* image, VkDeviceMemory* memory,
                           char* why, size_t whySize)
{
    uint32_t type = 0;
    VkDeviceSize bytes = 0;
    return ImportSlotTextureVk(dev, handle, format, extent, image, memory, &type, &bytes, why, whySize);
}

DXGI_FORMAT DxgiFormatForVk(VkFormat format) { return DxgiFormatOfVk(format); }

bool PublishEyesVk(vkhost::PublishContext& ctx, const FrameStamp& stamp)
{
    if (g_pendingVk.slot >= 0 || g_pendingVk.eye >= 0)
        CommitPublishVk(false); // (a claim never committed: handed back first)
    if (!ctx.dev || !ctx.cb || !ctx.image || !ctx.extent.width || !ctx.extent.height)
        return false;
    ID3D11Device* device = SlotDeviceVk(*ctx.dev);
    // FRAME SYNTHESIS (fs.h): the Present's bookkeeping, the slot device standing in for the game's (its shared-format test texture is made
    // on it once, so the worker's R32_FLOAT decision is made as in GRB.exe; synthesis itself is off in this host -- fs.cpp Wanted)
    fs::OnPresent(device, stamp, ctx.extent.width, ctx.extent.height);
    if (!device)
        return false;
    if (stamp.stereo && stamp.bothEyes)
    {
        BothEyesUnavailableVk();
        return false;
    }
    // FRAME-SEQUENTIAL (PublishEyes' path): one eye, the whole presented image. The left eye -> the eye image; the right eye of a matched
    // pair -> both into one slot; the window keeps the left eye. A full-frame stamp without an eye (no head pose yet) isn't shown.
    if (stamp.stereo && stamp.fullFrame)
    {
        if (stamp.eye < 0 || stamp.eye > 1 || !EnsureEyeImageVk(ctx))
            return false;
        EyeImageVk& ei = g_eyeVk;
        CountEyePresented(stamp.eye);
        if (stamp.eye == 0)
        {
            // the left eye whole into the eye image: no slot, no keyed mutex (the window already shows the left eye)
            BarrierVk(ctx, ei.image, ei.written ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                      ei.written ? VK_ACCESS_TRANSFER_READ_BIT : 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                      VK_PIPELINE_STAGE_TRANSFER_BIT);
            CopyWholeVk(ctx, ctx.image, ei.image);
            BarrierVk(ctx, ei.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                      VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            g_pendingVk.eye = 0;
            g_pendingVk.eyeStamp = stamp;
            return true;
        }
        bool recorded = false;
        FrameStamp m;
        if (ei.pairs.PairFor(stamp, &m)) // (only a written eye image is ever paired: have[0] is set at the commit)
            recorded = PublishFramePairVk(ctx, device, ei.image, m);
        else
            g_fsqBroken.fetch_add(1, std::memory_order_relaxed);
        ei.pairs.have[0] = false;
        if (ei.pairs.tvLeft)
        {
            // the window / TV keeps showing the left eye, the latest one (PublishEyes' copy back over the back buffer): after the right
            // eye was copied out of the presented image, the eye image over it
            if (ctx.canWriteImage)
            {
                BarrierVk(ctx, ctx.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT,
                          VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
                CopyWholeVk(ctx, ei.image, ctx.image);
                ctx.imageLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                recorded = true;
            }
            else
            {
                static bool logged = false;
                if (!logged)
                {
                    logged = true;
                    BPVR_LOG("frame-sequential (Vulkan): the swapchain has no TRANSFER_DST -- the window shows both eyes in turn (the headset is "
                             "unaffected)");
                }
            }
        }
        return recorded;
    }
    if (stamp.stereo && stamp.eye >= 0)
    {
        NoteHalfEyeStamp();
        return false;
    }
    return PublishFrameVk(ctx, device, stamp);
}

void CommitPublishVk(bool submitted)
{
    PendingVk& p = g_pendingVk;
    if (p.eye >= 0 && submitted)
    {
        g_eyeVk.written = true;
        g_eyeVk.pairs.Wrote(p.eye, p.eyeStamp);
    }
    if (p.slot >= 0)
    {
        const int slot = p.slot;
        int repaired = 0;
        bool stuck = false;
        if (!submitted)
        {
            // A refused submit (VK_TIMEOUT: a key wasn't at 0) -- what the D3D11 path's "taken at key 1 too" covers: a texture left at
            // key 1 is handed back to key 0 from the slot device (CPU side, no GPU work), so the slot can be written again. Nothing else
            // holds a Writing slot's keys. (A submit never tried left them at 0: nothing to do.)
            // (verify round, 2026-12-30, e2e defect 1's optional hardening: a texture that answers NEITHER key is held by the Vulkan side
            // -- a failed acquire of several memories leaves those listed before the unavailable one acquired, NVIDIA 621.01, and every
            // later submit on it fails with -3. Freed, the slot would be re-claimed first every frame and fail every time: it is taken out
            // of the rotation instead -- left Writing, which neither ClaimSlotLocked nor the worker takes -- until the next remake makes
            // new textures, all Free. PublishFramePairVk keeps such a key out of a pair; this is for whatever else fails.)
            IDXGIKeyedMutex* mutexes[2] = {g_slots.km[slot], p.pair ? g_slots.km2[slot] : nullptr};
            for (IDXGIKeyedMutex* km : mutexes)
            {
                if (!km)
                    continue;
                if (km->AcquireSync(1, 0) == S_OK)
                {
                    km->ReleaseSync(0);
                    ++repaired;
                }
                else if (km->AcquireSync(0, 0) == S_OK)
                    km->ReleaseSync(0);
                else
                    stuck = true;
            }
        }
        {
            std::lock_guard<std::mutex> lock(g_slots.mutex);
            if (submitted)
            {
                g_slots.state[slot] = SlotState::Published;
                g_slots.seq[slot] = g_slots.nextSeq++;
                g_slots.stamp[slot] = p.stamp;
                if (p.pair)
                    g_fsqPairs.fetch_add(1, std::memory_order_relaxed);
            }
            else
            {
                if (!stuck)
                    g_slots.state[slot] = SlotState::Free; // (stuck: left Writing, out of the rotation until the next remake -- above)
                if (p.pair) // (counted as PublishFramePair counts its failures; PublishFrame's aren't)
                {
                    ++g_slots.dropped;
                    g_fsqSlotDrops.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
        static bool first = true;
        if (submitted && first)
        {
            first = false;
            BPVR_LOG("hand-off (Vulkan): the first frame handed to SteamVR -- slot %d, %s, %ux%u", slot,
                     p.pair ? "a frame-sequential pair (two textures)" : p.stamp.stereo ? "a stereo frame (one texture)" : "a flat frame (one texture)",
                     g_slots.desc.Width, g_slots.desc.Height);
        }
        static int repairLines = 0;
        if (repaired && repairLines++ < 20)
            BPVR_LOG("hand-off (Vulkan): a refused submit left %d of slot %d's textures at key 1 -- handed back to key 0 from the slot device", repaired,
                     slot);
        static int stuckLines = 0;
        if (stuck && stuckLines++ < 10)
            BPVR_ERROR("hand-off (Vulkan): after a failed submit, a texture of slot %d answers neither key from the slot device -- held by the Vulkan "
                       "side: the slot is out of the rotation until the slots are remade",
                       slot);
        if (stuck)
            RetireSlotVk(); // (re-review: the remake that brings it back, at the next claim once due)
    }
    p = PendingVk{};
}

void ReleaseVulkan(const vkhost::DeviceInfo& dev)
{
    if (g_pendingVk.slot >= 0 || g_pendingVk.eye >= 0)
        CommitPublishVk(false);
    {
        std::lock_guard<std::mutex> lock(g_slots.mutex);
        FreeSlotImportsVkLocked(dev);
        g_slotsVk.failedGeneration = -1;
        g_slotsVk.pairFailedGeneration = -1; // (verify round, 2026-12-30: F1's own flag, as its colour twin)
    }
    FreeEyeImageVk(dev);
    g_eyeVk.format = VK_FORMAT_UNDEFINED;
    g_eyeVk.extent = VkExtent2D{};
    g_eyeVk.failed = false;
}

} // namespace bpvr::vr
