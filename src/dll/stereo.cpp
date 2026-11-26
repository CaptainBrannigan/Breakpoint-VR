#include "stereo.h"

#include "crashlog.h"
#include "game.h"
#include "log.h"
#include "settings.h"
#include "taa.h"

#include "../vr/bp_math.h"

#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>

namespace bpvr::stereo {
namespace {

using namespace bpvr::game;

std::atomic<bool> g_gateActive{false};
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
void RestoreGameCamera();
void LendEyeState(bool rightEye);
bool g_aerSkipping = false; // alternating eye has a view's skip flag (+0x92) set
bool g_view2Primary = false; // AddView counted it in the output's +0x58
float g_rightHeight = 1.0f;   // the right view's height as a fraction of the output (kSeparateTaaHistory)
bool g_jitterForced = false;      // the main view's TAA jitter flag is held off (kTaaJitter 2 / AA off)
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


// Under g_stateMutex.
void TeardownLocked(const char* why)
{
    if (!g_setup)
        return;
    if (g_jitterForced)
    {
        Write<unsigned char>(g_main + 0x97, g_savedMainJitter); // flat again: the main view's TAA jitter is the game's
        g_jitterForced = false;
    }
    RestoreGameCamera(); // flat again: the game camera's own FOV
    LendEyeState(false); // alternating eye: each view gets its own scene renderer and task set back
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
        BPVR_LOG("stereo: creating the second view FAILED: stereo off for this session");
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
    // TAA (2026-11-25, live): with both eyes the same size, TAA blended each eye with the other eye's last frame (a
    // translucent copy of the near character to the side). Not shared through the views' own per-feature tables
    // ([sceneRenderer+0x41E8] logged 0 shared / 0 swapped), and per view are the previous-frame matrices (GRB.exe+618680)
    // and the jitter (GRB.exe+605280); making the right eye 2 rows shorter fixed it, so the renderer's size-keyed
    // render-target pool was handing the history over. The worker crops the right eye's shorter image accordingly.
    float outSize[2] = {};
    ReadBytes(output + kOutputSize, outSize, sizeof(outSize));
    const bool unequal = settings::kSeparateTaaHistory && outSize[1] > 100.0f;
    g_rightHeight = unequal ? 1.0f - 2.0f / outSize[1] : 1.0f;
    SetRect(g_view2, 0.5f, 0.5f, g_rightHeight);
    if (unequal)
        BPVR_LOG("separate TAA history: the right eye renders %.0f rows, the left %.0f", outSize[1] - 2.0f, outSize[1]);
    // The pointer goes into the free slot first, so the renderer never sees an empty entry once the count grows.
    g_view2Primary = settings::kSecondViewPrimary;
    Write<unsigned char>(g_view2 + kViewPrimary, g_view2Primary ? 1 : 0);
    Write(views + 8, g_view2);
    if (!GuardedAddView(output, g_view2, main + kViewHandle))
    {
        BPVR_LOG("stereo: AddView FAILED: stereo off for this session");
        Write<unsigned short>(output + kOutputCount, 1);
        SetRect(main, 0.0f, 1.0f);
        Write(main + kViewMode, g_savedMainMode);
        Write(scene + 0x1B4, g_savedSceneMode);
        g_disabled = true;
        return false;
    }
    static uintptr_t initDoneFor = 0;
    bool firstInit = false;
    if (settings::kSecondViewFirstInit && initDoneFor != g_view2)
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
             size[0] * 0.5f, !settings::kSecondViewFirstInit ? "off" : initDoneFor == g_view2 && !firstInit ? "done before" : firstInit ? "run" : "FAULTED",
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
// pose, or bone kHeadBone alone), then kEyeForward ahead (horizontally, where the view faces) and kEyeUp up.
// Guards, all relative to the player's position so walking never trips them:
//  - a jump of more than 0.3 m from the last frame is held off for up to 3 frames (a torn read while the animation
//    job writes the pose);
//  - a frame without the skeleton keeps the last head offset for up to 0.5 s, so the view never drops to the
//    third-person camera for a frame.
bool HeadAnchor(const Vec3& viewForward, double out[3])
{
    static bool loggedMissing = false;
    static int loggedBone = -2;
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
    const bool used = PlayerHeadPoint(gate.localPlayer, settings::kHeadBone, head, &source);
    static const char* loggedSource = nullptr;
    static unsigned long long nextHeightLog = 0;
    const unsigned long long now = GetTickCount64();
    if (used && (source != loggedSource || settings::kHeadBone != loggedBone))
    {
        loggedSource = source;
        loggedBone = settings::kHeadBone;
        BPVR_LOG("first person: eyes at %s, %.2f m above the player's position", source, head[2] - player[2]);
    }
    // Every 5 s: the head's height above the player's position, so the log shows it following crouch / prone.
    if (used && now >= nextHeightLog)
    {
        nextHeightLog = now + 5000;
        BPVR_LOG("first person: head %.2f m above the player's position, %.2f m out from it", head[2] - player[2],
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
    out[0] = player[0] + rel[0] + f.x * settings::kEyeForward;
    out[1] = player[1] + rel[1] + f.y * settings::kEyeForward;
    out[2] = player[2] + rel[2] + settings::kEyeUp;
    return true;
}

// TAA PREVIOUS FRAME (2026-11-25). TAA in stereo removes the ghosting (separate history) but neither anti-aliases nor
// takes its jitter back out -- what TAA does when it throws its history away every frame, e.g. because it reprojects
// with the wrong previous-frame camera. The engine saves each view's previous frame at its end-of-frame copy
// (GRB.exe+618680: pose +0xE0 -> +0x8B0, +0x4B0 -> +0x9A0, +0x790 -> +0x900, +0x5A0 -> +0x950, 0x50 bytes each).
// Each frame this checks, for the left view, whether the previous-frame pose found at our callback is the eye we wrote
// last frame (right) or this frame's game camera (the copy ran between the camera update and us: wrong), logged
// every 10 s. Live it was always last frame's eye: the view's own record is right. The TAA keeps its OWN previous
// camera, in its one shared object (taa.cpp TAA HISTORY PER EYE).
struct PrevBlocks
{
    uintptr_t view = 0;
    uint64_t frame = 0;
    unsigned char pose[0x50], m4b0[0x50], m790[0x50], m5a0[0x50];
};
PrevBlocks g_prev[2];
uint64_t g_prevFrame = 0;

void PreviousFrameCheck(const double camPos[3])
{
    ++g_prevFrame;
    static long long frames = 0, matchEye = 0, matchCam = 0;
    static unsigned long long nextLog = 0;
    const uintptr_t views[2] = {g_main, g_view2};
    for (int e = 0; e < 2; ++e)
    {
        const PrevBlocks& p = g_prev[e];
        if (p.view != views[e] || p.frame + 1 != g_prevFrame)
            continue; // only right after a frame we rendered
        if (e == 0)
        {
            double prevPos[3];
            if (ReadBytes(views[e] + 0x8B0, prevPos, sizeof(prevPos)))
            {
                ++frames;
                if (memcmp(prevPos, p.pose, sizeof(prevPos)) == 0)
                    ++matchEye;
                else if (memcmp(prevPos, camPos, sizeof(prevPos)) == 0)
                    ++matchCam;
            }
        }
    }
    const unsigned long long now = GetTickCount64();
    if (now >= nextLog)
    {
        if (nextLog && frames)
            BPVR_LOG("TAA previous frame (left view, at our callback): last frame's eye in %lld, this frame's game camera in %lld, "
                     "something else in %lld of %lld frames",
                     matchEye, matchCam, frames - matchEye - matchCam, frames);
        nextLog = now + 10000;
        frames = matchEye = matchCam = 0;
    }
}

void SavePreviousFrame()
{
    const uintptr_t views[2] = {g_main, g_view2};
    for (int e = 0; e < 2; ++e)
    {
        PrevBlocks& p = g_prev[e];
        p.view = views[e];
        p.frame = g_prevFrame;
        ReadBytes(views[e] + 0xE0, p.pose, sizeof(p.pose));
        ReadBytes(views[e] + 0x4B0, p.m4b0, sizeof(p.m4b0));
        ReadBytes(views[e] + 0x790, p.m790, sizeof(p.m790));
        ReadBytes(views[e] + 0x5A0, p.m5a0, sizeof(p.m5a0));
    }
}

// GAME CAMERA FOV (2026-11-25). Live: terrain displacement, and the AO darkening of its bumps, covered only a band that
// followed the game camera (it moved when the camera orbited up or down, head still). So the game prepares the terrain
// from its own camera's frustum, 47 degrees tall, not from our eyes.
// The camera manager [GRB.exe+5A65B68] holds that camera's vertical FOV at +0x1B0. The camera -> view apply
// (GRB.exe+10F4560, gameplay mode 3) writes it into the main view's +0x44 every frame, multiplied by [cm+0x70]+0x48
// when cm+0x150 and [cm+0x70]+0x52 are set. (The game's FOV slider is a third-person modifier on top of that.)
// kWideGameCamera keeps what the apply writes at least the headset's vertical FOV plus a margin while stereo runs. It
// checks the result against the main view's +0x44 before our eyes overwrite it:
//  - first by writing +0x1B0, which holds if the game doesn't rewrite it before the apply;
//  - if the apply still writes less after 30 frames, through the multiplier instead.
// The game's own values go back when stereo stops.
struct GameCameraFov
{
    uintptr_t cm = 0;
    int method = 0;      // 0 the FOV field, 1 the multiplier
    int shortFrames = 0; // frames in a row the apply wrote less than wanted
    float lastEyeFov = 0.0f;
    bool wroteFov = false;
    float ourFov = 0.0f, gameFov = 0.0f;
    uintptr_t mod = 0;
    bool wroteScale = false;
    float ourScale = 1.0f, savedScale = 1.0f;
    unsigned char savedEnable = 0;
    bool loggedNoMultiplier = false;
};
GameCameraFov g_camFov;
constexpr uintptr_t kCameraManager = 0x5A65B68;
constexpr float kCameraFovMargin = 0.2618f; // 15 degrees beyond the headset's vertical view, for head pitch

void RestoreScale(GameCameraFov& g)
{
    float scale = 0.0f;
    if (g.mod && g.wroteScale && Read(g.mod + 0x48, &scale) && scale == g.ourScale)
    {
        Write(g.mod + 0x48, g.savedScale);
        Write(g.mod + 0x52, g.savedEnable);
    }
    g.wroteScale = false;
}

void RestoreGameCamera()
{
    GameCameraFov& g = g_camFov;
    float fov = 0.0f;
    if (g.cm && g.wroteFov && Read(g.cm + 0x1B0, &fov) && fov == g.ourFov)
        Write(g.cm + 0x1B0, g.gameFov);
    RestoreScale(g);
    if (g.cm)
        BPVR_LOG("game camera FOV: back to the game's (%.1f deg)", g.gameFov * 57.2958f);
    g = GameCameraFov{};
}

// Called before our eyes overwrite the main view's +0x44, which then holds what the apply wrote this frame.
void WidenGameCamera(float wanted)
{
    GameCameraFov& g = g_camFov;
    if (!settings::kWideGameCamera)
    {
        if (g.cm)
            RestoreGameCamera();
        return;
    }
    uintptr_t cm = 0;
    float fov = 0.0f, applied = 0.0f;
    if (!Read(Base() + kCameraManager, &cm) || !cm || !Read(cm + 0x1B0, &fov))
        return;
    if (cm != g.cm)
    {
        RestoreGameCamera();
        g.cm = cm;
    }
    Read(g_main + kViewVFov, &applied);
    if (!g.wroteFov || fov != g.ourFov)
        g.gameFov = fov; // the game's own value (it wrote a new one)
    // Only frames where the apply ran: otherwise the view still holds our left eye's FOV from last frame.
    const bool applyRan = std::fabs(applied - g.lastEyeFov) > 1e-5f;
    if (applyRan)
        g.shortFrames = applied < wanted - 0.01f ? g.shortFrames + 1 : 0;
    if (g.method == 0 && g.shortFrames >= 30)
    {
        if (g.wroteFov && fov == g.ourFov)
            Write(cm + 0x1B0, g.gameFov);
        g.wroteFov = false;
        g.method = 1;
        g.shortFrames = 0;
        BPVR_LOG("game camera FOV: the game rewrites +0x1B0 before applying it (applied %.1f deg): using the multiplier",
                 applied * 57.2958f);
    }
    if (g.method == 0)
    {
        if (g.gameFov < wanted)
        {
            Write(cm + 0x1B0, wanted);
            g.wroteFov = true;
            g.ourFov = wanted;
        }
        else if (g.wroteFov)
        {
            Write(cm + 0x1B0, g.gameFov); // the game's own is wide enough
            g.wroteFov = false;
        }
    }
    else
    {
        unsigned char active = 0;
        uintptr_t mod = 0;
        Read(cm + 0x150, &active);
        Read(cm + 0x70, &mod);
        if (!active || !mod)
        {
            if (!g.loggedNoMultiplier)
                BPVR_LOG("game camera FOV: the multiplier isn't in use (cm +0x150 %u, +0x70 %p): can't widen", active,
                         reinterpret_cast<void*>(mod));
            g.loggedNoMultiplier = true;
        }
        else
        {
            if (mod != g.mod)
            {
                RestoreScale(g);
                g.mod = mod;
            }
            float scale = 1.0f;
            unsigned char enabled = 0;
            Read(mod + 0x48, &scale);
            Read(mod + 0x52, &enabled);
            if (!g.wroteScale || scale != g.ourScale)
            {
                g.savedScale = scale; // the game's own
                g.savedEnable = enabled;
            }
            const float gameScale = g.savedEnable ? g.savedScale : 1.0f;
            const float s = std::fmax(gameScale, g.gameFov > 0.01f ? wanted / g.gameFov : 1.0f);
            Write(mod + 0x48, s);
            Write<unsigned char>(mod + 0x52, 1);
            g.wroteScale = true;
            g.ourScale = s;
        }
    }
    static unsigned long long nextLog = 0;
    const unsigned long long now = GetTickCount64();
    if (now >= nextLog)
    {
        nextLog = now + 10000;
        BPVR_LOG("game camera FOV: the game's %.1f deg, applied %.1f, wanted %.1f (%s)", g.gameFov * 57.2958f, applied * 57.2958f,
                 wanted * 57.2958f, g.method == 0 ? "FOV field" : "multiplier");
    }
}

// ALTERNATING EYE ENGINE STATE (2026-11-25, branch aer-per-eye-engine-state; kAerEyeState). With one view rendering
// both eyes, the engine's per-view state (culling / visibility / occlusion history, LOD choices, anything that
// estimates camera motion) saw a camera jumping one IPD sideways every frame. Live: cliffs, foliage (not grass) and
// vines 100-200 m away popped constantly, the same in every projection mode. Each view owns a culling task set
// (+0xA28: +0x00 its view, +0x08 its scene renderer, +0x10 the world; made in the view ctor GRB.exe+5FEA50) and a
// scene renderer (+0xA40, 0x4630 bytes, ctor GRB.exe+4A6420 with the view; +0x41D0 its view). On right frames the main
// view borrows the second view's pair (that view is skipped and lends them) and gets its own back on left frames, so
// each eye keeps its own engine history while the main view does all the rendering. The back-pointers follow the
// owner; the swap is refused when they aren't what the ctor wrote. With per-eye depth history, the view's previous-
// frame blocks are the same eye's last render for the whole frame (AerPreviousFrame).
struct ViewOwned
{
    uintptr_t taskSet = 0, sceneRenderer = 0;
};
ViewOwned g_ownMain, g_ownView2;
bool g_lent = false, g_lendRefused = false;

bool ReadOwned(uintptr_t view, ViewOwned* o)
{
    uintptr_t tsView = 0, tsSr = 0, srView = 0;
    if (!Read(view + 0xA28, &o->taskSet) || !Read(view + 0xA40, &o->sceneRenderer) || !o->taskSet || !o->sceneRenderer)
        return false;
    // The ctor's back-pointers: the task set's view and scene renderer, the scene renderer's view.
    return Read(o->taskSet, &tsView) && Read(o->taskSet + 8, &tsSr) && Read(o->sceneRenderer + 0x41D0, &srView) && tsView == view &&
           tsSr == o->sceneRenderer && srView == view;
}

void Attach(uintptr_t view, const ViewOwned& o)
{
    Write(view + 0xA28, o.taskSet);
    Write(view + 0xA40, o.sceneRenderer);
    Write(o.taskSet, view);
    Write(o.sceneRenderer + 0x41D0, view);
}

void LendEyeState(bool rightEye)
{
    if (rightEye == g_lent || !g_main || !g_view2)
        return;
    if (!g_lent)
    {
        if (!ReadOwned(g_main, &g_ownMain) || !ReadOwned(g_view2, &g_ownView2))
        {
            if (!g_lendRefused)
                BPVR_LOG("alternating eye: per-eye engine state REFUSED (task set / scene renderer back-pointers not as expected)");
            g_lendRefused = true;
            return;
        }
        static bool logged = false;
        if (!logged)
            BPVR_LOG("alternating eye: per-eye engine state on (main: task set %p, scene renderer %p; second: %p, %p)",
                     reinterpret_cast<void*>(g_ownMain.taskSet), reinterpret_cast<void*>(g_ownMain.sceneRenderer),
                     reinterpret_cast<void*>(g_ownView2.taskSet), reinterpret_cast<void*>(g_ownView2.sceneRenderer));
        logged = true;
    }
    if (rightEye)
    {
        Attach(g_main, g_ownView2);
        Attach(g_view2, g_ownMain);
    }
    else
    {
        // Back only if the views still hold exactly what was lent (a view the game rebuilt meanwhile keeps its own).
        uintptr_t mainTs = 0, mainSr = 0, secondTs = 0, secondSr = 0;
        Read(g_main + 0xA28, &mainTs);
        Read(g_main + 0xA40, &mainSr);
        Read(g_view2 + 0xA28, &secondTs);
        Read(g_view2 + 0xA40, &secondSr);
        if (mainTs == g_ownView2.taskSet && mainSr == g_ownView2.sceneRenderer && secondTs == g_ownMain.taskSet &&
            secondSr == g_ownMain.sceneRenderer)
        {
            Attach(g_main, g_ownMain);
            Attach(g_view2, g_ownView2);
        }
        else
            BPVR_LOG("alternating eye: the views changed while lent; their objects left as they are");
    }
    g_lent = rightEye;
}

// The main view's previous-frame blocks set to the same eye's last render (two frames back) for the whole frame; the
// engine's end-of-frame copy (GRB.exe+618680: +0xE0 -> +0x8B0, +0x4B0 -> +0x9A0, +0x790 -> +0x900, +0x5A0 -> +0x950)
// left the other eye's there. Only with per-eye engine state: with shared state the occlusion reprojects the other
// eye's depth with these, and meshes flickered (second draft, live).
struct EyeBlocks
{
    bool valid = false;
    uint64_t frame = 0;
    unsigned char pose[0x50], m4b0[0x50], m790[0x50], m5a0[0x50];
};
EyeBlocks g_aerBlocks[2];

void AerPreviousFrame(int eye)
{
    EyeBlocks& b = g_aerBlocks[eye & 1];
    if (b.valid && g_prevFrame - b.frame <= 4)
    {
        WriteBytes(g_main + 0x8B0, b.pose, sizeof(b.pose));
        WriteBytes(g_main + 0x9A0, b.m4b0, sizeof(b.m4b0));
        WriteBytes(g_main + 0x900, b.m790, sizeof(b.m790));
        WriteBytes(g_main + 0x950, b.m5a0, sizeof(b.m5a0));
    }
    b.valid = ReadBytes(g_main + 0xE0, b.pose, sizeof(b.pose)) && ReadBytes(g_main + 0x4B0, b.m4b0, sizeof(b.m4b0)) &&
              ReadBytes(g_main + 0x790, b.m790, sizeof(b.m790)) && ReadBytes(g_main + 0x5A0, b.m5a0, sizeof(b.m5a0));
    b.frame = g_prevFrame;
}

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
    PreviousFrameCheck(cam.pos);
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
    if (!g_haveRef || vr::ConsumeRecenter())
    {
        g_refYaw = hmdYaw;
        g_refPos = hmd.position;
        g_haveRef = true;
        BPVR_LOG("recentred: headset yaw %.1f deg", hmdYaw * 57.2958f);
    }
    const Vec3 zAxis = V3(0, 0, 1);
    const Quat undo = FromAxisAngle(zAxis, -g_refYaw);
    const Quat game = FromAxisAngle(zAxis, YawOf(cam.forward));
    Quat headRot = NormalizeQ(Mul(game, Mul(undo, hmd.rotation)));
    Vec3 headOffset = settings::kPositionalHead ? Rotate(game, Rotate(undo, hmd.position - g_refPos)) : Vec3{};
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
    const bool aer = settings::kAlternatingEye;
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
    // Per-eye engine state: on right frames the main view renders with the second view's scene renderer / task set.
    const bool eyeState = aer && settings::kAerEyeState;
    LendEyeState(eyeState && aerEye == 1);
    const Vec3 right = RightOf(headRot), forward = ForwardOf(headRot), up = UpOf(headRot);

    // FIRST PERSON: the eyes at the player's head bone (game camera when it can't be found).
    double anchor[3] = {cam.pos[0], cam.pos[1], cam.pos[2]};
    if (settings::kFirstPerson)
    {
        double head[3];
        if (HeadAnchor(Rotate(game, V3(0, 1, 0)), head))
            memcpy(anchor, head, sizeof(anchor));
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
    // Before the eyes overwrite the main view's FOV (GAME CAMERA FOV): the game camera covers the headset's view.
    WidenGameCamera(std::fmin(2.0f * std::atan(halfV) + kCameraFovMargin, 2.618f));
    float vfovLog = 0.0f;
    const uintptr_t views[2] = {g_main, g_view2};
    for (int e = 0; e < 2; ++e)
    {
        // ALTERNATING EYE: only this frame's eye, and always into the main view (it renders every frame).
        if (aer && e != aerEye)
            continue;
        const uintptr_t target = aer ? g_main : views[e];
        const bool shortRect = !aer && e == 1; // the second view's rect may be 2 rows shorter (kSeparateTaaHistory)
        const float l = eyes[e].tanLeft, r = eyes[e].tanRight;
        // Up-positive: SteamVR's raw "bottom" is the upward tangent, "top" the downward one (negative).
        const float t = eyes[e].tanBottom, b = eyes[e].tanTop;
        // The frustum this half renders: [hl, hr] x [vb, vt] in tangents, up-positive.
        const bool exactH = settings::kProjectionMode >= 2, exactV = settings::kProjectionMode >= 1;
        const float hl = exactH ? l : -halfH, hr = exactH ? r : halfH;
        const float vb = exactV ? b : -halfV, vt = exactV ? t : halfV;
        const float vfov = 2.0f * std::atan((vt - vb) * 0.5f);
        const float aspectScale =
            eyeAspect > 0.01f ? ((hr - hl) / (vt - vb)) / (shortRect ? eyeAspect / g_rightHeight : eyeAspect) : 1.0f;
        const float offCenter[2] = {(hr + hl) / (hr - hl), (vt + vb) / (vt - vb)};
        Write(target + kViewVFov, vfov);
        Write(target + kViewAspectScale, aspectScale);
        WriteBytes(target + kViewOffCenter, offCenter, sizeof(offCenter));
        Write(target + kViewMinAspect, 0.0f);
        if (target == g_main)
            vfovLog = vfov;

        // Eye offset from the head, SteamVR head axes -> rig.
        const Vec3 eyeLocal = V3(eyes[e].eyeToHead[0][3], -eyes[e].eyeToHead[2][3], eyes[e].eyeToHead[1][3]);
        const Vec3 off = headOffset + Rotate(headRot, eyeLocal);
        const double pos[3] = {anchor[0] + off.x, anchor[1] + off.y, anchor[2] + off.z};
        WriteViewPose(target, pos, right, forward, up);
        if (target == g_main)
            memcpy(lastWrittenLeft, pos, sizeof(lastWrittenLeft)); // what the main view holds (staleness check)
    }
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
    g_camFov.lastEyeFov = vfovLog; // what the main view holds until the next camera apply
    // TAA JITTER (2026-11-25). TAA jitters each view's projection every frame (view +0x97 enable, +0x95 pattern,
    // GRB.exe+605280); live, the jitter stayed visible in both eyes (a constant 1-2 px shake; off in the right view
    // calmed only the right eye, AA off removed it), so TAA isn't taking it back out in stereo. kTaaJitter: 0 the
    // game's, 1 off in the right view, 2 off in both; "Anti-aliasing" off implies 2. TAA without jitter still blends
    // frames. The main view's own flag is put back when stereo stops.
    {
        const int mode = settings::kAntiAliasing ? settings::kTaaJitter : 2;
        unsigned char jl[2] = {}, jr[2] = {}, pl = 0, pr = 0;
        ReadBytes(g_main + 0x95, jl, 1);
        ReadBytes(g_main + 0x97, jl + 1, 1);
        ReadBytes(g_view2 + 0x95, jr, 1);
        ReadBytes(g_view2 + 0x97, jr + 1, 1);
        Read(g_main + kViewPrimary, &pl);
        Read(g_view2 + kViewPrimary, &pr);
        if (mode < 2 && g_jitterForced)
        {
            Write<unsigned char>(g_main + 0x97, g_savedMainJitter);
            g_jitterForced = false;
        }
        // The right view is ours: back to what the left view has when the game's jitter is wanted again.
        if (mode == 0 && jr[1] != jl[1])
            Write<unsigned char>(g_view2 + 0x97, jl[1]);
        if (mode >= 1 && jr[1] != 0)
            Write<unsigned char>(g_view2 + 0x97, 0);
        if (mode == 2 && jl[1] != 0)
        {
            if (!g_jitterForced)
                g_savedMainJitter = jl[1];
            g_jitterForced = true;
            Write<unsigned char>(g_main + 0x97, 0);
        }
        static unsigned long long nextFlagsLog = 0;
        static int loggedMode = -1;
        const unsigned long long nowMs = GetTickCount64();
        if (nowMs >= nextFlagsLog || loggedMode != mode)
        {
            nextFlagsLog = nowMs + 10000;
            loggedMode = mode;
            uintptr_t srl = 0, srr = 0;
            unsigned fl = 0, fr = 0;
            Read(g_main + 0xA40, &srl);
            Read(g_view2 + 0xA40, &srr);
            if (srl)
                Read(srl + 0x250, &fl);
            if (srr)
                Read(srr + 0x250, &fr);
            BPVR_LOG("views: left primary %u, TAA jitter %u pattern %u, scene flags %08X | right primary %u, TAA jitter %u pattern %u, "
                     "scene flags %08X (jitter mode %d)",
                     pl, jl[1], jl[0], fl, pr, jr[1], jr[0], fr, mode);
            // TAA CONSTANTS (2026-11-25): GRB.exe+6F0450 fills each view's shader constants: jitter in pixels at +0x1230
            // (from GRB.exe+611D50, the same table as the projection jitter), (c, 1/c) at +0x1240, and the size the
            // shader turns the jitter into texture coordinates with at +0x598 / +0x59C; its block holds the view at
            // +0x538. Live, the scene renderer (+0xA40) is NOT that block, so it's searched for: the view's sub-objects
            // (+0xA28, +0xA38, +0xA40) and every pointer inside them (or in the view), once per view.
            static uintptr_t blockView[2] = {}, block[2] = {};
            static char blockWhere[2][64] = {};
            for (int e = 0; e < 2; ++e)
            {
                const uintptr_t v = e == 0 ? g_main : g_view2;
                uintptr_t back = 0;
                if (blockView[e] != v || !block[e] || !Read(block[e] + 0x538, &back) || back != v)
                {
                    blockView[e] = v;
                    block[e] = 0;
                    snprintf(blockWhere[e], sizeof(blockWhere[e]), "not found");
                    const uintptr_t subs[3] = {0xA28, 0xA38, 0xA40};
                    for (int s = -1; s < 3 && !block[e]; ++s)
                    {
                        uintptr_t base = v;
                        if (s >= 0 && (!Read(v + subs[s], &base) || base < 0x10000))
                            continue;
                        if (s >= 0 && Read(base + 0x538, &back) && back == v)
                        {
                            block[e] = base;
                            snprintf(blockWhere[e], sizeof(blockWhere[e]), "[view+0x%IX]", subs[s]);
                            break;
                        }
                        const uintptr_t span = s < 0 ? 0xB00 : 0x4900;
                        for (uintptr_t off = 0; off < span && !block[e]; off += 8)
                        {
                            uintptr_t p = 0;
                            if (Read(base + off, &p) && p >= 0x10000 && !(p & 7) && Read(p + 0x538, &back) && back == v)
                            {
                                block[e] = p;
                                if (s < 0)
                                    snprintf(blockWhere[e], sizeof(blockWhere[e]), "[view+0x%IX]", off);
                                else
                                    snprintf(blockWhere[e], sizeof(blockWhere[e]), "[[view+0x%IX]+0x%IX]", subs[s], off);
                            }
                        }
                    }
                }
                unsigned size[2] = {};
                float jit[2] = {}, cc[2] = {}, uvp[4] = {}, px[2] = {};
                ReadBytes(v + 0xCC, px, sizeof(px));
                if (block[e])
                {
                    ReadBytes(block[e] + 0x598, size, sizeof(size));
                    ReadBytes(block[e] + 0x1230, jit, sizeof(jit));
                    ReadBytes(block[e] + 0x1240, cc, sizeof(cc));
                    ReadBytes(block[e] + 0x1250, uvp, sizeof(uvp));
                }
                BPVR_LOG("TAA constants, %s eye: block %s, view pixels %.0fx%.0f, shader size %ux%u, jitter %.3f %.3f px, c %.3f / %.3f, "
                         "uv %.5f %.5f %.5f %.5f",
                         e == 0 ? "left" : "right", blockWhere[e], px[0], px[1], size[0], size[1], jit[0], jit[1], cc[0], cc[1], uvp[0], uvp[1],
                         uvp[2], uvp[3]);
            }
        }
    }
    if (!GuardedUpdateMatrices(g_main, g_view2))
    {
        BPVR_LOG("stereo: UpdateMatrices faulted: stereo off for this session");
        g_disabled = true;
        TeardownLocked("fault");
        return;
    }
    SavePreviousFrame(); // the matrices this frame renders with, for the next frame's TAA check
    if (eyeState)
        AerPreviousFrame(aerEye); // with per-eye engine state: this eye's own previous render for the whole frame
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
                BPVR_LOG("views skipped by the engine in the last 10 s: left %lld, right %lld of %lld frames", skipped[0], skipped[1], frames);
            nextSkipLog = nowSkip + 10000;
            skipped[0] = skipped[1] = frames = 0;
        }
    }
    // IK groundwork: after the eyes are placed (so the camera isn't moved by it), the render test (game.cpp).
    PoseRenderTest(ReadGate().localPlayer, settings::kIkRenderTest);
    taa::OnStereoFrame(g_main, g_view2); // TAA history per eye: find / hook the TAA object, log
    stamp.valid = true;
    stamp.stereo = true;
    memcpy(stamp.head, stampHead, sizeof(stamp.head)); // alternating eye: the pair's head pose
    stamp.rightHeight = aer ? 1.0f : g_rightHeight; // alternating: the right eye renders in the main view's full rect
    stamp.eye = aer ? aerEye : -1;
    stamp.pairId = aerPair;
    stamp.sourceHalf = aer ? 0 : -1; // alternating: the fresh eye is always in the main view's (left) half
    // Per axis: a centred axis is cropped by the worker, an exact one is submitted whole.
    stamp.tanHalfH = settings::kProjectionMode >= 2 ? 0.0f : halfH;
    stamp.tanHalfV = settings::kProjectionMode >= 1 ? 0.0f : halfV;
    PushStamp(stamp);

    static unsigned long long nextLog = 0;
    unsigned long long now = GetTickCount64();
    if (now >= nextLog)
    {
        nextLog = now + 5000;
        BPVR_LOG("eyes: left vFOV %.1f deg, half aspect %.3f, game yaw %.1f, head yaw %.1f pitch %.1f", vfovLog * 57.2958f, eyeAspect,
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
        BPVR_LOG("output SetRect faulted");
}

void FrameUpdate()
{
    std::lock_guard<std::mutex> lock(g_stateMutex);
    SyncOutputSize();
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
            EnforceSupersampling(settings::kGameSupersampling); // once per stereo start, not per frame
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
    }
    if (settings::ConsumeFindSkeletonButton())
    {
        PlayerSkeleton found;
        PlayerSkeletonFor(ReadGate().localPlayer, &found, true); // the search runs (and logs) on the background thread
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
            menuClosedAt = GetTickCount64();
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

    static unsigned long long nextStats = 0;
    if (now >= nextStats)
    {
        nextStats = now + 10000;
        BPVR_LOG("frame callback: %lld calls", g_callbacks.load());
    }
}

void NoteBackBuffer(unsigned width, unsigned height)
{
    g_backBufferW.store(width);
    g_backBufferH.store(height);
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

} // namespace bpvr::stereo
