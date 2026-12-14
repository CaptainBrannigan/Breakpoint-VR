#pragma once
#include <cstdint>
#include <vector>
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
inline float kRenderScale = 1.65f;          // render buffer vs window (windowed); the dashboard value, used from the next launch
inline float gActiveRenderScale = 1.5f;    // the scale in effect: kRenderScale as loaded at startup (live changes broke the
                                           // engine's sizes: wrong eye offset, slow; 2026-11-25)
inline bool kSunTileFix = true;            // the sun-lighting tile classification's tile frustum offset corrected to the eye's
                                           // off-centre frustum (suntiles.cpp; mode 2's shadow box / light leak). AER only.
                                           // Live 2026-11-27: the game writes the centred offset; corrected, the leak went
inline bool kSubmitWithPose = true;        // stamp each frame with the head pose it was rendered for
inline int kRenderPoseLagFrames = 1;       // frames between the game's frame callback and the Present that shows it
inline float kIpdOffsetMm = 0.0f;          // mm added to the headset's IPD (half outward on each eye; negative = closer)
// Alternating eye (AER) and what it depends on.
inline bool kAlternatingEye = true;       // alternating-eye rendering: one eye per frame (the other view skipped, view
                                           // +0x92), pairs sharing one head pose published together (stereo.cpp)
// OFF-CENTRE PROJECTION (no longer a setting, 2026-12-06, user: AER on -> 2, AER off -> 0):
// 0 centred + crop; 1 off-centre up/down only (unused); 2 off-centre both axes (two-view mode 2 once had the right eye's outer
// edge occlusion-culled, live 2026-11-25).
// ALTERNATING EYE IN VEHICLES (2026-12-10, user: boarding a helicopter crashes in two-view, "it actually doesn't crash
// in AER"; GRB.exe+6E8360, FUNCTION_MAP): alternating eye while the player entity is attached to a vehicle (game.cpp
// sets gInVehicle from its attachment link).
inline bool kAerInVehicles = true;
// NVG BUTTON TRACE (nvg.cpp, diagnostics 2026-12-10): d-pad right held back 0.5 s, the pixel shaders new after it logged
// with the game code that binds them.
inline const char* const kTraceButtonNames[3] = {"Off", "D-pad right (NVG)", "RB (shoulder swap)"};
inline int kTraceButton = 0; // (2026-12-11: off -- NVG (main view +0x98 / +0x9C) and the shoulder side (+0x18DC) are found)
// FRAME TIMING (perf.h, 2026-12-14): every 5 s while stereo runs, the frame pacing and the mod's own time per frame.
inline bool kLogFrameTiming = true;
inline char gFrameTimingNote[96] = "-";
// WEAPON SELECT WATCH (game.cpp weaponwatch, diagnostic): 3 s after a key 1 / 2 / 3 or pad Y, the writes into the player's
// weapon component are logged with their writers.
inline bool kWatchWeaponSelect = true;
// BLOCK AUTOMATIC SHOULDER SWAPS (game.cpp sidewatch, 2026-12-11; user: "We do stop the automatic switches"): the game's
// "set side" setter GRB.exe+35FBD00 (cover's swaps) is turned into a no-op in first person; RB's toggle is untouched.
inline bool kBlockAutoShoulder = true;
// NO AUTO COVER (game.cpp coverblock; 2026-12-13, user: "We need to totally disable auto cover, it grabs the player, breaks
// hand holds on rifles, and caused me to lose first person briefly"): the player's cover state never passes its entry test
// (the game's cover detection doesn't even run). First person only; off = the game's own.
inline bool kNoAutoCover = true;
inline char gNoCoverNote[48] = "";
inline long long gAutoShoulderBlocked = 0;
inline volatile bool gInVehicle = false; // the player entity attached to a parent (game.cpp)
// STEREO HEADLIGHT NULL SKIP (dashboard Bug fixes; stereo.cpp, 2026-12-10 night): the two-view crash at GRB.exe+0x2597C2 (projected lights: car lights,
// searchlights) is the game comparing its ProjectorAtlas's format through a null pointer; an exception handler gives it a
// placeholder and the pass carries on.
inline bool kProjectorCrashFix = true;
inline char gProjectorFixNote[96] = "nothing caught yet";
// THERMAL IN BOTH EYES (stereo.cpp, 2026-12-11): the NVG's heat mode sets the main view's +0x98 (1) and +0x9C (0x100)
// only; our second view never gets them, so heat showed in the left eye alone. Copied to the second view every frame.
inline bool kThermalBothEyes = true;
// NVG PART LEARNING / CULLING TRACE (culltrace.cpp): the added NVG pieces hidden (MeshHideFrame) for a few frames at a time.
inline volatile bool gNvgForceHide = false;
inline volatile int gNvgAddedCount = 0; // (game.cpp MeshHideFrame) how many pieces the last gear change added
inline char gCullTraceNote[128] = "NVG on and down, then press";
// (culltrace.cpp -> game.cpp, 2026-12-11) The goggles' mesh parts the trace found (indexCount, startIndex), and a request
// to search the goggles' CPU mesh objects for where each part's start index is stored.
inline volatile int gNvgPartCount = 0;
inline uint32_t gNvgParts[32][3] = {}; // indexCount, startIndex, part-table entry (0xFFFFFFFF: not found)
inline volatile bool gNvgPartSearch = false;
// NVG PART LEARNING (culltrace.cpp, 2026-12-11; user: discover with the d-pad NVG toggle, only as needed): the goggles
// are hidden for a few frames after a d-pad right press when the current NVG model's parts aren't known this session.
inline volatile unsigned long long gNvgModelKey = 0; // (game.cpp MeshHideFrame) a hash of the added pieces' ids, 0 = none
inline bool kNvgLearn = true;
inline char gNvgLearnNote[128] = "lower the NVG (d-pad right) to learn its parts";
// NVG LENS CUT (nvgcut.cpp, 2026-12-11; user: real holes at the lenses, "Make the stencil adjustable and toggleable per
// eye, some NVGs are mono"). The goggles' learnt parts are moved out of the game's indirect draws on the GPU and drawn
// again with a stencil test that keeps them out of a circle per eye (radius % of the view height, offsets % of the view).
inline bool kNvgLensCut = true;
// NV ONLY THROUGH THE LENSES (nvgcut.cpp LensSplitDraw, 2026-12-11): with the NVG's lens holes on, the game's NV / thermal
// lighting pass is drawn only inside the lens circles; the normal lighting outside them.
inline bool kNvgLensView = true;
// THERMAL COLOUR FILL (stereo.cpp / hudeye.cpp, 2026-12-11; user: "we can try this"): with thermal on, the views' thermal flag
// is cleared so the scene renders normally, and the thermal palette (the HDRLighting_THERMAL pass) is drawn only inside the
// lens circles -- normal vision around them, but fake heat (the palette follows visible brightness, not heat).
inline bool kThermalFill = false;
inline volatile bool gThermalWanted = false; // (the game has thermal on: its flag seen set in the last 10 frames)
// THERMAL MODES (nvg.cpp, 2026-12-13; user: "add alternate heat modes, white hot and black hot"): the game's own grey
// thermal looks, which its goggles never switch on -- the thermal pass's shader swapped for a patched copy of itself.
// 0 = the game's colour palette, 1 = white hot (hot = brighter), 2 = black hot (the same, inverted). Not with the faked
// lens-only thermal (that one never runs the game's thermal pass).
inline int kThermalMode = 0;
inline const char* const kThermalModeNames[3] = {"Game's palette", "White hot", "Black hot"};
// THERMAL SHADERS (nvg.cpp, diagnostic toward cooling the player's own body in thermal): the game's pixel shaders that have a
// thermal branch are saved to bpvr_thermal\\ as the game makes them (once each, at most 600), to be read offline.
inline bool kSaveThermalShaders = true;
inline char gThermalSaveNote[64] = "on from game start; saves as shaders load";
inline bool kNvgLensLeft = true, kNvgLensRight = true;
inline float kNvgLensRadiusL = 18.0f, kNvgLensRadiusR = 18.0f;
inline float kNvgLensXL = 0.0f, kNvgLensYL = 0.0f, kNvgLensXR = 0.0f, kNvgLensYR = 0.0f;
inline bool kNvgLensSwapEyes = false; // two views: which stencil target is the left eye (first drawn = left unless swapped)
inline int kNvgStencilBit = 7;        // the stencil bit the circles use (one the game leaves alone)
inline char gNvgCutNote[128] = "learn the NVG's parts first";
inline volatile bool gNvgLearning = false; // (culltrace.cpp) a learning or trace run is reading the game's args: the cut stands aside
inline bool AerOn() { return kAlternatingEye || (kAerInVehicles && gInVehicle); }
inline int ProjectionMode() { return AerOn() ? 2 : 0; }
inline bool kWaitForGpuReadbacks = true;   // the game's do-not-wait GPU readbacks (Map READ on the immediate context) wait
                                           // for the GPU instead of coming back "still drawing" and being skipped. Fixes
                                           // the AER pop-in (live 2026-11-26, no fps cost seen; readback.cpp)
// (2026-12-14: in AER only, and each read waits at most this long -- in normal stereo the waits took 32-40 s a minute.)
inline float kReadbackWaitMaxMs = 3.0f;
inline bool kTaaPerEyeHistory = true;      // each eye its own TAA history, previous camera and ping-pong in the game's one
                                           // TAA object (taa.cpp); off: the eyes share it as the game does (ghosting)
