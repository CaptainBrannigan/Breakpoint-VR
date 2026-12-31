#pragma once
// PHONE WATCH + HAND ITEM BROWSER (phonewatch.cpp; 2026-12-19, user: "Build the phone watch, ideally I'd like to be able to move
// through the array of hidden meshes and identify them one by one").
//
// The intel INVESTIGATE animation shows a phone. The mesh list (bpvr_meshes.txt) has ~41 entities hanging on the animated owner's
// prop bones while the hands are empty (25 on Prop_RightHand 53135E44, 16 on Prop_LeftHand 85562B5C, 1 on bone 409 6B3728DA):
// pooled hand items, all with mesh flags 0x00A1 -- what keeps them invisible is not known. Two diagnostics, data reads and heap
// writes only (no game call, no write into GRB.exe's image, no inline hook):
//  - PHONE WATCH (Diagnostics "Phone watch (log)" + "arm now"): arms on the prompt INVESTIGATE (hudsrc.cpp's merged verbs) or the
//    button; a worker thread lists every type-1 / type-2 link to the owner's / the player's handle (the mesh list's scan), the
//    hand props' components get the RELOAD TRACE's logging vtable copies (heap vptr swaps, put back at the end), every entity /
//    link / component / handle record / render node / resource object is read each frame; 2 s of noise learning; the WINDOW
//    opens on the X press or a new non-noise action class and closes 3 s after that action ends (15 s at most): each change of a
//    steady int dword, NEW links (fast passes over the links' regions every ~5 ms for 2 s, the whole memory once at +1 s), new
//    player pieces, the action object's pointers resolved, the props' positions against the hands, the traced slot calls; then
//    a candidate by score, the AFTER lines and bpvr_phone_watch.txt (baseline / mid / after). Lines "phone watch: ...".
//  - HAND ITEM BROWSER ("Hand item" 0 none / 1..N, "Hand item: show method", "Hand item: bring it in front of me", "Write hand
//    item list"): steps through the hand items one by one; only the SELECTED item is touched, everything put back on a change.
//  - T1..T4 (3 s each, on the watch's candidate, else the browser's item): show by the learnt field; drive its bone onto the off
//    forearm at point 6; its link's local offset +10 cm; its link re-pointed to a spare prop bone (driven onto the forearm).
// Everything is off by default and costs one setting / atomic read where it hooks in while off.

#include <cstdint>

