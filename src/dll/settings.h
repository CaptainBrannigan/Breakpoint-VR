#pragma once
#include <atomic> // (2026-12-31, VULKAN HUD CAPTURE: gVkHudCapReady)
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
// TWO IMAGES (2026-12-19; user: "Get started on the stereo branch, I'll worry about the performance comparisons"; earlier: "a
// generic addition of a second render call stereo, so that we can see if the game will perform better at 4k with 2 render calls
// than 1 call at 8k"; spec twoout/spec.md): how the two eyes are rendered. 0 = two views side by side in the main output (today's;
// nothing of the new path runs); 1 = the right eye's view alone in an off-screen output of our own (the engine's render-to-texture
// recipe, GRB.exe+513790), its image copied into the right half at Present. AER always uses one view. Applies at once: stereo is
// set up again at the next frame (as the AER switch). Names append-only.
// FRAME-SEQUENTIAL (2026-12-19; user: "Build it so the split screen call path is completely disabled and we get two render targets,
// one for each eye, at the game's native 4k resolution. There should be no element of the split screen code from the engine tainting
// the pipeline"; spec fseq/spec.md): 2 = one eye a frame in the game's own main view alone -- no second view, no viewport mode 4, no
// view rectangle, no second output -- each frame the whole back buffer (2026-12-23: SteamVR's per-eye size, RESOLUTION FROM STEAMVR'S
// REQUEST below; before, the window x Render scale), copied at Present into that eye's own texture, both submitted to SteamVR as two
// textures. It is one eye a frame, so AerOn() is true with it (every AER-keyed subsystem follows).
// FRAME-SEQUENTIAL, BOTH EYES PER FRAME (2026-12-20; user: "For frame sequential can you easily add both eyes rendered in the same
// frame? That was my original intention. But frame sequential AER performs better than two view AER by nearly 10 fps"): 3 = the
// main view renders the LEFT eye exactly as 2 does (the whole buffer, no mode 4, no rectangle, no second view in the main output)
// and the right eye's view renders alone in our off-screen output O2 (1's machinery, O2 the main buffer's size) -- both eyes every
// frame from one pose, submitted as two textures as 2 does. Not one eye a frame: AerOn() is false with it (unless it fell back to
// 2's one eye a frame because O2's image isn't usable: gFseqBothFallback). FrameSeqWanted() covers 2 and 3 (the window-size
// buffer, the main view's own modes and rectangle).
// MERGED TO MASTER (2026-12-20; user: "I would like to remove the two view AER and the two image (experimental), and merge in the
// sequential frame rendering to master"): 1 (two images) is REMOVED -- its name is empty, so the dashboard steps over it
// (settings.cpp Press), and a loaded 1 is mapped at Load (to 0, or to 2 when the ini had AlternatingEye=1: two images never ran
// with AER on). Indices stay as they were (append-only): 0 two views, 2 frame-sequential one eye a frame, 3 frame-sequential both
// eyes. The old two-view AER (the "Alternating-eye rendering" row, AlternatingEye) is gone too: AER now means 2 -- an ini with
// AlternatingEye=1 and StereoMethod 0 is moved to 2 at Load (settings.cpp MigrateStereoMethod).
inline int kStereoMethod = 0;
constexpr int kStereoMethodFrameSeq = 2;
constexpr int kStereoMethodFrameSeqBoth = 3;
// (2026-12-23, DASHBOARD REORGANISED; user: "frame sequential needs renaming to AER ... The single frame render should be called
// stereo and the two view should be called splitscreen stereo") Names only -- the values keep their meanings: 0 two views
// ("Splitscreen Stereo"), 2 frame-sequential one eye a frame ("AER"), 3 frame-sequential both eyes per frame ("Stereo").
inline const char* const kStereoMethodNames[4] = {"Splitscreen Stereo", "", "AER", "Stereo"};
// The dashboard's "AER" rows: shown while AER is the chosen method (the dashboard's value, so it can be set up before the restart
// that applies it) or in force (AerOn(), e.g. "Stereo" fallen back to one eye a frame). (settings.cpp EntryVisible)
inline bool AerChosen();
// STEREO METHOD LATCHED AT LAUNCH (2026-12-23, user: "Changing the render option crashed the game from character menu" -- a crash
// in the NVIDIA driver ~2 s after switching to frame-sequential in the character menu): every method needs its own swap-chain size,
// fixed at startup, so no live switch was ever valid. gActiveStereoMethod = kStereoMethod as loaded (settings.cpp Load); the
// dashboard's value applies from the next launch (the row's note says so). Everything below reads the latched value.
inline int gActiveStereoMethod = 0;
inline bool FrameSeqWanted() { return gActiveStereoMethod == kStereoMethodFrameSeq || gActiveStereoMethod == kStereoMethodFrameSeqBoth; }
inline bool FrameSeqBothWanted() { return gActiveStereoMethod == kStereoMethodFrameSeqBoth; }
// VULKAN HOST (feature/vulkan, 2026-12-30; analysis/vulkan/module_gating.md, entry_interception.md): this process is GRB_vulkan.exe,
// the game's own Vulkan renderer, with the mod entered as dinput8.dll (dllmain.cpp's role switch sets it once, in DllMain, before
// anything reads a setting; never changed). Only the engine-level mod runs there -- the frame callback, AER, head tracking, the
// camera steer, the IK / gun / shots, the virtual pad, the SteamVR worker, the VR HUD on its own device -- with vkhost.cpp's
// vulkan-1.dll detours handing the frames over. The Direct3D 11 layer (the DXGI Present / swap-chain hooks and every module only they
// feed: HUD per eye, sun tiles, motion vectors per eye, the AO frustum, the NVG lens cut, glass, thermal modes / own body, SMAA, VR
// sharpening, DLSS, VRS, frame synthesis, the scope view / render, the GPU read-back fixes, the game HUD capture, the GPU time log) is
// never installed (several are ported on vulkan-1.dll detours instead: vkcore.h and its feature ports -- 2026-12-30, the HUD per eye
// in vkhudeye.cpp, AER only). The settings engine-level code would still act on for nothing are MASKED where they are used, never
// written (the THIRD PERSON rule below: back in GRB.exe every value is the user's own): Stereo method "Stereo" runs as AER
// (StereoMethodForHost), the scope render, "Screens: the game's own HUD" (VrHudGameHudOn -- 2026-12-31: only until vkhudcap.cpp's
// capture is ready, gVkHudCapReady), the faked lens thermal, the headlight null
// skip and the reticle reader are off; the AER world-marker fix only with vkhudeye ready, in AER (2026-12-30, aermark.cpp); the
// dashboard hides the Direct3D 11 rows (settings.cpp EntryVisible).
inline bool gVulkanHost = false;
inline bool VulkanHost() { return gVulkanHost; }
// (VULKAN HOST, verify round 2026-12-30, integration_review.md D4) GRB.ini [Display Settings] WindowMode as the game reads it at launch:
// 0 windowed, 1 borderless, 2 exclusive fullscreen (the engine's display-mode apply vk+77B8E0: WS_OVERLAPPEDWINDOW / WS_POPUP / WS_POPUP +
// TOPMOST, render_size.md 1.7 -- the mapping inferred, not read live; its ini loader's default is 2, analysis/fs_ini_loader.txt). Read
// by PatchGameIni in DllMain, after the pending graphics baseline (which writes 1), in the Vulkan host only; -1 = not read (GRB.exe, or
// no GRB.ini under Documents). 2 keeps the window's size there (hooks.cpp VulkanBufferSize), as DX11's exclusive fullscreen does.
inline int gGameWindowMode = -1;
// The method a "Stereo method" value runs as in this host: in the Vulkan host "Stereo" (3) -> AER (2) -- its right eye is our second
// output's image found among the game's Direct3D 11 textures (stereo.cpp FindSecondImage, vr::BeginBothEyes), which a Vulkan renderer
// doesn't have (the session would make O2, then drop to one eye a frame after 30 frames without a right eye); GRB.exe: the value
// itself. Load latches it; the "restart to switch" checks (stereo.cpp, RestartReasons) compare with it, so a kept 3 asks for no restart.
inline int StereoMethodForHost(int m) { return gVulkanHost && m == kStereoMethodFrameSeqBoth ? kStereoMethodFrameSeq : m; }
// (stereo.cpp SetupFrameSeqLocked) Stereo method 3 set up as 2 -- one eye a frame -- because our second output or its image isn't
// usable this session: AerOn() follows it.
inline bool gFseqBothFallback = false;
inline char gStereoMethodNote[96] = "-";
// RESOLUTION FROM STEAMVR'S REQUEST (2026-12-23; user: "We need the render scale to account for the current monitor resolution, as
// not everyone has 4k monitors" ... "It would be easiest to understand if we leave render scale at 1 and simply use steamvr's
// resolution slider to dictate per eye size"). The swap chain is no longer the window x Render scale: each eye is exactly the
// per-eye size SteamVR recommends (GetRecommendedRenderTargetSize, its resolution slider included) -- two views: a buffer of
// 2 x eyeW by eyeH; frame-sequential: eyeW by eyeH -- whatever the monitor. Sized at the swap chain's creation (hooks.cpp
// LatchBufferSize; it waits up to 6 s for SteamVR) and latched for the session: a restart applies a new slider value.
// kRenderScale is now ONLY the fallback when SteamVR's size isn't known at the swap chain's creation (window x Render scale, as
// before; frame-sequential width x scale / 2, height x scale); its dashboard row is hidden, its ini key still read.
inline float kRenderScale = 1.65f;          // FALLBACK ONLY (above): render buffer vs window (windowed), used from the next launch
// FRAME-SEQUENTIAL: TWO-VIEW EYE SIZE (2026-12-19; user: "For now just make it a toggle to match the two view mode"). With it
// on (latched at startup like the render scale), the frame-sequential swap chain is sized like ONE two-view eye at the render
// scale: width x (scale / 2), height x scale -- 3840x4320 per eye on a 3840x2160 window at render scale 2.0 (two-view renders
// 3840 x 4320 per eye too, before its row trim). Per axis, so the engine still sees one view filling one buffer: no split screen.
inline bool kFrameSeqTwoViewSize = false;
// (RESOLUTION FROM STEAMVR'S REQUEST, 2026-12-23: gActiveRenderScale and gFseqScaleX / Y are replaced by these.) The swap chain's
// size this session as per-axis scales against the window's client size (1 / 1: the window's own size; below 1 when SteamVR asks
// for fewer pixels than the window has). Set by hooks.cpp when the size is latched (and again if the window's size changes: the
// buffer's absolute size never does -- live resizes broke the engine's sizes, 2026-11-25). Not uniform in general: the buffer
// takes SteamVR's eye shape, the window keeps the monitor's. 1 / 1 until the swap chain is made.
inline float gBufScaleX = 1.0f, gBufScaleY = 1.0f;
inline bool BufResized() { return gBufScaleX != 1.0f || gBufScaleY != 1.0f; }
// Where this session's size came from, for the dashboard (hooks.cpp; vr_runtime.cpp adds "restart to apply" when SteamVR's
// recommended size changes later).
inline char gResolutionNote[128] = "set when the swap chain is made";
// EYE LEAD (2026-12-14; stereo.cpp; user: the camera falls behind the body on the motorcycle, and drifts off the head
// while parachuting or running). The eyes are placed from the character's position at the frame callback; if the body is
// drawn where the character is a moment later, the eyes trail it by the movement of a frame -- at 14 m/s and 42 fps,
// 33 cm. The views are written kEyeLeadFrames of the last frame's movement ahead (the view only: the hands, the grips
// and the optic stay in the callback's frame). The RENDER-TIME POSITION PROBE (stereo.cpp) logs how far ahead the
// character is when the frame is recorded -- gEyeLeadNote shows its average in frames.
inline float kEyeLeadFrames = 0.0f;
// ONE POSE SAMPLE PER GAME FRAME (2026-12-30; user, from a Tarkov VR mod: "the headset is always the first thing read on every frame and
// head/hands all get placed at the same time"): every read of the headset and controllers in one game frame (the pose solve, the frame
// callback, weapon feel, vehicles) gets the same sample -- the first read's. Off = each reads the newest at its own moment.
inline bool kPoseOneSample = false;
inline char gEyeLeadNote[96] = "-";
// VARIABLE-RATE SHADING (2026-12-14; vrs.cpp): NVIDIA's DX11 variable pixel shading rate (NVAPI) on the game's G-buffer
// pass only -- full rate inside kVrsFullPct of each eye's half-size from its centre, 2x2 out to kVrsHalfPct, 4x4 beyond.
inline bool kVrs = false;
inline float kVrsFullPct = 55.0f;
inline float kVrsHalfPct = 85.0f;
inline char gVrsNote[96] = "-";
// VRS: ALPHA-TESTED AT FULL RATE (2026-12-18; vrs.cpp, dxbc.cpp, hudeye.cpp; the stereo clarity analysis: blocky 4x4
// stair-steps on alpha-tested ferns in the periphery, crawling under head motion). Coarse shading runs a pixel shader once per
// 2x2 / 4x4 block, so a discard (alpha test, dissolve dither) keeps or drops the whole block -- screen-fixed blocks bigger than
// the TAA's 3x3 clamp window. On: while the G-buffer has the VRS surface, every pixel shader that discards or writes depth /
// coverage is drawn at full rate (the viewport's variable rate switched off for it, back on for the next one). Only matters
// with kVrs on. The note: the flagged shaders and the share of scene binds at full rate.
inline bool kVrsFullRateDiscard = true;
inline char gVrsDiscardNote[96] = "only with variable-rate shading on";
// TAA HISTORY IN MOTION (2026-12-18; nvg.cpp, hudeye.cpp; the same analysis: two-view at ~37 fps shimmers under head motion).
// Every TemporalAA_*_ps weights the current frame by at least m = pow(min(0.025 * motion in pixels, 1), 0.8): a 10-30 deg/s
// head turn moves the image 6-19 px a frame, so m = 0.25-0.75 and almost no history is kept -- the raw jittered frames show.
// Each TAA pixel shader the game makes gets two patched copies with that 0.025 halved (1) or quartered (2): the same weight
// needs 2x / 4x the motion. Bound in place of the game's (hudeye.cpp PsDetour; the context keeps the game's as bound). The
// static world reprojects correctly per eye in two-view and AER (motion vectors and previous matrices checked), so it keeps
// more history safely; moving objects and the weapon may trail more. 0 = the game's shaders.
inline int kTaaMotionHistory = 0;
inline const char* const kTaaMotionHistoryNames[3] = {"The game's", "2x longer", "4x longer"};
inline char gTaaMotionNote[96] = "-";
// TAA JITTER (TWO VIEWS) (2026-12-18; taa.cpp, stereo.cpp). In two-view both views read one global jitter counter with the
// same pattern, so both eyes get the SAME sub-pixel offset every frame (log pairs (-0.031 -0.253)(-0.031 -0.253)): the
// jitter moves the whole stereo image together. 0 = the game's (nothing written); 1 "Eyes differ" = the second view uses
// another of the game's 8 patterns (a different table with a similar sample count: Halton 32 -> the 16-sample table), so the
// eyes' samples differ every frame; 2 "Off" = the jitter flag off in both views (the TAA still runs, without jitter). Written
// like "AER: jitter pattern" (taa.cpp: before UpdateMatrices AND right after the TAA's per-view setup, so the projection and
// the TAA's SubPixelJitter agree); needs "TAA history per eye" on and Anti-aliasing on; two-view only (AER keeps its own row).
inline int kTwoViewJitter = 0;
inline const char* const kTwoViewJitterNames[3] = {"The game's (both eyes the same)", "Eyes differ", "Off"};
inline char gTwoViewJitterNote[96] = "two views only";
// ROW TRIM (2026-12-18; stereo.cpp; user: "Trim it next"). Two views render each eye's half as one centred frustum
// [-halfH, halfH] x [-halfV, halfV] and the worker crops each eye's real tangents out of it; on a Quest 3 (both eyes up 0.966,
// down 1.428) the top ~16% of each half (up-tangents 0.966..1.428) was rendered and never submitted. On: each view's rectangle
// starts at the first row an eye shows (less 4 guard rows) and its projection covers exactly those rows -- the same pixel
// density and the same pixel positions as before, so the image inside is unchanged and those rows aren't rendered.
// Horizontal stays centred (the right view is occlusion-tested against the left view's Hi-Z). Two views only (AER renders
// each eye's exact frustum already). The note: the rows each eye renders.
// (2026-12-18, the review) Unchanged = the same geometry: screen-space passes that look past a pixel (the TAA's history while
// pitching up, the AO's taps) now meet the image's edge just above the top row shown, as at the other three edges (a thin edge
// band at the top of the view possible; off for an A/B). The HUD's lift for the shorter layout and its world markers'
// correction (aermark.cpp) come with this setting.
inline bool kTrimRows = true;
inline char gTrimRowsNote[96] = "-";
// COLUMN TRIM (2026-12-20; stereo.cpp; user: "Trim the right eye's unused columns inside two-view ... build this"). The row
// trim's horizontal twin: two views render each eye's half over [-halfH, halfH], so each eye renders ~19.5% of its half's
// columns (Quest 3: the left eye's inner 0.839..1.376, the right eye's -1.376..-0.839) that the worker crops away. On: that
// view's rectangle covers only the columns its eye shows (+4 guard columns), at the same pixel density and the same pixel
// positions, with an exact horizontal off-centre projection for it. "Right eye" (the default): the right view only -- the
// right view is occlusion-tested against the left (main) view's Hi-Z (FUNCTION_MAP "Off-centre culling trace"), so the left
// view keeps covering the right eye's outer band. "Both eyes": the left view too (a test: the user hasn't seen the right
// eye's outer band culled lately). Two views only (AER renders each eye's exact frustum already). Choice names append-only.
// The note: the columns each view renders.
inline int kTrimColumns = 2;
inline const char* const kTrimColumnsNames[3] = {"Off", "Right eye", "Both eyes"};
inline char gTrimColumnsNote[96] = "-";
// AO (SSBC) EYE'S FRUSTUM (2026-12-18; nvg.cpp, culltrace.cpp). The game's ambient occlusion (SSBC_ComputeAO_cs) rebuilds view
// positions from a centred frustum; with an off-centre one (the row trim, AER) its AO is computed from wrong positions. On: a
// patched copy of the shader with this frame's frustum is bound in its place. The note: copies made / binds.
inline bool kSsbcFix = true;
inline char gSsbcNote[96] = "-";
inline bool kSunTileFix = true;            // the sun-lighting tile classification's tile frustum offset corrected to the eye's
                                           // off-centre frustum (suntiles.cpp; mode 2's shadow box / light leak). AER, and
                                           // (2026-12-18) two views with the row trim (its frustum is off-centre vertically).
                                           // Live 2026-11-27: the game writes the centred offset; corrected, the leak went
// DLSS / DLAA (2026-12-18; dlss.cpp, hudeye.cpp, aerconst.cpp, hooks.cpp; user: "have another task implementing DLSS, turned
// off by default" / "also try implementing DLAA separate, to see which has a better effect"). NVIDIA's DLSS (the NGX SDK; its
// nvngx_dlss.dll next to dxgi.dll) over the game's TAA output, per eye: at the game's TAA draw (recorded on a worker's deferred
// context) the run's colour, motion and depth are kept; on the immediate context (NGX refuses deferred ones) the mod builds the
// full motion vectors and device depth, evaluates DLSS and copies its result into the TAA's output (the TAA's alpha kept). The
// game's TAA always still runs underneath: off, or any failure, leaves its image as before. 0 = off: nothing initialised,
// nothing recorded. 1 DLAA = at the eye's own render size (the game renders at its factor c = 1 today). 2-4 = DLSS proper: the
// scene rendered at ~67 / 58 / 50% per axis (the game's dynamic-resolution factor, heap writes at Present) and upscaled by
// DLSS -- no texture mip bias in this build (textures a little softer). Two views and AER (2026-12-18, "Can we get dlaa working
// in AER?": a feature per eye, AER's runs by the eye each was rendered as); flat frames (menus, title, loading) keep the game's
// TAA. In AER "AER: TAA ignores motion vectors" gives DLSS the camera's motion only too. Names append-only.
// The note: the state (the reason when off), evaluates per eye per 10 s, and what limits DLSS's input (no / half-pixel jitter,
// camera motion only).
inline int kDlss = 0;
inline const char* const kDlssNames[5] = {"Off (the game's TAA)", "DLAA (native)", "DLSS Quality", "DLSS Balanced", "DLSS Performance"};
inline char gDlssNote[96] = "-";
// DLSS model preset: DLSS's render preset hint for the mode in use (0 = DLSS's own default: K for DLAA / Quality / Balanced, M
// for Performance; J like K with less ghosting but more flicker; L / M sharper and steadier, costlier). Names append-only.
inline int kDlssPreset = 0;
inline const char* const kDlssPresetNames[5] = {"DLSS's default", "J", "K", "L", "M"};
// DLSS jitter sign (the live check: a still image must not shake or shimmer): how the game's rendered sub-pixel jitter is
// passed as DLSS's jitter offset -- 0 negated on both axes (NVIDIA's convention: the expected one), 1 as the game's, 2 / 3
// only X / only Y negated. Names append-only.
inline int kDlssJitterSign = 0;
// DLSS IN AER: STRETCH OBJECT MOTION (2026-12-20; user: "dlaa and dlss both add a slight hitchiness to the visuals, mainly motion
// on screen I think, like AI walking by and trees blowing in the wind"). In AER / frame-sequential an eye's DLSS history is that
// eye's frame two game frames back; 'AER: motion vectors per eye' gives the vectors' CAMERA part that span, but each object's own
// motion (its previous transform / bones / wind time) is still one game frame -- the other eye's. So walking AI and wind-moved
// foliage carry about half their motion. With this on, DLSS's motion pass (shaders/dlss.hlsl MotionCS) stretches an object
// pixel's own part x2: v' = v_cam + 2 (v - v_cam), only for AER runs with the eye's own previous frame, 'motion vectors per eye'
// on and 'TAA ignores motion vectors' off; under 0.25 render px of object motion, and the 1e-5 'no motion' value, are left as is.
inline bool kDlssAerStretch = true;
inline const char* const kDlssJitterSignNames[4] = {"Negated (expected)", "As the game's", "X negated only", "Y negated only"};
// FRAME SYNTHESIS (fs.cpp, vr_runtime.cpp, stereo.cpp, hudeye.cpp, aerconst.cpp, sharpen.cpp; 2026-12-19; user: "So motion smoothing
// doesn't say disabled, it says not supported. So I would first see if we can support motion smoothing for steamvr, and if not then
// go ahead and create frame synthesis"). Steam Link's driver reports Motion Smoothing unsupported, so the mod makes its own frames:
// on a headset frame without a new game image, the held image re-projected for the game's camera motion (stick turn, walking),
// extrapolated by the time since it was shown; the gun / body, the HUD and the optic window held. Off by default (nothing captured
// or dispatched). Names append-only (later: "Camera + hands", "Camera + hands + objects").
inline int kFrameSynthesis = 0;
inline const char* const kFrameSynthesisNames[2] = {"Off", "Camera (turn + walk)"};
inline char gFsNote[96] = "off";
inline float kFsMaxAheadMs = 35.0f;   // the longest a frame is pushed ahead (also never past one image interval)
inline float kFsRigDepthM = 1.8f;     // own gun / body: pixels that write velocity nearer than this are held, not warped (2026-12-19
                                      // review: 1.3 -> 1.8 -- standing and looking 60-90 deg down, the own feet are 1.4-1.65 m deep;
                                      // seated in a vehicle / Third Person: every moving pixel, fs.cpp)