// Game effects the in-game menu can't switch off (game.h GAME EFFECTS). On = the game's own setting, off = forced off.
// VR SHARPENING (2026-12-10, user: in stereo the AA "blurs a bit too much"; sharpen.cpp): a contrast-adaptive sharpen
// (AMD CAS's) on each eye's half at Present, before SteamVR gets it. 0 = off.
// SMAA (2026-12-10; smaa.cpp): SMAA 1x on each eye at Present, before the sharpening. Meant with "Anti-aliasing" off.
inline bool kSmaa = false;
inline float kVrSharpen = 0.0f;
// (2026-12-10, user: it "does add shimmer to grass") The most sharpening may change a pixel (0..1 of full brightness); 0 = no limit.
inline float kVrSharpenLimit = 0.05f;
inline bool kAntiAliasing = true;          // off: the AA flag, Temporal Injection and the TAA jitter, all off
inline bool kReflections = false;           // screen-space reflections (the menu's lowest quality still has them on)
inline bool kLensFlare = false;            // lens flare (not in the menu)
inline bool kDepthOfField = false;         // depth of field (not in the menu; blurs the arms / gun at the hip; postfx.cpp)
inline char gDofNote[32] = "";
// DEPTH RANGE BLUR (2026-12-10, user: a conversation "created a blur field that I think is meant to blur out everything
// except the character and player ... doesn't work correctly with our mod"; postfx.cpp): the game's PFX_DepthRangeBlur
// (class vtable GRB.exe+4A580B0), a separate effect from the depth of field. Off = its pass is never added.
inline bool kDepthRangeBlur = false;
// CONVERSATION BACKDROP (hudeye.cpp, 2026-12-13): the NPC conversation's blurred backdrop (a full-screen pass into the final
// image that only draws during a conversation); off = skipped.
inline bool kConversationBackdrop = false;
// CONVERSATIONS IN THIRD PERSON (2026-12-13, user: "enable third person for those conversations we disabled that blur on for
// now, and allow the camera director to do its thing"): while an NPC conversation (menu page 0x17) is up, the Third Person
// view profile is put in force over the user's own -- so the game's dialogue camera, depth blur and backdrop all run as
// the game means them (the three "1st person: conversation ..." settings are first-person-only and drop out by
// themselves) -- and the user's profile comes back when it closes. Never saved as the user's profile.
inline bool kConversationThirdPerson = true;
void SetTemporaryViewProfile(int p); // p = a view profile to put in force for now, -1 = back to the user's own
inline volatile bool gTemporaryProfile = false; // a view profile is in force for now (a conversation): the game runs the scene whole
// CUTSCENES (game.cpp cutscene, stereo.cpp SCENE VIEW; 2026-12-14). User: "In the very first cutscene of the game it seems
// the camera is flipped around 180 degrees" (the first-person view stayed on: the eyes on the head bone with our own yaw);
// then: "If we can be in 3d, that's fine, but the cinematic manager needs to have authoritative positioning on ... camera
// transform specifically", "to include rotation". While the game's cinematic manager runs a cinematic:
//   0 Off: nothing changes (your view profile stays).
//   1 Stereo, the game's camera: the Third Person profile is put in force (as for conversations) and the eyes take the
//     game camera's whole transform -- position and full rotation (pitch and roll too), not only its yaw.
//   2 Flat screen: the game's own picture on the flat screen, as for menus.
inline int kCutsceneView = 1;
inline const char* const kCutsceneViewNames[3] = {"Off (your view)", "Stereo, the game's camera", "Flat screen"};
// SCENE HEAD LOOK: in a scene that has the camera (a cutscene, or a conversation in third person), the headset's turn and
// movement since the scene began go on top of the scene camera (on), or the eyes are the scene camera exactly (off).
inline bool kSceneHeadLook = true;
// A scene has the camera now (set by stereo.cpp FrameUpdate): the eyes are the game camera's transform (SCENE VIEW), and
// the camera steering and the third-person head follow are off.
inline volatile bool gSceneView = false;
inline char gCutsceneNote[96] = "";
// CUTSCENE HEAD VIEW (stereo.cpp SCENE VIEW, game.cpp HeadBoneWorldView; 2026-12-14, user: "if the player skeleton is
// present, and within x meters, keep the camera on the head. With that option, an option to accept head animation or not.
// Outside of that distance restore the camera to the cinematic control."). In a cutscene shown in stereo, while the
// scene camera is within kSceneHeadMeters of the player's Head bone (0.5 m more to leave, so it doesn't flip at the
// edge), the eyes are on the Head bone (+ the user's own eye offset) instead of the scene camera, and the body pieces
// the user's own first-person profile hides are hidden. kSceneHeadAnim: the animated head's rotation is the view's base
// (the headset's turn on top), or only its position -- the base is then the head's level facing when the head view began.
// Only when the user's own view profile is a first-person one.
inline bool kSceneHeadView = true;
inline float kSceneHeadMeters = 3.0f;
inline bool kSceneHeadAnim = true;
inline volatile bool gSceneHeadView = false; // the eyes are on the head in a cutscene now
inline char gSceneHeadNote[64] = "";
inline float gUserEyeCm[3] = {0.0f, 9.25f, 6.15f}; // the user's own profile's eye offset from the Head bone (right / forward / up)
int UserViewProfile(); // the user's own view profile (also while a temporary one is in force)
// CONVERSATION CAMERA (game.cpp dlgcam): the game's dialogue camera (its shots, position, FOV); off = its update skipped.
inline bool kConversationCamera = false;
inline char gDrbNote[32] = "";
inline bool kGlobalIllumination = true;    // global illumination (not in the menu; off = 0, logged presets show its scale)
inline bool kVolumetricFog = true;         // volumetric fog (the menu's lowest still has it): off = 0
inline bool kScreenSpaceShadows = false;    // screen-space shadows (live: the right eye got them wrong, dark patches)
// Gates.
inline float kGateOnSeconds = 0.5f;        // player camera active this long before stereo starts
inline float kGateOffSeconds = 0.5f;       // and inactive this long before it stops
inline int kLoadingAfterMs = 250;          // camera / frame stopped this long = loading (flat screen)
inline float kMenuStereoDelay = 0.5f;     // s after a back menu closes before stereo returns (its effects fade out first)
inline bool kFlatOnMenuPage = true;        // flat while any menu page is up (shop, bivouac, NPC dialog; game.h MENU PAGES)
inline bool kFlatAtWindowSize = true;      // while flat, the main view renders only the top-left 1 / render scale of the
                                           // output (the window's size) and the headset screen shows that (stereo.cpp)
inline float kFrameCallbackFallbackSeconds = 3.0f; // (fixed, not a setting) frame callback never ran: drive the views from
                                                   // Present after this
// Log.
inline int kLogLevel = 1;                  // log.h LOG LEVEL: 0 errors, 1 events (default), 2 everything (periodic stats)

// ---- CENTRE: body ----
inline bool kFirstPerson = true;           // eyes at the player's head (game camera until the skeleton is found)
// (kHeadBone, a fixed bone index for the eyes -- 160 -- REMOVED 2026-12-11: the eyes follow the bone NAMED Head, found in
// each skeleton's records; an index shifts when gear changes the skeleton.)
inline float kEyeForwardCm = 9.25f;         // cm from the head point toward where the view faces (horizontal; 2026-11-29: was m)
inline float kEyeUpCm = 6.15f;              // cm up from the head point
inline float kNearClip = 0.01f;             // m, the eyes' near clip plane (0 = the game camera's): close enough to show
                                           // the hat brim / glasses from inside the head (stereo.cpp NEAR CLIP)
