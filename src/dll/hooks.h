#pragma once

namespace bpvr::hooks {

// Init thread: XInput, Present, and the SteamVR worker. The frame callback comes with the build check (dllmain).
void InstallAll();
// The buttons the game was last given for controller 0 (XINPUT_GAMEPAD_*; the real pad + the VR controllers).
unsigned short LastPadButtons();

} // namespace bpvr::hooks