inline int kFsHudMask = 1;            // 1: the back buffer's alpha marks the HUD (held). Names append-only.
inline const char* const kFsHudMaskNames[2] = {"Off", "Back-buffer alpha"};
inline bool kFsAerAlignEyes = true;   // AER: both eyes shown at one moment (the left eye is a game frame older)
inline int kFsDebugView = 0;          // Names append-only.
inline const char* const kFsDebugViewNames[5] = {"Off", "Masks", "Motion", "Ahead tint", "Freeze on one image"};
inline bool kSubmitWithPose = true;        // stamp each frame with the head pose it was rendered for
inline int kRenderPoseLagFrames = 1;       // frames between the game's frame callback and the Present that shows it
// RENDER POSE LAG IN THE VULKAN HOST (2026-12-30; user, first live Vulkan run: "the eyes are backwards for Vulkan"). The DX11 value
// (1, verified there: hudeye's AER eye check, 1585 of 1585) doesn't fit GRB_vulkan.exe's frame: in AER an odd difference shows each
// image as the other eye (inverted depth) with the other frame's pose. Its own key so that one settings file keeps both hosts right.
// (2026-12-30, second live run at 2: eyes right, "the screen was a bit shaky on movement" -- the right parity with the pose two frames
// off. The first census, bpvr_vkcensus_1.txt, shows every command buffer a present shows recorded and submitted after the previous
// present: the Vulkan frame is built within one present interval, so the present shows the NEWEST frame update -- 0. DX11 presents first
// and then records, hence its 1. The census's timeline (vkcore.cpp) shows the frame updates between the presents to confirm it.)
inline int kRenderPoseLagFramesVk = 0;
inline int RenderPoseLagFrames() { return gVulkanHost ? kRenderPoseLagFramesVk : kRenderPoseLagFrames; }
// RESUBMIT HELD (2026-12-19, frame synthesis M0; user: "So motion smoothing doesn't say disabled, it says not supported. So I would
// first see if we can support motion smoothing for steamvr, and if not then go ahead and create frame synthesis"). On (as always):
// the worker re-submits the image it holds on every headset frame, so SteamVR never sees a late frame. Off: only new images are
// submitted -- for A/B tests of a headset-side synthesis that starts on late frames (Meta's ASW over Link, Virtual Desktop's SSW);
// on Steam Link the headset then just shows the last image again. Frame synthesis' own frames are submitted either way.
inline bool kResubmitHeld = true;
// MAX FRAMES QUEUED AHEAD (hooks.cpp FrameLatency, 2026-12-14 evening; user: low-detail terrain in stereo that only
// sharpens after a menu; the terrain virtual texture analysis, its verdict's option 3). The terrain virtual texture reads
// its tile requests back from the GPU through a ring of 3 staging buffers with Map(READ, DO_NOT_WAIT); with the GPU ~3
// frames behind (GPU-bound at render scale 2.0, the DXGI queue full) the copy it maps is still drawing, the frame's
// requests are dropped and no new terrain tiles are made. IDXGIDevice1::SetMaximumFrameLatency on the game's device caps
// how many frames the CPU may queue ahead of the GPU, so the copy is done by the time it's mapped. 0 = the game's own
// value (restored when set back to 0), else 1-3 frames. 1 makes the CPU wait for the GPU every frame (costs fps when
// their times are close); 2 = the analysis's pick. Also changes every other game readback (the culling's too) and cuts a
// frame of latency; which head pose each frame is stamped with is unchanged (that's the frame callback -> Present lag).
// (2026-12-15 investigation: the premise was wrong -- the game's own value is 1, not DXGI's default 3, so "2" DEEPENED the
// queue; and the readbacks fail because the VT update runs twice a frame in stereo (per view) against one copy per slot,
// not because of the queue. Default back to the game's own, under a NEW ini key "MaxFramesQueuedAhead" so a saved
// "MaxFrameLatency=2" no longer applies. The real fix is kTerrainReadbackHold below.)
inline int kMaxFrameLatency = 0;
inline const char* const kMaxFrameLatencyNames[4] = {"The game's own", "1 frame", "2 frames", "3 frames"};
inline char gFrameLatencyNote[96] = "the game's own is 1; more adds latency";
// TERRAIN READBACK HOLD (readback.cpp; 2026-12-15, user: "terrain still is needing to be loaded via menu in/out"). In stereo
// the terrain virtual texture's feedback readback fails every frame ("100% still drawing": the game maps the ring slot its
// next copy overwrites, and in stereo the copies run per view). On: a copy into a terrain readback slot whose previous copy
// hasn't been read yet is held back (at most 3 in a row), so the game's Map finds it finished and new tiles are requested.
// D3D calls only; flat play never holds. Off = the game's own behaviour.
inline bool kTerrainReadbackHold = true;
inline char gTerrainHoldNote[96] = "stereo only";
inline volatile int gFrameLatencyNow = 0, gFrameLatencyGame = 0; // (hooks.cpp -> the terrain tile counters' log; 0 = not read yet)
inline float kIpdOffsetMm = 0.0f;          // mm added to the headset's IPD (half outward on each eye; negative = closer)
// Alternating eye (AER) and what it depends on.
// (2026-12-20, frame-sequential merged to master; user: "I would like to remove the two view AER and the two image (experimental),
// and merge in the sequential frame rendering to master") The two-view AER switches are REMOVED: kAlternatingEye ("Alternating-eye
// rendering", AlternatingEye) and kAerInVehicles ("Alternating eye in vehicles", AerInVehicles; it switched two-view to AER while
// in a vehicle -- frame-sequential can't be switched to mid-session: its window-size buffer is latched at launch). AER = Stereo
// method 2 (frame-sequential one eye a frame), or 3 fallen back to it. An ini's AlternatingEye=1 is migrated at Load (above).
// OFF-CENTRE PROJECTION (no longer a setting, 2026-12-06, user: AER on -> 2, AER off -> 0):
// 0 centred + crop; 1 off-centre up/down only (unused); 2 off-centre both axes (two-view mode 2 once had the right eye's outer
// edge occlusion-culled, live 2026-11-25). (2026-12-20: two views always 0; frame-sequential always exact, stereo.cpp.)
// gInVehicle (game.cpp, from the player's attachment link) is still kept: other code reads it.
// NVG BUTTON TRACE (nvg.cpp, diagnostics 2026-12-10): d-pad right held back 0.5 s, the pixel shaders new after it logged
// with the game code that binds them.
inline const char* const kTraceButtonNames[3] = {"Off", "D-pad right (NVG)", "RB (shoulder swap)"};
inline int kTraceButton = 0; // (2026-12-11: off -- NVG (main view +0x98 / +0x9C) and the shoulder side (+0x18DC) are found)
// FRAME TIMING (perf.h, 2026-12-14): every 5 s while stereo runs, the frame pacing and the mod's own time per frame.
inline bool kLogFrameTiming = true;
inline char gFrameTimingNote[96] = "-";
// GPU TIME PER VIEW (prof.cpp, 2026-12-19; user: "Get started on the stereo branch, I'll worry about the performance
// comparisons"; spec twoout/spec.md M1): GPU timestamps around every command list, every 10 s the frame's shared cost, each
// view's and the 8K-only work in ms (bpvr.log "gpu time").
inline bool kLogGpuTime = true;
inline char gGpuTimeNote[96] = "-";
// WEAPON SELECT WATCH (game.cpp weaponwatch, diagnostic): 3 s after a key 1 / 2 / 3 or pad Y, the writes into the player's
// weapon component are logged with their writers.
inline bool kWatchWeaponSelect = true;
// MOVEMENT TRACE (game.cpp MoveTraceFrame, diagnostic 2026-12-14 evening; inertia review: the start / stop delays are not
// the velocity spring -- the speed level and driver +0x6BC stay 0 ~0.4 s after the stick moves, and the body slides
// ~0.3 s after +0x6C0 is 0 -- and the 1 s move speed line can't time them): for 2 s after each on-foot move-stick push
// (past 0.1) and release, one log line per frame (stick, speed level, gait, +0x6BC / +0x6C0 / +0x6B0, measured speed).
// (2026-12-14 night, the review: a slow calibration sweep outlasted the 2 s) The window stays open while the stick keeps
// moving and the speed level is still 0, and each speed level change 0 <-> moving is a line with the stick's length.
// (2026-12-30, MOVE INERTIA / SHOOTER STANCE YIELD: "so a test shows the difference") Each frame's line also carries the Shooter
// Stance yield (on / off and why) and the motion-matching move nodes' filter (its flags, the start / stop hold and the turn
// fade running and for how long), and each window ends with a TIMING line: after a push, when the speed level, +0x6BC, +0x6C0
// and the measured speed (over 0.25 m/s) first moved; after a release, when each was back to 0 (under 0.1 m/s) -- with the
// inertia settings and the yield in force at the time.
inline bool kLogMovementTrace = false;
// WATCH FLAG FLIPS + FIRE TRACE (game.cpp ToggleWatchFrame / InstallFiringTrace; 2026-12-15 "review" game-1 F9): both ran
// every frame with no setting, for logging only -- the watch re-read ~200 objects a frame under g_ikMutex and logged bursts
// (1,250 lines in 3 ms at the first ADS), the trace swapped the firing interface's vtable for a 160-slot copy. Off by
// default; on: as before (the watch list built fresh when it turns on; off again, the firing interface gets the game's own
// vtable back).
inline bool kWatchToggles = false;
// INVESTIGATION TRACES (game.cpp; 2026-12-15 "review" game-3 S4-4): the body / ADS / shot investigations -- AFTER US, CHEST
// WATCH, CHEST LEAK WATCH, BODY VS CAMERA TIMING, SHOT MOTION (with the ADS aim / position / root / torso traces), ADS WATCH,
// CAMERA VS CHEST -- and the gun dump (ATTACHMENT STATES at every gun / sight change; WHO POSES THE GUN, the other dump,
// was removed 2026-12-17) ran with no setting on the game thread, most of them under g_ikMutex while the animation workers
// waited: 1-3 ms spikes at the first ADS presses and shots of a session, ~3,500 log lines a session from the two dumps
// alone. Logging only: off by default; on = as before. (2026-12-15 batch 3: also the SCENE FRAME TRACE, game.cpp
// SceneHeadFramePlace -- every 1 s in a scene / conversation, every 5 s while the player is attached in play; 600 lines.)
inline bool kInvestigationTraces = false;
// MESH HIDE TEST (game.cpp meshhide, MeshHideStep; 2026-12-15 batch 2, eyes.txt / verify3 eyes 1-7: the eyes still seen with
// the head hidden). Our hide bit +0x58 0x04 only takes a piece out of the main draw lists; the shadow cascades (bit 0x80),
// the "set 2" passes (bit 0x40) and the +0x6B40 / +0x78A8 lists ignore it, while bit 0x02 skips the piece in the walker
// GRB.exe+4AE630 (every pass). Diagnostic: 0 off; 1 also SET 0x02; 2 also CLEAR 0x40; 3 also CLEAR 0x80 -- only on the head
// pieces the mesh hide hides now (never the NVG's pieces while its parts are learnt). Exactly the bits we changed are put
// back (mode change, the piece shown again, stereo off, a new player entity, another resource on the component). Logged:
// "mesh hide test: ...". Not per profile (Diagnostics); gated like the head hide itself (first person, or the cutscene head
// view's own pieces).
inline int kMeshHideTest = 0;
inline const char* const kMeshHideTestNames[4] = {"Off", "Also set 0x02 (no pass)", "Also clear 0x40 (set 2)", "Also clear 0x80 (shadows)"};
// HEADGEAR TRACE (game.cpp hgtrace; 2026-12-15 batch 2, headgear.txt phase A + verify2 headgear 1 / 2 / 5 / 7): toward a
// "swap headgear" action -- finds the game's own headgear apply. While on: the player entity and its components (3 s after
// each first shows, never the pose edits' animation / clip components) get the RELOAD TRACE's logging vtable copies; the
// back menu's (page 0xF) open snapshots them (S0), its close opens a 3 s call window and snapshots again at the first
// component change after it (S1), each A press with the back menu up opens a 2 s window. Logged: "headgear trace: ...".
// Off = the objects put back on the game's own vtables (those still on the player). Logging only, off by default.
inline bool kHeadgearTrace = false;
// SCENE BODY CENSUS (game.cpp scenecensus; 2026-12-16, user: "some conversations move the player mesh to a different position
// ... It moves the one that doesn't have idle animations away. The skeleton head we attach to has idle animations playing").
// The body the eyes ride is the real player entity, unmoved (the 12-16 log); the moved one is another. While on: 1.5 s into a
// conversation / cutscene, every 5 s in it (8 a scene) and 2 s after it, a worker thread lists the character entities within
// 30 m of the player -- bones, mesh pieces shared with the player, piece flags, Head position and movement -- plus the player's
// own pieces' flags (ours left out) and the theater's playing player. Logging only ("scene body census: ..."), off by default.
// (2026-12-16 evening, census v2; user: "my head still landed in the spot where I started the conversation as my body moved
// away") A play baseline when it goes on and every 30 s outside scenes; in scenes 0.3 s in (then every 5 s): the bodies within
// 100 m first (100+ bones, by the player's non-base piece ids), the player's gear in one line, the entities new / moved over
// 0.5 m, the pose owners with the player's bone count of any class, and 2 s after the scene what is gone. 600 lines a session.
inline bool kSceneBodyCensus = false;
// PHONE WATCH + HAND ITEM BROWSER (phonewatch.cpp; 2026-12-19, user: "Build the phone watch, ideally I'd like to be able to move
// through the array of hidden meshes and identify them one by one"). Diagnostics, off by default.
//  - kPhoneWatch (saved, "PhoneWatch"): arms on the prompt INVESTIGATE or "Phone watch: arm now"; logs "phone watch: ..." and
//    writes bpvr_phone_watch.txt. Needs a weapon drawn once (the owner's attachment handle, the gun link's +0x18).
//  - kHandItem / kHandItemShow / kHandItemFront: the browser's LIVE selectors (never saved, like the head piece selector): the hand
//    item 0 none / 1..N (wraps at the scan's count, gHandItemCount), how it is shown (values append-only), its link bone driven
//    35 cm in front of the head at point 6 (put back at the frame callback). Only the selected item is touched; a change puts
//    everything back first.
//  - Buttons (ConsumePhoneButtons): arm now, T1..T4 (3 s each, on the watch's candidate, else the selected item), write the hand
//    item list (bpvr_hand_items.txt).
inline bool kPhoneWatch = false;
inline int kHandItem = 0;
inline int kHandItemShow = 0;
// (2026-12-23, PHONE VISIBILITY; user: "I tried walking through every prop but none appeared") 5 = the entity's own hidden bit
// (+0xB0 bit 7 cleared: the static trace's SetHidden, GRB.exe+11BB510 -- every pooled prop has it set, the visible weapons clear),
// 6 = the fields PHONE WATCH V2 learnt. Values appended.
constexpr int kHandItemShowMethods = 7;
inline const char* const kHandItemShowNames[kHandItemShowMethods] = {"None (identify only)", "Render node in-range bit", "Mesh hide bits",
                                                                     "Entity flag +0xB0 bit 19", "Learnt from the phone watch",
                                                                     "Entity hidden bit +0xB0 bit 7 cleared", "Learnt from phone watch v2"};
inline bool kHandItemFront = false;
inline volatile int gHandItemCount = 0; // (phonewatch.cpp: the scan's hand items now; the selector wraps at it)
inline char gPhoneWatchNote[112] = "off";
inline char gHandItemNote[200] = "0 = none";
inline char gPhoneTestNote[112] = "on the watch's candidate, else the hand item";
enum : unsigned
{
    kPhoneBtnArm = 1u,
    kPhoneBtnT1 = 2u,
    kPhoneBtnT2 = 4u,
    kPhoneBtnT3 = 8u,
    kPhoneBtnT4 = 16u,
    kPhoneBtnList = 32u,
    kPhoneBtnV2 = 64u, // (2026-12-23, PHONE WATCH V2: arm / stop)
};
// PHONE WATCH V2 (2026-12-23, phonewatch.cpp; user: "Where are we on finding the phone mesh? I tried walking through every prop but
// none appeared"). A Diagnostics button, no setting: armed, the phone's entity (0x400), link, render proxy [entity+0x128], its
// components (0x300 each), render node(s) and their one-level sub-objects are read every frame while the user does an intel
// INVESTIGATE; every int field that changes is logged with its time, floats counted apart; on the phone's return (3 s after its link
// is back on its rest bone), the stop button or 3 min: the fields that went A -> B -> A "when shown" are logged and learnt
// (bpvr_phone_watch2.txt, "phone watch v2: ..." in bpvr.log) for the show methods "Learnt from watch v2".
inline char gPhoneWatch2Note[112] = "press, then do an intel investigate";
unsigned ConsumePhoneButtons(); // (game thread) the buttons pressed since the last call
bool PhoneButtonsPending();
// BLOCK AUTOMATIC SHOULDER SWAPS (game.cpp sidewatch, 2026-12-11; user: "We do stop the automatic switches"): the game's
// "set side" setter GRB.exe+35FBD00 (cover's swaps) is turned into a no-op in first person; RB's toggle is untouched.
inline bool kBlockAutoShoulder = true;
// NO AUTO COVER (game.cpp coverblock; 2026-12-13, user: "We need to totally disable auto cover, it grabs the player, breaks
// hand holds on rifles, and caused me to lose first person briefly"): the player's cover state never passes its entry test
// (the game's cover detection doesn't even run). First person only; off = the game's own.
inline bool kNoAutoCover = true;
inline char gNoCoverNote[72] = ""; // (2026-12-14 evening: the search's try / next try, cover entered past the block)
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
// NVG PART LEARNING / CULLING TRACE (culltrace.cpp): the NVG's pieces hidden (game.cpp MESH HIDE) for a few frames at a time.
inline volatile bool gNvgForceHide = false;
inline volatile int gNvgAddedCount = 0; // (game.cpp MESH HIDE) how many pieces the NVG has (2026-12-15: the gear-skinned added pieces, or a known NVG's)
inline char gCullTraceNote[128] = "NVG on and down, then press";
// (culltrace.cpp -> game.cpp, 2026-12-11) The goggles' mesh parts the trace found (indexCount, startIndex), and a request
// to search the goggles' CPU mesh objects for where each part's start index is stored.
inline volatile int gNvgPartCount = 0;
inline uint32_t gNvgParts[32][3] = {}; // indexCount, startIndex, part-table entry (0xFFFFFFFF: not found)
inline volatile bool gNvgPartSearch = false;
// NVG PART LEARNING (culltrace.cpp, 2026-12-11; user: discover with the d-pad NVG toggle, only as needed): the goggles
// are hidden for a few frames after a d-pad right press when the current NVG model's parts aren't known this session.
inline volatile unsigned long long gNvgModelKey = 0; // (game.cpp MESH HIDE UpdateNvg) a hash of the NVG pieces' ids, 0 = none
                                                     // (2026-12-15 review F2: reset on a new player entity; only gear-skinned added pieces)
inline bool kNvgLearn = true;
inline char gNvgLearnNote[128] = "lower the NVG (d-pad right) to learn its parts";
// NVG LENS CUT (nvgcut.cpp, 2026-12-11; user: real holes at the lenses, "Make the stencil adjustable and toggleable per
// eye, some NVGs are mono"). The goggles' learnt parts are moved out of the game's indirect draws on the GPU and drawn
// again with a stencil test that keeps them out of a circle per eye (radius % of the view height, offsets % of the view).
inline bool kNvgLensCut = true;
// NV ONLY THROUGH THE LENSES (nvgcut.cpp LensSplitDraw, 2026-12-11): with the NVG's lens holes on, the game's NV / thermal
// lighting pass is drawn only inside the lens circles; the normal lighting outside them.
// (2026-12-30, NIGHT VISION IN THE VULKAN HOST, vknvg.h; user: "Port all the features to vulkan": shown in GRB_vulkan.exe with
// kNvgLensCut, kNvgLensSwapEyes and the "NVG profile" rows -- there the split is made by pipeline twins at the lighting draw, AER only,
// and "Lens holes in the goggles" only gates it: the holes themselves aren't ported. The row's note is vknvg.cpp's 10 s count there.)
// (2026-12-31, the review: in GRB_vulkan.exe the split also needs kNvgHideGogglesVk below -- with no holes the circles would show the
// goggles' tubes and the rest of the eye the normal, night-dark lighting. Off there = the game's own full-screen NV, as before the port.)
inline bool kNvgLensView = true;
inline char gNvgLensViewNote[96] = "normal vision around the lenses";
// NVG: HIDE THE GOGGLES WHILE NIGHT VISION IS ON (2026-12-30, the Vulkan host only; the verified research's interim 1e, scratchpad
// overnight\research_nvg.md -- the user's call, built DEFAULT OFF; the row reads "NVG: hide the goggles while night vision is on", its
// note "Vulkan, until the lens cut is ported"). GRB_vulkan.exe has no lens holes yet (the DX11 cut, nvgcut.cpp, is a D3D11 slot pass:
// research Phase 3), so with NV only through the lenses the goggles' tubes would still fill the circles. On = while the game's vision is on
// (game.cpp VisionMode: night vision or thermal), in first person, the NVG's pieces are hidden by the mesh hide's own engine-level path
// (component +0x58 |= 4, heap data -- the learning blink's, gNvgForceHide): the view through the circles is the scene itself.
// (2026-12-31, the review: NV only through the lenses runs in GRB_vulkan.exe only with this on -- vknvg.cpp's gate, standing in for the
// holes DX11's split always has. With the shipped defaults -- the lens view and the cut on, this off -- the split had armed anyway and
// every session's NV was the tubes' insides in the circles and night-dark lighting around them. Still default off: the user's call.)
inline bool kNvgHideGogglesVk = false;
inline char gNvgHideGogglesNote[96] = "Vulkan interim: NV through the lenses needs it";
// THERMAL COLOUR FILL (stereo.cpp / hudeye.cpp, 2026-12-11; user: "we can try this"): with thermal on, the views' thermal flag
// is cleared so the scene renders normally, and the thermal palette (the HDRLighting_THERMAL pass) is drawn only inside the
// lens circles -- normal vision around them, but fake heat (the palette follows visible brightness, not heat).
inline bool kThermalFill = false;
inline volatile bool gThermalWanted = false; // (the game has thermal on: its flag seen set in the last 10 frames)
// THERMAL IN THE VULKAN HOST (2026-12-30; the verified research's Phase 0 1b): the main view's +0x98 flag seen set in the last 10 frames,
// READ ONLY (stereo.cpp; the colour fill above, which clears it, is masked there) -- game.cpp VisionMode's thermal besides the
// HDRLighting_THERMAL pipeline's binds. Not gThermalWanted: that one means "the faked lens-only thermal is on" to its DX11 readers.
inline volatile bool gThermalViewVk = false;
// THERMAL MODES (nvg.cpp, 2026-12-13; user: "add alternate heat modes, white hot and black hot"): the game's own grey
// thermal looks, which its goggles never switch on -- the thermal pass's shader swapped for a patched copy of itself.
// 0 = the game's colour palette, 1 = white hot (hot = brighter), 2 = black hot (the same, inverted). Not with the faked
// lens-only thermal (that one never runs the game's thermal pass).
// (2026-12-30, NIGHT VISION IN THE VULKAN HOST, vknvg.h: shown in GRB_vulkan.exe -- there each DepthRangeBlur_ThermalVertical_* pipeline
// gets a white / black hot twin, vknvg_spv.h's branch flip, bound in its place at vkCmdBindPipeline.)
inline int kThermalMode = 0;
inline const char* const kThermalModeNames[3] = {"Game's palette", "White hot", "Black hot"};
// THERMAL: COOL YOUR OWN BODY (thermalown.cpp, 2026-12-24; untested in game. User: "Thermal: the player's own heat glow ... go
// ahead"). Every G-buffer material shader writes its heat through one instruction (dxbc.h ReadThermalOwn); while real thermal is
// on (nvg::ThermalOn, not the faked lens-only one), in first person, a draw with one is made with a patched copy whose heat is
// scaled, per pixel, to kThermalOwnKeepPct within kThermalOwnDist of the eye (a fixed 0.25 m soft edge beyond). Scope 0
// "Characters only" = draws with a character vertex shader (the player's body, arms, gear -- and other characters that close),
// 1 "Everything near" = any material that close (walls, cover, the gun if it isn't drawn with a character shader). Choice names
// append-only.
inline bool kThermalOwnCool = true;
inline float kThermalOwnDist = 1.0f;
inline float kThermalOwnKeepPct = 25.0f;
inline int kThermalOwnScope = 0;
inline const char* const kThermalOwnScopeNames[2] = {"Characters only", "Everything near"};
inline char gThermalOwnNote[96] = "-";
// THERMAL SHADERS (nvg.cpp, diagnostic toward cooling the player's own body in thermal): the game's pixel shaders that have a
// thermal branch are saved to bpvr_thermal\\ as the game makes them (once each, at most 600), to be read offline.
// (2026-12-15, review NVG-1: it blocked the game's shader-loading threads ~76 ms per file, rewriting the same 600 files
// every launch.) Off by default -- the investigation it served is done -- under a new ini key (SaveThermalShaderFiles), so
// the old SaveThermalShaders=1 in the ini / built-in defaults no longer turns it on. When on: files already in
// bpvr_thermal are skipped and the rest are written by a worker thread, never on the thread that made the shader.
inline bool kSaveThermalShaders = false;
inline char gThermalSaveNote[64] = "on from game start; saves as shaders load";
inline bool kNvgLensLeft = true, kNvgLensRight = true;
inline float kNvgLensRadiusL = 18.0f, kNvgLensRadiusR = 18.0f;
inline float kNvgLensXL = 0.0f, kNvgLensYL = 0.0f, kNvgLensXR = 0.0f, kNvgLensYR = 0.0f;
inline bool kNvgLensSwapEyes = false; // two views: which stencil target is the left eye (first drawn = left unless swapped)
inline int kNvgStencilBit = 7;        // the stencil bit the circles use (one the game leaves alone)
inline char gNvgCutNote[128] = "learn the NVG's parts first";
inline volatile bool gNvgLearning = false; // (culltrace.cpp) a learning or trace run is reading the game's args: the cut stands aside
// NVG LENS CUT IN THE VULKAN HOST (vknvgcut.cpp, 2026-12-31; user: "start the nvg work"): the cut drew holes at the last present -- the
// hide below (kNvgHideGogglesVk) yields to it in game.cpp, and so does it while the Vulkan learning runs (gNvgLearning, set there too).
inline volatile bool gNvgCutVk = false;
// (FRAME-SEQUENTIAL, 2026-12-19: Stereo method 2 is one eye a frame too)
// (FRAME-SEQUENTIAL, BOTH EYES PER FRAME, 2026-12-20; user: "For frame sequential can you easily add both eyes rendered in the same
// frame?": Stereo method 3 is never one eye a frame -- the alternating-eye switches don't apply to it -- unless it fell back to 2)
// (2026-12-20, merged to master: the two-view AER switches removed -- AER is frame-sequential's one eye a frame only)
inline bool AerOn()
{
    if (gActiveStereoMethod == kStereoMethodFrameSeqBoth)
        return gFseqBothFallback;
    return gActiveStereoMethod == kStereoMethodFrameSeq;
}
inline int ProjectionMode() { return AerOn() ? 2 : 0; }
inline bool AerChosen() { return kStereoMethod == kStereoMethodFrameSeq || AerOn(); } // (2026-12-23: the dashboard's "AER" rows)
inline bool kWaitForGpuReadbacks = true;   // the game's do-not-wait GPU readbacks (Map READ on the immediate context) wait
                                           // for the GPU instead of coming back "still drawing" and being skipped. Fixes
                                           // the AER pop-in (live 2026-11-26, no fps cost seen; readback.cpp)
