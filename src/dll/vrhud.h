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
// PANELS: a fixed pool of 8 overlays ("bpvr.hud.<n>"), made only for enabled panels while VR HUD is on (up to 5 used: two
// prompts, the watch, the ammo, the test panel), all destroyed when it is off. THE OVERLAY BUDGET: SteamVR's 128 are for the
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

#include <cstdint>

namespace vr {
class IVROverlay;
class IVRSystem;
class IVRCompositor;
}

namespace bpvr::vrhud {

constexpr int kPanels = 8;
// The pool's fixed ids (5-7 spare).
enum Panel
{
    kPromptLeft,
    kPromptRight,
    kWatch,
    kAmmo,
    kTest,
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
    // distance shown; label: the line under it ("Marker 3/12 - kind 0x1A").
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
    } compass;
};

void Publish(const Snapshot& snapshot); // game thread: a copy under a leaf mutex (no IVROverlay call, no GDI, no allocation)
// VR worker thread, after VR_Init (after slotview::Start); compositor: the tracking space for "Count follows: World" (absolute
// transforms), may be null (standing then).
void Start(::vr::IVROverlay* overlay, ::vr::IVRSystem* system, ::vr::IVRCompositor* compositor = nullptr);
void Stop(); // VR worker, before VR_Shutdown (before slotview::Stop): waits for the thread, destroys every panel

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
