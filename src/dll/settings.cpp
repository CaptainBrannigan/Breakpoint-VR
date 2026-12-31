#include "settings.h"
#include "default_settings.h"

#include "log.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <condition_variable>
#include <cstdarg>
#include <cstring>
#include <mutex>
#include <map>
#include <set>
#include <string>
#include <thread>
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
std::atomic<bool> g_terrainRefreshButton{false}; // (REFRESH TERRAIN TILES, readback.cpp)
std::atomic<bool> g_forgetBackdropButton{false}; // (FORGET THE CONVERSATION BACKDROP, hudeye.cpp; 2026-12-15 review HE-4)
std::atomic<bool> g_inputBindingsButton{false};  // (WRITE INPUT BINDINGS, game.cpp; 2026-12-15 batch 2)
std::atomic<bool> g_staticGripCalButton{false};  // (STATIC SECONDARY GRIP's calibration, game.cpp; 2026-12-15 batch 2)
std::atomic<bool> g_reloadLearnButton{false};    // (RELOAD LEARN, game.cpp ReloadLearnFrame; 2026-12-24)
std::atomic<bool> g_reloadSoundPlay{false};                      // (RELOAD SOUNDS, game.cpp ReloadSoundsFrame; 2026-12-25)
std::atomic<int> g_reloadSoundEdit{0};                           // (the picked sound's new step + 1; 0 = none)
std::atomic<bool> g_vrHudReportButton{false};    // (VR HUD report, vrhud.cpp; 2026-12-16)
std::atomic<bool> g_markerListButton{false};     // (VR HUD: write marker list, hudsrc.cpp)
std::atomic<bool> g_hudOptionsButton{false};     // (VR HUD: write HUD option rows, hudsrc.cpp)
std::atomic<bool> g_promptSourcesButton{false};  // (VR HUD: write prompt sources, hudsrc.cpp; 2026-12-16 third pass)
std::atomic<int> g_compassStep{0};               // (VR HUD: compass Next +1 / Previous -1, hudsrc.cpp)
std::atomic<int> g_wristPageStep{0};             // (WRIST SCREEN: Next page +1 / Previous page -1, vrhud.cpp; 2026-12-16)
std::atomic<bool> g_hudStoreButton{false};       // (WRIST SCREEN DISCOVERY: write HUD store, hudsrc.cpp)
std::atomic<bool> g_inventoryButton{false};      // (WRIST SCREEN DISCOVERY: write inventory, hudsrc.cpp)
std::atomic<bool> g_phoenixCensusButton{false};  // (PHOENIX HUD CENSUS, 2026-12-23: phoenixcensus.cpp, the Present thread)
std::atomic<bool> g_vkCensusButton{false};       // (VULKAN FRAME CENSUS, 2026-12-30: vkcore.cpp, the present thread)
std::atomic<bool> g_vkCensusDelayButton{false};  // (the census 5 s after the press)
std::atomic<bool> g_phoenixCensusDelayButton{false}; // (2026-12-23, DELAYED CENSUS: the census 5 s later -- the dashboard closed, RB held)
std::atomic<bool> g_meshListButton{false};
std::atomic<unsigned> g_phoneButtons{0};         // (PHONE WATCH + HAND ITEM BROWSER, phonewatch.cpp; 2026-12-19: kPhoneBtn* bits)
std::atomic<bool> g_uiListButton{false};
std::atomic<bool> g_uiScanButton{false};
std::mutex g_saveMutex;
// HEAD MESH HIDE (settings.h, 2026-12-15 review): the per-piece overrides, piece id -> 1 show / 2 hide (auto = absent), for
// every profile and character; under g_saveMutex. The counter moves on every change (the game thread copies them then).
std::map<unsigned long long, int> g_meshPieceOverrides;
std::atomic<unsigned> g_meshPieceGen{1};