// (2026-12-14: in AER only, and each read waits at most this long -- in normal stereo the waits took 32-40 s a minute.)
inline float kReadbackWaitMaxMs = 3.0f;
inline bool kTaaPerEyeHistory = true;      // each eye its own TAA history, previous camera and ping-pong in the game's one
                                           // TAA object (taa.cpp); off: the eyes share it as the game does (ghosting)
// AER PAIR POSITION (stereo.cpp AerPairStep, 2026-12-17; wf5 aerImage fix 2 with its check). The two eyes of a pair are drawn
// one game frame apart: the right eye reuses the left frame's rotation (and its stamp), but its position is this frame's head
// point -- the head / IK movement and the character's movement between the two frames are added to the IPD. 0 "Own frame" =
// as before; 1 "Head held (body moves)" = the right eye at the left frame's eyes' centre moved by the character's own movement
// since (player position, entity +0x20) + its eye offset: the head / IK motion between the frames is taken out, walking stays
// in. Only the view and the stamp's eye position; the hands, the IK and the head point stay on the real head. Not in a scene
// view. (The old "hold the whole left anchor" -- kAerHoldPairPosition -- was tested and removed 2026-11-29: not offered again.)
inline int kAerPairPosition = 0;
inline const char* const kAerPairPositionNames[2] = {"Own frame", "Head held (body moves)"};
inline char gAerPairNote[96] = "AER only";
// AER TEMPORAL TESTS (aerconst.cpp / taa.cpp, 2026-12-17; wf5 aerTemp phase B with its check). AER only, all off by default
// (off = nothing written). Which one removes the ghosting on head movement says which temporal effect breaks in AER:
//  - kAerTaaNoMotion: the TAA's constants (cb_g_TemporalAA_Constants) MaxViewDepthParams.x = 0 -- every pixel reprojected with
//    the eye's own camera (taa.cpp gives it the same eye's previous frame), none with the G-buffer motion vectors (those are
//    made against the OTHER eye's previous frame in AER);
//  - kAerJitterPattern: the main view's TAA jitter pattern (+0x95) -- 0 the game's; 7 = 8 samples, 8 = 16 samples split
//    evenly between the eyes (the game's Halton / 2 / 4 patterns give each eye only half of them); 1-6 the game's others;
//  - kAerSsbnTemporalOff (ini AerSsbnTemporal): the bent-normal AO's history off (cb_BentNormal UseTemporalFilter = 0) -- one
//    history serves both eyes in AER.
inline bool kAerTaaNoMotion = false;
inline char gAerTaaNote[96] = "ghosting test; AER only";
inline int kAerJitterPattern = 0;
inline const char* const kAerJitterPatternNames[9] = {"The game's",   "Halton 4",  "Halton 8",  "Halton 16", "Halton 32",
                                                      "2 samples",    "4 samples", "8 samples", "16 samples"};
inline char gAerJitterNote[96] = "AA test; AER only";
inline bool kAerSsbnTemporalOff = false;
inline char gAerSsbnNote[96] = "interior AO test; AER only";
// AER: MOTION VECTORS PER EYE (2026-12-18; aerconst.cpp; user, after "AER: TAA ignores motion vectors" matched two-view: "the
// hands and gun are a bit shimmery ... like they aren't always there" -- "Fix them next"). In AER the game builds every main-view
// cb_g_Pass's previous camera (@64 / @848 translation, @576 / @512 matrices: the other half of the G-buffer's motion vectors)
// from the last frame -- the OTHER eye's -- so the vectors carry the eye-to-eye parallax and the per-eye TAA history is
// reprojected by them to the wrong place ("TAA ignores motion vectors" only hides it). 1 "Same eye": each upload gets its own
// eye's last frame's camera instead (that frame's own pass constants, re-jittered with this upload's jitter), written into the
// upload's data on its way to the GPU, each write behind per-upload checks; 2 "Same eye, characters follow the player": also
// moved by the player's own step between the two frames (the objects keep the other eye's frame as their previous position --
// the player's body, hands and gun get their translation back). AER only; needs "TAA history per eye"; with "AER: TAA ignores
// motion vectors" on the vectors aren't used (turn that off); "AER: bent-normal history off" with it when the bent-normal AO runs.
// 0 = nothing written (the log still says what it would do). Off by default in this test build; untested in game. Code never
// writes it.
inline int kAerMotionPerEye = 0;
inline const char* const kAerMotionPerEyeNames[3] = {"Off", "Same eye", "Same eye, characters follow the player"};
inline char gAerMvNote[96] = "the other eye's vectors (AER only)";
// AER WORLD MARKERS (aermark.cpp, 2026-12-17; user: in AER "World markers do not" IPD offset). The game projects each 3D world
// marker through the main view's own projection (GRB.exe+345F670 -> +612E50, view +0x790), which in AER carries ONE eye's
// off-centre terms; "HUD placed per eye" then moves the marker's draw again with the rest of the HUD. On: right after the
// game computes a marker's screen position (a shadow vtable on the marker widget, slot 53 -- a heap write of its vtable
// pointer, no code touched), the position is moved by that projection's own off-centre (and the HUD offsets taken back out),
// so after the HUD shift the marker lands on its target in each eye. Only while AER is on and the HUD is shifted per eye;
// off, or AER off, the widget keeps the game's own vtable. Shared view data is never written (no centred projection).
// On by default, untested live (every step verified in the decompiles; AER markers are wrong without it): turn it off if
// markers look wrong in AER.
// (2026-12-18, the row-trim review) AER only. Two views with the row trim use the same correction to take back the HUD's lift
// (hudeye's shared shift), which is always on with the trim -- so there it goes with "Trim unseen rows (two views)", not this
// row: turning this row off can't leave the markers ~13 deg above their targets in two views.
// (2026-12-30, the Vulkan host: on there too in AER, with vkhudeye.cpp's HUD per eye -- only while every detour it needs is on; the row
// is shown there again. Untested in GRB_vulkan.exe; its data paths were checked statically.)
inline bool kAerMarkerFix = true;
inline char gAerMarkerNote[96] = "AER only";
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
// VIGNETTE (2026-12-17, user: the visuals "feel muddy"): every gameplay frame's tone map is the game's vignette variant
// (HDRLighting_VIG), darkening each eye's left, right and top edges. Off = its plain twin (same inputs) bound in its place
// (nvg.cpp NoVignetteShader, hudeye.cpp's PSSetShader hook). Not in the game's menu. The note: the strength the colour
// log measured (gradelog.cpp).
inline bool kVignette = true;
inline char gVignetteNote[48] = "";
inline bool kDepthOfField = false;         // depth of field (not in the menu; blurs the arms / gun at the hip; postfx.cpp)
inline char gDofNote[32] = "";
// DEPTH RANGE BLUR (2026-12-10, user: a conversation "created a blur field that I think is meant to blur out everything
// except the character and player ... doesn't work correctly with our mod"; postfx.cpp): the game's PFX_DepthRangeBlur
// (class vtable GRB.exe+4A580B0), a separate effect from the depth of field. Off = its pass is never added.
// (2026-12-23, DASHBOARD REORGANISED; user: "For Game Effects, we can remove the first person+scenes, 1st person conversation
// camera and forget the learnt backdrop passes settings") kDepthRangeBlur, kConversationBackdrop and kConversationCamera have no
// dashboard row any more: fixed at their defaults (off), their old ini keys ignored. The "Forget the learnt backdrop passes"
// button is gone too (settings::ConsumeForgetBackdropButton never fires now).
inline bool kDepthRangeBlur = false;
// CONVERSATION BACKDROP (hudeye.cpp, 2026-12-13): the NPC conversation's blurred backdrop (a full-screen pass into the final
// image that only draws during a conversation); off = skipped. (2026-12-23: no row, fixed off -- above.)
inline bool kConversationBackdrop = false;
// CONVERSATIONS IN THIRD PERSON (2026-12-13, user: "enable third person for those conversations we disabled that blur on for
// now, and allow the camera director to do its thing"): while an NPC conversation (menu page 0x17) is up, the Third Person
// view profile is put in force over the user's own -- so the game's dialogue camera, depth blur and backdrop all run as
// the game means them (the three "1st person: conversation ..." settings are first-person-only and drop out by
// themselves) -- and the user's profile comes back when it closes. Never saved as the user's profile.
// (2026-12-23, user: "We can hide the conversations in 3rd person as that should be default") Its row is hidden (EntryVisible);
// on by default, its ini key still read and saved.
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
// DRONE / REMOTE CAMERA (game.cpp REMOTE CAMERA, stereo.cpp FrameUpdate; 2026-12-23, user: "find the Armoros interface camera
// change when lb+rb is pressed as pathfinder class. It's a class special ability that moves the camera to a drone in the sky").
// While the game's camera belongs to something that isn't the player (the camera director's owner stack), or sits far from the
// player's head: 0 Off (nothing changes), 1 Stereo -- the scene path cutscenes use (the Third Person profile for now, the eyes
// take the game camera whole, the right stick the game's), 2 Flat screen (as menus).
inline int kRemoteCameraView = 1;
inline const char* const kRemoteCameraViewNames[3] = {"Off", "Stereo (game camera)", "Flat screen"};
inline char gRemoteCameraNote[96] = "";
// DRONE AIM AT THE VIEW CENTRE (stereo.cpp UpdateEyesLocked, 2026-12-23; user: "The drone aim is offset down and to the right so I
// can't tell where the aim actually is. It may be the same issue that third person head aim has"). The game aims its screen-centre
// things (the per-bullet spread in GRB.exe+364D380, and by the same idiom the drones' aim) by unprojecting screen point (0, 0)
// through the active render view -- our eye, whose frustum is the headset's own, off-centre one (Quest 3: the image centre ~13 deg
// below the eye's forward and ~15 deg outward), while the HUD per eye puts the game's reticle on the eye's forward. On: while the
// drone / remote camera has the stereo view, each eye renders a frustum centred on its forward (as wide as the widest eye tangent,
// cropped back to the eye's own at submit): the game's screen centre is where you look. Costs ~20% sharpness while it lasts.
inline bool kRemoteCentredFrusta = true;
// CENTRE DOT (vrhud.cpp panel kCentreDot, 2026-12-23): a small dot straight ahead of the headset (a SteamVR overlay 10 m out on the
// headset's forward = the view centre the shots and the drone's aim go through) in Third Person and while the drone / remote camera
// has the view. Needs VR HUD on (its overlays).
inline bool kCentreDot = true;
// DRONE HEAD LOOK (stereo.cpp SCENE VIEW / DRONE STEER, 2026-12-24; user: "Fix the Armaros drone aim issue. Part of the issue if
// not the entire issue is that head look moves view and ui in the drone view, but not the aim. The aim was follow the right stick
// input but because I couldn't see where the reticle was actually resting I couldn't test for drift"). In a drone / remote camera
// (the stereo scene view) the game aims along ITS camera's forward (the right stick turns it), while the eyes are that camera with
// the headset's look on top -- so where you look is not the aim whenever the head turns. Only the drone / remote camera; cutscenes
// and conversations keep "Scenes: headset look on top". This row decides the drone instead of that one:
//   0 Off: the eyes are the drone camera exactly (no head look) -- the aim is the view centre.
//   1 Head look steers the drone (default): the eyes are a view base of ours with the headset on top, and the drone camera is
//     turned toward where you look by the virtual right stick (as CAMERA STEER on foot); your own right stick turns the view base,
//     so it still adds. An axis the game won't turn (a pitch limit, a camera it holds) follows the camera instead for 3 s.
//   2 Free look + true-aim marker: as before (the headset's look on top of the drone camera, room-fixed aim).
// In every mode the centre dot (kCentreDot) sits on the drone camera's forward -- the game's real aim -- and with "HUD placed per
// eye" the game HUD's centre is moved onto it too (hudeye.cpp). Choice names append-only.
inline int kDroneHeadLook = 1;
inline const char* const kDroneHeadLookNames[3] = {"Off: view = drone camera", "Head look steers the drone", "Free look + true-aim marker"};
inline char gDroneHeadLookNote[96] = "";
// A scene has the camera now (set by stereo.cpp FrameUpdate): the eyes are the game camera's transform (SCENE VIEW), and
// the camera steering and the third-person head follow are off.
inline volatile bool gSceneView = false;
// CONVERSATION UP (stereo.cpp FrameUpdate, 2026-12-14): the NPC conversation page (0x17) is up now. With it the depth blur
// and the backdrop are off whatever the profile (user: "the conversation world blur is still in effect"), and with
// kConversationThirdPerson the conversation is a scene (SCENE VIEW, CUTSCENE HEAD VIEW) like a cutscene.
inline volatile bool gConversation = false;
inline char gCutsceneNote[96] = "";
// CUTSCENE HEAD VIEW (stereo.cpp SCENE VIEW, game.cpp HeadBoneWorldView; 2026-12-14, user: "if the player skeleton is
// present, and within x meters, keep the camera on the head. With that option, an option to accept head animation or not.
// Outside of that distance restore the camera to the cinematic control."). In a cutscene shown in stereo, while the
// scene camera is within kSceneHeadMeters of the player's Head bone (0.5 m more to leave, so it doesn't flip at the
// edge), the eyes are on the Head bone (+ the user's own eye offset) instead of the scene camera, and the body pieces
// the user's own first-person profile hides are hidden. kSceneHeadAnim: the animated head's rotation is the view's base
// (the headset's turn on top), or only its position -- the base is then the head's level facing when the head view began.
// Only when the user's own view profile is a first-person one.
// (2026-12-23, user: 'Rename the scenes: stay in your head when close to "Scenes: First Person View Within" with an inline toggle
// and the distance number afterwards') One dashboard row: kSceneHeadMeters's, with kSceneHeadView as its inline toggle
// (Entry::lock + lockIsToggle); kSceneHeadView's own row is hidden and only saves it (same key).
inline bool kSceneHeadView = true;
inline float kSceneHeadMeters = 3.0f;
inline bool kSceneHeadAnim = true;
inline volatile bool gSceneHeadView = false; // the eyes are on the head in a cutscene now
inline char gSceneHeadNote[64] = "";
// SCENE DOUBLE (game.cpp scenedouble, stereo.cpp SCENE VIEW; 2026-12-17, user: in a conversation the body "that is not idle
// animated and part of the conversation does have a head, but it isn't wearing my headgear ... There was not visible body
// under me"). The 12-17 census (four talks, third person on and off): for a conversation the game freezes the player entity
// where it stood and plays the talk on a STAND-IN it makes 0.3-5 s in (or only when a theater part starts), 1-5 m away --
// 588 bones to the player's 596 (a 518-bone one in a theater part), 17 of the player's own non-base mesh pieces, no
// headgear. The eyes rode the frozen real head. On: the mod finds that double (a background search each second) and, in a
// conversation in third person, measures "Scenes: close = camera within" from its head; with third person off the eyes are
// always in its head. The pieces the user's profile hides on their own head are hidden on it while the eyes are inside.
// Nothing found: the player's own head, as before.
// (2026-12-23, user: 'Hide the "conversations: view from the scene double" setting') Row hidden; on by default, key still read.
inline bool kConversationSceneDouble = true;
inline volatile bool gSceneDoubleEyes = false;  // the eyes are in the scene double's head now (stereo.cpp)
inline volatile bool gConvDoubleWanted = false; // a third-person-off conversation is up (held 0.5 s through the page's drops)
inline char gSceneDoubleNote[64] = "";
inline float gUserEyeCm[3] = {0.0f, 9.25f, 6.15f}; // the user's own profile's eye offset from the Head bone (right / forward / up)
int UserViewProfile(); // the user's own view profile (also while a temporary one is in force)
// CONVERSATION CAMERA (game.cpp dlgcam): the game's dialogue camera (its shots, position, FOV); off = its update skipped.
// (2026-12-23: no row, fixed off -- DEPTH RANGE BLUR above.)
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
// it is measured -- since 2026-12-17 (HEAD HEIGHT VS PITCH) the median of 1 s bins of the LEVEL-LOOK eye height (the headset's
// height less its eye offset's pitch arc) while looking within 15 deg of level with the head still, the last 21 bins; a bin
// over 5 cm under the estimate (a held duck or a crouch: the button takes a lower height) is left out, and the height written
// moves toward the median by at most 0.5 cm per bin, each step down logged (2026-12-17 review: 15 cm and one step let a held
// duck become standing in ~11 s and jump the view up). Was the top end of the raw height (rising in ~2 s, sinking over ~60 s),
// which a look up within the gate raised for minutes. Written into the standing eye height.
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
// LEAN: SIDEWAYS ONLY (2026-12-23, user: "give me a toggle to ignore forward/backwards lean, allowing only lateral leaning (having
// the body not centered forward and backwards gets annoying)"). On: the head's forward / back offset (the body's facing) leans
// nothing -- the upper-body lean, Head Bone IK's spine lean / hip shift and the lean-to-move forward input ignore it; the view
// keeps your real head position. Sideways as before. Global (LeanRow).
inline bool kLeanSideOnly = false;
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
inline float kFollowMinInput = 0.35f; // (2026-12-14 evening: not the game's dead zone -- an input under it, e.g. the built-in 0.1,
                                      // only moves the body with MOVE STICK DEAD ZONE SKIP on, kMoveStickGameDeadzone)
// BODY FOLLOWS EPISODES (2026-12-14 evening; stereo.cpp; the investigation of user: "off centre", "can't move", the camera
// "forced back to the centre"): while your own left stick moves you there is no follow input (it was added to your stick
// and could cancel it); instead the recentre spot eases the head in to the stop distance over this many seconds, so the
// body is already under you when you let go -- a small world shift during your own movement. 0 = off (the follow then
// waits for you to let go).
inline float kFollowStickReanchorS = 0.3f;
// TURN ABOUT THE HEAD (same evening; stereo.cpp, FIRST PERSON HEAD BONE on foot with Body Follows): a turn stick turn keeps
// the head's place in the world -- the view turns about the head, not the body, and the follow brings the body under it --
// instead of swinging the head (and the eyes riding it) round the body by its offset.
inline bool kFollowTurnAboutHead = true;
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
// HANDS AT THE SOLVE (2026-12-16; game.cpp RefreshHandTargets, stereo.cpp NewestHandRel; user: the gun "hitches and jumps a
// cm or so" crossing straight ahead, and moves "very choppy"). First Person Head Bone, on foot:
//   kHandsNewestSample -- the hands are placed again at the pose solve from the newest controller sample, on the Head bone
//     the solve just posed (they used the sample from two frame callbacks before the image's head, ~70 ms at 28 fps, and
//     the previous frame's Head bone);
//   kSolveFreshBodyTurn -- the solve reads the character's rotation itself instead of the previous frame callback's, so a
//     capsule turn between the two no longer swings the drawn body, hands and gun against the view.
inline bool kHandsNewestSample = true;
inline bool kSolveFreshBodyTurn = true;
inline char gHandsNewestNote[96] = "-";
inline char gSolveTurnNote[96] = "-";
// HANDS ON THE GUN (2026-12-10; game.cpp): while the gun is held, the weapon hand -- and the off hand while it holds the
// gun -- are put where the game's own animation holds the gun (the hand in the gun's frame, learnt from the animation
// each frame), not at the controller; the gun itself still follows the controller.
inline bool kHandsOnGun = true;
// OFF HAND: THE GAME'S EXACT GRIP (2026-12-29; game.cpp LearnAnimHands): the off hand on the gun placed in wb-HandLeft's frame as the
// game's own hand holds it (learnt only while the game's hand is on that bone), not palm-on-the-bone with a drifting rotation.
inline bool kOffHandGameGrip = true;
inline char gOffHandGripNote[96] = "-";
inline bool kWeaponToController = true;   // the gun follows Prop_RightHand (game.cpp GUN ATTACHMENT); without the arm IK
                                           // Prop_RightHand also goes to the weapon hand's controller (game.cpp WEAPON SOCKET)
inline bool kGunUseGrip = true;            // (2026-11-29) the gun held by its grip bone wb-HandRight on the IK'd hand bone (the
                                           // weapon hand's RightHand / LeftHand); off: its root on Prop_RightHand
// TWO-HANDED GRIP (2026-12-02, from MOHW VR; game.cpp): the off hand's grip near the barrel line holds the gun with both
// hands -- it turns about its grip so its wb-HandLeft points at the off hand, and the off hand's IK goes onto it.
// The grab: the off hand inside the weapon's SECONDARY GRIP BOX (WEAPON PROFILES; it replaced the barrel-line radius / reach).
inline bool kTwoHandedGrip = true;
// MANUAL RELOAD (2026-12-02, game.cpp): the off hand pulls the gun's own magazine piece (its bone moved to the hand);
// where that write doesn't hold, the piece is hidden and the game's dropped magazine stands in (DroppedMag). Takes a new
// one from the pouch slot and seats it; no firing in between.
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
// (2026-12-16 evening, user: the magazine should "follow my hand out ... exactly") no stretch by default, under a NEW ini key
// (MagPullStretchCm) so the saved 1.5 no longer applies; the row still allows MOHW's stretch-first feel.
inline float kMagPullForceCm = 0.0f;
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
// THE MAGWELL SNAP (2026-12-16; user: magazines pulled from the magwell "should lerp to the hand transform at a static transform,
// with the exception of the vertical axis being wherever the magazine was gripped at ... That or the free grab"): once out of
// the magwell (it follows the magwell line until then) the gun's magazine glides into the hand like a pouch one -- the same
// choices and hold rows as kPouchSnap; default at the grip's height. 2 = as grabbed (the free grab, as before).
inline int kMagwellSnap = 1;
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
// (2026-12-15 batch 2, user: "I would also like to add two extra hip grip slots, hip rear, one on each side") 9 / 10 the rear
// hips, APPENDED: every saved key ("Slot<n>...") and index keeps its meaning (the pouch stays 8). Every per-slot table below
// is sized by its initializer and checked against kSlotCount (a short one would zero-fill silently: the old 9-entry anchor
// list in game.cpp would have made every slot invalid).
constexpr int kSlotCount = 11;
constexpr int kSlotPouch = 8;
inline const char* const kSlotNames[] = {"Left stomach",  "Right stomach", "Left chest",     "Right chest",    "Left hip",     "Right hip",
                                         "Left shoulder", "Right shoulder", "Magazine pouch", "Left hip rear", "Right hip rear"};
static_assert(sizeof(kSlotNames) / sizeof(kSlotNames[0]) == kSlotCount, "a name per slot");
// The bone each slot's box sits on (game.cpp BODY SLOTS, point 6): the stomach Spine1, the chest / pouch Spine2, the hips Hips
// (else the hips bone), the shoulders the arms' parents. The hips' boxes turn with the hips (right = thigh to thigh, up = the
// model's), every other box with the chest (shoulder to shoulder, spine to neck). (Replaced game.cpp's hard-coded anchor list
// and its "(i == 4 || i == 5) ? hips : chest" frame choice, 2026-12-15 batch 2.)
enum SlotBone
{
    kOnSpine,
    kOnChest,
    kOnHips,
    kOnShoulderL,
    kOnShoulderR,
};
inline constexpr int kSlotBone[] = {kOnSpine, kOnSpine, kOnChest, kOnChest, kOnHips, kOnHips, kOnShoulderL, kOnShoulderR, kOnChest, kOnHips, kOnHips};
static_assert(sizeof(kSlotBone) / sizeof(kSlotBone[0]) == kSlotCount, "a bone per slot");
inline int kSlotEdit = 0;            // the dashboard's slot selector (which slot the rows below it edit)
// (2026-12-14, user: move the gun grip settings "(per gun still) into the grip slot section") The selector also picks the
// gun's two boxes (kSlotCount = magazine box, kSlotCount + 1 = grip box); their rows stay per weapon (settings.cpp PerWeapon).
// (2026-12-15 batch 2: the gun's boxes after the rear hips -- a saved SlotEdit of 9 / 10 now selects a rear hip: only the selector.)
// (2026-12-23, DASHBOARD REORGANISED; user: "Make the NVG settings appear only when the NVG grip box is selected in Grip Slots")
// kSlotCount + 2 = the NVG grab box: the NVG grab rows show only with it selected (settings.cpp EntryVisible). Appended.
// (2026-12-24, user: "can you place the nvg box before the gun grip and magazine box?") Reordered: the NVG grab box right after the
// body slots, then the gun's magazine and grip boxes (a selector only: a saved SlotEdit just opens on another entry).
constexpr int kSlotEditNvg = kSlotCount;
constexpr int kSlotEditMag = kSlotCount + 1;
constexpr int kSlotEditGrip = kSlotCount + 2;
// (2026-12-24, user: "These mechanics all need grip boxes, and attachments need to add their grip boxes to the list so I can
// manually select them as well") Appended: the reload mechanism's 5 boxes (kMechBox*), then the 5 attachment sockets' boxes
// (kAttachBox*; picking one also selects it in Attachments). All per weapon.
constexpr int kSlotEditMech0 = kSlotCount + 3;
constexpr int kSlotEditAttach0 = kSlotEditMech0 + 5;
inline const char* const kSlotEditNames[] = {"Left stomach", "Right stomach", "Left chest", "Right chest", "Left hip", "Right hip",
                                             "Left shoulder", "Right shoulder", "Magazine pouch", "Left hip rear", "Right hip rear",
                                             "NVG grab box", "Gun: magazine box (this gun)", "Gun: grip box (this gun)",
                                             "Gun: charging handle / slide (this gun)", "Gun: bolt catch / slide stop (this gun)",
                                             "Gun: feed cover (this gun)", "Gun: belt (this gun)", "Gun: feed tray (this gun)",
                                             "Attachment: scope (this gun)", "Attachment: side rail (this gun)",
                                             "Attachment: underbarrel / foregrip (this gun)", "Attachment: muzzle device (this gun)",
                                             "Attachment: stock (this gun)"};
