#include "settings.h"
#include "default_settings.h"

#include "log.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <map>
#include <set>
#include <string>
#include <vector>

#include <windows.h>

namespace bpvr::settings {
namespace {

std::atomic<bool> g_recenterButton{false};
std::atomic<bool> g_standingButton{false};
std::atomic<bool> g_boneListButton{false};
std::atomic<bool> g_recordInputsButton{false}; // (RECORD ANIMATION INPUTS)
std::atomic<bool> g_cullTraceButton{false}; // (CULLING TRACE, culltrace.cpp)
std::atomic<bool> g_nvgLearnButton{false}; // (NVG PART LEARNING, culltrace.cpp)
std::atomic<bool> g_meshListButton{false};
std::atomic<bool> g_uiListButton{false};
std::atomic<bool> g_uiScanButton{false};
std::mutex g_saveMutex;

// Order = order within each column. Every note says briefly why the setting is there.
const Entry kEntries[] = {
    // LEFT: technical
    {"Stereo", "Rendering", "Engine stereo", Column::Technical, Kind::Toggle, &kStereo, 0, 1, 1, 0, "", "off: the flat game"},
    {"GameGraphicsBaseline", "Rendering", "Apply the game graphics baseline", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0, "", gGfxNote},
    {"RenderScale", "Rendering", "Render scale (windowed)", Column::Technical, Kind::Float, &kRenderScale, 1.0f, 8.0f, 0.05f, 2, "x",
     "sharper; restart; up to the GPU's 16384 px"},
    {"IpdOffsetMm", "Rendering", "IPD offset", Column::Technical, Kind::Float, &kIpdOffsetMm, -15.0f, 15.0f, 0.5f, 1, "mm",
     "if eyes cross"},
    {"SubmitWithPose", "Rendering", "Submit with render pose", Column::Technical, Kind::Toggle, &kSubmitWithPose, 0, 1, 1, 0, "",
     "steadier image"},
    {"RenderPoseLagFrames", "Rendering", "Render pose lag", Column::Technical, Kind::Int, &kRenderPoseLagFrames, 0, 3, 1, 0, "frames",
     "pose to frame"},
    {"NearClip", "Rendering", "Near clip plane", Column::Technical, Kind::Float, &kNearClip, 0.0f, 0.3f, 0.005f, 3, "m",
     "0 = game's; hat, glasses (all profiles)"},
    {"HudScale", "HUD", "HUD size (centred)", Column::Technical, Kind::Float, &kHudScale, 0.3f, 1.0f, 0.05f, 2, "", gHudNote},
    {"HudOffsetX", "HUD", "HUD offset right", Column::Technical, Kind::Float, &kHudOffsetX, -50.0f, 50.0f, 1.0f, 0, "%", "stereo, - = left"},
    {"HudOffsetY", "HUD", "HUD offset down", Column::Technical, Kind::Float, &kHudOffsetY, -50.0f, 50.0f, 1.0f, 0, "%", "stereo, - = up"},
    {"HudPerEye", "HUD", "HUD placed per eye", Column::Technical, Kind::Toggle, &kHudPerEye, 0, 1, 1, 0, "", "stereo: IPD for the HUD"},
    {"HudDistanceM", "HUD", "HUD distance", Column::Technical, Kind::Float, &kHudDistanceM, 0.5f, 10.0f, 0.1f, 1, "m", "how far it looks"},
    {"WriteUiList", "HUD", "Write UI list (bpvr_ui.txt)", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0, "", "every UI entry"},
    {"FindUiPlayers", "HUD", "Find UI players (memory scan)", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0, "", gUiScanNote},
    {"NvgLensCut", "Night vision", "Lens holes in the goggles", Column::Technical, Kind::Toggle, &kNvgLensCut, 0, 1, 1, 0, "", gNvgCutNote},
    {"NvgLensView", "Night vision", "Night vision only through the lenses", Column::Technical, Kind::Toggle, &kNvgLensView, 0, 1, 1, 0, "",
     "normal vision around the lenses"},
    {"ThermalFill", "Night vision", "Lens Only Thermal(Faked)", Column::Technical, Kind::Toggle, &kThermalFill, 0, 1, 1, 0, "",
     "normal scene; thermal palette in the lenses"},
    {"ThermalMode", "Night vision", "Thermal look", Column::Technical, Kind::Choice, &kThermalMode, 0, 2, 1, 0, "", "real thermal only (not the faked one)", 0, 1,
     kThermalModeNames},
    {"NvgLensSwapEyes", "Night vision", "Swap the lens eyes", Column::Technical, Kind::Toggle, &kNvgLensSwapEyes, 0, 1, 1, 0, "", "if each hole shows in the wrong eye"},
    {"NvgStencilBit", "Night vision", "Lens stencil bit", Column::Technical, Kind::Int, &kNvgStencilBit, 0, 7, 1, 0, "", "change if lighting breaks in the holes", 0, 1},
    {"NvgLearn", "Night vision", "Learn the NVG's parts on the d-pad", Column::Technical, Kind::Toggle, &kNvgLearn, 0, 1, 1, 0, "", gNvgLearnNote},
    {"NvgLearnNow", "Night vision", "Learn the NVG's parts now", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0, "", "the goggles blink once"},
    {"NvgReset", "NVG profile", "Reset this NVG to the default", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0, "", gNvgProfileNote},
    {"NvgLensLeft", "NVG profile", "Left lens", Column::Technical, Kind::Toggle, &kNvgLensLeft, 0, 1, 1, 0, "", "off for a mono NVG on the right"},
    {"NvgLensRadiusL", "NVG profile", "Left lens radius", Column::Technical, Kind::Float, &kNvgLensRadiusL, 2.0f, 60.0f, 0.5f, 1, "% of view"},
    {"NvgLensXL", "NVG profile", "Left lens across", Column::Technical, Kind::Float, &kNvgLensXL, -50.0f, 50.0f, 0.5f, 1, "% (+ right)"},
    {"NvgLensYL", "NVG profile", "Left lens up", Column::Technical, Kind::Float, &kNvgLensYL, -50.0f, 50.0f, 0.5f, 1, "% (+ up)"},
    {"NvgLensRight", "NVG profile", "Right lens", Column::Technical, Kind::Toggle, &kNvgLensRight, 0, 1, 1, 0, "", "off for a mono NVG on the left"},
    {"NvgLensRadiusR", "NVG profile", "Right lens radius", Column::Technical, Kind::Float, &kNvgLensRadiusR, 2.0f, 60.0f, 0.5f, 1, "% of view"},
    {"NvgLensXR", "NVG profile", "Right lens across", Column::Technical, Kind::Float, &kNvgLensXR, -50.0f, 50.0f, 0.5f, 1, "% (+ right)"},
    {"NvgLensYR", "NVG profile", "Right lens up", Column::Technical, Kind::Float, &kNvgLensYR, -50.0f, 50.0f, 0.5f, 1, "% (+ up)"},
    {"RecordInputs", "Diagnostics", "Record animation inputs (10 s)", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0, "", "then do the action (cover, NVG, ...)"},
    {"LogFrameTiming", "Diagnostics", "Log frame timing", Column::Technical, Kind::Toggle, &kLogFrameTiming, 0, 1, 1, 0, "", gFrameTimingNote},
    {"CullTrace", "Diagnostics", "Trace the culling inputs", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0, "", gCullTraceNote},
    {"TraceButton", "Diagnostics", "Trace a button", Column::Technical, Kind::Choice, &kTraceButton, 0, 2, 1, 0, "", "holds it 0.5 s; finds what it changes", 0, 10, kTraceButtonNames},
    {"WatchWeaponSelect", "Diagnostics", "Watch weapon selection writes", Column::Technical, Kind::Toggle, &kWatchWeaponSelect, 0, 1, 1, 0, "",
     "keys 1-3 / Y; d-pad right, LT aiming"},
    // THERMAL SHADERS (nvg.cpp, toward no thermal glow on the player's own body): the pixel shaders with a thermal branch, saved.
    {"SaveThermalShaders", "Diagnostics", "Save thermal shaders (bpvr_thermal)", Column::Technical, Kind::Toggle, &kSaveThermalShaders, 0, 1, 1, 0, "",
     gThermalSaveNote},
    // Fixes for the game's own bugs that two-view runs into.
    {"ProjectorCrashFix", "Bug fixes", "Stereo Headlight Null Skip", Column::Technical, Kind::Toggle, &kProjectorCrashFix, 0, 1, 1, 0, "", gProjectorFixNote},
    {"ThermalBothEyes", "Bug fixes", "Thermal vision in both eyes", Column::Technical, Kind::Toggle, &kThermalBothEyes, 0, 1, 1, 0, "",
     "copies the main view's vision flags"},
    // Alternating-eye rendering and only what it depends on.
    {"AlternatingEye", "Alternating eye (AER)", "Alternating-eye rendering", Column::Technical, Kind::Toggle, &kAlternatingEye, 0, 1, 1,
     0, "", "one eye a frame"},
    {"AerInVehicles", "Alternating eye (AER)", "Alternating eye in vehicles", Column::Technical, Kind::Toggle, &kAerInVehicles, 0, 1, 1, 0, "", "two-view crashes in vehicles"},
    {"WaitForGpuReadbacks", "Alternating eye (AER)", "Wait for GPU readbacks", Column::Technical, Kind::Toggle, &kWaitForGpuReadbacks,
     0, 1, 1, 0, "", "fixes mesh pop-in (AER only)"},
    {"ReadbackWaitMaxMs", "Alternating eye (AER)", "GPU readbacks: wait at most", Column::Technical, Kind::Float, &kReadbackWaitMaxMs, 0.5f, 20.0f,
     0.5f, 1, "ms", "per read; then the game skips it"},
    {"TaaPerEyeHistory", "Alternating eye (AER)", "TAA history per eye", Column::Technical, Kind::Toggle, &kTaaPerEyeHistory, 0, 1, 1,
     0, "", "no eye ghosting"},
    {"SunTileFix", "Alternating eye (AER)", "Sun tiles: eye's frustum", Column::Technical, Kind::Toggle, &kSunTileFix, 0, 1, 1, 0,
     "", "fixes light leak"},
    {"AntiAliasing", "Game effects", "Anti-aliasing", Column::Technical, Kind::Toggle, &kAntiAliasing, 0, 1, 1, 0, "", "off: + jitter"},
    {"Smaa", "Game effects", "SMAA (use with AA off)", Column::Technical, Kind::Toggle, &kSmaa, 0, 1, 1, 0, "", "post-process, per eye"},
    {"VrSharpen", "Game effects", "VR sharpening", Column::Technical, Kind::Float, &kVrSharpen, 0.0f, 1.0f, 0.05f, 2, "", "0 off; after the game's AA"},
    {"VrSharpenLimit", "Game effects", "VR sharpening limit", Column::Technical, Kind::Float, &kVrSharpenLimit, 0.0f, 0.5f, 0.01f, 2, "", "lower = less shimmer; 0 none"},
    {"Reflections", "Game effects", "Screen-space reflections", Column::Technical, Kind::Toggle, &kReflections, 0, 1, 1, 0, "",
     "menu can't"},
    {"LensFlare", "Game effects", "Lens flare", Column::Technical, Kind::Toggle, &kLensFlare, 0, 1, 1, 0, "", "not in the menu"},
    {"DepthOfField", "Game effects", "Depth of field", Column::Technical, Kind::Toggle, &kDepthOfField, 0, 1, 1, 0, "", gDofNote},
    {"DepthRangeBlur", "Game effects", "1st person + cutscenes: depth blur", Column::Technical, Kind::Toggle, &kDepthRangeBlur, 0, 1, 1, 0, "", gDrbNote},
    {"ConversationCamera", "Game effects", "1st person: conversation camera", Column::Technical, Kind::Toggle, &kConversationCamera, 0, 1, 1, 0, "",
     "game's shots / zoom; off = skipped"},
    {"ConversationBackdrop", "Game effects", "1st person + cutscenes: backdrop", Column::Technical, Kind::Toggle, &kConversationBackdrop, 0, 1, 1, 0, "",
     "the blurred screen; off = skipped"},
    {"ConversationThirdPerson", "Game effects", "Conversations in third person", Column::Technical, Kind::Toggle, &kConversationThirdPerson, 0, 1, 1, 0, "",
     "game's camera, blur, backdrop"},
    {"CutsceneView", "Game effects", "Cutscenes", Column::Technical, Kind::Choice, &kCutsceneView, 0, 2, 1, 0, "", gCutsceneNote, 0, 10, kCutsceneViewNames},
    {"SceneHeadLook", "Game effects", "Cutscenes: headset look on top", Column::Technical, Kind::Toggle, &kSceneHeadLook, 0, 1, 1, 0, "",
     "off = the scene camera exactly"},
    // CUTSCENE HEAD VIEW (settings.h): the eyes stay on your head while the scene camera is close to it.
    {"SceneHeadView", "Game effects", "Cutscenes: stay in your head when close", Column::Technical, Kind::Toggle, &kSceneHeadView, 0, 1, 1, 0, "", gSceneHeadNote},
    {"SceneHeadMeters", "Game effects", "Cutscenes: close = camera within", Column::Technical, Kind::Float, &kSceneHeadMeters, 0.5f, 30.0f, 0.5f, 1, "m",
     "of your head; past it, the scene camera"},
    {"SceneHeadAnim", "Game effects", "Cutscenes: head animation turns the view", Column::Technical, Kind::Toggle, &kSceneHeadAnim, 0, 1, 1, 0, "",
     "off = the head's position only"},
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
    // CENTRE: body. Every value here is kept per VIEW PROFILE (settings.h); the profile row steps through them.
    {"ViewProfile", "", "View profile", Column::Body, Kind::Choice, &kViewProfile, 0, kViewProfileCount - 1, 1, 0, "", nullptr, 0, 10,
     kViewProfileNames},
    {"RecenterStanding", "", "Recenter + set standing height", Column::Body, Kind::Button, nullptr, 0, 0, 0, 0, "",
     "stand straight, look ahead"},
    {"RecenterOnMenuExit", "", "Recenter + standing height after menus", Column::Body, Kind::Toggle, &kRecenterOnMenuExit, 0, 1, 1, 0, "",
     "when a menu closes"},
    // THIRD PERSON, REMADE (settings.h; 2026-12-13): shown in the Third Person profile only -- the game's whole animation, its own
    // reticle aim, the camera steered to the head look; these are the head and neck.
    {"TpHeadLook", "Third person", "Head and neck follow the headset", Column::Body, Kind::Toggle, &kTpHeadLook, 0, 1, 1, 0, "", gTpHeadNote},
    {"TpHeadYawDeg", "Third person", "Head turns at most (from the chest)", Column::Body, Kind::Float, &kTpHeadYawDeg, 0.0f, 120.0f, 5.0f, 0, "deg",
     "further round: back to the animation"},
    {"TpHeadPitchDeg", "Third person", "Head looks up / down at most", Column::Body, Kind::Float, &kTpHeadPitchDeg, 0.0f, 85.0f, 5.0f, 0, "deg", nullptr},
    {"TpNeckShare", "Third person", "Neck's share of the turn", Column::Body, Kind::Float, &kTpNeckShare, 0.0f, 1.0f, 0.05f, 2, "", "the head makes up the rest"},
    {"TpHeadSeconds", "Third person", "Head turn smoothing", Column::Body, Kind::Float, &kTpHeadSeconds, 0.0f, 1.0f, 0.02f, 2, "s", "0 = none"},
    {"FirstPerson", "", "Eyes at the head bone", Column::Body, Kind::Toggle, &kFirstPerson, 0, 1, 1, 0, "",
     "off: game camera"},
    {"EyeForwardCm", "", "Eyes forward of the head", Column::Body, Kind::Float, &kEyeForwardCm, -30.0f, 50.0f, 0.05f, 2, "cm",
     "out of the skull"},
    {"EyeUpCm", "", "Eyes above the head", Column::Body, Kind::Float, &kEyeUpCm, -30.0f, 30.0f, 0.05f, 2, "cm", "eye height"},
    {"HeadBoneEyeRightCm", "", "Eyes right of the head bone", Column::Body, Kind::Float, &kHeadBoneEyeCm[0], -30.0f, 30.0f, 0.05f, 2, "cm",
     "turns with the head"},
    {"HeadBoneEyeForwardCm", "", "Eyes forward of the head bone", Column::Body, Kind::Float, &kHeadBoneEyeCm[1], -30.0f, 50.0f, 0.05f, 2, "cm",
     "turns with the head"},
    {"HeadBoneEyeUpCm", "", "Eyes above the head bone", Column::Body, Kind::Float, &kHeadBoneEyeCm[2], -30.0f, 30.0f, 0.05f, 2, "cm",
     "turns with the head"},
    {"HeadBoneIk", "Head bone IK", "Real head movement moves the body", Column::Body, Kind::Toggle, &kHeadBoneIk, 0, 1, 1, 0, "",
     "spine, then hips + legs"},
    {"HbHeadTurns", "Head bone IK", "Head turns with the headset", Column::Body, Kind::Toggle, &kHbHeadTurns, 0, 1, 1, 0, "", nullptr},
    {"HbBodyFacesCamera", "Head bone IK", "Body follows hands and movement", Column::Body, Kind::Toggle, &kHbBodyFacesCamera, 0, 1, 1, 0, "",
     "chest: hands; legs: movement; view: you"},
    {"HbMaxLeanDeg", "Head bone IK", "Spine lean at most", Column::Body, Kind::Float, &kHbMaxLeanDeg, 0.0f, 80.0f, 1.0f, 0, "deg", "then the hips move"},
    {"HbMaxHipShiftCm", "Head bone IK", "Hips shift at most", Column::Body, Kind::Float, &kHbMaxHipShiftCm, 0.0f, 80.0f, 1.0f, 0, "cm",
     "sideways / forward"},
    {"HbMaxCrouchCm", "Head bone IK", "Hips drop at most", Column::Body, Kind::Float, &kHbMaxCrouchCm, 0.0f, 120.0f, 1.0f, 0, "cm", "crouching"},
    {"HbAnimEdit", "Adjust animation for:", "Part", Column::Body, Kind::Choice, &kHbAnimEdit, 0, kHbAnimParts - 1, 1, 0, "", gHbAnimNote, 0, 10,
     kHbAnimPartNames},
#define BPVR_HBA_ROWS(p)                                                                                                                  \
    {"HbAnim" #p "RotX", "Adjust animation for:", "Rotation about X", Column::Body, Kind::Float, &kHbAnim[p][0], 0.0f, 1.0f, 0.01f, 2, "", nullptr}, \
    {"HbAnim" #p "RotY", "Adjust animation for:", "Rotation about Y", Column::Body, Kind::Float, &kHbAnim[p][1], 0.0f, 1.0f, 0.01f, 2, "", nullptr}, \
    {"HbAnim" #p "RotZ", "Adjust animation for:", "Rotation about Z", Column::Body, Kind::Float, &kHbAnim[p][2], 0.0f, 1.0f, 0.01f, 2, "",           \
     p == 0 ? "Z = up (turning)" : nullptr},                                                                                                    \
    {"HbAnim" #p "RotSmooth", "Adjust animation for:", "Rotation Smoothing", Column::Body, Kind::Float, &kHbAnimSmooth[p][0], 0.0f, 1.0f, 0.01f, 2, "s",   \
     "0 = off; filters jitter"},                                                                                                                  \
    {"HbAnim" #p "PosX", "Adjust animation for:", "Position X", Column::Body, Kind::Float, &kHbAnim[p][3], 0.0f, 1.0f, 0.01f, 2, "", nullptr},      \
    {"HbAnim" #p "PosY", "Adjust animation for:", "Position Y", Column::Body, Kind::Float, &kHbAnim[p][4], 0.0f, 1.0f, 0.01f, 2, "", nullptr},      \
    {"HbAnim" #p "PosZ", "Adjust animation for:", "Position Z", Column::Body, Kind::Float, &kHbAnim[p][5], 0.0f, 1.0f, 0.01f, 2, "",                \
     p == 0 ? "Z = up" : nullptr},                                                                                                              \
    {"HbAnim" #p "PosSmooth", "Adjust animation for:", "Position Smoothing", Column::Body, Kind::Float, &kHbAnimSmooth[p][1], 0.0f, 1.0f, 0.01f, 2, "s",   \
     "0 = off; filters jitter"},                                                                                                                  \
    {"HbAnim" #p "Full", "Adjust animation for:", "Full Animation Amount", Column::Body, Kind::Float, &kHbAnimFull[p], 0.0f, 1.0f, 0.05f, 2, "",     \
     "in special moves (0 = none)"},
    BPVR_HBA_ROWS(0) BPVR_HBA_ROWS(1) BPVR_HBA_ROWS(2) BPVR_HBA_ROWS(3) BPVR_HBA_ROWS(4) BPVR_HBA_ROWS(5) BPVR_HBA_ROWS(6) BPVR_HBA_ROWS(7)
    BPVR_HBA_ROWS(8) BPVR_HBA_ROWS(9) BPVR_HBA_ROWS(10)
#undef BPVR_HBA_ROWS
    {"HbAnimBoost", "Adjust animation for:", "Full animation in special moves", Column::Body, Kind::Toggle, &kHbAnimBoost, 0, 1, 1, 0, "",
     "climbing, vaulting... (first guess)"},
    {"HbAnimBoostSeconds", "Adjust animation for:", "Blend Time To Full Animation", Column::Body, Kind::Float, &kHbAnimBoostSeconds, 0.0f, 2.0f, 0.05f, 2, "s", nullptr},
    {"PositionalHead", "", "Head movement moves the view", Column::Body, Kind::Toggle, &kPositionalHead, 0, 1, 1, 0, "",
     "lean, peek"},
    {"StandingHeightCm", "", "Standing eye height", Column::Body, Kind::Float, &kStandingHeightCm, 0.0f, 230.0f, 0.5f, 1, "cm",
     gStandingNote},
    {"AutoStandingHeight", "", "Measure standing height automatically", Column::Body, Kind::Toggle, &kAutoStandingHeight, 0, 1, 1, 0, "",
     "top of the headset height, looking level"},
    {"RecentreCreepS", "", "Recentre drift over", Column::Body, Kind::Float, &kRecentreCreepS, 0.0f, 60.0f, 1.0f, 0, "s",
     "within the lean dead zone; 0 = off"},
    {"ViewAnchor", "", "View anchor (head pinned)", Column::Body, Kind::Toggle, &kViewAnchor, 0, 1, 1, 0, "",
     "no bob; overrides lean"},
    {"ViewAnchorSmoothMs", "", "View anchor smoothing", Column::Body, Kind::Int, &kViewAnchorSmoothMs, 0, 2000, 50, 0, "ms",
     "0 = the animation as kept"},
    // SKELETON (2026-12-03 layout, user): the body's animation. Every part not ticked under "Preserve Animation For:"
    // takes the reference pose; edits are written once per frame at the last stage (game.cpp EDIT AT THE LAST STAGE).
    {"ShooterStance", "Skeleton", "Shooter Stance", Column::Body, Kind::Toggle, &kShooterStance, 0, 1, 1, 0, "",
     "ADS pose at the hip; sights = ADS speeds"},
    {"RootFacesCamera", "Skeleton", "Body faces", Column::Body, Kind::Int, &kRootFacesCamera, 0, 5, 1, 0, "",
     "0 game 1 cam 2 head 3 move 4 hands 5 split"},
    {"LegsFaceLimitDeg", "Skeleton", "Legs face movement within", Column::Body, Kind::Float, &kLegsFaceLimitDeg, 30.0f, 180.0f, 5.0f, 0, "deg", "of the head; past it: backward"},
    {"BodyTurnSeconds", "Skeleton", "Body turn time", Column::Body, Kind::Float, &kBodyTurnSeconds, 0.0f, 10.0f, 0.25f, 2, "s", "body faces 3 / 4"},
    {"BodyTurnCurve", "Skeleton", "Body turn curve", Column::Body, Kind::Int, &kBodyTurnCurve, 0, 4, 1, 0, "", "0 lin 1-2 late 3-4 early (legs + chest)"},
    {"BodySplitHips", "Skeleton", "Split: hips share of the chest turn", Column::Body, Kind::Float, &kBodySplitHips, 0.0f, 1.0f, 0.05f, 2, "", "body faces 5"},
    {"ChestTurnSeconds", "Skeleton", "Split: chest follow time", Column::Body, Kind::Float, &kChestTurnSeconds, 0.0f, 5.0f, 0.05f, 2, "s", "body faces 5"},
    {"ChestTurnLimitDeg", "Skeleton", "Split: chest turns at most", Column::Body, Kind::Float, &kChestTurnLimitDeg, 10.0f, 150.0f, 5.0f, 0, "deg", "either side (4: from the head)"},
    {"ChestDampNearCm", "Skeleton", "Split: chest holds with a hand within", Column::Body, Kind::Float, &kChestDampNearCm, 0.0f, 40.0f, 1.0f, 0, "cm", "of the torso (not the gun hand); 0 = off"},
    {"ChestDampFarCm", "Skeleton", "Split: chest free again past", Column::Body, Kind::Float, &kChestDampFarCm, 5.0f, 60.0f, 1.0f, 0, "cm", "of the torso"},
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
    {"HeadRotationStrength", "Head look", "Animation strength", Column::Body, Kind::Float, &kHeadRotationStrength, 0.0f, 1.0f, 0.01f, 2, "",
     "head's own turn; 0 off"},
    {"NeckPitch", "Head look", "Neck pitch", Column::Body, Kind::Float, &kNeckPitchDeg, -60, 60, 1, 0, "deg", "+ tilts the head up"},
    {"NeckYaw", "Head look", "Neck yaw", Column::Body, Kind::Float, &kNeckYawDeg, -60, 60, 1, 0, "deg", "+ left"},
    {"NeckRoll", "Head look", "Neck roll", Column::Body, Kind::Float, &kNeckRollDeg, -60, 60, 1, 0, "deg", "+ right ear down"},
    {"HeadBaseFromBindPose", "Head look", "Head base from the bind pose", Column::Body, Kind::Toggle, &kHeadBaseFromBindPose, 0, 1, 1, 0, "",
     "same every recenter"},
    {"HeadFollowsHeadset", "Head look", "Head follows the headset", Column::Body, Kind::Toggle, &kHeadFollowsHeadset, 0, 1, 1, 0, "",
     "character's head = yours"},
    // Body offsets (AvP / MOHW), in the body's facing frame.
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
    {"ArmIk", "Arm IK", "Arms follow the controllers", Column::Body, Kind::Toggle, &kArmIk, 0, 1, 1, 0, "", "our own two-bone IK"},
    {"HandsOnGun", "Arm IK", "Hands hold the gun as animated", Column::Body, Kind::Toggle, &kHandsOnGun, 0, 1, 1, 0, "", "MOHW-style grip sockets"},
    {"IkLeftHandBone", "Arm IK", "Left hand bone", Column::Body, Kind::Int, &kIkHandBone[0], -1, 2000, 1, 0, "", gIkHandNote[0]},
    {"IkRightHandBone", "Arm IK", "Right hand bone", Column::Body, Kind::Int, &kIkHandBone[1], -1, 2000, 1, 0, "", gIkHandNote[1]},
    {"LeftHandForward", "Arm IK", "Left hand forward", Column::Body, Kind::Float, &kHandForwardCm[0], -30, 30, 0.5f, 1, "cm", "from the controller's base"},
    {"LeftHandUp", "Arm IK", "Left hand up", Column::Body, Kind::Float, &kHandUpCm[0], -30, 30, 0.5f, 1, "cm", nullptr},
    {"LeftHandOut", "Arm IK", "Left hand outward", Column::Body, Kind::Float, &kHandOutCm[0], -30, 30, 0.5f, 1, "cm", nullptr},
    {"RightHandForward", "Arm IK", "Right hand forward", Column::Body, Kind::Float, &kHandForwardCm[1], -30, 30, 0.5f, 1, "cm", "from the controller's base"},
    {"RightHandUp", "Arm IK", "Right hand up", Column::Body, Kind::Float, &kHandUpCm[1], -30, 30, 0.5f, 1, "cm", nullptr},
    {"RightHandOut", "Arm IK", "Right hand outward", Column::Body, Kind::Float, &kHandOutCm[1], -30, 30, 0.5f, 1, "cm", nullptr},
    {"GrabForwardCm", "Arm IK", "Grab point adjust forward", Column::Body, Kind::Float, &kGrabForwardCm, -15, 15, 0.5f, 1, "cm", "from the controller's middle"},
    {"GrabUpCm", "Arm IK", "Grab point adjust up", Column::Body, Kind::Float, &kGrabUpCm, -10, 10, 0.5f, 1, "cm", "both hands"},
    // Hand rotation: from a base that lines the hand up with the controller (fingers along it, back of the hand
    // outward); steps of 1 and 5 degrees.
    {"LeftHandPitch", "Arm IK", "Left hand pitch", Column::Body, Kind::Float, &kHandPitchDeg[0], -180, 180, 1, 0, "deg", "+ fingers up", 0, 5},
    {"LeftHandYaw", "Arm IK", "Left hand yaw", Column::Body, Kind::Float, &kHandYawDeg[0], -180, 180, 1, 0, "deg", "+ fingers left", 0, 5},
    {"LeftHandRoll", "Arm IK", "Left hand roll", Column::Body, Kind::Float, &kHandRollDeg[0], -180, 180, 1, 0, "deg", "about the fingers", 0, 5},
    {"RightHandPitch", "Arm IK", "Right hand pitch", Column::Body, Kind::Float, &kHandPitchDeg[1], -180, 180, 1, 0, "deg", "+ fingers up", 0, 5},
    {"RightHandYaw", "Arm IK", "Right hand yaw", Column::Body, Kind::Float, &kHandYawDeg[1], -180, 180, 1, 0, "deg", "+ fingers left", 0, 5},
    {"RightHandRoll", "Arm IK", "Right hand roll", Column::Body, Kind::Float, &kHandRollDeg[1], -180, 180, 1, 0, "deg", "about the fingers", 0, 5},
    {"LeftHanded", "Hands", "Left-handed", Column::Body, Kind::Toggle, &kLeftHanded, 0, 1, 1, 0, "", "RT on the left"},
    // FIRST PERSON (2026-12-13, user: "Move this to the first person section, disable for third person"): not per profile
    // (GlobalBodyRow) -- one switch for every first-person profile; hidden and masked in Third Person.
    {"NoAutoCover", "First person", "No auto cover", Column::Body, Kind::Toggle, &kNoAutoCover, 0, 1, 1, 0, "", gNoCoverNote},
    // (2026-12-13, user: "Move this portion to the center column, near the bottom but above the technical and diagnostic
    // sections" -- from Weapons; not per profile either.)
    // HAND-OFF (settings.h): what the game's animation gets back in vehicles and ragdoll.
    {"HandoffSeated", "Hand-off to the game", "In a vehicle seat", Column::Body, Kind::Choice, &kHandoffSeated, 0, 2, 1, 0, "", gHandoffNote, 0, 10, kHandoffNames},
    {"HandoffBoarding", "Hand-off to the game", "Boarding / leaving", Column::Body, Kind::Choice, &kHandoffBoarding, 0, 2, 1, 0, "", nullptr, 0, 10, kHandoffNames},
    {"SeatHeadSmoothSeconds", "Hand-off to the game", "Seat: head position smoothing", Column::Body, Kind::Float, &kSeatHeadSmoothSeconds, 0.0f, 3.0f, 0.05f, 2, "s",
     "head ours in a seat; 0 = as animated"},
    {"BoardingSeconds", "Hand-off to the game", "Boarding lasts", Column::Body, Kind::Float, &kBoardingSeconds, 0.0f, 8.0f, 0.25f, 2, "s", "after the seat attach"},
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
    // (2026-12-14, user: "even by hiding every available option, parts of the mesh still show") Every piece no other
    // button covers: an id not listed whose bones are mixed or not found.
    {"MeshShownOther", "Hide body meshes", "Other pieces", Column::Body, Kind::Toggle, &kMeshShown[24], 0, 1, 1, 0, "", nullptr, 4},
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
    // WEAPON PROFILES (settings.h): per weapon; the reset button's note says which weapon is held and whether it has its own.
    // BODY SLOTS (settings.h): the view, the slot selector, and that slot's rows (only the selected slot's are shown).
    {"ShowBodySlots", "Grip Slots", "Show grip slots", Column::Weapons, Kind::Toggle, &kShowBodySlots, 0, 1, 1, 0, "", "boxes in the world"},
    {"SlotEdit", "Grip Slots", "Slot", Column::Weapons, Kind::Choice, &kSlotEdit, 0, kSlotCount + 1, 1, 0, "", nullptr, 0, 10, kSlotEditNames},
#define BPVR_SLOT_ROWS(i)                                                                                                                         \
    {"Slot" #i "Right", "Grip Slots", "Box right", Column::Weapons, Kind::Float, &kSlotOffCm[i][0], -60.0f, 60.0f, 0.5f, 1, "cm", "from its bone"},  \
    {"Slot" #i "Forward", "Grip Slots", "Box forward", Column::Weapons, Kind::Float, &kSlotOffCm[i][1], -60.0f, 60.0f, 0.5f, 1, "cm", nullptr},      \
    {"Slot" #i "Up", "Grip Slots", "Box up", Column::Weapons, Kind::Float, &kSlotOffCm[i][2], -60.0f, 60.0f, 0.5f, 1, "cm", nullptr},                \
    {"Slot" #i "Width", "Grip Slots", "Box width", Column::Weapons, Kind::Float, &kSlotSizeCm[i][0], 2.0f, 80.0f, 0.5f, 1, "cm", "left-right"},      \
    {"Slot" #i "Depth", "Grip Slots", "Box depth", Column::Weapons, Kind::Float, &kSlotSizeCm[i][1], 2.0f, 80.0f, 0.5f, 1, "cm", "front-back"},      \
    {"Slot" #i "Height", "Grip Slots", "Box height", Column::Weapons, Kind::Float, &kSlotSizeCm[i][2], 2.0f, 80.0f, 0.5f, 1, "cm", nullptr},         \
    {"Slot" #i "Priority", "Grip Slots", "Priority", Column::Weapons, Kind::Int, &kSlotPriority[i], 0, 10, 1, 0, "", "0 off; higher wins"},          \
    {"Slot" #i "Action", "Grip Slots", "Action", Column::Weapons, Kind::Choice, &kSlotAction[i], 0, kSlotActionCount - 1, 1, 0, "", nullptr, 0, 10,  \
     kSlotActionNames},
    BPVR_SLOT_ROWS(0) BPVR_SLOT_ROWS(1) BPVR_SLOT_ROWS(2) BPVR_SLOT_ROWS(3) BPVR_SLOT_ROWS(4) BPVR_SLOT_ROWS(5) BPVR_SLOT_ROWS(6)
    BPVR_SLOT_ROWS(7) BPVR_SLOT_ROWS(8)
#undef BPVR_SLOT_ROWS
    {"MagBoxRight", "Grip Slots", "Magazine box right", Column::Weapons, Kind::Float, &kMagBoxOffCm[0], -30, 30, 0.5f, 1, "cm", "from the seated mag"},
    {"MagBoxForward", "Grip Slots", "Magazine box forward", Column::Weapons, Kind::Float, &kMagBoxOffCm[1], -30, 30, 0.5f, 1, "cm", nullptr},
    {"MagBoxUp", "Grip Slots", "Magazine box up", Column::Weapons, Kind::Float, &kMagBoxOffCm[2], -30, 30, 0.5f, 1, "cm", nullptr},
    {"MagBoxWidth", "Grip Slots", "Magazine box width", Column::Weapons, Kind::Float, &kMagBoxSizeCm[0], 2, 60, 0.5f, 1, "cm", nullptr},
    {"MagBoxDepth", "Grip Slots", "Magazine box depth", Column::Weapons, Kind::Float, &kMagBoxSizeCm[1], 2, 60, 0.5f, 1, "cm", "along the barrel"},
    {"MagBoxHeight", "Grip Slots", "Magazine box height", Column::Weapons, Kind::Float, &kMagBoxSizeCm[2], 2, 60, 0.5f, 1, "cm", nullptr},
    {"GripBoxRight", "Grip Slots", "Grip box right", Column::Weapons, Kind::Float, &kGripBoxOffCm[0], -40, 40, 0.5f, 1, "cm", "from wb-HandLeft"},
    {"GripBoxForward", "Grip Slots", "Grip box forward", Column::Weapons, Kind::Float, &kGripBoxOffCm[1], -40, 80, 0.5f, 1, "cm", nullptr},
    {"GripBoxUp", "Grip Slots", "Grip box up", Column::Weapons, Kind::Float, &kGripBoxOffCm[2], -40, 40, 0.5f, 1, "cm", nullptr},
    {"GripBoxWidth", "Grip Slots", "Grip box width", Column::Weapons, Kind::Float, &kGripBoxSizeCm[0], 2, 60, 0.5f, 1, "cm", nullptr},
    {"GripBoxDepth", "Grip Slots", "Grip box depth", Column::Weapons, Kind::Float, &kGripBoxSizeCm[1], 2, 120, 0.5f, 1, "cm", "along the barrel"},
    {"GripBoxHeight", "Grip Slots", "Grip box height", Column::Weapons, Kind::Float, &kGripBoxSizeCm[2], 2, 60, 0.5f, 1, "cm", nullptr},
    // MOVABLE ATTACHMENTS (settings.h): on / off, the selector, the selected attachment's offset and turn (per weapon),
    // each axis with its inline lock (the drag leaves a locked axis alone) and reset; steps 0.1 and 1 (cm / deg).
    {"AttachMove", "Attachments", "Move attachments", Column::Weapons, Kind::Toggle, &kAttachMove, 0, 1, 1, 0, "", gAttachNote},
    {"AttachEdit", "Attachments", "Attachment", Column::Weapons, Kind::Choice, &kAttachEdit, 0, kAttachCount - 1, 1, 0, "", nullptr, 0, 10, kAttachNames},
    {"AttachReset", "Attachments", "Reset this attachment (this gun)", Column::Weapons, Kind::Button, nullptr, 0, 0, 0, 0, "", nullptr},
#define BPVR_ATTACH_ROWS(i)                                                                                                                            \
    {"Attach" #i "Right", "Attachments", "Moved right", Column::Weapons, Kind::Float, &kAttachOffCm[i][0], -30.0f, 30.0f, 0.1f, 1, "cm", nullptr, 0, 10, \
     nullptr, &kAttachLock[i][0], true, 0.0f},                                                                                                         \
    {"Attach" #i "Forward", "Attachments", "Moved forward", Column::Weapons, Kind::Float, &kAttachOffCm[i][1], -40.0f, 40.0f, 0.1f, 1, "cm", nullptr, 0,  \
     10, nullptr, &kAttachLock[i][1], true, 0.0f},                                                                                                     \
    {"Attach" #i "Up", "Attachments", "Moved up", Column::Weapons, Kind::Float, &kAttachOffCm[i][2], -20.0f, 20.0f, 0.1f, 1, "cm", nullptr, 0, 10,       \
     nullptr, &kAttachLock[i][2], true, 0.0f},                                                                                                         \
    {"Attach" #i "Pitch", "Attachments", "Turned pitch", Column::Weapons, Kind::Float, &kAttachRotDeg[i][0], -90.0f, 90.0f, 0.1f, 1, "deg", nullptr, 0, \
     10, nullptr, &kAttachLock[i][3], true, 0.0f},                                                                                                     \
    {"Attach" #i "Yaw", "Attachments", "Turned yaw", Column::Weapons, Kind::Float, &kAttachRotDeg[i][1], -90.0f, 90.0f, 0.1f, 1, "deg", nullptr, 0, 10,  \
     nullptr, &kAttachLock[i][4], true, 0.0f},                                                                                                         \
    {"Attach" #i "Roll", "Attachments", "Turned roll", Column::Weapons, Kind::Float, &kAttachRotDeg[i][2], -180.0f, 180.0f, 0.1f, 1, "deg", nullptr, 0,  \
     10, nullptr, &kAttachLock[i][5], true, 0.0f},                                                                                                     \
    {"AttachLock" #i "X", "Attachments", "lock", Column::Weapons, Kind::Toggle, &kAttachLock[i][0], 0, 1, 1, 0, "", nullptr},                          \
    {"AttachLock" #i "Y", "Attachments", "lock", Column::Weapons, Kind::Toggle, &kAttachLock[i][1], 0, 1, 1, 0, "", nullptr},                          \
    {"AttachLock" #i "Z", "Attachments", "lock", Column::Weapons, Kind::Toggle, &kAttachLock[i][2], 0, 1, 1, 0, "", nullptr},                          \
    {"AttachLock" #i "P", "Attachments", "lock", Column::Weapons, Kind::Toggle, &kAttachLock[i][3], 0, 1, 1, 0, "", nullptr},                          \
    {"AttachLock" #i "W", "Attachments", "lock", Column::Weapons, Kind::Toggle, &kAttachLock[i][4], 0, 1, 1, 0, "", nullptr},                          \
    {"AttachLock" #i "R", "Attachments", "lock", Column::Weapons, Kind::Toggle, &kAttachLock[i][5], 0, 1, 1, 0, "", nullptr},
    BPVR_ATTACH_ROWS(0) BPVR_ATTACH_ROWS(1) BPVR_ATTACH_ROWS(2) BPVR_ATTACH_ROWS(3) BPVR_ATTACH_ROWS(4)
#undef BPVR_ATTACH_ROWS
    {"WeaponToController", "Gun", "Gun follows the controller", Column::Weapons, Kind::Toggle, &kWeaponToController, 0, 1, 1, 0, "",
     gWeaponNote},
    {"GunUseGrip", "Gun", "Hold the gun by its grip", Column::Weapons, Kind::Toggle, &kGunUseGrip, 0, 1, 1, 0, "", "wb-HandRight on the hand"},
    {"TwoHandedGrip", "Gun", "Two-handed grip (off-hand grip)", Column::Weapons, Kind::Toggle, &kTwoHandedGrip, 0, 1, 1, 0, "", "wb-HandLeft"},
    {"WeaponReset", "Weapon profile", "Reset this weapon to the default", Column::Weapons, Kind::Button, nullptr, 0, 0, 0, 0, "", gWeaponProfileNote},
    {"OpticRescan", "Weapon profile", "Optic (press: list the gun's parts)", Column::Weapons, Kind::Button, nullptr, 0, 0, 0, 0, "", gOpticNote},
    {"GunOffsetY", "Weapon profile", "Gun offset forward", Column::Weapons, Kind::Float, &kGunOffsetCm[1], -50, 50, 0.5f, 1, "cm", nullptr},
    {"GunOffsetZ", "Weapon profile", "Gun offset up", Column::Weapons, Kind::Float, &kGunOffsetCm[2], -50, 50, 0.5f, 1, "cm", nullptr},
    {"GunRotX", "Weapon profile", "Gun pitch", Column::Weapons, Kind::Float, &kGunRotDeg[0], -180, 180, 1, 0, "deg", "+ muzzle up, about the grip", 0, 5},
    {"GunRotY", "Weapon profile", "Gun roll", Column::Weapons, Kind::Float, &kGunRotDeg[1], -180, 180, 1, 0, "deg", "about the barrel", 0, 5},
    {"GunRotZ", "Weapon profile", "Gun yaw", Column::Weapons, Kind::Float, &kGunRotDeg[2], -180, 180, 1, 0, "deg", "+ muzzle left", 0, 5},
    {"AdsSightHeightCm", "Weapon profile", "Sight line above the bore", Column::Weapons, Kind::Float, &kAdsSightHeightCm, 0.0f, 15.0f, 0.5f, 1,
     "cm", "for ADS from alignment"},
    {"OpticReset", "Optic profile", "Reset this optic to the default", Column::Weapons, Kind::Button, nullptr, 0, 0, 0, 0, "", gOpticProfileNote},
    {"OpticSight", "Optic profile", "Sight", Column::Weapons, Kind::Choice, &kOpticSight, 0, 2, 1, 0, "", nullptr, 0, 10, kOpticSightNames},
    {"OpticMag", "Optic profile", "Magnification", Column::Weapons, Kind::Float, &kOpticMag, 1.0f, 12.0f, 0.5f, 1, "x", "magnified only"},
    {"OpticLensRight", "Optic profile", "Window right", Column::Weapons, Kind::Float, &kOpticLensCm[0], -10, 10, 0.1f, 1, "cm", "from wb-Scope"},
    {"OpticLensForward", "Optic profile", "Window forward", Column::Weapons, Kind::Float, &kOpticLensCm[1], -30, 30, 0.25f, 2, "cm", nullptr},
    {"OpticLensUp", "Optic profile", "Window up", Column::Weapons, Kind::Float, &kOpticLensCm[2], -5, 15, 0.1f, 1, "cm", nullptr},
    {"OpticLensRadius", "Optic profile", "Window radius", Column::Weapons, Kind::Float, &kOpticLensRadiusCm, 0.3f, 6.0f, 0.05f, 2, "cm", nullptr},
    {"OpticZeroM", "Optic profile", "Zero", Column::Weapons, Kind::Float, &kOpticZeroM, 25.0f, 800.0f, 25.0f, 0, "m", "on the shot line"},
    {"OpticElevCm", "Optic profile", "Elevation", Column::Weapons, Kind::Float, &kOpticElevCm, -300.0f, 300.0f, 1.0f, 0, "cm", "at the zero; + shots up"},
    {"OpticWindCm", "Optic profile", "Windage", Column::Weapons, Kind::Float, &kOpticWindCm, -300.0f, 300.0f, 1.0f, 0, "cm", "+ shots right"},
    {"OpticDotMoa", "Optic profile", "Dot size", Column::Weapons, Kind::Float, &kOpticDotMoa, 0.5f, 10.0f, 0.5f, 1, "MOA", "holographic"},
    {"OpticReticle", "Optic profile", "Reticle", Column::Weapons, Kind::Choice, &kOpticReticle, 0, kReticleChoices - 1, 1, 0, "", nullptr, 0, 10,
     kReticleChoiceNames},
    {"OpticReticleDeg", "Optic profile", "Game reticle size", Column::Weapons, Kind::Float, &kOpticReticleDeg, 0.0f, 20.0f, 0.1f, 1, "deg", "0 = dot / crosshair"},
    {"OpticReticleGain", "Optic profile", "Game reticle brightness", Column::Weapons, Kind::Float, &kOpticReticleGain, 0.1f, 4.0f, 0.1f, 1, "", nullptr},
    {"OpticTubeCm", "Optic profile", "Scope tube", Column::Weapons, Kind::Float, &kOpticTubeCm, 0.0f, 40.0f, 0.5f, 1, "cm", "magnified; 0 = none"},
    {"OpticAltSight", "Optic profile", "Alternate: sight", Column::Weapons, Kind::Choice, &kOpticAltSight, 0, 2, 1, 0, "", gOpticAlternateNote, 0, 10,
     kOpticSightNames},
    {"OpticAltMag", "Optic profile", "Alternate: magnification", Column::Weapons, Kind::Float, &kOpticAltMag, 1.0f, 12.0f, 0.5f, 1, "x", "magnified only"},
    {"OpticAltLensRight", "Optic profile", "Alternate: window right", Column::Weapons, Kind::Float, &kOpticAltLensCm[0], -10, 10, 0.1f, 1, "cm", "from wb-Scope"},
    {"OpticAltLensForward", "Optic profile", "Alternate: window forward", Column::Weapons, Kind::Float, &kOpticAltLensCm[1], -30, 30, 0.25f, 2, "cm", nullptr},
    {"OpticAltLensUp", "Optic profile", "Alternate: window up", Column::Weapons, Kind::Float, &kOpticAltLensCm[2], -5, 15, 0.1f, 1, "cm", nullptr},
    {"OpticAltLensRadius", "Optic profile", "Alternate: window radius", Column::Weapons, Kind::Float, &kOpticAltLensRadiusCm, 0.3f, 6.0f, 0.05f, 2, "cm", nullptr},
    {"OpticAltZeroM", "Optic profile", "Alternate: zero", Column::Weapons, Kind::Float, &kOpticAltZeroM, 25.0f, 800.0f, 25.0f, 0, "m", "on the shot line"},
    {"OpticAltElevCm", "Optic profile", "Alternate: elevation", Column::Weapons, Kind::Float, &kOpticAltElevCm, -300.0f, 300.0f, 1.0f, 0, "cm", "at the zero; + shots up"},
    {"OpticAltWindCm", "Optic profile", "Alternate: windage", Column::Weapons, Kind::Float, &kOpticAltWindCm, -300.0f, 300.0f, 1.0f, 0, "cm", "+ shots right"},
    {"OpticAltDotMoa", "Optic profile", "Alternate: dot size", Column::Weapons, Kind::Float, &kOpticAltDotMoa, 0.5f, 10.0f, 0.5f, 1, "MOA", "holographic"},
    {"OpticAltReticle", "Optic profile", "Alternate: reticle", Column::Weapons, Kind::Choice, &kOpticAltReticle, 0, kReticleChoices - 1, 1, 0, "", nullptr, 0, 10,
     kReticleChoiceNames},
    {"OpticAltReticleDeg", "Optic profile", "Alternate: game reticle size", Column::Weapons, Kind::Float, &kOpticAltReticleDeg, 0.0f, 20.0f, 0.1f, 1, "deg", "0 = dot / crosshair"},
    {"OpticAltReticleGain", "Optic profile", "Alternate: game reticle brightness", Column::Weapons, Kind::Float, &kOpticAltReticleGain, 0.1f, 4.0f, 0.1f, 1, "", nullptr},
    {"OpticAltTubeCm", "Optic profile", "Alternate: scope tube", Column::Weapons, Kind::Float, &kOpticAltTubeCm, 0.0f, 40.0f, 0.5f, 1, "cm", "magnified; 0 = none"},
    {"ManualReload", "Reload", "Manual reload (off hand)", Column::Weapons, Kind::Toggle, &kManualReload, 0, 1, 1, 0, "", gReloadNote},
    {"ReloadAnimBlock", "Reload", "No game reload animation", Column::Weapons, Kind::Toggle, &kReloadAnimBlock, 0, 1, 1, 0, "",
     "ends at the seat"},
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
    {"PouchMagShown", "Reload", "Show the magazine on the pouch", Column::Weapons, Kind::Toggle, &kPouchMagShown, 0, 1, 1, 0, "", "all guns; off = it shows once taken"},
    {"PouchSnap", "Reload", "Pouch magazine snaps to the hand", Column::Weapons, Kind::Choice, &kPouchSnap, 0, 2, 1, 0, "", "the hold = the 'Magazine in hand' rows", 0, 1,
     kPouchSnapNames},
    {"MagHoldRightCm", "Reload", "Magazine in hand right", Column::Weapons, Kind::Float, &kMagHoldCm[0], -15.0f, 15.0f, 0.5f, 1, "cm", nullptr},
    {"MagHoldForwardCm", "Reload", "Magazine in hand forward", Column::Weapons, Kind::Float, &kMagHoldCm[1], -15.0f, 15.0f, 0.5f, 1, "cm", nullptr},
    {"MagHoldUpCm", "Reload", "Magazine in hand up", Column::Weapons, Kind::Float, &kMagHoldCm[2], -15.0f, 15.0f, 0.5f, 1, "cm", nullptr},
    {"MagHoldPitch", "Reload", "Magazine in hand pitch", Column::Weapons, Kind::Float, &kMagHoldDeg[0], -180.0f, 180.0f, 5.0f, 0, "deg", nullptr},
    {"MagHoldYaw", "Reload", "Magazine in hand yaw", Column::Weapons, Kind::Float, &kMagHoldDeg[1], -180.0f, 180.0f, 5.0f, 0, "deg", nullptr},
    {"MagHoldRoll", "Reload", "Magazine in hand roll", Column::Weapons, Kind::Float, &kMagHoldDeg[2], -180.0f, 180.0f, 5.0f, 0, "deg", nullptr},
    {"DroppedMag", "Reload", "Game's dropped magazine", Column::Weapons, Kind::Int, &kDroppedMag, 0, 2, 1, 0, "", gDropNote},
    {"MagDropHold", "Reload", "Magazine drop", Column::Weapons, Kind::Int, &kMagDropHold, 0, 2, 1, 0, "", "0 game, 1 on let go, 2 from the hand"},
    {"MagThrowScale", "Reload", "Throw strength", Column::Weapons, Kind::Float, &kMagThrowScale, 0.5f, 3.0f, 0.1f, 1, "x", "times the hand's speed"},
    {"ReloadTrace", "Reload", "Reload trace (test)", Column::Weapons, Kind::Toggle, &kReloadTrace, 0, 1, 1, 0, "", "logs the reload's calls"},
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
    {"MoveFollowsHead", "Movement", "Stick forward = where you look", Column::Weapons, Kind::Toggle, &kMoveFollowsHead, 0, 1, 1, 0, "", nullptr},
    {"CameraFollowsHead", "Movement", "Game camera follows the head", Column::Weapons, Kind::Toggle, &kCameraFollowsHead, 0, 1, 1, 0, "", gCameraFollowNote},
    {"TurnSpeedDeg", "Movement", "Turn speed", Column::Weapons, Kind::Float, &kTurnSpeedDeg, 30.0f, 360.0f, 10.0f, 0, "deg/s", "with the camera following"},
    {"CameraFollowFullDeg", "Movement", "Camera follow: full stick at", Column::Weapons, Kind::Float, &kCameraFollowFullDeg, 2.0f, 40.0f, 1.0f, 0, "deg", "off the head; lower = faster"},
    {"MoveSpeedCustom", "Movement", "Custom move speeds", Column::Weapons, Kind::Toggle, &kMoveSpeedCustom, 0, 1, 1, 0, "", "1 = the game's run"},
    {"MoveSpeedForward", "Movement", "Default forward", Column::Weapons, Kind::Float, &kMoveSpeedForward, 0.0f, 1.0f, 0.05f, 2, "", "x run speed"},
    {"MoveSpeedLateral", "Movement", "Default lateral", Column::Weapons, Kind::Float, &kMoveSpeedLateral, 0.0f, 1.0f, 0.05f, 2, "", "x run speed"},
    {"MoveSpeedBackward", "Movement", "Default backward", Column::Weapons, Kind::Float, &kMoveSpeedBackward, 0.0f, 1.0f, 0.05f, 2, "", "x run speed"},
    {"AdsSpeedForward", "Movement", "ADS forward", Column::Weapons, Kind::Float, &kAdsSpeedForward, 0.0f, 1.0f, 0.05f, 2, "", "x run speed"},
    {"AdsSpeedLateral", "Movement", "ADS lateral", Column::Weapons, Kind::Float, &kAdsSpeedLateral, 0.0f, 1.0f, 0.05f, 2, "", "x run speed"},
    {"AdsSpeedBackward", "Movement", "ADS backward", Column::Weapons, Kind::Float, &kAdsSpeedBackward, 0.0f, 1.0f, 0.05f, 2, "", "x run speed"},
    {"Lean", "Lean", "Upper body lean", Column::Weapons, Kind::Toggle, &kLean, 0, 1, 1, 0, "", gLeanNote},
    {"LeanCameraCm", "Lean", "Head moves the camera up to", Column::Weapons, Kind::Float, &kLeanCameraCm, 0.0f, 60.0f, 1.0f, 0, "cm", "lean bound; then the body follows"},
    {"PositionalMove", "Lean", "Positional movement", Column::Weapons, Kind::Choice, &kPositionalMove, 0, 2, 1, 0, "", nullptr, 0, 10, kPositionalMoveNames},
    {"FollowStopCm", "Lean", "Follow: stop within", Column::Weapons, Kind::Float, &kFollowStopCm, 2.0f, 40.0f, 1.0f, 0, "cm", "of you"},
    {"FollowRampCm", "Lean", "Follow: full input past the radius by", Column::Weapons, Kind::Float, &kFollowRampCm, 5.0f, 100.0f, 5.0f, 0, "cm", nullptr},
    {"FollowMinInput", "Lean", "Follow: least input", Column::Weapons, Kind::Float, &kFollowMinInput, 0.1f, 1.0f, 0.05f, 2, "", "the game's dead zone"},
    {"CrouchIk", "Lean", "Crouch IK (hips follow the head down)", Column::Weapons, Kind::Toggle, &kCrouchIk, 0, 1, 1, 0, "", nullptr},
    {"CrouchMaxCm", "Lean", "Crouch IK: hips drop at most", Column::Weapons, Kind::Float, &kCrouchMaxCm, 0.0f, 100.0f, 1.0f, 0, "cm", nullptr},
    {"LeanFwdStartCm", "Lean", "Forward / back input begins at", Column::Weapons, Kind::Float, &kLeanFwdStartCm, 5.0f, 80.0f, 1.0f, 0, "cm",
     "walks you"},
    {"LeanFwdMaxCm", "Lean", "Forward / back input full at", Column::Weapons, Kind::Float, &kLeanFwdMaxCm, 10.0f, 100.0f, 1.0f, 0, "cm",
     "full stick"},
    {"LeanFwdCurve", "Lean", "Forward / back curve", Column::Weapons, Kind::Int, &kLeanFwdCurve, 0, 4, 1, 0, "", "0 lin 1-2 relaxed 3-4 steep"},
    {"LeanSideStartCm", "Lean", "Lateral input begins at", Column::Weapons, Kind::Float, &kLeanSideStartCm, 5.0f, 80.0f, 1.0f, 0, "cm",
     "strafes you"},
    {"LeanSideMaxCm", "Lean", "Lateral input full at", Column::Weapons, Kind::Float, &kLeanSideMaxCm, 10.0f, 100.0f, 1.0f, 0, "cm",
     "full stick"},
    {"LeanSideCurve", "Lean", "Lateral curve", Column::Weapons, Kind::Int, &kLeanSideCurve, 0, 4, 1, 0, "", "0 lin 1-2 relaxed 3-4 steep"},
    {"AimFromGun", "Aiming", "Shots follow the gun", Column::Weapons, Kind::Toggle, &kAimFromGun, 0, 1, 1, 0, "", gAimNote},
    {"NoSpread", "Aiming", "No weapon spread", Column::Weapons, Kind::Toggle, &kNoSpread, 0, 1, 1, 0, "", "the gun aims"},
    {"NoRecoil", "Aiming", "No recoil", Column::Weapons, Kind::Toggle, &kNoRecoil, 0, 1, 1, 0, "", "your hands do"},
    {"ModelPoseWhole", "Aiming", "Block transition blends", Column::Weapons, Kind::Toggle, &kModelPoseWhole, 0, 1, 1, 0, "",
     "whole body to model pose"},
    {"AdsFromAlignment", "Aiming", "ADS when the sights line up", Column::Weapons, Kind::Toggle, &kAdsFromAlignment, 0, 1, 1, 0, "", gAdsNote},
    {"AdsAlignCm", "Aiming", "Lined up within", Column::Weapons, Kind::Float, &kAdsAlignCm, 1.0f, 15.0f, 0.5f, 1, "cm", "eye to sight line"},
    {"CancelAdsCamera", "Aiming", "Cancel ADS camera", Column::Weapons, Kind::Toggle, &kCancelAdsCamera, 0, 1, 1, 0, "", "hip camera kept in ADS"},
    {"BlockAutoShoulder", "Aiming", "Block automatic shoulder swaps", Column::Weapons, Kind::Toggle, &kBlockAutoShoulder, 0, 1, 1, 0, "",
     "first person; RB still swaps"},
    {"ScopeGlassDist", "Aiming", "Scope glass clears within", Column::Weapons, Kind::Float, &kScopeGlassDist, -0.5f, 1.0f, 0.005f, 3, "",
     "lower = closer; 0 = game"},
    // VEHICLE PROFILES (settings.h): per vehicle; the reset button's note says which vehicle and whether it has its own.
    {"VehicleReset", "Vehicle profile", "Reset this vehicle to the default", Column::Weapons, Kind::Button, nullptr, 0, 0, 0, 0, "", gVehicleProfileNote},
    {"VehicleType", "Vehicle profile", "Type", Column::Weapons, Kind::Choice, &kVehicleType, 0, 5, 1, 0, "", gVehicleNote, 0, 10, kVehicleTypeNames},
    {"VehicleControls", "Vehicle profile", "Controls", Column::Weapons, Kind::Choice, &kVehicleControls, 0, 4, 1, 0, "", "hold the grips", 0, 10, kVehicleControlNames},
    {"WheelLockDeg", "Vehicle profile", "Steering wheel: full lock at", Column::Weapons, Kind::Float, &kWheelLockDeg, 30.0f, 540.0f, 5.0f, 0, "deg", "each way"},
    {"BarLockDeg", "Vehicle profile", "Handlebars: full lock at", Column::Weapons, Kind::Float, &kBarLockDeg, 10.0f, 90.0f, 1.0f, 0, "deg", nullptr},
    {"StickThrowCm", "Vehicle profile", "Flight stick: full at", Column::Weapons, Kind::Float, &kStickThrowCm, 2.0f, 25.0f, 0.5f, 1, "cm", "from the grab"},
    {"StickTwistDeg", "Vehicle profile", "Flight stick: twist full at", Column::Weapons, Kind::Float, &kStickTwistDeg, 0.0f, 90.0f, 1.0f, 0, "deg", "0 = off"},
    {"CollectiveCm", "Vehicle profile", "Left hand up / down full at", Column::Weapons, Kind::Float, &kCollectiveCm, 0.0f, 40.0f, 0.5f, 1, "cm", "RT / LT; 0 = off"},
    {"VehicleDeadzone", "Vehicle profile", "Dead zone", Column::Weapons, Kind::Float, &kVehicleDeadzone, 0.0f, 0.4f, 0.01f, 2, "", nullptr},
};
constexpr int kEntryCount = static_cast<int>(sizeof(kEntries) / sizeof(kEntries[0]));

std::string IniPath() { return ModuleFolder() + "bpvr_settings.ini"; }

void Set(const Entry& e, float v)
{
    if (v < e.min)
        v = e.min;
    if (v > e.max)
        v = e.max;
    if (e.kind == Kind::Toggle)
        *static_cast<bool*>(e.value) = v != 0.0f;
    else if (e.kind == Kind::Int || e.kind == Kind::Choice)
        *static_cast<int*>(e.value) = static_cast<int>(std::lround(v));
    else if (e.kind == Kind::Float)
        *static_cast<float*>(e.value) = v;
}

// VIEW PROFILES (settings.h): every Body-column value per profile. The active profile's values live in the settings
// themselves; the table holds the others (and the active one's as of the last capture).
// (2026-12-13: the rows moved into the centre column that are NOT per profile -- one value for every profile: the hand-off to
// the game and the first-person switches.)
bool GlobalBodyRow(const Entry& e) { return strcmp(e.group, "Hand-off to the game") == 0 || strcmp(e.group, "First person") == 0; }
bool PerProfile(const Entry& e) { return e.column == Column::Body && e.kind != Kind::Button && e.kind != Kind::Choice && !GlobalBodyRow(e); }
float g_profileValues[kViewProfileCount][kEntryCount] = {};

int EntryIndex(const char* key)
{
    for (int i = 0; i < kEntryCount; ++i)
        if (strcmp(kEntries[i].key, key) == 0)
            return i;
    return -1;
}

// What each profile fixes (hidden in the dashboard, so it stays): see settings.h VIEW PROFILES.
void ForceProfile(int p)
{
    kThirdPersonMode = p == 0;
    kHeadBoneView = p == 3; // (FIRST PERSON HEAD BONE: its own eye placement, nothing else)
    kFirstPerson = p == 1 || p == 2;
    if (p == 1 || p == 2)
        kHeadFollowsHeadset = true;
    if (p == 1 || p == 3)
        kViewAnchor = false;
    if (p == 3)
        kHeadFollowsHeadset = false;
}

void CaptureProfile(int p)
{
    for (int i = 0; i < kEntryCount; ++i)
        if (PerProfile(kEntries[i]))
            g_profileValues[p][i] = ValueOf(kEntries[i]);
}

void ApplyProfile(int p)
{
    for (int i = 0; i < kEntryCount; ++i)
        if (PerProfile(kEntries[i]))
            Set(kEntries[i], g_profileValues[p][i]);
    ForceProfile(p);
}


// CONVERSATIONS IN THIRD PERSON (settings.h): a temporary view profile over the user's own. The user's values are kept as
// on any profile switch; Save writes the user's profile as "ViewProfile" while a temporary one is in force (a crash in a
// conversation can't leave the ini in third person); a profile picked by hand meanwhile ends it (the pick stays).
int g_userProfile = -1; // the user's own profile while a temporary one is in force (-1 = none)
// A profile not in the ini: the current values (code defaults, or an ini from before the profiles) and its own
// defaults -- Third Person the game camera, Smoothed the view anchor on, Immersive off.
void SeedProfile(int p)
{
    CaptureProfile(p);
    const int fp = EntryIndex("FirstPerson"), va = EntryIndex("ViewAnchor");
    if (fp >= 0)
        g_profileValues[p][fp] = p == 1 || p == 2 ? 1.0f : 0.0f;
    if (va >= 0)
        g_profileValues[p][va] = p == 2 ? 1.0f : 0.0f;
    // FIRST PERSON HEAD BONE starts with the body features in its column off (the game's animation untouched) -- the arm IK, the
    // hands on the gun and the Shooter Stance as the profile it was seeded from (2026-12-12, user: "add arm IK and our anti ADS
    // stuff"); the mesh
    // hiding and the near clip as the profile it was seeded from.
    if (p == 3)
        for (const char* k : {"RootFacesCamera", "PositionalHead", "HeadRotationStrength", "HeadFollowsHeadset",
                              "ViewAnchor"})
            if (const int i = EntryIndex(k); i >= 0)
                g_profileValues[p][i] = 0.0f;
}

// WEAPON PROFILES (settings.h): the "Weapon profile" settings per weapon. The active weapon's values live in the settings
// themselves; a weapon gets its own profile once its values differ from the default (the plain ini keys).
// (2026-12-14: the gun's magazine / grip box rows moved into "Grip Slots" stay per weapon by their keys.)
bool PerWeapon(const Entry& e)
{
    return e.kind != Kind::Button && e.kind != Kind::Choice &&
           (strcmp(e.group, "Weapon profile") == 0 || strncmp(e.key, "MagBox", 6) == 0 || strncmp(e.key, "GripBox", 7) == 0 ||
            (strncmp(e.key, "Attach", 6) == 0 && e.key[6] >= '0' && e.key[6] <= '9'));
}
std::vector<float> g_weaponDefault;              // per entry index (only the weapon settings used)
std::map<unsigned, std::vector<float>> g_weapons; // the weapons with their own profile
unsigned g_weaponKey = 0;                         // the weapon whose values the settings hold (0 = none yet: the default)

std::vector<float> WeaponNow()
{
    std::vector<float> v(kEntryCount, 0.0f);
    for (int i = 0; i < kEntryCount; ++i)
        if (PerWeapon(kEntries[i]))
            v[i] = ValueOf(kEntries[i]);
    return v;
}

bool SameWeaponValues(const std::vector<float>& a, const std::vector<float>& b)
{
    for (int i = 0; i < kEntryCount; ++i)
        if (PerWeapon(kEntries[i]) && std::fabs(a[i] - b[i]) > 1e-5f)
            return false;
    return true;
}

// The settings' values back into the profile they belong to (caller holds g_saveMutex).
void CaptureWeapon()
{
    if (g_weaponDefault.empty())
        return;
    const std::vector<float> now = WeaponNow();
    if (!g_weaponKey)
    {
        g_weaponDefault = now;
        return;
    }
    const auto it = g_weapons.find(g_weaponKey);
    if (it != g_weapons.end())
        it->second = now;
    else if (!SameWeaponValues(now, g_weaponDefault))
        g_weapons[g_weaponKey] = now;
}

void ApplyWeapon(unsigned key)
{
    const auto it = g_weapons.find(key);
    const std::vector<float>& v = it != g_weapons.end() ? it->second : g_weaponDefault;
    if (static_cast<int>(v.size()) != kEntryCount)
        return;
    for (int i = 0; i < kEntryCount; ++i)
        if (PerWeapon(kEntries[i]))
            Set(kEntries[i], v[i]);
}

void WeaponNote()
{
    if (!g_weaponKey)
        snprintf(gWeaponProfileNote, sizeof(gWeaponProfileNote), "no weapon yet: the default");
    else
        snprintf(gWeaponProfileNote, sizeof(gWeaponProfileNote), "weapon %08X: %s", g_weaponKey,
                 g_weapons.count(g_weaponKey) ? "its own profile" : "the default");
}

// OPTIC PROFILES (settings.h): the "Optic profile" settings per optic, the same way as the weapons -- the active optic's
// values live in the settings, an optic gets its own profile once its values differ from the default (the plain keys).
bool PerOptic(const Entry& e) { return e.kind != Kind::Button && strcmp(e.group, "Optic profile") == 0; }
std::vector<float> g_opticDefault;
std::map<unsigned long long, std::vector<float>> g_optics;
unsigned long long g_opticKey = 0; // 0 = none found: the default

std::vector<float> OpticNow()
{
    std::vector<float> v(kEntryCount, 0.0f);
    for (int i = 0; i < kEntryCount; ++i)
        if (PerOptic(kEntries[i]))
            v[i] = ValueOf(kEntries[i]);
    return v;
}

bool SameOpticValues(const std::vector<float>& a, const std::vector<float>& b)
{
    for (int i = 0; i < kEntryCount; ++i)
        if (PerOptic(kEntries[i]) && std::fabs(a[i] - b[i]) > 1e-5f)
            return false;
    return true;
}

void CaptureOptic()
{
    if (g_opticDefault.empty())
        return;
    const std::vector<float> now = OpticNow();
    if (!g_opticKey)
    {
        g_opticDefault = now;
        return;
    }
    const auto it = g_optics.find(g_opticKey);
    if (it != g_optics.end())
        it->second = now;
    else if (!SameOpticValues(now, g_opticDefault))
        g_optics[g_opticKey] = now;
}

void ApplyOptic(unsigned long long key)
{
    const auto it = g_optics.find(key);
    const std::vector<float>& v = it != g_optics.end() ? it->second : g_opticDefault;
    if (static_cast<int>(v.size()) != kEntryCount)
        return;
    for (int i = 0; i < kEntryCount; ++i)
        if (PerOptic(kEntries[i]))
            Set(kEntries[i], v[i]);
    // (2026-12-09, user: "we need an off mode. Iron sights don't need optic renders" -- the irons' rear aperture has a
    // glass-like LOD and is found as an optic; 2026-12-13: new optics start Holographic again, user: "all optics that don't
    // have a profile should default to holographic")
    // glass-like LOD and is found as an optic) a newly found optic starts with its sight Off; turned on, it gets its own
    // profile.
    if (key && it == g_optics.end())
        kOpticSight = 1; // (2026-12-13, user: "all optics that don't have a profile should default to holographic")
}

void OpticNote()
{
    if (!g_opticKey)
        snprintf(gOpticProfileNote, sizeof(gOpticProfileNote), "no optic found: the default");
    else
        snprintf(gOpticProfileNote, sizeof(gOpticProfileNote), "optic %llX: %s", g_opticKey, g_optics.count(g_opticKey) ? "its own profile" : "the default");
}

// VEHICLE PROFILES (settings.h): the "Vehicle profile" settings per vehicle, the same way as the optics.
bool PerVehicle(const Entry& e) { return e.kind != Kind::Button && strcmp(e.group, "Vehicle profile") == 0; }
std::vector<float> g_vehicleDefault;
std::map<unsigned long long, std::vector<float>> g_vehicles;
unsigned long long g_vehicleKey = 0; // 0 = none / unknown: the default

std::vector<float> VehicleNow()
{
    std::vector<float> v(kEntryCount, 0.0f);
    for (int i = 0; i < kEntryCount; ++i)
        if (PerVehicle(kEntries[i]))
            v[i] = ValueOf(kEntries[i]);
    return v;
}

void CaptureVehicle()
{
    if (g_vehicleDefault.empty())
        return;
    const std::vector<float> now = VehicleNow();
    if (!g_vehicleKey)
    {
        g_vehicleDefault = now;
        return;
    }
    const auto it = g_vehicles.find(g_vehicleKey);
    bool same = true;
    for (int i = 0; i < kEntryCount; ++i)
        if (PerVehicle(kEntries[i]) && std::fabs(now[i] - g_vehicleDefault[i]) > 1e-5f)
            same = false;
    if (it != g_vehicles.end())
        it->second = now;
    else if (!same)
        g_vehicles[g_vehicleKey] = now;
}

void ApplyVehicle(unsigned long long key)
{
    const auto it = g_vehicles.find(key);
    const std::vector<float>& v = it != g_vehicles.end() ? it->second : g_vehicleDefault;
    if (static_cast<int>(v.size()) != kEntryCount)
        return;
    for (int i = 0; i < kEntryCount; ++i)
        if (PerVehicle(kEntries[i]))
            Set(kEntries[i], v[i]);
}

void VehicleProfileNote()
{
    if (!g_vehicleKey)
        snprintf(gVehicleProfileNote, sizeof(gVehicleProfileNote), "no vehicle: the default");
    else
        snprintf(gVehicleProfileNote, sizeof(gVehicleProfileNote), "vehicle %llX: %s", g_vehicleKey,
                 g_vehicles.count(g_vehicleKey) ? "its own profile" : "the default");
}

// NVG PROFILES (settings.h): the "NVG profile" settings per NVG model, the same way as the vehicles.
bool PerNvg(const Entry& e) { return e.kind != Kind::Button && strcmp(e.group, "NVG profile") == 0; }
std::vector<float> g_nvgDefault;
std::map<unsigned long long, std::vector<float>> g_nvgs;
unsigned long long g_nvgKey = 0; // 0 = no NVG: the default

// NVG PROFILES: the pieces each NVG key stands for (under g_saveMutex), and the keys learnt this session.
std::map<unsigned long long, std::vector<unsigned long long>> g_nvgPieces;
std::set<unsigned long long> g_nvgLearnt;
// (2026-12-11, user: "whenever an NVG profile is edited it links to the current ID NVG, replacing the old link") the
// pieces the game thread identifies as the NVG on the player right now (SetActiveNvg); an edit links the profile to them.
std::vector<unsigned long long> g_nvgCurPieces;
void NvgProfileNote();

std::vector<float> NvgNow()
{
    std::vector<float> v(kEntryCount, 0.0f);
    for (int i = 0; i < kEntryCount; ++i)
        if (PerNvg(kEntries[i]))
            v[i] = ValueOf(kEntries[i]);
    return v;
}

void CaptureNvg()
{
    if (g_nvgDefault.empty())
        return;
    const std::vector<float> now = NvgNow();
    if (!g_nvgKey)
    {
        g_nvgDefault = now;
        return;
    }
    const auto it = g_nvgs.find(g_nvgKey);
    bool same = true;
    for (int i = 0; i < kEntryCount; ++i)
        if (PerNvg(kEntries[i]) && std::fabs(now[i] - g_nvgDefault[i]) > 1e-5f)
            same = false;
    bool edited = false;
    if (it != g_nvgs.end())
    {
        for (int i = 0; i < kEntryCount; ++i)
            if (PerNvg(kEntries[i]) && std::fabs(now[i] - it->second[i]) > 1e-5f)
                edited = true;
        it->second = now;
    }
    else if (!same)
    {
        g_nvgs[g_nvgKey] = now;
        edited = true;
    }
    // (an edit: this profile now stands for the pieces identified as the NVG right now, replacing its old link; another
    // profile linked to exactly these pieces loses its link, so one NVG = one profile)
    if (edited && !g_nvgCurPieces.empty())
    {
        auto& link = g_nvgPieces[g_nvgKey];
        if (link != g_nvgCurPieces)
        {
            for (auto& kv : g_nvgPieces)
                if (kv.first != g_nvgKey && kv.second == g_nvgCurPieces)
                {
                    BPVR_LOG("nvg profile: NVG %llX's link to these pieces moved to NVG %llX", kv.first, g_nvgKey);
                    kv.second.clear();
                }
            link = g_nvgCurPieces;
            char list[160] = "";
            int at = 0;
            for (size_t k = 0; k < link.size() && at < 140; ++k)
                at += snprintf(list + at, sizeof(list) - at, "%s%llX", k ? "," : "", link[k]);
            BPVR_LOG("nvg profile: NVG %llX edited: linked to the pieces on the player now: %s", g_nvgKey, list);
        }
    }
    if (edited)
        NvgProfileNote();
}

void ApplyNvg(unsigned long long key)
{
    const auto it = g_nvgs.find(key);
    const std::vector<float>& v = it != g_nvgs.end() ? it->second : g_nvgDefault;
    if (static_cast<int>(v.size()) != kEntryCount)
        return;
    for (int i = 0; i < kEntryCount; ++i)
        if (PerNvg(kEntries[i]))
            Set(kEntries[i], v[i]);
}

void NvgProfileNote()
{
    if (!g_nvgKey)
        snprintf(gNvgProfileNote, sizeof(gNvgProfileNote), "no NVG on: the default");
    else
    {
        const auto p = g_nvgPieces.find(g_nvgKey);
        snprintf(gNvgProfileNote, sizeof(gNvgProfileNote), "NVG %llX: %s, %zu piece(s) linked", g_nvgKey,
                 g_nvgs.count(g_nvgKey) ? "its own profile" : "the default", p != g_nvgPieces.end() ? p->second.size() : size_t{0});
    }
}

void WriteValue(FILE* f, const char* prefix, const Entry& e, float v)
{
    if (e.kind == Kind::Float)
        fprintf(f, "%s%s=%.4f\n", prefix, e.key, v);
    else
        fprintf(f, "%s%s=%d\n", prefix, e.key, static_cast<int>(std::lround(v)));
}

void Save()
{
    std::lock_guard<std::mutex> lock(g_saveMutex);
    CaptureProfile(kViewProfile);
    CaptureWeapon();
    CaptureOptic();
    CaptureVehicle();
    CaptureNvg();
    FILE* f = nullptr;
    if (fopen_s(&f, IniPath().c_str(), "w") != 0 || !f)
        return;
    fprintf(f, "; Breakpoint VR settings, written by the SteamVR dashboard tab. Change them there.\n");
    for (int i = 0; i < kEntryCount; ++i)
    {
        const Entry& e = kEntries[i];
        if (e.kind == Kind::Button || PerProfile(e))
            continue;
        // (a weapon / optic setting's plain key = the default weapon / optic profile)
        float v = ValueOf(e);
        if (g_userProfile >= 0 && strcmp(e.key, "ViewProfile") == 0)
            v = static_cast<float>(g_userProfile); // (CONVERSATIONS IN THIRD PERSON: never the temporary profile)
        if (PerWeapon(e) && static_cast<int>(g_weaponDefault.size()) == kEntryCount)
            v = g_weaponDefault[i];
        else if (PerNvg(e) && static_cast<int>(g_nvgDefault.size()) == kEntryCount)
            v = g_nvgDefault[i];
        else if (PerVehicle(e) && static_cast<int>(g_vehicleDefault.size()) == kEntryCount)
            v = g_vehicleDefault[i];
        else if (PerOptic(e) && static_cast<int>(g_opticDefault.size()) == kEntryCount)
            v = g_opticDefault[i];
        WriteValue(f, "", e, v);
    }
    // The NVGs with their own profile ("N<NVG key>.<key>").
    for (const auto& o : g_nvgs)
    {
        fprintf(f, "; NVG %llX\n", o.first);
        char prefix[24];
        snprintf(prefix, sizeof(prefix), "N%016llX.", o.first);
        for (int i = 0; i < kEntryCount; ++i)
            if (PerNvg(kEntries[i]))
                WriteValue(f, prefix, kEntries[i], o.second[i]);
        const auto pieces = g_nvgPieces.find(o.first);
        if (pieces != g_nvgPieces.end() && !pieces->second.empty())
        {
            fprintf(f, "NP%016llX=", o.first);
            for (size_t k = 0; k < pieces->second.size(); ++k)
                fprintf(f, "%s%llX", k ? "," : "", pieces->second[k]);
            fprintf(f, "\n");
        }
    }
    // The vehicles with their own profile ("V<vehicle id>.<key>").
    for (const auto& o : g_vehicles)
    {
        fprintf(f, "; vehicle %llX\n", o.first);
        char prefix[24];
        snprintf(prefix, sizeof(prefix), "V%016llX.", o.first);
        for (int i = 0; i < kEntryCount; ++i)
            if (PerVehicle(kEntries[i]))
                WriteValue(f, prefix, kEntries[i], o.second[i]);
    }
    // The optics with their own profile ("O<optic id>.<key>").
    for (const auto& o : g_optics)
    {
        fprintf(f, "; optic %llX\n", o.first);
        char prefix[24];
        snprintf(prefix, sizeof(prefix), "O%016llX.", o.first);
        for (int i = 0; i < kEntryCount; ++i)
            if (PerOptic(kEntries[i]))
                WriteValue(f, prefix, kEntries[i], o.second[i]);
    }
    // The weapons with their own profile ("W<weapon>.<key>").
    for (const auto& w : g_weapons)
    {
        fprintf(f, "; weapon %08X\n", w.first);
        char prefix[16];
        snprintf(prefix, sizeof(prefix), "W%08X.", w.first);
        for (int i = 0; i < kEntryCount; ++i)
            if (PerWeapon(kEntries[i]))
                WriteValue(f, prefix, kEntries[i], w.second[i]);
    }
    // The Body column, per view profile ("P<profile>.<key>").
    for (int p = 0; p < kViewProfileCount; ++p)
    {
        fprintf(f, "; view profile %d: %s\n", p, kViewProfileNames[p]);
        char prefix[8];
        snprintf(prefix, sizeof(prefix), "P%d.", p);
        for (int i = 0; i < kEntryCount; ++i)
            if (PerProfile(kEntries[i]))
                WriteValue(f, prefix, kEntries[i], g_profileValues[p][i]);
    }
    fclose(f);
}

} // namespace

int EntryCount() { return kEntryCount; }
const Entry& EntryAt(int i) { return kEntries[i]; }

float ValueOf(const Entry& e)
{
    switch (e.kind)
    {
    case Kind::Toggle: return *static_cast<bool*>(e.value) ? 1.0f : 0.0f;
    case Kind::Int:
    case Kind::Choice: return static_cast<float>(*static_cast<int*>(e.value));
    case Kind::Float: return *static_cast<float*>(e.value);
    default: return 0.0f;
    }
}

bool EntryVisible(int i)
{
    if (i < 0 || i >= kEntryCount)
        return false;
    const Entry& e = kEntries[i];
    // LEAN (Weapons column since 2026-12-10, every view profile): the lean-to-move input rows only in Lean to move, the
    // follow rows only in Body Follows (user: "Hide the leaning input settings when in body follows mode").
    if (strcmp(e.group, "Lean") == 0)
    {
        if (strncmp(e.key, "LeanFwd", 7) == 0 || strncmp(e.key, "LeanSide", 8) == 0)
            return kPositionalMove == 1;
        if (strncmp(e.key, "Follow", 6) == 0)
            return kPositionalMove == 2;
        return true;
    }
    // ADJUST ANIMATION FOR: only the selected part's rows ("HbAnim<part>..."), in the head bone profile.
    if (strncmp(e.key, "HbAnim", 6) == 0 && e.key[6] >= '0' && e.key[6] <= '9')
        return kViewProfile == 3 && atoi(e.key + 6) == kHbAnimEdit;
    // BODY SLOTS: only the selected slot's rows ("Slot<n>..."); the pouch's action is the magazine, not a pad action.
    // (2026-12-14) The gun's boxes (per weapon): their rows with their entry in the selector.
    if (strncmp(e.key, "AttachLock", 10) == 0)
        return false; // (MOVABLE ATTACHMENTS: the locks are drawn inline on their axis rows; these rows only save them)
    if (strncmp(e.key, "Attach", 6) == 0 && e.key[6] >= '0' && e.key[6] <= '9')
        return e.key[6] - '0' == kAttachEdit; // (MOVABLE ATTACHMENTS: the selected one's rows)
    if (strncmp(e.key, "MagBox", 6) == 0)
        return kSlotEdit == kSlotCount;
    if (strncmp(e.key, "GripBox", 7) == 0)
        return kSlotEdit == kSlotCount + 1;
    if (strncmp(e.key, "Slot", 4) == 0 && e.key[4] >= '0' && e.key[4] <= '9')
    {
        const int slot = e.key[4] - '0';
        return slot == kSlotEdit && !(slot == kSlotPouch && strstr(e.key, "Action"));
    }
    if (e.column != Column::Body)
        return true;
    const int p = kViewProfile;
    auto is = [&](const char* k) { return strcmp(e.key, k) == 0; };
    if (is("FirstPerson"))
        return false; // every profile fixes it
    if (p == 0 && (is("EyeForwardCm") || is("EyeUpCm") || is("StandingHeightCm") || is("ViewAnchor") ||
                   is("ViewAnchorSmoothMs")))
        return false;
    if (p >= 1 && is("HeadFollowsHeadset"))
        return false;
    if (p == 1 && (is("ViewAnchor") || is("ViewAnchorSmoothMs")))
        return false;
    // First Person Smoothed: what the view anchor overrides (settings.h VIEW ANCHOR), while it is on.
    if (p == 2 && kViewAnchor && (is("PositionalHead") || is("HeadRotationStrength")))
        return false;
    // FIRST PERSON HEAD BONE: its own eye offsets (only here), the mesh hiding, the near clip, recenter and the skeleton
    // tools; everything it masks is hidden.
    // THIRD PERSON, REMADE (2026-12-13): its own rows only there; there, everything it masks is hidden (the first-person
    // eyes / head / body / arm settings, the shooter stance, the body facing, the first-person switches) -- the view
    // rows that still apply, the hand-off, the mesh hiding and the skeleton tools stay.
    const bool tpRow = strcmp(e.group, "Third person") == 0;
    if (tpRow)
        return p == 0;
    if (p == 0 && (strcmp(e.group, "Skeleton") == 0 || strcmp(e.group, "Preserve Animation For:") == 0 || strcmp(e.group, "Head look") == 0 ||
                   strcmp(e.group, "Body") == 0 || strcmp(e.group, "Arm IK") == 0 || strcmp(e.group, "Hands") == 0 || strcmp(e.group, "First person") == 0))
        return false;
    const bool headBoneRow = strncmp(e.key, "HeadBoneEye", 11) == 0 || strcmp(e.group, "Head bone IK") == 0 || strcmp(e.group, "Adjust animation for:") == 0;
    if (p != 3)
        return !headBoneRow;
    if (headBoneRow || is("ViewProfile") || is("RecenterStanding") || is("RecenterOnMenuExit"))
        return true;
    // (2026-12-12: the arm IK, hands, shoulder offsets and the Shooter Stance too)
    return strcmp(e.group, "Hide body meshes") == 0 || strcmp(e.group, "Skeleton tools") == 0 || strcmp(e.group, "Arm IK") == 0 || GlobalBodyRow(e) ||
           strcmp(e.group, "Hands") == 0 || strstr(e.key, "Shoulder") != nullptr || is("ShooterStance") ||
           // (HEAD DIRECTION: the chest / legs / hips facing settings it uses)
           is("LegsFaceLimitDeg") || is("BodyTurnSeconds") || is("BodyTurnCurve") || is("BodySplitHips") || is("ChestTurnSeconds") ||
           is("ChestTurnLimitDeg");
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
        if (strcmp(e.key, "RecordInputs") == 0)
            g_recordInputsButton.store(true);
        if (strcmp(e.key, "CullTrace") == 0)
            g_cullTraceButton.store(true);
        if (strcmp(e.key, "NvgLearnNow") == 0)
            g_nvgLearnButton.store(true);
        if (strcmp(e.key, "NvgReset") == 0)
        {
            {
                std::lock_guard<std::mutex> lock(g_saveMutex);
                g_nvgs.erase(g_nvgKey);
                ApplyNvg(g_nvgKey); // (the default)
                NvgProfileNote();
            }
            BPVR_LOG("dashboard: NVG %llX back to the default profile", g_nvgKey);
            Save();
            return;
        }
        if (strcmp(e.key, "VehicleReset") == 0)
        {
            {
                std::lock_guard<std::mutex> lock(g_saveMutex);
                g_vehicles.erase(g_vehicleKey);
                ApplyVehicle(g_vehicleKey); // (the default)
                VehicleProfileNote();
            }
            BPVR_LOG("dashboard: vehicle %llX back to the default profile", g_vehicleKey);
            Save();
            return;
        }
        if (strcmp(e.key, "WriteBoneList") == 0)
            g_boneListButton.store(true);
        if (strcmp(e.key, "OpticRescan") == 0)
            RescanGunParts();
        if (strcmp(e.key, "WeaponReset") == 0)
        {
            {
                std::lock_guard<std::mutex> lock(g_saveMutex);
                g_weapons.erase(g_weaponKey);
                ApplyWeapon(g_weaponKey); // (the default)
                WeaponNote();
            }
            BPVR_LOG("dashboard: weapon %08X back to the default profile", g_weaponKey);
            Save();
            return;
        }
        if (strcmp(e.key, "OpticReset") == 0)
        {
            {
                std::lock_guard<std::mutex> lock(g_saveMutex);
                g_optics.erase(g_opticKey);
                ApplyOptic(g_opticKey); // (the default)
                OpticNote();
            }
            BPVR_LOG("dashboard: optic %llX back to the default profile", g_opticKey);
            Save();
            return;
        }
        if (strcmp(e.key, "AttachReset") == 0)
        {
            const int a = std::clamp(kAttachEdit, 0, kAttachCount - 1);
            for (int k = 0; k < 3; ++k)
                kAttachOffCm[a][k] = kAttachRotDeg[a][k] = 0.0f;
            BPVR_LOG("dashboard: %s back to where the gun has it (this gun)", kAttachNames[a]);
            Save();
            return;
        }
        if (strcmp(e.key, "GameGraphicsBaseline") == 0)
            ApplyGraphicsBaseline();
        if (strcmp(e.key, "RecenterStanding") == 0)
            PressRecenterStanding();
        BPVR_LOG("dashboard: %s", e.label);
        return;
    }
    if (e.kind == Kind::Choice)
    {
        // Wraps around. The view profile: the old one's values kept, the new one's put in.
        const int lo = static_cast<int>(e.min), count = static_cast<int>(e.max) - lo + 1;
        const int cur = *static_cast<int*>(e.value);
        const int next = lo + (((cur - lo + steps) % count) + count) % count;
        if (strcmp(e.key, "ViewProfile") == 0)
        {
            {
                std::lock_guard<std::mutex> lock(g_saveMutex);
                CaptureProfile(cur);
            }
            g_userProfile = -1; // (a temporary profile, if any, is over: this pick stays)
            kViewProfile = next;
            ApplyProfile(next);
        }
        else
            *static_cast<int*>(e.value) = next;
        BPVR_LOG("dashboard: %s = %s", e.label, e.choices ? e.choices[next - lo] : "?");
        Save();
        return;
    }
    // INLINE CONTROLS (settings.h Entry::lock / reset): the row's lock flips, or its value goes back to resetTo.
    if (steps == kStepLock && e.lock)
    {
        *e.lock = !*e.lock;
        BPVR_LOG("dashboard: %s %s", e.label, *e.lock ? "locked" : "unlocked");
        Save();
        return;
    }
    if (steps == kStepReset && e.reset)
    {
        Set(e, e.resetTo);
        BPVR_LOG("dashboard: %s reset to %.*f", e.label, e.kind == Kind::Float ? e.decimals : 0, ValueOf(e));
        Save();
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
    for (int p = 0; p < kViewProfileCount; ++p)
        CaptureProfile(p); // (the code defaults under any key a saved profile lacks)
    bool seen[kViewProfileCount] = {}, seenUser[kViewProfileCount] = {}, haveProfileKey = false, legacyCustomAds = false;
    std::vector<std::pair<unsigned, std::pair<int, float>>> weaponLines;
    std::vector<std::pair<unsigned long long, std::pair<int, float>>> opticLines; // (OPTIC PROFILES)
    std::vector<std::pair<unsigned long long, std::pair<int, float>>> vehicleLines; // (VEHICLE PROFILES)
    std::vector<std::pair<unsigned long long, std::pair<int, float>>> nvgLines; // (NVG PROFILES)
    g_opticDefault.clear();
    g_optics.clear();
    g_opticKey = 0;
    g_weaponDefault.clear();
    g_weapons.clear();
    g_weaponKey = 0;
    int loaded = 0;
    // One "key=value" line; user = from bpvr_settings.ini (else the built-in defaults, default_settings.h).
    auto parse = [&](char* line, bool user) {
        char* eq = strchr(line, '=');
        if (!eq || line[0] == ';')
            return;
        *eq = 0;
        const float v = static_cast<float>(atof(eq + 1));
        // "P<n>.<key>": a view profile's value.
        if (line[0] == 'P' && line[1] >= '0' && line[1] < '0' + kViewProfileCount && line[2] == '.')
        {
            const int p = line[1] - '0', i = EntryIndex(line + 3);
            if (i >= 0 && PerProfile(kEntries[i]))
            {
                const Entry& e = kEntries[i];
                g_profileValues[p][i] = v < e.min ? e.min : (v > e.max ? e.max : v);
                seen[p] = true;
                seenUser[p] |= user;
                loaded += user;
            }
            // (a setting that left the Body column -- the gun's offset / turn went to the weapon profile, 2026-12-06):
            // the active view profile's value is the setting's.
            else if (user && i >= 0 && !PerProfile(kEntries[i]) && kEntries[i].kind != Kind::Button && p == kViewProfile)
                Set(kEntries[i], v);
            return;
        }
        // "NP<NVG key>=<id>,<id>...": the pieces an NVG profile stands for (NVG PROFILES).
        if (line[0] == 'N' && line[1] == 'P' && strlen(line) == 18)
        {
            const unsigned long long key = strtoull(line + 2, nullptr, 16);
            std::vector<unsigned long long> ids;
            for (char* p = eq + 1; *p;)
            {
                char* end = nullptr;
                const unsigned long long id = strtoull(p, &end, 16);
                if (end == p)
                    break;
                if (id)
                    ids.push_back(id);
                p = *end == ',' ? end + 1 : end;
                if (*p == '\r' || *p == '\n')
                    break;
            }
            if (key && !ids.empty())
                g_nvgPieces[key] = ids;
            return;
        }
        // "N<NVG key>.<key>": an NVG's own profile value (NVG PROFILES).
        if (line[0] == 'N' && strlen(line) > 18 && line[17] == '.')
        {
            const unsigned long long key = strtoull(std::string(line + 1, 16).c_str(), nullptr, 16);
            const int i = EntryIndex(line + 18);
            if (key && i >= 0 && PerNvg(kEntries[i]))
            {
                const Entry& e = kEntries[i];
                nvgLines.push_back({key, {i, v < e.min ? e.min : (v > e.max ? e.max : v)}});
                loaded += user;
            }
            return;
        }
        // "V<vehicle id>.<key>": a vehicle's own profile value (VEHICLE PROFILES).
        if (line[0] == 'V' && strlen(line) > 18 && line[17] == '.')
        {
            const unsigned long long key = strtoull(std::string(line + 1, 16).c_str(), nullptr, 16);
            const int i = EntryIndex(line + 18);
            if (key && i >= 0 && PerVehicle(kEntries[i]))
            {
                const Entry& e = kEntries[i];
                vehicleLines.push_back({key, {i, v < e.min ? e.min : (v > e.max ? e.max : v)}});
                loaded += user;
            }
            return;
        }
        // "O<optic id>.<key>": an optic's own profile value (OPTIC PROFILES).
        if (line[0] == 'O' && strlen(line) > 18 && line[17] == '.')
        {
            const unsigned long long key = strtoull(std::string(line + 1, 16).c_str(), nullptr, 16);
            const int i = EntryIndex(line + 18);
            if (key && i >= 0 && PerOptic(kEntries[i]))
            {
                const Entry& e = kEntries[i];
                opticLines.push_back({key, {i, v < e.min ? e.min : (v > e.max ? e.max : v)}});
                loaded += user;
            }
            return;
        }
        // "W<weapon>.<key>": a weapon's own profile value (WEAPON PROFILES).
        if (line[0] == 'W' && strlen(line) > 10 && line[9] == '.')
        {
            const unsigned key = static_cast<unsigned>(strtoul(std::string(line + 1, 8).c_str(), nullptr, 16));
            const int i = EntryIndex(line + 10);
            if (key && i >= 0 && PerWeapon(kEntries[i]))
            {
                const Entry& e = kEntries[i];
                weaponLines.push_back({key, {i, v < e.min ? e.min : (v > e.max ? e.max : v)}});
                loaded += user;
            }
            return;
        }
        // (2026-12-06) The custom ADS state is part of the Shooter Stance now.
        if (strcmp(line, "CustomAdsState") == 0)
        {
            legacyCustomAds = v != 0.0f;
            return;
        }
        if (user && strcmp(line, "ViewProfile") == 0)
            haveProfileKey = true;
        const int i = EntryIndex(line);
        if (i >= 0 && kEntries[i].kind != Kind::Button)
        {
            Set(kEntries[i], v); // (a Body key without a prefix: an ini from before the view profiles)
            loaded += user;
        }
    };
    // DEFAULT SETTINGS (v0.85): the built-in values first (default_settings.h)...
    for (const char* chunk : kDefaultIniChunks)
    {
        std::string text(chunk);
        size_t at = 0;
        while (at < text.size())
        {
            size_t end = text.find('\n', at);
            if (end == std::string::npos)
                end = text.size();
            std::string one = text.substr(at, end - at);
            at = end + 1;
            if (!one.empty())
                parse(one.data(), false);
        }
    }
    // ...then the user's file over them.
    FILE* f = nullptr;
    const bool haveFile = fopen_s(&f, IniPath().c_str(), "r") == 0 && f;
    if (!haveFile)
        BPVR_LOG("settings: no bpvr_settings.ini yet, using the built-in defaults (2026-12-10)");
    else
    {
        char line[256];
        while (fgets(line, sizeof(line), f))
            parse(line, true);
        fclose(f);
    }
    if (legacyCustomAds)
        kShooterStance = true;
    // An ini from before the profiles: the profile its own settings describe, seeded from them (not the defaults').
    const bool legacy = haveFile && !haveProfileKey;
    if (legacy)
        kViewProfile = !kFirstPerson ? 0 : kViewAnchor ? 2 : 1;
    for (int p = 0; p < kViewProfileCount; ++p)
        if (legacy ? !seenUser[p] : !seen[p])
            SeedProfile(p);
    ApplyProfile(kViewProfile);
    // WEAPON PROFILES: the plain keys are the default; each weapon's own lines over it (the defaults' first).
    g_weaponDefault = WeaponNow();
    for (const auto& w : weaponLines)
    {
        auto it = g_weapons.find(w.first);
        if (it == g_weapons.end())
            it = g_weapons.emplace(w.first, g_weaponDefault).first;
        it->second[w.second.first] = w.second.second;
    }
    WeaponNote();
    // OPTIC PROFILES: the same, per optic.
    g_opticDefault = OpticNow();
    for (const auto& o : opticLines)
    {
        auto it = g_optics.find(o.first);
        if (it == g_optics.end())
            it = g_optics.emplace(o.first, g_opticDefault).first;
        it->second[o.second.first] = o.second.second;
    }
    OpticNote();
    // VEHICLE PROFILES: the same, per vehicle.
    g_vehicleDefault = VehicleNow();
    for (const auto& o : vehicleLines)
    {
        auto it = g_vehicles.find(o.first);
        if (it == g_vehicles.end())
            it = g_vehicles.emplace(o.first, g_vehicleDefault).first;
        it->second[o.second.first] = o.second.second;
    }
    VehicleProfileNote();
    // NVG PROFILES: the same, per NVG.
    g_nvgDefault = NvgNow();
    for (const auto& o : nvgLines)
    {
        auto it = g_nvgs.find(o.first);
        if (it == g_nvgs.end())
            it = g_nvgs.emplace(o.first, g_nvgDefault).first;
        it->second[o.second.first] = o.second.second;
    }
    NvgProfileNote();
    gActiveRenderScale = kRenderScale; // latched: the hooks size the swap chain with it for the whole session
    BPVR_LOG("settings: %d loaded from bpvr_settings.ini over the built-in defaults (2026-12-10) (render scale %.2f this session); view profile %d %s", loaded,
             gActiveRenderScale, kViewProfile, kViewProfileNames[kViewProfile]);
}

// WEAPON PROFILES: the weapon in the hands (game thread, on a change): the last one's values kept, this one's put in.
void SetActiveWeapon(unsigned key)
{
    if (!key)
        return;
    std::lock_guard<std::mutex> lock(g_saveMutex);
    if (key == g_weaponKey)
        return;
    CaptureWeapon();
    g_weaponKey = key;
    ApplyWeapon(key);
    WeaponNote();
    BPVR_LOG("weapon profile: weapon %08X in the hands (%s)", key, g_weapons.count(key) ? "its own profile" : "the default");
}

// The user's own view profile, also while a temporary one is in force (CUTSCENE HEAD VIEW: first person only).
int UserViewProfile() { return g_userProfile >= 0 ? g_userProfile : kViewProfile; }

// CONVERSATIONS IN THIRD PERSON (settings.h): a view profile put in force for now / the user's own back (-1).
void SetTemporaryViewProfile(int p)
{
    int apply = -1;
    {
        std::lock_guard<std::mutex> lock(g_saveMutex);
        if (p >= 0)
        {
            if (g_userProfile >= 0 || kViewProfile == p || p >= kViewProfileCount)
                return;
            CaptureProfile(kViewProfile);
            // (CUTSCENE HEAD VIEW: the user's own pieces and eye offset, for when the eyes are on the head in a cutscene)
            memcpy(gUserMeshShown, kMeshShown, sizeof(gUserMeshShown));
            gUserHideBodyAll = kHideBodyAll;
            if (kHeadBoneView)
                memcpy(gUserEyeCm, kHeadBoneEyeCm, sizeof(gUserEyeCm));
            else
            {
                gUserEyeCm[0] = 0.0f;
                gUserEyeCm[1] = kEyeForwardCm;
                gUserEyeCm[2] = kEyeUpCm;
            }
            g_userProfile = kViewProfile;
            kViewProfile = p;
            apply = p;
        }
        else if (g_userProfile >= 0)
        {
            CaptureProfile(kViewProfile);
            kViewProfile = g_userProfile;
            g_userProfile = -1;
            apply = kViewProfile;
        }
    }
    if (apply < 0)
        return;
    ApplyProfile(apply);
    gTemporaryProfile = p >= 0;
    BPVR_LOG("view profile: %s (%s)", kViewProfileNames[apply], p >= 0 ? "for now -- the user's own comes back after" : "the user's own again");
}

// OPTIC PROFILES: the optic on the gun (game thread, on a change; 0 = none found -> the default).
void SetActiveOptic(unsigned long long key)
{
    std::lock_guard<std::mutex> lock(g_saveMutex);
    if (key == g_opticKey && !g_opticDefault.empty())
        return;
    CaptureOptic();
    g_opticKey = key;
    ApplyOptic(key);
    OpticNote();
    BPVR_LOG("optic profile: optic %llX (%s)", key, !key ? "none found: the default" : g_optics.count(key) ? "its own profile" : "the default");
}

// VEHICLE PROFILES: the vehicle the player sits in (game thread, on a change; 0 = none / unknown -> the default).
void SetActiveVehicle(unsigned long long key)
{
    std::lock_guard<std::mutex> lock(g_saveMutex);
    if (key == g_vehicleKey && !g_vehicleDefault.empty())
        return;
    CaptureVehicle();
    g_vehicleKey = key;
    ApplyVehicle(key);
    VehicleProfileNote();
    BPVR_LOG("vehicle profile: vehicle %llX (%s)", key, !key ? "none: the default" : g_vehicles.count(key) ? "its own profile" : "the default");
}

// NVG PROFILES: the NVG on the player (game thread, on a change; 0 = none -> the default).
void SetActiveNvg(unsigned long long key, const std::vector<unsigned long long>& pieces)
{
    std::lock_guard<std::mutex> lock(g_saveMutex);
    std::vector<unsigned long long> sorted = pieces;
    std::sort(sorted.begin(), sorted.end());
    if (key == g_nvgKey && !g_nvgDefault.empty())
    {
        g_nvgCurPieces = sorted;
        return;
    }
    CaptureNvg(); // (the old NVG's values, with the old NVG's pieces still current)
    g_nvgCurPieces = sorted;
    g_nvgKey = key;
    ApplyNvg(key);
    NvgProfileNote();
    BPVR_LOG("nvg profile: NVG %llX (%s)", key, !key ? "none: the default" : g_nvgs.count(key) ? "its own profile" : "the default");
}

// NVG PROFILES: the pieces an NVG key stands for (game thread, when pieces are added).
void NoteNvgPieces(unsigned long long key, const std::vector<unsigned long long>& pieces)
{
    if (!key || pieces.empty())
        return;
    std::lock_guard<std::mutex> lock(g_saveMutex);
    auto& p = g_nvgPieces[key];
    if (p.empty())
        p = pieces;
}

// NVG PROFILES: parts learnt for this key this session (culltrace.cpp) -- it counts as a known NVG.
void NoteNvgLearnt(unsigned long long key)
{
    if (!key)
        return;
    std::lock_guard<std::mutex> lock(g_saveMutex);
    g_nvgLearnt.insert(key);
}

// NVG PROFILES: the known NVG (own profile or learnt) whose pieces are all on the player -- the one with the most pieces;
// 0 = none.
unsigned long long FindNvg(const std::vector<unsigned long long>& onPlayer, std::vector<unsigned long long>* pieces)
{
    std::lock_guard<std::mutex> lock(g_saveMutex);
    unsigned long long best = 0;
    size_t bestCount = 0;
    for (const auto& kv : g_nvgPieces)
    {
        if (kv.second.empty() || kv.second.size() <= bestCount || (!g_nvgs.count(kv.first) && !g_nvgLearnt.count(kv.first)))
            continue;
        bool all = true;
        for (unsigned long long id : kv.second)
            all = all && std::find(onPlayer.begin(), onPlayer.end(), id) != onPlayer.end();
        if (all)
            best = kv.first, bestCount = kv.second.size();
    }
    if (best && pieces)
        *pieces = g_nvgPieces[best];
    return best;
}
bool ConsumeRecordInputsButton() { return g_recordInputsButton.exchange(false); }
bool ConsumeCullTraceButton() { return g_cullTraceButton.exchange(false); }
bool ConsumeNvgLearnButton() { return g_nvgLearnButton.exchange(false); }

// RECENTER + STANDING HEIGHT (2026-12-06, user: one button, at the top of the profile section; also on leaving a menu,
// kRecenterOnMenuExit): the recenter, and the standing eye height taken now -- not in Third Person (no eye height there).
void PressRecenterStanding()
{
    g_recenterButton.store(true);
    gHeadBoneNeutralReset = true; // (FIRST PERSON HEAD BONE: the head's neutral taken again)
    if (kViewProfile != 0)
        g_standingButton.store(true);
}

std::atomic<bool> g_gunPartsRescan{false};
void RescanGunParts() { g_gunPartsRescan.store(true); }
bool ConsumeGunPartsRescan() { return g_gunPartsRescan.exchange(false); }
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
void ApplyPendingGraphicsBaseline(char* note, size_t size); // (GAME GRAPHICS BASELINE, below)
void PatchGameIni()
{
    ApplyPendingGraphicsBaseline(g_patchNote, sizeof(g_patchNote));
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

namespace bpvr::settings {

// GAME GRAPHICS BASELINE (2026-12-07, user: "a button that when pressed will override the game's graphic settings with
// the ones I have currently, so others have the same baseline as me"; a game restart is fine). The user's GRB.ini of
// 2026-12-07 (v0.85), graphics only (user: "ensure it's only graphic settings being changed"): [Quality And Performance]
// and the two image settings under [Display Settings] (TemporalInjection, FogBlur), plus WindowMode 1 (the windowed swap
// chain render scale needs; exclusive fullscreen keeps the buffer at the real size) -- no resolution, VSync,
// frame limits, FOV, HDR, monitor or adapter. The button writes
// it into GRB.ini (the first time a copy of the old one is kept as GRB.ini.bpvr_backup) and leaves bpvr_graphics_pending
// beside the mod: the game seems to write its settings back on exit, so the next launch writes them again before the
// game reads GRB.ini (PatchGameIni) and removes the marker.
namespace
{
struct GfxValue
{
    const wchar_t* section;
    const wchar_t* key;
    const wchar_t* value;
};
// (Values from configs/defaults-2026-12-10/GRB.ini: the user's graphics of 2026-12-10.)
constexpr GfxValue kGfxBaseline[] = {
    {L"Display Settings", L"WindowMode", L"1"}, // (windowed swap chain: render scale needs it, user 2026-12-07)
    {L"Display Settings", L"TemporalInjection", L"0"},
    {L"Display Settings", L"FogBlur", L"0"},
    {L"Quality And Performance", L"EnableAntiAliasing", L"1"},
    {L"Quality And Performance", L"UseSharpening", L"0"},
    {L"Quality And Performance", L"SharpenLevel", L"1.00000"},
    {L"Quality And Performance", L"Supersampling", L"1.00000"},
    {L"Quality And Performance", L"TextureQuality", L"2"},
    {L"Quality And Performance", L"AmbientOcclusion", L"1"},
    {L"Quality And Performance", L"LevelOfDetail", L"4"},
    {L"Quality And Performance", L"Anisotropy", L"4"},
    {L"Quality And Performance", L"TerrainQuality", L"2"},
    {L"Quality And Performance", L"GrassQuality", L"3"},
    {L"Quality And Performance", L"ScreenSpaceReflections", L"2"},
    {L"Quality And Performance", L"ShadowQuality", L"3"},
    {L"Quality And Performance", L"ScreenSpaceShadows", L"0"},
    {L"Quality And Performance", L"MotionBlur", L"0"},
    {L"Quality And Performance", L"Bloom", L"1"},
    {L"Quality And Performance", L"VolumetricFog", L"2"},
    {L"Quality And Performance", L"SubSurfaceScattering", L"1"},
    {L"Quality And Performance", L"LongRangeShadows", L"1"},
    {L"Quality And Performance", L"ClothSimulation", L"0"},
};

std::wstring GameIniPath()
{
    wchar_t profile[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"USERPROFILE", profile, MAX_PATH);
    if (!n || n >= MAX_PATH)
        return L"";
    return std::wstring(profile) + L"/Documents/My Games/Ghost Recon Breakpoint/GRB.ini";
}

std::string GraphicsMarkerPath() { return ModuleFolder() + "bpvr_graphics_pending"; }

// The baseline into GRB.ini; the number of values written (-1: no GRB.ini -- the game hasn't run yet).
int WriteGraphicsBaseline(const std::wstring& path)
{
    if (path.empty() || GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES)
        return -1;
    CopyFileW(path.c_str(), (path + L".bpvr_backup").c_str(), TRUE); // (only the first time)
    int ok = 0;
    for (const GfxValue& v : kGfxBaseline)
        if (WritePrivateProfileStringW(v.section, v.key, v.value, path.c_str()))
            ++ok;
    return ok;
}
} // namespace

void ApplyGraphicsBaseline()
{
    const int n = WriteGraphicsBaseline(GameIniPath());
    constexpr int total = static_cast<int>(sizeof(kGfxBaseline) / sizeof(kGfxBaseline[0]));
    if (n < 0)
    {
        snprintf(gGfxNote, sizeof(gGfxNote), "no GRB.ini found (Documents/My Games)");
        BPVR_LOG("game graphics baseline: no GRB.ini under %%USERPROFILE%%/Documents/My Games/Ghost Recon Breakpoint");
        return;
    }
    if (FILE* f = nullptr; fopen_s(&f, GraphicsMarkerPath().c_str(), "w") == 0 && f)
    {
        fprintf(f, "Breakpoint VR: the game graphics baseline is written into GRB.ini again at the next launch.\n");
        fclose(f);
    }
    snprintf(gGfxNote, sizeof(gGfxNote), "%d of %d written: restart the game", n, total);
    BPVR_LOG("game graphics baseline: %d of %d values written into GRB.ini (old one kept as GRB.ini.bpvr_backup); again at the next launch",
             n, total);
}

// (PatchGameIni, DllMain: the pending baseline before the game reads GRB.ini.)
void ApplyPendingGraphicsBaseline(char* note, size_t size)
{
    const std::string marker = GraphicsMarkerPath();
    if (GetFileAttributesA(marker.c_str()) == INVALID_FILE_ATTRIBUTES)
        return;
    const int n = WriteGraphicsBaseline(GameIniPath());
    DeleteFileA(marker.c_str());
    const size_t used = strlen(note);
    snprintf(note + used, size - used, "%sgame graphics baseline: %d values written into GRB.ini at launch", used ? "; " : "", n);
}

} // namespace bpvr::settings
