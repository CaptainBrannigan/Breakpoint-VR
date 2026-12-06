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
inline float kRenderScale = 1.65f;          // render buffer vs window (windowed); the dashboard value, used from the next launch
inline float gActiveRenderScale = 1.5f;    // the scale in effect: kRenderScale as loaded at startup (live changes broke the
                                           // engine's sizes: wrong eye offset, slow; 2026-11-25)
inline int kProjectionMode = 2;            // 0 centred + crop; 1 off-centre up/down only (both eyes share it, so the
                                           // right eye stays inside the left eye's occlusion buffer); 2 off-centre both
                                           // axes (live 2026-11-25, two-view: right eye's outer edge occlusion-culled)
inline bool kSunTileFix = true;            // the sun-lighting tile classification's tile frustum offset corrected to the eye's
                                           // off-centre frustum (suntiles.cpp; mode 2's shadow box / light leak). AER only.
                                           // Live 2026-11-27: the game writes the centred offset; corrected, the leak went
inline bool kSubmitWithPose = true;        // stamp each frame with the head pose it was rendered for
inline int kRenderPoseLagFrames = 1;       // frames between the game's frame callback and the Present that shows it
inline float kIpdOffsetMm = 0.0f;          // mm added to the headset's IPD (half outward on each eye; negative = closer)
// Alternating eye (AER) and what it depends on.
inline bool kAlternatingEye = true;       // alternating-eye rendering: one eye per frame (the other view skipped, view
                                           // +0x92), pairs sharing one head pose published together (stereo.cpp)
inline bool kWaitForGpuReadbacks = true;   // the game's do-not-wait GPU readbacks (Map READ on the immediate context) wait
                                           // for the GPU instead of coming back "still drawing" and being skipped. Fixes
                                           // the AER pop-in (live 2026-11-26, no fps cost seen; readback.cpp)
inline bool kTaaPerEyeHistory = true;      // each eye its own TAA history, previous camera and ping-pong in the game's one
                                           // TAA object (taa.cpp); off: the eyes share it as the game does (ghosting)
// PREVIOUS FRAME PER EYE (taa.cpp NoteAerFrame, 2026-12-04, user: distant leaves shimmer in projection mode 2 only): the
// eye's own previous frame for the whole frame, not just the TAA run, so meshes that write their own motion measure it
// against their own eye. 0 off; 1 the previous projection block; 2 every previous block but the pose. Test setting.
inline int kAerPrevPerEye = 0;
// Game effects the in-game menu can't switch off (game.h GAME EFFECTS). On = the game's own setting, off = forced off.
inline bool kAntiAliasing = true;          // off: the AA flag, Temporal Injection and the TAA jitter, all off
inline bool kReflections = false;           // screen-space reflections (the menu's lowest quality still has them on)
inline bool kLensFlare = false;            // lens flare (not in the menu)
inline bool kDepthOfField = false;         // depth of field (not in the menu; blurs the arms / gun at the hip; postfx.cpp)
inline char gDofNote[32] = "";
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
inline int kHeadBone = 160;                 // -1: the auto head point (centroid of the head cluster, logged); else this bone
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
// UPPER BODY LEAN (2026-12-02; stereo.cpp / game.cpp): the head's horizontal movement leans the upper body (the camera
// rides the head), up to the camera radius; past the input radius the lean walks you (left stick), up to full at the max
// radius, shaped by the curve (0 linear, 1 relaxed, 2 more relaxed, 3 steep, 4 more steep). First person only.
inline bool kLean = true;
inline float kLeanCameraCm = 25.0f;
inline float kLeanFwdStartCm = 65.0f, kLeanFwdMaxCm = 65.0f;   // forward / back: input begins, full
inline float kLeanSideStartCm = 65.0f, kLeanSideMaxCm = 65.0f; // lateral: input begins, full
inline int kLeanFwdCurve = 0, kLeanSideCurve = 0;              // 0 linear, 1 relaxed, 2 more relaxed, 3 steep, 4 more steep
// ADS DETAIL (test, 2026-12-02; game.cpp): 0 off; 1 the player entity flags +0xB4 bit 0x200 (set by ADS) held on (live
// 13:38: no effect); 2 the player's animation owner +0xB8 bit 0x800 held clear (ADS: 0xF6D -> 0x76D); 3 both.
inline int kForceAdsDetail = 0;
// HEAD STICKS TO THE VIEW (game.cpp): 0 off; 1 the head bone placed at the camera at the last stage; 2 the neck moved so
// the head lands there (the head and everything on the neck as one).
inline int kHeadSticks = 0;
inline char gLeanNote[72] = "-";
inline bool kHeadRotationFromAnimation = true; // the head bone's animated turn (vs its neutral, learned standing
                                                // still) layered over the headset's rotation (game.cpp HEAD ROTATION)