static_assert(sizeof(kSlotEditNames) / sizeof(kSlotEditNames[0]) == kSlotEditAttach0 + 5,
              "the slots, the gun's two boxes, the NVG grab box, the 5 mechanism boxes, the 5 attachment boxes");
constexpr int kSlotEditLast = kSlotEditAttach0 + 4;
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
// ATTACHMENT BOXES (2026-12-24; Grip Slots' "Slot" list, kSlotEditAttach0 + n; per weapon "AttachBox..."): each socket's grab box
// -- for moving it (Move attachments on) and for its action (off) -- offset from the socket (cm, the gun's frame) and sized
// (was the fixed {7,14,8} {7,12,7} {7,12,10} {6,14,6} {8,16,12}).
inline float kAttachBoxOffCm[kAttachCount][3] = {};
inline float kAttachBoxSizeCm[kAttachCount][3] = {{7, 14, 8}, {7, 12, 7}, {7, 12, 10}, {6, 14, 6}, {8, 16, 12}};
inline bool kAttachLock[kAttachCount][6] = {{false, false, false, true, true, true}, {false, false, false, true, true, true},
                                            {false, false, false, true, true, true}, {false, false, false, true, true, true},
                                            {false, false, false, true, true, true}};
inline char gAttachNote[96] = "-";
inline bool kShowBodySlots = false;  // the slot view: every box drawn where it is (slotview.cpp)
// (2026-12-15 batch 2) The rear hips: just behind the front hip boxes (front X 14..30, Y -11..11; rear X 7..23, Y -27..-11 --
// no overlap: SlotResolve's strict ">" would give an overlap to the lower index), on the hips bone, the hips' frame.
inline float kSlotOffCm[][3] = {{-12, 14, 0}, {12, 14, 0},  {-12, 14, 0}, {12, 14, 0}, {-22, 0, -8},    {22, 0, -8},
                                {0, -14, 12}, {0, -14, 12}, {0, 30, 5},   {-15, -19, -6}, {15, -19, -6}};
inline float kSlotSizeCm[][3] = {{16, 16, 16}, {16, 16, 16}, {16, 16, 16}, {16, 16, 16}, {16, 22, 24},  {16, 22, 24},
                                 {22, 22, 22}, {22, 22, 22}, {40, 40, 40}, {16, 16, 22}, {16, 16, 22}};
inline int kSlotPriority[] = {4, 4, 5, 5, 4, 4, 3, 3, 6, 4, 4};
static_assert(sizeof(kSlotOffCm) / sizeof(kSlotOffCm[0]) == kSlotCount && sizeof(kSlotSizeCm) / sizeof(kSlotSizeCm[0]) == kSlotCount &&
                  sizeof(kSlotPriority) / sizeof(kSlotPriority[0]) == kSlotCount,
              "an offset, size and priority per slot");
// SLOT ACTIONS. 0..14: the SteamVR pad buttons (vr_input.cpp kPadActions), held on the virtual pad while the grip stays held.
// (2026-12-15 batch 2, user: "I want all game input actions accessible to our grip slots"; earlier: weapon selection without
// keyboard input; plan scratchpad inv2/actions.txt A + its review.) 15..35: the game's OWN input actions by id -- queued once
// on the grip press through the game's action queue (GRB.exe+1248270, game.cpp SLOT GAME ACTIONS), no keyboard and no pad
// button: the game's menus, vehicles and other blocked contexts still filter them. 36: "Custom game action id" (the slot's
// Slot<n>GameId / Slot<n>GameHold rows). The weapon ids (0x3B..0x41, 0x53) answer only the GUN hand's grip (an off hand
// missing the pouch into a stomach box never swaps weapons); items, HUD and custom ids either hand.
// APPEND ONLY: the saved value is the index (a later mod action, e.g. "Swap headgear", goes after the last entry: 38 now).
// "Swap weapon" is the game's Y tap: it waits out the game's double-tap window (~0.9 s) and acts on release; the direct
// selects don't wait.
// (2026-12-15 batch 3, THE CYCLE VISION FIX -- plan scratchpad inv3r/nvggrab.txt F1 / F2 with verify2 nvggrab 5: id 0x43, which
// the old "Cycle vision" (34) sent, is the d-pad right's OTHER id -- its only consumer GRB.exe+34CB210 cycles the inventory's
// category-3 items (GRB.exe+21948B0); in all 11 game-ADS d-pad-right presses 0x43 was on with no vision change. 34 keeps its id
// and index (a saved "34" still sends 0x43), renamed "Cycle items (d-pad right)"; the vision cycle is 0x38 (LIKELY
// cycleVisionMode: on in every press that changed vision -- off -> thermal -> night vision -> off), APPENDED at 37, after the
// custom id, so every saved index keeps its meaning. Whether 0x38 alone cycles is still untested: the pad always sends both.)
constexpr int kSlotActionCount = 38;
constexpr int kSlotActionFirstGame = 15;  // the first game action
constexpr int kSlotActionCustom = 36;     // "Custom game action id" (the only index without a fixed id: SlotGameId / SlotGunHandOnly)
constexpr int kSlotActionCycleVision = 37; // "Cycle vision (NV / thermal)" = 0x38 (batch 3)
constexpr int kGameActionIds = 672;       // the game's action ids 0..0x29F (21 dwords of its bitmaps)
inline const char* const kSlotActionNames[] = {
    "None", "A", "B", "X", "Y", "Left stick click", "Right stick click", "D-pad up", "D-pad down", "D-pad left", "D-pad right",
    "Start / menu", "Back / view", "Left bumper", "Right bumper",
    // (15..) the game's own actions
    "Weapon primary", "Weapon sidearm", "Weapon secondary", "Swap weapon (game's delay)", "Sidearm toggle", "Next weapon",
    "Previous weapon", "Holster", "Item 1", "Item 2", "Item 3", "Item 4", "Item 5", "Item 6", "Item 7", "Item 8", "Item 9",
    "Cycle items", "Cycle items (d-pad left)", "Cycle items (d-pad right)", "Toggle HUD", "Custom game action id",
    // (37.., batch 3) appended after the custom id
    "Cycle vision (NV / thermal)"};
inline const unsigned short kSlotActionMask[] = {0,      0x1000, 0x2000, 0x4000, 0x8000, 0x0040, 0x0080, 0x0001, 0x0002, 0x0004,
                                                 0x0008, 0x0010, 0x0020, 0x0100, 0x0200, 0,      0,      0,      0,      0,
                                                 0,      0,      0,      0,      0,      0,      0,      0,      0,      0,
                                                 0,      0,      0,      0,      0,      0,      0,      0};
// The game action id of each choice; -1 = a pad button (or None), the custom choice's id is the slot's kSlotGameId.
// 0x3E / 0x3F / 0x40 select weapon slot 0 / 1 / 2 (primary / sidearm / secondary -- slot 1 is the one the Y swap leaves
// out), 0x3B the Y swap, 0x41 to / from the sidearm, 0x3C / 0x3D next / previous, 0x53 holster; 0x1E0..0x1E8 the 9
// direct item selects (which item each is: the game's data -- test), 0x44 / 0x42 / 0x43 the item cycles (0x42 d-pad left's,
// 0x43 d-pad right's: category-3 items, NOT vision -- batch 3); 0x17C the HUD toggle; 0x38 the vision cycle (37, batch 3).
inline const short kSlotActionGameId[] = {-1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,
                                          -1,    -1,    0x3E,  0x3F,  0x40,  0x3B,  0x41,  0x3C,  0x3D,  0x53,  0x1E0, 0x1E1, 0x1E2,
                                          0x1E3, 0x1E4, 0x1E5, 0x1E6, 0x1E7, 0x1E8, 0x44,  0x42,  0x43,  0x17C, -1,    0x38};
static_assert(sizeof(kSlotActionNames) / sizeof(kSlotActionNames[0]) == kSlotActionCount &&
                  sizeof(kSlotActionMask) / sizeof(kSlotActionMask[0]) == kSlotActionCount &&
                  sizeof(kSlotActionGameId) / sizeof(kSlotActionGameId[0]) == kSlotActionCount,
              "a name, pad mask and game id per slot action");
// The weapon ids: only the gun hand's grip takes a slot with one of these (game.cpp SlotResolve).
inline bool GunHandGameId(int id) { return (id >= 0x3B && id <= 0x41) || id == 0x53; }
// (2026-12-15 batch 2, user: "I'd like both stomach slots to default to primary, the shoulders to default to secondary, and
// hips to be pistol. If there are quick item slots right chest should be 1 and left should be 2"; the rear hips None.) Also
// the Slot<n>Action lines of default_settings.h; the user's own bpvr_settings.ini still overrides both.
inline int kSlotAction[] = {15, 15, 24, 23, 16, 16, 17, 17, 0, 0, 0};
// CUSTOM GAME ACTION (per slot, shown only for that slot with its action at "Custom game action id"; never for the pouch):
// the id (0..671; the note shows it in hex, as every log does) and whether it is held -- queued every frame while the grip
// holds the slot -- instead of once on the press.
inline int kSlotGameId[] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
inline bool kSlotGameHold[] = {false, false, false, false, false, false, false, false, false, false, false};
inline char gSlotGameIdNote[kSlotCount][32] = {};
static_assert(sizeof(kSlotAction) / sizeof(kSlotAction[0]) == kSlotCount && sizeof(kSlotGameId) / sizeof(kSlotGameId[0]) == kSlotCount &&
                  sizeof(kSlotGameHold) / sizeof(kSlotGameHold[0]) == kSlotCount,
              "an action, custom id and hold per slot");
void RefreshSlotGameIdNotes(); // (settings.cpp: the notes' hex, after a load or a change)
// ATTACHMENT ACTIONS (2026-12-15 batch 3; user: "since we have grip slots for attachments on a rifle to move those attachments, we
// should also allow them to be assigned actions, such as gripping a scope switches to the alternate, etc."; plan scratchpad
// inv3r/attachgrip.txt A-F with verify2's attachgrip corrections 1-12; game.cpp ATTACHMENT ACTIONS). With "Move attachments" OFF
// the off hand's grip in an attachment's box runs that attachment's action (with it ON the grip drags, as before). The game's
// own switches are input action ids its attachment handler (vtable GRB.exe+4A26DB0, update GRB.exe+34CC440) maps to the
// attachment slots of [[gun item +0xD8]] +0x88 + 4 * slot: 0x56 -> 4 the scope (the alternate sight), 0x5A -> 2 the muzzle /
// suppressor, 0x59 -> 6 the trigger (fire mode), 0x57 -> 7 the underbarrel, 0x58 -> 3 the rail (no live context seen: does
// nothing, LIKELY). 0x56 / 0x57 / 0x59 are bound only in the game's ADS context (FastTuning), 0x5A in gameplay too.
struct AttachAct
{
    const char* name;
    unsigned short id; // the game's input action id (0 = none)
    signed char slot;  // its attachment slot in [[item +0xD8]] +0x88 (-1 none)
};
constexpr int kAttachActCount = 6;
inline const AttachAct kAttachActs[kAttachActCount] = {
    {"None", 0, -1}, {"Switch sight", 0x56, 4}, {"Muzzle / suppressor", 0x5A, 2}, {"Fire mode", 0x59, 6}, {"Underbarrel mode", 0x57, 7},
    {"Rail mode (untested)", 0x58, 3}};
// The "Action on grip" choice: the attachment actions above, reserved room for more (empty names: the dashboard steps over
// them), then -- from the FIXED offset kAttachActSlotBase, so a later attachment action never shifts a saved value -- the
// grip-slot actions passed through (a pad button held while gripped, or a game action queued on the press), "None" and
// "Custom game action id" left out (no id row for attachments). The gun hand's weapon ids are listed but never fire: only
// the off hand grips the attachments.
constexpr int kAttachActSlotBase = 16;
constexpr int kAttachChoiceCount = kAttachActSlotBase + kSlotActionCount - 2;
static_assert(kAttachActCount <= kAttachActSlotBase, "the attachment actions fit below the grip-slot passthrough");
// An "Action on grip" value -> its grip-slot action index (-1: not a passthrough value).
inline int AttachChoiceSlotAction(int v)
{
    if (v < kAttachActSlotBase || v >= kAttachChoiceCount)
        return -1;
    int a = v - kAttachActSlotBase + 1; // (1..: "None" left out)
    if (a >= kSlotActionCustom)
        ++a; // ("Custom game action id" left out)
    return a < kSlotActionCount ? a : -1;
}
struct AttachActionNameTable
{
    const char* names[kAttachChoiceCount];
    AttachActionNameTable()
    {
        for (int v = 0; v < kAttachChoiceCount; ++v)
        {
            const int a = AttachChoiceSlotAction(v);
            names[v] = v < kAttachActCount ? kAttachActs[v].name : a >= 0 ? kSlotActionNames[a] : "";
        }
    }
};
inline const AttachActionNameTable kAttachActionNames;
// Per attachment TYPE (not per weapon: settings.cpp PerWeapon skips Choice rows): Scope = Switch sight, Muzzle device = Muzzle /
// suppressor, Side rail / Underbarrel / Stock = None (verify2 8: the underbarrel's box always overlaps the two-handed grip box).
inline int kAttachAction[kAttachCount] = {1, 0, 0, 2, 0};
// AIM BRIEFLY TO SWITCH: outside the game's ADS the switch is held back by the game (0x56 / 0x57 / 0x59 live only in its ADS
// context) -- the game's ADS (LT) is held for the switch, then let go (game.cpp AttachHoldsLt, hooks.cpp AddVrPad).
inline bool kAttachActAim = true;
// QUICK TAP INSIDE THE TWO-HANDED GRIP BOX (batch 3 review M2): for an attachment box that overlaps the two-handed grip box (the
// scope / muzzle on SMGs, short rifles, pistols). Off: a press the two-handed grip took never runs that attachment's action (a
// fumbled support-hand grab can't switch the sight or suppressor); on: a release within 0.35 s runs it.
inline bool kAttachActInGripTap = false;
inline char gAttachActNote[96] = "-";
// NVG GRAB (2026-12-15 batch 3; user: "I'd also like to be able to swing the NVGs down by grabbing them, maybe a quick on off grip
// to toggle the dpad action for them"; plan scratchpad inv3r/nvggrab.txt with verify2's nvggrab corrections 1-9; game.cpp NVG
// GRAB). A quick grip (within kNvgGrabTapSec) in a box on the goggles -- the NVG's own gear bones (layer 0108 under the Head) --
// sends the game's vision cycle; a longer hold falls through to the grip slot under the hand. The game's vision is a 3-state
// cycle off -> thermal -> night vision -> off (no direct on / off action): "On / off" taps through it to the target (night
// vision by default: the goggles swing down / up), "Cycle" taps once. Priority against the slots' (3-6); either hand.
inline bool kNvgGrab = true;
// (2026-12-16, user: the grab "only triggered night vision, did not switch between modes") Cycle is the default now, under a
// NEW ini key "NvgGrabDoes" so the On / off saved as the old default no longer applies.
inline int kNvgGrabMode = 1;
inline const char* const kNvgGrabModeNames[2] = {"Toggle: off <-> Goggles on =", "Step through the modes (d-pad right)"};
inline int kNvgGrabOnMode = 0;
inline const char* const kNvgGrabOnModeNames[2] = {"Night vision", "Thermal"};
inline int kNvgGrabSend = 0;
inline const char* const kNvgGrabSendNames[3] = {"Game action 0x38 (cycle vision)", "Game actions 0x38 + 0x43", "Pad d-pad right"};
inline float kNvgGrabTapSec = 0.35f;
inline bool kNvgGrabNoGoggles = false;
inline float kNvgGrabOffCm[3] = {0.0f, 0.0f, 0.0f};   // from the goggles, the head's frame: right / forward / up
inline float kNvgGrabSizeCm[3] = {16.0f, 14.0f, 14.0f}; // width / depth / height
inline int kNvgGrabPriority = 7;
inline char gNvgGrabNote[96] = "-";
// WRITE INPUT BINDINGS (Diagnostics button, 2026-12-15 batch 2; game.cpp): every input context the game's action manager
// [GRB.exe+5A67238] has (pushed layers and all registered ones), each action id with its bindings (device, codes) into
// bpvr_input_bindings.txt -- collected on the game thread, written by a worker thread. To name the ids against the game's
// Controls menu.
bool ConsumeInputBindingsButton();
inline char gInputBindingsNote[96] = "every action id and its keys / buttons";
// STOWED PRIMARY ON THE STOMACH (2026-12-15 batch 2, user: "place the primary weapon socket on the stomach with the ability to
// offset, and for it to swap when in left handed mode"; game.cpp STOWED PRIMARY). The game hangs the stowed primary on a
// gear-rig bone (hash 0x48674E6D, bone 509 / 517 with NVGs -- found by hash); in first person that bone is placed at the
// stomach (Spine1, the stomach slots' frame) at point 6 and the game's own local put back at the frame callback, as the gun
// drive does for the gun in the hands (visual only). Offsets in the stomach's frame (right / forward / up, cm) of the gun's
// rear end (its root -- the gun's barrel is its +Y, its top +Z); the turn: pitch about right (+ muzzle up), yaw about up
// (+ muzzle left), roll about the barrel. With the gun in the left hand right, yaw and roll are mirrored. Global, not per
// profile. Defaults: the rear (the stock) up at the right chest, the barrel down-left at 45 deg across the stomach (a
// right-handed patrol carry), the gun's right side (ejection port) out, the magazine toward the right hip.
inline bool kStowPrimaryFront = true;
inline float kStowPrimaryCm[3] = {22.0f, 20.0f, 20.0f};
inline float kStowPrimaryDeg[3] = {-45.0f, 90.0f, 0.0f}; // pitch, yaw, roll
inline char gStowNote[96] = "draw another weapon";
inline char gReloadNote[96] = "-";
// The game's own dropped magazine (the reload animation spawns it at the well): 0 left alone, 1 held in the off hand
// until the grip is let go (then the game's physics has it), 2 hidden. Acts on the one found by the fallback search --
// started only while the gun's own piece doesn't (yet) follow the hand, e.g. a pull on a newly seen gun before our stage
// write is seen to survive; 0 also skips the baseline memory scan. With No game reload animation, the game spawns none
// when the reload's animation request is dropped (the "NOT dropped" case still spawns one).
inline int kDroppedMag = 2;
// NO GAME RELOAD ANIMATION (2026-12-03, user: "stop the animation from happening not fight it"): the reload action's start
// (GRB.exe+22F2CC0) asks for the animation with signal 0x760BE06 through [animation component+0x110] slot +0x28; that
// object gets a vtable copy dropping it after our pull. The action (ammo, replication) still runs and ends at the seat.
inline bool kReloadAnimBlock = true;
// BLOCK AUTOMATIC RELOAD ON EMPTY (2026-12-20, user: "I would like you to create a toggle blocking automatic reloads on empty";
// game.cpp AutoReloadOptionFrame / AutoReloadHoldTrigger). The game's reload decision GRB.exe+34FDD10 starts a reload
// unasked only while the gun is empty (magazine and chamber 0): when its per-weapon-class byte [[GRB.exe+5B544C8]+0xAB+class]
// is set, or when the trigger (input 0x60, RT) is pulled. On: those bytes held at 0 (the game's values put back when turned
// off), and the trigger held back from the game while the gun in the hands is empty. X, the pad / slot reload actions and the
// manual reload still reload. Works in every profile (input level), not in a vehicle or a menu.
inline bool kBlockAutoReload = true;
inline char gDropNote[96] = "0 leave, 1 in the hand, 2 hide";
// RELOAD TRACE (test, game.cpp ReloadTraceFrame): the gun, its components, the weapon item and the player entity get
// vtable copies that log, from the magazine pull for 3 s, each function the reload calls that wasn't called before.
inline bool kReloadTrace = true;
// WEAPON MECHANICS (2026-12-24, v0.1, game.cpp RELOAD MECHANICS / ReloadMechFrame / MechApply, mechsound.cpp; user: "a more
// nuanced weapon reload system ... based on the animations of the guns themselves. Like an lmg has a bolt that needs locked to
// the rear, the feed tray cover that needs to be lifted, then the ammo belt needs to be placed on the feed tray ... An m4 on empty
// has a bolt lock to the rear ... either the bolt release needs pressed or the charging handle pulled back and released. An AK
// has a hinged magazine with a charging handle on the side"). The gun's own mechanism bones (wb-ChargingHandle, wb-BoltCarrier,
// wb-CoverBoard, wb-Chain0..4) driven by the off hand, after the manual reload's magazine. Gate: kReloadMech && kManualReload &&
// FirstPersonFeatures(). No game calls: bone writes at the gun's animation stages (as the magazine / attachments), the trigger
// held on our own VR pad, sounds from the mod's own WAV files.
inline bool kReloadMech = true;
inline char gMechNote[128] = "-";
// The mechanism of the gun in the hands, PER WEAPON (an Int, not a Choice: settings.cpp PerWeapon skips Choice rows; listed there
// by key): 0 auto (from its bone names), 1 none, 2 AR-15 (M4), 3 AK (side handle, rock-in magazine), 4 belt-fed (feed cover, belt),
// 5 pistol (slide), 6 side cocking handle (HK / SCAR). gMechKindNote names the value and what auto found.
inline int kReloadMechKind = 0;
inline char gMechKindNote[96] = "0 auto";
inline bool kReloadMechChamber = true;  // an empty gun's new magazine fires only after the handle is racked / the bolt catch pressed
inline bool kReloadMechBoltLock = true; // the bolt (AR / side cocking / pistol slide) drawn locked back while the gun is empty
// CHARGING HANDLE: GRAB ANYWHERE IN ITS GRIP BOX (2026-12-30, game.cpp ReloadMechFrame's press; user: "charging handles show be
// able to be pulled as long as theh hand is in the grip slot, not only if it's directly behind it"). On: a grip press anywhere in
// the handle's box (a pistol's slide's: Grip Slots' "Gun: charging handle / slide", the box "Show grip slots" draws) grabs it,
// whether or not a round waits to be chambered, and also with the hand in another box at the same time (an attachment's action,
// a body slot, the magazine box). One exception (2026-12-30 review): with nothing to rack, where the handle's box overlaps the
// support grip box the press stays the two-handed grip's, as before (a high support grip under a side-cocking gun's handle, a
// pistol's cup beside the frame); with a round waiting the whole box is the handle's. The pull is the hand's move back along the
// barrel from where it gripped, up to the travel (as before). Off: the old test -- with nothing to rack only the inner half of
// the box and none of those other boxes, and always the nearer centre against the magazine / support grip boxes. The feed cover
// keeps the old test. Global.
inline bool kReloadMechHandleAnywhere = true;
// MECHANISM BOXES (2026-12-24, user: "These mechanics all need grip boxes"): per weapon (settings.cpp PerWeapon "MechBox..."),
// picked in Grip Slots' "Slot" list (kSlotEditMech0 + n) and drawn with "Show grip slots". The offset (cm, the gun's frame: right /
// forward along the barrel / up) moves the box from where the mechanism puts it (the handle where it is now, the cover's rear as it
// turns, the hanging belt's end); the size is its width / depth / height (a pistol's slide box x 1.3; a box with nothing pending
// takes presses only inside half of it, as before). Replaces the one global "Mechanism grab box" size (6 cm).
// (The 5th, the feed tray, is where a held belt is let go to place it -- the cover open.)
constexpr int kMechBoxCount = 5;
inline const char* const kMechBoxNames[kMechBoxCount] = {"Charging handle / slide", "Bolt catch / slide stop", "Feed cover", "Belt",
                                                         "Feed tray (place the belt)"};