inline bool kPositionalHead = true;        // head movement moves the camera (relative to the recentre point)
// HEAD BASE (2026-11-29, user: "recentering doesn't put the camera in the same position every time"): the height the
// positional head counts from = this standing eye height above the floor (SteamVR's standing space), not the
// headset's height at the recenter; recenter then only takes the facing and the spot on the floor. 0 = the recenter's.
inline float kStandingHeightCm = 141.5f;
inline char gStandingNote[72] = "set it standing straight";
// AUTO STANDING HEIGHT (2026-12-10, user: "a solution for keeping the body and head centered on the player without having
// to constantly recenter"; stereo.cpp): SteamVR only gives the floor and the headset's live height, not the player's, so
// it is measured -- the top end of the headset's height while looking about level: it rises to a higher one in ~2 s and
// sinks to a lower one (within 15 cm: not a crouch) over ~60 s. Written into the standing eye height.
inline bool kAutoStandingHeight = true;
// RECENTRE CREEP (same request): while the head is within the lean's dead zone (below both lean starts, at most 15 cm; without lean,
// 8 cm), the recentre spot follows it over this many seconds, so drift never becomes a lean or a walk. 0 = off.
inline float kRecentreCreepS = 10.0f;
// CROUCH IK (2026-12-10, user: "a crouch ik so that the head stays lined up to the camera when leaning down. It should
// prioritize keeping the hips the exact distance from the head, so we can lean laterally and forward / backwards, but no
// longer squishes the chest downwards"; game.cpp): the head's target = where the headset puts it (the lean's horizontal
// offset + the headset's height change); the spine pivot keeps its distance to the head, dropping (never rising) to
// reach it -- the hips go down with it, at most kCrouchMaxCm, the legs bend (two-bone IK) to keep the feet where they
// were -- and the torso turns rigidly at the spine to point at it. The camera then takes the body's drop off its own
// height change (stereo.cpp), so it isn't lowered twice. First person, positional head on.
inline bool kCrouchIk = true;
inline float kCrouchMaxCm = 60.0f;
// UPPER BODY LEAN (2026-12-02; stereo.cpp / game.cpp): the head's horizontal movement leans the upper body (the camera
// rides the head), up to the camera radius; past the input radius the lean walks you (left stick), up to full at the max
// radius, shaped by the curve (0 linear, 1 relaxed, 2 more relaxed, 3 steep, 4 more steep). First person only.
inline bool kLean = true;
inline float kLeanCameraCm = 25.0f;
// POSITIONAL MOVEMENT (2026-12-10, user: "a positional movement mode rather than lean to move by default"; stereo.cpp):
// 0 off (the lean only leans), 1 lean to move (past the lean starts the lean walks you, the settings below), 2 follow:
// past the lean radius (kLeanCameraCm) the body walks toward where you are -- input from kFollowMinInput at the radius up
// to full kFollowRampCm past it -- until it is within kFollowStopCm of you (never to exact centre: AvP's close radius
// made it hunt), and the recentre spot moves with the body, so the world stays put around you.
inline const char* const kPositionalMoveNames[3] = {"Off", "Lean to move", "Body Follows"};
inline int kPositionalMove = 2;
inline float kFollowStopCm = 10.0f;
inline float kFollowRampCm = 30.0f;
inline float kFollowMinInput = 0.35f;
inline float kLeanFwdStartCm = 65.0f, kLeanFwdMaxCm = 65.0f;   // forward / back: input begins, full
inline float kLeanSideStartCm = 65.0f, kLeanSideMaxCm = 65.0f; // lateral: input begins, full
inline int kLeanFwdCurve = 0, kLeanSideCurve = 0;              // 0 linear, 1 relaxed, 2 more relaxed, 3 steep, 4 more steep
inline char gLeanNote[72] = "-";
// ANIMATION STRENGTH (dashboard; "Head rotation from animation" merged into it 2026-12-06): how much of the head bone's
// animated turn (vs its neutral, learned standing still) is layered over the headset's rotation, for the head and the
// view (game.cpp HEAD ROTATION): 0 none (off), 1 all of it.
inline float kHeadRotationStrength = 0.03f;
// Head look (2026-11-27).
// Neck (2026-11-28, user: "the head is inherently slightly tilted downwards"): the head mesh turned by this, degrees,
// about the character's right (pitch, + up), up (yaw, + left) and forward (roll, + right ear down). Rotation only:
// the eye offset does the position (game.cpp BODY OFFSETS).
inline float kNeckPitchDeg = 0.0f, kNeckYawDeg = 0.0f, kNeckRollDeg = 0.0f;
inline bool kHeadBaseFromBindPose = true; // (2026-11-29) the head lock's neutral = the head in the reference pose, not
                                          // the animated head at the recenter (the idle's nod; game.cpp HEAD BASE)
inline bool kHeadFollowsHeadset = true;   // the character's Head bone turned to where the headset looks (game.cpp
                                           // HeadLock; also the test of writing the pose for the arm IK)
// Arm IK (2026-11-28): the hands to the controllers, two-bone IK in the pose right after the graph (game.cpp POSE EDITS).
inline bool kArmIk = true;                // arms follow the controllers (the gun rides Prop_RightHand)
inline int kIkHandBone[2] = {-1, -1};      // the IK's end bone per side (left, right): -1 = LeftHand / RightHand by name;
                                           // the chain is it, its parent and its grandparent
inline char gIkHandNote[2][72] = {"-1 = LeftHand", "-1 = RightHand"}; // live notes (game thread)
// HANDS ON THE GUN (2026-12-10; game.cpp): while the gun is held, the weapon hand -- and the off hand while it holds the
// gun -- are put where the game's own animation holds the gun (the hand in the gun's frame, learnt from the animation
// each frame), not at the controller; the gun itself still follows the controller.
inline bool kHandsOnGun = true;
inline bool kWeaponToController = true;   // the gun follows Prop_RightHand (game.cpp GUN ATTACHMENT); without the arm IK
                                           // Prop_RightHand also goes to the weapon hand's controller (game.cpp WEAPON SOCKET)
inline bool kGunUseGrip = true;            // (2026-11-29) the gun held by its grip bone wb-HandRight on the IK'd hand bone (the
                                           // weapon hand's RightHand / LeftHand); off: its root on Prop_RightHand
// TWO-HANDED GRIP (2026-12-02, from MOHW VR; game.cpp): the off hand's grip near the barrel line holds the gun with both
// hands -- it turns about its grip so its wb-HandLeft points at the off hand, and the off hand's IK goes onto it.
// The grab: the off hand inside the weapon's SECONDARY GRIP BOX (WEAPON PROFILES; it replaced the barrel-line radius / reach).
inline bool kTwoHandedGrip = true;
// MANUAL RELOAD (2026-12-02, game.cpp): the off hand pulls the magazine (the game's reload, its own dropped magazine),
// takes a new one from the chest pouches and seats it; no firing in between.
inline bool kManualReload = true;
inline float kMagPullCm = 3.0f;           // slid this far down the magwell line = out of the gun (free in the hand)
// FROM MOHW (2026-12-03, user: "import the rest of our manual reloading settings from MOHW"; MOHW's vr_reload.cpp /
// vr_magazine_path.h / DriveMagazine). THE MAGWELL LINE: from the magazine's seat (wb-Magazine at rest) toward the aim
// point, gun right / forward / up cm from the seat. Coming out the magazine slides down that line, starting once the
// hand is kMagPullForceCm past it and following that far behind; it is free past kMagPullCm, and pushed back near the
// seat it clicks in again. Going in (any magazine in the hand) it turns toward the aim point from kMagRangeCm of the
// seat (none at the edge, fully at kMagLockRangeCm), is held on the line inside kMagLockRangeCm (eased in over 3 cm),
// and seats once no more than kMagSeatRangeCm below the seat along it. The pulled magazine reseats the same way (no
// reload); letting it go anywhere else drops it and starts the game's reload.
inline float kMagAimCm[3] = {0.0f, 0.0f, 6.5f}; // right, forward, up
inline float kMagPullForceCm = 1.5f;
inline float kMagRangeCm = 8.0f;
inline float kMagLockRangeCm = 6.0f;
inline float kMagSeatRangeCm = 2.0f;
inline float kMagGripBreakCm = 25.0f; // the hand this far from the magazine on the line lets go of it
// THE POUCH SNAP (MOHW's MagazinePouchGrab; 2026-12-13, user: "magazines from the ammo pouch need to snap to the hand"):
// 0 snapped into the hand at the hold (the default); 1 snapped at the hold but slid along the magazine's own vertical (the
// magwell line) to where the hand gripped it; 2 off -- kept where it sat relative to the hand. The hold: the magazine
// turned as the hand last held one pulled from the gun (else as grabbed), then by kMagHoldDeg (pitch, yaw, roll about the
// gun's right / up / forward at the magazine), moved kMagHoldCm (right, forward, up) from the hand. Snaps glide in over
// 160 ms. (A new key: the old "PouchGrab" was 0 = as grabbed by default, which left the magazine floating off the hand.)
inline bool kPouchMagShown = true; // (2026-12-14) the magazine resting on the pouch while the gun is empty: shown (all guns)
inline int kPouchSnap = 0;
inline const char* const kPouchSnapNames[3] = {"At the hold", "At the grip's height", "Off (as grabbed)"};
inline float kMagHoldCm[3] = {5.0f, 8.5f, 15.0f};
inline float kMagHoldDeg[3] = {25.0f, 0.0f, 15.0f};
// BODY SLOTS (2026-12-06, user: "implement our MOHW and AVP body slots, except as boxes rather than a circular radius. 2
// on the stomach, chest, hips and shoulders. The mag pouch should also have a box. There should be an interaction
// priority that settings can set, including an is active sort of priority multiplier"; "use steam actions"; "make sure
// we have a visualizer like mohw did"). Each slot is a box on a body bone (stomach Spine1, chest / pouch the chest bone,
// hips Hips, shoulders the shoulder bones), axis-aligned in the body's facing frame (the root's yaw: x right, y
// forward, z up); its offset from the bone and its size in cm. A grip pressed in a box takes the slot with the highest
// priority x active (0 = never; active = something there to grab: the pouch only while the gun waits for a magazine);
// the slot's SteamVR action is held on the virtual pad while that grip stays held. The pouch's action is the
// magazine (game.cpp MANUAL RELOAD), it replaced the pouch sphere (Pouch ahead / below / radius). game.cpp BODY SLOTS.
constexpr int kSlotCount = 9;
constexpr int kSlotPouch = 8;
inline const char* const kSlotNames[kSlotCount] = {"Left stomach",  "Right stomach", "Left chest",     "Right chest",   "Left hip",
                                                   "Right hip",     "Left shoulder", "Right shoulder", "Magazine pouch"};
inline int kSlotEdit = 0;            // the dashboard's slot selector (which slot the rows below it edit)
// (2026-12-14, user: move the gun grip settings "(per gun still) into the grip slot section") The selector also picks the
// gun's two boxes (kSlotCount = magazine box, kSlotCount + 1 = grip box); their rows stay per weapon (settings.cpp PerWeapon).
inline const char* const kSlotEditNames[kSlotCount + 2] = {"Left stomach", "Right stomach", "Left chest", "Right chest", "Left hip",
                                                       "Right hip", "Left shoulder", "Right shoulder", "Magazine pouch",
                                                       "Gun: magazine box (this gun)", "Gun: grip box (this gun)"};
