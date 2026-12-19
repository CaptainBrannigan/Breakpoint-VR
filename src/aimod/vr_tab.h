#pragma once
// GRB AI Tuner: its own tab ("AI Tuner") in the SteamVR dashboard, showing the same menu as the in-game overlay (the
// shared ui::Menu, drawn at 1.5x into a 1800 x 1140 bitmap and sent with IVROverlay::SetOverlayRaw when it changes), with
// the laser pointer as the mouse (the VR mod's dashboard.cpp approach).
//
// OpenVR is never loaded or initialised here: only when openvr_api.dll is already in the process (Breakpoint VR loads it)
// and SteamVR is initialised there (VR_GetGenericInterface gives an IVRSystem) is the tab made. Every IVROverlay call is
// made in a short batch: SteamVR's client DLL held loaded, Breakpoint VR's session lock held (a mutex
// "Local\BPVR_OpenVR_<pid>" it creates before its first VR_Init and holds around VR_InitInternal2 and both of its
// VR_ShutdownInternal calls; an older Breakpoint VR build without it: short batches only), and the session checked again
// right before (VR_GetGenericInterface waits while VR_Shutdown runs and gives nothing after; the init token changes after
// it). The VR mod waits at most 2 s for that lock, then goes ahead without it (and logs "SteamVR session lock: not taken
// within 2 s"): a batch held longer than 2 s could still overlap its init or shutdown. So inside a batch only SteamVR
// calls are made (a few, short): the overlay's events are queued there and the menu handles them after the batch; the
// menu is drawn with no SteamVR call in flight. When the session ends the tab goes with it and its handles are never
// touched again.

#include <string>

namespace bpai::vrtab {

void Start();      // its own thread (from ui::Start)
void Stop();       // destroys the tab if its session is still live, ends the thread
bool VrActive();   // SteamVR is initialised in this process (checked about once a second)
bool TabShown();   // the AI Tuner tab is in the SteamVR dashboard now (else the in-game menu is the menu, also in VR)
std::string Note();

} // namespace bpai::vrtab
