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
// RENDER-TIME POSITION PROBE (stereo.cpp): a render thread, at a G-buffer pass.
void OnGBufferPass();
// CAMERA STEER (settings::kCameraFollowsHead): the virtual right stick that turns the game camera to the head; false =
// the player's turn stick as before.
bool CameraSteer(float* x, float* y);
// Present thread: the swap chain's buffer size, which the main output is kept at (kRenderScale).
void NoteBackBuffer(unsigned width, unsigned height);
// Any thread: the frustum a view renders this frame (view 0 main, 1 second): hl, hr, vb, vt in tangents, up-positive,
// and whether alternating-eye rendering is on (then the main view is the one rendering, with this frame's eye).
// False while stereo isn't running.
bool ViewFrustum(int view, float out[4], bool* alternating);
// WORLD TO TRACKING (BODY SLOTS' view, any thread): a game-world point and rotation into SteamVR's tracking space, by this
// frame's controller placement inverted (the hands land where the controllers are). False before stereo has run.
bool WorldToTracking(const double world[3], const float worldRot[4], float pos[3], float rot[4]);
// The same for a point relative to the player (world axes), against the player read with this frame's head point.
bool WorldToTrackingRel(const double rel[3], const float worldRot[4], float pos[3], float rot[4]);
// HANDS AT THE SOLVE (2026-12-16): each controller's wrist target as an offset from the Head bone (world) and its world
// rotation, from the NEWEST tracking sample, placed the way the last frame callback placed them (head bone mode). Any thread.
bool NewestHandRel(bool valid[2], double rel[2][3], float rot[2][4]);
// The two eye views while stereo is set up (main = the game's own, second = ours); false when it isn't.
bool Views(uintptr_t* main, uintptr_t* second);
} // namespace bpvr::stereo