// MOVABLE ATTACHMENTS (2026-12-14, v0.1; game.cpp ATTACHMENTS; user: "if a player grabs the grip box of an attachment
// wherever they move that socket to becomes that rifle's new attachment point. On rails only allows forward/backward
// movement from the current position, free allows any position"). With kAttachMove on, each attachment socket the gun
// has gets a grab box; the off hand's grip in one drags it, and its offset (cm, the gun's frame: right / forward along the
// barrel / up) is saved per weapon (settings.cpp PerWeapon: keys "Attach<n>...").
constexpr int kAttachCount = 5;
inline const char* const kAttachNames[kAttachCount] = {"Scope", "Side rail", "Underbarrel / foregrip", "Muzzle device", "Stock"};
// (2026-12-14, user: "Instead of two modes make it a single on/off mode, and give each axis an inline lock toggle and reset
// button"; "Include a rotation offset".) Locks are per attachment type (not per weapon): position x / y / z, then
// rotation pitch (about x) / yaw (about z) / roll (about y, the barrel). Rotations start locked.
inline bool kAttachMove = false;
inline int kAttachEdit = 0;
inline float kAttachOffCm[kAttachCount][3] = {};
inline float kAttachRotDeg[kAttachCount][3] = {}; // per weapon: pitch / yaw / roll about the socket, the gun's axes
inline bool kAttachLock[kAttachCount][6] = {{false, false, false, true, true, true}, {false, false, false, true, true, true},
                                            {false, false, false, true, true, true}, {false, false, false, true, true, true},
                                            {false, false, false, true, true, true}};
inline char gAttachNote[96] = "-";
inline bool kShowBodySlots = false;  // the slot view: every box drawn where it is (slotview.cpp)
inline float kSlotOffCm[kSlotCount][3] = {{-12, 14, 0}, {12, 14, 0},  {-12, 14, 0}, {12, 14, 0}, {-22, 0, -8},
                                          {22, 0, -8},  {0, -14, 12}, {0, -14, 12}, {0, 30, 5}};
inline float kSlotSizeCm[kSlotCount][3] = {{16, 16, 16}, {16, 16, 16}, {16, 16, 16}, {16, 16, 16}, {16, 22, 24},
                                           {16, 22, 24}, {22, 22, 22}, {22, 22, 22}, {40, 40, 40}};
inline int kSlotPriority[kSlotCount] = {4, 4, 5, 5, 4, 4, 3, 3, 6};
// The SteamVR pad actions (vr_input.cpp kPadActions), by name; the slot holds that action's button.
constexpr int kSlotActionCount = 15;
inline const char* const kSlotActionNames[kSlotActionCount] = {"None",     "A",         "B",          "X",           "Y",
                                                               "Left stick click", "Right stick click", "D-pad up", "D-pad down", "D-pad left",
                                                               "D-pad right", "Start / menu", "Back / view", "Left bumper", "Right bumper"};
inline const unsigned short kSlotActionMask[kSlotActionCount] = {0,      0x1000, 0x2000, 0x4000, 0x8000, 0x0040, 0x0080, 0x0001,
                                                                 0x0002, 0x0004, 0x0008, 0x0010, 0x0020, 0x0100, 0x0200};
inline int kSlotAction[kSlotCount] = {0, 0, 0, 0, 0, 0, 4, 4, 0}; // shoulders: Y (weapon swap); the rest to set in game
inline char gReloadNote[96] = "-";
// The game's own dropped magazine (the reload animation spawns it at the well): 0 left alone, 1 held in the off hand
// until the grip is let go (then the game's physics has it), 2 hidden.
inline int kDroppedMag = 2;
// NO GAME RELOAD ANIMATION (2026-12-03, user: "stop the animation from happening not fight it"): the reload action's start
// (GRB.exe+22F2CC0) asks for the animation with signal 0x760BE06 through [animation component+0x110] slot +0x28; that
// object gets a vtable copy dropping it after our pull. The action (ammo, replication) still runs and ends at the seat.
inline bool kReloadAnimBlock = true;
inline char gDropNote[96] = "0 leave, 1 in the hand, 2 hide";
// RELOAD TRACE (test, game.cpp ReloadTraceFrame): the gun, its components, the weapon item and the player entity get
// vtable copies that log, from the magazine pull for 3 s, each function the reload calls that wasn't called before.
inline bool kReloadTrace = true;
// MAGAZINE DROP HOLD (2026-12-02, game.cpp MagDropFrame; user: the magazine in the hand from the pull, "the game's drop /
// velocity only on release"). The reload action's drop step (GRB.exe+22D4AB0) arms on one update (+0x15C 0 -> 1) and spawns
// on the next, at its bone reference (+0x130) with velocity = (that bone now - +0x100) / dt. 0 the game's timing (~830 ms
// after the pull, at the gun's magazine bone); 1 held while the off hand has the magazine (+0x15C kept 0, +0x100 / +0x110
// refreshed each frame), dropped on letting go; 2 the same, the bone reference moved to the off hand's Prop bone, so the
// game spawns it at the hand with the hand's velocity. Needs the reload action caught (the trace stubs: on with this).
inline int kMagDropHold = 2;
// THROW STRENGTH (2026-12-03, user: "increase that velocity by half"): the released magazine's velocity = the off
// controller's (its world motion over the last ~45 ms) times this; the spin is the controller's as is.
inline float kMagThrowScale = 2.5f;
// HUD SIZE / OFFSET (2026-12-04, user: "Until we find the actual hud, I want all elements to be manipulated by our
// settings at once"; game.cpp HudScaleFrame): every Phoenix UI entry's rect shrunk about its centre (1 = the game's own),
// then moved by the offsets (% of its own width / height, + = right / down), in and out of stereo, and re-laid out at once
// (the game otherwise only lays an entry out when it shows it). Replaces the one-element pick tests (2026-12-03).
inline float kHudScale = 0.9f;
inline float kHudOffsetX = 0.0f; // stereo: % of the eye's width (hudeye.cpp), both eyes
inline float kHudOffsetY = 0.0f; // stereo: % of the eye's height
// HUD PER EYE (2026-12-04, hudeye.cpp; user: "Now we need to IPD offset when in stereo"): in stereo the HUD's draws are
// moved per eye so its centre sits straight ahead at this distance (and at eye level), plus the offsets above.
inline bool kHudPerEye = true;
inline float kHudDistanceM = 0.6f;
inline char gHudNote[96] = "-";
// FIND UI PLAYERS (2026-12-04, user: the 81-entry list "is not the hud, it's the main menu"): a memory scan for every
// Phoenix player core (by the cores' vtables), the ones outside the menu list get the same size / offset (written to the
// core directly); bpvr_ui_scan.txt lists them.
inline char gUiScanNote[96] = "not run";
// (2026-12-02: the index settings "attach to bone" (400) and "while the game holds it on bone" (460) were removed: gear
// such as NVGs shifts bone indices. Prop_RightHand by name, the in-hand weapon bone by its hash, game.cpp.)
inline float kGunOffsetCm[3] = {0.0f, 0.5f, 0.0f}; // the gun moved along its own X right / Y forward / Z up (with the grip; else the bone's axes), cm
inline float kGunRotDeg[3] = {-10.0f, 10.0f, 0.0f};   // and turned about its own X / Y / Z (with the grip: about the grip), degrees
// WEAPON PROFILES (2026-12-06, user: "We need to establish weapon profiles and add a magazine box and a secondary grip
// box, both tied to their respective weapon's bone or socket. In the future I want to be able to move those sockets, at
// least the grip"). The weapon is known by its skeleton (a hash of its bone hashes: the model, whatever its attachments;
// game.cpp WEAPON PROFILES); the "Weapon profile" settings below -- the gun's offset / turn, the sight height, the two
// boxes -- are kept per weapon (settings.cpp: "W<key>.<setting>" in the ini), the plain keys being the default every
// weapon starts from until something is changed while holding it. The boxes are in the gun's own frame (x right, y
// forward along the barrel, z up), their offsets from their bone: the magazine box from the magazine's seated place
// (it replaced the magazine grab radius), the secondary grip box from wb-HandLeft (it replaced the barrel-line radius /
// reach). Both are drawn by the body slots view.
inline float kMagBoxOffCm[3] = {0.0f, 0.0f, 0.0f};
inline float kMagBoxSizeCm[3] = {16.0f, 16.0f, 24.0f};
inline float kGripBoxOffCm[3] = {0.0f, 5.0f, 0.0f};
inline float kGripBoxSizeCm[3] = {16.0f, 36.0f, 16.0f};
inline char gWeaponProfileNote[96] = "no weapon yet";
// OPTICS (2026-12-06, user: "can you identify scopes?"; game.cpp GUN PARTS): the gun's optic as detected (a mesh piece whose
// resource names say scope / sight / optic ...), else "unknown"; the dashboard row re-scans the gun's pieces into the log.
inline char gOpticNote[96] = "no weapon yet";
void RescanGunParts();
bool ConsumeGunPartsRescan();
// The weapon in the hands now (game thread): its profile's values into the settings (the last one's kept). 0 = none.
void SetActiveWeapon(unsigned key);
// OPTIC PROFILES (2026-12-09, user: "Within the weapon profile should be an optics profile that auto detects the optic
// and possibly if it can be zoomed. At the very least we will have a magnification setting for it"). The optic is known
// by its mesh piece's resource id (game.cpp SCOPE GLASS: the gun piece whose glass is its LOD 0 model; 0 = none found:
// the default profile); the "Optic profile" settings are kept per optic (settings.cpp: "O<id>.<setting>"), the plain
// keys being the default. SCOPE VIEW (game.cpp OPTICS -> scopeview.cpp; user: "holographic and zoomed optic rendering
// ... zero onto 100m out from the aim calculation, with optional windage and elevation adjustment. They should both
// share the exact same window ... the first iteration the same as the MOHW one where we use the render we already have
// and don't call a second render"): the window is a disc on the gun -- from wb-Scope, kOpticLensCm (right / forward /
// up in the gun's frame), radius kOpticLensRadiusCm -- drawn into each eye's half at Present; inside it a holographic
// sight shows a red dot where that eye sees the zero point (no parallax), a magnified one shows the eye's own picture
// around that point magnified (the same pixels: it loses clarity with the power) with a crosshair on it. The zero = the
// shot line (wb-Muzzle along the barrel) at kOpticZeroM, moved by the windage / elevation (cm at that range;
// + moves the shots up / right, so the reticle down / left).
inline const char* const kOpticSightNames[3] = {"Off", "Holographic", "Magnified"};
inline int kOpticSight = 1;
inline float kOpticMag = 4.0f;
inline float kOpticLensCm[3] = {0.0f, 0.0f, 4.0f};
inline float kOpticLensRadiusCm = 1.6f;
inline float kOpticZeroM = 100.0f;
inline float kOpticElevCm = 0.0f;
inline float kOpticWindCm = 0.0f;
inline float kOpticDotMoa = 2.0f;
// GAME RETICLE (2026-12-13, user: put the reticles found in our optic): the game's own reticle texture for this optic +
// mode (game::CurrentReticleView) in place of the dot / crosshair: its full width as seen, in degrees (0 = the placeholder),
// and a brightness.
// RETICLE CHOICE (2026-12-13, user: "an option on which reticle to use, either our custom, or ... any of the already
// discovered reticles"), per optic profile (and its Alternate: copy): 0 = the game's (learnt for this optic + mode), 1 =
// ours (the dot / crosshair), 2.. = discovered reticle n (numbered in bpvr_reticles.txt, kept across sessions). The names
// are filled in by the reader (game.cpp RefreshReticleNames), "(not loaded)" when that reticle isn't on hand this session.
constexpr int kReticleChoices = 18;
inline char gReticleNames[kReticleChoices][48] = {"Game's (learnt)", "Ours (dot / crosshair)"};
inline const char* kReticleChoiceNames[kReticleChoices] = {
    gReticleNames[0],  gReticleNames[1],  gReticleNames[2],  gReticleNames[3],  gReticleNames[4],  gReticleNames[5],
    gReticleNames[6],  gReticleNames[7],  gReticleNames[8],  gReticleNames[9],  gReticleNames[10], gReticleNames[11],
    gReticleNames[12], gReticleNames[13], gReticleNames[14], gReticleNames[15], gReticleNames[16], gReticleNames[17]};