// Order = order within each column. Every note says briefly why the setting is there.
const Entry kEntries[] = {
    // LEFT: technical
    {"Stereo", "Rendering", "Engine stereo", Column::Technical, Kind::Toggle, &kStereo, 0, 1, 1, 0, "", "off: the flat game"},
    // TWO IMAGES (settings.h; stereo.cpp; 2026-12-19, user: "Get started on the stereo branch, I'll worry about the performance
    // comparisons"): new key, default 0 = today's two views; Choice values append-only.
    // (FRAME-SEQUENTIAL, 2026-12-19: value 2 appended)
    // (FRAME-SEQUENTIAL, BOTH EYES PER FRAME, 2026-12-20; user: "For frame sequential can you easily add both eyes rendered in the
    // same frame?": value 3 appended; the two-view eye size toggle sizes it too)
    // (2026-12-23, DASHBOARD REORGANISED; user: "frame sequential needs renaming to AER ... The single frame render should be called
    // stereo and the two view should be called splitscreen stereo": the method names, settings.h kStereoMethodNames)
    {"StereoMethod", "Rendering", "Stereo method", Column::Technical, Kind::Choice, &kStereoMethod, 0, 3, 1, 0, "", gStereoMethodNote, 0, 10,
     kStereoMethodNames},
    // AER (2026-12-23, DASHBOARD REORGANISED; user: "the AER section needs to show up under it's settings, only while its active
    // (unless they also work in in the other modes like TAA history)"): a sub-section under "Stereo method", shown while AER is
    // chosen (settings.h AerChosen: the dashboard's value, so it can be set before the restart). Every row here acts only in AER
    // (AerOn()); "TAA history per eye" also serves Splitscreen Stereo and stays in Rendering. "DLSS in AER: stretch object motion"
    // moved in from Rendering (r->aer only). Was "Alternating eye (AER)", lower in the column.
    {"WaitForGpuReadbacks", "AER", "Wait for GPU readbacks", Column::Technical, Kind::Toggle, &kWaitForGpuReadbacks,
     0, 1, 1, 0, "", "fixes mesh pop-in"},
    {"ReadbackWaitMaxMs", "AER", "GPU readbacks: wait at most", Column::Technical, Kind::Float, &kReadbackWaitMaxMs, 0.5f, 20.0f,
     0.5f, 1, "ms", "per read; then the game skips it"},
    // AER PAIR POSITION + AER TEMPORAL TESTS (settings.h; stereo.cpp, aerconst.cpp, taa.cpp; 2026-12-17): AER only, off by default.
    {"AerPairPosition", "AER", "AER pair position", Column::Technical, Kind::Choice, &kAerPairPosition, 0, 1, 1, 0, "", gAerPairNote, 0, 10,
     kAerPairPositionNames},
    {"AerTaaNoMotion", "AER", "AER: TAA ignores motion vectors", Column::Technical, Kind::Toggle, &kAerTaaNoMotion, 0, 1, 1, 0, "",
     gAerTaaNote},
    // AER: MOTION VECTORS PER EYE (settings.h kAerMotionPerEye, aerconst.cpp; 2026-12-18): a new key, off by default in the test
    // build; values append-only.
    {"AerMotionPerEye", "AER", "AER: motion vectors per eye", Column::Technical, Kind::Choice, &kAerMotionPerEye, 0, 2, 1, 0, "",
     gAerMvNote, 0, 10, kAerMotionPerEyeNames},
    {"AerJitterPattern", "AER", "AER: jitter pattern", Column::Technical, Kind::Choice, &kAerJitterPattern, 0, 8, 1, 0, "", gAerJitterNote, 0,
     10, kAerJitterPatternNames},
    {"AerSsbnTemporal", "AER", "AER: bent-normal history off", Column::Technical, Kind::Toggle, &kAerSsbnTemporalOff, 0, 1, 1, 0, "",
     gAerSsbnNote},
    // AER WORLD MARKERS (settings.h kAerMarkerFix, aermark.cpp; 2026-12-17)
    {"AerMarkerFix", "AER", "AER: correct world markers per eye", Column::Technical, Kind::Toggle, &kAerMarkerFix, 0, 1, 1, 0, "",
     gAerMarkerNote},
    {"DlssAerStretch", "AER", "DLSS in AER: stretch object motion", Column::Technical, Kind::Toggle, &kDlssAerStretch, 0, 1, 1, 0, "",
     "needs 'motion vectors per eye'"},
    {"GameGraphicsBaseline", "Rendering", "Apply the game graphics baseline", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0, "", gGfxNote},
    {"EyeLeadFrames", "Rendering", "Eyes lead the movement by", Column::Technical, Kind::Float, &kEyeLeadFrames, 0.0f, 2.0f, 0.1f, 1, "frames", gEyeLeadNote},
    {"PoseOneSample", "Rendering", "Poses: one sample per game frame", Column::Technical, Kind::Toggle, &kPoseOneSample, 0, 1, 1, 0, "",
     "head and hands placed from the same headset sample"},
    {"Vrs", "Rendering", "Variable-rate shading (NVIDIA)", Column::Technical, Kind::Toggle, &kVrs, 0, 1, 1, 0, "", gVrsNote},
    {"VrsFullPct", "Rendering", "VRS: full rate within", Column::Technical, Kind::Float, &kVrsFullPct, 10.0f, 150.0f, 5.0f, 0, "%", "of the eye's half-size"},
    {"VrsHalfPct", "Rendering", "VRS: half rate within", Column::Technical, Kind::Float, &kVrsHalfPct, 15.0f, 200.0f, 5.0f, 0, "%", "beyond: quarter rate"},
    // VRS: ALPHA-TESTED AT FULL RATE, TAA HISTORY IN MOTION, TAA JITTER (TWO VIEWS) (settings.h; vrs.cpp, nvg.cpp, taa.cpp; 2026-12-18)
    {"VrsFullRateDiscard", "Rendering", "VRS: alpha-tested at full rate", Column::Technical, Kind::Toggle, &kVrsFullRateDiscard, 0, 1, 1, 0, "",
     gVrsDiscardNote},
    // (2026-12-23: from the old AER group -- it also serves Splitscreen Stereo: its TAA jitter and column trim)
    {"TaaPerEyeHistory", "Rendering", "TAA history per eye", Column::Technical, Kind::Toggle, &kTaaPerEyeHistory, 0, 1, 1,
     0, "", "no eye ghosting"},
    {"TaaMotionHistory", "Rendering", "TAA history in motion", Column::Technical, Kind::Choice, &kTaaMotionHistory, 0, 2, 1, 0, "", gTaaMotionNote, 0,
     10, kTaaMotionHistoryNames},
    {"TwoViewJitter", "Rendering", "TAA jitter (two views)", Column::Technical, Kind::Choice, &kTwoViewJitter, 0, 2, 1, 0, "", gTwoViewJitterNote, 0,
     10, kTwoViewJitterNames},
    // ROW TRIM + AO (SSBC) EYE'S FRUSTUM (settings.h; stereo.cpp, nvg.cpp, culltrace.cpp; 2026-12-18, user: "Trim it next"). The
    // sun tile fix moved here from the AER group (same key, label and default): it now serves two views too, whose frustum the
    // trim makes off-centre vertically (suntiles.cpp).
    {"TrimRows", "Rendering", "Trim unseen rows (two views)", Column::Technical, Kind::Toggle, &kTrimRows, 0, 1, 1, 0, "", gTrimRowsNote},
    // COLUMN TRIM (settings.h; stereo.cpp; 2026-12-20, user: "Trim the right eye's unused columns inside two-view ... build this")
    {"TrimColumns", "Rendering", "Trim unseen columns (two views)", Column::Technical, Kind::Choice, &kTrimColumns, 0, 2, 1, 0, "", gTrimColumnsNote, 0,
     10, kTrimColumnsNames},
    {"SunTileFix", "Rendering", "Sun tiles: eye's frustum", Column::Technical, Kind::Toggle, &kSunTileFix, 0, 1, 1, 0,
     "", "fixes light leak"},
    {"SsbcFix", "Rendering", "AO: eye's frustum", Column::Technical, Kind::Toggle, &kSsbcFix, 0, 1, 1, 0, "", gSsbcNote},
    // DLSS / DLAA (settings.h; dlss.cpp, hudeye.cpp; 2026-12-18, user: "have another task implementing DLSS, turned off by
    // default" / "also try implementing DLAA separate, to see which has a better effect"). Off by default; new keys.
    {"Dlss", "Rendering", "DLSS / DLAA", Column::Technical, Kind::Choice, &kDlss, 0, 4, 1, 0, "", gDlssNote, 0, 10, kDlssNames},
    {"DlssPreset", "Rendering", "DLSS model preset", Column::Technical, Kind::Choice, &kDlssPreset, 0, 4, 1, 0, "", "K: DLSS's usual; L / M sharper, costlier",
     0, 10, kDlssPresetNames},
    {"DlssJitterSign", "Rendering", "DLSS jitter sign", Column::Technical, Kind::Choice, &kDlssJitterSign, 0, 3, 1, 0, "",
     "a still image must not shake", 0, 10, kDlssJitterSignNames},
    // RESOLUTION FROM STEAMVR'S REQUEST (2026-12-23, settings.h): the resolution comes from SteamVR's slider; this row only shows
    // what the swap chain was sized at (a button with no action: its note). Render scale's row is hidden (EntryVisible): it is
    // the fallback only.
    {"SteamVrResolution", "Rendering", "Resolution per eye (SteamVR's slider)", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0, "",
     gResolutionNote},
    {"RenderScale", "Rendering", "Render scale (fallback)", Column::Technical, Kind::Float, &kRenderScale, 1.0f, 8.0f, 0.05f, 2, "x",
     "only if SteamVR's size isn't known at launch; restart"},
    {"IpdOffsetMm", "Rendering", "IPD offset", Column::Technical, Kind::Float, &kIpdOffsetMm, -15.0f, 15.0f, 0.5f, 1, "mm",
     "if eyes cross"},
    {"SubmitWithPose", "Rendering", "Submit with render pose", Column::Technical, Kind::Toggle, &kSubmitWithPose, 0, 1, 1, 0, "",
     "steadier image"},
    {"RenderPoseLagFrames", "Rendering", "Render pose lag (DX11)", Column::Technical, Kind::Int, &kRenderPoseLagFrames, 0, 3, 1, 0, "frames",
     "pose to frame"},
    // RENDER POSE LAG IN THE VULKAN HOST (settings.h; 2026-12-30): GRB_vulkan.exe's own value, the same file serving both hosts.
    {"RenderPoseLagFramesVk", "Rendering", "Render pose lag (Vulkan)", Column::Technical, Kind::Int, &kRenderPoseLagFramesVk, 0, 3, 1, 0,
     "frames", "Vulkan: eyes swapped -> change by 1"},
    // RESUBMIT HELD (settings.h; vr_runtime.cpp; 2026-12-19, frame synthesis M0): a new key, on = as always.
    {"ResubmitHeld", "Rendering", "Resubmit last image every headset frame", Column::Technical, Kind::Toggle, &kResubmitHeld, 0, 1, 1, 0, "",
     "off: only new images -- for Meta ASW / VD SSW tests"},
    // MAX FRAMES QUEUED AHEAD (settings.h kMaxFrameLatency, hooks.cpp): the note shows the value in force and the game's own.
    // (2026-12-15: a NEW key -- the saved "MaxFrameLatency=2" from the wrong premise no longer applies; default the game's own)
    {"MaxFramesQueuedAhead", "Rendering", "Max frames queued ahead", Column::Technical, Kind::Choice, &kMaxFrameLatency, 0, 3, 1, 0, "",
     gFrameLatencyNote, 0, 10, kMaxFrameLatencyNames},
    // TERRAIN READBACK HOLD (settings.h kTerrainReadbackHold, readback.cpp): the fix for terrain that only loads after a menu.
    {"TerrainReadbackHold", "Rendering", "Terrain tiles: keep unread requests", Column::Technical, Kind::Toggle, &kTerrainReadbackHold, 0, 1, 1, 0,
     "", gTerrainHoldNote},
    {"NearClip", "Rendering", "Near clip plane", Column::Technical, Kind::Float, &kNearClip, 0.0f, 0.3f, 0.005f, 3, "m",
     "0 = game's; hat, glasses (all profiles)"},
    // FRAME SYNTHESIS (settings.h; fs.cpp; 2026-12-19, user: "... if not then go ahead and create frame synthesis"). New keys, off by
    // default; Choice values append-only.
    {"FrameSynthesis", "Frame synthesis", "Frame synthesis", Column::Technical, Kind::Choice, &kFrameSynthesis, 0, 1, 1, 0, "", gFsNote, 0, 10,
     kFrameSynthesisNames},
    {"FsMaxAheadMs", "Frame synthesis", "Push a frame ahead at most", Column::Technical, Kind::Float, &kFsMaxAheadMs, 0.0f, 60.0f, 2.0f, 0, "ms",
     "longest a frame is pushed ahead"},
    {"FsRigDepthM", "Frame synthesis", "Own gun / body: moving pixels nearer than", Column::Technical, Kind::Float, &kFsRigDepthM, 0.3f, 2.5f, 0.1f,
     1, "m", "held, not warped"},
    {"FsHudMask", "Frame synthesis", "HUD mask", Column::Technical, Kind::Choice, &kFsHudMask, 0, 1, 1, 0, "", "the HUD held, not warped", 0, 10,
     kFsHudMaskNames},
    {"FsAerAlignEyes", "Frame synthesis", "AER: both eyes at one moment", Column::Technical, Kind::Toggle, &kFsAerAlignEyes, 0, 1, 1, 0, "",
     "the left eye is a frame older"},
    {"FsDebugView", "Frame synthesis", "Debug view", Column::Technical, Kind::Choice, &kFsDebugView, 0, 4, 1, 0, "", "masks, motion, ahead, freeze",
     0, 10, kFsDebugViewNames},
    // GAME EFFECTS (2026-12-23, DASHBOARD REORGANISED; user: "Game Effects needs to be above HUD. ... For Game Effects, we can remove
    // the first person+scenes, 1st person conversation camera and forget the learnt backdrop passes settings. We can hide the
    // conversations in 3rd person as that should be default. Rename the scenes: stay in your head when close to "Scenes: First
    // Person View Within" with an inline toggle and the distance number afterwards. Hide the "conversations: view from the scene
    // double" setting"). Removed rows (DepthRangeBlur, ConversationCamera, ConversationBackdrop, ForgetBackdrop): fixed at their
    // defaults, off (settings.h). ConversationThirdPerson, ConversationSceneDouble and SceneHeadView: hidden rows, saved under
    // their keys (EntryVisible); SceneHeadView is the inline toggle of the SceneHeadMeters row.
    {"AntiAliasing", "Game effects", "Anti-aliasing", Column::Technical, Kind::Toggle, &kAntiAliasing, 0, 1, 1, 0, "", "off: + jitter"},
    {"Smaa", "Game effects", "SMAA (use with AA off)", Column::Technical, Kind::Toggle, &kSmaa, 0, 1, 1, 0, "", "post-process, per eye"},
    {"VrSharpen", "Game effects", "VR sharpening", Column::Technical, Kind::Float, &kVrSharpen, 0.0f, 1.0f, 0.05f, 2, "", "0 off; after the game's AA"},
    {"VrSharpenLimit", "Game effects", "VR sharpening limit", Column::Technical, Kind::Float, &kVrSharpenLimit, 0.0f, 0.5f, 0.01f, 2, "", "lower = less shimmer; 0 none"},
    {"Reflections", "Game effects", "Screen-space reflections", Column::Technical, Kind::Toggle, &kReflections, 0, 1, 1, 0, "",
     "menu can't"},
    {"LensFlare", "Game effects", "Lens flare", Column::Technical, Kind::Toggle, &kLensFlare, 0, 1, 1, 0, "", "not in the menu"},
    {"Vignette", "Game effects", "Vignette", Column::Technical, Kind::Toggle, &kVignette, 0, 1, 1, 0, "", gVignetteNote},
    {"DepthOfField", "Game effects", "Depth of field", Column::Technical, Kind::Toggle, &kDepthOfField, 0, 1, 1, 0, "", gDofNote},
    {"ConversationThirdPerson", "Game effects", "Conversations in third person", Column::Technical, Kind::Toggle, &kConversationThirdPerson, 0, 1, 1, 0, "",
     "dialogue camera; a scene (below)"},
    {"CutsceneView", "Game effects", "Cutscenes", Column::Technical, Kind::Choice, &kCutsceneView, 0, 2, 1, 0, "", gCutsceneNote, 0, 10, kCutsceneViewNames},
    {"SceneHeadLook", "Game effects", "Scenes: headset look on top", Column::Technical, Kind::Toggle, &kSceneHeadLook, 0, 1, 1, 0, "",
     "off = the scene camera exactly"},
    // DRONE / REMOTE CAMERA (settings.h, 2026-12-23): the Pathfinder drone (LB+RB) and any other camera the game hands away from you.
    {"RemoteCameraView", "Game effects", "Drone / remote camera", Column::Technical, Kind::Choice, &kRemoteCameraView, 0, 2, 1, 0, "", gRemoteCameraNote, 0, 10,
     kRemoteCameraViewNames},
    // DRONE AIM AT THE VIEW CENTRE + CENTRE DOT (settings.h, 2026-12-23): one value for every profile.
    {"RemoteCentredFrusta", "Game effects", "Drone: game aim at the view centre", Column::Technical, Kind::Toggle, &kRemoteCentredFrusta, 0, 1, 1, 0, "",
     "centred eyes; ~20% less sharp then"},
    {"CentreDot", "Game effects", "Centre dot (third person / drone)", Column::Technical, Kind::Toggle, &kCentreDot, 0, 1, 1, 0, "",
     "where the aim goes; needs VR HUD"},
    // DRONE HEAD LOOK (settings.h, 2026-12-24; user: "head look moves view and ui in the drone view, but not the aim").
    {"DroneHeadLook", "Game effects", "Drone: head look", Column::Technical, Kind::Choice, &kDroneHeadLook, 0, 2, 1, 0, "", gDroneHeadLookNote, 0, 10,
     kDroneHeadLookNames},
    // CUTSCENE HEAD VIEW (settings.h): the eyes stay on your head while the scene camera is close to it. One row: the inline
    // toggle (kSceneHeadView), then the distance; the toggle's own row (hidden) only saves it.
    {"SceneHeadView", "Game effects", "Scenes: First Person View", Column::Technical, Kind::Toggle, &kSceneHeadView, 0, 1, 1, 0, "", gSceneHeadNote},
    {"SceneHeadMeters", "Game effects", "Scenes: First Person View Within", Column::Technical, Kind::Float, &kSceneHeadMeters, 0.5f, 30.0f, 0.5f, 1, "m",
     gSceneHeadNote, 0, 10, nullptr, &kSceneHeadView, false, 0.0f, true},
    {"SceneHeadAnim", "Game effects", "Scenes: head animation turns the view", Column::Technical, Kind::Toggle, &kSceneHeadAnim, 0, 1, 1, 0, "",
     "off = the head's position only"},
    // SCENE DOUBLE (settings.h, 2026-12-17): the eyes in the stand-in the game plays a conversation on. (Hidden, 2026-12-23.)
    {"ConversationSceneDouble", "Game effects", "Conversations: view from the scene double", Column::Technical, Kind::Toggle, &kConversationSceneDouble, 0, 1, 1,
     0, "", gSceneDoubleNote},
    {"GlobalIllumination", "Game effects", "Global illumination", Column::Technical, Kind::Toggle, &kGlobalIllumination, 0, 1, 1, 0, "",
     "not in the menu"},
    {"VolumetricFog", "Game effects", "Volumetric fog", Column::Technical, Kind::Toggle, &kVolumetricFog, 0, 1, 1, 0, "", "menu can't"},
    {"ScreenSpaceShadows", "Game effects", "Screen-space shadows", Column::Technical, Kind::Toggle, &kScreenSpaceShadows, 0, 1, 1, 0, "",
     "dark patches"},
    {"HudScale", "HUD", "HUD size (centred)", Column::Technical, Kind::Float, &kHudScale, 0.3f, 1.0f, 0.05f, 2, "", gHudNote},
    {"HudOffsetX", "HUD", "HUD offset right", Column::Technical, Kind::Float, &kHudOffsetX, -50.0f, 50.0f, 1.0f, 0, "%", "stereo, - = left"},
    {"HudOffsetY", "HUD", "HUD offset down", Column::Technical, Kind::Float, &kHudOffsetY, -50.0f, 50.0f, 1.0f, 0, "%", "stereo, - = up"},
    {"HudPerEye", "HUD", "HUD placed per eye", Column::Technical, Kind::Toggle, &kHudPerEye, 0, 1, 1, 0, "", gHudPerEyeNote},
    {"HudDistanceM", "HUD", "HUD distance", Column::Technical, Kind::Float, &kHudDistanceM, 0.5f, 10.0f, 0.1f, 1, "m", "how far it looks"},
    // (AER HUD DEPTH's row removed 2026-12-23, user: "Get rid of the AER HUD DEpth setting as it should be standard": settings.h
    // kHudAerDepth is hard-wired to the standard depth.)
    {"WriteUiList", "HUD", "Write UI list (bpvr_ui.txt)", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0, "", "every UI entry"},
    {"FindUiPlayers", "HUD", "Find UI players (memory scan)", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0, "", gUiScanNote},
    // VR HUD (settings.h, vrhud.cpp / hudsrc.cpp; 2026-12-16): the mod's own panels on the controllers -- the game's HUD is never
    // changed. The master's note = gVrHudNote (panels made, the overlay limit, why hidden); its rows only while it is on.
    // (2026-12-23, DASHBOARD REORGANISED; user: "The VR hud section needs to be under the hud section, rename it to InGame Hud
    // Screens": from the Weapons column to here, under "HUD"; keys unchanged, the master row's label "InGame Hud Screens".)
    {"VrHud", "InGame Hud Screens", "InGame Hud Screens", Column::Technical, Kind::Toggle, &kVrHud, 0, 1, 1, 0, "", gVrHudNote},
    {"VrHudPrompts", "InGame Hud Screens", "Prompts on the button's hand", Column::Technical, Kind::Toggle, &kVrHudPrompts, 0, 1, 1, 0, "",
     "X to loot above X's hand"},
    {"VrHudPromptUpCm", "InGame Hud Screens", "Prompt height", Column::Technical, Kind::Float, &kVrHudPromptUpCm, -10.0f, 30.0f, 0.5f, 1, "cm", "above the controller"},
    {"VrHudPromptBackCm", "InGame Hud Screens", "Prompt back", Column::Technical, Kind::Float, &kVrHudPromptBackCm, -20.0f, 20.0f, 0.5f, 1, "cm", "toward the wrist"},
    {"VrHudPromptTiltDeg", "InGame Hud Screens", "Prompt tilt toward you", Column::Technical, Kind::Float, &kVrHudPromptTiltDeg, -90.0f, 90.0f, 5.0f, 0, "deg", nullptr},
    {"VrHudPromptWidthCm", "InGame Hud Screens", "Prompt width", Column::Technical, Kind::Float, &kVrHudPromptWidthCm, 3.0f, 30.0f, 0.5f, 1, "cm", nullptr},
    // CONTROL LEGENDS (settings.h, 2026-12-16 third pass): the "VrHudPrompt" prefix keeps EntryVisible's rule (with Prompts on).
    {"VrHudPromptLegends", "InGame Hud Screens", "Control legends (turret / seat)", Column::Technical, Kind::Toggle, &kVrHudPromptLegends, 0, 1, 1, 0, "",
     "the game's control list; lowest priority"},
    {"VrHudAmmo", "InGame Hud Screens", "Ammo on the magazine", Column::Technical, Kind::Choice, &kVrHudAmmo, 0, 1, 1, 0, "", "needs Manual reload", 0, 1,
     kVrHudAmmoNames},
    {"VrHudAmmoUpCm", "InGame Hud Screens", "Count above the magazine top", Column::Technical, Kind::Float, &kVrHudAmmoUpCm, -5.0f, 15.0f, 0.5f, 1, "cm", nullptr},
    {"VrHudAmmoWidthCm", "InGame Hud Screens", "Count width", Column::Technical, Kind::Float, &kVrHudAmmoWidthCm, 1.5f, 15.0f, 0.5f, 1, "cm", nullptr},
    {"VrHudAmmoAttach", "InGame Hud Screens", "Count follows", Column::Technical, Kind::Choice, &kVrHudAmmoAttach, 0, 1, 1, 0, "",
     "Controller: no lag; World: on the magazine", 0, 1, kVrHudAttachNames},
    {"VrHudAmmoReserve", "InGame Hud Screens", "Show reserve", Column::Technical, Kind::Toggle, &kVrHudAmmoReserve, 0, 1, 1, 0, "", "rounds left to load"},
    {"VrHudCompass", "InGame Hud Screens", "Compass watch (off-hand wrist)", Column::Technical, Kind::Toggle, &kVrHudCompass, 0, 1, 1, 0, "",
     "points at a world marker"},
    // COMPASS TARGET (2026-12-16 second pass): "Waypoint (the game's route)" appended and the default, under a NEW key (the
    // first build's "VrHudCompassTarget=0" no longer applies). The "VrHudCompass" prefix keeps EntryVisible's rule.
    // (2026-12-16 evening: value 2 is "Priority" -- mgr+0x108 was the looked-at marker, not the route -- and the default under
    // a NEW key again, "VrHudCompassMode": the saved "VrHudCompassPointsAt=1" (Picked) no longer applies.)
    {"VrHudCompassMode", "InGame Hud Screens", "Compass target", Column::Technical, Kind::Choice, &kVrHudCompassTarget, 0, 2, 1, 0, "", gCompassNote, 0, 1,
     kCompassTargetNames},
    // (2026-12-17, THE SWIPE CYCLE) Next / Previous step round [Auto, marker 1..n] in every mode -- the watch's swipe's path; from
    // Auto they start at the marker it shows (review: the first Next used to re-pick Auto's own target).
    {"VrHudCompassNext", "InGame Hud Screens", "Next compass target", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0, "", "the marker after the one shown (= the swipe)"},
    {"VrHudCompassPrev", "InGame Hud Screens", "Previous compass target", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0, "", "the one before (= a hold on the watch)"},
    // COMPASS SWIPE (settings.h, 2026-12-17): the gun hand's quick grip on the watch; its tuning rows only with it on (EntryVisible:
    // the "VrHudCompassGrab" prefix). The quick-grip time is the wrist screen's "Page swap: quick grip within" (shared).
    {"VrHudCompassGrab", "InGame Hud Screens", "Compass swipe: quick grip on the watch", Column::Technical, Kind::Toggle, &kVrHudCompassGrab, 0, 1, 1, 0, "",
     "gun hand: tap next, 0.6 s hold back"},
    {"VrHudCompassGrabMarginCm", "InGame Hud Screens", "Compass swipe: box past the edges", Column::Technical, Kind::Float, &kVrHudCompassGrabMarginCm, 0.0f, 10.0f, 0.5f,
     1, "cm", nullptr},
    {"VrHudCompassGrabDepthCm", "InGame Hud Screens", "Compass swipe: box depth", Column::Technical, Kind::Float, &kVrHudCompassGrabDepthCm, 2.0f, 30.0f, 0.5f, 1, "cm",
     "through the watch"},
    // INTERACTION RADIUS (settings.h kVrHudCompassGrabRadiusCm, 2026-12-30; user: "The wrist screen and compass watch need an adjustable
    // interaction radius"): the reach all round the swipe box above (0 = the box alone, the old rule). A new key, added by hand to
    // default_settings.h; the "VrHudCompassGrab" prefix keeps EntryVisible's rule (with the swipe on).
    {"VrHudCompassGrabRadiusCm", "InGame Hud Screens", "Compass watch: interaction radius", Column::Technical, Kind::Float, &kVrHudCompassGrabRadiusCm, 0.0f,
     15.0f, 0.5f, 1, "cm", "reach round the box; 0 = the box alone"},
    {"VrHudCompassGrabPriority", "InGame Hud Screens", "Compass swipe: priority", Column::Technical, Kind::Int, &kVrHudCompassGrabPriority, 0, 10, 1, 0, "",
     "slots 3-6, NVG 7, page swap 8"},
    // MARKER CATEGORIES (settings.h kMarkerCatNames, 2026-12-16 evening; user: "there was 260+ markers ... We need a way to
    // limit it to categories"): what the compass and the wrist Markers page may use -- a grid of 4, lit = used (the array's
    // order, appended, never reordered). The "VrHudMarkers" prefix: shown with the compass or the Markers page on.
    {"VrHudMarkersGameCompass", "InGame Hud Screens", "Markers: only on the game's compass", Column::Technical, Kind::Toggle, &kVrHudMarkersGameCompass, 0, 1, 1, 0, "",
     "and in a category lit below"},
    {"VrHudMarkersObjective", "InGame Hud Screens", "Objective", Column::Technical, Kind::Toggle, &kVrHudMarkerCat[0], 0, 1, 1, 0, "", nullptr, 4},
    {"VrHudMarkersBeacon", "InGame Hud Screens", "Beacon", Column::Technical, Kind::Toggle, &kVrHudMarkerCat[1], 0, 1, 1, 0, "", nullptr, 4},
    {"VrHudMarkersPing", "InGame Hud Screens", "Ping", Column::Technical, Kind::Toggle, &kVrHudMarkerCat[2], 0, 1, 1, 0, "", nullptr, 4},
    {"VrHudMarkersMission", "InGame Hud Screens", "Missions", Column::Technical, Kind::Toggle, &kVrHudMarkerCat[3], 0, 1, 1, 0, "", nullptr, 4},
    {"VrHudMarkersPerson", "InGame Hud Screens", "People", Column::Technical, Kind::Toggle, &kVrHudMarkerCat[4], 0, 1, 1, 0, "", nullptr, 4},
    {"VrHudMarkersPlace", "InGame Hud Screens", "Places", Column::Technical, Kind::Toggle, &kVrHudMarkerCat[5], 0, 1, 1, 0, "", nullptr, 4},
    {"VrHudMarkersService", "InGame Hud Screens", "Services", Column::Technical, Kind::Toggle, &kVrHudMarkerCat[6], 0, 1, 1, 0, "", nullptr, 4},
    {"VrHudMarkersOther", "InGame Hud Screens", "Other", Column::Technical, Kind::Toggle, &kVrHudMarkerCat[7], 0, 1, 1, 0, "", nullptr, 4},
    {"VrHudWatchRightCm", "InGame Hud Screens", "Watch right", Column::Technical, Kind::Float, &kVrHudWatchCm[0], -20.0f, 20.0f, 0.5f, 1, "cm",
     "right hand's; mirrored on the left"},
    {"VrHudWatchUpCm", "InGame Hud Screens", "Watch up", Column::Technical, Kind::Float, &kVrHudWatchCm[1], -20.0f, 20.0f, 0.5f, 1, "cm", nullptr},
    {"VrHudWatchBackCm", "InGame Hud Screens", "Watch back", Column::Technical, Kind::Float, &kVrHudWatchCm[2], -20.0f, 40.0f, 0.5f, 1, "cm", "toward the elbow"},
    {"VrHudWatchYawDeg", "InGame Hud Screens", "Watch turn", Column::Technical, Kind::Float, &kVrHudWatchYawDeg, -180.0f, 180.0f, 5.0f, 0, "deg",
     "90 = the back of the hand"},
    {"VrHudWatchTiltDeg", "InGame Hud Screens", "Watch tilt", Column::Technical, Kind::Float, &kVrHudWatchTiltDeg, -90.0f, 90.0f, 5.0f, 0, "deg", nullptr},
    {"VrHudWatchRollDeg", "InGame Hud Screens", "Watch dial roll", Column::Technical, Kind::Float, &kVrHudWatchRollDeg, -180.0f, 180.0f, 5.0f, 0, "deg",
     "180 = upright, wrist turned to read"},
    {"VrHudWatchWidthCm", "InGame Hud Screens", "Watch width", Column::Technical, Kind::Float, &kVrHudWatchWidthCm, 2.0f, 20.0f, 0.5f, 1, "cm", nullptr},
    {"VrHudWatchLook", "InGame Hud Screens", "Show only when looked at", Column::Technical, Kind::Toggle, &kVrHudWatchLook, 0, 1, 1, 0, "",
     "face within 40 deg of your eyes"},
    // WRIST SCREEN (settings.h, 2026-12-16): its rows only while it is on ("VrHudWrist" prefix, EntryVisible); the grab's tuning
    // rows only with "Page swap" on. The page choice's values are appended, never reordered.
    {"VrHudWrist", "InGame Hud Screens", "ATAK (off-hand wrist, or the chest)", Column::Technical, Kind::Toggle, &kVrHudWrist, 0, 1, 1, 0, "", gVrHudWristNote},
    // CHEST ATAK (settings.h kVrHudWristPlace, 2026-12-30; user: "add an option to place that screen and the phone onto our chest as a
    // flip down atak"): where the screen and its phone are worn (values appended, never reordered); the chest rows only in chest mode
    // (EntryVisible: the "VrHudChest" prefix; "look down past" with "deploy by looking down" on). New keys, added by hand to
    // default_settings.h. The note: the flip's state now (game.cpp CHEST ATAK).
    {"VrHudWristPlace", "InGame Hud Screens", "Screen + phone worn on", Column::Technical, Kind::Choice, &kVrHudWristPlace, 0, kVrHudPlaces - 1, 1, 0, "",
     gVrHudChestNote, 0, 1, kVrHudWristPlaceNames},
    {"VrHudChestRightCm", "InGame Hud Screens", "Chest ATAK: hinge right", Column::Technical, Kind::Float, &kVrHudChestCm[0], -30.0f, 30.0f, 0.5f, 1, "cm",
     "from the chest bone"},
    {"VrHudChestDownCm", "InGame Hud Screens", "Chest ATAK: hinge down", Column::Technical, Kind::Float, &kVrHudChestCm[1], -30.0f, 40.0f, 0.5f, 1, "cm",
     "below the chest bone"},
    {"VrHudChestForwardCm", "InGame Hud Screens", "Chest ATAK: hinge forward", Column::Technical, Kind::Float, &kVrHudChestCm[2], -10.0f, 50.0f, 0.5f, 1, "cm",
     "out of the chest"},
    {"VrHudChestStowDeg", "InGame Hud Screens", "Chest ATAK: stowed angle", Column::Technical, Kind::Float, &kVrHudChestStowDeg, -30.0f, 210.0f, 5.0f, 0, "deg",
     "0 folded up, face in; 180 hanging, face out"},
    {"VrHudChestDeployDeg", "InGame Hud Screens", "Chest ATAK: deployed angle", Column::Technical, Kind::Float, &kVrHudChestDeployDeg, -30.0f, 210.0f, 5.0f, 0,
     "deg", "from upright; 90 = lying face up"},
    // HINGE BY HAND (settings.h kVrHudChestHinge, 2026-12-30; user: "allow us to physically hinge the phone down and up"): a new key,
    // added by hand to default_settings.h (on); the "VrHudChest" prefix shows it in chest mode. The angle and who moved it are the "Screen
    // + phone worn on" row's note (game.cpp ChestHingeNote). With it on the look's default is off and the grip toggle doesn't apply --
    // both rows' notes say so.
    {"VrHudChestHinge", "InGame Hud Screens", "Chest ATAK: hinge by hand", Column::Technical, Kind::Toggle, &kVrHudChestHinge, 0, 1, 1, 0, "",
     "grip it, either hand, and swing it down / up"},
    {"VrHudChestLook", "InGame Hud Screens", "Chest ATAK: deploy by looking down", Column::Technical, Kind::Toggle, &kVrHudChestLook, 0, 1, 1, 0, "",
     "folds only what it opened; not in a manual reload"},
    {"VrHudChestPitchDeg", "InGame Hud Screens", "Chest ATAK: look down past", Column::Technical, Kind::Float, &kVrHudChestPitchDeg, 5.0f, 85.0f, 5.0f, 0, "deg",
     "below the horizon, the screen in view"},
    {"VrHudChestPopup", "InGame Hud Screens", "Chest ATAK: flip down for pop-ups", Column::Technical, Kind::Toggle, &kVrHudChestPopup, 0, 1, 1, 0, "",
     "RB menu / loot popup: down while up, then back"},
    {"VrHudChestGrip", "InGame Hud Screens", "Chest ATAK: grip on the mount toggles it", Column::Technical, Kind::Toggle, &kVrHudChestGrip, 0, 1, 1, 0, "",
     "only with hinge by hand off: hold open / stow"},
    {"VrHudWristPage", "InGame Hud Screens", "ATAK page", Column::Technical, Kind::Choice, &kVrHudWristPage, 0, kVrHudWristPages - 1, 1, 0, "",
     "or a quick grip on it (gun hand)", 0, 1, kVrHudWristPageNames},
    {"VrHudWristNext", "InGame Hud Screens", "ATAK: next page", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0, "", "skips pages turned off"},
    {"VrHudWristPrev", "InGame Hud Screens", "ATAK: previous page", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0, "", nullptr},
    {"VrHudWristPageWeapon", "InGame Hud Screens", "Page: Weapon", Column::Technical, Kind::Toggle, &kVrHudWristPageOn[0], 0, 1, 1, 0, "",
     "rounds, sight, fire mode, vision"},
    {"VrHudWristPageStatus", "InGame Hud Screens", "Page: Status", Column::Technical, Kind::Toggle, &kVrHudWristPageOn[1], 0, 1, 1, 0, "",
     "stance, vehicle, facing, grid"},
    {"VrHudWristPageMarkers", "InGame Hud Screens", "Page: Markers", Column::Technical, Kind::Toggle, &kVrHudWristPageOn[2], 0, 1, 1, 0, "",
     "the nearest markers; runs the compass scan"},
    {"VrHudWristPageSlots", "InGame Hud Screens", "Page: Slots", Column::Technical, Kind::Toggle, &kVrHudWristPageOn[3], 0, 1, 1, 0, "",
     "the grip slots' actions"},
    {"VrHudWristRightCm", "InGame Hud Screens", "ATAK right", Column::Technical, Kind::Float, &kVrHudWristCm[0], -20.0f, 20.0f, 0.5f, 1, "cm",
     "right hand's; mirrored on the left"},
    {"VrHudWristUpCm", "InGame Hud Screens", "ATAK up", Column::Technical, Kind::Float, &kVrHudWristCm[1], -20.0f, 20.0f, 0.5f, 1, "cm", nullptr},
    {"VrHudWristBackCm", "InGame Hud Screens", "ATAK back", Column::Technical, Kind::Float, &kVrHudWristCm[2], -20.0f, 40.0f, 0.5f, 1, "cm", "toward the elbow"},
    {"VrHudWristYawDeg", "InGame Hud Screens", "ATAK turn", Column::Technical, Kind::Float, &kVrHudWristYawDeg, -180.0f, 180.0f, 5.0f, 0, "deg",
     "-90 = the palm side"},
    {"VrHudWristTiltDeg", "InGame Hud Screens", "ATAK tilt", Column::Technical, Kind::Float, &kVrHudWristTiltDeg, -90.0f, 90.0f, 5.0f, 0, "deg", nullptr},
    {"VrHudWristRollDeg", "InGame Hud Screens", "ATAK roll", Column::Technical, Kind::Float, &kVrHudWristRollDeg, -180.0f, 180.0f, 5.0f, 0, "deg",
     "90 = text up toward the fingers"},
    {"VrHudWristWidthCm", "InGame Hud Screens", "ATAK width", Column::Technical, Kind::Float, &kVrHudWristWidthCm, 3.0f, 25.0f, 0.5f, 1, "cm", nullptr},
    {"VrHudWristLook", "InGame Hud Screens", "ATAK only when looked at", Column::Technical, Kind::Toggle, &kVrHudWristLook, 0, 1, 1, 0, "",
     "face within 40 deg of your eyes"},
    {"VrHudWristGrab", "InGame Hud Screens", "Page swap: quick grip on the screen", Column::Technical, Kind::Toggle, &kVrHudWristGrab, 0, 1, 1, 0, "",
     "gun hand, only while it shows"},
    {"VrHudWristGrabTapSec", "InGame Hud Screens", "Page swap: quick grip within", Column::Technical, Kind::Float, &kVrHudWristGrabTapSec, 0.10f, 0.50f, 0.05f, 2,
     "s", "= the next page / marker"},
    {"VrHudWristGrabHold", "InGame Hud Screens", "Page swap: a 0.6 s hold does", Column::Technical, Kind::Choice, &kVrHudWristGrabHold, 0, 1, 1, 0, "",
     "on letting go", 0, 1, kVrHudWristGrabHoldNames},
    {"VrHudWristGrabMarginCm", "InGame Hud Screens", "Page swap: box past the edges", Column::Technical, Kind::Float, &kVrHudWristGrabMarginCm, 0.0f, 10.0f, 0.5f, 1,
     "cm", nullptr},
    {"VrHudWristGrabDepthCm", "InGame Hud Screens", "Page swap: box depth", Column::Technical, Kind::Float, &kVrHudWristGrabDepthCm, 2.0f, 30.0f, 0.5f, 1, "cm",
     "through the screen"},
    // INTERACTION RADIUS (settings.h kVrHudWristGrabRadiusCm, 2026-12-30): the reach all round the page-swap box (and the chest mount's
    // box); 0 = the box alone, the old rule. A new key, added by hand to default_settings.h; the "VrHudWristGrab" prefix keeps
    // EntryVisible's rule (with the page swap on).
    {"VrHudWristGrabRadiusCm", "InGame Hud Screens", "ATAK: interaction radius", Column::Technical, Kind::Float, &kVrHudWristGrabRadiusCm, 0.0f, 15.0f,
     0.5f, 1, "cm", "reach round the box; 0 = the box alone"},
    {"VrHudWristGrabPriority", "InGame Hud Screens", "Page swap: priority", Column::Technical, Kind::Int, &kVrHudWristGrabPriority, 0, 10, 1, 0, "",
     "slots 3-6, NVG 7; higher wins"},
    {"VrHudMirrorLeft", "InGame Hud Screens", "Mirror offsets on the left hand", Column::Technical, Kind::Toggle, &kVrHudMirrorLeft, 0, 1, 1, 0, "",
     "right, turn and roll negated"},
    // GAME HUD SCREENS + PHONE SCREEN (settings.h; hudcap.cpp, vrhud.cpp, phonewatch.cpp; 2026-12-23, user: "solve for that camera as
    // the screen holder, ... and replace the current screens (except markers) with the ingame hud screens, including the rb wheel
    // screens for useables and teammate orders"). New keys, on by default (default_settings.h); the page choice's values append-only.
    {"VrHudGameHud", "InGame Hud Screens", "Screens: the game's own HUD", Column::Technical, Kind::Toggle, &kVrHudGameHud, 0, 1, 1, 0, "", gGameHudNote},
    {"VrHudGameHudPage", "InGame Hud Screens", "Game HUD page", Column::Technical, Kind::Choice, &kVrHudGameHudPage, 0, kGameHudPages - 1, 1, 0, "",
     "or a quick grip on it (gun hand)", 0, 1, kGameHudPageNames},
    // (2026-12-23, PER-ELEMENT REPLAY: each page = the game's HUD elements that sit there -- hudcap.h Page)
    {"VrHudGameHudPageWeapon", "InGame Hud Screens", "Weapon + items", Column::Technical, Kind::Toggle, &kVrHudGameHudPageOn[0], 0, 1, 1, 0, "",
     "ammo line, d-pad items", 2},
    {"VrHudGameHudPageStatus", "InGame Hud Screens", "Status", Column::Technical, Kind::Toggle, &kVrHudGameHudPageOn[1], 0, 1, 1, 0, "",
     "health, stamina, stance", 2},
    {"VrHudGameHudPageTopLeft", "InGame Hud Screens", "Objectives (top left)", Column::Technical, Kind::Toggle, &kVrHudGameHudPageOn[2], 0, 1, 1, 0, "", nullptr,
     2},
    {"VrHudGameHudPageCompass", "InGame Hud Screens", "Compass", Column::Technical, Kind::Toggle, &kVrHudGameHudPageOn[3], 0, 1, 1, 0, "", nullptr, 2},
    {"VrHudGameHudPageTopRight", "InGame Hud Screens", "Top right", Column::Technical, Kind::Toggle, &kVrHudGameHudPageOn[4], 0, 1, 1, 0, "", nullptr, 2},
    {"VrHudGameHudPagePrompts", "InGame Hud Screens", "Prompts", Column::Technical, Kind::Toggle, &kVrHudGameHudPageOn[5], 0, 1, 1, 0, "", nullptr, 2},
    {"VrHudGameHudPageWhole", "InGame Hud Screens", "Whole HUD", Column::Technical, Kind::Toggle, &kVrHudGameHudPageOn[6], 0, 1, 1, 0, "", nullptr, 2},
    {"VrHudGameHudPageMarkers", "InGame Hud Screens", "Markers (mod)", Column::Technical, Kind::Toggle, &kVrHudGameHudPageOn[7], 0, 1, 1, 0, "", nullptr, 2},
    // (2026-12-23, RB MENU PAGE; user: "The selection wheel did not appear as a selectable panel in the settings": page 8, a new key
    // added by hand to default_settings.h)
    {"VrHudGameHudPageRbMenu", "InGame Hud Screens", "RB menu", Column::Technical, Kind::Toggle, &kVrHudGameHudPageOn[8], 0, 1, 1, 0, "", nullptr, 2},
    {"VrHudGameHudHide", "InGame Hud Screens", "Hide those parts in the view", Column::Technical, Kind::Toggle, &kVrHudGameHudHide, 0, 1, 1, 0, "",
     "the pages turned on; markers stay"},
    {"VrHudGameHudFirstDraw", "InGame Hud Screens", "Hide them from their first frame", Column::Technical, Kind::Toggle, &kVrHudGameHudFirstDraw, 0, 1,
     1, 0, "", "no pop into the view when they change"},
    // (2026-12-23, LOOT POPUP RELABELLED; user: "I do like [the loot popup] appearing as the current page until it's done so we should
    // keep that, and the rb wheel can do the same": a pop-up toggle each; "VrHudGameHudLoot" a new key, added by hand to
    // default_settings.h. The RB menu's row keeps its key, renamed.)
    {"VrHudGameHudWheel", "InGame Hud Screens", "RB menu pops up on the screen", Column::Technical, Kind::Toggle, &kVrHudGameHudWheel, 0, 1, 1, 0, "",
     "once learnt from RB presses; right stick to the game"},
    {"VrHudGameHudLoot", "InGame Hud Screens", "Loot popup pops up on the screen", Column::Technical, Kind::Toggle, &kVrHudGameHudLoot, 0, 1, 1, 0, "",
     "item pickups, over the current page"},
    // (2026-12-23, PER-ELEMENT REPLAY; new key, added by hand to default_settings.h)
    {"VrHudGameHudMsaa", "InGame Hud Screens", "Game HUD screen: 4x anti-aliasing", Column::Technical, Kind::Toggle, &kVrHudGameHudMsaa, 0, 1, 1, 0, "",
     "smooth edges on the screen"},
    {"VrHudGameHudWidthCm", "InGame Hud Screens", "Game HUD screen width", Column::Technical, Kind::Float, &kVrHudGameHudWidthCm, 4.0f, 30.0f, 0.5f, 1, "cm",
     "16:9, at the ATAK's place"},
    {"PhoneScreen", "InGame Hud Screens", "Phone holds the screen", Column::Technical, Kind::Toggle, &kPhoneScreen, 0, 1, 1, 0, "", gPhoneScreenNote},
    {"PhoneScreenAlways", "InGame Hud Screens", "Phone: always shown (calibrate)", Column::Technical, Kind::Toggle, &kPhoneScreenAlways, 0, 1, 1, 0, "",
     "in game, looked at or not"},
    // (2026-12-23, PHONE VISIBILITY; user: "I tried walking through every prop but none appeared": a new key, added by hand to
    // default_settings.h; values appended)
    {"PhoneScreenShowMethod", "InGame Hud Screens", "Phone: show method", Column::Technical, Kind::Choice, &kPhoneScreenShow, 0, kPhoneShowMethods - 1, 1, 0,
     "", "how the phone is made visible", 0, 1, kPhoneScreenShowNames},
    // (2026-12-23, PHONE + SCREEN ALWAYS ON; user: "Leave the phone visible, and the screen, after we verify the phone is showing": a new
    // key, added by hand to default_settings.h)
    {"PhoneScreenAlwaysOn", "InGame Hud Screens", "Phone + screen always on", Column::Technical, Kind::Toggle, &kPhoneScreenAlwaysOn, 0, 1, 1, 0, "",
     "on foot in first person, not only when looked at"},
    // (2026-12-23, PHONE RIDES THE FOREARM; user: "The only axis it should follow is what I would guess is the roll": a new key, added
    // by hand to default_settings.h)
    {"PhoneForearmTwist", "InGame Hud Screens", "Phone follows the forearm (twist only)", Column::Technical, Kind::Toggle, &kPhoneForearmTwist, 0, 1, 1, 0,
     "", gPhoneForearmNote},
    {"PhoneScreenRightCm", "InGame Hud Screens", "Phone right of the screen", Column::Technical, Kind::Float, &kPhoneScreenCm[0], -20.0f, 20.0f, 0.5f, 1, "cm",
     "the screen's own frame"},
    {"PhoneScreenIntoCm", "InGame Hud Screens", "Phone behind the screen", Column::Technical, Kind::Float, &kPhoneScreenCm[1], -20.0f, 20.0f, 0.5f, 1, "cm",
     "+ = away from you"},
    {"PhoneScreenUpCm", "InGame Hud Screens", "Phone up", Column::Technical, Kind::Float, &kPhoneScreenCm[2], -20.0f, 20.0f, 0.5f, 1, "cm", nullptr},
    {"PhoneScreenYawDeg", "InGame Hud Screens", "Phone turn", Column::Technical, Kind::Float, &kPhoneScreenYawDeg, -180.0f, 180.0f, 5.0f, 0, "deg",
     "about the screen's up"},
    {"PhoneScreenTiltDeg", "InGame Hud Screens", "Phone tilt", Column::Technical, Kind::Float, &kPhoneScreenTiltDeg, -180.0f, 180.0f, 5.0f, 0, "deg",
     "about its right"},
    {"PhoneScreenRollDeg", "InGame Hud Screens", "Phone roll", Column::Technical, Kind::Float, &kPhoneScreenRollDeg, -180.0f, 180.0f, 5.0f, 0, "deg",
     "about its normal"},
    {"NvgLensCut", "Night vision", "Lens holes in the goggles", Column::Technical, Kind::Toggle, &kNvgLensCut, 0, 1, 1, 0, "", gNvgCutNote},
    {"NvgLensView", "Night vision", "Night vision only through the lenses", Column::Technical, Kind::Toggle, &kNvgLensView, 0, 1, 1, 0, "",
     gNvgLensViewNote}, // (2026-12-30: the note a buffer -- the Vulkan host's split count, vknvg.cpp; GRB.exe keeps the text)
    // NVG: HIDE THE GOGGLES WHILE NIGHT VISION IS ON (settings.h kNvgHideGogglesVk, 2026-12-30; the research's interim 1e, default off):
    // a new key, shown in the Vulkan host only (EntryVisible). The full wording, "NVG: hide the goggles while night vision is on (Vulkan,
    // until the lens cut is ported)", is too long for the label column (labels end in "..."): its last part is the note. (2026-12-31, the
    // review: NV through the lenses needs it in the Vulkan host -- vknvg.cpp's gate --, which the note says while it is off.)
    {"NvgHideGogglesVk", "Night vision", "NVG: hide the goggles while night vision is on", Column::Technical, Kind::Toggle, &kNvgHideGogglesVk, 0, 1, 1,
     0, "", gNvgHideGogglesNote},
    {"ThermalFill", "Night vision", "Lens Only Thermal(Faked)", Column::Technical, Kind::Toggle, &kThermalFill, 0, 1, 1, 0, "",
     "normal scene; thermal palette in the lenses"},
    {"ThermalMode", "Night vision", "Thermal look", Column::Technical, Kind::Choice, &kThermalMode, 0, 2, 1, 0, "", "real thermal only (not the faked one)", 0, 1,
     kThermalModeNames},
    // THERMAL: COOL YOUR OWN BODY (settings.h kThermalOwnCool, thermalown.cpp; 2026-12-24, user: "Thermal: the player's own heat glow
    // ... go ahead"). New keys; the rows under the first only while it is on (EntryVisible); choice names append-only.
    {"ThermalOwnCool", "Night vision", "Thermal: cool your own body", Column::Technical, Kind::Toggle, &kThermalOwnCool, 0, 1, 1, 0, "",
     gThermalOwnNote},
    {"ThermalOwnDist", "Night vision", "Thermal cool: within", Column::Technical, Kind::Float, &kThermalOwnDist, 0.2f, 3.0f, 0.05f, 2, "m",
     "from the eye; 0.25 m soft edge beyond"},
    {"ThermalOwnKeep", "Night vision", "Thermal cool: keep", Column::Technical, Kind::Float, &kThermalOwnKeepPct, 0.0f, 100.0f, 5.0f, 0, "%",
     "of the heat; 0 = cold, 100 = the game's"},
    {"ThermalOwnScope", "Night vision", "Thermal cool: which", Column::Technical, Kind::Choice, &kThermalOwnScope, 0, 1, 1, 0, "",
     "characters: character shaders", 0, 1, kThermalOwnScopeNames},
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
    // GPU TIME PER VIEW (settings.h; prof.cpp; 2026-12-19, same request): new key, default on.
    {"LogGpuTime", "Diagnostics", "Log GPU time per view", Column::Technical, Kind::Toggle, &kLogGpuTime, 0, 1, 1, 0, "", gGpuTimeNote},
    {"CullTrace", "Diagnostics", "Trace the culling inputs", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0, "", gCullTraceNote},
    // REFRESH TERRAIN TILES (settings.h, readback.cpp): the game's own light terrain refresh, once per press.
    // (TERRAIN TILE COUNTERS IN VULKAN, 2026-12-30: KEPT HIDDEN in the Vulkan host -- Direct3D11OnlyRow below -- on purpose. Its code path
    // is Vulkan-ready (readback::OnPresent runs from hooks.cpp VulkanFrameBegin; the byte is vk+62DBFC0 in GRB_vulkan.exe's .edata, the
    // log names the exe), but a press writes that byte into GRB_vulkan.exe's image, and the hard rule -- never write into the game's
    // image -- needs the user's explicit OK first, even though the game sets and clears the byte itself and GRB.exe's .arch write is the
    // same. Showing it = taking "RefreshTerrainTiles" out of kKeys, after that OK.)
    {"RefreshTerrainTiles", "Diagnostics", "Refresh terrain tiles", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0, "", gTerrainRefreshNote},
    {"TraceButton", "Diagnostics", "Trace a button", Column::Technical, Kind::Choice, &kTraceButton, 0, 2, 1, 0, "", "holds it 0.5 s; finds what it changes", 0, 10, kTraceButtonNames},
    {"WatchWeaponSelect", "Diagnostics", "Watch weapon selection writes", Column::Technical, Kind::Toggle, &kWatchWeaponSelect, 0, 1, 1, 0, "",
     "keys 1-3 / Y; d-pad right, LT aiming"},
    {"LogMovementTrace", "Diagnostics", "Log movement starts / stops (per frame)", Column::Technical, Kind::Toggle, &kLogMovementTrace, 0, 1, 1, 0, "",
     "on foot; dead zone sweep: hold each step 1 s"},
    // REAL CROUCH (settings.h kLogRealCrouch; 2026-12-15 batch 2): logging only, off by default.
    {"LogRealCrouch", "Diagnostics", "Log real crouch (per frame)", Column::Technical, Kind::Toggle, &kLogRealCrouch, 0, 1, 1, 0, "",
     "2 s after each tap / stance change"},
    // WATCH FLAG FLIPS + FIRE TRACE (settings.h kWatchToggles; 2026-12-15 review game-1 F9): logging only, off by default.
    {"WatchToggles", "Diagnostics", "Watch flag flips + fire trace (log)", Column::Technical, Kind::Toggle, &kWatchToggles, 0, 1, 1, 0, "",
     "ADS / reload / magnifier; firing stacks"},
    // INVESTIGATION TRACES (settings.h kInvestigationTraces; 2026-12-15 review game-3 S4-4): logging only, off by default.
    {"LogInvestigationTraces", "Diagnostics", "Log body / ADS / shot / gun traces", Column::Technical, Kind::Toggle, &kInvestigationTraces, 0, 1, 1, 0, "",
     "investigations; ms spikes at ADS / shots"},
    // THERMAL SHADERS (nvg.cpp, toward no thermal glow on the player's own body): the pixel shaders with a thermal branch, saved.
    // (2026-12-15, review NVG-1: a new key, off by default -- the old "SaveThermalShaders=1" no longer turns it on.)
    {"SaveThermalShaderFiles", "Diagnostics", "Save thermal shaders (bpvr_thermal)", Column::Technical, Kind::Toggle, &kSaveThermalShaders, 0, 1, 1, 0, "",
     gThermalSaveNote},
    // HUD DRAW DUMPS (settings.h, hudeye.cpp; 2026-12-15, review HE-1): bpvr_hud_draws.txt, written by a worker thread.
    {"HudDrawDumps", "Diagnostics", "Write HUD draw dumps (bpvr_hud_draws.txt)", Column::Technical, Kind::Toggle, &kHudDrawDumps, 0, 1, 1, 0, "",
     "A press, LT hold, conversations"},
    // WRITE INPUT BINDINGS (settings.h; 2026-12-15 batch 2, SLOT GAME ACTIONS): the game's action ids and their bindings.
    {"WriteInputBindings", "Diagnostics", "Write input bindings (bpvr_input_bindings.txt)", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0, "",
     gInputBindingsNote},
    // MESH HIDE TEST (settings.h kMeshHideTest; 2026-12-15 batch 2, the eyes with the head hidden): diagnostic, off by default;
    // a Choice in the Technical column, so one value for every profile (not PerProfile).
    {"MeshHideTest", "Diagnostics", "Hidden head: extra flag test", Column::Technical, Kind::Choice, &kMeshHideTest, 0, 3, 1, 0, "",
     "hidden head pieces only; logged", 0, 10, kMeshHideTestNames},
    // HEADGEAR TRACE (settings.h kHeadgearTrace; 2026-12-15 batch 2): logging only, off by default.
    {"HeadgearTrace", "Diagnostics", "Headgear trace (log)", Column::Technical, Kind::Toggle, &kHeadgearTrace, 0, 1, 1, 0, "",
     "finds the game's headgear apply"},
    // SCENE BODY CENSUS (settings.h kSceneBodyCensus; 2026-12-16, the second body in conversations): logging only, off by default.
    {"SceneBodyCensus", "Diagnostics", "Scene body census (log)", Column::Technical, Kind::Toggle, &kSceneBodyCensus, 0, 1, 1, 0, "",
     "bodies near you in talks / cutscenes; ~3 s scans"},
    // PHONE WATCH + HAND ITEM BROWSER (settings.h; phonewatch.cpp; 2026-12-19, user: "Build the phone watch, ideally I'd like to be able
    // to move through the array of hidden meshes and identify them one by one"). Off by default; "PhoneWatch" is a new key; the
    // HandItem* rows are live selectors (not saved); Choice values append-only.
    {"PhoneWatch", "Diagnostics", "Phone watch (log)", Column::Technical, Kind::Toggle, &kPhoneWatch, 0, 1, 1, 0, "", gPhoneWatchNote},
    {"PhoneWatchArm", "Diagnostics", "Phone watch: arm now", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0, "",
     "then X / the item; INVESTIGATE arms it too"},
    {"PhoneT1", "Diagnostics", "Phone test T1: show (3 s)", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0, "", gPhoneTestNote},
    {"PhoneT2", "Diagnostics", "Phone test T2: onto the forearm (3 s)", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0, "",
     "its bone driven at point 6"},
    {"PhoneT3", "Diagnostics", "Phone test T3: link offset +10 cm (3 s)", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0, "",
     "does the link's local hold?"},
    {"PhoneT4", "Diagnostics", "Phone test T4: spare prop bone (3 s)", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0, "",
     "re-points its link; the spare driven"},
    {"HandItem", "Diagnostics", "Hand item", Column::Technical, Kind::Int, &kHandItem, 0, 255, 1, 0, "", gHandItemNote},
    {"HandItemShow", "Diagnostics", "Hand item: show method", Column::Technical, Kind::Choice, &kHandItemShow, 0, kHandItemShowMethods - 1, 1, 0, "",
     "the selected item only; put back on a change", 0, 10, kHandItemShowNames},
    // PHONE WATCH V2 (2026-12-23; settings.h gPhoneWatch2Note; user: "Where are we on finding the phone mesh?"): a button, no setting.
    {"PhoneWatchV2", "Diagnostics", "Phone watch v2: diff the phone during intel", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0, "",
     gPhoneWatch2Note},
    {"HandItemFront", "Diagnostics", "Hand item: bring it in front of me", Column::Technical, Kind::Toggle, &kHandItemFront, 0, 1, 1, 0, "",
     "its bone 35 cm before the head (point 6)"},
    {"WriteHandItems", "Diagnostics", "Write hand item list (bpvr_hand_items.txt)", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0, "",
     "every item, its state, the methods tried"},
    // VR HUD DIAGNOSTICS (settings.h; vrhud.cpp / hudsrc.cpp, 2026-12-16): off by default / buttons.
    {"VrHudTest", "Diagnostics", "VR HUD test content", Column::Technical, Kind::Toggle, &kVrHudTest, 0, 1, 1, 0, "",
     "every panel + axes, no game data; VR HUD on"},
    {"WriteVrHudReport", "Diagnostics", "Write VR HUD report (log)", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0, "",
     "button origins, roles, overlays"},
    {"PromptWatch", "Diagnostics", "Prompt watch (log)", Column::Technical, Kind::Toggle, &kPromptWatch, 0, 1, 1, 0, "",
     "the game's asked ids; shown / hidden"},
    {"AmmoWatch", "Diagnostics", "Ammo watch (log)", Column::Technical, Kind::Toggle, &kAmmoWatch, 0, 1, 1, 0, "",
     "counts, capacity, the magazine's place"},
    {"WriteMarkerList", "Diagnostics", "Write marker list (bpvr_markers.txt)", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0, "",
     "the compass's markers, numbered"},
    // WRITE PROMPT SOURCES (settings.h, hudsrc.cpp; 2026-12-16 third pass): the prompts' game data, numbered.
    {"WritePromptSources", "Diagnostics", "Write prompt sources (bpvr_prompt_sources.txt)", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0, "",
     gPromptSourcesNote},
    {"WriteHudOptions", "Diagnostics", "Write HUD option rows (bpvr_hud_options.txt)", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0,
     "", "then one game HUD option off, again"},
    // HUD OPTION WATCH (settings.h kHudOptionWatch; 2026-12-16 evening, naming the game's HUD rows): logging only, off by default.
    {"HudOptionWatch", "Diagnostics", "HUD option watch (log)", Column::Technical, Kind::Toggle, &kHudOptionWatch, 0, 1, 1, 0, "",
     "switch Interface elements one at a time"},
    // WRIST SCREEN DISCOVERY (settings.h, hudsrc.cpp; 2026-12-16): the dumps that name the items / objectives / health data.
    {"WriteHudStore", "Diagnostics", "Write HUD store (bpvr_hud_store.txt)", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0, "",
     "full health, hurt, bandaged: one each"},
    {"WriteInventory", "Diagnostics", "Write inventory (bpvr_inventory.txt)", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0, "",
     "then use / cycle an item, again"},
    // PHOENIX HUD CENSUS (settings.h, phoenixcensus.cpp; 2026-12-23): logging only -- 3 frames of the HUD's draws + its Phoenix cores.
    {"PhoenixCensus", "Diagnostics", "Phoenix HUD census", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0, "", gPhoenixCensusNote},
    // (2026-12-23, DELAYED CENSUS: the census button needs the dashboard, which takes the input from the game -- the RB menu had closed
    // before the census looked. This one starts 5 s after the press: close the dashboard, hold RB with the wheel open until it's done.)
    {"PhoenixCensusDelayed", "Diagnostics", "Phoenix HUD census in 5 s", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0, "",
     "close the dashboard, hold RB (wheel open) till done"},
    // VULKAN FRAME CENSUS (vkcore.h, 2026-12-30): two frames of the game's Vulkan recording -> bpvr_vkcensus_N.txt. The Vulkan host only.
    {"VkCensus", "Diagnostics", "Vulkan frame census", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0, "", gVkCensusNote},
    {"VkCensusDelayed", "Diagnostics", "Vulkan frame census in 5 s", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0, "",
     "close the dashboard, then aim / do the thing to capture"},
    {"VkScopeEngineTest", "Diagnostics", "Scope render: run its view in Vulkan (test)", Column::Technical, Kind::Toggle, &kVkScopeEngineTest, 0, 1,
     1, 0, "", "renders while aiming, no picture yet -- for a census"},
    {"VkScopeCorner", "Diagnostics", "Scope render (Vulkan): corner", Column::Technical, Kind::Choice, &kVkScopeCorner, 0, 3, 1, 0, "",
     "of the frame the lens hides", 0, 10, kVkScopeCornerNames},
    {"VkScopeCornerPct", "Diagnostics", "Scope render (Vulkan): corner size", Column::Technical, Kind::Float, &kVkScopeCornerPct, 2.0f, 30.0f, 0.5f, 1,
     "%", "of the frame's height", 0, 4},
    {"VkScopeCornerTest", "Diagnostics", "Scope render (Vulkan): corner test square", Column::Technical, Kind::Toggle, &kVkScopeCornerTest, 0, 1,
     1, 0, "", "magenta: grow it until you just see it"},
    // Fixes for the game's own bugs that two-view runs into.
    {"ProjectorCrashFix", "Bug fixes", "Stereo Headlight Null Skip", Column::Technical, Kind::Toggle, &kProjectorCrashFix, 0, 1, 1, 0, "", gProjectorFixNote},
    {"ThermalBothEyes", "Bug fixes", "Thermal vision in both eyes", Column::Technical, Kind::Toggle, &kThermalBothEyes, 0, 1, 1, 0, "",
     "copies the main view's vision flags"},
    // (2026-12-23, DASHBOARD REORGANISED: the "Alternating eye (AER)" group moved up under "Stereo method" as the "AER" sub-section;
    // "Game effects" moved up above "HUD".)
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
    // NO AUTO COVER (2026-12-13, user: "Move this to the first person section, disable for third person"): not per profile
    // (GlobalBodyRow, by its key) -- one switch for every profile. (2026-12-23, DASHBOARD REORGANISED; user: "Get Rid of the First
    // Person section and move that setting under view profile, allow it for both first person or third person": here, shown and
    // acting in Third Person too -- game.cpp coverblock no longer gates it on FirstPersonFeatures().)
    {"NoAutoCover", "", "No auto cover", Column::Body, Kind::Toggle, &kNoAutoCover, 0, 1, 1, 0, "", gNoCoverNote},
    {"RecenterStanding", "", "Recenter + set standing height", Column::Body, Kind::Button, nullptr, 0, 0, 0, 0, "",
     "stand straight, look ahead"},
    {"RecenterOnMenuExit", "", "Recenter + standing height after menus", Column::Body, Kind::Toggle, &kRecenterOnMenuExit, 0, 1, 1, 0, "",
     "when a menu closes"},
    // THIRD PERSON, REMADE (settings.h; 2026-12-13): shown in the Third Person profile only -- the game's whole animation, its own
    // reticle aim, the camera steered to the head look; these are the head and neck.
    {"TpHeadLook", "Third person", "Head and neck follow the headset", Column::Body, Kind::Toggle, &kTpHeadLook, 0, 1, 1, 0, "", gTpHeadNote},
    {"TpYawFollowsHead", "Third person", "Head look turns the camera (yaw)", Column::Body, Kind::Toggle, &kTpYawFollowsHead, 0, 1, 1, 0, "",
     "off: the right stick aims, as the game"},
    // (2026-12-23, game.cpp VIEW CENTRE AIM; user: "fix the third person aim so it fires at center")
    {"TpViewCentreShots", "Third person", "Shots through the view centre", Column::Body, Kind::Toggle, &kTpViewCentreShots, 0, 1, 1, 0, "", gViewCentreNote},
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
    // (2026-12-23, DASHBOARD REORGANISED: the "Head bone IK" and "Adjust animation for:" rows moved to the end of "Skeleton IK".)
    {"PositionalHead", "", "Head movement moves the view", Column::Body, Kind::Toggle, &kPositionalHead, 0, 1, 1, 0, "",
     "lean, peek"},
    {"StandingHeightCm", "", "Standing eye height", Column::Body, Kind::Float, &kStandingHeightCm, 0.0f, 230.0f, 0.5f, 1, "cm",
     gStandingNote},
    {"AutoStandingHeight", "", "Measure standing height automatically", Column::Body, Kind::Toggle, &kAutoStandingHeight, 0, 1, 1, 0, "",
     "median of your level looks"},
    {"RecentreCreepS", "", "Recentre drift over", Column::Body, Kind::Float, &kRecentreCreepS, 0.0f, 60.0f, 1.0f, 0, "s",
     "within the lean dead zone; 0 = off"},
    {"ViewAnchor", "", "View anchor (head pinned)", Column::Body, Kind::Toggle, &kViewAnchor, 0, 1, 1, 0, "",
     "no bob; overrides lean"},
    {"ViewAnchorSmoothMs", "", "View anchor smoothing", Column::Body, Kind::Int, &kViewAnchorSmoothMs, 0, 2000, 50, 0, "ms",
     "0 = the animation as kept"},
    // (2026-12-23, user: "Animation damping needs to be its own section, and let's place it above Skeleton IK")
    // ANIMATION DAMPING (2026-12-23, DASHBOARD REORGANISED; user: "Rename Adjust Animation For to Animation Damping and place it
    // above Head Bone IK"): was "Adjust animation for:"; a sub-section of Skeleton IK (settings.h GroupIsSub). First Person Head
    // Bone only, as before (EntryVisible: the "Hb" keys).
    {"HbAnimEdit", "Animation Damping", "Part", Column::Body, Kind::Choice, &kHbAnimEdit, 0, kHbAnimParts - 1, 1, 0, "", gHbAnimNote, 0, 10,
     kHbAnimPartNames},
#define BPVR_HBA_ROWS(p)                                                                                                                  \
    {"HbAnim" #p "RotX", "Animation Damping", "Rotation about X", Column::Body, Kind::Float, &kHbAnim[p][0], 0.0f, 1.0f, 0.01f, 2, "", nullptr}, \
    {"HbAnim" #p "RotY", "Animation Damping", "Rotation about Y", Column::Body, Kind::Float, &kHbAnim[p][1], 0.0f, 1.0f, 0.01f, 2, "", nullptr}, \
    {"HbAnim" #p "RotZ", "Animation Damping", "Rotation about Z", Column::Body, Kind::Float, &kHbAnim[p][2], 0.0f, 1.0f, 0.01f, 2, "",           \
     p == 0 ? "Z = up (turning)" : nullptr},                                                                                                    \
    {"HbAnim" #p "RotSmooth", "Animation Damping", "Rotation Smoothing", Column::Body, Kind::Float, &kHbAnimSmooth[p][0], 0.0f, 1.0f, 0.01f, 2, "s",   \
     "0 = off; filters jitter"},                                                                                                                  \
    {"HbAnim" #p "PosX", "Animation Damping", "Position X", Column::Body, Kind::Float, &kHbAnim[p][3], 0.0f, 1.0f, 0.01f, 2, "", nullptr},      \
    {"HbAnim" #p "PosY", "Animation Damping", "Position Y", Column::Body, Kind::Float, &kHbAnim[p][4], 0.0f, 1.0f, 0.01f, 2, "", nullptr},      \
    {"HbAnim" #p "PosZ", "Animation Damping", "Position Z", Column::Body, Kind::Float, &kHbAnim[p][5], 0.0f, 1.0f, 0.01f, 2, "",                \
     p == 0 ? "Z = up" : nullptr},                                                                                                              \
    {"HbAnim" #p "PosSmooth", "Animation Damping", "Position Smoothing", Column::Body, Kind::Float, &kHbAnimSmooth[p][1], 0.0f, 1.0f, 0.01f, 2, "s",   \
     "0 = off; filters jitter"},                                                                                                                  \
    {"HbAnim" #p "Full", "Animation Damping", "Full Animation Amount", Column::Body, Kind::Float, &kHbAnimFull[p], 0.0f, 1.0f, 0.05f, 2, "",     \
     "in special moves (0 = none)"},
    BPVR_HBA_ROWS(0) BPVR_HBA_ROWS(1) BPVR_HBA_ROWS(2) BPVR_HBA_ROWS(3) BPVR_HBA_ROWS(4) BPVR_HBA_ROWS(5) BPVR_HBA_ROWS(6) BPVR_HBA_ROWS(7)
    BPVR_HBA_ROWS(8) BPVR_HBA_ROWS(9) BPVR_HBA_ROWS(10)
#undef BPVR_HBA_ROWS
    {"HbAnimBoost", "Animation Damping", "Full animation in special moves", Column::Body, Kind::Toggle, &kHbAnimBoost, 0, 1, 1, 0, "",
     "climbing, vaulting... (first guess)"},
    // FULL-ANIMATION ACTION KINDS (settings.h; game.cpp actionwatch, 2026-12-15 batch 3): the same boost for the Use / Interact kinds.
    {"HbAnimBoostUse", "Animation Damping", "Full animation when using items", Column::Body, Kind::Toggle, &kHbAnimBoostUse, 0, 1, 1, 0, "",
     "LB item use / throw, bandage, syringe"},
    {"HbAnimBoostInteract", "Animation Damping", "Full animation when interacting", Column::Body, Kind::Toggle, &kHbAnimBoostInteract, 0, 1, 1, 0,
     "", "loot, pick up"},
    // ACTION HEAD FRAME (settings.h, 2026-12-23): the animated head's tilt about where you look during the full animation.
    {"HbActionHeadFrame", "Animation Damping", "Full animation: head tilt follows your look", Column::Body, Kind::Toggle, &kHbActionHeadFrame, 0, 1, 1, 0,
     "", "look down at what you pick up, not sideways"},
    {"HbAnimBoostSeconds", "Animation Damping", "Blend Time To Full Animation", Column::Body, Kind::Float, &kHbAnimBoostSeconds, 0.0f, 2.0f, 0.05f, 2, "s", nullptr},
    // SKELETON (2026-12-03 layout, user): the body's animation. Every part not ticked under "Preserve Animation For:"
    // takes the reference pose; edits are written once per frame at the last stage (game.cpp EDIT AT THE LAST STAGE).
    // (2026-12-23, DASHBOARD REORGANISED; user: 'Rename Skeleton "Skeleton IK"'. It now ends with the "Animation Damping"
    // sub-section, the head bone IK rows and the lean rows -- below.)
    {"ShooterStance", "Skeleton IK", "Shooter Stance", Column::Body, Kind::Toggle, &kShooterStance, 0, 1, 1, 0, "",
     "ADS pose at the hip; sights = ADS speeds"},
    // SHOOTER STANCE YIELD (settings.h, 2026-12-30): per view profile (Body column), shown in First Person Head Bone with the stance;
    // the hold row only while the yield is on.
    {"ShooterYield", "Skeleton IK", "Shooter Stance: let other states take over", Column::Body, Kind::Toggle, &kShooterYield, 0, 1, 1, 0, "",
     gShooterYieldNote},
    {"ShooterYieldHoldS", "Skeleton IK", "Shooter Stance: back after the move", Column::Body, Kind::Float, &kShooterYieldHoldS, 0.0f, 1.0f, 0.05f, 2,
     "s", "0 = at once; log 'shooter stance yield'"},
    // (2026-12-30 review: the full-body moves released only on request -- settings.h kShooterYieldMoves; per view profile, an Int)
    {"ShooterYieldMoves", "Skeleton IK", "Shooter Stance: yield in vaults / jumps / prone", Column::Body, Kind::Int, &kShooterYieldMoves, 0, 2, 1, 0, "",
     "0 no 1 until the blend-out 2 with it"},
    {"RootFacesCamera", "Skeleton IK", "Body faces", Column::Body, Kind::Int, &kRootFacesCamera, 0, 5, 1, 0, "",
     "0 game 1 cam 2 head 3 move 4 hands 5 split"},
    {"LegsFaceLimitDeg", "Skeleton IK", "Legs face movement within", Column::Body, Kind::Float, &kLegsFaceLimitDeg, 30.0f, 180.0f, 5.0f, 0, "deg", "of the head; past it: backward"},
    {"BodyTurnSeconds", "Skeleton IK", "Body turn time", Column::Body, Kind::Float, &kBodyTurnSeconds, 0.0f, 10.0f, 0.25f, 2, "s", "body faces 3 / 4"},
    {"BodyTurnCurve", "Skeleton IK", "Body turn curve", Column::Body, Kind::Int, &kBodyTurnCurve, 0, 4, 1, 0, "", "0 lin 1-2 late 3-4 early (legs + chest)"},
    {"BodySplitHips", "Skeleton IK", "Split: hips share of the chest turn", Column::Body, Kind::Float, &kBodySplitHips, 0.0f, 1.0f, 0.05f, 2, "", "body faces 5"},
    {"ChestTurnSeconds", "Skeleton IK", "Split: chest follow time", Column::Body, Kind::Float, &kChestTurnSeconds, 0.0f, 5.0f, 0.05f, 2, "s", "body faces 5"},
    {"ChestTurnLimitDeg", "Skeleton IK", "Split: chest turns at most", Column::Body, Kind::Float, &kChestTurnLimitDeg, 10.0f, 150.0f, 5.0f, 0, "deg", "either side (4: from the head)"},
    {"ChestDampNearCm", "Skeleton IK", "Split: chest holds with a hand within", Column::Body, Kind::Float, &kChestDampNearCm, 0.0f, 40.0f, 1.0f, 0, "cm", "of the torso (not the gun hand); 0 = off"},
    {"ChestDampFarCm", "Skeleton IK", "Split: chest free again past", Column::Body, Kind::Float, &kChestDampFarCm, 5.0f, 60.0f, 1.0f, 0, "cm", "of the torso"},
    {"PoseSource", "Skeleton IK", "Pose source", Column::Body, Kind::Int, &kPoseSource, -1, 63, 1, 0, "", gPoseSourceNote},
    // HEAD BONE IK (2026-12-23, DASHBOARD REORGANISED; user: "Get rid of the Head Bone IK section name and place its settings at
    // the bottom of the Skeleton section"): group "Skeleton IK", no heading of their own; First Person Head Bone only, as before
    // (EntryVisible HeadBoneRow: by key now -- "HeadBoneIk", "Hb...", "RealCrouch...").
    {"HeadBoneIk", "Skeleton IK", "Head Bone IK: real head movement moves the body", Column::Body, Kind::Toggle, &kHeadBoneIk, 0, 1, 1, 0, "",
     "spine, then hips + legs"},
    {"HbHeadTurns", "Skeleton IK", "Head turns with the headset", Column::Body, Kind::Toggle, &kHbHeadTurns, 0, 1, 1, 0, "", nullptr},
    {"HbBodyFacesCamera", "Skeleton IK", "Body follows hands and movement", Column::Body, Kind::Toggle, &kHbBodyFacesCamera, 0, 1, 1, 0, "",
     "chest: hands; legs: movement; view: you"},
    {"HbMaxLeanDeg", "Skeleton IK", "Spine lean at most", Column::Body, Kind::Float, &kHbMaxLeanDeg, 0.0f, 80.0f, 1.0f, 0, "deg", "then the hips move"},
    {"HbMaxHipShiftCm", "Skeleton IK", "Hips shift at most", Column::Body, Kind::Float, &kHbMaxHipShiftCm, 0.0f, 80.0f, 1.0f, 0, "cm",
     "sideways / forward"},
    {"HbMaxCrouchCm", "Skeleton IK", "Hips drop at most", Column::Body, Kind::Float, &kHbMaxCrouchCm, 0.0f, 120.0f, 1.0f, 0, "cm", "crouching"},
    // HEAD HEIGHT VS PITCH (settings.h, 2026-12-17): the Head bone's one frame of position lag (on; A/B) and the slow vertical
    // re-centre (0 = off). Per profile, shown in First Person Head Bone.
    {"HbHeadPosLagFix", "Skeleton IK", "Head: remove one frame of position lag", Column::Body, Kind::Toggle, &kHbHeadPosLagFix, 0, 1, 1, 0, "",
     "view uses this frame's head move"},
    {"HbHeightRecentreS", "Skeleton IK", "Head: slow height re-centre", Column::Body, Kind::Float, &kHbHeightRecentreS, 0.0f, 120.0f, 1.0f, 0, "s",
     "0 = off; try 20; within 3 cm, still"},
    // REAL CROUCH (settings.h kRealCrouch; game.cpp REAL CROUCH, 2026-12-15 batch 2): your real crouch taps the game's crouch.
    // The note is its live status; it needs a standing eye height (> 0). Its tuning rows only while it is on (EntryVisible).
    {"RealCrouch", "Skeleton IK", "Real crouch crouches the game", Column::Body, Kind::Toggle, &kRealCrouch, 0, 1, 1, 0, "", gRealCrouchNote},
    {"RealCrouchDownCm", "Skeleton IK", "Real crouch: crouch below", Column::Body, Kind::Float, &kRealCrouchDownCm, 10.0f, 80.0f, 1.0f, 0, "cm",
     "under standing eye height"},
    {"RealCrouchUpCm", "Skeleton IK", "Real crouch: stand above", Column::Body, Kind::Float, &kRealCrouchUpCm, 5.0f, 70.0f, 1.0f, 0, "cm",
     "under it; 5+ less than crouch"},
    {"RealCrouchHoldMs", "Skeleton IK", "Real crouch: hold for", Column::Body, Kind::Int, &kRealCrouchHoldMs, 0, 1000, 50, 0, "ms",
     "before the game crouches / stands"},
    {"RealCrouchRiseCm", "Skeleton IK", "Game crouched: hips rise at most", Column::Body, Kind::Float, &kRealCrouchRiseCm, 0.0f, 30.0f, 1.0f, 0, "cm",
     "toward your real height"},
    {"RealCrouchStretchCm", "Skeleton IK", "Game crouched: head lifts at most", Column::Body, Kind::Float, &kRealCrouchStretchCm, 0.0f, 40.0f, 1.0f, 0,
     "cm", "off the neck"},
    // LEAN (2026-12-23, DASHBOARD REORGANISED; user: "Move the Lean section settings to Skeleton IK under the Head Bone IK setting"):
    // from the Weapons column's "Lean" group. Still ONE value for every view profile (GlobalBodyRow: LeanRow, by key) and shown in
    // every profile with its own rules (EntryVisible LEAN) -- the Body column's per-profile rules don't apply to them.
    {"Lean", "Skeleton IK", "Upper body lean", Column::Body, Kind::Toggle, &kLean, 0, 1, 1, 0, "", gLeanNote},
    // LEAN: SIDEWAYS ONLY (settings.h, 2026-12-23): global (LeanRow), every profile; Head Bone IK too.
    {"LeanOnlySideways", "Skeleton IK", "Lean: sideways only", Column::Body, Kind::Toggle, &kLeanSideOnly, 0, 1, 1, 0, "", "forward / back: the body stays centred"},
    {"LeanCameraCm", "Skeleton IK", "Head moves the camera up to", Column::Body, Kind::Float, &kLeanCameraCm, 0.0f, 60.0f, 1.0f, 0, "cm", "lean bound; then the body follows"},
    {"PositionalMove", "Skeleton IK", "Positional movement", Column::Body, Kind::Choice, &kPositionalMove, 0, 2, 1, 0, "", nullptr, 0, 10, kPositionalMoveNames},
    {"FollowStopCm", "Skeleton IK", "Follow: stop within", Column::Body, Kind::Float, &kFollowStopCm, 2.0f, 40.0f, 1.0f, 0, "cm", "of you"},
    {"FollowRampCm", "Skeleton IK", "Follow: full input past the radius by", Column::Body, Kind::Float, &kFollowRampCm, 5.0f, 100.0f, 5.0f, 0, "cm", nullptr},
    {"FollowMinInput", "Skeleton IK", "Follow: least input", Column::Body, Kind::Float, &kFollowMinInput, 0.1f, 1.0f, 0.05f, 2, "", "past the game's dead zone: Controls' skip"},
    // (BODY FOLLOWS EPISODES / TURN ABOUT THE HEAD, 2026-12-14 evening: Body Follows rows, "Follow" keys)
    {"FollowStickReanchorS", "Skeleton IK", "Follow: while you move, re-centre over", Column::Body, Kind::Float, &kFollowStickReanchorS, 0.0f, 2.0f, 0.05f, 2, "s",
     "0 off: the follow waits for you to let go"},
    {"FollowTurnAboutHead", "Skeleton IK", "Follow: turn stick turns about the head", Column::Body, Kind::Toggle, &kFollowTurnAboutHead, 0, 1, 1, 0, "",
     "head bone profile"},
    {"CrouchIk", "Skeleton IK", "Crouch IK (hips follow the head down)", Column::Body, Kind::Toggle, &kCrouchIk, 0, 1, 1, 0, "", nullptr},
    {"CrouchMaxCm", "Skeleton IK", "Crouch IK: hips drop at most", Column::Body, Kind::Float, &kCrouchMaxCm, 0.0f, 100.0f, 1.0f, 0, "cm", nullptr},
    {"LeanFwdStartCm", "Skeleton IK", "Forward / back input begins at", Column::Body, Kind::Float, &kLeanFwdStartCm, 5.0f, 80.0f, 1.0f, 0, "cm",
     "walks you"},
    {"LeanFwdMaxCm", "Skeleton IK", "Forward / back input full at", Column::Body, Kind::Float, &kLeanFwdMaxCm, 10.0f, 100.0f, 1.0f, 0, "cm",
     "full stick"},
    {"LeanFwdCurve", "Skeleton IK", "Forward / back curve", Column::Body, Kind::Int, &kLeanFwdCurve, 0, 4, 1, 0, "", "0 lin 1-2 relaxed 3-4 steep"},
    {"LeanSideStartCm", "Skeleton IK", "Lateral input begins at", Column::Body, Kind::Float, &kLeanSideStartCm, 5.0f, 80.0f, 1.0f, 0, "cm",
     "strafes you"},
    {"LeanSideMaxCm", "Skeleton IK", "Lateral input full at", Column::Body, Kind::Float, &kLeanSideMaxCm, 10.0f, 100.0f, 1.0f, 0, "cm",
     "full stick"},
    {"LeanSideCurve", "Skeleton IK", "Lateral curve", Column::Body, Kind::Int, &kLeanSideCurve, 0, 4, 1, 0, "", "0 lin 1-2 relaxed 3-4 steep"},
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
    // (2026-12-23, DASHBOARD REORGANISED; user: "Get Rid of the Arm IK section name and place its settings inside Hands": these
    // were "Arm IK"; now the first rows of "Hands".)
    {"ArmIk", "Hands", "Arm IK: arms follow the controllers", Column::Body, Kind::Toggle, &kArmIk, 0, 1, 1, 0, "", "our own two-bone IK"},
    {"HandsOnGun", "Hands", "Hands hold the gun as animated", Column::Body, Kind::Toggle, &kHandsOnGun, 0, 1, 1, 0, "", "MOHW-style grip sockets"},
    {"OffHandGameGrip", "Hands", "Off hand: the game's exact grip", Column::Body, Kind::Toggle, &kOffHandGameGrip, 0, 1, 1, 0, "", gOffHandGripNote},
    {"HandsNewestSample", "Hands", "Hands from the newest controller pose", Column::Body, Kind::Toggle, &kHandsNewestSample, 0, 1, 1, 0, "", gHandsNewestNote},
    {"SolveFreshBodyTurn", "Hands", "Solve with this frame's body turn", Column::Body, Kind::Toggle, &kSolveFreshBodyTurn, 0, 1, 1, 0, "", gSolveTurnNote},
    {"IkLeftHandBone", "Hands", "Left hand bone", Column::Body, Kind::Int, &kIkHandBone[0], -1, 2000, 1, 0, "", gIkHandNote[0]},
    {"IkRightHandBone", "Hands", "Right hand bone", Column::Body, Kind::Int, &kIkHandBone[1], -1, 2000, 1, 0, "", gIkHandNote[1]},
    {"LeftHandForward", "Hands", "Left hand forward", Column::Body, Kind::Float, &kHandForwardCm[0], -30, 30, 0.5f, 1, "cm", "from the controller's base"},
    {"LeftHandUp", "Hands", "Left hand up", Column::Body, Kind::Float, &kHandUpCm[0], -30, 30, 0.5f, 1, "cm", nullptr},
    {"LeftHandOut", "Hands", "Left hand outward", Column::Body, Kind::Float, &kHandOutCm[0], -30, 30, 0.5f, 1, "cm", nullptr},
    {"RightHandForward", "Hands", "Right hand forward", Column::Body, Kind::Float, &kHandForwardCm[1], -30, 30, 0.5f, 1, "cm", "from the controller's base"},
    {"RightHandUp", "Hands", "Right hand up", Column::Body, Kind::Float, &kHandUpCm[1], -30, 30, 0.5f, 1, "cm", nullptr},
    {"RightHandOut", "Hands", "Right hand outward", Column::Body, Kind::Float, &kHandOutCm[1], -30, 30, 0.5f, 1, "cm", nullptr},
    {"GrabForwardCm", "Hands", "Grab point adjust forward", Column::Body, Kind::Float, &kGrabForwardCm, -15, 15, 0.5f, 1, "cm", "from the controller's middle"},
    {"GrabUpCm", "Hands", "Grab point adjust up", Column::Body, Kind::Float, &kGrabUpCm, -10, 10, 0.5f, 1, "cm", "both hands"},
    // Hand rotation: from a base that lines the hand up with the controller (fingers along it, back of the hand
    // outward); steps of 1 and 5 degrees.
    {"LeftHandPitch", "Hands", "Left hand pitch", Column::Body, Kind::Float, &kHandPitchDeg[0], -180, 180, 1, 0, "deg", "+ fingers up", 0, 5},
    {"LeftHandYaw", "Hands", "Left hand yaw", Column::Body, Kind::Float, &kHandYawDeg[0], -180, 180, 1, 0, "deg", "+ fingers left", 0, 5},
    {"LeftHandRoll", "Hands", "Left hand roll", Column::Body, Kind::Float, &kHandRollDeg[0], -180, 180, 1, 0, "deg", "about the fingers", 0, 5},
    {"RightHandPitch", "Hands", "Right hand pitch", Column::Body, Kind::Float, &kHandPitchDeg[1], -180, 180, 1, 0, "deg", "+ fingers up", 0, 5},
    {"RightHandYaw", "Hands", "Right hand yaw", Column::Body, Kind::Float, &kHandYawDeg[1], -180, 180, 1, 0, "deg", "+ fingers left", 0, 5},
    {"RightHandRoll", "Hands", "Right hand roll", Column::Body, Kind::Float, &kHandRollDeg[1], -180, 180, 1, 0, "deg", "about the fingers", 0, 5},
    {"LeftHanded", "Hands", "Left-handed", Column::Body, Kind::Toggle, &kLeftHanded, 0, 1, 1, 0, "", "the gun hand you start with"},
    {"GripSwitchHands", "Hands", "Grab the pistol grip to switch hands", Column::Body, Kind::Toggle, &kGripSwitchHands, 0, 1, 1, 0, "", "the game's shoulder swap"},
    {"OffHandDrawsWeapons", "Hands", "Off hand draws weapons from slots", Column::Body, Kind::Toggle, &kOffHandDrawsWeapons, 0, 1, 1, 0, "", "it becomes the gun hand; not mid-reload"},
    {"MirrorControls", "Hands", "Mirror the controls with the gun hand", Column::Body, Kind::Toggle, &kMirrorControls, 0, 1, 1, 0, "", "sticks and buttons"},
    // (2026-12-23: the "First person" group's one row, No auto cover, moved under "View profile".)
    // (2026-12-13, user: "Move this portion to the center column, near the bottom but above the technical and diagnostic
    // sections" -- from Weapons; not per profile either.)
    // HAND-OFF (settings.h): what the game's animation gets back in vehicles and ragdoll.
    {"HandoffSeated", "Game Authoritative Skeleton", "In a vehicle seat", Column::Body, Kind::Choice, &kHandoffSeated, 0, 2, 1, 0, "", gHandoffNote, 0, 10, kHandoffNames},
    {"HandoffBoarding", "Game Authoritative Skeleton", "Boarding / leaving", Column::Body, Kind::Choice, &kHandoffBoarding, 0, 2, 1, 0, "", nullptr, 0, 10, kHandoffNames},
    // USING ITEMS: ARMS TO THE GAME (settings.h; game.cpp UseArmsShare, 2026-12-15 batch 3): global, hidden in Third Person.
    {"HandoffUseArms", "Game Authoritative Skeleton", "Using items: arms to the game", Column::Body, Kind::Toggle, &kHandoffUseArms, 0, 1, 1, 0, "", gUseArmsNote},
    {"HandoffUseArmsInteract", "Game Authoritative Skeleton", "Interacting (loot, pick up): arms to the game", Column::Body, Kind::Toggle, &kHandoffUseArmsInteract, 0, 1,
     1, 0, "", nullptr},
    // AUTO PICKUPS: NO ANIMATION (settings.h, 2026-12-23): walked-over pickups go to the inventory without the pickup animation.
    {"AutoPickupNoAnim", "Game Authoritative Skeleton", "Auto pickups: no animation", Column::Body, Kind::Toggle, &kAutoPickupNoAnim, 0, 1, 1, 0, "",
     "ammo, syringes walked over; X still animates"},
    {"HandoffUseArmsSeconds", "Game Authoritative Skeleton", "Using items: arms blend time", Column::Body, Kind::Float, &kHandoffUseArmsSeconds, 0.0f, 1.0f, 0.05f, 2,
     "s", "in and out"},
    {"SeatHeadSmoothSeconds", "Game Authoritative Skeleton", "Seat: head position smoothing", Column::Body, Kind::Float, &kSeatHeadSmoothSeconds, 0.0f, 3.0f, 0.05f, 2, "s",
     "head ours in a seat; 0 = as animated"},
    // SEAT ZERO (settings.h, 2026-12-15 batch 3): global (GlobalBodyRow); First Person Head Bone only (EntryVisible: its seat frame).
    {"SeatZeroYaw", "Game Authoritative Skeleton", "Seat: where you face = the seat's forward", Column::Body, Kind::Toggle, &kSeatZeroYaw, 0, 1, 1, 0, "", gSeatZeroNote},
    {"SeatTurnSeconds", "Game Authoritative Skeleton", "Seat: turn the view to it over", Column::Body, Kind::Float, &kSeatTurnSeconds, 0.0f, 2.0f, 0.05f, 2, "s",
     "0 = at once"},
    {"SeatViewPitchDeg", "Game Authoritative Skeleton", "Seat: view pitch", Column::Body, Kind::Float, &kSeatViewPitchDeg, -30.0f, 30.0f, 1.0f, 0, "deg",
     "negative = down"},
    {"SeatNeckAnimPct", "Game Authoritative Skeleton", "Seat: neck animation", Column::Body, Kind::Float, &kSeatNeckAnimPct, 0.0f, 100.0f, 10.0f, 0, "%",
     "0 = held to the chest"},
    {"BoardingSeconds", "Game Authoritative Skeleton", "Boarding lasts", Column::Body, Kind::Float, &kBoardingSeconds, 0.0f, 8.0f, 0.25f, 2, "s", "after the seat attach"},
    // (2026-12-23, user: "Place the Vehicle Profile below that section" -- the Body column, global like the section above)
    // VEHICLE PROFILES (settings.h): per vehicle; the reset button's note says which vehicle and whether it has its own.
    {"VehicleReset", "Vehicle profile", "Reset this vehicle to the default", Column::Body, Kind::Button, nullptr, 0, 0, 0, 0, "", gVehicleProfileNote},
    {"VehicleType", "Vehicle profile", "Type", Column::Body, Kind::Choice, &kVehicleType, 0, 5, 1, 0, "", gVehicleNote, 0, 10, kVehicleTypeNames},
    {"VehicleControls", "Vehicle profile", "Controls", Column::Body, Kind::Choice, &kVehicleControls, 0, 4, 1, 0, "", "hold the grips", 0, 10, kVehicleControlNames},
    {"WheelLockDeg", "Vehicle profile", "Steering wheel: full lock at", Column::Body, Kind::Float, &kWheelLockDeg, 30.0f, 540.0f, 5.0f, 0, "deg", "each way"},
    {"BarLockDeg", "Vehicle profile", "Handlebars: full lock at", Column::Body, Kind::Float, &kBarLockDeg, 10.0f, 90.0f, 1.0f, 0, "deg", nullptr},
    {"StickThrowCm", "Vehicle profile", "Flight stick: full at", Column::Body, Kind::Float, &kStickThrowCm, 2.0f, 25.0f, 0.5f, 1, "cm", "from the grab"},
    {"StickTwistDeg", "Vehicle profile", "Flight stick: twist full at", Column::Body, Kind::Float, &kStickTwistDeg, 0.0f, 90.0f, 1.0f, 0, "deg", "0 = off"},
    {"CollectiveCm", "Vehicle profile", "Left hand up / down full at", Column::Body, Kind::Float, &kCollectiveCm, 0.0f, 40.0f, 0.5f, 1, "cm", "RT / LT; 0 = off"},
    {"VehicleDeadzone", "Vehicle profile", "Dead zone", Column::Body, Kind::Float, &kVehicleDeadzone, 0.0f, 0.4f, 0.01f, 2, "", nullptr},
    // VEHICLE TILT FOLLOW (settings.h, 2026-12-23): per vehicle, like the rows above (the seat frame's pitch / roll into the view).
    {"VehicleTiltFollow", "Vehicle profile", "View follows vehicle tilt", Column::Body, Kind::Float, &kVehicleTiltFollow, 0.0f, 1.0f, 0.05f, 2, "",
     "0 = horizon level (yaw only)"},
    // ANALOG VEHICLE THROTTLE (settings.h, 2026-12-24, untested): per vehicle like the rows above; new keys, added by hand to
    // default_settings.h. The tuning rows only with "Triggers: analog" on, the pulse period only with the pulse on (EntryVisible).
    {"VehicleAnalogTriggers", "Vehicle profile", "Triggers: shape for this vehicle", Column::Body, Kind::Toggle, &kVehicleAnalogTriggers, 0, 1, 1, 0, "",
     gVehicleTriggerNote},
    {"VehicleTriggerDeadzone", "Vehicle profile", "Triggers: dead zone", Column::Body, Kind::Float, &kVehicleTriggerDeadzone, 0.0f, 0.5f, 0.01f, 2, "",
     "of the pull"},
    {"VehicleTriggerCurve", "Vehicle profile", "Triggers: response curve", Column::Body, Kind::Float, &kVehicleTriggerCurve, 0.25f, 4.0f, 0.05f, 2, "",
     "1 = linear; above 1 = finer light throttle"},
    {"VehicleTriggerStart", "Vehicle profile", "Triggers: start at", Column::Body, Kind::Float, &kVehicleTriggerStart, 0.0f, 0.6f, 0.01f, 2, "",
     "skips a game dead zone; 0 = off"},
    {"VehicleThrottleMax", "Vehicle profile", "Throttle (RT) at a full pull", Column::Body, Kind::Float, &kVehicleThrottleMax, 0.1f, 1.0f, 0.05f, 2, "",
     nullptr},
    {"VehicleBrakeMax", "Vehicle profile", "Brake / reverse (LT) at a full pull", Column::Body, Kind::Float, &kVehicleBrakeMax, 0.1f, 1.0f, 0.05f, 2, "",
     nullptr},
    {"VehicleThrottlePulse", "Vehicle profile", "Triggers: pulse (game reads on / off)", Column::Body, Kind::Toggle, &kVehicleThrottlePulse, 0, 1, 1, 0, "",
     "only if a half pull drives like a full one"},
    {"VehicleThrottlePulseMs", "Vehicle profile", "Triggers: pulse period", Column::Body, Kind::Float, &kVehicleThrottlePulseMs, 40.0f, 500.0f, 10.0f, 0, "ms",
     nullptr},
    // Body mesh hide (game.cpp MESH HIDE): all at once (as in ADS), or each piece.
    {"HideBodyAll", "Hide body meshes", "Hide the whole body (as in ADS)", Column::Body, Kind::Toggle, &kHideBodyAll, 0, 1, 1, 0, "", gMeshNote},
    // HEAD MESH HIDE (settings.h, 2026-12-15 review): the head by its pieces' classes (per profile, first person only); what
    // the unsure pieces do; the head piece selector (it blinks while shown) and its override (global, MeshPiece.<id>).
    {"MeshHead", "Hide body meshes", "Head", Column::Body, Kind::Choice, &kMeshHeadMode, 0, 2, 1, 0, "", nullptr, 0, 10, kMeshHeadModeNames},
    {"MeshHeadUnsure", "Hide body meshes", "Unsure pieces", Column::Body, Kind::Choice, &kMeshHeadUnsure, 0, 1, 1, 0, "", nullptr, 0, 10,
     kMeshHeadUnsureNames},
    {"MeshHeadPiece", "Hide body meshes", "Head piece", Column::Body, Kind::Choice, &kMeshHeadPiece, 0, kHeadPieceMax - 1, 1, 0, "", nullptr, 0, 10,
     kHeadPieceNames},
    {"MeshHeadPieceThis", "Hide body meshes", "This piece", Column::Body, Kind::Choice, &kMeshHeadPieceThis, 0, 2, 1, 0, "", nullptr, 0, 10,
     kMeshHeadPieceThisNames},
    // 8 rows of 4: each piece's name is its button (lit = shown). Names from the user's tests (2026-11-29); the pieces are found by
    // their resource id (game.cpp MESH IDS), not their order. Previously: in the
    // pieces' order on the player entity; the ones not identified keep their number.
#define BPVR_MESH_ROW(i, name) \
    {"MeshShown" #i, "Hide body meshes", name, Column::Body, Kind::Toggle, &kMeshShown[i], 0, 1, 1, 0, "", nullptr, 4},
    BPVR_MESH_ROW(0, "Glasses") BPVR_MESH_ROW(1, "Neckwear") BPVR_MESH_ROW(2, "Head") BPVR_MESH_ROW(3, "Eyelashes")
    BPVR_MESH_ROW(4, "4") BPVR_MESH_ROW(5, "Eye shader") BPVR_MESH_ROW(6, "Eyebrows") BPVR_MESH_ROW(7, "Eyes") // (2026-12-15: the eyeballs, not the NVG)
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
    {"ShowBodySlots", "Grip Slots", "Show grip slots", Column::Weapons, Kind::Toggle, &kShowBodySlots, 0, 1, 1, 0, "", "body or gun boxes: by the Slot picked"},
    // (2026-12-23: the selector's last entry, "NVG grab box" = kSlotEditNvg, shows the NVG grab rows -- settings.h)
    // (2026-12-24: then the reload mechanism's 4 boxes and the 5 attachment boxes, all per weapon -- settings.h kSlotEditMech0)
    {"SlotEdit", "Grip Slots", "Slot", Column::Weapons, Kind::Choice, &kSlotEdit, 0, kSlotEditLast, 1, 0, "", nullptr, 0, 10, kSlotEditNames},
#define BPVR_SLOT_ROWS(i)                                                                                                                         \
    {"Slot" #i "Right", "Grip Slots", "Box right", Column::Weapons, Kind::Float, &kSlotOffCm[i][0], -60.0f, 60.0f, 0.5f, 1, "cm", "from its bone"},  \
    {"Slot" #i "Forward", "Grip Slots", "Box forward", Column::Weapons, Kind::Float, &kSlotOffCm[i][1], -60.0f, 60.0f, 0.5f, 1, "cm", nullptr},      \
    {"Slot" #i "Up", "Grip Slots", "Box up", Column::Weapons, Kind::Float, &kSlotOffCm[i][2], -60.0f, 60.0f, 0.5f, 1, "cm", nullptr},                \
    {"Slot" #i "Width", "Grip Slots", "Box width", Column::Weapons, Kind::Float, &kSlotSizeCm[i][0], 2.0f, 80.0f, 0.5f, 1, "cm", "left-right"},      \
    {"Slot" #i "Depth", "Grip Slots", "Box depth", Column::Weapons, Kind::Float, &kSlotSizeCm[i][1], 2.0f, 80.0f, 0.5f, 1, "cm", "front-back"},      \
    {"Slot" #i "Height", "Grip Slots", "Box height", Column::Weapons, Kind::Float, &kSlotSizeCm[i][2], 2.0f, 80.0f, 0.5f, 1, "cm", nullptr},         \
    {"Slot" #i "Priority", "Grip Slots", "Priority", Column::Weapons, Kind::Int, &kSlotPriority[i], 0, 10, 1, 0, "", "0 off; higher wins"},          \
    {"Slot" #i "Action", "Grip Slots", "Action", Column::Weapons, Kind::Choice, &kSlotAction[i], 0, kSlotActionCount - 1, 1, 0, "", nullptr, 0, 10,  \
     kSlotActionNames},                                                                                                                           \
    {"Slot" #i "GameId", "Grip Slots", "Game action id", Column::Weapons, Kind::Int, &kSlotGameId[i], 0, kGameActionIds - 1, 1, 0, "",            \
     gSlotGameIdNote[i], 0, 16},                                                                                                                  \
    {"Slot" #i "GameHold", "Grip Slots", "Hold while gripped", Column::Weapons, Kind::Toggle, &kSlotGameHold[i], 0, 1, 1, 0, "",                  \
     "on: every frame the grip holds it"},
    // (SLOT GAME ACTIONS, 2026-12-15 batch 2: the custom id rows show only with the slot's action at "Custom game action id",
    // never for the pouch; the rear hips 9 / 10.)
    BPVR_SLOT_ROWS(0) BPVR_SLOT_ROWS(1) BPVR_SLOT_ROWS(2) BPVR_SLOT_ROWS(3) BPVR_SLOT_ROWS(4) BPVR_SLOT_ROWS(5) BPVR_SLOT_ROWS(6)
    BPVR_SLOT_ROWS(7) BPVR_SLOT_ROWS(8) BPVR_SLOT_ROWS(9) BPVR_SLOT_ROWS(10)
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
    // MECHANISM BOXES / ATTACHMENT BOXES (settings.h, 2026-12-24): per weapon, shown with their entry picked in "Slot".
#define BPVR_MECHBOX_ROWS(i)                                                                                                                           \
    {"MechBox" #i "Right", "Grip Slots", "Box right", Column::Weapons, Kind::Float, &kMechBoxOffCm[i][0], -20, 20, 0.5f, 1, "cm", "from the part"},   \
    {"MechBox" #i "Forward", "Grip Slots", "Box forward", Column::Weapons, Kind::Float, &kMechBoxOffCm[i][1], -30, 30, 0.5f, 1, "cm", "along the barrel"}, \
    {"MechBox" #i "Up", "Grip Slots", "Box up", Column::Weapons, Kind::Float, &kMechBoxOffCm[i][2], -20, 20, 0.5f, 1, "cm", nullptr},                \
    {"MechBox" #i "Width", "Grip Slots", "Box width", Column::Weapons, Kind::Float, &kMechBoxSizeCm[i][0], 2, 30, 0.5f, 1, "cm", nullptr},           \
    {"MechBox" #i "Depth", "Grip Slots", "Box depth", Column::Weapons, Kind::Float, &kMechBoxSizeCm[i][1], 2, 30, 0.5f, 1, "cm", "along the barrel"}, \
    {"MechBox" #i "Height", "Grip Slots", "Box height", Column::Weapons, Kind::Float, &kMechBoxSizeCm[i][2], 2, 30, 0.5f, 1, "cm", nullptr},
    BPVR_MECHBOX_ROWS(0) BPVR_MECHBOX_ROWS(1) BPVR_MECHBOX_ROWS(2) BPVR_MECHBOX_ROWS(3) BPVR_MECHBOX_ROWS(4)
#undef BPVR_MECHBOX_ROWS
#define BPVR_ATTACHBOX_ROWS(i)                                                                                                                         \
    {"AttachBox" #i "Right", "Grip Slots", "Box right", Column::Weapons, Kind::Float, &kAttachBoxOffCm[i][0], -20, 20, 0.5f, 1, "cm", "from the socket"}, \
    {"AttachBox" #i "Forward", "Grip Slots", "Box forward", Column::Weapons, Kind::Float, &kAttachBoxOffCm[i][1], -30, 30, 0.5f, 1, "cm", "along the barrel"}, \
    {"AttachBox" #i "Up", "Grip Slots", "Box up", Column::Weapons, Kind::Float, &kAttachBoxOffCm[i][2], -20, 20, 0.5f, 1, "cm", nullptr},            \
    {"AttachBox" #i "Width", "Grip Slots", "Box width", Column::Weapons, Kind::Float, &kAttachBoxSizeCm[i][0], 2, 40, 0.5f, 1, "cm", nullptr},       \
    {"AttachBox" #i "Depth", "Grip Slots", "Box depth", Column::Weapons, Kind::Float, &kAttachBoxSizeCm[i][1], 2, 40, 0.5f, 1, "cm", "along the barrel"}, \
    {"AttachBox" #i "Height", "Grip Slots", "Box height", Column::Weapons, Kind::Float, &kAttachBoxSizeCm[i][2], 2, 40, 0.5f, 1, "cm", nullptr},
    BPVR_ATTACHBOX_ROWS(0) BPVR_ATTACHBOX_ROWS(1) BPVR_ATTACHBOX_ROWS(2) BPVR_ATTACHBOX_ROWS(3) BPVR_ATTACHBOX_ROWS(4)
#undef BPVR_ATTACHBOX_ROWS
    // NVG GRAB (settings.h kNvgGrab; 2026-12-15 batch 3): global (not per slot, weapon or profile); its other rows only while it is
    // on, "Goggles on =" only in On / off (EntryVisible). (2026-12-23: all of them only with "NVG grab box" picked in "Slot".)
    {"NvgGrab", "Grip Slots", "NVG grab (quick grip on the goggles)", Column::Weapons, Kind::Toggle, &kNvgGrab, 0, 1, 1, 0, "", gNvgGrabNote},
    {"NvgGrabDoes", "Grip Slots", "NVG grab does", Column::Weapons, Kind::Choice, &kNvgGrabMode, 0, 1, 1, 0, "", "on / off taps through the cycle", 0, 10,
     kNvgGrabModeNames},
    {"NvgGrabOnMode", "Grip Slots", "Goggles on =", Column::Weapons, Kind::Choice, &kNvgGrabOnMode, 0, 1, 1, 0, "", "on from off (else off)", 0, 10,
     kNvgGrabOnModeNames},
    {"NvgGrabSend", "Grip Slots", "NVG grab sends", Column::Weapons, Kind::Choice, &kNvgGrabSend, 0, 2, 1, 0, "", "the pad: never in the game's ADS", 0, 10,
     kNvgGrabSendNames},
    {"NvgGrabTapSec", "Grip Slots", "Quick grip within", Column::Weapons, Kind::Float, &kNvgGrabTapSec, 0.10f, 1.00f, 0.05f, 2, "s",
     "longer: the slot under the hand"},
    {"NvgGrabNoGoggles", "Grip Slots", "Also without goggles", Column::Weapons, Kind::Toggle, &kNvgGrabNoGoggles, 0, 1, 1, 0, "", "a box at the forehead"},
    {"NvgGrabRight", "Grip Slots", "NVG box right", Column::Weapons, Kind::Float, &kNvgGrabOffCm[0], -30.0f, 30.0f, 0.5f, 1, "cm",
     "from the goggles, the head's frame"},
    {"NvgGrabForward", "Grip Slots", "NVG box forward", Column::Weapons, Kind::Float, &kNvgGrabOffCm[1], -30.0f, 30.0f, 0.5f, 1, "cm", nullptr},
    {"NvgGrabUp", "Grip Slots", "NVG box up", Column::Weapons, Kind::Float, &kNvgGrabOffCm[2], -30.0f, 30.0f, 0.5f, 1, "cm", nullptr},
    {"NvgGrabWidth", "Grip Slots", "NVG box width", Column::Weapons, Kind::Float, &kNvgGrabSizeCm[0], 4.0f, 40.0f, 0.5f, 1, "cm", nullptr},
    {"NvgGrabDepth", "Grip Slots", "NVG box depth", Column::Weapons, Kind::Float, &kNvgGrabSizeCm[1], 4.0f, 40.0f, 0.5f, 1, "cm", nullptr},
    {"NvgGrabHeight", "Grip Slots", "NVG box height", Column::Weapons, Kind::Float, &kNvgGrabSizeCm[2], 4.0f, 40.0f, 0.5f, 1, "cm", nullptr},
    {"NvgGrabPriority", "Grip Slots", "NVG grab priority", Column::Weapons, Kind::Int, &kNvgGrabPriority, 0, 10, 1, 0, "", "slots 3-6; higher wins"},
    // (2026-12-23, DASHBOARD REORGANISED: "Gun" (with the old "Stowed primary" and "Aiming" rows), "Weapon profile" and
    // "Gunstock Calibration" come next, then "Attachments" -- the attachment rows stay here in the table, below "Gun" in the
    // column because the Gun rows are inserted above them.)
    {"WeaponToController", "Gun", "Gun follows the controller", Column::Weapons, Kind::Toggle, &kWeaponToController, 0, 1, 1, 0, "",
     gWeaponNote},
    {"GunUseGrip", "Gun", "Hold the gun by its grip", Column::Weapons, Kind::Toggle, &kGunUseGrip, 0, 1, 1, 0, "", "wb-HandRight on the hand"},
    {"TwoHandedGrip", "Gun", "Two-handed grip (off-hand grip)", Column::Weapons, Kind::Toggle, &kTwoHandedGrip, 0, 1, 1, 0, "", "wb-HandLeft; pistols: aim kept"}, // (PISTOL GRIP, 2026-12-24)
    // STOWED PRIMARY ON THE STOMACH (settings.h kStowPrimaryFront; 2026-12-15 batch 2): global (not per profile / weapon), first
    // person only; the offset rows only while it is on (EntryVisible). (2026-12-23, user: "Remove the Stowed Primary and place
    // its settings inside of Gun".)
    {"StowPrimaryFront", "Gun", "Primary on the stomach", Column::Weapons, Kind::Toggle, &kStowPrimaryFront, 0, 1, 1, 0, "", gStowNote},
    {"StowPrimaryRightCm", "Gun", "Stowed primary right", Column::Weapons, Kind::Float, &kStowPrimaryCm[0], -60.0f, 60.0f, 0.5f, 1, "cm",
     "gun's rear from Spine1; mirrored left"},
    {"StowPrimaryForwardCm", "Gun", "Stowed primary forward", Column::Weapons, Kind::Float, &kStowPrimaryCm[1], -40.0f, 60.0f, 0.5f, 1, "cm",
     nullptr},
    {"StowPrimaryUpCm", "Gun", "Stowed primary up", Column::Weapons, Kind::Float, &kStowPrimaryCm[2], -60.0f, 60.0f, 0.5f, 1, "cm", nullptr},
    {"StowPrimaryPitch", "Gun", "Stowed primary pitch", Column::Weapons, Kind::Float, &kStowPrimaryDeg[0], -180.0f, 180.0f, 5.0f, 0, "deg",
     "+ muzzle up", 0, 3},
    {"StowPrimaryYaw", "Gun", "Stowed primary yaw", Column::Weapons, Kind::Float, &kStowPrimaryDeg[1], -180.0f, 180.0f, 5.0f, 0, "deg",
     "+ muzzle left; mirrored left", 0, 3},
    {"StowPrimaryRoll", "Gun", "Stowed primary roll", Column::Weapons, Kind::Float, &kStowPrimaryDeg[2], -180.0f, 180.0f, 5.0f, 0, "deg",
     "about the barrel; mirrored left", 0, 3},
    // AIMING (2026-12-23, user: "Move the AIming settings to the bottom of Gun"): was the "Aiming" group, near the column's end.
    {"AimFromGun", "Gun", "Shots follow the gun", Column::Weapons, Kind::Toggle, &kAimFromGun, 0, 1, 1, 0, "", gAimNote},
    {"NoSpread", "Gun", "No weapon spread", Column::Weapons, Kind::Toggle, &kNoSpread, 0, 1, 1, 0, "", "the gun aims"},
    {"NoRecoil", "Gun", "No recoil", Column::Weapons, Kind::Toggle, &kNoRecoil, 0, 1, 1, 0, "", "your hands do"},
    {"ModelPoseWhole", "Gun", "Block transition blends", Column::Weapons, Kind::Toggle, &kModelPoseWhole, 0, 1, 1, 0, "",
     "whole body to model pose"},
    {"AdsFromAlignment", "Gun", "ADS when the sights line up", Column::Weapons, Kind::Toggle, &kAdsFromAlignment, 0, 1, 1, 0, "", gAdsNote},
    {"AdsAlignCm", "Gun", "Lined up within", Column::Weapons, Kind::Float, &kAdsAlignCm, 1.0f, 15.0f, 0.5f, 1, "cm", "eye to sight line"},
    {"CancelAdsCamera", "Gun", "Cancel ADS camera", Column::Weapons, Kind::Toggle, &kCancelAdsCamera, 0, 1, 1, 0, "", "hip camera kept in ADS"},
    {"BlockAutoShoulder", "Gun", "Block automatic shoulder swaps", Column::Weapons, Kind::Toggle, &kBlockAutoShoulder, 0, 1, 1, 0, "",
     "first person; RB still swaps"},
    // GLASS NEAR THE EYE (settings.h kGlassNearMode, glass.cpp; 2026-12-24, user: "Also try to see if you can narrow down the glass
    // shader for things like the optics, sunglasses, etc. If we can either hide that pass or make it more transparent we don't
    // have to worry about hiding the optic mesh to see through its"). New keys, off by default; the rows under the first only
    // while it is on (EntryVisible); choice names append-only.
    {"GlassNearMode", "Gun", "Glass near the eye", Column::Weapons, Kind::Choice, &kGlassNearMode, 0, 2, 1, 0, "", gGlassNote, 0, 10,
     kGlassNearModeNames},
    {"GlassNearDist", "Gun", "Glass near the eye: within", Column::Weapons, Kind::Float, &kGlassNearDist, 0.05f, 2.0f, 0.05f, 2, "m",
     "from the eye; windscreens ~0.7"},
    {"GlassNearFade", "Gun", "Glass near the eye: strength", Column::Weapons, Kind::Float, &kGlassNearFadePct, 0.0f, 100.0f, 5.0f, 0, "%",
     "Faded: 0 = gone, 100 = the game's"},
    {"GlassScope", "Gun", "Glass near the eye: which", Column::Weapons, Kind::Choice, &kGlassScope, 0, 1, 1, 0, "",
     "gear: character shaders", 0, 10, kGlassScopeNames},
    {"GlassLitOnly", "Gun", "Glass near the eye: lit glass only", Column::Weapons, Kind::Toggle, &kGlassLitOnly, 0, 1, 1, 0, "",
     "off: holo / emissive too"},
    // WEAPON PROFILE (2026-12-23, user: "Place Weapon Profile below Gun"). Its "Static secondary grip (gunstock)" row moved to
    // "Gunstock Calibration" (still per weapon: PerWeapon, by its key).
    {"WeaponReset", "Weapon profile", "Reset this weapon to the default", Column::Weapons, Kind::Button, nullptr, 0, 0, 0, 0, "", gWeaponProfileNote},
    {"OpticRescan", "Weapon profile", "Optic (press: list the gun's parts)", Column::Weapons, Kind::Button, nullptr, 0, 0, 0, 0, "", gOpticNote},
    {"GunOffsetY", "Weapon profile", "Gun offset forward", Column::Weapons, Kind::Float, &kGunOffsetCm[1], -50, 50, 0.5f, 1, "cm", nullptr},
    {"GunOffsetZ", "Weapon profile", "Gun offset up", Column::Weapons, Kind::Float, &kGunOffsetCm[2], -50, 50, 0.5f, 1, "cm", nullptr},
    {"GunRotX", "Weapon profile", "Gun pitch", Column::Weapons, Kind::Float, &kGunRotDeg[0], -180, 180, 1, 0, "deg", "+ muzzle up, about the grip", 0, 5},
    {"GunRotY", "Weapon profile", "Gun roll", Column::Weapons, Kind::Float, &kGunRotDeg[1], -180, 180, 1, 0, "deg", "about the barrel", 0, 5},
    {"GunRotZ", "Weapon profile", "Gun yaw", Column::Weapons, Kind::Float, &kGunRotDeg[2], -180, 180, 1, 0, "deg", "+ muzzle left", 0, 5},
    {"AdsSightHeightCm", "Weapon profile", "Sight line above the bore", Column::Weapons, Kind::Float, &kAdsSightHeightCm, 0.0f, 15.0f, 0.5f, 1,
     "cm", "for ADS from alignment"},
    // WEAPON FEEL (settings.h; 2026-12-24): its per-weapon scales (per weapon by this group: PerWeapon), new keys.
    {"WeaponFeelWeightScale", "Weapon profile", "Weight (this gun)", Column::Weapons, Kind::Float, &kWeaponFeelWeightScale, 0.0f, 3.0f, 0.05f, 2, "x",
     "weapon feel: x the weight found", 0, 4},
    {"WeaponFeelRecoilScale", "Weapon profile", "Recoil (this gun)", Column::Weapons, Kind::Float, &kWeaponFeelRecoilScale, 0.0f, 3.0f, 0.05f, 2, "x",
     "weapon feel: x the kick", 0, 4},
    // GUNSTOCK CALIBRATION (2026-12-23, DASHBOARD REORGANISED; user: 'Move Static Grip below Gun and rename it to "Gunstock
    // Calibration". Hide its settings when it is toggled off.'): was "Static grip" (+ the per-weapon "StaticGrip" row from
    // "Weapon profile", now its first row). STATIC SECONDARY GRIP (settings.h kStaticGrip; 2026-12-15 batch 2): the first toggle
    // per weapon, the rest global (not per weapon or profile). The two toggles always; every other row only with either on
    // (EntryVisible).
    {"StaticGrip", "Gunstock Calibration", "Gunstock calibration (this gun)", Column::Weapons, Kind::Toggle, &kStaticGrip, 0, 1, 1, 0, "", gStaticGripNote},
    {"StaticGripAll", "Gunstock Calibration", "Gunstock calibration on every gun", Column::Weapons, Kind::Toggle, &kStaticGripAll, 0, 1, 1, 0, "", "but pistols"},
    {"StaticGripCalibrate", "Gunstock Calibration", "Calibrate from this gun (hold it two-handed on the stock)", Column::Weapons, Kind::Button, nullptr, 0, 0,
     0, 0, "", gStaticGripCalNote},
    {"StaticGripAimFrom", "Gunstock Calibration", "Two-handed aim from", Column::Weapons, Kind::Choice, &kStaticGripAimFrom, 0, 1, 1, 0, "", nullptr, 0,
     10, kStaticGripAimFromNames},
    {"StaticGripOneHand", "Gunstock Calibration", "Calibrated aim one-handed too", Column::Weapons, Kind::Toggle, &kStaticGripOneHand, 0, 1, 1, 0, "",
     "off: the weapon profile's hold"},
    {"StaticGripSlipCm", "Gunstock Calibration", "Line: off hand may slip", Column::Weapons, Kind::Float, &kStaticGripSlipCm, 1.0f, 20.0f, 0.5f, 1, "cm",
     "off the bore; else weapon hand"},
    {"StaticGripPitch", "Gunstock Calibration", "Bore pitch", Column::Weapons, Kind::Float, &kStaticGripDeg[0], -180.0f, 180.0f, 0.1f, 2, "deg",
     "weapon controller's frame", 0, 10},
    {"StaticGripYaw", "Gunstock Calibration", "Bore yaw", Column::Weapons, Kind::Float, &kStaticGripDeg[1], -180.0f, 180.0f, 0.1f, 2, "deg", "+ muzzle left",
     0, 10},
    {"StaticGripRoll", "Gunstock Calibration", "Bore roll", Column::Weapons, Kind::Float, &kStaticGripDeg[2], -180.0f, 180.0f, 0.1f, 2, "deg",
     "about the bore", 0, 10},
    {"StaticGripRight", "Gunstock Calibration", "Bore point right", Column::Weapons, Kind::Float, &kStaticGripCm[0], -60.0f, 60.0f, 0.1f, 2, "cm",
     "at the grip, from the controller", 0, 10},
    {"StaticGripForward", "Gunstock Calibration", "Bore point forward", Column::Weapons, Kind::Float, &kStaticGripCm[1], -60.0f, 60.0f, 0.1f, 2, "cm",
     nullptr, 0, 10},
    {"StaticGripUp", "Gunstock Calibration", "Bore point up", Column::Weapons, Kind::Float, &kStaticGripCm[2], -60.0f, 60.0f, 0.1f, 2, "cm", nullptr, 0, 10},
    {"StaticGripSecRight", "Gunstock Calibration", "Off controller right", Column::Weapons, Kind::Float, &kStaticGripSecCm[0], -100.0f, 100.0f, 0.1f, 2,
     "cm", "at the calibration", 0, 10},
    {"StaticGripSecForward", "Gunstock Calibration", "Off controller forward", Column::Weapons, Kind::Float, &kStaticGripSecCm[1], -100.0f, 100.0f, 0.1f, 2,
     "cm", nullptr, 0, 10},
    {"StaticGripSecUp", "Gunstock Calibration", "Off controller up", Column::Weapons, Kind::Float, &kStaticGripSecCm[2], -100.0f, 100.0f, 0.1f, 2, "cm",
     nullptr, 0, 10},
    {"StaticGripGrabRight", "Gunstock Calibration", "Grip box centre right", Column::Weapons, Kind::Float, &kStaticGripGrabCm[0], -100.0f, 100.0f, 0.1f, 2,
     "cm", "the off hand's grab at the calibration", 0, 10},
    {"StaticGripGrabForward", "Gunstock Calibration", "Grip box centre forward", Column::Weapons, Kind::Float, &kStaticGripGrabCm[1], -100.0f, 100.0f, 0.1f,
     2, "cm", nullptr, 0, 10},
    {"StaticGripGrabUp", "Gunstock Calibration", "Grip box centre up", Column::Weapons, Kind::Float, &kStaticGripGrabCm[2], -100.0f, 100.0f, 0.1f, 2, "cm",
     nullptr, 0, 10},
    // WEAPON FEEL (settings.h kWeaponFeel...; weaponfeel.cpp; 2026-12-24, untested). User: "We need to add a weightiness and recoil to guns
    // ... that sense of lagging behind movement is a good place to start. If you know of other ways to give a sense of weight to a weapon
    // held in hand please add them as testing alternatives." Global, first person; the rows below the toggle only while it is on
    // (EntryVisible). New keys; Choice names append-only.
    {"WeaponFeel", "Weapon feel", "Weapon feel (weight and recoil)", Column::Weapons, Kind::Toggle, &kWeaponFeel, 0, 1, 1, 0, "", gWeaponFeelNote},
    {"WeaponFeelWeightFrom", "Weapon feel", "Weight from", Column::Weapons, Kind::Choice, &kWeaponFeelWeightFrom, 0, 1, 1, 0, "",
     "from the stat table; no ADS time found: length", 0, 10, kWeaponFeelWeightFromNames},
    {"WeaponFeelLag", "Weapon feel", "Lag behind the hand", Column::Weapons, Kind::Float, &kWeaponFeelLag, 0.0f, 3.0f, 0.05f, 2, "x",
     "0 off; heavier guns lag more", 0, 4},
    {"WeaponFeelLagTurn", "Weapon feel", "Lag: turning", Column::Weapons, Kind::Float, &kWeaponFeelLagTurn, 0.0f, 2.0f, 0.05f, 2, "x",
     "of the lag's time; 0 = position only", 0, 4},
    {"WeaponFeelLagMaxCm", "Weapon feel", "Lag: at most", Column::Weapons, Kind::Float, &kWeaponFeelLagMaxCm, 0.5f, 15.0f, 0.5f, 1, "cm", nullptr},
    {"WeaponFeelLagMaxDeg", "Weapon feel", "Lag: turned at most", Column::Weapons, Kind::Float, &kWeaponFeelLagMaxDeg, 0.5f, 20.0f, 0.5f, 1, "deg", nullptr},
    {"WeaponFeelTwoHandLag", "Weapon feel", "Two hands: lag", Column::Weapons, Kind::Float, &kWeaponFeelTwoHandLag, 0.0f, 1.0f, 0.05f, 2, "x",
     "the support hand steadies it", 0, 4},
    {"WeaponFeelTwoHandRecoil", "Weapon feel", "Two hands: recoil", Column::Weapons, Kind::Float, &kWeaponFeelTwoHandRecoil, 0.0f, 1.0f, 0.05f, 2, "x",
     nullptr, 0, 4},
    {"WeaponFeelGunstockLag", "Weapon feel", "Gunstock calibration: lag", Column::Weapons, Kind::Float, &kWeaponFeelGunstockLag, 0.0f, 1.0f, 0.05f, 2, "x",
     "a stock on your shoulder lags less", 0, 4},
    {"WeaponFeelRecoil", "Weapon feel", "Recoil kick", Column::Weapons, Kind::Float, &kWeaponFeelRecoil, 0.0f, 3.0f, 0.05f, 2, "x",
     "0 off; muzzle up, back, a little sideways", 0, 4},
    {"WeaponFeelRecoilFrom", "Weapon feel", "Recoil from", Column::Weapons, Kind::Choice, &kWeaponFeelRecoilFrom, 0, 2, 1, 0, "",
     "measured needs No recoil on", 0, 10, kWeaponFeelRecoilFromNames},
    {"WeaponFeelRecoilPush", "Weapon feel", "Recoil: push back", Column::Weapons, Kind::Float, &kWeaponFeelRecoilPush, 0.0f, 3.0f, 0.05f, 2, "x",
     "1-2.5 cm a shot by class, x Recoil kick", 0, 4},
    {"WeaponFeelRecoverS", "Weapon feel", "Recoil: back within", Column::Weapons, Kind::Float, &kWeaponFeelRecoverS, 0.10f, 0.80f, 0.01f, 2, "s", nullptr, 0, 5},
    {"WeaponFeelHaptics", "Weapon feel", "Vibration", Column::Weapons, Kind::Float, &kWeaponFeelHaptics, 0.0f, 1.0f, 0.05f, 2, "",
     "0 off; shots, reload steps, chest hinge", 0, 4},
    {"WeaponFeelHapticsVia", "Weapon feel", "Vibration through", Column::Weapons, Kind::Choice, &kWeaponFeelHapticsVia, 0, 1, 1, 0, "",
     "try the other if nothing buzzes", 0, 10, kWeaponFeelHapticsViaNames},
    {"WeaponFeelHapticReload", "Weapon feel", "Vibration on reloads", Column::Weapons, Kind::Toggle, &kWeaponFeelHapticReload, 0, 1, 1, 0, "",
     "manual reload's steps"},
    {"WeaponFeelDroopDeg", "Weapon feel", "One-handed droop (heavy guns)", Column::Weapons, Kind::Float, &kWeaponFeelDroopDeg, 0.0f, 15.0f, 0.5f, 1, "deg",
     "0 off; not pistols", 0, 4},
    {"WeaponFeelAdsSettleDeg", "Weapon feel", "ADS settle", Column::Weapons, Kind::Float, &kWeaponFeelAdsSettleDeg, 0.0f, 2.0f, 0.05f, 2, "deg",
     "0 off; a dip as the sights line up", 0, 4},
    // MOVABLE ATTACHMENTS (settings.h): on / off, the selector, the selected attachment's offset and turn (per weapon),
    // each axis with its inline lock (the drag leaves a locked axis alone) and reset; steps 0.1 and 1 (cm / deg).
    {"AttachMove", "Attachments", "Move attachments", Column::Weapons, Kind::Toggle, &kAttachMove, 0, 1, 1, 0, "", gAttachNote},
    // ATTACHMENT ACTIONS (settings.h; 2026-12-15 batch 3): global (not per weapon or profile); each attachment's "Action on grip" is
    // its row below (Attach<i>Action, shown for the selected attachment).
    {"AttachActAim", "Attachments", "Aim briefly to switch (outside ADS)", Column::Weapons, Kind::Toggle, &kAttachActAim, 0, 1, 1, 0, "", gAttachActNote},
    {"AttachActInGripTap", "Attachments", "Quick tap inside the two-handed grip runs it", Column::Weapons, Kind::Toggle, &kAttachActInGripTap, 0, 1, 1, 0, "", nullptr},
    {"AttachEdit", "Attachments", "Attachment", Column::Weapons, Kind::Choice, &kAttachEdit, 0, kAttachCount - 1, 1, 0, "", nullptr, 0, 10, kAttachNames},
    {"AttachReset", "Attachments", "Reset this attachment (this gun)", Column::Weapons, Kind::Button, nullptr, 0, 0, 0, 0, "", nullptr},
#define BPVR_ATTACH_ROWS(i)                                                                                                                            \
    {"Attach" #i "Action", "Attachments", "Action on grip", Column::Weapons, Kind::Choice, &kAttachAction[i], 0, kAttachChoiceCount - 1, 1, 0, "",    \
     "Move attachments off; off hand", 0, 10, kAttachActionNames.names},                                                                              \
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
    // BINOCULARS (settings.h, 2026-12-24): global; the other rows only while it is on.
    {"Binoculars", "Binoculars", "Binocular view (d-pad down)", Column::Weapons, Kind::Toggle, &kBino, 0, 1, 1, 0, "", gBinoNote},
    {"BinoMag", "Binoculars", "Magnification", Column::Weapons, Kind::Float, &kBinoMag, 1.0f, 12.0f, 0.5f, 1, "x", "x the game's zoom steps"},
    {"BinoMethod", "Binoculars", "Zoom method", Column::Weapons, Kind::Choice, &kBinoMethod, 0, 1, 1, 0, "", "", 0, 10, kBinoMethodNames},
    {"BinoGesture", "Binoculars", "Raise both hands to the eyes", Column::Weapons, Kind::Toggle, &kBinoGesture, 0, 1, 1, 0, "",
     "opens them; lowering closes"},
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
    // USABLE ITEMS IN THE HAND (settings.h; 2026-12-24): global rows, then the per-item "Item profile" (settings.cpp ITEM PROFILES).
    {"ItemInHand", "Usable items", "Press-to-use items (launcher) in your hand", Column::Weapons, Kind::Toggle, &kItemInHand, 0, 1, 1, 0, "", gItemNote},
    {"ItemReadySeconds", "Usable items", "In the hand after it is drawn for", Column::Weapons, Kind::Float, &kItemReadySeconds, 0.0f, 3.0f, 0.1f, 1, "s",
     "waiting for the trigger"},
    {"CancelItemCamera", "Usable items", "Cancel item aim camera", Column::Weapons, Kind::Toggle, &kCancelItemCamera, 0, 1, 1, 0, "",
     "hip camera kept while an item aims"},
    {"ItemReset", "Item profile", "Reset this item to the default", Column::Weapons, Kind::Button, nullptr, 0, 0, 0, 0, "", gItemProfileNote},
    {"ItemKind", "Item profile", "This item", Column::Weapons, Kind::Choice, &kItemKind, 0, 2, 1, 0, "", nullptr, 0, 10, kItemKindNames},
    {"ItemOffsetX", "Item profile", "Item offset right", Column::Weapons, Kind::Float, &kItemOffsetCm[0], -50, 50, 0.5f, 1, "cm", "in the hand"},
    {"ItemOffsetY", "Item profile", "Item offset forward", Column::Weapons, Kind::Float, &kItemOffsetCm[1], -50, 50, 0.5f, 1, "cm", nullptr},
    {"ItemOffsetZ", "Item profile", "Item offset up", Column::Weapons, Kind::Float, &kItemOffsetCm[2], -50, 50, 0.5f, 1, "cm", nullptr},
    {"ItemRotX", "Item profile", "Item pitch", Column::Weapons, Kind::Float, &kItemRotDeg[0], -180, 180, 1, 0, "deg", "about its own x", 0, 5},
    {"ItemRotY", "Item profile", "Item roll", Column::Weapons, Kind::Float, &kItemRotDeg[1], -180, 180, 1, 0, "deg", "about its own y", 0, 5},
    {"ItemRotZ", "Item profile", "Item yaw", Column::Weapons, Kind::Float, &kItemRotDeg[2], -180, 180, 1, 0, "deg", "about its own z", 0, 5},
    // SCOPE RENDER (settings.h, 2026-12-24): global rows (group "Scope render", so not per optic -- PerOptic is "Optic profile" only)
    {"ScopeRender", "Scope render", "Scope render: second view", Column::Weapons, Kind::Toggle, &kScopeRender, 0, 1, 1, 0, "", gScopeRenderNote},
    {"ScopeRenderSize", "Scope render", "Scope render size (px square)", Column::Weapons, Kind::Choice, &kScopeRenderSize, 0, 4, 1, 0, "",
     gScopeRenderGpuNote, 0, 10, kScopeRenderSizeNames},
    {"ScopeRenderRate", "Scope render", "Scope render rate", Column::Weapons, Kind::Choice, &kScopeRenderRate, 0, 1, 1, 0, "",
     "2nd: half the cost, reprojected", 0, 10, kScopeRenderRateNames},
    // SCOPE VIEW PASS SWITCHES (settings.h, 2026-12-30): the scope view's own scene; shown in both hosts (EntryVisible's Vulkan
    // exceptions). Defaults = the game's: nothing written.
    {"ScopeRenderShadows", "Scope render", "Scope render: shadows", Column::Weapons, Kind::Choice, &kScopeRenderShadows, 0, 2, 1, 0, "",
     "the scope view only", 0, 10, kScopeRenderShadowsNames},
    {"ScopeRenderTerrainDeform", "Scope render", "Scope render: terrain deformation", Column::Weapons, Kind::Toggle, &kScopeRenderTerrainDeform,
     0, 1, 1, 0, "", "off: no tracks in the scope"},
    {"ScopeRenderParticles", "Scope render", "Scope render: particles", Column::Weapons, Kind::Toggle, &kScopeRenderParticles, 0, 1, 1, 0, "",
     "off: no world particles in the scope"},
    {"ScopeRenderLodScale", "Scope render", "Scope render: LOD distance scale", Column::Weapons, Kind::Float, &kScopeRenderLodScale, 0.25f, 8.0f,
     0.25f, 2, "x", "1 = the game's; > 1 coarser, cheaper", 0, 4},
    // PER-VIEW FEATURE BANKS (settings.h, 2026-12-30): global, both hosts (EntryVisible's Vulkan exceptions); its note = the live state.
    {"ScopeRenderFeatureBanks", "Scope render", "Scope render: keep per-view feature buffers (experimental)", Column::Weapons, Kind::Toggle,
     &kScopeRenderFeatureBanks, 0, 1, 1, 0, "", gFeatureBankNote},
    {"ManualReload", "Reload", "Manual reload (off hand)", Column::Weapons, Kind::Toggle, &kManualReload, 0, 1, 1, 0, "", gReloadNote},
    {"ReloadAnimBlock", "Reload", "No game reload animation", Column::Weapons, Kind::Toggle, &kReloadAnimBlock, 0, 1, 1, 0, "",
     "ends at the seat"},
    {"BlockAutoReload", "Reload", "Block automatic reload on empty", Column::Weapons, Kind::Toggle, &kBlockAutoReload, 0, 1, 1, 0, "",
     "reload only when asked"},
    {"MagPullCm", "Reload", "Travel to clear the magwell", Column::Weapons, Kind::Float, &kMagPullCm, 3.0f, 30.0f, 0.5f, 1, "cm", "then free in the hand"},
    {"MagPullStretchCm", "Reload", "Pull force (stretch first)", Column::Weapons, Kind::Float, &kMagPullForceCm, 0.0f, 10.0f, 0.5f, 1, "cm",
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
    {"MagwellSnap", "Reload", "Gun magazine snaps to the hand", Column::Weapons, Kind::Choice, &kMagwellSnap, 0, 2, 1, 0, "", "once out of the magwell", 0, 1,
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
    // WEAPON MECHANICS (2026-12-24, v0.1; settings.h kReloadMech): the rows under the toggle only while it is on (EntryVisible);
    // ReloadMechKind is per weapon (PerWeapon, by its key).
    {"ReloadMech", "Reload", "Weapon mechanics", Column::Weapons, Kind::Toggle, &kReloadMech, 0, 1, 1, 0, "", gMechNote},
    {"ReloadMechKind", "Reload", "Mechanism (this gun)", Column::Weapons, Kind::Int, &kReloadMechKind, 0, 6, 1, 0, "", gMechKindNote, 0, 1},
    {"ReloadMechChamber", "Reload", "Empty reload needs the bolt", Column::Weapons, Kind::Toggle, &kReloadMechChamber, 0, 1, 1, 0, "",
     "rack the handle / press the bolt catch"},
    {"ReloadMechBoltLock", "Reload", "Bolt locks back on empty", Column::Weapons, Kind::Toggle, &kReloadMechBoltLock, 0, 1, 1, 0, "",
     "AR, side cocking, pistol slide"},
    // CHARGING HANDLE: GRAB ANYWHERE IN ITS GRIP BOX (2026-12-30, settings.h kReloadMechHandleAnywhere): global, under the toggle.
    {"ReloadMechHandleAnywhere", "Reload", "Charging handle: grab anywhere in its grip box", Column::Weapons, Kind::Toggle,
     &kReloadMechHandleAnywhere, 0, 1, 1, 0, "", "pistol slide too; off = the old test"},
    {"ReloadMechTravel", "Reload", "Handle / bolt travel", Column::Weapons, Kind::Float, &kReloadMechTravel, 0.5f, 2.0f, 0.05f, 2, "x",
     "AR 7, AK 9, belt 8, pistol 3.5 cm"},
    {"ReloadMechChamberPct", "Reload", "Pull to chamber", Column::Weapons, Kind::Float, &kReloadMechChamberPct, 50.0f, 100.0f, 5.0f, 0, "%",
     "of the travel, then let go"},
    {"ReloadMechCoverDeg", "Reload", "Feed cover opens to", Column::Weapons, Kind::Float, &kReloadMechCoverDeg, 30.0f, 110.0f, 5.0f, 0, "deg",
     "belt-fed"},
    {"ReloadMechRockDeg", "Reload", "AK magazine rock-in", Column::Weapons, Kind::Float, &kReloadMechRockDeg, 0.0f, 30.0f, 1.0f, 0, "deg",
     "0 = straight in"},
    {"ReloadMechKick", "Reload", "Gun reacts to the hands", Column::Weapons, Kind::Float, &kReloadMechKick, 0.0f, 3.0f, 0.1f, 1, "x",
     "pulls, pushes, slams; 0 = off"},
    // RELOAD LEARN (2026-12-24, settings.h kReloadMechSoundSource): the learn button and where the mechanism sounds come from.
    {"ReloadMechLearn", "Reload", "Learn this gun's reload", Column::Weapons, Kind::Button, nullptr, 0, 0, 0, 0, "", gReloadLearnNote},
    {"ReloadMechAutoLearn", "Reload", "Learn reloads automatically", Column::Weapons, Kind::Toggle, &kReloadMechAutoLearn, 0, 1, 1, 0, "",
     "until an empty reload is seen"},
    {"ReloadMechSounds", "Reload", "Mechanism sounds", Column::Weapons, Kind::Toggle, &kReloadMechSounds, 0, 1, 1, 0, "",
     "on / off (the source below)"},
    {"ReloadMechSoundSource", "Reload", "Mechanism sound source", Column::Weapons, Kind::Choice, &kReloadMechSoundSource, 0, 2, 1, 0, "",
     "learnt: the game's own; else the WAVs", 0, 1, kReloadMechSoundSourceNames},
    {"ReloadMechVolume", "Reload", "Mechanism sound volume", Column::Weapons, Kind::Float, &kReloadMechVolume, 0.0f, 100.0f, 5.0f, 0, "%", nullptr},
    {"ReloadMechBoneLog", "Reload", "Gun bone motion log (test)", Column::Weapons, Kind::Toggle, &kReloadMechBoneLog, 0, 1, 1, 0, "",
     "which bones the game moves"},
    // RELOAD SOUNDS (2026-12-25, settings.h kReloadSoundPick; user: "it needs to be a profile selection, with 2 settings per, play
    // and what part of the reload the sound should do"): the gun's learnt sound picked, played, its step chosen. Live selectors:
    // shown while the gun has learnt sounds, never saved.
    {"ReloadSoundPick", "Reload", "Sound", Column::Weapons, Kind::Int, &kReloadSoundPick, 1, kReloadSoundMax, 1, 0, "", gReloadSoundPickNote, 0, 1},
    {"ReloadSoundPlay", "Reload", "Play this sound", Column::Weapons, Kind::Button, nullptr, 0, 0, 0, 0, "", "the game's own"},
    {"ReloadSoundStep", "Reload", "Its reload step", Column::Weapons, Kind::Choice, &kReloadSoundStep, 0, 10, 1, 0, "", "saved to this gun", 0, 1,
     kReloadSoundMomentNames},
    // (2026-12-23, DASHBOARD REORGANISED: "VR HUD" moved to the Technical column under "HUD", as "InGame Hud Screens".)
    {"ThumbrestBumpers", "Controls", "Thumbrest double tap = LB / RB", Column::Weapons, Kind::Toggle, &kThumbrestBumpers, 0, 1, 1, 0,
     "", "spare buttons"},
    {"GripDoubleTapBumpers", "Controls", "Grip double tap = LB / RB", Column::Weapons, Kind::Toggle, &kGripDoubleTapBumpers, 0, 1, 1,
     0, "", "no thumbrest"},
    {"BothRestsStart", "Controls", "Both thumbrests = Start", Column::Weapons, Kind::Toggle, &kBothRestsStart, 0, 1, 1, 0, "",
     "no Start button"},
    {"BothRestsSeconds", "Controls", "Both thumbrests hold", Column::Weapons, Kind::Float, &kBothRestsSeconds, 0.2f, 2.0f, 0.1f, 1, "s",
     "no accidents"},
    {"InteractFromLook", "Controls", "Interactions follow your look", Column::Weapons, Kind::Toggle, &kInteractFromLook, 0, 1, 1, 0, "",
     gInteractLookNote},
    {"TurnSmoothingMs", "Controls", "Turn smoothing", Column::Weapons, Kind::Float, &kTurnSmoothingMs, 0.0f, 200.0f, 1.0f, 0, "ms", "0 off; MOHW 34"},
    {"StickFullDeflection", "Controls", "Stick full deflection", Column::Weapons, Kind::Float, &kStickFullDeflection, 0.5f, 1.0f,
     0.01f, 2, "", "VR sticks fall short"},
    // (MOVE STICK DEAD ZONE SKIP, 2026-12-14 evening: the on-foot move stick starts at the game's dead zone)
    {"MoveStickGameDeadzone", "Controls", "Move stick: skip the game's dead zone", Column::Weapons, Kind::Float, &kMoveStickGameDeadzone, 0.0f, 0.5f,
     0.01f, 2, "", "0 off; = the game's dead zone"},
    // (MOVE STICK DEAD ZONE, 2026-12-14 late: one radial dead zone, the skip's and Body Follows' "your stick")
    {"MoveStickDeadzone", "Controls", "Move stick dead zone", Column::Weapons, Kind::Float, &kMoveStickDeadzone, 0.02f, 0.3f,
     0.01f, 2, "", "radial; Body Follows' stick test too"},
    // MOVE INERTIA (settings.h, 2026-12-30): global, every profile, on foot only; each on its own for an A/B.
    {"MoveNoInputHolds", "Controls", "Move: no start / stop hold", Column::Weapons, Kind::Toggle, &kMoveNoInputHolds, 0, 1, 1, 0, "",
     gMoveHoldsNote},
    {"MoveNoTurnFade", "Controls", "Move: stop at once on release", Column::Weapons, Kind::Toggle, &kMoveNoTurnFade, 0, 1, 1, 0, "",
     "no coasting after a sideways / back nudge"},
    {"MoveResponseMult", "Controls", "Move: speed-up / slow-down rate", Column::Weapons, Kind::Float, &kMoveResponseMult, 1.0f, 3.0f, 0.05f, 2,
     "x", "1 = the game's; 1.4 = twice as quick"},
    {"MoveFollowsHead", "Movement", "Stick forward = where you look", Column::Weapons, Kind::Toggle, &kMoveFollowsHead, 0, 1, 1, 0, "", nullptr},
    {"CameraFollowsHead", "Movement", "Game camera follows the head", Column::Weapons, Kind::Toggle, &kCameraFollowsHead, 0, 1, 1, 0, "", gCameraFollowNote},
    {"CameraFollowTight", "Movement", "Game camera follows the head: tight", Column::Weapons, Kind::Toggle, &kCameraFollowTight, 0, 1, 1, 0, "",
     "within 0.3 deg (audio direction)"},
    {"CapsuleFacesEyes", "Movement", "Capsule faces the eyes (test)", Column::Weapons, Kind::Toggle, &kCapsuleFacesEyes, 0, 1, 1, 0, "",
     "head bone, on foot; log 'capsule faces eyes'"},
    {"AudioListenerAtEyes", "Movement", "Audio listener at the eyes (test)", Column::Weapons, Kind::Toggle, &kAudioListenerAtEyes, 0, 1, 1, 0, "",
     "not the game camera's shoulder spot; log 'audio listener'"},
    // FOCUS FOLLOW (settings.h, 2026-12-15 batch 3): global; every steered profile, Third Person too (a camera-steer feature).
    // VIEW STEER (settings.h / viewsteer.h, 2026-12-16): the master toggle for everything that may turn the view, then each caller.
    {"ViewSteer", "Movement", "Let the game steer the view", Column::Weapons, Kind::Toggle, &kViewSteer, 0, 1, 1, 0, "", gViewSteerNote},
    {"FollowGameFocus", "Movement", "Follow the game's focus turn", Column::Weapons, Kind::Toggle, &kFollowGameFocus, 0, 1, 1, 0, "", gFocusFollowNote},
    {"ViewSteerPriorityFocus", "Movement", "Focus: steer priority", Column::Weapons, Kind::Int, &kViewSteerPriority[0], 0, 10, 1, 0, "",
     "higher wins an overlap"},
    {"TurnSpeedDeg", "Movement", "Turn speed", Column::Weapons, Kind::Float, &kTurnSpeedDeg, 30.0f, 360.0f, 10.0f, 0, "deg/s", "with the camera following"},
    {"CameraFollowFullDeg", "Movement", "Camera follow: full stick at", Column::Weapons, Kind::Float, &kCameraFollowFullDeg, 2.0f, 40.0f, 1.0f, 0, "deg", "off the head; lower = faster"},
    {"MoveSpeedCustom", "Movement", "Custom move speeds", Column::Weapons, Kind::Toggle, &kMoveSpeedCustom, 0, 1, 1, 0, "", "1 = the game's run"},
    {"MoveSpeedForward", "Movement", "Default forward", Column::Weapons, Kind::Float, &kMoveSpeedForward, 0.0f, 1.0f, 0.05f, 2, "", "x run speed"},
    {"MoveSpeedLateral", "Movement", "Default lateral", Column::Weapons, Kind::Float, &kMoveSpeedLateral, 0.0f, 1.0f, 0.05f, 2, "", "x run speed"},
    {"MoveSpeedBackward", "Movement", "Default backward", Column::Weapons, Kind::Float, &kMoveSpeedBackward, 0.0f, 1.0f, 0.05f, 2, "", "x run speed"},
    {"AdsSpeedForward", "Movement", "ADS forward", Column::Weapons, Kind::Float, &kAdsSpeedForward, 0.0f, 1.0f, 0.05f, 2, "", "x run speed"},
    {"AdsSpeedLateral", "Movement", "ADS lateral", Column::Weapons, Kind::Float, &kAdsSpeedLateral, 0.0f, 1.0f, 0.05f, 2, "", "x run speed"},
    {"AdsSpeedBackward", "Movement", "ADS backward", Column::Weapons, Kind::Float, &kAdsSpeedBackward, 0.0f, 1.0f, 0.05f, 2, "", "x run speed"},
    // (2026-12-23, DASHBOARD REORGANISED: "Lean" moved to the Body column's "Skeleton IK"; "Aiming" to the bottom of "Gun".)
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
// (2026-12-23, DASHBOARD REORGANISED: the "First person" group is gone -- its row, No auto cover, is matched by its key; the lean
// rows moved into the Body column's "Skeleton IK" from the Weapons column and stay one value for every profile: LeanRow.)
bool LeanRow(const Entry& e)
{
    static const char* const kKeys[] = {"Lean",           "LeanCameraCm",         "PositionalMove",      "FollowStopCm", "FollowRampCm",
                                        "FollowMinInput", "FollowStickReanchorS", "FollowTurnAboutHead", "CrouchIk",     "CrouchMaxCm",
                                        "LeanOnlySideways"}; // (2026-12-23: LEAN: SIDEWAYS ONLY)
    for (const char* k : kKeys)
        if (strcmp(e.key, k) == 0)
            return true;
    return strncmp(e.key, "LeanFwd", 7) == 0 || strncmp(e.key, "LeanSide", 8) == 0;
}
bool GlobalBodyRow(const Entry& e)
{
    return strcmp(e.group, "Game Authoritative Skeleton") == 0 || strcmp(e.group, "Vehicle profile") == 0 || strcmp(e.key, "NoAutoCover") == 0 || LeanRow(e);
}
// (2026-12-15: choices are selectors, not per profile -- but for HEAD MESH HIDE's "Head", a per-profile setting.)
bool PerProfile(const Entry& e)
{
    return e.column == Column::Body && e.kind != Kind::Button && (e.kind != Kind::Choice || strcmp(e.key, "MeshHead") == 0) && !GlobalBodyRow(e);
}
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
           // (2026-12-23: "StaticGrip" moved from "Weapon profile" into "Gunstock Calibration" -- still per weapon, by its key)
           // (2026-12-24, WEAPON MECHANICS: "ReloadMechKind" in the Reload group -- the gun's mechanism, per weapon by its key)
           (strcmp(e.group, "Weapon profile") == 0 || strcmp(e.key, "StaticGrip") == 0 || strcmp(e.key, "ReloadMechKind") == 0 ||
            strncmp(e.key, "MagBox", 6) == 0 ||
            strncmp(e.key, "GripBox", 7) == 0 ||
            strncmp(e.key, "MechBox", 7) == 0 || strncmp(e.key, "AttachBox", 9) == 0 || // (2026-12-24: the mechanism / attachment boxes)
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

// ITEM PROFILES (settings.h; 2026-12-24, USABLE ITEMS IN THE HAND, user: "be able to offset it so it is easier to aim"): the "Item
// profile" settings per usable item, the same way as the optics -- the active item's values live in the settings, an item gets its
// own profile once its values differ from the default (the plain keys).
bool PerItem(const Entry& e) { return e.kind != Kind::Button && strcmp(e.group, "Item profile") == 0; }
std::vector<float> g_itemDefault;
std::map<unsigned long long, std::vector<float>> g_items;
unsigned long long g_itemKey = 0; // 0 = none used yet: the default

std::vector<float> ItemNow()
{
    std::vector<float> v(kEntryCount, 0.0f);
    for (int i = 0; i < kEntryCount; ++i)
        if (PerItem(kEntries[i]))
            v[i] = ValueOf(kEntries[i]);
    return v;
}

bool SameItemValues(const std::vector<float>& a, const std::vector<float>& b)
{
    for (int i = 0; i < kEntryCount; ++i)
        if (PerItem(kEntries[i]) && std::fabs(a[i] - b[i]) > 1e-5f)
            return false;
    return true;
}

void CaptureItem()
{
    if (g_itemDefault.empty())
        return;
    const std::vector<float> now = ItemNow();
    if (!g_itemKey)
    {
        g_itemDefault = now;
        return;
    }
    const auto it = g_items.find(g_itemKey);
    if (it != g_items.end())
        it->second = now;
    else if (!SameItemValues(now, g_itemDefault))
        g_items[g_itemKey] = now;
}

void ApplyItem(unsigned long long key)
{
    const auto it = g_items.find(key);
    const std::vector<float>& v = it != g_items.end() ? it->second : g_itemDefault;
    if (static_cast<int>(v.size()) != kEntryCount)
        return;
    for (int i = 0; i < kEntryCount; ++i)
        if (PerItem(kEntries[i]))
            Set(kEntries[i], v[i]);
}

void ItemNote()
{
    if (!g_itemKey)
        snprintf(gItemProfileNote, sizeof(gItemProfileNote), "no item used yet: the default");
    else
        snprintf(gItemProfileNote, sizeof(gItemProfileNote), "item %llX: %s", g_itemKey, g_items.count(g_itemKey) ? "its own profile" : "the default");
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

// DRONE PROFILE (settings.h kDroneVehicleKey, 2026-12-23, user: "give it it's own profile"): the values of a vehicle without its
// own profile -- the default; for the drone, Type and Controls on Auto (it resolves to drone, flight stick), its other rows the
// default's. Applied at the switch and the reset, and compared against at a capture, so the Auto pair alone never makes the
// drone a profile of its own: only an edit does, and until then its other rows follow the default.
void VehicleProfileNote();
std::vector<float> VehicleBase(unsigned long long key)
{
    std::vector<float> v = g_vehicleDefault;
    if (key == kDroneVehicleKey && static_cast<int>(v.size()) == kEntryCount)
        for (int i = 0; i < kEntryCount; ++i)
            if (kEntries[i].value == &kVehicleType || kEntries[i].value == &kVehicleControls)
                v[i] = 0.0f;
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
    const std::vector<float> base = VehicleBase(g_vehicleKey); // (DRONE PROFILE: the drone's own base)
    bool same = true;
    for (int i = 0; i < kEntryCount; ++i)
        if (PerVehicle(kEntries[i]) && std::fabs(now[i] - base[i]) > 1e-5f)
            same = false;
    if (it != g_vehicles.end())
        it->second = now;
    else if (!same)
    {
        g_vehicles[g_vehicleKey] = now;
        // (2026-12-23, with the DRONE PROFILE: the reset button's note says "its own profile" from the first edit, any vehicle's --
        // it waited for the next switch)
        VehicleProfileNote();
    }
}

void ApplyVehicle(unsigned long long key)
{
    const auto it = g_vehicles.find(key);
    const std::vector<float> v = it != g_vehicles.end() ? it->second : VehicleBase(key); // (DRONE PROFILE: the drone's own base)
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
    else if (g_vehicleKey == kDroneVehicleKey) // (DRONE PROFILE: named, not its key)
        snprintf(gVehicleProfileNote, sizeof(gVehicleProfileNote), "drone: %s",
                 g_vehicles.count(g_vehicleKey) ? "its own profile" : "the default (Type, Controls Auto)");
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

// (2026-12-14) Save formats the ini into memory under g_saveMutex and writes the file after letting it go (below).
void Appendf(std::string& out, const char* fmt, ...)
{
    char buf[512];
    va_list args;
    va_start(args, fmt);
    const int n = vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (n > 0)
        out.append(buf, static_cast<size_t>(n < static_cast<int>(sizeof(buf)) ? n : static_cast<int>(sizeof(buf)) - 1));
}

void WriteValue(std::string& out, const char* prefix, const Entry& e, float v)
{
    if (e.kind == Kind::Float)
        Appendf(out, "%s%s=%.4f\n", prefix, e.key, v);
    else
        Appendf(out, "%s%s=%d\n", prefix, e.key, static_cast<int>(std::lround(v)));
}

// (2026-12-14, the review of SAVE OFF THE GAME THREAD) Writing the file costs ~80 ms here (every open / close of a file
// on this machine does, log), and the game thread takes g_saveMutex too (the weapon / optic / vehicle / NVG profile
// switches, the temporary view profile). So the values are captured and formatted under g_saveMutex (well under 1 ms),
// and the file is written after it is let go, in the order of the captures (g_fileMutex, taken first). It goes to a
// .tmp and replaces the ini in one step, so a crash mid-write no longer leaves it cut short.
std::mutex g_fileMutex;
void WriteIniFile(const std::string& text)
{
    const std::string path = IniPath(), tmp = path + ".tmp";
    FILE* f = nullptr;
    if (fopen_s(&f, tmp.c_str(), "w") != 0 || !f)
        return;
    const bool ok = fwrite(text.data(), 1, text.size(), f) == text.size();
    if (fclose(f) != 0 || !ok || !MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        BPVR_LOG("settings: writing %s failed (error %lu)", path.c_str(), GetLastError());
}

void Save()
{
    std::lock_guard<std::mutex> fileLock(g_fileMutex);
    std::string out;
    out.reserve(160 * 1024);
    {
    std::lock_guard<std::mutex> lock(g_saveMutex);
    CaptureProfile(kViewProfile);
    CaptureWeapon();
    CaptureOptic();
    CaptureItem(); // (ITEM PROFILES, 2026-12-24)
    CaptureVehicle();
    CaptureNvg();
    Appendf(out, "; Breakpoint VR settings, written by the SteamVR dashboard tab. Change them there.\n");
    for (int i = 0; i < kEntryCount; ++i)
    {
        const Entry& e = kEntries[i];
        if (e.kind == Kind::Button || PerProfile(e) || strncmp(e.key, "MeshHeadPiece", 13) == 0) // (HEAD MESH HIDE: live selectors, not settings)
            continue;
        if (strncmp(e.key, "ReloadSound", 11) == 0) // (RELOAD SOUNDS, 2026-12-25: live rows of the gun's learnt profile)
            continue;
        if (strncmp(e.key, "HandItem", 8) == 0) // (HAND ITEM BROWSER, 2026-12-19: live selectors -- a bone drive never comes back at a launch)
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
        else if (PerItem(e) && static_cast<int>(g_itemDefault.size()) == kEntryCount) // (ITEM PROFILES, 2026-12-24)
            v = g_itemDefault[i];
        WriteValue(out, "", e, v);
    }
    // HEAD MESH HIDE: the per-piece overrides ("MeshPiece.<piece id>=1 show / 2 hide"; all profiles and characters).
    for (const auto& o : g_meshPieceOverrides)
        Appendf(out, "MeshPiece.%llX=%d\n", o.first, o.second);
    // The NVGs with their own profile ("N<NVG key>.<key>").
    for (const auto& o : g_nvgs)
    {
        Appendf(out, "; NVG %llX\n", o.first);
        char prefix[24];
        snprintf(prefix, sizeof(prefix), "N%016llX.", o.first);
        for (int i = 0; i < kEntryCount; ++i)
            if (PerNvg(kEntries[i]))
                WriteValue(out, prefix, kEntries[i], o.second[i]);
        const auto pieces = g_nvgPieces.find(o.first);
        if (pieces != g_nvgPieces.end() && !pieces->second.empty())
        {
            Appendf(out, "NP%016llX=", o.first);
            for (size_t k = 0; k < pieces->second.size(); ++k)
                Appendf(out, "%s%llX", k ? "," : "", pieces->second[k]);
            Appendf(out, "\n");
        }
    }
    // The vehicles with their own profile ("V<vehicle id>.<key>"; DRONE PROFILE: the drone under settings.h kDroneVehicleKey).
    for (const auto& o : g_vehicles)
    {
        Appendf(out, "; vehicle %llX%s\n", o.first, o.first == kDroneVehicleKey ? " (the drone)" : "");
        char prefix[24];
        snprintf(prefix, sizeof(prefix), "V%016llX.", o.first);
        for (int i = 0; i < kEntryCount; ++i)
            if (PerVehicle(kEntries[i]))
                WriteValue(out, prefix, kEntries[i], o.second[i]);
    }
    // The optics with their own profile ("O<optic id>.<key>").
    for (const auto& o : g_optics)
    {
        Appendf(out, "; optic %llX\n", o.first);
        char prefix[24];
        snprintf(prefix, sizeof(prefix), "O%016llX.", o.first);
        for (int i = 0; i < kEntryCount; ++i)
            if (PerOptic(kEntries[i]))
                WriteValue(out, prefix, kEntries[i], o.second[i]);
    }
    // The usable items with their own profile ("I<item key>.<key>"; ITEM PROFILES, 2026-12-24).
    for (const auto& o : g_items)
    {
        Appendf(out, "; item %llX\n", o.first);
        char prefix[24];
        snprintf(prefix, sizeof(prefix), "I%016llX.", o.first);
        for (int i = 0; i < kEntryCount; ++i)
            if (PerItem(kEntries[i]))
                WriteValue(out, prefix, kEntries[i], o.second[i]);
    }
    // The weapons with their own profile ("W<weapon>.<key>").
    for (const auto& w : g_weapons)
    {
        Appendf(out, "; weapon %08X\n", w.first);
        char prefix[16];
        snprintf(prefix, sizeof(prefix), "W%08X.", w.first);
        for (int i = 0; i < kEntryCount; ++i)
            if (PerWeapon(kEntries[i]))
                WriteValue(out, prefix, kEntries[i], w.second[i]);
    }
    // The Body column, per view profile ("P<profile>.<key>").
    for (int p = 0; p < kViewProfileCount; ++p)
    {
        Appendf(out, "; view profile %d: %s\n", p, *kViewProfileNames[p] ? kViewProfileNames[p] : "(removed 2026-12-23)");
        char prefix[8];
        snprintf(prefix, sizeof(prefix), "P%d.", p);
        for (int i = 0; i < kEntryCount; ++i)
            if (PerProfile(kEntries[i]))
                WriteValue(out, prefix, kEntries[i], g_profileValues[p][i]);
    }
    } // (g_saveMutex let go)
    WriteIniFile(out);
}

// HEAD MESH HIDE (settings.h, 2026-12-15 review): the dashboard's "Head piece" selector steps through the head pieces on the
// player now (game.cpp publishes them; wraps at their count, not the row's maximum); "This piece" sets the selected piece's
// override (Auto / Show / Hide), global, saved as MeshPiece.<id>.
void AdjustHeadPiece(const Entry& e, int steps)
{
    const int count = gHeadPieceCount;
    if (strcmp(e.key, "MeshHeadPiece") == 0)
    {
        const int next = count > 0 ? (((kMeshHeadPiece + steps) % count) + count) % count : 0;
        kMeshHeadPiece = next;
        const unsigned long long id = count > 0 ? gHeadPieceIds[next] : 0ull;
        {
            std::lock_guard<std::mutex> lock(g_saveMutex);
            const auto it = g_meshPieceOverrides.find(id);
            kMeshHeadPieceThis = it != g_meshPieceOverrides.end() ? it->second : 0;
        }
        BPVR_LOG("dashboard: head piece %d of %d: %s (id %llX)", next + 1, count, gHeadPieceName[next], id);
        return;
    }
    const int sel = count > 0 ? std::clamp(kMeshHeadPiece, 0, count - 1) : -1;
    const unsigned long long id = sel >= 0 ? gHeadPieceIds[sel] : 0ull;
    if (!id)
    {
        BPVR_LOG("dashboard: This piece -- no head piece selected (none found on the player yet)");
        return;
    }
    const int next = (((kMeshHeadPieceThis + steps) % 3) + 3) % 3;
    {
        std::lock_guard<std::mutex> lock(g_saveMutex);
        if (next)
            g_meshPieceOverrides[id] = next;
        else
            g_meshPieceOverrides.erase(id);
        kMeshHeadPieceThis = next;
        g_meshPieceGen.fetch_add(1);
    }
    BPVR_LOG("dashboard: head piece %llX: %s (all characters, every profile)", id, kMeshHeadPieceThisNames[next]);
    Save();
}

} // namespace

int EntryCount() { return kEntryCount; }
const Entry& EntryAt(int i) { return kEntries[i]; }
// SUB-SECTIONS (settings.h, 2026-12-23, DASHBOARD REORGANISED)
bool GroupIsSub(const char* group) { return group && strcmp(group, "AER") == 0; } // (2026-12-23: "Animation Damping" its own section)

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

namespace
{
// VULKAN HOST (settings.h VulkanHost, feature/vulkan 2026-12-30; module_gating.md 2.4 and its module table): the rows of the modules
// that only work through the game's Direct3D 11 device -- reached only from the DXGI Present / swap-chain hooks or their draw / upload
// hooks, none of which GRB_vulkan.exe ever gets (hooks.cpp InstallAll) -- and of the settings masked there. Their values are kept
// and saved as they are (GRB.exe uses them). Owner module per row: the read-backs readback.cpp; motion vectors per eye / TAA ignores
// motion / bent-normal history aerconst.cpp; DLSS dlss.cpp; VRS
// vrs.cpp; TAA history in motion, vignette, thermal look nvg.cpp + hudeye.cpp's shader swaps; sun tiles suntiles.cpp; AO frustum
// nvg.cpp + culltrace.cpp; frames queued ahead hooks.cpp FrameLatency (IDXGIDevice1); SMAA smaa.cpp; VR sharpening sharpen.cpp;
// the HUD distance hudeye.cpp (2026-12-30: HUD per eye and the AER marker fix shown -- vkhudeye.cpp, aermark.cpp keyed to it); the
// game HUD screens hudcap.cpp (2026-12-31, VULKAN HUD CAPTURE: shown -- vkhudcap.cpp captures them; VrHudGameHudOn masks the mode only
// while that capture isn't ready, and the sub-rows follow it -- except "4x anti-aliasing" (the Vulkan panel is always 2x2 supersampled)
// and "Hide them from their first frame" (always on there: hudcap.cpp VkHudDraw)); the faked lens thermal (masked) and the lens stencil bit nvgcut.cpp (2026-12-30,
// NIGHT VISION IN THE VULKAN HOST, vknvg.cpp: "Night vision only through the lenses", "Lens holes in the goggles" -- its gate there, the
// holes not ported --, "Swap the lens eyes", the "NVG profile" group and "Thermal look" shown); thermal own body thermalown.cpp; NVG
// learning, the culling trace culltrace.cpp (the lens cut: research Phase 3, not ported); GPU time prof.cpp; terrain refresh
// readback.cpp (handled at its Present -- 2026-12-30: VulkanFrameBegin runs it too; the row stays hidden there until the user OKs its
// byte write into GRB_vulkan.exe's .edata; the terrain tile counters have no row: they run with "Log frame timing"; the hold and the
// readback waits stay D3D11 only); thermal shader files nvg.cpp; HUD draw
// dumps hudeye.cpp; Phoenix census phoenixcensus.cpp; headlight null skip (masked: a two-view crash fix, not installed there); glass
// glass.cpp; frame synthesis fs.cpp (its depth capture is D3D11); the optic profile (the window / dots are scopeview.cpp's Present
// passes; game.cpp only fills the stamp for them) and the scope render (masked) scopeview.cpp / scoperender.cpp.
bool Direct3D11OnlyRow(const Entry& e)
{
    // (2026-12-30: "Optic profile" shown again -- the scope view runs in the Vulkan host now, on the worker's pair; the glass rows too,
    // vkglass.cpp) ("Scope render": its size, rate, SCOPE VIEW PASS SWITCHES and PER-VIEW FEATURE BANKS rows are EntryVisible's Vulkan
    // exceptions)
    // (2026-12-30, NIGHT VISION IN THE VULKAN HOST: "NVG profile" shown -- its lens rows place vknvg.cpp's circles)
    static const char* const kGroups[] = {"Frame synthesis", "Scope render"};
    // (2026-12-30, HUD PER EYE IN THE VULKAN HOST, vkhudeye.cpp: "HudPerEye" and "AerMarkerFix" shown again -- the HUD's passes are moved
    // per eye at record time and the marker fix comes on with them in AER; "HudDistanceM" stays hidden: AER's HUD depth is hard-wired to
    // infinity (settings.h kHudAerDepth) and the Vulkan host is AER only for it, so the distance does nothing there)
    static const char* const kKeys[] = {
        "WaitForGpuReadbacks", "ReadbackWaitMaxMs", "DlssAerStretch", // ("AerTaaNoMotion", "AerMotionPerEye",
                                                                       // "AerSsbnTemporal" shown: vkconst.cpp, 2026-12-30)
        "Vrs", "VrsFullPct", "VrsHalfPct", "VrsFullRateDiscard", "Dlss", "DlssPreset", // ("SsbcFix", "SunTileFix" shown: vkao.cpp; "TaaMotionHistory": vktaa.cpp, 2026-12-30)
        "DlssJitterSign", "MaxFramesQueuedAhead", "TerrainReadbackHold", "Smaa", "VrSharpen", "VrSharpenLimit", "Vignette",
        "HudDistanceM", "ThermalFill", "ThermalOwnCool", "ThermalOwnDist", "ThermalOwnKeep", // ("NvgLensCut", "NvgLensView", "ThermalMode" shown: vknvg.cpp)
        "ThermalOwnScope", "NvgStencilBit", "LogGpuTime", "CullTrace", "RefreshTerrainTiles", // ("NvgLensSwapEyes" shown; 2026-12-31, NVG
        // LENS CUT IN THE VULKAN HOST: "NvgLearn" / "NvgLearnNow" shown too -- vknvgcut.cpp learns the goggles' parts there)
        "SaveThermalShaderFiles", "HudDrawDumps", "PhoenixCensus", "PhoenixCensusDelayed", "ProjectorCrashFix",
        // (2026-12-31, VULKAN HUD CAPTURE; user: "Port it") the game HUD screens' rows are shown in the Vulkan host now (the
        // "VrHudGameHud" prefix rule is gone; the sub-rows still follow VrHudGameHudOn, which masks the mode while vkhudcap.cpp's
        // capture isn't ready) -- but these two mean nothing there: the Vulkan panel is always 2x2 supersampled, and first-draw
        // matching is always on (hudcap.cpp VkHudDraw: the only way to hide there)
        "VrHudGameHudMsaa", "VrHudGameHudFirstDraw"};
    for (const char* g : kGroups)
        if (strcmp(e.group, g) == 0)
            return true;
    for (const char* k : kKeys)
        if (strcmp(e.key, k) == 0)
            return true;
    return false;
}
} // namespace

bool EntryVisible(int i)
{
    if (i < 0 || i >= kEntryCount)
        return false;
    const Entry& e = kEntries[i];
    // VULKAN HOST (above): the Direct3D 11 rows hidden in GRB_vulkan.exe (the method row's note says "Vulkan build: AER only").
    // (SCOPE VIEW PASS SWITCHES, 2026-12-30: the "Scope render" group is Direct3D11OnlyRow's, so its four rows are listed here
    // deliberately -- they write our scope output's scene, the same offsets in both hosts)
    // (PER-VIEW FEATURE BANKS, 2026-12-30: listed here deliberately too -- featurebank.cpp serves both hosts through HostAddr, and the
    // Vulkan scope view's churn is where it matters most)
    if (VulkanHost() && (strcmp(e.key, "ScopeRenderRate") == 0 || strcmp(e.key, "ScopeRenderSize") == 0 || strcmp(e.key, "ScopeRenderShadows") == 0 ||
                         strcmp(e.key, "ScopeRenderTerrainDeform") == 0 || strcmp(e.key, "ScopeRenderParticles") == 0 ||
                         strcmp(e.key, "ScopeRenderLodScale") == 0 || strcmp(e.key, "ScopeRenderFeatureBanks") == 0))
        return true; // (2026-12-30: the Vulkan scope view's rate too -- every frame / every 2nd)
    if (VulkanHost() && Direct3D11OnlyRow(e))
        return false;
    // RENDER POSE LAG IN THE VULKAN HOST (2026-12-30, settings.h): each host shows its own row (one settings file serves both).
    if (strcmp(e.key, "RenderPoseLagFramesVk") == 0)
        return VulkanHost();
    if (strcmp(e.key, "RenderPoseLagFrames") == 0)
        return !VulkanHost();
    if (strcmp(e.key, "VkCensus") == 0 || strcmp(e.key, "VkCensusDelayed") == 0 || strcmp(e.key, "VkScopeEngineTest") == 0 ||
        strcmp(e.key, "VkScopeCorner") == 0 || strcmp(e.key, "VkScopeCornerPct") == 0 || strcmp(e.key, "VkScopeCornerTest") == 0)
        return VulkanHost(); // (VULKAN FRAME CENSUS / the scope render's view test: GRB_vulkan.exe only)
    if (strcmp(e.key, "NvgHideGogglesVk") == 0)
        return VulkanHost(); // (2026-12-30, NVG: HIDE THE GOGGLES WHILE NIGHT VISION IS ON -- the interim until the lens cut is ported there)
    // RESOLUTION FROM STEAMVR'S REQUEST (2026-12-23, settings.h): Render scale is the fallback only -- hidden, its ini key kept.
    if (strcmp(e.key, "RenderScale") == 0)
        return false;
    // DASHBOARD REORGANISED (2026-12-23): rows kept only to save their value -- "Conversations in third person" and "Conversations:
    // view from the scene double" (user: hide them; on by default), "Scenes: First Person View"'s bool (drawn as the inline toggle
    // of "Scenes: First Person View Within").
    if (strcmp(e.key, "ConversationThirdPerson") == 0 || strcmp(e.key, "ConversationSceneDouble") == 0 || strcmp(e.key, "SceneHeadView") == 0)
        return false;
    // RELOAD SOUNDS (2026-12-25): while Weapon mechanics is on and the gun in the hands has learnt sounds.
    if (strncmp(e.key, "ReloadSound", 11) == 0)
        return kReloadMech && gReloadSoundCount > 0;
    // WEAPON MECHANICS (2026-12-24): its rows only while "Weapon mechanics" is on.
    if (strncmp(e.key, "ReloadMech", 10) == 0 && e.key[10] != '\0')
        return kReloadMech;
    // BINOCULARS (2026-12-24): its rows only while the view is on.
    if (strncmp(e.key, "Bino", 4) == 0)
        return kBino;
    // AER (2026-12-23): its sub-section only while AER is chosen or in force (settings.h AerChosen).
    if (strcmp(e.group, "AER") == 0)
        return AerChosen();
    // USABLE ITEMS IN THE HAND (2026-12-24): the item profile and the ready time only with it on.
    if (strcmp(e.group, "Item profile") == 0 || strcmp(e.key, "ItemReadySeconds") == 0)
        return kItemInHand;
    // ANALOG VEHICLE THROTTLE (settings.h, 2026-12-24): its tuning rows only with the analog triggers on; the pulse period only with
    // the pulse on too.
    if (strcmp(e.key, "VehicleThrottlePulseMs") == 0)
        return kVehicleAnalogTriggers && kVehicleThrottlePulse;
    if (strncmp(e.key, "VehicleTrigger", 14) == 0 || strncmp(e.key, "VehicleThrottle", 15) == 0 || strcmp(e.key, "VehicleBrakeMax") == 0)
        return kVehicleAnalogTriggers;
    // GLASS NEAR THE EYE (2026-12-24): its rows under "Glass near the eye" only while it is on; the strength only in Faded.
    if (strncmp(e.key, "GlassNear", 9) == 0 && strcmp(e.key, "GlassNearMode") != 0)
        return kGlassNearMode != 0 && (strcmp(e.key, "GlassNearFade") != 0 || kGlassNearMode == 2);
    if (strcmp(e.key, "GlassScope") == 0 || strcmp(e.key, "GlassLitOnly") == 0)
        return kGlassNearMode != 0;
    // THERMAL: COOL YOUR OWN BODY (2026-12-24): its tuning rows only while it is on.
    if (strncmp(e.key, "ThermalOwn", 10) == 0 && strcmp(e.key, "ThermalOwnCool") != 0)
        return kThermalOwnCool;
    if (strcmp(e.group, "Frame synthesis") == 0 && strcmp(e.key, "FrameSynthesis") != 0)
        return kFrameSynthesis != 0 && (strcmp(e.key, "FsAerAlignEyes") != 0 || AerChosen()); // (FRAME SYNTHESIS: its rows while it is
                                                                                                 // on; its AER row with AER too)
    // PHONE WATCH + HAND ITEM BROWSER (phonewatch.cpp, 2026-12-19): the watch's arm / tests with the watch on or an item selected; the
    // browser's method rows with an item selected.
    if (strcmp(e.key, "PhoneWatchArm") == 0)
        return kPhoneWatch;
    if (strncmp(e.key, "PhoneT", 6) == 0)
        return kPhoneWatch || kHandItem != 0;
    if (strcmp(e.key, "HandItemShow") == 0 || strcmp(e.key, "HandItemFront") == 0)
        return kHandItem != 0;
    // LEAN (Weapons column since 2026-12-10, every view profile): the lean-to-move input rows only in Lean to move, the
    // follow rows only in Body Follows (user: "Hide the leaning input settings when in body follows mode").
    // (2026-12-23: in the Body column's "Skeleton IK" now, matched by key -- LeanRow -- and still shown in every profile: this
    // rule returns before the Body column's per-profile rules below.)
    if (LeanRow(e))
    {
        if (strncmp(e.key, "LeanFwd", 7) == 0 || strncmp(e.key, "LeanSide", 8) == 0)
            return kPositionalMove == 1;
        if (strcmp(e.key, "FollowTurnAboutHead") == 0)
            return kPositionalMove == 2 && kViewProfile == 3; // (TURN ABOUT THE HEAD: FIRST PERSON HEAD BONE's only)
        if (strncmp(e.key, "Follow", 6) == 0)
            return kPositionalMove == 2;
        return true;
    }
    // ADJUST ANIMATION FOR (2026-12-23: "Animation Damping"): only the selected part's rows ("HbAnim<part>..."), in the head bone
    // profile.
    if (strncmp(e.key, "HbAnim", 6) == 0 && e.key[6] >= '0' && e.key[6] <= '9')
        return kViewProfile == 3 && atoi(e.key + 6) == kHbAnimEdit;
    // BODY SLOTS: only the selected slot's rows ("Slot<n>..."); the pouch's action is the magazine, not a pad action.
    // (2026-12-14) The gun's boxes (per weapon): their rows with their entry in the selector.
    if (strncmp(e.key, "AttachLock", 10) == 0)
        return false; // (MOVABLE ATTACHMENTS: the locks are drawn inline on their axis rows; these rows only save them)
    if (strncmp(e.key, "Attach", 6) == 0 && e.key[6] >= '0' && e.key[6] <= '9')
        return e.key[6] - '0' == kAttachEdit; // (MOVABLE ATTACHMENTS: the selected one's rows)
    if (strncmp(e.key, "MagBox", 6) == 0)
        return kSlotEdit == kSlotEditMag;
    if (strncmp(e.key, "GripBox", 7) == 0)
        return kSlotEdit == kSlotEditGrip;
    if (strncmp(e.key, "MechBox", 7) == 0) // (2026-12-24: the selected mechanism box's rows)
        return kSlotEdit == kSlotEditMech0 + (e.key[7] - '0');
    if (strncmp(e.key, "AttachBox", 9) == 0) // (2026-12-24: the selected attachment box's rows)
        return kSlotEdit == kSlotEditAttach0 + (e.key[9] - '0');
    if (strncmp(e.key, "Slot", 4) == 0 && e.key[4] >= '0' && e.key[4] <= '9')
    {
        // (2026-12-15 batch 2: the slot number parsed whole -- "Slot10Right" was read as slot 1 by the old one-digit parse.)
        const int slot = atoi(e.key + 4);
        if (slot != kSlotEdit || slot < 0 || slot >= kSlotCount)
            return false;
        const bool customRow = strstr(e.key, "GameId") != nullptr || strstr(e.key, "GameHold") != nullptr;
        // The pouch's action is the magazine: no action row, no custom id rows (SLOT GAME ACTIONS).
        if (slot == kSlotPouch && (strstr(e.key, "Action") || customRow))
            return false;
        // SLOT GAME ACTIONS: the custom id rows only with this slot's action at "Custom game action id".
        if (customRow)
            return kSlotAction[slot] == kSlotActionCustom;
        return true;
    }
    // STOWED PRIMARY (settings.h): its offset rows only while it is on.
    if (strncmp(e.key, "StowPrimary", 11) == 0 && strcmp(e.key, "StowPrimaryFront") != 0)
        return kStowPrimaryFront;
    // NVG GRAB (settings.h, 2026-12-15 batch 3): its rows only while it is on; "Goggles on =" only in On / off (before the
    // Weapons column's "return true" below).
    // (2026-12-23, DASHBOARD REORGANISED; user: "Make the NVG settings appear only when the NVG grip box is selected in Grip Slots":
    // every NVG grab row, its on / off too, only with "NVG grab box" picked in the slot selector.)
    if (strncmp(e.key, "NvgGrab", 7) == 0)
        return kSlotEdit == kSlotEditNvg &&
               (strcmp(e.key, "NvgGrab") == 0 || (kNvgGrab && (strcmp(e.key, "NvgGrabOnMode") != 0 || kNvgGrabMode == 0)));
    // STATIC SECONDARY GRIP (settings.h), "Gunstock Calibration" since 2026-12-23 (user: "Hide its settings when it is toggled
    // off"): its two toggles (this gun, every gun) always; the calibration button and every other row only with either on. (Before:
    // the button always and the rows once calibrated too.)
    if (strcmp(e.group, "Gunstock Calibration") == 0)
        return strcmp(e.key, "StaticGrip") == 0 || strcmp(e.key, "StaticGripAll") == 0 || kStaticGrip || kStaticGripAll;
    // WEAPON FEEL (settings.h, 2026-12-24): its rows only while it is on; the vibration's two rows only with vibration above 0. (The
    // per-weapon scales in "Weapon profile" stay shown: they are that group's rows.)
    if (strcmp(e.group, "Weapon feel") == 0 && strcmp(e.key, "WeaponFeel") != 0)
    {
        if (!kWeaponFeel)
            return false;
        if (strcmp(e.key, "WeaponFeelHapticsVia") == 0 || strcmp(e.key, "WeaponFeelHapticReload") == 0)
            return kWeaponFeelHaptics > 0.0f;
        return true;
    }
    // VR HUD (settings.h, 2026-12-16): its rows only while it is on; each panel's tuning rows only with that panel on.
    // (2026-12-23: the group is "InGame Hud Screens", in the Technical column.)
    if (strcmp(e.group, "InGame Hud Screens") == 0 && strcmp(e.key, "VrHud") != 0)
    {
        if (!kVrHud)
            return false;
        // COMPASS SWIPE (2026-12-17): the quick-grip time is shared by the wrist screen's page swap and the compass swipe -- shown
        // with either on; the swipe's tuning rows only with it on. (Before the VrHudCompass / VrHudWrist prefix rules below.)
        if (strcmp(e.key, "VrHudWristGrabTapSec") == 0)
            return (kVrHudWrist && kVrHudWristGrab) || (kVrHudCompass && kVrHudCompassGrab);
        if (strncmp(e.key, "VrHudCompassGrab", 16) == 0 && strcmp(e.key, "VrHudCompassGrab") != 0)
            return kVrHudCompass && kVrHudCompassGrab;
        if (strncmp(e.key, "VrHudPrompt", 11) == 0 && strcmp(e.key, "VrHudPrompts") != 0)
            return kVrHudPrompts;
        if (strncmp(e.key, "VrHudAmmo", 9) == 0 && strcmp(e.key, "VrHudAmmo") != 0)
            return kVrHudAmmo != 0;
        if ((strncmp(e.key, "VrHudCompass", 12) == 0 && strcmp(e.key, "VrHudCompass") != 0) || strncmp(e.key, "VrHudWatch", 10) == 0)
            return kVrHudCompass;
        // MARKER CATEGORIES (2026-12-16 evening): with the compass or the wrist screen's Markers page (both use them).
        // (2026-12-23, GAME HUD SCREENS: in that mode the Markers page is the game HUD cycle's last one)
        // (VULKAN HOST, 2026-12-30: the mode in force, VrHudGameHudOn -- the game HUD screens are masked in GRB_vulkan.exe; 2026-12-31,
        // VULKAN HUD CAPTURE: only until vkhudcap.cpp's capture is ready)
        if (strncmp(e.key, "VrHudMarkers", 12) == 0)
            return kVrHudCompass || (kVrHudWrist && (VrHudGameHudOn() ? kVrHudGameHudPageOn[7] : kVrHudWristPageOn[2]));
        // GAME HUD SCREENS + PHONE SCREEN (2026-12-23): with the wrist screen; the game HUD's rows with it on, the mod's own page rows
        // only with it off (they are its fallback); the phone's offsets with the phone on.
        if (strncmp(e.key, "VrHudGameHud", 12) == 0)
            return kVrHudWrist && (strcmp(e.key, "VrHudGameHud") == 0 || VrHudGameHudOn()); // (VULKAN HOST, 2026-12-31: shown -- vkhudcap.cpp; Msaa / FirstDraw hidden above)
        if (strncmp(e.key, "PhoneScreen", 11) == 0)
            return kVrHudWrist && (strcmp(e.key, "PhoneScreen") == 0 || kPhoneScreen);
        if (strncmp(e.key, "VrHudWristPage", 14) == 0)
            return kVrHudWrist && !VrHudGameHudOn(); // (VULKAN HOST: the mod's own pages are the wrist screen there until vkhudcap.cpp is ready)
        // CHEST ATAK (2026-12-30): its rows only with the screen worn on the chest ("look down past" only with "deploy by looking down"
        // on); there the wrist-only rows (the wrist offsets / turn / tilt / roll, "only when looked at", "Phone follows the forearm")
        // are hidden -- kept as set for the wrist. (Before the VrHudWrist prefix rule below.)
        if (strncmp(e.key, "VrHudChest", 10) == 0)
            return kVrHudWrist && kVrHudWristPlace == 1 && (strcmp(e.key, "VrHudChestPitchDeg") != 0 || kVrHudChestLook);
        if (kVrHudWristPlace == 1 &&
            (strcmp(e.key, "VrHudWristRightCm") == 0 || strcmp(e.key, "VrHudWristUpCm") == 0 || strcmp(e.key, "VrHudWristBackCm") == 0 ||
             strcmp(e.key, "VrHudWristYawDeg") == 0 || strcmp(e.key, "VrHudWristTiltDeg") == 0 || strcmp(e.key, "VrHudWristRollDeg") == 0 ||
             strcmp(e.key, "VrHudWristLook") == 0 || strcmp(e.key, "PhoneForearmTwist") == 0))
            return false;
        // WRIST SCREEN (2026-12-16): its rows only while it is on; the page swap's tuning rows only with "Page swap" on.
        // (2026-12-30, CHEST ATAK: the box rows -- past the edges, depth, interaction radius, priority -- also with the chest mount's
        // grip on, which uses them; HINGE BY HAND, 2026-12-30: or the hinge by hand, whose mount / screen boxes use them too)
        if (strncmp(e.key, "VrHudWrist", 10) == 0 && strcmp(e.key, "VrHudWrist") != 0)
        {
            const bool chestBoxRow = kVrHudWristPlace == 1 && (kVrHudChestHinge || kVrHudChestGrip) &&
                                     (strcmp(e.key, "VrHudWristGrabMarginCm") == 0 || strcmp(e.key, "VrHudWristGrabDepthCm") == 0 ||
                                      strcmp(e.key, "VrHudWristGrabRadiusCm") == 0 || strcmp(e.key, "VrHudWristGrabPriority") == 0);
            return kVrHudWrist && (strncmp(e.key, "VrHudWristGrab", 14) != 0 || strcmp(e.key, "VrHudWristGrab") == 0 || kVrHudWristGrab || chestBoxRow);
        }
        return true;
    }
    if (e.column != Column::Body)
        return true;
    const int p = kViewProfile;
    auto is = [&](const char* k) { return strcmp(e.key, k) == 0; };
    if (is("FirstPerson"))
        return false; // every profile fixes it
    // USING ITEMS: ARMS TO THE GAME (2026-12-15 batch 3): first person only (masked in Third Person, like the first-person switches).
    if (p == 0 && (strncmp(e.key, "HandoffUseArms", 14) == 0 || is("AutoPickupNoAnim"))) // (2026-12-23: AUTO PICKUPS too)
        return false;
    // SEAT ZERO (2026-12-15 batch 3): FIRST PERSON HEAD BONE's seat frame only (stereo.cpp SEAT FORWARD) -- before the GlobalBodyRow
    // rules below, which would show it everywhere.
    if (p != 3 && (is("SeatZeroYaw") || is("SeatTurnSeconds") || is("SeatViewPitchDeg") || is("SeatNeckAnimPct")))
        return false;
    // HEAD MESH HIDE (settings.h, 2026-12-15 review): its rows in the first-person profiles only (Third Person: Off, masked);
    // "Unsure pieces" with "Hide head, keep accessories"; the selector rows with the Head setting on -- drawn = the dashboard
    // is open: the selected piece blinks (game.cpp). With it on, the head pieces' own buttons (Glasses 0, Head .. Facial
    // hair 2-11) are hidden: the classes decide (Neckwear, 1, and the body's buttons stay).
    if (strncmp(e.key, "MeshHead", 8) == 0)
    {
        const bool shown = p != 0 && (is("MeshHead") || (kMeshHeadMode != 0 && (!is("MeshHeadUnsure") || kMeshHeadMode == 1)));
        if (shown && is("MeshHeadPiece"))
            gMeshPieceRowSeenAt = GetTickCount64();
        return shown;
    }
    if (p != 0 && kMeshHeadMode != 0 && strncmp(e.key, "MeshShown", 9) == 0 && e.key[9] >= '0' && e.key[9] <= '9')
    {
        const int slot = atoi(e.key + 9);
        if (slot == 0 || (slot >= 2 && slot <= 11))
            return false;
    }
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
    // (2026-12-23, DASHBOARD REORGANISED: "Skeleton" is "Skeleton IK" -- its lean rows returned above, shown in Third Person too;
    // "Arm IK" is inside "Hands"; the "First person" group is gone and its No auto cover shows in Third Person too, user: "allow it
    // for both first person or third person".)
    if (p == 0 && (strcmp(e.group, "Skeleton IK") == 0 || strcmp(e.group, "Preserve Animation For:") == 0 || strcmp(e.group, "Head look") == 0 ||
                   strcmp(e.group, "Body") == 0 || strcmp(e.group, "Hands") == 0))
        return false;
    // (2026-12-23: by key -- the "Head bone IK" and "Adjust animation for:" groups are gone: their rows are "Skeleton IK" and
    // "Animation Damping" now. "HeadBoneIk", every "Hb..." key, every "RealCrouch..." key.)
    const bool headBoneRow = strncmp(e.key, "HeadBoneEye", 11) == 0 || is("HeadBoneIk") || strncmp(e.key, "Hb", 2) == 0 ||
                             strncmp(e.key, "RealCrouch", 10) == 0;
    // REAL CROUCH (settings.h kRealCrouch, 2026-12-15 batch 2): its tuning rows only while it is on -- before the head bone
    // rows' own "shown" below, which would show them all.
    if (strncmp(e.key, "RealCrouch", 10) == 0 && !is("RealCrouch") && !kRealCrouch)
        return false;
    if (p != 3)
        return !headBoneRow;
    if (headBoneRow || is("ViewProfile") || is("RecenterStanding") || is("RecenterOnMenuExit"))
        return true;
    // (2026-12-12: the arm IK, hands, shoulder offsets and the Shooter Stance too)
    return strcmp(e.group, "Hide body meshes") == 0 || strcmp(e.group, "Skeleton tools") == 0 || GlobalBodyRow(e) ||
           strcmp(e.group, "Hands") == 0 || strstr(e.key, "Shoulder") != nullptr || is("ShooterStance") ||
           // (SHOOTER STANCE YIELD, 2026-12-30: with the stance; its hold and its full-body moves only while the yield is on)
           (kShooterStance && is("ShooterYield")) || (kShooterStance && kShooterYield && (is("ShooterYieldHoldS") || is("ShooterYieldMoves"))) ||
           // (HEAD DIRECTION: the chest / legs / hips facing settings it uses)
           is("LegsFaceLimitDeg") || is("BodyTurnSeconds") || is("BodyTurnCurve") || is("BodySplitHips") || is("ChestTurnSeconds") ||
           is("ChestTurnLimitDeg");
}

void Adjust(int i, int steps)
{
    if (i < 0 || i >= kEntryCount)
        return;
    const Entry& e = kEntries[i];
    // RELOAD SOUNDS (2026-12-25): PLAY and a new step go to the game thread (game.cpp ReloadSoundsFrame), which owns the rows' values
    // (the gun's learnt profile) -- nothing set or saved here.
    if (strncmp(e.key, "ReloadSound", 11) == 0)
    {
        if (strcmp(e.key, "ReloadSoundPlay") == 0)
            g_reloadSoundPlay.store(true);
        else if (strcmp(e.key, "ReloadSoundPick") == 0 && gReloadSoundCount > 0)
        {
            const int n = gReloadSoundCount;
            kReloadSoundPick = ((kReloadSoundPick - 1 + steps) % n + n) % n + 1; // (wrapping over the gun's sounds)
        }
        else if (strcmp(e.key, "ReloadSoundStep") == 0)
        {
            const int n = 11;
            g_reloadSoundEdit.store(((kReloadSoundStep + steps) % n + n) % n + 1);
        }
        return;
    }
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
        if (strcmp(e.key, "RefreshTerrainTiles") == 0)
            g_terrainRefreshButton.store(true);
        if (strcmp(e.key, "ForgetBackdrop") == 0)
            g_forgetBackdropButton.store(true); // (FORGET THE CONVERSATION BACKDROP, hudeye.cpp)
        if (strcmp(e.key, "WriteInputBindings") == 0)
            g_inputBindingsButton.store(true); // (WRITE INPUT BINDINGS, game.cpp: the game thread collects, a worker writes)
        if (strcmp(e.key, "StaticGripCalibrate") == 0)
            g_staticGripCalButton.store(true); // (STATIC SECONDARY GRIP: IkFrame arms a 30 s window and writes the rows)
        if (strcmp(e.key, "ReloadMechLearn") == 0)
            g_reloadLearnButton.store(true); // (RELOAD LEARN, 2026-12-24: IkFrame arms it -- a second press disarms)
        // VR HUD (2026-12-16): the report (vrhud.cpp's thread), the dumps and the compass steps (hudsrc.cpp, game thread).
        if (strcmp(e.key, "WriteVrHudReport") == 0)
            g_vrHudReportButton.store(true);
        if (strcmp(e.key, "WriteMarkerList") == 0)
            g_markerListButton.store(true);
        if (strcmp(e.key, "WriteHudOptions") == 0)
            g_hudOptionsButton.store(true);
        if (strcmp(e.key, "WritePromptSources") == 0)
            g_promptSourcesButton.store(true);
        if (strcmp(e.key, "VrHudCompassNext") == 0)
            g_compassStep.fetch_add(1);
        if (strcmp(e.key, "VrHudCompassPrev") == 0)
            g_compassStep.fetch_sub(1);
        // WRIST SCREEN (2026-12-16): the page steps (vrhud.cpp's thread), the discovery dumps (hudsrc.cpp, game thread).
        if (strcmp(e.key, "VrHudWristNext") == 0)
            g_wristPageStep.fetch_add(1);
        if (strcmp(e.key, "VrHudWristPrev") == 0)
            g_wristPageStep.fetch_sub(1);
        if (strcmp(e.key, "WriteHudStore") == 0)
            g_hudStoreButton.store(true);
        if (strcmp(e.key, "WriteInventory") == 0)
            g_inventoryButton.store(true);
        if (strcmp(e.key, "PhoenixCensus") == 0)
            g_phoenixCensusButton.store(true); // (PHOENIX HUD CENSUS, 2026-12-23)
        if (strcmp(e.key, "PhoenixCensusDelayed") == 0)
            g_phoenixCensusDelayButton.store(true); // (2026-12-23, DELAYED CENSUS)
        if (strcmp(e.key, "VkCensus") == 0)
            g_vkCensusButton.store(true); // (VULKAN FRAME CENSUS, 2026-12-30: vkcore.cpp, the present thread)
        if (strcmp(e.key, "VkCensusDelayed") == 0)
            g_vkCensusDelayButton.store(true);
        // PHONE WATCH + HAND ITEM BROWSER (phonewatch.cpp, 2026-12-19): its buttons, taken by the game thread.
        if (strcmp(e.key, "PhoneWatchArm") == 0)
            g_phoneButtons.fetch_or(kPhoneBtnArm);
        if (strcmp(e.key, "PhoneT1") == 0)
            g_phoneButtons.fetch_or(kPhoneBtnT1);
        if (strcmp(e.key, "PhoneT2") == 0)
            g_phoneButtons.fetch_or(kPhoneBtnT2);
        if (strcmp(e.key, "PhoneT3") == 0)
            g_phoneButtons.fetch_or(kPhoneBtnT3);
        if (strcmp(e.key, "PhoneT4") == 0)
            g_phoneButtons.fetch_or(kPhoneBtnT4);
        if (strcmp(e.key, "WriteHandItems") == 0)
            g_phoneButtons.fetch_or(kPhoneBtnList);
        if (strcmp(e.key, "PhoneWatchV2") == 0)
            g_phoneButtons.fetch_or(kPhoneBtnV2); // (PHONE WATCH V2, 2026-12-23)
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
                ApplyVehicle(g_vehicleKey); // (the default; DRONE PROFILE: the drone's -- Type and Controls Auto, VehicleBase)
                VehicleProfileNote();
            }
            BPVR_LOG("dashboard: %s %llX back to the default profile", g_vehicleKey == kDroneVehicleKey ? "the drone, key" : "vehicle", g_vehicleKey);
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
        if (strcmp(e.key, "ItemReset") == 0) // (ITEM PROFILES, 2026-12-24)
        {
            {
                std::lock_guard<std::mutex> lock(g_saveMutex);
                g_items.erase(g_itemKey);
                ApplyItem(g_itemKey); // (the default)
                ItemNote();
            }
            BPVR_LOG("dashboard: item %llX back to the default profile", g_itemKey);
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
    // HAND ITEM BROWSER (phonewatch.cpp, 2026-12-19): the item number wraps at the scan's live count (0 = none), not the row's
    // maximum; a live selector, not saved. (No list yet: 0 <-> 1, and 1 starts the scan.)
    if (strcmp(e.key, "HandItem") == 0 && (steps != kStepLock && steps != kStepReset))
    {
        const int span = std::max(1, static_cast<int>(gHandItemCount)) + 1;
        kHandItem = (((kHandItem + steps) % span) + span) % span;
        BPVR_LOG("dashboard: %s = %d (of %d)", e.label, kHandItem, span - 1);
        return;
    }
    if (e.kind == Kind::Choice)
    {
        if (strncmp(e.key, "MeshHeadPiece", 13) == 0)
        {
            AdjustHeadPiece(e, steps); // (HEAD MESH HIDE: the live selector and its override)
            return;
        }
        // Wraps around. The view profile: the old one's values kept, the new one's put in.
        const int lo = static_cast<int>(e.min), count = static_cast<int>(e.max) - lo + 1;
        const int cur = *static_cast<int*>(e.value);
        int next = lo + (((cur - lo + steps) % count) + count) % count;
        // (2026-12-15 batch 3, ATTACHMENT ACTIONS: an empty name is a reserved value -- "Action on grip" keeps room below its
        // fixed grip-slot offset -- stepped over in the direction of the step.)
        // (batch 3 review L1: only the "Action on grip" rows -- the reticle and head-piece selectors fill their names live, and an
        // empty one there is a real value not loaded yet.)
        const size_t keyLen = strlen(e.key);
        // (2026-12-20, frame-sequential merged to master: "Stereo method"'s removed "two images" (1) has an empty name -- stepped over)
        // (2026-12-23, user: "Get rid of the other first person view modes": "View profile"'s removed 1 / 2 too)
        const bool skipEmpty = (strncmp(e.key, "Attach", 6) == 0 && keyLen > 6 && strcmp(e.key + keyLen - 6, "Action") == 0) ||
                               strcmp(e.key, "StereoMethod") == 0 || strcmp(e.key, "ViewProfile") == 0;
        for (int guard = 0; skipEmpty && e.choices && steps != 0 && guard < count && (!e.choices[next - lo] || !*e.choices[next - lo]); ++guard)
            next = lo + (((next - lo + (steps > 0 ? 1 : -1)) % count) + count) % count;
        if (strcmp(e.key, "ViewProfile") == 0)
        {
            std::lock_guard<std::mutex> lock(g_saveMutex); // (the capture, switch and apply as one, against Save)
            CaptureProfile(cur);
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
        // (2026-12-23: an inline on / off -- Entry::lockIsToggle -- logs as one)
        BPVR_LOG("dashboard: %s %s", e.label, e.lockIsToggle ? (*e.lock ? "on" : "off") : (*e.lock ? "locked" : "unlocked"));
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
    if (e.kind == Kind::Int && strncmp(e.key, "Slot", 4) == 0 && strstr(e.key, "GameId"))
    {
        RefreshSlotGameIdNotes(); // (SLOT GAME ACTIONS: the id's hex in its note)
        BPVR_LOG("dashboard: %s (slot %d) = %d = 0x%03X", e.label, atoi(e.key + 4), static_cast<int>(ValueOf(e)), static_cast<unsigned>(ValueOf(e)));
    }
    else
        BPVR_LOG("dashboard: %s = %.*f", e.label, e.kind == Kind::Float ? e.decimals : 0, ValueOf(e));
    Save();
}

void Load()
{
    for (int p = 0; p < kViewProfileCount; ++p)
        CaptureProfile(p); // (the code defaults under any key a saved profile lacks)
    bool seen[kViewProfileCount] = {}, seenUser[kViewProfileCount] = {}, haveProfileKey = false, legacyCustomAds = false;
    bool userAlternatingEye = false; // (2026-12-20: the user's file had AlternatingEye=1 -- MigrateStereoMethod)
    std::vector<std::pair<unsigned, std::pair<int, float>>> weaponLines;
    std::vector<std::pair<unsigned long long, std::pair<int, float>>> opticLines; // (OPTIC PROFILES)
    std::vector<std::pair<unsigned long long, std::pair<int, float>>> vehicleLines; // (VEHICLE PROFILES)
    std::vector<std::pair<unsigned long long, std::pair<int, float>>> nvgLines; // (NVG PROFILES)
    std::vector<std::pair<unsigned long long, std::pair<int, float>>> itemLines; // (ITEM PROFILES, 2026-12-24)
    g_opticDefault.clear();
    g_optics.clear();
    g_opticKey = 0;
    g_itemDefault.clear();
    g_items.clear();
    g_itemKey = 0;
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
        // "I<item key>.<key>": a usable item's own profile value (ITEM PROFILES, 2026-12-24).
        if (line[0] == 'I' && strlen(line) > 18 && line[17] == '.')
        {
            const unsigned long long key = strtoull(std::string(line + 1, 16).c_str(), nullptr, 16);
            const int i = EntryIndex(line + 18);
            if (key && i >= 0 && PerItem(kEntries[i]))
            {
                const Entry& e = kEntries[i];
                itemLines.push_back({key, {i, v < e.min ? e.min : (v > e.max ? e.max : v)}});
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
        // "MeshPiece.<piece id>=<0 auto / 1 show / 2 hide>": a HEAD MESH HIDE per-piece override (2026-12-15; all profiles).
        if (strncmp(line, "MeshPiece.", 10) == 0)
        {
            const unsigned long long id = strtoull(line + 10, nullptr, 16);
            const int o = static_cast<int>(std::lround(v));
            if (id)
            {
                std::lock_guard<std::mutex> lock(g_saveMutex);
                if (o == 1 || o == 2)
                    g_meshPieceOverrides[id] = o;
                else
                    g_meshPieceOverrides.erase(id);
                g_meshPieceGen.fetch_add(1);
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
        // (2026-12-20, frame-sequential merged to master: the removed two-view AER rows -- the user's AlternatingEye is kept for
        // MigrateStereoMethod below; AerInVehicles is dropped)
        if (strcmp(line, "AlternatingEye") == 0)
        {
            if (user)
                userAlternatingEye = v != 0.0f;
            return;
        }
        if (strcmp(line, "AerInVehicles") == 0)
            return;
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
        BPVR_LOG("settings: no bpvr_settings.ini yet, using the built-in defaults (2026-12-23b)");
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
    // VIEW PROFILES TRIMMED (2026-12-23, user: "Get rid of the other first person view modes"; settings.h kViewProfileNames): a
    // removed profile (First Person Immersive 1, First Person Smoothed 2) or one out of range becomes First Person Head Bone. Its
    // saved P1. / P2. values stay in the ini, unused.
    if (kViewProfile < 0 || kViewProfile >= kViewProfileCount || !*kViewProfileNames[kViewProfile])
    {
        const int was = kViewProfile;
        kViewProfile = kViewProfileHeadBone;
        BPVR_LOG("settings: ViewProfile=%d (%s, removed) -> %d (%s)", was,
                 was == 1 ? "First Person Immersive" : was == 2 ? "First Person Smoothed" : "out of range", kViewProfile,
                 kViewProfileNames[kViewProfile]);
    }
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
    // ITEM PROFILES (2026-12-24): the same, per usable item.
    g_itemDefault = ItemNow();
    for (const auto& o : itemLines)
    {
        auto it = g_items.find(o.first);
        if (it == g_items.end())
            it = g_items.emplace(o.first, g_itemDefault).first;
        it->second[o.second.first] = o.second.second;
    }
    ItemNote();
    // VEHICLE PROFILES: the same, per vehicle.
    g_vehicleDefault = VehicleNow();
    for (const auto& o : vehicleLines)
    {
        auto it = g_vehicles.find(o.first);
        if (it == g_vehicles.end())
            it = g_vehicles.emplace(o.first, VehicleBase(o.first)).first; // (DRONE PROFILE: the drone's lines over its own base)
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
    RefreshSlotGameIdNotes(); // (SLOT GAME ACTIONS: the custom ids' hex notes)
    // MIGRATE STEREO METHOD (2026-12-20, frame-sequential merged to master; user: "I would like to remove the two view AER and the two
    // image (experimental), and merge in the sequential frame rendering to master"; settings.h kStereoMethod). Before the latch below,
    // so a migrated session gets frame-sequential's window-size buffer from this launch. The ini is rewritten at the next dashboard
    // change (Save writes no AlternatingEye any more).
    {
        const int was = kStereoMethod;
        if (kStereoMethod == 1)
        {
            // two images (removed): it never ran with AER on (one view), so AlternatingEye=1 there meant AER.
            kStereoMethod = userAlternatingEye ? kStereoMethodFrameSeq : 0;
            BPVR_LOG("settings: StereoMethod=1 (two images, removed) -> %d (%s)", kStereoMethod,
                     kStereoMethodNames[kStereoMethod]);
        }
        else if (kStereoMethod == 0 && userAlternatingEye)
        {
            kStereoMethod = kStereoMethodFrameSeq;
            BPVR_LOG("settings: AlternatingEye=1 -> AER (frame-sequential, one eye a frame; StereoMethod %d -> %d: the two-view AER is removed)",
                     was, kStereoMethod);
        }
        else if (userAlternatingEye)
            BPVR_LOG("settings: AlternatingEye=1 ignored (removed): StereoMethod %d (%s) kept", kStereoMethod,
                     kStereoMethodNames[std::clamp(kStereoMethod, 0, 3)]);
    }
    // FRAME-SEQUENTIAL (settings.h, 2026-12-19; user: "... two render targets, one for each eye, at the game's native 4k resolution"):
    // with Stereo method 2 loaded the render scale isn't applied -- the swap chain stays at the window's size (no CreateSwapChain /
    // window-rect hooks, hooks.cpp). Latched like the scale itself: the method's effect on the buffer applies from the launch it is
    // loaded at; a live switch keeps the session's buffer.
    gActiveStereoMethod = (kStereoMethod == 0 || kStereoMethod == kStereoMethodFrameSeq || kStereoMethod == kStereoMethodFrameSeqBoth) ? kStereoMethod : 0;
    // VULKAN HOST (settings.h VulkanHost, feature/vulkan 2026-12-30; module_gating.md 2.4): "Stereo" (3) is latched as AER (2) there --
    // its right eye is found among Direct3D 11 textures -- and every AER-keyed subsystem (AerOn, FrameSeqWanted, the eye-sized buffer)
    // follows the latch. kStereoMethod keeps the user's value (saved as it is; back in GRB.exe it is "Stereo" again). The method row's
    // note says what this build runs (stereo.cpp's set-up note adds the eye size).
    if (VulkanHost())
    {
        const int asked = gActiveStereoMethod;
        gActiveStereoMethod = StereoMethodForHost(gActiveStereoMethod);
        snprintf(gStereoMethodNote, sizeof(gStereoMethodNote), "Vulkan build: AER only; the Direct3D 11 features are off");
        if (asked != gActiveStereoMethod)
            BPVR_LOG("settings: Stereo method %s runs as %s in the Vulkan build (its right eye is found among Direct3D 11 textures); the "
                     "setting itself is kept",
                     kStereoMethodNames[std::clamp(asked, 0, kStereoMethodFrameSeqBoth)],
                     kStereoMethodNames[std::clamp(gActiveStereoMethod, 0, kStereoMethodFrameSeqBoth)]);
    }
    // (2026-12-23, RESOLUTION FROM STEAMVR'S REQUEST, settings.h: the swap chain's size is no longer worked out here -- hooks.cpp
    // LatchBufferSize sizes it from SteamVR's per-eye request when the swap chain is made, latched for the session. Before:
    // gActiveRenderScale = the render scale, and frame-sequential's gFseqScaleX / Y = width x scale / 2, height x scale -- both are
    // now only the fallback, in hooks.cpp.)
    BPVR_LOG("settings: %d loaded from bpvr_settings.ini over the built-in defaults (2026-12-23b) (resolution from SteamVR's per-eye request; "
             "render scale %.2f only as the fallback%s); view profile %d %s", loaded, kRenderScale,
             FrameSeqWanted() ? (FrameSeqBothWanted() ? ", Stereo method Stereo: one eye a buffer, both every frame"
                                                      : ", Stereo method AER: one eye a buffer, one eye a frame")
                              : ", Stereo method Splitscreen Stereo: both eyes side by side",
             kViewProfile, kViewProfileNames[kViewProfile]);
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
    int flagOnly = -1; // (review stereo-input[2], below: the profile picked by hand, when only the flag ended here)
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
            gUserMeshHeadMode = FirstPersonFeatures() ? kMeshHeadMode : 0; // (HEAD MESH HIDE, 2026-12-15: the user's own Head setting)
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
        // (2026-12-23, review stereo-input[2]: a View profile picked by hand while a temporary one was in force ended it there --
        // Adjust sets g_userProfile = -1, the pick stays -- so nothing came back here and gTemporaryProfile stayed set after the
        // drone / conversation / cutscene: steering, the view steer, Head Bone IK, Body Follows and the lean fixes off until the
        // next scene, for good if the pick was Third Person. The temporary handling is over now whichever way: the flag goes too.)
        else if (gTemporaryProfile)
        {
            gTemporaryProfile = false;
            flagOnly = kViewProfile;
        }
        // (2026-12-14, the review: applied under the lock too -- Save, now on its own thread, captures the live values
        // into kViewProfile's slot, which would otherwise catch the old profile's values under the new profile's name.)
        if (apply >= 0)
        {
            ApplyProfile(apply);
            gTemporaryProfile = p >= 0;
        }
    }
    if (flagOnly >= 0 && flagOnly < kViewProfileCount)
        BPVR_LOG("view profile: the temporary profile's handling is over (a profile was picked by hand meanwhile: %s stays)", kViewProfileNames[flagOnly]);
    if (apply < 0)
        return;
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

// ITEM PROFILES (2026-12-24): the usable item in use (game thread, game.cpp actionwatch ITEM WATCH, once its key is known). The last
// item's profile stays active after its use, so its rows can be edited between uses.
void SetActiveItem(unsigned long long key)
{
    std::lock_guard<std::mutex> lock(g_saveMutex);
    if (key == g_itemKey && !g_itemDefault.empty())
        return;
    CaptureItem();
    g_itemKey = key;
    ApplyItem(key);
    ItemNote();
    BPVR_LOG("item profile: item %llX (%s)", key, !key ? "none: the default" : g_items.count(key) ? "its own profile" : "the default");
}
unsigned long long ActiveItemKey()
{
    std::lock_guard<std::mutex> lock(g_saveMutex);
    return g_itemKey;
}

// VEHICLE PROFILES: the vehicle the player sits in (game thread, on a change; 0 = none / unknown -> the default) -- or the drone
// (DRONE PROFILE, 2026-12-23: kDroneVehicleKey, vehicle.cpp Frame as it starts).
void SetActiveVehicle(unsigned long long key)
{
    std::lock_guard<std::mutex> lock(g_saveMutex);
    if (key == g_vehicleKey && !g_vehicleDefault.empty())
        return;
    CaptureVehicle();
    g_vehicleKey = key;
    ApplyVehicle(key);
    VehicleProfileNote();
    if (key == kDroneVehicleKey) // (DRONE PROFILE, settings.h)
        BPVR_LOG("vehicle profile: the drone, key %llX (%s)", key, g_vehicles.count(key) ? "its own profile" : "the default, Type and Controls Auto");
    else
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
bool ConsumeTerrainRefreshButton() { return g_terrainRefreshButton.exchange(false); }
bool ConsumeForgetBackdropButton() { return g_forgetBackdropButton.exchange(false); } // (2026-12-15, review HE-4)
bool ConsumeInputBindingsButton() { return g_inputBindingsButton.exchange(false); }   // (2026-12-15 batch 2)
bool ConsumeStaticGripCalibrateButton() { return g_staticGripCalButton.exchange(false); } // (STATIC SECONDARY GRIP, 2026-12-15 batch 2)
bool ConsumeReloadLearnButton() { return g_reloadLearnButton.exchange(false); }             // (RELOAD LEARN, 2026-12-24)
bool ConsumeReloadSoundPlay() { return g_reloadSoundPlay.exchange(false); } // (RELOAD SOUNDS, 2026-12-25)
int ConsumeReloadSoundEdit() { return g_reloadSoundEdit.exchange(0); }
bool ConsumeVrHudReportButton() { return g_vrHudReportButton.exchange(false); } // (VR HUD, 2026-12-16)
bool ConsumeMarkerListButton() { return g_markerListButton.exchange(false); }
bool ConsumeHudOptionsButton() { return g_hudOptionsButton.exchange(false); }
bool ConsumePromptSourcesButton() { return g_promptSourcesButton.exchange(false); } // (2026-12-16 third pass)
int ConsumeCompassStep() { return g_compassStep.exchange(0); }
int ConsumeWristPageStep() { return g_wristPageStep.exchange(0); } // (WRIST SCREEN, 2026-12-16)
bool ConsumeHudStoreButton() { return g_hudStoreButton.exchange(false); }
bool ConsumeInventoryButton() { return g_inventoryButton.exchange(false); }
bool ConsumePhoenixCensusButton() { return g_phoenixCensusButton.exchange(false); } // (PHOENIX HUD CENSUS, 2026-12-23)
bool ConsumePhoenixCensusDelayButton() { return g_phoenixCensusDelayButton.exchange(false); } // (2026-12-23, DELAYED CENSUS)
bool ConsumeVkCensusButton() { return g_vkCensusButton.exchange(false); } // (VULKAN FRAME CENSUS, 2026-12-30)
bool ConsumeVkCensusDelayButton() { return g_vkCensusDelayButton.exchange(false); }
// SLOT GAME ACTIONS (settings.h): each slot's custom id in hex for its row's note (the logs all use hex).
void RefreshSlotGameIdNotes()
{
    for (int i = 0; i < kSlotCount; ++i)
        snprintf(gSlotGameIdNote[i], sizeof(gSlotGameIdNote[i]), "= 0x%03X (hex)", static_cast<unsigned>(std::clamp(kSlotGameId[i], 0, kGameActionIds - 1)));
}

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
// SAVE OFF THE GAME THREAD (2026-12-14, user: hitches after deaths). SaveNow() is called from the game thread (the
// standing height at the recenter on leaving a menu, the auto standing height, an attachment let go), and Save()
// rewrites the whole ini -- every row and every weapon / optic / vehicle / NVG profile -- about 80 ms, twice at each
// return to stereo after a menu or a death (log: "stereo ON" -> "head base" 80 ms -> the next frame 80 ms). It now only
// wakes a saver thread; several requests before it runs are one save. (The dashboard already saves from its own thread.)
static std::mutex g_saverMutex;
static std::condition_variable g_saverCv;
static bool g_saveWanted = false;
void SaveNow()
{
    static std::once_flag once;
    std::call_once(once, [] {
        std::thread([] {
            for (;;)
            {
                {
                    std::unique_lock<std::mutex> lock(g_saverMutex);
                    g_saverCv.wait(lock, [] { return g_saveWanted; });
                    g_saveWanted = false;
                }
                Save();
            }
        }).detach();
    });
    {
        std::lock_guard<std::mutex> lock(g_saverMutex);
        g_saveWanted = true;
    }
    g_saverCv.notify_one();
}
bool ConsumeBoneListButton() { return g_boneListButton.exchange(false); }
bool BoneListPending() { return g_boneListButton.load(); }
bool ConsumeMeshListButton() { return g_meshListButton.exchange(false); }
// PHONE WATCH + HAND ITEM BROWSER (phonewatch.cpp, 2026-12-19): its buttons (kPhoneBtn* bits), taken by the game thread.
unsigned ConsumePhoneButtons() { return g_phoneButtons.exchange(0); }
bool PhoneButtonsPending() { return g_phoneButtons.load(std::memory_order_relaxed) != 0; }
// HEAD MESH HIDE: the per-piece overrides for the game thread (copied when the counter moves).
unsigned MeshPieceOverrideGeneration() { return g_meshPieceGen.load(); }
void CopyMeshPieceOverrides(std::vector<unsigned long long>* ids, std::vector<int>* values)
{
    std::lock_guard<std::mutex> lock(g_saveMutex);
    ids->clear();
    values->clear();
    for (const auto& o : g_meshPieceOverrides)
    {
        ids->push_back(o.first);
        values->push_back(o.second);
    }
}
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
    // (VULKAN HOST, verify round 2026-12-30, integration_review.md D4: the window mode the game is about to read -- after the pending
    // baseline above, which writes 1; a missing key reads as the game's own default, 2. Exclusive fullscreen keeps the window's size
    // there, as in DX11 (hooks.cpp VulkanBufferSize). GRB.exe: not read -- its swap chain's own windowed flag decides, as before.)
    if (VulkanHost())
        gGameWindowMode = static_cast<int>(GetPrivateProfileIntW(L"Display Settings", L"WindowMode", 2, path.c_str()));
    wchar_t current[64] = L"";
    GetPrivateProfileStringW(L"Quality And Performance", L"Supersampling", L"", current, 64, path.c_str());
    const float now = static_cast<float>(_wtof(current));
    // FLAT RESOLUTION (game.h) puts the game's value / render scale in while menus are up; if the game saved its
    // settings then, GRB.ini holds that value (0.50 at render scale 2.00) and the next stereo would start from it.
    // (2026-12-23: "Game supersampling" came back for one test and went again -- user: "At 1.0 render scale and 2.0 ss the image
    // looked worse than render scale 2.0 for the exact same performance". A value above 1.00 it left in GRB.ini is put back below.)
    // (2026-12-23, RESOLUTION FROM STEAMVR'S REQUEST: kept as is -- the menus' flat resolution that wrote 1 / render scale went
    // 2026-11-26, so this only catches an old GRB.ini; the ini's RenderScale is still what such a value was written with.)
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
// (2026-12-31, Beta 3: checked against configs/defaults-2026-12-31/GRB.ini -- the same but ClothSimulation 2.)
// (Values from configs/defaults-2026-12-18/GRB.ini: the user's graphics of 2026-12-18 -- user: "make my current settings
// the defaults in the dll and redeploy ... Including the baseline graphics". Before: configs/defaults-2026-12-10.)
constexpr GfxValue kGfxBaseline[] = {
    {L"Display Settings", L"WindowMode", L"1"}, // (windowed swap chain: render scale needs it, user 2026-12-07)
    {L"Display Settings", L"TemporalInjection", L"0"},
    {L"Display Settings", L"FogBlur", L"0"},
    {L"Quality And Performance", L"EnableAntiAliasing", L"1"},
    {L"Quality And Performance", L"UseSharpening", L"1"},
    {L"Quality And Performance", L"SharpenLevel", L"0.20000"},
    {L"Quality And Performance", L"Supersampling", L"1.00000"},
    {L"Quality And Performance", L"TextureQuality", L"4"},
    {L"Quality And Performance", L"AmbientOcclusion", L"1"},
    {L"Quality And Performance", L"LevelOfDetail", L"5"},
    {L"Quality And Performance", L"Anisotropy", L"4"},
    {L"Quality And Performance", L"TerrainQuality", L"5"},
    {L"Quality And Performance", L"GrassQuality", L"5"},
    {L"Quality And Performance", L"ScreenSpaceReflections", L"2"},
    {L"Quality And Performance", L"ShadowQuality", L"5"},
    {L"Quality And Performance", L"ScreenSpaceShadows", L"0"},
    {L"Quality And Performance", L"MotionBlur", L"0"},
    {L"Quality And Performance", L"Bloom", L"0"},
    {L"Quality And Performance", L"VolumetricFog", L"0"},
    {L"Quality And Performance", L"SubSurfaceScattering", L"0"},
    {L"Quality And Performance", L"LongRangeShadows", L"2"},
    {L"Quality And Performance", L"ClothSimulation", L"2"}, // (2026-12-31, Beta 3: configs/defaults-2026-12-31/GRB.ini; was 0)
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

// RESTART BANNER (settings.h): each thing this session holds latched that the dashboard now wants differently.
void RestartReasons(char* out, size_t size)
{
    if (!out || !size)
        return;
    out[0] = 0;
    auto add = [&](const char* what) {
        const size_t len = strlen(out);
        if (len + 1 < size)
            snprintf(out + len, size - len, "%s%s", len ? "; " : "", what);
    };
    char tmp[96];
    // (VULKAN HOST: as the method runs in this host -- a kept "Stereo" runs as AER there, nothing to restart for; GRB.exe: the value)
    if (StereoMethodForHost(kStereoMethod) != gActiveStereoMethod)
    {
        snprintf(tmp, sizeof(tmp), "Stereo method -> %s", kStereoMethodNames[std::clamp(kStereoMethod, 0, kStereoMethodFrameSeqBoth)]);
        add(tmp);
    }
    if (gResolutionRestart)
        add("SteamVR resolution changed");
    if (gGfxBaselineRestart)
        add("game graphics baseline applied");
    // (2026-12-24, live) The scope output's targets keep the size it was made at (stereo.cpp g_o3BuiltSize).
    if (const int built = gScopeRenderBuiltPx; built > 0 && built != ScopeRenderPixels())
    {
        snprintf(tmp, sizeof(tmp), "Scope render size -> %d px (now %d)", ScopeRenderPixels(), built);
        add(tmp);
    }
}

void ApplyGraphicsBaseline()
{
    gGfxBaselineRestart = true; // (RESTART BANNER)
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
