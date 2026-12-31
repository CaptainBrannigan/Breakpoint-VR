#pragma once
// Engine two-view stereo. A shadow vtable on the static object GRB.exe+597FB20 gives a call every frame sync, on the
// game thread, right after the camera has been copied into the main view and before the frame goes to the renderer.
// There, while VR is connected and the player camera is active:
//   - once: a second view from the engine's own factory, AddView'd to the main output, both views side by side
//     (viewport mode 4, rectangles 0-0.5 / 0.5-1), same camera entity;
//   - every frame: each view gets its eye's pose (the game camera's position and yaw, the headset's rotation and
//     position, the eye offset) and a vertical FOV wide enough for the headset's tangents; UpdateMatrices on both.
// When VR stops it goes back to one full-screen view.

#include "vr_runtime.h"

#include <cstdint>

namespace bpvr::stereo {

bool InstallFrameCallback(); // once, after the build check
// Present thread, every frame: the gate (also runs the per-frame update itself when the frame callback never fires).
void OnPresent();
// Present thread: the stamp for the frame being presented now. False while stereo isn't running (or loading).
bool StampForPresent(vr::FrameStamp* out);
// AER PRESENT CHECK (2026-12-30): the present thread, once a present after StampForPresent (both hosts) -- which frame update the
// scene renderer was last set up for, against the host's render pose lag (settings::RenderPoseLagFrames). Log only, every 10 s in AER.
void CheckAerPresent();
// RENDER-TIME POSITION PROBE (stereo.cpp): a render thread, at a G-buffer pass.
void OnGBufferPass();
// CAMERA STEER (settings::kCameraFollowsHead): the virtual right stick that turns the game camera to the head; false =
// the player's turn stick as before.
bool CameraSteer(float* x, float* y);
// DRONE STEER (settings::kDroneHeadLook 1, 2026-12-24): in the drone / remote camera, the virtual right stick that turns the drone
// camera to where you look; *pass bit 0 (x) / bit 1 (y): that axis is the player's own stick (an axis the game holds, the settle).
// False = not steering. DroneSteerOwnsYaw: steering with the horizontal axis ours (vehicle.cpp's flight-stick twist then goes to
// NoteDroneTwist -- it turns the view base -- instead of the right stick's x). Any thread.
bool DroneSteer(float* x, float* y, int* pass);
bool DroneSteerOwnsYaw();
void NoteDroneTwist(float x);
// TRUE AIM (2026-12-24): while the drone / remote camera has the stereo scene view (every "Drone: head look" mode) -- the drone
// camera's forward (the game's aim) in the view of the frame being presented (x right, y forward, z up; unit), and the centre dot's
// pose for it in tracking space (OpenVR axes; absolute; 10 m from the head). *mode = settings::kDroneHeadLook then. False = not in it
// / stale (250 ms). Any thread.
// (2026-12-24, review drone-aim fix round 2 [1]) DroneAimView: the aim in the view of the frame drawn AFTER this Present -- the frame
// update one newer than StampForPresent's presented one (the HUD shift set at a Present is used by the next frame's UI draws), in the
// rotation that update renders with (the pair-held one for an AER right eye).
bool DroneAimView(float dir[3], int* mode);
bool DroneAimMarker(float pos[3], float rot[4], int* mode);
// RB MENU HAS THE RIGHT STICK (2026-12-23, review stereo-input[1] / [3]): the RB menu (item wheel / teammate orders) is up, so the
// player's own right stick goes to the game whole (hooks.cpp), the turn stick doesn't turn the view and the camera steer's live checks
// pause. hudcap tells it (the learnt RB menu drawn) while it captures the game HUD -- VR HUD, wrist screen and "Screens: the game's own
// HUD" on, a first-person profile. LIMIT: without that capture (any of those off, or Third Person) the RB menu can't be seen drawn, so
// RB held without LB, on foot, stands in for it. Any thread.
bool RbMenuHasStick();
// Present thread: the swap chain's buffer size, which the main output is kept at (kRenderScale).
void NoteBackBuffer(unsigned width, unsigned height);
// Any thread: the frustum a view renders this frame (view 0 main, 1 second): hl, hr, vb, vt in tangents, up-positive,
// and whether alternating-eye rendering is on (then the main view is the one rendering, with this frame's eye).
// False while stereo isn't running.
bool ViewFrustum(int view, float out[4], bool* alternating);
// ROW TRIM (2026-12-18; settings::kTrimRows): true while the latest stereo frame (the same 250 ms as ViewFrustum) is two-view
// with its top rows trimmed; *topFrac = the rows above each view's rectangle / the output's height (k / H). Any thread.
bool RowTrim(float* topFrac);
// COLUMN TRIM (2026-12-20; settings::kTrimColumns; user: "Trim the right eye's unused columns inside two-view ... build this").
// ViewRect: true while the latest stereo frame (ViewFrustum's 250 ms) is two-view; uv = the part of its half view `view` renders
// (u0, v0, u1, v1 fractions of the half: 0, 0, 1, 1 = all; v0 = the row trim's k / H), px = its pixel size (w, h). Either may be
// null. ColumnTrim: true while some view's columns are trimmed. ViewForWidth: the view whose pixel width is w (within 1.5 px)
// while the column trim is on, -1 when neither or both. Any thread.
bool ViewRect(int view, float uv[4], int px[2]);
bool ColumnTrim();
int ViewForWidth(float w);
// WORLD TO TRACKING (BODY SLOTS' view, any thread): a game-world point and rotation into SteamVR's tracking space, by this
// frame's controller placement inverted (the hands land where the controllers are). False before stereo has run.
bool WorldToTracking(const double world[3], const float worldRot[4], float pos[3], float rot[4]);
// The same for a point relative to the player (world axes), against the player read with this frame's head point.
bool WorldToTrackingRel(const double rel[3], const float worldRot[4], float pos[3], float rot[4]);
// HANDS AT THE SOLVE (2026-12-16): each controller's wrist target as an offset from the Head bone (world) and its world
// rotation, from the NEWEST tracking sample, placed the way the last frame callback placed them (head bone mode). Any thread.
bool NewestHandRel(bool valid[2], double rel[2][3], float rot[2][4]);
// HEAD POSITION LAG (2026-12-17; settings::kHbHeadPosLagFix): the last frame callback's head bone target (world delta) moved on
// by the headset's own head-pivot movement since that callback (the NEWEST sample, turned by that callback's placement; at most
// 5 cm), and the pivot (tracking space) it now stands for. False when the last callback didn't apply the lag fix (off, a seat,
// a scene) or is older than 0.25 s. Any thread (the pose solve); leaf lock.
bool HeadIkNewest(float delta[3], float pivot[3], float* predicted, bool* newer);
// The two eye views while stereo is set up (main = the game's own, second = ours); false when it isn't.
bool Views(uintptr_t* main, uintptr_t* second);
// SCOPE RENDER IN THE VULKAN HOST (2026-12-30): vkhost.cpp, right after the game's window present: our scope output made between frames when
// the frame callback asked for it (every swapchain is presented each frame -- one made mid-frame crashed the game's submit).
void OnFrameEndVk();
// AER FRAME EYE (2026-12-17, hudeye.cpp's AER eye check): the eye the latest frame callback set the main view up for in
// alternating eye (0 left, 1 right), -1 when not alternating or that callback is over 250 ms old. Any thread.
int AerFrameEye();
// FRAME-SEQUENTIAL (2026-12-19; settings::kStereoMethod 2): true while the latest stereo frame update (ViewFrustum's 250 ms) was
// frame-sequential -- the one eye fills the whole output, no halves. Any thread.
bool FullFrameEye();
} // namespace bpvr::stereo