inline int kOpticReticle = 0;
inline int kOpticAltReticle = 0;
inline float kOpticReticleDeg = 2.5f;
inline float kOpticReticleGain = 1.0f;
// SCOPE TUBE (magnified only): the objective lens this far ahead of the window, the same size -- the picture only where
// both line up from the eye (the scope shadow off its axis). 0 = none.
inline float kOpticTubeCm = 12.0f;
// OPTIC ALTERNATE (2026-12-13; user: a scope with a magnifier "triggers from ADS+Right dpad"; then: "call the setting
// 'Optic Alternate' with the same settings as the base optic, so we can select between holo and magnified as well as
// change the offsets"). Live 10:51-10:52: each ADS + d-pad right flips the gun item's +0x9C between 2 and 1 (the game's
// sight in use; with it a byte at [item+0x2D0]+0xC2 and the flip angles on gun component vtable GRB.exe+4A3D528
// +0x3D0 / +0x3D4). Then (user: "if you have the exact value to look for optic mode, go ahead and get rid of that manual
// setting"): the scope attachment's own mode -- [[gun item +0xD8]] +0x88 + 4 * 4, the scope slot -- 0 = the base set, else
// the alternate set below (live: mode 0 with sight 2, mode 1 with sight 1, flipping together).
inline char gOpticAlternateNote[64] = "";
inline int kOpticAltSight = 2;
inline float kOpticAltMag = 4.0f;
inline float kOpticAltLensCm[3] = {0.0f, 0.0f, 4.0f};
inline float kOpticAltLensRadiusCm = 1.6f;
inline float kOpticAltZeroM = 100.0f;
inline float kOpticAltElevCm = 0.0f;
inline float kOpticAltWindCm = 0.0f;
inline float kOpticAltDotMoa = 2.0f;
inline float kOpticAltReticleDeg = 2.5f;
inline float kOpticAltReticleGain = 1.0f;
inline float kOpticAltTubeCm = 12.0f;
inline char gOpticProfileNote[96] = "no optic yet";
// The optic on the gun now (game thread): its profile's values into the settings (the last one's kept). 0 = none found.
void SetActiveOptic(unsigned long long key);
// VEHICLE PROFILES (vehicle.h; 2026-12-10): the "Vehicle profile" settings per vehicle (settings.cpp: "V<key>.<setting>",
// key = the vehicle body's first mesh piece id), the plain keys = the default. Type 0 = Auto (from the game's input action
// set; car, bike and boat share one set, so pick it once per vehicle). Controls 0 = Auto (car / boat steering wheel, bike
// handlebars, helicopter / airplane / drone flight stick, passenger none).
inline const char* const kVehicleTypeNames[6] = {"Auto", "Car", "Bike", "Boat", "Helicopter", "Airplane"};
inline int kVehicleType = 0;
inline const char* const kVehicleControlNames[5] = {"Auto", "Off", "Steering wheel", "Handlebars", "Flight stick"};
inline int kVehicleControls = 0;
inline float kWheelLockDeg = 135.0f;   // steering wheel: turned this far = full lock (each way)
inline float kBarLockDeg = 35.0f;      // handlebars: turned this far = full lock
inline float kStickThrowCm = 8.0f;     // flight stick: the hand moved this far from the grab = full stick
inline float kStickTwistDeg = 35.0f;   // flight stick: twisted this far = full right stick x (0 = off)
inline float kCollectiveCm = 12.0f;    // flight stick, left hand: up / down this far = full RT / LT (0 = off)
inline float kVehicleDeadzone = 0.06f; // of full input
inline char gVehicleProfileNote[96] = "not in a vehicle";
inline char gVehicleNote[96] = "not in a vehicle";
// The vehicle the player sits in (game thread): its profile into the settings. 0 = none / unknown.
void SetActiveVehicle(unsigned long long key);
// NVG PROFILES (2026-12-11, user: "Next we just need to setup profiles"): the "NVG profile" settings (the lens holes per
// eye) per NVG model (settings.cpp: "N<key>.<setting>", the key = game.cpp's hash of the pieces the NVG adds to the
// player; 0 = no NVG: the default).
inline char gNvgProfileNote[96] = "no NVG";
// (pieces: the ones identified as the NVG now; editing the profile links it to them, replacing its old link)
void SetActiveNvg(unsigned long long key, const std::vector<unsigned long long>& pieces);
// (2026-12-11, user: "we'll have to find a workaround" for a piece added after the NVG becoming its key) Each NVG key keeps
// the pieces it stands for ("NP<key>=<id>,<id>..." in the ini, with its profile); the active NVG is then the known one --
// its own profile, or parts learnt this session -- whose pieces are all on the player, whatever was added after it.
void NoteNvgPieces(unsigned long long key, const std::vector<unsigned long long>& pieces);
void NoteNvgLearnt(unsigned long long key);
unsigned long long FindNvg(const std::vector<unsigned long long>& onPlayer, std::vector<unsigned long long>* pieces);
// HAND-OFF (game.cpp BodyHandoffLevel; 2026-12-10, user: "find instances where, like in MOHW, we want to grant full
// animation control (including head) such as entering vehicles ... disable our overrides for animation from the shoulders
// down, so our arms still work"): what the game's animation gets back. 0 nothing, 1 below the shoulders (body facing,
// lean, crouch IK, body offset off; head and arms still ours), 2 everything (head, arms and gun too).
inline const char* const kHandoffNames[3] = {"Nothing", "Below the shoulders", "Everything"};
inline int kHandoffSeated = 1;
inline int kHandoffBoarding = 2;
// SEAT HEAD (game.cpp, First Person Head Bone; 2026-12-13, user: driving with the hand-off at "Below the shoulders" / "Nothing"
// "was allowing head animation through"): in a seat with the hand-off below Everything the head is ours -- the view turns
// with the vehicle and the headset only (game.cpp SeatHeadRotation), and the head's place in the vehicle is low-passed over
// this many seconds (0 = as animated): the torso's sway and bob don't reach the eyes.
inline float kSeatHeadSmoothSeconds = 0.5f;
inline float kBoardingSeconds = 2.5f;
inline char gHandoffNote[96] = "";
// RECORD ANIMATION INPUTS (game.cpp SigOpenWindow): the button logs every animation graph input that changes for 10 s.
bool ConsumeRecordInputsButton();
bool ConsumeCullTraceButton(); // CULLING TRACE (culltrace.cpp)
bool ConsumeNvgLearnButton(); // NVG PART LEARNING (culltrace.cpp)
// VR AIM (2026-11-29; game.cpp VR AIM): the shots leave the gun's wb-Muzzle along its barrel (the player's shot
// provider delegate wrapped), not from the muzzle toward the camera's crosshair.
inline bool kAimFromGun = true;
inline char gAimNote[72] = "draw a gun";
inline bool kNoSpread = true;             // (2026-11-29) game setting 0x3b kept at 0: the per-bullet camera spread / convergence
                                           // skipped (game.cpp NO SPREAD)
