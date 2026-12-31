#pragma once
// VULKAN HOST (feature/vulkan, 2026-12-30; analysis\vulkan\handoff.md, entry_interception.md): what vkhost.cpp (the vulkan-1.dll
// detours) and vr_runtime.cpp (the hand-off's Vulkan twins) share -- the Vulkan headers, the game's device as the vkCreateDevice
// detour recorded it with the mod's own function table, and the per-frame publish context of the vkQueuePresentKHR detour.
// Nothing Vulkan is linked: VK_NO_PROTOTYPES, every function is resolved at run time -- the mod's own through the REAL
// vkGetInstanceProcAddr / vkGetDeviceProcAddr (MinHook's trampolines), so its own calls never re-enter its detours. The include
// path third_party\vulkan\include (Vulkan headers 341) must be on the compiler's /I: vulkan_core.h includes "vk_video/...".
// Only vkhost.cpp and vr_runtime.cpp include this; vr_runtime.h forward-declares the two structs.

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#include <windows.h>
#include <vulkan/vulkan.h>

#include <cstdint>

namespace bpvr::vkhost {

// The mod's own device-level functions on the game's VkDevice, loaded through the real vkGetDeviceProcAddr (the top of the device's
// chain: an implicit layer's entry or the driver's, never a vulkan-1.dll export -- module_gating.md 4.4 measured 0 of 5 export-detour
// hits through those pointers). vkGetMemoryWin32HandlePropertiesKHR is null unless VK_KHR_external_memory_win32 is enabled.
#define BPVR_VK_DEVICE_FNS(X)                                                                                                        \
    X(vkCreateCommandPool) X(vkDestroyCommandPool) X(vkAllocateCommandBuffers) X(vkFreeCommandBuffers) X(vkResetCommandBuffer)         \
    X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkCmdPipelineBarrier) X(vkCmdCopyImage) X(vkCreateSemaphore) X(vkDestroySemaphore) \
    X(vkCreateFence) X(vkDestroyFence) X(vkWaitForFences) X(vkResetFences) X(vkQueueSubmit) X(vkCreateImage) X(vkDestroyImage)         \
    X(vkGetImageMemoryRequirements) X(vkAllocateMemory) X(vkFreeMemory) X(vkBindImageMemory) X(vkGetSwapchainImagesKHR)                \
    X(vkGetMemoryWin32HandlePropertiesKHR) X(vkCmdClearColorImage) X(vkCmdBlitImage)

struct DeviceFns
{
#define BPVR_VK_DECLARE_FN(name) PFN_##name name = nullptr;
    BPVR_VK_DEVICE_FNS(BPVR_VK_DECLARE_FN)
#undef BPVR_VK_DECLARE_FN
};

// (2026-12-31, VULKAN HUD CAPTURE; user: "Port it"; vkhudcap.h) The wrist screen's game-HUD capture's own extra device functions --
// its panel's render passes / framebuffers / views, the twins' descriptor pools / sets and constant ring, the redraw's commands, the
// fence polls. Loaded through the same real vkGetDeviceProcAddr as DeviceFns (driver pointers: our redraw, recorded into the game's
// command buffer, never re-enters vkcore's detours, vkhudeye's shift or vkconst's tracking), but in their own table and NOT checked
// into DeviceInfo::handOff -- a missing one turns only the capture off (DeviceInfo::captureFns), never the SteamVR hand-off.
#define BPVR_VK_CAPTURE_FNS(X)                                                                                                       \
    X(vkCreateRenderPass) X(vkCreateFramebuffer) X(vkCreateImageView) X(vkCreateBuffer) X(vkDestroyBuffer)                           \
    X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) X(vkMapMemory) X(vkCreateDescriptorPool) X(vkResetDescriptorPool)        \
    X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) X(vkGetFenceStatus) X(vkCmdBeginRenderPass) X(vkCmdEndRenderPass)          \
    X(vkCmdBindPipeline) X(vkCmdBindDescriptorSets) X(vkCmdBindVertexBuffers) X(vkCmdBindIndexBuffer) X(vkCmdSetViewport)            \
    X(vkCmdSetScissor) X(vkCmdDrawIndexed) X(vkCmdClearAttachments)

