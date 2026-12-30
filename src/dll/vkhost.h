#pragma once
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
// (also when vkCreateInstance's own detour can't be enabled: the others are removed then, since without it the init never runs). Each
// hook is enabled on its own (MH_EnableHook per target, never MH_ALL_HOOKS); the result is logged at the first vkCreateInstance, with a
// read-only check that the game's import slots hold the hooked exports. The shared Vulkan types are in vkshared.h.
bool InstallEarly(void (*onFirstInstance)());
// The game's VkDevice is known (its vkCreateDevice went through the detour).
bool Active();
// The eye-sized extent is in force for the game's window surface (hooks.cpp's engine window-size filter answers with the same size
// only then -- the engine compares the two exactly).
bool SizeLatched();

} // namespace bpvr::vkhost