inline bool kNoRecoil = true;             // the recoil's kick (GRB.exe+36E0620, written into the aim angles) cleared each frame
// THIRD PERSON (user 2026-12-02: "any first person specific settings need to be toggled off en masse when that is
// enabled ... even [those] not shown in our settings table"). Every first-person-only behaviour checks
// FirstPersonFeatures(); kThirdPersonMode is set by the Third Person view profile (VIEW PROFILES below), never by hand.
// RULE (user 2026-12-02: settings turned off must stay off when switching back): the gate NEVER writes a setting.
// Each first-person feature tests `setting && FirstPersonFeatures()` where it runs, so 3rd person only masks them;
// turning it off again gives back exactly the user's own choices (nothing saved, nothing restored, nothing to drift).
inline bool kThirdPersonMode = false;
// FIRST PERSON HEAD BONE (view profile 3, 2026-12-11; user: "a new first person view mode ... starting from scratch. For now
// the only thing I want the view mode to do is assign the camera to the head bone with an offset and hide the same meshes as
// the other first persons"): set by the profile, never by hand. It masks every first-person feature the way Third Person
// does (FirstPersonFeatures() false, no pose edits at all -- game.cpp ApplyPoseEdits), the lean too; only the mesh hiding
// and its own eye placement (stereo.cpp) run. The eyes: the bone named Head + kHeadBoneEyeCm (right / forward / up, in the
// character's frame at the head's neutral -- taken at the first reading and at each recenter -- turned with the head bone's
// animated rotation from there); the view's rotation is the headset's.
inline bool kHeadBoneView = false;
inline volatile bool gHeadBoneNeutralReset = false; // (the recenter button: the head's neutral taken again)
inline float kHeadBoneEyeCm[3] = {0.0f, 9.25f, 6.15f};
// HEAD BONE BODY IK (game.cpp HeadBoneIk, 2026-12-11): real head movement moves the head bone through the body -- the spine
// leans, then the hips shift / drop with the legs bent (feet planted); the head turns with the headset.
inline bool kHeadBoneIk = true;
inline bool kHbHeadTurns = true;
// (2026-12-12) HEAD DIRECTION "Body follows hands and movement" (game.cpp HeadBoneIk step 0): chest toward the hands, legs the
// way you move, the view from the right stick + the headset only; the camera is steered to the chest. (First: the body
// turned to the game camera's yaw while standing too; the camera was steered to
// that yaw (the right stick's), not to the head.)
inline bool kHbBodyFacesCamera = true;
inline float kHbMaxLeanDeg = 35.0f;
inline float kHbMaxHipShiftCm = 30.0f;
inline float kHbMaxCrouchCm = 80.0f;
// ADJUST ANIMATION FOR (game.cpp HbAdjustAnimation, view profile 3; 2026-12-12, user: "turn the cancel animation for section
// into an 'adjust animation for' and then have a number of settings to adjust how that animation affects us ... for the
// root maybe we want some rotation from xy but not z, and from position xyz we want 1.0 full effect"; "dynamic, like when
// specific animations play on top of the regular animation (like for climbing), I'd prefer a fuller effect"). Per part
// (0 the root, 1..10 the body parts as Preserve Animation For:), how much of the animation's own motion away from the
// reference pose gets through: rotation about X / Y / Z, position X / Y / Z (in the bone's parent's axes -- the model's for
// the root: Z = up), 0 = the reference pose (the root: its base facing at the origin), 1 = the animation as it is. All 1 by
// default (nothing changed). kHbAnimBoost: while a special animation plays (a first guess at spotting one, game.cpp,
// logged), every
// strength goes toward 1 over kHbAnimBoostSeconds.
constexpr int kHbAnimParts = 11;
inline const char* const kHbAnimPartNames[kHbAnimParts] = {"Root",     "Hips",      "Legs",          "Torso",        "Neck, head",   "Face",
                                                           "Left arm", "Right arm", "Gear, weapon", "Left fingers", "Right fingers"};
inline int kHbAnimEdit = 0; // the dashboard's part selector
inline float kHbAnim[kHbAnimParts][6] = {{1, 1, 1, 1, 1, 1}, {1, 1, 1, 1, 1, 1}, {1, 1, 1, 1, 1, 1}, {1, 1, 1, 1, 1, 1}, {1, 1, 1, 1, 1, 1}, {1, 1, 1, 1, 1, 1},
                                         {1, 1, 1, 1, 1, 1}, {1, 1, 1, 1, 1, 1}, {1, 1, 1, 1, 1, 1}, {1, 1, 1, 1, 1, 1}, {1, 1, 1, 1, 1, 1}};
// (2026-12-12, user: "that Smoothing time setting that can smooth out jittery animation ... one for both Rotation and
// Position") Per part, a low-pass on each bone's adjusted local rotation / position (time constant, s; 0 = off): slow,
// large motion passes, fast jitter is filtered. Goes to 0 with the full-animation boost.
inline float kHbAnimSmooth[kHbAnimParts][2] = {};
// (2026-12-12, user: "a per bone group full animation blend amount") How far each part goes toward the full animation in
// a special move (0 = its own strengths stay, 1 = all the way); the smoothing fades by the same share.
inline float kHbAnimFull[kHbAnimParts] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
inline bool kHbAnimBoost = true;
inline float kHbAnimBoostSeconds = 0.3f;
inline char gHbAnimNote[96] = "";
// (2026-12-12, user: in First Person Head Bone "ADS isn't cancelled out in any way and reticle appears": the head bone mode is
// first person -- the ADS / reload animation blocks, fire ready, manual reload and the shoulder-swap block apply there too;
// only the head sticks (Animation off) stay out of it, checked where they run.)
inline bool FirstPersonFeatures() { return !kThirdPersonMode; }
// VIEW PROFILES (2026-12-06, user: "For the center column I want it to be profiles like we had for weapons in MOHW that
// you can select through"). Every value in the Body column is kept per profile (settings.cpp: "P<n>.<key>" in the
// ini); the profile row at the top of the column steps through them. Each profile also fixes and hides some settings:
//   0 Third Person: eyes at the head bone off (the game camera), kThirdPersonMode on; the eye placement, standing eye
//     height and view anchor settings hidden.
//   1 First Person Immersive: eyes at the head bone on, head follows the headset on (both hidden); view anchor off,
//     hidden.
//   2 First Person Smoothed: as 1, with the view anchor settings shown (on by default) and, while it is on, the settings
//     it overrides hidden (head movement moves the view, animation strength, the lean section).
constexpr int kViewProfileCount = 4;
inline int kViewProfile = 3; // (2026-12-13 alpha 3, user: First Person Head Bone is the default; earlier First Person Smoothed)
inline bool kRecenterOnMenuExit = false; // (per profile) recenter + standing height when a menu closes (stereo.cpp)
inline const char* const kViewProfileNames[kViewProfileCount] = {"Third Person", "First Person Immersive", "First Person Smoothed",
                                                                 "First Person Head Bone"};
