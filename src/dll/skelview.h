#pragma once
// SKELETON VIEWER (2026-11-27, user: "make a visualizer and bone lister, as well as a way to swap between these
// different pose objects"). A live drawing of the pose the eyes follow (game::GetSkeletonView, settings::kPoseSource)
// on an overlay above the left controller (head-locked, lower left, when there is none), while
// settings::kSkeletonViewer is on: side, front and head-zoom views plus a 4 s trace of the traced point's height and
// forward offset, so a head bob shows as a wave. Own thread: GDI -> its own D3D11 texture -> SetOverlayTexture, 3
// times a second (SetOverlayRaw at ~12 per second froze the dashboard tab's drawing, live 2026-11-27); every
// IVROverlay call under dashboard::OverlayMutex().

namespace vr {
class IVROverlay;
class IVRSystem;
}

namespace bpvr::skelview {

void Start(::vr::IVROverlay* overlay, ::vr::IVRSystem* system); // worker thread, after VR_Init
void Stop();                                                     // before VR_Shutdown (waits for the thread)

} // namespace bpvr::skelview