inline float kMechBoxOffCm[kMechBoxCount][3] = {};
inline float kMechBoxSizeCm[kMechBoxCount][3] = {{6, 6, 6}, {4.2f, 4.2f, 4.2f}, {6, 6, 6}, {6, 6, 6}, {7.8f, 7.8f, 7.8f}};
inline float kReloadMechTravel = 1.0f;  // x the built-in handle / bolt travel (AR 7, AK 9, belt 8, side 7, pistol 3.5 cm)
inline float kReloadMechChamberPct = 80.0f; // a pull past this share of the travel, then let go = racked
inline float kReloadMechCoverDeg = 75.0f;   // the belt-fed feed cover's open angle
inline float kReloadMechRockDeg = 15.0f;    // the AK magazine's rock-in about its front lug (0 = straight in, as the AR)
inline float kReloadMechKick = 1.0f;        // the gun's reaction to the hands' pulls / pushes / slams (0 = off)
inline bool kReloadMechSounds = true;       // the mod's own WAVs from bpvr_sounds\ (a missing file plays nothing)
inline float kReloadMechVolume = 80.0f;     // %
inline bool kReloadMechBoneLog = true;      // MECH BONE WATCH: which mechanism bones the game's own clips move (log, capped)
// RELOAD LEARN (2026-12-24, v0.1; game.cpp RELOAD LEARN, reloadlearn.cpp; user: "Can you view the data of reload animations, to see
// if they have some sort of system for playing sounds themselves, or even seeing what gun bones are modified and how so we can create
// a default profile for each"). "Learn this gun's reload" (a button, ReloadMechLearn): armed, the next reload of the gun in the hands
// keeps the game's animation (X; the "No game reload animation" drop is skipped for it) and records the gun's mechanism bones, the
// magazine's path and the clips' audio events; the result is that gun's block in bpvr_reload_profiles.txt. A learnt gun's handle
// travel / feed cover angle replace the kind's built-in ones, its magazine slides in along the learnt path, and its mechanism sounds
// can be the game's own (kReloadMechSoundSource 0: the learnt Wwise event through GRB.exe+10E3B00; a step with none learnt, or the
// call off, plays the WAV). "Mechanism sounds" (kReloadMechSounds) stays the on / off for both (its old key kept).
// Choice values append-only: 0 Game's (learnt), 1 WAV files, 2 Off.
inline int kReloadMechSoundSource = 0;
inline const char* const kReloadMechSoundSourceNames[3] = {"Game's (learnt)", "WAV files", "Off"};
inline char gReloadLearnNote[128] = "this gun: not learnt";
// AUTOMATIC LEARNING (2026-12-25; user: "We should make learning automated: If we haven't observed a reload on empty and one not on
// empty, learn the animation and auto assign the sounds, reload on empty is the authoritative version, reload on non empty only until
// a reload on empty. After that we shouldn't have to learn anymore and the animation should never be allowed to play"). On: a gun in
// the hands with no learnt reload, or only a partial one and empty now, is armed by itself (its next reload plays the game's
// animation and is learnt); a gun learnt from an empty reload never plays the game's reload animation again (any reload's request
// dropped, not only the manual reload's).
inline bool kReloadMechAutoLearn = true;
bool ConsumeReloadLearnButton();
// RELOAD SOUNDS (2026-12-25; user: "Can I play these sounds at will to attempt to ID them?" -> "Maybe just give each gun a sounds
// profile, with an inline play button to hear it then a reload step assignment. It should be a number of profiles within the
// reload profile of that gun" -> "Instead of a list it needs to be a profile selection, with 2 settings per, play and what part of
// the reload the sound should do; I can't see the inline play button due to our columns"). Three rows at the bottom of the Reload
// section (while Weapon mechanics is on and the gun in the hands has learnt sounds): "Sound" picks one of the gun's learnt sounds
// (its note: the Wwise id, when it played in the learnt reload, the same sound's other number); "Play this sound" (the game's own
// sound call, whatever "Mechanism sounds" says); "Its reload step" (a choice). Live selectors, never saved: game.cpp
// ReloadSoundsFrame fills them from the gun's learnt profile each frame and writes a changed step to bpvr_reload_profiles.txt.
constexpr int kReloadSoundMax = 24;  // (= reloadlearn::kMaxSounds)
inline int kReloadSoundPick = 1;     // 1-based, the picked sound (stepped by the dashboard, wrapping over gReloadSoundCount)
inline int kReloadSoundStep = 0;     // the picked sound's step: 0 = not mapped, 1.. = reloadlearn::kMomentNames index + 1
inline char gReloadSoundPickNote[96] = "";
inline volatile int gReloadSoundCount = 0; // the gun's learnt sounds (0: the rows hidden)
inline const char* const kReloadSoundMomentNames[11] = {"Not mapped",  "Magazine out", "Magazine in", "Handle back",
                                                        "Handle forward", "Bolt release", "Bolt lock",   "Cover open",
                                                        "Cover close", "Belt grab",    "Belt place"};
bool ConsumeReloadSoundPlay();  // "Play this sound" pressed
int ConsumeReloadSoundEdit();   // the picked sound's new step + 1 (0 = no edit)
// VR HUD (2026-12-16, vrhud.h / vrhud.cpp / hudsrc.cpp; user: "X to Loot" popping up on the secondary hand where X is, "right
// stick to carry" above the primary hand, a compass that can point to world markers / objectives with a pick of which one,
// the ammo on the top of a magazine readable by pulling the magazine out). The mod's own panels as SteamVR overlays on the
// controllers; the game's HUD is never changed (world markers untouched). Shown only in stereo, in game (no menu page, no back
// menu) and first person: `kVrHud && FirstPersonFeatures()` (Third Person keeps the game's HUD). Global (not per profile).
// Offsets are the RIGHT hand's, in the controller's own axes (+X right, +Y up, +Z back toward the wrist); on the left hand
// "Mirror offsets on the left hand" negates right, turn and roll. gVrHudNote: panels made / the overlay limit / why hidden.
inline bool kVrHud = true;
inline char gVrHudNote[128] = "-";
// Prompts on the button's hand: each interaction the game offers now (its "asked" ids, hudsrc.cpp) as the physical button's
// label and a verb, above the controller that has that button (vrinput::PadButtonHand; with a left-handed gun the mirrored
// layout followed). Height / back from the controller's origin; tilt: the top toward you.
inline bool kVrHudPrompts = true;
inline float kVrHudPromptUpCm = 7.0f;
inline float kVrHudPromptBackCm = 2.0f;
inline float kVrHudPromptTiltDeg = 35.0f;
inline float kVrHudPromptWidthCm = 9.0f;
// CONTROL LEGENDS (2026-12-16 third pass; user: "Every button prompt should appear"): the game's standing control list for the
// current context (the HUD data store's property 0x40 -- a turret's or a seat's controls, built from the game's hint table),
// shown with the prompts at the lowest priority (after the momentary prompts, up to 3 per hand). Off: momentary prompts only.
inline bool kVrHudPromptLegends = true;
// Ammo on the magazine (needs kManualReload): while a magazine is out of the gun in the off hand -- the pulled one's live
// count, a new one's predicted load (shown only when the gun's capacity is known). Count follows: Controller = attached to the
// off-hand controller (no lag; may lead the drawn magazine in fast moves), World = placed each game frame on the magazine.
inline int kVrHudAmmo = 1;
inline const char* const kVrHudAmmoNames[2] = {"Off", "Out of the gun"};
inline float kVrHudAmmoUpCm = 1.0f;    // above the magazine's top
inline float kVrHudAmmoWidthCm = 4.0f;
inline int kVrHudAmmoAttach = 0;
inline const char* const kVrHudAttachNames[2] = {"Controller", "World"};
inline bool kVrHudAmmoReserve = false; // the rounds left to load, small, beside the count
// Compass watch on the off-hand wrist (attached to that controller): an arrow to the target, N, the distance and the target's
// kind. Target: the "Compass target" mode's Auto (Nearest / Nearest, held / Priority); (2026-12-17) Next / Previous -- the watch's
// swipe and the dashboard's buttons -- step round [Auto, marker 1..n] in EVERY mode, a stepped-to marker held until it is gone,
// its category is turned off or the mode changes (gCompassNote: the target now; hudsrc.cpp THE SWIPE CYCLE). Position / turn / tilt / dial roll of the face (the right hand's; 90 deg turn = the back of the hand, a
// 180 deg dial roll = upright when the wrist is turned palm down to read it). Look to show: shown when the face points at
// your eyes within 40 deg, hidden past 55.
// WAYPOINT (2026-12-16 second pass; user: "Compass points north but never at any hud markers. I put a mission objective, a
// map beacon, and a weapon aim marker"): value 2 was the game's "navigation target" mgr+0x108.
// PRIORITY (2026-12-16 evening; the 19:29 session's 7 marker dumps, scratchpad sess1929 markers.md + verify.md): mgr+0x108
// is the marker the CAMERA LOOKS AT (a ~15-20 deg cone; 33 changes in 3.5 min as the user looked around), not the route --
// so "Waypoint" pointed wherever you last looked. Value 2 is now Priority: a ping, else the map beacon, else the tracked
// objective (hudsrc.cpp MarkerCategory), else the Nearest rule over the categories on. The default under a NEW ini key
// "VrHudCompassMode" (the saved "VrHudCompassPointsAt=1" -- Picked -- no longer keeps it). Values appended, never
// reordered: 0 Nearest, 1 Picked, 2 Priority. (2026-12-17: value 1's text "Picked" -> "Nearest, held" -- picking is the swipe's
// now, in every mode; the value and its rule are unchanged, so the saved ini is too.)
inline bool kVrHudCompass = true;
inline int kVrHudCompassTarget = 2;
inline const char* const kCompassTargetNames[3] = {"Nearest", "Nearest, held", "Priority (ping, beacon, objective)"};
inline char gCompassNote[96] = "ping, beacon, objective; else the nearest";
// MARKER CATEGORIES (2026-12-16 evening; user: "there was 260+ markers, because in the settings there are markers for
// teammates, locations, enemies, discoverables, etc. We need a way to limit it to categories"): which markers the compass
// (every mode) and the wrist screen's Markers page may use -- hudsrc.cpp MarkerCategory, from M+0x259 (source kind), the
// icon (desc+0x1C), M+0x25F bit 3 (tracked) and the record's style ids, first match wins: Objective (a tracked mission,
// source 6 / 7 with bit 3), Beacon (source 5, the map beacon), Ping (source 1, icon 0, world + compass styles: aim + A),
// Mission (source 6 / 7 untracked), Person (source 1, icon 0x7 / 0x1: teammates, players, NPCs), Place (source 2, the world
// map's ~1200 locations), Service (source 4, the hub's stations), Other (not named yet: enemies, loot, vehicles ... until a
// dump outside Erewhon names them). A marker with no compass style is never used. Defaults: Objective, Beacon, Ping on (1-3
// markers in the dumps instead of 256). Values (the array's order) appended, never reordered.
// kVrHudMarkersGameCompass: only markers the game's own compass shows now (M+0x195 != 0 -- the game's per-category HUD
// options then decide; off by default: the game's compass can be hidden, and in Erewhon it showed none), AND a category on.
constexpr int kMarkerCats = 8;
inline const char* const kMarkerCatNames[kMarkerCats] = {"Objective", "Beacon", "Ping", "Mission", "Person", "Place", "Service", "Other"};
inline bool kVrHudMarkerCat[kMarkerCats] = {true, true, true, false, false, false, false, false};
inline bool kVrHudMarkersGameCompass = false;
int ConsumeCompassStep(); // the Next (+1) / Previous (-1) presses since the last call (hudsrc.cpp, game thread)
// COMPASS SWIPE (2026-12-17; user: "Please add a grip box to swipe though the markers just like our touch screen"; game.cpp
// BodySlotsFrame, hudsrc.cpp THE SWIPE CYCLE, vrhud.cpp the watch's ring): a box on the compass watch (its size plus "box past
// the edges" each way, "box depth" through it, its centre 1 cm out of the face), live only while the watch shows and the off hand
// is free (no grip held, not two-handed). A grip by the GUN hand in it: let go within "Page swap: quick grip within" (shared with
// the wrist screen, 0.35 s) = the next marker, after a 0.6 s hold = the previous one, in between nothing -- the same path as the
// dashboard's Next / Previous. Priority against the grip slots (3-6) and the NVG grab (7); against the wrist screen's page swap
// (8) the higher wins, a tie the box nearer the hand. 0 = off.
inline bool kVrHudCompassGrab = true;
inline float kVrHudCompassGrabMarginCm = 2.0f;
inline float kVrHudCompassGrabDepthCm = 8.0f;
inline int kVrHudCompassGrabPriority = 8;
// INTERACTION RADIUS (2026-12-30; user: "The wrist screen and compass watch need an adjustable interaction radius"; game.cpp
// PanelBoxReach). How the hand was found "on" the watch before: its grab point INSIDE the swipe box above -- the watch's size plus
// "box past the edges" (2 cm) each way in its plane, "box depth" (8 cm) through it with its centre 1 cm out of the face, i.e. 5 cm
// in front of the face and 3 cm behind it (PanelGrabBox; the 1 cm push the only hard-coded number). The radius COMPLEMENTS that box
// instead of replacing it: the hand counts while its grab point is within this distance of the box (0 inside it), so the box grows
// evenly every way with rounded corners. The box keeps its tuned shape (thin through the face, wide in its plane -- the two rows
// above, which shrink it) and stays what the ring's amber hover shows; the radius is the one reach-all-round number asked for. 0 =
// the box alone, exactly the old rule: the default, so nothing changes until it is moved.
inline float kVrHudCompassGrabRadiusCm = 0.0f;
inline float kVrHudWatchCm[3] = {4.0f, -1.0f, 13.0f}; // right, up, back
inline float kVrHudWatchYawDeg = 90.0f;
inline float kVrHudWatchTiltDeg = 0.0f;
inline float kVrHudWatchRollDeg = 180.0f;
inline float kVrHudWatchWidthCm = 6.0f;
inline bool kVrHudWatchLook = true;
inline bool kVrHudMirrorLeft = true;
// WRIST SCREEN (2026-12-16; vrhud.cpp DrawWrist, hudsrc.cpp WristFrame, game.cpp BodySlotsFrame; user: "We should also add a
// screen also attached to the wrist that can display other hud elements, such as current items, mission objectives, etc on
// swappable pages of the screen. Maybe use a grip box to swap pages"; research scratchpad trace2/wrist.md with verify.md's
// corrections). A panel on the OFF hand's inner (palm-side) wrist -- the watch is on the back of it, so the two are never looked
// at together -- shown when its face points at your eyes (the watch's look to show), up to 6 rows a page:
//  - Weapon: the gun in the hands -- magazine (+1 chambered) / capacity, reserve, sight / scope mode, the fire-mode and muzzle
//    attachment states as the game's raw numbers (not mapped yet), vision; the other two weapon slots' last-seen rounds, greyed;
//  - Status: stance, speed, hip / ADS, vision, vehicle, facing (the headset's), grid position;
//  - Markers: the nearest markers of the compass scan in the categories on (kMarkerCatNames; Other with the game's raw kind
//    number; 2026-12-16 evening), distance, bearing, the compass target highlighted;
//  - Slots: the mod's own grip-slot cheat sheet (slot -> action, the NVG grab, the attachment actions, this page swap).
// Items and objectives are not readable yet (no empty pages): the Diagnostics "Write HUD store" / "Write inventory" dumps are
// there to find them. PAGE SWAP: a quick grip by the GUN hand in a box on the screen (BodySlotsFrame, like the NVG grab:
// "Page swap: priority" against the slots' 3-6 and the NVG grab's 7), only while the screen is shown -- a release within "Quick
// grip within" = the next page, a hold of 0.6 s or more = "Hold does" (the previous page by default); and the dashboard's Next /
// Previous page buttons. kVrHudWristPage: the page shown (saved; values APPENDED, never reordered: 0 Weapon, 1 Status, 2 Markers,
// 3 Slots). Offsets are the right hand's (mirrored on the left with "Mirror offsets on the left hand"): turn -90 = the palm side,
// roll 90 = the text's up toward the fingers (wrist.md's hand check; to be tuned live with test content).
constexpr int kVrHudWristPages = 4;
inline bool kVrHudWrist = true;
inline char gVrHudWristNote[96] = "-";
inline int kVrHudWristPage = 0;
inline const char* const kVrHudWristPageNames[kVrHudWristPages] = {"Weapon", "Status", "Markers", "Slots"};
inline bool kVrHudWristPageOn[kVrHudWristPages] = {true, true, true, true}; // which pages are in the cycle
int ConsumeWristPageStep(); // the dashboard's Next (+1) / Previous (-1) presses since the last call (vrhud.cpp's thread)
inline float kVrHudWristCm[3] = {-4.0f, -1.0f, 12.0f}; // right, up, back
inline float kVrHudWristYawDeg = -90.0f;
inline float kVrHudWristTiltDeg = 0.0f;
inline float kVrHudWristRollDeg = 90.0f;
inline float kVrHudWristWidthCm = 8.0f;
inline bool kVrHudWristLook = true;
inline bool kVrHudWristGrab = true;
inline float kVrHudWristGrabTapSec = 0.35f;
inline int kVrHudWristGrabHold = 0; // what a hold of 0.6 s or more does when let go
inline const char* const kVrHudWristGrabHoldNames[2] = {"Previous page", "Nothing"};
inline float kVrHudWristGrabMarginCm = 2.0f; // the box past the screen's edges
inline float kVrHudWristGrabDepthCm = 8.0f;  // the box's depth through the screen (its centre 1 cm in front of the face)
inline int kVrHudWristGrabPriority = 8;
// INTERACTION RADIUS (2026-12-30; user: "The wrist screen and compass watch need an adjustable interaction radius"; the compass
// watch's kVrHudCompassGrabRadiusCm above says why it complements the box): how far OUTSIDE the page-swap box (the screen +
// "box past the edges", by "box depth") the grab point may be and still be on the screen -- and, with the chest placement below,
// on the chest mount's box. 0 = the box alone (the old rule, the default).
inline float kVrHudWristGrabRadiusCm = 0.0f;
// GAME HUD SCREENS (2026-12-23; hudcap.cpp, vrhud.cpp's "game hud" panel; user: "replace the current screens (except markers) with
// the ingame hud screens, including the rb wheel screens for useables and teammate orders"). With the wrist screen on:
//  - kVrHudGameHud (saved, "VrHudGameHud", on): the wrist screen shows the GAME'S OWN HUD instead of the mod's Weapon / Status /
//    Slots pages; the mod's Markers page stays as a page of its own. Off: the mod's pages as before (the fallback).
//    (2026-12-23, PER-ELEMENT REPLAY; user: "We need to find the actual hud object and use those panels to populate our wrist
//    screen, not what we're currently doing") Each page is a set of the game's own HUD elements (Phoenix movies), each replayed
//    on its own into the panel at the panel's resolution (hudcap.cpp) -- no crop of a screen-sized copy any more.
//  - kVrHudGameHudPage / kVrHudGameHudPageOn[]: the page shown and the pages in the cycle (values APPENDED, never reordered: 0..6 =
//    hudcap::Page -- an element's page is where it sits on the HUD (the census, 2026-12-23: bottom right = the weapon / ammo line
//    and the d-pad quick items, bottom left = health bar, stamina gauge, stance, top left = the objective tracker) -- 7 = the
//    mod's Markers page). The page swap (the gun hand's quick grip, Next / Previous) steps through these.
//  - kVrHudGameHudHide: the elements of the pages turned on (not "Whole HUD": it only shows) are left out of the eyes -- their
//    draws skipped; world markers and the crosshair's middle stay. kVrHudGameHudWheel: the RB menu (usable items / team orders:
//    shown whenever the game draws it -- 2026-12-23: once learnt, see LOOT POPUP RELABELLED below) on the screen, looked at or
//    not, and out of the eyes.
//  - kVrHudGameHudMsaa (saved, "VrHudGameHudMsaa", on): the panel is drawn with 4x MSAA (smooth shape edges; text is sharp
//    either way: its distance-field edge is rescaled).
//  - kVrHudGameHudWidthCm: the screen's width (16:9) at the wrist screen's place.
//  - (2026-12-23, RB MENU PAGE; user: "The selection wheel did not appear as a selectable panel in the settings, but everything
//    else worked perfectly") page 8 = the RB menu (hudcap::kPageWheel; learnt -- not #0/5, see below) as a page of its own
//    ("VrHudGameHudPageRbMenu", on): chosen, the screen shows the RB menu while the game draws it, else a "RB menu closed" note
//    (vrhud's wrist panel). "RB menu on the screen" (kVrHudGameHudWheel) still shows it on any page while it is open.
//  - (2026-12-23, LOOT POPUP RELABELLED; user: "the rb menu doesn't appear on the page, and right stick isn't consumed while it's
//    open. But right stick is consumed when an item popup appears on the wrist screen, and stays consumed until it goes away")
//    element #0/5 is the LOOT / ITEM PICKUP POPUP, not the RB menu. kVrHudGameHudLoot ("VrHudGameHudLoot", on; "Loot popup pops
//    up on the screen"; user: "I do like [it] appearing as the current page until it's done so we should keep that, and the rb
//    wheel can do the same"): while the game draws it, it shows over the current page (looked at or not) and is out of the eyes;
//    off, it is a Prompts element. It never releases the right stick. The RB menu is LEARNT from RB presses (hudcap.cpp; session
//    only): until then "RB menu pops up on the screen" (kVrHudGameHudWheel) has nothing to show, the right stick is never
//    released, and the RB menu page shows "RB menu: not identified yet". (2026-12-23, review stereo-input[3]: that is while hudcap
//    captures the game HUD; without the capture -- the wrist screen or these screens off, Third Person -- RB held without LB on foot
//    releases it instead: stereo::RbMenuHasStick.)
//  - (2026-12-23, EMPTY PAGES; user: "Compass was always black") a game page with no live element (the compass when the game
//    draws none) is skipped in the page cycle and never shown as a black plate: the next page with content shows instead (the
//    saved page kept). Markers and the RB menu page always count as content. hudcap.cpp logs once which elements feed each page.
constexpr int kGameHudPages = 9;
inline bool kVrHudGameHud = true;
// (VULKAN HOST, feature/vulkan 2026-12-30; module_gating.md 2.4) The game HUD screens in force: the setting, masked in GRB_vulkan.exe
// -- the pictures are captured and replayed on the game's Direct3D 11 device (hudcap.cpp, fed by hudeye.cpp's draw hooks), so there
// the panel would wait for frames that never come and the wrist screen would show its empty plate instead of the mod's own pages.
// Read this, not kVrHudGameHud, wherever the mode is chosen (vrhud.cpp, settings.cpp EntryVisible; hudsrc.cpp's wrist page reads).
// (2026-12-31, VULKAN HUD CAPTURE; user: "Port it") The pictures now come from the Vulkan HUD pass too (vkhudcap.cpp: the game's HUD
// draws recorded a second time into the mod's panel image, handed to vrhud through the same keyed-mutex shared texture). The mask
// stays only while that capture isn't ready: gVkHudCapReady is set by vkhudcap.cpp's first present (every detour it needs on, its
// driver functions loaded) and cleared on any failure making its resources -- the wrist screen then falls back to the mod's own
// pages, as before. Read on several threads (vrhud, the game thread, the dashboard): an atomic; vrhud follows a mid-session flip.
inline std::atomic<bool> gVkHudCapReady{false};
inline bool VrHudGameHudOn() { return kVrHudGameHud && (!gVulkanHost || gVkHudCapReady.load(std::memory_order_relaxed)); }
inline int kVrHudGameHudPage = 0;
inline const char* const kGameHudPageNames[kGameHudPages] = {"Weapon + items (bottom right)", "Status (bottom left)", "Objectives (top left)",
                                                             "Compass (top)", "Top right", "Prompts (bottom centre)", "Whole HUD",
                                                             "Markers (the mod's page)", "RB menu (items / team orders)"};
