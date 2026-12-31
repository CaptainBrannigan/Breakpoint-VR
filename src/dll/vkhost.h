#pragma once
#include <cstdint>
// VULKAN HOST (feature/vulkan; analysis/vulkan/*.md): the mod inside GRB_vulkan.exe, the game's own Vulkan renderer. Entered as
// dinput8.dll (dllmain.cpp's role switch); MinHook detours on vulkan-1.dll's exports (a system DLL -- nothing is written into the
// game's image), installed from DllMain before the game's first Vulkan call:
//  - vkCreateInstance: the first call runs the mod's init (onFirstInstance, outside the loader lock) and adds the instance extensions
//    the hand-off / present scaling need;
//  - vkCreateDevice: adds VK_KHR_external_memory(_win32), VK_KHR_win32_keyed_mutex, dedicated allocation, swapchain_maintenance1 (+ its
//    feature struct), records the device / physical device / LUID and loads the mod's own device functions through the REAL
//    vkGetDeviceProcAddr;
//  - vkGetDeviceQueue: queue families; vkGetPhysicalDeviceSurfaceCapabilitiesKHR: the eye-sized extent (hooks::VulkanBufferSize) at
//    the engine's three caps calls; vkCreateSwapchainKHR: present scaling + TRANSFER_DST, the images recorded; vkDestroySwapchainKHR;
//  - vkQueuePresentKHR: the per-frame driver -- hooks::VulkanFrameBegin, then one extra vkQueueSubmit that waits on the game's present
//    semaphores, copies the presented image into the SteamVR worker's keyed-mutex hand-off slots (vr::PublishEyesVk; D3D11 textures
//    imported into the game's VkDevice) and signals the semaphore the real present waits on; VK_SUBOPTIMAL_KHR -> VK_SUCCESS for the
//    scaled swapchain; hooks::VulkanFrameEnd;
//  - vkGetInstanceProcAddr / vkGetDeviceProcAddr: the detoured names handed back as the detours to the game only.

namespace bpvr::vkhost {

// DllMain of the Vulkan-role copy (dinput8.dll in GRB_vulkan.exe; loader lock held): MH_Initialize + the detours above, enabled at
// once. Nothing else (no LoadLibrary, no D3D, no OpenVR, no waits). onFirstInstance runs on the game's thread at the first
// vkCreateInstance, before the instance is created and outside the loader lock: the mod's init (dllmain.cpp). False = nothing hooked
// (also when vkCreateInstance's own detour can't be enabled: the others are queued off in one pass and removed then, since without it the
// init never runs -- one whose removal fails stays patched in, passing straight through its trampoline). (verify round, 2026-12-30:)
// The hooks are queued (MH_QueueEnableHook) and enabled in ONE MH_ApplyQueued -- one thread freeze, never
// MH_ALL_HOOKS; only if that pass fails is each enabled on its own (MH_EnableHook per target, the fallback), and one that still fails is
// queued off, so no later MH_ApplyQueued (hooks.cpp's batches) enables it. The result is logged at the first vkCreateInstance, with a
// read-only check that the game's import slots hold the hooked exports. The shared Vulkan types are in vkshared.h.
bool InstallEarly(void (*onFirstInstance)());
// The game's VkDevice is known (its vkCreateDevice went through the detour).
bool Active();
// The eye-sized extent is in force for the game's window surface (hooks.cpp's engine window-size filter answers with the same size
// only then -- the engine compares the two exactly). (verify round, 2026-12-30: false again for the rest of the session once the answer is
// withdrawn -- a refused scaled swapchain, a storm of VK_ERROR_OUT_OF_DATE_KHR, the size outside the scaled extent, the window-size
// filter not in force, a surface without present scaling, a switch to exclusive fullscreen; hooks::VulkanBufferSizeWithdrawn is called
// with it.)
bool SizeLatched();
// (verify round, 2026-12-30, integration D6) The install report -- the hooks DllMain made, the game's import slots, the eye-sized
// buffer's gate -- written once, whichever comes first: the first vkCreateInstance (the detour, after the mod's init), or dllmain.cpp's
// start from DirectInput8Create when that detour never ran (the session that needs the import-slot report most). After InstallEarly.
void ReportInstall();
// (verify round, 2026-12-30; vr_runtime review F3) Every live game swapchain's hook fences waited, under vkhost's lock (no swapchain's
// objects can go meanwhile), bounded (2 s): vr_runtime's Vulkan twins call it before they free what any hook submit may still copy into
// -- the slot imports at a remake, the AER eye image at a size / format change, both device-wide. The present thread, inside the
// hand-off. False = not all finished in time.
bool WaitAllHookFences();
// (2026-12-30, vkconst.cpp) The game's device record (memory types, the mod's device functions) once Active(), else nullptr.
struct DeviceInfo;
const DeviceInfo* Device();
// SCOPE CAPTURE (2026-12-30; vkcore.cpp HCmdBeginRenderPass): records into the game's command buffer cb a copy of src -- our scope view's
// finished image, n x n VK_FORMAT_A2B10G10R10_UNORM_PACK32, in layout `layout` (the HUD pass's initial one) -- into our capture image
// (made once per n, kept), its layout restored after. Any thread. False: nothing recorded (no device, the image couldn't be made).
bool RecordScopeCapture(void* cb, uint64_t src, int layout, uint32_t n);
// NVG LENS CUT IN THE VULKAN HOST (2026-12-31, vknvgcut.cpp): a device function of the game's device through the REAL vkGetDeviceProcAddr
// (a driver / layer pointer -- our calls never pass our detours), for functions outside DeviceFns (a missing DeviceFns entry would turn
// the hand-off off, so vknvgcut keeps its own table). Null before Active() or for an unknown name.
void* DeviceProc(const char* name);

} // namespace bpvr::vkhost
