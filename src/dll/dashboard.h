#pragma once
// The SteamVR dashboard tab "Breakpoint VR": every setting (settings.h's table) in three columns -- technical left, body
// and IK centre, weapons and in-game right -- driven by SteamVR's laser pointer. Drawn with GDI into a bitmap and
// uploaded with SetOverlayRaw only when it changes, on its own thread (ported from the MOHW mod's vr_overlay.cpp).

namespace vr {
class IVROverlay;
}

#include <mutex>

namespace bpvr::dashboard {

// Every IVROverlay call from any thread goes under this.
std::mutex& OverlayMutex();
void Start(::vr::IVROverlay* overlay); // worker thread, after VR_Init
void Stop();                           // worker thread, before VR_Shutdown (waits for the dashboard thread)

} // namespace bpvr::dashboard