inline bool kVrHudGameHudPageOn[kGameHudPages] = {true, true, true, true, false, false, true, true, true};
inline bool kVrHudGameHudHide = true;
// (2026-12-25, FIRST-DRAW MATCHING, hudcap.cpp; user: "try the render thread first draw hud matching") a hidden element whose
// buffer the game just re-made (its pool) is left out from its first draw, matched by its draw steps, not after the game thread
// names the buffer a frame or more later (the pops into the view).
// (2026-12-31, VULKAN HUD CAPTURE) Always on in GRB_vulkan.exe (hudcap.cpp VkHudDraw: the game re-makes every HUD buffer each frame
// there, so first-draw matching is the only way to hide) -- its row is hidden in that host (settings.cpp Direct3D11OnlyRow). So is
// kVrHudGameHudMsaa's below: the Vulkan panel is always drawn 2x2 supersampled (2048 x 1152, averaged down by the hand-off blit).
inline bool kVrHudGameHudFirstDraw = true;
inline bool kVrHudGameHudWheel = true;
inline bool kVrHudGameHudLoot = true; // (2026-12-23, LOOT POPUP RELABELLED)
inline bool kVrHudGameHudMsaa = true;
inline float kVrHudGameHudWidthCm = 12.0f;
inline char gGameHudNote[160] = "-";
// PHONE SCREEN (2026-12-23; phonewatch.cpp, game.cpp's point-6 drive; user: "solve for that camera as the screen holder" -- the
// phone the character pulls out in the intel INVESTIGATE). The phone (pooled hand item, mesh id 18196D0A60A -- the 12-23 phone
// watch's candidate, else whatever the watch learns) shown by its render node's in-range bit (T1) and its link bone driven at point 6
// (T2's mechanism) so that its screen face is where the wrist screen is: the phone = the screen's pose x the offset below (the
// screen's frame: x right, y into the screen, z up). Shown while the wrist screen shows; never while the game uses it (any action
// that isn't locomotion / reload / weapon swap, or its link moved to another bone: given back to the game, put back).
inline bool kPhoneScreen = true;
inline bool kPhoneScreenAlways = false; // (calibration: shown whenever in game, the screen looked at or not)
inline float kPhoneScreenCm[3] = {0.0f, 0.0f, 0.0f}; // the phone from the screen: right, into, up
inline float kPhoneScreenYawDeg = 0.0f;  // about the screen's up
inline float kPhoneScreenTiltDeg = 0.0f; // about its right
inline float kPhoneScreenRollDeg = 0.0f; // about its normal
inline char gPhoneScreenNote[160] = "-";
// PHONE RIDES THE FOREARM, TWIST ONLY (2026-12-23, saved "PhoneForearmTwist" -- a new key, added by hand to default_settings.h; user:
// "have it ignore one of the axis, I'm not sure which exactly. The only axis it should follow is what I would guess is the roll, so
// raising or lowering my hand so the palm faces towards or away as well as cranking my wrist up or down doesn't make the mesh move
// away from my forearm"): on, the phone AND the screen it holds (the wrist / game HUD panel, its page-swap box) ride the off arm's
// IK'd forearm instead of the controller -- anchored at the hand bone (the wrist), turned with the forearm plus ONLY the controller's
// twist about the forearm's long axis (a swing-twist split: wrist bend up / down and side to side dropped, palm up / down kept).
// game.cpp ForearmTwistPoint6 works it out at point 6 as the controller -> holder offset (so vrhud applies the same offset to the
// tracked controller); no IK'd forearm this frame (Third Person, arm IK off, the hand untracked / given to the game): the controller's
// whole pose, as with it off. The calibration rows (screen offset, Phone right / behind / up / turn / tilt / roll) apply in the new
// frame -- calibrate once again after turning it on.
inline bool kPhoneForearmTwist = true;
inline char gPhoneForearmNote[96] = "-";
// PHONE SHOW METHOD (2026-12-23, saved "PhoneScreenShowMethod", values appended; user: "I tried walking through every prop but none
// appeared" -- the render node's in-range bit was already set on the phone, so it isn't the visibility): how the phone is made
// visible while it holds the screen. 0 the render node's +0x84 bit 31 (the first build's), 1 the mesh component's +0x58 hide bits
// 0x02 / 0x04 cleared (0x04 = the body's ADS hide, 0x02 = the game's mesh hide -- both already clear on the phone, static read),
// 2 both, 3 the fields PHONE WATCH V2 learnt, 4 the entity's own hidden bit +0xB0 bit 7 cleared (static trace: the game's
// SetHidden; data only -- the render side takes it when the game next publishes the entity's flags).
// (2026-12-23 later, user: "still no phone showing"; method 4 written at 17:47:41, the phone stayed invisible) STATIC, no fix: the
// game publishes an entity's flags only from inside its setters (GRB.exe+117DD10 / +117DC50, called by SetHidden and the like) --
// there is NO heap-side dirty bit that makes a later update republish them (FUNCTION_MAP.md "Render-update records: no dirty bit").
// Method 4 therefore stays a data write the render side doesn't see; the watch-v2 learnt fields (3) remain the path.
// (2026-12-23, PHONE: GAME'S OWN SHOW; user: "allow the call") 5 = the game's own SetHidden GRB.exe+11BB510 (and +11BB590 for +0xB0
// bit 16), as the investigate's hold-prop event callback shows the phone -- called on the game thread on state changes only
// (phonewatch.cpp PhoneGameShow / PhoneGameHide; game.cpp PwCallHidden checks the build's bytes, the entity, __try). The default
// for new installs (default_settings.h); an existing ini keeps its value.
constexpr int kPhoneShowMethods = 6;
constexpr int kPhoneShowGameCall = 5;
inline int kPhoneScreenShow = kPhoneShowGameCall;
inline const char* const kPhoneScreenShowNames[kPhoneShowMethods] = {"Render node bit (first build)", "Mesh flags +0x58 0x02/0x04 cleared", "Both",
                                                                     "Learnt from watch v2", "Entity hidden bit +0xB0 bit 7 cleared",
                                                                     "Game's own show (SetHidden)"};
// PHONE + SCREEN ALWAYS ON (2026-12-23, saved "PhoneScreenAlwaysOn"; user: "Leave the phone visible, and the screen, after we verify
// the phone is showing"): on, the phone is shown whenever in game, first person, on foot -- not only while the wrist screen is looked
// at -- and stays shown (given back to the game while an action takes it, shown again after); the wrist screen (the InGame Hud
// Screens panel the phone holds) stays up with it: gPhoneScreenUp (phonewatch.cpp sets it, vrhud.cpp's look rule reads it). Off:
// the old rule (the phone with the screen, "Phone: always shown (calibrate)" aside).
inline bool kPhoneScreenAlwaysOn = true;
inline volatile bool gPhoneScreenUp = false; // the phone is shown by us with "Phone + screen always on" (the wrist screen stays up)
// CHEST ATAK (2026-12-30; user: "add an option to place that screen and the phone onto our chest as a flip down atak"; game.cpp
// CHEST ATAK, vrhud.cpp ChestScreenOffset / SetChestScreen, phonewatch.cpp kDriveChest). Where the wrist screen (or the game HUD
// screen) and the phone that holds it are worn: 0 Wrist (as before, the default), 1 Chest (flip-down ATAK) -- values appended,
// never reordered.
// CHEST: like an ATAK end-user device on a chest rig, on a HINGE on the chest. The chest is the body slots' own chest frame (game.cpp
// ApplyPoseEdits' BODY SLOTS block at point 6: the chest bone -- the neck's parent, where "Left / Right chest" sit -- right = shoulder
// to shoulder, up = spine to neck), so it sits on the character's chest and turns and leans with the body; "Chest ATAK: right / down
// / forward" place the hinge from the chest bone. The screen hangs on the hinge by its bottom edge (its text's bottom when open)
// and turns about the chest's right axis by a FLIP ANGLE: 0 = standing up from the hinge, its face to the chest; 90 = lying forward,
// face up; 180 = hanging below the hinge, face out. STOWED it is at "stowed angle" and not drawn -- 0: folded up flat against the
// chest, face in, the way a flip-down mount folds (it flips DOWN to open, as asked); 180: hinged at its top edge, hanging face out
// (it then swings up to open). OPEN it is at "deployed angle" (65: tipped forward from upright, the face up toward the eyes), the flip
// animated over 0.25 s either way. It opens (each on its own toggle):
//  - by LOOK: the headset pitched down past "look down past" with the open screen within 40 deg of the view's centre (the watch's
//    look-to-show margins: it stows past 55 deg, or 10 deg less pitch) -- it stows when the look leaves it. Not while a manual
//    reload has the magazine out (2026-12-30 review: the open screen sits over the magazine pouch, and an overlay draws over the
//    hand and the new magazine): a look on it then waits -- it opens only once the look has left and come back;
//  - by GRIP: a grip, either hand, in the MOUNT's box -- the stowed screen's box with the page swap's margin / depth / interaction
//    radius / priority -- toggles its HOLD: not held -> held open (a stowed one opens; one the look opened stays open when the look
//    leaves it); held -> stowed (and a look still on it opens it again only after it has left once). (2026-12-30 review: it toggled
//    open / stowed, so a grip on the screen the look had just opened -- looking at the mount opens it -- folded it away.)
//  - and while the game HUD screen's RB menu / loot pop-up is up ("... pops up on the screen"). Both toggles off = always open.
// The page swap works on the OPEN screen (a quick grip in its box, either hand here: the wrist screen is no longer on a hand); in
// both the page-swap box and the mount's, the page swap. The phone rides the same pose -- its point-6 drive takes the chest screen
// x the phone calibration rows ("Phone right of the screen" ...: the same calibration as on the wrist) -- and is given back to the
// game whenever the game uses it, as on the wrist; "Phone + screen always on" keeps the phone shown on the chest, stowed or open
// (the screen itself shows only while open). Not used here, so hidden in chest mode and kept as set for the wrist: the wrist
// screen's offsets / turn / tilt / roll, "only when looked at", "Phone follows the forearm".
constexpr int kVrHudPlaces = 2;
inline int kVrHudWristPlace = 0;
inline const char* const kVrHudWristPlaceNames[kVrHudPlaces] = {"Wrist", "Chest (flip-down ATAK)"};
inline float kVrHudChestCm[3] = {0.0f, 8.0f, 18.0f}; // the hinge from the chest bone: right, down, forward (the chest's frame)
inline float kVrHudChestStowDeg = 0.0f;              // the flip angle stowed (0 folded up face in .. 180 hanging face out)
inline float kVrHudChestDeployDeg = 65.0f;           // the flip angle open
// HINGE BY HAND (2026-12-30, saved "VrHudChestHinge", on by default; user: "allow us to physically hinge the phone down and up"; game.cpp
// HINGE BY HAND, ChestHingeStep / ChestHingeGrab / ChestHingeLetGo). The open / stowed toggle above becomes a PHYSICAL hinge:
//  - a grip, either hand, on the mount (the stowed screen's place -- the grip toggle's box) or on the screen where it is drawn (the
//    page swap's box round it, page swap on or off) takes hold of the hinge -- the page swap's margin / depth / interaction radius /
//    priority, and the manual reload's press rule as before (the pouch takes the off hand's press while the magazine is out);
//  - while held, the flip angle follows the hand round the hinge's axis: the CHANGE of the hand's angle about it since the grab (the
//    screen doesn't jump to the hand), between the stowed and the deployed angle (the mount's stops -- the two rows' own range; raise
//    "deployed angle" to open it further), lightly smoothed; past a stop it waits there, under the hand coming back (2026-12-30
//    review: the hand slipped at a stop and the screen then led or trailed it);
//  - let go, it stays at that angle; within 8 deg of the stowed or deployed angle it settles there. A grip whose hand goes less than
//    1 cm round the hinge is a TAP, not a swing (the screen back where it was): on the screen, still the page swap's tap / hold;
//  - the screen is drawn past 15 deg from the stowed angle (fading as before); the phone follows the angle all the way;
//  - with "deploy by looking down" on as well, a look opens a folded screen to the deployed angle and a hand can still move it;
//    looking away folds only a screen the look opened, never one the hand put somewhere. The RB menu / loot pop-ups the same way
//    (2026-12-30 review: folded by hand while one is up, it stays folded until none is up -- the pop-up re-opened it);
//  - the dashboard note ("Screen + phone worn on") shows the angle and who moved it; a light vibration (Weapon feel's "Vibration") on
//    the grab, at a stop (once per arrival, again only ~0.5 cm back off it: 2026-12-30 review, a hand held at a stop buzzed) and at
//    the detent.
// With it on, "deploy by looking down" is off by default (the hand opens it) and "grip on the mount toggles it" doesn't apply. Off =
// the toggle exactly as before (turn "deploy by looking down" back on for the toggle's old defaults).
inline bool kVrHudChestHinge = true;
// opens while looked at (not while a manual reload has the magazine out). (2026-12-30, HINGE BY HAND: off by default -- the hand opens
// it; with the hinge on, the look folds only what it opened)
inline bool kVrHudChestLook = false;
inline float kVrHudChestPitchDeg = 40.0f; // "look down past": the headset's pitch below the horizon
inline bool kVrHudChestGrip = true;       // a grip in the mount's box toggles its hold: held open / stowed (only with hinge by hand off)
// (2026-12-31, user: "make an option for whenever a hud element pops up to take screen priority, it automatically flips down then up
// for the duration") The pop-ups that take the screen over -- the RB menu and the loot popup ("... pops up on the screen", the game
// HUD screens on) -- flip a folded screen down to the deployed angle while they are up and back up when they go (game.cpp
// ChestAtakStep / ChestHingeStep; only what they opened is folded, and a hand swinging it meanwhile keeps it where the hand put it).
// It did this already, always; now a row. Off: the pop-ups show only on a screen that is already open.
inline bool kVrHudChestPopup = true;
inline char gVrHudChestNote[96] = "-";
// VR HUD DIAGNOSTICS (Technical > Diagnostics). Test content: every panel shows a test picture (its name, frame, sample
// content, the test panel's axis cross +X right / +Y up and live numbers) without game data -- VR HUD still on. The report
// button logs the panels / overlays, the controller roles, each pad button's hand and (vrinput) every pad action's origin
// and the controller models' components. The watches and the two dump buttons are hudsrc.cpp's.
inline bool kVrHudTest = false;
bool ConsumeVrHudReportButton();
inline bool kPromptWatch = false; // log: the asked ids as they change, each prompt shown / hidden
inline bool kAmmoWatch = false;   // log: the counts, capacity, the magazine's pose
bool ConsumeMarkerListButton();   // "Write marker list (bpvr_markers.txt)"
// WRITE PROMPT SOURCES (2026-12-16 third pass; hudsrc.cpp WritePromptSources): a numbered section appended to
// bpvr_prompt_sources.txt -- the hint table (every context's descriptors with the game's text), the action -> input tag names,
// each bound action's pad button (the binding walk), the HUD store's lists 0x41 / 0x40, the asked ids, the baseline. Collected
// on the game thread, written by a worker thread.
bool ConsumePromptSourcesButton();
inline char gPromptSourcesNote[96] = "hint table, buttons, game text, lists";
bool ConsumeHudOptionsButton();   // "Write HUD option rows (bpvr_hud_options.txt)"
// HUD OPTION WATCH (2026-12-16 evening; hudsrc.cpp HudOptionWatch, hudoptions.md; user: "check the game's interface settings,
// which lists out the hud elements available to off, dynamic, or always"): every 250 ms while on, menus included, the game's 168
// HUD option rows are read and each change logged decoded ("hud options watch: preset 4 (Custom); row 100 Off->Always (custom
// word 0000->0001)"), so switching the Interface elements one at a time names their rows. Read only, off by default.
inline bool kHudOptionWatch = false;
// WRIST SCREEN DISCOVERY (2026-12-16; hudsrc.cpp WriteHudStore / WriteInventory; wrist.md "HUD data store" / "Quick items" with
// verify.md's corrections): numbered sections for the pages that can't ship yet (items, objectives, health). Read only, on the
// game thread, written by a worker thread; each logs a diff against the previous dump.
//  - "Write HUD store (bpvr_hud_store.txt)": the HUD data store [[GRB.exe+5B5D628]+0x88], per property id 0..0xFF its holder,
//    the value V's vtable as GRB.exe+X and V's first 0x40 bytes (qwords / floats / ints, the strings its pointers lead to).
//  - "Write inventory (bpvr_inventory.txt)": the player's weapon / inventory component, its item list (comp+0x24, count +0x2E)
//    with each item's handle, vtable, category getter (vt+0xA0, decoded from its code bytes when it is a constant or a field
//    read) and vt+0x1D8 bytes, +0x00..+0x200 as qwords, strings two pointer levels deep (with the data object Resolve(+0xA0)),
//    and the equipped-per-category table comp+0x158.
bool ConsumeHudStoreButton();
bool ConsumeInventoryButton();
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
// (2026-12-30, HUD PER EYE IN THE VULKAN HOST; user: "Port all the features to vulkan"): GRB_vulkan.exe too, in AER -- vkhudeye.cpp
// moves the HUD passes' viewport / scissor (and the soft masks' rows) per eye at record time; the offsets above act there through it.
// The distance row stays hidden there (AER's depth is hard-wired to infinity, kHudAerDepth).
inline bool kHudPerEye = true;
inline float kHudDistanceM = 0.6f;
// AER HUD DEPTH (2026-12-17, hudeye.cpp; user: in AER "some elements of the hud don't IPD offset but some do"). Normal stereo
// can't shift its HUD per eye (both views draw it into ONE shared target), so there the whole HUD and the world markers sit at
// infinity; AER converged its HUD at "HUD distance". 0 "HUD distance" = as before; 1 "Infinity (as normal stereo)" = each eye's
// HUD centred on that eye's straight-ahead with no IPD term -- the depth normal stereo shows, and the HUD's outer edge no
// longer falls outside the other eye's frustum. AER only; normal stereo is unchanged.
// (2026-12-23, DASHBOARD REORGANISED; user: "Get rid of the AER HUD DEpth setting as it should be standard") Hard-wired to 1, the
// standard (Splitscreen Stereo's) depth: no row, the old "HudAerDepth" ini key ignored.
constexpr int kHudAerDepth = 1;
inline char gHudNote[96] = "-";
// HUD PER EYE NOTE (2026-12-15, review HE-2): what the per-eye placement does now -- in two views the game draws its HUD
// into ONE full-width UI target laid into both halves, so nothing can be shifted per eye there (it works in AER).
inline char gHudPerEyeNote[96] = "stereo: IPD for the HUD";
// HUD DRAW DUMPS (2026-12-15, review HE-1; hudeye.cpp): the investigation dumps into bpvr_hud_draws.txt -- a frame's every
// draw at an A press, 1.2 s into / 1.5 s after an LT hold, 1.5 s into an NPC conversation and the first 3 UI-target
// searches. Each one froze the game thread 80-95 ms (file I/O at Present); now off by default and written on a worker
// thread when on. The UI-target search itself (what HUD per eye needs) runs either way, without the file.
inline bool kHudDrawDumps = false;
// FORGET THE CONVERSATION BACKDROP (2026-12-15, review HE-4; hudeye.cpp): the button clears the learnt backdrop shader ids
// (bpvr_backdrop.txt) -- a pass learnt by mistake would otherwise be skipped in every cutscene of every later session.
bool ConsumeForgetBackdropButton();
// FIND UI PLAYERS (2026-12-04, user: the 81-entry list "is not the hud, it's the main menu"): a memory scan for every
// Phoenix player core (by the cores' vtables), the ones outside the menu list get the same size / offset (written to the
// core directly); bpvr_ui_scan.txt lists them.
inline char gUiScanNote[96] = "not run";
// PHOENIX HUD CENSUS (2026-12-23; phoenixcensus.cpp, a logging-only diagnostic; user: "We need to find the actual hud object and
// use those panels to populate our wrist screen"): one press = 3 frames of the HUD's draws with their state (bpvr_phoenix_draws.txt),
// 3 game frames of every HUD-manager entry's Phoenix core / render lists (bpvr_phoenix_cores.txt) and "phoenix census:" MATCH
// lines in bpvr.log. Taken by the Present thread; the note shows the last census written.
bool ConsumePhoenixCensusButton();
// (2026-12-23, DELAYED CENSUS; the RB menu closes when the dashboard opens) "Phoenix HUD census in 5 s": armed, it starts 5 s later.
bool ConsumePhoenixCensusDelayButton();
inline char gPhoenixCensusNote[96] = "set HUD elements to Always first";
// VULKAN FRAME CENSUS (2026-12-30; vkcore.h): one press = two frames of GRB_vulkan.exe's command recording and submits written to
// bpvr_vkcensus_N.txt (also taken once by itself 20 s into the first stereo session). Taken by the present thread.
bool ConsumeVkCensusButton();
// (the dashboard takes the game's input while it is open: "Vulkan frame census in 5 s" starts 5 s after the press -- close it, aim)
bool ConsumeVkCensusDelayButton();
inline char gVkCensusNote[96] = "two frames -> bpvr_vkcensus_N.txt";
// SCOPE RENDER'S VIEW IN VULKAN (2026-12-30, the feature port's phase 1; analysis\vulkan\feature_port_plan.md): off = the scope render
// stays masked in GRB_vulkan.exe (stereo.cpp: its engine view would render while aiming with nothing showing it). On = O3 and its view
// run there while a magnified optic is up (the user's Scope render settings), still without a picture in the lens -- so a census taken
// while aiming shows O3's render passes and target image, what the Vulkan scope picture is built from. Vulkan host only.
inline bool kVkScopeEngineTest = false;
// WHERE THE VULKAN SCOPE VIEW RENDERS (2026-12-30; user: "Does it need to be a percentage so that different resolutions don't make that
// section visible?"): a square in a corner of the eye's frame that the headset's lens can't show -- frame-sequential renders each eye's
// exact frustum (nothing unshown), and the runtime reports no hidden-area mesh, so the corner and its size are the user's, found with the
// test square. The side is a percentage of the frame's height (the lens's edge is an angle: the same fraction of the frame at any
// resolution). The test paints that square bright magenta into every frame (both eyes, the game's own frame) to grow it until it shows.
inline int kVkScopeCorner = 2; // 0 top-left, 1 top-right, 2 bottom-left, 3 bottom-right (of the frame: one eye's outer, the other's inner)
inline const char* const kVkScopeCornerNames[4] = {"Top-left", "Top-right", "Bottom-left", "Bottom-right"};
inline float kVkScopeCornerPct = 10.0f;
inline bool kVkScopeCornerTest = false;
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
// STATIC SECONDARY GRIP (2026-12-15 batch 2; game.cpp STATIC SECONDARY GRIP; plan scratchpad inv2/static.txt 2 with verify3's
// corrections; user: "For every weapon we need a 'Static Secondary Grip' so that those who have gunstocks don't have to adjust
// them when two handed gripping different weapons. Every muzzle should point at the same position for any gun with that
// setting, it's okay if while secondary gripping we move the secondary hand ik away from the controller"). A ONE-TIME
// CALIBRATION in the WEAPON CONTROLLER's frame (x right, y forward, z up; stored for the right hand, mirrored with the gun in
// the left): the bore's rotation (kStaticGripDeg, QEuler order: pitch about x, yaw about z, roll about y), the bore point at the
// grip station (kStaticGripCm, the calibrating gun's own offset taken out), the off controller's origin (kStaticGripSecCm) and
// the off hand's grab point (kStaticGripGrabCm, the grip box's centre). With it on, the gun's BORE (the shot line: wb-Muzzle's
// x / z along the gun's +Y) goes through that point: two-handed on the line from the weapon controller's bore point that keeps
// the off controller at its calibrated distance off the bore (kStaticGripAimFrom 0) or on the weapon controller alone (1);
// one-handed on the weapon controller alone (kStaticGripOneHand, else the weapon profile's hold). The per-gun rotation
// (GunRot) is ignored, the per-gun position offset (GunOffset) kept (a parallel shift: the cheek weld); the weapon arm is
// re-solved onto the gun's grip and the off hand's IK stays on the gun's wb-HandLeft. kStaticGrip is per weapon ("Weapon
// profile"); kStaticGripAll turns it on for every gun but pistols (wb-HandLeft less than 10 cm ahead of the grip). The rest
// are global. Calibrated = the off controller at least 10 cm from the weapon controller; all zero (the default) = inert.
inline bool kStaticGrip = false;
inline bool kStaticGripAll = false;
inline int kStaticGripAimFrom = 0;
inline const char* const kStaticGripAimFromNames[2] = {"Both hands (line)", "Weapon hand only (rigid stock)"};
inline bool kStaticGripOneHand = true;
inline float kStaticGripDeg[3] = {};     // pitch, yaw, roll (deg)
inline float kStaticGripCm[3] = {};      // the bore point: right, forward, up (cm)
inline float kStaticGripSecCm[3] = {};   // the off controller's origin at the calibration (cm)
inline float kStaticGripGrabCm[3] = {};  // the off hand's grab point at the calibration (cm; the grip box's centre)
inline float kStaticGripSlipCm = 5.0f;   // two-handed, the line: the off hand this much nearer / further off the bore than
                                         // calibrated = the weapon controller alone for that frame
inline char gStaticGripNote[96] = "off";
inline char gStaticGripCalNote[96] = "not calibrated: press, then hold the gun two-handed on the stock";
bool ConsumeStaticGripCalibrateButton();
inline bool StaticGripCalibrated()
{
    return kStaticGripSecCm[0] * kStaticGripSecCm[0] + kStaticGripSecCm[1] * kStaticGripSecCm[1] + kStaticGripSecCm[2] * kStaticGripSecCm[2] >= 100.0f;
}
// WEAPON FEEL (2026-12-24, weaponfeel.h / .cpp, game.cpp WEAPON FEEL; untested). User: "We need to add a weightiness and recoil to
// guns. We can base the weight on the weapon's handling stat. I don't know what types are best to simulate weight of a weapon,
// simulated sway isn't one I want to fight against, but that sense of lagging behind movement is a good place to start. If you know
// of other ways to give a sense of weight to a weapon held in hand please add them as testing alternatives." Global (not per view
// profile), Weapons column group "Weapon feel"; first person only (`kWeaponFeel && FirstPersonFeatures()`), on foot, gun in the hands.
// The gun (and the hands holding it) is moved, never the view -- and the shots follow the moved gun ("Shots follow the gun" reads the
// gun as drawn), so what you see is where it shoots. Per weapon: "Weight (this gun)" / "Recoil (this gun)" in "Weapon profile".
// New keys (default_settings.h, last chunk, by hand); Choice names append-only.
inline bool kWeaponFeel = true;
inline int kWeaponFeelWeightFrom = 0; // 0 the game's aim-down-sights time stat (handling; read from the stat table since 2026-12-24),
                                      // else the gun's length; 1 the gun's length
inline const char* const kWeaponFeelWeightFromNames[2] = {"Game's aim time (handling)", "Gun length"};
inline float kWeaponFeelLag = 1.0f;          // x the lag's time constant (0 = no lag); 12 Hz (light) .. 4 Hz (heavy) at 1
inline float kWeaponFeelLagTurn = 1.0f;      // x that time constant for the rotation (0 = position only)
inline float kWeaponFeelLagMaxCm = 5.0f;     // the lag never leaves the gun further than this behind the hand
inline float kWeaponFeelLagMaxDeg = 6.0f;    // ... nor turned further than this
inline float kWeaponFeelTwoHandLag = 0.35f;  // two-handed: x the lag's time constant
inline float kWeaponFeelTwoHandRecoil = 0.6f; // two-handed: x the kick
inline float kWeaponFeelGunstockLag = 0.5f;  // with Gunstock calibration holding the gun: x the lag's time constant
inline float kWeaponFeelRecoil = 0.5f;       // x the kick per shot (0 = none)
inline int kWeaponFeelRecoilFrom = 0;        // 0 the game's recoil stats (else the class), 1 the weapon class, 2 the game's own kick as
                                             // measured by No recoil (needs No recoil on; else the stats)