namespace bpvr::phonewatch {

constexpr int kMaxActions = 32;
constexpr int kBoneSlots = 10;

// ---- game.cpp -> here (game thread: HudScaleFrame, after MeshHideStep / the action watch / the headgear trace) ----
struct Action
{
    uintptr_t action = 0;
    uint32_t cls = 0;              // GRB.exe offset of its vtable
    unsigned long long since = 0;  // GetTickCount64 when the action watch first saw it
};
struct GameCtx
{
    uintptr_t entity = 0;       // the local player entity (vtable GRB.exe+46A1368), 0 none
    uintptr_t owner = 0;        // its animated owner (the pose edits' g_ik.owner), 0 not known
    uintptr_t ownerHandle = 0;  // the handle record attachments to the owner point at (the gun link's +0x18: a weapon drawn once)
    uintptr_t playerHandle = 0; // the player entity's own handle record (player manager +0x298)
    uintptr_t gunEnt = 0;       // the current weapon's entity (left out of the hand items)
    int actionN = 0;
    Action actions[kMaxActions]; // ACTION WATCH's running list (read this frame)
    unsigned short pad = 0;     // the pad buttons the game was given (XINPUT_GAMEPAD_*)
    int menuPage = 0;
    int weaponHand = 1;         // settings::gWeaponHand (0 left, 1 right)
    // (2026-12-23, PHONE: GAME'S OWN SHOW; user: "Leave the phone visible, and the screen, after we verify the phone is showing"):
    // on foot = no vehicle / seat, no scene, conversation or cutscene (game.cpp SceneFrameActive) -- the phone is hidden elsewhere
    bool onFoot = true;
    // (2026-12-23 later, review PHONE 7) game.cpp RemoteCameraOn(): the camera held by a drone / remote view (last frame's verdict) --
    // "the game hid the phone by itself" is never answered with a re-show then
    bool remoteCam = false;
};
bool Wanted();               // anything to do this frame (off: a few setting reads; on while our game-call show is in force or
                             // the game holds the phone -- 2026-12-23 later, review PHONE 4)
void Step(const GameCtx& c); // (it makes NO game call: the phone's SetHidden calls are only WANTED here -- GameCalls makes them)
// (2026-12-23 later, review PHONE 5) stereo.cpp HookSlot10, right after FrameUpdate returned (the game's own frame callback: the game
// thread, g_stateMutex and g_ikMutex released, no lock of ours held; never the Present path), as hudsrc::GameCalls: the phone
// screen's SetHidden / 11BB590 calls Step asked for (the phone re-validated live first). Idle: one atomic exchange.
void GameCalls();
// (2026-12-23, PHONE WATCH V2 ENDS; the 17:47 run was quit before it wrote anything) dllmain.cpp's DLL_PROCESS_DETACH at the
// process's exit (every other thread gone): an armed phone watch v2 writes its summary + LEARNT lines to bpvr_phone_watch2.txt in
// place -- no thread, no lock waited on, nothing to bpvr.log.
void OnProcessExit();

// ---- hudsrc.cpp PromptFrame (game thread): while the watch is on the prompts are read and merged; each verb is noted ----
bool WantsPrompts();
void NotePrompt(const char* verb, uint32_t id);

// ---- game.cpp, the point-6 drive (HookedPoint after ApplyPoseEdits(6) -- an animation worker; g_ikMutex not held) ----
enum DriveMode : int
{
    kDriveNone = 0,
    kDriveFront = 1,   // in front of the head: off = metres in the head's frame (x right, y forward, z up)
    kDriveForearm = 2, // onto the forearm `anchor`, 70% of the way to its hand `anchor2`, off in the forearm's frame
    // PHONE SCREEN (2026-12-23): the controller of side `anchor` (0 left, 1 right; IkShared::target[].ctrlPos / ctrlRot, character
    // frame, rig axes) x (off, offQ) -- position AND rotation (the wrist screen's pose x the phone's calibration, phonewatch.cpp).
    // (2026-12-23, PHONE RIDES THE FOREARM: with settings::kPhoneForearmTwist and a fresh holder, game.cpp puts the controller x its
    // forearm-twist offset first -- ForearmTwistPoint6 -- the frame vrhud puts the screen on too)
    kDriveCtrl = 3,
    // CHEST ATAK (2026-12-30; settings.h kVrHudWristPlace 1): the chest screen -- game.cpp's chest mount at this point 6 (the hinge on
    // the chest bone, the chest's frame) x vrhud::ChestScreenOffset at the flip angle now -- x (off, offQ): the phone calibration in
    // the screen's own frame (rig: x right, y into the screen, z up). anchor unused.
    kDriveChest = 4,
};
struct DriveReq
{
    unsigned long long id = 0;
    uintptr_t owner = 0, ent = 0; // the skeleton's owner; the entity whose node is measured at the callback
    int bone = -1;                // the bone written (the item's link bone, or T4's spare)
    uint32_t hash = 0;            // its skeleton hash (checked against the live skeleton)
    int mode = kDriveNone;
    int anchor = -1, anchor2 = -1;
    float off[3] = {};
    float offQ[4] = {0.0f, 0.0f, 0.0f, 1.0f}; // (kDriveCtrl: the rotation in the controller's frame)
};
bool DriveActive(); // (one atomic read)
bool DriveWanted(DriveReq* out);
// ---- game.cpp frame callback (IkFrame, g_ikMutex held) ----
int BonesWanted(int out[kBoneSlots]);                          // the bone indices whose world positions are wanted (0: none)
void SetBones(const int* bones, const double (*world)[3], int n); // their world positions this callback
void DriveMeasured(unsigned long long id, double nodeToTargetM, bool held); // the driven entity's node vs our bone, before the put-back

// ---- game.cpp RtSlotHit (any thread): a call on an object on the logging vtable copy; arg = its second argument (rdx) ----
bool SlotHookOn(); // (one atomic read)
void SlotCall(uintptr_t self, uint32_t slot, uintptr_t orig, uintptr_t ret, uintptr_t arg);

} // namespace bpvr::phonewatch

namespace bpvr::game {
// PHONE WATCH bridges into game.cpp's own machinery (defined there, outside its anonymous namespace). Any thread unless noted.
bool PwReadVt(uintptr_t obj, uintptr_t* vt);         // ReadVt: the game's own vtable through our logging copies
int PwRtTrace(uintptr_t obj, const char* label);     // 2 put on the logging copy now, 1 already on a copy (left as it is),
                                                     // 0 left alone (unreadable / another hook's copy), -1 the stub budget is out
int PwRtUntrace(const uintptr_t* objs, int n);       // those still on a logging copy back on the game's vtable (how many)
int PwRtWalk(uintptr_t* out, int max);               // this thread's call stack (RtWalk)
// (2026-12-23, PHONE: GAME'S OWN SHOW; user: "allow the call") the game's own entity setters, GAME THREAD ONLY (phonewatch::GameCalls,
// from the frame callback after FrameUpdate with no lock of ours held -- 2026-12-23 later, review PHONE 5; was phonewatch::Step):
// which 0 = SetHidden GRB.exe+11BB510(entity, hidden), 1 = GRB.exe+11BB590(entity, hidden) (+0xB0 bit 16, hidden through the parent).
// Checked each call: not a Present-driven frame, both functions' 32 first bytes = the analysed build (once), the entity's vtable
// GRB.exe+46A1368; __try (a fault: off for the session). 1 called, 0 not now (try again next frame), -1 refused (*why says why).
int PwCallHidden(int which, uintptr_t entity, bool hidden, const char** why);
} // namespace bpvr::game