inline float kHeadRotationStrength = 0.03f; // how much of that turn: 0 none, 1 all of it
// Head look (2026-11-27).
// Neck (2026-11-28, user: "the head is inherently slightly tilted downwards"): the head mesh turned by this, degrees,
// about the character's right (pitch, + up), up (yaw, + left) and forward (roll, + right ear down). Rotation only:
// the eye offset does the position (game.cpp BODY OFFSETS).
inline float kNeckPitchDeg = 0.0f, kNeckYawDeg = 0.0f, kNeckRollDeg = 0.0f;
inline bool kHeadBaseFromBindPose = true; // (2026-11-29) the head lock's neutral = the head in the reference pose, not
                                          // the animated head at the recenter (the idle's nod; game.cpp HEAD BASE)
inline bool kHeadFollowsHeadset = true;   // the character's Head bone turned to where the headset looks (game.cpp
                                           // HeadLock; also the test of writing the pose for the arm IK)
inline float kHeadLookMaxDeg = 90.0f;      // cap on that turn away from the body's facing
// Arm IK (2026-11-28): the hands to the controllers, two-bone IK in the pose right after the graph (game.cpp POSE EDITS).
inline bool kArmIk = true;                // arms follow the controllers (the gun rides Prop_RightHand)
inline int kIkHandBone[2] = {-1, -1};      // the IK's end bone per side (left, right): -1 = LeftHand / RightHand by name;
                                           // the chain is it, its parent and its grandparent
inline char gIkHandNote[2][72] = {"-1 = LeftHand", "-1 = RightHand"}; // live notes (game thread)
inline bool kWeaponToController = true;   // the gun follows Prop_RightHand (game.cpp GUN ATTACHMENT); without the arm IK
                                           // Prop_RightHand also goes to the weapon hand's controller (game.cpp WEAPON SOCKET)
inline bool kGunUseGrip = true;            // (2026-11-29) the gun held by its grip bone wb-HandRight on the IK'd hand bone (the
                                           // weapon hand's RightHand / LeftHand); off: its root on Prop_RightHand
// TWO-HANDED GRIP (2026-12-02, from MOHW VR; game.cpp): the off hand's grip near the barrel line holds the gun with both
// hands -- it turns about its grip so its wb-HandLeft points at the off hand, and the off hand's IK goes onto it.
inline bool kTwoHandedGrip = true;
inline float kTwoHandGrabRadiusCm = 12.0f; // the off hand this close to the barrel line
inline float kTwoHandReachCm = 70.0f;      // and up to this far along it from the weapon hand's grip
// MANUAL RELOAD (2026-12-02, game.cpp): the off hand pulls the magazine (the game's reload, its own dropped magazine),
// takes a new one from the chest pouches and seats it; no firing in between.
inline bool kManualReload = true;
inline float kMagGrabRadiusCm = 7.0f;      // the off hand this close to the magazine grabs it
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
// THE POUCH GRAB (MOHW's MagazinePouchGrab): 0 kept where it sat relative to the hand; 1 snapped into the hand at the hold
// but slid along the magazine's own vertical (the magwell line) to where the hand gripped it; 2 snapped at the hold. The
// hold: the magazine turned as the hand last held one pulled from the gun (else as grabbed), then by kMagHoldDeg (pitch,
// yaw, roll about the gun's right / up / forward at the magazine), moved kMagHoldCm (right, forward, up) from the hand.
// Snaps glide in over 160 ms.
inline int kPouchGrab = 0;
inline float kMagHoldCm[3] = {5.0f, 8.5f, 15.0f};
inline float kMagHoldDeg[3] = {25.0f, 0.0f, 15.0f};
inline float kPouchForwardCm = 30.0f;      // the pouch zone: ahead of the chest bone (Spine2)
inline float kPouchDownCm = -5.0f;         // below it
inline float kPouchRadiusCm = 24.0f;       // and this big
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
// VR AIM (2026-11-29; game.cpp VR AIM): the shots leave the gun's wb-Muzzle along its barrel (the player's shot
// provider delegate wrapped), not from the muzzle toward the camera's crosshair.
inline bool kAimFromGun = true;
inline char gAimNote[72] = "draw a gun";
inline bool kNoSpread = true;             // (2026-11-29) game setting 0x3b kept at 0: the per-bullet camera spread / convergence
                                           // skipped (game.cpp NO SPREAD)