inline const char* const kWeaponFeelRecoilFromNames[3] = {"Game's recoil stats", "Weapon class", "Game's measured kick"};
inline float kWeaponFeelRecoilPush = 1.0f;   // x the push back per shot (1.0-2.5 cm by class, x kWeaponFeelRecoil since 2026-12-24)
inline float kWeaponFeelRecoverS = 0.25f;    // the kick is ~95% back after this
inline float kWeaponFeelHaptics = 0.6f;      // controller vibration strength on shots / reload steps (0 = none) -- (2026-12-30) and the
                                             // chest ATAK's hinge by hand: a tick on the grab, a click at a stop / the detent (game.cpp
                                             // ChestHingeHaptic, its "Vibration through" too)
inline int kWeaponFeelHapticsVia = 0;        // 0 SteamVR Input vibration actions, 1 the legacy IVRSystem pulse
inline const char* const kWeaponFeelHapticsViaNames[2] = {"SteamVR Input", "Legacy pulse"};
inline bool kWeaponFeelHapticReload = true;  // vibration on the manual reload's steps too
inline float kWeaponFeelDroopDeg = 4.0f;     // one-handed heavy gun (not a pistol): the muzzle sags at most this much (0 = off)
inline float kWeaponFeelAdsSettleDeg = 0.4f; // a short settle dip when the sights line up (ADS from alignment; 0 = off)
inline float kWeaponFeelWeightScale = 1.0f;  // per weapon ("Weapon profile"): x the weight found
inline float kWeaponFeelRecoilScale = 1.0f;  // per weapon ("Weapon profile"): x the kick
inline char gWeaponFeelNote[128] = "no gun in the hands";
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
// KEEP THE FULL OPTIC (2026-12-16; per optic; game.cpp ScopeGlassFrame; user: "on some optics lod0 hides far too much ... a
// toggle to prevent LOD0 from appearing even when ADS occurs"): the optic's LOD 0 distance held at the game's hip value (0,
// never reached) every frame, the game's ADS write included, so its LOD 0 model never shows; our own sight still draws.
// (2026-12-24: now always -- the row is gone; game.cpp ScopeGlassFrame.)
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
// BINOCULARS (2026-12-24; binoview.cpp; user: "Did you see any sort of binocular type item?" ... "Look into it" ... "Build it now";
// "leave the binoculars in the useable item branch"). The game's binoculars (d-pad down, game action 0x37) switch its input to the
// "Binoculars" set (3) and ask its camera for a narrower field (40 deg vertical against the normal 50); its camera already follows the
// headset there, so marking works, but the eyes keep the headset's field -- nothing looked zoomed. While the set is 3: each eye's whole
// picture magnified about where it looks straight ahead (the magnified optic's way: no second render), kBinoMag at the zoom the
// binoculars open with, times the game's own zoom steps from there. (2026-12-24, user: "Get rid of the eye piece portion" -> "Magnify
// the whole view": the round eyepieces, their shape / size and the dark surround removed.)
inline bool kBino = true;            // the binocular view
inline float kBinoMag = 4.0f;        // x, at the binoculars' first zoom step
// (2026-12-25, user: "The hud of the binoculars is cut off on the sides" -> "try keeping the hud unzoomed first") HOW it zooms:
// 0 = the game renders the narrower field itself (sharp; the HUD is drawn afterwards at its normal size), 1 = the finished picture
// magnified at Present (the first version: the HUD is magnified with it).
inline int kBinoMethod = 0;
inline const char* const kBinoMethodNames[2] = {"In the render (HUD stays whole)", "Magnify the picture"};
inline bool kBinoGesture = false;    // both controllers raised to the eyes opens them (game action 0x37), lowered closes them
inline char gBinoNote[96] = "off";
// The optic on the gun now (game thread): its profile's values into the settings (the last one's kept). 0 = none found.
void SetActiveOptic(unsigned long long key);
// SCOPE RENDER (2026-12-24; user: "We need a better solution for long range magnified optics. What are some options, and would
// adding a render call at a low resolution keep the performance hit down while giving us enough resolution to magnify long
// distances?"; stereo.cpp SCOPE RENDER, scoperender.cpp, scopeview.cpp). On: while a magnified optic is up (ADS, or the eye on the
// scope's axis) a second view of the game renders the optic's narrow field along the sight line into an off-screen output of
// ours (O3, CreateOutput GRB.exe+60C200 -- the same call frame-sequential both eyes uses for O2), at kScopeRenderSize square, and
// the optic's window shows that image instead of the eye's own pixels magnified. Global (not per optic). Off by default
// (untested). Choice names append-only. (2026-12-24, review: O3 is parked -- 0 views, size 0, out of the graph -- after 3 s
// without aiming, not only when the optic leaves the hands: a scoped rifle at the hip costs nothing.)
inline bool kScopeRender = false;
inline const char* const kScopeRenderSizeNames[5] = {"256", "384", "512", "768", "1024"};
inline int kScopeRenderSize = 2; // 512 px square: ~1:1 with the headset's pixels inside the optic window (FUNCTION_MAP SCOPE RENDER)
inline const char* const kScopeRenderRateNames[2] = {"Every frame", "Every 2nd frame"};
inline int kScopeRenderRate = 0;
// SCOPE VIEW PASS SWITCHES (2026-12-30; user, 2026-12-24: "Cheaper scope render: time each pass inside the scope view and skip the
// ones that don't matter at that size"; stereo.cpp SCOPE VIEW PASS SWITCHES, FUNCTION_MAP "Scope view pass switches"). Data writes
// into OUR scope output's own scene ([O3+0x30]: the output base ctor's, engine reset defaults -- never the world's scene, never a
// view). The engine builds each view's pass list from its output's scene, so these remove passes from the scope picture only. The
// defaults are the game's: nothing written (the behaviour before them); a switch set back to the game's puts the scene's own value
// back. Both hosts: the same scene offsets in GRB.exe and GRB_vulkan.exe. (The research's first "shadows off", view3+0xA0, would
// have removed the scope's terrain: the terrain draw returns on it -- never written.) Untested in game.
//   Shadows: 0 Game; 1 Far only = scene+0x16C 0 (no sun cascades -- PrepareShadows / SunShadowCasc0..3 -- the long-range shadow
//   kept; GPU only: the CPU caster culling still runs); 2 Off = scene+0xA1 1 (every shadow pass and the CPU sun-caster culling off:
//   a flat, fully sunlit scope). Choice names append-only.
//   Terrain deformation off = scene+0x224 0 (no TerrainDisplacement passes: no tracks in the scope; the terrain's non-deforming
//   shaders -- in Vulkan their pipelines are made on first use: a one-time hitch).
//   Particles off = scene+0xD9 1 (no WorldParticles pass).
//   LOD distance scale = scene+0x32C x this, from the value the scene had when first taken (the reset's 1.0) -- never compounded.
//   The mesh LOD distance and the max-distance culling are multiplied by it: > 1 coarser LODs, cheaper (the LOD is FOV-scaled but
//   not resolution-scaled: about the main view's height / the scope's matches the pixel density); far meshes may drop out.
inline const char* const kScopeRenderShadowsNames[3] = {"Game (unchanged)", "Far only (no cascades)", "Off (fully sunlit)"};
inline int kScopeRenderShadows = 0;
inline bool kScopeRenderTerrainDeform = true;
inline bool kScopeRenderParticles = true;
inline float kScopeRenderLodScale = 1.0f;
// PER-VIEW FEATURE BANKS (2026-12-30; featurebank.h, FUNCTION_MAP "Per-view feature banks"; the render-target churn behind the memory
// recycling -- user: "try recycling" -- at its source). On: the render path's vtable (R, one engine object) gets OUR copy whose slot 21
// keeps the scope view's and the eye view's view-sized targets (the ocean's, the light tiles', the fog froxels', the low-res particles')
// in a bank each and switches them where each view's set-up begins, so the engine stops destroying and re-creating them twice every
// rendered scope frame (~22 of the ~24 images per switch). Phase 0 logs (slots 5 / 6 / 9 / 17 / 21 counted, one frame's views, the
// creation stacks of what is still rebuilt) come with it. OFF by default and experimental: it interposes on the engine's renderer
// object, so the user opts in; off again = the engine's table back at the next view with the main bank live. Both hosts. Untested in
// game.
inline bool kScopeRenderFeatureBanks = false;
inline char gFeatureBankNote[96] = "off";
inline char gScopeRenderNote[96] = "off";
inline char gScopeRenderGpuNote[96] = "-";
inline int ScopeRenderPixels() { return kScopeRenderSize <= 0 ? 256 : kScopeRenderSize == 1 ? 384 : kScopeRenderSize == 2 ? 512 : kScopeRenderSize == 3 ? 768 : 1024; }
// VEHICLE PROFILES (vehicle.h; 2026-12-10): the "Vehicle profile" settings per vehicle (settings.cpp: "V<key>.<setting>",
// key = the vehicle body's first mesh piece id), the plain keys = the default. Type 0 = Auto (from the game's input action
// set; car, bike and boat share one set -- since 2026-12-23 (untested) Auto tells them apart by the game's own vehicle class,
// type and input context, else the boarding time: vehicle.h AUTOMATIC VEHICLE TYPE; a Type set here still always wins).
// Controls 0 = Auto (car / boat steering wheel, bike handlebars, helicopter / airplane / drone flight stick, passenger none).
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
// VEHICLE TILT FOLLOW (2026-12-23, stereo.cpp seat frame, First Person Head Bone; user: "Can we add a damping to the xy axes of the
// head rotation, so that motion sick players can reduce how much the vehicles rotation affects the view?"). Per vehicle: how much
// of the seat frame's pitch and roll (the vehicle tilting over terrain, banking) reaches the view -- 1 = all of it (as before),
// 0 = the horizon stays level and only the vehicle's yaw turns the view. The hands, the head bone and the eye offset follow the
// view. Not with the seated hand-off at Everything (no seat frame: the view rides the animated head).
inline float kVehicleTiltFollow = 1.0f;
// ANALOG VEHICLE THROTTLE (2026-12-24, untested; user: "are our triggers being utilized as a variable input when driving, or is it
// 0 or 100 input? If it's just being used as a button press please fix that, but if the game ignores the variable amount I'd like
// you to trace into the vehicle driving system and find a way for us to customize how much throttle a trigger press gives").
// They were on / off (vr_input.cpp sent 0 or 255). Now, in a driven vehicle (not a passenger seat; the drone too), RT / LT carry
// the triggers' analog pull (vr_input.cpp's TriggerPull actions), shaped per vehicle here (vehicle.cpp TriggerBytes):
//   out = 0 below the dead zone, else Start + (Max - Start) * t^Curve, t = min(1, (pull - dead zone) / (0.97 - dead zone))
//   (a pull of 0.97 or more = full).
// The game's own path keeps the value analog as far as the vehicle's input module (static: FUNCTION_MAP "Analog vehicle
// throttle"); whether the physics uses it is the live test. If it turns out on / off, the PULSE fallback toggles the trigger at a
// duty cycle = the shaped value (vehicle.cpp PulseTriggers; the virtual pad only, no game call). All per vehicle ("Vehicle profile").
// (2026-12-24, live: analog works in vehicles; user: one regular analog trigger for shooting and driving -- vr_input.cpp ONE ANALOG
// TRIGGER: the triggers are analog on foot too now. This row is only the vehicle's SHAPING: off = the raw pull, unshaped.)
inline bool kVehicleAnalogTriggers = true;
inline float kVehicleTriggerDeadzone = 0.05f; // pull below this = 0
inline float kVehicleTriggerCurve = 1.0f;     // exponent: 1 linear, > 1 finer light throttle, < 1 quicker
inline float kVehicleTriggerStart = 0.0f;     // the output past the dead zone starts here (skip a game dead zone); 0 = off
inline float kVehicleThrottleMax = 1.0f;      // RT at a full pull
inline float kVehicleBrakeMax = 1.0f;         // LT at a full pull (brake, and reverse once stopped)
inline bool kVehicleThrottlePulse = false;    // the PWM fallback (only if the game reads the trigger as on / off)
inline float kVehicleThrottlePulseMs = 100.0f; // its period (stretched so on and off each last >= 35 ms)
// The trigger pull source, from vr_input.cpp (dashboard note of the "Triggers: analog" row): analog on both hands, or which hand
// falls back to the click (its pull action not bound -- custom SteamVR bindings made before 2026-12-24).
inline char gVehicleTriggerNote[96] = "trigger pull: not read yet";
inline char gVehicleProfileNote[96] = "not in a vehicle";
inline char gVehicleNote[96] = "not in a vehicle";
// The vehicle the player sits in (game thread): its profile into the settings. 0 = none / unknown.
void SetActiveVehicle(unsigned long long key);
// DRONE PROFILE (vehicle.cpp, 2026-12-23, user: "give it it's own profile"): the flyable d-pad drone (the game's input set 8
// without a seat) is a vehicle profile of its own under this reserved key -- "V<key>.<setting>" lines like a vehicle's, the
// dashboard's note says "drone". A real vehicle key is a mesh resource id (game.cpp VehicleKey: the body's first mesh piece
// id), and every resource id seen (vehicles, optics, NVG pieces, magazines) is under 2^41: one with the top 16 bits set can't
// be one. The low 8 = the drone's input set. Without its own values the drone has the default's, but Type and Controls on Auto
// (drone, flight stick) -- settings.cpp VehicleBase.
constexpr unsigned long long kDroneVehicleKey = 0xFFFF000000000008ull;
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
// USING ITEMS: ARMS TO THE GAME (game.cpp UseArmsShare; 2026-12-15 batch 3): while an action of kind Use runs (actionwatch: the
// LB item use / throw), the arms and the gun are the game's -- blended in and out over kHandoffUseArmsSeconds (a smoothstep),
// never with a manual reload's magazine out, a grip slot or an attachment held, or in a vehicle. Not BodyHandoffLevel: the head,
// the body IK and the stowed primary stay ours. Global (every first-person profile; masked in Third Person).
inline bool kHandoffUseArms = true;
inline float kHandoffUseArmsSeconds = 0.25f;
// (2026-12-16, user: "interact could be a few things but I wouldn't call them constant"; the logs: loot 1.8 s, short pickups
// 0.6 s, a weapon pickup 0.5 s) the same hand-off while an action of kind Interact runs (loot, pick up), its own toggle.
inline bool kHandoffUseArmsInteract = true;
// AUTO PICKUPS: NO ANIMATION (game.cpp actionwatch AUTO PICKUP; 2026-12-23, user: "trace the pickup animation for auto pickups
// (ammunition, syringes, etc) and cancel the animation"). An interaction-family action (vt+0x130 = GRB.exe+2332120) that starts
// with no X / interact input in the last 600 ms gets the game's own "give it without an animation" value (0xF0) in its +0x134
// before its fork runs: the item goes straight to the inventory. Global; first-person profiles only.
inline bool kAutoPickupNoAnim = true;
inline char gUseArmsNote[96] = "";
// USABLE ITEMS IN THE HAND (game.cpp actionwatch ITEM WATCH, ItemDrivePoint6, AimDescHook; 2026-12-24, user: "the rocket launcher
// will play it's animation, I think the camera moves or something because I can't actually see the launcher nor move it, then
// after some period of time it attaches to my wrist ... I would like to have it attach to my hand after it's pulled out and be able
// to offset it so it is easier to aim ... Anything not requiring a secondary press should work by just playing out the animation
// and then returning to normal on end"). The game's item-use actions (GRB.exe+4A274C8 family) go 1 drawing -> 2 -> 3 in the hand
// -> 9 fire -> 4 putting away; a press-to-use item (the launcher) waits in 3 for the trigger with the weapon component's item-aim
// flag (+0x3F9) set. Once such an item has sat in state 3 for kItemReadySeconds with its prop shown, it is "in the hand": the
// arms come back to the controllers (the item no longer counts as Use: no arms-to-the-game, no full-animation boost, no 20 s
// cut-off), its prop's link bone (Prop_RightHand) is driven onto the weapon hand x the item profile's offset, and the game's
// item aim camera is cancelled (kCancelItemCamera). State 4 / the end hands it back. One-shot items (bandages, syringes) keep
// the full animation. First-person profiles only (FirstPersonFeatures). Global toggles; the offsets / kind per item (below).
inline bool kItemInHand = true;
inline float kItemReadySeconds = 0.4f;  // in state 3 this long (prop shown) before it counts as in the hand (Auto and forced)
inline bool kCancelItemCamera = true;   // the hip aim behavior held while an item aims (+0x3F9 with an item action running)
inline char gItemNote[96] = "no item used yet";
// ITEM PROFILES (settings.cpp, "I<key>.<setting>" in the ini; the plain keys = the default every item starts from, as the optic
// profiles). The item is known by its prop's mesh id (the hand item browser's: the first mesh component's resource record +0x10),
// else by its action class (0x100000000 | the vtable's GRB.exe offset). Kind: Auto = in the hand when the game's item-aim flag
// is set (class 4A274C8 only), else per the choice. The offset is in the prop bone's own axes (x right, y forward, z up as the
// gun's), on top of where the game's animation holds it on the hand; mirrored (x, yaw, roll) with the weapon in the left hand.
inline int kItemKind = 0;
inline const char* const kItemKindNames[3] = {"Auto (item-aim flag)", "In the hand (press to use)", "Full animation (one-shot)"};
inline float kItemOffsetCm[3] = {0.0f, 0.0f, 0.0f}; // right, forward, up (cm)
inline float kItemRotDeg[3] = {0.0f, 0.0f, 0.0f};   // pitch (about x), roll (about y), yaw (about z), degrees
inline char gItemProfileNote[96] = "no item yet: the default";
// The item in use now (game thread, when its key is known; 0 never sent): its profile's values into the settings (the last kept).
void SetActiveItem(unsigned long long key);
unsigned long long ActiveItemKey();
// SEAT HEAD (game.cpp, First Person Head Bone; 2026-12-13, user: driving with the hand-off at "Below the shoulders" / "Nothing"
// "was allowing head animation through"): in a seat with the hand-off below Everything the head is ours -- the view turns
// with the vehicle and the headset only (game.cpp SeatHeadRotation), and the head's place in the vehicle is low-passed over
// this many seconds (0 = as animated): the torso's sway and bob don't reach the eyes.
inline float kSeatHeadSmoothSeconds = 0.5f;
// SEAT ZERO (stereo.cpp SEAT FORWARD, First Person Head Bone; 2026-12-15 batch 3, user: "Getting in vehicles doesn't zero the
// player camera on the seat forward, it plays through some of the animation then offsets the camera from an earlier point").
// Once per seat attach, where you face then (the headset's yaw from the last recenter's, averaged over 0.5 s) becomes the seat's
// forward, turned in over kSeatTurnSeconds (also the seat frame's own blend, 0.6 s before; 0 = at once). A recenter clears it;
// leaving the seat keeps the view where it is. Global; first person only (`kSeatZeroYaw && FirstPersonFeatures()`).
inline bool kSeatZeroYaw = true;
inline float kSeatTurnSeconds = 0.6f;
// SEAT VIEW PITCH (2026-12-16; stereo.cpp seat frame): the seat's forward tilted by this (negative = down); the user found the
// seated view about 10 deg high.
inline float kSeatViewPitchDeg = -10.0f;
// SEAT NECK (2026-12-16 evening; game.cpp HeadBoneIk): in a seat with the hand-off below Everything, how much of the seated
// animation's neck turn is kept (0 = the neck held at its reference pose under the chest: the look-around no longer swings the
// eyes; 100 = the game's, as before). The root, hips and spine keep the animation.
inline float kSeatNeckAnimPct = 0.0f;
inline char gSeatZeroNote[96] = "";
inline float kBoardingSeconds = 2.5f;
inline char gHandoffNote[96] = "";
// RECORD ANIMATION INPUTS (game.cpp SigOpenWindow): the button logs every animation graph input that changes for 10 s.
bool ConsumeRecordInputsButton();
bool ConsumeCullTraceButton(); // CULLING TRACE (culltrace.cpp)
bool ConsumeNvgLearnButton(); // NVG PART LEARNING (culltrace.cpp)
// REFRESH TERRAIN TILES (readback.cpp, dashboard Diagnostics button, 2026-12-14 evening): the game's own light terrain
// virtual texture refresh -- byte GRB.exe+5A4F6F1 = 1 once; the next VT update frees every atlas entry and every visible
// terrain tile is asked for again (terrain goes coarse for a moment, then refills -- how many tiles a frame is unknown;
// the queue reaches 32 (2026-12-15 batch 2, review T4: kVtQueued keeps its last value, it is not a per-frame count)).
// (TERRAIN TILE COUNTERS IN VULKAN, 2026-12-30: consumed by readback::OnPresent in both hosts -- GRB_vulkan.exe's from hooks.cpp
// VulkanFrameBegin, its byte vk+62DBFC0 in .edata -- but the row is hidden in the Vulkan host (settings.cpp Direct3D11OnlyRow) until
// the user OKs that data write into GRB_vulkan.exe's image.)
bool ConsumeTerrainRefreshButton();
inline char gTerrainRefreshNote[96] = "terrain goes coarse for a moment, then refills";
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
// character's frame at the head's neutral -- since 2026-12-15 (review game-3 S4-1) the Head bone of the skeleton's reference
// pose, at a new skeleton and at each recenter; the live head only when that can't be read -- turned with the head bone's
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
// HEAD HEIGHT VS PITCH (2026-12-17; user: looking around "seems to affect the height of my skeleton ... the head lowering when
// looking down or too high up"; stereo.cpp, game.cpp HeadBoneIk). Not settings: the standing eye height (the button, every
// recenter, the auto estimate) is the LEVEL-LOOK eye height -- the headset's height less its eye offset's arc round the head
// pivot -- and the auto estimate is the median of 1 s bins of it (it took the top end of the raw height, so a look up raised
// it for minutes); a "head height check" log line at 5 Hz for 10 s after each recenter.
// kHbHeadPosLagFix "Head: remove one frame of position lag" (on, A/B): the pose solve runs before the frame callback, so the
// Head bone -- and the view riding it -- moved with the head target sent a frame earlier. The solve moves that target on by the
// headset's own head-pivot movement since (its newest sample, stereo::HeadIkNewest), and the view adds what is left up to its
// own sample (each clamped 5 cm; on foot, not in a seat or a scene, the IK reaching its target). The hand rebase takes the
// solve's move back off the Head bone (game.cpp PlayerHeadPoint; 2026-12-17 review), so hands not re-placed at the solve stay
// on their controllers instead of moving with the head.
// kHbHeightRecentreS "Head: slow height re-centre" (s, 0 = off; try 20): while the head pivot is still and within 3 cm of the
// reference height, that height follows it over this many seconds -- the vertical twin of the recentre creep. NOT a dead zone:
// the view rides the head bone, so a dead zone would also hold the view still through small real head movement.
inline bool kHbHeadPosLagFix = true;
inline float kHbHeightRecentreS = 0.0f;
// REAL CROUCH (game.cpp REAL CROUCH, First Person Head Bone with Head bone IK; 2026-12-15 batch 2, user asked for it): your
// real crouch taps the game's crouch (B, 120 ms -- the game's crouch must be set to toggle; a hold-to-crouch game is
// detected and the feature stops) when your head (the headset pivot) goes kRealCrouchDownCm under the standing eye height
// for kRealCrouchHoldMs, and stands it again above kRealCrouchUpCm. While the game is crouched under your real crouch the
// head target is your real height (the game's own crouch drop added back, eased), the hips may rise kRealCrouchRiseCm and
// the head lift off the neck kRealCrouchStretchCm to reach it -- no double crouch. Needs a standing eye height (> 0): with
// 0 the reference is the recenter's height, and a recenter while crouched would make crouching the new standing.
inline bool kRealCrouch = true;
inline float kRealCrouchDownCm = 30.0f;
inline float kRealCrouchUpCm = 18.0f;  // (held to at least 5 cm under the crouch line when read)
inline int kRealCrouchHoldMs = 150;
inline float kRealCrouchRiseCm = 10.0f;
inline float kRealCrouchStretchCm = 20.0f;
inline bool kLogRealCrouch = false; // (Diagnostics) one line per frame for 2 s after each tap / stance change
inline char gRealCrouchNote[72] = "needs Standing eye height > 0";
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
// FULL-ANIMATION ACTION KINDS (game.cpp actionwatch, 2026-12-15 batch 3; user: "Bandages and other useables should have full
// animation"): the same boost (per profile, Head Bone's Adjust animation for:) while an action of kind Use (the LB item use /
// throw) or Interact (loot, pick up) runs. Move = the special moves above (kHbAnimBoost).
inline bool kHbAnimBoostUse = true;
inline bool kHbAnimBoostInteract = true;
// ACTION HEAD FRAME (2026-12-23, stereo.cpp; user: "the action animations for some things, such as picking up ground items or
// opening containers don't always match the forward, as in if I'm looking to the left of the object when the animation plays, my
// head will tilt to the right rather than forward"). While the full-animation boost is on (its share), the animated head's tilt
// (pitch / roll, e.g. the look-down at the item) is applied about where the headset faces instead of about the body's forward; its
// yaw and the headset's own pitch / roll are unchanged. On foot only. Per profile (First Person Head Bone's rows).
inline bool kHbActionHeadFrame = true;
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
// (2026-12-23, user: "Get rid of the other first person view modes") Only Third Person (0) and First Person Head Bone (3) are
// left. Append-only: the indices keep their meaning; 1 (First Person Immersive) and 2 (First Person Smoothed) are empty names,
// stepped over by the dashboard (settings.cpp skipEmpty), and an ini at 1 / 2 is moved to 3 at load (logged). Their code paths
// stay (kFirstPerson / kViewAnchor are only ever on in those profiles, so they are now always off); their rows -- shown only
// in those profiles -- are unreachable.
constexpr int kViewProfileHeadBone = 3;
inline const char* const kViewProfileNames[kViewProfileCount] = {"Third Person", "", "", "First Person Head Bone"};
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
// (2026-12-24: REMOVED with "Keep the full optic" -- the optic is always on its full model now; GLASS NEAR THE EYE clears the glass.)
// GLASS NEAR THE EYE (2026-12-24; glass.cpp; untested in game. User: "Also try to see if you can narrow down the glass shader for
// things like the optics, sunglasses, etc. If we can either hide that pass or make it more transparent we don't have to worry
// about hiding the optic mesh to see through its"). The game's glass pixel shaders (stripped forward materials: one or two
// colour targets, see glass.h) drawn with a patched copy: within kGlassNearDist of the eye (per pixel, the eye being drawn) the
// glass is Hidden (discarded) or Faded to kGlassNearFadePct (0 = gone, 100 = the game's; a 0.1 m soft edge beyond). Scope:
// "Player gear" = drawn with a character vertex shader (the player's optic / eyewear, other characters' visors), "All glass" =
// windows, canopies and windscreens too. kGlassLitOnly: only glass lit by the scene's lights (spares the game's own emissive /
// holo reticles). First person only (`kGlassNearMode && FirstPersonFeatures()`). New keys, default off (the game's) until tested;
// the LOD 0 way ("Scope glass clears within", "Keep the full optic") is unchanged and stays the fallback. Choice names append-only.
inline int kGlassNearMode = 0;
inline const char* const kGlassNearModeNames[3] = {"The game's", "Hidden", "Faded"};
inline float kGlassNearFadePct = 0.0f;
inline float kGlassNearDist = 0.5f;
inline int kGlassScope = 0;
inline const char* const kGlassScopeNames[2] = {"Player gear", "All glass"};
inline bool kGlassLitOnly = true;
inline char gGlassNote[96] = "-";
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
// (2026-12-23, user: "Let's make third person yaw input an optional toggle. You can also unhide the firing reticle and restore the
// regular shooting behavior when it third person") Third Person: the headset's yaw steers the game camera (on) or the right stick
// alone aims (off, the game's own behaviour). Pitch is always the stick's. Recoil, spread and the ADS camera are the game's there.
inline bool kTpYawFollowsHead = false;
inline float kTpHeadYawDeg = 80.0f, kTpHeadPitchDeg = 50.0f;
inline float kTpNeckShare = 0.35f;
inline float kTpHeadSeconds = 0.12f;
inline char gTpHeadNote[64] = "";
inline bool ThirdPersonHeadOn() { return kThirdPersonMode && kTpHeadLook; }
inline bool ArmIkOn() { return kArmIk && FirstPersonFeatures(); }
inline bool WeaponToControllerOn() { return kWeaponToController && FirstPersonFeatures(); }
inline bool AimFromGunOn() { return kAimFromGun && FirstPersonFeatures(); }
// THIRD PERSON SHOTS THROUGH THE VIEW CENTRE (game.cpp VIEW CENTRE AIM, 2026-12-23; user: "in that mode and other drone modes we
// should revert to third person and fix the third person aim so it fires at center"). Third Person only (the profile's own value):
// the aim interface's ray (+0x18 / +0x40) and target point (+0x3a8) follow the centre eye's forward, and each shot goes from the
// muzzle to the point on that ray; the game's spread is kept but centred there (zeroed for the per-bullet code, which would centre
// it on the eye image's off-centre middle, and put back around the view centre). Off: the game's own aim (the game camera's ray).
inline bool kTpViewCentreShots = true;
inline char gViewCentreNote[72] = "";
inline bool ViewCentreShotsOn() { return kTpViewCentreShots && kThirdPersonMode; }
inline bool AdsFromAlignmentOn() { return kAdsFromAlignment && FirstPersonFeatures(); }
inline bool ShooterStanceOn() { return kShooterStance && FirstPersonFeatures(); }
// SHOOTER STANCE YIELD (2026-12-30; user: "Also it is very likely shooter stance is blocking other locomotion transitions. We need a
// way to allow other states to take over while keeping the body facing forward"; game.cpp SHOOTER STANCE YIELD). The Shooter
// Stance forces the graph's three stance inputs to ADS every frame and rewrites every push of them -- so a game action that puts
// the graph at the hip itself (a reaction, a vehicle / seat state) never gets it, and the full-body moves (vault, climb, loot,
// prone) run, blend out and pick their variants with ADS inputs. With this on, the forced inputs go back to the game's own values
// while the game runs another state, and are forced again (all three in one frame) once it has ended:
//   - a push of the hip (stance variable 2 / stance flag 0) by a game ACTION (not the driver's own stance push or the aim push) --
//     the action whose own start or update made it (the hit / stagger reactions push it in their start, before the game marks them
//     running), else a running one: yielded from that very push (it reaches the graph unrewritten), held while that action runs;
//   - the driver's locomotion mode +0x6D8 not 0 (2 swim, 3 leaving water);
//   - in a vehicle (boarding, seated, leaving): no forcing at all;
//   - with kShooterYieldMoves only (below): the full-body moves.
// Back after kShooterYieldHoldS with none of those and the driver's full-body phase byte +0x2CB at 2 (0 = a full-body state owns
// the body, 1 = blending out; 2 through ordinary locomotion, holster / draw and crouch -- the Dec 29 logs): never in the middle of a
// blend-out (kShooterYieldMoves 1: once it is not 0). 0 s = at once. The body keeps facing forward by the
// mod's own means, not the stance: in First Person Head Bone "Body follows hands and movement" (HEAD DIRECTION) turns the root
// to its own facing against the capsule and the animation every frame whatever the graph plays; the capsule is the game's while
// a full-body state runs (its alignment and root motion use it). Each yield is logged (bpvr.log "shooter stance yield": which
// signal, the action / caller, how long). Per view profile; off = the stance forced as before.
inline bool kShooterYield = true;
inline float kShooterYieldHoldS = 0.25f;
// SHOOTER STANCE YIELD IN THE FULL-BODY MOVES (2026-12-30 review of the yield: "The kFullBody (+0x2CB != 2), kTraversal and
// kMoveAction triggers release the stance one frame into a jump, vault, climb or loot. The re-force comes only after the blend-out
// is over (phase back to 2) plus the hold time. So every such move now ends by blending into hip locomotion, and 0.25 s later
// blends again into strafe"). The research behind the yield found these moves take over with the stance forced (13 vaults, the
// jumps and the loot left the strafe state 2-3 ms after their action started), so they are no longer released by default -- the
// yield is for what the forcing really blocked: the hip pushes, vehicles, swimming. Per view profile, to A/B:
//   0 = off: the stance stays forced through vaults, climbs, jumps, loot and prone, as before the yield (default);
//   1 = until the blend-out: released while the move's full-body part owns the body -- from its jump / vault inputs, its action
//       (jump / vault, going prone; prone only as you lie down or get up) or +0x2CB = 0 -- and forced again kShooterYieldHoldS
//       after the body is let go (+0x2CB leaves 0; a move that began before that no longer holds it): the blend-out goes into the
//       strafe, one transition (a move with no full-body part: once its inputs / action have ended);
//   2 = with the blend-out: released until +0x2CB is back at 2 and the move's inputs / action have ended, then forced
//       kShooterYieldHoldS later: the game's own exit, then the strafe (a second blend; the first build's behaviour).
// The yield starts at the next aim push after the move's inputs (the graph may have picked the move's variant by then).
inline int kShooterYieldMoves = 0;
inline char gShooterYieldNote[72] = "-"; // (game.cpp, the game thread: yielding now / the last yield)
inline bool ShooterYieldOn() { return kShooterYield && ShooterStanceOn(); }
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
// LEFT-HAND SWITCHING (2026-12-14, user: "whenever we left hand primary grab a weapon, just use the shoulder switch rather
// than our own bone mirroring ... mirror weapon and hand offsets ... the button layout needs to be mirrored"). In first
// person the gun hand is the game's own shoulder side (left shoulder = the game holds the gun in the left hand, with its
// mirrored animation and the gun's _SYM grip sockets); kLeftHanded is the side you start with. gWeaponHand = the hand
// holding the gun now (0 left, 1 right; game.cpp); vr_input.cpp gives that hand RT and, with kMirrorControls, mirrors
// the sticks and buttons.
inline volatile int gWeaponHand = 1;
inline bool kGripSwitchHands = true; // the off hand's grip on the gun's pistol grip makes it the gun hand
inline bool kOffHandDrawsWeapons = true; // (2026-12-20) the off hand may take a weapon grip slot: it becomes the gun hand (game.cpp OffHandMayDraw)
inline bool kMirrorControls = true;  // gun in the left hand: sticks, face buttons, stick clicks and bumpers swap sides
// Skeleton tools (2026-11-27, user: "I need to be able to test this manually"; game.cpp SKELETON TOOLS, skelview.cpp).
inline int kPoseSource = -1;               // the pose the eyes follow: -1 the animation graph's ([owner+0x1F8]); 0.. the
                                           // poses of the player's skeleton found on the owner / component / pool