// VIEW ANCHOR (2026-12-06, user: "I want to always ensure the head is lined up exactly with the camera every single
// time, that it doesn't bounce around the camera with animation, and that the body can be moved out from under the
// camera"; "a separate setting that doesn't turn off our settings in the ini but functionally turns them off so they
// don't conflict"). The camera's head point = the head's place (relative to the player) smoothed over kViewAnchorSmoothMs
// (0 = unsmoothed: whatever animation the keep settings let through), the headset's full positional offset on top; the
// head is pinned to the camera at the last stage, position (the neck moved, head sticks 2) and rotation (exactly the
// headset's). While on, these are masked like FirstPersonFeatures() masks (never written): head sticks -> 2, head
// follows headset on, head look max off, head rotation from animation off, positional head on. (The lean works with it since
// 2026-12-10: its head shift is kept out of the smoothing, game.cpp.)
inline bool kViewAnchor = false;
inline int kViewAnchorSmoothMs = 400;
inline bool ViewAnchorOn() { return kViewAnchor && kFirstPerson && FirstPersonFeatures(); }
inline int HeadSticksMode() { return ViewAnchorOn() ? 2 : 0; } // (the "Head sticks to the view" setting was removed 2026-12-06)
inline bool HeadFollowsHeadsetOn() { return kHeadFollowsHeadset || ViewAnchorOn(); }
inline bool PositionalHeadOn() { return kPositionalHead || ViewAnchorOn(); }
inline bool LeanOn() { return kLean && !kHeadBoneView; } // (2026-12-10, user: "The leaning mechanics should be available to all view modes")
// WHOLE BODY INTO THE MODEL POSE (2026-11-29; game.cpp): at the last stage our whole pose goes into the model-space
// pose [owner+0x200], where the game blends its raise / ADS transitions; off = only the head / arm / gun subtrees.
inline bool kModelPoseWhole = true;
// ADS FROM ALIGNMENT (2026-11-29; game.cpp): an eye lined up with the gun's sight line holds the game's ADS (LT).
inline bool kAdsFromAlignment = true;
inline float kAdsSightHeightCm = 10.0f;     // the sight line above the bore (wb-Muzzle along the barrel), cm
inline float kAdsAlignCm = 4.0f;           // an eye this close to it = aligned (released past 1.5x), cm
// CANCEL ADS CAMERA (2026-12-03; game.cpp ADS AIM BEHAVIOR). Every ADS press / release turned the game camera 1-14 deg
// in one step (log 18:25): the aim component swaps its aim behavior (hip <-> ADS) and each behavior pushes its own
// camera setup (behavior data +0x190). On: while the game asks for ADS its chooser's answer is replaced with the hip
// behavior -- no camera switch (the ADS stance / animation still plays). (v0.75: the old "ADS
// camera" 0-3 is this toggle = its mode 3; the camera-setup swaps 1 / 2 were removed.)
inline bool kCancelAdsCamera = true;
// SHOULDER SWAP CAMERA (game.cpp AimDescHook, 2026-12-11; user: "shoulder swap will allow us to do left hand primary grip for
// free, we just need to stop the camera from moving"): a swap makes the aim-behavior chooser answer the other shoulder's
// behavior (its own camera setup); the answer is kept at the right-shoulder one so only the hands swap. Experimental.
inline bool kHoldShoulderCamera = false; // (REMOVED from the dashboard 2026-12-11: the chooser answers many hip behaviors -- cover, crouch -- not two)
// SCOPE GLASS (2026-12-07): the optic's see-through glass is its LOD 0 model; the picker GRB.exe+4AD1C0 takes the first
// level whose distance (mesh resource +0x180[i]) is above the metric, and the optic's LOD 0 distance is 0 at the hip
// (never reached) -- the game's ADS writes 0.10 there (live 09:30). This value goes there instead while it is larger
// (always, the game's ADS 0.10 too; negative allowed -- the picker adds a margin to the threshold, user: 0.01 still
// cleared far out); 0 = the game's. Metric ~0.1 = the eye ~80 cm behind the muzzle.
inline float kScopeGlassDist = 0.15f;
// SHOOTER STANCE (2026-12-05; was the "graph at the hip" test, user: "setting one gives us the ADS stance movement
// animations but does not affect speed, so go ahead and change that setting to permanent shooter stance"). With a gun
// in the hands the animation graph gets the ADS stance each frame (variable 0x4898B86A = 1, flags 0x4BD7CFBA /
// 0x76E084B5 = 1, through the input object's own setters) while the game's logic stays at the hip (its reads of those
// inputs answered with its own values). Lets go while the game sprints (speed level 3) or isn't in the hip / ADS stance.
// Off by default (user: forcing it on may cause animation issues when interacting with the world). Dashboard "Shooter
// Stance" under Skeleton (per view profile). 2026-12-06: the CUSTOM ADS STATE merged in -- with it on, lined-up sights
// (ADS from alignment) no longer hold LT: the ADS speed multipliers apply instead, and LT stays the game's own ADS at
// its own speed. (The root hold and the strafe-hold test went in the same refactor.)
inline bool kShooterStance = false;
// THIRD PERSON, REMADE (2026-12-13, user: "remake the third person profile, basing it off our newest first person, with
// everything 100 percent game animation except the head and neck. In third person we restore reticle aim and use head look
// to aim(inputs still allowed)"). In Third Person:
//   - the game's whole animation plays untouched: no pose edit runs but the head and neck below (game.cpp ApplyPoseEdits),
//     and arm IK, the gun on the controller, shots from the gun, ADS from alignment, the old head lock and the shooter
//     stance are masked where they run (the helpers below: the settings themselves are never written);
//   - the game's own aim: its ADS, its reticle, its shots from the camera through the reticle;
//   - the game camera is steered to where the headset looks (stereo.cpp CAMERA STEER, always in this profile); the turn
//     stick still turns the view;
//   - HEAD AND NECK (game.cpp ThirdPersonHead, kTpHeadLook): the head bone turned to where the headset looks -- at most
//     kTpHeadYawDeg either side of the chest's facing and kTpHeadPitchDeg up / down; a look further round than that (back
//     past the shoulder) eases the head back to the animation's own over the next 60 deg; the neck takes kTpNeckShare of
//     the turn; smoothed over kTpHeadSeconds. Fades out in special moves (ACTION WATCH), when the chest isn't upright
//     (prone, climbing) and with the hand-off at Everything.
inline bool kTpHeadLook = true;
inline float kTpHeadYawDeg = 80.0f, kTpHeadPitchDeg = 50.0f;
inline float kTpNeckShare = 0.35f;
inline float kTpHeadSeconds = 0.12f;
inline char gTpHeadNote[64] = "";
inline bool ThirdPersonHeadOn() { return kThirdPersonMode && kTpHeadLook; }
inline bool ArmIkOn() { return kArmIk && FirstPersonFeatures(); }
inline bool WeaponToControllerOn() { return kWeaponToController && FirstPersonFeatures(); }
inline bool AimFromGunOn() { return kAimFromGun && FirstPersonFeatures(); }
inline bool AdsFromAlignmentOn() { return kAdsFromAlignment && FirstPersonFeatures(); }
inline bool ShooterStanceOn() { return kShooterStance && FirstPersonFeatures(); }
// (SHOOTER STANCE INPUTS test, 22:1x, user, shooter stance on: stance variable alone or aiming flag alone = the normal
// stance facing the movement; the stance flag (with or without one other) = the shooter pose facing the movement; the
// stance variable + the aiming flag (5, or all 7) = the shooter pose facing the camera. No input gives the normal stance
// facing the camera -- the forward walk belongs to the shooter pose. Removed; SHOOTER STANCE LEGS covers the feet.)
inline char gAdsNote[72] = "draw a gun";
inline char gWeaponNote[72] = "Prop_RightHand"; // live note (game thread)
// Hand offsets (2026-11-28, user: the hands sat at the controller's tip, not the palm): the wrist target moved from the
// controller's tracking origin (SteamVR's raw device pose) in the controller's own frame, cm, per hand (left, right):
// forward (along the controller), up, outward (away from the body: left -x, right +x). stereo.cpp ARM IK.
// (2026-12-13, user: "make the offsets now work from the wrist attachment and make the wrist attachment our default for
// arm IK ... get rid of that setting and 0 out my hand offsets") The wrist target = the controller's render model "base"
// (its bottom end) + these offsets, in the controller's axes; without a "base", from its tracking origin. game.cpp
// WristInController.
inline float kHandForwardCm[2] = {0.0f, 0.0f};
inline float kHandUpCm[2] = {0.0f, 0.0f};
inline float kHandOutCm[2] = {0.0f, 0.0f};
// GRAB POINT (2026-12-10, user: "make it so the grip interaction is centered between the base of the controller and tip,
// should just need a 1 time offset calibration"): where grabs test from (body slots, magazine, pouch, secondary grip),
// halfway from the wrist target (above) to the controller's tip (its render model's "tip"), plus this adjustment along the
// controller's own axes, one for both hands.
inline float kGrabForwardCm = 0.0f; // (adjustment from halfway between the wrist target and the controller's tip)
inline float kGrabUpCm = 0.0f;
// Hand rotation (2026-11-29, fixed mapping as in MOHW / AvP; Calibrate hands removed): the controller -> hand bone
// rotation, about the controller's own axes, degrees: pitch (right axis), yaw (up axis), roll (forward axis). Saved.
inline float kHandPitchDeg[2] = {-49.0f, -49.0f};
inline float kHandYawDeg[2] = {7.0f, 7.0f};
inline float kHandRollDeg[2] = {8.0f, 8.0f};
// BODY OFFSETS (2026-11-28, user: "recreate the body offsets from both AVPVR and MOHWVR"; game.cpp BODY OFFSETS). In
// the character's frame. MOHW: body right / up / forward from the view (the eyes stay where they are). AvP: torso
// turn from the stomach, each shoulder outward / up / forward.
inline float kBodyRight = 0.0f, kBodyUp = 0.0f, kBodyForward = 0.0f; // m
inline float kTorsoTurnDeg = 0.0f;                                   // + turns the chest left
inline float kShoulderOutCm[2] = {0.0f, 0.0f};                       // (left, right) away from the body
inline float kShoulderUpCm[2] = {0.0f, 0.0f};
inline float kShoulderForwardCm[2] = {9.0f, 9.0f};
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
inline bool kMeshShown[kMeshPieces] = {true, true, false, false, true, false, false, true, false, true, true, true, true, true, true, true,
                                       true, true, true, true, true, true, true, true, true, true, true, true, true, true, true, true};
