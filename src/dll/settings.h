#pragma once
// Settings: live values, edited in the SteamVR dashboard tab ("Breakpoint VR") and saved to bpvr_settings.ini next to
// the DLL on every change (the ini only stores what the tab sets -- no ini-only settings). Laid out by column:
//   LEFT   - technical (rendering, alternating eye, game effects, gates, log)
//   CENTRE - body
//   RIGHT  - weapon profiles and settings that change the game while playing
// Plain values read on several threads; a torn read can't happen for these sizes on x64.
// CLEANUP (2026-11-26): the concluded tests and diagnostics went -- the AER tests, the draw walker and its frame
// stats, the GPU occlusion shader swap, the TAA jitter and 2-row workarounds, the wide game camera, "second view
// primary" / "first-time setup" toggles (both now always as tested), the skeleton search button and the IK render test.

namespace bpvr::settings {

// ---- LEFT: technical ----
inline bool kStereo = true;                // engine two-view stereo (off: the game flat on the headset screen)
inline float kRenderScale = 1.5f;          // render buffer vs window (windowed); the dashboard value, used from the next launch
inline float gActiveRenderScale = 1.5f;    // the scale in effect: kRenderScale as loaded at startup (live changes broke the
                                           // engine's sizes: wrong eye offset, slow; 2026-11-25)
inline int kProjectionMode = 0;            // 0 centred + crop; 1 off-centre up/down only (both eyes share it, so the
                                           // right eye stays inside the left eye's occlusion buffer); 2 off-centre both
                                           // axes (live 2026-11-25, two-view: right eye's outer edge occlusion-culled)
inline bool kSunTileFix = true;            // the sun-lighting tile classification's tile frustum offset corrected to the eye's
                                           // off-centre frustum (suntiles.cpp; mode 2's shadow box / light leak). AER only.
                                           // Live 2026-11-27: the game writes the centred offset; corrected, the leak went
inline bool kSubmitWithPose = true;        // stamp each frame with the head pose it was rendered for
inline int kRenderPoseLagFrames = 1;       // frames between the game's frame callback and the Present that shows it
inline float kIpdOffsetMm = 0.0f;          // mm added to the headset's IPD (half outward on each eye; negative = closer)
// Alternating eye (AER) and what it depends on.
inline bool kAlternatingEye = false;       // alternating-eye rendering: one eye per frame (the other view skipped, view
                                           // +0x92), pairs sharing one head pose published together (stereo.cpp)
inline bool kWaitForGpuReadbacks = true;   // the game's do-not-wait GPU readbacks (Map READ on the immediate context) wait
                                           // for the GPU instead of coming back "still drawing" and being skipped. Fixes
                                           // the AER pop-in (live 2026-11-26, no fps cost seen; readback.cpp)
inline bool kTaaPerEyeHistory = true;      // each eye its own TAA history, previous camera and ping-pong in the game's one
                                           // TAA object (taa.cpp); off: the eyes share it as the game does (ghosting)
// Game effects the in-game menu can't switch off (game.h GAME EFFECTS). On = the game's own setting, off = forced off.
inline bool kAntiAliasing = true;          // off: the AA flag, Temporal Injection and the TAA jitter, all off
inline bool kReflections = true;           // screen-space reflections (the menu's lowest quality still has them on)
inline bool kLensFlare = false;            // lens flare (not in the menu)
inline bool kGlobalIllumination = true;    // global illumination (not in the menu; off = 0, logged presets show its scale)
inline bool kVolumetricFog = true;         // volumetric fog (the menu's lowest still has it): off = 0
inline bool kScreenSpaceShadows = true;    // screen-space shadows (live: the right eye got them wrong, dark patches)
// Gates.
inline float kGateOnSeconds = 1.0f;        // player camera active this long before stereo starts
inline float kGateOffSeconds = 1.5f;       // and inactive this long before it stops
inline int kLoadingAfterMs = 250;          // camera / frame stopped this long = loading (flat screen)
inline float kMenuStereoDelay = 1.5f;     // s after a back menu closes before stereo returns (its effects fade out first)
inline bool kFlatOnMenuPage = true;        // flat while any menu page is up (shop, bivouac, NPC dialog; game.h MENU PAGES)
inline bool kFlatAtWindowSize = true;      // while flat, the main view renders only the top-left 1 / render scale of the
                                           // output (the window's size) and the headset screen shows that (stereo.cpp)
inline float kFrameCallbackFallbackSeconds = 3.0f; // (fixed, not a setting) frame callback never ran: drive the views from
                                                   // Present after this
// Log.
inline int kLogLevel = 1;                  // log.h LOG LEVEL: 0 errors, 1 events (default), 2 everything (periodic stats)

// ---- CENTRE: body ----
inline bool kFirstPerson = true;           // eyes at the player's head (game camera until the skeleton is found)
inline int kHeadBone = -1;                 // -1: the auto head point (centroid of the head cluster, logged); else this bone
inline float kEyeForwardCm = 8.0f;         // cm from the head point toward where the view faces (horizontal; 2026-11-29: was m)
inline float kEyeUpCm = 7.0f;              // cm up from the head point
inline float kNearClip = 0.0f;             // m, the eyes' near clip plane (0 = the game camera's): close enough to show
                                           // the hat brim / glasses from inside the head (stereo.cpp NEAR CLIP)
inline bool kPositionalHead = true;        // head movement moves the camera (relative to the recentre point)
// HEAD BASE (2026-11-29, user: "recentering doesn't put the camera in the same position every time"): the height the
// positional head counts from = this standing eye height above the floor (SteamVR's standing space), not the
// headset's height at the recenter; recenter then only takes the facing and the spot on the floor. 0 = the recenter's.
inline float kStandingHeightCm = 0.0f;
inline char gStandingNote[72] = "set it standing straight";
// ADS HEAD HOLD (2026-11-29, user: in ADS "the camera appears to move down and to the right while the rifle stays up"):
// the game's ADS animation drops the head onto the stock; while the game is in ADS the head point keeps its place on
// the body from just before (stereo.cpp HeadAnchor), and eases back after.
inline bool kAdsHoldHead = true;
inline bool kHeadRotationFromAnimation = false; // the head bone's animated turn (vs its neutral, learned standing
                                                // still) layered over the headset's rotation (game.cpp HEAD ROTATION)
inline float kHeadRotationStrength = 1.0f; // how much of that turn: 0 none, 1 all of it
// Head look (2026-11-27).
// Neck (2026-11-28, user: "the head is inherently slightly tilted downwards"): the head mesh turned by this, degrees,
// about the character's right (pitch, + up), up (yaw, + left) and forward (roll, + right ear down). Rotation only:
// the eye offset does the position (game.cpp BODY OFFSETS).
inline float kNeckPitchDeg = 0.0f, kNeckYawDeg = 0.0f, kNeckRollDeg = 0.0f;
inline bool kHeadBaseFromBindPose = true; // (2026-11-29) the head lock's neutral = the head in the reference pose, not
                                          // the animated head at the recenter (the idle's nod; game.cpp HEAD BASE)
inline bool kHeadFollowsHeadset = false;   // the character's Head bone turned to where the headset looks (game.cpp
                                           // HeadLock; also the test of writing the pose for the arm IK)
inline float kHeadLookMaxDeg = 80.0f;      // cap on that turn away from the body's facing
// Arm IK (2026-11-28): the hands to the controllers, two-bone IK in the pose right after the graph (game.cpp POSE EDITS).
inline bool kArmIk = false;                // arms follow the controllers (the gun rides Prop_RightHand)
inline int kIkHandBone[2] = {-1, -1};      // the IK's end bone per side (left, right): -1 = LeftHand / RightHand by name;
                                           // the chain is it, its parent and its grandparent
inline char gIkHandNote[2][72] = {"-1 = LeftHand", "-1 = RightHand"}; // live notes (game thread)
inline bool kWeaponToController = false;   // the gun follows Prop_RightHand (game.cpp GUN ATTACHMENT); without the arm IK
                                           // Prop_RightHand also goes to the weapon hand's controller (game.cpp WEAPON SOCKET)
inline bool kGunUseGrip = true;            // (2026-11-29) the gun held by its grip bone wb-HandRight on the IK'd hand bone (the
                                           // weapon hand's RightHand / LeftHand); off: its root on Prop_RightHand
// (2026-12-02: the index settings "attach to bone" (400) and "while the game holds it on bone" (460) were removed: gear
// such as NVGs shifts bone indices. Prop_RightHand by name, the in-hand weapon bone by its hash, game.cpp.)
inline float kGunOffsetCm[3] = {0.0f, 0.0f, 0.0f}; // the gun moved along its own X right / Y forward / Z up (with the grip; else the bone's axes), cm
inline float kGunRotDeg[3] = {0.0f, 0.0f, 0.0f};   // and turned about its own X / Y / Z (with the grip: about the grip), degrees
// VR AIM (2026-11-29; game.cpp VR AIM): the shots leave the gun's wb-Muzzle along its barrel (the player's shot
// provider delegate wrapped), not from the muzzle toward the camera's crosshair.
inline bool kAimFromGun = true;
inline char gAimNote[72] = "draw a gun";
inline bool kNoSpread = true;             // (2026-11-29) game setting 0x3b kept at 0: the per-bullet camera spread / convergence
                                           // skipped (game.cpp NO SPREAD)
inline bool kNoRecoil = true;             // the recoil's kick (GRB.exe+36E0620, written into the aim angles) cleared each frame
// SKIP RAISE (2026-11-29; game.cpp HookedPoint): from a fire pull / an ADS press until the shot / the ADS state, the
// player's animation graph is stepped this many extra times per frame, so the shouldering plays out at once. 0 = off.
inline int kRaiseFastForward = 6;
// THIRD PERSON (planned; user 2026-12-02: "any first person specific settings need to be toggled off en masse when
// that is enabled ... even [those] not shown in our settings table"). Every first-person-only behaviour checks
// FirstPersonFeatures(); the future 3rd person mode's toggle sets kThirdPersonMode. Not in the dashboard until that mode
// exists. Gated so far: FIRE READY AT THE PULL (game.cpp FIRE ACTION; always on in first person, no setting), HOLD ROOT
// WHILE FIRING (kHoldRootWhileFiring).
// RULE (user 2026-12-02: settings turned off must stay off when switching back): the gate NEVER writes a setting.
// Each first-person feature tests `setting && FirstPersonFeatures()` where it runs, so 3rd person only masks them;
// turning it off again gives back exactly the user's own choices (nothing saved, nothing restored, nothing to drift).
inline bool kThirdPersonMode = false;
inline bool FirstPersonFeatures() { return !kThirdPersonMode; }
// WHOLE BODY INTO THE MODEL POSE (2026-11-29; game.cpp): at the last stage our whole pose goes into the model-space
// pose [owner+0x200], where the game blends its raise / ADS transitions; off = only the head / arm / gun subtrees.
inline bool kModelPoseWhole = true;
// HIPS HEIGHT ONLY (2026-11-29; game.cpp ANIMATION OFF): with Root kept, the torso's hip bone keeps only its animated
// height (crouch / prone); its sway, lean and turn come from the reference pose, so the torso stops riding them.
inline bool kHipsHeightOnly = true;
// HOLD ROOT WHILE FIRING (2026-12-02; game.cpp ANIMATION OFF): the root bone (never replaced by Animation off) keeps its
// value from just before while firing / aiming and 1.5 s after: hip fire shifts the whole body back and turns it right
// through it. First person only (FirstPersonFeatures).
inline bool kHoldRootWhileFiring = true;
// ADS FROM ALIGNMENT (2026-11-29; game.cpp): an eye lined up with the gun's sight line holds the game's ADS (LT).
inline bool kAdsFromAlignment = true;
inline float kAdsSightHeightCm = 7.0f;     // the sight line above the bore (wb-Muzzle along the barrel), cm
inline float kAdsAlignCm = 4.0f;           // an eye this close to it = aligned (released past 1.5x), cm
inline bool kAdsKeepBody = true;           // the game's ADS body hide (mesh +0x58 bit 0x04) undone for the pieces shown
inline char gAdsNote[72] = "draw a gun";
inline char gWeaponNote[72] = "Prop_RightHand"; // live note (game thread)
// Hand offsets (2026-11-28, user: the hands sat at the controller's tip, not the palm): the wrist target moved from the
// controller's tracking origin (SteamVR's raw device pose) in the controller's own frame, cm, per hand (left, right):
// forward (along the controller), up, outward (away from the body: left -x, right +x). stereo.cpp ARM IK.
inline float kHandForwardCm[2] = {0.0f, 0.0f};
inline float kHandUpCm[2] = {0.0f, 0.0f};
inline float kHandOutCm[2] = {0.0f, 0.0f};
// Hand rotation (2026-11-29, fixed mapping as in MOHW / AvP; Calibrate hands removed): the controller -> hand bone
// rotation, about the controller's own axes, degrees: pitch (right axis), yaw (up axis), roll (forward axis). Saved.
inline float kHandPitchDeg[2] = {0.0f, 0.0f};
inline float kHandYawDeg[2] = {0.0f, 0.0f};
inline float kHandRollDeg[2] = {0.0f, 0.0f};
// BODY OFFSETS (2026-11-28, user: "recreate the body offsets from both AVPVR and MOHWVR"; game.cpp BODY OFFSETS). In
// the character's frame. MOHW: body right / up / forward from the view (the eyes stay where they are). AvP: torso
// turn from the stomach, each shoulder outward / up / forward.
inline float kBodyRight = 0.0f, kBodyUp = 0.0f, kBodyForward = 0.0f; // m
inline float kTorsoTurnDeg = 0.0f;                                   // + turns the chest left
inline float kShoulderOutCm[2] = {0.0f, 0.0f};                       // (left, right) away from the body
inline float kShoulderUpCm[2] = {0.0f, 0.0f};
inline float kShoulderForwardCm[2] = {0.0f, 0.0f};
inline bool kLeftHanded = false;           // weapon hand: RT on this hand's trigger, LT on the other
// Skeleton tools (2026-11-27, user: "I need to be able to test this manually"; game.cpp SKELETON TOOLS, skelview.cpp).
inline int kPoseSource = -1;               // the pose the eyes follow: -1 the animation graph's ([owner+0x1F8]); 0.. the
                                           // poses of the player's skeleton found on the owner / component / pool
inline bool kSkeletonViewer = false;       // the live skeleton viewer on the left controller
// BODY MESH HIDE (2026-11-29, the ADS diff: aiming sets bit 0x04 of [component+0x58] on every body mesh piece; game.cpp
// MESH HIDE): the player's mesh components (vtable GRB.exe+45E2BD0) in their order on the entity, hidden all at once
// or one by one (kMeshShown: lit = shown).
constexpr int kMeshPieces = 32;
inline bool kHideBodyAll = false;
inline bool kMeshShown[kMeshPieces] = {true, true, true, true, true, true, true, true, true, true, true, true, true, true, true, true,
                                       true, true, true, true, true, true, true, true, true, true, true, true, true, true, true, true};
inline char gMeshNote[48] = "";            // live: how many pieces the player has
inline bool kAnimationOff = false;         // (2026-11-28, user: "0 all bone animation so we can peel back the layers") every
                                           // bone but the root = the skeleton's static reference pose [owner+0x1F0], at each
                                           // edit point, under our edits (game.cpp ANIMATION OFF)
// Parts that keep their animation while Animation off is on (game.cpp BODY PARTS): 0 root, hips and the other rigs,
// 1 legs, 2 torso (spine, chest), 3 neck and head, 4 face, 5 left arm, 6 right arm, 7 gear and weapon bones, 8 / 9 the
// left / right fingers (the hand bone's descendants but Prop_*Hand: the grip pose, the IK keeps the hand itself).
constexpr int kBodyParts = 10;
inline bool kAnimKeep[kBodyParts] = {};
inline char gPoseSourceNote[72] = "-1 = graph output";  // live notes, written by the game thread
inline char gHeadBoneNote[72] = "-1 = auto";

// ---- RIGHT: weapons and in-game ----
inline bool kThumbrestBumpers = true;      // thumbrest double tap = LB (left) / RB (right)
inline bool kGripDoubleTapBumpers = true;  // grip double tap = LB / RB, only on controllers without a thumbrest
inline bool kBothRestsStart = true;        // both thumbrests held together = Start
inline float kBothRestsSeconds = 0.6f;     // how long
inline float kStickFullDeflection = 0.92f; // VR stick travel that counts as full
inline float kTurnSmoothingMs = 34.0f;    // (2026-11-29) the game's yaw low-passed for the view and the hands, ms time constant
                                           // (stereo.cpp TURN SMOOTHING; MOHW VR's filter); 0 = off

// ---- The table the dashboard tab draws ----
enum class Column
{
    Technical,
    Body,
    Weapons,
};
enum class Kind
{
    Toggle,
    Int,
    Float,
    Button, // an action, no value
};
struct Entry
{
    const char* key;   // ini key
    const char* group; // heading in its column
    const char* label;
    Column column;
    Kind kind;
    void* value;       // bool* / int* / float*; Button: unused
    float min, max, step;
    int decimals;
    const char* unit;
    const char* note;  // shown dimmed after the value, or nullptr
    int grid = 0;      // Toggle only, > 0: drawn as one cell of a grid this many cells wide, the label on the button (lit = on);
                       // consecutive grid toggles fill the rows
    int bigStep = 10;  // Int / Float: the outer buttons step by this many steps (the inner by one)
};
int EntryCount();
const Entry& EntryAt(int i);
float ValueOf(const Entry& e);
// Steps a setting (toggles flip) and saves the ini. Buttons run their action.
void Adjust(int i, int steps);
void Load(); // once at start, before anything reads a setting
// DllMain, before the game reads its own GRB.ini: a [Quality And Performance] Supersampling above 1.00 (only the
// mod's removed setting ever wrote one; the menu stops at 100%) goes back to 1.00. A value <= 1 is the game's own.
void PatchGameIni();
const char* PatchGameIniNote(); // what PatchGameIni did, for the log (it can't log itself)

// Button actions, consumed by whoever handles them.
bool ConsumeRecenterButton();
bool ConsumeStandingHeightButton(); // "Set standing height" (stereo path)
void SaveNow();                     // writes bpvr_settings.ini (a value set by code, not the dashboard)
bool ConsumeBoneListButton(); // "Write bone list" (game thread)
bool BoneListPending();       // pressed, not yet written
bool ConsumeMeshListButton();       // "Write mesh list" (game thread)

} // namespace bpvr::settings
