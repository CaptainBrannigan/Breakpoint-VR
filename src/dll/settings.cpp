#include "settings.h"

#include "log.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

#include <windows.h>

namespace bpvr::settings {
namespace {

std::atomic<bool> g_recenterButton{false};
std::atomic<bool> g_standingButton{false};
std::atomic<bool> g_boneListButton{false};
std::atomic<bool> g_meshListButton{false};
std::atomic<bool> g_uiListButton{false};
std::atomic<bool> g_uiScanButton{false};
std::mutex g_saveMutex;

// Order = order within each column. Every note says briefly why the setting is there.
const Entry kEntries[] = {
    // LEFT: technical
    {"Stereo", "Rendering", "Engine stereo", Column::Technical, Kind::Toggle, &kStereo, 0, 1, 1, 0, "", "off: the flat game"},
    {"RenderScale", "Rendering", "Render scale (windowed)", Column::Technical, Kind::Float, &kRenderScale, 1.0f, 2.0f, 0.05f, 2, "x",
     "sharper; restart"},
    {"ProjectionMode", "Rendering", "Off-centre projection", Column::Technical, Kind::Int, &kProjectionMode, 0, 2, 1, 0, "",
     "2 exact, 0 / 1 centred"},
    {"IpdOffsetMm", "Rendering", "IPD offset", Column::Technical, Kind::Float, &kIpdOffsetMm, -15.0f, 15.0f, 0.5f, 1, "mm",
     "if eyes cross"},
    {"SubmitWithPose", "Rendering", "Submit with render pose", Column::Technical, Kind::Toggle, &kSubmitWithPose, 0, 1, 1, 0, "",
     "steadier image"},
    {"RenderPoseLagFrames", "Rendering", "Render pose lag", Column::Technical, Kind::Int, &kRenderPoseLagFrames, 0, 3, 1, 0, "frames",
     "pose to frame"},
    {"Recenter", "Rendering", "Recenter view", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0, "", "forward = here"},
    {"HudScale", "HUD", "HUD size (centred)", Column::Technical, Kind::Float, &kHudScale, 0.3f, 1.0f, 0.05f, 2, "", gHudNote},
    {"HudOffsetX", "HUD", "HUD offset right", Column::Technical, Kind::Float, &kHudOffsetX, -50.0f, 50.0f, 1.0f, 0, "%", "stereo, - = left"},
    {"HudOffsetY", "HUD", "HUD offset down", Column::Technical, Kind::Float, &kHudOffsetY, -50.0f, 50.0f, 1.0f, 0, "%", "stereo, - = up"},
    {"HudPerEye", "HUD", "HUD placed per eye", Column::Technical, Kind::Toggle, &kHudPerEye, 0, 1, 1, 0, "", "stereo: IPD for the HUD"},
    {"HudDistanceM", "HUD", "HUD distance", Column::Technical, Kind::Float, &kHudDistanceM, 0.5f, 10.0f, 0.1f, 1, "m", "how far it looks"},
    {"WriteUiList", "HUD", "Write UI list (bpvr_ui.txt)", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0, "", "every UI entry"},
    {"FindUiPlayers", "HUD", "Find UI players (memory scan)", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0, "", gUiScanNote},
    // Alternating-eye rendering and only what it depends on.
    {"AlternatingEye", "Alternating eye (AER)", "Alternating-eye rendering", Column::Technical, Kind::Toggle, &kAlternatingEye, 0, 1, 1,
     0, "", "one eye a frame"},
    {"WaitForGpuReadbacks", "Alternating eye (AER)", "Wait for GPU readbacks", Column::Technical, Kind::Toggle, &kWaitForGpuReadbacks,
     0, 1, 1, 0, "", "fixes mesh pop-in"},
    {"TaaPerEyeHistory", "Alternating eye (AER)", "TAA history per eye", Column::Technical, Kind::Toggle, &kTaaPerEyeHistory, 0, 1, 1,
     0, "", "no eye ghosting"},
    {"AerPrevPerEye", "Alternating eye (AER)", "Previous frame per eye", Column::Technical, Kind::Int, &kAerPrevPerEye, 0, 2, 1, 0, "",
     "mode 2 leaf shimmer"},
    {"SunTileFix", "Alternating eye (AER)", "Sun tiles: eye's frustum", Column::Technical, Kind::Toggle, &kSunTileFix, 0, 1, 1, 0,
     "", "fixes light leak"},
    {"AntiAliasing", "Game effects", "Anti-aliasing", Column::Technical, Kind::Toggle, &kAntiAliasing, 0, 1, 1, 0, "", "off: + jitter"},
    {"Reflections", "Game effects", "Screen-space reflections", Column::Technical, Kind::Toggle, &kReflections, 0, 1, 1, 0, "",
     "menu can't"},
    {"LensFlare", "Game effects", "Lens flare", Column::Technical, Kind::Toggle, &kLensFlare, 0, 1, 1, 0, "", "not in the menu"},
    {"DepthOfField", "Game effects", "Depth of field", Column::Technical, Kind::Toggle, &kDepthOfField, 0, 1, 1, 0, "", gDofNote},
    {"GlobalIllumination", "Game effects", "Global illumination", Column::Technical, Kind::Toggle, &kGlobalIllumination, 0, 1, 1, 0, "",
     "not in the menu"},
    {"VolumetricFog", "Game effects", "Volumetric fog", Column::Technical, Kind::Toggle, &kVolumetricFog, 0, 1, 1, 0, "", "menu can't"},
    {"ScreenSpaceShadows", "Game effects", "Screen-space shadows", Column::Technical, Kind::Toggle, &kScreenSpaceShadows, 0, 1, 1, 0, "",
     "dark patches"},
    {"GateOnSeconds", "Gates", "Stereo starts after", Column::Technical, Kind::Float, &kGateOnSeconds, 0.2f, 5.0f, 0.1f, 1, "s",
     "skip camera cuts"},
    {"GateOffSeconds", "Gates", "Stereo stops after", Column::Technical, Kind::Float, &kGateOffSeconds, 0.2f, 5.0f, 0.1f, 1, "s",
     "ride out cuts"},
    {"LoadingAfterMs", "Gates", "Loading screen after", Column::Technical, Kind::Int, &kLoadingAfterMs, 100, 2000, 50, 0, "ms",
     "loading goes flat"},
    {"MenuStereoDelay", "Gates", "Stereo after a menu closes", Column::Technical, Kind::Float, &kMenuStereoDelay, 0.0f, 5.0f, 0.1f, 1, "s",
     "avoids a crash"},
    {"FlatOnMenuPage", "Gates", "Flat while a menu page is up", Column::Technical, Kind::Toggle, &kFlatOnMenuPage, 0, 1, 1, 0, "",
     "shop, bivouac"},
    {"FlatAtWindowSize", "Gates", "Flat screens at window size", Column::Technical, Kind::Toggle, &kFlatAtWindowSize, 0, 1, 1, 0, "",
     "faster menus"},
    {"LogLevel", "Log", "Log level", Column::Technical, Kind::Int, &kLogLevel, 0, 2, 1, 0, "", "0 errors 1 events 2 all"},
    // CENTRE: body
    {"FirstPerson", "First person", "Eyes at the head bone", Column::Body, Kind::Toggle, &kFirstPerson, 0, 1, 1, 0, "",
     "off: game camera"},
    {"EyeForwardCm", "First person", "Eyes forward of the head", Column::Body, Kind::Float, &kEyeForwardCm, -30.0f, 50.0f, 0.05f, 2, "cm",
     "out of the skull"},
    {"EyeUpCm", "First person", "Eyes above the head", Column::Body, Kind::Float, &kEyeUpCm, -30.0f, 30.0f, 0.05f, 2, "cm", "eye height"},
    {"NearClip", "First person", "Near clip plane", Column::Body, Kind::Float, &kNearClip, 0.0f, 0.3f, 0.005f, 3, "m",
     "0 = game's; hat, glasses"},
    {"PositionalHead", "First person", "Head movement moves the view", Column::Body, Kind::Toggle, &kPositionalHead, 0, 1, 1, 0, "",
     "lean, peek"},
    {"StandingHeightCm", "First person", "Standing eye height", Column::Body, Kind::Float, &kStandingHeightCm, 0.0f, 230.0f, 0.5f, 1, "cm",
     gStandingNote},
    {"SetStandingHeight", "First person", "Set standing height", Column::Body, Kind::Button, nullptr, 0, 0, 0, 0, "", "stand straight"},
    {"HeadSticks", "First person", "Head sticks to the view", Column::Body, Kind::Int, &kHeadSticks, 0, 2, 1, 0, "",
     "0 off, 1 head bone, 2 neck + head"},
    {"ForceAdsDetail", "First person", "ADS detail always (test)", Column::Body, Kind::Int, &kForceAdsDetail, 0, 3, 1, 0, "",
     "1 entity, 2 anim owner, 3 both"},
    {"HeadRotationFromAnimation", "First person", "Head rotation from animation", Column::Body, Kind::Toggle,
     &kHeadRotationFromAnimation, 0, 1, 1, 0, "", "view nods with the head"},
    {"HeadRotationStrength", "First person", "Animation rotation strength", Column::Body, Kind::Float, &kHeadRotationStrength, 0.0f,
     1.0f, 0.01f, 2, "", "1 = all of it"},
    {"HeadBone", "First person", "Head bone", Column::Body, Kind::Int, &kHeadBone, -1, 2000, 1, 0, "", gHeadBoneNote},
    // SKELETON (2026-12-03 layout, user): the body's animation. Every part not ticked under "Preserve Animation For:"
    // takes the reference pose (the old "Animation off" toggle is always on now); edits are written once per frame at
    // the last stage (game.cpp EDIT AT THE LAST STAGE).
    {"HipsHeightOnly", "Skeleton", "Lock hips lateral movement", Column::Body, Kind::Toggle, &kHipsHeightOnly, 0, 1, 1, 0, "",
     "kept hips: height only"},
    {"HoldRootWhileFiring", "Skeleton", "Hold root in shooter stance", Column::Body, Kind::Toggle, &kHoldRootWhileFiring, 0, 1, 1, 0, "",
     "hip fire + ADS"},
    {"RootMode", "Skeleton", "Root mode", Column::Body, Kind::Int, &kRootMode, 0, 3, 1, 0, "", "0 anim, 1 held, 2 held smooth, 3 head off it"},
    {"RootSmoothMs", "Skeleton", "Root height smoothing", Column::Body, Kind::Int, &kRootSmoothMs, 0, 1000, 25, 0, "ms", "modes 2 / 3"},
    {"RootOff", "Skeleton", "Root off (test)", Column::Body, Kind::Toggle, &kRootOff, 0, 1, 1, 0, "", "frozen: no crouch"},
    {"RootFacesCamera", "Skeleton", "Lock root to camera forward", Column::Body, Kind::Int, &kRootFacesCamera, 0, 2, 1, 0, "",
     "0 off, 1 game camera, 2 headset"},
    {"PoseSource", "Skeleton", "Pose source", Column::Body, Kind::Int, &kPoseSource, -1, 63, 1, 0, "", gPoseSourceNote},
    // A grid, 4 wide: each part's name is its button (lit = keeps its animation).
    {"AnimKeepRoot", "Preserve Animation For:", "Hips", Column::Body, Kind::Toggle, &kAnimKeep[0], 0, 1, 1, 0, "", nullptr, 4},
    {"AnimKeepLegs", "Preserve Animation For:", "Legs", Column::Body, Kind::Toggle, &kAnimKeep[1], 0, 1, 1, 0, "", nullptr, 4},
    {"AnimKeepTorso", "Preserve Animation For:", "Torso", Column::Body, Kind::Toggle, &kAnimKeep[2], 0, 1, 1, 0, "", nullptr, 4},
    {"AnimKeepHead", "Preserve Animation For:", "Neck, head", Column::Body, Kind::Toggle, &kAnimKeep[3], 0, 1, 1, 0, "", nullptr, 4},
    {"AnimKeepFace", "Preserve Animation For:", "Face", Column::Body, Kind::Toggle, &kAnimKeep[4], 0, 1, 1, 0, "", nullptr, 4},
    {"AnimKeepLeftArm", "Preserve Animation For:", "Left arm", Column::Body, Kind::Toggle, &kAnimKeep[5], 0, 1, 1, 0, "", nullptr, 4},
    {"AnimKeepRightArm", "Preserve Animation For:", "Right arm", Column::Body, Kind::Toggle, &kAnimKeep[6], 0, 1, 1, 0, "", nullptr, 4},
    {"AnimKeepGear", "Preserve Animation For:", "Gear, weapon", Column::Body, Kind::Toggle, &kAnimKeep[7], 0, 1, 1, 0, "", nullptr, 4},
    {"AnimKeepLeftFingers", "Preserve Animation For:", "Left fingers", Column::Body, Kind::Toggle, &kAnimKeep[8], 0, 1, 1, 0, "", nullptr, 4},
    {"AnimKeepRightFingers", "Preserve Animation For:", "Right fingers", Column::Body, Kind::Toggle, &kAnimKeep[9], 0, 1, 1, 0, "", nullptr, 4},
    {"Lean", "Lean", "Upper body lean", Column::Body, Kind::Toggle, &kLean, 0, 1, 1, 0, "", gLeanNote},
    {"LeanCameraCm", "Lean", "Head moves the camera up to", Column::Body, Kind::Float, &kLeanCameraCm, 0.0f, 60.0f, 1.0f, 0, "cm", "lean bound"},
    {"LeanFwdStartCm", "Lean", "Forward / back input begins at", Column::Body, Kind::Float, &kLeanFwdStartCm, 5.0f, 80.0f, 1.0f, 0, "cm",
     "walks you"},
    {"LeanFwdMaxCm", "Lean", "Forward / back input full at", Column::Body, Kind::Float, &kLeanFwdMaxCm, 10.0f, 100.0f, 1.0f, 0, "cm",
     "full stick"},
    {"LeanFwdCurve", "Lean", "Forward / back curve", Column::Body, Kind::Int, &kLeanFwdCurve, 0, 4, 1, 0, "", "0 lin 1-2 relaxed 3-4 steep"},
    {"LeanSideStartCm", "Lean", "Lateral input begins at", Column::Body, Kind::Float, &kLeanSideStartCm, 5.0f, 80.0f, 1.0f, 0, "cm",
     "strafes you"},
    {"LeanSideMaxCm", "Lean", "Lateral input full at", Column::Body, Kind::Float, &kLeanSideMaxCm, 10.0f, 100.0f, 1.0f, 0, "cm",
     "full stick"},
    {"LeanSideCurve", "Lean", "Lateral curve", Column::Body, Kind::Int, &kLeanSideCurve, 0, 4, 1, 0, "", "0 lin 1-2 relaxed 3-4 steep"},
    {"NeckPitch", "Head look", "Neck pitch", Column::Body, Kind::Float, &kNeckPitchDeg, -60, 60, 1, 0, "deg", "+ tilts the head up"},
    {"NeckYaw", "Head look", "Neck yaw", Column::Body, Kind::Float, &kNeckYawDeg, -60, 60, 1, 0, "deg", "+ left"},
    {"NeckRoll", "Head look", "Neck roll", Column::Body, Kind::Float, &kNeckRollDeg, -60, 60, 1, 0, "deg", "+ right ear down"},
    {"HeadBaseFromBindPose", "Head look", "Head base from the bind pose", Column::Body, Kind::Toggle, &kHeadBaseFromBindPose, 0, 1, 1, 0, "",
     "same every recenter"},
    {"HeadFollowsHeadset", "Head look", "Head follows the headset", Column::Body, Kind::Toggle, &kHeadFollowsHeadset, 0, 1, 1, 0, "",
     "character's head = yours"},
    {"HeadLookMaxDeg", "Head look", "Head turn limit", Column::Body, Kind::Float, &kHeadLookMaxDeg, 10.0f, 120.0f, 5.0f, 0, "deg",
     "from the body's facing"},
    {"ArmIk", "Arm IK", "Arms follow the controllers", Column::Body, Kind::Toggle, &kArmIk, 0, 1, 1, 0, "", "our own two-bone IK"},
    {"IkLeftHandBone", "Arm IK", "Left hand bone", Column::Body, Kind::Int, &kIkHandBone[0], -1, 2000, 1, 0, "", gIkHandNote[0]},
    {"IkRightHandBone", "Arm IK", "Right hand bone", Column::Body, Kind::Int, &kIkHandBone[1], -1, 2000, 1, 0, "", gIkHandNote[1]},
    {"LeftHandForward", "Arm IK", "Left hand forward", Column::Body, Kind::Float, &kHandForwardCm[0], -30, 30, 0.5f, 1, "cm", "along the controller"},
    {"LeftHandUp", "Arm IK", "Left hand up", Column::Body, Kind::Float, &kHandUpCm[0], -30, 30, 0.5f, 1, "cm", nullptr},
    {"LeftHandOut", "Arm IK", "Left hand outward", Column::Body, Kind::Float, &kHandOutCm[0], -30, 30, 0.5f, 1, "cm", nullptr},
    {"RightHandForward", "Arm IK", "Right hand forward", Column::Body, Kind::Float, &kHandForwardCm[1], -30, 30, 0.5f, 1, "cm", "along the controller"},
    {"RightHandUp", "Arm IK", "Right hand up", Column::Body, Kind::Float, &kHandUpCm[1], -30, 30, 0.5f, 1, "cm", nullptr},
    {"RightHandOut", "Arm IK", "Right hand outward", Column::Body, Kind::Float, &kHandOutCm[1], -30, 30, 0.5f, 1, "cm", nullptr},
    // Hand rotation: from a base that lines the hand up with the controller (fingers along it, back of the hand
    // outward); steps of 1 and 5 degrees.
    {"LeftHandPitch", "Arm IK", "Left hand pitch", Column::Body, Kind::Float, &kHandPitchDeg[0], -180, 180, 1, 0, "deg", "+ fingers up", 0, 5},
    {"LeftHandYaw", "Arm IK", "Left hand yaw", Column::Body, Kind::Float, &kHandYawDeg[0], -180, 180, 1, 0, "deg", "+ fingers left", 0, 5},
    {"LeftHandRoll", "Arm IK", "Left hand roll", Column::Body, Kind::Float, &kHandRollDeg[0], -180, 180, 1, 0, "deg", "about the fingers", 0, 5},
    {"RightHandPitch", "Arm IK", "Right hand pitch", Column::Body, Kind::Float, &kHandPitchDeg[1], -180, 180, 1, 0, "deg", "+ fingers up", 0, 5},
    {"RightHandYaw", "Arm IK", "Right hand yaw", Column::Body, Kind::Float, &kHandYawDeg[1], -180, 180, 1, 0, "deg", "+ fingers left", 0, 5},
    {"RightHandRoll", "Arm IK", "Right hand roll", Column::Body, Kind::Float, &kHandRollDeg[1], -180, 180, 1, 0, "deg", "about the fingers", 0, 5},
    {"WeaponToController", "Gun", "Gun follows the controller", Column::Body, Kind::Toggle, &kWeaponToController, 0, 1, 1, 0, "",
     gWeaponNote},
    {"GunUseGrip", "Gun", "Hold the gun by its grip", Column::Body, Kind::Toggle, &kGunUseGrip, 0, 1, 1, 0, "", "wb-HandRight on the hand"},
    {"TwoHandedGrip", "Gun", "Two-handed grip (off-hand grip)", Column::Body, Kind::Toggle, &kTwoHandedGrip, 0, 1, 1, 0, "", "wb-HandLeft"},
    {"TwoHandGrabRadiusCm", "Gun", "Two-hand grab radius", Column::Body, Kind::Float, &kTwoHandGrabRadiusCm, 3.0f, 30.0f, 1.0f, 0, "cm",
     "off the barrel line"},
    {"TwoHandReachCm", "Gun", "Two-hand reach", Column::Body, Kind::Float, &kTwoHandReachCm, 20.0f, 120.0f, 5.0f, 0, "cm", "along the barrel"},
    {"ManualReload", "Reload", "Manual reload (off hand)", Column::Weapons, Kind::Toggle, &kManualReload, 0, 1, 1, 0, "", gReloadNote},
    {"ReloadAnimBlock", "Reload", "No game reload animation", Column::Weapons, Kind::Toggle, &kReloadAnimBlock, 0, 1, 1, 0, "",
     "ends at the seat"},
    {"MagGrabRadiusCm", "Reload", "Magazine grab radius", Column::Weapons, Kind::Float, &kMagGrabRadiusCm, 3.0f, 25.0f, 1.0f, 0, "cm", "off hand to it"},
    {"MagPullCm", "Reload", "Travel to clear the magwell", Column::Weapons, Kind::Float, &kMagPullCm, 3.0f, 30.0f, 0.5f, 1, "cm", "then free in the hand"},
    {"MagPullForceCm", "Reload", "Pull force (stretch first)", Column::Weapons, Kind::Float, &kMagPullForceCm, 0.0f, 10.0f, 0.5f, 1, "cm",
     "before it moves"},
    {"MagGripBreakCm", "Reload", "Grip lets go beyond", Column::Weapons, Kind::Float, &kMagGripBreakCm, 5.0f, 60.0f, 1.0f, 0, "cm", "off the line"},
    {"MagAimRightCm", "Reload", "Magwell aim point right", Column::Weapons, Kind::Float, &kMagAimCm[0], -30.0f, 30.0f, 0.5f, 1, "cm", "from the seat"},
    {"MagAimForwardCm", "Reload", "Magwell aim point forward", Column::Weapons, Kind::Float, &kMagAimCm[1], -30.0f, 30.0f, 0.5f, 1, "cm", nullptr},
    {"MagAimUpCm", "Reload", "Magwell aim point up", Column::Weapons, Kind::Float, &kMagAimCm[2], -30.0f, 50.0f, 0.5f, 1, "cm", nullptr},
    {"MagRangeCm", "Reload", "Magazine turns in from", Column::Weapons, Kind::Float, &kMagRangeCm, 5.0f, 60.0f, 1.0f, 0, "cm", "of the seat"},
    {"MagLockRangeCm", "Reload", "Locks onto the magwell at", Column::Weapons, Kind::Float, &kMagLockRangeCm, 1.0f, 20.0f, 0.5f, 1, "cm", nullptr},
    {"MagSeatRangeCm", "Reload", "Seats within", Column::Weapons, Kind::Float, &kMagSeatRangeCm, 0.5f, 10.0f, 0.5f, 1, "cm", "below the seat"},
    {"PouchGrab", "Reload", "Magazine taken from the pouch", Column::Weapons, Kind::Int, &kPouchGrab, 0, 2, 1, 0, "",
     "0 as grabbed, 1 snap at grip height, 2 snap"},
    {"MagHoldRightCm", "Reload", "Magazine in hand right", Column::Weapons, Kind::Float, &kMagHoldCm[0], -15.0f, 15.0f, 0.5f, 1, "cm", nullptr},
    {"MagHoldForwardCm", "Reload", "Magazine in hand forward", Column::Weapons, Kind::Float, &kMagHoldCm[1], -15.0f, 15.0f, 0.5f, 1, "cm", nullptr},
    {"MagHoldUpCm", "Reload", "Magazine in hand up", Column::Weapons, Kind::Float, &kMagHoldCm[2], -15.0f, 15.0f, 0.5f, 1, "cm", nullptr},
    {"MagHoldPitch", "Reload", "Magazine in hand pitch", Column::Weapons, Kind::Float, &kMagHoldDeg[0], -180.0f, 180.0f, 5.0f, 0, "deg", nullptr},
    {"MagHoldYaw", "Reload", "Magazine in hand yaw", Column::Weapons, Kind::Float, &kMagHoldDeg[1], -180.0f, 180.0f, 5.0f, 0, "deg", nullptr},
    {"MagHoldRoll", "Reload", "Magazine in hand roll", Column::Weapons, Kind::Float, &kMagHoldDeg[2], -180.0f, 180.0f, 5.0f, 0, "deg", nullptr},
    {"PouchForwardCm", "Reload", "Pouches ahead of the chest", Column::Weapons, Kind::Float, &kPouchForwardCm, -20.0f, 50.0f, 1.0f, 0, "cm",
     "from Spine2"},
    {"PouchDownCm", "Reload", "Pouches below the chest", Column::Weapons, Kind::Float, &kPouchDownCm, -30.0f, 60.0f, 1.0f, 0, "cm", "from Spine2"},
    {"PouchRadiusCm", "Reload", "Pouch zone radius", Column::Weapons, Kind::Float, &kPouchRadiusCm, 5.0f, 40.0f, 1.0f, 0, "cm", "grab here"},
    {"DroppedMag", "Reload", "Game's dropped magazine", Column::Weapons, Kind::Int, &kDroppedMag, 0, 2, 1, 0, "", gDropNote},
    {"MagDropHold", "Reload", "Magazine drop", Column::Weapons, Kind::Int, &kMagDropHold, 0, 2, 1, 0, "", "0 game, 1 on let go, 2 from the hand"},
    {"MagThrowScale", "Reload", "Throw strength", Column::Weapons, Kind::Float, &kMagThrowScale, 0.5f, 3.0f, 0.1f, 1, "x", "times the hand's speed"},
    {"ReloadTrace", "Reload", "Reload trace (test)", Column::Weapons, Kind::Toggle, &kReloadTrace, 0, 1, 1, 0, "", "logs the reload's calls"},
    {"GunOffsetY", "Gun", "Gun offset forward", Column::Body, Kind::Float, &kGunOffsetCm[1], -50, 50, 0.5f, 1, "cm", nullptr},
    {"GunOffsetZ", "Gun", "Gun offset up", Column::Body, Kind::Float, &kGunOffsetCm[2], -50, 50, 0.5f, 1, "cm", nullptr},
    {"GunRotX", "Gun", "Gun pitch", Column::Body, Kind::Float, &kGunRotDeg[0], -180, 180, 1, 0, "deg", "+ muzzle up, about the grip", 0, 5},
    {"GunRotY", "Gun", "Gun roll", Column::Body, Kind::Float, &kGunRotDeg[1], -180, 180, 1, 0, "deg", "about the barrel", 0, 5},
    {"GunRotZ", "Gun", "Gun yaw", Column::Body, Kind::Float, &kGunRotDeg[2], -180, 180, 1, 0, "deg", "+ muzzle left", 0, 5},
    // Body offsets (AvP / MOHW).
    {"BodyRight", "Body", "Body right", Column::Body, Kind::Float, &kBodyRight, -1, 1, 0.01f, 2, "m", "the view stays"},
    {"BodyUp", "Body", "Body up", Column::Body, Kind::Float, &kBodyUp, -1, 1, 0.01f, 2, "m", nullptr},
    {"BodyForward", "Body", "Body forward", Column::Body, Kind::Float, &kBodyForward, -1, 1, 0.01f, 2, "m", nullptr},
    {"TorsoTurn", "Body", "Torso turn from the stomach", Column::Body, Kind::Float, &kTorsoTurnDeg, -90, 90, 1, 0, "deg", "+ left"},
    {"LeftShoulderOut", "Body", "Left shoulder outward", Column::Body, Kind::Float, &kShoulderOutCm[0], -30, 30, 0.5f, 1, "cm", nullptr},
    {"LeftShoulderUp", "Body", "Left shoulder up", Column::Body, Kind::Float, &kShoulderUpCm[0], -30, 30, 0.5f, 1, "cm", nullptr},
    {"LeftShoulderForward", "Body", "Left shoulder forward", Column::Body, Kind::Float, &kShoulderForwardCm[0], -30, 30, 0.5f, 1, "cm", nullptr},
    {"RightShoulderOut", "Body", "Right shoulder outward", Column::Body, Kind::Float, &kShoulderOutCm[1], -30, 30, 0.5f, 1, "cm", nullptr},
    {"RightShoulderUp", "Body", "Right shoulder up", Column::Body, Kind::Float, &kShoulderUpCm[1], -30, 30, 0.5f, 1, "cm", nullptr},
    {"RightShoulderForward", "Body", "Right shoulder forward", Column::Body, Kind::Float, &kShoulderForwardCm[1], -30, 30, 0.5f, 1, "cm", nullptr},
    {"LeftHanded", "Hands", "Left-handed", Column::Body, Kind::Toggle, &kLeftHanded, 0, 1, 1, 0, "", "RT on the left"},
    // Body mesh hide (game.cpp MESH HIDE): all at once (as in ADS), or each piece.
    {"HideBodyAll", "Hide body meshes", "Hide the whole body (as in ADS)", Column::Body, Kind::Toggle, &kHideBodyAll, 0, 1, 1, 0, "", gMeshNote},
    // 8 rows of 4: each piece's name is its button (lit = shown). Names from the user's tests (2026-11-29); the pieces are found by
    // their resource id (game.cpp MESH IDS), not their order. Previously: in the
    // pieces' order on the player entity; the ones not identified keep their number.
#define BPVR_MESH_ROW(i, name) \
    {"MeshShown" #i, "Hide body meshes", name, Column::Body, Kind::Toggle, &kMeshShown[i], 0, 1, 1, 0, "", nullptr, 4},
    BPVR_MESH_ROW(0, "Glasses") BPVR_MESH_ROW(1, "Neckwear") BPVR_MESH_ROW(2, "Head") BPVR_MESH_ROW(3, "Eyelashes")
    BPVR_MESH_ROW(4, "4") BPVR_MESH_ROW(5, "Eye shader") BPVR_MESH_ROW(6, "Eyebrows") BPVR_MESH_ROW(7, "Eyes/NVG")
    BPVR_MESH_ROW(8, "Mouth") BPVR_MESH_ROW(9, "Headwear") BPVR_MESH_ROW(10, "Hair") BPVR_MESH_ROW(11, "Facial hair")
    BPVR_MESH_ROW(12, "Plate carrier") BPVR_MESH_ROW(13, "Pouches") BPVR_MESH_ROW(14, "Shirt") BPVR_MESH_ROW(15, "Arms")
    BPVR_MESH_ROW(16, "Hands") BPVR_MESH_ROW(17, "Belt") BPVR_MESH_ROW(18, "Backpack") BPVR_MESH_ROW(19, "Pants")
    BPVR_MESH_ROW(20, "Holster leg") BPVR_MESH_ROW(21, "Holster pistol") BPVR_MESH_ROW(22, "22") BPVR_MESH_ROW(23, "23")
    BPVR_MESH_ROW(24, "24") BPVR_MESH_ROW(25, "25") BPVR_MESH_ROW(26, "26") BPVR_MESH_ROW(27, "27")
    BPVR_MESH_ROW(28, "28") BPVR_MESH_ROW(29, "29") BPVR_MESH_ROW(30, "30") BPVR_MESH_ROW(31, "31")
#undef BPVR_MESH_ROW
    // SKELETON TOOLS (the bottom of the column): diagnostics and tests.
    {"BoneMotionLog", "Skeleton tools", "Bone motion log (test)", Column::Body, Kind::Toggle, &kBoneMotionLog, 0, 1, 1, 0, "",
     "head chain, per move direction"},
    {"WriteMeshList", "Skeleton tools", "Write mesh list (bpvr_meshes.txt)", Column::Body, Kind::Button, nullptr, 0, 0, 0, 0, "",
     "what hangs on the body"},
    {"SkeletonViewer", "Skeleton tools", "Skeleton viewer (left hand)", Column::Body, Kind::Toggle, &kSkeletonViewer, 0, 1, 1, 0, "",
     "watch the pose live"},
    {"WriteBoneList", "Skeleton tools", "Write bone list (bpvr_bones.txt)", Column::Body, Kind::Button, nullptr, 0, 0, 0, 0, "",
     nullptr},
    // RIGHT: weapons and in-game
    {"ThumbrestBumpers", "Controls", "Thumbrest double tap = LB / RB", Column::Weapons, Kind::Toggle, &kThumbrestBumpers, 0, 1, 1, 0,
     "", "spare buttons"},
    {"GripDoubleTapBumpers", "Controls", "Grip double tap = LB / RB", Column::Weapons, Kind::Toggle, &kGripDoubleTapBumpers, 0, 1, 1,
     0, "", "no thumbrest"},
    {"BothRestsStart", "Controls", "Both thumbrests = Start", Column::Weapons, Kind::Toggle, &kBothRestsStart, 0, 1, 1, 0, "",
     "no Start button"},
    {"BothRestsSeconds", "Controls", "Both thumbrests hold", Column::Weapons, Kind::Float, &kBothRestsSeconds, 0.2f, 2.0f, 0.1f, 1, "s",
     "no accidents"},
    {"TurnSmoothingMs", "Controls", "Turn smoothing", Column::Weapons, Kind::Float, &kTurnSmoothingMs, 0.0f, 200.0f, 1.0f, 0, "ms", "0 off; MOHW 34"},
    {"StickFullDeflection", "Controls", "Stick full deflection", Column::Weapons, Kind::Float, &kStickFullDeflection, 0.5f, 1.0f,
     0.01f, 2, "", "VR sticks fall short"},
    {"MoveSpeedCustom", "Movement", "Custom move speeds", Column::Weapons, Kind::Toggle, &kMoveSpeedCustom, 0, 1, 1, 0, "", "1 = the game's run"},
    {"MoveSpeedForward", "Movement", "Default forward", Column::Weapons, Kind::Float, &kMoveSpeedForward, 0.0f, 1.0f, 0.05f, 2, "", "x run speed"},
    {"MoveSpeedLateral", "Movement", "Default lateral", Column::Weapons, Kind::Float, &kMoveSpeedLateral, 0.0f, 1.0f, 0.05f, 2, "", "x run speed"},
    {"MoveSpeedBackward", "Movement", "Default backward", Column::Weapons, Kind::Float, &kMoveSpeedBackward, 0.0f, 1.0f, 0.05f, 2, "", "x run speed"},
    {"AdsSpeedForward", "Movement", "ADS forward", Column::Weapons, Kind::Float, &kAdsSpeedForward, 0.0f, 1.0f, 0.05f, 2, "", "x run speed"},
    {"AdsSpeedLateral", "Movement", "ADS lateral", Column::Weapons, Kind::Float, &kAdsSpeedLateral, 0.0f, 1.0f, 0.05f, 2, "", "x run speed"},
    {"AdsSpeedBackward", "Movement", "ADS backward", Column::Weapons, Kind::Float, &kAdsSpeedBackward, 0.0f, 1.0f, 0.05f, 2, "", "x run speed"},
    {"AimFromGun", "Aiming", "Shots follow the gun", Column::Weapons, Kind::Toggle, &kAimFromGun, 0, 1, 1, 0, "", gAimNote},
    {"NoSpread", "Aiming", "No weapon spread", Column::Weapons, Kind::Toggle, &kNoSpread, 0, 1, 1, 0, "", "the gun aims"},
    {"NoRecoil", "Aiming", "No recoil", Column::Weapons, Kind::Toggle, &kNoRecoil, 0, 1, 1, 0, "", "your hands do"},
    {"RaiseFastForward", "Aiming", "Skip raise animation", Column::Weapons, Kind::Int, &kRaiseFastForward, 0, 12, 1, 0, "x",
     "0 off; extra steps"},
    {"ModelPoseWhole", "Aiming", "Block transition blends", Column::Weapons, Kind::Toggle, &kModelPoseWhole, 0, 1, 1, 0, "",
     "whole body to model pose"},
    {"AdsFromAlignment", "Aiming", "ADS when the sights line up", Column::Weapons, Kind::Toggle, &kAdsFromAlignment, 0, 1, 1, 0, "", gAdsNote},
    {"AdsSightHeightCm", "Aiming", "Sight line above the bore", Column::Weapons, Kind::Float, &kAdsSightHeightCm, 0.0f, 15.0f, 0.5f, 1, "cm",
     "rifle ~7"},
    {"AdsAlignCm", "Aiming", "Lined up within", Column::Weapons, Kind::Float, &kAdsAlignCm, 1.0f, 15.0f, 0.5f, 1, "cm", "eye to sight line"},
    {"CancelAdsCamera", "Aiming", "Cancel ADS camera", Column::Weapons, Kind::Toggle, &kCancelAdsCamera, 0, 1, 1, 0, "", "hip camera kept in ADS"},
    {"HoldAdsStance", "Aiming", "Hold ADS stance (strafe)", Column::Weapons, Kind::Toggle, &kHoldAdsStance, 0, 1, 1, 0, "",
     "body faces the aim; sprint lets go"},
    {"ShooterStance", "Aiming", "Shooter stance", Column::Weapons, Kind::Toggle, &kShooterStance, 0, 1, 1, 0, "", "ADS animations at the hip"},
    {"CustomAdsState", "Aiming", "Custom ADS state (test)", Column::Weapons, Kind::Toggle, &kCustomAdsState, 0, 1, 1, 0, "",
     "aligned sights = shooter stance, not LT"},
    {"AdsFacingTest", "Aiming", "ADS facing test", Column::Weapons, Kind::Int, &kAdsFacingTest, 0, 4, 1, 0, "",
     "1 all 2 orient 3 loco 4 rest"},
};
constexpr int kEntryCount = static_cast<int>(sizeof(kEntries) / sizeof(kEntries[0]));

std::string IniPath() { return ModuleFolder() + "bpvr_settings.ini"; }

void Save()
{
    std::lock_guard<std::mutex> lock(g_saveMutex);
    FILE* f = nullptr;
    if (fopen_s(&f, IniPath().c_str(), "w") != 0 || !f)
        return;
    fprintf(f, "; Breakpoint VR settings, written by the SteamVR dashboard tab. Change them there.\n");
    for (const Entry& e : kEntries)
    {
        if (e.kind == Kind::Button)
            continue;
        if (e.kind == Kind::Toggle)
            fprintf(f, "%s=%d\n", e.key, *static_cast<bool*>(e.value) ? 1 : 0);
        else if (e.kind == Kind::Int)
            fprintf(f, "%s=%d\n", e.key, *static_cast<int*>(e.value));
        else
            fprintf(f, "%s=%.4f\n", e.key, *static_cast<float*>(e.value));
    }
    fclose(f);
}

void Set(const Entry& e, float v)
{
    if (v < e.min)
        v = e.min;
    if (v > e.max)
        v = e.max;
    if (e.kind == Kind::Toggle)
        *static_cast<bool*>(e.value) = v != 0.0f;
    else if (e.kind == Kind::Int)
        *static_cast<int*>(e.value) = static_cast<int>(std::lround(v));
    else if (e.kind == Kind::Float)
        *static_cast<float*>(e.value) = v;
}

} // namespace

int EntryCount() { return kEntryCount; }
const Entry& EntryAt(int i) { return kEntries[i]; }

float ValueOf(const Entry& e)
{
    switch (e.kind)
    {
    case Kind::Toggle: return *static_cast<bool*>(e.value) ? 1.0f : 0.0f;
    case Kind::Int: return static_cast<float>(*static_cast<int*>(e.value));
    case Kind::Float: return *static_cast<float*>(e.value);
    default: return 0.0f;
    }
}

void Adjust(int i, int steps)
{
    if (i < 0 || i >= kEntryCount)
        return;
    const Entry& e = kEntries[i];
    if (e.kind == Kind::Button)
    {
        if (strcmp(e.key, "WriteMeshList") == 0)
            g_meshListButton.store(true);
        if (strcmp(e.key, "FindUiPlayers") == 0)
            g_uiScanButton.store(true);
        if (strcmp(e.key, "WriteUiList") == 0)
            g_uiListButton.store(true);
        if (strcmp(e.key, "WriteBoneList") == 0)
            g_boneListButton.store(true);
        if (strcmp(e.key, "Recenter") == 0)
            g_recenterButton.store(true);
        if (strcmp(e.key, "SetStandingHeight") == 0)
            g_standingButton.store(true);
        BPVR_LOG("dashboard: %s", e.label);
        return;
    }
    if (e.kind == Kind::Toggle)
        Set(e, ValueOf(e) != 0.0f ? 0.0f : 1.0f);
    else
        Set(e, ValueOf(e) + steps * e.step);
    BPVR_LOG("dashboard: %s = %.*f", e.label, e.kind == Kind::Float ? e.decimals : 0, ValueOf(e));
    Save();
}

void Load()
{
    FILE* f = nullptr;
    if (fopen_s(&f, IniPath().c_str(), "r") != 0 || !f)
    {
        BPVR_LOG("settings: no bpvr_settings.ini yet, using defaults");
        gActiveRenderScale = kRenderScale;
        return;
    }
    char line[256];
    int loaded = 0;
    while (fgets(line, sizeof(line), f))
    {
        char* eq = strchr(line, '=');
        if (!eq || line[0] == ';')
            continue;
        *eq = 0;
        for (const Entry& e : kEntries)
            if (e.kind != Kind::Button && strcmp(e.key, line) == 0)
            {
                Set(e, static_cast<float>(atof(eq + 1)));
                ++loaded;
            }
    }
    fclose(f);
    gActiveRenderScale = kRenderScale; // latched: the hooks size the swap chain with it for the whole session
    BPVR_LOG("settings: %d loaded from bpvr_settings.ini (render scale %.2f this session)", loaded, gActiveRenderScale);
}

bool ConsumeRecenterButton() { return g_recenterButton.exchange(false); }
bool ConsumeStandingHeightButton() { return g_standingButton.exchange(false); }
void SaveNow() { Save(); }
bool ConsumeBoneListButton() { return g_boneListButton.exchange(false); }
bool BoneListPending() { return g_boneListButton.load(); }
bool ConsumeMeshListButton() { return g_meshListButton.exchange(false); }
bool ConsumeUiListButton() { return g_uiListButton.exchange(false); }
bool ConsumeUiScanButton() { return g_uiScanButton.exchange(false); }

} // namespace bpvr::settings

namespace bpvr::settings {

// NOT LOGGED HERE (2026-11-25): logging from DllMain opened bpvr.log in the game's launcher process, which loads this
// DLL too and kept the file locked -- the real game's whole log was lost. The note is logged later (InitThread).
char g_patchNote[300] = "";
const char* PatchGameIniNote() { return g_patchNote; }

// GAME SUPERSAMPLING (removed 2026-11-26). The mod used to write a value above the menu's 100% into GRB.ini at launch.
// Live it rendered per axis (2.25 at render scale 1.00: 4320x4860 per eye) but was shrunk back to the back buffer's
// half (1920x2160) before SteamVR saw it, while SteamVR asked for 2064x2208. Render scale, which raises what SteamVR
// gets, looked far clearer (user, render scale 2.00), so the setting went. Only the mod ever wrote a value above 1.00,
// so at launch one is put back to the game's 100%.
void PatchGameIni()
{
    wchar_t profile[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"USERPROFILE", profile, MAX_PATH);
    if (!n || n >= MAX_PATH)
        return;
    const std::wstring path = std::wstring(profile) + L"/Documents/My Games/Ghost Recon Breakpoint/GRB.ini";
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES)
        return;
    wchar_t current[64] = L"";
    GetPrivateProfileStringW(L"Quality And Performance", L"Supersampling", L"", current, 64, path.c_str());
    const float now = static_cast<float>(_wtof(current));
    // FLAT RESOLUTION (game.h) puts the game's value / render scale in while menus are up; if the game saved its
    // settings then, GRB.ini holds that value (0.50 at render scale 2.00) and the next stereo would start from it.
    float renderScale = kRenderScale;
    FILE* f = nullptr;
    if (fopen_s(&f, IniPath().c_str(), "r") == 0 && f)
    {
        char line[256];
        while (fgets(line, sizeof(line), f))
            if (strncmp(line, "RenderScale=", 12) == 0)
                renderScale = static_cast<float>(atof(line + 12));
        fclose(f);
    }
    const bool flatLeftover = renderScale > 1.001f && std::fabs(now - 1.0f / renderScale) < 0.001f;
    if (now > 1.001f || flatLeftover)
    {
        const BOOL ok = WritePrivateProfileStringW(L"Quality And Performance", L"Supersampling", L"1.00000", path.c_str());
        snprintf(g_patchNote, sizeof(g_patchNote), "game supersampling: GRB.ini had %.2f (%s), back to 1.00%s", now,
                 flatLeftover ? "the menus' flat resolution, saved by the game" : "from the mod's old setting", ok ? "" : " (write FAILED)");
    }
}

} // namespace bpvr::settings