struct CaptureFns
{
#define BPVR_VK_DECLARE_FN(name) PFN_##name name = nullptr;
    BPVR_VK_CAPTURE_FNS(BPVR_VK_DECLARE_FN)
#undef BPVR_VK_DECLARE_FN
};

// The game's device (GRB_vulkan.exe makes one, vk+2C34BC, and never destroys it -- entry_interception.md 2.2). Written once by the
// vkCreateDevice detour before Active() turns true; read-only after.
struct DeviceInfo
{
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    char name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE] = {};
    uint32_t vendorId = 0, apiVersion = 0, driverVersion = 0;
    uint8_t luid[VK_LUID_SIZE] = {}; // VkPhysicalDeviceIDProperties::deviceLUID = DXGI_ADAPTER_DESC::AdapterLuid's bytes
    bool luidValid = false;
    // VK_KHR_external_memory_win32 + VK_KHR_win32_keyed_mutex enabled (+ every function below loaded): D3D11 textures can be
    // imported and written under their keyed mutex -- the hand-off works
    bool handOff = false;
    // swapchain_maintenance1 (KHR or EXT, the instance's surface_maintenance1 twin) enabled with its feature: present scaling
    bool presentScaling = false;
    VkPhysicalDeviceMemoryProperties memory{};
    DeviceFns fn;
    // (2026-12-31, VULKAN HUD CAPTURE: the panel's viewport limits -- maxViewportDimensions, viewportBoundsRange -- and the uniform
    // offset alignment of its constant ring; vkGetPhysicalDeviceProperties' own, kept whole)
    VkPhysicalDeviceLimits limits{};
    CaptureFns cfn;
    bool captureFns = false; // every CaptureFns entry loaded
};

// The keyed-mutex memories one hand-off submit may write: a pair = the slot's two textures.
constexpr uint32_t kMaxKeyedMemories = 4;

// One frame's hand-off, built by vkhost.cpp's vkQueuePresentKHR detour (the game's present thread, inside its graphics-queue lock
// vk+620B5E8) and filled by vr::PublishEyesVk, which records into cb. Then vkhost.cpp submits cb in one vkQueueSubmit that waits on
// the game's present semaphores (stage TRANSFER) with VkWin32KeyedMutexAcquireReleaseInfoKHR over keyed[] (acquire key 0, timeout 0;
// release key 1), signals the semaphore the real present waits on, and calls vr::CommitPublishVk with the result.
struct PublishContext
{
    // ---- in (vkhost.cpp) ----
    const DeviceInfo* dev = nullptr;
    VkCommandBuffer cb = VK_NULL_HANDLE; // recording; the presented image is already TRANSFER_SRC_OPTIMAL in it
    uint32_t queueFamily = 0;            // the present queue's family (the slot images' transfers from / to VK_QUEUE_FAMILY_EXTERNAL)
    VkImage image = VK_NULL_HANDLE;      // the presented swapchain image: the engine's final frame, whole (one eye, or flat)
    VkExtent2D extent{};                 // its extent: the eye-sized buffer
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkColorSpaceKHR colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    bool canWriteImage = false;          // the swapchain has TRANSFER_DST: the AER window copy-back may write the image
    // (verify round, 2026-12-30, vr_runtime review F3: no hook-fence list here any more -- what a remake of the slot imports or of the eye
    // image waits for first is every live swapchain's hook fences, vkhost::WaitAllHookFences, since those targets are device-wide)
    // ---- out (vr_runtime.cpp) ----
    VkImageLayout imageLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL; // where the recorded commands left the presented image
    // the keyed-mutex memories written (key 0 -> 1). (verify round, 2026-12-30, e2e defect 1: each at key 0 when listed -- a refused acquire
    // of several leaves those listed before the unavailable one acquired by Vulkan, NVIDIA 621.01 -- and a pair's right eye first)
    VkDeviceMemory keyed[kMaxKeyedMemories] = {};
    uint32_t keyedCount = 0;
};

} // namespace bpvr::vkhost
