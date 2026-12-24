#pragma once
// BODY SLOTS VIEW (2026-12-06, user: "Make sure we have a visualizer like mohw did"; MOHW's ShowGrabZones). While
// settings::kShowBodySlots is on, every body slot's box is drawn where it is: six SteamVR overlays per box (its faces,
// tracking space), tinted by its state -- grey off / nothing to grab, blue ready, orange the slot the dashboard edits,
// yellow a hand inside that would take it, green held. Own thread, ~30 updates a second; every IVROverlay call under
// dashboard::OverlayMutex(). The game thread publishes the boxes already in tracking space (stereo::WorldToTracking).

namespace vr {
class IVROverlay;
class IVRCompositor;
}

namespace bpvr::slotview {

enum State
{
    kOff = 0, // priority 0, or nothing there to grab
    kReady,
    kEdited,  // the slot the dashboard's selector is on
    kHover,   // a hand inside it that would take it
    kHeld,    // taken: its action held
};
struct Box
{
    bool valid = false;
    int state = kOff;
    float pos[3] = {};            // centre, tracking space (m)
    float rot[4] = {0, 0, 0, 1};  // x right, y forward, z up of the box, tracking space
    float size[3] = {};           // width (x), depth (y), height (z), m
};
// (2026-12-15 batch 2: 11 slots with the rear hips -> 18 boxes; up to 6 overlays each, out of SteamVR's 128 for the whole
// system: a box's overlays are made only while "Show grip slots" is on and the box is valid -- a slot of priority 0 never is --
// and every one is destroyed when the view is turned off.)
// (2026-12-15 batch 3: + the NVG grab's box on the goggles, last -> 19; game.cpp BodySlotsFrame's static_assert checks it.)
constexpr int kBoxes = 24; // settings::kSlotCount, the weapon's magazine box and secondary grip box, the 5 attachment sockets, the NVG grab,
                           // (2026-12-24) the reload mechanism's 5 boxes (handle / slide, bolt catch / slide stop, feed cover, belt, tray)

void Publish(const Box boxes[kBoxes]);                                  // game thread, every frame while the view is on
void Start(::vr::IVROverlay* overlay, ::vr::IVRCompositor* compositor); // worker thread, after VR_Init
void Stop();                                                            // before VR_Shutdown (waits for the thread)

} // namespace bpvr::slotview
