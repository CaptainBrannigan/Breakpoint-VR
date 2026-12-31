#pragma once

#include <cstdint>

namespace bpvr::vr {
struct FrameStamp;
}

namespace bpvr::hooks {

// Init thread: XInput, Present, and the SteamVR worker. The frame callback comes with the build check (dllmain).
// (VULKAN HOST, feature/vulkan: no DXGI / D3D11 hooks at all -- vkhost.cpp's vulkan-1.dll detours drive the frame -- but XInput and
// the worker as in GRB.exe; the engine's window-size filter went in before this thread started, InstallEngineWindowFilterEarly below.)
void InstallAll();
// The buttons the game was last given for controller 0 (XINPUT_GAMEPAD_*; the real pad + the VR controllers).
unsigned short LastPadButtons();
// TEXTURE CHURN (2026-12-30): nvg.cpp's CreateTexture2D detour counts each call here (a D3D11_TEXTURE2D_DESC*); hooks.cpp logs every 10 s.
void CountCreateTexture2D(const void* desc);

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
// minimised, nothing latched). (verify round, 2026-12-30: also false -- nothing latched or stored, logged once each -- for GRB.ini
// WindowMode 2 (exclusive fullscreen, as in DX11), while the engine window-size filter isn't in force (EngineWindowFilterOn; one retry
// at the first call), and after VulkanBufferSizeWithdrawn.)
bool VulkanBufferSize(uint32_t realW, uint32_t realH, uint32_t* w, uint32_t* h);
// (verify round, 2026-12-30) The eye-sized answer withdrawn: vkhost.cpp refused it after VulkanBufferSize (outside the scaled-extent
// range, the scaled swapchain refused, a storm of OUT_OF_DATE) -- gBufScaleX / Y back to 1 and the window-size filter's scales cleared,
// so the GetClientRect filter passes the real rect and the engine settles at the window's own size. For the rest of the session: every
// later VulkanBufferSize answers false (a restart tries again). Idempotent; logs once (an event line -- the caller's error line gives the
// reason) and says it in the dashboard's resolution note.
void VulkanBufferSizeWithdrawn();
// (verify round) The engine window-size filter (GetClientRect through the game's import slot, answered only for the call returning to
// vk+2DD9C1) is installed and enabled. The caps detour must not report an eye-sized extent without it (the engine compares the two
// every frame and would recreate its swapchain each time). In the Vulkan host it is installed early, on the game's thread at its first
// vkCreateInstance (InstallEngineWindowFilterEarly, dllmain.cpp StartVulkanHost), before the device and the window exist; if the import
// slot didn't hold GetClientRect / GetWindowRect then, VulkanBufferSize retries once at the game's first caps call. The Vulkan host's
// state only (GRB.exe: false -- its filter goes in with the swap chain's hooks and nothing there asks).
bool EngineWindowFilterOn();
void InstallEngineWindowFilterEarly(bool fromInstance); // (Vulkan host only, once; a no-op in GRB.exe. fromInstance: only the log's wording)

} // namespace bpvr::hooks
