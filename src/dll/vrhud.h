#pragma once
// VR HUD (2026-12-16; user: "X to Loot" popping up on the secondary hand where X is, "right stick to carry" above the primary
// hand, a compass that points to world markers / objectives with a pick of which one, the ammo on the top of a magazine
// readable by pulling the magazine out). The mod's own HUD panels as SteamVR overlays attached to the controllers; the game's
// own HUD is never changed (its world markers untouched). Settings: the "VR HUD" group (Weapons column), master kVrHud.
//
// Two halves:
//  - hudsrc.cpp (game thread): reads the game (prompts, ammo, markers -- read only), builds a Snapshot, Publish()es it.
//  - vrhud.cpp (its own thread, ~30 loops a second): copies the snapshot, works out what shows where, draws the panels with
//    GDI into its own D3D11 textures and hands them to SteamVR. No game memory. Every IVROverlay call is on this thread,
//    under dashboard::OverlayMutex() and only around the calls (once a loop); drawing and uploads are outside every lock.
//
// PANELS: a fixed pool of 8 overlays ("bpvr.hud.<n>"), made only for enabled panels while VR HUD is on (up to 6 used: two
// prompts, the watch, the ammo, the test panel and -- 2026-12-16 -- the wrist screen), all destroyed when it is off. THE OVERLAY BUDGET: SteamVR's 128 are for the
// whole system and the grip-slot view uses up to 114 of them, so whichever of the two is made LAST is the one that fails:
//  - VR HUD on first (its panels are made on its first loop) and "Show grip slots" turned on later (the usual order, VR HUD
//    is on by default): the grip-slot view's faces fail -- its log line says the VR HUD panels use overlays too and that
//    turning VR HUD off frees them; the VR HUD keeps its panels.
//  - The grip-slot view first: a VR HUD CreateOverlay fails, that panel turns off and creation is blocked until VR HUD is
//    toggled (the VR HUD note says so).
// Fades through SetOverlayAlpha.
//
// AXES: everything in the Snapshot is OpenVR's own axes (+Y up; a controller's frame: +X right, +Y up, +Z back toward the
// wrist). The game thread converts its rig axes (+X right, +Y forward, +Z up; bp_math.h PoseFromOpenVR) with
// RigToOpenVr / RigToOpenVrVec below -- a pose's rotation conjugated by the basis, so a converted frame is the same
// physical frame, written in OpenVR's convention.

#include <cmath>
#include <cstdint>

namespace vr {
class IVROverlay;
class IVRSystem;
class IVRCompositor;
}