inline bool kNoRecoil = true;             // the recoil's kick (GRB.exe+36E0620, written into the aim angles) cleared each frame
// SKIP RAISE (2026-11-29; game.cpp HookedPoint): from a fire pull / an ADS press until the shot / the ADS state, the
// player's animation graph is stepped this many extra times per frame, so the shouldering plays out at once. 0 = off.
inline int kRaiseFastForward = 0;
// THIRD PERSON (planned; user 2026-12-02: "any first person specific settings need to be toggled off en masse when
// that is enabled ... even [those] not shown in our settings table"). Every first-person-only behaviour checks
// FirstPersonFeatures(); the future 3rd person mode's toggle sets kThirdPersonMode. Not in the dashboard until that mode
// exists. Gated so far: FIRE READY AT THE PULL (game.cpp FIRE ACTION; always on in first person, no setting), HOLD ROOT
// IN SHOOTER STANCE (kHoldRootWhileFiring).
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
// Dashboard label "Lock hips lateral movement" (user 2026-12-03); the ini key stays HipsHeightOnly.
inline bool kHipsHeightOnly = true;
// HOLD ROOT IN SHOOTER STANCE (2026-12-02; game.cpp ANIMATION OFF; dashboard "Hold root in shooter stance", the ini key
// stays HoldRootWhileFiring): the root bone (never replaced by Animation off) keeps its value from just before while
// hip firing or aiming down sights and 1.5 s after -- the shooter stance (the same for both, user 2026-12-03) shifts the
// whole body back and down / turns it right through the root. First person only (FirstPersonFeatures).
inline bool kHoldRootWhileFiring = true;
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
// HOLD ADS STANCE (2026-12-05, user: "keep ADS and adjust speed values from our custom to the default when the rifle is
// brought up"): with a gun in the hands the virtual pad holds LT, so the game stays in its ADS stance -- the body faces
// the aim and strafes, instead of forcing the root to the head. A left stick click (sprint) lets go of it, the click
// passed on late so the game is out of ADS first, until the stick rests, LT or RT is pulled. (Off by default since
// 20:45: the held stance strafes but at the ADS walk speed; neither the ADS speed curve (19:57) nor sending the graph
// run / sprint (20:32) changed that: both removed.)
inline bool kHoldAdsStance = false;
// SHOOTER STANCE (2026-12-05; was the "graph at the hip" test, user: "setting one gives us the ADS stance movement
// animations but does not affect speed, so go ahead and change that setting to permanent shooter stance"). With a gun
// in the hands the animation graph gets the ADS stance each frame (variable 0x4898B86A = 1, flags 0x4BD7CFBA /
// 0x76E084B5 = 1, through the input object's own setters) while the game's logic stays at the hip (its reads of those
// inputs answered with its own values). Lets go while the game sprints (speed level 3) or isn't in the hip / ADS stance.
// HOLD ROOT IN SHOOTER STANCE holds the root while it is on. First person only. Off by default (21:4x, user: forcing
// it on may cause animation issues when interacting with the world -- in the stance the root had to be held so the body
// turn didn't stretch the IK hands away from the controllers).
inline bool kShooterStance = false;
// (SHOOTER STANCE INPUTS test, 22:1x, user, shooter stance on: stance variable alone or aiming flag alone = the normal
// stance facing the movement; the stance flag (with or without one other) = the shooter pose facing the movement; the
// stance variable + the aiming flag (5, or all 7) = the shooter pose facing the camera. No input gives the normal stance
// facing the camera -- the forward walk belongs to the shooter pose. Removed; SHOOTER STANCE LEGS covers the feet.)
// CUSTOM ADS STATE (test, 2026-12-06, user: "maybe we only use our custom ADS for our sight alignment ADS state, and
// leave the regular ADS state on the left trigger press for compatibility ... pushes the anim graph param where we're in
// forward facing ADS movement but with hip speed, and then set the ADS speed modifiers to only modify that custom
// state"). With the sights lined up (ADS from alignment) the virtual pad no longer holds LT: the graph gets the shooter
// stance instead (the ADS movement animations facing the camera, at the hip's speed, root held, legs turned back) and
// the ADS speed multipliers apply to it. The game's own ADS stays on the left trigger at its own speed (the custom move
// speeds leave it alone).
inline bool kCustomAdsState = false;
// ADS FACING TEST (test, 2026-12-05, user: "it's meant to see if without being in the shooter stance (ads) if we can
// force the model to face forward without locking the root"). At the hip (shooter stance off, the graph at the hip),
// these GetStance callers are told ADS -- the game's logic, not the animation (the stance machinery -- SetStance, the
// push, GRB.exe+2A23B40 -- and the movement speed factor never): 1 all the others, 2 GRB.exe+2A32780 (writes an
// orientation-like transform from the stance), 3 the locomotion speed controller (GRB.exe+29D4C10 / 29D5C30 / 29E1EC0 /
// 29E2050), 4 the 26 others. 0 = off.
inline int kAdsFacingTest = 0;
inline char gAdsNote[72] = "draw a gun";
inline char gWeaponNote[72] = "Prop_RightHand"; // live note (game thread)
// Hand offsets (2026-11-28, user: the hands sat at the controller's tip, not the palm): the wrist target moved from the
// controller's tracking origin (SteamVR's raw device pose) in the controller's own frame, cm, per hand (left, right):
// forward (along the controller), up, outward (away from the body: left -x, right +x). stereo.cpp ARM IK.
inline float kHandForwardCm[2] = {-15.0f, -15.0f};
inline float kHandUpCm[2] = {4.5f, 4.5f};
inline float kHandOutCm[2] = {3.5f, 3.5f};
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
// ROOT MODE (2026-12-02; bone 0 alone -- the "Hips" keep is the hips and the other rigs). It replaces the Root keep
// toggle (held at position 0: user, "by turning off the root the hips drop into the floor by the feet"; the root's
// local z is the PELVIS HEIGHT, live 21:00-21:04: 82.6-94.2 cm standing / crouching, 53-105 cm in a vault, x / y within
// +-23 cm, turned up to 69 deg off the facing). User: "negating head movement from root movement, turning off root
// animation but maintaining the hip position ... I suspect it'll be important for climbing over objects". With
// Animation off: 0 animated; 1 held -- no x / y, its rotation the model's facing, its height the animation's; 2 the
// same, the height smoothed (kRootSmoothMs: the walk bob gone, crouch / vault followed); 3 animated, the neck and head
// put back where mode 2's root would carry them (the body keeps the root's motion, the head and the view do not).
// Defaults = the user's tested set (2026-12-03: mode 3, smoothing 500 ms).
inline int kRootMode = 3;
inline int kRootSmoothMs = 1000;
// ROOT OFF (test, 2026-12-03; game.cpp ROOT OFF): bone 0 frozen whole (x / y 0, height and rotation as when switched
// on, over Root mode and the camera facing). User: to see whether the first-person ADS shift is the root.
inline bool kRootOff = false;
// (EDIT AT THE LAST STAGE ONLY, 2026-12-03: no longer a setting -- user: it "fixed all animation artifacts". Every bone
// edit is solved and written once per frame at the last stage; game.cpp.)
// ROOT FACES THE CAMERA (test, 2026-12-03, user: "forces the root to face the same direction as the camera to see if the
// root or the character's capsule is what dictates the movement facing animation"): the root bone's rotation = the
// base facing turned to 1 the game camera's yaw, 2 the headset's yaw (in the character's frame); its position stays.
// Works with Animation off on or off. Dashboard "Lock root to camera forward" in Skeleton (2026-12-03, user: it fixed the
// body facing; the head turn limit is measured from it, game.cpp RootFaceYaw).
inline int kRootFacesCamera = 2;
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
bool ConsumeUiListButton();         // "Write UI list" (game thread)
bool ConsumeUiScanButton();         // "Find UI players" (game thread)

} // namespace bpvr::settings