inline char gMeshNote[48] = "";            // live: how many pieces the player has
// (CUTSCENE HEAD VIEW: the user's own profile's pieces, kept while a temporary profile is in force)
inline bool gUserMeshShown[kMeshPieces] = {};
inline bool gUserHideBodyAll = false;
// ANIMATION OFF (2026-11-28, user: "0 all bone animation so we can peel back the layers"): every bone but the root of a
// part not preserved = the skeleton's static reference pose [owner+0x1F0], under our edits (game.cpp ANIMATION OFF).
// ALWAYS ON since 2026-12-03 (user: "each body part already has an animation off toggle, remove the universal
// toggle"): all parts preserved = the full animation. No longer a setting.
constexpr bool kAnimationOff = true;
// "Preserve Animation For:" (game.cpp BODY PARTS): 0 root, hips and the other rigs, 1 legs, 2 torso (spine, chest),
// 3 neck and head, 4 face, 5 left arm, 6 right arm, 7 gear and weapon bones, 8 / 9 the left / right fingers (the hand
// bone's descendants but Prop_*Hand: the grip pose, the IK keeps the hand itself). Defaults = the user's tested set
// (2026-12-03): hips, legs, gear, fingers.
constexpr int kBodyParts = 10;
inline bool kAnimKeep[kBodyParts] = {true, true, true, false, false, false, false, true, true, true};
// (EDIT AT THE LAST STAGE ONLY, 2026-12-03: no longer a setting -- user: it "fixed all animation artifacts". Every bone
// edit is solved and written once per frame at the last stage; game.cpp.)
// ROOT FACES THE CAMERA (test, 2026-12-03, user: "forces the root to face the same direction as the camera to see if the
// root or the character's capsule is what dictates the movement facing animation"): the root bone's rotation = the
// base facing turned to 1 the game camera's yaw, 2 the headset's yaw (in the character's frame); its position stays.
// Works with Animation off on or off. Dashboard "Lock root to camera forward" in Skeleton (2026-12-03, user: it fixed the
// body facing; the head turn limit is measured from it, game.cpp RootFaceYaw).
// (2026-12-10, user: "we always want the body facing movement direction") 3 = the way the player moves (the stick's
// direction, held when stopping); 4 (experimental, user: "the body adjusts to the center point between the hands") = from
// the head toward the point between the controllers, held while the hands are down. game.cpp RootFaceYaw.
inline int kRootFacesCamera = 3;
// TIMED BODY TURN (modes 3 / 4; game.cpp RootFaceYaw): a new facing is turned to over this long, along the curve (0 linear,
// 1-2 relaxed: slow start, most of the turn at the end; 3-4 steep: most of it at the start).
// Body faces 3 / 5: the legs face the way the player moves up to this far either side of the head's facing, then the
// opposite way (moving backward instead of turning round). 180 = no limit.
inline float kLegsFaceLimitDeg = 90.0f;
inline float kBodyTurnSeconds = 5.0f;
inline int kBodyTurnCurve = 2;
// SPLIT BODY FACING (Body faces 5; game.cpp): the share of the chest's turn toward the hands the hips take (the spine the rest).
inline float kBodySplitHips = 0.5f;
// (Body faces 5) The chest's follow of the hands, timed like the body turn (same curve), seconds.
inline float kChestTurnSeconds = 0.3f;
// (2026-12-10, user: "the chest can point behind the player ... a limit, current default to 80 degrees, to how far to the
// sides the chest can go. That way if both hands go behind the body the chest won't follow") Body faces 5: the chest's turn
// from the legs; 4: the body's from the head. Past it, it stays at the limit on the side it was on.
inline float kChestTurnLimitDeg = 80.0f;
// CHEST DAMPING (2026-12-14, user: a hand reaching for the magazine shouldn't turn the chest; game.cpp HandsCenterYaw): a hand
// (not the gun hand) within kChestDampNearCm of the torso holds the chest's facing; free again past kChestDampFarCm. 0 = off.
inline float kChestDampNearCm = 18.0f;
inline float kChestDampFarCm = 30.0f;
// MOVEMENT FOLLOWS THE HEAD (2026-12-10, user: "forward movement never followed the head"; hooks.cpp): the left stick turned
// from the game camera's yaw (which moves the player) to the head's, so forward = where the head looks.
inline bool kMoveFollowsHead = true;
// CAMERA FOLLOWS HEAD (2026-12-10, user: "It is important we solve for this so that multiplayer allows the other player to
// see facing direction"; stereo.cpp CAMERA STEER). The game camera only turns with the right stick, so the virtual pad's
// right stick steers it (closed loop) to where the head looks, yaw and pitch; the view no longer turns with the game
// camera but with our own turn (the controller's turn stick, kTurnSpeedDeg). When the game holds its camera (the stick
// doesn't move it: vehicles, scenes) the view goes back to following it, and steering is tried again every 3 s.
inline bool kCameraFollowsHead = true;
inline float kTurnSpeedDeg = 120.0f;
// (2026-12-10, user: the world markers "are a bit slow to place themselves, fast head movement takes them away") How hard
// the right stick chases the head: full stick at this far off (it was 25 deg).
inline float kCameraFollowFullDeg = 8.0f;
inline char gCameraFollowNote[96] = "";
// BONE MOTION LOG (test, 2026-12-03; game.cpp): every 5 s, the head's parent chain from the head down to the furthest
// bone that moved -- each one's own yaw per movement direction and how much it turns / shifts, still vs moving.
inline bool kBoneMotionLog = false;
inline char gPoseSourceNote[72] = "-1 = graph output";  // live notes, written by the game thread
inline char gHeadBoneNote[72] = "-1 = auto";

// ---- RIGHT: weapons and in-game ----
inline bool kThumbrestBumpers = true;      // thumbrest double tap = LB (left) / RB (right)
inline bool kGripDoubleTapBumpers = true;  // grip double tap = LB / RB, only on controllers without a thumbrest
inline bool kBothRestsStart = true;        // both thumbrests held together = Start
inline float kBothRestsSeconds = 0.6f;     // how long
inline float kStickFullDeflection = 0.92f; // VR stick travel that counts as full
// CUSTOM MOVE SPEEDS (2026-12-05, user: "a speed setting for two modes, ADS and Default, split into forward, lateral,
// and backwards multipliers. All 0-1 where 1 is the game's max running speed (not sprint speed)"). The game's movement
// step (GRB.exe+3616470, and GRB.exe+35FBC40 for the animation's speed) scales the move by GRB.exe+35A8C30: the
// posture's speed stat (stand / crouch / prone, GRB.exe+5B5E928 / 920 / 918), x the sprint stat (930) when sprinting,
// x the ADS stat (990) and the gun's ADS mobility when GetStance says ADS. The player's stat object gets its own vtable
// copy (game.cpp CUSTOM MOVE SPEEDS): the posture stat comes back x our multiplier, blended by the stick's direction
// (the stick the game gets, relative to the view) from forward / lateral / backward; in ADS that one GetStance call is
// answered "hip" so 1 = the run speed there too. Sprinting is left alone. Off = the game's own speeds (ADS slowdown).
// With the Shooter Stance (2026-12-06, the custom ADS state merged into it) the ADS multipliers are the lined-up sights'
// (no LT held then) and the game's own ADS on LT keeps its own speed.
inline bool kMoveSpeedCustom = true;
inline float kMoveSpeedForward = 1.0f;
inline float kMoveSpeedLateral = 0.9f;
inline float kMoveSpeedBackward = 0.75f;
inline float kAdsSpeedForward = 0.7f;
inline float kAdsSpeedLateral = 0.65f;
inline float kAdsSpeedBackward = 0.5f;
inline float kTurnSmoothingMs = 30.0f;    // (2026-11-29) the game's yaw low-passed for the view and the hands, ms time constant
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
    Choice, // an int stepped through the names in Entry::choices ([<] name [>]), wrapping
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
    const char* const* choices = nullptr; // Choice: the name of each value min..max
    // (2026-12-14, MOVABLE ATTACHMENTS) Int / Float rows: an inline LOCK toggle and / or an inline RESET button, drawn left
    // of the step buttons. The lock is a plain bool of the caller's (saved through a hidden row of its own).
    bool* lock = nullptr;
    bool reset = false;
    float resetTo = 0.0f;
};
// settings::Adjust step codes for the inline controls (dashboard.cpp)
constexpr int kStepLock = 1 << 29, kStepReset = (1 << 29) + 1;
int EntryCount();
const Entry& EntryAt(int i);
float ValueOf(const Entry& e);
// Steps a setting (toggles flip) and saves the ini. Buttons run their action.
void Adjust(int i, int steps);
// Whether the dashboard shows entry i now (VIEW PROFILES: per profile, and the view anchor hides what it overrides).
bool EntryVisible(int i);
void Load(); // once at start, before anything reads a setting
// DllMain, before the game reads its own GRB.ini: a [Quality And Performance] Supersampling above 1.00 (only the
// mod's removed setting ever wrote one; the menu stops at 100%) goes back to 1.00. A value <= 1 is the game's own.
void PatchGameIni();
const char* PatchGameIniNote(); // what PatchGameIni did, for the log (it can't log itself)
// GAME GRAPHICS BASELINE (settings.cpp): the "Apply the game graphics baseline" button -- GRB.ini's graphics to the
// v0.85 baseline now, and again at the next launch before the game reads it (PatchGameIni).
void ApplyGraphicsBaseline();
inline char gGfxNote[96] = "press: GRB.ini to the v0.85 baseline, then restart";

// Button actions, consumed by whoever handles them.
bool ConsumeRecenterButton();
bool ConsumeStandingHeightButton(); // "Set standing height" (stereo path)
void PressRecenterStanding();       // the recenter + standing height button (also on leaving a menu)
void SaveNow();                     // writes bpvr_settings.ini (a value set by code, not the dashboard)
bool ConsumeBoneListButton(); // "Write bone list" (game thread)
bool BoneListPending();       // pressed, not yet written
bool ConsumeMeshListButton();       // "Write mesh list" (game thread)
bool ConsumeUiListButton();         // "Write UI list" (game thread)
bool ConsumeUiScanButton();         // "Find UI players" (game thread)

} // namespace bpvr::settings