inline bool kSkeletonViewer = false;       // the live skeleton viewer on the left controller
// BODY MESH HIDE (2026-11-29, the ADS diff: aiming sets bit 0x04 of [component+0x58] on every body mesh piece; game.cpp
// MESH HIDE): the player's mesh components (vtable GRB.exe+45E2BD0) in their order on the entity, hidden all at once
// or one by one (kMeshShown: lit = shown).
// (kMeshPieces = the buttons' slots: 24 named + "Other pieces" at 24; since 2026-12-15 the hide itself has no piece cap.)
// (2026-12-15 review: the shipped defaults hide '4', Eyes (the eyeballs, slot 7 -- was "Eyes/NVG"), Hair and Facial hair too.)
constexpr int kMeshPieces = 32;
inline bool kHideBodyAll = false;
inline bool kMeshShown[kMeshPieces] = {true, true, false, false, false, false, false, false, false, true, false, false, true, true, true, true,
                                       true, true, true, true, true, true, true, true, true, true, true, true, true, true, true, true};
inline char gMeshNote[48] = "";            // live: how many pieces the player has
// (CUTSCENE HEAD VIEW: the user's own profile's pieces, kept while a temporary profile is in force)
inline bool gUserMeshShown[kMeshPieces] = {};
inline bool gUserHideBodyAll = false;
// HEAD MESH HIDE (2026-12-15 "review"; game.cpp MESH HIDE, REWORKED; user: in first person hide ALL of the head -- face,
// eyes, lashes, brows, mouth, hair, facial hair, head skin -- but KEEP the accessories: caps, helmets, bandanas, glasses,
// NVGs, headsets, "with a reliable way to correct any piece"). Each piece on the head is classed by the bones it is skinned
// to: head skin / accessory / unsure (game.cpp). kMeshHeadMode, per view profile, first person only (masked in Third
// Person, never written): 0 Off = the buttons below as before; 1 the head skin hidden, the accessories kept (the
// first-person profiles' default); 2 every head piece hidden. kMeshHeadUnsure (all profiles): the unsure pieces 0 shown,
// 1 hidden. PER-PIECE CORRECTIONS are global (a piece id is an asset id: one choice works on every character): ini
// MeshPiece.<hex id> = 0 auto, 1 show, 2 hide (settings.cpp), set in the dashboard with "Head piece" (steps through the
// head pieces on the player now: its class -- '!' forced / named --, short id and face / core / gear bone counts) and
// "This piece" (Auto / Show / Hide). While the dashboard shows those rows the selected piece BLINKS (hidden 0.4 s / shown
// 0.4 s) so you can see which one it is. With the Head setting on, the head pieces' own buttons (Glasses, Head ... Facial
// hair) are hidden: the classes decide; Neckwear and the body's buttons stay.
inline int kMeshHeadMode = 1;
inline const char* const kMeshHeadModeNames[3] = {"Off (the buttons)", "Hide head, keep accessories", "Hide the whole head"};
inline int kMeshHeadUnsure = 0;
inline const char* const kMeshHeadUnsureNames[2] = {"Show", "Hide"};
constexpr int kHeadPieceMax = 24;
inline int kMeshHeadPiece = 0;     // the dashboard's selector: an index into the head pieces on the player now (game.cpp)
inline int kMeshHeadPieceThis = 0; // the selected piece's override, shown (game.cpp refreshes it; settings::Adjust sets it)
inline const char* const kMeshHeadPieceThisNames[3] = {"Auto", "Show", "Hide"};
inline char gHeadPieceName[kHeadPieceMax][48] = {}; // (game.cpp, the game thread: each head piece's line; the last byte stays 0)
inline const char* const kHeadPieceNames[kHeadPieceMax] = {
    gHeadPieceName[0],  gHeadPieceName[1],  gHeadPieceName[2],  gHeadPieceName[3],  gHeadPieceName[4],  gHeadPieceName[5],
    gHeadPieceName[6],  gHeadPieceName[7],  gHeadPieceName[8],  gHeadPieceName[9],  gHeadPieceName[10], gHeadPieceName[11],
    gHeadPieceName[12], gHeadPieceName[13], gHeadPieceName[14], gHeadPieceName[15], gHeadPieceName[16], gHeadPieceName[17],
    gHeadPieceName[18], gHeadPieceName[19], gHeadPieceName[20], gHeadPieceName[21], gHeadPieceName[22], gHeadPieceName[23]};
inline volatile int gHeadPieceCount = 0;
inline volatile unsigned long long gHeadPieceIds[kHeadPieceMax] = {};
inline volatile unsigned long long gMeshPieceRowSeenAt = 0; // (settings.cpp EntryVisible: the dashboard drew the selector -- it is open)
inline int gUserMeshHeadMode = 0; // (CUTSCENE HEAD VIEW: the user's own profile's, kept while a temporary profile is in force)
// The per-piece overrides (settings.cpp; under its save lock): a counter that moves on every change, and a copy.
unsigned MeshPieceOverrideGeneration();
void CopyMeshPieceOverrides(std::vector<unsigned long long>* ids, std::vector<int>* values);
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
// (2026-12-20, user: "Audio direction is not always accurate, I'm guessing this is due to the difference in eye forward and game
// forward") Steer the game camera tightly to the head: engaged past 0.3 deg, full stick at 2 deg (stereo.cpp CAMERA STEER).
inline bool kCameraFollowTight = false;
// CAPSULE FACES THE EYES (2026-12-20, user: "make this toggle so it's something that can be ruled out entirely ... It's really
// only noticeable with AI dialogue, sometimes it's slightly off directionally"; game.cpp CapsuleFacesEyes): First Person Head
// Bone, on foot -- the player capsule's rotation turned to the headset's yaw at the end of every pose job. Test.
inline bool kCapsuleFacesEyes = false;
// AUDIO LISTENER AT THE EYES (2026-12-20; audiolistener.cpp): the game's audio listener (Wwise's default listener, built from the
// game camera's shoulder position and yaw) placed at the centre eye and turned with the headset. Test.
inline bool kAudioListenerAtEyes = false;
inline char gCameraFollowNote[96] = "";
// FOCUS FOLLOW (stereo.cpp UpdateEyesLocked, game.cpp focuswatch; 2026-12-15 batch 3, user: "There is also a focus ability, it
// used to set my yaw in the direction of whatever the focus could be but now it seems to do nothing. I'd like to re add that").
// While the game's hold-Y focus is on -- its focus module (vtable GRB.exe+4A2BA68) has its +0x20 target handle set; game action
// 0x1A9 only as a fallback while the module isn't found -- the game camera's yaw changes go into our turn W (the view turns with
// the focus) and the camera steer pauses; adopting stops the instant the focus ends (the game's camera restore is never
// followed). Global. NOT gated by FirstPersonFeatures(): a camera-steer feature of every steered profile -- Third Person's head
// look steers the camera the same way and had the same problem.
inline bool kFollowGameFocus = true;
inline char gFocusFollowNote[96] = "";
// VIEW STEER (viewsteer.h; 2026-12-16, user: "a reusable mechanic that we can toggle, to allow other things to steer our view
// while active, so they all request a single place and we can control callers and overlap"): the master toggle for every caller
// (the focus's own toggle is kFollowGameFocus above), each caller's priority (0-10; the higher wins an overlap), and the note
// (who has the view now).
inline bool kViewSteer = true;
inline int kViewSteerPriority[1] = {5}; // [viewsteer::kFocus]
inline char gViewSteerNote[96] = "";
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
// MOVE STICK DEAD ZONE SKIP (2026-12-14 evening; hooks.cpp AddVrPad; user: small movements and backing up feel heavy, "like
// inertia"). The game has its own dead zone on the move stick: in the inertia review a sustained stick of 0.12-0.16 (19:32:16
// to 19:32:24) was ignored -- the move vector stale, the speed level, +0x6BC and +0x6C0 all 0 -- and Body Follows' 0.17
// input stuck under it (19:32:15). Its value is unknown (only "above 0.16" is proven; XInput's standard 0.24 is suspected;
// it may be per axis, and small input may register without starting a move). So the on-foot move stick -- your stick plus
// the lean / Body Follows input, summed -- past our own dead zone (dz = kMoveStickDeadzone, 0.08, against drift) is
// remapped to start at this value G and reach full at kStickFullDeflection: length G + (1 - G) x (len - dz) /
// (full - dz), the direction kept. Not the turn stick; not in a vehicle (the seat or the drone: its own dead zone, kVehicleDeadzone); both views. 0 = off (the old
// linear stick, 0.05 dead zone). Calibrate with "Log movement starts / stops" (kLogMovementTrace): set this to 0, push the
// stick slowly; the least stick length that turns the speed level on = G (the trace's "speed level 0 -> N at stick
// length L" lines, 2026-12-14 night).
// (2026-12-14 late, the review: the lean input of Lean to move -- Positional movement 1 -- is NOT remapped: your stick is,
// the lean's input is added to it as before, so the lean-to-walk start stays where its settings put it; and no remap while
// a menu page is open -- game::MenuPageId() != 0, the map too -- where small pushes and drift would arrive as G.)
inline float kMoveStickGameDeadzone = 0.24f;
// MOVE STICK DEAD ZONE (2026-12-14 late; the review of MOVE STICK DEAD ZONE SKIP: its own dead zone was a fixed 0.08,
// radial, while Body Follows' "your stick" test was |x| > 0.1 or |y| > 0.1 per axis on the raw stick -- so a raw push of
// (0.09, 0.09) walked the body at ~G while Body Follows treated the stick as idle and kept adding its input to it, the
// same cancelling behind "can't move", for small pushes). One radial dead zone on the move stick, used by both:
//  - hooks.cpp AddVrPad: with the skip on, the move stick past it starts at G (the old 0.05 dead zone with the skip off);
//  - stereo.cpp Body Follows (both profiles' blocks): your stick is "in use" -- no follow input, the follow's progress
//    timer waits -- once the raw stick's length is past it.
// Raise it for a drifting stick (with the skip on, drift past it walks you at G).
inline float kMoveStickDeadzone = 0.08f;
// MOVE INERTIA (2026-12-30; user: "We also found that animations had inertia preventing small precise movements, especially when
// crouched. Can you try and get rid of that?"; game.cpp MOVE INERTIA). The game turns the stick into movement in stages, each
// with its own delay; three of them are settings here, each on its own so they can be compared (all on foot only: never in a
// vehicle, a scene / conversation or with a menu page up -- there the game's values are put back):
//  - kMoveNoInputHolds (on): the player's motion-matching move nodes (HBT class GRB.exe+4A2C1F8 / +4A2CAC0, 0x2A0 bytes, found in
//    the controller's node table) each filter the stick (filter at node+0x140, its constants written only by its constructor
//    GRB.exe+35693E0): nothing moves for 0.16 s -- or 0.40 s ("long start", flag 0x10) -- after the stick passes 0.16 (the
//    inertia review's ~0.4 s start delay), a nudge shorter than that is replayed as a canned step, the old input is held 0.10 s
//    after a release, and any change of the stick's length over 0.05 in a frame holds the previous input (0.066 s, and through a
//    whole fast push). On: those holds are 0 and the change test never trips; off: the constructor's values put back.
//  - kMoveNoTurnFade (on): after a move starts, a release inside a "turn fade" (its length from a curve by the angle between the
//    body's facing and the move -- the Shooter Stance faces the camera, so sideways / backward nudges get the long ones) keeps
//    walking at a fading speed. On: that timer is stopped whenever it runs, so a release stops the input at once.
//  - kMoveResponseMult (1 = the game's): the velocity spring's speed-up and slow-down. The movement step GRB.exe+3616470 scales
//    them by two of the player's stats, [GRB.exe+5B5E938] and [GRB.exe+5B5E940] (1.0 each, read only there); the player's stat
//    object already goes through ours (CUSTOM MOVE SPEEDS) and returns them x this. The spring squares it: 1.4 = about twice as
//    quick, 2 = four times. Too high may slide the feet. Standing and crouched alike.
inline bool kMoveNoInputHolds = true;
inline bool kMoveNoTurnFade = true;
inline float kMoveResponseMult = 1.0f;
inline char gMoveHoldsNote[72] = "-"; // (game.cpp, the game thread: the move nodes found / applied)
// CUSTOM MOVE SPEEDS (2026-12-05, user: "a speed setting for two modes, ADS and Default, split into forward, lateral,
// and backwards multipliers. All 0-1 where 1 is the game's max running speed (not sprint speed)"). The game's movement
// step (GRB.exe+3616470, and GRB.exe+35FBC40 for the animation's speed) scales the move by GRB.exe+35A8C30: the
// posture's speed stat (stand / crouch / prone, GRB.exe+5B5E928 / 920 / 918), x the sprint stat (930) when sprinting,
// x the ADS stat (990) and the gun's ADS mobility when GetStance says ADS. The player's stat object gets its own vtable
// copy (game.cpp CUSTOM MOVE SPEEDS): the posture stat comes back scaled by our multiplier (x its square root per read,
// see SPEED MULTIPLIERS APPLIED ONCE below), blended by the stick's direction
// (the stick the game gets, relative to the view) from forward / lateral / backward; in ADS that one GetStance call is
// answered "hip" so 1 = the run speed there too. Sprinting is left alone. Off = the game's own speeds (ADS slowdown).
// With the Shooter Stance (2026-12-06, the custom ADS state merged into it) the ADS multipliers are the lined-up sights'
// (no LT held then) and the game's own ADS on LT keeps its own speed.
// SPEED MULTIPLIERS APPLIED ONCE (2026-12-14 night; inertia review, user: "Yes, fix it"): the game reads the posture stat
// twice per move (the target velocity, then the animation's speed from that velocity), so until now each multiplier
// came out SQUARED (log: +0x6C0 / +0x6BC = mult^2; backward 0.75 ran at 0.56 x run speed). The stat now returns x
// sqrt(mult): a value here IS the fraction of the run speed. Values tuned before 2026-12-14 felt like their square
// (the old feel of 0.9 / 0.75 is 0.81 / 0.56 now).
inline bool kMoveSpeedCustom = true;
inline float kMoveSpeedForward = 1.0f;
inline float kMoveSpeedLateral = 0.9f;
inline float kMoveSpeedBackward = 0.75f;
inline float kAdsSpeedForward = 0.7f;
inline float kAdsSpeedLateral = 0.65f;
inline float kAdsSpeedBackward = 0.5f;
// INTERACTIONS FROM YOUR LOOK (2026-12-29; game.cpp InteractLook*): the game's "facing it" cone for world interactions (vehicles'
// enter prompt, ...: GRB.exe+239B5D0 through the player's aim interface slots +0x48 / +0x10) gets the centre eye's position and
// look instead of the game camera's (stick yaw, pitch held level).
inline bool kInteractFromLook = true;
inline char gInteractLookNote[96] = "-";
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
    // (2026-12-23, DASHBOARD REORGANISED; user: '"Scenes: First Person View Within" with an inline toggle and the distance number
    // afterwards') With lock set: it is the row's own on / off -- drawn ON / OFF left of the value (the value dimmed while off),
    // not LOCK / LOCKED right of it. Same Adjust step (kStepLock) and the same hidden row saving the bool.
    bool lockIsToggle = false;
};
// SUB-SECTIONS (2026-12-23, DASHBOARD REORGANISED): a group drawn as a sub-section of the group above it -- a smaller, indented
// heading and indented rows; when the rows return to the parent group no second heading is drawn ("AER" under Rendering's Stereo
// method, "Animation Damping" in Skeleton IK).
bool GroupIsSub(const char* group);
// RESTART BANNER (2026-12-23, user: "I did not see a note on resolution change in the mod settings overlay indicating a restart
// required. It should be a banner across the top, flagged in yellow. It should also appear whenever other settings requiring a
// restart are switched"): what this session can't apply without a restart -- empty when nothing. dashboard.cpp draws it.
inline volatile bool gResolutionRestart = false; // (vr_runtime.cpp: SteamVR's requested size differs from the session's)
inline volatile bool gGfxBaselineRestart = false; // (the graphics baseline was applied to GRB.ini this session)
inline volatile int gScopeRenderBuiltPx = 0; // (stereo.cpp: the scope output's own size, fixed when it was made; 0 = none made)
void RestartReasons(char* out, size_t size);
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
