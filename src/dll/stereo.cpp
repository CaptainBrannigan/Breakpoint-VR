#include "stereo.h"

#include "crashlog.h"
#include "game.h"
#include "log.h"
#include "settings.h"
#include "postfx.h"
#include "taa.h"
#include "vr_input.h"

#include "../vr/bp_math.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>

namespace bpvr::stereo {
namespace {

using namespace bpvr::game;

std::atomic<bool> g_gateActive{false};
// WORLD TO TRACKING (BODY SLOTS' view): this frame's controller placement, to invert (FrameState).
std::mutex g_w2tMutex;
Quat g_w2tPlace{};
Vec3 g_w2tHmd{};
double g_w2tOrigin[3] = {};
double g_w2tPlayer[3] = {}; // (the player's place read with it: WorldToTrackingRel)
bool g_w2tHavePlayer = false;
unsigned long long g_w2tTick = 0;
std::atomic<bool> g_buildOk{false}; // VR only starts on the build the offsets come from
std::atomic<unsigned long long> g_lastCallbackMs{0};
std::atomic<long long> g_callbacks{0};
bool g_fallbackLogged = false;
// LOADING (2026-11-24, second test: the loading screen came out split, a different half in each eye). The player
// camera can stay "active" through a level load while the game draws its loading screen once across the window. Either
// sign means loading, and frames go to the flat headset screen meanwhile (the views stay set up):
//  - the camera update stopped writing the main view (g_cameraStale);
//  - the game presents but its frame sync (our callback) stopped.
std::atomic<bool> g_cameraStale{false};
std::atomic<bool> g_loading{false};
// The back buffer's size (Present), for sizing the engine's output to it when the buffer is larger than the window.
std::atomic<unsigned> g_backBufferW{0}, g_backBufferH{0};
// The frustum each view renders ([0] main, [1] second; hl, hr, vb, vt in tangents, up-positive), written by the frame
// callback with each eye; read by suntiles.cpp while the render side builds that frame (TAA showed the render side
// always works on the latest callback's eye).
std::atomic<float> g_viewFrustum[2][4];
std::atomic<bool> g_viewFrustumAer{false};
std::atomic<unsigned long long> g_viewFrustumAt{0};
bool g_disabled = false; // an engine call faulted: stereo off for the session

// Frame callback.
using Slot10Fn = bool (*)(void* self);
Slot10Fn g_originalSlot10 = nullptr;
uintptr_t* g_shadowVtable = nullptr; // [0] = RTTI locator copy, [1..] = slots
constexpr int kShadowSlots = 24;

// Stereo state (game thread, or the Present thread in the fallback).
std::mutex g_stateMutex;
bool g_setup = false;
uintptr_t g_main = 0, g_output = 0, g_scene = 0, g_view2 = 0;
int g_savedMainMode = 0, g_savedSceneMode = 0;
// The main view's projection fields, restored when stereo stops (GRB.exe+60BAE0, the projection builder).
float g_savedAspectScale = 1.0f, g_savedOffCenter[2] = {0, 0}, g_savedMinAspect = 1.7778f;
bool g_haveRef = false;
bool g_hbViewReset = false; // (HEAD BONE VIEW: the view's neutral against the animated head taken again -- the recenter)
float g_refYaw = 0.0f;
Vec3 g_refPos;

// Stamps of the last frames, for the Present that shows them.
struct StampEntry
{
    uint64_t frame = 0;
    vr::FrameStamp stamp;
};
std::mutex g_stampMutex;
StampEntry g_stamps[8];
uint64_t g_frame = 0;

bool GuardedSceneRendererFirstInit(uintptr_t view);
bool g_aerSkipping = false; // alternating eye has a view's skip flag (+0x92) set
bool g_view2Primary = false; // AddView counted it in the output's +0x58
bool g_jitterForced = false;      // the main view's TAA jitter flag is held off (AA off)
unsigned char g_savedMainJitter = 1;

float YawOf(const Vec3& forward) { return std::atan2(-forward.x, forward.y); }

struct ViewPose
{
    double pos[3];
    Vec3 right, forward, up;
};

bool ReadViewPose(uintptr_t view, ViewPose* p)
{
    float rows[12];
    if (!ReadBytes(view + kViewPose, p->pos, sizeof(p->pos)) || !ReadBytes(view + kViewPose + 0x20, rows, sizeof(rows)))
        return false;
    p->right = V3(rows[0], rows[1], rows[2]);
    p->forward = V3(rows[4], rows[5], rows[6]);
    p->up = V3(rows[8], rows[9], rows[10]);
    return true;
}

// Position and the three rows' xyz, in both pose blocks; the w components stay the engine's.
void WriteViewPose(uintptr_t view, const double pos[3], const Vec3& right, const Vec3& forward, const Vec3& up)
{
    const Vec3* rows[3] = {&right, &forward, &up};
    for (uintptr_t block : {kViewPose, kViewPose2})
    {
        WriteBytes(view + block, pos, sizeof(double) * 3);
        for (int r = 0; r < 3; ++r)
        {
            float xyz[3] = {rows[r]->x, rows[r]->y, rows[r]->z};
            WriteBytes(view + block + 0x20 + 0x10 * r, xyz, sizeof(xyz));
        }
    }
}

// Engine calls with a fault guard: a fault disables stereo instead of taking the game down.
bool GuardedAddView(uintptr_t output, uintptr_t view, uintptr_t handleAddress)
{
    __try
    {
        AddView(output, view);
        SetCamera(view, handleAddress);
        UpdateMatrices(view);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

bool GuardedCreateView(uintptr_t* out)
{
    __try
    {
        *out = CreateView();
        return *out != 0;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

bool GuardedUpdateMatrices(uintptr_t a, uintptr_t b)
{
    __try
    {
        UpdateMatrices(a);
        UpdateMatrices(b);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

bool GuardedSetOutputSize(uintptr_t output, float w, float h)
{
    __try
    {
        SetOutputSize(output, w, h);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

void SetRect(uintptr_t view, float x, float w, float h = 1.0f)
{
    float rect[4] = {x, 0.0f, w, h};
    WriteBytes(view + kViewRect, rect, sizeof(rect));
}

// FLAT AT WINDOW SIZE (2026-11-27, user: menus drop the frame rate a lot at render scale 2.0). Flat, the engine renders
// the main view over the whole 7680x4320 back buffer. Writing the game's resolution scale (display float +0xB0, 0.5)
// changed nothing live: the engine only reads it when it builds its targets. But the view's own rectangle sizes its
// render (stereo's half-width eyes render 3840x4320). So while stereo is off, the main view takes the top-left
// 1 / render scale of the output in both directions -- the window's own size, still 16:9 -- and the headset's flat
// screen shows only that region (vr::SetScreenRegion). Stereo setup sets its own rectangles; leaving, the whole output.
// Called every Present: rewrites the rectangle only when the game changed it.
// LIVE (2026-11-27, first version): the rectangle alone did nothing -- the render stayed 7680x4320 and the menu UI drew
// full size, so the cropped screen cut it off. A view in viewport mode 0 fills the output whatever its rectangle
// (ComputeViewport GRB.exe+605CC0); mode 4 keeps the rectangle, and with the scene in mode 4 too ([output+0x30]+0x1B4)
// the engine drew the scene AND the HUD only into the rectangle (the split-screen test, 2026-11-05). Stereo sets both
// to 4 for its half-width eyes. So flat now does the same; the game's own modes come back when the setting goes off.
void FlatViewRect(bool flat)
{
    static bool applied = false;
    static int savedView = 0, savedScene = 0; // the game's own modes (stereo's own save/restore may hand 4 back)
    const float scale = settings::gActiveRenderScale;
    const bool want = flat && settings::kFlatAtWindowSize && scale > 1.001f;
    uintptr_t camSys = 0, main = 0, output = 0, scene = 0;
    if (!Read(Base() + kCamSys, &camSys) || !camSys || !Read(camSys + 0x68, &main) || !main || !Read(Base() + kMainOutput, &output) ||
        !output || !Read(output + kOutputScene, &scene) || !scene)
        return;
    const float f = 1.0f / scale;
    if (want)
    {
        int viewMode = 0, sceneMode = 0;
        Read(main + kViewMode, &viewMode);
        Read(scene + 0x1B4, &sceneMode);
        if (viewMode != 4)
        {
            savedView = viewMode;
            Write(main + kViewMode, 4);
        }
        if (sceneMode != 4)
        {
            savedScene = sceneMode;
            Write(scene + 0x1B4, 4);
        }
        float rect[4] = {};
        ReadBytes(main + kViewRect, rect, sizeof(rect));
        if (rect[0] != 0.0f || rect[1] != 0.0f || rect[2] != f || rect[3] != f)
            SetRect(main, 0.0f, f, f);
        if (!applied)
        {
            applied = true;
            vr::SetScreenRegion(f, f);
            BPVR_LOG("flat at window size: the main view renders the top-left %.2f x %.2f of the back buffer", f, f);
        }
    }
    else if (applied)
    {
        applied = false;
        if (flat)
        {
            // Turned off while flat: the whole output and the game's own modes again. (Going to stereo, its setup sets
            // its own rectangles and modes.)
            SetRect(main, 0.0f, 1.0f, 1.0f);
            Write(main + kViewMode, savedView);
            Write(scene + 0x1B4, savedScene);
        }
        vr::SetScreenRegion(1.0f, 1.0f);
        BPVR_LOG("flat at window size: off (%s)", flat ? "setting" : "stereo");
    }
}

// Under g_stateMutex.
// CAMERA STEER (settings::kCameraFollowsHead; 2026-12-10). The view turns with our own yaw W (the controller's turn
// stick at kTurnSpeedDeg, plus any jump of the game camera over 45 deg in a frame: respawn, scene cut); the game camera
// is steered by the virtual right stick (hooks.cpp asks CameraSteer) toward the head's yaw / pitch:
//   stick = sign * (dead zone 0.25 + 0.75 * min(1, |error| / 25 deg)), engaged past 1.5 deg, released under 0.5 deg.
// The stick's direction per axis is checked live: over 0.4 s windows of steady steering, a camera that moved the wrong
// way flips that axis; one that didn't move in 3 windows in a row means the game holds the camera -- the view then
// follows the game camera as before (W = its yaw) for 3 s, and steering is tried again.
struct CamSteer
{
    bool active = false;
    float W = 0.0f;
    float prevCamYaw = 0.0f;
    bool havePrev = false;
    float flip[2] = {1.0f, 1.0f};     // yaw, pitch: the stick's direction (found live)
    bool engaged[2] = {};
    float winStartErr[2] = {}, winCam[2] = {}, winStartCam[2] = {};
    float winTime[2] = {};
    int still[2] = {};
    unsigned long long holdUntil = 0; // the game holds the camera until then
    unsigned long long lastFlip[2] = {}; // when the stick direction last flipped (a flip back soon after = momentum)
    float out[2] = {};
};
CamSteer g_steer;
std::atomic<float> g_steerX{0.0f}, g_steerY{0.0f};
std::atomic<unsigned long long> g_steerTick{0};

void TeardownLocked(const char* why)
{
    if (!g_setup)
        return;
    g_steer = CamSteer{}; // (CAMERA STEER: the right stick back to the player)
    g_steerTick.store(0);
    if (g_jitterForced)
    {
        Write<unsigned char>(g_main + 0x97, g_savedMainJitter); // flat again: the main view's TAA jitter is the game's
        g_jitterForced = false;
    }
    if (g_aerSkipping)
    {
        Write<unsigned char>(g_main + kViewSkip, 0); // alternating eye: the main view renders again
        Write<unsigned char>(g_view2 + kViewSkip, 0);
        g_aerSkipping = false;
    }
    uintptr_t output = 0, camSys = 0, main = 0;
    Read(Base() + kMainOutput, &output);
    if (Read(Base() + kCamSys, &camSys) && camSys)
        Read(camSys + 0x68, &main);
    if (output == g_output && main == g_main)
    {
        unsigned short count = 0;
        uintptr_t views = 0, second = 0;
        Read(g_output + kOutputCount, &count);
        Read(g_output + kOutputViews, &views);
        if (count == 2 && views && Read(views + 8, &second) && second == g_view2)
        {
            Write<unsigned short>(g_output + kOutputCount, 1);
            if (g_view2Primary)
            {
                int primaries = 0;
                if (Read(g_output + 0x58, &primaries) && primaries > 0)
                    Write(g_output + 0x58, primaries - 1);
                g_view2Primary = false;
            }
        }
        SetRect(g_main, 0.0f, 1.0f);
        Write(g_main + kViewMode, g_savedMainMode);
        Write(g_scene + 0x1B4, g_savedSceneMode);
        Write(g_main + kViewAspectScale, g_savedAspectScale);
        WriteBytes(g_main + kViewOffCenter, g_savedOffCenter, sizeof(g_savedOffCenter));
        Write(g_main + kViewMinAspect, g_savedMinAspect);
        GuardedUpdateMatrices(g_main, g_main);
    }
    else
        g_view2 = 0; // its output went away with it; not ours to touch any more
    g_cameraStale.store(false);
    g_setup = false;
    crashlog::SetNote("stereo off");
    BPVR_LOG("stereo off (%s)", why);
}

// Under g_stateMutex.
bool SetupLocked(const GateInputs& gate)
{
    static unsigned long long nextLog = 0;
    const unsigned long long now = GetTickCount64();
    const uintptr_t main = gate.mainView, output = gate.mainOutput;
    uintptr_t scene = 0, views = 0;
    unsigned short count = 0;
    unsigned capacity = 0;
    if (!Read(output + kOutputScene, &scene) || !scene || !Read(output + kOutputViews, &views) || !views ||
        !Read(output + kOutputCount, &count) || !Read(output + kOutputCapacity, &capacity))
        return false;
    capacity &= 0x3FFF;
    if (count != 1 || capacity < 2)
    {
        if (now >= nextLog)
        {
            nextLog = now + 5000;
            BPVR_LOG("stereo waits: main output has %u views, capacity %u (needs 1 and room for 2)", count, capacity);
        }
        return false;
    }
    if (g_view2 == 0 && !GuardedCreateView(&g_view2))
    {
        BPVR_ERROR("stereo: creating the second view FAILED: stereo off for this session");
        g_view2 = 0;
        g_disabled = true;
        return false;
    }
    Read(main + kViewMode, &g_savedMainMode);
    Read(scene + 0x1B4, &g_savedSceneMode);
    Read(main + kViewAspectScale, &g_savedAspectScale);
    ReadBytes(main + kViewOffCenter, g_savedOffCenter, sizeof(g_savedOffCenter));
    Read(main + kViewMinAspect, &g_savedMinAspect);

    unsigned char params[0x18], pose[0xA0];
    ReadBytes(main + kViewNearFarFov, params, sizeof(params));
    ReadBytes(main + kViewPose, pose, sizeof(pose));
    WriteBytes(g_view2 + kViewNearFarFov, params, sizeof(params));
    WriteBytes(g_view2 + kViewPose, pose, sizeof(pose));
    Write<uintptr_t>(g_view2 + kViewFollow, 0);

    Write(scene + 0x1B4, 4);
    Write(main + kViewMode, 4);
    Write(g_view2 + kViewMode, 4);
    SetRect(main, 0.0f, 0.5f);
    // TAA: both eyes the same size. (The first ghost workaround, a right eye 2 rows shorter so the renderer's
    // size-keyed target pool stopped handing the TAA history over, was superseded by taa.cpp's per-eye history and
    // removed 2026-11-26.)
    SetRect(g_view2, 0.5f, 0.5f);
    // The second view is marked primary like the main one: tested 2026-11-25 (no visible change in two-view) and
    // the setting the AER configuration was tuned and fixed with (2026-11-26); the toggle was removed.
    // The pointer goes into the free slot first, so the renderer never sees an empty entry once the count grows.
    g_view2Primary = true;
    Write<unsigned char>(g_view2 + kViewPrimary, 1);
    Write(views + 8, g_view2);
    if (!GuardedAddView(output, g_view2, main + kViewHandle))
    {
        BPVR_ERROR("stereo: AddView FAILED: stereo off for this session");
        Write<unsigned short>(output + kOutputCount, 1);
        SetRect(main, 0.0f, 1.0f);
        Write(main + kViewMode, g_savedMainMode);
        Write(scene + 0x1B4, g_savedSceneMode);
        g_disabled = true;
        return false;
    }
    // The scene renderer's first-time setup for the second view, once per view (without it the pause menu crashed).
    static uintptr_t initDoneFor = 0;
    bool firstInit = false;
    if (initDoneFor != g_view2)
    {
        firstInit = GuardedSceneRendererFirstInit(g_view2);
        initDoneFor = g_view2;
    }
    g_main = main;
    g_output = output;
    g_scene = scene;
    g_setup = true;
    g_haveRef = false; // recentre on the first head pose
    crashlog::SetNote("stereo on");
    float size[2] = {};
    ReadBytes(output + kOutputSize, size, sizeof(size));
    BPVR_LOG("stereo ON: main view %p + second view %p on output %p (%.0fx%.0f, %.0f px per eye), first-time setup %s, primary %s",
             reinterpret_cast<void*>(main), reinterpret_cast<void*>(g_view2), reinterpret_cast<void*>(output), size[0], size[1],
             size[0] * 0.5f, initDoneFor == g_view2 && !firstInit ? "done before" : firstInit ? "run" : "FAULTED",
             g_view2Primary ? "yes" : "no");
    return true;
}

void PushStamp(const vr::FrameStamp& s)
{
    std::lock_guard<std::mutex> lock(g_stampMutex);
    ++g_frame;
    StampEntry& e = g_stamps[g_frame % 8];
    e.frame = g_frame;
    e.stamp = s;
}

// The eye point: the head point (game::PlayerHeadPoint: the head cluster's centroid in the animation instance's global
// pose: the bone named Head), then kEyeForward ahead (horizontally, where the view faces) and kEyeUp up.
// Guards, all relative to the player's position so walking never trips them:
//  - a jump of more than 0.3 m from the last frame is held off for up to 3 frames (a torn read while the animation
//    job writes the pose);
//  - a frame without the skeleton keeps the last head offset for up to 0.5 s, so the view never drops to the
//    third-person camera for a frame.
// HAND REBASE (game.cpp): the raw head point (the player's position + the head's offset, before the eye offsets) of
// the last HeadAnchor -- the hands are sent as offsets from it.
double g_headRawWorld[3] = {};

bool HeadAnchor(const Vec3& viewForward, double out[3])
{
    static bool loggedMissing = false;
    static double lastRel[3] = {};
    static unsigned long long lastGood = 0;
    static int heldFrames = 0;
    const GateInputs gate = ReadGate();
    double player[3];
    if (!gate.localPlayer || !ReadBytes(gate.localPlayer + 0x20, player, sizeof(player)))
        return false;
    // The head point: the instance's global pose (animated) when there is one, else the found pose (game.cpp).
    double head[3] = {};
    const char* source = "";
    const bool used = PlayerHeadPoint(gate.localPlayer, -1, head, &source); // (the bone named Head: game.cpp)
    static const char* loggedSource = nullptr;
    static unsigned long long nextHeightLog = 0;
    const unsigned long long now = GetTickCount64();
    if (used && source != loggedSource)
    {
        loggedSource = source;

        BPVR_LOG("first person: eyes at %s, %.2f m above the player's position", source, head[2] - player[2]);
    }
    // Every 5 s: the head's height above the player's position, so the log shows it following crouch / prone.
    if (used && now >= nextHeightLog)
    {
        nextHeightLog = now + 5000;
        BPVR_DETAIL("first person: head %.2f m above the player's position, %.2f m out from it", head[2] - player[2],
                 std::hypot(head[0] - player[0], head[1] - player[1]));
    }
    const bool recent = lastGood != 0 && now - lastGood < 500;
    double rel[3];
    if (used)
    {
        for (int k = 0; k < 3; ++k)
            rel[k] = head[k] - player[k];
        const double jump = std::sqrt((rel[0] - lastRel[0]) * (rel[0] - lastRel[0]) + (rel[1] - lastRel[1]) * (rel[1] - lastRel[1]) +
                                      (rel[2] - lastRel[2]) * (rel[2] - lastRel[2]));
        if (recent && jump > 0.3 && heldFrames < 3)
        {
            ++heldFrames;
            memcpy(rel, lastRel, sizeof(rel));
        }
        else
        {
            if (heldFrames >= 3)
                BPVR_LOG("first person: the head moved %.2f m in a frame and stayed there: following it", jump);
            heldFrames = 0;
            memcpy(lastRel, rel, sizeof(rel));
            lastGood = now;
        }
        loggedMissing = false;
    }
    else if (recent)
        memcpy(rel, lastRel, sizeof(rel));
    else
    {
        if (!loggedMissing)
            BPVR_LOG("first person: no player skeleton yet, eyes stay on the game camera");
        loggedMissing = true;
        return false;
    }
    Vec3 f = V3(viewForward.x, viewForward.y, 0.0f);
    if (!Normalize(&f))
        f = V3(0, 1, 0);
    // (2026-12-03, user: "we don't need the camera locked during ADS") The ADS HEAD HOLD (kAdsHoldHead) is gone.
    out[0] = player[0] + rel[0] + f.x * (settings::kEyeForwardCm * 0.01f);
    out[1] = player[1] + rel[1] + f.y * (settings::kEyeForwardCm * 0.01f);
    out[2] = player[2] + rel[2] + (settings::kEyeUpCm * 0.01f);
    for (int k = 0; k < 3; ++k)
        g_headRawWorld[k] = player[k] + rel[k];
    return true;
}

// TAA PREVIOUS FRAME (2026-11-25, check removed 2026-11-26): the engine saves each view's previous frame at its
// end-of-frame copy (GRB.exe+618680: pose +0xE0 -> +0x8B0, +0x4B0 -> +0x9A0, +0x790 -> +0x900, +0x5A0 -> +0x950, 0x50
// bytes each). Live, the left view's previous-frame pose at our callback was always last frame's eye: the view's own
// record is right. The TAA keeps its OWN previous camera, in its one shared object (taa.cpp TAA HISTORY PER EYE).

// GAME CAMERA FOV (2026-11-25, removed 2026-11-26): the game prepares the terrain (displacement, its AO) from its own
// camera's 47-degree frustum, not from our eyes. Widening that camera (camera manager [GRB.exe+5A65B68] +0x1B0, or the
// multiplier [cm+0x70]+0x48) to 125 degrees left the terrain band unchanged, so the test (kWideGameCamera) was removed.

// Under g_stateMutex, stereo set up: both eyes' poses and the FOV.
void UpdateEyesLocked()
{
    // The game camera: the main view's pose as the engine's camera update just wrote it. If that update didn't run this
    // frame, the view still holds our left eye from last frame: then the last real camera pose is used instead, so the
    // eye offset is never applied on top of itself.
    static ViewPose lastCam;
    static double lastWrittenLeft[3] = {};
    static bool haveLastCam = false;
    ViewPose cam;
    if (!ReadViewPose(g_main, &cam))
        return;
    static unsigned long long staleSince = 0;
    if (haveLastCam && memcmp(cam.pos, lastWrittenLeft, sizeof(lastWrittenLeft)) == 0)
    {
        cam = lastCam;
        // The camera update has stopped (a level load draws its loading screen while the frame still runs).
        if (staleSince == 0)
            staleSince = GetTickCount64();
        g_cameraStale.store(GetTickCount64() - staleSince >= static_cast<unsigned long long>(settings::kLoadingAfterMs));
    }
    else
    {
        lastCam = cam;
        haveLastCam = true;
        staleSince = 0;
        g_cameraStale.store(false);
    }
    float size[2] = {};
    ReadBytes(g_output + kOutputSize, size, sizeof(size));
    const float eyeAspect = size[1] > 0.0f ? size[0] * 0.5f / size[1] : 1.0f;

    vr::HeadSample head;
    vr::EyeInfo eyes[2];
    vr::FrameStamp stamp;
    const bool haveHead = vr::LatestHead(&head) && vr::GetEyes(eyes);
    if (!haveHead)
    {
        // No head pose yet: both eyes on the game camera.
        WriteViewPose(g_view2, cam.pos, cam.right, cam.forward, cam.up);
        GuardedUpdateMatrices(g_main, g_view2);
        stamp.stereo = true;
        PushStamp(stamp);
        return;
    }

    const Pose hmd = PoseFromOpenVR(head.m);
    const float hmdYaw = YawOf(ForwardOf(hmd.rotation));
    // HEAD BASE (settings kStandingHeightCm): "Set standing height" stores the headset's height above the floor now
    // (SteamVR's standing space: rig z = height); the positional head then counts from that height every time, so a
    // recenter taken slouched or crouched no longer shifts the eyes for the rest of the session.
    if (settings::ConsumeStandingHeightButton())
    {
        settings::kStandingHeightCm = std::round(hmd.position.z * 200.0f) * 0.5f;
        settings::SaveNow();
        BPVR_LOG("head base: standing eye height set to %.1f cm above the floor%s", settings::kStandingHeightCm,
                 hmd.position.z < 0.6f ? " -- that's low for standing: the tracking space may be seated (its origin at the seated head)" : "");
    }
    if (!g_haveRef || vr::ConsumeRecenter())
    {
        g_refYaw = hmdYaw;
        g_refPos = hmd.position;
        g_haveRef = true;
        BPVR_LOG("recentred: headset yaw %.1f deg, %.1f cm above the floor (%s)", hmdYaw * 57.2958f, hmd.position.z * 100.0f,
                 settings::kStandingHeightCm > 0.0f ? "the height counts from the standing eye height" : "the height counts from here");
        ResetHeadNeutral(); // the head's animation neutral too (HEAD ROTATION FROM ANIMATION)
        ResetHeadBoneIkNeutral(); // (HEAD BONE BODY IK: the head's neutral against the headset)
        g_hbViewReset = true;     // (HEAD BONE VIEW)
    }
    // AUTO STANDING HEIGHT + RECENTRE CREEP (settings.h, 2026-12-10). dt from this frame to the last.
    {
        static LARGE_INTEGER lastQpc{}, qpcFreq{};
        LARGE_INTEGER nowQpc;
        QueryPerformanceCounter(&nowQpc);
        if (!qpcFreq.QuadPart)
            QueryPerformanceFrequency(&qpcFreq);
        const float dt = lastQpc.QuadPart ? static_cast<float>(std::fmin(0.1, static_cast<double>(nowQpc.QuadPart - lastQpc.QuadPart) / qpcFreq.QuadPart)) : 0.0f;
        lastQpc = nowQpc;
        const Vec3 hf = ForwardOf(hmd.rotation);
        // Standing height: the top end of the headset's height while looking within 15 deg of level.
        static float est = 0.0f;
        static unsigned long long lastSave = 0;
        static float lastLogged = 0.0f;
        if (settings::kAutoStandingHeight && dt > 0.0f && std::fabs(hf.z) < 0.26f && hmd.position.z > 0.3f)
        {
            const float z = hmd.position.z;
            if (est <= 0.0f)
                est = z;
            else if (z > est)
                est += (z - est) * (1.0f - std::exp(-dt / 2.0f));
            else if (est - z < 0.15f)
                est += (z - est) * (1.0f - std::exp(-dt / 60.0f));
            const float cm = std::round(est * 200.0f) * 0.5f;
            if (std::fabs(cm - settings::kStandingHeightCm) >= 1.0f)
            {
                settings::kStandingHeightCm = cm;
                if (std::fabs(cm - lastLogged) >= 2.0f)
                {
                    lastLogged = cm;
                    BPVR_LOG("auto standing height: %.1f cm", cm);
                }
                if (GetTickCount64() - lastSave > 30000)
                {
                    lastSave = GetTickCount64();
                    settings::SaveNow();
                }
            }
        }
        // Recentre creep: the head point's horizontal offset from the recentre spot (as the lean measures it); inside the
        // dead zone, the spot follows it over kRecentreCreepS seconds.
        if (settings::kRecentreCreepS > 0.0f && dt > 0.0f && g_haveRef)
        {
            const float ef = settings::kEyeForwardCm * 0.01f, eu = settings::kEyeUpCm * 0.01f;
            const Vec3 eyeNow = ForwardOf(hmd.rotation) * ef + UpOf(hmd.rotation) * eu;
            const Quat undoRef = FromAxisAngle(V3(0, 0, 1), -g_refYaw);
            Vec3 d = Rotate(undoRef, hmd.position - eyeNow - g_refPos);
            d.y += ef;
            // (capped at 15 cm: a real lean or peek goes past it and is kept)
            const float sideZone = std::fmin(0.15f, settings::kLeanSideStartCm * 0.01f), fwdZone = std::fmin(0.15f, settings::kLeanFwdStartCm * 0.01f);
            const bool inside = settings::LeanOn() ? (std::fabs(d.x) < sideZone && std::fabs(d.y) < fwdZone)
                                                   : (d.x * d.x + d.y * d.y < 0.08f * 0.08f);
            if (inside)
            {
                const float a = 1.0f - std::exp(-dt / settings::kRecentreCreepS);
                const Vec3 move = Rotate(FromAxisAngle(V3(0, 0, 1), g_refYaw), V3(d.x * a, d.y * a, 0.0f));
                g_refPos.x += move.x;
                g_refPos.y += move.y;
            }
        }
    }
    Vec3 refPos = g_refPos;
    if (settings::kStandingHeightCm > 0.0f)
        refPos.z = settings::kStandingHeightCm * 0.01f;
    snprintf(settings::gStandingNote, sizeof(settings::gStandingNote), "headset now %.0f cm%s", hmd.position.z * 100.0f,
             settings::kStandingHeightCm > 0.0f ? "" : "; 0 = recenter's");
    const Vec3 zAxis = V3(0, 0, 1);
    const Quat undo = FromAxisAngle(zAxis, -g_refYaw);
    // TURN SMOOTHING (2026-11-29, user: stick turning "is just very jarring"; as in MOHW VR). The game's yaw changes in
    // every frame (update-rate log: ~5 deg per frame at ~48 fps), in steps; it is low-passed with a frame-rate
    // independent exponential filter, alpha = 1 - e^(-dt / tau) (MOHW's, tuned there to 34 ms), and the smoothed yaw is
    // what everything here turns with -- the eyes, the head lock's target, the controllers' placement, the positional
    // head offset -- so the hands don't swing against the view. tau 0 = off. A jump over 45 deg (respawn, cutscene)
    // snaps.
    const float camYawRaw = YawOf(cam.forward);
    game::SetRawCameraYaw(camYawRaw); // (MOVEMENT FOLLOWS THE HEAD: the game moves relative to this)
    float gameYaw = camYawRaw;
    {
        static bool have = false;
        static float smooth = 0.0f;
        static LARGE_INTEGER last{}, freq{};
        LARGE_INTEGER nowQpc;
        QueryPerformanceCounter(&nowQpc);
        if (!freq.QuadPart)
            QueryPerformanceFrequency(&freq);
        auto wrap = [](float a) {
            while (a > 3.14159265f)
                a -= 6.2831853f;
            while (a < -3.14159265f)
                a += 6.2831853f;
            return a;
        };
        const float tauMs = settings::kTurnSmoothingMs;
        const float diff = wrap(gameYaw - smooth);
        if (!have || tauMs <= 0.0f || std::fabs(diff) > 0.785f)
            smooth = gameYaw;
        else
        {
            const double dt = std::fmax(0.0, static_cast<double>(nowQpc.QuadPart - last.QuadPart) / static_cast<double>(freq.QuadPart));
            const float alpha = static_cast<float>(1.0 - std::exp(-dt / (tauMs / 1000.0)));
            smooth = wrap(smooth + diff * std::fmin(1.0f, std::fmax(0.0f, alpha)));
        }
        last = nowQpc;
        have = true;
        gameYaw = smooth;
    }
    // CAMERA STEER: the view's yaw is ours (W) while the game camera follows the head.
    float steerDt = 0.0f;
    {
        static LARGE_INTEGER lastQpc{}, qpcFreq{};
        LARGE_INTEGER nowQpc;
        QueryPerformanceCounter(&nowQpc);
        if (!qpcFreq.QuadPart)
            QueryPerformanceFrequency(&qpcFreq);
        steerDt = lastQpc.QuadPart ? static_cast<float>(std::fmin(0.1, static_cast<double>(nowQpc.QuadPart - lastQpc.QuadPart) / qpcFreq.QuadPart)) : 0.0f;
        lastQpc = nowQpc;
    }
    const bool steerHeld = GetTickCount64() < g_steer.holdUntil;
    const bool steering = settings::kCameraFollowsHead && !steerHeld;
    if (!steering)
    {
        g_steer.active = false; // the view follows the game camera (as before)
        g_steer.W = gameYaw;
    }
    else
    {
        if (!g_steer.active)
        {
            g_steer.active = true;
            g_steer.W = gameYaw;
        }
        // The game moved its camera by itself (respawn, a scene cut): the view goes with it.
        if (g_steer.havePrev)
        {
            const float jump = std::remainder(camYawRaw - g_steer.prevCamYaw, 6.2831853f);
            if (std::fabs(jump) > 0.785f)
                g_steer.W = std::remainder(g_steer.W + jump, 6.2831853f);
        }
        // The player's turn stick turns the view (right = clockwise = yaw down).
        vrinput::PadState tp;
        if (vrinput::GetPad(&tp) && std::fabs(tp.turnX) > 0.15f)
            g_steer.W = std::remainder(g_steer.W - tp.turnX * settings::kTurnSpeedDeg * 0.0174533f * steerDt, 6.2831853f);
        gameYaw = g_steer.W;
    }
    g_steer.prevCamYaw = camYawRaw;
    g_steer.havePrev = true;
    const Quat game = FromAxisAngle(zAxis, gameYaw);
    SetCameraYaw(gameYaw); // ROOT FACES THE CAMERA (test, game.cpp)
    Quat headRot = NormalizeQ(Mul(game, Mul(undo, hmd.rotation)));
    // HEAD FOLLOWS THE HEADSET (game.cpp HeadLock): where the view looks, for the head bone, before the head point.
    {
        const float q[4] = {headRot.x, headRot.y, headRot.z, headRot.w};
        SetHeadLookTarget(q);
    }
    // CAMERA STEER: the right stick that turns the game camera toward the head (yaw, pitch), and the live checks.
    if (steering)
    {
        const Vec3 hf = Rotate(headRot, V3(0, 1, 0));
        const float camPitch = std::asin(std::fmax(-1.0f, std::fmin(1.0f, cam.forward.z)));
        const float wantPitch = std::fmax(-1.05f, std::fmin(1.05f, std::asin(std::fmax(-1.0f, std::fmin(1.0f, hf.z)))));
        // (FIRST PERSON HEAD BONE, 2026-12-12: the camera goes to our yaw -- the right stick's -- not to the head: the view follows
        // the body there, and a camera chasing the view would turn the body after the head without end.)
        // (HEAD DIRECTION, 2026-12-12: to the chest's yaw -- where the hands point -- while the body is decoupled from the view.)
        float hbBodyYaw = 0.0f;
        const float wantYaw = settings::kHeadBoneView ? (HeadBoneBodyYaw(&hbBodyYaw) ? hbBodyYaw : gameYaw) : YawOf(hf);
        const float err[2] = {std::remainder(wantYaw - camYawRaw, 6.2831853f), wantPitch - camPitch};
        const float camNow[2] = {camYawRaw, camPitch};
        for (int a = 0; a < 2; ++a)
        {
            const float ae = std::fabs(err[a]);
            if (ae > 0.026f)
                g_steer.engaged[a] = true;
            else if (ae < 0.009f)
                g_steer.engaged[a] = false;
            float u = 0.0f;
            if (g_steer.engaged[a])
            {
                const float s = 0.25f + 0.75f * std::fmin(1.0f, ae / std::fmax(0.035f, settings::kCameraFollowFullDeg * 0.0174533f));
                // Yaw: a + error needs the camera turned left = the stick left (-x). Pitch: + = up = stick up (+y).
                u = (a == 0 ? (err[a] > 0.0f ? -s : s) : (err[a] > 0.0f ? s : -s)) * g_steer.flip[a];
            }
            g_steer.out[a] = u;
            // Live check over 0.4 s windows of steady, strong steering: did the camera move the way we asked?
            if (std::fabs(u) >= 0.5f && ae > 0.17f)
            {
                if (g_steer.winTime[a] <= 0.0f)
                {
                    g_steer.winStartErr[a] = err[a];
                    g_steer.winStartCam[a] = camNow[a];
                }
                g_steer.winTime[a] += steerDt;
                if ((err[a] > 0.0f) != (g_steer.winStartErr[a] > 0.0f))
                    g_steer.winTime[a] = 0.0f; // the error changed side: start again
                else if (g_steer.winTime[a] >= 0.4f)
                {
                    const float moved = a == 0 ? std::remainder(camNow[a] - g_steer.winStartCam[a], 6.2831853f) : camNow[a] - g_steer.winStartCam[a];
                    const bool rightWay = (moved > 0.0f) == (g_steer.winStartErr[a] > 0.0f);
                    if (std::fabs(moved) < 0.017f)
                    {
                        if (++g_steer.still[a] >= 3)
                        {
                            g_steer.still[0] = g_steer.still[1] = 0;
                            g_steer.holdUntil = GetTickCount64() + 3000;
                            BPVR_LOG("camera steer: the game camera didn't move with the %s stick for 1.2 s: the game holds it -- the view follows it, "
                                     "trying again in 3 s", a ? "vertical" : "horizontal");
                        }
                    }
                    else if (!rightWay && std::fabs(moved) > 0.035f)
                    {
                        // (2026-12-10, user: in a helicopter the view "was near constantly spinning itself around my view in
                        // spurts"; log: the direction flipped back and forth every 0.4 s.) A camera with momentum (the
                        // helicopter turns with the camera, slowly) answers late, so a flip soon after the last one isn't a
                        // wrong direction (the first flip was the mistake): put the direction back and let the game hold its
                        // camera for 15 s.
                        const unsigned long long nowMs = GetTickCount64();
                        if (g_steer.lastFlip[a] && nowMs - g_steer.lastFlip[a] < 3000)
                        {
                            g_steer.lastFlip[a] = 0;
                            g_steer.flip[a] = -g_steer.flip[a]; // (undo the first flip)
                            g_steer.still[0] = g_steer.still[1] = 0;
                            g_steer.holdUntil = nowMs + 15000;
                            BPVR_LOG("camera steer: the %s direction would flip back within 3 s (a camera with momentum: a vehicle?): "
                                     "its first flip undone (now %+.0f); the game holds it -- the view follows it, trying again in 15 s", a ? "vertical" : "horizontal", g_steer.flip[a]);
                        }
                        else
                        {
                            g_steer.lastFlip[a] = nowMs;
                            g_steer.flip[a] = -g_steer.flip[a];
                            g_steer.still[a] = 0;
                            BPVR_LOG("camera steer: the camera turned the wrong way for the %s stick: its direction flipped (now %+.0f)", a ? "vertical" : "horizontal",
                                     g_steer.flip[a]);
                        }
                    }
                    else
                        g_steer.still[a] = 0;
                    g_steer.winTime[a] = 0.0f;
                }
            }
            else
                g_steer.winTime[a] = 0.0f;
        }
        g_steerX.store(g_steer.out[0], std::memory_order_relaxed);
        g_steerY.store(g_steer.out[1], std::memory_order_relaxed);
        g_steerTick.store(GetTickCount64(), std::memory_order_relaxed);
        snprintf(settings::gCameraFollowNote, sizeof(settings::gCameraFollowNote), "following: %.0f / %.0f deg off", err[0] * 57.2958f, err[1] * 57.2958f);
    }
    else
    {
        g_steerTick.store(0, std::memory_order_relaxed);
        snprintf(settings::gCameraFollowNote, sizeof(settings::gCameraFollowNote), "%s", settings::kCameraFollowsHead ? "the game holds the camera" : "off");
    }
    // GAME CAMERA CHECK (2026-12-10, world markers; user: the markers "are drawn from the gun's forward, or my controller,
    // not the headlook"): every 2 s, how far the game camera's forward (the main view as the engine wrote it, before our
    // eyes) is from the head's and from the gun's. Says what the game's own camera follows, for every system that uses it.
    {
        static unsigned long long nextCheck = 0;
        const unsigned long long nowMs = GetTickCount64();
        if (nowMs >= nextCheck)
        {
            nextCheck = nowMs + 2000;
            auto angle = [](const Vec3& a, const Vec3& b) {
                const float d = std::fmax(-1.0f, std::fmin(1.0f, a.x * b.x + a.y * b.y + a.z * b.z));
                return std::acos(d) * 57.2958f;
            };
            auto pitchOf = [](const Vec3& f) { return std::asin(std::fmax(-1.0f, std::fmin(1.0f, f.z))) * 57.2958f; };
            const Vec3 headFwd = Rotate(headRot, V3(0, 1, 0));
            float g[3] = {};
            const bool haveGun = GunAimDir(g);
            const Vec3 gunFwd = V3(g[0], g[1], g[2]);
            float vfov = 0.0f;
            Read(g_main + kViewNearFarFov + 0x14, &vfov); // (+0x44 = the vertical FOV)
            static int lines = 0;
            if (lines++ < 300)
                BPVR_LOG("game camera check: camera yaw %.1f pitch %.1f | head yaw %.1f pitch %.1f (%.1f deg from the camera) | gun %syaw %.1f "
                         "pitch %.1f (%.1f deg from the camera) | view vfov %.1f deg",
                         YawOf(cam.forward) * 57.2958f, pitchOf(cam.forward), YawOf(headFwd) * 57.2958f, pitchOf(headFwd), angle(cam.forward, headFwd),
                         haveGun ? "" : "(none) ", haveGun ? YawOf(gunFwd) * 57.2958f : 0.0f, haveGun ? pitchOf(gunFwd) : 0.0f,
                         haveGun ? angle(cam.forward, gunFwd) : 0.0f, vfov * 57.2958f);
        }
    }

    // FIRST PERSON: the eyes at the player's head bone (game camera when it can't be found). Read before the AER pair
    // takes its rotation (2026-11-27), so the head's animated rotation below lands in both eyes of a pair.
    double anchor[3] = {cam.pos[0], cam.pos[1], cam.pos[2]};
    bool headAnchored = false;
    double headPoint[3] = {};
    bool haveHeadPoint = false;
    if (settings::kFirstPerson)
    {
        double head[3];
        if (HeadAnchor(Rotate(game, V3(0, 1, 0)), head))
        {
            // EYES RIDE THE LOCKED HEAD (2026-11-28, user: with the head lock "pitching up or down from center moves the
            // head more in either direction, so that the eyes no longer line up"). The head mesh turns about the head
            // bone's pivot with the headset's rotation, so the eye offset turns with it there: pivot + headRot * (0,
            // forward, up), not forward along the game's horizontal facing and up along world up. Only with positional
            // head OFF: with it on, the headset's own position already carries the real neck's swing (it would count
            // twice). LEAN (2026-12-03, user: with lean on and head sticks off "our camera isn't turning the head from its
            // center point, so the rest of the head translates around the camera rather than with"): the lean takes the
            // headset's horizontal offset away (headOffset x / y = 0 below; the lean itself counts from the head point),
            // so the horizontal swing has to come from here too; the vertical one still rides the headset's height.
            const bool leanOn = settings::LeanOn();
            if (settings::HeadFollowsHeadsetOn() && (!settings::PositionalHeadOn() || leanOn))
            {
                Vec3 fh = Rotate(game, V3(0, 1, 0));
                fh.z = 0.0f;
                if (!Normalize(&fh))
                    fh = V3(0, 1, 0);
                const Vec3 flat = fh * (settings::kEyeForwardCm * 0.01f) + V3(0, 0, (settings::kEyeUpCm * 0.01f));
                const Vec3 turned = ForwardOf(headRot) * (settings::kEyeForwardCm * 0.01f) + UpOf(headRot) * (settings::kEyeUpCm * 0.01f);
                head[0] += turned.x - flat.x;
                head[1] += turned.y - flat.y;
                if (!settings::PositionalHeadOn())
                    head[2] += turned.z - flat.z;
            }
            memcpy(anchor, head, sizeof(anchor));
            memcpy(headPoint, head, sizeof(headPoint));
            headAnchored = haveHeadPoint = true;
        }
    }
    else if (settings::kSkeletonViewer || settings::BoneListPending() || settings::kHeadFollowsHeadset || settings::kArmIk || settings::kWeaponToController)
    {
        // First person off: the skeleton tools (viewer, bone list), the head lock and the arm IK (watched from the
        // game's own camera) still get the pose; the head point isn't used for the eyes (live 19:51: the viewer went to
        // "waiting" and the bone list wasn't written with First person off).
        const GateInputs gate = ReadGate();
        const char* source = "";
        if (gate.localPlayer)
            haveHeadPoint = PlayerHeadPoint(gate.localPlayer, -1, headPoint, &source);
    }
    // UPDATE RATES (2026-11-29, user: was the AER cross-eye the turning being limited to a frame rate, as in MOHW VR,
    // where the game turned the camera at its 30 Hz simulation rate under ~80 fps rendering?). Every 2 s while turning
    // or moving: the frame rate; in how many frames the game's yaw (cam.forward) changed, the steps, and the longest run
    // of frames that repeated the same yaw between two changes (2 = a new yaw every 3rd frame); in how many frames the
    // eye position (the anchor) changed. With alternating eyes, a yaw that only changes every few frames lands in one
    // eye and not the other.
    {
        static unsigned long long windowStart = 0;
        static float lastYaw = 0.0f;
        static double lastAnchor[3] = {};
        static bool have = false;
        static int frames = 0, yawChanges = 0, posChanges = 0, run = 0, maxRun = 0;
        static double yawSum = 0.0, yawMax = 0.0, posSum = 0.0;
        const float yaw = YawOf(cam.forward);
        const unsigned long long now = GetTickCount64();
        if (!windowStart)
            windowStart = now;
        if (have)
        {
            ++frames;
            float dy = yaw - lastYaw;
            if (dy > 3.14159265f)
                dy -= 6.2831853f;
            else if (dy < -3.14159265f)
                dy += 6.2831853f;
            if (std::fabs(dy) > 1e-5f)
            {
                if (yawChanges && run > maxRun)
                    maxRun = run; // a run of repeats between two changes
                run = 0;
                ++yawChanges;
                yawSum += std::fabs(dy);
                yawMax = std::fmax(yawMax, std::fabs(dy));
            }
            else
                ++run;
            const double d = std::sqrt((anchor[0] - lastAnchor[0]) * (anchor[0] - lastAnchor[0]) + (anchor[1] - lastAnchor[1]) * (anchor[1] - lastAnchor[1]) +
                                       (anchor[2] - lastAnchor[2]) * (anchor[2] - lastAnchor[2]));
            if (d > 1e-4 && d < 1.0)
            {
                ++posChanges;
                posSum += d;
            }
        }
        lastYaw = yaw;
        memcpy(lastAnchor, anchor, sizeof(lastAnchor));
        have = true;
        if (now - windowStart >= 2000)
        {
            const double secs = (now - windowStart) / 1000.0;
            if (frames && (yawChanges > frames / 10 || posChanges > frames / 10))
                BPVR_LOG("update rates (%.1f s, AER %s): %.0f fps; the game's yaw changed in %d of %d frames (%.0f per s; steps avg %.2f, max %.2f "
                         "deg; up to %d frames in a row kept the same yaw between changes); the eye position changed in %d frames (%.0f per s, "
                         "avg %.1f cm)",
                         secs, settings::AerOn() ? (settings::kAlternatingEye ? "on" : "on, vehicle") : "off", frames / secs, yawChanges, frames, yawChanges / secs,
                         yawChanges ? yawSum / yawChanges * 57.29578 : 0.0, yawMax * 57.29578, maxRun, posChanges, posChanges / secs,
                         posChanges ? posSum / posChanges * 100.0 : 0.0);
            windowStart = now;
            frames = yawChanges = posChanges = run = maxRun = 0;
            yawSum = yawMax = posSum = 0.0;
        }
    }
    // HEAD ROTATION FROM ANIMATION (game.cpp; its strength kHeadRotationStrength, 0 = off -- the toggle merged into it 2026-12-06): the head bone's animated turn from its
    // neutral, scaled by kHeadRotationStrength. Taken here, applied after the AER pair below. With the head lock on
    // the bone = the view's rotation * that turn (game.cpp POSE EDITS), so the view gets it in its own frame
    // (headRot * turn * conj(headRot), pre-multiplied = headRot * turn): the turned head mesh stays with the view.
    Quat turn;
    bool haveTurn = false;
    if (headAnchored && !settings::ViewAnchorOn() && settings::kHeadRotationStrength > 0.0f) // (VIEW ANCHOR: none; 0 = off)
    {
        float d[4], dm[4];
        if (HeadAnimationRotation(d, dm))
        {
            if (settings::kHeadFollowsHeadset)
            {
                const Quat local = NormalizeQ(Slerp(Quat{}, NormalizeQ(Q(dm[0], dm[1], dm[2], dm[3])), settings::kHeadRotationStrength));
                turn = NormalizeQ(Mul(Mul(headRot, local), Conjugate(headRot)));
            }
            else
                turn = NormalizeQ(Slerp(Quat{}, NormalizeQ(Q(d[0], d[1], d[2], d[3])), settings::kHeadRotationStrength));
            haveTurn = true;
        }
    }
    Vec3 headOffset = settings::PositionalHeadOn() ? Rotate(game, Rotate(undo, hmd.position - refPos)) : Vec3{};
    // UPPER BODY LEAN (2026-12-02, user: "an upper body lean system that makes the head follow our head, and
    // subsequently leans the upper body with us, with a bounds. When that bounds is hit we move the camera no further but
    // start inputting in that direction based on the amount we lean into it"). The headset's horizontal offset from the
    // recentre spot, in the recentred frame (x right, y forward): up to kLeanCameraCm (one radius, any direction) it
    // tips the spine that far (game.cpp: the head bone -- and the eyes riding it -- go there). The stick input is per
    // axis (2026-12-02, user: "separate the lean settings into forward and lateral"): forward / back from |y| between
    // kLeanFwdStartCm and kLeanFwdMaxCm, lateral from |x| between kLeanSideStartCm and kLeanSideMaxCm, each through its
    // own curve. Its horizontal part replaces the positional head's (the body carries it). First person only.
    if (settings::LeanOn()) // (off under VIEW ANCHOR)
    {
        // From the HEAD POINT, not the headset (2026-12-03, user: with lean on, "when turning the head we aren't
        // centered so the head mesh moves away from the camera in the same direction as head movement"): the headset
        // sits Eyes forward / above ahead of the head point, so turning the head alone moved it sideways and that read
        // as a lean. The head point = the headset less that offset turned with it; its reference is the recentre spot's,
        // looking level along the recentre yaw (eyes Eyes forward ahead, +y). The eyes go round the head point anyway
        // (the eye offset is turned with the headset below), so only real head movement leans.
        const float ef = settings::kEyeForwardCm * 0.01f, eu = settings::kEyeUpCm * 0.01f;
        const Vec3 eyeNow = ForwardOf(hmd.rotation) * ef + UpOf(hmd.rotation) * eu;
        Vec3 d = Rotate(undo, hmd.position - eyeNow - refPos);
        d.y += ef;
        const float r = std::sqrt(d.x * d.x + d.y * d.y);
        Vec3 lean{};
        if (r > 0.001f)
        {
            const float cam = std::fmin(r, settings::kLeanCameraCm * 0.01f);
            lean = Rotate(game, V3(d.x / r * cam, d.y / r * cam, 0.0f));
        }
        auto axisInput = [](float v, float startCm, float maxCm, int curve) {
            const float start = startCm * 0.01f, full = std::fmax(start + 0.01f, maxCm * 0.01f);
            float t = std::fmin(1.0f, std::fmax(0.0f, (std::fabs(v) - start) / (full - start)));
            switch (curve)
            {
            case 1: t = t * t; break;                                        // relaxed: slow, then ramps up
            case 2: t = t * t * t; break;                                    // more relaxed
            case 3: t = 1.0f - (1.0f - t) * (1.0f - t); break;               // steep: fast, then levels off
            case 4: t = 1.0f - (1.0f - t) * (1.0f - t) * (1.0f - t); break;  // more steep
            default: break;                                                  // linear
            }
            return v < 0.0f ? -t : t;
        };
        float stickX = 0.0f, stickY = 0.0f;
        static bool following = false;
        const int moveMode = settings::kPositionalMove;
        if (moveMode == 1)
        {
            stickX = axisInput(d.x, settings::kLeanSideStartCm, settings::kLeanSideMaxCm, settings::kLeanSideCurve);
            stickY = axisInput(d.y, settings::kLeanFwdStartCm, settings::kLeanFwdMaxCm, settings::kLeanFwdCurve);
        }
        // POSITIONAL MOVEMENT 2 (settings.h): past the lean radius the body walks toward you until it is within the stop
        // distance (hysteresis: starts at the radius, stops at the stop distance, so it never hunts for the centre).
        const float radius = settings::kLeanCameraCm * 0.01f, stop = std::fmin(settings::kFollowStopCm * 0.01f, 0.8f * radius);
        if (moveMode == 2)
        {
            if (!following && r > radius)
                following = true;
            else if (following && r < stop)
                following = false;
            if (following && r > 0.001f)
            {
                const float ramp = std::fmax(0.01f, settings::kFollowRampCm * 0.01f);
                const float m = settings::kFollowMinInput + (1.0f - settings::kFollowMinInput) * std::fmin(1.0f, std::fmax(0.0f, (r - radius) / ramp));
                stickX = d.x / r * m;
                stickY = d.y / r * m;
            }
        }
        else
            following = false;
        // The lean's directions are the view's frame (our yaw); the game moves the player in its camera's frame (steered
        // to the head): turned by the difference.
        {
            const float dlt = std::remainder(gameYaw - camYawRaw, 6.2831853f);
            const float c = std::cos(dlt), sn = std::sin(dlt);
            const float sx = stickX * c - stickY * sn, sy = stickX * sn + stickY * c;
            stickX = sx;
            stickY = sy;
        }
        // While the body follows you (and you aren't using the stick), the recentre spot moves with the body's own movement,
        // so the distance shrinks as it walks and the world stays put around you.
        {
            static double lastPlayer[3] = {};
            static bool haveLastPlayer = false;
            const GateInputs pg = ReadGate();
            double pp[3];
            if (pg.localPlayer && ReadBytes(pg.localPlayer + 0x20, pp, sizeof(pp)))
            {
                vrinput::PadState up;
                const bool userStick = vrinput::GetPad(&up) && (std::fabs(up.moveX) > 0.1f || std::fabs(up.moveY) > 0.1f);
                if (haveLastPlayer && following && !userStick)
                {
                    const double dx = pp[0] - lastPlayer[0], dy = pp[1] - lastPlayer[1];
                    if (dx * dx + dy * dy < 0.25) // (not a teleport)
                    {
                        const Vec3 tr = Rotate(Mul(Conjugate(undo), Conjugate(game)), V3(static_cast<float>(dx), static_cast<float>(dy), 0.0f));
                        g_refPos.x += tr.x;
                        g_refPos.y += tr.y;
                    }
                }
                memcpy(lastPlayer, pp, sizeof(lastPlayer));
                haveLastPlayer = true;
            }
        }
        const float w[3] = {lean.x, lean.y, 0.0f};
        SetLean(w, stickX, stickY);
        headOffset.x = headOffset.y = 0.0f; // the body carries the horizontal head movement now
        snprintf(settings::gLeanNote, sizeof(settings::gLeanNote), "fwd %+.0f cm (%.0f%%), side %+.0f cm (%.0f%%)", d.y * 100.0f,
                 std::fabs(stickY) * 100.0f, d.x * 100.0f, std::fabs(stickX) * 100.0f);
    }
    // CROUCH IK (game.cpp): the body follows the headset's height change down; the camera takes the body's head drop off
    // its own height change (the head point it rides already carries it), so the head isn't lowered twice.
    if (settings::kCrouchIk && settings::kFirstPerson && settings::PositionalHeadOn())
    {
        game::SetCrouchTarget(headOffset.z);
        headOffset.z += game::CrouchDrop();
    }
    // WORLD TO TRACKING (2026-12-06, BODY SLOTS' view): the inverse of the controllers' placement below -- tracking =
    // headset + conj(game * undo) * (world - (head point + the head offset)), this frame's.
    if (haveHeadPoint)
    {
        const Quat place = Mul(game, undo);
        const Vec3 base = settings::kFirstPerson ? headOffset : Vec3{};
        std::lock_guard<std::mutex> lock(g_w2tMutex);
        g_w2tPlace = place;
        g_w2tHmd = hmd.position;
        for (int k = 0; k < 3; ++k)
            g_w2tOrigin[k] = headPoint[k] + (k == 0 ? base.x : k == 1 ? base.y : base.z);
        {
            const GateInputs wg = ReadGate();
            g_w2tHavePlayer = wg.localPlayer && ReadBytes(wg.localPlayer + 0x20, g_w2tPlayer, sizeof(g_w2tPlayer));
        }
        g_w2tTick = GetTickCount64();
    }
    // ARM IK (game.cpp POSE EDITS): the controllers in the world, placed off the head point the way the headset is
    // (the headset's own offset only in first person, where it moves the eyes): world = head point + game * undo *
    // (controller - headset), rotation = game * undo * controller. The game side turns them into hand targets.
    if ((settings::kArmIk || settings::kWeaponToController) && haveHeadPoint)
    {
        vr::HeadSample hands[2];
        if (vr::LatestHands(hands))
        {
            bool valid[2] = {};
            double pos[2][3] = {};
            float rot[2][4] = {};
            const Quat place = Mul(game, undo);
            for (int side = 0; side < 2; ++side)
            {
                valid[side] = hands[side].valid;
                if (!valid[side])
                    continue;
                const Pose c = PoseFromOpenVR(hands[side].m);
                // HAND OFFSET (settings kHand*Cm): SteamVR's raw device pose is the controller's tracking origin (near
                // the tip / ring on most controllers, live 2026-11-28), not the palm: the wrist target is moved from
                // it in the controller's own frame (forward along it, up, outward = away from the body).
                float wl[3];
                WristInController(side, wl); // (WRIST AT THE CONTROLLER'S BASE: its base point, else the hand offsets)
                const Vec3 grip = c.position + RightOf(c.rotation) * wl[0] + ForwardOf(c.rotation) * wl[1] + UpOf(c.rotation) * wl[2];
                const Vec3 off = Rotate(place, grip - hmd.position);
                const Vec3 base = settings::kFirstPerson ? headOffset : Vec3{};
                pos[side][0] = headPoint[0] + base.x + off.x;
                pos[side][1] = headPoint[1] + base.y + off.y;
                pos[side][2] = headPoint[2] + base.z + off.z;
                const Quat r = NormalizeQ(Mul(place, c.rotation));
                rot[side][0] = r.x;
                rot[side][1] = r.y;
                rot[side][2] = r.z;
                rot[side][3] = r.w;
            }
            SetHandTargets(valid, pos, rot);
            // HAND REBASE: the same hands as offsets from the raw head point this frame placed them from.
            {
                double rel[2][3] = {};
                const double* raw = settings::kFirstPerson ? g_headRawWorld : headPoint;
                for (int side = 0; side < 2; ++side)
                    for (int k = 0; k < 3; ++k)
                        rel[side][k] = pos[side][k] - raw[k];
                SetHandHeadOffsets(valid, rel);
            }
        }
    }
    float stampHead[3][4];
    memcpy(stampHead, head.m, sizeof(stampHead));
    // ALTERNATING EYE (kAlternatingEye). Each frame renders ONE eye, MOHW-style: the main view renders every frame,
    // alternately as the left and the right eye (its frustum and pose), always into its own (left) half; the second
    // view is skipped (+0x92, the render loop GRB.exe+71CE30).
    //  - First draft (2026-11-25) skipped each view in turn instead. Live it ran at ~99 fps, but with the MAIN view
    //    skipped the game never called the TAA for the right view (no TAA in that eye, weaker depth) and meshes
    //    vanished for a frame now and then (per-frame work tied to the main view).
    //  - The TAA keeps a history per EYE and, for its run only, reprojects with the same eye's previous render
    //    (taa::SetAlternating / NoteAerFrame). The view's previous-frame blocks otherwise stay the game's (the other
    //    eye's last frame): overriding them for the whole frame made meshes flicker (occlusion reprojects the last
    //    frame's depth with them).
    //  - SteamVR on Steam Link applies eye 0's submitted pose to both eyes (MOHW, live), so the eyes are rendered and
    //    published as PAIRS: the left frame samples the head (rotation incl. the game's yaw, offset, the stamp pose)
    //    and the right frame reuses it; the position anchor stays current. Present (vr::PublishEyes) copies each
    //    frame's eye from the main view's half into its own half of a pair texture and publishes the pair when its
    //    right eye arrives.
    const bool aer = settings::AerOn(); // (ALTERNATING EYE IN VEHICLES)
    static int aerEye = 1; // the eye rendered last frame (1 so that the first alternating frame is the left)
    static uint64_t aerPair = 0;
    static Quat pairRot;
    static Vec3 pairOffset;
    static float pairHead[3][4];
    static bool pairValid = false;
    if (aer)
    {
        aerEye ^= 1;
        if (aerEye == 0 || !pairValid)
        {
            if (aerEye == 0)
                ++aerPair;
            pairRot = headRot;
            pairOffset = headOffset;
            memcpy(pairHead, head.m, sizeof(pairHead));
            pairValid = true;
        }
        else
        {
            headRot = pairRot;
            headOffset = pairOffset;
            memcpy(stampHead, pairHead, sizeof(stampHead));
        }
    }
    else
    {
        aerEye = 1;
        pairValid = false;
    }
    // The head's animated turn, pre-multiplied onto the headset's rotation: each frame's own. (The AER pair hold of
    // the turn and the anchor -- kAerHoldPairPosition, 2026-11-27 -- was removed 2026-11-29: live, holding the left
    // frame's anchor for the right eye made the head mesh drift from that eye while moving, and moving the body back
    // to match it didn't fix it.) The eye offset (Eyes forward / above) turns with it, as real eyes swing about the
    // head's pivot.
    if (haveTurn)
    {
        headRot = NormalizeQ(Mul(turn, headRot));
        Vec3 f = Rotate(game, V3(0, 1, 0));
        f.z = 0.0f;
        if (!Normalize(&f))
            f = V3(0, 1, 0);
        const Vec3 offset = V3(f.x * (settings::kEyeForwardCm * 0.01f), f.y * (settings::kEyeForwardCm * 0.01f), (settings::kEyeUpCm * 0.01f));
        const Vec3 turned = Rotate(turn, offset);
        anchor[0] += turned.x - offset.x;
        anchor[1] += turned.y - offset.y;
        anchor[2] += turned.z - offset.z;
    }
    // FIRST PERSON HEAD BONE (settings::kHeadBoneView, view profile 3; 2026-12-11, user: "starting from scratch ... assign
    // the camera to the head bone with an offset"): the eyes' centre is the Head bone + its offset (game.cpp HeadBoneEye),
    // nothing else -- no headset position, lean or eye-height terms; the view turns with the headset. Until the player's
    // pose is read, the game camera's position.
    if (settings::kHeadBoneView)
    {
        static int lastHave = -1;
        const GateInputs gate = ReadGate();
        double eye[3], headPos[3];
        const bool have = gate.localPlayer && HeadBoneEye(gate.localPlayer, eye, headPos, !haveHeadPoint); // (the pose read once a frame)
        // The eyes' centre: the Head bone + the eye offset turned with its real rotation (HeadBoneEye). (2026-12-12, user:
        // "any camera translation from our hmd should only go to the head bone ... rather than to the camera": the
        // headset's movement reaches the view only through the head bone -- HEAD BONE BODY IK below.)
        if (have)
            memcpy(anchor, eye, sizeof(anchor));
        else
            memcpy(anchor, cam.pos, sizeof(anchor));
        headOffset = Vec3{};
        // HEAD BONE VIEW (2026-12-12, user: "The camera should be following the head bone exactly"; then: turning with the
        // right stick turned the head and hands too, and with the camera behind the body the head's rotation inverted -- the
        // headset's turn was applied about the GAME CAMERA's axes). Now everything is in the head's own frame:
        //   A = the animated head (world), K = conj(A) * game camera yaw at the first frame / each recenter (so the view is
        //   the headset's there), R = the headset's rotation from the recenter's straight-ahead (undo * headset);
        //   view = A * K * R -- R in the head's frame, the game camera's yaw nowhere;
        //   the head bone = A * (K * R * conj(K)) -- the local turn L = K * R * conj(K) sent to the solver;
        //   room -> world = A * K * undo: the hands and the head's movement go through the head's frame too.
        const Quat headsetTurn = NormalizeQ(Mul(undo, hmd.rotation));
        Quat place = NormalizeQ(Mul(game, undo));
        Quat localTurn = Q(0.0f, 0.0f, 0.0f, 1.0f);
        float aq[4], hbBody = 0.0f;
        bool hbDec = false;
        if (have && settings::kHeadBoneIk && HeadBoneAnimRotation(aq, &hbBody, &hbDec))
        {
            // HEAD DIRECTION (2026-12-12): while the body is decoupled (on foot, "Body follows hands and movement"), the
            // animated head is taken at our yaw W instead of the body's -- a = Rz(W - chest yaw) * A -- so the view is W +
            // the headset + only the animation's own head motion (relative to the chest); the body turning under it never
            // turns the view (the solver counter-twists the head on the neck by the same W - chest yaw). In a vehicle the
            // view stays on the animated head (the seat turning turns the view). On a switch between the two the view is
            // kept: W takes the old view frame's yaw and K is taken again.
            const Quat a0 = NormalizeQ(Q(aq[0], aq[1], aq[2], aq[3]));
            auto aFor = [&](bool dec, float w) { return dec ? NormalizeQ(Mul(FromAxisAngle(zAxis, w - hbBody), a0)) : a0; };
            static Quat k = Q(0.0f, 0.0f, 0.0f, 1.0f);
            static bool haveK = false, lastDec = false;
            float W = gameYaw;
            if (haveK && hbDec != lastDec && !g_hbViewReset)
            {
                const Quat oldFrame = NormalizeQ(Mul(aFor(lastDec, W), k));
                const float wc = YawOf(Rotate(oldFrame, V3(0.0f, 1.0f, 0.0f)));
                if (hbDec && g_steer.active)
                    g_steer.W = wc;
                W = wc;
                k = NormalizeQ(Mul(Conjugate(aFor(hbDec, W)), FromAxisAngle(zAxis, W)));
                BPVR_LOG("head direction: the body is %s the view now (view kept at %.0f deg)", hbDec ? "decoupled from" : "the source of",
                         wc * 57.2958f);
            }
            else if (!haveK || g_hbViewReset)
            {
                k = NormalizeQ(Mul(Conjugate(aFor(hbDec, W)), FromAxisAngle(zAxis, W)));
                haveK = true;
                g_hbViewReset = false;
                BPVR_LOG("first person head bone: the view's neutral against the animated head taken (%s)", hbDec ? "body decoupled" : "body = view");
            }
            lastDec = hbDec;
            const Quat a = aFor(hbDec, W);
            const Quat ak = NormalizeQ(Mul(a, k));
            headRot = NormalizeQ(Mul(ak, headsetTurn));
            localTurn = NormalizeQ(Mul(Mul(k, headsetTurn), Conjugate(k)));
            // (2026-12-12: decoupled, room -> world is a pure turn -- our yaw W, as in the other profiles -- not through the
            // animated head: its turn since the recenter (the shooter stance turns it a lot) swung the hands and the gun
            // round the eyes; user: the gun aim "90 degrees left", the hands' offset "doesn't make any sense". In a
            // vehicle the head's frame, so the seat turning turns them.)
            place = hbDec ? NormalizeQ(Mul(FromAxisAngle(zAxis, W), undo)) : NormalizeQ(Mul(ak, undo));
            // (2026-12-12, user: "Recenter had issues" -- log: each recenter's head neutral differed by tens of degrees,
            // because the Head bone read back already carried last frame's headset turn. The view = Head bone * K, so the eye
            // offset in the view's axes is rigid on the Head bone and needs no neutral of its own.)
            const Vec3 o = Rotate(headRot, V3(settings::kHeadBoneEyeCm[0] * 0.01f, settings::kHeadBoneEyeCm[1] * 0.01f, settings::kHeadBoneEyeCm[2] * 0.01f));
            anchor[0] = headPos[0] + o.x;
            anchor[1] = headPos[1] + o.y;
            anchor[2] = headPos[2] + o.z;
        }
        // ARM IK in this mode (2026-12-12, user: "add arm IK"): the controllers placed off the eyes' centre through the
        // head's frame -- world = eyes + place * (controller - headset), place = A * K * undo -- so the hands sit where the
        // controllers are in the view; rebased (game.cpp HAND REBASE) on the Head bone the game thread reads next.
        if (have && (settings::kArmIk || settings::kWeaponToController))
        {
            vr::HeadSample hands[2];
            if (vr::LatestHands(hands))
            {
                bool valid[2] = {};
                double pos[2][3] = {}, rel[2][3] = {};
                float rot[2][4] = {};
                for (int side = 0; side < 2; ++side)
                {
                    valid[side] = hands[side].valid;
                    if (!valid[side])
                        continue;
                    const Pose c = PoseFromOpenVR(hands[side].m);
                    float wl[3];
                    WristInController(side, wl); // (WRIST AT THE CONTROLLER'S BASE: its base point, else the hand offsets)
                    const Vec3 grip = c.position + RightOf(c.rotation) * wl[0] + ForwardOf(c.rotation) * wl[1] + UpOf(c.rotation) * wl[2];
                    const Vec3 off = Rotate(place, grip - hmd.position);
                    pos[side][0] = anchor[0] + off.x;
                    pos[side][1] = anchor[1] + off.y;
                    pos[side][2] = anchor[2] + off.z;
                    for (int kk = 0; kk < 3; ++kk)
                        rel[side][kk] = pos[side][kk] - headPos[kk];
                    const Quat r = NormalizeQ(Mul(place, c.rotation));
                    rot[side][0] = r.x;
                    rot[side][1] = r.y;
                    rot[side][2] = r.z;
                    rot[side][3] = r.w;
                }
                SetHandTargets(valid, pos, rot);
                SetHandHeadOffsets(valid, rel);
            }
        }
        // WORLD TO TRACKING in this mode (2026-12-13, user: "none of the grip slots picked up my controller's presence";
        // the weapon's boxes moved with the body / controllers): the slots view drew the boxes through the other profiles'
        // mapping (the old head point, the game camera's yaw), while the hands -- and the grab point tested against the
        // boxes -- are placed from the eyes at the Head bone with our yaw. The view's mapping is now the hands' own: its
        // inverse, tracking = headset + conj(place) * (world - eyes).
        if (have)
        {
            std::lock_guard<std::mutex> lock(g_w2tMutex);
            g_w2tPlace = place;
            g_w2tHmd = hmd.position;
            for (int k = 0; k < 3; ++k)
                g_w2tOrigin[k] = anchor[k];
            g_w2tHavePlayer = ReadBytes(gate.localPlayer + 0x20, g_w2tPlayer, sizeof(g_w2tPlayer));
            g_w2tTick = GetTickCount64();
        }
        // HEAD BONE BODY IK (game.cpp HeadBoneIk): the headset's pivot -- its position less the eye offset turned with
        // it -- against the reference (the recenter's place at the standing eye height, the same offset turned only by
        // the headset's current yaw), so nodding / turning the head doesn't move the body; into the world through the
        // head's frame (place). And the headset's turn L in the head bone's own axes.
        {
            const Vec3 eyeLocal = V3(settings::kHeadBoneEyeCm[0] * 0.01f, settings::kHeadBoneEyeCm[1] * 0.01f, settings::kHeadBoneEyeCm[2] * 0.01f);
            const Vec3 pivotNow = hmd.position - Rotate(hmd.rotation, eyeLocal);
            const Vec3 pivotRef = refPos - Rotate(FromAxisAngle(zAxis, hmdYaw), eyeLocal);
            const Vec3 dW = Rotate(place, pivotNow - pivotRef);
            const float dArr[3] = {dW.x, dW.y, dW.z};
            const float qArr[4] = {localTurn.x, localTurn.y, localTurn.z, localTurn.w};
            SetHeadBoneIkTarget(dArr, qArr);
        }
        if (static_cast<int>(have) != lastHave)
        {
            lastHave = have;
            BPVR_LOG("first person head bone: %s", have ? "eyes at the Head bone" : "no player pose yet: eyes at the game camera");
        }
    }
    const Vec3 right = RightOf(headRot), forward = ForwardOf(headRot), up = UpOf(headRot);
    // ADS POSITION TRACE (game.cpp AdsPosTrace): the eyes' centre and the game camera, relative to the player.
    {
        const GateInputs gate = ReadGate();
        double player[3];
        if (gate.localPlayer && ReadBytes(gate.localPlayer + 0x20, player, sizeof(player)))
        {
            const double eyeRel[3] = {anchor[0] + headOffset.x - player[0], anchor[1] + headOffset.y - player[1],
                                      anchor[2] + headOffset.z - player[2]};
            const double camRel[3] = {cam.pos[0] - player[0], cam.pos[1] - player[1], cam.pos[2] - player[2]};
            SetEyeTrace(eyeRel, camRel);
        }
    }
    // HEAD STICKS (game.cpp, 2026-12-02). The head bone goes where the eyes' centre is this frame, less the eye offset
    // turned with the headset (Eyes forward / above): the head mesh then rides the headset rigidly. Sent relative to the
    // player's position, so the entity moving between this and the pose stage doesn't count.
    if (headAnchored && settings::HeadSticksMode() > 0)
    {
        const GateInputs gate = ReadGate();
        double player[3];
        if (gate.localPlayer && ReadBytes(gate.localPlayer + 0x20, player, sizeof(player)))
        {
            const Vec3 eyeOff = forward * (settings::kEyeForwardCm * 0.01f) + up * (settings::kEyeUpCm * 0.01f);
            const double rel[3] = {anchor[0] + headOffset.x - eyeOff.x - player[0], anchor[1] + headOffset.y - eyeOff.y - player[1],
                                   anchor[2] + headOffset.z - eyeOff.z - player[2]};
            SetHeadPivot(rel);
        }
    }

    // EXACT PER-EYE FRUSTUM through the engine's own projection fields (projection builder GRB.exe+60BAE0):
    //  - vFOV from the eye's total vertical tangent span;
    //  - the aspect scale (+0x38) turns the half's pixel aspect into the eye's tangent aspect;
    //  - the off-centre terms (+0x48 / +0x4C) shift the centre: (r+l)/(r-l) and (t+b)/(t-b), up-positive, the same
    //    form the builder uses for its own sub-window frusta;
    //  - the minimum aspect (+0xACC, 16:9 by default) is cleared: with a viewport narrower than it, the builder widens
    //    the vertical FOV to keep a 16:9 horizontal one (the first test: 144 degrees rendered for 114 asked).
    // Each half then holds exactly its eye's field of view: no crop, every pixel used.
    // Centred alternative: one frustum per half reaching both eyes' furthest tangents, with the aspect scale making it
    // exactly that wide; the worker crops each eye's exact tangents.
    // kProjectionMode, per axis: 0 centred on both; 1 exact up/down, centred left/right; 2 exact on both.
    // OCCLUSION (2026-11-25, live): with exact left/right (mode 2) the right eye's outer band (0.839..1.376) was
    // culled. The GPU culling shaders (ClusteredInstanceCulling etc., shadercontainer_engine_win64_f.dll) test boxes
    // against a Hi-Z depth buffer, clamping a box to the buffer's edge (±0.999) instead of counting it as visible
    // outside it. The right view is evidently tested against the left view's Hi-Z (also with "second view primary"), and
    // an exact left frustum no longer reaches the right eye's outer band. Up/down the eyes are the same, so mode 1 keeps
    // the vertical saving (about 19% of the rows) without that gap.
    float halfH = 0.0f, halfV = 0.0f;
    for (const vr::EyeInfo& e : eyes)
    {
        halfH = std::fmax(halfH, std::fmax(std::fabs(e.tanLeft), std::fabs(e.tanRight)));
        halfV = std::fmax(halfV, std::fmax(std::fabs(e.tanTop), std::fabs(e.tanBottom)));
    }
    if (halfH < 0.2f || halfV < 0.2f)
        halfH = halfV = 1.0f;
    float vfovLog = 0.0f;
    const uintptr_t views[2] = {g_main, g_view2};
    // Which eye goes into which view this frame. Two-view stereo: left -> main, right -> second. ALTERNATING EYE: this
    // frame's eye -> main (it renders every frame). (The AER tests that isolated the AER pop-in -- same eye twice,
    // second view rendering, second view posed but skipped -- were removed 2026-11-26: the pop-in was the game's
    // skipped GPU readbacks, readback.cpp.)
    struct Job
    {
        int eye;
        uintptr_t target;
    } jobs[2];
    int jobCount = 0;
    if (!aer)
    {
        jobs[jobCount++] = {0, g_main};
        jobs[jobCount++] = {1, g_view2};
    }
    else
        jobs[jobCount++] = {aerEye, g_main};
    for (int j = 0; j < jobCount; ++j)
    {
        const int e = jobs[j].eye;
        const uintptr_t target = jobs[j].target;
        const float l = eyes[e].tanLeft, r = eyes[e].tanRight;
        // Up-positive: SteamVR's raw "bottom" is the upward tangent, "top" the downward one (negative).
        const float t = eyes[e].tanBottom, b = eyes[e].tanTop;
        // The frustum this half renders: [hl, hr] x [vb, vt] in tangents, up-positive.
        const bool exactH = settings::ProjectionMode() >= 2, exactV = settings::ProjectionMode() >= 1;
        const float hl = exactH ? l : -halfH, hr = exactH ? r : halfH;
        const float vb = exactV ? b : -halfV, vt = exactV ? t : halfV;
        const float vfov = 2.0f * std::atan((vt - vb) * 0.5f);
        const float aspectScale = eyeAspect > 0.01f ? ((hr - hl) / (vt - vb)) / eyeAspect : 1.0f;
        const float offCenter[2] = {(hr + hl) / (hr - hl), (vt + vb) / (vt - vb)};
        if (target == g_main)
        {
            // ADS (2026-11-29, user: the alignment ADS "zooms in"): the game's own vertical FOV as its camera wrote it
            // this frame (replaced below), logged when it changes -- whether its ADS zoom reaches the view this way.
            static float loggedFov = -1.0f;
            static int fovLogs = 0;
            float gameFov = 0.0f;
            if (Read(target + kViewVFov, &gameFov) && std::fabs(gameFov - vfov) > 0.001f && std::fabs(gameFov - loggedFov) > 0.0175f &&
                fovLogs < 40)
            {
                ++fovLogs;
                loggedFov = gameFov;
                BPVR_LOG("game fov: the game's camera asks %.1f deg vertical (the eyes get %.1f)", gameFov * 57.2958f, vfov * 57.2958f);
            }
        }
        Write(target + kViewVFov, vfov);
        Write(target + kViewAspectScale, aspectScale);
        WriteBytes(target + kViewOffCenter, offCenter, sizeof(offCenter));
        Write(target + kViewMinAspect, 0.0f);
        // NEAR CLIP (2026-11-27, user: the hat and sunglasses are "mostly culled out of view" with the eyes in the
        // head). The view's near plane (+0x30) is the game camera's (camera manager +0x210, written every frame by
        // the camera -> view apply GRB.exe+10F4560); the hat brim / glasses frames sit a few cm from the eyes, inside
        // it. kNearClip > 0 replaces it for our eyes (UpdateMatrices runs after this). The game's value is logged.
        if (target == g_main)
        {
            static float loggedNear = -1.0f;
            static unsigned long long nextNearLog = 0;
            float gameNear = 0.0f;
            // (At most every 30 s: live 09:08 it repeated many times a second while the setting was stepped.)
            if (Read(target + kViewNearFarFov, &gameNear) && std::fabs(gameNear - loggedNear) > 0.0005f &&
                std::fabs(gameNear - settings::kNearClip) > 0.0005f && GetTickCount64() >= nextNearLog)
            {
                loggedNear = gameNear;
                nextNearLog = GetTickCount64() + 30000;
                BPVR_LOG("near clip: the game's is %.3f m%s", gameNear, settings::kNearClip > 0.0f ? " (replaced for the eyes)" : "");
            }
        }
        if (settings::kNearClip > 0.0f)
            Write(target + kViewNearFarFov, settings::kNearClip);
        if (target == g_main)
            vfovLog = vfov;
        {
            // For the sun tile fix (suntiles.cpp): the frustum this view renders, in tangents.
            std::atomic<float>* f = g_viewFrustum[target == g_main ? 0 : 1];
            f[0].store(hl, std::memory_order_relaxed);
            f[1].store(hr, std::memory_order_relaxed);
            f[2].store(vb, std::memory_order_relaxed);
            f[3].store(vt, std::memory_order_relaxed);
        }

        // Eye offset from the head, SteamVR head axes -> rig.
        Vec3 eyeLocal = V3(eyes[e].eyeToHead[0][3], -eyes[e].eyeToHead[2][3], eyes[e].eyeToHead[1][3]);
        // IPD offset (dashboard, mm): half to each eye, outward when positive.
        eyeLocal.x += (eyeLocal.x < 0.0f ? -0.0005f : 0.0005f) * settings::kIpdOffsetMm;
        const Vec3 off = headOffset + Rotate(headRot, eyeLocal);
        const double pos[3] = {anchor[0] + off.x, anchor[1] + off.y, anchor[2] + off.z};
        WriteViewPose(target, pos, right, forward, up);
        if (target == g_main)
            memcpy(lastWrittenLeft, pos, sizeof(lastWrittenLeft)); // what the main view holds (staleness check)
        // SCOPE VIEW (scopeview.cpp): this eye's camera and frustum, with the frame's stamp.
        stamp.camValid[e] = true;
        memcpy(stamp.camPos[e], pos, sizeof(pos));
        const float axes[9] = {right.x, right.y, right.z, forward.x, forward.y, forward.z, up.x, up.y, up.z};
        memcpy(stamp.camAxes[e], axes, sizeof(axes));
        const float tan4[4] = {hl, hr, vb, vt};
        memcpy(stamp.camTan[e], tan4, sizeof(tan4));
    }
    // ADS FROM ALIGNMENT (game.cpp): both eyes in the world this frame, the same way as the views get them (with AER
    // too, where only one is rendered).
    {
        double eyesWorld[2][3];
        for (int e = 0; e < 2; ++e)
        {
            Vec3 eyeLocal = V3(eyes[e].eyeToHead[0][3], -eyes[e].eyeToHead[2][3], eyes[e].eyeToHead[1][3]);
            eyeLocal.x += (eyeLocal.x < 0.0f ? -0.0005f : 0.0005f) * settings::kIpdOffsetMm;
            const Vec3 off = headOffset + Rotate(headRot, eyeLocal);
            eyesWorld[e][0] = anchor[0] + off.x;
            eyesWorld[e][1] = anchor[1] + off.y;
            eyesWorld[e][2] = anchor[2] + off.z;
        }
        SetEyeWorld(eyesWorld);
    }
    g_viewFrustumAer.store(aer, std::memory_order_relaxed);
    g_viewFrustumAt.store(GetTickCount64(), std::memory_order_relaxed);
    // ALTERNATING EYE: the second view is skipped, the main view always renders; both cleared when it's off (and at
    // teardown).
    if (aer)
    {
        Write<unsigned char>(g_main + kViewSkip, 0);
        Write<unsigned char>(g_view2 + kViewSkip, 1);
        g_aerSkipping = true;
    }
    else if (g_aerSkipping)
    {
        Write<unsigned char>(g_main + kViewSkip, 0);
        Write<unsigned char>(g_view2 + kViewSkip, 0);
        g_aerSkipping = false;
    }
    taa::SetAlternating(aer ? g_main : 0, aerEye); // TAA history per EYE when one view serves both
    // TAA JITTER: "Anti-aliasing" off takes the jitter out too (view +0x97 in both views; the main view's own flag
    // comes back when AA is on again or stereo stops); on, the second view follows the main view's flag. (The jitter
    // workaround kTaaJitter -- off in one or both eyes -- was superseded by the per-eye TAA history and removed
    // 2026-11-26, as was the per-view TAA constants search that went with it.)
    {
        unsigned char jl = 0, jr = 0;
        Read(g_main + 0x97, &jl);
        Read(g_view2 + 0x97, &jr);
        if (settings::kAntiAliasing)
        {
            if (g_jitterForced)
            {
                Write<unsigned char>(g_main + 0x97, g_savedMainJitter);
                g_jitterForced = false;
                jl = g_savedMainJitter;
            }
            if (jr != jl)
                Write<unsigned char>(g_view2 + 0x97, jl); // the right view is ours: the left view's flag
        }
        else
        {
            if (jl != 0)
            {
                if (!g_jitterForced)
                    g_savedMainJitter = jl;
                g_jitterForced = true;
                Write<unsigned char>(g_main + 0x97, 0);
            }
            if (jr != 0)
                Write<unsigned char>(g_view2 + 0x97, 0);
        }
    }
    if (!GuardedUpdateMatrices(g_main, g_view2))
    {
        BPVR_ERROR("stereo: UpdateMatrices faulted: stereo off for this session");
        g_disabled = true;
        TeardownLocked("fault");
        return;
    }
    if (aer)
        taa::NoteAerFrame(g_main, aerEye); // this eye's frame, for its TAA run (taa.cpp ALTERNATING EYE)
    // RIGHT-EYE BLACKOUTS (2026-11-25, live: now and then, more while moving; nothing in the log). The engine's render
    // loop skips a view with a zero pixel size (+0xCC / +0xD0) or +0x92 set (GRB.exe+71CE30): counted per eye, logged
    // every 10 s when it happened.
    {
        static long long skipped[2] = {0, 0}, frames = 0;
        static unsigned long long nextSkipLog = 0;
        const uintptr_t views[2] = {g_main, g_view2};
        for (int e = 0; e < 2; ++e)
        {
            unsigned char skip = 0;
            float px[2] = {};
            Read(views[e] + 0x92, &skip);
            ReadBytes(views[e] + 0xCC, px, sizeof(px));
            if ((skip && !aer) || !(px[0] >= 1.0f) || !(px[1] >= 1.0f)) // alternating eye's own skips aren't counted
                ++skipped[e];
        }
        ++frames;
        const unsigned long long nowSkip = GetTickCount64();
        if (nowSkip >= nextSkipLog)
        {
            if (nextSkipLog && (skipped[0] || skipped[1]))
                BPVR_DETAIL("views skipped by the engine in the last 10 s: left %lld, right %lld of %lld frames", skipped[0], skipped[1], frames);
            nextSkipLog = nowSkip + 10000;
            skipped[0] = skipped[1] = frames = 0;
        }
    }
    taa::OnStereoFrame(g_main, g_view2); // TAA history per eye: find / hook the TAA object, log
    stamp.valid = true;
    stamp.stereo = true;
    memcpy(stamp.head, stampHead, sizeof(stamp.head)); // alternating eye: the pair's head pose
    stamp.rightHeight = 1.0f; // each eye fills its half (the 2-row-shorter right eye was removed)
    stamp.eye = aer ? aerEye : -1;
    stamp.pairId = aerPair;
    stamp.sourceHalf = aer ? 0 : -1; // alternating: the fresh eye is always in the main view's (left) half
    // Per axis: a centred axis is cropped by the worker, an exact one is submitted whole.
    stamp.tanHalfH = settings::ProjectionMode() >= 2 ? 0.0f : halfH;
    stamp.tanHalfV = settings::ProjectionMode() >= 1 ? 0.0f : halfV;
    game::ScopeForStamp(&stamp.scope); // SCOPE VIEW: the optic for this frame
    PushStamp(stamp);

    static unsigned long long nextLog = 0;
    unsigned long long now = GetTickCount64();
    if (now >= nextLog)
    {
        nextLog = now + 5000;
        BPVR_DETAIL("eyes: left vFOV %.1f deg, half aspect %.3f, game yaw %.1f, head yaw %.1f pitch %.1f", vfovLog * 57.2958f, eyeAspect,
                 YawOf(cam.forward) * 57.2958f, YawOf(forward) * 57.2958f, std::asin(std::fmax(-1.0f, std::fmin(1.0f, forward.z))) * 57.2958f);
    }
}

// The per-frame work, game thread (or Present in the fallback).
// OTHER OUTPUTS (2026-11-24, the pause-menu crash): Start opens the Loadout tab, which renders the character in 3D;
// a render-feature pass then read an empty per-feature resource (GRB.exe+2597C2, through the scene renderer's +0x41E8)
// with our second view in place. While any other engine output renders -- an off-screen one (a preview) or a second
// window output -- stereo steps down to the flat headset screen. Output manager [GRB.exe+59B8318]: window outputs
// array at +0x61 (count u16 +0x6B), off-screen at +0x6D (count u16 +0x77).
bool OtherOutputsRendering()
{
    uintptr_t mgr = 0;
    unsigned short windows = 0, offscreen = 0;
    if (!Read(Base() + 0x59B8318, &mgr) || !mgr || !Read(mgr + 0x6B, &windows) || !Read(mgr + 0x77, &offscreen))
        return false;
    static int lastWindows = -1, lastOffscreen = -1;
    if (windows != lastWindows || offscreen != lastOffscreen)
    {
        BPVR_LOG("engine outputs: %u window, %u off-screen", windows, offscreen);
        lastWindows = windows;
        lastOffscreen = offscreen;
    }
    return offscreen > 0 || windows > 1;
}

bool GuardedSceneRendererFirstInit(uintptr_t view)
{
    uintptr_t sceneRenderer = 0;
    if (!Read(view + 0xA40, &sceneRenderer) || !sceneRenderer)
        return false;
    __try
    {
        // GRB.exe+4CB1F0(sceneRenderer, 1): what the main output's creation does once for its view (GRB.exe+351CC60).
        reinterpret_cast<void (*)(uintptr_t, unsigned char)>(Base() + 0x4CB1F0)(sceneRenderer, 1);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

// The main output sized to the back buffer when the swap chain was made larger than the window (hooks.cpp,
// kRenderScale), so the engine renders, lays out its UI and splits the eyes at the buffer's size.
void SyncOutputSize()
{
    const unsigned w = g_backBufferW.load(), h = g_backBufferH.load();
    if (settings::gActiveRenderScale <= 1.0f || !w || !h)
        return;
    uintptr_t output = 0;
    float size[2] = {};
    if (!Read(Base() + kMainOutput, &output) || !output || !ReadBytes(output + kOutputSize, size, sizeof(size)))
        return;
    if (std::fabs(size[0] - w) < 0.5f && std::fabs(size[1] - h) < 0.5f)
        return;
    static int changes = 0;
    if (changes < 20)
        BPVR_LOG("main output %.0fx%.0f -> back buffer %ux%u%s", size[0], size[1], w, h,
                 changes == 19 ? " (the engine keeps resetting it: no more of these lines)" : "");
    ++changes;
    if (!GuardedSetOutputSize(output, static_cast<float>(w), static_cast<float>(h)))
        BPVR_ERROR("output SetRect faulted");
}

// SPOTLIGHT CRASH FIX (2026-12-10 night). In two-view, projected lights (car lights, the helicopter's searchlight) crash
// in the job GRB.exe+6F5180 -> +65D920 -> GRB.exe+6E8360: `MOV RCX,[R14+0x930]` (the render path's ProjectorAtlas, null
// for the view being drawn), +8, GRB.exe+A5470 (+0x10), then GRB.exe+2597C0 `MOV EAX,[RDX]; CMP [RCX],EAX` faults reading
// 0x18. The compare only picks a render-state flag for that light's shadow pass (GRB.exe+6E0C70: +0x19BB0 and a depth
// scale); nothing else in the job touches the atlas. The handler -- an exception handler, no game code changed --
// points RCX at a placeholder that never matches (false: the atlas isn't that format) and the instruction runs again.
// It records R14 (the render path) for the diagnostics in FrameUpdate.
std::atomic<unsigned long long> g_projFaults{0};
std::atomic<uintptr_t> g_projPath{0};
uint32_t g_projPlaceholder = 0xFFFFFFFFu;

LONG CALLBACK ProjectorFaultHandler(EXCEPTION_POINTERS* info)
{
    if (info->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || !settings::kProjectorCrashFix)
        return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT* c = info->ContextRecord;
    if (c->Rip != Base() + 0x2597C2 || c->Rcx >= 0x10000 || info->ExceptionRecord->NumberParameters < 2 ||
        info->ExceptionRecord->ExceptionInformation[0] != 0)
        return EXCEPTION_CONTINUE_SEARCH;
    uintptr_t ret = 0;
    if (!ReadBytes(c->Rsp, &ret, sizeof(ret)) || ret != Base() + 0x6E84CB)
        return EXCEPTION_CONTINUE_SEARCH;
    c->Rcx = reinterpret_cast<uintptr_t>(&g_projPlaceholder);
    g_projPath.store(c->R14);
    g_projFaults.fetch_add(1);
    return EXCEPTION_CONTINUE_EXECUTION;
}

void ProjectorFixInstall()
{
    static bool done = false;
    if (done)
        return;
    done = true;
    AddVectoredExceptionHandler(1, ProjectorFaultHandler); // (first in line: before the crash logger)
    BPVR_LOG("headlight null skip: exception handler on (GRB.exe+0x2597C2 from GRB.exe+0x6E84CB with a null atlas)");
}

void FrameUpdate()
{
    std::lock_guard<std::mutex> lock(g_stateMutex);
    SyncOutputSize();
    HudScaleFrame(g_setup); // HUD SIZE / OFFSET (game.cpp): every UI entry resized / moved (stereo or not)
    // Effects the menu can't switch off, every frame (the game may re-apply its own value; game.h GAME EFFECTS).
    // GI HOLD (2026-11-25, live): GI off cured the bright/dark flicker, but "off" only stops GI updating -- after a menu
    // (which resets it) the held state was dark until GI ran once (on, then off, by hand). So GI keeps the game's value
    // while flat, runs for 1.5 s whenever stereo starts, and again after the player has moved 25 m since the last run,
    // so the held lighting matches where you are.
    {
        static bool wasSetup = false;
        static unsigned long long giRefreshUntil = 0;
        static double giAt[3] = {};
        const unsigned long long nowMs = GetTickCount64();
        double player[3];
        const uintptr_t lp = ReadGate().localPlayer;
        const bool havePlayer = lp && ReadBytes(lp + 0x20, player, sizeof(player));
        if (g_setup && !wasSetup)
        {
            giRefreshUntil = nowMs + 1500;
            if (havePlayer)
                memcpy(giAt, player, sizeof(giAt));
        }
        wasSetup = g_setup;
        if (g_setup && havePlayer && !settings::kGlobalIllumination)
        {
            const double dx = player[0] - giAt[0], dy = player[1] - giAt[1], dz = player[2] - giAt[2];
            if (dx * dx + dy * dy + dz * dz > 25.0 * 25.0)
            {
                giRefreshUntil = nowMs + 1500;
                memcpy(giAt, player, sizeof(giAt));
                BPVR_LOG("global illumination: moved 25 m, refreshing it for 1.5 s");
            }
        }
        const bool allowGi = settings::kGlobalIllumination || !g_setup || nowMs < giRefreshUntil;
        ApplyGameEffects(settings::kAntiAliasing, settings::kReflections, settings::kLensFlare, allowGi, settings::kVolumetricFog,
                         settings::kScreenSpaceShadows);
        postfx::Frame(); // DEPTH OF FIELD (postfx.cpp): the game's, or the pass dropped
    }
    // SPOTLIGHT CRASH FIX (settings::kProjectorCrashFix; the handler is ProjectorFaultHandler above). Each render path
    // the handler caught is logged for a few seconds after (its +0x690 flags, +0x930 atlas, +0xB58 frame data), so the
    // log shows whether the atlas is missing for good on that path or only some frames.
    ProjectorFixInstall();
    {
        static unsigned long long lastFaults = 0, watchUntil = 0, nextLog = 0;
        const unsigned long long faults = g_projFaults.load();
        const uintptr_t r = g_projPath.load();
        const unsigned long long nowMs = GetTickCount64();
        if (faults != lastFaults)
        {
            if (!lastFaults)
                BPVR_LOG("headlight null skip: caught the null ProjectorAtlas (render path %p, main view %p, second view %p); carrying on",
                         reinterpret_cast<void*>(r), reinterpret_cast<void*>(g_main), reinterpret_cast<void*>(g_view2));
            lastFaults = faults;
            watchUntil = nowMs + 3000;
            snprintf(settings::gProjectorFixNote, sizeof(settings::gProjectorFixNote), "caught %llu time(s)", faults);
        }
        if (r && nowMs < watchUntil && nowMs >= nextLog)
        {
            nextLog = nowMs + 250;
            unsigned char f690 = 0;
            uintptr_t atlas = 0, data = 0, a16b = 0, a169 = 0, a16a = 0;
            Read(r + 0x690, &f690);
            Read(r + 0x930, &atlas);
            Read(r + 0xB58, &data);
            Read(r + 0x16B * 8, &a16b);
            Read(r + 0x169 * 8, &a169);
            Read(r + 0x16A * 8, &a16a);
            BPVR_LOG("headlight null skip: %llu caught; path %p flags %02X atlas %p data %p, entry args %p %p %p", faults, reinterpret_cast<void*>(r),
                     f690, reinterpret_cast<void*>(atlas), reinterpret_cast<void*>(data), reinterpret_cast<void*>(a16b), reinterpret_cast<void*>(a169),
                     reinterpret_cast<void*>(a16a));
        }
    }
    // THERMAL COLOUR FILL (settings::kThermalFill, 2026-12-11): the game's thermal flag on its view is read and cleared every
    // frame (the scene renders normally); hudeye.cpp then draws the thermal palette inside the lens circles only. Whether
    // the game sets the flag again every frame or only when toggled is logged -- if only when toggled, turning thermal off
    // can't be seen and the mode ends 10 frames after the clear.
    {
        static unsigned frameNo = 0, lastSet = 0, sets = 0, resets = 0;
        static bool clearedLast = false;
        ++frameNo;
        bool wanted = false;
        if (g_setup && g_main && settings::kThermalFill && settings::kNvgLensView && settings::kNvgLensCut)
        {
            uint32_t f98 = 0;
            ReadBytes(g_main + 0x98, &f98, 4);
            if (f98)
            {
                if (clearedLast)
                    ++resets;
                ++sets;
                lastSet = frameNo;
                Write(g_main + 0x98, 0u);
                Write(g_main + 0x9C, 0u);
                if (g_view2)
                {
                    Write(g_view2 + 0x98, 0u);
                    Write(g_view2 + 0x9C, 0u);
                }
                if (sets == 1 || sets == 60)
                    BPVR_LOG("thermal colour fill: the game's thermal flag cleared (%u time(s); set again right after a clear %u time(s)%s)", sets, resets,
                             sets == 60 ? (resets >= 55 ? ": it sets it every frame" : ": it does NOT set it every frame") : "");
            }
            clearedLast = f98 != 0;
            wanted = lastSet && frameNo - lastSet <= 10;
        }
        else
            clearedLast = false;
        if (wanted != settings::gThermalWanted)
            BPVR_LOG("thermal colour fill: %s", wanted ? "thermal on: the palette inside the lenses" : "off");
        settings::gThermalWanted = wanted;
    }
    // THERMAL IN BOTH EYES (settings::kThermalBothEyes; live 10:04, NVG presses 7 / 10 / 13 = heat on): the main view's
    // +0x98 went 0 -> 1 and +0x9C 0 -> 0x100 while the second view's stayed 0 -- the game flags its own view only. Both
    // dwords are copied to the second view every frame (off again when the game clears them).
    if (g_setup && g_main && g_view2 && settings::kThermalBothEyes)
    {
        uint32_t flags[2] = {};
        if (ReadBytes(g_main + 0x98, &flags[0], 4) && ReadBytes(g_main + 0x9C, &flags[1], 4))
        {
            uint32_t mine[2] = {};
            ReadBytes(g_view2 + 0x98, &mine[0], 4);
            ReadBytes(g_view2 + 0x9C, &mine[1], 4);
            if (mine[0] != flags[0] || mine[1] != flags[1])
            {
                Write(g_view2 + 0x98, flags[0]);
                Write(g_view2 + 0x9C, flags[1]);
                static int logs = 0;
                if (logs++ < 20)
                    BPVR_LOG("thermal in both eyes: second view +0x98 / +0x9C %08X %08X -> the main view's %08X %08X", mine[0], mine[1], flags[0], flags[1]);
            }
        }
    }
    const bool otherOutputs = OtherOutputsRendering();
    // A closing menu's effects outlast its state by a few frames (live: re-adding the second view 19 ms after the
    // menu closed crashed at the same render-feature pass), so stereo waits kMenuStereoDelay after it.
    // Menu pages (game.h MENU PAGES): the shop, the bivouac, NPC dialogs and the back menu each put one up.
    // CONVERSATIONS STAY IN STEREO (2026-11-24, fourth test): talking to a vendor showed page 0x17 (the conversation,
    // in the world) for 6 s, then 0x18 (the shop) for a minute. Flat, the conversation came out black but for its UI,
    // so 0x17 keeps the eyes; the shop page still goes flat.
    constexpr int kConversationPage = 0x17;
    const int page = MenuPageId();
    const bool flatPage = settings::kFlatOnMenuPage && page > 0 && page != kConversationPage;
    static int lastPage = -2;
    if (page != lastPage)
    {
        if (page > 0)
            BPVR_LOG("menu page 0x%X up (%s)%s", page, MenuPageName(page), flatPage ? ": flat screen" : ": stays in stereo");
        else if (page == 0 && lastPage > 0)
            BPVR_LOG("menu page 0x%X closed", lastPage);
        lastPage = page;
    }
    const bool menuState = BackMenuOpen() || flatPage;
    static bool lastMenu = false;
    static unsigned long long menuClosedAt = 0;
    if (menuState != lastMenu)
    {
        BPVR_LOG(menuState ? "menu OPEN: flat screen" : "menu closed");
        lastMenu = menuState;
        if (!menuState)
        {
            menuClosedAt = GetTickCount64();
            if (settings::kRecenterOnMenuExit) // (2026-12-06) recenter + standing height on leaving a menu
                settings::PressRecenterStanding();
        }
    }
    const bool menu = menuState || (menuClosedAt && GetTickCount64() - menuClosedAt < static_cast<unsigned long long>(settings::kMenuStereoDelay * 1000.0f));
    const bool want = !g_disabled && settings::kStereo && !otherOutputs && !menu && g_gateActive.load() && vr::IsConnected();
    if (!want)
    {
        TeardownLocked(g_disabled ? "disabled" : menu ? "a menu is open" : otherOutputs ? "another engine output is rendering (menu preview?)" : !settings::kStereo ? "turned off in the dashboard" : !vr::IsConnected() ? "SteamVR not connected" : "no player camera");
        return;
    }
    GateInputs gate = ReadGate();
    if (!IsPlayerCameraActive(gate))
    {
        TeardownLocked("no player camera");
        return;
    }
    // ALTERNATING EYE SWITCHED (2026-12-10, user: AER only renders correctly after a menu restarts stereo): when it
    // turns on or off (the dashboard, or ALTERNATING EYE IN VEHICLES) stereo is torn down and set up again next frame,
    // as leaving a menu does.
    {
        static bool lastAer = settings::AerOn();
        const bool aerNow = settings::AerOn();
        if (aerNow != lastAer)
        {
            lastAer = aerNow;
            if (g_setup)
            {
                BPVR_LOG("stereo: alternating eye turned %s%s: setting stereo up again", aerNow ? "on" : "off",
                         settings::kAerInVehicles && settings::gInVehicle && !settings::kAlternatingEye ? " (vehicle)" : "");
                TeardownLocked("alternating eye switched");
                return;
            }
        }
    }
    if (g_setup && (gate.mainView != g_main || gate.mainOutput != g_output))
    {
        BPVR_LOG("stereo: the main view / output changed (level load?): setting up again");
        g_setup = false;
        g_view2 = 0; // went away with the old output
    }
    if (!g_setup && !SetupLocked(gate))
        return;
    UpdateEyesLocked();
}

bool HookSlot10(void* self)
{
    bool result = g_originalSlot10 ? g_originalSlot10(self) : false;
    g_callbacks.fetch_add(1, std::memory_order_relaxed);
    g_lastCallbackMs.store(GetTickCount64(), std::memory_order_relaxed);
    FrameUpdate();
    return result;
}

// The object is built lazily on the game's first frames, and its constructor would overwrite our vtable pointer:
// (re)installed from Present whenever it isn't ours.
void EnsureFrameCallback()
{
    const uintptr_t object = Base() + kFrameCallbackObject;
    uintptr_t vptr = 0;
    if (!Read(object, &vptr) || !vptr)
        return;
    if (g_shadowVtable && vptr == reinterpret_cast<uintptr_t>(&g_shadowVtable[1]))
        return;
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(Base() + reinterpret_cast<const IMAGE_DOS_HEADER*>(Base())->e_lfanew);
    if (vptr < Base() || vptr >= Base() + nt->OptionalHeader.SizeOfImage)
        return; // not built yet (or something else)
    static uintptr_t table[1 + kShadowSlots];
    if (!ReadBytes(vptr - sizeof(uintptr_t), table, sizeof(table)))
        return;
    g_originalSlot10 = reinterpret_cast<Slot10Fn>(table[1 + 2]);
    if (table[1 + 2] != Base() + kReturnFalseStub)
        BPVR_LOG("frame callback: slot +0x10 is GRB.exe+%IX, not the expected return-false stub (hooked anyway)",
                 table[1 + 2] - Base());
    table[1 + 2] = reinterpret_cast<uintptr_t>(&HookSlot10);
    g_shadowVtable = table;
    uintptr_t shadow = reinterpret_cast<uintptr_t>(&table[1]);
    if (Write(object, shadow))
        BPVR_LOG("frame callback installed: object GRB.exe+%IX, vtable GRB.exe+%IX -> shadow %p", kFrameCallbackObject,
                 vptr - Base(), reinterpret_cast<void*>(shadow));
}

} // namespace

bool InstallFrameCallback()
{
    g_buildOk.store(true);
    StartMenuWatch();
    EnsureFrameCallback();
    return true;
}

void OnPresent()
{
    const unsigned long long now = GetTickCount64();

    // Gate, debounced.
    static unsigned long long changedSince = 0;
    static bool raw = false;
    GateInputs gate = ReadGate();
    PlayerIdentityFrame(gate); // PLAYER IDENTITY: the local player's changes logged
    bool active = IsPlayerCameraActive(gate);
    if (active != raw)
    {
        raw = active;
        changedSince = now;
    }
    const float held = (now - changedSince) / 1000.0f;
    if (raw != g_gateActive.load() && held >= (raw ? settings::kGateOnSeconds : settings::kGateOffSeconds))
    {
        g_gateActive.store(raw);
        BPVR_LOG("player camera %s (mode %d, local player %p, main view %p, output %p, %d views)", raw ? "ACTIVE" : "inactive",
                 gate.cameraMode, reinterpret_cast<void*>(gate.localPlayer), reinterpret_cast<void*>(gate.mainView),
                 reinterpret_cast<void*>(gate.mainOutput), gate.viewCount);
    }
    static int lastMode = -2;
    static bool lastPlayer = false;
    if (gate.cameraMode != lastMode || (gate.localPlayer != 0) != lastPlayer)
    {
        BPVR_LOG("gate inputs: camera mode %d, local player %s, main view %p, %d views", gate.cameraMode,
                 gate.localPlayer ? "yes" : "no", reinterpret_cast<void*>(gate.mainView), gate.viewCount);
        lastMode = gate.cameraMode;
        lastPlayer = gate.localPlayer != 0;
    }
    vr::SetWanted(true); // from the first Present: the controllers work in the menus, which show on a screen in the headset

    if (!g_buildOk.load())
        return;
    static unsigned long long nextCheck = 0;
    if (now >= nextCheck)
    {
        nextCheck = now + 1000;
        EnsureFrameCallback();
    }
    const unsigned long long last = g_lastCallbackMs.load(std::memory_order_relaxed);
    const bool callbackAlive = last != 0 && now - last < static_cast<unsigned long long>(settings::kFrameCallbackFallbackSeconds * 1000);
    // Loading: the camera stopped, or the callback has run before but not in the last kLoadingAfterMs.
    const bool loading = g_cameraStale.load() || (last != 0 && now - last >= static_cast<unsigned long long>(settings::kLoadingAfterMs));
    if (loading != g_loading.exchange(loading))
        BPVR_LOG(loading ? "loading (camera / frame stopped): flat screen in the headset" : "loading over: stereo again");
    // Fallback: the frame callback NEVER ran, so drive the views from here (not frame-synced: may jitter).
    static unsigned long long wantedSince = 0;
    if (!(g_gateActive.load() && vr::IsConnected()))
        wantedSince = 0;
    else if (wantedSince == 0)
        wantedSince = now;
    if (g_callbacks.load() == 0 && wantedSince &&
        now - wantedSince > static_cast<unsigned long long>(settings::kFrameCallbackFallbackSeconds * 1000))
    {
        if (!g_fallbackLogged)
        {
            g_fallbackLogged = true;
            BPVR_LOG("frame callback silent (%lld calls so far): driving the views from Present instead", g_callbacks.load());
        }
        FrameUpdate();
    }
    else if (!callbackAlive && g_setup && !g_gateActive.load())
        FrameUpdate(); // let the views go back to one even when the callback stops

    // FLAT AT WINDOW SIZE: while stereo is off, the flat game renders at the window's size, not the render scale's.
    {
        bool setup;
        {
            std::lock_guard<std::mutex> lock(g_stateMutex);
            setup = g_setup;
        }
        FlatViewRect(!setup);
    }

    static unsigned long long nextStats = 0;
    if (now >= nextStats)
    {
        nextStats = now + 10000;
        BPVR_DETAIL("frame callback: %lld calls", g_callbacks.load());
    }
}

void NoteBackBuffer(unsigned width, unsigned height)
{
    g_backBufferW.store(width);
    g_backBufferH.store(height);
}

bool ViewFrustum(int view, float out[4], bool* alternating)
{
    const unsigned long long at = g_viewFrustumAt.load(std::memory_order_relaxed);
    if (!at || GetTickCount64() - at > 250 || view < 0 || view > 1)
        return false;
    for (int k = 0; k < 4; ++k)
        out[k] = g_viewFrustum[view][k].load(std::memory_order_relaxed);
    if (alternating)
        *alternating = g_viewFrustumAer.load(std::memory_order_relaxed);
    return true;
}

// CAMERA STEER (above): the right stick the XInput hook sends instead of the player's turn stick. False = not steering
// (the player's own turn stick goes to the game, as before).
bool CameraSteer(float* x, float* y)
{
    const unsigned long long t = g_steerTick.load(std::memory_order_relaxed);
    if (!t || GetTickCount64() - t > 150)
        return false;
    *x = g_steerX.load(std::memory_order_relaxed);
    *y = g_steerY.load(std::memory_order_relaxed);
    return true;
}

bool StampForPresent(vr::FrameStamp* out)
{
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        if (!g_setup)
            return false;
    }
    if (g_loading.load())
        return false; // a loading screen: drawn once across the window, shown flat
    std::lock_guard<std::mutex> lock(g_stampMutex);
    if (g_frame == 0)
        return false;
    uint64_t want = g_frame > static_cast<uint64_t>(settings::kRenderPoseLagFrames) ? g_frame - settings::kRenderPoseLagFrames : 1;
    const StampEntry& e = g_stamps[want % 8];
    *out = e.frame == want ? e.stamp : g_stamps[g_frame % 8].stamp;
    return true;
}

bool WorldToTracking(const double world[3], const float worldRot[4], float pos[3], float rot[4])
{
    std::lock_guard<std::mutex> lock(g_w2tMutex);
    if (!g_w2tTick || GetTickCount64() - g_w2tTick > 250)
        return false;
    const Quat inv = Conjugate(g_w2tPlace);
    const Vec3 d = V3(static_cast<float>(world[0] - g_w2tOrigin[0]), static_cast<float>(world[1] - g_w2tOrigin[1]),
                      static_cast<float>(world[2] - g_w2tOrigin[2]));
    const Vec3 t = Rotate(inv, d);
    pos[0] = g_w2tHmd.x + t.x;
    pos[1] = g_w2tHmd.y + t.y;
    pos[2] = g_w2tHmd.z + t.z;
    const Quat r = NormalizeQ(Mul(inv, Q(worldRot[0], worldRot[1], worldRot[2], worldRot[3])));
    rot[0] = r.x;
    rot[1] = r.y;
    rot[2] = r.z;
    rot[3] = r.w;
    return true;
}

// (2026-12-10, user: the slots "shift with the movement") The same, for a point given RELATIVE TO THE PLAYER (world axes):
// measured against the player's place read with this frame's head point, not the one the caller read at another time
// -- while moving, the two differ by the movement between them (and, with the view anchor, the head point is smoothed
// against the player read with it).
bool WorldToTrackingRel(const double rel[3], const float worldRot[4], float pos[3], float rot[4])
{
    double world[3];
    {
        std::lock_guard<std::mutex> lock(g_w2tMutex);
        if (!g_w2tHavePlayer)
            return false;
        for (int k = 0; k < 3; ++k)
            world[k] = g_w2tPlayer[k] + rel[k];
    }
    return WorldToTracking(world, worldRot, pos, rot);
}

} // namespace bpvr::stereo

namespace bpvr::stereo {
bool Views(uintptr_t* main, uintptr_t* second)
{
    *main = g_setup ? g_main : 0;
    *second = g_setup ? g_view2 : 0;
    return *main && *second;
}
} // namespace bpvr::stereo
