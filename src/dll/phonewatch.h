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
};
bool Wanted();               // anything to do this frame (off: a few setting reads)
void Step(const GameCtx& c);

// ---- hudsrc.cpp PromptFrame (game thread): while the watch is on the prompts are read and merged; each verb is noted ----
bool WantsPrompts();
void NotePrompt(const char* verb, uint32_t id);

// ---- game.cpp, the point-6 drive (HookedPoint after ApplyPoseEdits(6) -- an animation worker; g_ikMutex not held) ----
enum DriveMode : int
{
    kDriveNone = 0,
    kDriveFront = 1,   // in front of the head: off = metres in the head's frame (x right, y forward, z up)
    kDriveForearm = 2, // onto the forearm `anchor`, 70% of the way to its hand `anchor2`, off in the forearm's frame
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
} // namespace bpvr::game
