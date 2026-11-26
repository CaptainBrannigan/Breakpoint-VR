#pragma once

namespace bpvr::hooks {

// Init thread: XInput, Present, and the SteamVR worker. The frame callback comes with the build check (dllmain).
void InstallAll();

} // namespace bpvr::hooks