namespace bpvr::vrhud {

constexpr int kPanels = 8;
// The pool's fixed ids (7 spare; 6 = the game HUD panel since 2026-12-23).
enum Panel
{
    kPromptLeft,
    kPromptRight,
    kWatch,
    kAmmo,
    kTest,
    kWrist, // (2026-12-16) the wrist screen: the off hand's inner wrist, pages
    // (2026-12-23, GAME HUD SCREENS; user: "replace the current screens (except markers) with the ingame hud screens, including the
    // rb wheel screens for useables and teammate orders") the wrist screen's place, 1024 x 576: the game's own HUD elements of a
    // page, replayed on the game's device (hudcap.h; per element since 2026-12-23) and copied from its shared texture -- shown
    // instead of panel kWrist while "Screens: the game's own HUD" is on (kWrist keeps the mod's Markers page).
    kGameHud,
    // (2026-12-23, CENTRE DOT; settings.h kCentreDot) a small dot 10 m straight ahead of the headset -- the view centre that Third
    // Person's shots and the drone's aim go through. Head-locked (the HMD's own frame), so it is exactly where you look.
    kCentreDot,
};

// One button prompt: game action id `id`, offered by the game now (hudsrc.cpp's sources), done by the pad button `padBit` (an
// XINPUT_GAMEPAD_* bit as the game sees it; LT / RT = vrinput::kPadBitLT / kPadBitRT). hand: the controller that physically
// has that button (0 left, 1 right; vrinput::PadButtonHand -- the mirror for a left-handed gun undone), -1 = let vrhud look it
// up. label: that physical button's name ("X", "A", "RS", "LB+A" for a chord, ...; empty = vrhud looks it up). verb: what it
// does (the game's own text when it could be read, "Pick up"). (2026-12-16 third pass, user: "Every button prompt should
// appear") hold: a hold prompt (vrhud draws a ring round the glyph and "Hold"); progress: its hold progress 0..1 (-1 = not
// known: the ring alone); dim: the game shows it in a non-normal style (disabled / cooldown -- meaning unknown); source: where
// it came from (kPromptSource*).
enum : uint8_t
{
    kPromptSourceTable,  // the fixed id table (asked bitmap)
    kPromptSourceStore,  // the HUD data store's property 0x41 (the player-state prompts: focus, traversal, ...)
    kPromptSourceAsked,  // the asked bitmap, filtered by the hint table (world interactions)
    kPromptSourceLegend, // property 0x40 (the context control legend: turret / seat)
};
struct Prompt
{
    bool valid;
    uint16_t id, padBit;
    int hand;
    char label[8];
    char verb[32];
    bool hold, dim;
    float progress;
    uint8_t source;
};
constexpr int kMaxPrompts = 8;      // in the snapshot
constexpr int kMaxPromptsPerHand = 3; // on a hand's panel (hudsrc fills in priority order and keeps to this too)

// Zero it (Snapshot s{}) and fill what is known; an invalid part hides its panel.
struct Snapshot
{
    unsigned long long tick; // GetTickCount64 when built
    bool stereo, inGame;     // stereo frames; in-game HUD up (HudScaleFrame: hudShown, no menu page, no back menu)
    // CENTRE DOT (2026-12-23): its mode -- "Centre dot" on and Third Person or the drone / remote camera (the panel exists) -- and
    // whether it shows now (also stereo and in game).
    bool centreDotMode, centreDot;
    // TRUE AIM (2026-12-24, stereo::DroneAimMarker): in the drone / remote camera the dot goes on the drone camera's forward -- the
    // game's aim -- absolute in tracking space (OpenVR axes), not on the headset's forward. aimMarkHead: the mode where it IS the view
    // centre ("Drone: head look" Off): head-locked as before (no latency).
    bool aimMarkValid, aimMarkHead;
    float aimMarkPos[3], aimMarkRot[4];
    Prompt prompt[kMaxPrompts]; // in priority order; at most kMaxPromptsPerHand are shown per hand
    // The rounds shown on the magazine. count: the pulled magazine's live count (mag.mode 1) or the count a new one will load
    // (mode 2, predicted = true); reserve: the rounds left to load; plusOne: a round in the chamber of a bolt / pump gun.
    struct
    {
        bool valid;
        int count, reserve;
        bool predicted, plusOne;
    } ammo;
    // The magazine frame (OpenVR axes). Its origin = the magazine's top (the point that seats in the magwell); its axes, written
    // in OpenVR's convention (RigToOpenVr of the gun-axes frame x right / y toward the muzzle / z up): +X = the gun's right,
    // +Y = the gun's up (out of the magazine's top), +Z = toward the stock (-Z toward the muzzle). vrhud puts the count above the
    // top (+Y by VrHudAmmoUpCm), facing +Y, its text's up toward the muzzle.
    //  mode: 0 none, 1 the old magazine pulled out, 2 a new one from the pouch.
    //  rel / relRot: that frame in the OFF-HAND controller's own frame (metres; quaternion x, y, z, w). It is rigid to the
    //    controller while held, so vrhud re-sends it only when it moves more than 2 mm or 1 degree ("Count follows: Controller").
    //  worldValid / trk / trkRot: the same frame in SteamVR tracking space, this game frame ("Count follows: World").
    struct
    {
        bool valid;
        int mode;
        float rel[3], relRot[4];
        bool worldValid;
        float trk[3], trkRot[4];
    } mag;
    // The compass. valid: a target exists -- target: its position in SteamVR tracking space (OpenVR axes, m); distM: the
    // distance shown; label: the line under it (the category, "Beacon"; Other with the kind, "Other 0x2C"; a pick adds its place
    // in the swipe order, "Ping 2/5" -- 2026-12-17).
    // northValid: north is set -- the game world's north (world +Y) as a direction in tracking space (only its horizontal part
    // is used). hudsrc sets it whenever it can compute north (from the camera position), INDEPENDENTLY of valid: with no
    // target the watch still shows the rose and N ("no target" in the middle), so north can be checked. (vrhud also takes
    // north when valid alone is set.)
    struct
    {
        bool valid;
        float target[3], north[3], distM;
        char label[40];
        bool northValid;
        // (2026-12-17, THE SWIPE CYCLE) the watch's mode line: "Picked" with picked set (a marker the swipe / Next / Previous
        // chose, drawn amber), else the "Compass target" mode's Auto ("Priority", "Priority: nearest", "Nearest", "Nearest,
        // held"); set whenever the compass runs, target or not.
        char mode[24];
        bool picked;
    } compass;
    // ---- THE WRIST SCREEN's pages (2026-12-16; hudsrc.cpp WristFrame fills each block while its page is on -- not only shown --
    // so a page has data the moment it is flipped to; vrhud.cpp formats them). Raw game numbers stay raw (labelled) until mapped.
    // weapon: the gun in the hands (AmmoFrame's item; valid = one this frame). slot: the weapon component's slot record holding it
    //   (0 / 1 / 2 -- LIKELY primary / sidearm / secondary; -1 none matched). countsOk: magazine / chamber decoded (GRB.exe+1A52020's
    //   way); capacity: the game's getter (-1 unknown; asked once per weapon); reserve (-1 unknown); loaded: the record's rounds in
    //   the gun (+0x42); reserveFed: a gun whose magazine stays 0 (loaded shown instead); boltPump: weapon data +0x250 set.
    //   sight: the item's +0x9C (-1 none); attach[8] (attachOk: read in the last 0.25 s): the attachment slot modes
    //   [[item+0xD8]+0x88] (3 = none; slot 4 the scope, 2 the muzzle, 6 the trigger / fire mode, 7 the underbarrel -- what the
    //   other values mean is not mapped). others[k]: each slot record's rounds in the gun / reserve as last read (seen: read at
    //   least once this session; a record can lag after an equip -- verify2 correction 8).
    struct
    {
        bool valid;
        int slot;
        bool countsOk;
        int mag, chamber, capacity, reserve, loaded;
        bool reserveFed, boltPump;
        int sight;
        bool attachOk;
        int attach[8];
        struct
        {
            bool seen;
            int loaded, reserve;
        } others[3];
    } weapon;
    // status: stance 0 standing / 1 crouched / 2 prone (the animation graph's int 0x8ACFFE95 through REAL CROUCH's read, -1 = not
    //   read in the last 0.5 s: First Person Head Bone only); speed 0 idle .. 3 sprint and aim 2 hip / 1 ADS / 0 other (the game's
    //   last push of those graph inputs, -1 never); vision 0 off / 1 thermal / 2 night vision; vehiclePhase / vehicleType
    //   (vehicle::Phase / Type as ints); camValid / pos: the game camera's world position (m, z up); hudHeadingValid / Deg: the
    //   game's own compass heading (GRB.exe+55BAD98) -- the game camera's, not the headset's (vrhud computes "Facing" from the
    //   headset and compass.north when north is valid).
    struct
    {
        int stance, speed, aim, vision;
        int vehiclePhase, vehicleType;
        bool camValid;
        float pos[3];
        bool hudHeadingValid;
        float hudHeadingDeg;
    } status;
    // markers: the compass scan's nearest candidates in the categories on (horizontal distance from the camera, nearest first),
    //   the compass target always among them (the last row when it isn't one of the nearest). kind = desc+0x1C, source =
    //   M+0x259 (raw); cat: settings::kMarkerCatNames' index (hudsrc.cpp MarkerCategory; 2026-12-16 evening -- replaces the
    //   "nav" flag: mgr+0x108 was the looked-at marker, not the route); dist (m); bearingDeg: world degrees clockwise from north
    //   (world +Y, LIKELY -- the watch's N); target: the compass's; onCompass: on the game's own compass now; area: an area
    //   marker (dist to its edge). scanOk: a scan has finished; total: the candidates kept.
    struct
    {
        bool scanOk;
        int n, total;
        struct
        {
            uint32_t kind;
            uint8_t source, cat;
            float dist, bearingDeg;
            bool target, onCompass, area;
        } m[6];
    } markers;
};
constexpr int kWristMarkers = 6; // (Snapshot::markers.m)

void Publish(const Snapshot& snapshot); // game thread: a copy under a leaf mutex (no IVROverlay call, no GDI, no allocation)
// VR worker thread, after VR_Init (after slotview::Start); compositor: the tracking space for "Count follows: World" (absolute
// transforms), may be null (standing then).
void Start(::vr::IVROverlay* overlay, ::vr::IVRSystem* system, ::vr::IVRCompositor* compositor = nullptr);
void Stop(); // VR worker, before VR_Shutdown (before slotview::Stop): waits for the thread, destroys every panel

// WRIST SCREEN (2026-12-16): game.cpp BodySlotsFrame's page-swap box <-> this thread. All atomics: no lock, any thread.
void StepWristPage(int delta);   // the gun hand's grip on the screen let go: +1 the next page, -1 the previous
bool WristShown();               // the screen is up (stamped by the HUD thread every loop it is; fresh within 150 ms)
// The gun hand in the box (hover, the border amber), holding it (held, green), held past the 0.6 s hold (holdReady, blue: let go
// for "Hold does"). Stamped each IkFrame; vrhud takes it while 150 ms fresh.
void NoteWristGrab(bool hover, bool held, bool holdReady);
// The wrist screen's offset in the off-hand controller's own frame now (OpenVR axes: +X right, +Y up, +Z back; metres,
// quaternion x, y, z, w) and its size (m) -- the settings, mirrored when side is the left hand and "Mirror offsets on the left
// hand" is on. THE ONE FORMULA both threads use: vrhud places the overlay with it, game.cpp builds the grab box from it.
void WristPanelOffset(int side, float pos[3], float rot[4], float* widthM, float* heightM);
constexpr unsigned long long kWristHoldMs = 600; // a hold this long, then let go = "Hold does" (and the compass swipe's previous)

// COMPASS SWIPE (2026-12-17; settings.h kVrHudCompassGrab): game.cpp BodySlotsFrame's watch box <-> this thread, as the wrist
// screen's. All atomics: no lock, any thread.
bool WatchShown(); // the watch is up with a picture in SteamVR (stamped by the HUD thread every loop it is; fresh within 150 ms)
// The gun hand in the watch's box (hover: the ring amber), holding it (held, green), held past the 0.6 s hold (holdReady, blue:
// let go for the previous marker). Stamped each IkFrame while the box is live; vrhud takes it while 150 ms fresh (and with
// "Show grip slots" on draws a thin grey ring while the box is live and the hand is not in it).
void NoteWatchGrab(bool hover, bool held, bool holdReady);
// The watch's offset in the off-hand controller's own frame now (OpenVR axes, as WristPanelOffset) and its size (m; height =
// width: the watch's canvas is square) -- THE ONE FORMULA: vrhud places the watch with it, game.cpp builds the swipe box from it.
void WatchPanelOffset(int side, float pos[3], float rot[4], float* widthM, float* heightM);

// PHONE RIDES THE FOREARM, TWIST ONLY (2026-12-23; settings.h kPhoneForearmTwist; user: "The only axis it should follow is what I would
// guess is the roll"): game.cpp ForearmTwistPoint6 (point 6, an animation worker) hands over, per side, the HOLDER -- the off arm's IK'd
// forearm at the wrist with only the controller's twist about it -- as an offset in that controller's own frame (rig axes: x right,
// y forward, z up; metres, quaternion x, y, z, w). A controller-relative offset is the same in the character frame and in tracking
// space, so this thread puts the wrist / game HUD panel at the tracked controller x it x WristPanelOffset -- exactly where game.cpp
// drives the phone (its calibration aside) and builds the page-swap box. Any thread; a leaf lock.
constexpr unsigned long long kForearmTwistFreshMs = 150; // older than this (or the setting off): the controller's own pose
void SetForearmTwist(int side, const float rigPos[3], const float rigRot[4]);
// The holder offset now, in OpenVR axes (+X right, +Y up, +Z back): false = none fresh, or "Phone follows the forearm" off.
bool ForearmTwist(int side, float pos[3], float rot[4]);

// CHEST ATAK (2026-12-30; settings.h kVrHudWristPlace; user: "add an option to place that screen and the phone onto our chest as a flip
// down atak"). The wrist screen / game HUD screen worn on the chest, on a hinge (game.cpp CHEST ATAK).
// ChestScreenOffset: the screen's offset in the HINGE's frame -- the chest mount, a controller-like frame in OpenVR axes (+X the
// body's right, +Y up along the spine, +Z back toward it) -- at flip angle flipDeg: the screen turned R = RotX(-flip) about the
// hinge (0 standing up from it, its face (+Z) to the chest; 90 lying forward, face up; 180 hanging below it, face out), its centre
// half its height up the screen from the hinge (the hinge along its bottom edge: the text's bottom when open). Its size as
// WristPanelOffset's (the wrist screen's, or the game HUD screen's with "Screens: the game's own HUD"). THE ONE FORMULA: game.cpp
// builds the page-swap / mount boxes and drives the phone with it, and the pose it hands over below is the hinge x it.
void ChestScreenOffset(float flipDeg, float pos[3], float rot[4], float* widthM, float* heightM);
// game.cpp BodySlotsFrame (the game thread, each game frame in chest mode with a fresh chest) -> this thread: the chest screen's pose
// in tracking space (OpenVR axes; placed absolute), how far it is open (0 stowed .. 1 open: the report) and whether it is DRAWN --
// game.cpp decides (2026-12-30, HINGE BY HAND, user: "allow us to physically hinge the phone down and up": the toggle's screen past 0.1
// of its flip as before, the hand's hinge past 15 deg from the stowed angle -- game.cpp kChestShowOpen / kChestHingeShowDeg). A leaf
// lock.
void SetChestScreen(const float pos[3], const float rot[4], float open, bool drawn);
// The latest, while fresh (kChestFreshMs); *tick: when it was handed over (an absolute placement is re-sent per new one); *drawn: shown
// (vrhud's panels then fade in / out as any panel). Null outputs are skipped.
constexpr unsigned long long kChestFreshMs = 250;
bool ChestScreen(float pos[3], float rot[4], float* open, unsigned long long* tick, bool* drawn);

// A panel offset as a pose (OpenVR axes, the controller's frame), authored for the right hand: right / up / back (m), turn about
// +Y, tilt about the turned +X (+ = the top toward you), roll about the normal -- vrhud.cpp PanelOffset's R = RotY(yaw) *
// RotX(-tilt) * RotZ(roll) as a quaternion; the mirror negates right, turn and roll.
inline void QuatMulHud(const float a[4], const float b[4], float out[4])
{
    const float x = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
    const float y = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
    const float z = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
    const float w = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
    out[0] = x;
    out[1] = y;
    out[2] = z;
    out[3] = w;
}
inline void PanelOffsetPose(float right, float up, float back, float yawDeg, float tiltDeg, float rollDeg, bool mirror, float pos[3], float rot[4])
{
    if (mirror)
    {
        right = -right;
        yawDeg = -yawDeg;
        rollDeg = -rollDeg;
    }
    constexpr float kHalfDeg = 3.14159265f / 360.0f; // (degrees -> half the angle in radians)
    const float qy[4] = {0.0f, std::sin(yawDeg * kHalfDeg), 0.0f, std::cos(yawDeg * kHalfDeg)};
    const float qx[4] = {std::sin(-tiltDeg * kHalfDeg), 0.0f, 0.0f, std::cos(-tiltDeg * kHalfDeg)};
    const float qz[4] = {0.0f, 0.0f, std::sin(rollDeg * kHalfDeg), std::cos(rollDeg * kHalfDeg)};
    float t[4];
    QuatMulHud(qy, qx, t);
    QuatMulHud(t, qz, rot);
    pos[0] = right;
    pos[1] = up;
    pos[2] = back;
}

// OPENVR -> RIG (the inverse of RigToOpenVr): a point (a, b, c) -> (a, -c, b); a rotation (x, y, z, w) -> (x, -z, y, w) -- the same
// physical frame written in rig axes (game.cpp's controller poses: x right, y forward, z up).
inline void OpenVrToRig(const float pos[3], const float rot[4], float outPos[3], float outRot[4])
{
    const float a = pos[0], b = pos[1], c = pos[2];
    outPos[0] = a;
    outPos[1] = -c;
    outPos[2] = b;
    const float x = rot[0], y = rot[1], z = rot[2], w = rot[3];
    outRot[0] = x;
    outRot[1] = -z;
    outRot[2] = y;
    outRot[3] = w;
}

// RIG -> OPENVR (for the game thread). rig (x right, y forward, z up) -> OpenVR (x, z, -y): C = -90 degrees about X.
// A direction or point: (x, z, -y). A rotation: qC * q * conj(qC), qC = (-sqrt(1/2), 0, 0, sqrt(1/2)) -- so the local axes
// are written in OpenVR's convention too (rig local +Y forward -> OpenVR local -Z, rig +Z up -> OpenVR +Y).
inline void RigToOpenVrVec(const float in[3], float out[3])
{
    const float x = in[0], y = in[1], z = in[2];
    out[0] = x;
    out[1] = z;
    out[2] = -y;
}
inline void RigToOpenVr(const float pos[3], const float rot[4], float outPos[3], float outRot[4])
{
    RigToOpenVrVec(pos, outPos);
    // q' = qC * q * conj(qC), qC = (s, 0, 0, c) with s = -sqrt(1/2), c = sqrt(1/2): x' = x, (y', z', w') = (z, -y, w) --
    // a vector part rotated like any vector.
    const float x = rot[0], y = rot[1], z = rot[2], w = rot[3];
    outRot[0] = x;
    outRot[1] = z;
    outRot[2] = -y;
    outRot[3] = w;
}

} // namespace bpvr::vrhud
