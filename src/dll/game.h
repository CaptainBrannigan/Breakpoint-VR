#pragma once
// GRB.exe: module base, build check, guarded memory reads, the "player camera active" gate, and the engine functions
// the stereo path calls. Offsets are GRB.exe+X (FUNCTION_MAP.md); nothing here patches game code.

#include <cstdint>
#include <vector>

#include "vk_rva_table.h" // (needs Base(), declared below: the header declares it again)

namespace bpvr::vr {
struct ScopeStamp;
}

namespace bpvr::game {

// Offsets (RVA from GRB.exe's base).
constexpr uintptr_t kCamSys = 0x5A61578;         // [ ]+0x68 = main render view
constexpr uintptr_t kCamMan = 0x5A65B68;         // [ ]+0x5C = camera mode (3 gameplay, 8 photo mode)
constexpr uintptr_t kPlayerMgr = 0x5B5F4E8;      // [ ]+0x298 = local player handle
constexpr uintptr_t kMainOutput = 0x59B8340;     // the window output (view list +0x18, count u16 +0x22)
constexpr uintptr_t kFrameCallbackObject = 0x597FB20; // static object; its vtable slot +0x10 runs every frame sync
constexpr uintptr_t kViewTypeInfo = 0x611C10;    // returns the view type info
constexpr uintptr_t kCreateObject = 0x214140;    // (owner, placement, typeInfo) -> object
constexpr uintptr_t kAddView = 0x603FD0;         // (output, view)
constexpr uintptr_t kSetCamera = 0x61FE80;       // (view, &handle)
constexpr uintptr_t kUpdateMatrices = 0x623F00;  // (view)
constexpr uintptr_t kReturnFalseStub = 0x82460;  // xor al,al; ret -- the callback object's slot +0x10 today
constexpr uintptr_t kOutputSetRect = 0x61F750;   // (output, float rect[4] = {x, y, w, h})

// View fields.
constexpr uintptr_t kViewMode = 0x10;      // int, 4 = custom rectangle
constexpr uintptr_t kViewHandle = 0x18;    // camera entity handle
constexpr uintptr_t kViewFollow = 0x28;    // view to copy the pose from
constexpr uintptr_t kViewNearFarFov = 0x30; // 0x18 bytes: near, far, .., aspect scale, .., vFOV
constexpr uintptr_t kViewAspectScale = 0x38; // float, multiplies the viewport's width / height in the projection
constexpr uintptr_t kViewVFov = 0x44;      // radians
constexpr uintptr_t kViewOffCenter = 0x48; // 2 floats: the projection's off-centre x / y terms, (r+l)/(r-l), (t+b)/(t-b)
constexpr uintptr_t kViewMinAspect = 0xACC; // float, default 16:9: a narrower viewport gets its vertical FOV widened
constexpr uintptr_t kViewPrimary = 0x90;   // byte
constexpr uintptr_t kViewRect = 0xA4;      // x, y, w, h floats 0..1
constexpr uintptr_t kViewPixelRect = 0xC4; // x, y, w, h floats
constexpr uintptr_t kViewPose = 0xE0;      // position 4 doubles, rows right/forward/up float4 at +0x20/+0x30/+0x40
constexpr uintptr_t kViewPose2 = 0x130;    // second copy, same layout
constexpr uintptr_t kViewSkip = 0x92;      // byte: the render loop skips the view (GRB.exe+71CE30)
constexpr uintptr_t kViewOutput = 0xA30;
constexpr uintptr_t kOutputScene = 0x30;   // [ ]+0x1B4 = viewport mode the views take
constexpr uintptr_t kOutputViews = 0x18;
constexpr uintptr_t kOutputCapacity = 0x20; // low 14 bits
constexpr uintptr_t kOutputCount = 0x22;    // u16
constexpr uintptr_t kOutputSize = 0x10;     // width, height floats

uintptr_t Base();
// Checks the engine functions' first bytes against the build the offsets come from. Logs and returns false if any
// differ: nothing that calls into the game may run then.
bool VerifyBuild();

// Guarded reads / writes (an unmapped address returns false instead of crashing).
bool ReadBytes(uintptr_t address, void* out, size_t size);
bool WriteBytes(uintptr_t address, const void* data, size_t size);
template <typename T> bool Read(uintptr_t address, T* out) { return ReadBytes(address, out, sizeof(T)); }
template <typename T> bool Write(uintptr_t address, const T& v) { return WriteBytes(address, &v, sizeof(T)); }
// PHOENIX HUD CENSUS (2026-12-23, phoenixcensus.cpp): the HUD watch's UI string reader (FindUiStrings') -- a printable ASCII or
// UTF-16 string of at least 4 characters at p, guarded reads only.
bool UiStringAt(uintptr_t p, char* out, size_t n);
// RB WHEEL DETECTION (2026-12-23, hudcap.cpp; user: "RB Menu is still not appearing on the wrist screen"): the input contexts the
// game has pushed now (game.cpp PushedInputContexts: the input manager's layers, reads only, the game thread) -- ids with their
// layer, bottom layer first; the count, -1 = no input manager, -2 = busy (a writer holds its lock).
int InputContextsPushed(int* ids, int* layers, int max);

struct GateInputs
{
    bool valid = false;     // the globals were readable
    int cameraMode = -1;
    uintptr_t localPlayer = 0;
    uintptr_t mainView = 0;
    uintptr_t mainOutput = 0;
    int viewCount = 0;
};
GateInputs ReadGate();
// Gameplay camera: camera mode 3, a local player, the main view on the main output.
bool IsPlayerCameraActive(const GateInputs& g);
// PLAYER IDENTITY (game.cpp, 2026-12-10): every frame from the gate; logs each change of the local player (load, death /
// respawn, co-op) with a generation count, checks its class, and has the skeleton found again for a new one.
void PlayerIdentityFrame(const GateInputs& g);
unsigned PlayerGeneration();

// Engine calls. Game thread only (the frame callback).
uintptr_t CreateView();
void AddView(uintptr_t output, uintptr_t view);
void SetCamera(uintptr_t view, uintptr_t handleAddress);
void UpdateMatrices(uintptr_t view);
// The output's size (GRB.exe+61F750, rect {0, 0, w, h}); it also recomputes every view's pixel rectangle.
void SetOutputSize(uintptr_t output, float width, float height);

// ---- Skeleton pose (2026-11-24, from the animation graph's GetGlobalBoneTransform, GRB.exe+AE1640) ----
// Pose object: origin 3 doubles at +0x00, rotation quaternion (x, y, z, w) at +0x20, flags +0x9C, bones at +0x248
// (Anvil array: count u16 at +0x252), 0x20 bytes each: position float4, rotation quaternion.
// Flags bit 26 = a GLOBAL pose: its bones are world positions already and its origin stays 0. Otherwise world =
// origin + rotation * bone (GRB.exe+A9FF70). An animation instance keeps a local and a global pose at +0x08 / +0x10
// and converts between them (GRB.exe+AE2020, GRB.exe+AE2EB0).
// LIVE (2026-11-24): every pose in the player's components had origin 0 (global poses), so the search scores each
// candidate by where its bones are: the player's body has nearly all of them in a cylinder around the player's
// position, at least 1 m tall. (The origin-near-the-player pose the old search took, 62 bones, 0.85-1.47 m away and
// moving while the player stood still, is most likely the held weapon.)
constexpr uintptr_t kGlobalBoneTransform = 0xA9FF70; // (pose, bone, float pos[4], float rot[4])
constexpr uintptr_t kPoseFlags = 0x9C;
constexpr uintptr_t kPoseBones = 0x248;
constexpr uintptr_t kPoseBoneCount = 0x252;
// LIVE (second run, 2026-11-24): the components held no pose 1.6 s after the load; the memory scan found a LOCAL pose
// (205 bones, origin exactly at the player) whose bones are parent-relative -- heights -1.07..1.64 m, only two
// root-level helper bones near the head (bone 53 at 1.64 m), so the eyes sat at a fixed height and didn't follow the
// head. The local -> global conversion GRB.exe+AB9800(local, global, lod) walks the skeleton at [local + 0x240]
// (bone count u16 +0x62, 16-byte bone records at +0x70). The animation instance that owns the local pose
// ([instance + 0x08] = local, [instance + 0x10] = global, u16 [instance + 0x510] = bone count) hands out an
// up-to-date global pose through GetGlobalPose GRB.exe+AE2EB0(instance), converting only when the local pose is dirty
// (flags bit 27). That's what the eyes follow now.
constexpr uintptr_t kAnimGetGlobalPose = 0xAE2EB0;
// THIRD VERSION (2026-11-25, fifth test: the proximity scan latched onto a 1403-entry block that wasn't a pose and put
// the eyes at a hand): structural. Player entity -> components -> animation owner ([owner+0x228] = pose pool: +0x08
// skeleton (bone count u16 +0x62), +0x18 16-byte entries with the pose at +0x08, count u16 +0x22; poses made by
// GRB.exe+A81C20) -> animation instance ([+0x00] = owner, [+0x08] = local pose, u16 [+0x510] = bone count) ->
// GetGlobalPose. The body test on the global pose only chooses among the player's own skeletons.
struct PlayerSkeleton
{
    uintptr_t entity = 0;
    struct Ref
    {
        uintptr_t owner = 0, instance = 0, local = 0;
        int bones = 0;
    } refs[4]; // the player's skeletons with an instance, biggest first
    int refCount = 0;
};
// Game thread, every frame: the local player's skeleton if it's known and still valid. Otherwise it asks the
// background thread to search (at most every 10 s) and returns false. verbose: search again now, logging every
// candidate and the head choice. The search itself never runs on the game thread.
bool PlayerSkeletonFor(uintptr_t entity, PlayerSkeleton* out, bool verbose = false);
// Game thread, every frame: the head point in world space -- the centroid of the head cluster of the instance's
// global pose (GetGlobalPose), or bone `bone` alone when bone >= 0. *source describes where it came from (log).
bool PlayerHeadPoint(uintptr_t entity, int bone, double out[3], const char** source);
// FIRST PERSON HEAD BONE: the eyes' centre at the Head bone + its offset (headPos: the bone itself). readPose: read the
// player's pose for it (PlayerHeadPoint) -- false when this frame already did: a second read runs the frame callback twice.
bool HeadBoneEye(uintptr_t entity, double eye[3], double headPos[3] = nullptr, bool readPose = true);
bool HeadBoneWorldView(double pos[3], float rot[4]); // CUTSCENE HEAD VIEW: the Head bone, world, in view axes
// SCENE DOUBLE (game.cpp scenedouble, settings::kConversationSceneDouble, 2026-12-17): the stand-in the game plays a
// conversation on (it freezes the player and makes a double with the player's own pieces, no headgear). All game thread.
bool SceneDoubleHeadView(double pos[3], float rot[4]); // its Head, world, in view axes (once a frame; false: none found / not readable)
void SceneDoubleHideNow();                             // the eyes enter its head this frame: its head pieces hidden at once
void SceneDoubleStep(bool stereo);                     // HudScaleFrame, every frame: the search, the checks, the head hide
// SCENE HEAD FRAME (game.cpp SceneHeadFramePlace, 2026-12-15 batch 3): what placed the player's pose in the last read. In a
// scene / conversation / cutscene: the engine's own world transform of the pose's entity (the attachment node when the player
// is attached); in play: the entity's own +0x20 as before. Same thread as the pose read; false when none in the last 0.25 s.
struct SceneHeadFrame
{
    const char* source = "";   // (for the log)
    bool scene = false;        // the scene frame was asked for
    bool linked = false;       // the player entity is attached ([entity+0x10] set)
    bool poseHeaderOk = false; // poseHeader was read
    double frame[3] = {};      // where the bones were placed (the frame's origin)
    double entityOwn[3] = {};  // the entity's own +0x20
    double poseHeader[3] = {}; // [owner+0x200]'s header origin: the engine's placement at its last model-pose rebuild
};
bool LastSceneHeadFrame(SceneHeadFrame* out);
void SetHeadBoneIkTarget(const float deltaWorld[3], const float headRotWorld[4]); // HEAD BONE BODY IK: the headset pivot's movement, its rotation
void ResetHeadBoneIkNeutral();                                                    // (the recenter)
// HEAD BONE VIEW: the animated Head's world rotation (before the headset's turn); the chest's world yaw under it and
// whether the body is decoupled from the view (HEAD DIRECTION).
bool HeadBoneAnimRotation(float q[4], float* bodyYaw = nullptr, bool* decoupled = nullptr, int* baseKind = nullptr, float seatView[4] = nullptr, float frameRotUsed[4] = nullptr); // (baseKind: 0 animated head, 1 on foot decoupled, 2 the seat frame; frameRotUsed: the character rotation they were placed with)
bool HeadBoneFrameRotation(float q[4]); // (the character rotation this frame callback placed the Head bone with)
float HbAnimBoostShare(); // ACTION HEAD FRAME (2026-12-23): the full-animation boost's share now, 0..1 (0 when stale)
bool HeadBoneBodyYaw(float* yaw); // HEAD DIRECTION: the chest's world yaw, when decoupled -- the game camera is steered there
bool HeadBoneIkReach(float* metres); // BODY FOLLOWS (head bone): the head's horizontal reach in the body IK
// HEAD POSITION LAG + HEAD HEIGHT CHECK (2026-12-17; stereo.cpp, settings::kHbHeadPosLagFix): what the last head bone solve
// used and reached. The solve runs before the frame callback, so it used the target sent at the PREVIOUS callback -- moved on
// by the headset's own movement since (stereo::HeadIkNewest) when the lag fix is on.
struct HeadBoneIkSolve
{
    float deltaUsed[3] = {}; // the world head delta the solve used (SetHeadBoneIkTarget's, one callback old, + predicted)
    float pivotUsed[3] = {}; // the headset's head pivot (tracking space) that delta stands for (pivotOk: the lag fix's)
    bool pivotOk = false;
    float predicted = 0.0f;  // m the solve moved the sent target on by (the newest headset sample)
    bool newerSample = false; // the solve had a newer headset sample than the callback's
    // (2026-12-17 review, HAND REBASE) the move HeadIkNewest gave the target: deltaUsed less the sent delta, world, and the same
    // in the model's frame (through the solve's rotation; 0 off foot, where the solve zeroes the target). 0 with the fix off.
    float lagMove[3] = {};
    float lagMoveModel[3] = {};
    float achieved[3] = {};  // the solved Head bone less the animated one, world (turned by the solve's rotation)
    float dModel[3] = {};    // the target's offset in the model's frame (after REAL CROUCH; 0 in a seat)
    float drop = 0.0f;       // m the hips dropped (negative = rose: REAL CROUCH)
    float leanDeg = 0.0f;    // the spine's lean
    float miss = 0.0f;       // m between the solved head and its target
    bool onFoot = false;
    unsigned long long tick = 0;
};
bool HeadBoneIkLastSolve(HeadBoneIkSolve* out, unsigned maxAgeMs = 100); // false when no solve finished in the last maxAgeMs
void SetFollowStick(float stickX, float stickY); // BODY FOLLOWS (head bone): the walking input (game camera frame)
// SKELETON TOOLS (2026-11-27): what the skeleton viewer (skelview.cpp) draws, published by the game thread each frame
// while the viewer is on. Bones in the character's frame (model space: y forward, z up), from the pose the eyes
// follow (settings::kPoseSource).
struct SkeletonView
{
    bool valid = false;
    unsigned long long tick = 0;
    int bones = 0;
    std::vector<float> pos;        // 3 per bone
    std::vector<uint16_t> parents; // 0xFFFF = root
    std::vector<uint16_t> type;    // bone record word 4: high byte 01 centre, 02 left, 03 right, 04 face, 05+ helpers
    int source = -1, sources = 0;  // the pose source and how many were found
    char sourceLabel[96] = "";
    char boneLabel[160] = "";      // the head bone: chain and children
    int bone = -1;                 // (the old fixed head bone setting; -1 now: the named Head bone)
    int headTop = -1, headCount = 0;
    float eye[3] = {};             // the eye point (head point) in model space
    float point[3] = {};           // the traced point: the chosen bone, or the eye point when auto
    float turnDeg = 0.0f;          // the rotation bone's turn from its neutral (HEAD ROTATION FROM ANIMATION)
    int turnBone = -1;
    bool handValid[2] = {};        // ARM IK: the hand targets (left, right) in model space
    float hand[2][3] = {};
    struct Sample
    {
        unsigned long long tick;
        float y, z; // the traced point
    };
    static constexpr int kHistory = 600;
    Sample history[kHistory] = {};
    int historyCount = 0, historyNext = 0;
};
bool GetSkeletonView(SkeletonView* out); // any thread; false while nothing has been published
// HEAD ROTATION FROM ANIMATION (game.cpp): the head bone's animated rotation as a world-space delta from its neutral
// (learned standing still upright), from this frame's head point; false when none is fresh (0.25 s). Game thread.
bool HeadAnimationRotation(float q[4], float model[4] = nullptr); // model: the same turn in model space
// ARM IK (game.cpp POSE EDITS): both controllers in the world (x, y, z; rotation x, y, z, w with +Y forward, +Z up),
// set by the stereo path each frame. Game thread.
// WRIST AT THE CONTROLLER'S BASE: the wrist target in the controller's frame from its tracking origin (x right, y forward, z up; m).
void WristInController(int side, float out[3]);
void SetHandTargets(const bool valid[2], const double pos[2][3], const float rot[2][4]);
// HAND REBASE (2026-12-04): each hand as an offset from the raw head point stereo placed it from (world vector), so
// the game side rebuilds the targets from the head point of the frame it is computing (no frame of movement lag).
void SetHandHeadOffsets(const bool valid[2], const double rel[2][3]);
// ADS FROM ALIGNMENT (game.cpp): both eyes in the world this frame (stereo path, game thread), and whether an eye is
// lined up with the gun's sights now (any thread: the XInput hook holds LT while it is).
void SetEyeWorld(const double eyes[2][3]);
// SCOPE VIEW (game.cpp OPTICS): the optic's window and zero for the frame being stamped (stereo.cpp, game thread).
void ScopeForStamp(vr::ScopeStamp* out);
bool AdsWanted();
bool GameAdsOn(); // SCOPE RENDER (2026-12-24): the game's own ADS request is on (g_adsWant[0] == 1; data, any thread)
// WEAPON FEEL (2026-12-24, the game's own stats): the player's stat object ([statComp+0x48], the one StatHook wraps; 0 until
// MoveSpeedFrame has found it). An accessor only: the caller reads its stat table, nothing is called or written.
uintptr_t PlayerStatObject();
void RbPressed(); // SHOULDER SIDE: an RB press on the pad (hooks.cpp)
// CUSTOM MOVE SPEEDS (game.cpp): the left stick the game gets this poll (-1..1, relative to the view).
void SetMoveStick(float x, float y);
// BODY SLOTS (game.cpp): the pad buttons the held slots press (their SteamVR actions), for the virtual pad; (2026-12-15 batch 3)
// with an attachment's grip-slot passthrough and the NVG grab's pad d-pad right tap.
unsigned short SlotPadButtons();
// ATTACHMENT ACTIONS (game.cpp, 2026-12-15 batch 3): the game's ADS (LT) held for an attachment switch outside ADS ("Aim briefly to
// switch") -- self-expiring, any thread (hooks.cpp AddVrPad ORs it into its LT line, not in a vehicle).
bool AttachHoldsLt();
// SLOT GAME ACTIONS (game.cpp, 2026-12-15 batch 2): hooks.cpp OnPresent marks its span (this thread) -- the slots' game actions
// are queued only from the game's own frame callback, never from a FrameUpdate the Present fallback drives (stereo.cpp).
void SetInPresent(bool in);
// (VR HUD, 2026-12-16) true inside that span on this thread: hudsrc.cpp makes no game call from a FrameUpdate the Present
// fallback drives.
bool InPresent();
// REAL CROUCH (game.cpp, First Person Head Bone; 2026-12-15 batch 2), the XInput poll's side: your own B each poll (before
// ours is added), and whether the game's crouch (B) is held this poll -- a tap of at least 120 ms and 2 polls, never past
// 250 ms; at press time a menu page, a scene or a conversation drops / ends it (B is "back" in menus). Any thread.
void NoteUserCrouchButton(bool down);
bool RealCrouchPress();
// ROOT FACES THE CAMERA (test, stereo.cpp): the game camera's yaw (world, rad, about up), every frame.
void SetCameraYaw(float yaw);
// UPPER BODY LEAN (stereo.cpp): the head's lean in the world (clamped to the camera radius, m) for the spine, and the
// left-stick input past the input radius (view frame, -1..1). LeanStick: that input while it's fresh (XInput hook).
void SetLean(const float world[3], float stickX, float stickY);
// HEAD STICKS (stereo.cpp UpdateEyesLocked): where the head bone belongs this frame (the eyes' centre less the eye
// offset), relative to the player's position, world axes.
void SetHeadPivot(const double rel[3]);
// ADS POSITION TRACE (stereo.cpp, every frame): the eyes' centre and the game camera's position, relative to the
// player's position, world axes (m).
void SetEyeTrace(const double eyeRel[3], const double camRel[3]);
// VIEW CENTRE AIM (game.cpp, 2026-12-23): the centre eye this frame update (world position, its right / forward / up) and the
// game camera's forward (for the log), from stereo.cpp UpdateEyesLocked -- Third Person's shots go through it.
void SetViewCentreAim(const double pos[3], const float right[3], const float fwd[3], const float up[3], const float camFwd[3]);
bool LeanStick(float* x, float* y);
// CROUCH IK (game.cpp): the headset's height change (world m) each frame; the head drop the body made for it (m).
void SetCrouchTarget(float dz);
float CrouchDrop();
// MANUAL RELOAD (game.cpp): true while firing is blocked (magazine out); *pressReload while the game's reload button
// (X) is to be held for its tap.
bool ManualReloadPad(bool* pressReload);
// BLOCK AUTOMATIC RELOAD ON EMPTY (2026-12-20; hooks.cpp AddVrPad, each poll, on foot): true = hold the trigger back from the
// game this poll (the setting on, no menu page, the gun in the hands empty). rt / x: the pad's trigger pulled / X down (logs).
bool AutoReloadHoldTrigger(bool rt, bool x);
// HUD SIZE / OFFSET (game.cpp): every UI entry's rect shrunk about its centre and moved, in and out of stereo (settings::kHudScale, kHudOffsetX / Y).
void HudScaleFrame(bool stereo);
// MESH HIDE (game.cpp): applied again with stereo up, right after the stereo set-up succeeds in a frame (stereo.cpp).
void MeshHideAfterSetup();
void ResetHeadNeutral(); // Recenter: the next frame's head orientation becomes the neutral
// HEAD FOLLOWS THE HEADSET (game.cpp HeadLock): the view's world rotation (x, y, z, w; +Y forward, +Z up) the head bone
// is turned to, set by the stereo path before the head point each frame. Game thread.
void SetHeadLookTarget(const float q[4]);
// (2026-12-10) The gun's aim direction (world, unit), false when there is none fresh.
bool GunAimDir(float out[3]);
// FOCUS FOLLOW (game.cpp focuswatch, 2026-12-15 batch 3): the game's hold-Y focus as GameFrame last read it (all zero once that
// read is 250 ms old). state: 0 not focusing, 1 focusing by its module (vtable GRB.exe+4A2BA68, +0x20 handle set), 2 focusing by
// the fallback (the module isn't known: game action 0x1A9 seen in the last 150 ms). Any thread.
struct GameFocus
{
    int state = 0;
    bool moduleKnown = false; // the module was found (and validated in the last read)
    bool actionOn = false;    // game action 0x1A9 on (result and asked bits) in the last read -- a diagnostic
    bool available = false;   // a focus target is near (the module's +0x18 set; else 0x1A9 asked in the last 150 ms)
};
GameFocus GameFocusNow();
// WRIST SCREEN (game.cpp, 2026-12-16; hudsrc.cpp WristFrame): what the game thread already knows, for the wrist screen's pages --
// atomics, any thread, nothing new read. gait: the animation graph's stance int 0x8ACFFE95 (0 stand, 1 crouch, 2 prone) through
// REAL CROUCH's read -- which also runs for the wrist's Status page in First Person Head Bone --, -1 when not read in the last
// 0.5 s; aimStance (2 hip, 1 ADS, 0 other) / speedLevel (0 idle .. 3 sprint): the SHOOTER STANCE inputs as the game last pushed
// them (-1 never); sight: the gun item's +0x9C (-1 no gun); attach[8] (attachOk: read in the last 0.25 s): the gun's attachment
// slot modes [[item +0xD8] +0x88] (3 = none) as GunSystemsFrame reads them; vision: 0 off, 1 thermal, 2 night vision.
struct WristGame
{
    int gait = -1, aimStance = -1, speedLevel = -1, sight = -1, vision = 0;
    bool attachOk = false;
    int attach[8] = {};
};
WristGame WristGameNow();
// MOVEMENT FOLLOWS THE HEAD (game.cpp): the game camera's yaw (stereo.cpp, each frame); the left stick turned from it to
// the head (XInput hook); the stick as sent (camera frame), for the body to face the way the player moves.
void SetRawCameraYaw(float yaw);
void MoveStick(float* x, float* y);
void NoteMoveInput(float x, float y);
// IK GROUNDWORK (2026-11-25). The game has a full-body IK: anim-graph inputs Ik_<slot>_<channel> made by
// GRB.exe+30D310 for 22 slots (Ik_Hips, Ik_Spine0, Ik_Spine2, Ik_Head, Ik_Left/Right Hip, Knee, Ankle, Toe, Shoulder,
// Elbow, Wrist, Hand, HandMiddle; names at GRB.exe+50BE710) and channels _Rot, _Pos, _ReachRot, _ReachPos, _Pull,
// _Resist, _EntitySpace, only for slots the rig maps to a bone (per-rig int table from GRB.exe+36FC60, -1 = none).
// Driving Ik_RightHand_Pos / _Rot is the engine-native way to put the hand -- and the gun in it -- on the controller.
// Before that: does the rendered body follow what the DLL writes into a pose at all? Game thread, after the eyes.
// mode 1: every bone of the global pose +0.3 m; mode 2: the local pose's root +0.3 m; 0: off.
void PoseRenderTest(uintptr_t entity, int mode);

// ---- GAME EFFECTS the in-game menu can't switch off (2026-11-25) ----
// Live render settings: [GRB.exe+5991C00] + 0xFD8 (getter GRB.exe+5122D0; the 7th 0x2A0-byte record after the quality
// presets at +0x18 + n*0x2A0). Each setting's apply method (vtables from the settings ctor GRB.exe+5FD910) writes its
// field there and fires the record's change observer: (live+0x138)->slot +0x50(hash).
//   screen-space reflections: byte +0x1AC (hash 0xF5756E4C; quality at +0x158 / +0x15C / +0x18C), GRB.exe+51BDF0
//   lens flare:               byte +0x1AD (hash 0xDF1CC853), GRB.exe+61FBB0
// Display settings [GRB.exe+5A30808] (+8 = the block the ini loader GRB.exe+615060 fills; DisplayWidth/Height at +0x8C):
//   Temporal Injection byte +0xAC, sharpen level float +0xB4, sharpening byte +0xBF, anti-aliasing byte +0xC0.
// Game thread, every frame: true = leave the game's value, false = force it off (the game's value comes back when the
// toggle goes back on). antiAliasing off = the AA byte and Temporal Injection forced off (the views'
// TAA jitter too, stereo.cpp). Sharpening is the menu's own (the first build forced it with AA: the menu flipped back).
// Hidden quality settings, each a sub-block with its own observer: global illumination u32 +0x110 (observer +0x100,
// hash 0xB2F1C35E; GRB.exe+61FB90), clouds 8 values +0xE0 (observer +0xD8), water +0x280..+0x28C (observer +0x278).
constexpr uintptr_t kRenderSettingsGlobal = 0x5991C00;
constexpr uintptr_t kDisplaySettings = 0x5A30808;
// volumetric fog: u32 +0x19C via setter GRB.exe+51A340 (observer +0x138, hash 0x210DD8EB; more fog values +0x150 / +0x160..)
// screen-space shadows: byte +0x1A6 (observer +0x138, hash 0xB7FE1E0E; apply GRB.exe+61FBD0). Supersampling: display float +0xB0.
// SUPERSAMPLING: the display-settings float +0xB0 (GRB.ini's value at launch; the settings menu re-applies its own, live
// 2026-11-25). It scales the scene per axis (live 2026-11-26). The mod's override was removed 2026-11-26 (render scale
// does it better: settings.cpp GAME SUPERSAMPLING); the value is only read for the render size log.
float CurrentSupersampling(); // the display-settings float +0xB0 as the game has it now
void ApplyGameEffects(bool antiAliasing, bool reflections, bool lensFlare, bool globalIllumination, bool volumetricFog,
                      bool screenSpaceShadows);
// A bone's world position (rig axes, metres) and rotation through the engine's own function. Game thread.
bool BoneWorldTransform(uintptr_t pose, int bone, double pos[3], float rot[4]);
int PoseBoneCount(uintptr_t pose);

// ---- Menus (2026-11-24): the state-flow manager's back-menu states ----
// Each state object: vtable, +0x08 = the manager, +0x50 = active (the shared Enter sets it, Exit clears it).
// StateFlowBackMenu (vtable GRB.exe+481E2F8) at manager +0x1C68, StateFlowMercenaryBackMenu (GRB.exe+481BDE0) at
// +0x6B70, StateFlowPhotoMode (GRB.exe+481F948) at +0x2450 (manager setup GRB.exe+20FAC10). There's no global for the
// manager, so a background scan of the game's memory finds the back-menu state by its vtable once (and again after a
// world reload). The same background thread runs the skeleton search.
void StartMenuWatch();
bool BackMenuOpen(); // either back menu is active (false until the manager is found)

// MENU PAGES (2026-11-24, for the shop): every state that shows a full-screen UI flow pushes a page on the manager's
// page holder [manager + 0x208] (vtable GRB.exe+4821D48, made by the manager's slot 24 GRB.exe+21646E0): slot +0x10
// = Push(id, data) (GRB.exe+2167E90 -> GRB.exe+211B2F0), slot +0x18 = Pop(id) (GRB.exe+2167F20). One page at a time,
// at holder +0x08; its id at page +0x1C (page ctor GRB.exe+21001C0). Ids from the 103 push / pop sites
// (tools/ghidra/PagePushSites.java): 0x0F back menu, 0x13 bivouac, 0x17 / 0x18 NPC dialog, 0x32 photo mode, 0x01 main
// menu, 0x4C game over, ...; the in-game states push none. Some UI code outside the states pushes pages with a
// computed id (GRB.exe+EECDF0, +F967F0, +1045120, +14357D0, +2595A40, +2596090) -- the shop's page is expected there.
// The manager itself: [GRB.exe+5B54A38] = manager + 0x30 (set by its constructor GRB.exe+20FAC10).
constexpr uintptr_t kStateManagerGlobal = 0x5B54A38;
int MenuPageId();                  // the page on screen: 0 = none (gameplay), -1 = the manager isn't known yet
// CUTSCENES (game.cpp cutscene): the cinematic manager / input action set say a cutscene has the camera. CutsceneUpdate once a
// frame (stereo.cpp FrameUpdate: reads and logs changes); CutsceneOn = its last answer, any thread.
bool CutsceneUpdate(bool worldUp); // worldUp = the player camera is active (the start menu holds the same input set)
bool PlayingInWorld();             // in the world, no cutscene, no menu page (the backdrop learner's gameplay time)
bool CutsceneOn();
// REMOTE CAMERA (game.cpp RemoteCameraFrame, 2026-12-23): the game's camera is held by something that isn't the player (the
// Pathfinder drone, the d-pad drone, ...) -- the camera director's owner stack or the camera far from the head, held 0.2 s; false
// with "Drone / remote camera" Off. Any thread. The reason, for the log.
bool RemoteCameraOn();
const char* RemoteCameraReason();
// DRONE AIM (2026-12-24, stereo.cpp's "drone aim:" log): while the remote camera is on, the game's own look copies read each frame by
// RemoteCameraFrame (data reads only) -- the player's aim interface's look direction [iface+0x210] and the global player look copy
// GRB.exe+5B5FB00 (world forward, float x3); false = not read in the last 250 ms (each *ok says which). And the shots that passed the
// shot wrapper while the remote camera was on (this session). Any thread.
bool RemoteLookCopies(float iface[3], bool* ifaceOk, float glob[3], bool* globOk);
long long RemoteShotsSeen();
void ReticleReaderFrame(uintptr_t gunEnt, int sight, int scopeMode); // RETICLE READER: the gun's reticle pieces, every 0.5 s
void ReticleDrawn(uintptr_t view);   // RETICLE READER: the game drew this reticle view (from hudeye)
uintptr_t CurrentReticleView();     // RETICLE READER: the reticle view for the optic + mode now (0 = none)
void ReticleViewCreated(void* resource, void* view); // RETICLE REGISTRY: a shader view the game just made (ID3D11Resource*, ID3D11ShaderResourceView*)
void ReticleCreatedFrame();                           // RETICLE REGISTRY: hash / keep / let go, every Present
const char* MenuPageName(int id);  // for the log

} // namespace bpvr::game
