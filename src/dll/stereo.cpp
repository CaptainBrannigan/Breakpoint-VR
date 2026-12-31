#include "stereo.h"

#include "aermark.h"
#include "audiolistener.h"
#include "crashlog.h"
#include "game.h"
#include "hudsrc.h"
#include "phonewatch.h"    // (2026-12-23 later, review PHONE 5: the phone's SetHidden calls, from the frame callback after FrameUpdate)
#include "phoenixcensus.h" // (PHOENIX HUD CENSUS, 2026-12-23: its game-side frames, from the frame callback)
#include "hudcap.h"        // (GAME HUD SCREENS, 2026-12-23: the HUD elements' game-side reads, from the frame callback)
#include "reloadlearn.h"   // (RELOAD LEARN, 2026-12-24: the game's own reload sounds, posted from the frame callback)
#include "hooks.h"         // (2026-12-23, review stereo-input[3]: RbMenuHasStick's RB-held stand-in reads the pad the game got)
#include "log.h"
#include "settings.h"
#include "binoview.h" // BINOCULARS (2026-12-24): the game's camera field for the zoom
#include "postfx.h"
#include "taa.h"
#include "vkcore.h"
#include "vkao.h"
#include "aerconst.h"
#include "nvg.h"
#include "vr_input.h"
#include "vehicle.h"
#include "perf.h"
#include "viewsteer.h"
#include "prof.h" // (GPU TIME PER VIEW / TWO IMAGES, 2026-12-19: the frame's views and outputs, our second output's image)
#include "scoperender.h" // (SCOPE RENDER, 2026-12-24: our scope output's image and what is live, for the other threads)
#include "texrecycle.h"   // (DX11 TEXTURE RECYCLING, 2026-12-30: on while our scope output is live)
#include "vkscope.h"     // (SCOPE RENDER IN THE VULKAN HOST, 2026-12-30: O3 a window output on our hidden window there)

#include "../vr/bp_math.h"

#include <windows.h>
#include <d3d11.h> // (TWO IMAGES, 2026-12-19: GetDesc of the texture found behind our second output's target set)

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
// HANDS AT THE SOLVE (2026-12-16; NewestHandRel): this frame callback's placement of the controllers in the head bone mode --
// world = the Head bone + eyeOff + place * (controller - headset) -- kept so the pose solve can place them again from the
// newest sample (leaf lock).
std::mutex g_handBasisMutex;
Quat g_handBasisPlace{};
double g_handBasisEyeOff[3] = {};
// (review 2026-12-16 #0) The eye offset was turned with the callback's headset; the newest sample's headset turns it on:
// headRot = B * headset, so the offset with the newest headset = B * new * conj(callback's) * conj(B) * the stored one.
Quat g_handBasisB{};
Quat g_handBasisHmdRot{};
unsigned long long g_handBasisTick = 0;
// HEAD POSITION LAG (2026-12-17; settings::kHbHeadPosLagFix; HeadIkNewest): this frame callback's head target as sent, with the
// headset's head pivot (tracking space) and the room -> world placement it was built with, so the pose solve can move the
// target on by the headset's own movement since then (its newest sample). ok = the lag fix applies (on foot, not a seat / scene).
std::mutex g_hbSentMutex;
bool g_hbSentOk = false;
float g_hbSentDelta[3] = {};
Vec3 g_hbSentPivot{};
Quat g_hbSentPlace{};
uint64_t g_hbSentSeq = 0;
unsigned long long g_hbSentTick = 0;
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
// FRAME-SEQUENTIAL (2026-12-19; SetupFrameSeqLocked): the latest frame update's eye fills the whole output (FullFrameEye).
std::atomic<bool> g_viewFrustumFull{false};
std::atomic<unsigned long long> g_viewFrustumAt{0};
// ROW TRIM (2026-12-18; RowTrim): the top rows each two-view eye leaves out as a fraction of the output's height (0 = none),
// stored with g_viewFrustum (its timestamp says whether it is current).
std::atomic<float> g_rowTrimFrac{0.0f};
// ROW TRIM: the centred half-extents the last trimmed frame update was cut from (the no-head stamp's crop; g_stateMutex).
// (2026-12-20, COLUMN TRIM: also the last column-trimmed one.)
float g_trimHalfH = 0.0f, g_trimHalfV = 0.0f;
// COLUMN TRIM (2026-12-20; ViewRect / ColumnTrim / ViewForWidth; user: "Trim the right eye's unused columns inside two-view ...
// build this"): per view, the part of its half it renders this frame update -- u0, v0, u1, v1 as fractions of the half (0, 0,
// 1, 1 = all; v0 = the row trim's k / H) -- and its pixel size (the engine's rounding of the rectangle: whole pixels by
// construction), stored with g_viewFrustum (its timestamp says whether it is current). g_colTrimOn: some view's columns trimmed.
std::atomic<float> g_viewUv[2][4];
std::atomic<int> g_viewPx[2][2];
std::atomic<bool> g_colTrimOn{false};
// AER FRAME EYE (2026-12-17; AerFrameEye): the eye the latest callback set the main view up for (-1 not alternating), and when.
std::atomic<int> g_aerFrameEye{-1};
std::atomic<unsigned long long> g_aerFrameEyeAt{0};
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
// RECENTRE AT STEREO START (2026-12-15, review SL-4; log: two "recentred:" lines 15-46 ms apart after every menu). Every
// set-up used to clear g_haveRef, so every stereo start -- each menu, each death, the alternating-eye switch's own re-setup
// -- re-took the room's forward and centre whatever "Recenter + standing height after menus" said (off, P0 still
// recentred), and the menu exit's press, left pending for the flat screen, re-placed the screen in the menu delay and came
// back as a second recentre at the stereo view's second frame (the first-frame test short-circuited the press). Now the
// room reference is kept across teardowns and taken again at a stereo start only: the first one, after the player changed
// (PlayerGeneration), after SteamVR was gone (its tracking space may have changed), or with kRecenterOnMenuExit on (as
// before for those profiles: once, never twice) -- never at a re-setup (ALTERNATING EYE SWITCHED, SECOND VIEW STILL
// LISTED). The press is read every frame (UpdateEyesLocked).
unsigned g_refPlayerGen = 0; // PlayerGeneration() when the reference was taken
bool g_refVrLost = false;    // SteamVR was not connected since the last set-up
// AER PAIR RESET (2026-12-15, review SL-8): stereo set-ups so far; UpdateEyesLocked's alternating-eye pair state (the eye
// rendered last, the pair's held rotation) starts again on a fresh left eye at each one, never reusing a pre-menu pair.
unsigned g_setupCount = 0;
bool g_hbViewReset = false; // (HEAD BONE VIEW: the view's neutral against the animated head taken again -- the recenter)
float g_refYaw = 0.0f;
Vec3 g_refPos;
// HEAD BONE PIVOT REFERENCE (2026-12-14 evening; the investigation of user: "off centre", "can't move", the camera "forced
// back to the centre"). The headset's rotation at the recenter with its yaw taken off (its tilt): with the recenter's yaw
// it gives the head pivot AT the recenter -- the reference the head bone body IK and its recentre creep measure from.
Quat g_refTilt{};

// HEAD BONE PIVOT REFERENCE: the head pivot (the headset less the head bone eye offset, kHeadBoneEyeCm, turned with it)
// less its reference (the recentre spot less the same offset turned by the recenter's yaw and tilt), in tracking space.
// Until this evening the reference turned the offset by the headset's CURRENT yaw, so a level head turn read as the
// headset's own arc round the neck -- 2 * rho * sin(turn / 2), 16-22 cm at 180 deg -- turning in place leaned the body
// and started Body Follows (log 19:41:41: a 134 deg head turn, the follow driven by it). The other profiles' lean has
// measured against the recenter's fixed yaw since 2026-12-03. With a standing eye height (refPos.z is it) the reference's
// height is a level look's, as that height is measured looking level (since 2026-12-17 exactly: LevelEyeHeight below takes the
// eye offset's pitch arc off every measurement of it). *refEye (optional): the reference's offset.
Vec3 HeadBonePivotDiff(const Pose& hmd, const Vec3& refPos, Vec3* refEye = nullptr)
{
    const Vec3 e = V3(settings::kHeadBoneEyeCm[0] * 0.01f, settings::kHeadBoneEyeCm[1] * 0.01f, settings::kHeadBoneEyeCm[2] * 0.01f);
    const Vec3 pivotNow = hmd.position - Rotate(hmd.rotation, e);
    Vec3 re = Rotate(FromAxisAngle(V3(0.0f, 0.0f, 1.0f), g_refYaw), Rotate(g_refTilt, e));
    if (settings::kStandingHeightCm > 0.0f)
        re.z = e.z;
    if (refEye)
        *refEye = re;
    return pivotNow - (refPos - re);
}

// HEAD HEIGHT VS PITCH (2026-12-17; user: looking around "seems to affect the height of my skeleton ... the head lowering when
// looking down or too high up"; wf5 head analysis + its check). The standing eye height was the RAW headset height, which
// moves with pitch by the eye offset's arc round the head pivot (e_fwd sin(p) - e_up (1 - cos(p)): +2.7 cm at 15 deg up,
// -3.1 cm at 15 deg down); the reference above takes it as a LEVEL look's, so every cm of bias put the hips -- and the view
// riding the Head bone -- that cm low (or, too low a reference, a target the hips can't rise to). Now every measurement of it
// (the button, each recenter, the auto estimate) is LevelEyeHeight: the headset's height less its eye offset turned with it,
// plus the offset's own height -- the eye height the same head would have looking level. The offset is the active view's:
// FIRST PERSON HEAD BONE's kHeadBoneEyeCm (as HeadBonePivotDiff), the other profiles' Eyes forward / above (their lean's
// head point).
Vec3 ActiveEyeOffset()
{
    if (settings::kHeadBoneView)
        return V3(settings::kHeadBoneEyeCm[0] * 0.01f, settings::kHeadBoneEyeCm[1] * 0.01f, settings::kHeadBoneEyeCm[2] * 0.01f);
    return V3(0.0f, settings::kEyeForwardCm * 0.01f, settings::kEyeUpCm * 0.01f);
}
float LevelEyeHeight(const Pose& hmd)
{
    const Vec3 e = ActiveEyeOffset();
    return hmd.position.z - Rotate(hmd.rotation, e).z + e.z;
}
// SLOW HEIGHT RE-CENTRE (settings::kHbHeightRecentreS; UpdateEyesLocked): on, the reference height is the standing eye height +
// g_hbHeightCreep. FIRST PERSON HEAD BONE only; with the setting at 0 nothing changes.
bool HeightRecentreOn()
{
    return settings::kHbHeightRecentreS > 0.0f && settings::kHeadBoneView && settings::FirstPersonFeatures();
}

// BODY FOLLOWS EPISODES (2026-12-14 evening; the same investigation, log 19:23-20:25: 95 follows, some 35-47 s; after a
// sprint the body ran 1-3 m past the head and was walked back to that spot against the player's stick). One follow -- from
// the head passing the lean bound until it ends -- with its bookkeeping, shared by FIRST PERSON HEAD BONE's Body Follows
// and the other profiles'. The offset (dx, dy, length r) and the body's movement are in one frame, the caller's.
//  - Only the body's movement TOWARD the head is taken into the recentre spot, and never past the stop distance
//    (FollowTake): momentum, sideways drift and the game's own moves (vault, cover, slopes) are ordinary movement -- the
//    head rides the body -- instead of leaving the head's target behind for the body to be walked back to.
//  - It ends at the stop distance (<=, plus 0.5 cm: never hovering at it with the least input), once the body has come
//    level with the head along the start direction, when in 1 s of follow input neither the distance shrank 1 cm nor the
//    body came 1 cm toward the head (blocked -- a wall: pushing into it is what takes the game's auto cover -- or an
//    input in the game's dead zone), or after 5 s of follow input; then a cooldown (0.3-2 s) before another can start.
//  - While the player's own left stick moves them there is no follow input at all (the input was ADDED to the stick and
//    could cancel it: "can't move"), the progress test waits, and the episode stays on -- no start / stop lines on every
//    press.
//  - BODY FOLLOWS BACKOFF (2026-12-14 late, the review: a body that can't move -- a wall, a conversation that isn't a scene,
//    G = 0 while calibrating -- made an endless cycle: no progress, 2 s cooldown, a new follow pushing the stick into the
//    obstacle for 1 s, two log lines each, ~40 a minute, and a push into the wall every 3 s that takes the game's auto
//    cover whenever its block lapses). Blocked ends in a row ("no progress" or the timeout) double the cooldown each time,
//    2 -> 4 -> 8 -> 15 s at most; a normal end (under the head, level with it) or a recenter resets it. The first repeat is
//    logged (saying so); the ones after it are only counted -- neither their start nor their end line -- with a summary
//    every 20 and one when the run ends.
struct FollowEpisode
{
    bool on = false;
    unsigned long long startMs = 0, cooldownUntil = 0, progressMs = 0;
    float dir0[2] = {0.0f, 0.0f}; // the head's direction from the body at the start (unit)
    float progressR = 0.0f, maxR = 0.0f, absorbed = 0.0f, reanchored = 0.0f, netMoved = 0.0f, activeS = 0.0f, startW = 0.0f;
    float progressTaken = 0.0f; // (absorbed at the last progress mark)
    bool stickAtStart = false, stickSeen = false;
    bool blockedEnd = false, normalEnd = false; // (FollowCheckEnd's verdict: no progress / the timeout; under / level with the head)
    bool quiet = false; // (BACKOFF: a further repeat -- its start and end lines not logged)
    struct Backoff      // (BACKOFF: across follows -- FollowStart keeps it)
    {
        int run = 0;        // blocked ends in a row
        int quietCount = 0; // of them, not logged
        unsigned maxCooldownMs = 0;
    } backoff;
};

// MOVE STICK DEAD ZONE (settings.h kMoveStickDeadzone, 2026-12-14 late, the review): your own left stick is "in use" for
// Body Follows -- no follow input, the progress test waits -- once the raw stick's length is past the move stick's dead
// zone: radial, the one the dead zone skip remaps from (hooks.cpp AddVrPad), so a push that walks the body never also gets
// the follow's input added to it. (It was |x| > 0.1 or |y| > 0.1 per axis: a (0.09, 0.09) push walked the body at ~G with
// the stick read as idle.) The raw stick's length is the one the skip sees: MOVEMENT FOLLOWS THE HEAD only turns it.
bool UserMoveStick(vrinput::PadState* pad)
{
    const float dz = std::fmin(std::fmax(settings::kMoveStickDeadzone, 0.02f), 0.3f);
    return vrinput::GetPad(pad) && std::hypot(pad->moveX, pad->moveY) > dz;
}

// BACKOFF: the run of blocked ends is over (why) -- a summary if it had escalated, then the normal cooldowns.
void FollowBackoffReset(FollowEpisode& e, const char* who, const char* why)
{
    FollowEpisode::Backoff& b = e.backoff;
    if (b.run >= 2)
        BPVR_LOG("%s: %d blocked follows in a row (no progress / the timeout) ended by %s -- %d of them weren't logged; the cooldown "
                 "reached %.0f s, back to the normal ones", who, b.run, why, b.quietCount, b.maxCooldownMs / 1000.0);
    b = FollowEpisode::Backoff{};
}

// BACKOFF: a recenter resets the run and lets a new follow start at once (the head is at the centre again anyway).
void FollowRecentred(FollowEpisode& e, const char* who)
{
    FollowBackoffReset(e, who, "a recenter");
    if (!e.on)
        e.cooldownUntil = 0;
}

// Starts one: the head past the radius, the cooldown over. True when it started (the caller logs why, unless e.quiet).
bool FollowStart(FollowEpisode& e, float r, float dx, float dy, float radius, bool userStick, float W)
{
    const unsigned long long now = GetTickCount64();
    // (review 2026-12-14 night: the run only reset on a normal end or a recenter, so an old run at a wall made a later,
    // unrelated follow quiet with a 15 s cooldown.) The head back inside the bound by itself also ends the run.
    if (!e.on && r <= radius && e.backoff.run > 0)
        FollowBackoffReset(e, "body follows", "the head coming back inside the bound");
    if (e.on || r <= radius || r < 1e-3f || now < e.cooldownUntil)
        return false;
    const FollowEpisode::Backoff keep = e.backoff;
    e = FollowEpisode{};
    e.backoff = keep;
    e.quiet = keep.run >= 2; // (BACKOFF: the first repeat is logged, the ones after it counted)
    e.on = true;
    e.startMs = e.progressMs = now;
    e.dir0[0] = dx / r;
    e.dir0[1] = dy / r;
    e.progressR = e.maxR = r;
    e.startW = W;
    e.stickAtStart = e.stickSeen = userStick;
    return true;
}

// How much of the body's movement (mx, my) this frame to take into the recentre spot: its part toward the head, at most
// what brings the head to the stop distance.
float FollowTake(float r, float dx, float dy, float mx, float my, float stop)
{
    if (r < 1e-3f)
        return 0.0f;
    const float along = (mx * dx + my * dy) / r;
    return std::clamp(along, 0.0f, std::fmax(0.0f, r - stop));
}

// This frame's bookkeeping and the end tests (after this frame's taking / re-anchoring): why it ends, or nullptr;
// *cooldownMs: before another may start.
const char* FollowCheckEnd(FollowEpisode& e, float r, float dx, float dy, float stop, bool userStick, float dt, unsigned* cooldownMs)
{
    const unsigned long long now = GetTickCount64();
    e.maxR = std::fmax(e.maxR, r);
    e.blockedEnd = e.normalEnd = false;
    if (userStick)
    {
        e.stickSeen = true;
        e.progressR = r; // (no follow input while your stick moves you: nothing to measure)
        e.progressTaken = e.absorbed;
        e.progressMs = now;
    }
    else
    {
        e.activeS += dt;
        // (progress: the distance shrank, or the body came toward the head while the head moved on -- a step in the room)
        if (r < e.progressR - 0.01f || e.absorbed > e.progressTaken + 0.01f)
        {
            e.progressR = std::fmin(e.progressR, r);
            e.progressTaken = e.absorbed;
            e.progressMs = now;
        }
    }
    if (r <= stop + 0.005f)
    {
        *cooldownMs = 300;
        e.normalEnd = true;
        return "the body is under the head";
    }
    if (dx * e.dir0[0] + dy * e.dir0[1] <= stop)
    {
        *cooldownMs = 500;
        e.normalEnd = true;
        return "the body has come level with the head (along the start direction)";
    }
    *cooldownMs = 2000; // (BACKOFF: FollowEnd doubles it for each blocked end in a row)
    e.blockedEnd = true;
    if (!userStick && now - e.progressMs > 1000)
        return "no progress in 1 s (blocked, or the input inside the game's dead zone)";
    if (e.activeS > 5.0f)
        return "timeout (5 s of follow input)";
    e.blockedEnd = false;
    return nullptr;
}

// (why: FollowCheckEnd's, or the caller's -- a recenter, the setting; BACKOFF: FollowCheckEnd's verdict decides the cooldown.)
void FollowEnd(FollowEpisode& e, const char* who, const char* why, unsigned cooldownMs, float r, float W)
{
    const unsigned long long now = GetTickCount64();
    FollowEpisode::Backoff& b = e.backoff;
    char backoffNote[160] = "";
    if (e.blockedEnd)
    {
        ++b.run;
        cooldownMs = std::min(15000u, cooldownMs << std::min(b.run - 1, 4)); // (2 -> 4 -> 8 -> 15 s)
        b.maxCooldownMs = std::max(b.maxCooldownMs, cooldownMs);
        if (e.quiet)
        {
            ++b.quietCount;
            if (b.quietCount % 20 == 0)
                BPVR_LOG("%s: still blocked -- %d follows in a row ended without progress or timed out, the last %d not logged; the "
                         "cooldown is %.0f s", who, b.run, b.quietCount, cooldownMs / 1000.0);
            e.on = false;
            e.cooldownUntil = now + cooldownMs;
            return;
        }
        if (b.run >= 2)
            snprintf(backoffNote, sizeof(backoffNote), " -- blocked %d times in a row: the cooldown doubles each time, %.0f s now (15 s at "
                     "most); the further repeats are only counted", b.run, cooldownMs / 1000.0);
    }
    else if (e.normalEnd)
        FollowBackoffReset(e, who, why);
    BPVR_LOG("%s: ended -- %s; %.1f s, the head %.0f cm out at most, %.0f cm now; taken in from the body's movement toward it %.0f cm, "
             "re-anchored %.0f cm while your stick moved you and %.0f cm past the IK's reach; our turn %+.0f deg; your stick %s%s",
             who, why, (now - e.startMs) / 1000.0, e.maxR * 100.0f, r * 100.0f, e.absorbed * 100.0f, e.reanchored * 100.0f, e.netMoved * 100.0f,
             std::remainder(W - e.startW, 6.2831853f) * 57.2958f,
             e.stickSeen ? (e.stickAtStart ? "in use from the start" : "used during it") : "not used", backoffNote);
    e.on = false;
    e.cooldownUntil = now + cooldownMs;
}

// Stamps of the last frames, for the Present that shows them.
struct StampEntry
{
    uint64_t frame = 0;
    uint64_t seq = 0; // (FRAME LAYOUT: the frame update that pushed it)
    vr::FrameStamp stamp;
};
std::mutex g_stampMutex;
StampEntry g_stamps[8];
uint64_t g_frame = 0;

// FRAME LAYOUT (2026-12-14, user: "on one death in the menu it had an old image of where I had just been looking"; the
// investigation of that log). What each frame update set the engine up to render -- stereo, or flat with the part of the
// back buffer the headset's screen shows (FLAT AT WINDOW SIZE: the top-left 1 / render scale) -- kept per frame update,
// so the Present that shows that frame (kRenderPoseLagFrames later) uses that frame's own layout. Before, a switch took
// effect at the very next Present, which still carries the frame rendered before it: going to a menu, a two-eye frame
// was shown flat (its top-left quarter: the top half of the left eye, before the menu was up); coming back, a flat frame
// was submitted as stereo with a pose from before the menu. Under g_stampMutex.
struct LayoutEntry
{
    uint64_t seq = 0;
    bool stereo = false;
    bool skip = false;      // not shown (the frame between an alternating-eye switch's teardown and its setup)
    float u = 1.0f, v = 1.0f; // flat: the region of the back buffer the headset's screen shows
};
LayoutEntry g_layouts[8];
uint64_t g_layoutSeq = 0;             // frame updates finished
// AER PRESENT CHECK (2026-12-30; user, first live Vulkan run: "the eyes are backwards for Vulkan"; settings.h RenderPoseLagFrames()).
// Each AER frame update notes the main view's position as the scene renderer will copy it (view +0xE0 doubles as floats = sr +0x80,
// taa.cpp NoteAerFrame / EyeOfFrame's exact match), keyed by its seq; each present (both hosts, CheckAerPresent) reads the scene
// renderer's copy and finds which update it was last set up for, as updates before the newest. Log only: DX11's lag 1 (verified)
// calibrates it, the Vulkan host's value is checked against it. Under g_stampMutex.
struct AerSetupEntry
{
    uint64_t seq = 0;
    int eye = -1;
    float pos[3] = {};
};
AerSetupEntry g_aerSetups[8];
bool g_layoutSkipNext = false;         // (under g_stateMutex) this frame update's frame isn't shown
bool g_skipFlatOnce = false;           // (under g_stateMutex) no flat rectangle at the next Present (ALTERNATING EYE SWITCHED)
int g_resetupPending = 0;              // (under g_stateMutex) frame updates left for the set-up after an ALTERNATING EYE SWITCHED teardown
bool g_convSceneHeld = false;         // (under g_stateMutex) CONVERSATION UP: the conversation's scene was on last frame (held through page drops)
// (2026-12-23, DRONE / REMOTE CAMERA) the remote camera's handling is in force: from its start until the temporary profile it put
// in force goes back (FrameUpdate); the steering keeps your turn W across it (UpdateEyesLocked).
bool g_remoteHeld = false;
bool g_aimCentred = false; // (under g_stateMutex) DRONE AIM AT THE VIEW CENTRE (UpdateEyesLocked): the eyes render centred frusta
// (2026-12-24, DRONE HEAD LOOK) the scene view on now is the drone / remote camera's (FrameUpdate's sceneIsRemote while the scene
// view is on) -- UpdateEyesLocked's SCENE VIEW takes settings::kDroneHeadLook for it instead of kSceneHeadLook.
bool g_sceneRemote = false;
// (2026-12-24, review drone-aim[0]) g_sceneRemote AND the remote camera on this frame (FrameUpdate's remoteNow). The scene view is held
// 0.5 s after the drone ends (the profile's hold) with the player's own camera in it: DRONE STEER, TRUE AIM and the drone's head-look
// row take this, so that tail is a plain scene view (kSceneHeadLook) and the steer stops on the first frame after the drone.
bool g_sceneRemoteLive = false;
std::atomic<bool> g_flatApplied{false}; // (FLAT AT WINDOW SIZE in force)
std::atomic<float> g_flatF{1.0f};  // (the width's share)
std::atomic<float> g_flatFV{1.0f}; // (2026-12-23, RESOLUTION FROM STEAMVR'S REQUEST: the height's share -- per axis now)
// FLAT AT WINDOW SIZE: the game's own modes it saved (FlatViewRect; namespace scope since 2026-12-19 so FRAME-SEQUENTIAL's
// FlatRelease can put them back).
int g_flatSavedView = 0, g_flatSavedScene = 0;
// AUTO STANDING HEIGHT (UpdateEyesLocked): its estimate and last save, seeded by the standing-height button too.
float g_autoStandEst = 0.0f;
unsigned long long g_autoStandSave = 0;
bool g_autoStandReset = false; // (HEAD HEIGHT VS PITCH: the button -- the estimate's bins start over from its value)
// SLOW HEIGHT RE-CENTRE (settings::kHbHeightRecentreS, HeightRecentreOn): m added to the reference height; 0 at each recenter.
float g_hbHeightCreep = 0.0f;
// HEAD HEIGHT CHECK (2026-12-17): its 5 Hz lines run until this tick (10 s after each recenter / standing height button).
unsigned long long g_hbHeightCheckUntil = 0;

// RENDER-TIME POSITION PROBE (2026-12-14; settings EYE LEAD; user: the camera falls behind the body on the motorcycle,
// drifts off the head while parachuting or running). At the first G-buffer pass recorded after each Present (a render
// thread, rendersize.cpp), the character's position is read again and compared with its position at the frame update of
// the frame being recorded -- along that frame's movement, in frames of it. ~0: by the time the frame is drawn the
// character hasn't moved on (the trail isn't this); ~1: it has already moved to the next frame's place when the frame is
// recorded (the eyes should lead by that). Each frame update's position is kept (a few, keyed by the frame callback
// count) so a recording that starts after the next callback still compares with its own frame.
struct ProbeEntry
{
    long long cb = -1;
    uintptr_t entity = 0;
    double pos[3] = {}, move[3] = {};
};
std::mutex g_probeMutex;
ProbeEntry g_probeRing[4];
std::atomic<long long> g_probePresentCb{-1}; // g_callbacks at the last Present: the frame recorded after it
std::atomic<long long> g_probeTaken{-2};
double g_probeSumFrames = 0.0, g_probeSumAlong = 0.0, g_probeSumMove = 0.0, g_probeSumAcross = 0.0;
int g_probeN = 0, g_probeSame = 0, g_probeAfterNext = 0, g_probeMissing = 0;
double g_probeSumFramesAfter = 0.0; // (the recordings that started after the next frame callback: kept apart)

bool GuardedSceneRendererFirstInit(uintptr_t view);
bool g_aerSkipping = false; // alternating eye has a view's skip flag (+0x92) set
bool g_view2Primary = false; // AddView counted it in the output's +0x58
bool g_jitterForced = false;      // the main view's TAA jitter flag is held off (AA off)
unsigned char g_savedMainJitter = 1;

float YawOf(const Vec3& forward) { return std::atan2(-forward.x, forward.y); }
// (GAME CAMERA CHECK: the last frame's final view direction in FIRST PERSON HEAD BONE -- with the animated head's own motion.)
Vec3 g_lastViewFwd{};
bool g_lastViewFwdValid = false;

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

// FRAME-SEQUENTIAL (2026-12-19; SetupFrameSeqLocked): the one per-frame game call there -- UpdateMatrices on the main view
// alone, once (never twice on it as GuardedUpdateMatrices(main, main) does).
bool GuardedUpdateMatrices1(uintptr_t v)
{
    __try
    {
        UpdateMatrices(v);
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

// ROW TRIM (2026-12-18; settings::kTrimRows; user: "Trim it next"; the trim spec and its readers). Why: two views render each
// eye's half as the centred frustum [-halfH, halfH] x [-halfV, halfV] and the worker crops each eye's real tangents out of it
// (vr_runtime.cpp SubmitHeld: v from (halfV - up) / (2 halfV) to the bottom); on a Quest 3 (both eyes up 0.966, down 1.428)
// the top ~16% of each half was rendered and never submitted. What: each view's rectangle starts at row k of the output's H
// rows -- k = floor(H * (halfV - up) / (2 halfV)) - 4, up = the eyes' highest up-tangent, one k for both eyes (the renderer's
// size-keyed target pool and the per-eye TAA history want both eyes the same size) -- and its projection's top is the tangent
// of exactly that row of the centred image, halfV - 2 halfV k / H (UpdateEyesLocked). Every row of the rectangle is then the
// same pixel of the same image as before (the engine rounds the rectangle to whole pixels, GRB.exe+6109C0, and builds the
// projection from that pixel size, GRB.exe+60BAE0), so nothing inside changes and the crop needs no change. The 4 guard rows
// keep the compositor's bilinear tap at the crop's edge and the full-half passes' top taps (sharpen / SMAA, which run over the
// whole half -- not changed) off the stale rows above the rectangle. No trim under 8 rows or over half the output (no headset
// is shaped like that: a bad tangent read), nor without the headset's real tangents (the 1.0 fallback). Horizontal stays
// centred (OCCLUSION below: the right view is tested against the left view's Hi-Z).
// (2026-12-18, the row-trim review) "Nothing inside changes" holds for the geometry. The screen-space passes that look past a
// pixel -- the TAA's history (reprojected from above the rectangle while the head pitches up), the AO's taps (SSBC), any
// screen-space bloom or light shafts -- now meet the image's edge 4 rows above the first row submitted, as they already did at
// the bottom and the outer edges; untrimmed they had the ~700 unseen rows above as margin. So the very top of the view can
// show the edge effects the other edges show (a TAA band while pitching up fast, the AO clamped at the edge). More guard rows
// would push that out at about 1% of the rows per degree; "Trim unseen rows" off gives the margin back for an A/B.
// Returns k (0 = no trim) for these eyes and an output outH rows high; *vtMax (optional): the eyes' highest up-tangent.
int TrimRowsFor(const vr::EyeInfo* eyes, float outH, float* vtMax)
{
    float halfH = 0.0f, halfV = 0.0f;
    for (int e = 0; e < 2; ++e)
    {
        halfH = std::fmax(halfH, std::fmax(std::fabs(eyes[e].tanLeft), std::fabs(eyes[e].tanRight)));
        halfV = std::fmax(halfV, std::fmax(std::fabs(eyes[e].tanTop), std::fabs(eyes[e].tanBottom)));
    }
    // Up-positive: SteamVR's raw "bottom" is the upward tangent.
    const float up = std::fmax(eyes[0].tanBottom, eyes[1].tanBottom);
    if (vtMax)
        *vtMax = up;
    if (halfH < 0.2f || halfV < 0.2f || !(outH >= 64.0f) || !(up < halfV)) // (UpdateEyesLocked's fallback: no real tangents)
        return 0;
    const int k = static_cast<int>(std::floor(outH * ((halfV - up) / (2.0f * halfV)))) - 4;
    return k >= 8 && k < static_cast<int>(outH * 0.5f) ? k : 0;
}

// ROW TRIM: a view's rectangle -- the half from x, rows k.. of the output's outH (k 0: the whole half, exactly SetRect's).
void EyeRect(float x, int k, float outH, float rect[4])
{
    rect[0] = x;
    rect[1] = k > 0 ? static_cast<float>(k) / outH : 0.0f;
    rect[2] = 0.5f;
    rect[3] = k > 0 ? (outH - static_cast<float>(k)) / outH : 1.0f;
}

// ROW TRIM: the rectangle written only when the view's differs bit for bit (every size change makes the engine reallocate its
// targets: the view-size-changed flag +0x93); the same floats every frame for the same k and height. True when written.
bool EnsureRect(uintptr_t view, const float rect[4])
{
    float have[4] = {};
    if (ReadBytes(view + kViewRect, have, sizeof(have)) && memcmp(have, rect, sizeof(have)) == 0)
        return false;
    WriteBytes(view + kViewRect, rect, sizeof(have));
    return true;
}

// COLUMN TRIM (2026-12-20; settings::kTrimColumns; user: "Trim the right eye's unused columns inside two-view ... build this").
// Why: the row trim's horizontal twin. Two views render each eye's half over the centred [-halfH, halfH] (halfH = the eyes'
// widest tangent) and the worker crops each eye's own [tanLeft, tanRight] out of it (vr_runtime.cpp SubmitHeld: u from (tanLeft /
// halfH + 1) / 2 to (tanRight / halfH + 1) / 2); on a Quest 3 (left eye -1.376..0.839, right -0.839..1.376) each eye's inner
// ~19.5% of its half's columns was rendered and never submitted. What: per view, the columns its eye doesn't show are left out
// of its rectangle -- cl at the half's left edge, cr at its right, each floor(halfW (gap / (2 halfH))) - 4 (the 4 guard columns
// as the row trim's 4 guard rows: the compositor's bilinear tap at the crop's edge and the full-half passes' side taps, sharpen
// / SMAA, stay off the stale columns), 0 under 8 -- and its projection covers exactly the columns kept: hl = -halfH + 2 halfH cl
// / halfW, hr = halfH - 2 halfH cr / halfW, the tangents of those columns' edges in the untrimmed centred image (UpdateEyesLocked).
// The engine rounds the rectangle to whole pixels (GRB.exe+6109C0: x = round(W rect.x), w = round(W rect.w); cl, cr and halfW
// are whole, so both are exact) and builds the projection from that pixel size (GRB.exe+60BAE0; the aspect scale taken against
// the rectangle's own pixel aspect, as the row trim does), so every column kept is the same pixel of the same image as before
// and the crop needs no change. Which views (the setting): 1 "Right eye" -- the right (second) view only: it is occlusion-tested
// against the left (main) view's Hi-Z (OCCLUSION in UpdateEyesLocked; FUNCTION_MAP "Off-centre culling trace"), so the left view
// keeps covering the right eye's outer band; 2 "Both eyes" -- the left view too (a test). Never without the headset's real
// tangents, in AER (its exact frustum fills the half), or with an exact horizontal (projection mode 2). The general form also
// trims an eye's OUTER side on a headset whose eyes differ in outer reach (0 on a Quest 3). Nothing over a quarter of the half
// per side (a bad tangent read). out[v] = {cl, cr} of view v (0 main = left eye, 1 second = right eye).
void TrimColumnsFor(const vr::EyeInfo* eyes, float halfW, int mode, int out[2][2])
{
    out[0][0] = out[0][1] = out[1][0] = out[1][1] = 0;
    float halfH = 0.0f, halfV = 0.0f;
    for (int e = 0; e < 2; ++e)
    {
        halfH = std::fmax(halfH, std::fmax(std::fabs(eyes[e].tanLeft), std::fabs(eyes[e].tanRight)));
        halfV = std::fmax(halfV, std::fmax(std::fabs(eyes[e].tanTop), std::fabs(eyes[e].tanBottom)));
    }
    if (mode <= 0 || halfH < 0.2f || halfV < 0.2f || !(halfW >= 64.0f)) // (UpdateEyesLocked's fallback: no real tangents)
        return;
    auto cut = [&](float gap) {
        if (!(gap > 0.0f))
            return 0;
        const int c = static_cast<int>(std::floor(halfW * (gap / (2.0f * halfH)))) - 4;
        return c >= 8 && c <= static_cast<int>(halfW * 0.25f) ? c : 0;
    };
    for (int v = 0; v < 2; ++v)
    {
        if (v == 0 && mode < 2)
            continue; // ("Right eye": the main view whole)
        out[v][0] = cut(eyes[v].tanLeft + halfH);
        out[v][1] = cut(halfH - eyes[v].tanRight);
    }
}

// COLUMN TRIM: a view's rectangle -- the half from x (0 / 0.5), columns cl .. halfW - cr of it, rows k.. of the output's outH. No
// column trim: exactly EyeRect's (bit for bit the row trim's / SetRect's floats).
void EyeRectCols(float x, int cl, int cr, int k, float outW, float outH, float rect[4])
{
    EyeRect(x, k, outH, rect);
    if ((cl > 0 || cr > 0) && outW >= 64.0f)
    {
        const float halfW = outW * 0.5f;
        rect[0] = (x * outW + static_cast<float>(cl)) / outW;
        rect[2] = (halfW - static_cast<float>(cl + cr)) / outW;
    }
}

// FLAT AT WINDOW SIZE (2026-11-27, user: menus drop the frame rate a lot at render scale 2.0). Flat, the engine renders
// the main view over the whole 7680x4320 back buffer. Writing the game's resolution scale (display float +0xB0, 0.5)
// changed nothing live: the engine only reads it when it builds its targets. But the view's own rectangle sizes its
// render (stereo's half-width eyes render 3840x4320). So while stereo is off, the main view takes the top-left
// 1 / render scale of the output in both directions -- the window's own size, still 16:9 -- and the headset's flat
// screen shows only that region (the frame's layout, FRAME LAYOUT). Stereo setup sets its own rectangles; leaving, the window's
// region again (2026-12-14: in the frame of the teardown itself, TeardownLocked).
// Called every Present: rewrites the rectangle only when the game changed it.
// LIVE (2026-11-27, first version): the rectangle alone did nothing -- the render stayed 7680x4320 and the menu UI drew
// full size, so the cropped screen cut it off. A view in viewport mode 0 fills the output whatever its rectangle
// (ComputeViewport GRB.exe+605CC0); mode 4 keeps the rectangle, and with the scene in mode 4 too ([output+0x30]+0x1B4)
// the engine drew the scene AND the HUD only into the rectangle (the split-screen test, 2026-11-05). Stereo sets both
// to 4 for its half-width eyes. So flat now does the same; the game's own modes come back when the setting goes off.
void FlatViewRect(bool flat)
{
    int& savedView = g_flatSavedView;   // the game's own modes (stereo's own save/restore may hand 4 back)
    int& savedScene = g_flatSavedScene;
    const bool applied = g_flatApplied.load();
    // (2026-12-23, RESOLUTION FROM STEAMVR'S REQUEST, settings.h: the buffer is SteamVR's eye size, not window x one scale, so the
    // window's share is per axis -- fu wide, fv tall, each the window over the buffer (1 on an axis where the buffer isn't larger).
    // The region is the window's own pixel size and aspect. Frame-sequential stays inert, as it was (its sessions latched 1.0).)
    const float fu = settings::gBufScaleX > 1.001f ? 1.0f / settings::gBufScaleX : 1.0f;
    const float fv = settings::gBufScaleY > 1.001f ? 1.0f / settings::gBufScaleY : 1.0f;
    const bool want = flat && settings::kFlatAtWindowSize && !settings::FrameSeqWanted() && (fu < 1.0f || fv < 1.0f);
    uintptr_t camSys = 0, main = 0, output = 0, scene = 0;
    if (!Read(HostAddr(kCamSys), &camSys) || !camSys || !Read(camSys + 0x68, &main) || !main || !Read(HostAddr(kMainOutput), &output) ||
        !output || !Read(output + kOutputScene, &scene) || !scene)
        return;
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
        if (rect[0] != 0.0f || rect[1] != 0.0f || rect[2] != fu || rect[3] != fv)
            SetRect(main, 0.0f, fu, fv);
        g_flatF.store(fu);
        g_flatFV.store(fv);
        if (!applied)
        {
            g_flatApplied.store(true);
            BPVR_LOG("flat at window size: the main view renders the top-left %.3f x %.3f of the back buffer", fu, fv);
        }
    }
    else if (applied)
    {
        g_flatApplied.store(false);
        // (FRAME-SEQUENTIAL, 2026-12-19: going to frame-sequential stereo the game's own modes and rect come back too -- it sets
        // none of its own; the set-up's FlatRelease does the same, whichever thread gets there first)
        if (flat || settings::FrameSeqWanted())
        {
            // Turned off while flat: the whole output and the game's own modes again. (Going to stereo, its setup sets
            // its own rectangles and modes.)
            SetRect(main, 0.0f, 1.0f, 1.0f);
            Write(main + kViewMode, savedView);
            Write(scene + 0x1B4, savedScene);
        }
        BPVR_LOG("flat at window size: off (%s)", flat ? "setting" : "stereo");
    }
}

// FRAME-SEQUENTIAL (2026-12-19; user: "There should be no element of the split screen code from the engine tainting the pipeline"):
// FLAT AT WINDOW SIZE's own split-screen writes (mode 4 on the main view and its scene, the top-left rectangle) undone -- the game's
// modes and the whole output back -- when frame-sequential stereo starts with them in force. Only a session that started at a render
// scale over 1 can get here (FlatViewRect is inert at 1); the main view is then the game's own again. Under g_stateMutex.
void FlatRelease(uintptr_t main, uintptr_t scene)
{
    if (!main || !scene || !g_flatApplied.exchange(false))
        return;
    SetRect(main, 0.0f, 1.0f, 1.0f);
    Write(main + kViewMode, g_flatSavedView);
    Write(scene + 0x1B4, g_flatSavedScene);
    BPVR_LOG("flat at window size: released for frame-sequential (the game's own modes %d / %d and rect back)", g_flatSavedView, g_flatSavedScene);
}

// OUR SECOND OUTPUT O2 -- MERGED TO MASTER 2026-12-20 (user: "I would like to remove the two view AER and the two image
// (experimental), and merge in the sequential frame rendering to master"): "two images" itself (Stereo method 1, the right eye's
// image composed into the right half) is REMOVED; this machinery -- CreateOutput once per level, park / gone / re-made, the image
// search, the post-FX mirror, the 10 s line -- now serves only frame-sequential both eyes per frame (g_setupFseqBoth, which sets
// g_setupTwoImages too). The notes below are the branch's, as written for two images; the "two images:" log lines kept their names.
// TWO IMAGES (2026-12-19; user: "Get started on the stereo branch, I'll worry about the performance comparisons"; earlier: "a
// generic addition of a second render call stereo, so that we can see if the game will perform better at 4k with 2 render calls
// than 1 call at 8k"; spec twoout/spec.md)
// What: settings::kStereoMethod 1 moves the right eye's view (g_view2) out of the main output into an off-screen output of our
// own, O2, so each eye is its own engine output and render (the graph lists off-screen outputs first, GRB.exe+612350: O2 renders
// before the main output). The main view keeps the left half of the back buffer as in two views; O2's final image goes into the
// right half at Present (vr_runtime.cpp ComposeSecondImage), so everything after that point is unchanged.
// How: the engine's own render-to-texture recipe (GRB.exe+513790, the Loadout preview's shape). New: CreateOutput GRB.exe+60C200,
// ONCE per level (guarded, logged, its first bytes and the format object checked first), and the recipe's flag writes. Everything
// else is the calls stereo already makes -- SetOutputSize, AddView, SetCamera, UpdateMatrices -- once per set-up; per frame only
// data writes and the existing UpdateMatrices. Not the recipe's new scene / allocator / attach (spec 0.1: the output base ctor
// GRB.exe+5FF5C0 already gives O2 its own scene; attach GRB.exe+61EB10 would rewrite the main scene's back-pointer). view2 keeps
// the main camera handle with primary 0 (spec 0.2: a camera-less view draws nothing, GRB.exe+7851C0; primary 1 with the main
// handle would chain the camera block twice). AddView's SetCamera hands the camera component O2's post-FX block, so the main
// view's SetCamera is applied again right after (spec 0.3). Parked -- 0 views, size 0 (slot 9 GRB.exe+2B7F10 then clears +0x958
// and GRB.exe+612350 leaves it out) -- whenever stereo is torn down (menus, AER, method switch, flat cutscenes); un-parked at the
// next two-image set-up; re-checked every frame (vtable + the manager's off-screen list) and made again after a level load frees
// it (at most 4 a session). Never created from the Present fallback (the frame callback only). How verified: not yet live (spec
// 7.3 test procedure; the "two images" lines).
constexpr uintptr_t kCreateOutput = 0x60C200;       // (mgr, isWindow, width, height, format) -> output (rtt_recipe_parts.txt 689)
constexpr uintptr_t kOutputMgr = 0x59B8318;         // [ ] = output manager (window array +0x61, count u16 +0x6B; off-screen +0x6D,
                                                    // count u16 +0x77; unaligned)
constexpr uintptr_t kOutputFormatRgba8 = 0x50AF4A0; // [ ] = format object; [[ ]] u32 = DXGI 28 (the recipe's own argument, GRB.exe+513790)
constexpr uintptr_t kOutputVtable = 0x45806B8;      // output class vtable (device_vtable.txt)
constexpr unsigned char kCreateOutputBytes[16] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74,
                                                  0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x48};
using CreateOutputFn = uintptr_t (*)(uintptr_t mgr, int isWindow, int width, int height, uintptr_t format);

enum class O2State
{
    None,   // not made (or forgotten: gone after a level load)
    Parked, // made, 0 views, size 0 (out of the graph)
    Live,   // the right eye's view renders in it
    Failed, // two images off for this session (two views used)
};
O2State g_o2State = O2State::None;
uintptr_t g_o2 = 0;              // our off-screen output (None: 0; Failed: kept if made, so OtherOutputsRendering leaves it out)
int g_o2W = 0, g_o2H = 0;        // the size it was given (Parked: 0)
int g_o2Creations = 0;           // this session; a 5th creation is refused -> Failed
bool g_setupTwoImages = false;   // the current set-up put view2 into O2 (g_setup && g_setupTwoImages)
int g_setupMethod = 0;           // settings::kStereoMethod at the current set-up (1 only when the set-up is two images; 2 frame-sequential)
bool g_setupFseq = false;        // FRAME-SEQUENTIAL (2026-12-19): the current set-up is frame-sequential (g_setup && g_setupFseq)
// FRAME-SEQUENTIAL, BOTH EYES PER FRAME (2026-12-20): the current frame-sequential set-up also has the right eye's view in O2 --
// g_setupFseq, g_setupFseqBoth and g_setupTwoImages all set (O2's park / gone / still-listed handling is two images')
bool g_setupFseqBoth = false;
uintptr_t g_view2InitDoneFor = 0; // the view the scene renderer's first-time setup ran for (once per view; both set-ups that add it)
// FRAME-SEQUENTIAL (2026-12-19 review) -- under g_stateMutex:
const char* g_fseqOff = nullptr; // why frame-sequential is off until the method is changed (the right-eye textures failed); null = allowed
bool g_resetupFromFseq = false;  // the pending re-setup's teardown was of a frame-sequential set-up (FinishResetup writes no rect / mode)
// (3.1) image discovery: the path that found the texture, re-read each frame
int g_o2ImgBase = -1;            // 0 = E, 1 = [E+0x08], 2 = [E+0x38]; -1 not found
uintptr_t g_o2ImgOff = 0, g_o2ImgPtr = 0;
int g_o2ImgW = 0, g_o2ImgH = 0;  // (2026-12-19 review) O2's size the image was accepted at: another one -> checked again
char g_o2FailWhy[96] = "";
int g_o2TaaState = 0;            // the last HookOutputTaa: 0 not yet, 1 hooked, 2 not (yet)
bool g_o2ResizeFault = false;    // UpdateEyesLocked: SetOutputSize on O2 faulted this frame update
thread_local bool t_inFrameCallback = false; // (HookSlot10: the game's own frame callback, not the Present fallback)

bool InImage(uintptr_t p)
{
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(Base() + reinterpret_cast<const IMAGE_DOS_HEADER*>(Base())->e_lfanew);
    return p >= Base() && p < Base() + nt->OptionalHeader.SizeOfImage;
}

// The engine's own membership: o is in the output manager's off-screen array (the first 16 entries looked at).
bool InOffscreenList(uintptr_t o)
{
    uintptr_t mgr = 0, arr = 0;
    unsigned short n = 0;
    if (!o || !Read(HostAddr(kOutputMgr), &mgr) || !mgr || !Read(mgr + 0x77, &n) || !Read(mgr + 0x6D, &arr) || !arr)
        return false;
    for (unsigned i = 0; i < n && i < 16; ++i)
    {
        uintptr_t e = 0;
        if (Read(arr + 8 * i, &e) && e == o)
            return true;
    }
    return false;
}

// (The vtable alone can survive a free; the list is the engine's own membership.)
bool O2Valid()
{
    uintptr_t vt = 0;
    return g_o2 && Read(g_o2, &vt) && vt == HostAddr(kOutputVtable) && InOffscreenList(g_o2);
}

// (2026-12-19 review, engine #1 / #2) What we leave in an O2 that isn't live: 0 views (+0x22) -- every park writes it, every Failed
// path parks it or never added a view -- and, parked, size 0x0 (+0x10 / +0x14, once our SetOutputSize(0, 0) went through) with its
// scene's viewport mode 4 (written at its creation). The vtable and the off-screen list (O2Valid) pass just as well for an output the
// engine makes at the same address after ours was freed in a load (the game's render-to-texture outputs are the same class and
// allocation size -- the Loadout preview), which would then be resized, emptied and given our view. Views, a size or another scene
// mode there = not ours: forgotten without a touch. nullptr = looks like ours. Data reads.
const char* NotOurIdleO2()
{
    unsigned short n = 0;
    if (Read(g_o2 + kOutputCount, &n) && n != 0)
        return "it has views";
    if (g_o2State != O2State::Parked)
        return nullptr;
    float sz[2] = {};
    if (g_o2W == 0 && g_o2H == 0 && ReadBytes(g_o2 + kOutputSize, sz, sizeof(sz)) && (sz[0] != 0.0f || sz[1] != 0.0f))
        return "it has a size";
    uintptr_t scene = 0;
    int mode = 4;
    if (Read(g_o2 + kOutputScene, &scene) && scene && Read(scene + 0x1B4, &mode) && mode != 4)
        return "its scene's viewport mode isn't 4";
    return nullptr;
}

// 0 made, 1 returned nothing, 2 faulted. (No C++ objects with destructors in a __try function.)
// window: 0 = an off-screen output; else a window handle (SCOPE RENDER IN THE VULKAN HOST, vkscope.h: CreateOutput's second argument IS the
// window -- vk+2B51DB stores it at +0x9A0, and non-zero puts the output in the window list)
int GuardedCreateOutput(uintptr_t mgr, int w, int h, uintptr_t format, uintptr_t* out, uint32_t window = 0)
{
    __try
    {
        *out = reinterpret_cast<CreateOutputFn>(HostAddr(kCreateOutput))(mgr, static_cast<int>(window), w, h, format);
        return *out ? 0 : 1;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return 2;
    }
}

// SetCamera + UpdateMatrices, the pair AddView ends with for every view (spec 0.3: the main view's camera applied again).
bool GuardedSetCamera(uintptr_t view, uintptr_t handleAddress)
{
    __try
    {
        SetCamera(view, handleAddress);
        UpdateMatrices(view);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

bool GuardedTexDesc(uintptr_t p, D3D11_TEXTURE2D_DESC* d)
{
    __try
    {
        reinterpret_cast<ID3D11Texture2D*>(p)->GetDesc(d);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

// Log #9: two images off for the session (two views used from the next set-up -- or this one, SetupLocked).
// (FRAME-SEQUENTIAL, BOTH EYES PER FRAME, 2026-12-20: with Stereo method 3 the same O2 is the right eye's -- off for the session
// there too, and frame-sequential one eye a frame used instead)
bool FailTwoImages(const char* why)
{
    g_o2State = O2State::Failed;
    snprintf(g_o2FailWhy, sizeof(g_o2FailWhy), "%s", why);
    if (settings::FrameSeqBothWanted())
    {
        BPVR_ERROR("frame-sequential both eyes: our second output off for this session: %s -- frame-sequential one eye a frame used", why);
        snprintf(settings::gStereoMethodNote, sizeof(settings::gStereoMethodNote), "Stereo off: %s (AER used)", why); // (2026-12-23: method names)
        return false;
    }
    // (2026-12-20, merged to master: two images removed -- only reached when the method was switched away from 3 meanwhile)
    BPVR_ERROR("our second output off for this session: %s", why);
    return false;
}

// Log #4.
void LogO2Gone(const char* why, const char* extra)
{
    BPVR_LOG("two images: O2 %p is gone (%s): forgotten%s; made again at the next set-up (%d of 4 this session)", reinterpret_cast<void*>(g_o2),
             why, extra, g_o2Creations);
}

void ForgetSecondImage()
{
    g_o2ImgBase = -1;
    g_o2ImgOff = g_o2ImgPtr = 0;
    g_o2ImgW = g_o2ImgH = 0;
    vr::SetSecondImage(nullptr);
    prof::NoteSecondImage(nullptr);
}

// An output's post-FX block X (+0x40), recognised by its vtable and its TAA sub-block's (dlss.cpp kPostFxVtable / kAaBlockVtable).
bool PostFxBlock(uintptr_t output, uintptr_t* x)
{
    uintptr_t p = 0, vt = 0, sub = 0;
    if (!output || !Read(output + 0x40, &p) || !p || !Read(p, &vt) || vt != HostAddr(0x45D9E40) || !Read(p + 0x980, &sub) ||
        sub != HostAddr(0x45D3568))
        return false;
    *x = p;
    return true;
}

// (spec 2.5) O2's post-FX block follows the main output's AA mode (+0x990) and fixed render scale (+0x9A8): a fresh block may not
// run TAA at all, and DLSS's lever writes only the main block's +0x9A8 (the dynamic-resolution c GRB.exe+52668E8 is global).
// Data writes, only when they differ; log #6b per change (40 lines a session).
void MirrorPostFx(uintptr_t mainOutput)
{
    uintptr_t xm = 0, xo = 0;
    if (!g_o2 || !PostFxBlock(mainOutput, &xm) || !PostFxBlock(g_o2, &xo))
        return;
    int modeM = 0, modeO = 0;
    float scaleM = 0.0f, scaleO = 0.0f;
    if (!Read(xm + 0x990, &modeM) || !Read(xm + 0x9A8, &scaleM) || !Read(xo + 0x990, &modeO) || !Read(xo + 0x9A8, &scaleO))
        return;
    if (modeM == modeO && scaleM == scaleO)
        return;
    if (modeM != modeO)
        Write(xo + 0x990, modeM);
    if (scaleM != scaleO)
        Write(xo + 0x9A8, scaleM);
    static int lines = 0;
    if (lines++ < 40)
        BPVR_LOG("two images: O2's post-FX AA mode %d / scale %.2f -> the main output's %d / %.2f", modeO, scaleO, modeM, scaleM);
}

// Under g_stateMutex, the frame callback (spec 1.3 creation: None -> Parked). False = not made: Failed, or not now (retried).
bool CreateO2(int w, int h, uintptr_t mainOutput)
{
    if (g_o2Creations >= 4)
        return FailTwoImages("our second output was made 4 times this session");
    if (!t_inFrameCallback)
        return FailTwoImages("the views are driven from Present (no frame callback): no engine output is made there");
    unsigned char bytes[16] = {};
    if (!ReadBytes(HostAddr(kCreateOutput), bytes, sizeof(bytes)) || memcmp(bytes, kCreateOutputBytes, sizeof(bytes)) != 0)
        return FailTwoImages("CreateOutput GRB.exe+60C200's first bytes differ from this build's");
    uintptr_t format = 0;
    uint32_t dxgi = 0;
    if (!Read(HostAddr(kOutputFormatRgba8), &format) || !InImage(format) || !Read(format, &dxgi) || dxgi != HostLayout().rgba8Format)
        return FailTwoImages("the format object at GRB.exe+50AF4A0 isn't DXGI 28");
    uintptr_t mgr = 0;
    unsigned short offBefore = 0;
    if (!Read(HostAddr(kOutputMgr), &mgr) || !mgr || !Read(mgr + 0x77, &offBefore))
    {
        static unsigned long long nextLog = 0;
        if (GetTickCount64() >= nextLog)
        {
            nextLog = GetTickCount64() + 5000;
            BPVR_LOG("stereo waits: no output manager for our second output yet");
        }
        return false;
    }
    // (2026-12-19 review, engine #3) The off-screen list before the call: CreateOutput lists the new output last (GRB.exe+2097B0, after
    // the factory and the scene-mode setter), so a fault there can leave it listed -- found below and kept as ours, parked.
    uintptr_t listedBefore[16] = {};
    unsigned nListedBefore = 0;
    {
        uintptr_t arr = 0;
        if (Read(mgr + 0x6D, &arr) && arr)
            for (; nListedBefore < offBefore && nListedBefore < 16; ++nListedBefore)
                Read(arr + 8 * nListedBefore, &listedBefore[nListedBefore]);
    }
    ++g_o2Creations;
    uintptr_t o = 0;
    const int made = GuardedCreateOutput(mgr, w, h, format, &o);
    if (made == 2)
    {
        // A new output listed in spite of the fault: ours (so OtherOutputsRendering leaves it out, not "another output" for the rest
        // of the session), parked -- 0 views already; size 0 by the guarded SetOutputSize, only when it is recognised.
        uintptr_t arr = 0;
        unsigned short offNow = 0;
        if (Read(mgr + 0x77, &offNow) && Read(mgr + 0x6D, &arr) && arr)
            for (unsigned i = 0; i < offNow && i < 16; ++i)
            {
                uintptr_t e = 0, evt = 0;
                if (!Read(arr + 8 * i, &e) || !e || std::find(listedBefore, listedBefore + nListedBefore, e) != listedBefore + nListedBefore)
                    continue;
                if (!Read(e, &evt) || evt != HostAddr(kOutputVtable))
                    continue;
                g_o2 = e;
                g_o2W = g_o2H = 0;
                const bool sized = GuardedSetOutputSize(e, 0.0f, 0.0f);
                BPVR_LOG("two images: CreateOutput faulted but its output %p is listed: kept as ours, parked (size 0x0%s)", reinterpret_cast<void*>(e),
                         sized ? "" : " -- SetOutputSize FAULTED");
                break;
            }
    }
    if (made != 0)
        return FailTwoImages(made == 2 ? "CreateOutput GRB.exe+60C200 faulted" : "CreateOutput GRB.exe+60C200 returned nothing");
    g_o2 = o; // (ours from here, whatever follows: OtherOutputsRendering leaves it out)
    uintptr_t vt = 0;
    unsigned short offAfter = 0;
    Read(o, &vt);
    Read(mgr + 0x77, &offAfter);
    if (vt != HostAddr(kOutputVtable) || !InOffscreenList(o))
    {
        char why[96];
        snprintf(why, sizeof(why), "the new output %p isn't recognised (vtable %p, %s the off-screen list)", reinterpret_cast<void*>(o),
                 reinterpret_cast<void*>(vt), InOffscreenList(o) ? "in" : "not in");
        return FailTwoImages(why);
    }
    // The recipe's own flag writes (GRB.exe+513790), then custom rectangles for its views (the scene's viewport mode 4, as the main
    // output's in stereo; CreateOutput set it 0 for an off-screen output, GRB.exe+5F22C0).
    unsigned char flags = 0;
    if (Read(o + 0x6C, &flags))
        Write<unsigned char>(o + 0x6C, static_cast<unsigned char>((flags | 8) & ~4));
    uintptr_t scene = 0;
    int sceneMode = -1;
    if (Read(o + kOutputScene, &scene) && scene)
    {
        Read(scene + 0x1B4, &sceneMode);
        Write(scene + 0x1B4, 4);
    }
    if (!GuardedSetOutputSize(o, static_cast<float>(w), static_cast<float>(h)))
        return FailTwoImages("SetOutputSize on our second output faulted");
    g_o2W = w;
    g_o2H = h;
    g_o2State = O2State::Parked;
    g_o2ImgBase = -1;
    g_o2ImgOff = g_o2ImgPtr = 0;
    g_o2ImgW = g_o2ImgH = 0;
    g_o2TaaState = 0;
    MirrorPostFx(mainOutput); // (before O2 first renders)
    uintptr_t x = 0, mainVt = 0;
    int aa = -1;
    float scale = 0.0f;
    if (PostFxBlock(o, &x))
    {
        Read(x + 0x990, &aa);
        Read(x + 0x9A8, &scale);
    }
    Read(mainOutput, &mainVt);
    BPVR_LOG("two images: our second output O2 %p made (CreateOutput GRB.exe+60C200: mgr %p, off-screen, %dx%d, format object %p = DXGI %u); "
             "vtable GRB.exe+%IX (main output's GRB.exe+%IX); off-screen outputs %u -> %u; its scene %p mode %d -> 4; post-FX X %p AA mode %d "
             "scale %.2f; creation %d this session",
             reinterpret_cast<void*>(o), reinterpret_cast<void*>(mgr), w, h, reinterpret_cast<void*>(format), dxgi, vt - Base(),
             mainVt >= Base() ? mainVt - Base() : 0, offBefore, offAfter, reinterpret_cast<void*>(scene), sceneMode, reinterpret_cast<void*>(x),
             aa, scale, g_o2Creations);
    return true;
}

// Under g_stateMutex (spec 1.3 park: Live -> Parked; data + the existing SetOutputSize). Only an O2 that passes O2Valid is
// touched; a gone one is forgotten (Failed keeps its pointer). The right eye's image is let go either way.
void ParkO2(const char* why)
{
    if (g_o2)
    {
        if (O2Valid())
        {
            // Count 0 first: the view gather GRB.exe+613130 takes every off-screen output's views whatever +0x958 says; then size 0
            // (slot 9 GRB.exe+2B7F10 clears +0x958, so GRB.exe+612350 no longer lists O2 for the graph).
            Write<unsigned short>(g_o2 + kOutputCount, 0);
            const bool sized = GuardedSetOutputSize(g_o2, 0.0f, 0.0f);
            if (sized) // (2026-12-19 review: only a size 0x0 that went through is expected again -- NotOurIdleO2)
                g_o2W = g_o2H = 0;
            if (g_o2State != O2State::Failed)
                g_o2State = O2State::Parked;
            BPVR_LOG("two images: O2 %p parked (%s): 0 views, size 0x0%s", reinterpret_cast<void*>(g_o2), why,
                     sized ? "" : " -- SetOutputSize FAULTED");
        }
        else if (g_o2State != O2State::Failed)
        {
            LogO2Gone(why, "");
            g_o2 = 0;
            g_o2State = O2State::None;
        }
    }
    ForgetSecondImage();
}

// Under g_stateMutex, at a two-image set-up, before anything of the main view is written: O2 made (None) or found parked and
// sized for this set-up (un-park step 1), its scene's viewport mode 4 again. True when O2 is Parked, valid and w x h.
bool EnsureO2(int w, int h, uintptr_t mainOutput)
{
    if (g_o2State == O2State::Failed)
        return false;
    if (g_o2State == O2State::Live)
        ParkO2("set up again"); // (not expected: a set-up follows a teardown, which parks it)
    if (g_o2State == O2State::Parked)
    {
        // (2026-12-19 review, engine #1) Not valid, or valid but not as we left it (NotOurIdleO2: another output at its address) --
        // forgotten without a touch, a new one made. (A parked O2 used again therefore has 0 views: SetupLocked adds ours to none.)
        const bool valid = O2Valid();
        const char* notOurs = valid ? NotOurIdleO2() : nullptr;
        if (!valid || notOurs)
        {
            char why[96] = "not valid at a set-up";
            if (notOurs)
                snprintf(why, sizeof(why), "another output at its address at a set-up: %s", notOurs);
            LogO2Gone(why, "");
            g_o2 = 0;
            g_o2State = O2State::None;
            ForgetSecondImage();
        }
    }
    if (g_o2State == O2State::None)
        return CreateO2(w, h, mainOutput);
    float sz[2] = {};
    ReadBytes(g_o2 + kOutputSize, sz, sizeof(sz));
    if (std::fabs(sz[0] - static_cast<float>(w)) >= 0.5f || std::fabs(sz[1] - static_cast<float>(h)) >= 0.5f)
        if (!GuardedSetOutputSize(g_o2, static_cast<float>(w), static_cast<float>(h)))
            return FailTwoImages("SetOutputSize on our second output faulted");
    uintptr_t scene = 0;
    int sceneMode = 0;
    if (Read(g_o2 + kOutputScene, &scene) && scene && Read(scene + 0x1B4, &sceneMode) && sceneMode != 4)
        Write(scene + 0x1B4, 4);
    g_o2W = w;
    g_o2H = h;
    return true;
}

// Under g_stateMutex, every frame update while Live (UpdateEyesLocked; spec 2.5): O2 kept at the right eye's size (the row trim
// can change it: the setting, the headset's tangents). Log #5 (20 lines a session); a fault is handled after the eye loop.
void EnsureO2Size(int w, int h, int k)
{
    if ((w == g_o2W && h == g_o2H) || w < 16 || h < 16)
        return;
    if (!GuardedSetOutputSize(g_o2, static_cast<float>(w), static_cast<float>(h)))
    {
        g_o2ResizeFault = true;
        return;
    }
    static int lines = 0;
    if (lines++ < 20)
        BPVR_LOG("two images: O2 %p resized %dx%d -> %dx%d (row trim %d)", reinterpret_cast<void*>(g_o2), g_o2W, g_o2H, w, h, k);
    g_o2W = w;
    g_o2H = h;
}

// DXGI formats that aren't an image's colour (depth / stencil families, single 32 / 16-bit channels).
bool NotColourFormat(unsigned f)
{
    return (f >= 19 && f <= 22) || (f >= 39 && f <= 41) || (f >= 44 && f <= 47) || (f >= 53 && f <= 57);
}

// (spec 3.1) A candidate: an ID3D11Texture2D by its vtable, O2's size and a colour format.
bool AcceptImage(uintptr_t p, uintptr_t vt, D3D11_TEXTURE2D_DESC* d)
{
    uintptr_t pvt = 0;
    return p >= 0x10000 && Read(p, &pvt) && pvt == vt && GuardedTexDesc(p, d) && static_cast<int>(d->Width) == g_o2W &&
           static_cast<int>(d->Height) == g_o2H && !NotColourFormat(static_cast<unsigned>(d->Format));
}

// (spec 3.1, candidate B) Under g_stateMutex, every frame while Live: O2's final colour target. output+0x898 is a target set
// (GRB.exe+7076A0): colour target i at set+0x20+8i, made flag set+0x80, count set+0x84; the per-view render GRB.exe+719850 binds
// [[slot12]+0x20]+0x38 as render target 0, and slot 12 returns +0x898 for an off-screen output -- so E = [O2+0x8B8] is the entry.
// Its D3D texture is found by a vtable-matched look through E, [E+0x08] and [E+0x38] (data reads; GetDesc under SEH), then the
// same path is re-read each frame. Log #7 when it changes, #8 at most every 5 s while none (the set is made when O2 first
// renders, GRB.exe+2B95D0: the first frame or two miss).
void FindSecondImage()
{
    uintptr_t e = 0;
    unsigned char made = 0;
    uint32_t count = 0;
    Read(g_o2 + HostLayout().offscreenSet + 0x20, &e);
    Read(g_o2 + HostLayout().offscreenSet + 0x80, &made);
    Read(g_o2 + HostLayout().offscreenSet + 0x84, &count);
    const uintptr_t vt = vr::Texture2DVtable();
    auto baseOf = [&](int which) -> uintptr_t {
        if (which == 0)
            return e;
        uintptr_t b = 0;
        Read(e + (which == 1 ? 0x08 : 0x38), &b);
        return b;
    };
    static const char* const kPath[3] = {"[O2+0x8B8]+0x%X", "[[O2+0x8B8]+0x08]+0x%X", "[[O2+0x8B8]+0x38]+0x%X"};
    auto accept = [&](int which, uintptr_t off, uintptr_t p, const D3D11_TEXTURE2D_DESC& d) {
        g_o2ImgBase = which;
        g_o2ImgOff = off;
        g_o2ImgW = g_o2W; // (= the texture's size: AcceptImage)
        g_o2ImgH = g_o2H;
        if (p == g_o2ImgPtr)
            return;
        g_o2ImgPtr = p;
        char path[48];
        snprintf(path, sizeof(path), kPath[which], static_cast<unsigned>(off));
        BPVR_LOG("two images: O2's image is %s = %p (%ux%u DXGI %u, bind 0x%X, set made %u, colour targets %u) -- the right eye's source", path,
                 reinterpret_cast<void*>(p), d.Width, d.Height, static_cast<unsigned>(d.Format), d.BindFlags, made, count);
        ID3D11Texture2D* tex = reinterpret_cast<ID3D11Texture2D*>(p);
        vr::SetSecondImage(tex);
        prof::NoteSecondImage(tex);
    };
    if (e && vt && g_o2ImgBase >= 0)
    {
        // The same path again: the same pointer is done; a new one there is validated before the full look. (2026-12-19 review,
        // d3d #2) Done only while O2 is still the size it was accepted at: EnsureO2Size (Trim rows switched, the headset's tangents)
        // may leave the engine's texture as it was, and the compose copies by the texture's own size -- a texture no longer the
        // eye's size is let go below (never placed at the old rows); one made at the new size is found by the full look.
        const uintptr_t b = baseOf(g_o2ImgBase);
        uintptr_t p = 0;
        if (b && Read(b + g_o2ImgOff, &p))
        {
            if (p == g_o2ImgPtr && g_o2ImgW == g_o2W && g_o2ImgH == g_o2H)
                return;
            if (p == g_o2ImgPtr)
            {
                static int lines = 0;
                if (lines++ < 20)
                    BPVR_LOG("two images: O2's image %p was accepted at %dx%d, O2 is %dx%d now -- checked again", reinterpret_cast<void*>(p), g_o2ImgW,
                             g_o2ImgH, g_o2W, g_o2H);
            }
            D3D11_TEXTURE2D_DESC d{};
            if (AcceptImage(p, vt, &d))
            {
                accept(g_o2ImgBase, g_o2ImgOff, p, d);
                return;
            }
        }
    }
    char seen[256] = "";
    int seenAt = 0, seenN = 0; // (seenAt < 180 before each write: the room left is always over 70)
    if (e && vt)
    {
        static const uintptr_t kSpan[3] = {0x100, 0x100, 0x80};
        for (int which = 0; which < 3; ++which)
        {
            const uintptr_t b = baseOf(which);
            uintptr_t q[32] = {};
            if (b < 0x10000 || !ReadBytes(b, q, kSpan[which]))
                continue;
            for (uintptr_t i = 0; i < kSpan[which] / 8; ++i)
            {
                const uintptr_t p = q[i];
                uintptr_t pvt = 0;
                if (p < 0x10000 || !Read(p, &pvt) || pvt != vt)
                    continue;
                D3D11_TEXTURE2D_DESC d{};
                if (AcceptImage(p, vt, &d))
                {
                    accept(which, i * 8, p, d);
                    return;
                }
                // (for log #8: what the textures there are, when none is O2's image)
                if (seenN < 4 && seenAt >= 0 && seenAt < 180 && GuardedTexDesc(p, &d))
                {
                    seenAt += snprintf(seen + seenAt, sizeof(seen) - seenAt, "%s%d+0x%X %ux%u DXGI %u", seenN ? ", " : "; textures there: ", which,
                                       static_cast<unsigned>(i * 8), d.Width, d.Height, static_cast<unsigned>(d.Format));
                    ++seenN;
                }
            }
        }
    }
    if (g_o2ImgPtr)
    {
        // (the image found before is no longer there: let go -- never a stale right eye)
        ForgetSecondImage();
    }
    static unsigned long long nextLog = 0;
    const unsigned long long now = GetTickCount64();
    if (now >= nextLog)
    {
        nextLog = now + 5000;
        BPVR_LOG("two images: O2's target set has no colour texture yet (entry %p, made %u, count %u)%s%s", reinterpret_cast<void*>(e), made, count,
                 vt ? "" : "; no texture vtable yet (no Present seen)", seen);
    }
}

// (spec 2.5 #6) Under g_stateMutex, every frame while Live: every 10 s what the engine has of O2 (60 lines at Event, then Detail).
void O2Log10s()
{
    static unsigned long long next = 0;
    const unsigned long long now = GetTickCount64();
    if (now < next)
        return;
    const bool first = next == 0;
    next = now + 10000;
    if (first)
        return; // (the first line 10 s in: the graph has run by then)
    unsigned char listed = 0;
    unsigned short nViews = 0, mainViews = 0, offscreen = 0;
    uintptr_t list = 0, firstView = 0, owner = 0, taa = 0, mgr = 0;
    float size[2] = {}, px[2] = {};
    int idx2 = -1, idxMain = -1;
    Read(g_o2 + HostLayout().outListed, &listed);
    Read(g_o2 + kOutputCount, &nViews);
    if (Read(g_o2 + kOutputViews, &list) && list)
        Read(list, &firstView);
    ReadBytes(g_o2 + kOutputSize, size, sizeof(size));
    ReadBytes(g_view2 + 0xCC, px, sizeof(px));
    Read(g_view2 + 0x7C, &idx2);
    Read(g_main + 0x7C, &idxMain);
    if (Read(g_o2 + 0x48, &owner) && owner)
        Read(owner + 0x20, &taa);
    Read(g_output + kOutputCount, &mainViews);
    if (Read(HostAddr(kOutputMgr), &mgr) && mgr)
        Read(mgr + 0x77, &offscreen);
    static int lines = 0;
    BPVR_LOG_AT(lines++ < 60 ? LogLevel::Event : LogLevel::Detail,
                "two images (10 s): O2 %p listed %u (+0x958), %u view(s) [%p], size %.0fx%.0f, second view pixel rect %.0fx%.0f; graph view index "
                "(+0x7C): second %d, main %d; post-process owner %p, TAA %p %s; main output views %u; off-screen outputs %u (ours 1)",
                reinterpret_cast<void*>(g_o2), listed, nViews, reinterpret_cast<void*>(firstView), size[0], size[1], px[0], px[1], idx2, idxMain,
                reinterpret_cast<void*>(owner), reinterpret_cast<void*>(taa),
                g_o2TaaState == 1 ? "hooked" : !taa ? "not made yet" : !settings::kTaaPerEyeHistory ? "not hooked (TAA history per eye off)" : "NOT hooked",
                mainViews, offscreen);
}

// SCOPE RENDER (2026-12-24; settings::kScopeRender, off by default; user: "We need a better solution for long range magnified optics.
// What are some options, and would adding a render call at a low resolution keep the performance hit down while giving us enough
// resolution to magnify long distances?"; FUNCTION_MAP "Scope render"). What: while a magnified optic (the optic profile's sight 2)
// is in the hands in first person with stereo up, a view of ours (view3) renders alone in an off-screen output of ours (O3, N x N, N =
// settings::ScopeRenderPixels()): the optic's true field along the sight line -- from the objective (the window + the scope tube along
// the barrel) toward the zero point, with the eye's up (the world through a scope stays upright; only the reticle turns with the gun).
// It renders every frame, or every 2nd frame, while aiming (game::AdsWanted -- ADS from alignment --, the game's own ADS, or the eye
// on the scope's axis behind the eyepiece; held 0.5 s), is skipped (+0x92) while the optic is only held, and parked (0 views, size 0:
// out of the graph, as O2) once no magnified optic has been in the hands for 1 s, at every stereo teardown, and with the setting off.
// scoperender.cpp captures O3's image at the switch to the main output's lists (prof.cpp) and scopeview.cpp draws it in the optic's
// window in place of the eye's own pixels magnified. Why: the eye-pixel path shows only ~445 / mag source pixels across the window
// (111 at 4x, 37 at 12x); 512 px of the optic's own field is ~1:1 with the headset there at any power, and the engine picks finer LODs
// for a narrow field by itself (GRB.exe+5D2B10 scales the LOD metric by tan(vFOV)). The cost is per-view fixed work, not pixels.
// How: only engine calls the mod already makes, each for its own purpose -- CreateView (view3; at most 4 a level, 64 a session),
// CreateOutput GRB.exe+60C200 (O3; once per level, at most 4 a level, 64 a session -- its own cap, O2's untouched; it pushes onto the manager's growable
// off-screen array GRB.exe+2097B0, so two outputs of ours can be listed), SetOutputSize, AddView (with its SetCamera + UpdateMatrices),
// SetCamera + UpdateMatrices on the main view right after (AddView's SetCamera hands the camera component O3's post-FX block: spec
// 0.3, as O2), the scene renderer's first-time setup (once per view), UpdateMatrices on view3 each rendered frame. Data writes into our
// own objects only: O3's flags and scene (viewport mode 4, the near override +0x348 / +0x34C, own LOD at once +0x339), view3's fields,
// O3's post-FX AA mode (+0x990, the main output's; its fixed scale +0x9A8 is NOT mirrored -- DLSS's lever writes the main one below 1).
// O2 (frame-sequential both eyes) keeps its own state and code; O3 is counted as ours in OtherOutputsRendering. How verified: build
// only -- untested in game (the "scope render" lines; FUNCTION_MAP "Scope render" test).
enum class O3State
{
    None,   // not made (or forgotten: gone after a level load)
    Parked, // made, 0 views, size 0 (out of the graph)
    Live,   // view3 in it (rendering while aiming, skipped otherwise)
    Failed, // off for this session (the eye's pixels); a made O3 kept so OtherOutputsRendering leaves it out
};
O3State g_o3State = O3State::None;
uintptr_t g_o3 = 0;
int g_o3Size = 0;            // the size it was given, square (Parked: 0)
// (2026-12-24, live: "switching between resolutions mid game doesn't work") The engine makes an output's targets once, at CreateOutput's
// size: SetOutputSize to another size left O3's 384 px image in its target set (FindO3Image found no 512 / 1024 one, while the view
// still rendered). So O3 keeps the size it was made at; a new size applies when O3 is made again (a level load, or the next launch:
// settings::gScopeRenderBuiltPx feeds the restart banner). g_o3BuiltFor = the O3 that size belongs to (forgotten = no longer g_o3).
uintptr_t g_o3BuiltFor = 0;
int g_o3BuiltSize = 0;
// (2026-12-24, review: "O3 may be made at most 4 times a session" -- O3 goes with each level load and is made again at the next aim,
// so the 4th load with a scoped aim switched scope render off for the session.) Counted per level now: both counts are reset where the
// main view / output changes (the level-load path, FrameUpdate). 4 a level still guards a make / free loop within one level; the
// session totals only guard a loop that also changes the main view (kSrSessionCap).
int g_o3Creations = 0;       // this level; a 5th is refused -> Failed
int g_o3CreationsSession = 0;
uintptr_t g_view3 = 0;       // our scope view (CreateView; never in the main output)
int g_view3Creations = 0;    // this level; a 5th is refused -> Failed
int g_view3CreationsSession = 0;
constexpr int kSrSessionCap = 64;
uintptr_t g_srLevelMain = 0; // the main view the per-level counts and view3 belong to (EnsureO3Live)
uintptr_t g_view3InitDoneFor = 0;
char g_o3FailWhy[96] = "";
int g_o3ImgBase = -1;        // the path O3's image was found at (FindO3Image; as FindSecondImage's)
uintptr_t g_o3ImgOff = 0, g_o3ImgPtr = 0;
int g_o3ImgSize = 0;
unsigned g_srEpisode = 0, g_srIndex = 0, g_srParity = 0; // aiming episodes, rendered frames in this one, the every-2nd-frame parity
bool g_srAiming = false;
unsigned long long g_srAimUntil = 0, g_srNoOpticSince = 0;
unsigned long long g_srNotAimingSince = 0; // (2026-12-24, review: O3 parked after 3 s without aiming; 0 = aiming)
// (2026-12-24, review: "the scope view's field is worked out from whichever eye rendered this frame" -- in AER / frame-sequential only
// one eye is valid per frame, so the field swung ~20% frame to frame: TAA history at a new zoom, LOD pops, and with every 2nd frame a
// far-eye field too small for the near eye.) Each eye's last distance to the eyepiece, m, from its own frames, and when (ms); the field
// is sized from the nearer of the fresh ones (the larger field), steady whichever eye rendered.
double g_srEyeDist[2] = {0.0, 0.0};
unsigned long long g_srEyeDistAt[2] = {0, 0};
// The scope view's near plane, m from the objective: past the scope's own front ring / sunshade (the camera sits at the objective);
// nearer things are culled in the scope picture only. Not a setting (one less row; 2026-12-24).
constexpr float kScopeNear = 0.3f;
struct SrStats
{
    int frames = 0, aiming = 0, rendered = 0;
    double tanSum = 0.0, eyeCmSum = 0.0, magSum = 0.0;
};
SrStats g_srStats;

// SCOPE RENDER IN THE VULKAN HOST (vkscope.h, 2026-12-30): there O3 is a window output on our hidden window -- GRB_vulkan.exe never
// renders an off-screen one (FUNCTION_MAP.md). Its size is the window's (the engine takes it from the surface every frame, vk+2DD970):
// never SetOutputSize; parked = 0 views only (its swapchain keeps presenting, ~nothing drawn).
// (2026-12-30, fourth run: the hidden window crashed the same way after its first image was acquired -- GRB_vulkan.exe presents one window
// a frame; FUNCTION_MAP "Hidden-window scope, runs 3 + 4". The window paths below are kept but never taken: O3Windowed() is false, and the
// Vulkan host renders our scope view in the main output's unshown top band instead -- BandMode, SCOPE RENDER IN THE TOP BAND below.)
bool O3Windowed() { return false; }
// (2026-12-30: the main-output scope view -- the top band, the corner -- is retired: the engine rebuilt its targets every frame. The Vulkan
// host renders the scope view in an off-screen O3 with our vtable copy, as GRB.exe does without one -- InstallO3Vtable.)
bool BandMode() { return false; }

bool InWindowList(uintptr_t o)
{
    uintptr_t mgr = 0, arr = 0;
    unsigned short n = 0;
    if (!o || !Read(HostAddr(kOutputMgr), &mgr) || !mgr || !Read(mgr + 0x6B, &n) || !Read(mgr + 0x61, &arr) || !arr)
        return false;
    for (unsigned i = 0; i < n && i < 16; ++i)
    {
        uintptr_t e = 0;
        if (Read(arr + 8 * i, &e) && e == o)
            return true;
    }
    return false;
}

bool InO3List(uintptr_t o) { return O3Windowed() ? InWindowList(o) : InOffscreenList(o); }

// (VULKAN HOST, vkscope.h: O3 kept out of the graph after it was made -- its HWND field 0 -- until the engine has acquired one of our
// window's images since; then its HWND back, and it renders from the next graph on)
uint32_t g_o3Hwnd32 = 0;
bool g_o3Hidden = false;
long long g_o3AcqAtCreate = 0;
unsigned long long g_o3HiddenSince = 0;

// Under g_stateMutex, each frame update before the scope step.
void O3RevealLocked()
{
    if (!g_o3Hidden || !g_o3)
        return;
    const long long acq = vkscope::Acquires();
    const unsigned long long now = GetTickCount64();
    if (acq > g_o3AcqAtCreate)
    {
        Write<uint32_t>(g_o3 + 0x9A0, g_o3Hwnd32);
        g_o3Hidden = false;
        BPVR_LOG("scope render (Vulkan): O3 %p shown to the engine (HWND field %08X back) after %llu ms -- %lld acquire(s) on our window's "
                 "swapchain since it was made", reinterpret_cast<void*>(g_o3), g_o3Hwnd32, now - g_o3HiddenSince, acq - g_o3AcqAtCreate);
        return;
    }
    static unsigned long long nextLog = 0;
    if (now >= nextLog)
    {
        nextLog = now + 2000;
        BPVR_LOG("scope render (Vulkan): O3 %p still kept out of the graph: no acquire on our window's swapchain in %llu ms since it was made "
                 "(%lld in all) -- the engine acquires only for listed outputs?", reinterpret_cast<void*>(g_o3), now - g_o3HiddenSince, acq);
    }
}

// O3 has exactly one view and it is v.
bool O3OnlyView(uintptr_t v)
{
    unsigned short cnt = 0;
    uintptr_t list = 0, first = 0;
    return v && g_o3 && Read(g_o3 + kOutputCount, &cnt) && cnt == 1 && Read(g_o3 + kOutputViews, &list) && list && Read(list, &first) && first == v;
}

// SCOPE RENDER IN THE VULKAN HOST -- IDLE (2026-12-30, the third design; FUNCTION_MAP "The end-of-frame present is per swapchain WRAPPER"):
// a window output's image is acquired only by the render of one of its views (vk+706C54 -> slot 20), and every swapchain wrapper is
// submitted + presented each frame -- so our view must render EVERY frame O3 exists, never skipped. Not aiming = idle: the far plane just
// past the near one (~nothing drawn), the main view's pose; the matrices updated once on the way in.
bool g_o3Idle = false;
void O3IdleLocked()
{
    if (!g_view3)
        return;
    Write<unsigned char>(g_view3 + kViewSkip, 0);
    const float nearFar[2] = {kScopeNear, kScopeNear + 0.05f};
    WriteBytes(g_view3 + kViewNearFarFov, nearFar, sizeof(nearFar));
    if (g_o3Idle)
        return;
    g_o3Idle = true;
    if (g_main)
    {
        unsigned char pose[0xA0];
        if (ReadBytes(g_main + kViewPose, pose, sizeof(pose)))
            WriteBytes(g_view3 + kViewPose, pose, sizeof(pose));
    }
    const bool ok = GuardedUpdateMatrices1(g_view3);
    static int lines = 0;
    if (lines++ < 40)
        BPVR_LOG("scope render (Vulkan): our scope view %p idle (rendering, far %.2f m: ~nothing drawn)%s", reinterpret_cast<void*>(g_view3),
                 nearFar[1], ok ? "" : " -- UpdateMatrices FAULTED");
}

// A window output is listed whatever its views (vk+2D4000): it is never left with none -- an empty window output is a state the engine
// may never have otherwise. In the Vulkan host our view stays and idles (above: never skipped). Else 0 views.
void EmptyO3Views()
{
    if (O3Windowed() && O3OnlyView(g_view3))
        O3IdleLocked();
    else
        Write<unsigned short>(g_o3 + kOutputCount, 0);
}

// SCOPE RENDER IN THE VULKAN HOST -- AN OFF-SCREEN O3 THAT RENDERS (2026-12-30; user: "Yes, try it"). GRB_vulkan.exe's output lister keeps
// an output only when its vtable slot 8 (+0x40, vk+2D2530 = !slot 24, "has a window" = [+0x9A0] != 0) says so, and an off-screen one
// never does. Our view on the main output instead made the engine rebuild ~50 render targets every frame (its size-keyed target pool,
// two view sizes on one output: 61 GB of allocations per 10 s) and drew the HUD into ours, the last. So O3 is off-screen, as in
// GRB.exe, and gets a COPY of the output class's vtable (ours, in this DLL; nothing in the game's image changes) whose slot 8 answers
// "listed" -- every other slot the engine's own, slot 12's target set (+0x8E8, off-screen: slot 24 is untouched) and the window loops
// (only the window array mgr+0x61, which O3 is not in) unchanged.
constexpr int kO3VtSlots = 64;
uintptr_t g_o3Vt[kO3VtSlots] = {};
bool g_o3VtMade = false;
bool O3ListedAlways(void*) { return true; }
bool IsO3Vtable(uintptr_t vt) { return vt == HostAddr(kOutputVtable) || (g_o3VtMade && vt == reinterpret_cast<uintptr_t>(g_o3Vt)); }
// The vtable swap on O3 (the Vulkan host, an off-screen O3). False: not this build's class (slot 8 isn't vk+2D2530) -- left as it is.
bool InstallO3Vtable(uintptr_t o)
{
    if (!g_o3VtMade)
    {
        if (!ReadBytes(HostAddr(kOutputVtable), g_o3Vt, sizeof(g_o3Vt)) || g_o3Vt[8] != Base() + 0x2D2530)
        {
            BPVR_ERROR("scope render (Vulkan): the output class's vtable slot 8 isn't vk+2D2530 (%p): our off-screen output can't be listed",
                       reinterpret_cast<void*>(g_o3Vt[8]));
            return false;
        }
        g_o3Vt[8] = reinterpret_cast<uintptr_t>(&O3ListedAlways);
        g_o3VtMade = true;
    }
    uintptr_t vt = 0;
    if (!Read(o, &vt) || vt != HostAddr(kOutputVtable))
        return vt == reinterpret_cast<uintptr_t>(g_o3Vt);
    Write<uintptr_t>(o, reinterpret_cast<uintptr_t>(g_o3Vt));
    BPVR_LOG("scope render (Vulkan): our off-screen output %p given our vtable copy %p (slot 8: listed) -- it renders", reinterpret_cast<void*>(o),
             static_cast<void*>(g_o3Vt));
    return true;
}

bool O3Valid()
{
    uintptr_t vt = 0;
    return g_o3 && Read(g_o3, &vt) && IsO3Vtable(vt) && InO3List(g_o3);
}

// What we leave in an O3 that isn't live (NotOurIdleO2's rules): 0 views, and parked, size 0x0 with its scene's viewport mode 4. Else
// another output at its address after a level load freed ours: forgotten without a touch. nullptr = looks like ours.
const char* NotOurIdleO3()
{
    unsigned short n = 0;
    if (Read(g_o3 + kOutputCount, &n) && n != 0 && !(O3Windowed() && O3OnlyView(g_view3)))
        return "it has views"; // (VULKAN HOST: a parked window output keeps our view, skipped)
    if (g_o3State != O3State::Parked)
        return nullptr;
    float sz[2] = {};
    if (!O3Windowed() && g_o3Size == 0 && ReadBytes(g_o3 + kOutputSize, sz, sizeof(sz)) && (sz[0] != 0.0f || sz[1] != 0.0f))
        return "it has a size"; // (a window output keeps its window's size while parked)
    uintptr_t scene = 0;
    int mode = 4;
    if (Read(g_o3 + kOutputScene, &scene) && scene && Read(scene + 0x1B4, &mode) && mode != 4)
        return "its scene's viewport mode isn't 4";
    return nullptr;
}

void ForgetO3Image()
{
    g_o3ImgBase = -1;
    g_o3ImgOff = g_o3ImgPtr = 0;
    g_o3ImgSize = 0;
    scoperender::SetImage(nullptr);
}

// Off for the session (the optic window keeps the eye's pixels). The caller parks a live O3 first.
bool FailScopeRender(const char* why)
{
    // (a made O3 left with a size and no view of ours -- a failure after CreateO3 -- emptied and sized 0: out of the graph, kept as ours)
    if (g_o3 && O3Valid())
    {
        EmptyO3Views(); // (VULKAN HOST: our view kept, skipped -- above)
        if (!O3Windowed() && GuardedSetOutputSize(g_o3, 0.0f, 0.0f))
            g_o3Size = 0;
    }
    g_o3State = O3State::Failed;
    snprintf(g_o3FailWhy, sizeof(g_o3FailWhy), "%s", why);
    BPVR_ERROR("scope render off for this session: %s -- the optic window keeps the eye's pixels", why);
    snprintf(settings::gScopeRenderNote, sizeof(settings::gScopeRenderNote), "off this session: %s", why);
    scoperender::NoteLive(0, 0, 0, 0);
    return false;
}

// SCOPE VIEW PASS SWITCHES (2026-12-30; user, 2026-12-24: "Cheaper scope render: time each pass inside the scope view and skip the
// ones that don't matter at that size"; settings.h kScopeRenderShadows .. kScopeRenderLodScale; FUNCTION_MAP "Scope view pass
// switches"). What: the scope picture's shadows, terrain deformation, world particles and mesh LOD distance, from four settings, by
// data writes into O3's own scene. Why there: the engine sets each view's render path up from its OUTPUT's scene (GRB.exe+6E9000 /
// vk+71E8F0: scene = [output+0x30]) and builds the view's pass list from it (GRB.exe+71DE10 / vk+75FE90; shadow flags GRB.exe+6EC8F0 /
// vk+7218F0) -- and O3's scene is ours: made by the output base ctor GRB.exe+5FF5C0 and its reset GRB.exe+5E9AA0 / vk+623BD0 (engine
// defaults: +0xA1 0, +0x16C 1, +0x224 1, +0xD9 0, +0x32C 1.0), never the world's deserialized one. So the eye view keeps every pass.
// The fields (bytes; +0x32C a float), the same offsets in both hosts:
//   +0x16C = 0  shadows Far only: the sun bit needs it -- no PrepareShadows / SunShadowCasc0..3; the long-range shadow stays
//   +0xA1  = 1  shadows Off: every shadow bit cleared, and the scene set-up's sun-caster culling (sr+0x250 bit 0) off
//   +0x224 = 0  terrain deformation off: no TerrainDisplacement passes (its getter GRB.exe+5E9110)
//   +0xD9  = 1  particles off: no WorldParticles pass (vk+7611BC)
//   +0x32C      LOD distance scale: the value it held when first taken x the setting (never compounded)
// NEVER view3+0xA0 / +0xAF9 bit 1 or scene+0xA0: the terrain draw GRB.exe+745C10 / vk+74A5F0 returns at once on either
// (GRB.exe+745C4C / vk+74A62C, vk+74A6A6) -- a scope with no ground (the research's first "shadows off" would have done that).
// Read-compare-write on every O3SceneWrites (CreateO3, EnsureO3LiveNow, each rendered scope frame), so a reset or reflected clone of
// O3's scene (GRB.exe+5D58F0 / vk+617760 copy these fields) is put back within a frame and logged as a revert (10 s lines). A field's
// own value is kept when its switch first takes it and written back when the switch returns to the game's, if the scene still holds
// ours; a switch at the game's writes nothing (the defaults: the behaviour before this). Per O3: CreateO3 starts afresh. No game
// call, no hook. Untested in game.
enum ScopePassIdx
{
    kSpCascades,
    kSpShadows,
    kSpDeform,
    kSpParticles,
    kSpLod,
    kSpCount
};
struct ScopePassField
{
    uintptr_t off;
    const char* what;
    bool isFloat;
    bool owned;     // taken: its switch is away from the game's
    uint32_t orig;  // the scene's value when taken (a byte, or the float's bits)
    uint32_t wrote; // ours, last written (or found so already)
};
ScopePassField g_spField[kSpCount] = {
    {0x16C, "+0x16C (sun cascades)", false, false, 0, 0},
    {0xA1, "+0xA1 (shadows off)", false, false, 0, 0},
    {0x224, "+0x224 (terrain deformation)", false, false, 0, 0},
    {0xD9, "+0xD9 (world particles off)", false, false, 0, 0},
    {0x32C, "+0x32C (LOD distance scale)", true, false, 0, 0},
};
uintptr_t g_spFor = 0;       // the O3 the taken fields belong to
uintptr_t g_spLoggedFor = 0; // the O3 whose scene was logged against the main output's (X0)
int g_spReverts = 0;         // reverts since the last revert line

void ScopePassShow(const ScopePassField& f, uint32_t v, char* out, size_t n)
{
    if (f.isFloat)
    {
        float x = 0.0f;
        memcpy(&x, &v, sizeof(x));
        snprintf(out, n, "%.3f", x);
    }
    else
        snprintf(out, n, "%u", v);
}

// Under g_stateMutex: one switch on O3's scene. wanted = its setting is away from the game's; byteTarget = a byte field's value then;
// a float field's target = its value when taken x scale.
void ScopePassApply(uintptr_t scene, ScopePassField& f, bool wanted, unsigned char byteTarget, float scale, const char* setting)
{
    uint32_t cur = 0;
    if (f.isFloat)
    {
        float x = 0.0f;
        if (!Read(scene + f.off, &x))
            return;
        memcpy(&cur, &x, sizeof(cur));
    }
    else
    {
        unsigned char b = 0;
        if (!Read(scene + f.off, &b))
            return;
        cur = b;
    }
    auto put = [&](uint32_t v) {
        if (!f.isFloat)
            return Write<unsigned char>(scene + f.off, static_cast<unsigned char>(v));
        float x = 0.0f;
        memcpy(&x, &v, sizeof(x));
        return Write(scene + f.off, x);
    };
    char was[24], now[24], ours[24];
    static int lines = 0; // (first writes, setting changes, give-backs: a few per settings change)
    if (!wanted)
    {
        if (!f.owned)
            return; // (the game's: never written)
        f.owned = false;
        if (cur == f.orig)
            return;
        ScopePassShow(f, cur, now, sizeof(now));
        ScopePassShow(f, f.orig, was, sizeof(was));
        if (cur != f.wrote)
        {
            BPVR_LOG_AT(lines++ < 60 ? LogLevel::Event : LogLevel::Detail,
                        "scope render: O3 scene %p %s left at %s (the engine's since ours; the game's was %s): its switch is the game's again",
                        reinterpret_cast<void*>(scene), f.what, now, was);
            return;
        }
        const bool ok = put(f.orig);
        BPVR_LOG_AT(lines++ < 60 ? LogLevel::Event : LogLevel::Detail, "scope render: O3 scene %p %s back to the game's %s (ours was %s)%s",
                    reinterpret_cast<void*>(scene), f.what, was, now, ok ? "" : " -- the write FAILED");
        return;
    }
    const bool took = !f.owned;
    if (took)
    {
        if (f.isFloat)
        {
            float x = 0.0f;
            memcpy(&x, &cur, sizeof(x));
            if (!(x > 0.0f && x < 1000.0f))
            {
                static int bad = 0;
                if (bad++ < 5)
                    BPVR_ERROR("scope render: O3 scene %p %s holds %.3f, not a scale: %s not applied", reinterpret_cast<void*>(scene), f.what, x,
                               setting);
                return;
            }
        }
        f.owned = true;
        f.orig = f.wrote = cur;
    }
    uint32_t target = byteTarget;
    if (f.isFloat)
    {
        float base = 0.0f;
        memcpy(&base, &f.orig, sizeof(base));
        const float t = base * scale; // (from the value it held when taken: never compounded)
        memcpy(&target, &t, sizeof(target));
    }
    if (cur == target)
    {
        if (took)
        {
            ScopePassShow(f, cur, now, sizeof(now));
            BPVR_LOG_AT(lines++ < 60 ? LogLevel::Event : LogLevel::Detail, "scope render: O3 scene %p %s is %s already (%s): nothing written",
                        reinterpret_cast<void*>(scene), f.what, now, setting);
        }
        f.wrote = target;
        return;
    }
    const bool ok = put(target);
    ScopePassShow(f, cur, was, sizeof(was));
    ScopePassShow(f, target, now, sizeof(now));
    if (took || cur == f.wrote)
        BPVR_LOG_AT(lines++ < 60 ? LogLevel::Event : LogLevel::Detail, "scope render: O3 scene %p %s %s -> %s (%s: %s)%s",
                    reinterpret_cast<void*>(scene), f.what, was, now, setting, took ? "the first write" : "the setting changed",
                    ok ? "" : " -- the write FAILED");
    else
    {
        // (the engine wrote it since ours: a reset / clone of the scene -- put back, counted, a line every 10 s at most)
        ++g_spReverts;
        static unsigned long long nextLog = 0;
        const unsigned long long nowMs = GetTickCount64();
        if (nowMs >= nextLog)
        {
            nextLog = nowMs + 10000;
            ScopePassShow(f, f.wrote, ours, sizeof(ours));
            BPVR_LOG("scope render: O3 scene %p %s reverted to %s (ours %s) -- written %s again (%s)%s; %d revert(s) since the last line",
                     reinterpret_cast<void*>(scene), f.what, was, ours, now, setting, ok ? "" : " -- the write FAILED", g_spReverts);
            g_spReverts = 0;
        }
    }
    f.wrote = target;
}

// Under g_stateMutex, from O3SceneWrites: the switches on O3 o's scene.
void ScopePassSwitches(uintptr_t o, uintptr_t scene)
{
    if (o != g_spFor)
    {
        // (another O3 than the one the taken fields belong to -- CreateO3 starts afresh too: the old one's never touched again)
        for (ScopePassField& f : g_spField)
            f.owned = false;
        g_spFor = o;
    }
    // (never the world's scene: O3's is its own -- checked anyway, these writes would cut the eye view's passes)
    uintptr_t mainScene = 0;
    if (scene == g_scene || (g_output && Read(g_output + kOutputScene, &mainScene) && scene == mainScene))
    {
        static int lines = 0;
        if (lines++ < 5)
            BPVR_ERROR("scope render: O3 %p's scene %p is the main output's: the scope view pass switches write nothing", reinterpret_cast<void*>(o),
                       reinterpret_cast<void*>(scene));
        return;
    }
    const int shadows = settings::kScopeRenderShadows;
    const float lod = settings::kScopeRenderLodScale;
    ScopePassApply(scene, g_spField[kSpCascades], shadows == 1, 0, 1.0f, "shadows: Far only");
    ScopePassApply(scene, g_spField[kSpShadows], shadows == 2, 1, 1.0f, "shadows: Off");
    ScopePassApply(scene, g_spField[kSpDeform], !settings::kScopeRenderTerrainDeform, 0, 1.0f, "terrain deformation: off");
    ScopePassApply(scene, g_spField[kSpParticles], !settings::kScopeRenderParticles, 1, 1.0f, "particles: off");
    ScopePassApply(scene, g_spField[kSpLod], lod > 0.0f && std::fabs(lod - 1.0f) > 1e-4f, 0, lod, "LOD distance scale"); // (1 = the game's)
}

// CreateO3 (a new O3 -- maybe at a freed one's address): the switches start afresh, nothing taken, its scene not logged yet.
void ScopePassesNewO3()
{
    for (ScopePassField& f : g_spField)
        f.owned = false;
    g_spFor = 0;
    g_spLoggedFor = 0;
}

// X0 (2026-12-30, the research's baseline before any switch is tried): O3's scene against the main output's, once per O3 when it goes
// live (16 a session) -- the fields the pass gates and the research name. A field a switch holds is marked * with the game's value.
// Reads only.
void LogO3SceneVsMain(uintptr_t mainOutput)
{
    static int lines = 0;
    if (!g_o3 || g_spLoggedFor == g_o3 || lines >= 16)
        return;
    uintptr_t s3 = 0, sm = 0;
    if (!Read(g_o3 + kOutputScene, &s3) || !s3)
        return;
    if (!mainOutput || !Read(mainOutput + kOutputScene, &sm))
        sm = 0;
    g_spLoggedFor = g_o3;
    ++lines;
    struct Field
    {
        unsigned off;
        char kind; // b byte, d dword (hex), f float
    };
    static const Field kFields[] = {{0x88, 'd'},  {0xA0, 'b'},  {0xA1, 'b'},  {0xA8, 'f'},  {0xCE, 'b'},  {0xD7, 'b'},
                                    {0xD9, 'b'},  {0x112, 'b'}, {0x114, 'd'}, {0x169, 'b'}, {0x16C, 'b'}, {0x16E, 'b'},
                                    {0x17A, 'b'}, {0x224, 'b'}, {0x32C, 'f'}, {0x339, 'b'}};
    auto show = [](uintptr_t scene, const Field& f, char* out, size_t n) {
        snprintf(out, n, "%s", scene ? "?" : "-"); // (no scene / an unreadable field)
        if (!scene)
            return;
        if (f.kind == 'f')
        {
            float v = 0.0f;
            if (Read(scene + f.off, &v))
                snprintf(out, n, "%.3f", v);
        }
        else if (f.kind == 'd')
        {
            uint32_t v = 0;
            if (Read(scene + f.off, &v))
                snprintf(out, n, "0x%X", v);
        }
        else
        {
            unsigned char v = 0;
            if (Read(scene + f.off, &v))
                snprintf(out, n, "%u", v);
        }
    };
    char text[1200];
    size_t len = 0;
    text[0] = 0;
    for (const Field& f : kFields)
    {
        char a[24], b[24], game[40] = "";
        show(s3, f, a, sizeof(a));
        show(sm, f, b, sizeof(b));
        for (const ScopePassField& p : g_spField)
            if (p.off == f.off && p.owned && g_spFor == g_o3)
            {
                char v[24];
                ScopePassShow(p, p.orig, v, sizeof(v));
                snprintf(game, sizeof(game), "* (game %s)", v);
            }
        const int w = snprintf(text + len, sizeof(text) - len, "%s+0x%X %s%s / %s", len ? ", " : "", f.off, a, game, b);
        if (w < 0 || static_cast<size_t>(w) >= sizeof(text) - len)
            break;
        len += static_cast<size_t>(w);
    }
    BPVR_LOG("scope render: O3 %p's scene %p against the main output %p's scene %p (O3 / main; * = held by a scope view pass switch): %s",
             reinterpret_cast<void*>(g_o3), reinterpret_cast<void*>(s3), reinterpret_cast<void*>(mainOutput), reinterpret_cast<void*>(sm), text);
}

// O3's scene -- ours, the output base ctor's own (GRB.exe+5FF5C0) -- data writes: viewport mode 4 (custom rectangles, as O2's); the near
// plane from the scene's own override (+0x348 = 1, +0x34C = kScopeNear: the per-view set-up GRB.exe+4D7070 takes it over the world's
// near whenever it sets the view up -- analysis\scene_setup.txt 162-171, [view+0xA30]+0x30 is the scene); its own LOD at once (+0x339 =
// 1: the LOD pick GRB.exe+4AD1C0 takes this view's target without holding the primary's through a fade). +0x34A (a forced vFOV) kept 0.
// Then the SCOPE VIEW PASS SWITCHES (above; 2026-12-30): +0x16C / +0xA1 / +0x224 / +0xD9 / +0x32C from their settings, read-compare-write.
void O3SceneWrites(uintptr_t o)
{
    uintptr_t scene = 0;
    if (!Read(o + kOutputScene, &scene) || !scene)
        return;
    int mode = 0;
    if (Read(scene + 0x1B4, &mode) && mode != 4)
        Write(scene + 0x1B4, 4);
    unsigned char b = 0;
    if (Read(scene + 0x348, &b) && b != 1)
        Write<unsigned char>(scene + 0x348, 1);
    float nearV = 0.0f;
    if (Read(scene + 0x34C, &nearV) && nearV != kScopeNear)
        Write(scene + 0x34C, kScopeNear);
    if (Read(scene + 0x339, &b) && b != 1)
        Write<unsigned char>(scene + 0x339, 1);
    if (Read(scene + 0x34A, &b) && b != 0)
        Write<unsigned char>(scene + 0x34A, 0);
    ScopePassSwitches(o, scene); // (SCOPE VIEW PASS SWITCHES, 2026-12-30, above: the defaults write nothing)
}

// O3's post-FX AA mode (+0x990) follows the main output's (a fresh block may not run TAA); the fixed scale (+0x9A8) is left alone.
void MirrorAaO3(uintptr_t mainOutput)
{
    uintptr_t xm = 0, xo = 0;
    if (!g_o3 || !PostFxBlock(mainOutput, &xm) || !PostFxBlock(g_o3, &xo))
        return;
    int modeM = 0, modeO = 0;
    if (!Read(xm + 0x990, &modeM) || !Read(xo + 0x990, &modeO) || modeM == modeO)
        return;
    Write(xo + 0x990, modeM);
    static int lines = 0;
    if (lines++ < 20)
        BPVR_LOG("scope render: O3's post-FX AA mode %d -> the main output's %d", modeO, modeM);
}

// Under g_stateMutex, the frame callback: O3 made (None -> Parked), CreateO2's checks and steps with O3's own state. False = not made.
bool CreateO3(int n, uintptr_t mainOutput)
{
    if (g_o3Creations >= 4)
        return FailScopeRender("our scope output was made 4 times this level");
    if (g_o3CreationsSession >= kSrSessionCap)
        return FailScopeRender("our scope output was made 64 times this session");
    unsigned char bytes[16] = {};
    if (!ReadBytes(HostAddr(kCreateOutput), bytes, sizeof(bytes)) || memcmp(bytes, kCreateOutputBytes, sizeof(bytes)) != 0)
        return FailScopeRender("CreateOutput GRB.exe+60C200's first bytes differ from this build's");
    uintptr_t format = 0;
    uint32_t dxgi = 0;
    if (!Read(HostAddr(kOutputFormatRgba8), &format) || !InImage(format) || !Read(format, &dxgi) || dxgi != HostLayout().rgba8Format)
        return FailScopeRender("the format object at GRB.exe+50AF4A0 isn't DXGI 28");
    uintptr_t mgr = 0;
    unsigned short offBefore = 0;
    if (!Read(HostAddr(kOutputMgr), &mgr) || !mgr || !Read(mgr + 0x77, &offBefore))
        return false; // (no output manager yet: tried again next frame)
    uintptr_t listedBefore[16] = {};
    unsigned nListedBefore = 0;
    {
        uintptr_t arr = 0;
        if (Read(mgr + 0x6D, &arr) && arr)
            for (; nListedBefore < offBefore && nListedBefore < 16; ++nListedBefore)
                Read(arr + 8 * nListedBefore, &listedBefore[nListedBefore]);
    }
    // (SCOPE RENDER IN THE VULKAN HOST: a window output on our hidden window, N x N -- the window's size is the session's)
    HWND window = nullptr;
    if (O3Windowed())
    {
        window = vkscope::Window(n);
        if (!window)
            return FailScopeRender("our hidden window for the scope view could not be made (Vulkan)");
        if (vkscope::WindowSize() > 0)
            n = vkscope::WindowSize();
    }
    ++g_o3Creations;
    ++g_o3CreationsSession;
    uintptr_t o = 0;
    vkscope::SetCreating(window != nullptr); // (the caps call inside names our window's surface, not the game's -- vkhost.cpp)
    const int made = GuardedCreateOutput(mgr, n, n, format, &o, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(window)));
    vkscope::SetCreating(false);
    if (made == 2 && !window)
    {
        // (as CreateO2: a new output listed in spite of the fault is kept as ours, parked, so OtherOutputsRendering leaves it out)
        uintptr_t arr = 0;
        unsigned short offNow = 0;
        if (Read(mgr + 0x77, &offNow) && Read(mgr + 0x6D, &arr) && arr)
            for (unsigned i = 0; i < offNow && i < 16; ++i)
            {
                uintptr_t e = 0, evt = 0;
                if (!Read(arr + 8 * i, &e) || !e || e == g_o2 || std::find(listedBefore, listedBefore + nListedBefore, e) != listedBefore + nListedBefore)
                    continue;
                if (!Read(e, &evt) || evt != HostAddr(kOutputVtable))
                    continue;
                g_o3 = e;
                g_o3Size = 0;
                const bool sized = GuardedSetOutputSize(e, 0.0f, 0.0f);
                BPVR_LOG("scope render: CreateOutput faulted but its output %p is listed: kept as ours, parked (size 0x0%s)", reinterpret_cast<void*>(e),
                         sized ? "" : " -- SetOutputSize FAULTED");
                break;
            }
    }
    if (made != 0)
        return FailScopeRender(made == 2 ? "CreateOutput GRB.exe+60C200 faulted" : "CreateOutput GRB.exe+60C200 returned nothing");
    g_o3 = o;
    uintptr_t vt = 0;
    unsigned short offAfter = 0;
    Read(o, &vt);
    Read(mgr + 0x77, &offAfter);
    if (vt != HostAddr(kOutputVtable) || !InO3List(o))
    {
        char why[96];
        snprintf(why, sizeof(why), "the new output %p isn't recognised (vtable %p, %s the %s list)", reinterpret_cast<void*>(o),
                 reinterpret_cast<void*>(vt), InO3List(o) ? "in" : "not in", window ? "window" : "off-screen");
        return FailScopeRender(why);
    }
    // (VULKAN HOST: an off-screen output renders only with our vtable copy -- above)
    if (settings::VulkanHost() && !window && !InstallO3Vtable(o))
        return FailScopeRender("our off-screen output couldn't be made to render (the output class's vtable isn't this build's)");
    unsigned char flags = 0;
    if (Read(o + 0x6C, &flags))
        Write<unsigned char>(o + 0x6C, static_cast<unsigned char>((flags | 8) & ~4)); // (the recipe's own, GRB.exe+513790)
    uintptr_t scene = 0;
    int sceneMode = -1;
    if (Read(o + kOutputScene, &scene) && scene)
        Read(scene + 0x1B4, &sceneMode);
    ScopePassesNewO3(); // (SCOPE VIEW PASS SWITCHES, 2026-12-30: a new O3 -- its scene's own values are taken from here)
    O3SceneWrites(o);
    if (!window && !GuardedSetOutputSize(o, static_cast<float>(n), static_cast<float>(n)))
        return FailScopeRender("SetOutputSize on our scope output faulted");
    if (window)
    {
        // (its size is the surface's -- the window's client area; logged against N)
        float sz[2] = {};
        ReadBytes(o + kOutputSize, sz, sizeof(sz));
        uint32_t hwndField = 0;
        Read(o + 0x9A0, &hwndField);
        uintptr_t wrapper = 0, swapchain = 0;
        uint32_t idx = 0xEEEEEEEEu, d4 = 0xEEEEEEEEu;
        unsigned char d8 = 0xEE, d9 = 0xEE;
        if (Read(o + 0x830, &wrapper) && wrapper)
        {
            Read(wrapper + 0x50, &swapchain);
            Read(wrapper + 0xD0, &idx);
            Read(wrapper + 0xD4, &d4);
            Read(wrapper + 0xD8, &d8);
            Read(wrapper + 0xD9, &d9);
        }
        BPVR_LOG("scope render (Vulkan): O3 %p is a window output on our hidden window %p: size %.0fx%.0f (asked %dx%d), HWND field %08X; its "
                 "swapchain wrapper %p: swapchain %p, image index %u, +0xD4 %u, +0xD8 %u, +0xD9 %u; acquires so far %lld",
                 reinterpret_cast<void*>(o), static_cast<void*>(window), sz[0], sz[1], n, n, hwndField, reinterpret_cast<void*>(wrapper),
                 reinterpret_cast<void*>(swapchain), idx, d4, d8, d9, vkscope::Acquires());
        // (2026-12-30, first live run: the game crashed in its own vkQueueSubmit on the frame O3 was made -- a window output that joins the
        // frame it was made in has no acquired image. Kept out of the graph -- the HWND field 0: Vulkan slot 8 vk+2D2530 lists window
        // outputs only -- until the engine acquires one of our window's images after this frame; O3RevealLocked.)
        g_o3Hwnd32 = hwndField;
        g_o3AcqAtCreate = vkscope::Acquires();
        g_o3HiddenSince = GetTickCount64();
        g_o3Hidden = false; // (the third design: made at the frame's end, in the frame from the next one on -- no hiding)
        if (g_o3Hidden)
            Write<uint32_t>(o + 0x9A0, 0);
    }
    g_o3Size = n;
    g_o3BuiltFor = o;
    g_o3BuiltSize = n;
    g_o3State = O3State::Parked;
    ForgetO3Image();
    MirrorAaO3(mainOutput);
    BPVR_LOG("scope render: our scope output O3 %p made (CreateOutput GRB.exe+60C200: mgr %p, off-screen, %dx%d, format object %p = DXGI %u); off-screen "
             "outputs %u -> %u (O2 %p); its scene %p mode %d -> 4, near override %.2f m, own LOD at once; creation %d this level, %d this session",
             reinterpret_cast<void*>(o), reinterpret_cast<void*>(mgr), n, n, reinterpret_cast<void*>(format), dxgi, offBefore, offAfter,
             reinterpret_cast<void*>(g_o2), reinterpret_cast<void*>(scene), sceneMode, kScopeNear, g_o3Creations, g_o3CreationsSession);
    return true;
}

// Under g_stateMutex: Live -> Parked (count 0 first -- the view gather takes every off-screen output's views -- then size 0; ParkO2's
// steps). Only an O3 that passes O3Valid is touched; a gone one is forgotten (Failed keeps its pointer).
void ParkO3(const char* why)
{
    // (VULKAN HOST: a window output can't leave the frame -- O3 stays Live, its view idling; above)
    if (O3Windowed() && g_o3 && g_o3State == O3State::Live && O3Valid() && O3OnlyView(g_view3))
    {
        O3IdleLocked();
        g_srAiming = false;
        ForgetO3Image();
        scoperender::NoteLive(0, 0, 0, 0);
        static int lines = 0;
        if (lines++ < 100)
            BPVR_LOG("scope render (Vulkan): O3 %p idle (%s) -- a window output stays in the frame", reinterpret_cast<void*>(g_o3), why);
        return;
    }
    if (g_o3)
    {
        if (O3Valid())
        {
            EmptyO3Views(); // (VULKAN HOST: our view kept, skipped -- above)
            const bool sized = O3Windowed() || GuardedSetOutputSize(g_o3, 0.0f, 0.0f); // (a window output: its window's size kept)
            if (sized && !O3Windowed())
                g_o3Size = 0;
            if (g_o3State != O3State::Failed)
                g_o3State = O3State::Parked;
            static int lines = 0;
            if (lines++ < 100)
                BPVR_LOG("scope render: O3 %p parked (%s): 0 views, size 0x0%s", reinterpret_cast<void*>(g_o3), why, sized ? "" : " -- SetOutputSize FAULTED");
        }
        else if (g_o3State != O3State::Failed)
        {
            BPVR_LOG("scope render: O3 %p is gone (%s): forgotten", reinterpret_cast<void*>(g_o3), why);
            g_o3 = 0;
            g_o3State = O3State::None;
            g_o3Size = 0;
            g_view3 = 0; // (it may have gone with O3: never written or passed to the engine again)
            g_view3InitDoneFor = 0;
        }
    }
    g_srAiming = false;
    ForgetO3Image();
    scoperender::NoteLive(0, 0, 0, 0);
}

// Under g_stateMutex, EnsureO3Live: the main view's camera re-applied after O3's AddView (spec 0.3, as O2). (2026-12-24, review: this
// runs mid-frame -- UpdateEyesLocked has already written the eye's near plane, NearClip, into +0x30 and run UpdateMatrices; SetCamera
// GRB.exe+61FE80 takes near / far from the camera entity, so that frame rendered with the game's near plane -- the eyepiece, hat brim and
// glasses near-clipped for a frame at each un-park -- and the matrices the TAA / AER records were taken from were rebuilt after them.)
// The frame's near / far are put back and the main view's UpdateMatrices run again (the same inputs: the same matrices). Existing calls.
bool ReapplyMainCamera(uintptr_t main)
{
    float nearFar[2] = {};
    const bool haveNearFar = ReadBytes(main + kViewNearFarFov, nearFar, sizeof(nearFar));
    const bool ok = GuardedSetCamera(main, main + kViewHandle);
    float now[2] = {};
    if (haveNearFar && ReadBytes(main + kViewNearFarFov, now, sizeof(now)) && memcmp(now, nearFar, sizeof(now)) != 0)
    {
        WriteBytes(main + kViewNearFarFov, nearFar, sizeof(nearFar));
        if (!GuardedUpdateMatrices1(main))
            BPVR_ERROR("scope render: UpdateMatrices on the main view after its camera was re-applied faulted");
    }
    return ok;
}

// Under g_stateMutex, the frame callback (the Vulkan host: the frame's end, OnFrameEndVk): O3 live with view3 in it (made, or found parked
// and sized; view3 made once). False = not now (tried again next frame) or Failed.
bool EnsureO3LiveNow(int n, uintptr_t main, uintptr_t mainOutput)
{
    if (g_o3State == O3State::Failed)
        return false;
    if (g_o3State == O3State::Live)
        return true;
    if (g_o3State == O3State::Parked)
    {
        const bool valid = O3Valid();
        const char* notOurs = valid ? NotOurIdleO3() : nullptr;
        if (!valid || notOurs)
        {
            BPVR_LOG("scope render: O3 %p is gone (%s): made again", reinterpret_cast<void*>(g_o3), notOurs ? notOurs : "not valid");
            g_o3 = 0;
            g_o3State = O3State::None;
            g_o3Size = 0;
            ForgetO3Image();
            // (2026-12-24, review: view3 was kept here -- WriteBytes into it, then AddView on the new O3 with SceneRendererFirstInit
            // skipped. It may have gone with O3: forgotten without a touch, as ParkO3's gone branch.)
            g_view3 = 0;
            g_view3InitDoneFor = 0;
        }
    }
    // (2026-12-24, review) Another main view than the one view3 was made under -- a level load while stereo was torn down, so the
    // main-view-change path in FrameUpdate never ran: view3 forgotten without a touch and the per-level counts started again, as there.
    if (main != g_srLevelMain)
    {
        if (g_view3)
            BPVR_LOG("scope render: the main view changed (%p -> %p) since our scope view %p was made: forgotten", reinterpret_cast<void*>(g_srLevelMain),
                     reinterpret_cast<void*>(main), reinterpret_cast<void*>(g_view3));
        g_srLevelMain = main;
        g_view3 = 0;
        g_view3InitDoneFor = 0;
        g_o3Creations = 0;
        g_view3Creations = 0;
    }
    if (g_o3State == O3State::None && !CreateO3(n, mainOutput))
        return false;
    if (g_view3 == 0)
    {
        if (g_view3Creations >= 4)
            return FailScopeRender("our scope view was made 4 times this level");
        if (g_view3CreationsSession >= kSrSessionCap)
            return FailScopeRender("our scope view was made 64 times this session");
        ++g_view3Creations;
        ++g_view3CreationsSession;
        if (!GuardedCreateView(&g_view3))
        {
            g_view3 = 0;
            return FailScopeRender("creating our scope view faulted");
        }
        g_view3InitDoneFor = 0;
    }
    float sz[2] = {};
    ReadBytes(g_o3 + kOutputSize, sz, sizeof(sz));
    if (!O3Windowed() && (std::fabs(sz[0] - static_cast<float>(n)) >= 0.5f || std::fabs(sz[1] - static_cast<float>(n)) >= 0.5f))
        if (!GuardedSetOutputSize(g_o3, static_cast<float>(n), static_cast<float>(n)))
            return FailScopeRender("SetOutputSize on our scope output faulted");
    g_o3Size = n;
    O3SceneWrites(g_o3);
    // view3: the main view's parameters and pose to start from (written over before it first renders), the whole of O3, not primary,
    // skipped until aiming.
    unsigned char params[0x18], pose[0xA0];
    ReadBytes(main + kViewNearFarFov, params, sizeof(params));
    ReadBytes(main + kViewPose, pose, sizeof(pose));
    WriteBytes(g_view3 + kViewNearFarFov, params, sizeof(params));
    WriteBytes(g_view3 + kViewPose, pose, sizeof(pose));
    Write<uintptr_t>(g_view3 + kViewFollow, 0);
    Write(g_view3 + kViewMode, 4);
    SetRect(g_view3, 0.0f, 1.0f, 1.0f);
    Write<unsigned char>(g_view3 + kViewPrimary, 0);
    Write<unsigned char>(g_view3 + kViewSkip, 1);
    Write(g_view3 + kViewMinAspect, 0.0f);
    if (O3Windowed() && O3OnlyView(g_view3))
    {
        // (VULKAN HOST: parked with our view kept -- EmptyO3Views -- so it is still O3's: live again without another AddView)
        g_o3State = O3State::Live;
        g_srAiming = false;
        MirrorAaO3(mainOutput);
        LogO3SceneVsMain(mainOutput); // (X0, SCOPE VIEW PASS SWITCHES 2026-12-30: once per O3)
        static int relines = 0;
        if (relines++ < 100)
            BPVR_LOG("scope render (Vulkan): our scope view %p live again on O3 %p (still its view: no AddView)", reinterpret_cast<void*>(g_view3),
                     reinterpret_cast<void*>(g_o3));
        return true;
    }
    if (!GuardedAddView(g_o3, g_view3, main + kViewHandle))
    {
        Write<unsigned short>(g_o3 + kOutputCount, 0);
        if (!O3Windowed() && GuardedSetOutputSize(g_o3, 0.0f, 0.0f))
            g_o3Size = 0;
        if (!ReapplyMainCamera(main))
            BPVR_ERROR("scope render: re-applying the main view's camera after the failed AddView faulted too");
        g_o3State = O3State::Parked;
        return FailScopeRender("AddView of our scope view on O3 faulted");
    }
    // (spec 0.3, as O2) AddView's SetCamera handed the camera component O3's post-FX block: the main view's own back.
    const bool camReapplied = ReapplyMainCamera(main); // (2026-12-24: the frame's near / far kept)
    const bool initBefore = g_view3InitDoneFor == g_view3;
    bool firstInit = false;
    if (!initBefore)
    {
        firstInit = GuardedSceneRendererFirstInit(g_view3);
        g_view3InitDoneFor = g_view3;
    }
    g_o3State = O3State::Live;
    g_srAiming = false;
    MirrorAaO3(mainOutput);
    LogO3SceneVsMain(mainOutput); // (X0, SCOPE VIEW PASS SWITCHES 2026-12-30: O3's scene against the main output's, once per O3)
    if (O3Windowed())
    {
        g_o3Idle = false;
        O3IdleLocked(); // (VULKAN HOST: rendering from the next frame on, never skipped -- idle until aiming)
    }
    static int lines = 0;
    if (lines++ < 100)
        BPVR_LOG("scope render: our scope view %p live on O3 %p (%dx%d, primary 0, the main view's camera, %s); AddView ok, main "
                 "camera re-applied %s, first-time setup %s",
                 reinterpret_cast<void*>(g_view3), reinterpret_cast<void*>(g_o3), n, n, O3Windowed() ? "idle until aiming" : "skipped until aiming",
                 camReapplied ? "ok" : "FAULTED", initBefore ? "done before" : firstInit ? "run" : "FAULTED");
    return true;
}

// SCOPE RENDER IN THE VULKAN HOST -- MADE BETWEEN FRAMES (2026-12-30, the third design): every swapchain wrapper the device knows is
// submitted + presented each frame (vk+2CC730), so a window output made mid-frame -- the frame callback -- reaches that step the same
// frame without its set-up (both crashes). The frame callback only asks (EnsureO3Live below); the present detour of the game's window
// (vkhost.cpp, after the real present) makes O3 + our view + AddView (EnsureO3LiveNow) -- the next frame is its first.
bool g_o3CreateWanted = false;
int g_o3CreateN = 0;
uintptr_t g_o3CreateMain = 0, g_o3CreateOutput = 0;

bool EnsureO3Live(int n, uintptr_t main, uintptr_t mainOutput)
{
    if (!O3Windowed())
        return EnsureO3LiveNow(n, main, mainOutput);
    if (g_o3State == O3State::Live)
        return true;
    if (g_o3State == O3State::Failed)
        return false;
    if (!g_o3CreateWanted)
    {
        static int lines = 0;
        if (lines++ < 20)
            BPVR_LOG("scope render (Vulkan): our scope output asked for -- made at this frame's end, after the present");
    }
    g_o3CreateWanted = true;
    g_o3CreateN = n;
    g_o3CreateMain = main;
    g_o3CreateOutput = mainOutput;
    return false;
}

// Under g_stateMutex, every frame while Live: O3's final colour texture (FindSecondImage's look -- E = [O3+0x8B8], then [E+0x08] and
// [E+0x38], an ID3D11Texture2D by its vtable at O3's size and a colour format), the same path re-read each frame; handed to
// scoperender.cpp. Data reads; GetDesc under SEH.
void FindO3Image()
{
    const uintptr_t vt = vr::Texture2DVtable();
    uintptr_t e = 0;
    Read(g_o3 + HostLayout().offscreenSet + 0x20, &e);
    auto baseOf = [&](int which) -> uintptr_t {
        if (which == 0)
            return e;
        uintptr_t b = 0;
        Read(e + (which == 1 ? 0x08 : 0x38), &b);
        return b;
    };
    auto acceptable = [&](uintptr_t p, D3D11_TEXTURE2D_DESC* d) {
        uintptr_t pvt = 0;
        return p >= 0x10000 && Read(p, &pvt) && pvt == vt && GuardedTexDesc(p, d) && static_cast<int>(d->Width) == g_o3Size &&
               static_cast<int>(d->Height) == g_o3Size && !NotColourFormat(static_cast<unsigned>(d->Format));
    };
    auto accept = [&](int which, uintptr_t off, uintptr_t p, const D3D11_TEXTURE2D_DESC& d) {
        g_o3ImgBase = which;
        g_o3ImgOff = off;
        g_o3ImgSize = g_o3Size;
        if (p == g_o3ImgPtr)
            return;
        g_o3ImgPtr = p;
        static const char* const kPath[3] = {"[O3+0x8B8]+0x%X", "[[O3+0x8B8]+0x08]+0x%X", "[[O3+0x8B8]+0x38]+0x%X"};
        char path[48];
        snprintf(path, sizeof(path), kPath[which], static_cast<unsigned>(off));
        static int lines = 0;
        if (lines++ < 40)
            BPVR_LOG("scope render: O3's image is %s = %p (%ux%u DXGI %u, bind 0x%X)", path, reinterpret_cast<void*>(p), d.Width, d.Height,
                     static_cast<unsigned>(d.Format), d.BindFlags);
        scoperender::SetImage(reinterpret_cast<ID3D11Texture2D*>(p));
    };
    if (!e || !vt || !g_o3Size)
        return;
    if (g_o3ImgBase >= 0)
    {
        const uintptr_t b = baseOf(g_o3ImgBase);
        uintptr_t p = 0;
        if (b && Read(b + g_o3ImgOff, &p))
        {
            if (p == g_o3ImgPtr && g_o3ImgSize == g_o3Size)
                return;
            D3D11_TEXTURE2D_DESC d{};
            if (acceptable(p, &d))
            {
                accept(g_o3ImgBase, g_o3ImgOff, p, d);
                return;
            }
        }
    }
    static const uintptr_t kSpan[3] = {0x100, 0x100, 0x80};
    for (int which = 0; which < 3; ++which)
    {
        const uintptr_t b = baseOf(which);
        uintptr_t q[32] = {};
        if (b < 0x10000 || !ReadBytes(b, q, kSpan[which]))
            continue;
        for (uintptr_t i = 0; i < kSpan[which] / 8; ++i)
        {
            D3D11_TEXTURE2D_DESC d{};
            if (acceptable(q[i], &d))
            {
                accept(which, i * 8, q[i], d);
                return;
            }
        }
    }
    if (g_o3ImgPtr)
        ForgetO3Image(); // (the image found before is no longer there: let go -- never a stale picture)
    static unsigned long long nextLog = 0;
    static int lines = 0;
    const unsigned long long now = GetTickCount64();
    if (now >= nextLog && lines < 60)
    {
        nextLog = now + 5000;
        ++lines;
        BPVR_LOG("scope render: O3's target set has no %dx%d colour texture yet (entry %p) -- the window keeps the eye's pixels", g_o3Size, g_o3Size,
                 reinterpret_cast<void*>(e));
    }
}

// Under g_stateMutex, every frame update (FrameUpdate, after O2Frame): O3 re-checked as O2Frame does -- gone (a level load freed it) or
// another output at its address: forgotten with view3 (made again at the next magnified optic, at most 4 a level); a kept Failed one too.
void O3FrameLocked()
{
    if (!g_o3)
        return;
    if (g_o3State == O3State::Failed)
    {
        const char* why = !InO3List(g_o3) ? "no longer in the output manager's list" : NotOurIdleO3();
        if (why)
        {
            BPVR_LOG("scope render: the kept O3 %p is not ours any more (%s): forgotten (scope render stays off this session)", reinterpret_cast<void*>(g_o3), why);
            g_o3 = 0;
        }
        return;
    }
    const bool valid = O3Valid();
    const char* notOurs = valid && g_o3State == O3State::Parked ? NotOurIdleO3() : nullptr;
    if (valid && !notOurs)
        return;
    const bool live = g_o3State == O3State::Live;
    BPVR_LOG("scope render: O3 %p is gone (%s)%s: forgotten", reinterpret_cast<void*>(g_o3), notOurs ? notOurs : "no longer listed / its vtable changed",
             live ? " while live" : "");
    g_o3 = 0;
    g_o3State = O3State::None;
    g_o3Size = 0;
    g_srAiming = false;
    ForgetO3Image();
    scoperender::NoteLive(0, 0, 0, 0);
    // (it may have gone with O3: never written or passed to the engine again -- 2026-12-24, review: whatever O3's state was; a parked
    // O3 freed by a level load kept view3 here, and the next aim wrote into it and passed it to AddView)
    g_view3 = 0;
    g_view3InitDoneFor = 0;
}

// ---- SCOPE RENDER IN THE TOP BAND (Vulkan host, 2026-12-30; user: "Since we strip out the top and bottom rows should we just use the left
// side?" / "can we make the resolution of the scope picture a fixed portion that scales with game resolution?") ----
// GRB_vulkan.exe presents one window a frame and never renders an off-screen output, so our scope view goes on the MAIN output itself, in
// a square at its top-left: rows 0..n of the frame, which no eye shows (the worker crops each eye from v = (1 - up / halfV) / 2; Quest 3:
// the top 16%). n = the band's rows less 4 guard rows -- it follows the render resolution and the headset. The view is the last on the
// main output (count + 1, removed by count - 1 as view2 is), mode 4 with the scene in mode 4 (the UpdateMatrices helper forces a view's
// mode to the scene's; the main view keeps its whole rectangle in mode 4 -- the same pixels), not primary, skipped unless this frame
// update's scope step renders it. At the game's present (vkhost.cpp HandOver) the square is copied out of the frame before anything else
// touches the image, then into the shared scope texture. Gaps: the scope view's AO / sun tiles take the eye's frustum copies (vkao keys
// by the eye); the game's HUD may draw into the band.
uintptr_t g_bandOutput = 0;      // the main output our view is on (0: none)
int g_bandRows = 0;              // this frame's square side, pixels (UpdateEyesLocked; 0: none)
int g_bandX = 0, g_bandY = 0;    // its top-left pixel (the top band: 0, 0; the lens-hidden corner: that corner's)
float g_bandOutW = 0.0f, g_bandOutH = 0.0f;
int g_bandN = 0;                 // the square our view's rectangle has
int g_bandSavedMainMode = -1, g_bandSavedSceneMode = -1; // the modes before ours (-1: not changed)
uintptr_t g_bandScene = 0;

// (2026-12-30, live: ours FIRST made the main view draw only part of the world -- the engine culls once, from the first view, and the
// others reuse it. Ours is LAST again; the present copy's stretched scope picture is replaced by the main view's own finished image at the
// game's present -- vkhost.cpp HandOver, the main view's HUD-pass image as submitted this frame, vkcore.cpp.)
bool BandListedLast(uintptr_t output)
{
    unsigned short cnt = 0;
    uintptr_t list = 0, last = 0;
    return g_view3 && output && Read(output + kOutputCount, &cnt) && cnt >= 2 && Read(output + kOutputViews, &list) && list &&
           Read(list + 8u * (cnt - 1u), &last) && last == g_view3;
}

// Under g_stateMutex: our view off the main output (count - 1) and the modes back. A view no longer listed last is forgotten untouched.
void BandRemoveLocked(const char* why)
{
    if (!g_bandOutput)
        return;
    vkscope::SetMainFix(false);
    const bool listed = BandListedLast(g_bandOutput);
    if (listed)
    {
        unsigned short cnt = 0;
        Read(g_bandOutput + kOutputCount, &cnt);
        Write<unsigned short>(g_bandOutput + kOutputCount, static_cast<unsigned short>(cnt - 1));
    }
    else
    {
        g_view3 = 0; // (not ours any more: never written or passed to the engine again)
        g_view3InitDoneFor = 0;
    }
    if (g_bandScene && g_bandSavedSceneMode >= 0)
        Write(g_bandScene + 0x1B4, g_bandSavedSceneMode);
    if (g_main && g_bandSavedMainMode >= 0)
        Write(g_main + kViewMode, g_bandSavedMainMode);
    g_bandSavedSceneMode = g_bandSavedMainMode = -1;
    static int lines = 0;
    if (lines++ < 100)
        BPVR_LOG("scope render (Vulkan, top band): our scope view %p %s the main output %p (%s); the modes back", reinterpret_cast<void*>(g_view3),
                 listed ? "taken off" : "no longer last on -- forgotten, untouched --", reinterpret_cast<void*>(g_bandOutput), why);
    g_bandOutput = 0;
    g_bandScene = 0;
    g_bandN = 0;
    g_srAiming = false;
    scoperender::NoteLive(0, 0, 0, 0);
    vkscope::NoteFrame(vkscope::Meta{});
}

// Under g_stateMutex, the frame callback: our view's rectangle = the top-left n x n pixels of the output.
void BandRectLocked(int n)
{
    if (!g_view3 || g_bandOutW < 1.0f || g_bandOutH < 1.0f)
        return;
    const float rect[4] = {static_cast<float>(g_bandX) / g_bandOutW, static_cast<float>(g_bandY) / g_bandOutH, static_cast<float>(n) / g_bandOutW,
                           static_cast<float>(n) / g_bandOutH};
    WriteBytes(g_view3 + kViewRect, rect, sizeof(rect));
    g_bandN = n;
}

// Under g_stateMutex, the frame callback: our view last on the main output (added once; kept while aiming). False = not now / Failed.
bool BandEnsureLocked(int n, uintptr_t main, uintptr_t output)
{
    if (g_o3State == O3State::Failed)
        return false;
    static int placedX = -1, placedY = -1;
    if (g_bandOutput == output && BandListedLast(output))
    {
        if (n != g_bandN || placedX != g_bandX || placedY != g_bandY)
        {
            BandRectLocked(n);
            placedX = g_bandX;
            placedY = g_bandY;
        }
        return true;
    }
    placedX = g_bandX;
    placedY = g_bandY;
    if (g_bandOutput)
        BandRemoveLocked(g_bandOutput != output ? "the main output changed" : "not last on it any more");
    if (main != g_srLevelMain)
    {
        if (g_view3)
            BPVR_LOG("scope render: the main view changed (%p -> %p) since our scope view %p was made: forgotten", reinterpret_cast<void*>(g_srLevelMain),
                     reinterpret_cast<void*>(main), reinterpret_cast<void*>(g_view3));
        g_srLevelMain = main;
        g_view3 = 0;
        g_view3InitDoneFor = 0;
        g_view3Creations = 0;
    }
    uintptr_t scene = 0, views = 0;
    unsigned short count = 0;
    unsigned capacity = 0;
    if (!Read(output + kOutputScene, &scene) || !scene || !Read(output + kOutputViews, &views) || !views || !Read(output + kOutputCount, &count) ||
        !Read(output + kOutputCapacity, &capacity))
        return false;
    capacity &= 0x3FFF;
    if (count != 1 || capacity < 2)
    {
        static unsigned long long nextLog = 0;
        const unsigned long long now = GetTickCount64();
        if (now >= nextLog)
        {
            nextLog = now + 5000;
            BPVR_LOG("scope render (Vulkan, top band): waits -- the main output has %u views, capacity %u (needs the game's one and room for ours)", count,
                     capacity);
        }
        return false;
    }
    if (g_view3 == 0)
    {
        if (g_view3Creations >= 4)
            return FailScopeRender("our scope view was made 4 times this level");
        if (g_view3CreationsSession >= kSrSessionCap)
            return FailScopeRender("our scope view was made 64 times this session");
        ++g_view3Creations;
        ++g_view3CreationsSession;
        if (!GuardedCreateView(&g_view3))
        {
            g_view3 = 0;
            return FailScopeRender("creating our scope view faulted");
        }
        g_view3InitDoneFor = 0;
    }
    // The modes: 4 on the scene (and so on every view of it) and the main view, which keeps its whole rectangle.
    int vm = 0, sm = 0;
    Read(main + kViewMode, &vm);
    Read(scene + 0x1B4, &sm);
    float mainRect[4] = {};
    ReadBytes(main + kViewRect, mainRect, sizeof(mainRect));
    g_bandSavedMainMode = vm != 4 ? vm : -1;
    g_bandSavedSceneMode = sm != 4 ? sm : -1;
    g_bandScene = scene;
    if (vm != 4)
    {
        // (mode 0 filled the output whatever the rectangle held: in mode 4 it is the whole output explicitly -- the same pixels)
        SetRect(main, 0.0f, 1.0f, 1.0f);
        Write(main + kViewMode, 4);
    }
    if (sm != 4)
        Write(scene + 0x1B4, 4);
    unsigned char params[0x18], pose[0xA0];
    ReadBytes(main + kViewNearFarFov, params, sizeof(params));
    ReadBytes(main + kViewPose, pose, sizeof(pose));
    WriteBytes(g_view3 + kViewNearFarFov, params, sizeof(params));
    WriteBytes(g_view3 + kViewPose, pose, sizeof(pose));
    Write<uintptr_t>(g_view3 + kViewFollow, 0);
    Write(g_view3 + kViewMode, 4);
    BandRectLocked(n);
    Write<unsigned char>(g_view3 + kViewPrimary, 0);
    Write<unsigned char>(g_view3 + kViewSkip, 1);
    Write(g_view3 + kViewMinAspect, 0.0f);
    // (the pointer into the free slot first, as view2's: the renderer never sees an empty entry once the count grows)
    Write(views + 8u * count, g_view3);
    if (!GuardedAddView(output, g_view3, main + kViewHandle))
    {
        Write<unsigned short>(output + kOutputCount, count);
        if (g_bandSavedSceneMode >= 0)
            Write(scene + 0x1B4, g_bandSavedSceneMode);
        if (g_bandSavedMainMode >= 0)
            Write(main + kViewMode, g_bandSavedMainMode);
        g_bandSavedSceneMode = g_bandSavedMainMode = -1;
        ReapplyMainCamera(main);
        return FailScopeRender("AddView of our scope view on the main output faulted");
    }
    g_bandOutput = output;
    vkscope::SetMainFix(true); // (the main view's picture back over the window at the present: ours is last)
    const bool camReapplied = ReapplyMainCamera(main);
    const bool initBefore = g_view3InitDoneFor == g_view3;
    bool firstInit = false;
    if (!initBefore)
    {
        firstInit = GuardedSceneRendererFirstInit(g_view3);
        g_view3InitDoneFor = g_view3;
    }
    unsigned short after = 0;
    Read(output + kOutputCount, &after);
    const bool last = BandListedLast(output);
    static int lines = 0;
    if (lines++ < 100)
        BPVR_LOG("scope render (Vulkan, top band): our scope view %p on the main output %p -- %u -> %u views (ours last: %s), rectangle %dx%d at the "
                 "top-left of %.0fx%.0f; modes main %d -> 4, scene %d -> 4, main rectangle %.3f %.3f %.3f %.3f; main camera re-applied %s, first-time "
                 "setup %s",
                 reinterpret_cast<void*>(g_view3), reinterpret_cast<void*>(output), count, after, last ? "yes" : "NO", n, n, g_bandOutW, g_bandOutH, vm, sm,
                 mainRect[0], mainRect[1], mainRect[2], mainRect[3], camReapplied ? "ok" : "FAULTED", initBefore ? "done before" : firstInit ? "run" : "FAULTED");
    if (!last)
    {
        BandRemoveLocked("not last after AddView");
        return FailScopeRender("our scope view wasn't the last on the main output after AddView");
    }
    return true;
}

// Under g_stateMutex, every frame update before the scope step (FrameUpdate): our view skipped unless this frame update's scope step
// renders it (a flat menu, a frame without the step); gone with its output -> forgotten.
void BandFrameLocked()
{
    vkscope::SetCornerTest(0, 0, 0); // (the corner test square: off unless this frame update's stereo step sets it)
    vkscope::NextCaptureFrame();     // (SCOPE CAPTURE: one capture a frame, only when the scope step renders our view)
    vkscope::SetRecycleWanted(settings::VulkanHost() && g_o3State == O3State::Live); // (MEMORY RECYCLING, vkcore.cpp: while the scope output is live)
    vkscope::SetCaptureSize(0);
    if (!g_bandOutput)
        return;
    if (g_bandOutput != g_output || !BandListedLast(g_bandOutput))
    {
        BandRemoveLocked(g_bandOutput != g_output ? "the main output changed" : "not last on it any more");
        return;
    }
    // (stereo torn down -- a menu, a load: the set-ups need the main output's one view and the game's own modes; before they run)
    if (!g_setup)
    {
        BandRemoveLocked("stereo is not set up");
        return;
    }
    Write<unsigned char>(g_view3 + kViewSkip, 1);
}

// Under g_stateMutex: a live view3 skipped (+0x92) this frame and the aim episode ended -- nothing renders through O3 until the next
// frame that reaches ScopeRenderFrameLocked.
void SkipScopeViewLocked()
{
    if (BandMode())
    {
        if (g_bandOutput && g_view3)
            Write<unsigned char>(g_view3 + kViewSkip, 1);
        vkscope::NoteFrame(vkscope::Meta{});
        g_srAiming = false;
        return;
    }
    if (g_o3State == O3State::Live && g_view3 && O3Windowed())
        O3IdleLocked(); // (VULKAN HOST: never skipped -- idle; above)
    else if (g_o3State == O3State::Live && g_view3)
        Write<unsigned char>(g_view3 + kViewSkip, 1);
    vkscope::NoteFrame(vkscope::Meta{}); // (VULKAN HOST: nothing rendered for our window's present to copy)
    g_srAiming = false;
}

// (2026-12-24, review: "UpdateEyesLocked has early returns before ScopeRenderFrameLocked" -- no head pose, ReadViewPose failing, the O2
// resize-fault teardown, the UpdateMatrices fault. A view3 left un-skipped by the frame before kept rendering at its old pose, its image
// thrown away, at the full per-view cost.) UpdateEyesLocked's guard: true once ScopeRenderFrameLocked ran this frame update; on any other
// way out the guard skips view3 (SkipScopeViewLocked).
bool g_srRanThisFrame = false;
struct ScopeSkipUnlessRan
{
    ScopeSkipUnlessRan() { g_srRanThisFrame = false; }
    ~ScopeSkipUnlessRan()
    {
        if (!g_srRanThisFrame)
        {
            if (g_o3State == O3State::Live && g_view3)
            {
                static int lines = 0;
                if (lines++ < 20)
                    BPVR_LOG("scope render: the frame update returned before the scope step (no head pose / a fault): our scope view skipped");
            }
            SkipScopeViewLocked();
        }
    }
    ScopeSkipUnlessRan(const ScopeSkipUnlessRan&) = delete;
    ScopeSkipUnlessRan& operator=(const ScopeSkipUnlessRan&) = delete;
};

// Under g_stateMutex, UpdateEyesLocked right after game::ScopeForStamp (both eyes' cameras are in the stamp): this frame's scope render --
// O3 made / un-parked / parked, view3 placed and rendered or skipped -- and the stamp's sr* fields (vr_runtime.h ScopeStamp).
void ScopeRenderFrameLocked(vr::FrameStamp& stamp)
{
    g_srRanThisFrame = true;
    vr::ScopeStamp& s = stamp.scope;
    s.srLive = s.srRendered = false;
    vkscope::NoteFrame(vkscope::Meta{}); // (VULKAN HOST: not rendered this frame unless the end below says so -- our window's present reads it)
    O3RevealLocked();                    // (VULKAN HOST: O3 into the graph once the engine has acquired for it)
    const unsigned long long now = GetTickCount64();
    // (2026-12-24, live) O3's own size while we have it -- its targets can't change size; the setting's for the next O3.
    const bool haveBuilt = g_o3 && g_o3BuiltFor == g_o3 && g_o3BuiltSize > 0;
    // (VULKAN HOST: the unshown top band's square -- SCOPE RENDER IN THE TOP BAND above)
    const int n = BandMode() ? g_bandRows : haveBuilt ? g_o3BuiltSize : settings::ScopeRenderPixels();
    settings::gScopeRenderBuiltPx = haveBuilt ? g_o3BuiltSize : 0;
    auto skipIfLive = [&]() { SkipScopeViewLocked(); };
    // VULKAN HOST (feature/vulkan 2026-12-30; module_gating.md 2.4, settings.h VulkanHost): masked there, never written -- O3 and view3
    // are engine-level and would render every second frame while a magnified optic is up, but only the Direct3D 11 Present passes ever
    // show the image (scoperender.cpp adopts it, scopeview.cpp draws the window): pure GPU cost, and it would skew the DX11 / Vulkan
    // frame-time comparison. Never made there.
    // (2026-12-30, the feature port's phase 1: "Scope render: run its view in Vulkan (test)" lifts the mask, so a census can see O3)
    const bool vulkanMasked = settings::VulkanHost() && !settings::kVkScopeEngineTest;
    // (2026-12-30, user: "the (test) setting isn't working" -- their Scope render was off, and its rows are hidden in the Vulkan build:
    // there the test toggle alone turns the engine side on)
    const bool wanted = settings::VulkanHost() ? settings::kVkScopeEngineTest : settings::kScopeRender;
    if (!wanted || vulkanMasked)
    {
        BandRemoveLocked("the setting is off");
        if (g_o3State == O3State::Live)
            ParkO3(vulkanMasked ? "not in the Vulkan build" : "the setting is off");
        if (g_o3State != O3State::Failed)
            snprintf(settings::gScopeRenderNote, sizeof(settings::gScopeRenderNote), "%s", vulkanMasked ? "off: not in the Vulkan build" : "off");
        return;
    }
    if (g_o3State == O3State::Failed)
        return; // (its note says why)
    if (!settings::FirstPersonFeatures() || s.type != 2)
    {
        if (!g_srNoOpticSince)
            g_srNoOpticSince = now;
        if (g_bandOutput)
        {
            if (!settings::FirstPersonFeatures() || now - g_srNoOpticSince >= 1000)
                BandRemoveLocked(settings::FirstPersonFeatures() ? "no magnified optic in the hands" : "third person");
            else
                skipIfLive();
        }
        if (g_o3State == O3State::Live)
        {
            if (!settings::FirstPersonFeatures() || now - g_srNoOpticSince >= 1000) // (a 1 s hold: a flicker of the optic never re-adds the view)
                ParkO3(settings::FirstPersonFeatures() ? "no magnified optic in the hands" : "third person");
            else
                skipIfLive();
        }
        snprintf(settings::gScopeRenderNote, sizeof(settings::gScopeRenderNote), "waits for a magnified optic (first person)");
        return;
    }
    g_srNoOpticSince = 0;
    // (no engine call from the Present fallback: the frame callback only)
    if (!t_inFrameCallback || !g_main || !g_output)
    {
        skipIfLive();
        return;
    }
    // The eye nearest the optic: its up for the sight camera's, its distance for the window's angular size.
    int e = -1;
    double best = 1e30;
    for (int i = 0; i < 2; ++i)
        if (stamp.camValid[i])
        {
            double d2 = 0.0;
            for (int k = 0; k < 3; ++k)
                d2 += (stamp.camPos[i][k] - s.lens[k]) * (stamp.camPos[i][k] - s.lens[k]);
            g_srEyeDist[i] = std::sqrt(d2);
            g_srEyeDistAt[i] = now;
            if (d2 < best)
            {
                best = d2;
                e = i;
            }
        }
    if (e < 0)
    {
        skipIfLive();
        return;
    }
    // The field's eye distance: the nearer of both eyes' distances seen in the last 250 ms (this frame's eye included).
    double fieldDist = std::sqrt(best);
    for (int i = 0; i < 2; ++i)
        if (g_srEyeDistAt[i] && now - g_srEyeDistAt[i] <= 250 && g_srEyeDist[i] < fieldDist)
            fieldDist = g_srEyeDist[i];
    // The sight camera: at the objective (the window + the scope tube along the barrel), toward the zero point, the eye's up.
    double pos[3], fwd[3];
    double len = 0.0;
    for (int k = 0; k < 3; ++k)
    {
        pos[k] = s.lens[k] + static_cast<double>(s.lensFwd[k]) * s.tube;
        fwd[k] = s.zero[k] - pos[k];
        len += fwd[k] * fwd[k];
    }
    len = std::sqrt(len);
    if (!(len > 1.0))
    {
        skipIfLive();
        return;
    }
    for (double& f : fwd)
        f /= len;
    const float* eyeUp = stamp.camAxes[e] + 6;
    double right[3] = {fwd[1] * eyeUp[2] - fwd[2] * eyeUp[1], fwd[2] * eyeUp[0] - fwd[0] * eyeUp[2], fwd[0] * eyeUp[1] - fwd[1] * eyeUp[0]};
    const double rl = std::sqrt(right[0] * right[0] + right[1] * right[1] + right[2] * right[2]);
    for (int k = 0; k < 3; ++k)
        right[k] = rl > 1e-3 ? right[k] / rl : s.lensRight[k];
    const double up[3] = {right[1] * fwd[2] - right[2] * fwd[1], right[2] * fwd[0] - right[0] * fwd[2], right[0] * fwd[1] - right[1] * fwd[0]};
    // Aiming: ADS from alignment, the game's ADS, or the eye on the scope's axis behind the eyepiece (35 cm at most); held 0.5 s.
    double rel[3], along = 0.0;
    for (int k = 0; k < 3; ++k)
    {
        rel[k] = stamp.camPos[e][k] - s.lens[k];
        along += rel[k] * s.lensFwd[k];
    }
    double lat2 = 0.0;
    for (int k = 0; k < 3; ++k)
    {
        const double l = rel[k] - along * s.lensFwd[k];
        lat2 += l * l;
    }
    const bool nearAxis = along > -0.35 && along < 0.03 && std::sqrt(lat2) < std::fmax(0.035, 2.5 * s.lensRadius);
    const bool aimNow = game::AdsWanted() || game::GameAdsOn() || nearAxis;
    if (aimNow)
        g_srAimUntil = now + 500;
    const bool aiming = aimNow || now < g_srAimUntil;
    // O3 live while aiming, parked after kSrIdleParkMs without aiming (2026-12-24, review: the direction says "O2 parked when not scoped";
    // the first version kept O3 live -- N x N, view3 listed, only its skip byte set -- for as long as a magnified optic was in the hands,
    // and +0x92 isn't verified to skip a view on an off-screen output, nor is O3's output-level work / the graph wait then free). The
    // hold keeps quick ADS on / off from re-adding the view every time: an AddView + SetCamera per aim after a pause, not per ADS flicker.
    constexpr unsigned long long kSrIdleParkMs = 3000;
    if (aiming)
        g_srNotAimingSince = 0;
    else if (!g_srNotAimingSince)
        g_srNotAimingSince = now;
    if (BandMode())
    {
        // (VULKAN HOST, the top band: on the main output while aiming and 3 s after; no band = no scope render this frame)
        if (n < 64)
        {
            static unsigned long long nextLog = 0;
            if (now >= nextLog)
            {
                nextLog = now + 10000;
                BPVR_LOG("scope render (Vulkan): no room for our scope view -- no unshown top band and no lens-hidden corner square of 64 px "
                         "or more (side %d); the optic keeps the magnifier",
                         n);
            }
            BandRemoveLocked("no unshown top band (the vertical frustum is exact, or the band is under 64 rows)");
            snprintf(settings::gScopeRenderNote, sizeof(settings::gScopeRenderNote), "waits: no unshown top band in this mode");
            return;
        }
        if (!aiming)
        {
            if (g_bandOutput && now - g_srNotAimingSince >= kSrIdleParkMs)
                BandRemoveLocked("not aiming for 3 s");
            if (!g_bandOutput)
            {
                snprintf(settings::gScopeRenderNote, sizeof(settings::gScopeRenderNote), "parked: waits for aiming");
                return;
            }
        }
        else if (!BandEnsureLocked(n, g_main, g_output))
        {
            if (g_o3State != O3State::Failed)
                snprintf(settings::gScopeRenderNote, sizeof(settings::gScopeRenderNote), "waits for room on the main output");
            return;
        }
        g_o3Size = n;
    }
    else if (!aiming)
    {
        if (g_o3State == O3State::Live && now - g_srNotAimingSince >= kSrIdleParkMs)
            ParkO3("not aiming for 3 s");
        if (g_o3State != O3State::Live)
        {
            snprintf(settings::gScopeRenderNote, sizeof(settings::gScopeRenderNote), "parked: waits for aiming");
            return;
        }
    }
    else if (g_o3State != O3State::Live && !EnsureO3Live(n, g_main, g_output))
    {
        if (g_o3State != O3State::Failed)
            snprintf(settings::gScopeRenderNote, sizeof(settings::gScopeRenderNote), "waits for our scope output");
        return;
    }
    // Still ours, our view its first (the per-frame O3FrameLocked catches a freed O3; this, a view list that isn't ours any more).
    // (VULKAN HOST, the top band: BandFrameLocked / BandEnsureLocked check it; g_o3Size = n above -- no resize)
    if (!BandMode())
    {
        unsigned short cnt = 0;
        uintptr_t list = 0, first = 0;
        if (!O3Valid() || !Read(g_o3 + kOutputCount, &cnt) || cnt < 1 || !Read(g_o3 + kOutputViews, &list) || !list || !Read(list, &first) ||
            first != g_view3)
        {
            // (2026-12-24, review: SECOND VIEW STILL LISTED's rule) view3 forgotten WITHOUT a touch -- the engine may have released it -- then
            // O3 parked; a new view is made at the next aim (at most 4 a level). After 5 of these, scope render is off for the session.
            static int recoveries = 0;
            BPVR_LOG("scope render: our scope view %p isn't O3 %p's first view any more (%u views, first %p): forgotten", reinterpret_cast<void*>(g_view3),
                     reinterpret_cast<void*>(g_o3), cnt, reinterpret_cast<void*>(first));
            g_view3 = 0; // (not ours any more: never written or passed to the engine again)
            g_view3InitDoneFor = 0;
            ParkO3("our scope view isn't O3's first view any more: set up again");
            if (++recoveries >= 5)
                FailScopeRender("our scope view kept leaving our scope output (5 times)");
            return;
        }
    }
    if (n != g_o3Size && O3Windowed())
        g_o3Size = n; // (VULKAN HOST: a window output's size is its window's -- never set)
    if (n != g_o3Size)
    {
        if (!GuardedSetOutputSize(g_o3, static_cast<float>(n), static_cast<float>(n)))
        {
            ParkO3("its resize faulted");
            FailScopeRender("SetOutputSize on our scope output faulted (resize)");
            return;
        }
        BPVR_LOG("scope render: O3 %p resized %dx%d -> %dx%d (the setting)", reinterpret_cast<void*>(g_o3), g_o3Size, g_o3Size, n, n);
        g_o3Size = n;
        ForgetO3Image(); // (found again at the new size)
    }
    // The image's half field: the window's angular radius from this eye over the magnification, with a margin (every 2nd frame more:
    // the reprojection shifts the picture by a frame's turn). tan(0.25 deg) .. tan(25 deg).
    const double eyeDist = fieldDist; // (the nearer eye's, steady across AER frames -- see g_srEyeDist)
    const double rw = s.lensRadius / std::fmax(eyeDist, 0.04);
    const double margin = settings::kScopeRenderRate == 1 ? 1.3 : 1.15;
    const float tanHalf = static_cast<float>(std::fmin(0.466, std::fmax(0.0044, rw * margin / std::fmax(1.0, static_cast<double>(s.mag)))));
    // Episodes and the rate.
    if (aiming && !g_srAiming)
    {
        ++g_srEpisode;
        g_srIndex = 0;
        g_srParity = 0;
        static int lines = 0;
        if (lines++ < 200)
            BPVR_LOG("scope render: aiming (%s%s%s): episode %u, %dx%d, %s, magnification %.1f, field %.2f deg, eye %.1f cm from the eyepiece",
                     game::AdsWanted() ? "ADS from alignment " : "", game::GameAdsOn() ? "game ADS " : "", nearAxis ? "eye on the axis" : "(held)",
                     g_srEpisode, n, n, settings::kScopeRenderRateNames[settings::kScopeRenderRate & 1], s.mag, 2.0 * std::atan(tanHalf) * 57.2958,
                     eyeDist * 100.0);
    }
    g_srAiming = aiming;
    // (VULKAN HOST: every frame while aiming -- a skipped view leaves our window's image unacquired; idle otherwise, never skipped)
    const bool render = aiming && (O3Windowed() || settings::kScopeRenderRate == 0 || (g_srParity++ & 1u) == 0);
    if (O3Windowed() && !render)
        O3IdleLocked();
    else
        Write<unsigned char>(g_view3 + kViewSkip, render ? 0 : 1);
    if (render)
        g_o3Idle = false; // (the aiming camera below; idle sets its far plane again when it comes back)
    if (settings::VulkanHost())
        vkscope::SetCaptureSize(render && g_o3State == O3State::Live ? g_o3Size : 0); // (SCOPE CAPTURE: our view's finished image this frame)
    if (render)
    {
        ++g_srIndex;
        const Vec3 r3 = V3(static_cast<float>(right[0]), static_cast<float>(right[1]), static_cast<float>(right[2]));
        const Vec3 f3 = V3(static_cast<float>(fwd[0]), static_cast<float>(fwd[1]), static_cast<float>(fwd[2]));
        const Vec3 u3 = V3(static_cast<float>(up[0]), static_cast<float>(up[1]), static_cast<float>(up[2]));
        WriteViewPose(g_view3, pos, r3, f3, u3);
        Write<uintptr_t>(g_view3 + kViewFollow, 0);
        Write(g_view3 + kViewNearFarFov, kScopeNear);
        float farV = 0.0f;
        if (Read(g_main + kViewNearFarFov + 4, &farV) && farV > 1.0f)
            Write(g_view3 + kViewNearFarFov + 4, farV);
        Write(g_view3 + kViewVFov, 2.0f * std::atan(tanHalf));
        Write(g_view3 + kViewAspectScale, 1.0f); // (a square field on a square output: no stretch)
        const float off[2] = {0.0f, 0.0f};       // (centred: the shadow cascade fit and the AO rebuild a centred frustum)
        WriteBytes(g_view3 + kViewOffCenter, off, sizeof(off));
        Write(g_view3 + kViewMinAspect, 0.0f);
        unsigned char jm = 0, j3 = 0;
        if (Read(g_main + 0x97, &jm) && Read(g_view3 + 0x97, &j3) && j3 != jm)
            Write<unsigned char>(g_view3 + 0x97, jm); // (TAA jitter: the main view's flag, as view2's)
        // (2026-12-24, review: "The scope view never gets the game's thermal flags" -- the game flags its own view only, so O3 rendered
        // normal vision through the optic while both eyes showed heat.) THERMAL IN BOTH EYES' copy, for view3 too: the main view's
        // +0x98 / +0x9C every rendered frame (zero again when the game clears them; THERMAL COLOUR FILL clears the main view's before
        // this runs, so view3 gets the zeros then). With the setting off the optic keeps normal vision (the second eye's too): zeros.
        {
            uint32_t flags[2] = {}, mine[2] = {};
            if (!settings::kThermalBothEyes || (ReadBytes(g_main + 0x98, &flags[0], 4) && ReadBytes(g_main + 0x9C, &flags[1], 4)))
            {
                ReadBytes(g_view3 + 0x98, &mine[0], 4);
                ReadBytes(g_view3 + 0x9C, &mine[1], 4);
                if (mine[0] != flags[0] || mine[1] != flags[1])
                {
                    Write(g_view3 + 0x98, flags[0]);
                    Write(g_view3 + 0x9C, flags[1]);
                    static int logs = 0;
                    if (logs++ < 20)
                        BPVR_LOG("scope render: thermal: our scope view +0x98 / +0x9C %08X %08X -> the main view's %08X %08X", mine[0], mine[1],
                                 flags[0], flags[1]);
                }
            }
        }
        O3SceneWrites(g_o3);
        if (!GuardedUpdateMatrices1(g_view3))
        {
            ParkO3("UpdateMatrices faulted");
            FailScopeRender("UpdateMatrices on our scope view faulted");
            return;
        }
    }
    if (!BandMode())
    {
        MirrorAaO3(g_output);
        if (!settings::VulkanHost())
            FindO3Image(); // (a D3D11 texture: none in the Vulkan host -- our view's finished image is captured in the game's command buffer, vkcore.cpp)
    }
    uintptr_t sr = 0;
    Read(g_view3 + 0xA40, &sr);
    scoperender::NoteLive(g_o3Size, BandMode() ? g_bandOutput : g_o3, g_view3, sr);
    s.srLive = aiming;
    s.srRendered = render;
    s.srEpisode = g_srEpisode;
    s.srIndex = g_srIndex;
    memcpy(s.srPos, pos, sizeof(pos));
    const float axes[9] = {static_cast<float>(right[0]), static_cast<float>(right[1]), static_cast<float>(right[2]),
                           static_cast<float>(fwd[0]),   static_cast<float>(fwd[1]),   static_cast<float>(fwd[2]),
                           static_cast<float>(up[0]),    static_cast<float>(up[1]),    static_cast<float>(up[2])};
    memcpy(s.srAxes, axes, sizeof(axes));
    s.srTan = tanHalf;
    if (settings::VulkanHost())
    {
        // (VULKAN HOST, vkscope.h: this frame's scope camera for the game's present -- render pose lag 0 there, so the present that
        // follows shows this frame's render, captured from our off-screen output's view)
        vkscope::Meta m;
        m.rendered = render;
        m.band = g_o3Size;
        m.episode = g_srEpisode;
        m.index = g_srIndex;
        memcpy(m.pos, pos, sizeof(m.pos));
        memcpy(m.axes, axes, sizeof(m.axes));
        m.tan = tanHalf;
        vkscope::NoteFrame(m);
    }
    // The note and every 10 s what the engine has of O3 (reads only).
    snprintf(settings::gScopeRenderNote, sizeof(settings::gScopeRenderNote), "%s: %dx%d, %s, field %.2f deg", aiming ? "aiming" : "held (skipped)", n, n,
             settings::kScopeRenderRateNames[settings::kScopeRenderRate & 1], 2.0 * std::atan(tanHalf) * 57.2958);
    ++g_srStats.frames;
    if (aiming)
    {
        ++g_srStats.aiming;
        g_srStats.tanSum += tanHalf;
        g_srStats.eyeCmSum += eyeDist * 100.0;
        g_srStats.magSum += s.mag;
    }
    if (render)
        ++g_srStats.rendered;
    static unsigned long long next = 0;
    if (now >= next)
    {
        const bool first = next == 0;
        next = now + 10000;
        if (!first)
        {
            unsigned char listed = 0, skip = 0;
            unsigned short views = 0, offscreen = 0;
            float size[2] = {}, px[2] = {};
            uintptr_t mgr = 0, owner = 0, taa = 0;
            Read(g_o3 + HostLayout().outListed, &listed);
            Read(g_o3 + kOutputCount, &views);
            ReadBytes(g_o3 + kOutputSize, size, sizeof(size));
            ReadBytes(g_view3 + 0xCC, px, sizeof(px));
            Read(g_view3 + kViewSkip, &skip);
            if (Read(g_o3 + 0x48, &owner) && owner)
                Read(owner + 0x20, &taa);
            if (Read(HostAddr(kOutputMgr), &mgr) && mgr)
                Read(mgr + 0x77, &offscreen);
            const int a = g_srStats.aiming;
            static int lines = 0;
            BPVR_LOG_AT(lines++ < 120 ? LogLevel::Event : LogLevel::Detail,
                        "scope render (10 s, game): O3 %p listed %u (+0x958), %u view(s), size %.0fx%.0f, scope view %p pixel rect %.0fx%.0f skip %u; "
                        "post-process owner %p TAA %p; off-screen outputs %u (O2 %p); %d frames: aiming %d, rendered %d; field %.2f deg, eye %.1f cm "
                        "from the eyepiece, magnification %.1f (aiming averages); episode %u; image %p",
                        reinterpret_cast<void*>(g_o3), listed, views, size[0], size[1], reinterpret_cast<void*>(g_view3), px[0], px[1], skip,
                        reinterpret_cast<void*>(owner), reinterpret_cast<void*>(taa), offscreen, reinterpret_cast<void*>(g_o2), g_srStats.frames, a,
                        g_srStats.rendered, a ? 2.0 * std::atan(g_srStats.tanSum / a) * 57.2958 : 0.0, a ? g_srStats.eyeCmSum / a : 0.0,
                        a ? g_srStats.magSum / a : 0.0, g_srEpisode, reinterpret_cast<void*>(g_o3ImgPtr));
        }
        g_srStats = SrStats{};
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
    int wrong[2] = {};                    // wrong-way windows in a row (on foot a flip needs 3: 2026-12-14)
    unsigned long long graceUntil = 0;    // no live checks until then (steering just resumed after a scene / menu)
    float out[2] = {};
    bool rbMenu = false;                  // (2026-12-23, review stereo-input[1]) the RB menu had the right stick last steering frame
};
CamSteer g_steer;
std::atomic<float> g_steerX{0.0f}, g_steerY{0.0f};
std::atomic<unsigned long long> g_steerTick{0};
// DRONE / REMOTE CAMERA, YOUR TURN KEPT (UpdateEyesLocked; 2026-12-23, review stereo-input[0]: these were function statics that
// outlived the stereo session -- a set-up while the remote handling was still held saved the fresh W 0 and put it back, a death in
// the drone put the pre-drone W back after the respawn, and the forced 1 s guard then kept the resume from taking the camera's
// yaw: the view snapped to world yaw 0). One remote episode of THIS stereo session: reset in TeardownLocked; W saved only when
// steering already had a frame this session (g_steer.havePrev), for that player entity at that place; put back (and the 1 s guard
// set) only for the same entity within 2 m of it (a respawn / teleport: hbTeleported's 2 m) -- else the view keeps the camera's yaw.
struct RemoteKeep
{
    bool was = false;              // g_remoteHeld at the last frame update of this session
    bool saved = false;            // savedW is this episode's W from before the remote view
    float savedW = 0.0f;
    uintptr_t player = 0;          // the player entity it was saved for
    double pos[3] = {};            // ... and its position then (entity +0x20)
    unsigned long long endAt = 0;  // when it was put back (the 1 s guard), 0 none
};
RemoteKeep g_remoteKeep;

// DRONE STEER (settings::kDroneHeadLook 1, UpdateEyesLocked SCENE VIEW; 2026-12-24, user: "head look moves view and ui in the drone
// view, but not the aim. The aim was follow the right stick input but because I couldn't see where the reticle was actually resting I
// couldn't test for drift"). In the drone / remote camera the game aims along its camera's forward and the right stick turns that
// camera; the eyes were that camera with the headset's look on top, so the head moved the view and the HUD but never the aim. Here
// the view is a BASE of ours (yaw / pitch, no roll; taken from the drone camera at the start) with the headset's look since the
// scene began on top -- V = B * Rz(-sceneYaw) * H, anchored at the camera's position -- and the drone camera is steered toward
// V's forward by the virtual right stick, with the on-foot CAMERA STEER law (dead zone 0.25 + 0.75 * min(1, |error| / "full")) and
// its live checks per axis (a wrong-way axis flips after 3 windows; a flip back within 3 s is undone). Your own right stick (and the
// d-pad drone's flight-stick twist) turns B at the turn speed, so it still adds. An axis the camera doesn't follow (3 still windows:
// a pitch limit, a camera the game holds) is HELD for 3 s: on it B takes the camera's own change each frame (the free look's view on
// that axis) and your stick goes to the game whole; then steering is tried again. The first 1.5 s of the drone (the game blends
// its camera in) B is the camera's (both axes held). A camera jump over 45 deg in a frame (a reset / respawn) is taken into B.
struct DroneSteerState
{
    bool active = false;
    float yaw = 0.0f, pitch = 0.0f;         // B
    float prevCamYaw = 0.0f, prevCamPitch = 0.0f;
    bool havePrev = false;
    float lastWantYaw = 0.0f;               // (the view near vertical: its heading kept)
    unsigned long long since = 0;           // the start (the settle's clock)
    float flip[2] = {1.0f, 1.0f};
    bool engaged[2] = {};
    float out[2] = {};
    float winTime[2] = {}, winStartErr[2] = {}, winStartCam[2] = {};
    int still[2] = {}, wrong[2] = {};
    unsigned long long holdUntil[2] = {};   // per axis: the game holds it until then (that axis follows the camera)
    unsigned long long lastFlip[2] = {};
    unsigned long long graceUntil = 0;      // no live checks until then
    float err[2] = {};                      // (the log) the last error yaw / pitch, radians
    float camRate[2] = {}, stick[2] = {};   // (the log) the camera's yaw / pitch rate (rad/s, smoothed) and your stick
    int holds = 0, flips = 0;               // (the log) this drone's
};
DroneSteerState g_drone;
// (2026-12-24, review drone-aim[3]) The learnt per-axis directions kept for the session, like CAMERA STEER's: seeded into each new drone,
// written back when it stops, reset only in TeardownLocked -- a drone whose axis answers the other way isn't re-learnt every LB+RB.
float g_droneFlipKeep[2] = {1.0f, 1.0f};
std::atomic<float> g_droneX{0.0f}, g_droneY{0.0f};
std::atomic<int> g_dronePass{0};                 // bit 0 / 1: that axis is your own stick (held)
std::atomic<unsigned long long> g_droneTick{0};  // 0 = not steering
std::atomic<float> g_droneTwist{0.0f};           // vehicle.cpp: the flight stick's twist (-1..1) while the steer owns the stick
std::atomic<unsigned long long> g_droneTwistTick{0};
// TRUE AIM (every DroneHeadLook mode): the drone camera's forward in this frame's view (x right, y forward, z up: hudeye's HUD
// centre target) and in tracking space (vrhud's centre dot), under g_droneAimMutex (a leaf).
std::mutex g_droneAimMutex;
struct DroneAim
{
    unsigned long long tick = 0;
    int mode = -1;               // settings::kDroneHeadLook when published
    float view[3] = {};          // the camera's forward in the view's frame
    float markPos[3] = {}, markRot[4] = {0.0f, 0.0f, 0.0f, 1.0f}; // OpenVR axes, tracking space (absolute)
};
DroneAim g_droneAim;
// (2026-12-24, review drone-aim[1]; fix round 2 [1]) TRUE AIM per frame update: the aim's direction in the view that update renders
// with (x right, y forward, z up; conj(final headRot) f, after the AER pair hold) keyed by the frame update's seq (FRAME LAYOUT:
// g_layoutSeq + 1 while it runs, as PushStamp's), so DroneAimView can give the next drawn frame's own aim. Under g_droneAimMutex.
struct DroneAimEntry
{
    uint64_t seq = 0;
    int mode = -1;
    float dir[3] = {};
};
DroneAimEntry g_droneAimRing[8];

// (DRONE STEER) A camera's heading and pitch from its forward and up (rig axes), robust near vertical: with yaw psi, pitch p and no
// roll, f cos p - u sin p is the level heading (f alone loses it looking straight down).
void HeadingPitch(const Vec3& f, const Vec3& u, float* yaw, float* pitch)
{
    const float sp = std::fmax(-1.0f, std::fmin(1.0f, f.z));
    *pitch = std::asin(sp);
    const float cp = std::sqrt(std::fmax(0.0f, 1.0f - sp * sp));
    const Vec3 h = V3(f.x * cp - u.x * sp, f.y * cp - u.y * sp, 0.0f);
    *yaw = h.x * h.x + h.y * h.y > 1e-6f ? std::atan2(-h.x, h.y) : std::atan2(-f.x, f.y);
}

// DRONE STEER: one frame (UpdateEyesLocked SCENE VIEW, under g_stateMutex). f / u: the drone camera's forward / up (unit); unyaw =
// Rz(-sceneYaw); scenePos: the headset's position when the scene began. Gives the view (headRot / headOffset, the anchor stays the
// camera's position) and publishes the virtual right stick (g_droneX / Y, g_dronePass, g_droneTick) for hooks.cpp.
void DroneSteerFrame(const Vec3& f, const Vec3& u, const Quat& unyaw, const Pose& hmd, const Vec3& scenePos, float dt, Quat* headRot,
                     Vec3* headOffset)
{
    DroneSteerState& d = g_drone;
    const unsigned long long now = GetTickCount64();
    float camYaw = 0.0f, camPitch = 0.0f;
    HeadingPitch(f, u, &camYaw, &camPitch);
    static int lines = 0; // (the steer's own lines: 300 a session)
    if (!d.active)
    {
        d = DroneSteerState{};
        d.flip[0] = g_droneFlipKeep[0];
        d.flip[1] = g_droneFlipKeep[1];
        d.active = true;
        d.since = now;
        d.yaw = camYaw;
        d.pitch = camPitch;
        d.lastWantYaw = camYaw;
        d.graceUntil = now + 1500 + 1000; // (the settle, then 1 s more before any live check)
        if (lines++ < 300)
            BPVR_LOG("drone steer: ON -- the view base taken from the drone camera (heading %.1f, pitch %.1f deg); for 1.5 s it follows the camera "
                     "(the game's blend in), then the camera is steered to where you look",
                     camYaw * 57.2958f, camPitch * 57.2958f);
    }
    const bool settling = now - d.since < 1500;
    float dYaw = 0.0f, dPitch = 0.0f;
    if (d.havePrev)
    {
        dYaw = std::remainder(camYaw - d.prevCamYaw, 6.2831853f);
        dPitch = camPitch - d.prevCamPitch;
    }
    if (dt > 0.0f)
    {
        const float k = std::fmin(1.0f, dt / 0.25f);
        d.camRate[0] += (dYaw / dt - d.camRate[0]) * k;
        d.camRate[1] += (dPitch / dt - d.camRate[1]) * k;
    }
    // your right stick (and the d-pad drone's flight-stick twist while it owns the stick: vehicle.cpp)
    float sx = 0.0f, sy = 0.0f;
    {
        vrinput::PadState tp;
        if (vrinput::GetPad(&tp))
        {
            sx = tp.turnX;
            sy = tp.turnY;
        }
        const unsigned long long tw = g_droneTwistTick.load(std::memory_order_relaxed);
        if (tw && now - tw <= 150)
            sx = std::fmax(-1.0f, std::fmin(1.0f, sx + g_droneTwist.load(std::memory_order_relaxed)));
        if (std::fabs(sx) <= 0.15f)
            sx = 0.0f;
        if (std::fabs(sy) <= 0.15f)
            sy = 0.0f;
    }
    d.stick[0] = sx;
    d.stick[1] = sy;
    const bool rbMenu = RbMenuHasStick();
    const bool held[2] = {settling || now < d.holdUntil[0], settling || now < d.holdUntil[1]};
    const float turn = settings::kTurnSpeedDeg * 0.0174533f * dt;
    const float pitchBefore = d.pitch; // (review drone-aim fix round 2 [2]: B's pitch before this frame, for the shared limit below)
    if (settling)
    {
        d.yaw = camYaw;
        d.pitch = camPitch;
    }
    else if (std::fabs(dYaw) > 0.785f || std::fabs(dPitch) > 0.785f)
    {
        // a jump of the camera (a reset / respawn / another drone): into B whole
        d.yaw += dYaw;
        d.pitch += dPitch;
        if (lines++ < 300)
            BPVR_LOG("drone steer: the camera jumped %.0f / %.0f deg in a frame -- taken into the view base", dYaw * 57.2958f, dPitch * 57.2958f);
    }
    else
    {
        // a held axis: the camera's own change (your stick goes to the game whole there); else your stick turns B (right = yaw down,
        // up = pitch up). The RB menu has the stick (hooks.cpp gives the game your own): both axes as held.
        if (held[0] || rbMenu)
            d.yaw += dYaw;
        else
            d.yaw -= sx * turn;
        if (held[1] || rbMenu)
            d.pitch += dPitch;
        else
            d.pitch += sy * turn;
    }
    d.yaw = std::remainder(d.yaw, 6.2831853f);
    // (2026-12-24, review drone-aim fix round 2 [2]) ONE pitch limit for the view base B and the steer's target (it was +-85 deg for B
    // and +-80 for the target: a camera looking near straight down was steered UP to -80 with the view at -85, and the aim sat 5 deg
    // off the view centre). +-88 deg, widened to the camera's own pitch (asin: never past +-90) and to where B already was, so a
    // camera already past it is neither steered back nor the view popped back when the camera rises; B can't be pushed further out.
    // The heading near vertical is kept by HeadingPitch / lastWantYaw.
    const float pitchLo = std::fmin(-1.536f, std::fmin(camPitch, pitchBefore));
    const float pitchHi = std::fmax(1.536f, std::fmax(camPitch, pitchBefore));
    d.pitch = std::fmax(pitchLo, std::fmin(pitchHi, d.pitch));
    d.prevCamYaw = camYaw;
    d.prevCamPitch = camPitch;
    d.havePrev = true;
    const Quat B = NormalizeQ(Mul(FromAxisAngle(V3(0, 0, 1), d.yaw), FromAxisAngle(V3(1, 0, 0), d.pitch)));
    *headRot = NormalizeQ(Mul(B, Mul(unyaw, hmd.rotation)));
    *headOffset = Rotate(B, Rotate(unyaw, hmd.position - scenePos));
    // the target: where the view looks (its heading kept while it looks near straight up / down)
    const Vec3 fv = ForwardOf(*headRot);
    const float horiz = std::sqrt(fv.x * fv.x + fv.y * fv.y);
    const float wantYaw = horiz > 0.17f ? YawOf(fv) : d.lastWantYaw;
    d.lastWantYaw = wantYaw;
    const float wantPitch = std::fmax(pitchLo, std::fmin(pitchHi, std::asin(std::fmax(-1.0f, std::fmin(1.0f, fv.z))))); // (B's limit: fix round 2 [2])
    const float err[2] = {std::remainder(wantYaw - camYaw, 6.2831853f), wantPitch - camPitch};
    const float camNow[2] = {camYaw, camPitch};
    d.err[0] = err[0];
    d.err[1] = err[1];
    int pass = 0;
    for (int a = 0; a < 2; ++a)
    {
        if (held[a] || rbMenu)
        {
            pass |= 1 << a;
            d.out[a] = 0.0f;
            d.engaged[a] = false;
            d.winTime[a] = 0.0f;
            d.still[a] = 0;
            d.wrong[a] = 0;
            continue;
        }
        const float ae = std::fabs(err[a]);
        if (ae > 0.026f)
            d.engaged[a] = true;
        else if (ae < 0.009f)
            d.engaged[a] = false;
        float s = 0.0f;
        if (d.engaged[a])
        {
            const float fullRad = std::fmax(0.035f, settings::kCameraFollowFullDeg * 0.0174533f);
            const float m = 0.25f + 0.75f * std::fmin(1.0f, ae / fullRad);
            // Yaw: a + error needs the camera turned left = the stick left (-x). Pitch: + = up = stick up (+y). (CAMERA STEER's.)
            s = (a == 0 ? (err[a] > 0.0f ? -m : m) : (err[a] > 0.0f ? m : -m)) * d.flip[a];
        }
        d.out[a] = s;
        // live checks over 0.4 s windows of steady, strong steering (CAMERA STEER's, the on-foot thresholds)
        if (std::fabs(s) >= 0.5f && ae > 0.17f && now >= d.graceUntil)
        {
            if (d.winTime[a] <= 0.0f)
            {
                d.winStartErr[a] = err[a];
                d.winStartCam[a] = camNow[a];
            }
            d.winTime[a] += dt;
            if ((err[a] > 0.0f) != (d.winStartErr[a] > 0.0f))
                d.winTime[a] = 0.0f;
            else if (d.winTime[a] >= 0.4f)
            {
                const float moved = a == 0 ? std::remainder(camNow[a] - d.winStartCam[a], 6.2831853f) : camNow[a] - d.winStartCam[a];
                const bool rightWay = (moved > 0.0f) == (d.winStartErr[a] > 0.0f);
                if (std::fabs(moved) < 0.017f)
                {
                    if (++d.still[a] >= 3)
                    {
                        d.still[a] = 0;
                        d.holdUntil[a] = now + 3000;
                        ++d.holds;
                        if (lines++ < 300)
                            BPVR_LOG("drone steer: the drone camera didn't move with the %s stick for 1.2 s (%.0f deg off, pitch %.1f): that axis follows the "
                                     "camera (free look on it) and your stick goes to the game, trying again in 3 s",
                                     a ? "vertical" : "horizontal", err[a] * 57.2958f, camPitch * 57.2958f);
                    }
                }
                else if (!rightWay && std::fabs(moved) > 0.035f && ++d.wrong[a] < 3)
                    d.still[a] = 0;
                else if (!rightWay && std::fabs(moved) > 0.035f)
                {
                    d.wrong[a] = 0;
                    d.still[a] = 0;
                    if (d.lastFlip[a] && now - d.lastFlip[a] < 3000)
                    {
                        d.lastFlip[a] = 0;
                        d.flip[a] = -d.flip[a];
                        d.holdUntil[a] = now + 3000;
                        ++d.holds;
                        if (lines++ < 300)
                            BPVR_LOG("drone steer: the %s direction would flip back within 3 s: its first flip undone (now %+.0f); that axis follows the "
                                     "camera for 3 s", a ? "vertical" : "horizontal", d.flip[a]);
                    }
                    else
                    {
                        d.lastFlip[a] = now;
                        d.flip[a] = -d.flip[a];
                        ++d.flips;
                        if (lines++ < 300)
                            BPVR_LOG("drone steer: the drone camera turned the wrong way for the %s stick: its direction flipped (now %+.0f)",
                                     a ? "vertical" : "horizontal", d.flip[a]);
                    }
                }
                else
                {
                    d.wrong[a] = 0;
                    d.still[a] = 0;
                }
                d.winTime[a] = 0.0f;
            }
        }
        else
            d.winTime[a] = 0.0f;
    }
    g_droneX.store(d.out[0], std::memory_order_relaxed);
    g_droneY.store(d.out[1], std::memory_order_relaxed);
    g_dronePass.store(pass, std::memory_order_relaxed);
    g_droneTick.store(now, std::memory_order_relaxed);
    // (2026-12-24, review drone-aim: "the game HUD ... stays on the view centre even when the aim is elsewhere") Outside AER the
    // HUD is shared by both eyes and not moved (hudeye.cpp), so with an axis held the game's own reticle is off the aim: say so.
    snprintf(settings::gDroneHeadLookNote, sizeof(settings::gDroneHeadLookNote), "steering: %.0f / %.0f deg off%s%s%s", err[0] * 57.2958f, err[1] * 57.2958f,
             settling ? " (settling)" : "", (pass & 3) == 3 && !settling ? " (held)" : (pass ? " (one axis held)" : ""),
             pass && !settings::AerOn() ? "; game reticle off-aim, use the dot" : "");
}

// DRONE STEER: off (the drone ended, or another mode / a cutscene) -- the right stick back to the player.
void DroneSteerStop(const char* why)
{
    if (!g_drone.active)
        return;
    static int lines = 0;
    if (lines++ < 100)
        BPVR_LOG("drone steer: off (%s) after %.1f s -- %d hold(s), %d flip(s); flips now %+.0f / %+.0f", why, (GetTickCount64() - g_drone.since) / 1000.0,
                 g_drone.holds, g_drone.flips, g_drone.flip[0], g_drone.flip[1]);
    g_droneFlipKeep[0] = g_drone.flip[0]; // (review drone-aim[3]: the learnt directions kept for the next drone)
    g_droneFlipKeep[1] = g_drone.flip[1];
    g_drone.active = false;
    g_drone.havePrev = false;
    g_droneTick.store(0, std::memory_order_relaxed);
}

// DRONE AIM LOG (2026-12-24; every frame of the drone / remote camera's scene view, a line every 3 s, 600 a session): the angle between
// the drone camera's forward (the game's aim) and the view centre, signed in the view's frame; the camera's heading / pitch and how
// fast it turns against your right stick; the game's own look copies (the aim interface's +0x210, GRB.exe+5B5FB00) as angles from the
// camera's forward; shots through the shot wrapper during remote views; the steer's state in mode 1.
void DroneAimLog(int mode, const Quat& view, const Vec3& f, const Vec3& u, const double camPos[3])
{
    static unsigned long long next = 0, prevAt = 0;
    static int lines = 0;
    static float prevYaw = 0.0f, prevPitch = 0.0f, rate[2] = {};
    const unsigned long long now = GetTickCount64();
    float camYaw = 0.0f, camPitch = 0.0f;
    HeadingPitch(f, u, &camYaw, &camPitch);
    if (prevAt && now > prevAt && now - prevAt < 500)
    {
        const float dts = (now - prevAt) / 1000.0f;
        const float k = std::fmin(1.0f, dts / 0.5f);
        rate[0] += (std::remainder(camYaw - prevYaw, 6.2831853f) / dts - rate[0]) * k;
        rate[1] += ((camPitch - prevPitch) / dts - rate[1]) * k;
    }
    else if (!prevAt || now - prevAt >= 500)
        rate[0] = rate[1] = 0.0f;
    if (now != prevAt)
    {
        prevAt = now;
        prevYaw = camYaw;
        prevPitch = camPitch;
    }
    if (now < next || lines >= 600)
        return;
    next = now + 3000;
    ++lines;
    const Vec3 dv = Rotate(Conjugate(view), f);
    const float ang = std::acos(std::fmax(-1.0f, std::fmin(1.0f, dv.y))) * 57.29578f;
    const float yawOff = std::atan2(dv.x, dv.y) * 57.29578f;
    const float pitchOff = std::atan2(dv.z, std::sqrt(dv.x * dv.x + dv.y * dv.y)) * 57.29578f;
    float sx = 0.0f, sy = 0.0f;
    {
        vrinput::PadState tp;
        if (vrinput::GetPad(&tp))
        {
            sx = tp.turnX;
            sy = tp.turnY;
        }
    }
    float li[3] = {}, lg[3] = {};
    bool okI = false, okG = false;
    RemoteLookCopies(li, &okI, lg, &okG);
    auto fromCam = [&](const float* v, bool ok, char* out, size_t n) {
        Vec3 w = V3(v[0], v[1], v[2]);
        if (!ok || !Normalize(&w))
            snprintf(out, n, "not read");
        else
            snprintf(out, n, "%.1f deg from it", std::acos(std::fmax(-1.0f, std::fmin(1.0f, Dot(w, f)))) * 57.29578f);
    };
    char ifaceTxt[32], globTxt[32];
    fromCam(li, okI, ifaceTxt, sizeof(ifaceTxt));
    fromCam(lg, okG, globTxt, sizeof(globTxt));
    char steer[200] = "";
    if (mode == 1 && g_drone.active)
    {
        const unsigned long long t = GetTickCount64();
        snprintf(steer, sizeof(steer), "; steer: error %+.1f / %+.1f deg, stick out %+.2f / %+.2f, held %s / %s, directions %+.0f / %+.0f, %d hold(s), %d flip(s)%s",
                 g_drone.err[0] * 57.2958f, g_drone.err[1] * 57.2958f, g_drone.out[0], g_drone.out[1], t < g_drone.holdUntil[0] ? "yes" : "no",
                 t < g_drone.holdUntil[1] ? "yes" : "no", g_drone.flip[0], g_drone.flip[1], g_drone.holds, g_drone.flips,
                 t - g_drone.since < 1500 ? " (settling)" : "");
    }
    BPVR_LOG("drone aim: mode %d (%s), remote by %s; the drone camera's forward (the game's aim) is %.1f deg from the view centre (%+.1f right, %+.1f up "
             "of it); camera at %.1f %.1f %.1f, heading %.1f, pitch %.1f deg, turning %+.0f / %+.0f deg/s; your right stick %+.2f / %+.2f; the aim "
             "interface's look %s, the player look copy %s; shots through the wrapper in remote views so far %lld%s",
             mode, settings::kDroneHeadLookNames[mode], RemoteCameraReason(), ang, yawOff, pitchOff, camPos[0], camPos[1], camPos[2], camYaw * 57.2958f,
             camPitch * 57.2958f, rate[0] * 57.2958f, rate[1] * 57.2958f, sx, sy, ifaceTxt, globTxt, RemoteShotsSeen(), steer);
}

// Under g_stateMutex.
// FOCUS FOLLOW (settings::kFollowGameFocus; 2026-12-15 batch 3, user: "There is also a focus ability, it used to set my yaw in the
// direction of whatever the focus could be but now it seems to do nothing. I'd like to re add that."; plan scratchpad
// inv3r/focus.txt B with verify1's focus corrections 1-3 and "Missed"). Live 12-15 19:05:53: holding Y turned the game camera 40 deg
// toward the focus target while W -- and the view -- stayed (camera -78.8, view -119.3, W 33). In Head Bone the !steering branch
// (the conversation fix of 2026-12-13) never follows a camera the game holds and the steering branch adopts a >45 deg jump only
// with a teleport; before 12-13 the hold detector set W to the camera's yaw after 1.2 s -- the "used to". Now, while the game
// says it is focusing (game.cpp focuswatch: its focus module's +0x20; game action 0x1A9 only while the module isn't known), the
// game camera's yaw CHANGES go into W -- a delta, never W = the camera's yaw: the camera sat at W + the headset before, so the view
// keeps its place against the camera in every profile and the headset's yaw is never counted twice. A cut over 45 deg in a frame
// isn't adopted, the rate is capped at 360 deg/s, a hold at 10 s. Steering pauses meanwhile (CameraSteer false: the player's own
// right stick goes to the game, and its turn arrives in the camera's change -- the turn stick isn't added again). Adopting stops the
// frame the focus ends: the game's camera restore (GRB.exe+354A8A0 with [GRB.exe+5B54290]+0x2C) is never followed -- for 1 s after,
// the steering branch adopts no camera jump and its resume keeps W. Yaw only (the headset owns the pitch). Not in vehicles,
// scenes or conversations (the temporary profile). Every steered profile, and First Person Head Bone with the camera not following
// the head (verify1 "Missed"); where the view already follows the game camera (CameraFollowsHead off, not Head Bone) nothing is
// needed. NOT gated by FirstPersonFeatures(): a camera-steer feature -- Third Person's head look steers the same camera.
// (2026-12-16) Generalised to VIEW STEER (viewsteer.h): this is now the run of whichever caller the arbiter picks (the focus is
// the first); "hold" = one continuous run of the same winner. The name stays.
struct FocusFollow
{
    int caller = -1;        // VIEW STEER: the winner of this hold
    float debt = 0.0f;      // (batch 3 review L4) a rate-capped turn's excess, carried into the next frames (|debt| <= 45 deg)
    bool on = false;        // adopting now
    bool hold = false;      // a caller wanted the view last frame (one hold: its one-time lines, the time cap)
    bool capped = false;    // this hold passed 10 s: nothing more adopted until it ends
    bool skipLogged = false, cutLogged = false;
    int rateCaps = 0, frames = 0, actionFrames = 0, source = 0;
    unsigned long long since = 0, endAt = 0, nextLog = 0, noteAt = 0;
    float adopted = 0.0f, endCam = 0.0f;
    float after[3] = {};    // the camera's yaw from the end's at 250 / 500 / 1000 ms
    int afterStage = -1;    // the next of them to take (-1 none)
};
FocusFollow g_focus;

// resetup: set up again next frame (ALTERNATING EYE SWITCHED) -- the frame between keeps the eye's size and isn't shown.
void TeardownLocked(const char* why, bool resetup = false)
{
    if (!g_setup)
        return;
    // FRAME-SEQUENTIAL (2026-12-19; SetupFrameSeqLocked): that set-up wrote no rect, no mode and no second view -- nothing of them is
    // put back below; the projection fields are.
    const bool wasFseq = g_setupFseq;
    // (FRAME-SEQUENTIAL, BOTH EYES PER FRAME, 2026-12-20: the main view as frame-sequential's -- nothing of a rect or mode to put back --
    // and the right eye's view in O2, parked below as two images')
    const bool wasBoth = g_setupFseqBoth;
    g_steer = CamSteer{}; // (CAMERA STEER: the right stick back to the player)
    g_steerTick.store(0);
    g_remoteKeep = RemoteKeep{}; // (2026-12-23, review stereo-input[0]: the drone's kept turn ends with the session's W)
    g_drone = DroneSteerState{}; // (2026-12-24, DRONE STEER: the right stick back to the player; a new base at the next drone)
    g_droneFlipKeep[0] = g_droneFlipKeep[1] = 1.0f; // (the learnt directions: the session's)
    g_droneTick.store(0);
    {
        std::lock_guard<std::mutex> lock(g_droneAimMutex);
        g_droneAim.tick = 0;
    }
    {
        const double z3[3] = {};
        const float zf[3] = {};
        audiolistener::Frame(false, z3, zf, zf, zf); // (AUDIO LISTENER AT THE EYES: back to the game camera)
    }
    static int teardownLogs = 0; // (batch 3 review L5: a session cap)
    if (g_focus.on && teardownLogs++ < 50)
        BPVR_LOG("view steer: %s off (stereo torn down: %s) -- %.1f deg adopted", viewsteer::Name(g_focus.caller), why ? why : "-",
                 g_focus.adopted * 57.2958f);
    g_focus = FocusFollow{}; // (FOCUS FOLLOW: a new W after the set-up)
    // TWO IMAGES (2026-12-19; spec twoout/spec.md 2.4): our second output parked -- 0 views, size 0, out of the graph -- first. The
    // main output holds one view then, so the count == 2 branch below is skipped; the main view is restored below as in two views.
    if (g_setupTwoImages)
    {
        ParkO2(why ? why : "-");
        g_setupTwoImages = false;
        g_setupMethod = 0;
    }
    // SCOPE RENDER (2026-12-24): our scope output parked with stereo (its view holds the main view's camera handle: a later set-up may
    // have another main view); un-parked at the next frame with a magnified optic in the hands.
    if (g_o3State == O3State::Live)
        ParkO3(why ? why : "stereo torn down");
    uintptr_t output = 0, camSys = 0, main = 0;
    Read(HostAddr(kMainOutput), &output);
    if (Read(HostAddr(kCamSys), &camSys) && camSys)
        Read(camSys + 0x68, &main);
    // (2026-12-14, review: these writes ran before the check below -- after a level load the views can be gone.) Only while
    // the main view is still the camera system's on the same output -- the condition under which the second view is kept
    // and reused below, so its skip byte is cleared whenever it can be used again.
    const bool mainCurrent = output == g_output && main == g_main;
    // TAA JITTER (TWO VIEWS) (2026-12-18, taa.cpp): the game's own jitter flag / pattern back before the flat view's UpdateMatrices
    // below (only into the views while they are still current), and the writing stopped.
    taa::OnStereoStop(g_main, wasFseq && !wasBoth ? 0 : g_view2, mainCurrent); // (FRAME-SEQUENTIAL: no second view; both eyes: O2's)
    if (g_jitterForced)
    {
        if (mainCurrent)
            Write<unsigned char>(g_main + 0x97, g_savedMainJitter); // flat again: the main view's TAA jitter is the game's
        g_jitterForced = false;
    }
    if (g_aerSkipping)
    {
        if (mainCurrent)
        {
            Write<unsigned char>(g_main + kViewSkip, 0); // alternating eye: the main view renders again
            if (g_view2)
                Write<unsigned char>(g_view2 + kViewSkip, 0);
        }
        g_aerSkipping = false;
    }
    if (output == g_output && main == g_main)
    {
        unsigned short count = 0;
        uintptr_t views = 0, second = 0;
        Read(g_output + kOutputCount, &count);
        Read(g_output + kOutputViews, &views);
        if (g_view2 && count == 2 && views && Read(views + 8, &second) && second == g_view2) // (g_view2 0: SECOND VIEW STILL LISTED forgot it)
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
        // MENU / DEATH FULL-SIZE FRAME (2026-12-14, user: hitches with deaths; the allocation watch). The flat rectangle
        // used to come only from the next Present, after the engine had already taken this frame's views: the frame of
        // every teardown (each menu, each death) rendered the whole 7680x4320 output, and the renderer's size-keyed pool
        // built a ~4.9 GB set of targets (GRB.exe+763DB7) for that one frame, ~100 ms, then the window-size set; the
        // whole-size frame also stayed in the back buffer's unused three quarters (the TV) for the whole menu. Flat at
        // window size now applies here, in the frame of the teardown (FlatViewRect keeps the game's own modes).
        // FRAME-SEQUENTIAL (2026-12-19; user: "There should be no element of the split screen code from the engine tainting the
        // pipeline"): a frame-sequential set-up wrote no rect or mode -- none written here either. A set-up of ours with split-screen
        // writes going over to frame-sequential gives the main view the game's own rect and modes back now, in the frame of its
        // teardown, so the next set-up finds no split screen to undo. (The re-setup flags below as for every re-setup.)
        // (2026-12-19 review: FinishResetup wrote the rect and modes after a re-setup that started from frame-sequential, which wrote
        // none -- g_resetupFromFseq tells it.)
        g_resetupFromFseq = wasFseq && resetup;
        if (wasFseq)
        {
            if (resetup)
            {
                g_layoutSkipNext = true;
                g_resetupPending = 2;
                g_skipFlatOnce = true;
            }
        }
        else if (resetup && settings::FrameSeqWanted())
        {
            SetRect(g_main, 0.0f, 1.0f);
            Write(g_main + kViewMode, g_savedMainMode);
            Write(g_scene + 0x1B4, g_savedSceneMode);
            g_layoutSkipNext = true;
            g_resetupPending = 2;
            g_skipFlatOnce = true;
        }
        else if (resetup)
        {
            // (2026-12-20, merged to master: the alternating-eye switch is gone -- two views set up again as two views here: the
            // second view lost, the method block's re-setups go through the frame-sequential branches above.)
            // ALTERNATING EYE SWITCHED: set up again next frame. Until then the main view keeps the eye's size (the left
            // half, modes 4), so the pool hands back the eye's targets instead of building a set at another size (the
            // 12:49:27 spike was this switch); that frame isn't shown (FRAME LAYOUT).
            // (2026-12-18, ROW TRIM) The size the NEXT set-up renders at: the trimmed left rectangle when it will be two
            // views with the trim on (the k its first frame update computes from the same eyes and output), else the whole
            // left half as before. (AER <-> two views now changes the eye's size anyway: the pool builds a set once there.)
            // (2026-12-20, COLUMN TRIM) and the main view's trimmed columns when it will be two views with "Both eyes".
            {
                vr::EyeInfo eyesNow[2];
                float outSize[2] = {};
                const bool twoNext = !settings::AerOn() && vr::GetEyes(eyesNow) && ReadBytes(g_output + kOutputSize, outSize, sizeof(outSize));
                const bool trimNext = twoNext && settings::kTrimRows;
                int cols[2][2] = {};
                if (twoNext && settings::ProjectionMode() < 2)
                    TrimColumnsFor(eyesNow, outSize[0] * 0.5f, settings::kTrimColumns, cols);
                float rect[4];
                EyeRectCols(0.0f, cols[0][0], cols[0][1], trimNext ? TrimRowsFor(eyesNow, outSize[1], nullptr) : 0, outSize[0], outSize[1], rect);
                WriteBytes(g_main + kViewRect, rect, sizeof(rect));
            }
            g_layoutSkipNext = true;
            g_resetupPending = 2; // (this frame update and the next: FinishResetup)
            g_skipFlatOnce = true;
        }
        else
        {
            SetRect(g_main, 0.0f, 1.0f);
            Write(g_main + kViewMode, g_savedMainMode);
            Write(g_scene + 0x1B4, g_savedSceneMode);
        }
        Write(g_main + kViewAspectScale, g_savedAspectScale);
        WriteBytes(g_main + kViewOffCenter, g_savedOffCenter, sizeof(g_savedOffCenter));
        Write(g_main + kViewMinAspect, g_savedMinAspect);
        if (!resetup)
            FlatViewRect(true);
        GuardedUpdateMatrices(g_main, g_main);
    }
    else
        g_view2 = 0; // its output went away with it; not ours to touch any more
    g_cameraStale.store(false);
    // (2026-12-18, the row-trim review) The views' frustum and the row trim end with stereo, here, not 250 ms later: the
    // teardown has just given the main view the game's centred projection back, and ViewFrustum / RowTrim stayed live on the
    // last frame update's timestamp, so the flat frames of that window got the stereo-only fixes -- the AO copy's off-centre
    // literals (nvg.cpp SsbcShader), the NVG lens circles' trimmed frame (nvgcut.cpp), the HUD's shared shift, VRS's axis.
    // The next frame update after a set-up publishes them again (a re-setup: the frame between isn't shown).
    g_rowTrimFrac.store(0.0f, std::memory_order_relaxed);
    g_colTrimOn.store(false, std::memory_order_relaxed); // (2026-12-20, COLUMN TRIM: the same)
    g_viewFrustumAt.store(0, std::memory_order_relaxed);
    g_setup = false;
    g_setupFseq = false; // (FRAME-SEQUENTIAL)
    g_setupFseqBoth = false; // (FRAME-SEQUENTIAL, BOTH EYES PER FRAME)
    if (g_setupMethod == settings::kStereoMethodFrameSeq || g_setupMethod == settings::kStereoMethodFrameSeqBoth)
        g_setupMethod = 0;
    g_viewFrustumFull.store(false, std::memory_order_relaxed);
    crashlog::SetNote("stereo off");
    BPVR_LOG("stereo off (%s)", why);
}

// RECENTRE AT STEREO START (above; 2026-12-19 a function of its own, for FRAME-SEQUENTIAL's set-up too -- the block as it was in
// SetupLocked): the reference kept, or taken again at the first head pose. Under g_stateMutex, at a set-up.
void RecentreAtStereoStart()
{
    const unsigned playerGen = PlayerGeneration();
    const char* why = nullptr;
    if (!g_haveRef)
        why = "the first stereo start";
    else if (g_resetupPending > 0)
        why = nullptr; // (a re-setup in the middle of play: never a recentre)
    else if (playerGen != g_refPlayerGen)
        why = "the player changed";
    else if (g_refVrLost)
        why = "SteamVR connected again";
    else if (settings::kRecenterOnMenuExit)
        why = "Recenter + standing height after menus";
    if (why)
        g_haveRef = false;
    if (g_resetupPending <= 0)
        g_refVrLost = false;
    BPVR_LOG("stereo start: %s%s", why ? "recentre at the first head pose: " : "the room's forward and centre kept (no recentre)",
             why ? why : "");
}

// FRAME-SEQUENTIAL (2026-12-19; user: "Build it so the split screen call path is completely disabled and we get two render targets,
// one for each eye, at the game's native 4k resolution. There should be no element of the split screen code from the engine tainting
// the pipeline"; spec fseq/spec.md; settings::kStereoMethod 2)
// What: stereo with the game's own main view alone on the main output, in the game's own viewport mode and rectangle. Never here:
// CreateView, AddView, SetCamera, SceneRendererFirstInit, a view mode (+0x10), scene mode (+0x1B4), rectangle (+0xA4), skip (+0x92)
// or primary write, our second output (O2), SetOutputSize. One eye a frame -- AER's alternation and pairs (UpdateEyesLocked) --
// each written into the main view with its exact projection against the whole back buffer's pixel aspect (camera / projection
// fields only: +0x44 vFOV, +0x38 aspect scale, +0x48 / +0x4C off-centre, +0xACC min aspect, +0x30 near, the pose blocks), then the
// one existing UpdateMatrices on the main view. At Present the back buffer -- that eye, whole -- is copied into the eye's own
// texture, and a finished pair goes to SteamVR as two textures (vr_runtime.cpp PublishEyes / PublishFramePair / SubmitHeld). The
// swap chain is at the window's size when the session starts in this method (settings.cpp Load: the render scale isn't applied).
// How verified: not yet live (the "stereo ON (frame-sequential" line, the 10 s "frame-sequential" lines).
// Under g_stateMutex; data reads and our own bookkeeping (the only writes: our own leftovers taken back -- a second view of ours
// still listed, FLAT AT WINDOW SIZE's or a re-setup's mode 4 / rectangle). False = not now (tried again next frame).
bool SetupFrameSeqLocked(const GateInputs& gate, uintptr_t output, uintptr_t main, uintptr_t scene, uintptr_t views, unsigned short count)
{
    (void)gate;
    static unsigned long long nextLog = 0;
    const unsigned long long now = GetTickCount64();
    // (2026-12-19 review: started in a session launched at render scale over 1 -- the shipped default is 2.0 -- each eye rendered the
    // whole enlarged output, 7680x4320 a frame, with SyncOutputSize keeping the output at that size: not the game's native 4K the
    // user asked for, and any timing taken that way would mislead.) The render scale is latched at startup (settings.cpp Load leaves
    // it at 1.0 only when the session STARTS in this method), so in an enlarged session frame-sequential doesn't start: stereo stays
    // flat with the dashboard note and a log line saying to restart. Likewise after the right-eye textures failed (g_fseqOff).
    // (2026-12-23, RESOLUTION FROM STEAMVR'S REQUEST, settings.h: the "render scale latched over 1" refusal is gone -- the buffer is
    // sized for the latched Stereo method itself (frame-sequential: one eye, SteamVR's per-eye size), and a session can only set up
    // the method it was launched in (STEREO METHOD LATCHED AT LAUNCH), so a two-view-sized buffer never reaches here.)
    if (g_fseqOff)
    {
        snprintf(settings::gStereoMethodNote, sizeof(settings::gStereoMethodNote), "AER / Stereo off: %s", g_fseqOff); // (2026-12-23: method names)
        if (now >= nextLog)
        {
            nextLog = now + 30000;
            BPVR_ERROR("frame-sequential not started: %s -- stereo stays flat; choose another Stereo method", g_fseqOff);
        }
        return false;
    }
    // Our second view left on the main output by an earlier set-up (every teardown takes it out: defensive) -- taken out, never added
    // again while this method is on.
    uintptr_t listed = 0;
    if (count == 2 && g_view2 && Read(views + 8, &listed) && listed == g_view2)
    {
        Write<unsigned short>(output + kOutputCount, 1);
        if (g_view2Primary)
        {
            int primaries = 0;
            if (Read(output + 0x58, &primaries) && primaries > 0)
                Write(output + 0x58, primaries - 1);
            g_view2Primary = false;
        }
        BPVR_LOG("frame-sequential: our second view %p was still on the main output: taken out", reinterpret_cast<void*>(g_view2));
        if (!Read(output + kOutputCount, &count))
            return false;
    }
    if (count != 1)
    {
        if (now >= nextLog)
        {
            nextLog = now + 5000;
            BPVR_LOG("frame-sequential waits: main output has %u views (needs exactly the game's own one)", count);
        }
        return false;
    }
    // Our own split-screen writes undone first: FLAT AT WINDOW SIZE's (an enlarged session only), and -- the method switched in the
    // frame between a re-setup's teardown and this set-up -- the eye rectangle / modes 4 a two-view teardown kept for its re-setup
    // (g_resetupPending: the saved modes are the game's then, kept from that set-up).
    FlatRelease(main, scene);
    if (g_resetupPending > 0 && main == g_main && scene == g_scene)
    {
        int vm = 0, sm = 0;
        Read(main + kViewMode, &vm);
        Read(scene + 0x1B4, &sm);
        if (vm != g_savedMainMode || sm != g_savedSceneMode)
        {
            SetRect(main, 0.0f, 1.0f, 1.0f);
            Write(main + kViewMode, g_savedMainMode);
            Write(scene + 0x1B4, g_savedSceneMode);
            BPVR_LOG("frame-sequential: a re-setup's split-screen modes (%d / %d) left on the main view: the game's %d / %d and the whole output back",
                     vm, sm, g_savedMainMode, g_savedSceneMode);
        }
    }
    else
    {
        // Reads only (a later two-view set-up after a re-setup keeps these: the game's).
        Read(main + kViewMode, &g_savedMainMode);
        Read(scene + 0x1B4, &g_savedSceneMode);
    }
    Read(main + kViewAspectScale, &g_savedAspectScale);
    ReadBytes(main + kViewOffCenter, g_savedOffCenter, sizeof(g_savedOffCenter));
    Read(main + kViewMinAspect, &g_savedMinAspect);
    // (g_view2 is left as it is: a view of an earlier set-up this session, in no output -- never written, never handed to the engine
    // or to anyone (Views) while this method is on.)
    // FRAME-SEQUENTIAL, BOTH EYES PER FRAME (2026-12-20; user: "For frame sequential can you easily add both eyes rendered in the same
    // frame? That was my original intention. But frame sequential AER performs better than two view AER by nearly 10 fps";
    // settings::kStereoMethod 3)
    // What: the main view above stays exactly frame-sequential's -- the game's own modes and rectangle, alone on the main output, the
    // whole buffer -- and renders the LEFT eye every frame; the RIGHT eye's view renders every frame alone in our off-screen output O2
    // (two images' machinery as it is: CreateOutput GRB.exe+60C200 once per level, parked / re-made as there), O2 the main output's
    // size exactly, the view filling it (its own scene's mode 4 with the whole rectangle, as in two images), primary 0, the main view's
    // camera handle. Both views get their exact eye frustum and the same head pose each frame (UpdateEyesLocked's two-view jobs).
    // At Present the back buffer is the left eye and O2's image the right (vr_runtime.cpp BeginBothEyes / PublishEyes), submitted as
    // two textures as frame-sequential does. Not one eye a frame (AerOn() false). If O2 can't be had (two images' Failed -- made 4 times,
    // a fault, its image unusable), frame-sequential one eye a frame instead, logged (settings::gFseqBothFallback).
    // Engine calls, all two images' own: CreateView (once, our view), CreateOutput (once per level), SetOutputSize, AddView, SetCamera
    // (+ UpdateMatrices), the scene renderer's first-time setup (once per view) -- at the set-up; per frame UpdateMatrices on both views.
    // How verified: build only (the "stereo ON (frame-sequential, both eyes per frame" line, the 10 s lines).
    bool both = settings::FrameSeqBothWanted();
    const char* bothOff = nullptr;
    bool camReapplied = false, firstInit = false, initBefore = false;
    if (both)
    {
        float outSize[2] = {};
        if (!ReadBytes(output + kOutputSize, outSize, sizeof(outSize)) || !(outSize[0] >= 128.0f) || !(outSize[1] >= 64.0f))
            return false;
        // O2 = the main output's size exactly: the right eye renders the same pixels the left does.
        const int o2w = static_cast<int>(outSize[0] + 0.5f), o2h = static_cast<int>(outSize[1] + 0.5f);
        if (g_o2State == O2State::Failed)
            bothOff = g_o2FailWhy;
        else if (g_view2 == 0 && !GuardedCreateView(&g_view2))
        {
            g_view2 = 0;
            FailTwoImages("creating our second view faulted");
            bothOff = g_o2FailWhy;
        }
        else if (!EnsureO2(o2w, o2h, output))
        {
            if (g_o2State != O2State::Failed)
                return false; // (not now: tried again next frame)
            bothOff = g_o2FailWhy;
        }
        if (bothOff)
            both = false;
        else
        {
            // The right eye's view: the main view's parameters and pose to start from, the whole of O2, not primary, never skipped.
            unsigned char params[0x18], pose[0xA0];
            ReadBytes(main + kViewNearFarFov, params, sizeof(params));
            ReadBytes(main + kViewPose, pose, sizeof(pose));
            WriteBytes(g_view2 + kViewNearFarFov, params, sizeof(params));
            WriteBytes(g_view2 + kViewPose, pose, sizeof(pose));
            Write<uintptr_t>(g_view2 + kViewFollow, 0);
            Write(g_view2 + kViewMode, 4);
            SetRect(g_view2, 0.0f, 1.0f, 1.0f);
            g_view2Primary = false;
            Write<unsigned char>(g_view2 + kViewPrimary, 0);
            Write<unsigned char>(g_view2 + kViewSkip, 0);
            // (O2's view count is 0 here, as in two images: a new O2 has none; EnsureO2 forgets a parked one that has views.)
            if (!GuardedAddView(g_o2, g_view2, main + kViewHandle))
            {
                BPVR_ERROR("stereo: AddView of the second view on O2 FAILED (frame-sequential both eyes): stereo off for this session");
                Write<unsigned short>(g_o2 + kOutputCount, 0);
                if (GuardedSetOutputSize(g_o2, 0.0f, 0.0f))
                    g_o2W = g_o2H = 0;
                if (!GuardedSetCamera(main, main + kViewHandle))
                    BPVR_ERROR("frame-sequential both eyes: re-applying the main view's camera after the failed AddView faulted too");
                g_disabled = true;
                return false;
            }
            // (two images, spec 0.3) AddView's SetCamera handed the camera component O2's post-FX block: the main view's own back.
            camReapplied = GuardedSetCamera(main, main + kViewHandle);
            if (!camReapplied)
                BPVR_ERROR("frame-sequential both eyes: re-applying the main view's camera faulted (carrying on: the right eye's post binding stays)");
            initBefore = g_view2InitDoneFor == g_view2;
            if (!initBefore)
            {
                firstInit = GuardedSceneRendererFirstInit(g_view2);
                g_view2InitDoneFor = g_view2;
            }
        }
    }
    const bool bothWanted = settings::FrameSeqBothWanted();
    if (bothWanted && !both)
        BPVR_LOG("frame-sequential both eyes: our second output isn't available (%s) -- frame-sequential one eye a frame instead", bothOff ? bothOff : "-");
    settings::gFseqBothFallback = bothWanted && !both; // (AerOn follows: one eye a frame)
    g_main = main;
    g_output = output;
    g_scene = scene;
    g_setup = true;
    g_setupFseq = true;
    g_setupFseqBoth = both;
    g_setupTwoImages = both; // (BOTH EYES: O2 is live -- parked at the teardown, re-checked every frame, as two images')
    g_setupMethod = both ? settings::kStereoMethodFrameSeqBoth : settings::kStereoMethodFrameSeq;
    if (both)
        g_o2State = O2State::Live;
    RecentreAtStereoStart();
    ++g_setupCount; // (AER PAIR RESET: a fresh left eye first)
    crashlog::SetNote("stereo on");
    // The dashboard note and THE SET-UP LINE: what is in force, read back, and what was not done.
    // (2026-12-23, RESOLUTION FROM STEAMVR'S REQUEST: no "render scale latched over 1" case any more -- the buffer is the eye size
    // this session was sized at; the note says where that came from, settings::gResolutionNote)
    float outSize[2] = {}, rect[4] = {};
    int vm = -1, sm = -1;
    ReadBytes(output + kOutputSize, outSize, sizeof(outSize));
    ReadBytes(main + kViewRect, rect, sizeof(rect));
    Read(main + kViewMode, &vm);
    Read(scene + 0x1B4, &sm);
    unsigned bw = g_backBufferW.load(), bh = g_backBufferH.load();
    if (!bw || !bh)
    {
        bw = static_cast<unsigned>(outSize[0] + 0.5f);
        bh = static_cast<unsigned>(outSize[1] + 0.5f);
    }
    if (both)
    {
        // FRAME-SEQUENTIAL, BOTH EYES PER FRAME (above): THE SET-UP LINE -- the main output's view, modes and rectangle read back (the
        // game's), O2's view count, size and first view read back.
        unsigned short o2Views = 0, mainViews = 0;
        uintptr_t o2List = 0, o2First = 0;
        float o2Size[2] = {};
        Read(g_o2 + kOutputCount, &o2Views);
        if (Read(g_o2 + kOutputViews, &o2List) && o2List)
            Read(o2List, &o2First);
        ReadBytes(g_o2 + kOutputSize, o2Size, sizeof(o2Size));
        Read(output + kOutputCount, &mainViews);
        snprintf(settings::gStereoMethodNote, sizeof(settings::gStereoMethodNote), "Stereo: %ux%u each eye (O2 %.0fx%.0f)", bw, bh, // (2026-12-23: method names)
                 o2Size[0], o2Size[1]);
        BPVR_LOG("stereo ON (frame-sequential, both eyes per frame): LEFT eye = main view %p alone on output %p (%u view, output %.0fx%.0f, "
                 "view mode %d, scene mode %d, rect %.3f %.3f %.3f %.3f -- the game's: no mode 4, no rect, no second view there); RIGHT eye = "
                 "our second view %p alone on O2 %p (%u view, first %p, %.0fx%.0f, primary 0, the main view's camera); both eyes every frame "
                 "from one pose, %ux%u each (resolution: %s); AddView ok, main camera re-applied %s, first-time setup %s",
                 reinterpret_cast<void*>(main), reinterpret_cast<void*>(output), mainViews, outSize[0], outSize[1], vm, sm, rect[0], rect[1],
                 rect[2], rect[3], reinterpret_cast<void*>(g_view2), reinterpret_cast<void*>(g_o2), o2Views, reinterpret_cast<void*>(o2First),
                 o2Size[0], o2Size[1], bw, bh, settings::gResolutionNote,
                 camReapplied ? "ok" : "FAULTED", initBefore ? "done before" : firstInit ? "run" : "FAULTED");
        return true;
    }
    if (bothWanted) // (FRAME-SEQUENTIAL, BOTH EYES PER FRAME, 2026-12-20: fell back, above)
        snprintf(settings::gStereoMethodNote, sizeof(settings::gStereoMethodNote), "Stereo off (%s): AER used, %ux%u", // (2026-12-23: method names)
                 bothOff ? bothOff : "-", bw, bh);
    else if (settings::VulkanHost()) // (VULKAN HOST, feature/vulkan 2026-12-30: what this build runs, with the eye size)
        snprintf(settings::gStereoMethodNote, sizeof(settings::gStereoMethodNote), "AER: %ux%u an eye -- Vulkan build: AER only; the Direct3D 11 features are off",
                 bw, bh);
    else
        snprintf(settings::gStereoMethodNote, sizeof(settings::gStereoMethodNote), "AER: %ux%u an eye", bw, bh); // (2026-12-23: method names)
    char res[128] = "", second[64] = "none created this session";
    snprintf(res, sizeof(res), "%s", settings::gResolutionNote);
    if (g_view2)
        snprintf(second, sizeof(second), "an earlier one %p kept out of every output", reinterpret_cast<void*>(g_view2));
    BPVR_LOG("stereo ON (frame-sequential, no split screen): main view %p alone on output %p (%u view, output %.0fx%.0f); one eye a frame at %ux%u "
             "(%s). NOT done: no second view (%s), no mode 4 (view mode %d, scene mode %d -- the game's), no rect (%.3f %.3f %.3f %.3f -- the "
             "game's), no second output (O2 %s)",
             reinterpret_cast<void*>(main), reinterpret_cast<void*>(output), count, outSize[0], outSize[1], bw, bh, res, second, vm, sm, rect[0],
             rect[1], rect[2], rect[3], g_o2 ? "parked from earlier" : "none");
    // (2026-12-19 review: AerOn() is true in this method, so AER's one-view-a-frame extras run too -- for an A/B against two views the
    // readback waits are named here; the readback 10 s line counts them.)
    BPVR_LOG("frame-sequential: AER's per-eye handling on (as in alternating eye): GPU readback waits up to %.1f ms each (readback 10 s line), "
             "per-eye TAA / DLSS / motion vectors, the AER HUD scale",
             settings::kReadbackWaitMaxMs);
    return true;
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
    // FRAME-SEQUENTIAL (above, 2026-12-19): the game's main view alone -- before anything of the split-screen set-up (no CreateView).
    if (settings::FrameSeqWanted())
        return SetupFrameSeqLocked(gate, output, main, scene, views, count);
    // (2026-12-20, merged to master; user: "I would like to remove the two view AER and the two image (experimental), and merge in the
    // sequential frame rendering to master": two images' set-up -- the right eye alone in O2 -- removed from here; two views only.)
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
    if (g_resetupPending <= 0) // (after an alternating-eye switch the modes were kept at 4: the saved ones stay the game's)
    {
        Read(main + kViewMode, &g_savedMainMode);
        Read(scene + 0x1B4, &g_savedSceneMode);
    }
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
    {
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
    }
    // The scene renderer's first-time setup for the second view, once per view (without it the pause menu crashed).
    // (2026-12-20: the view it ran for is kept at namespace scope -- frame-sequential both eyes adds the same view)
    uintptr_t& initDoneFor = g_view2InitDoneFor;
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
    // What this set-up is, and the dashboard note. (2026-12-20, merged to master: two views only here -- two images removed.)
    g_setupTwoImages = false;
    g_setupMethod = 0;
    {
        // (FRAME-SEQUENTIAL, 2026-12-19 review: a session launched in frame-sequential latched render scale 1.0 -- two views here then
        // render each eye at half the window's width; said in the note so the comparison isn't misread)
        // (2026-12-23, RESOLUTION FROM STEAMVR'S REQUEST: no render-scale mismatch case any more -- the buffer was sized for this
        // method at launch; the resolution row says from what)
        // (VULKAN HOST, feature/vulkan 2026-12-30: the Vulkan build targets AER -- two views would run there untested, without the
        // headlight null skip and every Direct3D 11 fix; the note says so)
        if (settings::VulkanHost())
            snprintf(settings::gStereoMethodNote, sizeof(settings::gStereoMethodNote), "Splitscreen Stereo -- untested in the Vulkan build (AER only)");
        else
            snprintf(settings::gStereoMethodNote, sizeof(settings::gStereoMethodNote), "Splitscreen Stereo"); // (2026-12-23: method names)
    }
    RecentreAtStereoStart(); // RECENTRE AT STEREO START (above): the reference kept, or taken again at the first head pose.
    ++g_setupCount; // (AER PAIR RESET)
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
    e.seq = g_layoutSeq + 1; // (FRAME LAYOUT: this frame update -- g_layoutSeq counts the finished ones)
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

// AER PAIR POSITION (settings::kAerPairPosition, 2026-12-17; wf5 aerImage fix 2 with its check). The two eyes of a pair are
// rendered one game frame apart (17-35 ms) and submitted with ONE pose (the left frame's): the right eye reuses the left
// frame's rotation, but its position is this frame's eyes' centre (anchor + head offset: the Head bone in First Person Head
// Bone, the head point / game camera in the other profiles). Whatever the head point did between the two frames -- the head /
// IK settling, the character walking -- is added to the IPD, and rotation-only reprojection can't take it out.
//  - Measured (always, in AER): the right eye's centre against the left frame's (its "IPD point" -- the same eye offset turned
//    with this frame's rotation applies to both), split into the character's own movement (player entity +0x20 between the two
//    frames) and the rest (head / IK), the vertical part separately. Every 10 s (Event for the first 30 lines, then Detail).
//  - "Head held (body moves)" (1): the right eye = the left frame's centre + the character's movement since + its own eye
//    offset. Only the view position and stamp.camPos (the caller); the hands, the IK, SetEyeWorld and the head point stay on
//    the real head. Not in a scene view (its camera can cut between the two frames), and not across a teleport (the character
//    or the eyes over 5 m in one frame) or when the head / IK part is over 30 cm: the eye keeps its own frame then.
//  (The old hold of the left frame's WHOLE anchor -- kAerHoldPairPosition -- was tested and removed 2026-11-29: the head mesh
//  drifted from the right eye while moving. It is not offered again.)
struct AerPairLeft
{
    uint64_t pair = 0;
    bool valid = false, havePlayer = false;
    double centre[3] = {}, player[3] = {};
};
AerPairLeft g_aerPairLeft;

void AerPairStep(int eye, uint64_t pair, const double anchor[3], const Vec3& headOffset, const Vec3& eyeVec, double pos[3])
{
    static int pairs = 0, held = 0, kept = 0, lines = 0;
    static double sumErr = 0.0, maxErr = 0.0, sumMove = 0.0, sumIk = 0.0, sumVert = 0.0;
    static unsigned long long logAt = 0;
    const double centre[3] = {anchor[0] + headOffset.x, anchor[1] + headOffset.y, anchor[2] + headOffset.z};
    double player[3] = {};
    const GateInputs gate = ReadGate();
    const bool havePlayer = gate.localPlayer && ReadBytes(gate.localPlayer + 0x20, player, sizeof(player));
    if (eye == 0)
    {
        g_aerPairLeft.pair = pair;
        g_aerPairLeft.valid = !settings::gSceneView;
        g_aerPairLeft.havePlayer = havePlayer;
        memcpy(g_aerPairLeft.centre, centre, sizeof(centre));
        memcpy(g_aerPairLeft.player, player, sizeof(player));
    }
    else if (g_aerPairLeft.valid && g_aerPairLeft.pair == pair && !settings::gSceneView)
    {
        const AerPairLeft& L = g_aerPairLeft;
        const bool move = havePlayer && L.havePlayer;
        double d[3], m[3], r[3];
        for (int k = 0; k < 3; ++k)
        {
            d[k] = centre[k] - L.centre[k];
            m[k] = move ? player[k] - L.player[k] : 0.0;
            r[k] = d[k] - m[k];
        }
        const double err = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        const double mv = std::sqrt(m[0] * m[0] + m[1] * m[1] + m[2] * m[2]);
        const double ik = std::sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]);
        const bool sane = mv < 5.0 && err < 5.0; // (a teleport / respawn: not a pair to measure or hold)
        if (sane)
        {
            ++pairs;
            sumErr += err;
            maxErr = std::fmax(maxErr, err);
            sumMove += mv;
            sumIk += ik;
            sumVert += std::fabs(d[2]);
        }
        if (settings::kAerPairPosition == 1)
        {
            if (move && sane && ik < 0.3)
            {
                pos[0] = L.centre[0] + m[0] + eyeVec.x;
                pos[1] = L.centre[1] + m[1] + eyeVec.y;
                pos[2] = L.centre[2] + m[2] + eyeVec.z;
                ++held;
            }
            else
                ++kept;
        }
    }
    const unsigned long long now = GetTickCount64();
    if (!logAt)
        logAt = now + 10000;
    if (now < logAt)
        return;
    logAt = now + 10000;
    if (pairs > 0 || held > 0 || kept > 0)
    {
        const double n = pairs > 0 ? pairs : 1;
        if (lines < 1000)
        {
            ++lines;
            char mode[96];
            if (settings::kAerPairPosition == 1)
                snprintf(mode, sizeof(mode), "head held in %d pairs, own frame kept in %d", held, kept);
            else
                snprintf(mode, sizeof(mode), "own frame");
            BPVR_LOG_AT(lines <= 30 ? LogLevel::Event : LogLevel::Detail,
                        "alternating eye pairs (10 s): %d pairs; the right eye %.1f mm avg / %.1f max off its IPD point (character movement %.1f mm, "
                        "head / IK %.1f mm, vertical %.1f mm); AER pair position: %s%s",
                        pairs, sumErr / n * 1000.0, maxErr * 1000.0, sumMove / n * 1000.0, sumIk / n * 1000.0, sumVert / n * 1000.0, mode,
                        lines == 1000 ? " -- the last of these lines this session" : "");
        }
        snprintf(settings::gAerPairNote, sizeof(settings::gAerPairNote), "right eye %.1f mm off (head / IK %.1f mm)", sumErr / n * 1000.0,
                 sumIk / n * 1000.0);
    }
    pairs = held = kept = 0;
    sumErr = maxErr = sumMove = sumIk = sumVert = 0.0;
}

// Under g_stateMutex, stereo set up: both eyes' poses and the FOV.
void UpdateEyesLocked()
{
    perf::Scope frameTiming(perf::kView); // (FRAME TIMING)
    ScopeSkipUnlessRan scopeSkipGuard;    // SCOPE RENDER (2026-12-24): view3 skipped on every return that misses ScopeRenderFrameLocked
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
    // FRAME-SEQUENTIAL (2026-12-19; SetupFrameSeqLocked): the eye is the whole frame -- the main view's own pixel rectangle from the
    // last UpdateMatrices (+0xCC / +0xD0; the game's mode fills the output), else the output's -- not a half.
    const bool fseq = g_setupFseq;
    // FRAME-SEQUENTIAL, BOTH EYES PER FRAME (2026-12-20; SetupFrameSeqLocked): the main view = the left eye whole as above, and the
    // right eye's view in O2 (the main output's size: the same pixel aspect) -- both every frame, two-view's jobs, not one eye a frame.
    const bool both = fseq && g_setupFseqBoth;
    float eyeAspect = size[1] > 0.0f ? size[0] * 0.5f / size[1] : 1.0f;
    if (fseq)
    {
        float px[2] = {};
        if (ReadBytes(g_main + 0xCC, px, sizeof(px)) && px[0] >= 1.0f && px[1] >= 1.0f)
        {
            eyeAspect = px[0] / px[1];
            // (2026-12-19 review: the projection follows the view's pixel rectangle while PublishEyes copies and SubmitHeld submits
            // the WHOLE back buffer -- the same thing only while the game's mode fills the output, which is all that has been seen.
            // A view in a sub-rectangle of its own -- a letterboxed scene, say -- would be submitted squashed.) Reads only: logged
            // whenever the pixel rectangle isn't the output's, so a squashed headset image can be told from this line.
            static unsigned long long nextMismatchLog = 0;
            static int mismatchLines = 0;
            if ((std::fabs(px[0] - size[0]) > 1.0f || std::fabs(px[1] - size[1]) > 1.0f) && size[0] >= 1.0f && mismatchLines < 60)
            {
                const unsigned long long nowMs = GetTickCount64();
                if (nowMs >= nextMismatchLog)
                {
                    nextMismatchLog = nowMs + 5000;
                    ++mismatchLines;
                    BPVR_LOG("frame-sequential: the main view renders %.0fx%.0f, not the output's %.0fx%.0f -- the eye's image is submitted "
                             "as the whole frame (squashed in the headset while this lasts)",
                             px[0], px[1], size[0], size[1]);
                }
            }
        }
        else
            eyeAspect = size[1] > 0.0f ? size[0] / size[1] : 1.0f;
    }

    vr::HeadSample head;
    vr::EyeInfo eyes[2];
    vr::FrameStamp stamp;
    const bool haveHead = vr::LatestHead(&head) && vr::GetEyes(eyes);
    const long long fsNow = perf::Now(); // FRAME SYNTHESIS (fs.h, 2026-12-19): this frame callback's time, into the stamp
    if (!haveHead && fseq)
    {
        // FRAME-SEQUENTIAL (above): no head pose yet -- the main view on the game camera, nothing else touched; the frame isn't shown
        // (PublishEyes drops a full-frame stamp without an eye). (BOTH EYES PER FRAME, 2026-12-20: O2's view on the game camera too, as
        // two views do; the stamp isn't a both-eyes one, so it is dropped the same way.)
        if (both)
        {
            WriteViewPose(g_view2, cam.pos, cam.right, cam.forward, cam.up);
            GuardedUpdateMatrices(g_main, g_view2);
        }
        else
            GuardedUpdateMatrices1(g_main);
        stamp.stereo = true;
        stamp.fullFrame = true;
        stamp.eye = -1;
        PushStamp(stamp);
        return;
    }
    if (!haveHead)
    {
        // No head pose yet: both eyes on the game camera.
        WriteViewPose(g_view2, cam.pos, cam.right, cam.forward, cam.up);
        GuardedUpdateMatrices(g_main, g_view2);
        stamp.stereo = true;
        // ROW TRIM (2026-12-18): while the views still hold a trimmed rectangle (an earlier frame update's -- a set-up writes
        // whole halves), the rows above it are stale: the last real half-extents go into the stamp so the worker crops each
        // eye's tangents (all inside the rectangle) instead of submitting the whole half, stale band included.
        // (2026-12-20, COLUMN TRIM: the same while either view's rectangle leaves columns of its half out -- the main view's
        // narrower than the half, the second view's starting right of the middle -- the stale columns beside it.)
        float mainRect[4] = {}, rect2[4] = {};
        const bool haveMainRect = ReadBytes(g_main + kViewRect, mainRect, sizeof(mainRect));
        const bool colsTrimmed = !g_aerSkipping && ((haveMainRect && mainRect[2] < 0.5f) ||
                                                    (ReadBytes(g_view2 + kViewRect, rect2, sizeof(rect2)) && rect2[0] > 0.5f)); // (AER: the second view is idle)
        if (g_trimHalfH > 0.0f && g_trimHalfV > 0.0f && ((haveMainRect && mainRect[1] > 0.0f) || colsTrimmed))
        {
            stamp.tanHalfH = g_trimHalfH;
            stamp.tanHalfV = g_trimHalfV;
        }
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
        // (HEAD HEIGHT VS PITCH, 2026-12-17: the level-look eye height, not the raw headset height -- pressed looking 15 deg
        // down it was ~3 cm low, and the view and the hips with it)
        const float level = LevelEyeHeight(hmd);
        settings::kStandingHeightCm = std::round(level * 200.0f) * 0.5f;
        // (2026-12-14, the review: the auto estimate below wasn't told, so in this same frame it replaced the button's value
        // with its own -- 103.5 cm at 16:25:03, wrong for ~10 s -- and saved the file a second time.)
        g_autoStandEst = level;
        g_autoStandReset = true;  // (its bins start over from this value)
        g_hbHeightCreep = 0.0f;   // (SLOW HEIGHT RE-CENTRE: the height is taken again)
        g_hbHeightCheckUntil = GetTickCount64() + 10000; // (HEAD HEIGHT CHECK)
        g_autoStandSave = GetTickCount64();
        settings::SaveNow();
        const Vec3 hf0 = ForwardOf(hmd.rotation);
        BPVR_LOG("head base: standing eye height set to %.1f cm (level look; raw %.1f, pitch %+.0f)%s", settings::kStandingHeightCm,
                 hmd.position.z * 100.0f, std::asin(std::clamp(hf0.z, -1.0f, 1.0f)) * 57.2958f,
                 level < 0.6f ? " -- that's low for standing: the tracking space may be seated (its origin at the seated head)" : "");
    }
    bool recentredNow = false; // (BODY FOLLOWS EPISODES: a follow ended by it says so)
    bool fsScene = false, fsTeleport = false; // (FRAME SYNTHESIS: this callback's scene / position snap, into the stamp's fsFlags)
    // (RECENTRE AT STEREO START, 2026-12-15: the press is read every frame -- behind `!g_haveRef ||` it stayed pending through
    // the first frame's recentre and recentred again at the next.)
    const bool recenterPress = vr::ConsumeRecenter();
    if (!g_haveRef || recenterPress)
    {
        g_refYaw = hmdYaw;
        g_refPos = hmd.position;
        g_refTilt = NormalizeQ(Mul(FromAxisAngle(V3(0.0f, 0.0f, 1.0f), -hmdYaw), hmd.rotation)); // (HEAD BONE PIVOT REFERENCE)
        g_haveRef = true;
        g_refPlayerGen = PlayerGeneration(); // (RECENTRE AT STEREO START: a new player takes a new reference)
        recentredNow = true;
        BPVR_LOG("recentred: headset yaw %.1f deg, %.1f cm above the floor (%s)", hmdYaw * 57.2958f, hmd.position.z * 100.0f,
                 settings::kStandingHeightCm > 0.0f ? "the height counts from the standing eye height" : "the height counts from here");
        ResetHeadNeutral(); // the head's animation neutral too (HEAD ROTATION FROM ANIMATION)
        ResetHeadBoneIkNeutral(); // (HEAD BONE BODY IK: the head's neutral against the headset)
        g_hbViewReset = true;     // (HEAD BONE VIEW)
        // (SLOW HEIGHT RE-CENTRE: the recenter is the zero; HEAD HEIGHT CHECK: 10 s of 5 Hz lines from here)
        if (g_hbHeightCreep != 0.0f)
            BPVR_LOG("head height re-centre: cleared by the recenter (it was %+.1f cm)", g_hbHeightCreep * 100.0f);
        g_hbHeightCreep = 0.0f;
        g_hbHeightCheckUntil = GetTickCount64() + 10000;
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
        // Standing height (HEAD HEIGHT VS PITCH, 2026-12-17; the wf5 check: keep the 15 deg gate, replace the tracker). The
        // level-look eye height (LevelEyeHeight) while looking within 15 deg of level with the head still (that height moving
        // under 5 cm/s, smoothed over 0.3 s), averaged into 1 s bins; the estimate = the MEDIAN of the last 21 bins, so one
        // transient -- a look up, a stretch, a rise on the toes -- can't move it, in either direction. A bin more than 5 cm
        // under the estimate (a duck, a crouch or a bend while looking level) is left out (review, below). The button seeds the bins with
        // its own value, three times (about 3 s of weight). Was: the top end of the RAW headset height, rising to a higher
        // one in ~2 s and sinking over ~60 s -- with the pitch arc in it, a look up within the gate raised it in seconds and
        // it stayed up for minutes (the log's creep 89.0 -> 89.5 -> 90.0 cm after one recenter).
        // (2026-12-17 review: a held duck or slouch of 1-15 cm counted as standing -- 11 of 21 still, level seconds ducked behind
        // cover flipped the median to the duck, and the standing height dropped by the whole gap in one step: the view and hips
        // jumped up while the user hadn't moved. Now a bin more than 5 cm under the estimate is left out (a held duck isn't
        // standing; the button is the way to take a lower height), and the height APPLIED moves toward the median by at most
        // 0.5 cm per finished bin -- gradual, so the slow re-centre always absorbs it -- and each step down is logged.)
        float& est = g_autoStandEst;
        unsigned long long& lastSave = g_autoStandSave;
        static float lastLogged = 0.0f;
        static bool stepping = false; // (a move toward the median under way: it goes on in 0.5 cm steps until it gets there)
        static int downLogs = 0;
        constexpr int kStandBins = 21;
        static float bins[kStandBins] = {};
        static int binCount = 0, binNext = 0;
        static float binSum = 0.0f, binTime = 0.0f, lastLevel = 0.0f, levelSpeed = 1.0f;
        static bool haveLastLevel = false;
        const float level = LevelEyeHeight(hmd);
        if (dt > 0.0f)
        {
            if (haveLastLevel)
                levelSpeed += (std::fabs(level - lastLevel) / dt - levelSpeed) * (1.0f - std::exp(-dt / 0.3f));
            lastLevel = level;
            haveLastLevel = true;
        }
        if (g_autoStandReset)
        {
            g_autoStandReset = false;
            stepping = false; // (the button took the height: no move under way)
            binCount = binNext = 0;
            binSum = binTime = 0.0f;
            for (int i = 0; i < 3 && est > 0.3f; ++i)
            {
                bins[binNext] = est;
                binNext = (binNext + 1) % kStandBins;
                binCount = std::min(binCount + 1, kStandBins);
            }
        }
        if (settings::kAutoStandingHeight && dt > 0.0f && std::fabs(hf.z) < 0.26f && hmd.position.z > 0.3f && levelSpeed < 0.05f &&
            (est <= 0.0f || est - level < 0.05f))
        {
            binSum += level * dt;
            binTime += dt;
            if (binTime >= 1.0f)
            {
                bins[binNext] = binSum / binTime;
                binNext = (binNext + 1) % kStandBins;
                binCount = std::min(binCount + 1, kStandBins);
                binSum = binTime = 0.0f;
                float sorted[kStandBins];
                std::copy(bins, bins + binCount, sorted);
                std::sort(sorted, sorted + binCount);
                est = binCount % 2 ? sorted[binCount / 2] : 0.5f * (sorted[binCount / 2 - 1] + sorted[binCount / 2]);
                const float cm = std::round(est * 200.0f) * 0.5f;
                const float gap = cm - settings::kStandingHeightCm;
                // (a move starts at a 1 cm gap, as before, and then goes on in 0.5 cm steps until the median is reached)
                if (std::fabs(gap) < 0.25f)
                    stepping = false;
                else if (std::fabs(gap) >= 1.0f)
                    stepping = true;
                if (stepping)
                {
                    // REVIEW (2026-12-17): at most 0.5 cm per finished bin. No height yet (0): the median is taken as it is --
                    // the height counted from the recenter spot until now, there is nothing to step from.
                    const float applied = settings::kStandingHeightCm > 0.0f ? settings::kStandingHeightCm + std::clamp(gap, -0.5f, 0.5f) : cm;
                    // (SLOW HEIGHT RE-CENTRE on: a small step here is taken out of the re-centre, so the reference height -- standing
                    // + re-centre -- doesn't jump; the re-centre goes on following the head from there. Off: nothing.)
                    const float step = (applied - settings::kStandingHeightCm) * 0.01f;
                    if (HeightRecentreOn() && settings::kStandingHeightCm > 0.0f && std::fabs(step) < 0.03f)
                        g_hbHeightCreep = std::clamp(g_hbHeightCreep - step, -0.10f, 0.10f);
                    const float before = settings::kStandingHeightCm;
                    settings::kStandingHeightCm = applied;
                    if (std::fabs(applied - cm) < 0.25f)
                        stepping = false;
                    if (before > 0.0f && applied < before)
                    {
                        if (downLogs < 300)
                        {
                            ++downLogs;
                            BPVR_LOG("auto standing height: down a step, %.1f -> %.1f cm (the median of %d s of level, still looks: %.1f cm)%s", before,
                                     applied, binCount, cm, downLogs == 300 ? " -- the last of these lines this session" : "");
                        }
                        lastLogged = applied;
                    }
                    else if (std::fabs(applied - lastLogged) >= 2.0f || !stepping)
                    {
                        if (std::fabs(applied - lastLogged) >= 0.25f)
                            BPVR_LOG("auto standing height: %.1f cm (level look; the median of %d s of level, still looks: %.1f cm)", applied, binCount, cm);
                        lastLogged = applied;
                    }
                    if (GetTickCount64() - lastSave > 30000)
                    {
                        lastSave = GetTickCount64();
                        settings::SaveNow();
                    }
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
            // (2026-12-14 evening, HEAD BONE PIVOT REFERENCE: in FIRST PERSON HEAD BONE the creep measured with the other
            // profiles' eye offset -- Eyes forward / above, not the head bone's -- and a fixed yaw while the body IK used the
            // headset's current yaw, so it never saw what the IK leaned for. It now measures exactly what the IK does, so the
            // two agree on where the centre is.)
            if (settings::kHeadBoneView)
                d = Rotate(undoRef, HeadBonePivotDiff(hmd, g_refPos));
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
        // SLOW HEIGHT RE-CENTRE (settings::kHbHeightRecentreS, 2026-12-17; FIRST PERSON HEAD BONE, on foot): the recentre creep's
        // vertical twin. The user asked for a "head deadzone that acts as a height deadzone"; the wf5 check found a dead zone
        // would also hold the VIEW still through small real head movement (it rides the Head bone): a comfort risk. Instead,
        // while the head pivot's height (HeadBonePivotDiff's z: the level-look eye height less the reference) is within 3 cm
        // and still (under 5 cm/s), the reference height follows it over kHbHeightRecentreS seconds -- a persistent small
        // offset (standing a little lower than measured, the neck's own flex on a held look down) fades out, while every
        // quick movement (a nod, a duck, a crouch) stays 1:1. At most 10 cm either way; 0 at each recenter; off = 0 exactly.
        if (!HeightRecentreOn())
        {
            if (g_hbHeightCreep != 0.0f)
                BPVR_LOG("head height re-centre: off -- the reference height is the standing eye height again (it was %+.1f cm)", g_hbHeightCreep * 100.0f);
            g_hbHeightCreep = 0.0f;
        }
        else if (dt > 0.0f && g_haveRef && settings::kHeadBoneIk && vehicle::CurrentPhase() == vehicle::Phase::None && !settings::gSceneView)
        {
            Vec3 rp = g_refPos;
            if (settings::kStandingHeightCm > 0.0f)
                rp.z = settings::kStandingHeightCm * 0.01f;
            rp.z += g_hbHeightCreep;
            const float dz = HeadBonePivotDiff(hmd, rp).z;
            if (std::fabs(dz) < 0.03f && levelSpeed < 0.05f)
            {
                g_hbHeightCreep = std::clamp(g_hbHeightCreep + dz * (1.0f - std::exp(-dt / settings::kHbHeightRecentreS)), -0.10f, 0.10f);
                static float lastLoggedCreep = 0.0f;
                static int creepLogs = 0;
                if (std::fabs(g_hbHeightCreep - lastLoggedCreep) >= 0.01f && creepLogs < 200)
                {
                    ++creepLogs;
                    lastLoggedCreep = g_hbHeightCreep;
                    BPVR_LOG("head height re-centre: the reference height is %+.1f cm on the standing eye height (%.1f cm; follows a still head within 3 cm "
                             "over %.0f s)%s",
                             g_hbHeightCreep * 100.0f, settings::kStandingHeightCm, settings::kHbHeightRecentreS,
                             creepLogs == 200 ? " -- the last of these lines" : "");
                }
            }
        }
    }
    Vec3 refPos = g_refPos;
    if (settings::kStandingHeightCm > 0.0f)
        refPos.z = settings::kStandingHeightCm * 0.01f;
    if (HeightRecentreOn()) // (SLOW HEIGHT RE-CENTRE: FIRST PERSON HEAD BONE only; off, refPos is exactly as before)
        refPos.z += g_hbHeightCreep;
    snprintf(settings::gStandingNote, sizeof(settings::gStandingNote), "headset now %.0f cm, level look %.0f cm%s", hmd.position.z * 100.0f,
             LevelEyeHeight(hmd) * 100.0f, settings::kStandingHeightCm > 0.0f ? "" : "; 0 = recenter's");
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
    // VIEW STEER (viewsteer.h, 2026-12-16; generalised from FOCUS FOLLOW above g_focus): whether a caller turns the view this
    // frame -- the arbiter's winner (the master toggle, each caller's toggle and priority); decided before steering, which it
    // pauses. The focus is the first caller (game.cpp focuswatch requests while the game focuses).
    const unsigned long long focusNow = GetTickCount64();
    bool focusFollow = false; // (a view-steer caller turns W this frame)
    viewsteer::Winner vw;
    {
        FocusFollow& ff = g_focus;
        const GameFocus gf = GameFocusNow();
        const bool want = viewsteer::Pick(&vw);
        const char* who = viewsteer::Name(vw.caller);
        const bool inVehicle = vehicle::CurrentPhase() != vehicle::Phase::None;
        const bool steeredProfile = settings::kCameraFollowsHead || settings::kThirdPersonMode || settings::kHeadBoneView;
        const bool placeOk = !inVehicle && !settings::gSceneView && !settings::gTemporaryProfile && steeredProfile && g_steer.havePrev;
        static int holdLines = 0; // (batch 3 review L5: the per-hold one-time lines, capped per session too)
        if (want && (!ff.hold || vw.caller != ff.caller))
        {
            // (a new hold: none before, or another caller won -- its own one-time lines and time cap)
            if (ff.on && vw.caller != ff.caller && holdLines++ < 300)
                BPVR_LOG("view steer: %s takes over from %s after %.2f s (%.1f deg adopted)", who, viewsteer::Name(ff.caller), (focusNow - ff.since) / 1000.0,
                         ff.adopted * 57.2958f);
            ff.hold = true;
            ff.caller = vw.caller;
            ff.capped = ff.skipLogged = ff.cutLogged = false;
            ff.rateCaps = 0;
            ff.debt = 0.0f;
            if (ff.on)
            {
                ff.since = focusNow; // (the taker's own time cap and totals)
                ff.adopted = 0.0f;
                ff.frames = ff.actionFrames = 0;
            }
        }
        else if (!want)
            ff.hold = false;
        if (want && !placeOk && !ff.skipLogged && !ff.on)
        {
            ff.skipLogged = true;
            static int skipLogs = 0;
            if (skipLogs++ < 40)
                BPVR_LOG("view steer: %s skipped (%s) -- it asks for the view (%s), the view isn't turned with it", who, inVehicle ? "in a vehicle"
                         : settings::gSceneView ? "a scene" : settings::gTemporaryProfile ? "a conversation / cutscene profile"
                         : !steeredProfile ? "the view follows the game camera already (camera follows the head off)" : "no camera yet",
                         vw.req.why);
        }
        const float capS = want ? vw.req.maxSeconds : 0.0f;
        if (ff.on && capS > 0.0f && focusNow - ff.since >= static_cast<unsigned long long>(capS * 1000.0f) && !ff.capped)
        {
            ff.capped = true;
            if (holdLines++ < 300)
                BPVR_LOG("view steer: %s's hold passed %.0f s -- nothing more adopted until it ends", who, capS);
        }
        focusFollow = want && placeOk && !ff.capped;
        const float hsYaw = std::remainder(hmdYaw - g_refYaw, 6.2831853f) * 57.2958f; // (the headset from the recenter's yaw)
        if (focusFollow && !ff.on)
        {
            ff.on = true;
            ff.since = focusNow;
            ff.nextLog = focusNow + 500;
            ff.adopted = 0.0f;
            ff.debt = 0.0f;
            ff.frames = ff.actionFrames = 0;
            ff.source = gf.state;
            ff.afterStage = -1;
            static int startLogs = 0;
            if (startLogs++ < 200)
                BPVR_LOG("view steer: %s on (%s; camera %.1f, W %.1f, the headset %+.1f from the recenter's yaw%s) -- steering paused", who, vw.req.why,
                         camYawRaw * 57.2958f, g_steer.W * 57.2958f, hsYaw, vw.waiting ? "; others waiting" : "");
        }
        else if (!focusFollow && ff.on)
        {
            ff.on = false;
            ff.endAt = focusNow;
            ff.endCam = camYawRaw;
            ff.afterStage = 0;
            static int endLogs = 0;
            if (endLogs++ < 200)
                BPVR_LOG("view steer: %s off after %.2f s (%s): %.1f deg adopted; W %.1f, camera %.1f, the headset %+.1f%s; steering resumes",
                         viewsteer::Name(ff.caller), (focusNow - ff.since) / 1000.0,
                         !settings::kViewSteer ? "the master setting" : !want ? "its request ended / lapsed or its own setting" : ff.capped ? "the time cap" : "a vehicle / scene",
                         ff.adopted * 57.2958f, g_steer.W * 57.2958f, camYawRaw * 57.2958f, hsYaw,
                         ff.caller == viewsteer::kFocus ? (ff.actionFrames ? "; 0x1A9 seen" : "; 0x1A9 not seen") : "");
            ff.debt = 0.0f;
        }
        if (ff.on)
        {
            ++ff.frames;
            if (gf.actionOn)
                ++ff.actionFrames;
        }
        // After the end: what the game camera does (its restore?) -- never adopted; logged at 250 / 500 / 1000 ms.
        if (ff.afterStage >= 0 && !ff.on)
        {
            static const unsigned long long kAt[3] = {250, 500, 1000};
            while (ff.afterStage < 3 && focusNow - ff.endAt >= kAt[ff.afterStage])
                ff.after[ff.afterStage++] = std::remainder(camYawRaw - ff.endCam, 6.2831853f) * 57.2958f;
            if (ff.afterStage >= 3)
            {
                ff.afterStage = -1;
                static int afterLogs = 0;
                if (afterLogs++ < 200)
                    BPVR_LOG("view steer: camera %+.1f / %+.1f / %+.1f deg from %s's end at 250 / 500 / 1000 ms (not followed)", ff.after[0], ff.after[1],
                             ff.after[2], viewsteer::Name(ff.caller));
            }
        }
        else if (ff.on)
            ff.afterStage = -1;
        // The focus's own dashboard note, 4 times a second.
        if (focusNow >= ff.noteAt)
        {
            ff.noteAt = focusNow + 250;
            if (!settings::kFollowGameFocus || !settings::kViewSteer)
                snprintf(settings::gFocusFollowNote, sizeof(settings::gFocusFollowNote), "off");
            else if (ff.on && ff.caller == viewsteer::kFocus)
                snprintf(settings::gFocusFollowNote, sizeof(settings::gFocusFollowNote), "following %+.0f deg", ff.adopted * 57.2958f);
            else if (gf.available)
                snprintf(settings::gFocusFollowNote, sizeof(settings::gFocusFollowNote), "focus available%s", gf.moduleKnown ? "" : " (0x1A9 only)");
            else
                snprintf(settings::gFocusFollowNote, sizeof(settings::gFocusFollowNote), "%s", gf.moduleKnown ? "" : "the focus module not found yet");
        }
    }
    // (FOCUS FOLLOW: its end less than 1 s ago -- the steering branch keeps W and adopts no camera jump, the restore's guard)
    bool focusJustEnded = g_focus.endAt && focusNow - g_focus.endAt < 1000;
    // (DRONE / REMOTE CAMERA, 2026-12-23: your turn W from before the drone is put back when its handling ends, and for 1 s after
    // it the camera's jump back to you isn't adopted -- the focus follow's guard -- so the view doesn't snap.)
    // (2026-12-23, review stereo-input[0]: g_remoteKeep, this stereo session's episode -- see RemoteKeep)
    {
        RemoteKeep& rk = g_remoteKeep;
        if (g_remoteHeld && !rk.was)
        {
            // (saved only when steering already had a frame this session: right after a set-up W is a fresh 0, not your turn)
            const uintptr_t player = ReadGate().localPlayer;
            rk.saved = g_steer.havePrev && player && ReadBytes(player + 0x20, rk.pos, sizeof(rk.pos));
            rk.savedW = g_steer.W;
            rk.player = player;
            rk.endAt = 0;
        }
        else if (!g_remoteHeld && rk.was)
        {
            const uintptr_t player = ReadGate().localPlayer;
            double pos[3] = {};
            bool here = false;
            if (player && player == rk.player && ReadBytes(player + 0x20, pos, sizeof(pos)))
            {
                const double dx = pos[0] - rk.pos[0], dy = pos[1] - rk.pos[1], dz = pos[2] - rk.pos[2];
                here = dx * dx + dy * dy + dz * dz <= 4.0;
            }
            if (rk.saved && here)
            {
                BPVR_LOG("remote camera: your turn back to %.1f deg (it was %.1f in the remote view); the camera's jump back not adopted for 1 s",
                         rk.savedW * 57.2958f, g_steer.W * 57.2958f);
                g_steer.W = rk.savedW;
                rk.endAt = focusNow;
            }
            else
                BPVR_LOG("remote camera: your turn not put back (%s) -- the view keeps the camera's yaw",
                         !rk.saved ? "stereo started during the remote view" : "a respawn / teleport or another player entity");
            rk.saved = false;
        }
        rk.was = g_remoteHeld;
        if (rk.endAt && focusNow - rk.endAt < 1000)
            focusJustEnded = true;
    }
    // (THIRD PERSON, remade 2026-12-13, user: "use head look to aim(inputs still allowed)": always in that profile -- the game
    // camera, and with it the game's reticle aim, goes where the headset looks; the turn stick still turns the view.)
    // (2026-12-16 evening, conversations.md side note: with "Conversations in third person" off neither gTemporaryProfile nor
    // gSceneView is set, so the steer kept pushing the virtual right stick against the conversation's camera -- 19:44:40 "the
    // game camera didn't move with the horizontal stick for 1.2 s: the game holds it" -- input into the conversation UI. Paused
    // for the conversation page and its short drops in every profile now, as it already is for scenes.)
    // (2026-12-23, user: "Let's make third person yaw input an optional toggle": in Third Person the head turns the game camera only
    // with "Third Person: head look turns the camera" on (kTpYawFollowsHead); off, the right stick alone aims, as the game does.)
    const bool steering = (settings::kThirdPersonMode ? settings::kTpYawFollowsHead : settings::kCameraFollowsHead) && !settings::gTemporaryProfile &&
                          !settings::gSceneView && !steerHeld &&
                          !focusFollow && !settings::gConversation; // (a conversation / cutscene: the camera director's; FOCUS FOLLOW: paused)
    // (2026-12-13 10:07:37: the conversation cut its camera 78 deg in a frame and W followed it -- user: the camera "stops at
    // wherever I press the talk button", then had to be turned back.) FIRST PERSON HEAD BONE on foot: a game camera jump
    // turns our view only when the player teleports too (over 2 m in a frame: respawn, fast travel), not for a scene's own
    // camera cut. Once a frame.
    const bool hbOnFoot = settings::kHeadBoneView && vehicle::CurrentPhase() == vehicle::Phase::None;
    bool hbTeleported = false;
    float hbTurnD = 0.0f; // (TURN ABOUT THE HEAD: the turn stick's change to W this frame, radians -- not a teleport's jump)
    {
        static double lastPos[3] = {};
        static bool haveLastPos = false;
        double pos[3];
        const GateInputs tg = ReadGate();
        if (tg.localPlayer && ReadBytes(tg.localPlayer + 0x20, pos, sizeof(pos)))
        {
            if (haveLastPos)
            {
                const double dx = pos[0] - lastPos[0], dy = pos[1] - lastPos[1], dz = pos[2] - lastPos[2];
                hbTeleported = dx * dx + dy * dy + dz * dz > 4.0;
            }
            memcpy(lastPos, pos, sizeof(pos));
            haveLastPos = true;
        }
    }
    if (focusFollow)
    {
        // VIEW STEER (viewsteer.h; was FOCUS FOLLOW): the winning caller turns W this frame.
        g_steer.active = false;
        static int steerLines = 0; // (batch 3 review L5: once per hold, and capped per session)
        float d = 0.0f;
        const float maxD = std::max(1.0f, vw.req.rateDegPerSec) * 0.0174533f * steerDt;
        if (vw.req.kind == viewsteer::kTurnTo)
        {
            // turn toward the caller's yaw at its rate
            const float want = std::remainder(vw.req.targetYaw - g_steer.W, 6.2831853f);
            d = std::clamp(want, -maxD, maxD);
        }
        else
        {
            // the game camera's yaw change this frame goes into W
            d = std::remainder(camYawRaw - g_steer.prevCamYaw, 6.2831853f);
            if (std::fabs(d) > 0.785f && !hbTeleported)
            {
                if (!g_focus.cutLogged && steerLines++ < 300)
                {
                    g_focus.cutLogged = true;
                    BPVR_LOG("view steer: %s: a camera cut of %.0f deg in a frame -- not adopted (once per hold)", viewsteer::Name(g_focus.caller), d * 57.2958f);
                }
                d = 0.0f; // (a cut; a teleport's jump is taken whole, as the other branches do)
            }
            else if (std::fabs(d) <= 0.785f)
            {
                // (batch 3 review L4) the rate cap defers the excess instead of dropping it: carried (up to 45 deg) into the next frames
                d += g_focus.debt;
                g_focus.debt = 0.0f;
                if (std::fabs(d) > maxD)
                {
                    if (g_focus.rateCaps++ == 0 && steerLines++ < 300)
                        BPVR_LOG("view steer: %s: frame turn %.1f deg capped to %.1f (%.0f deg/s; the rest carried; once per hold)", viewsteer::Name(g_focus.caller),
                                 d * 57.2958f, maxD * 57.2958f, vw.req.rateDegPerSec);
                    g_focus.debt = std::clamp(d - std::copysign(maxD, d), -0.785f, 0.785f);
                    d = std::copysign(maxD, d);
                }
            }
        }
        g_steer.W = std::remainder(g_steer.W + d, 6.2831853f);
        // (TURN ABOUT THE HEAD: the reference moves as with a stick turn -- the body follows W through the hands and head; a
        // teleport's jump isn't a turn, as in the other branches)
        if (std::fabs(d) <= 0.785f)
            hbTurnD = d;
        g_focus.adopted += d;
        gameYaw = g_steer.W;
        if (focusNow >= g_focus.nextLog)
        {
            g_focus.nextLog = focusNow + 500;
            static int lines = 0;
            if (lines++ < 600)
                BPVR_LOG("view steer: %s: %+.1f deg adopted (camera %.1f, W %.1f%s)", viewsteer::Name(g_focus.caller), g_focus.adopted * 57.2958f,
                         camYawRaw * 57.2958f, g_steer.W * 57.2958f, g_focus.debt != 0.0f ? "; some carried" : "");
        }
    }
    else if (!steering && settings::kHeadBoneView && vehicle::CurrentPhase() == vehicle::Phase::None && g_steer.havePrev)
    {
        // (2026-12-13, user: in a conversation "negate the camera position change" -- log 09:01-09:03: the game held its
        // camera and swung it to the conversation's framing, and the view followed it.) FIRST PERSON HEAD BONE on foot: our
        // turn W never follows a camera the game holds -- only the turn stick (the game gets the real right stick while it
        // holds) and a teleport's camera jump move it. Vehicles still follow it.
        g_steer.active = false;
        const float jump = std::remainder(camYawRaw - g_steer.prevCamYaw, 6.2831853f);
        if (hbTeleported && std::fabs(jump) > 0.785f)
            g_steer.W = std::remainder(g_steer.W + jump, 6.2831853f);
        vrinput::PadState tp;
        // (2026-12-23: the RB menu has the right stick; review stereo-input[3]: RbMenuHasStick, also without the game HUD capture)
        if (vrinput::GetPad(&tp) && std::fabs(tp.turnX) > 0.15f && !RbMenuHasStick())
        {
            hbTurnD = -tp.turnX * settings::kTurnSpeedDeg * 0.0174533f * steerDt;
            g_steer.W = std::remainder(g_steer.W + hbTurnD, 6.2831853f);
        }
        gameYaw = g_steer.W;
    }
    else if (!steering)
    {
        g_steer.active = false; // the view follows the game camera (as before)
        g_steer.W = gameYaw;
    }
    else
    {
        if (!g_steer.active)
        {
            g_steer.graceUntil = GetTickCount64() + 4000; // (2026-12-14: the game blends its camera back after a scene)
            g_steer.wrong[0] = g_steer.wrong[1] = 0;
        }
        if (!g_steer.active)
        {
            g_steer.active = true;
            // (FIRST PERSON HEAD BONE on foot: our turn was kept while the game held its camera -- it stays; the camera is
            // steered back to us.)
            // (FOCUS FOLLOW: W already holds the focus's turn -- the camera's yaw would add the headset's twice.)
            if (!(settings::kHeadBoneView && vehicle::CurrentPhase() == vehicle::Phase::None && g_steer.havePrev) && !focusJustEnded)
                g_steer.W = gameYaw;
        }
        // The game moved its camera by itself (respawn, a scene cut): the view goes with it.
        // (FOCUS FOLLOW: not in the 1 s after a focus -- a snapping restore of its camera.)
        if (g_steer.havePrev && !focusJustEnded)
        {
            const float jump = std::remainder(camYawRaw - g_steer.prevCamYaw, 6.2831853f);
            if (std::fabs(jump) > 0.785f && (!hbOnFoot || hbTeleported)) // (head bone on foot: only with a teleport)
                g_steer.W = std::remainder(g_steer.W + jump, 6.2831853f);
        }
        // The player's turn stick turns the view (right = clockwise = yaw down).
        // (2026-12-23: the RB menu has the right stick; review stereo-input[3]: RbMenuHasStick, also without the game HUD capture)
        vrinput::PadState tp;
        if (vrinput::GetPad(&tp) && std::fabs(tp.turnX) > 0.15f && !RbMenuHasStick())
        {
            hbTurnD = -tp.turnX * settings::kTurnSpeedDeg * 0.0174533f * steerDt;
            g_steer.W = std::remainder(g_steer.W + hbTurnD, 6.2831853f);
        }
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
        // (2026-12-14, user: the world markers "stay mostly in position if we rotate using the right stick, but if we head turn
        // they completely lose their position and don't go back until some right stick input, and then not to their exact
        // position". The game draws them for ITS camera, and here that camera went to the chest, never to the head.) While
        // the body is decoupled the view is our yaw W + the headset -- it no longer turns with the body -- so the camera
        // can follow the head's look again (yaw and pitch, as in the other profiles) without the loop above. The target is
        // W + the headset, NOT the final view: that also carries the animated head's own motion, and if the game turns the
        // head toward its camera (look-at) a camera chasing it would run away. Not decoupled (a seat): our yaw W, as before.
        float hbBodyYaw = 0.0f;
        const bool hbDecoupled = settings::kHeadBoneView && HeadBoneBodyYaw(&hbBodyYaw);
        const float wantYaw = settings::kHeadBoneView && !hbDecoupled ? gameYaw : YawOf(hf);
        {
            static int lastTarget = -1;
            const int target = !settings::kHeadBoneView ? 0 : hbDecoupled ? 1 : 2;
            if (target != lastTarget)
            {
                lastTarget = target;
                BPVR_LOG("camera steer: the game camera is steered to %s", target == 2 ? "our turn (the body is the view's source)" : "the head's look (the headset)");
            }
        }
        const float err[2] = {std::remainder(wantYaw - camYawRaw, 6.2831853f), wantPitch - camPitch};
        const float camNow[2] = {camYawRaw, camPitch};
        // THIRD PERSON PITCH (2026-12-23, user: "Third person shouldn't have pitch input from headlook, only controller"): in
        // Third Person only the yaw is steered to the head; the pitch axis is left alone (no stick out, no live checks) and the
        // player's own right stick y goes to the game (hooks.cpp CAMERA STEER).
        const bool steerPitch = !settings::kThirdPersonMode;
        // (2026-12-23, review stereo-input[1]: while the RB menu has the right stick -- hooks.cpp sends the player's own -- the camera
        // can't follow the head; its standing still made the live check decide "the game holds it" after 1.2 s and hold steering off
        // for 3 s past the menu. While RbMenuHasStick: no stick out and no live checks (their windows start over), and 1 s of grace
        // after the menu closes while the camera catches up.)
        const bool rbMenu = RbMenuHasStick();
        if (!rbMenu && g_steer.rbMenu)
            g_steer.graceUntil = std::max(g_steer.graceUntil, GetTickCount64() + 1000);
        g_steer.rbMenu = rbMenu;
        for (int a = 0; a < 2; ++a)
        {
            if (a == 1 && !steerPitch)
            {
                g_steer.engaged[1] = false;
                g_steer.out[1] = 0.0f;
                g_steer.winTime[1] = 0.0f;
                continue;
            }
            if (rbMenu)
            {
                g_steer.out[a] = 0.0f;
                g_steer.winTime[a] = 0.0f;
                g_steer.still[a] = 0;
                g_steer.wrong[a] = 0;
                continue;
            }
            const float ae = std::fabs(err[a]);
            // (2026-12-20, user: "Audio direction is not always accurate ... Add an option that makes game forward always equal eye
            // forward") TIGHT: engaged past 0.3 deg (not 1.5), released under 0.1 (not 0.5), full stick at 2 deg off, so the game
            // camera -- and what follows it, e.g. the audio's direction -- sits within a few tenths of a degree of the head.
            const bool tight = settings::kCameraFollowTight;
            if (ae > (tight ? 0.0052f : 0.026f))
                g_steer.engaged[a] = true;
            else if (ae < (tight ? 0.0017f : 0.009f))
                g_steer.engaged[a] = false;
            float u = 0.0f;
            if (g_steer.engaged[a])
            {
                const float fullRad = tight ? 2.0f * 0.0174533f : std::fmax(0.035f, settings::kCameraFollowFullDeg * 0.0174533f);
                const float s = 0.25f + 0.75f * std::fmin(1.0f, ae / fullRad);
                // Yaw: a + error needs the camera turned left = the stick left (-x). Pitch: + = up = stick up (+y).
                u = (a == 0 ? (err[a] > 0.0f ? -s : s) : (err[a] > 0.0f ? s : -s)) * g_steer.flip[a];
            }
            g_steer.out[a] = u;
            // Live check over 0.4 s windows of steady, strong steering: did the camera move the way we asked?
            // (2026-12-14, log 12:48:29-12:49:00: right after a cutscene the game turned its own camera a full circle while the
            // player stood still; the first wrong-way window flipped the stick, the flip back held steering 15 s, twice -- the
            // world markers rode the head for 30 s. Now: no checks for 4 s after steering resumes; on foot a flip needs three
            // wrong-way windows in a row and the momentum hold is 3 s -- the 15 s hold and the single-window flip stay for vehicles.)
            const bool steerOnFoot = vehicle::CurrentPhase() == vehicle::Phase::None;
            if (std::fabs(u) >= 0.5f && ae > 0.17f && GetTickCount64() >= g_steer.graceUntil)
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
                    else if (!rightWay && std::fabs(moved) > 0.035f && steerOnFoot && ++g_steer.wrong[a] < 3)
                    {
                        g_steer.still[a] = 0; // (on foot: not yet -- two more wrong-way windows in a row first)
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
                            g_steer.holdUntil = nowMs + (steerOnFoot ? 3000 : 15000);
                            g_steer.wrong[a] = 0;
                            BPVR_LOG("camera steer: the %s direction would flip back within 3 s (a camera with momentum: a vehicle?): "
                                     "its first flip undone (now %+.0f); the game holds it -- the view follows it, trying again in %d s", a ? "vertical" : "horizontal", g_steer.flip[a], steerOnFoot ? 3 : 15);
                        }
                        else
                        {
                            g_steer.lastFlip[a] = nowMs;
                            g_steer.flip[a] = -g_steer.flip[a];
                            g_steer.wrong[a] = 0;
                            g_steer.still[a] = 0;
                            BPVR_LOG("camera steer: the camera turned the wrong way for the %s stick: its direction flipped (now %+.0f)", a ? "vertical" : "horizontal",
                                     g_steer.flip[a]);
                        }
                    }
                    else
                    {
                        g_steer.wrong[a] = 0;
                        g_steer.still[a] = 0;
                    }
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
        snprintf(settings::gCameraFollowNote, sizeof(settings::gCameraFollowNote), "%s",
                 focusFollow ? "paused: a view-steer caller turns it" : settings::kCameraFollowsHead ? "the game holds the camera" : "off");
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
                BPVR_LOG("game camera check: camera yaw %.1f pitch %.1f | head yaw %.1f pitch %.1f (%.1f deg from the camera; the final view %.1f deg) | gun %syaw %.1f "
                         "pitch %.1f (%.1f deg from the camera) | view vfov %.1f deg",
                         YawOf(cam.forward) * 57.2958f, pitchOf(cam.forward), YawOf(headFwd) * 57.2958f, pitchOf(headFwd), angle(cam.forward, headFwd),
                         g_lastViewFwdValid ? angle(cam.forward, g_lastViewFwd) : -1.0f,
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
    else if (settings::kSkeletonViewer || settings::BoneListPending() || settings::ThirdPersonHeadOn() || // (THIRD PERSON, remade: its head and neck)
             (settings::kHeadFollowsHeadset && settings::FirstPersonFeatures()) || settings::ArmIkOn() || settings::WeaponToControllerOn() ||
             (settings::gSceneView && settings::kSceneHeadView)) // (CUTSCENE HEAD VIEW: the Head bone)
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
            // (2026-12-15, review SL-6: every 2 s while moving, 1,656 Event lines last session -- the first 30 at Event,
            // the rest at DETAIL.)
            static int rateLines = 0;
            const LogLevel rateLevel = rateLines < 30 ? LogLevel::Event : LogLevel::Detail; // (the macro reads its level twice)
            if (frames && (yawChanges > frames / 10 || posChanges > frames / 10) && ++rateLines > 0)
                BPVR_LOG_AT(rateLevel, "update rates (%.1f s, AER %s): %.0f fps; the game's yaw changed in %d of %d frames (%.0f per s; steps avg %.2f, max %.2f "
                         "deg; up to %d frames in a row kept the same yaw between changes); the eye position changed in %d frames (%.0f per s, "
                         "avg %.1f cm)",
                         secs, settings::AerOn() ? "on" : "off", frames / secs, yawChanges, frames, yawChanges / secs,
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
        // LEAN: SIDEWAYS ONLY (settings::kLeanSideOnly, 2026-12-23; user: "give me a toggle to ignore forward/backwards lean, allowing
        // only lateral leaning (having the body not centered forward and backwards gets annoying)"): the spine leans with the side
        // offset only; the forward / back offset moves the view itself (headOffset, below) and gives no forward input.
        const bool sideOnly = settings::kLeanSideOnly;
        {
            static int lastSideOnly = -1;
            if (lastSideOnly != (sideOnly ? 1 : 0))
            {
                if (lastSideOnly >= 0)
                    BPVR_LOG("lean: sideways only %s (upper body lean)", sideOnly ? "ON -- forward / back moves the view, not the body" : "off");
                lastSideOnly = sideOnly ? 1 : 0;
            }
        }
        if (sideOnly)
        {
            const float cam = settings::kLeanCameraCm * 0.01f;
            lean = Rotate(game, V3(std::clamp(d.x, -cam, cam), 0.0f, 0.0f));
        }
        else if (r > 0.001f)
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
        static FollowEpisode follow; // (BODY FOLLOWS EPISODES)
        const int moveMode = settings::kPositionalMove;
        if (moveMode == 1)
        {
            stickX = axisInput(d.x, settings::kLeanSideStartCm, settings::kLeanSideMaxCm, settings::kLeanSideCurve);
            stickY = sideOnly ? 0.0f : axisInput(d.y, settings::kLeanFwdStartCm, settings::kLeanFwdMaxCm, settings::kLeanFwdCurve); // (SIDEWAYS ONLY)
        }
        // POSITIONAL MOVEMENT 2 (settings.h): past the lean radius the body walks toward you until it is within the stop
        // distance (hysteresis: starts at the radius, stops at the stop distance, so it never hunts for the centre).
        // (2026-12-14 evening, BODY FOLLOWS EPISODES -- the same defects as FIRST PERSON HEAD BONE's, mirrored here; Lean to
        // move is unchanged: its lean input is meant to add to the stick.) While you move with the left stick there is no
        // follow input (it was added to your stick and could cancel it) and the follow stays on; the recentre spot then
        // eases the head in to the stop distance (kFollowStickReanchorS), so the body is under you when you let go. Without
        // your stick it takes in only the body's movement toward the head, never past the stop distance; it ends at the
        // stop distance, level with the head, without progress or after a timeout (FollowCheckEnd).
        const float radius = settings::kLeanCameraCm * 0.01f, stop = std::fmin(settings::kFollowStopCm * 0.01f, 0.8f * radius);
        vrinput::PadState up;
        const bool userStick = UserMoveStick(&up); // (MOVE STICK DEAD ZONE: radial, the skip's)
        // The body's movement since the last frame, in the lean's frame (x right, y forward of our yaw: world = game * it).
        float mvx = 0.0f, mvy = 0.0f;
        bool moved = false;
        {
            static double lastPlayer[3] = {};
            static bool haveLastPlayer = false;
            const GateInputs pg = ReadGate();
            double pp[3];
            if (pg.localPlayer && ReadBytes(pg.localPlayer + 0x20, pp, sizeof(pp)))
            {
                const double dx = pp[0] - lastPlayer[0], dy = pp[1] - lastPlayer[1];
                if (haveLastPlayer && dx * dx + dy * dy < 0.25) // (not a teleport)
                {
                    const Vec3 mv = Rotate(Conjugate(game), V3(static_cast<float>(dx), static_cast<float>(dy), 0.0f));
                    mvx = mv.x;
                    mvy = mv.y;
                    moved = true;
                }
                memcpy(lastPlayer, pp, sizeof(lastPlayer));
                haveLastPlayer = true;
            }
            else
                haveLastPlayer = false;
        }
        if (moveMode == 2)
        {
            // The recentre spot moved by v (the lean's frame): the head's offset shrinks by it -- from the next frame, this
            // frame's lean is already taken.
            float fx = d.x, fy = d.y, fr = r;
            auto pullIn = [&](float vx, float vy) {
                const Vec3 t = Rotate(FromAxisAngle(zAxis, g_refYaw), V3(vx, vy, 0.0f));
                g_refPos.x += t.x;
                g_refPos.y += t.y;
                fx -= vx;
                fy -= vy;
                fr = std::sqrt(fx * fx + fy * fy);
            };
            if (recentredNow)
                FollowRecentred(follow, "body follows"); // (BODY FOLLOWS BACKOFF)
            if (FollowStart(follow, r, d.x, d.y, radius, userStick, gameYaw) && !follow.quiet)
                BPVR_LOG("body follows: started -- the head is %.0f cm out (side %+.0f, forward %+.0f cm; the lean bound %.0f cm), the headset %.0f deg "
                         "from the recenter's yaw; your stick %s",
                         r * 100.0f, d.x * 100.0f, d.y * 100.0f, radius * 100.0f, std::remainder(hmdYaw - g_refYaw, 6.2831853f) * 57.2958f,
                         userStick ? "in use" : "not in use");
            if (follow.on)
            {
                if (moved && !userStick)
                {
                    const float take = FollowTake(fr, fx, fy, mvx, mvy, stop);
                    if (take > 0.0f)
                    {
                        pullIn(fx / fr * take, fy / fr * take);
                        follow.absorbed += take;
                    }
                }
                else if (userStick && settings::kFollowStickReanchorS > 0.0f && fr > std::fmax(stop, 0.001f) && steerDt > 0.0f)
                {
                    const float cut = (fr - stop) * (1.0f - std::exp(-steerDt / settings::kFollowStickReanchorS));
                    pullIn(fx / fr * cut, fy / fr * cut);
                    follow.reanchored += cut;
                }
                unsigned cooldown = 0;
                if (const char* why = FollowCheckEnd(follow, fr, fx, fy, stop, userStick, steerDt, &cooldown))
                    FollowEnd(follow, "body follows", recentredNow ? "a recenter" : why, cooldown, fr, gameYaw);
            }
            if (follow.on && !userStick && fr > 0.001f) // (your stick: no follow input at all)
            {
                const float ramp = std::fmax(0.01f, settings::kFollowRampCm * 0.01f);
                const float m = settings::kFollowMinInput + (1.0f - settings::kFollowMinInput) * std::fmin(1.0f, std::fmax(0.0f, (fr - radius) / ramp));
                stickX = fx / fr * m;
                stickY = fy / fr * m;
            }
        }
        else if (follow.on)
            FollowEnd(follow, "body follows", "Positional movement changed", 0, r, gameYaw);
        // The lean's directions are the view's frame (our yaw); the game moves the player in its camera's frame (steered
        // to the head): turned by the difference.
        {
            const float dlt = std::remainder(gameYaw - camYawRaw, 6.2831853f);
            const float c = std::cos(dlt), sn = std::sin(dlt);
            const float sx = stickX * c - stickY * sn, sy = stickX * sn + stickY * c;
            stickX = sx;
            stickY = sy;
        }
        const float w[3] = {lean.x, lean.y, 0.0f};
        SetLean(w, stickX, stickY);
        headOffset.x = headOffset.y = 0.0f; // the body carries the horizontal head movement now
        if (sideOnly) // (SIDEWAYS ONLY: the forward / back part is the view's own -- the head point's, as the body would have carried it)
        {
            const Vec3 fw = Rotate(game, V3(0.0f, d.y, 0.0f));
            headOffset.x = fw.x;
            headOffset.y = fw.y;
        }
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
    if ((settings::ArmIkOn() || settings::WeaponToControllerOn()) && haveHeadPoint)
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
    // SCENE VIEW (settings::gSceneView, 2026-12-14; user: in a cutscene "the cinematic manager needs to have authoritative
    // positioning on ... camera transform specifically", "to include rotation"). Everything above builds the view from the
    // game camera's YAW only (its pitch and roll dropped, our own turn and offsets added) -- right for play, wrong for a
    // scene the game frames. While a cutscene has the camera the eyes' centre is the game camera's position and their
    // rotation is the game camera's whole rotation; nothing of ours is added (no turn, lean, body follow, head bone, eye
    // offsets). With settings::kSceneHeadLook the headset's turn and movement since the scene began go on top, in the
    // camera's frame (looking where you looked when it began = the shot as framed); without it the eyes are the camera
    // exactly. Before the alternating-eye pair hold, so both eyes of a pair share it.
    bool droneSteered = false; // (2026-12-24, DRONE STEER ran this frame)
    // (2026-12-24, review drone-aim fix round 2 [1]) TRUE AIM for the ring: the drone camera's forward and the mode this frame, written
    // into g_droneAimRing after the ALTERNATING EYE pair hold below, in the view this frame update really renders with.
    int droneAimMode = -1;
    Vec3 droneAimF = V3(0, 1, 0);
    {
        static bool wasScene = false;
        static float sceneYaw = 0.0f, sceneRef = 0.0f;
        static Vec3 scenePos;
        // SCENE DOUBLE (settings::kConversationSceneDouble, 2026-12-17; game.cpp scenedouble): the game plays a conversation on a
        // stand-in (your body and face, no headgear) and freezes your character where it stood. Once the stand-in is found its
        // Head is the head below: in a scene view (third person on) it is measured against "Scenes: close = camera within"
        // instead of your frozen head's; in a third-person-off conversation (gConvDoubleWanted) the eyes are always in it -- a
        // scene of its own here (no dialogue camera), the head bone block below keeping the view it gives. Not found / not
        // readable this frame: as before.
        const bool dblConv = settings::gConvDoubleWanted && !settings::gSceneView;
        double dblHp[3] = {};
        float dblHq[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        const bool dblRead = settings::kConversationSceneDouble && (settings::gSceneView || dblConv) && SceneDoubleHeadView(dblHp, dblHq);
        const bool scene = settings::gSceneView || (dblConv && dblRead);
        fsScene = scene; // (FRAME SYNTHESIS: a scene's frames aren't synthesized)
        if (scene)
        {
            if (!wasScene || sceneRef != g_refYaw) // (the scene's start, or a recenter during it)
            {
                sceneYaw = YawOf(ForwardOf(hmd.rotation));
                scenePos = hmd.position;
                sceneRef = g_refYaw;
            }
            // CUTSCENE HEAD VIEW (settings::kSceneHeadView, 2026-12-14; user: "if the player skeleton is present, and within x
            // meters, keep the camera on the head ... an option to accept head animation or not. Outside of that distance
            // restore the camera to the cinematic control"). The player's Head bone (read above) against the scene camera:
            // within kSceneHeadMeters (0.5 m more to leave) the eyes are on the head -- its position + the user's own eye
            // offset; the base rotation is the animated head's (kSceneHeadAnim) or the head's level facing taken when the
            // head view began; the headset's turn and movement since the scene began on top, as for the camera.
            static bool inHead = false, wasInHead = false, wasDbl = false;
            static float headYaw = 0.0f;
            // (2026-12-15 batch 3: every scene starts outside the head. inHead / wasInHead were kept from the last scene: the 12-15
            // 19:55:57 conversation went into the head with no "on the player's head" line, and with head animation off it would
            // have kept the last scene's level facing headYaw. The head's position itself is read fresh every frame: game.cpp
            // SCENE HEAD FRAME places it with the engine's own world transform in scenes.)
            if (!wasScene)
                inHead = wasInHead = wasDbl = false;
            double hp[3] = {};
            float hq[4] = {0.0f, 0.0f, 0.0f, 1.0f};
            float camDist = -1.0f;
            bool headView = false;
            // (SCENE DOUBLE: its head when read -- always in it with third person off; with third person on, as your own head is)
            // (2026-12-24, DRONE HEAD LOOK: never in the drone / remote camera -- a stack verdict can come with the drone 3-4 m from your
            // head, inside "Scenes: First Person View Within", and the eyes belong to the drone camera there)
            if ((dblConv && dblRead) ||
                (settings::kSceneHeadView && settings::UserViewProfile() != 0 && !g_sceneRemote &&
                 (dblRead || (haveHeadPoint && HeadBoneWorldView(hp, hq)))))
            {
                if (dblRead)
                {
                    memcpy(hp, dblHp, sizeof(hp));
                    memcpy(hq, dblHq, sizeof(hq));
                }
                const double dx = cam.pos[0] - hp[0], dy = cam.pos[1] - hp[1], dz = cam.pos[2] - hp[2];
                camDist = static_cast<float>(std::sqrt(dx * dx + dy * dy + dz * dz));
                inHead = dblConv ? true : camDist <= settings::kSceneHeadMeters + (inHead ? 0.5f : 0.0f);
                headView = inHead;
            }
            else
                inHead = false;
            const bool dblEyes = headView && dblRead;
            // (a switch between your head and the double's is a new head view: its level facing and its start taken again)
            const bool newHead = headView && (!wasInHead || dblEyes != wasDbl);
            {
                static unsigned long long nextNote = 0;
                const unsigned long long nowNote = GetTickCount64();
                if (headView != wasInHead)
                    BPVR_LOG("scene view: the eyes are %s (scene camera %.2f m from %s head, limit %.1f m; head animation %s)",
                             headView ? (dblEyes ? "on the scene double's head" : "on the player's head") : "back on the scene camera", camDist,
                             dblRead ? "the scene double's" : "the player's", settings::kSceneHeadMeters, settings::kSceneHeadAnim ? "turns the view" : "off");
                static int dblLogs = 0; // (SCENE DOUBLE's lines: 200 a session)
                if (dblEyes && !wasDbl && dblLogs < 200)
                {
                    // (how far the stand-in's head is from your frozen one: the 12-17 doubles stood 1-5 m away)
                    ++dblLogs;
                    double php[3] = {};
                    float phq[4] = {0.0f, 0.0f, 0.0f, 1.0f};
                    const bool pOk = HeadBoneWorldView(php, phq);
                    const double ex = hp[0] - php[0], ey = hp[1] - php[1], ez = hp[2] - php[2];
                    BPVR_LOG("scene view: the eyes moved to the scene double's head (%.2f m from the player's head; scene camera %.2f m from it, limit %.1f m%s)",
                             pOk ? std::sqrt(ex * ex + ey * ey + ez * ez) : -1.0, camDist, settings::kSceneHeadMeters,
                             dblConv ? " -- third person off: always in it" : "");
                }
                else if (!dblEyes && wasDbl && headView && dblLogs < 200)
                {
                    ++dblLogs;
                    BPVR_LOG("scene view: the eyes moved back to the player's head (the scene double isn't readable now)");
                }
                if (nowNote >= nextNote || headView != wasInHead)
                {
                    nextNote = nowNote + 500;
                    if (camDist >= 0.0f)
                        snprintf(settings::gSceneHeadNote, sizeof(settings::gSceneHeadNote), "now: camera %.1f m from %s head%s", camDist,
                                 dblRead ? "the double's" : "your", headView ? " (in it)" : "");
                    else
                        snprintf(settings::gSceneHeadNote, sizeof(settings::gSceneHeadNote), "now: your head not found");
                }
            }
            settings::gSceneHeadView = headView;
            if (headView)
            {
                const Quat hqQ = NormalizeQ(Q(hq[0], hq[1], hq[2], hq[3]));
                if (newHead) // (SCENE DOUBLE: also when the eyes move between your head and the double's)
                    headYaw = YawOf(Rotate(hqQ, V3(0, 1, 0)));
                const Quat base = settings::kSceneHeadAnim ? hqQ : FromAxisAngle(zAxis, headYaw);
                const Quat unyaw = FromAxisAngle(zAxis, -sceneYaw);
                headRot = NormalizeQ(Mul(base, Mul(unyaw, hmd.rotation)));
                headOffset = Rotate(base, Rotate(unyaw, hmd.position - scenePos));
                const Vec3 o = Rotate(base, V3(settings::gUserEyeCm[0] * 0.01f, settings::gUserEyeCm[1] * 0.01f, settings::gUserEyeCm[2] * 0.01f));
                anchor[0] = hp[0] + o.x;
                anchor[1] = hp[1] + o.y;
                anchor[2] = hp[2] + o.z;
                haveTurn = false;
                // SCENE HEAD FRAME (game.cpp, 2026-12-15 batch 3): where the head is this frame and what placed it -- at the head
                // view's start, then every 2 s in it (400 lines a session). "moved" = from where this head view began.
                {
                    static double startHp[3] = {};
                    static unsigned long long nextHeadLog = 0;
                    static int headLogs = 0;
                    const unsigned long long nowHead = GetTickCount64();
                    if (newHead)
                    {
                        memcpy(startHp, hp, sizeof(startHp));
                        nextHeadLog = 0;
                    }
                    if (nowHead >= nextHeadLog && headLogs < 400)
                    {
                        nextHeadLog = nowHead + 2000;
                        ++headLogs;
                        auto dist = [](const double* a, const double* b) {
                            return std::sqrt((a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2]));
                        };
                        SceneHeadFrame sf;
                        const bool sfOk = LastSceneHeadFrame(&sf);
                        if (dblEyes) // (SCENE DOUBLE: its own frame -- the player's frame lines below are about your frozen body)
                            BPVR_LOG("scene view: head at %.2f %.2f %.2f (the scene double's, placed with its own engine world transform), moved %.2f m since "
                                     "this head view began; scene camera %.2f m from it%s",
                                     hp[0], hp[1], hp[2], dist(hp, startHp), camDist, dblConv ? " (third person off)" : "");
                        else
                            BPVR_LOG("scene view: head at %.2f %.2f %.2f (the player's, frame source %s), moved %.2f m since this head view began; scene "
                                     "camera %.2f m from it; the entity's own +0x20 %.2f m from the frame, the pose header [owner+0x200] %.2f m (-1 = not read)",
                                     hp[0], hp[1], hp[2], sfOk ? sf.source : "unknown (no fresh pose read)", dist(hp, startHp), camDist,
                                     sfOk ? dist(sf.entityOwn, sf.frame) : -1.0, sfOk && sf.poseHeaderOk ? dist(sf.poseHeader, sf.frame) : -1.0);
                    }
                }
            }
            wasInHead = headView;
            // SCENE DOUBLE: the eyes in it now (game.cpp hides its head pieces while they are; at once on the frame they enter --
            // with third person on, from your own profile's last piece list: the temporary profile's has no head pieces yet).
            settings::gSceneDoubleEyes = dblEyes;
            if (dblEyes && !wasDbl)
                SceneDoubleHideNow();
            wasDbl = dblEyes;
            Vec3 r = cam.right, f = cam.forward, u = cam.up;
            if (!headView && Normalize(&r) && Normalize(&f) && Normalize(&u))
            {
                const Quat camFull = NormalizeQ(FromBasis(r, f, u));
                // DRONE HEAD LOOK (settings::kDroneHeadLook, 2026-12-24; user: "head look moves view and ui in the drone view, but not the
                // aim"): the drone / remote camera's scene view takes its own row -- 0 the camera exactly, 1 DRONE STEER (the view a base of
                // ours + the headset, the camera steered to it), 2 the headset's look on top of the camera (free look). Cutscenes and
                // conversations keep "Scenes: headset look on top".
                // (review drone-aim[0]: the remote camera on THIS frame -- the scene view's 0.5 s hold after the drone has the
                // player's own camera, which mustn't be steered toward the drone's view; that tail is a plain scene view)
                const int droneMode = g_sceneRemoteLive ? std::clamp(settings::kDroneHeadLook, 0, 2) : -1;
                if (droneMode == 1)
                {
                    DroneSteerFrame(f, u, FromAxisAngle(zAxis, -sceneYaw), hmd, scenePos, steerDt, &headRot, &headOffset);
                    droneSteered = true;
                }
                else if (droneMode == 2 || (droneMode < 0 && settings::kSceneHeadLook))
                {
                    const Quat unyaw = FromAxisAngle(zAxis, -sceneYaw);
                    headRot = NormalizeQ(Mul(camFull, Mul(unyaw, hmd.rotation)));
                    headOffset = Rotate(camFull, Rotate(unyaw, hmd.position - scenePos));
                }
                else
                {
                    headRot = camFull;
                    headOffset = V3(0, 0, 0);
                }
                // TRUE AIM (2026-12-24, every DroneHeadLook mode): the drone camera's forward -- the game's aim -- in this frame's view
                // (hudeye.cpp moves the game HUD's centre onto it) and in tracking space (the centre dot, vrhud.cpp: absolute, 10 m out
                // from the head along it). Tracking = hmd * conj(view) * world (the frame's own head sample; the eyes are hmd's).
                if (droneMode >= 0)
                {
                    const Vec3 dv = Rotate(Conjugate(headRot), f);
                    const Vec3 dtr = Rotate(hmd.rotation, dv);
                    const Vec3 mp = hmd.position + dtr * 10.0f;
                    const Quat mq = FromTo(V3(0, 1, 0), dtr); // (rig +Y along the aim: OpenVR local -Z away from the eyes, the face toward them)
                    droneAimMode = droneMode; // (review drone-aim fix round 2 [1]: the ring entry after the pair hold)
                    droneAimF = f;
                    std::lock_guard<std::mutex> lock(g_droneAimMutex);
                    g_droneAim.tick = GetTickCount64();
                    g_droneAim.mode = droneMode;
                    g_droneAim.view[0] = dv.x;
                    g_droneAim.view[1] = dv.y;
                    g_droneAim.view[2] = dv.z;
                    // rig (x right, y forward, z up) -> OpenVR (x, z, -y); a rotation (x, y, z, w) -> (x, z, -y, w) (vrhud.h RigToOpenVr)
                    g_droneAim.markPos[0] = mp.x;
                    g_droneAim.markPos[1] = mp.z;
                    g_droneAim.markPos[2] = -mp.y;
                    g_droneAim.markRot[0] = mq.x;
                    g_droneAim.markRot[1] = mq.z;
                    g_droneAim.markRot[2] = -mq.y;
                    g_droneAim.markRot[3] = mq.w;
                }
                if (droneMode >= 0)
                    DroneAimLog(droneMode, headRot, f, u, cam.pos);
                anchor[0] = cam.pos[0];
                anchor[1] = cam.pos[1];
                anchor[2] = cam.pos[2];
                haveTurn = false;
                static unsigned long long nextLog = 0;
                const unsigned long long nowScene = GetTickCount64();
                if (!wasScene || nowScene >= nextLog)
                {
                    nextLog = nowScene + 5000;
                    // (2026-12-23, DRONE AIM AT THE VIEW CENTRE: how far where you look is from the camera's own forward -- if the drone
                    // still aims off the dot, this says whether its aim follows the camera, not the view)
                    const Vec3 vf = ForwardOf(headRot);
                    const float vc = std::acos(std::fmax(-1.0f, std::fmin(1.0f, vf.x * f.x + vf.y * f.y + vf.z * f.z))) * 57.29578f;
                    BPVR_LOG("scene view: game camera at %.2f %.2f %.2f, forward %.3f %.3f %.3f (pitch %.1f deg), up %.3f %.3f %.3f; headset look %s; "
                             "the view centre %.1f deg from the camera's forward%s",
                             cam.pos[0], cam.pos[1], cam.pos[2], f.x, f.y, f.z, std::asin(std::fmax(-1.0f, std::fmin(1.0f, f.z))) * 57.29578f, u.x,
                             u.y, u.z,
                             droneMode == 0 ? "off (drone: view = camera)" : droneMode == 1 ? "steers the drone" : droneMode == 2 ? "on top (drone: free look)"
                             : settings::kSceneHeadLook ? "on top" : "off",
                             vc, g_aimCentred ? " (eye frusta centred)" : "");
                }
            }
        }
        if (!scene)
        {
            settings::gSceneHeadView = false;
            settings::gSceneDoubleEyes = false;
        }
        wasScene = scene;
    }
    // (2026-12-24, DRONE STEER: not steered this frame -- the drone over, another DroneHeadLook mode, a cutscene / conversation, the
    // eyes in a head view: the right stick back to the player, the true aim no longer published)
    if (!droneSteered && g_drone.active)
        DroneSteerStop(!g_sceneRemoteLive ? "the drone / remote camera's view ended" : settings::kDroneHeadLook != 1 ? "another \"Drone: head look\" mode"
                                                                                                                     : "no drone camera this frame");
    if (!g_sceneRemoteLive || !settings::gSceneView)
    {
        std::lock_guard<std::mutex> lock(g_droneAimMutex);
        g_droneAim.tick = 0;
        if (!g_sceneRemoteLive)
            settings::gDroneHeadLookNote[0] = 0;
    }
    else if (settings::kDroneHeadLook != 1)
        snprintf(settings::gDroneHeadLookNote, sizeof(settings::gDroneHeadLookNote), "%s",
                 settings::kDroneHeadLook == 0 ? "now: the drone camera"
                 : settings::AerOn()           ? "now: free look"
                                               : "now: free look; game reticle off-aim, use the dot"); // (2026-12-24, as above: no HUD shift outside AER)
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
    // (FRAME-SEQUENTIAL, 2026-12-19: one eye a frame whatever the setting reads now -- a dashboard change lands at the next frame
    // update's method check; the unlisted second view is never a job)
    // (FRAME-SEQUENTIAL, BOTH EYES PER FRAME, 2026-12-20: never -- both eyes every frame, two-view's jobs and pose)
    // (2026-12-20, merged to master; user: "I would like to remove the two view AER and the two image (experimental), and merge in the
    // sequential frame rendering to master": one eye a frame only in a frame-sequential one-eye set-up -- never in two views, whatever
    // AerOn() reads in the frame a dashboard switch lands in; the method block in FrameUpdate sets stereo up again.)
    const bool aer = fseq && !both;
    static int aerEye = 1; // the eye rendered last frame (1 so that the first alternating frame is the left)
    static uint64_t aerPair = 0;
    static Quat pairRot;
    static Vec3 pairOffset;
    static float pairHead[3][4];
    static bool pairValid = false;
    static long long pairRotTime = 0; static uint64_t pairHeadSeq = 0; // (FRAME SYNTHESIS: the pair's rotation's callback / head sample)
    {
        // AER PAIR RESET (2026-12-15, review SL-8): with alternating eye on through a menu or a death these were kept, so the
        // first frame after the set-up could be a right eye drawn with the pair's rotation from before the menu (into that
        // eye's TAA history and onto the TV). Each set-up starts on a fresh left eye.
        static unsigned pairSetup = 0;
        if (pairSetup != g_setupCount)
        {
            pairSetup = g_setupCount;
            aerEye = 1;
            pairValid = false;
        }
    }
    long long fsRotTime = fsNow; uint64_t fsHeadSeq = head.sequence; // (FRAME SYNTHESIS: the rotation's own time)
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
            pairRotTime = fsNow;
            pairHeadSeq = head.sequence;
        }
        else
        {
            headRot = pairRot;
            headOffset = pairOffset;
            memcpy(stampHead, pairHead, sizeof(stampHead));
            fsRotTime = pairRotTime;
            fsHeadSeq = pairHeadSeq;
        }
    }
    else
    {
        aerEye = 1;
        pairValid = false;
    }
    // TRUE AIM RING (2026-12-24, review drone-aim fix round 2 [1]): the drone camera's forward in the view THIS frame update renders with
    // -- after the pair hold, so an AER right eye's entry is in the pair's held rotation -- keyed by this update's seq (g_layoutSeq + 1,
    // as PushStamp takes it). hudeye's OnPresent places the HUD of the frame drawn AFTER the Present (presented + 1) from it.
    if (droneAimMode >= 0)
    {
        const Vec3 dvRing = Rotate(Conjugate(headRot), droneAimF);
        uint64_t seqNow = 0;
        {
            std::lock_guard<std::mutex> stampLock(g_stampMutex);
            seqNow = g_layoutSeq + 1;
        }
        std::lock_guard<std::mutex> lock(g_droneAimMutex);
        DroneAimEntry& e = g_droneAimRing[seqNow % 8];
        e.seq = seqNow;
        e.mode = droneAimMode;
        e.dir[0] = dvRing.x;
        e.dir[1] = dvRing.y;
        e.dir[2] = dvRing.z;
    }
    // DRONE AIM AT THE VIEW CENTRE (settings::kRemoteCentredFrusta, 2026-12-23; user: "The drone aim is offset down and to the right
    // so I can't tell where the aim actually is"). The game aims its screen-centre things by unprojecting screen (0, 0) through the
    // active render view (game.cpp VIEW CENTRE AIM: GRB.exe+364D380 -> GRB.exe+1A00110 -> GRB.exe+61B5A0, view +0x5A0) -- our eye, whose
    // exact frustum is off-centre: its image middle ~13 deg below and ~15 deg outward of where you look (Quest 3). While the drone /
    // remote camera has the stereo scene view, each eye renders a frustum CENTRED on its forward instead (projection mode 0's: the
    // widest eye tangents either way, the worker crops each eye's own out of it, no row / column trim) -- the game's screen centre is
    // the view centre; the HUD per eye's shift goes to 0 by itself. Latched at a pair's left eye in AER, so both eyes of a pair
    // (one stamp) render alike.
    {
        const bool want = settings::kRemoteCentredFrusta && settings::gSceneView && RemoteCameraOn();
        if (!aer || aerEye == 0)
        {
            if (want != g_aimCentred)
                BPVR_LOG("drone aim: the eye frusta %s", want ? "CENTRED on each eye's forward while the drone / remote camera has the view (the game's "
                                                                "screen centre = where you look; ~20% less sharp)"
                                                              : "exact again (the headset's own)");
            g_aimCentred = want;
        }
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
    // (SCENE DOUBLE, third person off, 2026-12-17: the eyes are in the scene double's head -- the SCENE VIEW block above gave the
    // view, and the alternating-eye pair already holds it. The block below still runs for your real body -- its pose read, the
    // body IK, the hands -- and the view it builds from your frozen Head bone is put back to the double's after it.)
    const bool dblKeep = settings::gSceneDoubleEyes && settings::gConvDoubleWanted && !settings::gSceneView;
    double dblAnchor[3] = {anchor[0], anchor[1], anchor[2]};
    const Quat dblRot = headRot;
    const Vec3 dblOffset = headOffset;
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
        float aq[4], seatViewQ[4] = {0.0f, 0.0f, 0.0f, 1.0f}, hbBody = 0.0f, frameUsed[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        bool hbDec = false;
        int hbKind = 0; // (SEAT HEAD: 0 the animated head, 1 on foot decoupled, 2 the seat frame)
        bool hbAnchored = false; // (HEAD POSITION LAG: the eyes = the Head bone read back + the view's eye offset, this frame)
        if (have && settings::kHeadBoneIk && HeadBoneAnimRotation(aq, &hbBody, &hbDec, &hbKind, seatViewQ, frameUsed))
        {
            // SEAT / BODY ROTATION ONE FRAME BEHIND (2026-12-14, the investigation of user: on the motorcycle the camera
            // "all around" the body). The animated head and the seat frame come from the pose solve, which places them with
            // the PREVIOUS frame callback's character rotation; the eyes' position and the drawn body use this frame's. In
            // a turn or a lean the view's direction lagged the vehicle by one frame. Both are rebased onto this frame's
            // rotation: (this frame's) * conj(the one used). Not while decoupled on foot -- there the yaw is rebuilt from W
            // with the body's yaw taken from the same previous rotation, which already cancels it.
            float frameNow[4];
            if (!hbDec && HeadBoneFrameRotation(frameNow))
            {
                const Quat fix = NormalizeQ(Mul(NormalizeQ(Q(frameNow[0], frameNow[1], frameNow[2], frameNow[3])),
                                                Conjugate(NormalizeQ(Q(frameUsed[0], frameUsed[1], frameUsed[2], frameUsed[3])))));
                const Quat aFixed = NormalizeQ(Mul(fix, Q(aq[0], aq[1], aq[2], aq[3])));
                const Quat sFixed = NormalizeQ(Mul(fix, Q(seatViewQ[0], seatViewQ[1], seatViewQ[2], seatViewQ[3])));
                aq[0] = aFixed.x, aq[1] = aFixed.y, aq[2] = aFixed.z, aq[3] = aFixed.w;
                seatViewQ[0] = sFixed.x, seatViewQ[1] = sFixed.y, seatViewQ[2] = sFixed.z, seatViewQ[3] = sFixed.w;
            }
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
            // (SEAT HEAD, 2026-12-13: the base itself changes between the animated head and the seat frame -- boarding ends,
            // the hand-off setting changes: the view is kept from the last frame's own view frame, the new base can't rebuild it.)
            static int lastKind = -1;
            static Quat lastAk = Q(0.0f, 0.0f, 0.0f, 1.0f);
            const bool kindChanged = haveK && lastKind >= 0 && hbKind != lastKind;
            const bool resetAsked = g_hbViewReset; // (SEAT FORWARD below: a recenter this frame)
            float W = gameYaw;
            if (haveK && (hbDec != lastDec || kindChanged) && !g_hbViewReset)
            {
                const Quat oldFrame = kindChanged ? lastAk : NormalizeQ(Mul(aFor(lastDec, W), k));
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
            // SEAT FORWARD (2026-12-14, user: "Getting in vehicles at some point freezes the head so once we're in we're not
            // quite forward facing"). When the base became the seat's frame (boarding over), the branch above kept the view's
            // yaw of that instant -- the boarding animation's head, mid-turn -- as the seat's straight-ahead. In the seat's
            // frame the neutral is the SEAT's own forward (the root as animated less its base facing, game.cpp
            // SeatHeadRotation): the headset's straight-ahead = the seat's, so K = conj(base) * that frame -- a constant of
            // the skeleton. Blended in over kSeatTurnSeconds (0.6 s; a fixed 600 ms before 12-15 batch 3) from the view as it was;
            // taken at once on a recenter.
            // SEAT ZERO (settings::kSeatZeroYaw / kSeatTurnSeconds; 2026-12-15 batch 3, user: "Getting in vehicles doesn't zero the
            // player camera on the seat forward, it plays through some of the animation then offsets the camera from an earlier
            // point"; plan scratchpad inv3r/vehicle.txt A with verify1's vehicle fixes 1-4). The seat's forward is live and right,
            // but straight ahead in it was the LAST RECENTER's headset yaw: the view sat at the seat's forward + (the headset's yaw
            // now - its yaw at that recenter) -- 40-70 deg off after walking to the car (12-15 boarding 1: the headset ~73 deg from
            // the recenter). Once per seat ATTACH (vehicle::AttachCount -- not at each new seat frame: SeatHeadRotation's retry and the
            // Seated / Leaving flicker re-enter it mid-drive and would re-zero onto a glance), where you face then -- the headset's
            // yaw from g_refYaw averaged over the last 0.5 s (unit vectors: wrap-safe) -- becomes the seat's forward: zq = Rz(-seatZ)
            // between the seat frame and the headset's turn, in the view (ak * zq * R), the head bone's local turn (K * zq * R *
            // conj(K)) and the hands' / grip slots' / head IK's place (ak * zq * undo) alike; turned in with the seat frame's own
            // blend (its timer and smoothstep: a re-entered seat frame turns it in again from the kept view -- no jump). lastAk = ak *
            // zq carries it into the frame rebuilt on leaving (no snap). g_refYaw, g_refPos and the head neutrals are untouched; a
            // recenter clears it (the recenter is the zero then). Not with the seated hand-off at Everything (no seat frame: the view
            // rides the animated head) -- logged once per attach. Gate: kSeatZeroYaw && FirstPersonFeatures().
            Quat zq = Q(0.0f, 0.0f, 0.0f, 1.0f);
            Quat seatHeadK0 = Q(0.0f, 0.0f, 0.0f, 1.0f); // (SEAT HEAD TILT, 2026-12-23: K without the view pitch / tilt damping)
            bool seatHeadK0Valid = false;
            {
                static bool seatK = false;
                static Quat kSeatFrom = Q(0.0f, 0.0f, 0.0f, 1.0f);
                static unsigned long long kSeatBlendAt = 0;
                // SEAT ZERO's state: the headset's yaw from g_refYaw over the last frames (a ring, no allocation), the zero taken and
                // the attach it was taken for, the angle applied last frame (for the leaving line).
                struct YawSample
                {
                    unsigned long long t;
                    float c, s;
                };
                static YawSample ring[128] = {};
                static int ringNext = 0, ringCount = 0;
                static float ringRef = 0.0f;
                static float seatZ = 0.0f, zApplied = 0.0f;
                static unsigned zeroAttach = 0xFFFFFFFFu, handoffLogged = 0xFFFFFFFFu;
                static int zeroLogs = 0;
                const unsigned long long nowSeat = GetTickCount64();
                const unsigned attachNow = vehicle::AttachCount();
                // (batch 3 review L6) this path not run for 0.5 s (another view profile, a teardown): the seat frame's state starts
                // over on return -- a stale seatK would skip the new seat's neutral and its zero.
                static unsigned long long lastRunAt = 0;
                if (lastRunAt && nowSeat - lastRunAt > 500)
                {
                    seatK = false;
                    zApplied = 0.0f;
                }
                lastRunAt = nowSeat;
                const bool zeroOn = settings::kSeatZeroYaw && settings::FirstPersonFeatures();
                const float blendS = std::fmax(0.0f, settings::kSeatTurnSeconds);
                if (ringRef != g_refYaw) // (a recenter: the samples measured from the old yaw are dropped)
                {
                    ringRef = g_refYaw;
                    ringCount = ringNext = 0;
                }
                {
                    const float rel = std::remainder(hmdYaw - g_refYaw, 6.2831853f);
                    ring[ringNext] = YawSample{nowSeat, std::cos(rel), std::sin(rel)};
                    ringNext = (ringNext + 1) % 128;
                    ringCount = std::min(ringCount + 1, 128);
                }
                if (resetAsked) // (a recenter, in the seat or not: it is the zero now, this attach's too)
                {
                    if (seatZ != 0.0f && zeroLogs++ < 200)
                        BPVR_LOG("seat zero: cleared by the recenter (it was %.0f deg)", seatZ * 57.2958f);
                    if (seatZ != 0.0f)
                        snprintf(settings::gSeatZeroNote, sizeof(settings::gSeatZeroNote), "cleared by a recenter");
                    seatZ = 0.0f;
                    zeroAttach = attachNow;
                }
                if (hbKind == 2)
                {
                    // (2026-12-16, user: the seat zero "sets the pitch a little high, maybe 10 degrees less") the seat frame's
                    // forward tilted about its own right axis by settings::kSeatViewPitchDeg (negative = down); it turns in with
                    // the seat frame, and the hands / head bone go through k, so they stay with the view.
                    const Quat seatPitch = FromAxisAngle(V3(1.0f, 0.0f, 0.0f), settings::kSeatViewPitchDeg * 0.0174533f);
                    const Quat seatQ = NormalizeQ(Q(seatViewQ[0], seatViewQ[1], seatViewQ[2], seatViewQ[3]));
                    // VEHICLE TILT FOLLOW (settings::kVehicleTiltFollow, per vehicle; 2026-12-23, user: "Can we add a damping to the xy
                    // axes of the head rotation, so that motion sick players can reduce how much the vehicles rotation affects the
                    // view?"). The seat frame = its yaw about world up (the forward's heading) * its tilt; the tilt, split into a pitch
                    // about the yawed right axis then a roll about the pitched forward, is scaled by the setting (1 = as before, 0 = the
                    // horizon level: only the vehicle's yaw turns the view). The yaw is never touched. Everything built on kSeat -- the
                    // view, the hands / grip slots / head IK (place = akz * undo), the eye offset and the head bone (SEAT HEAD TILT
                    // below) -- follows the damped frame; the seat frame's own blend (kSeatFrom) and the kept view on leaving (lastAk)
                    // still turn it in and out without a snap. A slider change applies at once (the setting is the user's hand).
                    Quat seatD = seatQ;
                    const float tiltFollow = std::clamp(settings::kVehicleTiltFollow, 0.0f, 1.0f);
                    if (tiltFollow < 0.999f && settings::FirstPersonFeatures())
                    {
                        const Vec3 f = Rotate(seatQ, V3(0.0f, 1.0f, 0.0f));
                        if (f.x * f.x + f.y * f.y > 1e-4f) // (a forward straight up / down has no heading: left as it is)
                        {
                            const Quat level = FromAxisAngle(zAxis, YawOf(f));
                            const Quat tilt = NormalizeQ(Mul(Conjugate(level), seatQ)); // (its forward has no x: pitch, then roll)
                            const Vec3 tf = Rotate(tilt, V3(0.0f, 1.0f, 0.0f));
                            const float pitch = std::atan2(tf.z, std::sqrt(tf.x * tf.x + tf.y * tf.y));
                            const Quat pq = FromAxisAngle(V3(1.0f, 0.0f, 0.0f), pitch);
                            const Quat rq = NormalizeQ(Mul(Conjugate(pq), tilt)); // (about y, the forward)
                            const float roll = std::remainder(2.0f * std::atan2(rq.y, rq.w), 6.2831853f);
                            seatD = NormalizeQ(Mul(level, Mul(FromAxisAngle(V3(1.0f, 0.0f, 0.0f), pitch * tiltFollow),
                                                               FromAxisAngle(V3(0.0f, 1.0f, 0.0f), roll * tiltFollow))));
                            static unsigned long long tiltLogAt = 0;
                            static int tiltLogs = 0;
                            if (nowSeat - tiltLogAt > 5000 && tiltLogs < 200)
                            {
                                tiltLogAt = nowSeat;
                                ++tiltLogs;
                                BPVR_LOG("vehicle tilt follow %.2f: the seat's pitch %.1f / roll %.1f deg -> the view's %.1f / %.1f", tiltFollow, pitch * 57.2958f,
                                         roll * 57.2958f, pitch * tiltFollow * 57.2958f, roll * tiltFollow * 57.2958f);
                            }
                        }
                    }
                    const Quat kSeat = NormalizeQ(Mul(Mul(Conjugate(a0), seatD), seatPitch));
                    // SEAT HEAD TILT (2026-12-23, below): the head bone's own offset from the view -- the seat frame as it is, no pitch.
                    seatHeadK0 = NormalizeQ(Mul(Conjugate(a0), seatQ));
                    seatHeadK0Valid = true;
                    if (!seatK || resetAsked)
                    {
                        kSeatFrom = k;
                        kSeatBlendAt = seatK ? 0 : nowSeat; // (a recenter: at once)
                        const float off = YawOf(Rotate(NormalizeQ(Mul(a0, k)), V3(0.0f, 1.0f, 0.0f))) - YawOf(Rotate(NormalizeQ(Mul(a0, kSeat)), V3(0.0f, 1.0f, 0.0f)));
                        BPVR_LOG("seat forward: the view's neutral is the seat's own forward now (%s; it was %.0f deg off it, the game camera is %.0f deg off it)", seatK ? "recenter" : "seated",
                                 std::remainder(off, 6.2831853f) * 57.2958f,
                                 std::remainder(gameYaw - YawOf(Rotate(NormalizeQ(Mul(a0, kSeat)), V3(0.0f, 1.0f, 0.0f))), 6.2831853f) * 57.2958f);
                        if (!resetAsked && attachNow != zeroAttach)
                        {
                            // SEAT ZERO: taken, once for this attach -- the last 0.5 s of the headset's yaw from the recenter's.
                            float sc = 0.0f, ss = 0.0f;
                            int n = 0;
                            for (int i = 0; i < ringCount; ++i)
                                if (nowSeat - ring[i].t <= 500)
                                {
                                    sc += ring[i].c;
                                    ss += ring[i].s;
                                    ++n;
                                }
                            const float relNow = std::remainder(hmdYaw - g_refYaw, 6.2831853f);
                            seatZ = n > 0 && sc * sc + ss * ss > 1e-6f ? std::atan2(ss, sc) : relNow;
                            zeroAttach = attachNow;
                            if (zeroLogs++ < 200)
                                BPVR_LOG("seat zero: %s (seat attach #%u; the headset was %.0f deg from the last recenter's yaw -- %d samples over 0.5 s, %.0f now; the view "
                                         "%.0f deg off the seat's forward; turned in over %.2f s)",
                                         zeroOn ? "your facing now is the seat's forward" : "OFF (the setting) -- not applied", attachNow, seatZ * 57.2958f, n,
                                         relNow * 57.2958f, std::remainder(off + relNow, 6.2831853f) * 57.2958f, blendS);
                            snprintf(settings::gSeatZeroNote, sizeof(settings::gSeatZeroNote), zeroOn ? "zeroed %.0f deg at the last seat" : "off (would be %.0f deg)",
                                     seatZ * 57.2958f);
                        }
                        else if (!resetAsked && seatZ != 0.0f && zeroOn && zeroLogs++ < 200)
                            BPVR_LOG("seat zero: the seat frame is back (seat attach #%u) -- its zero (%.0f deg) turned in again with it, not taken again", attachNow,
                                     seatZ * 57.2958f);
                        seatK = true;
                    }
                    const float t = kSeatBlendAt && blendS > 0.0f ? std::fmin(1.0f, static_cast<float>(nowSeat - kSeatBlendAt) / (blendS * 1000.0f)) : 1.0f;
                    const float sm = t * t * (3.0f - 2.0f * t);
                    zApplied = zeroOn ? seatZ * sm : 0.0f;
                    if (zApplied != 0.0f)
                        zq = FromAxisAngle(zAxis, -zApplied);
                    // (2026-12-16, user: "it seems I spin 360 to the left when entering a driver seat") The view frame k and the seat
                    // zero zq turned in as two rotations over the same blend, each by its own shortest way -- k +177 deg (left) and the
                    // zero +95 deg (left) at 19:54:01, 272 deg left where the net turn was 88 deg right. Now k * zq turns in as ONE
                    // shortest rotation, and k is what is left of it after this frame's zq (k = kSeat at the end, as before).
                    if (t >= 1.0f)
                        k = kSeat;
                    else
                    {
                        const Quat zEnd = zeroOn && seatZ != 0.0f ? FromAxisAngle(zAxis, -seatZ) : Q(0.0f, 0.0f, 0.0f, 1.0f);
                        const Quat c = NormalizeQ(Slerp(kSeatFrom, NormalizeQ(Mul(kSeat, zEnd)), sm)); // k * zq: one short turn
                        k = NormalizeQ(Mul(c, Conjugate(zq)));
                    }
                }
                else
                {
                    if (seatK && zApplied != 0.0f && zeroLogs++ < 200)
                        BPVR_LOG("seat zero: kept in the view on leaving the seat frame (%.0f deg)", zApplied * 57.2958f);
                    zApplied = 0.0f;
                    seatK = false;
                    // (the seated hand-off at Everything: no seat frame, the view rides the animated head -- nothing to zero)
                    if (zeroOn && vehicle::CurrentPhase() == vehicle::Phase::Seated && settings::kHandoffSeated == 2 && handoffLogged != attachNow)
                    {
                        handoffLogged = attachNow;
                        if (zeroLogs++ < 200)
                            BPVR_LOG("seat zero: not applied -- the seated hand-off is Everything: the view rides the animated head (seat attach #%u)", attachNow);
                    }
                }
            }
            lastDec = hbDec;
            const Quat a = aFor(hbDec, W);
            const Quat ak = NormalizeQ(Mul(a, k));
            const Quat akz = NormalizeQ(Mul(ak, zq)); // (SEAT ZERO: zq is the identity outside the seat frame)
            lastKind = hbKind;
            lastAk = akz;
            // ACTION HEAD FRAME (settings::kHbActionHeadFrame; 2026-12-23, user: "the action animations for some things, such as
            // picking up ground items or opening containers don't always match the forward, as in if I'm looking to the left of the
            // object when the animation plays, my head will tilt to the right rather than forward"). The view is akz * R: the
            // animated head (its frame akz) with the headset's turn R layered on in the head's own axes. akz = its yaw Yb about
            // world up * its tilt Tb (pitch / roll: the animation's look-down at the item, relative to the BODY's forward -- the
            // game animates the head as if you faced the body). With the headset turned 40 deg left of that forward, R's yaw sat
            // on top of a head already pitched about the body's right axis: the look-down reached the eyes as a roll. Now, by the
            // full-animation boost's share (game.cpp HbAnimBoostShare: special moves, using items, interacting -- eased over
            // its blend time), the tilt is turned to where the headset faces: Tb -> Yr * Tb * conj(Yr), Yr = the headset's yaw (its
            // twist about up), so the look-down pitches the view about its own right axis. The animation's yaw and the headset's
            // own pitch / roll are unchanged; the head bone follows the view (localTurn below), the hands don't use the view.
            // On foot only (the seat frame has its own tilt -- VEHICLE TILT FOLLOW); its own ease (0.15 s) so a profile, vehicle
            // or setting change never snaps.
            Quat actE = Q(0.0f, 0.0f, 0.0f, 1.0f);
            {
                static float actW = 0.0f;
                static LARGE_INTEGER actFreq = {}, actLast = {};
                LARGE_INTEGER actNow;
                QueryPerformanceCounter(&actNow);
                if (!actFreq.QuadPart)
                    QueryPerformanceFrequency(&actFreq);
                const float actDt = actLast.QuadPart ? static_cast<float>(std::clamp(static_cast<double>(actNow.QuadPart - actLast.QuadPart) / static_cast<double>(actFreq.QuadPart), 0.0, 0.1)) : 0.0f;
                actLast = actNow;
                const bool actOn = settings::kHbActionHeadFrame && settings::FirstPersonFeatures() && hbKind != 2 && vehicle::CurrentPhase() == vehicle::Phase::None;
                const float actTarget = actOn ? std::clamp(HbAnimBoostShare(), 0.0f, 1.0f) : 0.0f;
                actW += (actTarget - actW) * std::fmin(1.0f, actDt / 0.15f);
                if (actW > 0.001f)
                {
                    auto twistZ = [](const Quat& q) {
                        const float l = std::sqrt(q.z * q.z + q.w * q.w);
                        return l > 1e-4f ? Q(0.0f, 0.0f, q.z / l, q.w / l) : Q(0.0f, 0.0f, 0.0f, 1.0f);
                    };
                    const Quat yb = twistZ(akz);
                    const Quat tb = NormalizeQ(Mul(Conjugate(yb), akz));
                    const Quat yr = twistZ(headsetTurn);
                    const Quat tbLook = NormalizeQ(Mul(Mul(yr, tb), Conjugate(yr)));
                    actE = NormalizeQ(Mul(Conjugate(tb), NormalizeQ(Slerp(tb, tbLook, actW)))); // (akz * actE = yb * the blended tilt)
                    static unsigned long long actLogAt = 0;
                    static int actLogs = 0;
                    const unsigned long long actMs = GetTickCount64();
                    if (actW > 0.5f && actMs - actLogAt > 3000 && actLogs < 200)
                    {
                        actLogAt = actMs;
                        ++actLogs;
                        BPVR_LOG("action head frame: the animated head's tilt (%.0f deg) turned %.0f deg to the headset's facing (share %.2f)",
                                 AngleBetween(tb, Q(0.0f, 0.0f, 0.0f, 1.0f)) * 57.2958f, 2.0f * std::atan2(yr.z, yr.w) * 57.2958f, actW);
                    }
                }
            }
            headRot = NormalizeQ(Mul(Mul(akz, actE), headsetTurn));
            // AER PAIR in this mode (2026-12-14, user: AER "frame to frame it felt very choppy", normal stereo "feels
            // dramatically better"). The pair hold above keeps the right eye on the left eye's rotation, because SteamVR on
            // Steam Link applies eye 0's submitted pose to both eyes -- but this block replaced the rotation afterwards with
            // the CURRENT headset's, so the right eye was drawn one game frame later in head rotation than the pose it was
            // submitted with: every head turn put the two eyes out of step (1-2 deg at an ordinary turn, flipping each pair).
            // The right eye of a pair now reuses the left eye's whole view rotation (headset, animated head, our turn W),
            // as the other profiles do; its position still comes from this frame's Head bone.
            {
                static Quat hbPairRot = Q(0.0f, 0.0f, 0.0f, 1.0f);
                static bool hbPairValid = false, logged = false;
                static unsigned hbPairSetup = 0; // (AER PAIR RESET: a fresh pair at each set-up)
                if (hbPairSetup != g_setupCount)
                {
                    hbPairSetup = g_setupCount;
                    hbPairValid = false;
                }
                if (aer)
                {
                    if (aerEye == 0 || !hbPairValid)
                    {
                        hbPairRot = headRot;
                        hbPairValid = true;
                    }
                    else
                    {
                        headRot = hbPairRot;
                        if (!logged)
                        {
                            logged = true;
                            BPVR_LOG("alternating eye (head bone): the right eye reuses the left eye's view rotation (its pair's pose)");
                        }
                    }
                }
                else
                    hbPairValid = false;
            }
            g_lastViewFwd = Rotate(headRot, V3(0, 1, 0));
            g_lastViewFwdValid = true;
            // (ACTION HEAD FRAME: actE here too -- the head bone stays the view's * conj(k))
            localTurn = NormalizeQ(Mul(Mul(k, Mul(zq, Mul(actE, headsetTurn))), Conjugate(k))); // (SEAT ZERO: zq here too -- the head bone neutral at the zero)
            // SEAT HEAD TILT (2026-12-23, user: "seat:view pitch needs to affect the pitch of the head bone so that nvgs and other head
            // meshes follow"). The head bone (game.cpp HeadBoneIk: the base head * localTurn) = the view * conj(k) -- and in the seat
            // frame k = conj(a0) * the seat * the view pitch, so the pitch (kSeatViewPitchDeg) and the tilt damping (VEHICLE TILT
            // FOLLOW) cancelled out of the head: the view looked 10 deg down, the head and its NVG / helmet stayed on the seat's
            // forward. The head is now the view * conj(k0), k0 = conj(a0) * the seat as it is (the head's true offset from the view,
            // as without either): localTurn * C, C = k * conj(k0) in the head's own axes (the identity when neither is set). Eased
            // in with the seat frame (kSeatTurnSeconds) and out after it with the last C, so the head never snaps on boarding / leaving.
            {
                static Quat seatC = Q(0.0f, 0.0f, 0.0f, 1.0f);
                static float seatCW = 0.0f;
                static unsigned long long seatCAt = 0;
                const unsigned long long cNow = GetTickCount64();
                const float cDt = seatCAt ? std::fmin(0.1f, static_cast<float>(cNow - seatCAt) * 0.001f) : 0.0f;
                seatCAt = cNow;
                const float cStep = settings::kSeatTurnSeconds > 0.01f ? cDt / settings::kSeatTurnSeconds : 1.0f;
                if (hbKind == 2 && seatHeadK0Valid)
                {
                    seatC = NormalizeQ(Mul(k, Conjugate(seatHeadK0)));
                    seatCW = std::fmin(1.0f, seatCW + cStep);
                }
                else
                    seatCW = std::fmax(0.0f, seatCW - cStep);
                if (seatCW > 0.0f)
                    localTurn = NormalizeQ(Mul(localTurn, NormalizeQ(Slerp(Q(0.0f, 0.0f, 0.0f, 1.0f), seatC, seatCW * seatCW * (3.0f - 2.0f * seatCW)))));
            }
            // (2026-12-12: decoupled, room -> world is a pure turn -- our yaw W, as in the other profiles -- not through the
            // animated head: its turn since the recenter (the shooter stance turns it a lot) swung the hands and the gun
            // round the eyes; user: the gun aim "90 degrees left", the hands' offset "doesn't make any sense". In a
            // vehicle the head's frame, so the seat turning turns them.)
            // (SEAT ZERO: akz -- the hands, the grip slots' world-to-tracking and the head IK's movement turn with the view)
            place = hbDec ? NormalizeQ(Mul(FromAxisAngle(zAxis, W), undo)) : NormalizeQ(Mul(akz, undo));
            // (2026-12-12, user: "Recenter had issues" -- log: each recenter's head neutral differed by tens of degrees,
            // because the Head bone read back already carried last frame's headset turn. The view = Head bone * K, so the eye
            // offset in the view's axes is rigid on the Head bone and needs no neutral of its own.)
            const Vec3 o = Rotate(headRot, V3(settings::kHeadBoneEyeCm[0] * 0.01f, settings::kHeadBoneEyeCm[1] * 0.01f, settings::kHeadBoneEyeCm[2] * 0.01f));
            anchor[0] = headPos[0] + o.x;
            anchor[1] = headPos[1] + o.y;
            anchor[2] = headPos[2] + o.z;
            hbAnchored = true;
        }
        // (HEAD POSITION LAG, 2026-12-17: ARM IK and WORLD TO TRACKING in this mode moved below the body IK -- they read the eyes'
        // centre, which the lag fix moves once this frame's head target is known. Neither reads what the body IK changes.)
        double hbLag[3] = {0.0, 0.0, 0.0}; // (HEAD POSITION LAG: added to the eyes' centre; the hands are rebased net of it)
        Vec3 hbSideFwd = V3(0.0f, 1.0f, 0.0f); // (LEAN: SIDEWAYS ONLY, 2026-12-23: the model's forward in the world, when hbSideOn)
        bool hbSideOn = false;
        // HEAD BONE BODY IK (game.cpp HeadBoneIk): the headset's pivot -- its position less the eye offset turned with
        // it -- against the reference (the pivot at the recenter, at the standing eye height), so nodding / turning the head
        // doesn't move the body; into the world through the head's frame (place). And the headset's turn L in the head
        // bone's own axes. (2026-12-14 evening, HEAD BONE PIVOT REFERENCE: the reference turned the eye offset by the
        // headset's CURRENT yaw, so a head turn in place read as the headset's arc round the neck and leaned the body; it
        // is the recenter's yaw and tilt now -- HeadBonePivotDiff -- and the recentre creep measures the same.)
        {
            Vec3 refEye;
            Vec3 diff = HeadBonePivotDiff(hmd, refPos, &refEye);
            const bool can = have && settings::kHeadBoneIk && settings::kPositionalMove == 2 && hbKind != 2 && vehicle::CurrentPhase() == vehicle::Phase::None &&
                             !settings::gSceneView && !settings::gTemporaryProfile;
            static FollowEpisode follow; // (BODY FOLLOWS EPISODES)
            // TURN ABOUT THE HEAD (2026-12-14 evening, settings kFollowTurnAboutHead; the same investigation, log 19:46:47-55: W
            // went -56 -> 138 deg with the head's target 2.3-2.7 m out, and every turn swung it -- and the follow's pull toward
            // it -- round the body). The head's offset is a room offset turned into the world by our yaw W, so a turn stick
            // turn swung the head's target, and the eyes riding it, round the BODY. On foot with the body decoupled (place =
            // W * undo) and Body Follows on, a turn of d keeps the head's world offset instead -- the reference turns round
            // the pivot, pivotRef' = pivotNow - Rz(-d) * (pivotNow - pivotRef), horizontal -- so the view turns about the head
            // and the body is left where it was, for the follow to bring under it. A teleport's camera jump isn't in d.
            if (hbTurnD != 0.0f && can && hbDec)
            {
                if (settings::kFollowTurnAboutHead)
                {
                    const Vec3 turned = Rotate(FromAxisAngle(zAxis, -hbTurnD), V3(diff.x, diff.y, 0.0f));
                    const float ox = diff.x - turned.x, oy = diff.y - turned.y;
                    g_refPos.x += ox;
                    g_refPos.y += oy;
                    refPos.x += ox;
                    refPos.y += oy;
                    diff.x = turned.x;
                    diff.y = turned.y;
                }
                else if (follow.on)
                {
                    // (the head's target turned with W: so does the follow's start direction)
                    const float c = std::cos(hbTurnD), sn = std::sin(hbTurnD), x = follow.dir0[0], y = follow.dir0[1];
                    follow.dir0[0] = x * c - y * sn;
                    follow.dir0[1] = x * sn + y * c;
                }
            }
            Vec3 dW = Rotate(place, diff);
            // BODY FOLLOWS in this mode (2026-12-14, user: "When hitting the end of the lean area we need to bring the body
            // underneath our head via input, to an x distance from center"). The headset's movement leans the body (the IK
            // above) until the head is the lean bound out -- "Head moves the camera up to", never more than 90% of what the
            // IK can reach -- then the left stick walks the body toward the head (the Follow settings: least input at the
            // bound, full a ramp past it) until it is within the stop distance; never to the exact centre. The recentre
            // spot moves with the body's own movement, so the head -- and the world round you -- stays where it is while
            // the body comes under it. On foot only; Positional movement = Body Follows.
            // (2026-12-14 evening, BODY FOLLOWS EPISODES -- the investigation of user: "off centre", "can't move", the camera
            // "forced back to the centre"; log 19:46:43-47:01: the sprint ended, the body ran 2.7 m past the head, every metre
            // was taken into the recentre spot, and the follow walked the body -- the camera clamped to it -- back to that stale
            // spot at full input, cancelling the player's stick. Now:
            //  - only the body's movement TOWARD the head is taken in, never past the stop distance; the rest is ordinary
            //    movement (the head rides the body) -- FollowTake;
            //  - while you move with the left stick there is no follow input at all (it was ADDED to your stick, hooks.cpp
            //    AddVrPad, and at full strength cancelled it) and the follow stays on; the recentre spot eases the head in to
            //    the stop distance over kFollowStickReanchorS (0 = off), so the body is under you when you let go;
            //  - it ends at the stop distance, level with the head, without progress for 1 s, or after 5 s, with a cooldown
            //    (FollowCheckEnd);
            //  - SAFETY NET: the head's target out past what the IK reaches for 0.2 s -- the IK holds the head at its reach
            //    and the camera rides it there -- moves the reference to that reach (NOT to the lean bound: that would jump
            //    the camera ~30 cm), so nothing is walked back metres to a stale spot;
            //  - one line per follow at its start (how far out, in the room and the headset's turn from the recenter's yaw,
            //    and what the old reference would have read) and its end (why, what was taken in / re-anchored).)
            float sx = 0.0f, sy = 0.0f, reach = 0.0f;
            const bool haveReach = HeadBoneIkReach(&reach);
            const float bound = settings::kLeanCameraCm * 0.01f;
            const float radius = std::fmax(0.05f, haveReach ? std::fmin(bound, 0.9f * reach) : bound);
            const float stop = std::fmin(settings::kFollowStopCm * 0.01f, 0.8f * radius);
            // The head's world offset (wx, wy) brought in toward the body: the reference moves by it through the room.
            auto pullIn = [&](float wx, float wy) {
                const Vec3 t = Rotate(Conjugate(place), V3(wx, wy, 0.0f));
                g_refPos.x += t.x;
                g_refPos.y += t.y;
                refPos.x += t.x;
                refPos.y += t.y;
                diff.x -= t.x;
                diff.y -= t.y;
                dW = Rotate(place, diff);
            };
            auto flatR = [&]() { return std::sqrt(dW.x * dW.x + dW.y * dW.y); };
            vrinput::PadState up;
            const bool userStick = UserMoveStick(&up); // (MOVE STICK DEAD ZONE: radial, the skip's)
            // The body's world movement since the last frame.
            float mx = 0.0f, my = 0.0f;
            bool moved = false;
            {
                static bool haveLastPlayer = false;
                static double lastPlayer[3] = {};
                double pp[3];
                if (gate.localPlayer && ReadBytes(gate.localPlayer + 0x20, pp, sizeof(pp)))
                {
                    const double ddx = pp[0] - lastPlayer[0], ddy = pp[1] - lastPlayer[1];
                    if (haveLastPlayer && ddx * ddx + ddy * ddy < 0.25) // (not a teleport)
                    {
                        mx = static_cast<float>(ddx);
                        my = static_cast<float>(ddy);
                        moved = true;
                    }
                    memcpy(lastPlayer, pp, sizeof(lastPlayer));
                    haveLastPlayer = true;
                }
                else
                    haveLastPlayer = false;
            }
            static unsigned long long overReachSince = 0, netLogAt = 0;
            static int netSince = 0;
            float r = flatR();
            if (recentredNow)
                FollowRecentred(follow, "body follows (head bone)"); // (BODY FOLLOWS BACKOFF)
            if (!can)
            {
                if (follow.on)
                    FollowEnd(follow, "body follows (head bone)", "off here (a vehicle, a scene, the setting)", 0, r, gameYaw);
                overReachSince = 0;
            }
            else
            {
                if (FollowStart(follow, r, dW.x, dW.y, radius, userStick, gameYaw) && !follow.quiet)
                {
                    const Vec3 room = Rotate(undo, diff);
                    const Vec3 e = V3(settings::kHeadBoneEyeCm[0] * 0.01f, settings::kHeadBoneEyeCm[1] * 0.01f, settings::kHeadBoneEyeCm[2] * 0.01f);
                    const Vec3 oldW = Rotate(place, diff - refEye + Rotate(FromAxisAngle(zAxis, hmdYaw), e));
                    BPVR_LOG("body follows (head bone): started -- the head is %.0f cm from the body (the lean bound %.0f cm, the IK reaches %.0f cm); in the "
                             "room side %+.0f / forward %+.0f cm off the recentre spot (its facing), the headset %+.0f deg from the recenter's yaw (the old "
                             "reference, turned with the headset, would have read %.0f cm); your stick %s",
                             r * 100.0f, radius * 100.0f, reach * 100.0f, room.x * 100.0f, room.y * 100.0f,
                             std::remainder(hmdYaw - g_refYaw, 6.2831853f) * 57.2958f, std::sqrt(oldW.x * oldW.x + oldW.y * oldW.y) * 100.0f,
                             userStick ? "in use" : "not in use");
                }
                if (follow.on && moved && !userStick)
                {
                    const float take = FollowTake(r, dW.x, dW.y, mx, my, stop);
                    if (take > 0.0f)
                    {
                        pullIn(dW.x / r * take, dW.y / r * take);
                        follow.absorbed += take;
                        r = flatR();
                    }
                }
                // SAFETY NET (above): past the IK's reach for 0.2 s.
                const unsigned long long nowMs = GetTickCount64();
                if (haveReach && reach > 0.05f && r > reach)
                {
                    if (!overReachSince)
                        overReachSince = nowMs;
                    else if (nowMs - overReachSince >= 200)
                    {
                        const float r0 = r, cut = r - reach;
                        pullIn(dW.x / r * cut, dW.y / r * cut);
                        r = flatR();
                        if (follow.on)
                            follow.netMoved += cut;
                        overReachSince = 0;
                        ++netSince;
                        if (nowMs - netLogAt >= 1000)
                        {
                            BPVR_LOG("body follows (head bone): the head's target was %.0f cm out for 0.2 s, past what the IK reaches (%.0f cm) -- the reference "
                                     "moved %.0f cm in, to where the IK holds the head (the camera stays)%s; your stick %s",
                                     r0 * 100.0f, reach * 100.0f, cut * 100.0f, netSince > 1 ? " (more since the last line)" : "", userStick ? "in use" : "not in use");
                            netLogAt = nowMs;
                            netSince = 0;
                        }
                    }
                }
                else
                    overReachSince = 0;
                // Your stick: the head eased in to the stop distance (above).
                if (follow.on && userStick && settings::kFollowStickReanchorS > 0.0f && r > std::fmax(stop, 0.001f) && steerDt > 0.0f)
                {
                    const float cut = (r - stop) * (1.0f - std::exp(-steerDt / settings::kFollowStickReanchorS));
                    pullIn(dW.x / r * cut, dW.y / r * cut);
                    follow.reanchored += cut;
                    r = flatR();
                }
                if (follow.on)
                {
                    unsigned cooldown = 0;
                    if (const char* why = FollowCheckEnd(follow, r, dW.x, dW.y, stop, userStick, steerDt, &cooldown))
                        FollowEnd(follow, "body follows (head bone)", recentredNow ? "a recenter" : why, cooldown, r, gameYaw);
                }
                if (follow.on && !userStick && r > 0.001f) // (your stick: no follow input at all)
                {
                    const float ramp = std::fmax(0.01f, settings::kFollowRampCm * 0.01f);
                    const float m = settings::kFollowMinInput + (1.0f - settings::kFollowMinInput) * std::fmin(1.0f, std::fmax(0.0f, (r - radius) / ramp));
                    // (the game moves the player in its camera's frame: the world direction turned into it)
                    const float c = std::cos(camYawRaw), sn = std::sin(camYawRaw);
                    sx = (dW.x * c + dW.y * sn) / r * m;
                    sy = (-dW.x * sn + dW.y * c) / r * m;
                }
            }
            const float dArr[3] = {dW.x, dW.y, dW.z};
            const float qArr[4] = {localTurn.x, localTurn.y, localTurn.z, localTurn.w};
            SetHeadBoneIkTarget(dArr, qArr);
            SetFollowStick(sx, sy);
            // LEAN: SIDEWAYS ONLY (settings::kLeanSideOnly, 2026-12-23; user: "give me a toggle to ignore forward/backwards lean,
            // allowing only lateral leaning"): the solve (game.cpp HeadBoneIk) drops the target's forward / back part in the model's
            // frame (+Y, the character rotation the Head bone is placed with), so the spine and hips stay centred that way; the
            // eyes add that part themselves -- the view keeps your real head position. Body Follows still reads the whole offset.
            {
                static int lastSideOnly = -1;
                if (lastSideOnly != (settings::kLeanSideOnly ? 1 : 0))
                {
                    if (lastSideOnly >= 0)
                        BPVR_LOG("lean: sideways only %s (head bone IK)", settings::kLeanSideOnly ? "ON -- the spine / hips ignore forward / back, the view carries it"
                                                                                                    : "off");
                    lastSideOnly = settings::kLeanSideOnly ? 1 : 0;
                }
                float fq[4];
                if (settings::kLeanSideOnly && settings::kHeadBoneIk && have && hbAnchored && hbKind != 2 && vehicle::CurrentPhase() == vehicle::Phase::None && !settings::gSceneView &&
                    !settings::gTemporaryProfile && HeadBoneFrameRotation(fq))
                {
                    hbSideFwd = Rotate(NormalizeQ(Q(fq[0], fq[1], fq[2], fq[3])), V3(0.0f, 1.0f, 0.0f));
                    const float along = dW.x * hbSideFwd.x + dW.y * hbSideFwd.y + dW.z * hbSideFwd.z;
                    hbSideOn = true;
                    anchor[0] += hbSideFwd.x * along;
                    anchor[1] += hbSideFwd.y * along;
                    anchor[2] += hbSideFwd.z * along;
                }
            }
            if (can)
                snprintf(settings::gLeanNote, sizeof(settings::gLeanNote), "head %.0f cm from the body%s (bound %.0f)", r * 100.0f,
                         follow.on ? (userStick ? ", following (your stick)" : ", body following") : "", radius * 100.0f);
            else
                snprintf(settings::gLeanNote, sizeof(settings::gLeanNote), "head bone: the body IK leans%s", settings::kPositionalMove == 2 ? "" : "; follow off");
            // HEAD POSITION LAG (settings::kHbHeadPosLagFix "Head: remove one frame of position lag", on; 2026-12-17, wf5 head
            // analysis point 4, confirmed by its check). The pose solve runs BEFORE this callback, so the Head bone read back above
            // -- and the eyes riding it -- carried the head target sent at the PREVIOUS callback: every real head movement (a nod's
            // pivot share, a duck, a step in the room) reached the view a game frame late (~35 ms at 29 fps). Two parts:
            //  - at the solve (HeadIkNewest, game.cpp HeadBoneIk): the target sent here is moved on by the headset's own head-pivot
            //    movement since, from its newest sample -- the Head bone, the head's meshes and the hands placed on it (HANDS AT
            //    THE SOLVE) follow the headset of about this frame, together;
            //  - here: the eyes add what is left -- the head pivot's movement from the one the solve's target stood for to this
            //    frame's, turned into the world, at most 5 cm -- and only while the solve reached its target (all of it under a
            //    0.5 cm miss, none past 1.5 cm: past the IK's reach the head doesn't follow, so the view mustn't either).
            // On foot only (the solve zeroes the target in a seat), not in the seat frame, a scene or a temporary profile. The hands
            // below are rebased on the Head bone + this, so they don't move twice. Reference moves (Body Follows' take, the turn
            // about the head, a recenter, the safety net) keep their old timing. Off: the eyes exactly as before.
            {
                HeadBoneIkSolve used;
                const bool lagOn = settings::kHbHeadPosLagFix && settings::FirstPersonFeatures() && have && settings::kHeadBoneIk && hbAnchored && hbKind != 2 &&
                                   vehicle::CurrentPhase() == vehicle::Phase::None && !settings::gSceneView && !settings::gTemporaryProfile;
                const Vec3 eHb = V3(settings::kHeadBoneEyeCm[0] * 0.01f, settings::kHeadBoneEyeCm[1] * 0.01f, settings::kHeadBoneEyeCm[2] * 0.01f);
                const Vec3 pivotNow = hmd.position - Rotate(hmd.rotation, eHb);
                {
                    std::lock_guard<std::mutex> lock(g_hbSentMutex); // (for the next solve: HeadIkNewest)
                    g_hbSentOk = lagOn;
                    memcpy(g_hbSentDelta, dArr, sizeof(g_hbSentDelta));
                    g_hbSentPivot = pivotNow;
                    g_hbSentPlace = place;
                    g_hbSentSeq = head.sequence;
                    g_hbSentTick = GetTickCount64();
                }
                static float lagSum = 0.0f, lagMax = 0.0f, lagZSum = 0.0f, predSum = 0.0f, predMax = 0.0f;
                static int lagFrames = 0, lagEased = 0, lagNoSolve = 0, lagNewer = 0, lagLogs = 0;
                static unsigned long long lagLogAt = 0;
                if (lagOn)
                {
                    if (HeadBoneIkLastSolve(&used) && used.onFoot && used.pivotOk)
                    {
                        const float w = std::clamp((0.015f - used.miss) / 0.01f, 0.0f, 1.0f);
                        Vec3 c = Rotate(place, pivotNow - V3(used.pivotUsed[0], used.pivotUsed[1], used.pivotUsed[2])) * w;
                        if (hbSideOn) // (LEAN: SIDEWAYS ONLY: the forward part is already in the eyes, whole -- not twice)
                            c = c - hbSideFwd * (c.x * hbSideFwd.x + c.y * hbSideFwd.y + c.z * hbSideFwd.z);
                        const float len = Length(c);
                        if (len > 0.05f)
                            c = c * (0.05f / len);
                        hbLag[0] = c.x;
                        hbLag[1] = c.y;
                        hbLag[2] = c.z;
                        for (int kk = 0; kk < 3; ++kk)
                            anchor[kk] += hbLag[kk];
                        const float applied = std::fmin(len, 0.05f);
                        lagSum += applied;
                        lagMax = std::fmax(lagMax, applied);
                        lagZSum += std::fabs(c.z);
                        predSum += used.predicted;
                        predMax = std::fmax(predMax, used.predicted);
                        ++lagFrames;
                        if (w < 1.0f)
                            ++lagEased;
                        if (used.newerSample)
                            ++lagNewer;
                    }
                    else
                        ++lagNoSolve;
                    const unsigned long long nowLag = GetTickCount64();
                    if (!lagLogAt)
                        lagLogAt = nowLag;
                    else if (nowLag - lagLogAt >= 10000 && lagLogs < 180)
                    {
                        ++lagLogs;
                        BPVR_LOG("head position lag (10 s): the solve moved the head on by avg %.2f / max %.2f cm (a newer headset sample in %d of %d frames); "
                                 "the view added avg %.2f cm (vertical %.2f), max %.2f cm; %d eased (the IK missing its target), %d without a fresh solve%s",
                                 lagFrames ? predSum / lagFrames * 100.0f : 0.0f, predMax * 100.0f, lagNewer, lagFrames,
                                 lagFrames ? lagSum / lagFrames * 100.0f : 0.0f, lagFrames ? lagZSum / lagFrames * 100.0f : 0.0f, lagMax * 100.0f, lagEased,
                                 lagNoSolve, lagLogs == 180 ? " -- the last of these lines this session" : "");
                        lagLogAt = nowLag;
                        lagSum = lagMax = lagZSum = predSum = predMax = 0.0f;
                        lagFrames = lagEased = lagNoSolve = lagNewer = 0;
                    }
                }
            }
            // HEAD HEIGHT CHECK (2026-12-17; wf5 head analysis "diagnostic first"): 5 lines a second for 10 s after each recenter
            // / standing height button, at most 600 a session -- the headset's own pitch and raw height, the level-look eye height
            // and the reference (standing eye height + the slow re-centre), the last solve's model offset, hips drop, lean and
            // miss, and the eyes' height against the 1:1 expectation: the animated head + the reference's eye offset height +
            // (headset height - reference height). Same-frame samples to fit the neck's real pivot from.
            {
                static unsigned long long checkAt = 0;
                static int checkLines = 0;
                const unsigned long long nowChk = GetTickCount64();
                if (hbAnchored && nowChk < g_hbHeightCheckUntil && nowChk - checkAt >= 200 && checkLines < 600)
                {
                    checkAt = nowChk;
                    ++checkLines;
                    const Vec3 hfc = ForwardOf(hmd.rotation);
                    const float pitch = std::asin(std::clamp(hfc.z, -1.0f, 1.0f)) * 57.2958f;
                    HeadBoneIkSolve sv;
                    if (HeadBoneIkLastSolve(&sv))
                    {
                        const double animZ = headPos[2] - sv.achieved[2];
                        const double eyeErr = anchor[2] - (animZ + refEye.z + hmd.position.z - refPos.z);
                        BPVR_LOG("head height check: pitch %+.0f deg, headset %.1f cm, level look %.1f cm, reference %.1f cm (standing %.1f, re-centre %+.1f); "
                                 "model d %+.1f %+.1f %+.1f cm -> hips down %.1f cm, lean %.0f deg, miss %.1f cm; eyes %+.1f cm off the expected height (lag fix "
                                 "%+.1f cm)%s",
                                 pitch, hmd.position.z * 100.0f, LevelEyeHeight(hmd) * 100.0f, refPos.z * 100.0f, settings::kStandingHeightCm,
                                 HeightRecentreOn() ? g_hbHeightCreep * 100.0f : 0.0f, sv.dModel[0] * 100.0f, sv.dModel[1] * 100.0f, sv.dModel[2] * 100.0f,
                                 sv.drop * 100.0f, sv.leanDeg, sv.miss * 100.0f, eyeErr * 100.0, hbLag[2] * 100.0,
                                 checkLines == 600 ? " -- the last of these lines this session" : "");
                    }
                    else
                        BPVR_LOG("head height check: pitch %+.0f deg, headset %.1f cm, level look %.1f cm, reference %.1f cm -- no head bone solve in the last "
                                 "0.1 s%s",
                                 pitch, hmd.position.z * 100.0f, LevelEyeHeight(hmd) * 100.0f, refPos.z * 100.0f,
                                 checkLines == 600 ? " -- the last of these lines this session" : "");
                }
            }
        }
        // ARM IK in this mode (2026-12-12, user: "add arm IK"): the controllers placed off the eyes' centre through the
        // head's frame -- world = eyes + place * (controller - headset), place = A * K * undo -- so the hands sit where the
        // controllers are in the view; rebased (game.cpp HAND REBASE) on the Head bone the game thread reads next.
        // (HEAD POSITION LAG, 2026-12-17: after the body IK now; the offsets from the Head bone are taken net of the lag fix --
        // the next solve's Head bone already carries this frame's head target, so counting it again would move the hands twice.)
        if (have && (settings::ArmIkOn() || settings::WeaponToControllerOn()))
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
                        rel[side][kk] = pos[side][kk] - (headPos[kk] + hbLag[kk]);
                    const Quat r = NormalizeQ(Mul(place, c.rotation));
                    rot[side][0] = r.x;
                    rot[side][1] = r.y;
                    rot[side][2] = r.z;
                    rot[side][3] = r.w;
                }
                SetHandTargets(valid, pos, rot);
                SetHandHeadOffsets(valid, rel);
                // HANDS AT THE SOLVE (2026-12-16): the placement above, for NewestHandRel at the next pose solve.
                std::lock_guard<std::mutex> lock(g_handBasisMutex);
                g_handBasisPlace = place;
                for (int kk = 0; kk < 3; ++kk)
                    g_handBasisEyeOff[kk] = anchor[kk] - (headPos[kk] + hbLag[kk]);
                g_handBasisB = NormalizeQ(Mul(headRot, Conjugate(hmd.rotation)));
                g_handBasisHmdRot = hmd.rotation;
                g_handBasisTick = GetTickCount64();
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
        if (static_cast<int>(have) != lastHave)
        {
            lastHave = have;
            BPVR_LOG("first person head bone: %s", have ? "eyes at the Head bone" : "no player pose yet: eyes at the game camera");
        }
    }
    if (dblKeep) // (SCENE DOUBLE, third person off: the double's view, above)
    {
        memcpy(anchor, dblAnchor, sizeof(dblAnchor));
        headRot = dblRot;
        headOffset = dblOffset;
    }
    const Vec3 right = RightOf(headRot), forward = ForwardOf(headRot), up = UpOf(headRot);
    // AUDIO LISTENER AT THE EYES (2026-12-20, audiolistener.cpp): the game's listener to the centre eye, once a frame.
    {
        const double eyeC[3] = {anchor[0] + headOffset.x, anchor[1] + headOffset.y, anchor[2] + headOffset.z};
        const float r3[3] = {right.x, right.y, right.z}, f3[3] = {forward.x, forward.y, forward.z}, u3[3] = {up.x, up.y, up.z};
        audiolistener::Frame(true, eyeC, r3, f3, u3);
        // VIEW CENTRE AIM (game.cpp, 2026-12-23; user: "fix the third person aim so it fires at center"): the centre eye and its
        // axes for Third Person's shots, with the game camera's forward for the log.
        Vec3 cf = cam.forward;
        if (!Normalize(&cf))
            cf = forward;
        const float c3[3] = {cf.x, cf.y, cf.z};
        SetViewCentreAim(eyeC, r3, f3, u3, c3);
    }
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
    // ROW TRIM (2026-12-18; settings::kTrimRows, TrimRowsFor above; user: "Trim it next"): two views (mode 0) keep the
    // centred frustum's pixels but render only the rows an eye shows. Both views keep [-halfH, halfH] and the bottom -halfV;
    // each view's rectangle starts at row k of the output's H rows (one k for both) and its top tangent is vtTrim = halfV -
    // 2 halfV k / H, the tangent of row k in the untrimmed centred image -- the rectangle's rows are that image's rows k..H,
    // pixel for pixel. The aspect scale is taken against the rectangle's own pixel aspect (W/2) / (H - k): the builder sizes
    // the projection from the rounded pixel rectangle, so the whole half's aspect would make it 1.19x too wide (Quest 3).
    // g_viewFrustum carries the trimmed top (sun tiles, VRS, the HUD shift, the AO copy read it); the stamp's camTan keeps the
    // whole half's frame (scopeview maps camTan over the whole half; its rows inside the rectangle are unchanged), and
    // tanHalfV stays halfV, so the worker's crop -- v from (halfV - up) / (2 halfV) -- lies inside the rectangle. Not mode 1:
    // that zeroes tanHalfV (the whole half submitted, the stale band too) and uses each eye's own top. AER isn't trimmed (its
    // exact frustum already fills the half), and switching AER <-> two views now changes the eye's size (a set of targets is
    // built once there). Not changed: sharpen / SMAA run over the whole half (the 4 guard rows keep their taps off what is
    // submitted); the game's vignette (if on) takes the rectangle's centre as its own (a darker top band, as in AER).
    float halfH = 0.0f, halfV = 0.0f;
    for (const vr::EyeInfo& e : eyes)
    {
        halfH = std::fmax(halfH, std::fmax(std::fabs(e.tanLeft), std::fabs(e.tanRight)));
        halfV = std::fmax(halfV, std::fmax(std::fabs(e.tanTop), std::fabs(e.tanBottom)));
    }
    const bool noTangents = halfH < 0.2f || halfV < 0.2f; // (ROW TRIM: never trimmed from the made-up 1.0)
    if (noTangents)
        halfH = halfV = 1.0f;
    // DRONE AIM AT THE VIEW CENTRE (above, 2026-12-23): centred frusta this frame update -- not exact on either axis, no row / column
    // trim, the stamp's half-extents for the worker's crop.
    const bool aimCentred = g_aimCentred && !noTangents;
    // ROW TRIM: this frame's k (0 = none) and the trimmed views' top tangent and pixel aspect, from the output height the
    // engine sizes the rectangles with (kept at the back buffer's by SyncOutputSize).
    const float outH = size[1];
    float trimUp = 0.0f;
    // (FRAME-SEQUENTIAL, BOTH EYES PER FRAME, 2026-12-20: never trimmed -- exact frusta, each view its own whole output)
    const int trimK = !aer && !fseq && settings::kTrimRows && !noTangents && !aimCentred ? TrimRowsFor(eyes, outH, &trimUp) : 0;
    const float vtTrim = trimK > 0 ? halfV - 2.0f * halfV * static_cast<float>(trimK) / outH : halfV;
    const float trimAspect = trimK > 0 ? size[0] * 0.5f / (outH - static_cast<float>(trimK)) : eyeAspect;
    bool trimApplied = false; // (the main view got the trimmed rectangle this frame update)
    // COLUMN TRIM (2026-12-20; TrimColumnsFor above; user: "Trim the right eye's unused columns inside two-view ... build this"):
    // the columns each view leaves out of its half, {cl, cr} (0 = none), from the output width the engine sizes the rectangles
    // with -- two views only, never from the made-up 1.0 nor with an exact horizontal (projection mode 2). Each trimmed view keeps
    // the bottom -halfV and the row trim's top, gets hl / hr = the kept columns' outer edges and its own pixel aspect (W/2 - cl -
    // cr) / (H - k); the stamp keeps the whole half's frame (camTan) and tanHalfH = halfH, so the worker's crop -- u from (tanLeft /
    // halfH + 1) / 2 to (tanRight / halfH + 1) / 2 -- lies inside the rectangle, exactly as the row trim keeps tanHalfV.
    const float outW = size[0], halfWpx = size[0] * 0.5f;
    int colTrim[2][2] = {};
    // (2026-12-20, frame-sequential merged to master: never in frame-sequential -- exact frusta, each eye a whole output)
    if (!aer && !fseq && !noTangents && !aimCentred && settings::ProjectionMode() < 2) // (DRONE AIM AT THE VIEW CENTRE: none)
        TrimColumnsFor(eyes, halfWpx, settings::kTrimColumns, colTrim);
    // Views of DIFFERENT widths ("Right eye") need "TAA history per eye": the game's one TAA object serves both views, and its
    // history check (slot 9, GRB.exe+37193B0) remakes its textures whenever the target's size differs -- without the per-view
    // state swap (taa.cpp) it would do so at every view, every frame: no history, no AA. Then no column trim (said in the log).
    const bool colTaaBlocked = settings::kAntiAliasing && !settings::kTaaPerEyeHistory &&
                               colTrim[0][0] + colTrim[0][1] != colTrim[1][0] + colTrim[1][1];
    if (colTaaBlocked)
        memset(colTrim, 0, sizeof(colTrim));
    bool colApplied[2] = {}; // (the view got its column-trimmed rectangle this frame update)
    float viewFr[2][4] = {}; // (the frustum each two-view view renders this frame update: the AO copies below)
    float aspectLog = eyeAspect;
    float vfovLog = 0.0f;
    const uintptr_t views[2] = {g_main, g_view2};
    // Which eye goes into which view this frame. Two-view stereo: left -> main, right -> second. ALTERNATING EYE: this
    // frame's eye -> main (it renders every frame). (The AER tests that isolated the AER pop-in -- same eye twice,
    // second view rendering, second view posed but skipped -- were removed 2026-11-26: the pop-in was the game's
    // skipped GPU readbacks, readback.cpp.)
    // EYE LEAD (settings::kEyeLeadFrames) + RENDER-TIME POSITION PROBE (above): the character's movement since the last
    // frame update (entity +0x20 at consecutive frame updates of the same entity). (2026-12-14, the review) The lead is the
    // VELOCITY over the measured interval times a smoothed frame time, so a hitch's long step doesn't throw the next frame
    // ahead; a step whose speed jumps by more than 25 m/s against the last one (a snap: vehicle entry, respawn, teleport)
    // keeps the last velocity instead; none in a cutscene's view. The views are written that far ahead; the stamp keeps
    // the callback's place.
    double lead[3] = {};
    {
        static double lastP[3] = {}, vel[3] = {};
        static uint64_t lastSeq = 0;
        static uintptr_t lastEntity = 0;
        static LARGE_INTEGER lastQpc{}, qpcFreq{};
        static double typicalDt = 1.0 / 45.0;
        uint64_t seq;
        {
            std::lock_guard<std::mutex> lock(g_stampMutex);
            seq = g_layoutSeq + 1; // (this frame update)
        }
        LARGE_INTEGER nowQpc;
        QueryPerformanceCounter(&nowQpc);
        if (!qpcFreq.QuadPart)
            QueryPerformanceFrequency(&qpcFreq);
        const uintptr_t lp = ReadGate().localPlayer;
        double p[3];
        if (lp && ReadBytes(lp + 0x20, p, sizeof(p)))
        {
            double d[3] = {p[0] - lastP[0], p[1] - lastP[1], p[2] - lastP[2]};
            const double dt = static_cast<double>(nowQpc.QuadPart - lastQpc.QuadPart) / qpcFreq.QuadPart;
            const bool chain = lastSeq && seq == lastSeq + 1 && lp == lastEntity && dt > 0.002 && dt < 0.25;
            fsTeleport = !chain; // (FRAME SYNTHESIS: a broken position chain -- new entity, gap -- isn't synthesized across)
            if (chain)
            {
                const double v[3] = {d[0] / dt, d[1] / dt, d[2] / dt};
                const double jump = std::sqrt((v[0] - vel[0]) * (v[0] - vel[0]) + (v[1] - vel[1]) * (v[1] - vel[1]) + (v[2] - vel[2]) * (v[2] - vel[2]));
                if (jump < 25.0)
                {
                    memcpy(vel, v, sizeof(vel));
                }
                else
                    fsTeleport = true; // (FRAME SYNTHESIS: a snap -- vehicle entry, respawn, teleport)
                typicalDt += (std::fmin(dt, 0.1) - typicalDt) * 0.1;
            }
            else
            {
                vel[0] = vel[1] = vel[2] = 0.0;
                d[0] = d[1] = d[2] = 0.0;
            }
            if (!settings::gSceneView && settings::kEyeLeadFrames > 0.0f)
                for (int k = 0; k < 3; ++k)
                    lead[k] = vel[k] * typicalDt * settings::kEyeLeadFrames;
            memcpy(lastP, p, sizeof(lastP));
            lastSeq = seq;
            lastEntity = lp;
            lastQpc = nowQpc;
            std::lock_guard<std::mutex> lock(g_probeMutex);
            const long long cb = g_callbacks.load();
            ProbeEntry& pe = g_probeRing[cb & 3];
            pe.cb = cb;
            pe.entity = lp;
            memcpy(pe.pos, p, sizeof(pe.pos));
            memcpy(pe.move, d, sizeof(pe.move));
        }
        else
            lastSeq = 0;
    }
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
        // The frustum this half renders: [hl, hr] x [vb, vt] in tangents, up-positive. (FRAME-SEQUENTIAL: always exact -- but with DRONE
        // AIM AT THE VIEW CENTRE centred on both axes, 2026-12-23.)
        const bool exactH = !aimCentred && (fseq || settings::ProjectionMode() >= 2), exactV = !aimCentred && (fseq || settings::ProjectionMode() >= 1);
        // ROW TRIM (above): a trimmed view's top is vtTrim and its pixel aspect the rectangle's (never on an exact vertical).
        const bool trimView = trimK > 0 && !exactV;
        // COLUMN TRIM (above): this view's left-out columns (the job's view: 0 main, 1 second; AER: none).
        const int vi = target == g_main ? 0 : 1;
        const int cl = aer ? 0 : colTrim[vi][0], cr = aer ? 0 : colTrim[vi][1];
        const bool colView = cl > 0 || cr > 0;
        const float hlFull = exactH ? l : -halfH, hrFull = exactH ? r : halfH; // (the whole half's: the stamp's camTan)
        const float hl = colView ? -halfH + 2.0f * halfH * static_cast<float>(cl) / halfWpx : hlFull;
        const float hr = colView ? halfH - 2.0f * halfH * static_cast<float>(cr) / halfWpx : hrFull;
        const float vb = exactV ? b : -halfV, vt = exactV ? t : trimView ? vtTrim : halfV;
        // BINOCULARS, ZOOM IN THE RENDER (2026-12-25; user: "The hud of the binoculars is cut off on the sides" -> "try keeping the hud
        // unzoomed first"): the field divided by the magnification, so the game renders the zoomed scene itself and draws its HUD
        // after it at the normal size. The off-centre and the aspect below are ratios of the frustum, unchanged by a uniform zoom; the
        // stamp (camTan), the submit crop, g_viewFrustum (the HUD shift, VRS, sun tiles) keep the eye's whole frame.
        const float vfov = 2.0f * std::atan((vt - vb) * 0.5f / binoview::RenderZoom());
        // (COLUMN TRIM: the rectangle's own pixel aspect, its kept columns over its rows; untrimmed exactly as before)
        const float viewAspect = colView ? (halfWpx - static_cast<float>(cl + cr)) / (outH - static_cast<float>(trimView ? trimK : 0))
                                 : trimView ? trimAspect : eyeAspect;
        const float aspectScale = viewAspect > 0.01f ? ((hr - hl) / (vt - vb)) / viewAspect : 1.0f;
        const float offCenter[2] = {(hr + hl) / (hr - hl), (vt + vb) / (vt - vb)};
        // ROW TRIM: the view's rectangle -- rows k.. of its half when trimmed, else the whole half (AER: the main view's left
        // half) -- written only when it differs, before UpdateMatrices below, so rectangle and projection change together in
        // this frame update (also right after a set-up, which writes whole halves, and when the setting is switched).
        // (2026-12-20, COLUMN TRIM: and only its kept columns of the half.)
        // FRAME-SEQUENTIAL (2026-12-19): no rectangle at all -- the main view keeps the game's own (the projection below is against
        // the whole frame's pixel aspect, eyeAspect). (2026-12-20, merged to master; user: "I would like to remove the two view AER and
        // the two image (experimental), and merge in the sequential frame rendering to master": two images' O2 rectangle here removed.)
        if (!fseq)
        {
            float rect[4];
            EyeRectCols(target == g_main ? 0.0f : 0.5f, cl, cr, trimView ? trimK : 0, outW, outH, rect);
            EnsureRect(target, rect);
            if (trimView && target == g_main)
                trimApplied = true;
            if (!aer)
            {
                colApplied[vi] = colView;
                // (COLUMN TRIM: what the view renders, for ViewRect: its part of the half and its pixel size)
                const float kRows = static_cast<float>(trimView ? trimK : 0);
                g_viewUv[vi][0].store(static_cast<float>(cl) / halfWpx, std::memory_order_relaxed);
                g_viewUv[vi][1].store(outH > 0.0f ? kRows / outH : 0.0f, std::memory_order_relaxed);
                g_viewUv[vi][2].store(1.0f - static_cast<float>(cr) / halfWpx, std::memory_order_relaxed);
                g_viewUv[vi][3].store(1.0f, std::memory_order_relaxed);
                g_viewPx[vi][0].store(static_cast<int>(std::lround(halfWpx)) - cl - cr, std::memory_order_relaxed);
                g_viewPx[vi][1].store(static_cast<int>(std::lround(outH)) - (trimView ? trimK : 0), std::memory_order_relaxed);
                viewFr[vi][0] = hl;
                viewFr[vi][1] = hr;
                viewFr[vi][2] = vb;
                viewFr[vi][3] = vt;
            }
        }
        else if (both && target == g_view2)
        {
            // FRAME-SEQUENTIAL, BOTH EYES PER FRAME (above): the right eye's view fills O2, and O2 is kept at the main output's size --
            // the same pixels as the left eye's whole frame, so the projection below (eyeAspect) is right for it too. (The main view:
            // no rectangle, as frame-sequential.)
            float rect[4] = {0.0f, 0.0f, 1.0f, 1.0f};
            EnsureO2Size(static_cast<int>(size[0] + 0.5f), static_cast<int>(size[1] + 0.5f), 0);
            EnsureRect(target, rect);
        }
        if (target == g_main)
        {
            // ADS (2026-11-29, user: the alignment ADS "zooms in"): the game's own vertical FOV as its camera wrote it
            // this frame (replaced below), logged when it changes -- whether its ADS zoom reaches the view this way.
            static float loggedFov = -1.0f;
            static int fovLogs = 0;
            float gameFov = 0.0f;
            const bool haveGameFov = Read(target + kViewVFov, &gameFov);
            // (BINOCULARS, 2026-12-24: the game's own field each frame -- the binoculars' zoom steps narrow it. Before ours is written:
            // a frame whose value is still ours from the last one, about the eyes' 100 deg, is left out.)
            if (haveGameFov && std::fabs(gameFov - vfov) > 0.001f)
                binoview::NoteGameFov(gameFov);
            if (haveGameFov && std::fabs(gameFov - vfov) > 0.001f && std::fabs(gameFov - loggedFov) > 0.0175f &&
                fovLogs < 40)
            {
                ++fovLogs;
                loggedFov = gameFov;
                BPVR_LOG("game fov: the game's camera asks %.1f deg vertical (the eyes get %.1f)", gameFov * 57.2958f, vfov * 57.2958f);
            }
        }
        Write(target + kViewVFov, vfov);
        if (target == g_main)
            binoview::NoteOurFov(vfov);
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
        {
            vfovLog = vfov;
            aspectLog = viewAspect;
        }
        {
            // For the sun tile fix (suntiles.cpp): the frustum this view renders, in tangents. (ROW TRIM: the trimmed top;
            // VRS, the HUD shift and the AO copy read it too.)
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
        double pos[3] = {anchor[0] + off.x, anchor[1] + off.y, anchor[2] + off.z};
        // AER PAIR POSITION (settings::kAerPairPosition): the right eye's offset from its IPD point measured, and with "Head held
        // (body moves)" the right eye moved there -- the view and its stamp only; the hands, the IK and SetEyeWorld below keep the
        // real head point (anchor).
        if (aer)
            AerPairStep(e, aerPair, anchor, headOffset, Rotate(headRot, eyeLocal), pos);
        const double viewPos[3] = {pos[0] + lead[0], pos[1] + lead[1], pos[2] + lead[2]}; // (EYE LEAD: the view only)
        WriteViewPose(target, viewPos, right, forward, up);
        if (target == g_main)
            memcpy(lastWrittenLeft, viewPos, sizeof(lastWrittenLeft)); // what the main view holds (staleness check)
        // SCOPE VIEW (scopeview.cpp): this eye's camera and frustum, with the frame's stamp. (Without the eye lead: the
        // optic's window is placed from the callback's gun, so the eye stays in the callback's frame with it -- the two
        // keep their relation as drawn.)
        stamp.camValid[e] = true;
        memcpy(stamp.camPos[e], pos, sizeof(pos));
        const float axes[9] = {right.x, right.y, right.z, forward.x, forward.y, forward.z, up.x, up.y, up.z};
        memcpy(stamp.camAxes[e], axes, sizeof(axes));
        // (ROW TRIM: the whole half's frame, -halfV..halfV -- scopeview maps camTan over the whole half, whose rows inside the
        // rectangle are that frame's, unchanged. 2026-12-20, COLUMN TRIM: and -halfH..halfH across, the same way.)
        const float tan4[4] = {hlFull, hrFull, vb, trimView ? halfV : vt};
        memcpy(stamp.camTan[e], tan4, sizeof(tan4));
        // FRAME SYNTHESIS (fs.h, 2026-12-19): this eye's centre (its position less its own offset turned with the view) and the
        // callbacks its rotation and position come from (AER: the right eye's rotation is the pair's left frame's).
        const Vec3 fsOff = Rotate(headRot, eyeLocal);
        stamp.fsCentre[e][0] = pos[0] - fsOff.x;
        stamp.fsCentre[e][1] = pos[1] - fsOff.y;
        stamp.fsCentre[e][2] = pos[2] - fsOff.z;
        stamp.fsEyeRotTime[e] = fsRotTime;
        stamp.fsEyePosTime[e] = fsNow;
    }
    // TWO IMAGES (above): SetOutputSize on O2 faulted in EnsureO2Size -- O2 parked by the teardown (it still passes O2Valid), two
    // images off for the session, and stereo set up again next frame with two views (this frame isn't shown).
    if (g_o2ResizeFault)
    {
        g_o2ResizeFault = false;
        TeardownLocked("our second output's resize faulted", true);
        FailTwoImages("SetOutputSize on our second output faulted (resize)");
        return;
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
    // ROW TRIM: published with the frustum (RowTrim: the HUD shift, the NVG lens circles, hudeye's eye-sized checks); the
    // half-extents kept for the no-head stamp; a line and the dashboard note when it changes.
    g_rowTrimFrac.store(trimApplied ? static_cast<float>(trimK) / outH : 0.0f, std::memory_order_relaxed);
    // COLUMN TRIM (2026-12-20): published with the frustum too (ViewRect: sun tiles, VRS, the HUD, the lens circles, frame
    // synthesis); the half-extents kept for the no-head stamp as the row trim's are.
    const bool colAny = !aer && (colApplied[0] || colApplied[1]);
    g_colTrimOn.store(colAny, std::memory_order_relaxed);
    if (trimApplied || colAny)
    {
        g_trimHalfH = halfH;
        g_trimHalfV = halfV;
    }
    {
        // why: 0 trimmed, 1 the setting off, 2 alternating eye, 3 no headset tangents, 4 nothing to trim, 5 exact horizontal
        // (2026-12-20, merged to master: 2 is frame-sequential's one eye a frame, 7 its both eyes per frame)
        const int why = colAny ? 0 : aer ? 2 : fseq ? 7 : settings::kTrimColumns <= 0 ? 1 : noTangents ? 3 : settings::ProjectionMode() >= 2 ? 5 : colTaaBlocked ? 6 : 4;
        static int loggedWhy = -1, loggedC[2][2] = {{-1, -1}, {-1, -1}}, colLines = 0;
        static float loggedW = -1.0f;
        if (why != loggedWhy || (why == 0 && (memcmp(loggedC, colTrim, sizeof(loggedC)) != 0 || outW != loggedW)))
        {
            loggedWhy = why;
            memcpy(loggedC, colTrim, sizeof(loggedC));
            loggedW = outW;
            if (why == 0)
            {
                const int hw = static_cast<int>(std::lround(halfWpx));
                const int kept0 = hw - colTrim[0][0] - colTrim[0][1], kept1 = hw - colTrim[1][0] - colTrim[1][1];
                if (colLines++ < 60)
                    BPVR_LOG("column trim (%s): left view renders columns %d..%d of its half (%d of %d), right view %d..%d (%d of %d): %.1f%% fewer pixels "
                             "across both; frusta left %.4f..%.4f, right %.4f..%.4f (eyes %.4f..%.4f / %.4f..%.4f), pixel width left %d, right %d",
                             settings::kTrimColumns >= 2 ? "both eyes" : "right eye", colTrim[0][0], hw - colTrim[0][1], kept0, hw, colTrim[1][0],
                             hw - colTrim[1][1], kept1, hw, 100.0f * static_cast<float>(2 * hw - kept0 - kept1) / static_cast<float>(2 * hw),
                             viewFr[0][0], viewFr[0][1], viewFr[1][0], viewFr[1][1], eyes[0].tanLeft, eyes[0].tanRight, eyes[1].tanLeft,
                             eyes[1].tanRight, kept0, kept1);
                if (colTrim[0][0] || colTrim[0][1])
                    snprintf(settings::gTrimColumnsNote, sizeof(settings::gTrimColumnsNote), "left %d-%d, right %d-%d of %d: %.0f%% fewer", colTrim[0][0],
                             hw - colTrim[0][1], colTrim[1][0], hw - colTrim[1][1], hw, 100.0f * static_cast<float>(2 * hw - kept0 - kept1) / static_cast<float>(2 * hw));
                else
                    snprintf(settings::gTrimColumnsNote, sizeof(settings::gTrimColumnsNote), "right eye: columns %d-%d of %d (%.0f%% fewer)", colTrim[1][0],
                             hw - colTrim[1][1], hw, 100.0f * static_cast<float>(hw - kept1) / static_cast<float>(hw));
            }
            else
            {
                static const char* const kWhy[8] = {"", "off", "AER: not used", "no headset tangents", "nothing to trim", "projection mode 2: not used",
                                                    "needs 'TAA history per eye' on (views of different widths)", "AER / Stereo: not used"};
                if (colLines++ < 60)
                    BPVR_LOG("column trim: off (%s)", kWhy[why]);
                snprintf(settings::gTrimColumnsNote, sizeof(settings::gTrimColumnsNote), "%s", kWhy[why]);
            }
        }
    }
    {
        // why: 0 trimmed, 1 the setting off, 2 alternating eye, 3 no headset tangents, 4 under 8 rows to trim
        // (5: FRAME-SEQUENTIAL, BOTH EYES PER FRAME, 2026-12-20 -- exact frusta, each eye a whole output)
        const int why = trimApplied ? 0 : aer ? 2 : fseq ? 5 : !settings::kTrimRows ? 1 : noTangents ? 3 : 4;
        static int loggedWhy = -1, loggedK = -1, trimLines = 0;
        static float loggedH = -1.0f;
        if (why != loggedWhy || (why == 0 && (trimK != loggedK || outH != loggedH)))
        {
            loggedWhy = why;
            loggedK = trimK;
            loggedH = outH;
            if (why == 0)
            {
                const float kept = outH - static_cast<float>(trimK);
                if (trimLines++ < 60)
                    BPVR_LOG("row trim: each eye renders rows %d..%.0f of its half (%.0f of %.0f, %.1f%% fewer), top tangent %.4f (eye %.4f), "
                             "pixel aspect %.4f",
                             trimK, outH, kept, outH, 100.0f * static_cast<float>(trimK) / outH, vtTrim, trimUp, trimAspect);
                snprintf(settings::gTrimRowsNote, sizeof(settings::gTrimRowsNote), "rows %d-%.0f of %.0f: %.0f%% fewer", trimK, outH, outH,
                         100.0f * static_cast<float>(trimK) / outH);
            }
            else
            {
                static const char* const kWhy[6] = {"", "off", "AER: not used", "no headset tangents", "nothing to trim",
                                                    "AER / Stereo: not used"}; // (2026-12-23: method names)
                if (trimLines++ < 60)
                    BPVR_LOG("row trim: off (%s)", kWhy[why]);
                snprintf(settings::gTrimRowsNote, sizeof(settings::gTrimRowsNote), "%s", kWhy[why]);
            }
        }
    }
    // AO (SSBC) EYE'S FRUSTUM (2026-12-18; nvg.cpp, culltrace.cpp; settings::kSsbcFix): the frusta this frame renders, so the AO
    // shader's patched copies are made here on the game thread, not on a render thread at its bind. Two views: the views' one
    // frustum (centred horizontally, the same trimmed vertical in both); AER: both eyes' exact frusta, built from the eye
    // tangents as the job loop does -- the views alternate, so the next frame's eye has its copy too. Cheap once they exist.
    {
        const bool exactH = !aimCentred && (fseq || settings::ProjectionMode() >= 2), exactV = !aimCentred && (fseq || settings::ProjectionMode() >= 1);
        const float vtCentred = trimApplied ? vtTrim : halfV;
        float frusta[2][4] = {
            {exactH ? eyes[0].tanLeft : -halfH, exactH ? eyes[0].tanRight : halfH, exactV ? eyes[0].tanTop : -halfV,
             exactV ? eyes[0].tanBottom : vtCentred},
            {exactH ? eyes[1].tanLeft : -halfH, exactH ? eyes[1].tanRight : halfH, exactV ? eyes[1].tanTop : -halfV,
             exactV ? eyes[1].tanBottom : vtCentred}};
        // (2026-12-20, COLUMN TRIM) Two views: each view's own frustum as the job loop gave it (a column-trimmed view's hl / hr);
        // untrimmed these are the same floats as above.
        // (2026-12-20, frame-sequential merged to master: not in frame-sequential both eyes -- viewFr is two views' only, written in
        // the rectangle block it skips; its exact frusta above are the views')
        if (!aer && !fseq)
            memcpy(frusta, viewFr, sizeof(frusta));
        // (2026-12-18, the AO review) Two views: the bind can't tell the views' passes apart, so it uses a copy only while both
        // views render the same frustum (SsbcShader). With exact eyes that differ (projection mode 2, or mode 1 on a headset
        // whose eyes differ vertically) no copy would ever be bound -- none is made then (no compile on the game thread, no
        // cache slot taken).
        // (2026-12-20, COLUMN TRIM) Now it can: culltrace.cpp swaps the copy in at the Dispatch, by the view whose pass constants
        // the bound cb_g_Pass holds (aerconst::PassView) -- so two views whose frusta differ get a copy each.
        const int ssbcCount = aer ? 2 : memcmp(frusta[0], frusta[1], sizeof(frusta[0])) == 0 ? 1 : 2;
        nvg::PrepareSsbc(frusta, ssbcCount);
        vkao::Prepare(frusta, ssbcCount); // (2026-12-30: the same for the Vulkan host's SPIR-V twins -- vkao.h; nothing in GRB.exe)
    }
    g_viewFrustumAer.store(aer, std::memory_order_relaxed);
    g_viewFrustumFull.store(fseq, std::memory_order_relaxed); // (FRAME-SEQUENTIAL: FullFrameEye)
    g_viewFrustumAt.store(GetTickCount64(), std::memory_order_relaxed);
    // ALTERNATING EYE: the second view is skipped, the main view always renders; both cleared when it's off (and at
    // teardown). (FRAME-SEQUENTIAL, 2026-12-19: no skip byte written -- there is no second view, the main view's is the game's.)
    if (fseq)
    {
        // FRAME-SEQUENTIAL: FLAT AT WINDOW SIZE's mode 4 / rectangle, if Present applied them across the set-up (an enlarged
        // session; FlatViewRect runs outside g_stateMutex), taken back again.
        if (g_flatApplied.load())
            FlatRelease(g_main, g_scene);
    }
    // (2026-12-20, merged to master: two-view AER's skip of the second view removed with it -- aer is frame-sequential only, above;
    // the clean-up below stays for a skip left over from an older build's set-up)
    else if (g_aerSkipping)
    {
        Write<unsigned char>(g_main + kViewSkip, 0);
        Write<unsigned char>(g_view2 + kViewSkip, 0);
        g_aerSkipping = false;
    }
    taa::SetAlternating(aer ? g_main : 0, aerEye); // TAA history per EYE when one view serves both
    g_aerFrameEye.store(aer ? aerEye : -1, std::memory_order_relaxed); // (AER FRAME EYE: hudeye.cpp's AER eye check)
    g_aerFrameEyeAt.store(GetTickCount64(), std::memory_order_relaxed);
    // TAA JITTER: "Anti-aliasing" off takes the jitter out too (view +0x97 in both views; the main view's own flag
    // comes back when AA is on again or stereo stops); on, the second view follows the main view's flag. (The jitter
    // workaround kTaaJitter -- off in one or both eyes -- was superseded by the per-eye TAA history and removed
    // 2026-11-26, as was the per-view TAA constants search that went with it.)
    // (FRAME-SEQUENTIAL, 2026-12-19: the main view's part only -- no second view to read or write)
    // (BOTH EYES PER FRAME, 2026-12-20: the right eye's view in O2 is ours -- mirrored as two views' / two images')
    const uintptr_t view2 = fseq && !both ? 0 : g_view2;
    {
        unsigned char jl = 0, jr = 0;
        Read(g_main + 0x97, &jl);
        if (view2)
            Read(view2 + 0x97, &jr);
        if (settings::kAntiAliasing)
        {
            if (g_jitterForced)
            {
                Write<unsigned char>(g_main + 0x97, g_savedMainJitter);
                g_jitterForced = false;
                jl = g_savedMainJitter;
            }
            if (view2 && jr != jl)
                Write<unsigned char>(view2 + 0x97, jl); // the right view is ours: the left view's flag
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
            if (view2 && jr != 0)
                Write<unsigned char>(view2 + 0x97, 0);
        }
    }
    // TAA JITTER: the log; "AER: jitter pattern" written for the projection (taa.cpp); (2026-12-18) "TAA jitter (two views)" for
    // both views -- after the mirroring above, so the mirror can't undo it.
    taa::BeforeUpdateMatrices(g_main, view2, aer, aerEye);
    // (FRAME-SEQUENTIAL: UpdateMatrices on the main view alone, once -- the one per-frame game call; BOTH EYES PER FRAME: on both
    // views, as two views / two images)
    if (!(fseq && !both ? GuardedUpdateMatrices1(g_main) : GuardedUpdateMatrices(g_main, g_view2)))
    {
        BPVR_ERROR("stereo: UpdateMatrices faulted: stereo off for this session");
        g_disabled = true;
        TeardownLocked("fault");
        return;
    }
    if (aer)
    {
        taa::NoteAerFrame(g_main, aerEye); // this eye's frame, for its TAA run (taa.cpp ALTERNATING EYE)
        // AER PRESENT CHECK (above g_aerSetups, 2026-12-30): this update's position as the scene renderer will copy it
        double p[3];
        if (ReadBytes(g_main + 0xE0, p, sizeof(p)))
        {
            std::lock_guard<std::mutex> lock(g_stampMutex); // (g_stateMutex -> g_stampMutex, as RecordLayout)
            AerSetupEntry& s = g_aerSetups[(g_layoutSeq + 1) % 8];
            s.seq = g_layoutSeq + 1; // (this frame update, as PushStamp's)
            s.eye = aerEye;
            for (int i = 0; i < 3; ++i)
                s.pos[i] = static_cast<float>(p[i]);
        }
    }
    aerconst::NoteViews(g_main, view2, aer, aerEye); // the views' positions: the main view's pass constants recognised by them (aerconst.cpp)
    // RIGHT-EYE BLACKOUTS (2026-11-25, live: now and then, more while moving; nothing in the log). The engine's render
    // loop skips a view with a zero pixel size (+0xCC / +0xD0) or +0x92 set (GRB.exe+71CE30): counted per eye, logged
    // every 10 s when it happened.
    {
        static long long skipped[2] = {0, 0}, frames = 0;
        static unsigned long long nextSkipLog = 0;
        const uintptr_t views[2] = {g_main, g_view2};
        for (int e = 0; e < (fseq && !both ? 1 : 2); ++e) // (FRAME-SEQUENTIAL: the main view only; both eyes: both)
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
    taa::OnStereoFrame(g_main, view2); // TAA history per eye: find / hook the TAA object, log
    if (g_setupTwoImages)
    {
        // TWO IMAGES (above; spec 2.5): O2's own TAA object hooked (taa.cpp; every frame -- cheap once hooked, and a rebuilt one is
        // taken again), its post-FX AA mode / fixed scale kept at the main output's, its final image found for the compose, the 10 s
        // line. Data reads / writes only.
        g_o2TaaState = taa::HookOutputTaa(g_o2) ? 1 : 2;
        MirrorPostFx(g_output);
        FindSecondImage();
        O2Log10s();
    }
    stamp.valid = true;
    stamp.stereo = true;
    memcpy(stamp.head, stampHead, sizeof(stamp.head)); // alternating eye: the pair's head pose
    stamp.rightHeight = 1.0f; // each eye fills its half (the 2-row-shorter right eye was removed)
    stamp.eye = aer ? aerEye : -1;
    stamp.pairId = aerPair;
    stamp.fsTime = fsNow; // FRAME SYNTHESIS (fs.h)
    stamp.fsHeadSeq = fsHeadSeq;
    {
        const vehicle::Phase ph = vehicle::CurrentPhase();
        stamp.fsFlags = (fsScene ? vr::kFsFlagScene : 0u) | (recentredNow ? vr::kFsFlagRecenter : 0u) |
                        (ph == vehicle::Phase::Seated ? vr::kFsFlagVehicle : 0u) | (fsTeleport ? vr::kFsFlagTeleport : 0u) |
                        (ph == vehicle::Phase::Boarding || ph == vehicle::Phase::Leaving ? vr::kFsFlagVehicleTransition : 0u) |
                        (settings::FirstPersonFeatures() ? 0u : vr::kFsFlagThirdPerson); // (2026-12-19 review: fs holds every moving pixel)
    }
    stamp.fsTrimTop = trimApplied && outH > 0.0f ? static_cast<float>(trimK) / outH : 0.0f;
    // (2026-12-20, COLUMN TRIM) the columns each eye's view renders, as fractions of its half (fs.cpp: the rendered rectangle)
    for (int e = 0; e < 2 && !aer; ++e)
        if (colApplied[e] && halfWpx > 0.0f)
        {
            stamp.fsTrimCols[e][0] = static_cast<float>(colTrim[e][0]) / halfWpx;
            stamp.fsTrimCols[e][1] = 1.0f - static_cast<float>(colTrim[e][1]) / halfWpx;
        }
    stamp.sourceHalf = aer ? 0 : -1; // alternating: the fresh eye is always in the main view's (left) half
    // FRAME-SEQUENTIAL (2026-12-19): the eye is the whole back buffer -- no half (PublishEyes copies it into the eye's own texture;
    // SMAA, sharpening, the optic's window and hudeye take the full frame)
    stamp.fullFrame = fseq;
    if (fseq)
        stamp.sourceHalf = -1;
    // FRAME-SEQUENTIAL, BOTH EYES PER FRAME (2026-12-20): the back buffer = the left eye whole, O2's image = the right eye whole, both
    // of this frame (hooks.cpp / vr::BeginBothEyes / PublishEyes); eye stays -1 (both eyes' cameras in the stamp, as two views)
    stamp.bothEyes = both;
    // Per axis: a centred axis is cropped by the worker, an exact one is submitted whole.
    // (DRONE AIM AT THE VIEW CENTRE, 2026-12-23: centred on both axes -> cropped, AER's pair textures too)
    stamp.tanHalfH = !aimCentred && (fseq || settings::ProjectionMode() >= 2) ? 0.0f : halfH;
    stamp.tanHalfV = !aimCentred && (fseq || settings::ProjectionMode() >= 1) ? 0.0f : halfV;
    game::ScopeForStamp(&stamp.scope); // SCOPE VIEW: the optic for this frame
    // SCOPE RENDER IN THE TOP BAND (Vulkan host): the rows above the highest eye's crop -- v0 = (1 - up / halfV) / 2 of the output's
    // height, the worker's own crop (vr_runtime.cpp SubmitHeld) -- less 4 guard rows (the compositor's bilinear tap at the crop's edge).
    // 0 when the vertical axis is submitted whole (tanHalfV 0) or the rows are trimmed off already.
    g_bandRows = 0;
    g_bandX = g_bandY = 0;
    g_bandOutW = size[0];
    g_bandOutH = outH;
    if (stamp.tanHalfV > 0.0f && trimK == 0)
    {
        float v0 = 1.0f;
        for (const vr::EyeInfo& ei : eyes)
            v0 = std::fmin(v0, (1.0f - ei.tanBottom / stamp.tanHalfV) * 0.5f); // (SteamVR's raw "bottom" is the UPWARD tangent)
        const int rows = static_cast<int>(std::floor(outH * v0)) - 4;
        g_bandRows = rows > 0 ? std::min(rows, static_cast<int>(size[0] * 0.5f)) : 0;
    }
    else if (stamp.tanHalfV == 0.0f && stamp.tanHalfH == 0.0f && size[0] >= 64.0f && outH >= 64.0f)
    {
        // LENS-HIDDEN CORNER (2026-12-30; user: "Use a corner the headset lens masks out"): the frame is the eye's exact frustum, submitted
        // whole -- no unshown rows. The largest square at a corner of the frame that SteamVR's hidden-area mesh covers in BOTH eyes
        // (vr::HiddenBothCells), less a 4-pixel guard on its two inner edges; recomputed when the mesh or the frame's size changes.
        static std::vector<unsigned char> cells;
        static int version = -1, forW = 0, forH = 0, best = 0, bestX = 0, bestY = 0;
        const int w = static_cast<int>(size[0]), h = static_cast<int>(outH);
        const int before = version;
        if (vr::HiddenBothCells(&cells, &version) && (version != before || w != forW || h != forH))
        {
            forW = w;
            forH = h;
            const int G = vr::kHiddenGrid;
            auto hiddenRect = [&](int x0, int y0, int s) {
                const int cx0 = x0 * G / w, cx1 = std::min(G - 1, (x0 + s - 1) * G / w);
                const int cy0 = y0 * G / h, cy1 = std::min(G - 1, (y0 + s - 1) * G / h);
                for (int cy = cy0; cy <= cy1; ++cy)
                    for (int cx = cx0; cx <= cx1; ++cx)
                        if (!cells[static_cast<size_t>(cy) * G + cx])
                            return false;
                return true;
            };
            int side[4] = {};
            const char* names[4] = {"top-left", "top-right", "bottom-left", "bottom-right"};
            best = 0;
            for (int c = 0; c < 4; ++c)
            {
                const bool right = (c & 1) != 0, bottom = (c & 2) != 0;
                int s = 0;
                for (int t = 8; t <= std::min(w, h) / 2; t += 8)
                {
                    if (!hiddenRect(right ? w - t : 0, bottom ? h - t : 0, t))
                        break;
                    s = t;
                }
                side[c] = s > 4 ? s - 4 : 0;
                if (side[c] > best)
                {
                    best = side[c];
                    bestX = right ? w - side[c] : 0;
                    bestY = bottom ? h - side[c] : 0;
                }
            }
            BPVR_LOG("scope render (Vulkan, lens-hidden corner): frame %dx%d -- the largest square hidden in both eyes at each corner: top-left %d, "
                     "top-right %d, bottom-left %d, bottom-right %d px; %s",
                     w, h, side[0], side[1], side[2], side[3], best >= 64 ? names[bestX ? (bestY ? 3 : 1) : (bestY ? 2 : 0)] : "none of 64 px or more");
        }
        (void)best;
        (void)bestX;
        (void)bestY;
        // (2026-12-30, live: the Quest 3's runtime reports no hidden-area mesh -- 0 triangles either eye. The square is the user's: the
        // corner and its side as a percentage of the frame's height, found with the test square -- settings.h kVkScopeCorner.)
        const int side = std::min(std::min(w, h) / 2, static_cast<int>(std::lround(h * settings::kVkScopeCornerPct / 100.0f)) & ~1);
        const int c = settings::kVkScopeCorner & 3;
        if (side >= 16)
        {
            g_bandRows = side;
            g_bandX = (c & 1) ? w - side : 0;
            g_bandY = (c & 2) ? h - side : 0;
        }
    }
    // (the corner test square: painted into the frame at the game's present, vkhost.cpp, while the setting is on and stereo runs)
    vkscope::SetCornerTest(settings::kVkScopeCornerTest && g_bandRows >= 16 ? g_bandRows : 0, g_bandX, g_bandY);
    ScopeRenderFrameLocked(stamp);     // SCOPE RENDER (2026-12-24): our scope view for this frame, and the stamp's sr* fields
    PushStamp(stamp);
    // FRAME-SEQUENTIAL (2026-12-19; user: "There should be no element of the split screen code from the engine tainting the
    // pipeline"): every 10 s what the engine has of the main view -- its modes (4 = split screen: never ours here), rectangle, pixel
    // rectangle, the output's view count -- and the eyes rendered. Pure reads; Event for 600 lines a session, then Detail.
    if (fseq)
    {
        static int frames = 0, eyesN[2] = {0, 0}, pairsStarted = 0, lines = 0;
        static bool seen4 = false;
        static float leftFov = 0.0f, leftAspect = 0.0f, leftOff[2] = {};
        static unsigned long long next10 = 0;
        ++frames;
        ++eyesN[aerEye & 1];
        if (aerEye == 0)
        {
            ++pairsStarted;
            Read(g_main + kViewVFov, &leftFov);
            Read(g_main + kViewAspectScale, &leftAspect);
            ReadBytes(g_main + kViewOffCenter, leftOff, sizeof(leftOff));
        }
        int vm = -1, sm = -1;
        Read(g_main + kViewMode, &vm);
        Read(g_scene + 0x1B4, &sm);
        if (vm == 4 || sm == 4)
            seen4 = true;
        const unsigned long long now10 = GetTickCount64();
        if (next10 == 0)
            next10 = now10 + 10000;
        else if (now10 >= next10)
        {
            const double secs = 10.0 + static_cast<double>(now10 - next10) / 1000.0;
            next10 = now10 + 10000;
            float rect[4] = {}, px[2] = {};
            unsigned short nViews = 0;
            ReadBytes(g_main + kViewRect, rect, sizeof(rect));
            ReadBytes(g_main + 0xCC, px, sizeof(px));
            Read(g_output + kOutputCount, &nViews);
            if (both)
            {
                // FRAME-SEQUENTIAL, BOTH EYES PER FRAME (2026-12-20): every frame update both eyes; the main output's view / modes /
                // rectangle (never ours) and O2's view, read back. Pure reads.
                unsigned short o2Views = 0;
                float o2Size[2] = {}, px2[2] = {}, rightFov = 0.0f, rightAspect = 0.0f, rightOff[2] = {};
                Read(g_o2 + kOutputCount, &o2Views);
                ReadBytes(g_o2 + kOutputSize, o2Size, sizeof(o2Size));
                ReadBytes(g_view2 + 0xCC, px2, sizeof(px2));
                Read(g_view2 + kViewVFov, &rightFov);
                Read(g_view2 + kViewAspectScale, &rightAspect);
                ReadBytes(g_view2 + kViewOffCenter, rightOff, sizeof(rightOff));
                Read(g_main + kViewVFov, &leftFov);
                Read(g_main + kViewAspectScale, &leftAspect);
                ReadBytes(g_main + kViewOffCenter, leftOff, sizeof(leftOff));
                BPVR_LOG_AT(lines++ < 600 ? LogLevel::Event : LogLevel::Detail,
                            "frame-sequential, both eyes per frame (10 s, game): %d frame updates = %.1f fps, BOTH eyes each; main view mode %d, "
                            "scene mode %d (4 = split screen: %s), rect %.3f %.3f %.3f %.3f, pixel rect %.0fx%.0f, main output %u view(s); O2 %p "
                            "%u view(s), %.0fx%.0f, right view pixel rect %.0fx%.0f; left eye vFOV %.1f deg, aspect scale %.4f, off-centre %+.4f "
                            "%+.4f; right eye vFOV %.1f deg, aspect scale %.4f, off-centre %+.4f %+.4f",
                            frames, frames / secs, vm, sm, seen4 ? "SEEN -- not ours" : "never seen", rect[0], rect[1], rect[2], rect[3], px[0],
                            px[1], nViews, reinterpret_cast<void*>(g_o2), o2Views, o2Size[0], o2Size[1], px2[0], px2[1], leftFov * 57.2958f,
                            leftAspect, leftOff[0], leftOff[1], rightFov * 57.2958f, rightAspect, rightOff[0], rightOff[1]);
                frames = eyesN[0] = eyesN[1] = pairsStarted = 0;
                seen4 = false;
            }
            else
            BPVR_LOG_AT(lines++ < 600 ? LogLevel::Event : LogLevel::Detail,
                        "frame-sequential (10 s, game): %d frame updates = %.1f eyes/s (left %d, right %d), %d pairs started; main view mode %d, "
                        "scene mode %d (4 = split screen: %s), rect %.3f %.3f %.3f %.3f, pixel rect %.0fx%.0f, main output %u view(s); left eye: "
                        "vFOV %.1f deg, aspect scale %.4f, off-centre %+.4f %+.4f",
                        frames, frames / secs, eyesN[0], eyesN[1], pairsStarted, vm, sm, seen4 ? "SEEN -- not ours" : "never seen", rect[0], rect[1],
                        rect[2], rect[3], px[0], px[1], nViews, leftFov * 57.2958f, leftAspect, leftOff[0], leftOff[1]);
            frames = eyesN[0] = eyesN[1] = pairsStarted = 0;
            seen4 = false;
        }
    }

    static unsigned long long nextLog = 0;
    unsigned long long now = GetTickCount64();
    if (now >= nextLog)
    {
        nextLog = now + 5000;
        // (ROW TRIM: the main view's own pixel aspect -- its rectangle's when trimmed -- and the rows trimmed)
        // (2026-12-20, COLUMN TRIM: and the columns each view leaves out of its half, left | right side)
        BPVR_DETAIL("eyes: left vFOV %.1f deg, half aspect %.3f, game yaw %.1f, head yaw %.1f pitch %.1f, row trim %d of %.0f rows, column trim left %d|%d "
                    "right %d|%d of %.0f",
                    vfovLog * 57.2958f, aspectLog, YawOf(cam.forward) * 57.2958f, YawOf(forward) * 57.2958f,
                    std::asin(std::fmax(-1.0f, std::fmin(1.0f, forward.z))) * 57.2958f, trimApplied ? trimK : 0, outH, colApplied[0] ? colTrim[0][0] : 0,
                    colApplied[0] ? colTrim[0][1] : 0, colApplied[1] ? colTrim[1][0] : 0, colApplied[1] ? colTrim[1][1] : 0, halfWpx);
    }
}

// The per-frame work, game thread (or Present in the fallback).
// OTHER OUTPUTS (2026-11-24, the pause-menu crash): Start opens the Loadout tab, which renders the character in 3D;
// a render-feature pass then read an empty per-feature resource (GRB.exe+2597C2, through the scene renderer's +0x41E8)
// with our second view in place. While any other engine output renders -- an off-screen one (a preview) or a second
// window output -- stereo steps down to the flat headset screen. Output manager [GRB.exe+59B8318]: window outputs
// array at +0x61 (count u16 +0x6B), off-screen at +0x6D (count u16 +0x77).
// TWO IMAGES (2026-12-19; spec twoout/spec.md 2.2 b): our own second output O2 is no "other" output -- it stays in the manager's
// off-screen array while parked too -- so it is left out by pointer (the array at +0x6D, the first 16 entries looked at). With no
// O2 (two views) this is the old test; the line now says how many off-screen outputs are ours.
bool OtherOutputsRendering()
{
    uintptr_t mgr = 0, arr = 0;
    unsigned short windows = 0, offscreen = 0;
    if (!Read(HostAddr(0x59B8318), &mgr) || !mgr || !Read(mgr + 0x6B, &windows) || !Read(mgr + 0x77, &offscreen))
        return false;
    unsigned ours = 0;
    // (SCOPE RENDER, 2026-12-24: our scope output O3 is ours too -- else making it would read as "another output" and step stereo down)
    if ((g_o2 || g_o3) && offscreen && Read(mgr + 0x6D, &arr) && arr)
        for (unsigned i = 0; i < offscreen && i < 16; ++i)
        {
            uintptr_t o = 0;
            if (Read(arr + 8 * i, &o) && o && (o == g_o2 || o == g_o3))
                ++ours;
        }
    // (SCOPE RENDER IN THE VULKAN HOST, vkscope.h: there O3 is a window output -- ours, not a second game window)
    const unsigned oursWindows = g_o3 && O3Windowed() && InWindowList(g_o3) ? 1u : 0u;
    if (oursWindows && windows > 0)
        --windows;
    ours += oursWindows;
    const unsigned others = offscreen - (ours - oursWindows);
    static int lastWindows = -1, lastOffscreen = -1, lastOurs = -1;
    if (windows != lastWindows || offscreen != lastOffscreen || static_cast<int>(ours) != lastOurs)
    {
        BPVR_LOG("engine outputs: %u window, %u off-screen (%u of them ours)", windows, offscreen, ours);
        lastWindows = windows;
        lastOffscreen = offscreen;
        lastOurs = static_cast<int>(ours);
    }
    return others > 0 || windows > 1;
}

bool GuardedSceneRendererFirstInit(uintptr_t view)
{
    uintptr_t sceneRenderer = 0;
    if (!Read(view + 0xA40, &sceneRenderer) || !sceneRenderer)
        return false;
    __try
    {
        // GRB.exe+4CB1F0(sceneRenderer, 1): what the main output's creation does once for its view (GRB.exe+371CC60; 2026-12-24 correction,
        // the scope-render research's decompile: the comment said +351CC60).
        reinterpret_cast<void (*)(uintptr_t, unsigned char)>(HostAddr(0x4CB1F0))(sceneRenderer, 1);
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
    // (2026-12-23, RESOLUTION FROM STEAMVR'S REQUEST: whenever the buffer isn't the window's size, either way and per axis -- before,
    // only with a render scale over 1. Frame-sequential stays as it was: not here (its sessions latched 1.0; the engine follows the
    // window-size call there).)
    // (VULKAN HOST, feature/vulkan 2026-12-30; render_size.md 1.6 / 3.2 step 7: never there -- the Vulkan engine sizes its window output
    // from the surface caps, which vkhost.cpp reports at the latched buffer size, with the engine's window-size check told the same size
    // (hooks.cpp); a SetRect here could only fight that, and a mismatch makes the engine re-query the caps and recreate its swapchain.)
    if (!settings::BufResized() || settings::FrameSeqWanted() || !w || !h || settings::VulkanHost())
        return;
    uintptr_t output = 0;
    float size[2] = {};
    if (!Read(HostAddr(kMainOutput), &output) || !output || !ReadBytes(output + kOutputSize, size, sizeof(size)))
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
    if (c->Rip != HostAddr(0x2597C2) || c->Rcx >= 0x10000 || info->ExceptionRecord->NumberParameters < 2 ||
        info->ExceptionRecord->ExceptionInformation[0] != 0)
        return EXCEPTION_CONTINUE_SEARCH;
    uintptr_t ret = 0;
    if (!ReadBytes(c->Rsp, &ret, sizeof(ret)) || ret != HostAddr(0x6E84CB))
        return EXCEPTION_CONTINUE_SEARCH;
    c->Rcx = reinterpret_cast<uintptr_t>(&g_projPlaceholder);
    g_projPath.store(IsVulkanHost() ? c->Rbp : c->R14);
    g_projFaults.fetch_add(1);
    return EXCEPTION_CONTINUE_EXECUTION;
}

void ProjectorFixInstall()
{
    static bool done = false;
    if (done)
        return;
    done = true;
    // VULKAN HOST (feature/vulkan 2026-12-30; module_gating.md 2.4, settings.h VulkanHost): not installed there. The crash was a
    // two-view one, seen only in the DX11 renderer; the Vulkan build's projected-light code is another body (an entry thunk + body,
    // address_translation.md 7.6) whose null-atlas case was never seen, and this handler rewrites a register and re-runs an
    // instruction -- not armed blind (the Vulkan build is run in AER). kProjectorCrashFix itself is kept (its row is hidden there).
    if (settings::VulkanHost())
    {
        BPVR_LOG("headlight null skip: not installed in the Vulkan build (a two-view DX11 crash fix)");
        return;
    }
    AddVectoredExceptionHandler(1, ProjectorFaultHandler); // (first in line: before the crash logger)
    BPVR_LOG("headlight null skip: exception handler on (GRB.exe+0x2597C2 from GRB.exe+0x6E84CB with a null atlas)");
}

// ALTERNATING EYE SWITCHED (TeardownLocked): the teardown left the main view at the eye's size for a set-up at the next
// frame update. If that update didn't set stereo up (a menu, a death page, no player camera arrived just then), the flat
// restore the teardown skipped is done now, in time for that update's own frame. (2026-12-14, the review.) Under
// g_stateMutex, at the end of each frame update.
void FinishResetup()
{
    if (g_resetupPending <= 0)
        return;
    if (g_setup)
    {
        g_resetupPending = 0;
        g_resetupFromFseq = false; // (FRAME-SEQUENTIAL)
        return;
    }
    if (--g_resetupPending > 0)
        return;
    uintptr_t output = 0, camSys = 0, main = 0;
    Read(HostAddr(kMainOutput), &output);
    if (Read(HostAddr(kCamSys), &camSys) && camSys)
        Read(camSys + 0x68, &main);
    const bool fromFseq = g_resetupFromFseq;
    g_resetupFromFseq = false;
    if (output == g_output && main == g_main && g_main)
    {
        // (FRAME-SEQUENTIAL, 2026-12-19 review: a re-setup that started from frame-sequential left the game's own rect and modes --
        // that set-up wrote none -- so none are written here either.)
        if (!fromFseq)
        {
            SetRect(g_main, 0.0f, 1.0f);
            Write(g_main + kViewMode, g_savedMainMode);
            Write(g_scene + 0x1B4, g_savedSceneMode);
        }
        FlatViewRect(true);
        GuardedUpdateMatrices(g_main, g_main);
    }
    BPVR_LOG("stereo: not set up again after the alternating-eye switch: the main view is flat again");
}

// GPU TIME PER VIEW (prof.cpp, 2026-12-19; user: "Get started on the stereo branch, I'll worry about the performance comparisons";
// spec twoout/spec.md 2.2 f / 4.3): what this frame update left the engine to render, for the profiler's command-list tags --
// method 0 flat, 1 two views in one image, 2 two images, 3 AER; the views, their scene renderers (+0xA40) and outputs. Data
// reads; under g_stateMutex (RecordLayout).
void NoteProfFrame()
{
    prof::FrameInfo f;
    // (FRAME-SEQUENTIAL, 2026-12-19: method 4 -- the main view alone, no second view or output)
    // (FRAME-SEQUENTIAL, BOTH EYES PER FRAME, 2026-12-20: method 5 -- the main view + our second view in O2, as two images' tags)
    // (2026-12-20, merged to master: 2 two images and 3 two-view AER removed -- their codes are no longer produced)
    f.method = !g_setup ? 0 : g_setupFseqBoth ? 5 : g_setupFseq ? 4 : 1;
    if (g_setup)
        f.mainView = g_main;
    else
    {
        uintptr_t camSys = 0;
        if (Read(HostAddr(kCamSys), &camSys) && camSys)
            Read(camSys + 0x68, &f.mainView);
    }
    f.secondView = f.method == 1 || f.method == 2 || f.method == 5 ? g_view2 : 0;
    Read(HostAddr(kMainOutput), &f.mainOutput);
    f.secondOutput = f.method == 2 || f.method == 5 ? g_o2 : 0;
    if (f.mainView)
        Read(f.mainView + 0xA40, &f.mainSr);
    if (f.secondView)
        Read(f.secondView + 0xA40, &f.secondSr);
    prof::NoteFrame(f);
}

// TWO IMAGES (above; spec 2.2 a): every frame update, under g_stateMutex -- our second output re-checked (vtable + the manager's
// off-screen list). Gone (a level load freed it): forgotten, made again at the next two-image set-up; if the right eye was in it,
// the view went with it and stereo is set up again next frame. True when stereo was torn down (FrameUpdate returns).
bool O2Frame()
{
    if (!g_o2)
        return false;
    if (g_o2State == O2State::Failed)
    {
        // (2026-12-19 review, engine #2) A kept O2 (two images off) re-checked too: out of the off-screen list (freed), or an output
        // with views at its address -- forgotten, so OtherOutputsRendering stops leaving that address out (the Loadout preview made
        // there later would otherwise not step stereo down). Its list membership, not its vtable: an O2 kept because its vtable
        // wasn't recognised stays ours while it is listed.
        const char* why = !InOffscreenList(g_o2) ? "no longer in the output manager's off-screen list" : NotOurIdleO2();
        if (why)
        {
            BPVR_LOG("two images: the kept O2 %p is not ours any more (%s): forgotten (two images stay off this session)", reinterpret_cast<void*>(g_o2), why);
            g_o2 = 0;
        }
        return false;
    }
    // (2026-12-19 review, engine #1) Parked: also not as we left it (NotOurIdleO2) = another output at its address, never touched.
    const bool valid = O2Valid();
    const char* notOurs = valid && g_o2State == O2State::Parked ? NotOurIdleO2() : nullptr;
    if (valid && !notOurs)
        return false;
    const bool live = g_setup && g_setupTwoImages;
    uintptr_t vt = 0;
    const bool vtOk = Read(g_o2, &vt) && vt == HostAddr(kOutputVtable);
    char why[96] = "";
    if (notOurs)
        snprintf(why, sizeof(why), "another output at its address: %s", notOurs);
    LogO2Gone(notOurs ? why : vtOk ? "no longer in the output manager's off-screen list" : "its vtable changed", live ? ", stereo set up again" : "");
    g_o2 = 0; // (before the teardown: its park finds nothing to touch)
    g_o2State = O2State::None;
    ForgetSecondImage();
    if (!live)
        return false;
    g_view2 = 0; // (it went with O2: never written or passed to the engine again)
    g_view2Primary = false;
    TeardownLocked("our second output went away", true);
    return true;
}

// FRAME LAYOUT (above): what this frame update left the engine to render. Under g_stateMutex.
void RecordLayout()
{
    FinishResetup();
    LayoutEntry l;
    l.stereo = g_setup;
    l.skip = g_layoutSkipNext;
    g_layoutSkipNext = false;
    if (!g_setup && g_flatApplied.load())
    {
        l.u = g_flatF.load();
        l.v = g_flatFV.load(); // (2026-12-23: per axis)
    }
    {
        std::lock_guard<std::mutex> lock(g_stampMutex);
        l.seq = ++g_layoutSeq;
        g_layouts[l.seq % 8] = l;
    }
    // (2026-12-30, VULKAN CORE: the census timeline's frame update line -- which update a present shows, the Vulkan render pose lag)
    vkcore::NoteFrameUpdate(l.seq, g_aerFrameEye.load(std::memory_order_relaxed), l.stereo);
    NoteProfFrame(); // (GPU TIME PER VIEW, 2026-12-19: after the stamp lock is let go)
}

void FrameUpdate()
{
    std::lock_guard<std::mutex> lock(g_stateMutex);
    struct LayoutAtEnd
    {
        ~LayoutAtEnd() { RecordLayout(); } // (every way out of this function; before the lock is let go)
    } layoutAtEnd;
    SyncOutputSize();
    HudScaleFrame(g_setup); // HUD SIZE / OFFSET (game.cpp): every UI entry resized / moved (stereo or not)
    if (O2Frame()) // TWO IMAGES (above): our second output re-checked; gone with the right eye in it, set up again next frame
        return;
    O3FrameLocked(); // SCOPE RENDER (2026-12-24): our scope output re-checked the same way (gone: forgotten, made again when needed)
    texrecycle::SetWanted(g_o3State == O3State::Live); // (DX11 TEXTURE RECYCLING, texrecycle.h: while our scope output is live)
    BandFrameLocked(); // (VULKAN HOST: our top-band view skipped unless this frame update's scope step renders it)
    // TWO IMAGES (2026-12-19 review): two-image frames without a usable right eye (vr_runtime.cpp: none for 30 frames in a row, or
    // O2's image not copy-compatible with the back buffer) -- those frames aren't shown; two images off for the session and stereo
    // set up again next frame with two views, as the resize fault does. (Taken every frame update: a late one is dropped.)
    if (const int unusable = vr::TakeSecondImageUnusable())
        if (g_setup && g_setupTwoImages)
        {
            TeardownLocked("no usable right-eye image from our second output", true);
            // (2026-12-20, merged to master: only frame-sequential both eyes sets g_setupTwoImages now -- it falls back to one eye a frame)
            FailTwoImages(unusable == 2 ? "O2's image isn't the back buffer's size / format" : "no right-eye image from O2 for 30 frames");
            return;
        }
    // FRAME-SEQUENTIAL (2026-12-19 review: no fallback when the right-eye textures are missing -- stereo stayed "on" with nothing
    // reaching SteamVR): the right-eye hand-off textures failed (vr_runtime.cpp) -- frame-sequential off until the method is changed
    // (SetupFrameSeqLocked refuses while g_fseqOff), stereo flat with an error line, never a frozen headset image.
    // (verify round, 2026-12-30, vr_runtime_review.md: code 3 = the Vulkan host's hand-off failed -- no adapter or slot device, the slot
    // imports, the AER eye image, no DXGI format; vr_runtime.cpp's Vulkan twins say which in the error line before. It used to read as 1,
    // "could not be made (restart the game to retry)". GRB.exe never stores 3: its texts as before.)
    if (const int bad = vr::TakeFrameSeqUnusable())
        if (settings::FrameSeqWanted() && !g_fseqOff)
        {
            // (re-review 2026-12-30, fix_review.md nit: code 3 also covers a failed right-eye import or AER eye image, after which flat
            // frames still go to SteamVR -- so the text doesn't claim the whole hand-off is gone)
            g_fseqOff = bad == 3   ? "not possible in the Vulkan host this session (see the error line before)"
                        : bad == 2 ? "the right-eye textures could not be opened on the SteamVR worker's device (restart the game to retry)"
                                   : "the right-eye textures could not be made (restart the game to retry)";
            BPVR_ERROR("frame-sequential off: %s -- stereo flat", g_fseqOff);
            if (g_setup && g_setupFseq)
            {
                TeardownLocked("frame-sequential: no right-eye textures");
                return;
            }
        }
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
    // HEADLIGHT LOG ON CHANGE (2026-12-15, review SL-7; 1,940 Event-level lines last session, 1,911 of them the same path,
    // flags 57 and null atlas). The fault comes every frame while a projected light is drawn, so each one pushed the
    // "few seconds after" watch on and the watch never ended: a line every 250 ms on the game thread for as long as the
    // light was in view. The path's details are now logged only when the path, its flags or its atlas change (40 such lines
    // at Event level a session, the rest at DETAIL), and a count summary every 30 s at DETAIL while the faults keep coming.
    {
        static unsigned long long lastFaults = 0, watchUntil = 0, nextLog = 0, nextSummary = 0, summaryFaults = 0;
        static uintptr_t loggedPath = 0, loggedAtlas = 0;
        static unsigned char loggedFlags = 0;
        static int changeLines = 0;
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
            if (r != loggedPath || f690 != loggedFlags || atlas != loggedAtlas)
            {
                loggedPath = r;
                loggedFlags = f690;
                loggedAtlas = atlas;
                const bool event = changeLines++ < 40;
                BPVR_LOG_AT(event ? LogLevel::Event : LogLevel::Detail,
                            "headlight null skip: %llu caught; path %p flags %02X atlas %p data %p, entry args %p %p %p (logged again when the "
                            "path, its flags or its atlas change)",
                            faults, reinterpret_cast<void*>(r), f690, reinterpret_cast<void*>(atlas), reinterpret_cast<void*>(data),
                            reinterpret_cast<void*>(a16b), reinterpret_cast<void*>(a169), reinterpret_cast<void*>(a16a));
            }
        }
        if (nowMs >= nextSummary)
        {
            if (nextSummary && faults != summaryFaults)
                BPVR_DETAIL("headlight null skip: %llu caught in the last 30 s (%llu in all; path %p flags %02X atlas %p)", faults - summaryFaults,
                            faults, reinterpret_cast<void*>(loggedPath), loggedFlags, reinterpret_cast<void*>(loggedAtlas));
            summaryFaults = faults;
            nextSummary = nowMs + 30000;
        }
    }
    // VIEWS STILL THE GAME'S (2026-12-14, review: the thermal writes below ran before the "main view / output changed" check
    // further down -- after a level load the old views can be gone): the main view while it is the camera system's, the
    // second while the output still lists it.
    bool mainOk = false, view2Ok = false;
    if (g_setup && g_main)
    {
        uintptr_t output = 0, camSys = 0, main = 0;
        Read(HostAddr(kMainOutput), &output);
        if (Read(HostAddr(kCamSys), &camSys) && camSys)
            Read(camSys + 0x68, &main);
        mainOk = output == g_output && main == g_main;
        unsigned short n2 = 0;
        uintptr_t list = 0, v2 = 0;
        // (2026-12-15, review SL-5: listed = the output's second entry, within its count -- not the count exactly 2.)
        // TWO IMAGES (2026-12-19; spec 2.2 e): with the right eye in our second output, listed = O2 live and valid and its first
        // entry ours.
        if (g_setupTwoImages)
            view2Ok = mainOk && g_view2 && g_o2State == O2State::Live && O2Valid() && Read(g_o2 + kOutputCount, &n2) && n2 >= 1 &&
                      Read(g_o2 + kOutputViews, &list) && list && Read(list, &v2) && v2 == g_view2;
        else
            view2Ok = mainOk && g_view2 && Read(g_output + kOutputCount, &n2) && n2 >= 2 && Read(g_output + kOutputViews, &list) && list &&
                      Read(list + 8, &v2) && v2 == g_view2;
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
        // (VULKAN HOST, feature/vulkan 2026-12-30; module_gating.md 2.4: masked -- the palette in the lenses is hudeye.cpp's Direct3D 11
        // draw, so clearing the game's flag there would only take thermal away)
        if (g_setup && g_main && mainOk && settings::kThermalFill && settings::kNvgLensView && settings::kNvgLensCut && !settings::VulkanHost())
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
                if (g_view2 && view2Ok)
                {
                    Write(g_view2 + 0x98, 0u);
                    Write(g_view2 + 0x9C, 0u);
                }
                if (g_o3State == O3State::Live && g_view3) // (SCOPE RENDER, 2026-12-24: our scope view too -- the palette fills the lenses)
                {
                    Write(g_view3 + 0x98, 0u);
                    Write(g_view3 + 0x9C, 0u);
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
    // THERMAL IN THE VULKAN HOST (2026-12-30; the verified research's Phase 0 1b, scratchpad overnight\research_nvg.md; module_gating.md:156
    // names the main view's +0x98 / +0x9C as thermal's engine-level stand-in). The colour fill above is masked there, so nothing read the
    // game's thermal flag: game.cpp VisionMode said "off" in thermal unless the HDRLighting_THERMAL pipeline's binds said otherwise (vknvg.cpp),
    // and the NVG grab's "on / off" planned its taps from that. Here the main view's +0x98 is READ -- never written in the Vulkan host --
    // and seen set in the last 10 frames = thermal on (settings::gThermalViewVk); GRB.exe keeps gThermalWanted's meaning (the faked fill).
    {
        static unsigned frameVk = 0, lastSetVk = 0;
        static int lines = 0;
        ++frameVk;
        bool on = false;
        if (settings::VulkanHost() && g_setup && g_main && mainOk)
        {
            uint32_t f98 = 0;
            if (ReadBytes(g_main + 0x98, &f98, 4) && f98)
                lastSetVk = frameVk;
            on = lastSetVk && frameVk - lastSetVk <= 10;
        }
        if (on != settings::gThermalViewVk && lines++ < 200)
            BPVR_LOG("thermal (Vulkan): the main view's thermal flag (+0x98, read only) %s", on ? "set -- the vision reads thermal" : "clear for 10 frames");
        settings::gThermalViewVk = on;
    }
    // THERMAL IN BOTH EYES (settings::kThermalBothEyes; live 10:04, NVG presses 7 / 10 / 13 = heat on): the main view's
    // +0x98 went 0 -> 1 and +0x9C 0 -> 0x100 while the second view's stayed 0 -- the game flags its own view only. Both
    // dwords are copied to the second view every frame (off again when the game clears them).
    if (g_setup && g_main && g_view2 && view2Ok && settings::kThermalBothEyes)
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
    // CONVERSATION UP (the blur and backdrop rules): the page, or the conversation's scene held through the page's short
    // drops (g_convSceneHeld: SCENE VIEW below, last frame) -- one write a frame, so the render threads never see it flicker.
    settings::gConversation = page == kConversationPage || g_convSceneHeld;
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
    // CONVERSATIONS IN THIRD PERSON (settings::kConversationThirdPerson, 2026-12-13; user: "enable third person for those
    // conversations ... and allow the camera director to do its thing"): the Third Person profile in force while the
    // conversation page is up; the user's own back 0.5 s after it closes (the page drops for a moment between a
    // conversation's parts).
    const bool cutsceneNow = CutsceneUpdate(g_gateActive.load()); // (CUTSCENES: once a frame; only with the player camera)
    {
        static bool convThird = false;
        static unsigned long long convOffAt = 0;
        const unsigned long long nowConv = GetTickCount64();
        // CUTSCENES (settings::kCutsceneView, 2026-12-14): while the game runs a cutscene with the player camera, mode 1 puts
        // the Third Person profile in force like a conversation does (so every first-person override is off and the game's
        // scene runs whole) and gives the eyes the game camera's whole transform (UpdateEyesLocked SCENE VIEW); mode 2 = the
        // flat screen (menuState below).
        const bool cutStereo = cutsceneNow && settings::kCutsceneView == 1;
        // DRONE / REMOTE CAMERA (settings::kRemoteCameraView, game.cpp RemoteCameraFrame; 2026-12-23, user: "find the Armoros
        // interface camera change when lb+rb is pressed as pathfinder class. It's a class special ability that moves the camera to
        // a drone in the sky"): the cutscene's handling -- the Third Person profile in force (no body IK, gun drive or mesh hide,
        // the camera steering off so the right stick is the game's: it flies the drone) and, in Stereo, the SCENE VIEW (the eyes
        // take the game camera whole, the headset's look on top per kSceneHeadLook); Flat screen = the menus' flat path (menuState).
        const bool remoteNow = !cutsceneNow && RemoteCameraOn();
        const bool remoteStereo = remoteNow && settings::kRemoteCameraView == 1;
        const bool remoteFlat = remoteNow && settings::kRemoteCameraView == 2;
        {
            static bool lastRemote = false;
            if (remoteNow != lastRemote)
            {
                BPVR_LOG("remote camera: %s (%s)", remoteNow ? (remoteStereo ? "stereo -- the eyes take the game camera, the Third Person profile for now"
                                                                              : "flat screen")
                                                             : "over -- your view comes back",
                         RemoteCameraReason());
                lastRemote = remoteNow;
            }
        }
        const bool wantThird = (settings::kConversationThirdPerson && page == kConversationPage) || cutStereo || remoteStereo || remoteFlat;
        if (wantThird)
        {
            convOffAt = 0;
            if (!convThird)
            {
                convThird = true;
                settings::SetTemporaryViewProfile(0);
            }
        }
        else if (convThird)
        {
            if (!convOffAt)
                convOffAt = nowConv + 500;
            else if (nowConv >= convOffAt)
            {
                convThird = false;
                convOffAt = 0;
                settings::SetTemporaryViewProfile(-1);
            }
        }
        // SCENE VIEW: on with the cutscene, off when the profile it put in force goes back (so the eyes don't pass through
        // the plain Third Person view for the half second between). (2026-12-14, user: "The conversation camera at head within
        // x distance isn't working") A conversation in third person is a scene too: the eyes take the dialogue camera's
        // whole transform, and the CUTSCENE HEAD VIEW keeps them on your head while that camera is close to it.
        const bool convScene = settings::kConversationThirdPerson && page == kConversationPage;
        static bool sceneView = false;
        static bool sceneIsConv = false;
        static bool sceneIsRemote = false; // (DRONE / REMOTE CAMERA)
        if (cutStereo || convScene || remoteStereo)
        {
            sceneIsRemote = remoteStereo && !cutStereo;
            sceneView = true;
            sceneIsConv = !cutStereo && !remoteStereo;
        }
        else if (!convThird) // (held through the conversation page's short drops between its parts, as the profile is)
            sceneView = false;
        if (sceneView != settings::gSceneView)
            BPVR_LOG("scene view: %s", sceneView ? (sceneIsConv     ? "the eyes take the game camera's whole transform (conversation)"
                                                    : sceneIsRemote ? "the eyes take the game camera's whole transform (drone / remote camera)"
                                                                    : "the eyes take the game camera's whole transform (cutscene)")
                                                 : "off");
        // (DRONE / REMOTE CAMERA: in force from its start until the profile it put in force goes back -- the steering's W keeper)
        if (remoteNow)
            g_remoteHeld = true;
        else if (!convThird)
            g_remoteHeld = false;
        settings::gSceneView = sceneView;
        g_sceneRemote = sceneView && sceneIsRemote; // (2026-12-24, DRONE HEAD LOOK)
        g_sceneRemoteLive = g_sceneRemote && remoteNow; // (review drone-aim[0]: not the 0.5 s hold after the drone)
        g_convSceneHeld = sceneView && sceneIsConv; // (CONVERSATION UP held as long as the conversation's scene: the page drops between its parts)
        // SCENE DOUBLE, THIRD PERSON OFF (settings::kConversationSceneDouble, 2026-12-17; game.cpp scenedouble): the conversation
        // page with "Conversations in third person" off, held 0.5 s through the page's short drops between its parts -- the
        // eyes go into the scene double's head (UpdateEyesLocked SCENE VIEW) once it is found. First-person profiles only.
        {
            static bool dblHeld = false;
            static unsigned long long dblOffAt = 0;
            if (page == kConversationPage && !settings::kConversationThirdPerson)
            {
                dblHeld = true;
                dblOffAt = 0;
            }
            else if (dblHeld)
            {
                if (!dblOffAt)
                    dblOffAt = nowConv + 500;
                else if (nowConv >= dblOffAt)
                {
                    dblHeld = false;
                    dblOffAt = 0;
                }
            }
            settings::gConvDoubleWanted =
                dblHeld && settings::kConversationSceneDouble && settings::FirstPersonFeatures() && settings::UserViewProfile() != 0;
        }
    }
    const bool menuState = BackMenuOpen() || flatPage || (cutsceneNow && settings::kCutsceneView == 2) || // (CUTSCENES: flat screen)
                           (!cutsceneNow && settings::kRemoteCameraView == 2 && RemoteCameraOn()); // (DRONE / REMOTE CAMERA: flat screen)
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
            {
                settings::PressRecenterStanding();
                // (RECENTRE AT STEREO START, 2026-12-15: the recenter part taken back at once -- the stereo start after the
                // menu delay recentres by itself with this option on (SetupLocked). Left pending, the flat screen took it in
                // the delay, re-placed itself 0.5 s before going away and handed a second recentre to the stereo view.
                // The standing height and the head bone's neutral stay pressed.)
                settings::ConsumeRecenterButton();
            }
        }
    }
    const bool menu = menuState || (menuClosedAt && GetTickCount64() - menuClosedAt < static_cast<unsigned long long>(settings::kMenuStereoDelay * 1000.0f));
    if (!vr::IsConnected())
        g_refVrLost = true; // (RECENTRE AT STEREO START: SteamVR's tracking space may differ when it is back)
    const bool want =!g_disabled && settings::kStereo && !otherOutputs && !menu && g_gateActive.load() && vr::IsConnected();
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
    // TWO IMAGES (2026-12-19; spec twoout/spec.md 2.2 c): "Stereo method" switched -- stereo torn down and set up again next frame
    // the new way, as the alternating-eye switch does (two images -> two views parks O2 in the teardown; AER always parks it:
    // WantTwoImages follows AerOn).
    // FRAME-SEQUENTIAL (2026-12-19): this block now runs BEFORE the alternating-eye one (a switch to or from frame-sequential flips
    // AerOn too, and is a method switch: the AER block then only takes the new value next frame, with stereo down), and it also sets
    // up again whenever the current set-up and the method wanted disagree about frame-sequential, by any path.
    // (2026-12-23, STEREO METHOD LATCHED AT LAUNCH, settings.h gActiveStereoMethod: no live switch any more -- the dashboard's choice
    // applies from the next launch; the row's note says so. The set-up only re-runs if it disagrees with the latched method.)
    {
        static int lastWanted = settings::kStereoMethod;
        // (VULKAN HOST, feature/vulkan 2026-12-30: as the chosen method runs in this host -- "Stereo" runs as AER in GRB_vulkan.exe,
        // settings.h StereoMethodForHost, so a kept "Stereo" asks for no restart there; GRB.exe: the value itself, as before)
        if (settings::StereoMethodForHost(settings::kStereoMethod) != settings::gActiveStereoMethod)
        {
            snprintf(settings::gStereoMethodNote, sizeof(settings::gStereoMethodNote), "restart the game to switch (running: %s)",
                     settings::kStereoMethodNames[std::clamp(settings::gActiveStereoMethod, 0, settings::kStereoMethodFrameSeqBoth)]);
            if (settings::kStereoMethod != lastWanted)
                BPVR_LOG("stereo: method %s chosen -- applies at the next launch (this session keeps %s)",
                         settings::kStereoMethodNames[std::clamp(settings::kStereoMethod, 0, settings::kStereoMethodFrameSeqBoth)],
                         settings::kStereoMethodNames[std::clamp(settings::gActiveStereoMethod, 0, settings::kStereoMethodFrameSeqBoth)]);
        }
        lastWanted = settings::kStereoMethod;
        if (g_setup && g_setupFseq != settings::FrameSeqWanted())
        {
            BPVR_LOG("stereo: the set-up doesn't match this session's method: setting stereo up again");
            TeardownLocked("stereo method mismatch", true);
            return;
        }
    }
    // (ALTERNATING EYE SWITCHED, 2026-12-10, removed 2026-12-20 with the two-view AER -- user: "I would like to remove the two view
    // AER and the two image (experimental), and merge in the sequential frame rendering to master". AER is a Stereo method now: the
    // method block above sets stereo up again when it changes; frame-sequential both eyes' fall-back to one eye a frame is decided
    // inside its own set-up, so it needs no re-setup.)
    if (g_setup && (gate.mainView != g_main || gate.mainOutput != g_output))
    {
        BPVR_LOG("stereo: the main view / output changed (level load?): setting up again");
        // TWO IMAGES (2026-12-19; spec 2.2 d): our second output parked first (checked: forgotten if gone with the level).
        if (g_setupTwoImages)
            ParkO2("the main view / output changed");
        // SCOPE RENDER (2026-12-24, review: this path goes around TeardownLocked, which parks O3 -- a live O3's view3 kept the OLD main
        // view's camera handle from its AddView). Parked here too; un-parked (EnsureO3Live: AddView again with the new main view's handle)
        // at the next aim. (2026-12-24, review: view3 was kept unless O3 was Live -- the normal case, O3 already parked by the 3 s idle
        // rule or TeardownLocked, then reused the old view after the load.) view3 is forgotten without a touch whatever O3's state, as
        // g_view2 below (a still-valid parked O3 has 0 views, so nothing of ours lists it; a new view is made at the next aim), and the
        // per-level creation counts start again (a new level: O3 / view3 are expected to be made again).
        if (g_o3State == O3State::Live)
            ParkO3("the main view / output changed");
        g_view3 = 0;
        g_view3InitDoneFor = 0;
        g_o3Creations = 0;
        g_view3Creations = 0;
        g_setupTwoImages = false;
        g_setupMethod = 0;
        g_setupFseq = false; // (FRAME-SEQUENTIAL)
        g_setupFseqBoth = false; // (FRAME-SEQUENTIAL, BOTH EYES PER FRAME)
        g_viewFrustumFull.store(false, std::memory_order_relaxed);
        g_setup = false;
        g_view2 = 0; // went away with the old output
    }
    // SECOND VIEW STILL LISTED (2026-12-15, review SL-5; the class of today's gun-owner crash). Only the main view and the
    // output were checked here, so if the engine ever dropped our view from the output (a view-list rebuild, an output
    // rebuilt at the same address after a load) while those stayed, UpdateEyesLocked kept writing its pose, FOV, skip and
    // jitter bytes and passed it to the game's UpdateMatrices -- writing into freed memory, or calling the game with it.
    // view2Ok (above: the output's second entry is still ours) is now required too: if not, the view is forgotten without
    // being touched again, and stereo is set up again at the next frame update (a new view) through the re-setup path,
    // which restores the main view's own state first. Never seen live; at most 5 times a session, then stereo stays off
    // (no endless loop of new engine views). (FRAME-SEQUENTIAL, 2026-12-19: no second view to check.)
    // (FRAME-SEQUENTIAL, BOTH EYES PER FRAME, 2026-12-20: its second view in O2 is checked as two images')
    if (g_setup && mainOk && !view2Ok && (!g_setupFseq || g_setupFseqBoth))
    {
        static int recoveries = 0;
        uintptr_t list = 0, first = 0, second = 0;
        unsigned short n = 0;
        const uintptr_t checked = g_setupTwoImages ? g_o2 : g_output; // (TWO IMAGES: the output the view was checked on)
        Read(checked + kOutputCount, &n);
        if (Read(checked + kOutputViews, &list) && list)
        {
            Read(list, &first);
            Read(list + 8, &second);
        }
        BPVR_LOG("stereo: our second view %p is no longer on %s %p (%u views: %p, %p): forgotten, setting up again",
                 reinterpret_cast<void*>(g_view2), g_setupTwoImages ? "our second output O2" : "the output", reinterpret_cast<void*>(checked), n,
                 reinterpret_cast<void*>(first), reinterpret_cast<void*>(second));
        g_view2 = 0;             // (not ours any more: never written or passed to the engine again)
        g_view2Primary = false;  // (its count in the output's +0x58 is the engine's business now)
        if (++recoveries > 5)
        {
            TeardownLocked("the second view keeps leaving the output");
            g_disabled = true;
            BPVR_ERROR("stereo: the second view left the output %d times: stereo off for this session", recoveries - 1);
            return;
        }
        TeardownLocked("the second view left the output", true);
        return;
    }
    if (!g_setup)
    {
        if (!SetupLocked(gate))
            return;
        MeshHideAfterSetup(); // (2026-12-15 review: the head hidden on the first stereo frame too)
    }
    UpdateEyesLocked();
}

bool HookSlot10(void* self)
{
    bool result = g_originalSlot10 ? g_originalSlot10(self) : false;
    g_callbacks.fetch_add(1, std::memory_order_relaxed);
    g_lastCallbackMs.store(GetTickCount64(), std::memory_order_relaxed);
    t_inFrameCallback = true; // (TWO IMAGES: CreateOutput only from here, never the Present fallback)
    vr::FramePoseCallback(true); // (ONE POSE SAMPLE PER GAME FRAME: the game thread; its frame's reads end with this callback)
    FrameUpdate();
    vr::FramePoseCallback(false);
    t_inFrameCallback = false;
    // VR HUD (hudsrc.cpp, review F1): the capacity / weapon data game calls hudsrc::Frame asked for, made HERE -- the game's
    // own frame callback (the game thread), after FrameUpdate's lock_guard let g_stateMutex go, with no lock of ours held:
    // FrameUpdate itself takes g_stateMutex and (UpdateEyesLocked -> PlayerHeadPoint -> IkFrame) g_ikMutex, so neither can be
    // held on entry here (std::mutex isn't recursive) and both are released by now. Never the Present path (hooks.cpp OnPresent
    // calls FrameUpdate directly, not this callback; GameCalls also checks game::InPresent). Idle: one atomic exchange.
    hudsrc::GameCalls();
    // PHONE SCREEN (phonewatch.cpp, 2026-12-23 later, review PHONE 5): the game's own SetHidden / 11BB590 on the intel phone that
    // phonewatch::Step (HudScaleFrame, under g_stateMutex) only asked for -- made HERE, the same house rule as hudsrc::GameCalls just
    // above: the game thread, no lock of ours held, never the Present path. Idle: one atomic exchange.
    phonewatch::GameCalls();
    // RELOAD LEARN (reloadlearn.cpp, 2026-12-24): the game's own reload sounds RELOAD MECHANICS queued (IkFrame, under our locks) --
    // posted HERE through GRB.exe+10E3B00, the one new game call the user allowed: the game thread, no lock of ours held, never the
    // Present path (GameCalls also checks game::InPresent). Idle: one atomic load.
    reloadlearn::GameCalls();
    // PHOENIX HUD CENSUS (phoenixcensus.cpp, 2026-12-23): its 3 game frames of reads (the HUD manager's cores) -- here, the game
    // thread with no lock of ours held, after the frame's update. Idle: three atomic tests.
    phoenixcensus::GameFrame();
    // GAME HUD SCREENS (hudcap.cpp, 2026-12-23, user: "We need to find the actual hud object and use those panels to populate our
    // wrist screen"): the HUD manager's live elements -- boxes, pages, the command hashes the draw runs are matched by. Reads only,
    // the game thread with no lock of ours held. Off: one atomic.
    hudcap::GameFrame();
    // AER WORLD MARKERS (aermark.cpp, 2026-12-17): the marker widget's shadow vtable put on / taken off -- here, the game's own
    // frame callback (the game thread), stereo or not, so the widget's vtable pointer is only ever written from this thread.
    aermark::Frame(g_setup);
    return result;
}

// The object is built lazily on the game's first frames, and its constructor would overwrite our vtable pointer:
// (re)installed from Present whenever it isn't ours.
void EnsureFrameCallback()
{
    const uintptr_t object = HostAddr(kFrameCallbackObject);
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
    if (table[1 + 2] != HostAddr(kReturnFalseStub))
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

// RENDER-TIME POSITION PROBE (above): a render thread, at a G-buffer pass (rendersize.cpp); the first after each Present.
void OnGBufferPass()
{
    const long long pc = g_probePresentCb.load(std::memory_order_relaxed);
    if (pc < 0 || g_probeTaken.exchange(pc) == pc)
        return;
    ProbeEntry pe;
    {
        std::lock_guard<std::mutex> lock(g_probeMutex);
        pe = g_probeRing[pc & 3];
    }
    if (pe.cb != pc || !pe.entity)
    {
        std::lock_guard<std::mutex> lock(g_probeMutex);
        ++g_probeMissing; // (that frame update didn't place the eyes: flat, a menu)
        return;
    }
    double p[3];
    if (!ReadBytes(pe.entity + 0x20, p, sizeof(p)))
        return;
    const bool afterNext = g_callbacks.load(std::memory_order_relaxed) != pc;
    const double m = std::sqrt(pe.move[0] * pe.move[0] + pe.move[1] * pe.move[1] + pe.move[2] * pe.move[2]);
    if (m < 0.005 || m > 2.0)
        return; // (not moving: under 5 mm a frame)
    const double g[3] = {p[0] - pe.pos[0], p[1] - pe.pos[1], p[2] - pe.pos[2]};
    const double along = (g[0] * pe.move[0] + g[1] * pe.move[1] + g[2] * pe.move[2]) / m;
    const double ax[3] = {g[0] - along * pe.move[0] / m, g[1] - along * pe.move[1] / m, g[2] - along * pe.move[2] / m};
    std::lock_guard<std::mutex> lock(g_probeMutex);
    if (afterNext)
    {
        g_probeSumFramesAfter += along / m;
        ++g_probeAfterNext;
        return;
    }
    g_probeSumFrames += along / m;
    g_probeSumAlong += along;
    g_probeSumMove += m;
    g_probeSumAcross += std::sqrt(ax[0] * ax[0] + ax[1] * ax[1] + ax[2] * ax[2]);
    ++g_probeN;
    if (g[0] == 0.0 && g[1] == 0.0 && g[2] == 0.0)
        ++g_probeSame;
}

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
    // RENDER-TIME POSITION PROBE: the frame recorded after this Present is the last frame callback's; every 3 s the log.
    g_probePresentCb.store(g_callbacks.load(std::memory_order_relaxed), std::memory_order_relaxed);
    {
        static unsigned long long nextProbeLog = 0;
        if (now >= nextProbeLog)
        {
            nextProbeLog = now + 3000;
            double sumFrames, sumAlong, sumMove, sumAcross, sumAfter;
            int n, same, after, missing;
            {
                std::lock_guard<std::mutex> lock(g_probeMutex); // (copied, then logged outside: render workers take it)
                sumFrames = g_probeSumFrames, sumAlong = g_probeSumAlong, sumMove = g_probeSumMove, sumAcross = g_probeSumAcross;
                sumAfter = g_probeSumFramesAfter;
                n = g_probeN, same = g_probeSame, after = g_probeAfterNext, missing = g_probeMissing;
                g_probeSumFrames = g_probeSumAlong = g_probeSumMove = g_probeSumAcross = g_probeSumFramesAfter = 0.0;
                g_probeN = g_probeSame = g_probeAfterNext = g_probeMissing = 0;
            }
            if (n > 0)
            {
                const double frames = sumFrames / n;
                static int lines = 0;
                if (lines++ < 600)
                    BPVR_LOG("render-time position (3 s): %d frames moving at %.1f cm a frame; when the frame is recorded the character is %+.1f cm "
                             "along its movement from where the frame callback had it (%+.2f frames), %.1f cm across; the same place in %d; "
                             "%d recorded after the next callback (%+.2f frames, kept apart); %d without a placed frame; eyes lead by %.1f frames",
                             n, sumMove / n * 100.0, sumAlong / n * 100.0, frames, sumAcross / n * 100.0, same, after,
                             after ? sumAfter / after : 0.0, missing, settings::kEyeLeadFrames);
                // (What is measured: where the character already is when its frame is recorded -- whether the body is DRAWN
                // there is the open question; compare the lead at 0 and 1 by eye.)
                snprintf(settings::gEyeLeadNote, sizeof(settings::gEyeLeadNote), "character %+.2f frames on at recording", frames);
            }
            else
                snprintf(settings::gEyeLeadNote, sizeof(settings::gEyeLeadNote), "-");
        }
    }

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
    // LOADING = FRAME SYNCS STOPPED (2026-12-15, review SL-1; log 19:23:27: "loading" at .604 after a 367 ms stall while the
    // target pool built the eye-size set, the headset black with the floating flat screen until .623). The callback stamps
    // g_lastCallbackMs BEFORE FrameUpdate runs, on this same game thread, so any stall of kLoadingAfterMs or more inside
    // FrameUpdate or the render submission before this Present (a pool rebuild, a shader compile, a mod search) read as a
    // loading screen. A loading screen is the game PRESENTING WITHOUT FRAME SYNCS: the callback now counts as stopped only
    // when no callback ran since the previous Present as well as for kLoadingAfterMs -- a slow frame that did have its
    // callback is just a slow frame (SteamVR reprojects the last stereo frame). The camera-stopped sign is unchanged.
    static long long callbacksAtLastPresent = -1;
    const long long callbacksNow = g_callbacks.load(std::memory_order_relaxed);
    const bool callbackSincePresent = callbacksNow != callbacksAtLastPresent;
    callbacksAtLastPresent = callbacksNow;
    const bool loading = g_cameraStale.load() ||
                         (last != 0 && !callbackSincePresent && now - last >= static_cast<unsigned long long>(settings::kLoadingAfterMs));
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
        bool setup, skip;
        {
            std::lock_guard<std::mutex> lock(g_stateMutex);
            setup = g_setup;
            skip = g_skipFlatOnce; // (ALTERNATING EYE SWITCHED: stereo is set up again at the next frame update)
            g_skipFlatOnce = false;
        }
        if (!skip)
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

// ROW TRIM (2026-12-18): the latest frame update's trim, with ViewFrustum's liveness (two views only: AER is never trimmed).
bool RowTrim(float* topFrac)
{
    const unsigned long long at = g_viewFrustumAt.load(std::memory_order_relaxed);
    if (!at || GetTickCount64() - at > 250 || g_viewFrustumAer.load(std::memory_order_relaxed))
        return false;
    const float f = g_rowTrimFrac.load(std::memory_order_relaxed);
    if (!(f > 0.0f))
        return false;
    if (topFrac)
        *topFrac = f;
    return true;
}

// COLUMN TRIM (2026-12-20): the latest two-view frame update's rendered part of a view's half, with ViewFrustum's liveness.
bool ViewRect(int view, float uv[4], int px[2])
{
    const unsigned long long at = g_viewFrustumAt.load(std::memory_order_relaxed);
    if (!at || GetTickCount64() - at > 250 || g_viewFrustumAer.load(std::memory_order_relaxed) || view < 0 || view > 1)
        return false;
    if (uv)
        for (int k = 0; k < 4; ++k)
            uv[k] = g_viewUv[view][k].load(std::memory_order_relaxed);
    if (px)
        for (int k = 0; k < 2; ++k)
            px[k] = g_viewPx[view][k].load(std::memory_order_relaxed);
    return true;
}

bool ColumnTrim()
{
    const unsigned long long at = g_viewFrustumAt.load(std::memory_order_relaxed);
    return at && GetTickCount64() - at <= 250 && !g_viewFrustumAer.load(std::memory_order_relaxed) && g_colTrimOn.load(std::memory_order_relaxed);
}

int ViewForWidth(float w)
{
    if (!ColumnTrim())
        return -1;
    const float w0 = static_cast<float>(g_viewPx[0][0].load(std::memory_order_relaxed)), w1 = static_cast<float>(g_viewPx[1][0].load(std::memory_order_relaxed));
    const bool m0 = std::fabs(w - w0) < 1.5f, m1 = std::fabs(w - w1) < 1.5f;
    return m0 != m1 ? (m0 ? 0 : 1) : -1;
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

// DRONE STEER (2026-12-24, above): the virtual right stick for the drone camera; *pass bit 0 / 1 = that axis is the player's own.
bool DroneSteer(float* x, float* y, int* pass)
{
    const unsigned long long t = g_droneTick.load(std::memory_order_relaxed);
    if (!t || GetTickCount64() - t > 150)
        return false;
    *x = g_droneX.load(std::memory_order_relaxed);
    *y = g_droneY.load(std::memory_order_relaxed);
    *pass = g_dronePass.load(std::memory_order_relaxed);
    return true;
}

bool DroneSteerOwnsYaw()
{
    const unsigned long long t = g_droneTick.load(std::memory_order_relaxed);
    return t && GetTickCount64() - t <= 150 && !(g_dronePass.load(std::memory_order_relaxed) & 1);
}

void NoteDroneTwist(float x)
{
    g_droneTwist.store(x, std::memory_order_relaxed);
    g_droneTwistTick.store(GetTickCount64(), std::memory_order_relaxed);
}

// TRUE AIM (2026-12-24, UpdateEyesLocked SCENE VIEW): the drone camera's forward in the presented frame's view, and the centre dot's pose.
// (2026-12-24, review drone-aim fix round 2 [1]) The HUD hudeye places at a Present is drawn in the frame AFTER it, so the entry is the
// frame update one newer than the one StampForPresent presents (kRenderPoseLagFrames before the newest, + 1; its own entry, else the
// newest before it within 2 updates). The entry is already in that update's own view (the pair-held rotation for an AER right eye) --
// returned as it is. (Round 1 took the PRESENTED update in the presented head: one update and one head sample late for the next draws.)
// "Drone: head look" Off: the view is the camera, so the aim is the view's centre whatever the head did.
bool DroneAimView(float dir[3], int* mode)
{
    uint64_t want = 0;
    {
        std::lock_guard<std::mutex> lock(g_stampMutex);
        const int lagSet = settings::RenderPoseLagFrames(); // (2026-12-30: the host's own value -- settings.h)
        const uint64_t lag = static_cast<uint64_t>(lagSet > 0 ? lagSet : 0);
        want = (g_layoutSeq > lag ? g_layoutSeq - lag : g_layoutSeq) + 1; // (the presented update + 1: the frame drawn next)
    }
    DroneAimEntry e;
    {
        std::lock_guard<std::mutex> lock(g_droneAimMutex);
        if (!g_droneAim.tick || GetTickCount64() - g_droneAim.tick > 250)
            return false;
        int best = -1;
        for (int i = 0; i < 8; ++i)
            if (g_droneAimRing[i].seq && g_droneAimRing[i].seq <= want && (best < 0 || g_droneAimRing[i].seq > g_droneAimRing[best].seq))
                best = i;
        if (best < 0 || g_droneAimRing[best].seq + 2 < want)
            return false;
        e = g_droneAimRing[best];
    }
    if (e.mode == 0)
    {
        dir[0] = 0.0f;
        dir[1] = 1.0f;
        dir[2] = 0.0f;
    }
    else
    {
        dir[0] = e.dir[0];
        dir[1] = e.dir[1];
        dir[2] = e.dir[2];
    }
    if (mode)
        *mode = e.mode;
    return true;
}

bool DroneAimMarker(float pos[3], float rot[4], int* mode)
{
    std::lock_guard<std::mutex> lock(g_droneAimMutex);
    if (!g_droneAim.tick || GetTickCount64() - g_droneAim.tick > 250)
        return false;
    memcpy(pos, g_droneAim.markPos, sizeof(g_droneAim.markPos));
    memcpy(rot, g_droneAim.markRot, sizeof(g_droneAim.markRot));
    if (mode)
        *mode = g_droneAim.mode;
    return true;
}

// RB MENU HAS THE RIGHT STICK (stereo.h; 2026-12-23, review stereo-input[1] / [3]).
bool RbMenuHasStick()
{
    // (2026-12-23, RB WHEEL DETECTION; user: "RB Menu is still not appearing on the wrist screen" -- and the 20:25 log's RB presses
    // kept the steer on the right stick, driving the wheel's selection: hudcap captured and nothing was learnt) the game's own wheel
    // state first -- its input contexts 0x32 / 0x33 / 0x34 pushed (hudcap.h WheelUp), whether the game HUD is captured or not
    if (hudcap::WheelUp())
        return true; // (the wheel's contexts pushed; else, not readable: the learnt RB menu drew in the last 250 ms)
    if (hudcap::WheelStateKnown())
        return false; // (the game says closed)
    if (hudcap::Active())
        return false; // (hudcap captures the game HUD: its learnt answer alone -- not learnt yet, no release; the RB menu page says how)
    // LIMIT: nothing sees the RB menu drawn without the capture, so RB held without LB (LB+RB is another binding), on foot, stands in
    // for it -- the menu draws only while RB is held (hudcap's learning rule). A quick RB tap gives the stick back for the tap only.
    const unsigned short b = hooks::LastPadButtons();
    return (b & 0x0200) != 0 && (b & 0x0100) == 0 && vehicle::CurrentPhase() == vehicle::Phase::None && !settings::gInVehicle;
}

bool StampForPresent(vr::FrameStamp* out)
{
    // FRAME LAYOUT (above): the frame this Present shows is the one kRenderPoseLagFrames frame updates before the newest;
    // its own layout decides stereo or flat, and flat, the region the headset's screen shows.
    LayoutEntry lay;
    bool haveLay = false;
    {
        std::lock_guard<std::mutex> lock(g_stampMutex);
        const int lagSet = settings::RenderPoseLagFrames(); // (2026-12-30: the host's own value -- settings.h)
        const uint64_t lag = static_cast<uint64_t>(lagSet > 0 ? lagSet : 0);
        if (g_layoutSeq > lag && g_layouts[(g_layoutSeq - lag) % 8].seq == g_layoutSeq - lag)
        {
            lay = g_layouts[(g_layoutSeq - lag) % 8];
            haveLay = true;
        }
    }
    if (!haveLay)
    {
        // (No frame update yet, or fewer than the lag: the state as it is now, as before.)
        std::lock_guard<std::mutex> lock(g_stateMutex);
        lay.stereo = g_setup;
        if (!g_setup && g_flatApplied.load())
        {
            lay.u = g_flatF.load();
            lay.v = g_flatFV.load(); // (2026-12-23: per axis)
        }
    }
    out->skip = lay.skip;
    out->screenU = lay.u;
    out->screenV = lay.v;
    if (!lay.stereo)
        return false;
    if (g_loading.load())
    {
        out->screenU = out->screenV = 1.0f;
        return false; // a loading screen: drawn once across the window, shown flat
    }
    std::lock_guard<std::mutex> lock(g_stampMutex);
    if (g_frame == 0)
    {
        out->skip = true; // (a stereo frame without a single stamp yet: not shown)
        return false;
    }
    // That frame update's stamp; if it pushed none (it returned early), the newest one just before it -- never one from
    // before a menu (more than 2 frame updates older): that frame isn't shown.
    int best = -1;
    for (int i = 0; i < 8; ++i)
        if (g_stamps[i].frame && g_stamps[i].seq <= lay.seq && (best < 0 || g_stamps[i].seq > g_stamps[best].seq))
            best = i;
    if (best < 0 || g_stamps[best].seq + 2 < lay.seq)
    {
        out->skip = true;
        return false;
    }
    *out = g_stamps[best].stamp;
    out->skip = lay.skip;
    out->screenU = out->screenV = 1.0f;
    return true;
}

// AER PRESENT CHECK (above g_aerSetups; 2026-12-30). The present thread, once a present (hooks.cpp: the DXGI Present hook and
// VulkanFrameBegin, after StampForPresent). Log only.
void CheckAerPresent()
{
    struct Counts
    {
        long long presents = 0, back[5] = {}, ambiguous = 0, unmatched = 0, unread = 0, eyeAgree = 0, eyeChecked = 0;
    };
    static Counts c;
    static unsigned long long nextLog = 0;
    static int lines = 0;
    uintptr_t view = 0;
    bool aer = false;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        aer = g_setup && g_setupFseq && !g_setupFseqBoth;
        view = g_main;
    }
    const unsigned long long now = GetTickCount64();
    if (aer && view)
    {
        ++c.presents;
        uintptr_t sr = 0;
        float snap[3];
        if (!Read(view + 0xA40, &sr) || !sr || !ReadBytes(sr + 0x80, snap, sizeof(snap)))
            ++c.unread;
        else
        {
            const int lagSet = settings::RenderPoseLagFrames();
            std::lock_guard<std::mutex> lock(g_stampMutex);
            const uint64_t newest = g_layoutSeq;
            uint64_t best = 0;
            int matches = 0, bestEye = -1, lagEye = -1;
            for (const AerSetupEntry& s : g_aerSetups)
            {
                if (!s.seq || s.seq > newest)
                    continue;
                if (lagSet >= 0 && s.seq + static_cast<uint64_t>(lagSet) == newest)
                    lagEye = s.eye; // (the update the present's stamp is taken from: StampForPresent's lag)
                if (memcmp(s.pos, snap, sizeof(snap)) != 0)
                    continue;
                ++matches;
                if (s.seq > best)
                {
                    best = s.seq;
                    bestEye = s.eye;
                }
            }
            if (!matches)
                ++c.unmatched;
            else if (matches > 1)
                ++c.ambiguous; // (a still head: one eye's position repeated -- which update it was can't be told)
            else
            {
                const uint64_t back = newest - best;
                ++c.back[back < 4 ? back : 4];
                if (lagEye >= 0)
                {
                    ++c.eyeChecked;
                    c.eyeAgree += lagEye == bestEye ? 1 : 0;
                }
            }
        }
    }
    if (!nextLog)
        nextLog = now + 10000;
    if (now < nextLog)
        return;
    nextLog = now + 10000;
    if (c.presents && lines < 60)
    {
        ++lines;
        BPVR_LOG("AER present check (10 s, %s): at %lld presents the main view's scene renderer was last set up for the frame update "
                 "0 / 1 / 2 / 3 / 4+ before the newest: %lld / %lld / %lld / %lld / %lld (%lld ambiguous: a still head, %lld not matched, "
                 "%lld unread); render pose lag in use %d (%s) -- its update's eye was the set-up one's in %lld of %lld",
                 settings::VulkanHost() ? "Vulkan" : "DX11", c.presents, c.back[0], c.back[1], c.back[2], c.back[3], c.back[4], c.ambiguous,
                 c.unmatched, c.unread, settings::RenderPoseLagFrames(),
                 settings::VulkanHost() ? "Render pose lag (Vulkan)" : "Render pose lag (DX11)", c.eyeAgree, c.eyeChecked);
    }
    c = Counts{};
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

// HANDS AT THE SOLVE (2026-12-16; user: the gun "hitches" crossing straight ahead and moves "very choppy"). The pose solve
// (game.cpp ApplyPoseEdits) used controller samples from two frame callbacks before the image's head sample (~70 ms at
// 28 fps). This places them again from the NEWEST sample, the same way the last frame callback did (its placement and eye
// offset): each hand's offset from the Head bone (world) and its world rotation. Any thread; leaf locks only.
bool NewestHandRel(bool valid[2], double rel[2][3], float rot[2][4])
{
    valid[0] = valid[1] = false;
    Quat place, basisB, hmdRotK;
    double eyeOffK[3];
    {
        std::lock_guard<std::mutex> lock(g_handBasisMutex);
        if (!g_handBasisTick || GetTickCount64() - g_handBasisTick > 250)
            return false;
        place = g_handBasisPlace;
        basisB = g_handBasisB;
        hmdRotK = g_handBasisHmdRot;
        memcpy(eyeOffK, g_handBasisEyeOff, sizeof(eyeOffK));
    }
    vr::HeadSample head, hands[2];
    if (!vr::LatestHeadAndHands(&head, hands))
        return false;
    const Pose hmd = PoseFromOpenVR(head.m);
    // the eye offset turned on by the headset's turn since the callback (one sample for the eyes and the controllers)
    const Quat dTurn = NormalizeQ(Mul(Mul(basisB, Mul(hmd.rotation, Conjugate(hmdRotK))), Conjugate(basisB)));
    const Vec3 eo = Rotate(dTurn, V3(static_cast<float>(eyeOffK[0]), static_cast<float>(eyeOffK[1]), static_cast<float>(eyeOffK[2])));
    const double eyeOff[3] = {eo.x, eo.y, eo.z};
    for (int side = 0; side < 2; ++side)
    {
        if (!hands[side].valid)
            continue;
        const Pose c = PoseFromOpenVR(hands[side].m);
        float wl[3];
        WristInController(side, wl);
        const Vec3 grip = c.position + RightOf(c.rotation) * wl[0] + ForwardOf(c.rotation) * wl[1] + UpOf(c.rotation) * wl[2];
        const Vec3 off = Rotate(place, grip - hmd.position);
        rel[side][0] = eyeOff[0] + off.x;
        rel[side][1] = eyeOff[1] + off.y;
        rel[side][2] = eyeOff[2] + off.z;
        const Quat r = NormalizeQ(Mul(place, c.rotation));
        rot[side][0] = r.x;
        rot[side][1] = r.y;
        rot[side][2] = r.z;
        rot[side][3] = r.w;
        valid[side] = true;
    }
    return valid[0] || valid[1];
}

// HEAD POSITION LAG (2026-12-17; settings::kHbHeadPosLagFix; game.cpp HeadBoneIk). The pose solve runs BEFORE the frame
// callback, so the head target it reaches for was built from the headset sample of the callback before -- the Head bone, the
// head's meshes (goggles), the hands placed on it and the view riding it all trailed the headset's movement by a game frame.
// Here the last callback's target is moved on by the headset's own head-pivot movement since (the NEWEST sample less that
// callback's, turned by its room -> world placement; at most 5 cm), and the pivot it now stands for is returned, so the next
// callback adds only what is left (the view's comp). Reference moves (Body Follows' take, the turn about the head, a
// recenter) keep their own timing. Any thread; leaf lock.
bool HeadIkNewest(float delta[3], float pivot[3], float* predicted, bool* newer)
{
    float sent[3];
    Vec3 pivotK;
    Quat place;
    uint64_t seqK = 0;
    {
        std::lock_guard<std::mutex> lock(g_hbSentMutex);
        if (!g_hbSentOk || !g_hbSentTick || GetTickCount64() - g_hbSentTick > 250)
            return false;
        memcpy(sent, g_hbSentDelta, sizeof(sent));
        pivotK = g_hbSentPivot;
        place = g_hbSentPlace;
        seqK = g_hbSentSeq;
    }
    Vec3 pivotNew = pivotK;
    vr::HeadSample head;
    if (vr::LatestHead(&head) && head.valid && head.sequence != seqK)
    {
        const Pose hmd = PoseFromOpenVR(head.m);
        const Vec3 e = V3(settings::kHeadBoneEyeCm[0] * 0.01f, settings::kHeadBoneEyeCm[1] * 0.01f, settings::kHeadBoneEyeCm[2] * 0.01f);
        pivotNew = hmd.position - Rotate(hmd.rotation, e);
    }
    Vec3 move = Rotate(place, pivotNew - pivotK);
    const float len = Length(move);
    if (len > 0.05f)
    {
        move = move * (0.05f / len);
        pivotNew = pivotK + Rotate(Conjugate(place), move); // (the pivot the clamped target stands for)
    }
    delta[0] = sent[0] + move.x;
    delta[1] = sent[1] + move.y;
    delta[2] = sent[2] + move.z;
    pivot[0] = pivotNew.x;
    pivot[1] = pivotNew.y;
    pivot[2] = pivotNew.z;
    if (predicted)
        *predicted = std::fmin(len, 0.05f);
    if (newer)
        *newer = head.sequence != seqK && head.valid;
    return true;
}

} // namespace bpvr::stereo

namespace bpvr::stereo {
bool Views(uintptr_t* main, uintptr_t* second)
{
    *main = g_setup ? g_main : 0;
    // (FRAME-SEQUENTIAL, 2026-12-19: the unlisted view2 is never handed out; BOTH EYES PER FRAME, 2026-12-20: it is listed -- in O2 --
    // and is the right eye's, as in two images: DLSS / the motion vectors / the HUD key the right eye by it)
    *second = g_setup && (!g_setupFseq || g_setupFseqBoth) ? g_view2 : 0;
    return *main && *second;
}

// SCOPE RENDER IN THE VULKAN HOST -- O3's first image (2026-12-30, user-approved game call): the window output's own acquire, its class
// slot 20 (+0xA0) vk+2DE870 (rcx = the output; acquires [+0x830]'s next swapchain image on its semaphore [+0x78][+0xD4] into +0xD0 and
// sets the target set +0x838) -- what the render of one of its views does each frame (vk+706C54). Made inside the game's end-of-frame
// step (the present of its own window, vk+2CCA03 in vk+2CC730), O3 is submitted + presented by that same step right after (third run's
// crash, 5 ms after it was made, in the game's vkQueueSubmit vk+2CD434) -- so it is given its image here, once.
// 0 acquired, 1 not the expected method (vtable check), 2 faulted.
using OutputAcquireFn = void (*)(uintptr_t output);
constexpr uintptr_t kVkOutputAcquire = 0x2DE870;
int GuardedVkOutputAcquire(uintptr_t o)
{
    uintptr_t vt = 0, fn = 0;
    if (!o || !Read(o, &vt) || !vt || !Read(vt + 0xA0, &fn) || fn != Base() + kVkOutputAcquire)
        return 1;
    __try
    {
        reinterpret_cast<OutputAcquireFn>(fn)(o);
        return 0;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return 2;
    }
}

// SCOPE RENDER IN THE VULKAN HOST -- MADE BETWEEN FRAMES (above, EnsureO3Live): vkhost.cpp, the game's window present returned.
void OnFrameEndVk()
{
    if (!settings::VulkanHost())
        return;
    std::lock_guard<std::mutex> lock(g_stateMutex);
    if (!g_o3CreateWanted)
        return;
    g_o3CreateWanted = false;
    if (g_o3State == O3State::Live || g_o3State == O3State::Failed || !g_main || g_main != g_o3CreateMain || !g_output)
        return; // (the request is stale: the main view changed meanwhile -- asked again by the next frame)
    BPVR_LOG("scope render (Vulkan): making our scope output at the frame's end (after the game's present)");
    const bool ok = EnsureO3LiveNow(g_o3CreateN, g_o3CreateMain, g_o3CreateOutput);
    if (ok && g_o3 && O3Windowed())
    {
        const long long before = vkscope::Acquires();
        const int r = GuardedVkOutputAcquire(g_o3);
        uintptr_t wrapper = 0;
        uint32_t idx = 0xEEEEEEEEu;
        unsigned char d8 = 0xEE;
        if (Read(g_o3 + 0x830, &wrapper) && wrapper)
        {
            Read(wrapper + 0xD0, &idx);
            Read(wrapper + 0xD8, &d8);
        }
        BPVR_LOG("scope render (Vulkan): our window's first image -- the output's acquire vk+2DE870 %s; our swapchain's acquires %lld -> %lld, "
                 "image index %u, +0xD8 %u",
                 r == 0 ? "called" : r == 1 ? "NOT called (slot 20 isn't the expected method)" : "FAULTED", before, vkscope::Acquires(), idx, d8);
        if (r != 0)
            FailScopeRender("our scope window couldn't be given its first image");
    }
    BPVR_LOG("scope render (Vulkan): our scope output at the frame's end: %s (O3 %p, view %p)", ok ? "live" : "not made", reinterpret_cast<void*>(g_o3),
             reinterpret_cast<void*>(g_view3));
}
bool FullFrameEye()
{
    const unsigned long long at = g_viewFrustumAt.load(std::memory_order_relaxed);
    const unsigned long long now = GetTickCount64();
    if (!at || now < at || now - at > 250)
        return false;
    return g_viewFrustumFull.load(std::memory_order_relaxed);
}
int AerFrameEye()
{
    const unsigned long long at = g_aerFrameEyeAt.load(std::memory_order_relaxed);
    const unsigned long long now = GetTickCount64();
    if (!at || now < at || now - at > 250)
        return -1;
    return g_aerFrameEye.load(std::memory_order_relaxed);
}
} // namespace bpvr::stereo
