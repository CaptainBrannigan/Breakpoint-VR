#pragma once
// WEAPON FEEL (2026-12-24; settings.h kWeaponFeel...; game.cpp WEAPON FEEL; FUNCTION_MAP "Weapon weight and recoil"; untested).
// User: "We need to add a weightiness and recoil to guns. We can base the weight on the weapon's handling stat. I don't know what
// types are best to simulate weight of a weapon, simulated sway isn't one I want to fight against, but that sense of lagging behind
// movement is a good place to start. If you know of other ways to give a sense of weight to a weapon held in hand please add them
// as testing alternatives."
//
// One rigid transform per frame, T, moves the gun hand's target (and the support hand's while it holds the gun) in the character's
// frame, at the pose solve (game.cpp ApplyPoseEdits, after HANDS AT THE SOLVE, before the arm IK and the gun drive; the targets are
// put back after the solve, so the grab tests and the gunstock calibration keep reading the real controllers). The arms, the gun,
// its optic and -- through "Shots follow the gun", which reads the gun as the engine drew it -- the shot line all follow T: what you
// see is where it shoots. (Visual-only was decided against: a gun drawn off the shot line would lie about the aim.) T =
//   K (the kick: recoil springs + ADS settle + one-handed droop, turning about the wrist on the gun's own axes, push back along the
//      barrel)  after
//   L (the lag: the weapon controller's pose followed by an exact critically damped spring in SteamVR's TRACKING space -- stick turns,
//      walking, recentres and the capsule's turn never lag, only the hand's real movement does -- handed over as its offset in the
//      controller's own frame, so it is the same in any frame; no overshoot, so no sway; clamped).
// No game call, no game write: the stats are what the game itself reads through the player's stat object (game.cpp StatHook, the
// copy of its vtable the mod already installs for the move speeds) -- observed, never changed. (2026-12-24, user: "This was my
// original intention, I would prefer to use the game's stats") GunFrame also reads them itself from the stat table the game's getter
// scans -- the player's stat object (game::PlayerStatObject), else the held item's own, else the raw firearm data -- so every gun has
// its ADS time and recoil at once; reads only (weaponfeel.cpp's top comment).
#include <cstdint>

namespace bpvr::weaponfeel {

// ---- the game thread ----
// ShotWrapper: one shot of the player's gun (the provider runs once per trigger shot, not per pellet). Vibration goes out here.
void OnShot();
// StatHook (game.cpp): the player's stat object answered desc with value (the game's own read; ret = the caller's return address,
// for the census). Any game thread; cheap.
void OnStat(uintptr_t desc, float value, uintptr_t ret);
// MoveSpeedFrame (game.cpp, when it looks the stat object up again, every 2 s): the weapon stat descriptors read from their globals.
void RefreshDescriptors();
// NoRecoilFrame (game.cpp): the game's own kick it cleared this frame, degrees (both layers summed; pitch, yaw; SIGNED deltas --
// only those within the kick time after a shot are kept, pitch as the rise along the learnt up sign; see the definition).
void NoteGameKick(float pitchDeg, float yawDeg);
// IkFrame (game.cpp, g_ikMutex held), every frame.
struct GunInfo
{
    bool inHands = false;     // the game holds the gun on its in-hand weapon bone, first person, gun drive on
    uintptr_t item = 0;       // the weapon item (FindGun), for the firearm data chain and its stat table (read only)
    unsigned key = 0;         // WEAPON PROFILES' weapon key (0 = none)
    int hand = 1;             // the gun hand (0 left, 1 right)
    bool twoHanded = false;
    bool pistol = false;      // wb-HandLeft under 10 cm ahead of wb-HandRight (the support hand cups the grip)
    bool lengthValid = false; // wb-Muzzle found
    float lengthM = 0.0f;     // wb-Muzzle ahead of the gun's root (wb-gunroot, its back) along the barrel (m)
};
void GunFrame(const GunInfo& g);
// MANUAL RELOAD's steps (game.cpp): a vibration, if on. kind 0 a magazine taken (off hand), 1 out of the magwell (both hands),
// 2 clicked back in (both), 3 seated (both).
void ReloadHaptic(int kind, int offHand);
// ADS FROM ALIGNMENT (game.cpp AdsAlignFrame): keep the ADS through a kick -- true for 400 ms after a shot that kicked
// (the caller also requires the sights within 4x its tolerance of the eye).
bool HoldAds();
// RELOAD MECHANICS, merged (2026-12-24, user: "merge the reload to the gun physics branch"): while the feel is on, the reload's jolts
// (a magazine slam, the bolt slamming home, the cover / handle springing shut) and its sustained drags (a held handle, a lifted cover)
// go through the feel's solve: the same 12 Hz spring the reload used, scaled by the gun's weight (heavier moves less) and steadied by
// two hands like the recoil, and applied with the kick about the wrist -- so the shots, hands and gun all follow. Game thread / IkFrame
// (ReloadMechFrame, g_ikMutex held). Gun frame: [0..2] a turn about x right, y barrel, z up (+x raises the muzzle); [3..5] a move along
// them. impulse: rad/s and m/s, added once; target: rad and m, held while sent (dropped 250 ms after the last call).
bool TakesMechKick();
void MechKick(const float impulse[6], const float target[6]);
// The reload's mechanical steps, a vibration (if "Vibration on reloads"): 0 handle back / bolt locked, 1 handle forward / bolt
// released (the slam), 2 cover opened, 3 cover closed, 4 belt taken / placed.
void MechHaptic(int kind, int offHand);

// ---- the pose solve (game.cpp ApplyPoseEdits, g_ikMutex held; one thread) ----
struct StepIn
{
    bool on = false;          // kWeaponFeel && first person && the gun driven in the hands, on foot
    int hand = 1;             // the gun hand
    bool twoHanded = false;   // the support hand holds the gun
    bool gunstock = false;    // Gunstock calibration places the gun
    bool adsNow = false;      // ADS from alignment says aligned
    float ctrlPos[3] = {};    // the weapon controller's origin (character frame, as the targets are now)
    float ctrlRot[4] = {0, 0, 0, 1};
    float pivot[3] = {};      // the weapon hand's wrist target (the kick turns about it)
    bool gunValid = false;    // gunQ = the gun's rotation as last drawn (character frame): its +X right, +Y barrel, +Z up
    float gunQ[4] = {0, 0, 0, 1};
};
// false: nothing to apply (T = identity). Else out: T, p' = q * p + p, rot' = q * rot (character frame).
bool Step(const StepIn& in, float outP[3], float outQ[4]);

} // namespace bpvr::weaponfeel
