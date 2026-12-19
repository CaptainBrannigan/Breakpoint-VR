#pragma once
// FRAME SYNTHESIS (fs.cpp, 2026-12-19; user: "So motion smoothing doesn't say disabled, it says not supported. So I would first see
// if we can support motion smoothing for steamvr, and if not then go ahead and create frame synthesis"). SteamVR's Motion Smoothing
// is the vrlink driver's "not supported" (driver direct mode; nothing on the app side changes that), so the mod makes its own
// frames. On a headset frame with no new game image, the held image is re-projected for the GAME's camera motion only: stick
// turn, seat and head-bone turn (B = view rotation * conj(headset rotation)) and the eyes' centre moving. It is extrapolated by the
// time since the image was first shown and submitted with the image's own render pose, so SteamVR / the headset still correct
// the headset's rotation. M1: world layer = backward gather (rotation-only inverse + 3 depth iterations against a half-res
// nearest depth captured at the game's TAA draw). Held, not warped: the player's own rig (moving pixels nearer than FsRigDepthM),
// the HUD (back-buffer alpha) and the optic window. Disocclusions take the farther world sample along the motion. Off by default:
// nothing is captured, copied or dispatched.
// (2026-12-19 review: the 3 depth iterations became a near-to-far search along the target ray -- fs.hlsl Translate -- so near
// objects keep their own parallax and a world disocclusion is filled from the background beside the edge; seated in a vehicle
// or in Third Person every moving pixel is held.)
//
// Threads / devices:
//  - RECORD (the game's recording threads: any deferred context, or the immediate one; the GAME device): NoteTaaConstants,
//    AfterTaaDraw.
//  - PRESENT (the game's Present thread; the GAME device's immediate context): OnPresent, CaptureForPublish.
//  - WORKER (vr_runtime.cpp's worker thread; the WORKER device's immediate context): WorkerShareTest, WorkerPass, AfterSubmit,
//    WorkerShutdown.
//  - any thread: Wanted, CaptureWanted, Disable, AuxDesc.
// Every D3D call made here runs inside dlss::Guard (the d3d11 detours pass it straight to D3D).

#include <windows.h>
#include <d3d11.h>

#include <cstdint>

namespace bpvr::vr {
struct FrameStamp;
}

namespace bpvr::fs {

bool Wanted();                 // settings::kFrameSynthesis != 0 and not turned off by a failure
bool CaptureWanted();          // Wanted() and SteamVR connected (cheap: gates the record-time hooks)
void Disable(const char* why); // off for the session; why goes to the log once and to the dashboard note

// ---- RECORD ----
// aerconst.cpp TaaUpload, after its B1 rewrite: this thread's copy of the TAA run's 192-byte cb_g_TemporalAA_Constants.
void NoteTaaConstants(const void* d, unsigned size);
// hudeye.cpp, right after the game's TAA draw (and dlss::AfterTaaDraw) on its context: records the depth capture for the run's
// eye into the capture texture (every state it touches put back).
void AfterTaaDraw(ID3D11DeviceContext* c);

// ---- PRESENT ----
// vr_runtime.cpp PublishEyes, first thing, every Present while SteamVR is connected: the views (eye attribution at record time),
// the back buffer's size, the capture texture (made / remade), the shared-format test texture (once per device).
void OnPresent(ID3D11Device* device, const vr::FrameStamp& stamp, unsigned bbW, unsigned bbH);
// The aux slot texture to make for a bbW x bbH back buffer (half-res depth, both eyes side by side, MISC_SHARED_KEYEDMUTEX,
// BIND_SHADER_RESOURCE, R32_FLOAT or -- when the shared-format test failed -- R8G8B8A8_UNORM bit-cast). False while
// synthesis is off / failed or the format isn't decided yet.
bool AuxDesc(unsigned bbW, unsigned bbH, D3D11_TEXTURE2D_DESC* out);
// PublishFrame: the capture texture to copy into the slot's aux (same size and format as AuxDesc), or nullptr when it doesn't
// hold both eyes' capture for this back buffer (then the slot's aux isn't written and the stamp's fsAuxValid stays false).
ID3D11Texture2D* CaptureForPublish(ID3D11Device* device, unsigned bbW, unsigned bbH);

// ---- WORKER ----
// SyncOwnSlotsLocked, right after the worker device exists (any call; does the work once per worker device; no locks taken):
// opens the shared-format test texture and decides the aux format.
void WorkerShareTest(ID3D11Device* worker);
struct WorkerInput
{
    ID3D11Device* device = nullptr;        // the worker's own device
    int generation = 0;                    // OwnSlots::generation (the slot textures, and the views fs keeps on them, change with it)
    ID3D11Texture2D* colour = nullptr;     // the held slot's colour texture (the worker holds its key 1)
    ID3D11Texture2D* aux = nullptr;        // the held slot's aux texture while the worker holds its key 1, else nullptr
    uint64_t seq = 0;                      // OwnSlots::heldSeq
    const vr::FrameStamp* stamp = nullptr; // OwnSlots::heldStamp (stereo)
    bool newImage = false;                 // this pass took a newer image (heldSeq changed)
    long long now = 0;                     // perf::Now() right after this pass's WaitGetPoses returned
};
enum class Submit
{
    Held,   // submit the held image as today (vr_runtime decides whether: new image or ResubmitHeld)
    Output, // submit *out (a synthesized frame: same size, layout, bounds and pose as the held image)
};
// Every stereo pass with a held image, FS on or off (off: the two M0 one-shots, then Held).
Submit WorkerPass(const WorkerInput& in, ID3D11Texture2D** out);
// After both eyes' Submit of an Output pass: flushes the worker context.
void AfterSubmit();
// RunSession teardown, before the worker device is released: every worker-device object released, the per-connection state reset.
void WorkerShutdown();

} // namespace bpvr::fs
