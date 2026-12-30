#pragma once

#include <cstdint>

namespace bpvr::vr {
struct FrameStamp;
}

namespace bpvr::hooks {

// Init thread: XInput, Present, and the SteamVR worker. The frame callback comes with the build check (dllmain).
// (VULKAN HOST, feature/vulkan: no DXGI / D3D11 hooks at all -- vkhost.cpp's vulkan-1.dll detours drive the frame -- but XInput, the
// engine's window-size filter and the worker as in GRB.exe.)
void InstallAll();
// The buttons the game was last given for controller 0 (XINPUT_GAMEPAD_*; the real pad + the VR controllers).
unsigned short LastPadButtons();

// ---- VULKAN HOST (GRB_vulkan.exe; feature/vulkan) -- called by vkhost.cpp ----
// The game's present thread, inside vkQueuePresentKHR's detour, for the game's own window swapchain, before the real present: the
// mod's per-frame work that the DXGI Present hook runs in GRB.exe minus its Direct3D 11 parts (stereo::NoteBackBuffer, the engine
// side of stereo::OnPresent, LogXInputUse, stereo::StampForPresent; hooks.cpp OnPresent). width x height = the swapchain's extent (the
// eye-sized buffer). *tEnter = the frame timing's start. True when this frame is to be handed to SteamVR (VR connected, a stereo or
// flat frame that isn't skipped): *stamp is filled.
bool VulkanFrameBegin(uint32_t width, uint32_t height, vr::FrameStamp* stamp, long long* tEnter);
// Right after the real present (same thread): the "real Present blocked" timing and FrameTiming (5 s line), as in GRB.exe.
void VulkanFrameEnd(long long tEnter, long long presentStart, long long presentEnd);
// The eye-sized buffer for the game's window surface whose real currentExtent is realW x realH -- the same latch as the DX11 swap
// chain's (LatchBufferSize: SteamVR's per-eye size, waiting up to 6 s; else window x RenderScale; FitBuffer's limits), and the same
// gBufScaleX / Y and window-size filter values. vkhost.cpp's vkGetPhysicalDeviceSurfaceCapabilitiesKHR detour reports it as the
// surface's current / min / max extent (and the swapchain is made with present scaling). False = leave the caps alone (0 x 0 =
// minimised, nothing latched).
bool VulkanBufferSize(uint32_t realW, uint32_t realH, uint32_t* w, uint32_t* h);

} // namespace bpvr::hooks
