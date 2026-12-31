// VULKAN HOST (feature/vulkan, 2026-12-30; analysis\vulkan\entry_interception.md 1.5 / 2.3, handoff.md 4, render_size.md 3.2 -- their
// recommendations are the spec this follows; measured on this machine: RTX 4090, NVIDIA 621.01, Vulkan loader 1.4.357). The mod inside
// GRB_vulkan.exe, the game's own Vulkan renderer: MinHook detours on vulkan-1.dll's EXPORTS (a system DLL -- nothing is written into
// the game's image, the Denuvo rule), installed from the DllMain of the dinput8.dll copy, before any game code runs.
//  - The game calls all 108 of its Vulkan imports through `jmp [slot]` thunks (vk+42C4E2A..vk+42C50AC) into the export stubs, so an
//    export detour sees every call, however and whenever the protector fills the slots (each hooked function's slot is checked, read
//    only, at the first vkCreateInstance). The exceptions: vkGetDeviceProcAddr hands out driver pointers, vkGetInstanceProcAddr loader
//    trampolines -- their detours hand the GAME (return address in its image) our detour for a detoured name; everyone else, and every
//    other name, gets the real pointer. (The game fetches 8 names that way today, none of them detoured: HDR / FSE / VMA.)
//  - The mod's own Vulkan calls go through the REAL vkGetInstanceProcAddr / vkGetDeviceProcAddr (the trampolines): the top of the chain,
//    never an export, so its own work never re-enters these detours.
//  - The game never destroys its device or instance (neither is imported, neither name is in the exe): nothing here depends on it.
// Per frame (vkQueuePresentKHR, the game's present thread, inside its graphics-queue lock vk+620B5E8): hooks::VulkanFrameBegin (the
// engine side of the DXGI Present hook), then ONE extra vkQueueSubmit on the presenting queue -- it waits the game's present semaphores
// (stage TRANSFER), copies the presented image into the SteamVR worker's keyed-mutex hand-off slots (vr::PublishEyesVk: D3D11 textures
// imported into the game's VkDevice), and signals a per-image semaphore the real present waits on instead -- then the real present
// (timed), VK_SUBOPTIMAL_KHR -> VK_SUCCESS for the scaled swapchain, hooks::VulkanFrameEnd. Measured (handoff.md 2): ~0.03 ms CPU a
// frame, 0 wrong of 3,185 content checks; AER pairs 600/600, the window copy-back 599/599. Nothing here ran inside the game yet.

#include "vkhost.h"
#include "vkcore.h"
#include "vkshared.h"

#include "game.h"
#include "hooks.h"
#include "log.h"
#include "perf.h"
#include "vr_runtime.h"
#include "vkscope.h" // (SCOPE RENDER IN THE VULKAN HOST: our hidden window's surface, swapchain and present)
#include "stereo.h"  // (SCOPE RENDER IN THE VULKAN HOST: OnFrameEndVk)
#include "vkhudeye.h" // (HUD PER EYE IN THE VULKAN HOST, 2026-12-30: its frame boundary)
#include "vkhudcap.h" // (VULKAN HUD CAPTURE, 2026-12-31: the wrist screen's game-HUD pages -- its frame boundary and hand-off)
#include "vknvgcut.h" // (NVG LENS CUT IN THE VULKAN HOST, 2026-12-31: the eye image's size)

#include "../../third_party/minhook/include/MinHook.h"

#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

#pragma intrinsic(_ReturnAddress)

namespace bpvr::vkhost {
namespace {

// ---- the game's call sites (GRB_vulkan.exe as analysed; Vulkan RVAs, used only when game::IsVulkanHost()) ----
// vkGetPhysicalDeviceSurfaceCapabilitiesKHR has exactly three game call sites, all sizing the window output or its swapchain
// (render_size.md 1.5). The game calls the import thunk vk+42C507C, which jumps through the slot into the export, so _ReturnAddress()
// in the detour is the game's own return address.
constexpr uintptr_t kCapsReturnOutputCtor = 0x2B5337;  // vk+2B5332 in the window output ctor vk+2B5150 (the first: render init)
constexpr uintptr_t kCapsReturnWindowCheck = 0x2DDAC0; // vk+2DDABB in the per-frame window-size check vk+2DD970
constexpr uintptr_t kCapsReturnRecreate = 0x2D67FA;    // vk+2D67F5 in the swapchain check / recreate (vtable slot +0x28) vk+2D67D0

constexpr uint64_t kFenceWaitNs = 1000000000ull; // the hook's own fence before reusing an image's objects (measured 0.001-0.05 ms)
constexpr uint64_t kIdleWaitNs = 2000000000ull;  // every hook fence of a swapchain, before its objects go (~1 frame)

// ---- the detours (below) and the real functions behind them: MinHook's trampolines into the original export code ----
VkResult VKAPI_CALL HookedCreateInstance(const VkInstanceCreateInfo* ci, const VkAllocationCallbacks* alloc, VkInstance* out);
VkResult VKAPI_CALL HookedCreateDevice(VkPhysicalDevice phys, const VkDeviceCreateInfo* ci, const VkAllocationCallbacks* alloc, VkDevice* out);
void VKAPI_CALL HookedGetDeviceQueue(VkDevice device, uint32_t family, uint32_t index, VkQueue* queue);
VkResult VKAPI_CALL HookedGetSurfaceCaps(VkPhysicalDevice phys, VkSurfaceKHR surface, VkSurfaceCapabilitiesKHR* caps);
VkResult VKAPI_CALL HookedCreateSwapchain(VkDevice device, const VkSwapchainCreateInfoKHR* ci, const VkAllocationCallbacks* alloc,
                                          VkSwapchainKHR* out);
VkResult VKAPI_CALL HookedGetSwapchainImages(VkDevice device, VkSwapchainKHR swapchain, uint32_t* count, VkImage* images);
VkResult VKAPI_CALL HookedAcquireNextImage(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout, VkSemaphore semaphore, VkFence fence,
                                           uint32_t* index);
void VKAPI_CALL HookedDestroySwapchain(VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks* alloc);
VkResult VKAPI_CALL HookedQueuePresent(VkQueue queue, const VkPresentInfoKHR* info);
PFN_vkVoidFunction VKAPI_CALL HookedGetInstanceProcAddr(VkInstance instance, const char* name);
PFN_vkVoidFunction VKAPI_CALL HookedGetDeviceProcAddr(VkDevice device, const char* name);

PFN_vkCreateInstance g_realCreateInstance = nullptr;
PFN_vkCreateDevice g_realCreateDevice = nullptr;
PFN_vkGetDeviceQueue g_realGetDeviceQueue = nullptr;
PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR g_realGetSurfaceCaps = nullptr;
PFN_vkCreateSwapchainKHR g_realCreateSwapchain = nullptr;
PFN_vkGetSwapchainImagesKHR g_realGetSwapchainImages = nullptr;
PFN_vkAcquireNextImageKHR g_realAcquireNextImage = nullptr;
PFN_vkDestroySwapchainKHR g_realDestroySwapchain = nullptr;
PFN_vkQueuePresentKHR g_realQueuePresent = nullptr;
PFN_vkGetInstanceProcAddr g_realGetInstanceProcAddr = nullptr;
PFN_vkGetDeviceProcAddr g_realGetDeviceProcAddr = nullptr;

struct HookSpec
{
    const char* name;
    void* detour;
    void** original;
    uint32_t importSlot; // the game's own import slot of the function (Vulkan RVA; handoff\vk_import_sites.txt, rendersize\iat_vk.txt)
    void* target = nullptr; // the export
    MH_STATUS created = MH_UNKNOWN, enabled = MH_UNKNOWN;
};
HookSpec g_hooks[] = {
    {"vkCreateInstance", reinterpret_cast<void*>(&HookedCreateInstance), reinterpret_cast<void**>(&g_realCreateInstance), 0x4545930},
    {"vkCreateDevice", reinterpret_cast<void*>(&HookedCreateDevice), reinterpret_cast<void**>(&g_realCreateDevice), 0x45458F0},
    {"vkGetDeviceQueue", reinterpret_cast<void*>(&HookedGetDeviceQueue), reinterpret_cast<void**>(&g_realGetDeviceQueue), 0x45458D0},
    {"vkGetPhysicalDeviceSurfaceCapabilitiesKHR", reinterpret_cast<void*>(&HookedGetSurfaceCaps), reinterpret_cast<void**>(&g_realGetSurfaceCaps),
     0x4545620},
    {"vkCreateSwapchainKHR", reinterpret_cast<void*>(&HookedCreateSwapchain), reinterpret_cast<void**>(&g_realCreateSwapchain), 0x4545608},
    {"vkGetSwapchainImagesKHR", reinterpret_cast<void*>(&HookedGetSwapchainImages), reinterpret_cast<void**>(&g_realGetSwapchainImages), 0x45455F8},
    // (2026-12-30, integration: the acquire's SUBOPTIMAL too -- the engine's acquire paths vk+2D68B0 / vk+2DE870 (calls at vk+2D6915 /
    // vk+2DE8F2 / vk+2DE950, rendersize\refs_vk_thunks.txt) would recreate a scaled swapchain on it; NVIDIA 621.01 returned SUCCESS in the
    // probe, other drivers may not)
    {"vkAcquireNextImageKHR", reinterpret_cast<void*>(&HookedAcquireNextImage), reinterpret_cast<void**>(&g_realAcquireNextImage), 0x45455F0},
    {"vkDestroySwapchainKHR", reinterpret_cast<void*>(&HookedDestroySwapchain), reinterpret_cast<void**>(&g_realDestroySwapchain), 0x4545600},
    {"vkQueuePresentKHR", reinterpret_cast<void*>(&HookedQueuePresent), reinterpret_cast<void**>(&g_realQueuePresent), 0x45455E8},
    {"vkGetInstanceProcAddr", reinterpret_cast<void*>(&HookedGetInstanceProcAddr), reinterpret_cast<void**>(&g_realGetInstanceProcAddr), 0x4545900},
    {"vkGetDeviceProcAddr", reinterpret_cast<void*>(&HookedGetDeviceProcAddr), reinterpret_cast<void**>(&g_realGetDeviceProcAddr), 0x45458F8},
};
constexpr int kHookCount = static_cast<int>(sizeof(g_hooks) / sizeof(g_hooks[0]));

// (verify round, 2026-12-30) The detour is created and enabled (InstallEarly's outcome).
bool HookOn(const void* detour)
{
    for (const HookSpec& h : g_hooks)
        if (h.detour == detour)
            return h.created == MH_OK && h.enabled == MH_OK;
    return false;
}

void (*g_onFirstInstance)() = nullptr;
std::once_flag g_firstInstance;
MH_STATUS g_mhInit = MH_UNKNOWN;
long long g_installTicks = 0; // DllMain: MH_Initialize + the creates + the enables (perf ticks), for the report

// ---- the game's instance and device (under g_mutex while written; DeviceInfo is fixed once g_active is set) ----
std::mutex g_mutex;
struct InstanceFns
{
    PFN_vkEnumerateDeviceExtensionProperties enumerateDeviceExtensions = nullptr;
    PFN_vkGetPhysicalDeviceProperties properties = nullptr;
    PFN_vkGetPhysicalDeviceProperties2 properties2 = nullptr;
    PFN_vkGetPhysicalDeviceFeatures2 features2 = nullptr;
    PFN_vkGetPhysicalDeviceMemoryProperties memoryProperties = nullptr;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties queueFamilies = nullptr;
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR presentModes = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR surfaceCaps2 = nullptr; // (VK_KHR_get_surface_capabilities2)
};
VkInstance g_instance = VK_NULL_HANDLE; // the game's (vk+2C3B04)
InstanceFns g_ifn;
int g_surfaceMaint = 0; // surface_maintenance1 on the game's instance: 0 none, 1 KHR, 2 EXT (swapchain_maintenance1 must match it)
DeviceInfo g_dev;
std::atomic<bool> g_active{false};

// vkGetDeviceQueue: queue -> family (the hook's command pool is made on the present queue's family). Under g_mutex.
struct QueueRecord
{
    VkQueue queue;
    VkDevice device;
    uint32_t family, index;
};
constexpr int kMaxQueues = 16;
QueueRecord g_queues[kMaxQueues];
int g_queueCount = 0;

// ---- the eye-sized buffer (render_size.md 3.2) ----
std::atomic<VkSurfaceKHR> g_gameSurface{VK_NULL_HANDLE}; // the surface of the caps calls at the three game sites: the window's
std::atomic<bool> g_sizeLatched{false};
// (verify round, 2026-12-30; vkhost review 1-3, integration review D2 / D3) The eye-sized answer is a scheme of five detours and hooks.cpp's
// engine window-size filter: the caps lie, the scaled swapchain (create / destroy), the SUBOPTIMAL mapping (acquire, present) and the
// GetClientRect filter must ALL be in force, or the engine recreates its swapchain every frame (render_size.md 2.3 'lieonly' /
// 'scalednomap': 150 recreations in 150 frames, nothing shown). g_eyeSizeAllowed: the five detours enabled (InstallEarly, final: a hook
// that failed there is queued off, so no later MH_ApplyQueued enables it behind this flag). g_recordSwapchains: create AND destroy
// enabled -- else the records aren't kept (a destroy unseen would leave a stale record whose handle a new swapchain can reuse).
// g_eyeSizeRevoked: the eye-sized answer withdrawn for the session (RevokeEyeSize) -- the caps are real from then on.
std::atomic<bool> g_eyeSizeAllowed{false};
std::atomic<bool> g_recordSwapchains{false};
std::atomic<bool> g_eyeSizeRevoked{false};
// The circuit breaker (vkhost review 1: an implicit layer that rebuilds the create info and drops the scaling struct -- the create
// succeeds, and every present of the unscaled, mismatched IMMEDIATE swapchain is VK_ERROR_OUT_OF_DATE_KHR; a scaled one returns SUBOPTIMAL
// (IMMEDIATE) or SUCCESS (FIFO), measured). The engine recreates after each OUT_OF_DATE, so every swapchain of that storm is presented
// ONCE: the count runs across the scaled swapchains, from the session's first scaled present until one comes back SUCCESS / SUBOPTIMAL
// (then the scaling demonstrably reaches the driver and the breaker is off for good). Present thread only (inside the game's queue lock).
constexpr int kScaledOutOfDateLimit = 3;
int g_scaledOutOfDate = 0;
bool g_scaledProven = false;
// (re-review 2026-12-30, diff_review.md nit: the storm repeats ONE extent on ONE window -- a first present out of date at another size is
// a real resize during start-up, which starts the count again instead of adding to it)
VkExtent2D g_oodExtent{}, g_oodWindow{};

// The eye-sized answer withdrawn for the session, once: the caps detour answers the real caps from here on (the engine's next caps read
// sizes its output and swapchain to the window: one recreation, then its per-frame check matches again), vkhost::SizeLatched() false
// (hooks.cpp's GetClientRect filter passes the real rect), and hooks::VulkanBufferSizeWithdrawn puts gBufScaleX / Y back to 1. Order:
// the flag first, SizeLatched second -- a caps call racing it (HookedGetSurfaceCaps) stores SizeLatched before it re-reads the flag, so
// whichever thread stores last, SizeLatched ends false. Never called with g_mutex held (hooks' size lock is taken inside).
void RevokeEyeSize(const char* why)
{
    if (g_eyeSizeRevoked.exchange(true))
        return;
    g_sizeLatched.store(false);
    hooks::VulkanBufferSizeWithdrawn();
    BPVR_ERROR("Vulkan host: the eye-sized buffer is off for this session -- %s: the game renders at the window's own size (the swapchain "
               "is made again once at the real size)",
               why);
}
// PRESENT SCALING on the game's window surface, checked once per surface (render_size.md 2.2: every scaling and gravity supported on
// this machine, scaled extent 1x1..0xFFFFFFFE, all present modes). Under g_mutex.
struct ScalingCheck
{
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    bool ok = false;
    VkPresentModeKHR gameMode = VK_PRESENT_MODE_FIFO_KHR;
    VkExtent2D minScaled{1, 1}, maxScaled{0xFFFFFFFFu, 0xFFFFFFFFu};
};
ScalingCheck g_scaling;

// ---- the game's swapchain(s) (the window output makes one; recreation destroys before it creates, oldSwapchain NULL) ----
struct HookImage
{
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkSemaphore copied = VK_NULL_HANDLE; // signalled by the hook's submit, waited by the real present instead of the game's semaphores
};
struct GameSwapchain
{
    VkSwapchainKHR handle = VK_NULL_HANDLE;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkColorSpaceKHR colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    VkExtent2D extent{}, window{};
    VkImageUsageFlags usageAsked = 0, usage = 0;
    VkPresentModeKHR presentMode = VK_PRESENT_MODE_FIFO_KHR;
    bool scaled = false; // made with present scaling (an eye-sized buffer on the window): VK_SUBOPTIMAL_KHR -> VK_SUCCESS
    std::vector<VkImage> images;
    // the hook's own objects per swapchain image, made at the first present (handoff.md 4.6.4: guarded by the hook's OWN fence -- the
    // game's frame fence doesn't cover the hook's submission, and the probe's first FIFO run re-recorded a pending command buffer)
    VkCommandPool pool = VK_NULL_HANDLE;
    uint32_t poolFamily = 0;
    std::vector<HookImage> per;
    std::vector<VkFence> fences; // per image, made signalled (contiguous: waited all at once)
    bool objectsFailed = false;
    std::vector<VkPipelineStageFlags> waitStages; // the hook submit's wait stages, one per game semaphore (kept: no allocation a frame)
    long long presents = 0, handedOver = 0;
};
std::vector<GameSwapchain*> g_swapchains; // (under g_mutex)
// SCOPE RENDER IN THE VULKAN HOST (vkscope.h, 2026-12-30): our hidden window's swapchain -- never in g_swapchains (no frame, no hand-off),
// its own hook objects for the copy into the shared scope texture. (Under g_mutex.)
GameSwapchain* g_scopeSc = nullptr;

// ---- the per-frame driver's 5 s counts (present thread only: the game presents inside its queue lock) ----
struct PresentStats
{
    long long windowStart = 0;
    int frames = 0, handedOver = 0, keyed = 0, nothing = 0, refused = 0, errors = 0, mapped = 0, outOfDate = 0, otherResults = 0;
    VkResult lastRefusal = VK_SUCCESS;
    long long hookTicks = 0, hookMax = 0, fenceMax = 0, presentTicks = 0;
    // (2026-12-30, first live run: the hook averaged 2.1-2.5 ms a frame in AER against 0.05 flat, its fence wait up to 7-8 ms -- where the
    // time goes, as averages: the wait on this image's hook fence, PublishEyesVk -- the copies recorded and the slot device's keyed-mutex
    // checks -- and the vkQueueSubmit)
    long long fenceTicks = 0, publishTicks = 0, submitTicks = 0;
    uint32_t width = 0, height = 0;
} g_stats;

// ---- helpers ----
bool InGameImage(const void* address)
{
    static const uintptr_t lo = game::Base();
    static const uintptr_t hi = [] {
        const auto* b = reinterpret_cast<const unsigned char*>(game::Base());
        const int32_t lfanew = *reinterpret_cast<const int32_t*>(b + 0x3C);
        return game::Base() + *reinterpret_cast<const uint32_t*>(b + lfanew + 0x50); // SizeOfImage
    }();
    const uintptr_t a = reinterpret_cast<uintptr_t>(address);
    return a >= lo && a < hi;
}

// "module+0xRVA" of an address, for the log.
void Where(const void* p, char* out, size_t size)
{
    HMODULE m = nullptr;
    if (p && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(p), &m) &&
        m)
    {
        char path[MAX_PATH] = {};
        GetModuleFileNameA(m, path, MAX_PATH);
        const char* slash = strrchr(path, '\\');
        snprintf(out, size, "%s+0x%IX", slash ? slash + 1 : path, reinterpret_cast<uintptr_t>(p) - reinterpret_cast<uintptr_t>(m));
    }
    else
        snprintf(out, size, "%p", p);
}

void Append(char* out, size_t size, const char* text)
{
    const size_t used = strlen(out);
    if (used + 1 < size)
        snprintf(out + used, size - used, "%s%s", used ? ", " : "", text);
}

bool Supported(const std::vector<VkExtensionProperties>& available, const char* name)
{
    for (const VkExtensionProperties& e : available)
        if (strcmp(e.extensionName, name) == 0)
            return true;
    return false;
}

// The game's extension list plus what the mod adds: only extensions the implementation supports and the list doesn't hold already.
struct ExtensionList
{
    std::vector<const char*> names;
    char added[400] = "";
    int addedCount = 0;
    ExtensionList(uint32_t count, const char* const* list)
    {
        if (list)
            names.assign(list, list + count);
    }
    bool Has(const char* name) const
    {
        for (const char* n : names)
            if (n && strcmp(n, name) == 0)
                return true;
        return false;
    }
    // listed by the game already, or supported and added now
    bool Want(const std::vector<VkExtensionProperties>& available, const char* name)
    {
        if (Has(name))
            return true;
        if (!Supported(available, name))
            return false;
        names.push_back(name);
        Append(added, sizeof(added), name);
        ++addedCount;
        return true;
    }
};

const VkBaseInStructure* FindInChain(const void* chain, VkStructureType type)
{
    for (auto* s = static_cast<const VkBaseInStructure*>(chain); s; s = s->pNext)
        if (s->sType == type)
            return s;
    return nullptr;
}

GameSwapchain* FindSwapchainLocked(VkSwapchainKHR handle)
{
    for (GameSwapchain* sc : g_swapchains)
        if (sc->handle == handle)
            return sc;
    return nullptr;
}

bool QueueFamilyOf(VkQueue queue, uint32_t* family)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    for (int i = 0; i < g_queueCount; ++i)
        if (g_queues[i].queue == queue)
        {
            *family = g_queues[i].family;
            return true;
        }
    return false;
}

// ---- the first vkCreateInstance: the mod's init, then the report of what DllMain installed ----
// (verify round, 2026-12-30, integration D6: written once -- vkhost::ReportInstall, below, lets dllmain.cpp's DirectInput8Create-first start
// write it too, the session that needs it most)
std::once_flag g_installReported;
void WriteInstallReport()
{
    int created = 0, enabled = 0;
    char failed[400] = "";
    for (const HookSpec& h : g_hooks)
    {
        created += h.created == MH_OK ? 1 : 0;
        enabled += h.enabled == MH_OK ? 1 : 0;
        if (h.enabled != MH_OK)
        {
            char item[128];
            snprintf(item, sizeof(item), "%s %s", h.name, MH_StatusToString(h.created != MH_OK ? h.created : h.enabled));
            Append(failed, sizeof(failed), item);
        }
    }
    wchar_t vkPath[MAX_PATH] = L"?";
    if (HMODULE vk = GetModuleHandleW(L"vulkan-1.dll"))
        GetModuleFileNameW(vk, vkPath, MAX_PATH);
    BPVR_LOG("Vulkan host (%s): %d of %d vulkan-1.dll export hooks installed in DllMain (%ls; MH_Initialize %s, %d created, %d enabled in one "
             "pass, %.1f ms)%s%s",
             game::HostName(), enabled, kHookCount, vkPath, MH_StatusToString(g_mhInit), created, enabled, perf::ToMs(g_installTicks),
             failed[0] ? " -- NOT: " : "", failed);
    // The game's own import slots, read only (render_size.md 4: the export detours catch the game's calls only if the protector fills
    // the slots with the export addresses, the values GetProcAddress returns -- as it does for user32 in GRB.exe, hooks.cpp).
    if (!game::IsVulkanHost())
    {
        BPVR_LOG("Vulkan host: not the analysed GRB_vulkan.exe build -- the import slots aren't checked and the game's caps calls aren't "
                 "recognised (no eye-sized buffer)");
        return;
    }
    int match = 0;
    char missed[600] = "";
    for (const HookSpec& h : g_hooks)
    {
        void* slot = nullptr;
        const bool read = game::Read(game::Base() + h.importSlot, &slot);
        if (read && slot && slot == h.target)
        {
            ++match;
            continue;
        }
        char where[96], item[200];
        Where(slot, where, sizeof(where));
        snprintf(item, sizeof(item), "%s: vk+%X holds %s", h.name, h.importSlot, read ? where : "(unreadable)");
        Append(missed, sizeof(missed), item);
    }
    BPVR_LOG("Vulkan host: the game's import slots: %d of %d hold the vulkan-1.dll export (its calls reach the detours)%s%s", match, kHookCount,
             missed[0] ? " -- NOT: " : "", missed);
    // (verify round, 2026-12-30: the eye-sized buffer's gate -- g_eyeSizeAllowed / g_recordSwapchains, above -- said when it is closed)
    if (!g_eyeSizeAllowed.load())
        BPVR_ERROR("Vulkan host: the eye-sized buffer stays off this session -- it needs the detours on the surface caps, vkCreateSwapchainKHR, "
                   "vkDestroySwapchainKHR, vkAcquireNextImageKHR and vkQueuePresentKHR all enabled (the NOT: list above)%s",
                   g_recordSwapchains.load() ? "" : "; the game's swapchains aren't recorded either (no hand-off)");
}

// The install report, then VULKAN CORE's start (its install line and the shader container's index) -- once, from either way in.
void ReportAndStartCore()
{
    WriteInstallReport();
    vkcore::Start();
}

void FirstInstance()
{
    if (g_onFirstInstance)
        g_onFirstInstance(); // the mod's init (dllmain.cpp): log, settings, crash log, the build check, InitThread
    std::call_once(g_installReported, ReportAndStartCore);
}

std::vector<VkExtensionProperties> InstanceExtensions()
{
    std::vector<VkExtensionProperties> v;
    const auto fn = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(
        g_realGetInstanceProcAddr ? g_realGetInstanceProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties") : nullptr);
    uint32_t n = 0;
    if (!fn || fn(nullptr, &n, nullptr) != VK_SUCCESS || !n)
        return v;
    v.resize(n);
    if (fn(nullptr, &n, v.data()) < 0)
        v.clear();
    else
        v.resize(n);
    return v;
}

template <typename T> T InstanceFn(VkInstance instance, const char* name, const char* alias = nullptr)
{
    if (!g_realGetInstanceProcAddr)
        return nullptr;
    PFN_vkVoidFunction f = g_realGetInstanceProcAddr(instance, name);
    if (!f && alias)
        f = g_realGetInstanceProcAddr(instance, alias);
    return reinterpret_cast<T>(f);
}

// ---- vkCreateInstance (the game's: vk+2C3B04, from app init vk+373C5E6 -- its first Vulkan call) ----
// The first call from anyone runs the mod's init. For the game's: VK_KHR_get_surface_capabilities2 (the game lists it itself when
// supported, vk+459CB30) and VK_KHR_surface_maintenance1 -- or the EXT form -- for the present scaling (render_size.md 3.2 step 3);
// API 1.1 (the game's, vk+2C3ACB) already has external memory capabilities and properties2 core. Refused: created as the game asked.
VkResult VKAPI_CALL HookedCreateInstance(const VkInstanceCreateInfo* ci, const VkAllocationCallbacks* alloc, VkInstance* out)
{
    const bool game = InGameImage(_ReturnAddress());
    std::call_once(g_firstInstance, FirstInstance);
    if (!game || !ci || !out)
        return g_realCreateInstance(ci, alloc, out);
    const long long t0 = perf::Now();
    const std::vector<VkExtensionProperties> available = InstanceExtensions();
    ExtensionList ext(ci->enabledExtensionCount, ci->ppEnabledExtensionNames);
    const uint32_t api = ci->pApplicationInfo ? ci->pApplicationInfo->apiVersion : VK_API_VERSION_1_0;
    if (api < VK_API_VERSION_1_1)
    {
        ext.Want(available, VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME);
        ext.Want(available, VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME);
    }
    // (verify round, 2026-12-30, e2e N2: both depend on VK_KHR_surface -- added only when the game's list holds it, as the real game's
    // always does, vk+459C908; an instance without it got both in the e2e role run R7, which a validation layer would refuse)
    bool caps2 = ext.Has(VK_KHR_SURFACE_EXTENSION_NAME) && ext.Want(available, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);
    int maint = 0;
    if (caps2)
        maint = ext.Want(available, VK_KHR_SURFACE_MAINTENANCE_1_EXTENSION_NAME) ? 1 : ext.Want(available, VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME) ? 2 : 0;
    VkInstanceCreateInfo c = *ci;
    c.enabledExtensionCount = static_cast<uint32_t>(ext.names.size());
    c.ppEnabledExtensionNames = ext.names.data();
    const long long t1 = perf::Now();
    VkResult r = g_realCreateInstance(&c, alloc, out);
    const long long t2 = perf::Now();
    if (r != VK_SUCCESS && ext.addedCount)
    {
        BPVR_ERROR("Vulkan host: the game's vkCreateInstance with %s added failed (%d): made again as the game asked -- no present scaling",
                   ext.added, static_cast<int>(r));
        r = g_realCreateInstance(ci, alloc, out);
        const ExtensionList own(ci->enabledExtensionCount, ci->ppEnabledExtensionNames);
        caps2 = own.Has(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);
        maint = !caps2 ? 0 : own.Has(VK_KHR_SURFACE_MAINTENANCE_1_EXTENSION_NAME) ? 1 : own.Has(VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME) ? 2 : 0;
    }
    if (r == VK_SUCCESS)
    {
        InstanceFns f;
        f.enumerateDeviceExtensions = InstanceFn<PFN_vkEnumerateDeviceExtensionProperties>(*out, "vkEnumerateDeviceExtensionProperties");
        f.properties = InstanceFn<PFN_vkGetPhysicalDeviceProperties>(*out, "vkGetPhysicalDeviceProperties");
        f.properties2 = InstanceFn<PFN_vkGetPhysicalDeviceProperties2>(*out, "vkGetPhysicalDeviceProperties2", "vkGetPhysicalDeviceProperties2KHR");
        f.features2 = InstanceFn<PFN_vkGetPhysicalDeviceFeatures2>(*out, "vkGetPhysicalDeviceFeatures2", "vkGetPhysicalDeviceFeatures2KHR");
        f.memoryProperties = InstanceFn<PFN_vkGetPhysicalDeviceMemoryProperties>(*out, "vkGetPhysicalDeviceMemoryProperties");
        f.queueFamilies = InstanceFn<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(*out, "vkGetPhysicalDeviceQueueFamilyProperties");
        f.presentModes = InstanceFn<PFN_vkGetPhysicalDeviceSurfacePresentModesKHR>(*out, "vkGetPhysicalDeviceSurfacePresentModesKHR");
        if (caps2)
            f.surfaceCaps2 = InstanceFn<PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR>(*out, "vkGetPhysicalDeviceSurfaceCapabilities2KHR");
        std::lock_guard<std::mutex> lock(g_mutex);
        g_instance = *out;
        g_ifn = f;
        g_surfaceMaint = maint;
    }
    static int lines = 0;
    if (lines++ < 4)
        BPVR_LOG("Vulkan host: the game's vkCreateInstance (API %u.%u, %u extensions asked): %s%s -> %d (real call %.1f ms, our extension scan %.1f "
                 "ms); surface_maintenance1 %s",
                 VK_API_VERSION_MAJOR(api), VK_API_VERSION_MINOR(api), ci->enabledExtensionCount, ext.addedCount ? "added " : "nothing added",
                 ext.added, static_cast<int>(r), perf::ToMs(t2 - t1), perf::ToMs(t1 - t0), maint == 1 ? "KHR" : maint == 2 ? "EXT" : "NOT AVAILABLE");
    return r;
}

// ---- vkCreateDevice (the game's: vk+2C34BC in vk+2C2F70, from vk+373C6D5) ----
bool SwapchainMaintenanceFeature(const InstanceFns& f, VkPhysicalDevice phys)
{
    if (!f.features2)
        return false;
    VkPhysicalDeviceSwapchainMaintenance1FeaturesKHR m{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_KHR};
    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    f2.pNext = &m;
    f.features2(phys, &f2);
    return m.swapchainMaintenance1 == VK_TRUE;
}

// The device, its LUID and memory types, the mod's device functions (through the REAL vkGetDeviceProcAddr), then Active().
void RecordDevice(VkInstance instance, const InstanceFns& ifn, VkPhysicalDevice phys, VkDevice device, bool importExtensions, bool scaling,
                  const VkDeviceCreateInfo* ci)
{
    DeviceInfo d;
    d.instance = instance;
    d.physical = phys;
    d.device = device;
    if (ifn.properties)
    {
        VkPhysicalDeviceProperties p{};
        ifn.properties(phys, &p);
        strncpy_s(d.name, p.deviceName, _TRUNCATE);
        d.vendorId = p.vendorID;
        d.apiVersion = p.apiVersion;
        d.driverVersion = p.driverVersion;
        d.limits = p.limits; // (2026-12-31, VULKAN HUD CAPTURE: the panel's viewport limits, the constant ring's alignment)
    }
    if (ifn.properties2)
    {
        VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        p2.pNext = &id;
        ifn.properties2(phys, &p2);
        memcpy(d.luid, id.deviceLUID, VK_LUID_SIZE);
        d.luidValid = id.deviceLUIDValid == VK_TRUE;
    }
    if (ifn.memoryProperties)
        ifn.memoryProperties(phys, &d.memory);
#define BPVR_VK_LOAD_FN(name) d.fn.name = g_realGetDeviceProcAddr ? reinterpret_cast<PFN_##name>(g_realGetDeviceProcAddr(device, #name)) : nullptr;
    BPVR_VK_DEVICE_FNS(BPVR_VK_LOAD_FN)
#undef BPVR_VK_LOAD_FN
    char missing[300] = "";
#define BPVR_VK_CHECK_FN(name)                                                                                                       \
    if (!d.fn.name)                                                                                                                  \
        Append(missing, sizeof(missing), #name);
    BPVR_VK_DEVICE_FNS(BPVR_VK_CHECK_FN)
#undef BPVR_VK_CHECK_FN
    d.handOff = !missing[0] && importExtensions && d.luidValid;
    // (2026-12-31, VULKAN HUD CAPTURE; user: "Port it"; vkhudcap.h) The capture's own functions, through the same real
    // vkGetDeviceProcAddr, in their own table: a missing one turns only the capture off (captureFns), never feeds handOff above.
#define BPVR_VK_LOAD_CAPTURE_FN(name) d.cfn.name = g_realGetDeviceProcAddr ? reinterpret_cast<PFN_##name>(g_realGetDeviceProcAddr(device, #name)) : nullptr;
    BPVR_VK_CAPTURE_FNS(BPVR_VK_LOAD_CAPTURE_FN)
#undef BPVR_VK_LOAD_CAPTURE_FN
    char captureMissing[300] = "";
#define BPVR_VK_CHECK_CAPTURE_FN(name)                                                                                               \
    if (!d.cfn.name)                                                                                                                 \
        Append(captureMissing, sizeof(captureMissing), #name);
    BPVR_VK_CAPTURE_FNS(BPVR_VK_CHECK_CAPTURE_FN)
#undef BPVR_VK_CHECK_CAPTURE_FN
    d.captureFns = !captureMissing[0];
    if (captureMissing[0])
        BPVR_ERROR("Vulkan host: the wrist screen's game-HUD capture's device functions missing: %s -- the capture stays off", captureMissing);
    d.presentScaling = scaling;
    char families[200] = "";
    if (ci && ci->pQueueCreateInfos)
        for (uint32_t i = 0; i < ci->queueCreateInfoCount; ++i)
        {
            char item[48];
            snprintf(item, sizeof(item), "family %u x%u", ci->pQueueCreateInfos[i].queueFamilyIndex, ci->pQueueCreateInfos[i].queueCount);
            Append(families, sizeof(families), item);
        }
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_dev = d;
    }
    g_active.store(true, std::memory_order_release);
    uint32_t luidLow = 0, luidHigh = 0; // (LUID = LowPart, HighPart: printed high:low, as DXGI's)
    memcpy(&luidLow, d.luid, 4);
    memcpy(&luidHigh, d.luid + 4, 4);
    BPVR_LOG("Vulkan host: the game's device %p on \"%s\" (vendor 0x%04X, API %u.%u.%u, driver 0x%08X), LUID %08X:%08X %s; queues asked: %s; "
             "hand-off (D3D11 slots imported, keyed mutex) %s%s%s; present scaling %s",
             static_cast<void*>(device), d.name, d.vendorId, VK_API_VERSION_MAJOR(d.apiVersion), VK_API_VERSION_MINOR(d.apiVersion),
             VK_API_VERSION_PATCH(d.apiVersion), d.driverVersion, luidHigh, luidLow, d.luidValid ? "(valid)" : "(NOT VALID)", families,
             d.handOff ? "ready" : "NOT POSSIBLE", missing[0] ? " -- missing functions: " : "", missing,
             scaling ? "ready" : "NOT POSSIBLE (the eye-sized buffer stays off)");
}

VkResult VKAPI_CALL HookedCreateDevice(VkPhysicalDevice phys, const VkDeviceCreateInfo* ci, const VkAllocationCallbacks* alloc, VkDevice* out)
{
    const bool game = InGameImage(_ReturnAddress());
    InstanceFns ifn;
    VkInstance instance = VK_NULL_HANDLE;
    int maint = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        ifn = g_ifn;
        instance = g_instance;
        maint = g_surfaceMaint;
    }
    if (!game || !ci || !out)
        return g_realCreateDevice(phys, ci, alloc, out);
    if (!instance || !ifn.enumerateDeviceExtensions || g_active.load())
    {
        static int lines = 0;
        if (lines++ < 4)
            BPVR_ERROR("Vulkan host: a game vkCreateDevice %s: passed through as asked", g_active.load() ? "after its first device (the hand-off stays on the first)"
                                                                                                         : "without the game's instance recorded (no hand-off)");
        return g_realCreateDevice(phys, ci, alloc, out);
    }
    std::vector<VkExtensionProperties> available;
    uint32_t n = 0;
    if (ifn.enumerateDeviceExtensions(phys, nullptr, &n, nullptr) == VK_SUCCESS && n)
    {
        available.resize(n);
        if (ifn.enumerateDeviceExtensions(phys, nullptr, &n, available.data()) < 0)
            available.clear();
        else
            available.resize(n);
    }
    // The hand-off's import of the D3D11 slot textures (handoff.md 4.1: KMT handle, dedicated allocation, keyed mutex). External memory,
    // dedicated allocation and requirements2 are core in the device's 1.1; their names are added anyway when supported.
    ExtensionList ext(ci->enabledExtensionCount, ci->ppEnabledExtensionNames);
    ext.Want(available, VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME);
    bool win32 = ext.Want(available, VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME);
    bool keyed = win32 && ext.Want(available, VK_KHR_WIN32_KEYED_MUTEX_EXTENSION_NAME);
    ext.Want(available, VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME);
    ext.Want(available, VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME);
    // Present scaling (render_size.md 3.2 step 4): swapchain_maintenance1 in the instance's surface_maintenance1 form, with its feature
    // struct in FRONT of the game's pNext chain (its scalar-block-layout features stay behind, untouched).
    VkDeviceCreateInfo c = *ci;
    VkPhysicalDeviceSwapchainMaintenance1FeaturesKHR feature{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_KHR};
    bool scaling = false;
    const char* maintName = maint == 1 ? VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME : maint == 2 ? VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME : nullptr;
    if (maintName && Supported(available, maintName) && SwapchainMaintenanceFeature(ifn, phys))
    {
        const auto* own = reinterpret_cast<const VkPhysicalDeviceSwapchainMaintenance1FeaturesKHR*>(
            FindInChain(ci->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_KHR));
        if (own)
            scaling = own->swapchainMaintenance1 == VK_TRUE; // (the game's own struct decides; it has none today)
        else
        {
            feature.pNext = const_cast<void*>(ci->pNext);
            feature.swapchainMaintenance1 = VK_TRUE;
            c.pNext = &feature;
            scaling = true;
        }
        if (scaling)
            ext.Want(available, maintName);
    }
    c.enabledExtensionCount = static_cast<uint32_t>(ext.names.size());
    c.ppEnabledExtensionNames = ext.names.data();
    const long long t0 = perf::Now();
    VkResult r = g_realCreateDevice(phys, &c, alloc, out);
    const long long t1 = perf::Now();
    if (r != VK_SUCCESS && (ext.addedCount || c.pNext != ci->pNext))
    {
        BPVR_ERROR("Vulkan host: the game's vkCreateDevice with %s%s added failed (%d): made again as the game asked -- no hand-off unless it "
                   "asked for the extensions itself, no present scaling",
                   ext.added, c.pNext != ci->pNext ? " and the swapchain_maintenance1 feature" : "", static_cast<int>(r));
        r = g_realCreateDevice(phys, ci, alloc, out);
        const ExtensionList own(ci->enabledExtensionCount, ci->ppEnabledExtensionNames);
        win32 = own.Has(VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME);
        keyed = win32 && own.Has(VK_KHR_WIN32_KEYED_MUTEX_EXTENSION_NAME);
        scaling = false;
    }
    BPVR_LOG("Vulkan host: the game's vkCreateDevice (%u extensions asked, %u queue families): %s%s -> %d (%.1f ms)", ci->enabledExtensionCount,
             ci->queueCreateInfoCount, ext.addedCount ? "added " : "nothing added", ext.added, static_cast<int>(r), perf::ToMs(t1 - t0));
    if (r == VK_SUCCESS)
        RecordDevice(instance, ifn, phys, *out, win32 && keyed, scaling, ci);
    return r;
}

// ---- vkGetDeviceQueue (vk+2C34E9 / vk+2C3501 / vk+2C3519: graphics, async compute, transfer) ----
void VKAPI_CALL HookedGetDeviceQueue(VkDevice device, uint32_t family, uint32_t index, VkQueue* queue)
{
    g_realGetDeviceQueue(device, family, index, queue);
    if (!queue || !*queue)
        return;
    int count = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (int i = 0; i < g_queueCount; ++i)
            if (g_queues[i].queue == *queue)
            {
                g_queues[i].family = family;
                return;
            }
        if (g_queueCount >= kMaxQueues)
            return;
        g_queues[g_queueCount++] = QueueRecord{*queue, device, family, index};
        count = g_queueCount;
    }
    if (count <= 8)
        BPVR_LOG("Vulkan host: vkGetDeviceQueue(family %u, index %u) -> queue %p%s", family, index, static_cast<void*>(*queue),
                 g_active.load(std::memory_order_acquire) && device == g_dev.device ? "" : " (not the game's device)");
}

// ---- vkGetPhysicalDeviceSurfaceCapabilitiesKHR: the eye-sized buffer (render_size.md 3.2 step 2) ----
// One present mode's scaling on the surface (caps2 + VkSurfacePresentModeKHR), under g_mutex: STRETCH with MIN gravity on both axes; the
// mode's scaled extent narrows *minScaled / *maxScaled. *got = what the driver answered (for the log). (verify round, 2026-12-30: a function
// of its own, for HookedCreateSwapchain's check of the mode it is actually asked for too -- ScalingUsableLocked's loop unchanged through it)
bool ScalingForModeLocked(VkPhysicalDevice phys, VkSurfaceKHR surface, VkPresentModeKHR mode, VkExtent2D* minScaled, VkExtent2D* maxScaled,
                          VkSurfacePresentScalingCapabilitiesKHR* got)
{
    VkSurfacePresentModeKHR pm{VK_STRUCTURE_TYPE_SURFACE_PRESENT_MODE_KHR};
    pm.presentMode = mode;
    VkPhysicalDeviceSurfaceInfo2KHR info{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR};
    info.pNext = &pm;
    info.surface = surface;
    VkSurfacePresentScalingCapabilitiesKHR sc{VK_STRUCTURE_TYPE_SURFACE_PRESENT_SCALING_CAPABILITIES_KHR};
    VkSurfaceCapabilities2KHR caps2{VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR};
    caps2.pNext = &sc;
    const VkResult r = g_ifn.surfaceCaps2 ? g_ifn.surfaceCaps2(phys, &info, &caps2) : VK_ERROR_EXTENSION_NOT_PRESENT;
    if (got)
        *got = sc;
    if (sc.minScaledImageExtent.width > minScaled->width)
        minScaled->width = sc.minScaledImageExtent.width;
    if (sc.minScaledImageExtent.height > minScaled->height)
        minScaled->height = sc.minScaledImageExtent.height;
    if (sc.maxScaledImageExtent.width < maxScaled->width)
        maxScaled->width = sc.maxScaledImageExtent.width;
    if (sc.maxScaledImageExtent.height < maxScaled->height)
        maxScaled->height = sc.maxScaledImageExtent.height;
    return r == VK_SUCCESS && (sc.supportedPresentScaling & VK_PRESENT_SCALING_STRETCH_BIT_KHR) &&
           (sc.supportedPresentGravityX & VK_PRESENT_GRAVITY_MIN_BIT_KHR) && (sc.supportedPresentGravityY & VK_PRESENT_GRAVITY_MIN_BIT_KHR);
}

// PRESENT SCALING on the game's surface, under g_mutex: for the present mode the game will use (vk+2B4EA0: IMMEDIATE when offered, else
// FIFO_RELAXED, else FIFO -- written once) and for FIFO, STRETCH with MIN gravity on both axes.
bool ScalingUsableLocked(VkPhysicalDevice phys, VkSurfaceKHR surface, VkExtent2D* minScaled, VkExtent2D* maxScaled)
{
    ScalingCheck& s = g_scaling;
    if (s.surface != surface)
    {
        s = ScalingCheck{};
        s.surface = surface;
        VkPresentModeKHR modes[16] = {};
        uint32_t n = 16;
        if (!g_ifn.presentModes || g_ifn.presentModes(phys, surface, &n, modes) < 0)
            n = 0;
        bool immediate = false, relaxed = false;
        char list[96] = "";
        for (uint32_t i = 0; i < n; ++i)
        {
            immediate = immediate || modes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR;
            relaxed = relaxed || modes[i] == VK_PRESENT_MODE_FIFO_RELAXED_KHR;
            char item[16];
            snprintf(item, sizeof(item), "%d", static_cast<int>(modes[i]));
            Append(list, sizeof(list), item);
        }
        s.gameMode = immediate ? VK_PRESENT_MODE_IMMEDIATE_KHR : relaxed ? VK_PRESENT_MODE_FIFO_RELAXED_KHR : VK_PRESENT_MODE_FIFO_KHR;
        s.ok = n > 0 && g_ifn.surfaceCaps2 != nullptr;
        VkPresentScalingFlagsKHR scalingBits = 0;
        VkPresentGravityFlagsKHR gravityX = 0, gravityY = 0;
        const VkPresentModeKHR check[2] = {s.gameMode, VK_PRESENT_MODE_FIFO_KHR};
        for (int k = 0; k < 2 && s.ok; ++k)
        {
            if (k == 1 && check[1] == check[0])
                break;
            VkSurfacePresentScalingCapabilitiesKHR sc{VK_STRUCTURE_TYPE_SURFACE_PRESENT_SCALING_CAPABILITIES_KHR};
            s.ok = ScalingForModeLocked(phys, surface, check[k], &s.minScaled, &s.maxScaled, &sc);
            scalingBits = sc.supportedPresentScaling;
            gravityX = sc.supportedPresentGravityX;
            gravityY = sc.supportedPresentGravityY;
        }
        BPVR_LOG("Vulkan host: present scaling on the game's window surface %p: present modes %s, the game presents %d; STRETCH + MIN gravity %s "
                 "(scaling 0x%X, gravity 0x%X / 0x%X, scaled extent %ux%u..%ux%u)",
                 static_cast<void*>(surface), list[0] ? list : "?", static_cast<int>(s.gameMode), s.ok ? "supported" : "NOT SUPPORTED", scalingBits,
                 gravityX, gravityY, s.minScaled.width, s.minScaled.height, s.maxScaled.width, s.maxScaled.height);
    }
    *minScaled = s.minScaled;
    *maxScaled = s.maxScaled;
    return s.ok;
}

// (verify round, 2026-12-30, vkhost review 6) Present scaling for the swapchain the game actually asks for, under g_mutex: covered by the
// check above when its present mode is the predicted one or FIFO on the checked surface; any other mode (or surface) is asked about
// first -- the scaling behaviour must be supported for THAT mode (VUID-VkSwapchainPresentScalingCreateInfoKHR-scalingBehavior-07770), and
// a refusal would lead into the refused-create path below. Plus the extent inside that mode's scaled extent.
bool ScalingCoversLocked(VkPhysicalDevice phys, VkSurfaceKHR surface, VkPresentModeKHR mode, VkExtent2D extent)
{
    const ScalingCheck& s = g_scaling;
    VkExtent2D minScaled = s.minScaled, maxScaled = s.maxScaled;
    bool ok = false;
    if (s.surface == surface && (mode == s.gameMode || mode == VK_PRESENT_MODE_FIFO_KHR))
        ok = s.ok;
    else
    {
        minScaled = VkExtent2D{1, 1};
        maxScaled = VkExtent2D{0xFFFFFFFFu, 0xFFFFFFFFu};
        ok = ScalingForModeLocked(phys, surface, mode, &minScaled, &maxScaled, nullptr);
        static int lines = 0;
        if (lines++ < 4)
            BPVR_LOG("Vulkan host: the game's swapchain asks present mode %d on surface %p -- not what the scaling check covered (mode %d on %p): "
                     "STRETCH + MIN gravity for it %s (scaled extent %ux%u..%ux%u)",
                     static_cast<int>(mode), static_cast<void*>(surface), static_cast<int>(s.gameMode), static_cast<void*>(s.surface),
                     ok ? "supported" : "NOT SUPPORTED", minScaled.width, minScaled.height, maxScaled.width, maxScaled.height);
    }
    return ok && extent.width >= minScaled.width && extent.height >= minScaled.height && extent.width <= maxScaled.width &&
           extent.height <= maxScaled.height;
}

// The engine sizes its window output, views, UI and swapchain from currentExtent (no GetClientRect sizing in this build: render_size.md
// 1.2). At the three game call sites (and nowhere else) the window's surface reports the eye-sized buffer as its current / min / max
// extent -- hooks::VulkanBufferSize, the DX11 swap chain's latch -- and the swapchain is then made with present scaling (STRETCH, MIN:
// the DX11 look). Only when present scaling is usable: an eye size without it is VK_ERROR_OUT_OF_DATE_KHR on every IMMEDIATE present
// (render_size.md 2.3 'lieonly': nothing shown, 150 recreations in 150 frames). 0 x 0 (minimised) passes through, so the engine's own
// handling of it stays.
VkResult VKAPI_CALL HookedGetSurfaceCaps(VkPhysicalDevice phys, VkSurfaceKHR surface, VkSurfaceCapabilitiesKHR* caps)
{
    const uintptr_t ret = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const VkResult r = g_realGetSurfaceCaps(phys, surface, caps);
    if (r != VK_SUCCESS || !caps || !game::IsVulkanHost())
        return r;
    // (SCOPE RENDER IN THE VULKAN HOST, vkscope.h, 2026-12-30: our hidden window's output is made through the same ctor, so its caps call
    // returns to kCapsReturnOutputCtor too -- the one inside our CreateOutput names the scope surface, never the game's, and that surface
    // is answered as it is from then on)
    if (vkscope::Creating())
    {
        vkscope::NoteSurface(surface);
        return r;
    }
    if (surface && surface == vkscope::Surface())
        return r;
    const uintptr_t rva = ret - game::Base();
    if (rva != kCapsReturnOutputCtor && rva != kCapsReturnWindowCheck && rva != kCapsReturnRecreate)
        return r;
    g_gameSurface.store(surface);
    const VkExtent2D real = caps->currentExtent;
    if (!real.width || !real.height || real.width == 0xFFFFFFFFu)
        return r;
    // (verify round, 2026-12-30, vkhost review 1: withdrawn for the session -- the real caps, like "not usable")
    if (g_eyeSizeRevoked.load())
        return r;
    VkExtent2D minScaled{}, maxScaled{};
    bool usable = false;
    // (verify round, 2026-12-30, vkhost review 2: only with every detour the scheme needs enabled -- g_eyeSizeAllowed, above)
    if (g_eyeSizeAllowed.load() && g_active.load(std::memory_order_acquire) && g_dev.presentScaling)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        usable = ScalingUsableLocked(phys, surface, &minScaled, &maxScaled);
    }
    if (!usable)
    {
        static bool logged = false;
        if (!logged)
        {
            logged = true;
            BPVR_ERROR("Vulkan host: present scaling isn't usable on the game's window surface (%s): the game renders at the window's %ux%u, not "
                       "SteamVR's eye size -- the proxy-image fallback (render_size.md 3.3) isn't built yet",
                       !g_eyeSizeAllowed.load() ? "the detours it needs aren't all enabled -- the install report's NOT: list"
                       : !g_active.load()       ? "the game's device not recorded"
                       : g_dev.presentScaling   ? "the device has swapchain_maintenance1, the surface refuses STRETCH"
                                                : "the device without swapchain_maintenance1",
                       real.width, real.height);
        }
        // (verify round, integration D3: after an accepted answer -- a new surface refusing it -- the window-size filter would keep
        // answering the eye size against the real caps here: the engine's per-frame check differs every frame. Withdrawn instead.)
        if (g_sizeLatched.load())
            RevokeEyeSize("present scaling isn't usable on the game's window surface any more (a new surface)");
        return r;
    }
    uint32_t w = 0, h = 0;
    if (!hooks::VulkanBufferSize(real.width, real.height, &w, &h) || !w || !h)
        return r; // (nothing stored: refused by hooks.cpp, which says why -- exclusive fullscreen at launch, no window-size filter, withdrawn
                  // -- or a client area under 2 pixels, which is transient: no reason to withdraw for the session)
    // (verify round, 2026-12-30; vkhost review 2, integration D2) hooks.cpp's engine window-size filter must answer the same size, or the
    // engine's per-frame check vk+2DD970 differs every frame (flush, caps re-read, the swapchain recreated at every acquire). Read again
    // after VulkanBufferSize's answer (it refuses without the filter itself, after one retry; its first call waits for SteamVR's size), so
    // the filter's install -- on the game's thread at its first vkCreateInstance, InstallEngineWindowFilterEarly -- is final by then. Off:
    // no lie, the answer withdrawn for the session (VulkanBufferSizeWithdrawn undoes its stores).
    if (!hooks::EngineWindowFilterOn())
    {
        RevokeEyeSize("the engine's window-size filter isn't in force (GetClientRect through the game's import slot vk+4544E60 not hooked): "
                      "the engine would recreate its swapchain every frame");
        return r;
    }
    if ((w != real.width || h != real.height) &&
        (w < minScaled.width || h < minScaled.height || w > maxScaled.width || h > maxScaled.height))
    {
        // (verify round, vkhost review 3 / integration D3: VulkanBufferSize has stored the buffer's scales already -- withdrawn, so
        // gBufScaleX / Y don't claim an eye-sized buffer while the engine renders at the window's size)
        char why[200];
        snprintf(why, sizeof(why), "the eye-sized buffer %ux%u is outside the surface's scaled extent %ux%u..%ux%u (the window %ux%u)", w, h,
                 minScaled.width, minScaled.height, maxScaled.width, maxScaled.height, real.width, real.height);
        RevokeEyeSize(why);
        return r;
    }
    g_sizeLatched.store(true);
    // (verify round: withdrawn on another thread meanwhile -- the present's circuit breaker, a refused swapchain. SizeLatched is stored
    // BEFORE this read, the revocation's flag before its own store of SizeLatched: whichever comes last, SizeLatched ends false, and the
    // buffer's scales are withdrawn again here in case VulkanBufferSize stored them after the revocation did. The real caps, then.)
    if (g_eyeSizeRevoked.load())
    {
        g_sizeLatched.store(false);
        hooks::VulkanBufferSizeWithdrawn();
        return r;
    }
    caps->currentExtent = caps->minImageExtent = caps->maxImageExtent = VkExtent2D{w, h};
    static uint32_t lastReal[2] = {}, lastSize[2] = {};
    static int lines = 0;
    if ((real.width != lastReal[0] || real.height != lastReal[1] || w != lastSize[0] || h != lastSize[1]) && lines++ < 20)
    {
        lastReal[0] = real.width;
        lastReal[1] = real.height;
        lastSize[0] = w;
        lastSize[1] = h;
        BPVR_LOG("Vulkan host: the game's window surface %p (caps call returning to vk+%IX): real %ux%u -> reported %ux%u (the eye-sized "
                 "buffer; the swapchain is stretched into the window)",
                 static_cast<void*>(surface), rva, real.width, real.height, w, h);
    }
    return r;
}

// ---- vkCreateSwapchainKHR (the game's: vk+2BE686 in vk+2BE630, from vk+2BE400) ----
// For the game's window surface: present scaling in FRONT of the game's pNext chain (its full-screen-exclusive structs stay behind) when
// the extent isn't the surface's real currentExtent; usage + TRANSFER_SRC (the copy out; the game asks 0x11 already, vk+2BE4BB) and +
// TRANSFER_DST (the AER window copy-back), when the surface allows them (0x9F here). Then the swapchain, its images (through the
// mod's own unhooked vkGetSwapchainImagesKHR), format and extent are recorded. Refused: made again exactly as the game asked.
// (verify round, 2026-12-30) Nothing of this without both the create and the destroy detour (g_recordSwapchains: an unseen destroy would
// leave a stale record). The scaling only for a present mode the check covered (else that mode asked about first: ScalingCoversLocked) and
// never once the eye-sized answer is withdrawn; an eye-sized request it can't cover withdraws the answer. A refused create is tried again
// with the scaling but without the mod's usage bits, then as the game asked -- and when only that last one works after a scaled try, the
// eye-sized answer is withdrawn (RevokeEyeSize): the game's swapchain at the lied extent without scaling is VK_ERROR_OUT_OF_DATE_KHR on
// every IMMEDIATE present, and with the lie kept every recreate would ask for it again (render_size.md 2.3 'lieonly').
void FreeHookObjects(GameSwapchain& sc); // (below)

// SCOPE RENDER IN THE VULKAN HOST (vkscope.h, 2026-12-30): the engine's swapchain for our hidden window. TRANSFER_SRC (the copy out) when
// the surface allows it; IMMEDIATE (else MAILBOX) instead of a FIFO queue -- the window is never composed, and a FIFO present queue on it
// could stall the engine's next acquire, which runs on the game's present thread. Recorded as g_scopeSc (never in g_swapchains). Refused:
// made again exactly as the engine asked.
VkResult CreateScopeSwapchain(VkDevice device, const VkSwapchainCreateInfoKHR* ci, const VkAllocationCallbacks* alloc, VkSwapchainKHR* out)
{
    VkSwapchainCreateInfoKHR c = *ci;
    VkSurfaceCapabilitiesKHR real{};
    if (g_realGetSurfaceCaps && g_realGetSurfaceCaps(g_dev.physical, ci->surface, &real) == VK_SUCCESS)
        c.imageUsage |= real.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (g_ifn.presentModes && ci->presentMode != VK_PRESENT_MODE_IMMEDIATE_KHR)
    {
        VkPresentModeKHR modes[16] = {};
        uint32_t n = 16;
        if (g_ifn.presentModes(g_dev.physical, ci->surface, &n, modes) >= 0)
        {
            bool immediate = false, mailbox = false;
            for (uint32_t i = 0; i < n && i < 16; ++i)
            {
                immediate = immediate || modes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR;
                mailbox = mailbox || modes[i] == VK_PRESENT_MODE_MAILBOX_KHR;
            }
            if (immediate)
                c.presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
            else if (mailbox)
                c.presentMode = VK_PRESENT_MODE_MAILBOX_KHR;
        }
    }
    VkResult r = g_realCreateSwapchain(device, &c, alloc, out);
    if (r != VK_SUCCESS && (c.imageUsage != ci->imageUsage || c.presentMode != ci->presentMode))
    {
        BPVR_ERROR("scope render (Vulkan): our window's swapchain with usage 0x%X / present mode %d failed (%d): made again as the engine asked",
                   c.imageUsage, static_cast<int>(c.presentMode), static_cast<int>(r));
        c = *ci;
        r = g_realCreateSwapchain(device, ci, alloc, out);
    }
    GameSwapchain* sc = nullptr;
    GameSwapchain* old = nullptr;
    if (r == VK_SUCCESS)
    {
        sc = new GameSwapchain;
        sc->handle = *out;
        sc->surface = ci->surface;
        sc->format = ci->imageFormat;
        sc->colorSpace = ci->imageColorSpace;
        sc->extent = ci->imageExtent;
        sc->window = ci->imageExtent;
        sc->usageAsked = ci->imageUsage;
        sc->usage = c.imageUsage;
        sc->presentMode = c.presentMode;
        uint32_t n = 0;
        if (g_dev.fn.vkGetSwapchainImagesKHR(device, *out, &n, nullptr) == VK_SUCCESS && n)
        {
            sc->images.resize(n);
            if (g_dev.fn.vkGetSwapchainImagesKHR(device, *out, &n, sc->images.data()) < 0)
                sc->images.clear();
            else
                sc->images.resize(n);
        }
        std::lock_guard<std::mutex> lock(g_mutex);
        old = g_scopeSc;
        g_scopeSc = sc;
    }
    if (old)
    {
        // (its destroy wasn't seen -- recreation destroys first: never expected)
        FreeHookObjects(*old);
        delete old;
    }
    BPVR_LOG("scope render (Vulkan): our window's swapchain %p: %ux%u VkFormat %d, %zu images, usage 0x%X -> 0x%X, present mode %d -> %d -> %d",
             sc ? static_cast<void*>(sc->handle) : nullptr, ci->imageExtent.width, ci->imageExtent.height, static_cast<int>(ci->imageFormat),
             sc ? sc->images.size() : static_cast<size_t>(0), ci->imageUsage, c.imageUsage, static_cast<int>(ci->presentMode),
             static_cast<int>(c.presentMode), static_cast<int>(r));
    return r;
}

VkResult VKAPI_CALL HookedCreateSwapchain(VkDevice device, const VkSwapchainCreateInfoKHR* ci, const VkAllocationCallbacks* alloc,
                                          VkSwapchainKHR* out)
{
    const bool gameCaller = InGameImage(_ReturnAddress());
    if (!ci || !out || !g_recordSwapchains.load() || !g_active.load(std::memory_order_acquire) || device != g_dev.device)
        return g_realCreateSwapchain(device, ci, alloc, out);
    if (ci->surface && ci->surface == vkscope::Surface())
        return CreateScopeSwapchain(device, ci, alloc, out); // (SCOPE RENDER IN THE VULKAN HOST: our hidden window's)
    // the game's window surface: the one its caps calls named (analysed build); else (another build) whatever surface the game itself
    // makes a swapchain for
    const VkSurfaceKHR gameSurface = g_gameSurface.load();
    if (gameSurface ? ci->surface != gameSurface : !gameCaller)
        return g_realCreateSwapchain(device, ci, alloc, out);
    VkSurfaceCapabilitiesKHR real{};
    const bool haveReal = g_realGetSurfaceCaps && g_realGetSurfaceCaps(g_dev.physical, ci->surface, &real) == VK_SUCCESS;
    VkSwapchainCreateInfoKHR c = *ci;
    if (haveReal)
        c.imageUsage |= real.supportedUsageFlags & (VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    const bool mismatch = haveReal && real.currentExtent.width && real.currentExtent.width != 0xFFFFFFFFu &&
                          (ci->imageExtent.width != real.currentExtent.width || ci->imageExtent.height != real.currentExtent.height);
    // (verify round, 2026-12-30, integration D4) Exclusive fullscreen keeps the window's size, as in DX11: hooks.cpp refuses the eye size for
    // GRB.ini WindowMode 2 at launch, and a switch to it in the game's menu during the session shows here -- the game's
    // VkSurfaceFullScreenExclusiveInfoEXT is APPLICATION_CONTROLLED then (DISALLOWED otherwise; render_size.md 1.3, vk+2BE400) -- on an
    // eye-sized request. Our scaling in front of it is untested (render_size.md: the mod needs borderless or windowed): the answer is
    // withdrawn and the swapchain made without scaling -- one OUT_OF_DATE, then the window's size.
    const auto* fse = reinterpret_cast<const VkSurfaceFullScreenExclusiveInfoEXT*>(
        FindInChain(ci->pNext, VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_INFO_EXT));
    if (mismatch && g_sizeLatched.load() && !g_eyeSizeRevoked.load() && fse && fse->fullScreenExclusive != VK_FULL_SCREEN_EXCLUSIVE_DISALLOWED_EXT)
    {
        char why[160];
        snprintf(why, sizeof(why), "the game's swapchain asks exclusive fullscreen (VkFullScreenExclusiveEXT %d) -- use borderless or windowed",
                 static_cast<int>(fse->fullScreenExclusive));
        RevokeEyeSize(why);
    }
    VkSwapchainPresentScalingCreateInfoKHR scaling{VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_SCALING_CREATE_INFO_KHR};
    bool scaled = false;
    if (mismatch && g_dev.presentScaling && !g_eyeSizeRevoked.load() &&
        !FindInChain(ci->pNext, VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_SCALING_CREATE_INFO_KHR))
    {
        bool covered = false;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            covered = ScalingCoversLocked(g_dev.physical, ci->surface, ci->presentMode, ci->imageExtent);
        }
        if (covered)
        {
            scaling.pNext = ci->pNext;
            scaling.scalingBehavior = VK_PRESENT_SCALING_STRETCH_BIT_KHR;
            scaling.presentGravityX = VK_PRESENT_GRAVITY_MIN_BIT_KHR;
            scaling.presentGravityY = VK_PRESENT_GRAVITY_MIN_BIT_KHR;
            c.pNext = &scaling;
            scaled = true;
        }
        else if (g_sizeLatched.load())
        {
            char why[200];
            snprintf(why, sizeof(why), "the game's swapchain asks %ux%u in present mode %d, which present scaling doesn't cover on this surface",
                     ci->imageExtent.width, ci->imageExtent.height, static_cast<int>(ci->presentMode));
            RevokeEyeSize(why);
        }
    }
    VkResult r = g_realCreateSwapchain(device, &c, alloc, out);
    static int retryLines = 0; // (verify round: capped, both retries)
    if (r != VK_SUCCESS && scaled && c.imageUsage != ci->imageUsage)
    {
        // (verify round: the scaling kept, only the mod's usage bits dropped -- the hand-off needs no more than the game's TRANSFER_SRC)
        if (retryLines++ < 20)
            BPVR_ERROR("Vulkan host: the game's swapchain with present scaling and our usage bits failed (%d): made again with the scaling and "
                       "the game's usage 0x%X",
                       static_cast<int>(r), ci->imageUsage);
        c.imageUsage = ci->imageUsage;
        r = g_realCreateSwapchain(device, &c, alloc, out);
    }
    if (r != VK_SUCCESS && (scaled || c.imageUsage != ci->imageUsage))
    {
        const bool wasScaled = scaled;
        if (retryLines++ < 20)
            BPVR_ERROR("Vulkan host: the game's swapchain with %s failed (%d): made again as the game asked",
                       scaled ? "present scaling" : "our usage bits", static_cast<int>(r));
        c = *ci;
        scaled = false;
        r = g_realCreateSwapchain(device, ci, alloc, out);
        if (wasScaled && r == VK_SUCCESS)
            RevokeEyeSize("the game's swapchain with present scaling was refused (made as the game asked, at the eye-sized extent without "
                          "scaling: VK_ERROR_OUT_OF_DATE_KHR on every present)");
        else if (wasScaled && r != VK_ERROR_SURFACE_LOST_KHR && r != VK_ERROR_DEVICE_LOST && r != VK_ERROR_NATIVE_WINDOW_IN_USE_KHR)
        {
            // (re-review 2026-12-30, fix_review.md nit + retest2 R-a: every try at the eye-sized extent failed -- the scaled ones (their
            // results in the error lines above) and the one as the game asked (its result here). The game would ask for that extent again
            // at every recreate and never get a swapchain: withdrawn, it asks for the window's size. Not for a lost surface / device or a
            // window in use, which no other size fixes.)
            char why[200];
            snprintf(why, sizeof(why), "%s (the last try, made as the game asked without present scaling: %d)",
                     r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY
                         ? "the swapchain at the eye-sized extent doesn't fit in memory"
                         : "every try at the eye-sized extent failed",
                     static_cast<int>(r));
            RevokeEyeSize(why);
        }
    }
    GameSwapchain* sc = nullptr;
    GameSwapchain* stale = nullptr;
    if (r == VK_SUCCESS)
    {
        sc = new GameSwapchain;
        sc->handle = *out;
        sc->surface = ci->surface;
        sc->format = ci->imageFormat;
        sc->colorSpace = ci->imageColorSpace;
        sc->extent = ci->imageExtent;
        sc->window = haveReal ? real.currentExtent : ci->imageExtent;
        sc->usageAsked = ci->imageUsage;
        sc->usage = c.imageUsage;
        sc->presentMode = ci->presentMode;
        sc->scaled = scaled;
        uint32_t n = 0;
        if (g_dev.fn.vkGetSwapchainImagesKHR && g_dev.fn.vkGetSwapchainImagesKHR(device, *out, &n, nullptr) == VK_SUCCESS && n)
        {
            sc->images.resize(n);
            if (g_dev.fn.vkGetSwapchainImagesKHR(device, *out, &n, sc->images.data()) < 0)
                sc->images.clear();
            else
                sc->images.resize(n);
        }
        std::lock_guard<std::mutex> lock(g_mutex);
        // (verify round, vkhost review 2: a live handle is never handed out twice, so a record with this handle is a swapchain whose
        // destroy wasn't seen -- FindSwapchainLocked returns the first match, and the hand-off would copy from the destroyed one's images.
        // Out before the new record goes in; its objects are freed below, outside the lock.)
        for (size_t i = 0; i < g_swapchains.size(); ++i)
            if (g_swapchains[i]->handle == sc->handle)
            {
                stale = g_swapchains[i];
                g_swapchains.erase(g_swapchains.begin() + static_cast<std::ptrdiff_t>(i));
                break;
            }
        g_swapchains.push_back(sc);
    }
    if (stale)
    {
        static int staleLines = 0;
        if (staleLines++ < 10)
            BPVR_ERROR("Vulkan host: a record of swapchain %p was still kept (its destroy wasn't seen): dropped, its hook objects freed",
                       static_cast<void*>(stale->handle));
        FreeHookObjects(*stale);
        delete stale;
    }
    static int lines = 0;
    if (lines++ < 30)
        BPVR_LOG("Vulkan host: the game's swapchain %p: %ux%u (window %ux%u) VkFormat %d colour space %d, %u images, usage 0x%X -> 0x%X, present "
                 "mode %d%s -> %d",
                 sc ? static_cast<void*>(sc->handle) : nullptr, ci->imageExtent.width, ci->imageExtent.height, haveReal ? real.currentExtent.width : 0u,
                 haveReal ? real.currentExtent.height : 0u, static_cast<int>(ci->imageFormat), static_cast<int>(ci->imageColorSpace),
                 sc ? static_cast<uint32_t>(sc->images.size()) : 0u, ci->imageUsage, c.imageUsage, static_cast<int>(ci->presentMode),
                 scaled                    ? ", present scaling STRETCH (MIN gravity)"
                 : !mismatch               ? ""
                 : !g_dev.presentScaling   ? ", NOT scaled (no swapchain_maintenance1)"
                 : g_eyeSizeRevoked.load() ? ", NOT scaled (the eye-sized buffer is withdrawn)"
                                           : ", NOT scaled",
                 static_cast<int>(r));
    if (sc && sc->images.empty())
        BPVR_ERROR("Vulkan host: the game's swapchain %p images could not be read -- no hand-off for it", static_cast<void*>(sc->handle));
    if (sc && !(sc->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
        BPVR_ERROR("Vulkan host: the game's swapchain has no TRANSFER_SRC: nothing can be copied out of it -- no hand-off");
    if (sc && sc->colorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
        BPVR_LOG("Vulkan host: the game's swapchain is HDR (colour space %d): SteamVR shows its PQ / scRGB values with wrong tones -- turn the "
                 "game's HDR off (handoff.md 4.9)",
                 static_cast<int>(sc->colorSpace));
    return r;
}

// ---- vkGetSwapchainImagesKHR (vk+2BE6B8 / vk+2BE6D4): passed through; the game's images checked against the hook's record ----
VkResult VKAPI_CALL HookedGetSwapchainImages(VkDevice device, VkSwapchainKHR swapchain, uint32_t* count, VkImage* images)
{
    const VkResult r = g_realGetSwapchainImages(device, swapchain, count, images);
    if ((r == VK_SUCCESS || r == VK_INCOMPLETE) && images && count)
    {
        bool differ = false;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (const GameSwapchain* sc = FindSwapchainLocked(swapchain))
                for (uint32_t i = 0; i < *count; ++i)
                    differ = differ || i >= sc->images.size() || sc->images[i] != images[i];
        }
        static bool logged = false;
        if (differ && !logged)
        {
            logged = true;
            BPVR_ERROR("Vulkan host: the game's swapchain %p images differ from the hook's record -- the hand-off may copy the wrong image",
                       static_cast<void*>(swapchain));
        }
    }
    return r;
}

// ---- vkAcquireNextImageKHR (vk+2D6915 / vk+2DE8F2 / vk+2DE950): VK_SUBOPTIMAL_KHR -> VK_SUCCESS for the scaled swapchain ----
// (2026-12-30, integration) SUBOPTIMAL from an acquire still hands out an image (the spec: "an image is acquired"); the engine treats any
// non-zero result as a reason to recreate (as at present, vk+2CCA2B), and a scaled swapchain is by design never the surface's optimal
// size -- so, as at present, it is VK_SUCCESS for that swapchain only. NVIDIA 621.01 returned SUCCESS from acquire in the render-size
// probe; this is for drivers that report the scaling at acquire too. OUT_OF_DATE and errors pass.
VkResult VKAPI_CALL HookedAcquireNextImage(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout, VkSemaphore semaphore, VkFence fence,
                                           uint32_t* index)
{
    VkResult r = g_realAcquireNextImage(device, swapchain, timeout, semaphore, fence, index);
    {
        // (SCOPE RENDER IN THE VULKAN HOST: the engine's acquires on our hidden window's swapchain, counted -- vkscope.h NoteAcquire)
        bool scope = false, game = false;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            scope = g_scopeSc && g_scopeSc->handle == swapchain;
            game = !scope && FindSwapchainLocked(swapchain) != nullptr;
        }
        if (scope)
            vkscope::NoteAcquire(index ? *index : 0xFFFFFFFFu, static_cast<int>(r));
        else if (game)
            vkscope::LogGameAcquire(static_cast<int>(r));
    }
    if (r != VK_SUBOPTIMAL_KHR)
        return r;
    bool scaled = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (const GameSwapchain* sc = FindSwapchainLocked(swapchain))
            scaled = sc->scaled;
    }
    if (!scaled)
        return r;
    static std::atomic<int> lines{0};
    if (lines.fetch_add(1) < 3)
        BPVR_LOG("Vulkan host: vkAcquireNextImageKHR returned VK_SUBOPTIMAL_KHR for the scaled swapchain %p -- VK_SUCCESS to the game (the scaling "
                 "is wanted; the engine would recreate the swapchain on it every frame)",
                 static_cast<void*>(swapchain));
    return VK_SUCCESS;
}

// ---- the hook's per-image objects ----
// Every hook fence of the swapchain (each signalled, or pending on a submit), bounded; false = not all finished.
bool WaitHookFences(const GameSwapchain& sc)
{
    std::vector<VkFence> live;
    for (VkFence f : sc.fences)
        if (f)
            live.push_back(f);
    if (live.empty())
        return true;
    return g_dev.fn.vkWaitForFences(g_dev.device, static_cast<uint32_t>(live.size()), live.data(), VK_TRUE, kIdleWaitNs) == VK_SUCCESS;
}

// (verify round, 2026-12-30: the wait and the destroy apart, so the destroy detour puts the real vkDestroySwapchainKHR between them)
// The hook's objects destroyed: their submits finished (WaitHookFences), or none was made.
void DestroyHookObjects(GameSwapchain& sc)
{
    const DeviceFns& f = g_dev.fn;
    for (VkFence fence : sc.fences)
        if (fence)
            f.vkDestroyFence(g_dev.device, fence, nullptr);
    for (HookImage& im : sc.per)
        if (im.copied)
            f.vkDestroySemaphore(g_dev.device, im.copied, nullptr);
    if (sc.pool)
        f.vkDestroyCommandPool(g_dev.device, sc.pool, nullptr); // (frees its command buffers)
    sc.per.clear();
    sc.fences.clear();
    sc.pool = VK_NULL_HANDLE;
}

// The GPU didn't finish the hook's copies in 2 s: its objects are left alive rather than destroyed while in use.
void LeakHookObjects(GameSwapchain& sc)
{
    BPVR_ERROR("Vulkan host: the hook's submits for swapchain %p didn't finish within 2 s -- their objects are leaked, not destroyed",
               static_cast<void*>(sc.handle));
    sc.per.clear();
    sc.fences.clear();
    sc.pool = VK_NULL_HANDLE;
}

void FreeHookObjects(GameSwapchain& sc)
{
    if (sc.per.empty() && !sc.pool)
        return;
    if (WaitHookFences(sc))
        DestroyHookObjects(sc);
    else
        LeakHookObjects(sc);
}

// Made at the swapchain's first present, on the presenting queue's family: one command buffer, semaphore and fence (signalled) per image.
bool EnsureHookObjects(GameSwapchain& sc, uint32_t family)
{
    if (sc.objectsFailed || sc.images.empty())
        return false;
    if (!sc.per.empty())
        return sc.poolFamily == family;
    const DeviceFns& f = g_dev.fn;
    const VkDevice dev = g_dev.device;
    const uint32_t n = static_cast<uint32_t>(sc.images.size());
    sc.per.assign(n, HookImage{});
    sc.fences.assign(n, VK_NULL_HANDLE);
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = family;
    VkResult r = f.vkCreateCommandPool(dev, &pci, nullptr, &sc.pool);
    std::vector<VkCommandBuffer> cbs(n, VK_NULL_HANDLE);
    if (r == VK_SUCCESS)
    {
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = sc.pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = n;
        r = f.vkAllocateCommandBuffers(dev, &ai, cbs.data());
    }
    for (uint32_t i = 0; i < n && r == VK_SUCCESS; ++i)
    {
        sc.per[i].cb = cbs[i];
        VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        r = f.vkCreateSemaphore(dev, &si, nullptr, &sc.per[i].copied);
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        if (r == VK_SUCCESS)
            r = f.vkCreateFence(dev, &fi, nullptr, &sc.fences[i]);
    }
    if (r != VK_SUCCESS)
    {
        BPVR_ERROR("Vulkan host: the hook's objects for swapchain %p could not be made (%d): no hand-off for it", static_cast<void*>(sc.handle),
                   static_cast<int>(r));
        FreeHookObjects(sc); // (nothing was submitted: every fence is signalled or null)
        sc.objectsFailed = true;
        return false;
    }
    sc.poolFamily = family;
    static int lines = 0;
    if (lines++ < 10)
        BPVR_LOG("Vulkan host: the hand-off's objects for swapchain %p: %u command buffers, semaphores and fences on queue family %u",
                 static_cast<void*>(sc.handle), n, family);
    return true;
}

// ---- vkDestroySwapchainKHR (vk+2D6864 in the resize slot vk+2D67D0, after a wait idle; vk+2B6B5B) ----
// The hook's copies may still read the swapchain's images: its record is dropped, its hook fences waited (bounded), then the real destroy,
// and only then the hook's semaphores / fences / pool (verify round, 2026-12-30, vkhost review 5 / e2e R4: the copied[] semaphores are
// what the swapchain's presents waited on, and the hook fences cover the hook's own submits, not those waits -- the destructor path
// vk+2B6B30 -> vk+2B6B5B has no wait idle of its own; so the usual order, semaphores after the swapchain). The slots, their imports and the
// AER eye image aren't tied to the swapchain (handoff.md 4.7).
void VKAPI_CALL HookedDestroySwapchain(VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks* alloc)
{
    // (SCOPE RENDER IN THE VULKAN HOST, vkscope.h: our hidden window's swapchain -- the same order: its hook fences, the real destroy, its
    // objects)
    GameSwapchain* scope = nullptr;
    if (swapchain)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_scopeSc && g_scopeSc->handle == swapchain)
        {
            scope = g_scopeSc;
            g_scopeSc = nullptr;
        }
    }
    if (scope)
    {
        const bool objects = !scope->per.empty() || scope->pool;
        const bool idle = !objects || WaitHookFences(*scope);
        g_realDestroySwapchain(device, swapchain, alloc);
        if (objects && idle)
            DestroyHookObjects(*scope);
        else if (objects)
            LeakHookObjects(*scope);
        BPVR_LOG("scope render (Vulkan): the engine destroys our window's swapchain %p (%lld presents, %lld copied)", static_cast<void*>(swapchain),
                 scope->presents, scope->handedOver);
        delete scope;
        return;
    }
    GameSwapchain* sc = nullptr;
    if (swapchain)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (size_t i = 0; i < g_swapchains.size(); ++i)
            if (g_swapchains[i]->handle == swapchain)
            {
                sc = g_swapchains[i];
                g_swapchains.erase(g_swapchains.begin() + static_cast<std::ptrdiff_t>(i));
                break;
            }
    }
    const bool objects = sc && (!sc->per.empty() || sc->pool);
    const bool idle = !objects || WaitHookFences(*sc);
    g_realDestroySwapchain(device, swapchain, alloc);
    if (sc)
    {
        if (objects && idle)
            DestroyHookObjects(*sc);
        else if (objects)
            LeakHookObjects(*sc);
        static int lines = 0;
        if (lines++ < 30)
            BPVR_LOG("Vulkan host: the game destroys its swapchain %p (%lld presents, %lld handed to SteamVR): the hook's objects for it %s",
                     static_cast<void*>(swapchain), sc->presents, sc->handedOver, !objects ? "never made" : idle ? "freed after it" : "leaked");
        delete sc;
    }
}

// ---- vkQueuePresentKHR (the game's: vk+2CCA03 in vk+2CC730, on the graphics queue [vk+620B5E0], inside its spinlock vk+620B5E8) ----
void ImageBarrier(VkCommandBuffer cb, VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags srcAccess, VkAccessFlags dstAccess,
                  VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage)
{
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = srcAccess;
    b.dstAccessMask = dstAccess;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    g_dev.fn.vkCmdPipelineBarrier(cb, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

// A fence reset for a submit that was refused: signalled again by an empty submit, so the next wait on it returns. (Not even that:
// a new fence, made signalled -- the old one is unsignalled and not pending, so it can go.)
void ResignalFence(VkQueue queue, GameSwapchain& sc, uint32_t idx)
{
    const DeviceFns& f = g_dev.fn;
    VkSubmitInfo empty{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    if (f.vkQueueSubmit(queue, 1, &empty, sc.fences[idx]) == VK_SUCCESS)
        return;
    f.vkDestroyFence(g_dev.device, sc.fences[idx], nullptr);
    sc.fences[idx] = VK_NULL_HANDLE;
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    if (f.vkCreateFence(g_dev.device, &fi, nullptr, &sc.fences[idx]) != VK_SUCCESS)
    {
        sc.fences[idx] = VK_NULL_HANDLE;
        sc.objectsFailed = true; // (no fence: no more hand-off for this swapchain)
        BPVR_ERROR("Vulkan host: a hook fence could not be made again: no more hand-off for swapchain %p", static_cast<void*>(sc.handle));
    }
}

// ---- SCOPE RENDER IN THE TOP BAND (stereo.cpp, 2026-12-30): our scope view renders the top-left band x band square of the game's own
// frame (rows no eye shows). The hand-off's command buffer copies it into a stash image of ours first thing (the frame is TRANSFER_SRC,
// nothing has written it yet -- the AER copy-back comes later), and after the hand-off's submit a second submit copies the stash into the
// shared scope texture under its keyed mutex 0 -> 1 (timeout 0) -- refused on its own when the worker still holds the last image, never
// holding up the eyes' hand-off. Present thread only.
struct BandObjects
{
    VkImage stash = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t n = 0;
    bool stashFailed = false;
    VkCommandPool pool = VK_NULL_HANDLE;
    uint32_t family = 0;
    VkCommandBuffer cb[2] = {};
    VkFence fence[2] = {};
    int next = 0;
    bool objectsFailed = false;
} g_band;

void FreeBandStash()
{
    const DeviceFns& f = g_dev.fn;
    if (g_band.stash)
        f.vkDestroyImage(g_dev.device, g_band.stash, nullptr);
    if (g_band.memory)
        f.vkFreeMemory(g_dev.device, g_band.memory, nullptr);
    g_band.stash = VK_NULL_HANDLE;
    g_band.memory = VK_NULL_HANDLE;
}

bool WaitBandFences()
{
    if (!g_band.fence[0] || !g_band.fence[1])
        return true;
    return g_dev.fn.vkWaitForFences(g_dev.device, 2, g_band.fence, VK_TRUE, 2000000000ull) == VK_SUCCESS;
}

// The stash, n x n in the swapchain's format (remade when either changes -- after every hook submit that may use it has finished).
bool EnsureBandStash(VkFormat format, uint32_t n)
{
    if (g_band.format == format && g_band.n == n && (g_band.stash || g_band.stashFailed))
        return g_band.stash != VK_NULL_HANDLE;
    if (g_band.stash)
    {
        // (bounded waits: every hook fence -- the hand-off's command buffers reference the stash -- and our own two)
        if (!WaitAllHookFences() || !WaitBandFences())
            return false;
        FreeBandStash();
    }
    const DeviceFns& f = g_dev.fn;
    g_band.format = format;
    g_band.n = n;
    g_band.stashFailed = false;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = format;
    ci.extent = {n, n, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkResult r = f.vkCreateImage(g_dev.device, &ci, nullptr, &g_band.stash);
    if (r == VK_SUCCESS)
    {
        VkMemoryRequirements req{};
        f.vkGetImageMemoryRequirements(g_dev.device, g_band.stash, &req);
        uint32_t type = 0xFFFFFFFFu;
        for (uint32_t i = 0; i < g_dev.memory.memoryTypeCount && type == 0xFFFFFFFFu; ++i)
            if ((req.memoryTypeBits & (1u << i)) && (g_dev.memory.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
                type = i;
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = type;
        r = type == 0xFFFFFFFFu ? VK_ERROR_OUT_OF_DEVICE_MEMORY : f.vkAllocateMemory(g_dev.device, &ai, nullptr, &g_band.memory);
        if (r == VK_SUCCESS)
            r = f.vkBindImageMemory(g_dev.device, g_band.stash, g_band.memory, 0);
        else
            g_band.memory = VK_NULL_HANDLE;
    }
    else
        g_band.stash = VK_NULL_HANDLE;
    BPVR_LOG("scope render (Vulkan, top band): the stash image %s %ux%u (VkFormat %d): %d", r == VK_SUCCESS ? "made" : "FAILED", n, n,
             static_cast<int>(format), static_cast<int>(r));
    if (r != VK_SUCCESS)
    {
        FreeBandStash();
        g_band.stashFailed = true;
        return false;
    }
    return true;
}

bool EnsureBandObjects(uint32_t family)
{
    if (g_band.objectsFailed)
        return false;
    if (g_band.pool)
        return g_band.family == family;
    const DeviceFns& f = g_dev.fn;
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = family;
    VkResult r = f.vkCreateCommandPool(g_dev.device, &pci, nullptr, &g_band.pool);
    if (r == VK_SUCCESS)
    {
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = g_band.pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 2;
        r = f.vkAllocateCommandBuffers(g_dev.device, &ai, g_band.cb);
    }
    for (int i = 0; i < 2 && r == VK_SUCCESS; ++i)
    {
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        r = f.vkCreateFence(g_dev.device, &fi, nullptr, &g_band.fence[i]);
    }
    if (r != VK_SUCCESS)
    {
        BPVR_ERROR("scope render (Vulkan, top band): the copy's objects could not be made (%d): no scope image", static_cast<int>(r));
        g_band.objectsFailed = true;
        return false;
    }
    g_band.family = family;
    return true;
}

// In the hand-off's command buffer, the frame already TRANSFER_SRC: the square into the stash (left TRANSFER_SRC).
void RecordBandToStash(VkCommandBuffer cb, VkImage frame, uint32_t n, int32_t x, int32_t y)
{
    const DeviceFns& f = g_dev.fn;
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = 0; // (the last frame's read of it, in the copy submit: an execution dependency is enough)
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = g_band.stash;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    f.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    VkImageCopy c{};
    c.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    c.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    c.srcOffset = {x, y, 0};
    c.extent = {n, n, 1};
    f.vkCmdCopyImage(cb, frame, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_band.stash, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    f.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
}

// After the hand-off's submit: the stash into the shared scope texture (its own submit, keyed mutex 0 -> 1, timeout 0). Outcome as
// vkscope::NotePresent's.
int BandToShare(VkQueue queue, uint32_t family, const vkscope::Meta& m, VkImage src, VkFormat srcFormat, uint32_t n)
{
    const DeviceFns& f = g_dev.fn;
    vkscope::ShareVk share;
    if (!EnsureBandObjects(family) || !vkscope::EnsureShareVk(g_dev, srcFormat, VkExtent2D{n, n}, &share))
        return 2;
    const int i = g_band.next;
    if (f.vkWaitForFences(g_dev.device, 1, &g_band.fence[i], VK_TRUE, 0) != VK_SUCCESS)
        return 3; // (its last copy still running: skipped -- the worker keeps the image it has)
    VkCommandBuffer cb = g_band.cb[i];
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VkResult r = f.vkResetCommandBuffer(cb, 0);
    if (r == VK_SUCCESS)
        r = f.vkBeginCommandBuffer(cb, &bi);
    if (r != VK_SUCCESS)
        return 4;
    VkImageMemoryBarrier b[2] = {{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER}, {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER}};
    // (the stash, written by the hand-off's submit before this one in queue order)
    b[0].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b[0].oldLayout = b[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b[0].srcQueueFamilyIndex = b[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b[0].image = src;
    b[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    // (the shared texture, from the D3D11 side -- the hand-off slots' way)
    b[1].srcAccessMask = 0;
    b[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
    b[1].dstQueueFamilyIndex = family;
    b[1].image = share.image;
    b[1].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    f.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2, b);
    VkImageCopy c{};
    c.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    c.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    c.extent = {n, n, 1};
    f.vkCmdCopyImage(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, share.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    b[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b[1].dstAccessMask = 0;
    b[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b[1].newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b[1].srcQueueFamilyIndex = family;
    b[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
    f.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &b[1]);
    if (f.vkEndCommandBuffer(cb) != VK_SUCCESS)
        return 4;
    const uint64_t acquireKey = 0, releaseKey = 1;
    const uint32_t timeout = 0;
    VkWin32KeyedMutexAcquireReleaseInfoKHR km{VK_STRUCTURE_TYPE_WIN32_KEYED_MUTEX_ACQUIRE_RELEASE_INFO_KHR};
    km.acquireCount = 1;
    km.pAcquireSyncs = &share.memory;
    km.pAcquireKeys = &acquireKey;
    km.pAcquireTimeouts = &timeout;
    km.releaseCount = 1;
    km.pReleaseSyncs = &share.memory;
    km.pReleaseKeys = &releaseKey;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.pNext = &km;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    f.vkResetFences(g_dev.device, 1, &g_band.fence[i]);
    vkscope::BeginSubmit();
    const VkResult sr = f.vkQueueSubmit(queue, 1, &si, g_band.fence[i]);
    vkscope::EndSubmit(sr == VK_SUCCESS, m);
    if (sr == VK_SUCCESS)
    {
        g_band.next = i ^ 1;
        return 0;
    }
    // (refused -- the worker holds the last image, nothing consumed: our fence made signalled again, a new one)
    f.vkDestroyFence(g_dev.device, g_band.fence[i], nullptr);
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    if (f.vkCreateFence(g_dev.device, &fi, nullptr, &g_band.fence[i]) != VK_SUCCESS)
    {
        g_band.fence[i] = VK_NULL_HANDLE;
        g_band.objectsFailed = true;
    }
    return sr == VK_TIMEOUT ? 3 : 4;
}

// ---- SCOPE CAPTURE (vkhost.h RecordScopeCapture, 2026-12-30): our scope view's finished image copied, in the game's own command buffer,
// into a capture image of ours (one per size, A2B10G10R10 like the game's final targets; kept for the session -- the game's command buffers
// may still reference one when the size changes). Any recording thread; the present thread reads the newest size's.
std::mutex g_capMutex;
std::map<uint32_t, std::pair<VkImage, VkDeviceMemory>> g_capImages; // (under g_capMutex)

VkImage CaptureImageFor(uint32_t n, bool make)
{
    std::lock_guard<std::mutex> lock(g_capMutex);
    auto it = g_capImages.find(n);
    if (it != g_capImages.end())
        return it->second.first;
    if (!make || !g_dev.device)
        return VK_NULL_HANDLE;
    const DeviceFns& f = g_dev.fn;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    ci.extent = {n, n, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkResult r = f.vkCreateImage(g_dev.device, &ci, nullptr, &image);
    if (r == VK_SUCCESS)
    {
        VkMemoryRequirements req{};
        f.vkGetImageMemoryRequirements(g_dev.device, image, &req);
        uint32_t type = 0xFFFFFFFFu;
        for (uint32_t i = 0; i < g_dev.memory.memoryTypeCount && type == 0xFFFFFFFFu; ++i)
            if ((req.memoryTypeBits & (1u << i)) && (g_dev.memory.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
                type = i;
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = type;
        r = type == 0xFFFFFFFFu ? VK_ERROR_OUT_OF_DEVICE_MEMORY : f.vkAllocateMemory(g_dev.device, &ai, nullptr, &memory);
        if (r == VK_SUCCESS)
            r = f.vkBindImageMemory(g_dev.device, image, memory, 0);
    }
    BPVR_LOG("scope render (Vulkan): the capture image %s %ux%u (A2B10G10R10): %d", r == VK_SUCCESS ? "made" : "FAILED", n, n, static_cast<int>(r));
    if (r != VK_SUCCESS)
    {
        if (image)
            f.vkDestroyImage(g_dev.device, image, nullptr);
        if (memory)
            f.vkFreeMemory(g_dev.device, memory, nullptr);
        g_capImages[n] = {VK_NULL_HANDLE, VK_NULL_HANDLE}; // (not tried again)
        return VK_NULL_HANDLE;
    }
    g_capImages[n] = {image, memory};
    return image;
}

enum class HandOff
{
    None,     // not attempted (no hand-off possible this frame)
    Nothing,  // PublishEyesVk had nothing to copy (no free slot, an unpaired right eye without a copy-back, ...)
    Submitted,
    Refused,  // the submit was refused (VK_TIMEOUT: a key not available); the game's own present info used
    Error,
};

// handoff.md 4.2 steps 2-8. *present = the game's present info, given our semaphore instead of the game's when the submit went in.
HandOff HandOver(VkQueue queue, GameSwapchain& sc, const VkPresentInfoKHR* info, uint32_t k, const vr::FrameStamp& stamp,
                 VkPresentInfoKHR* present, int* keyedCount, VkResult* refusal)
{
    perf::Scope work(perf::kPresentWork); // (FRAME TIMING: the hand-off is the mod's present-side work, as PublishEyes is in GRB.exe)
    const DeviceInfo& d = g_dev;
    if (!d.handOff || !(sc.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) || !info->pImageIndices)
        return HandOff::None;
    const uint32_t idx = info->pImageIndices[k];
    if (idx >= sc.images.size())
        return HandOff::None;
    uint32_t family = 0;
    if (!QueueFamilyOf(queue, &family))
    {
        static bool logged = false;
        if (!logged)
        {
            logged = true;
            BPVR_ERROR("Vulkan host: the game presents on queue %p, which no vkGetDeviceQueue named: no hand-off", static_cast<void*>(queue));
        }
        return HandOff::None;
    }
    if (!EnsureHookObjects(sc, family) || !sc.fences[idx])
        return HandOff::None;
    // 2. This image's previous hook submit must be finished before its command buffer and semaphore are used again (the hook's OWN fence).
    const long long w0 = perf::Now();
    const VkResult wr = d.fn.vkWaitForFences(d.device, 1, &sc.fences[idx], VK_TRUE, kFenceWaitNs);
    const long long waited = perf::Now() - w0;
    g_stats.fenceTicks += waited;
    if (waited > g_stats.fenceMax)
        g_stats.fenceMax = waited;
    if (wr != VK_SUCCESS)
    {
        static int lines = 0;
        if (lines++ < 10)
            BPVR_ERROR("Vulkan host: the hook's fence for image %u didn't signal within 1 s (%d): no hand-off this frame", idx, static_cast<int>(wr));
        return HandOff::Error;
    }
    HookImage& im = sc.per[idx];
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VkResult r = d.fn.vkResetCommandBuffer(im.cb, 0);
    if (r == VK_SUCCESS)
        r = d.fn.vkBeginCommandBuffer(im.cb, &bi);
    if (r != VK_SUCCESS)
    {
        static int lines = 0;
        if (lines++ < 10)
            BPVR_ERROR("Vulkan host: the hook's command buffer could not be begun (%d): no hand-off this frame", static_cast<int>(r));
        return HandOff::Error;
    }
    const VkImage image = sc.images[idx];
    // 3. PRESENT_SRC -> TRANSFER_SRC. Source scope ALL_COMMANDS / MEMORY_WRITE: ordered after the game's frame through queue order too,
    // should a present ever come without wait semaphores (the semaphore wait at TRANSFER chains with it otherwise).
    ImageBarrier(im.cb, image, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT,
                 VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    // 3b. SCOPE RENDER IN THE TOP BAND (above): this frame's square into the stash, before anything writes the frame.
    // 3-. THE MAIN VIEW'S PICTURE BACK (vkscope.h): with our scope view last on the main output the frame's present copy drew OUR finished
    // image over the window -- the main view's own (its HUD pass's image as submitted this frame, vkcore.cpp) blitted over it, before any
    // copy of the frame. Kept for 3 presents after the view leaves (frames already recorded with it).
    {
        static int linger = 0;
        if (vkscope::MainFix())
            linger = 3;
        else if (linger > 0)
            --linger;
        uint64_t mainImage = 0;
        int mainLayout = 0;
        uint32_t mw = 0, mh = 0;
        if (linger > 0 && vkscope::MainFinal(&mainImage, &mainLayout, &mw, &mh) && mw == sc.extent.width && mh == sc.extent.height &&
            (sc.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) && d.fn.vkCmdBlitImage && mainLayout != VK_IMAGE_LAYOUT_UNDEFINED)
        {
            const VkImage src = reinterpret_cast<VkImage>(mainImage);
            const VkImageLayout srcLayout = static_cast<VkImageLayout>(mainLayout);
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            b.image = src;
            b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
            b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            b.oldLayout = srcLayout;
            b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            d.fn.vkCmdPipelineBarrier(im.cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
            ImageBarrier(im.cb, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT,
                         VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkImageBlit bl{};
            bl.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            bl.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            bl.srcOffsets[1] = {static_cast<int32_t>(mw), static_cast<int32_t>(mh), 1};
            bl.dstOffsets[1] = {static_cast<int32_t>(sc.extent.width), static_cast<int32_t>(sc.extent.height), 1};
            d.fn.vkCmdBlitImage(im.cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_NEAREST);
            ImageBarrier(im.cb, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                         VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            b.newLayout = srcLayout;
            d.fn.vkCmdPipelineBarrier(im.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
            static int lines = 0;
            if (lines++ < 5)
                BPVR_LOG("scope render (Vulkan): the main view's finished image %llx (%ux%u, layout %d) blitted over the window image -- our scope "
                         "view is last on the output",
                         static_cast<unsigned long long>(mainImage), mw, mh, mainLayout);
        }
        else if (linger > 0)
        {
            static int lines = 0;
            if (lines++ < 10)
                BPVR_LOG("scope render (Vulkan): the main view's finished image NOT blitted (%s; %ux%u vs the window's %ux%u)",
                         mainImage ? "size / layout / usage" : "none noted yet", mw, mh, sc.extent.width, sc.extent.height);
        }
    }
    // 3a. The corner test square (settings.h kVkScopeCornerTest): magenta into the frame's corner, before every copy of it (so both
    // eyes' hand-off images and the headset show it). The stash is the paint (cleared); the scope copy waits while the test is on.
    int testN = 0, testX = 0, testY = 0;
    const bool test = vkscope::CornerTest(&testN, &testX, &testY) && (sc.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) && d.fn.vkCmdClearColorImage &&
                      testX + testN <= static_cast<int>(sc.extent.width) && testY + testN <= static_cast<int>(sc.extent.height) &&
                      EnsureBandStash(sc.format, static_cast<uint32_t>(testN));
    if (test)
    {
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        b.image = g_band.stash;
        b.srcAccessMask = 0;
        b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        d.fn.vkCmdPipelineBarrier(im.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        VkClearColorValue magenta{};
        magenta.float32[0] = 1.0f;
        magenta.float32[1] = 0.0f;
        magenta.float32[2] = 1.0f;
        magenta.float32[3] = 1.0f;
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        d.fn.vkCmdClearColorImage(im.cb, g_band.stash, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &magenta, 1, &range);
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        d.fn.vkCmdPipelineBarrier(im.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        ImageBarrier(im.cb, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT,
                     VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkImageCopy c{};
        c.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        c.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        c.dstOffset = {testX, testY, 0};
        c.extent = {static_cast<uint32_t>(testN), static_cast<uint32_t>(testN), 1};
        d.fn.vkCmdCopyImage(im.cb, g_band.stash, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
        ImageBarrier(im.cb, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                     VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        static int lines = 0;
        if (lines++ < 5)
            BPVR_LOG("scope render (Vulkan): corner test square %dx%d painted at %d, %d of the %ux%u frame", testN, testN, testX, testY, sc.extent.width,
                     sc.extent.height);
    }
    const vkscope::Meta bandMeta = vkscope::CurrentFrame();
    const uint32_t bandN = bandMeta.band > 0 ? static_cast<uint32_t>(bandMeta.band) : 0u;
    // (2026-12-30, census 2: the frame's present copy draws the LAST view's finished image over the whole window -- our view is now FIRST
    // on the output and its own finished image is captured in the game's command buffer, vkcore.cpp -> RecordScopeCapture. The frame's
    // corner is no longer copied.)
    const uint32_t capN = static_cast<uint32_t>(std::max(0, vkscope::CapturedSize()));
    const VkImage capImage = capN >= 16 ? CaptureImageFor(capN, false) : VK_NULL_HANDLE;
    const bool bandCopy = !test && bandMeta.rendered && capImage != VK_NULL_HANDLE;
    // 4. The copies (vr_runtime.cpp): slots acquired from VK_QUEUE_FAMILY_EXTERNAL in UNDEFINED, written, released in GENERAL.
    PublishContext ctx;
    ctx.dev = &d;
    ctx.cb = im.cb;
    ctx.queueFamily = family;
    ctx.image = image;
    ctx.extent = sc.extent;
    ctx.format = sc.format;
    ctx.colorSpace = sc.colorSpace;
    ctx.canWriteImage = (sc.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) != 0;
    // (verify round, 2026-12-30, vr_runtime review F3: no fence list here any more -- a remake of the slot imports or the eye image waits
    // every live swapchain's hook fences, WaitAllHookFences, since those are device-wide; this image's fence is signalled by now, step 2,
    // and is reset only right before the submit below, so every hook fence is signalled-or-pending while vr_runtime may wait on them)
    const long long p0 = perf::Now();
    const bool recorded = vr::PublishEyesVk(ctx, stamp);
    g_stats.publishTicks += perf::Now() - p0;
    // 5. Back to PRESENT_SRC: from TRANSFER_SRC, or TRANSFER_DST after the AER window copy-back.
    const bool written = ctx.imageLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    ImageBarrier(im.cb, image, ctx.imageLayout, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, written ? VK_ACCESS_TRANSFER_WRITE_BIT : 0, 0,
                 VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    r = d.fn.vkEndCommandBuffer(im.cb);
    if (!recorded || r != VK_SUCCESS)
    {
        vr::CommitPublishVk(false); // (nothing claimed when nothing was recorded; a claim is handed back)
        if (r != VK_SUCCESS)
        {
            static int lines = 0;
            if (lines++ < 10)
                BPVR_ERROR("Vulkan host: the hook's command buffer could not be ended (%d): no hand-off this frame", static_cast<int>(r));
            return HandOff::Error;
        }
        return HandOff::Nothing;
    }
    // 6. ONE vkQueueSubmit: wait the game's present semaphores (stage TRANSFER), the keyed mutexes key 0 -> 1, signal copied[idx].
    std::vector<VkPipelineStageFlags>& stages = sc.waitStages; // (a swapchain's presents are serialised by the app)
    stages.assign(info->waitSemaphoreCount, VK_PIPELINE_STAGE_TRANSFER_BIT);
    const uint64_t acquireKeys[kMaxKeyedMemories] = {0, 0, 0, 0};
    const uint64_t releaseKeys[kMaxKeyedMemories] = {1, 1, 1, 1};
    const uint32_t timeouts[kMaxKeyedMemories] = {0, 0, 0, 0}; // (never waits: a key not at 0 is VK_TIMEOUT at once, measured)
    VkWin32KeyedMutexAcquireReleaseInfoKHR km{VK_STRUCTURE_TYPE_WIN32_KEYED_MUTEX_ACQUIRE_RELEASE_INFO_KHR};
    km.acquireCount = ctx.keyedCount;
    km.pAcquireSyncs = ctx.keyed;
    km.pAcquireKeys = acquireKeys;
    km.pAcquireTimeouts = timeouts;
    km.releaseCount = ctx.keyedCount;
    km.pReleaseSyncs = ctx.keyed;
    km.pReleaseKeys = releaseKeys;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.pNext = ctx.keyedCount ? &km : nullptr;
    si.waitSemaphoreCount = info->waitSemaphoreCount;
    si.pWaitSemaphores = info->pWaitSemaphores;
    si.pWaitDstStageMask = stages.empty() ? nullptr : stages.data();
    si.commandBufferCount = 1;
    si.pCommandBuffers = &im.cb;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &im.copied;
    d.fn.vkResetFences(d.device, 1, &sc.fences[idx]);
    const long long s0 = perf::Now();
    const VkResult sr = d.fn.vkQueueSubmit(queue, 1, &si, sc.fences[idx]);
    g_stats.submitTicks += perf::Now() - s0;
    // 7. The slot Published (or Free again) -- the end of PublishFrame / PublishFramePair.
    vr::CommitPublishVk(sr == VK_SUCCESS);
    *keyedCount = static_cast<int>(ctx.keyedCount);
    if (sr == VK_SUCCESS)
    {
        // 8. The real present waits only on our semaphore (it follows the game's through our submit).
        present->waitSemaphoreCount = 1;
        present->pWaitSemaphores = &im.copied;
        ++sc.handedOver;
        // 8b. SCOPE RENDER IN THE TOP BAND: the stash into the shared scope texture (its own submit, after this one in queue order).
        if (bandCopy)
            vkscope::NotePresent(true, BandToShare(queue, family, bandMeta, capImage, VK_FORMAT_A2B10G10R10_UNORM_PACK32, capN));
        else if (bandN > 0)
            vkscope::NotePresent(bandMeta.rendered, bandMeta.rendered ? 2 : 1);
        return HandOff::Submitted;
    }
    // Refused (VK_TIMEOUT = a key wasn't available -- never expected with the slot state machine). Measured on NVIDIA 621.01 (handoff.md
    // 2 'contention'): the rejected batch consumed nothing -- its wait semaphores stay signalled, its signal semaphore and fence untouched
    // -- so the present goes ahead with the game's own info (*present untouched), and the fence we reset is signalled again.
    // (verify round, 2026-12-30, e2e defect 1: that holds for ONE keyed memory. A refused acquire of SEVERAL leaves the memories listed
    // before the unavailable one acquired by the Vulkan side -- D3D11 then gets neither key, and every later submit on them fails with -3
    // (VK_ERROR_INITIALIZATION_FAILED; e2e test\probe_refuse.cpp). So vr_runtime never lets a key that isn't at 0 into a pair's submit --
    // PublishFramePairVk hands each back from the slot device first and lists the right eye first -- and CommitPublishVk(false) takes a slot
    // whose texture answers neither key out of the rotation.)
    *refusal = sr;
    ResignalFence(queue, sc, idx);
    static int lines = 0;
    if (lines++ < 20)
        BPVR_ERROR("Vulkan host: the hand-off submit was refused (%d, %u keyed memories): the frame is presented as the game asked, not handed over",
                   static_cast<int>(sr), ctx.keyedCount);
    return HandOff::Refused;
}

void PresentLine(const GameSwapchain& sc)
{
    PresentStats& s = g_stats;
    const long long now = perf::Now();
    if (!s.windowStart)
        s.windowStart = now;
    if (perf::ToMs(now - s.windowStart) < 5000.0)
        return;
    static int lines = 0;
    if (s.frames > 0)
        BPVR_LOG_AT(lines++ < 60 ? LogLevel::Event : LogLevel::Detail,
                    "Vulkan present (5 s): %d frames of the game's swapchain %ux%u (window %ux%u), %d handed to SteamVR (%d with keyed slots), "
                    "%d with nothing to copy, %d refused (last %d), %d errors; hook %.3f ms avg / %.3f max (its fence wait %.3f avg / %.3f max, "
                    "the copies recorded + keyed checks %.3f avg, the submit %.3f avg); the real present %.3f ms avg; SUBOPTIMAL -> SUCCESS %d, "
                    "OUT_OF_DATE %d, other results %d",
                    s.frames, sc.extent.width, sc.extent.height, sc.window.width, sc.window.height, s.handedOver, s.keyed, s.nothing, s.refused,
                    static_cast<int>(s.lastRefusal), s.errors, perf::ToMs(s.hookTicks) / s.frames, perf::ToMs(s.hookMax),
                    perf::ToMs(s.fenceTicks) / s.frames, perf::ToMs(s.fenceMax), perf::ToMs(s.publishTicks) / s.frames,
                    perf::ToMs(s.submitTicks) / s.frames, perf::ToMs(s.presentTicks) / s.frames, s.mapped, s.outOfDate, s.otherResults);
    s = PresentStats{};
    s.windowStart = now;
}

// SCOPE RENDER IN THE VULKAN HOST (vkscope.h, 2026-12-30): the present of our hidden window's swapchain (its own VkPresentInfoKHR -- the
// engine presents one at a time). When the last frame update rendered our scope view: one submit that waits the engine's present
// semaphores, copies the image into the shared scope texture (acquired from VK_QUEUE_FAMILY_EXTERNAL, released to it in GENERAL, the
// hand-off slots' way) under its keyed mutex 0 -> 1 (timeout 0: the worker still holding the last image refuses it at once, and the image
// is skipped), and signals the semaphore the real present waits on. Nothing of the game's frame (no stamp, no hand-off, no counts).
VkResult ScopePresent(VkQueue queue, const VkPresentInfoKHR* info, GameSwapchain& sc)
{
    ++sc.presents;
    const vkscope::Meta m = vkscope::CurrentFrame();
    const DeviceInfo& d = g_dev;
    int outcome = 4;
    VkPresentInfoKHR present = *info;
    uint32_t family = 0;
    const uint32_t idx = info->pImageIndices ? info->pImageIndices[0] : 0xFFFFFFFFu;
    vkscope::ShareVk share;
    if (!m.rendered)
        outcome = 1;
    else if (!d.handOff || !(sc.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) || idx >= sc.images.size() || !QueueFamilyOf(queue, &family) ||
             !EnsureHookObjects(sc, family) || !sc.fences[idx] || !vkscope::EnsureShareVk(d, sc.format, sc.extent, &share))
        outcome = 2;
    else if (d.fn.vkWaitForFences(d.device, 1, &sc.fences[idx], VK_TRUE, kFenceWaitNs) == VK_SUCCESS)
    {
        HookImage& im = sc.per[idx];
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VkResult r = d.fn.vkResetCommandBuffer(im.cb, 0);
        if (r == VK_SUCCESS)
            r = d.fn.vkBeginCommandBuffer(im.cb, &bi);
        if (r == VK_SUCCESS)
        {
            const VkImage image = sc.images[idx];
            ImageBarrier(im.cb, image, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT,
                         VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.srcAccessMask = 0;
            b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
            b.dstQueueFamilyIndex = family;
            b.image = share.image;
            b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            d.fn.vkCmdPipelineBarrier(im.cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
            VkImageCopy c{};
            c.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            c.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            c.extent = {sc.extent.width, sc.extent.height, 1};
            d.fn.vkCmdCopyImage(im.cb, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, share.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
            b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b.dstAccessMask = 0;
            b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            b.srcQueueFamilyIndex = family;
            b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
            d.fn.vkCmdPipelineBarrier(im.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
            ImageBarrier(im.cb, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, 0, 0, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
            r = d.fn.vkEndCommandBuffer(im.cb);
        }
        if (r == VK_SUCCESS)
        {
            std::vector<VkPipelineStageFlags>& stages = sc.waitStages;
            stages.assign(info->waitSemaphoreCount, VK_PIPELINE_STAGE_TRANSFER_BIT);
            const uint64_t acquireKey = 0, releaseKey = 1;
            const uint32_t timeout = 0;
            VkWin32KeyedMutexAcquireReleaseInfoKHR km{VK_STRUCTURE_TYPE_WIN32_KEYED_MUTEX_ACQUIRE_RELEASE_INFO_KHR};
            km.acquireCount = 1;
            km.pAcquireSyncs = &share.memory;
            km.pAcquireKeys = &acquireKey;
            km.pAcquireTimeouts = &timeout;
            km.releaseCount = 1;
            km.pReleaseSyncs = &share.memory;
            km.pReleaseKeys = &releaseKey;
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            si.pNext = &km;
            si.waitSemaphoreCount = info->waitSemaphoreCount;
            si.pWaitSemaphores = info->pWaitSemaphores;
            si.pWaitDstStageMask = stages.empty() ? nullptr : stages.data();
            si.commandBufferCount = 1;
            si.pCommandBuffers = &im.cb;
            si.signalSemaphoreCount = 1;
            si.pSignalSemaphores = &im.copied;
            d.fn.vkResetFences(d.device, 1, &sc.fences[idx]);
            vkscope::BeginSubmit();
            const VkResult sr = d.fn.vkQueueSubmit(queue, 1, &si, sc.fences[idx]);
            vkscope::EndSubmit(sr == VK_SUCCESS, m);
            if (sr == VK_SUCCESS)
            {
                present.waitSemaphoreCount = 1;
                present.pWaitSemaphores = &im.copied;
                ++sc.handedOver;
                outcome = 0;
            }
            else
            {
                // (the worker still holds the last image -- VK_TIMEOUT, nothing consumed: the engine's own present info, the fence signalled again)
                ResignalFence(queue, sc, idx);
                outcome = sr == VK_TIMEOUT ? 3 : 4;
            }
        }
    }
    vkscope::NotePresent(m.rendered, outcome);
    if (outcome == 4)
    {
        static int lines = 0;
        if (lines++ < 10)
            BPVR_ERROR("scope render (Vulkan): the copy of our window's image failed (image %u): presented as the engine asked", idx);
    }
    return g_realQueuePresent(queue, &present);
}

VkResult VKAPI_CALL HookedQueuePresent(VkQueue queue, const VkPresentInfoKHR* info)
{
    if (!info || !info->swapchainCount || !info->pSwapchains || !g_active.load(std::memory_order_acquire))
        return g_realQueuePresent(queue, info);
    {
        // (SCOPE RENDER IN THE VULKAN HOST: our hidden window's present -- its record can't go while it is presented, as the game's)
        GameSwapchain* scope = nullptr;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (g_scopeSc && info->swapchainCount == 1 && info->pSwapchains[0] == g_scopeSc->handle)
                scope = g_scopeSc;
        }
        if (scope)
            return ScopePresent(queue, info, *scope);
    }
    // The game's swapchain, if it is in this present (the loop at vk+2CC9A0 presents one VkPresentInfoKHR at a time). Its record can't
    // go while it is presented: the app synchronises a swapchain's present and destroy.
    GameSwapchain* sc = nullptr;
    uint32_t k = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (uint32_t i = 0; i < info->swapchainCount && !sc; ++i)
            if ((sc = FindSwapchainLocked(info->pSwapchains[i])) != nullptr)
                k = i;
    }
    if (!sc)
        return g_realQueuePresent(queue, info);
    {
        // (once, and when it changes: what handoff.md 5 couldn't verify statically -- the present's semaphores, swapchains, queue, thread)
        static VkQueue lastQueue = VK_NULL_HANDLE;
        static uint32_t lastWaits = 0xFFFFFFFFu, lastCount = 0;
        static DWORD lastThread = 0;
        static int lines = 0;
        const DWORD thread = GetCurrentThreadId();
        if ((queue != lastQueue || info->waitSemaphoreCount != lastWaits || info->swapchainCount != lastCount || thread != lastThread) && lines++ < 10)
        {
            uint32_t family = 0;
            const bool known = QueueFamilyOf(queue, &family);
            BPVR_LOG("Vulkan host: the game presents swapchain %p (%ux%u, image %u of %zu) on queue %p (family %d), thread %lu: %u wait semaphore(s), "
                     "%u swapchain(s) in the call",
                     static_cast<void*>(sc->handle), sc->extent.width, sc->extent.height, info->pImageIndices ? info->pImageIndices[k] : 0u,
                     sc->images.size(), static_cast<void*>(queue), known ? static_cast<int>(family) : -1, thread, info->waitSemaphoreCount,
                     info->swapchainCount);
        }
        lastQueue = queue;
        lastWaits = info->waitSemaphoreCount;
        lastCount = info->swapchainCount;
        lastThread = thread;
    }
    ++sc->presents;
    // The engine-side per-frame work (hooks.cpp; the DXGI Present hook's minus Direct3D 11): stereo::OnPresent, StampForPresent, ...
    vr::FrameStamp stamp;
    long long tEnter = perf::Now();
    const bool handOver = hooks::VulkanFrameBegin(sc->extent.width, sc->extent.height, &stamp, &tEnter);
    // HUD PER EYE IN THE VULKAN HOST (2026-12-30; vkhudeye.h): the frame boundary -- the HUD passes recorded since the last present
    // checked against this stamp (render pose lag 0: the frame presented now is the one recorded), its per-frame maps cleared, Tracking
    // set for the frames recorded next, the logs and the dashboard note
    vkhudeye::Frame(stamp, sc->extent.width, sc->extent.height);
    // (2026-12-31, NVG LENS CUT IN THE VULKAN HOST: the eye image's size -- an eye pass is a render area of exactly this, census 2 showing
    // render areas of 2900x3104 over 128x128 / 440x106 attachments, so the area alone can't tell)
    vknvgcut::NoteFrameSize(sc->extent.width, sc->extent.height);
    VkPresentInfoKHR present = *info;
    const long long hookStart = perf::Now();
    int keyedCount = 0;
    VkResult refusal = VK_SUCCESS;
    const HandOff outcome = handOver ? HandOver(queue, *sc, info, k, stamp, &present, &keyedCount, &refusal) : HandOff::None;
    {
        // VULKAN HUD CAPTURE (2026-12-31; user: "Port it"; vkhudcap.h): the wrist screen's game-HUD frame boundary, Tracking for the
        // frames recorded next, the panel's decoration + its keyed-mutex hand-off to vrhud (its own submit, ONE keyed memory) -- every
        // present, also when HandOver did nothing (skip frames): it needs none of the hand-off's semaphores. Before the real present,
        // inside the game's graphics-queue lock (the queue is ours to submit on here, as BandToShare's).
        uint32_t family = VK_QUEUE_FAMILY_IGNORED;
        if (!QueueFamilyOf(queue, &family))
            family = VK_QUEUE_FAMILY_IGNORED;
        vkhudcap::OnPresent(queue, family);
    }
    const long long presentStart = perf::Now();
    VkResult r = g_realQueuePresent(queue, &present);
    const long long presentEnd = perf::Now();
    stereo::OnFrameEndVk(); // (SCOPE RENDER IN THE VULKAN HOST: our scope output made between frames when asked -- stereo.h)
    // render_size.md 3.2 step 6: IMMEDIATE / MAILBOX with present scaling return VK_SUBOPTIMAL_KHR on every present (measured, picture
    // right), and the engine recreates its swapchain on ANY non-zero result (vk+2CCA2B..2CCA35) -- for the scaled swapchain it is
    // VK_SUCCESS (the return value and its pResults entry). VK_ERROR_OUT_OF_DATE_KHR passes: the engine recreates at the same size.
    bool mapped = false;
    if (sc->scaled && !g_scaledProven)
    {
        // (verify round, 2026-12-30, vkhost review 1: the circuit breaker, above -- this swapchain's own result, before the mapping)
        const VkResult own = info->pResults ? info->pResults[k] : info->swapchainCount == 1 ? r : VK_RESULT_MAX_ENUM;
        // (re-review 2026-12-30, fix_review.md nit: only a swapchain's FIRST present counts -- the storm's signature, each new scaled
        // swapchain out of date at once. A swapchain that answers OUT_OF_DATE later, or several times, is a real resize or mode change.)
        bool storm = false;
        if (own == VK_SUCCESS || own == VK_SUBOPTIMAL_KHR)
            g_scaledProven = true;
        else if (own == VK_ERROR_OUT_OF_DATE_KHR && sc->presents == 1)
        {
            const bool same = g_scaledOutOfDate > 0 && sc->extent.width == g_oodExtent.width && sc->extent.height == g_oodExtent.height &&
                              sc->window.width == g_oodWindow.width && sc->window.height == g_oodWindow.height;
            g_scaledOutOfDate = same ? g_scaledOutOfDate + 1 : 1;
            g_oodExtent = sc->extent;
            g_oodWindow = sc->window;
            storm = g_scaledOutOfDate >= kScaledOutOfDateLimit;
        }
        if (storm)
        {
            g_scaledProven = true; // (the breaker has done its work)
            RevokeEyeSize("the scaled swapchain's first presents were all VK_ERROR_OUT_OF_DATE_KHR -- the scaling struct doesn't reach the "
                          "driver (an implicit layer rebuilding the create info?)");
        }
    }
    if (sc->scaled)
    {
        if (info->pResults && info->pResults[k] == VK_SUBOPTIMAL_KHR)
        {
            info->pResults[k] = VK_SUCCESS;
            mapped = true;
        }
        if (r == VK_SUBOPTIMAL_KHR)
        {
            bool other = false;
            if (info->pResults)
                for (uint32_t i = 0; i < info->swapchainCount; ++i)
                    other = other || (i != k && info->pResults[i] == VK_SUBOPTIMAL_KHR);
            if (!other && (info->pResults || info->swapchainCount == 1))
            {
                r = VK_SUCCESS;
                mapped = true;
            }
        }
    }
    hooks::VulkanFrameEnd(tEnter, presentStart, presentEnd);
    vkcore::OnPresent(stamp.stereo); // (VULKAN CORE: the census's frame boundary, its button, the automatic first census)
    PresentStats& s = g_stats;
    ++s.frames;
    s.width = sc->extent.width;
    s.height = sc->extent.height;
    const long long hookTicks = presentStart - hookStart;
    s.hookTicks += hookTicks;
    if (hookTicks > s.hookMax)
        s.hookMax = hookTicks;
    s.presentTicks += presentEnd - presentStart;
    switch (outcome)
    {
    case HandOff::Submitted:
        ++s.handedOver;
        s.keyed += keyedCount ? 1 : 0;
        break;
    case HandOff::Nothing:
        ++s.nothing;
        break;
    case HandOff::Refused:
        ++s.refused;
        s.lastRefusal = refusal;
        break;
    case HandOff::Error:
        ++s.errors;
        break;
    case HandOff::None:
        break;
    }
    s.mapped += mapped ? 1 : 0;
    s.outOfDate += r == VK_ERROR_OUT_OF_DATE_KHR ? 1 : 0;
    s.otherResults += r != VK_SUCCESS && r != VK_ERROR_OUT_OF_DATE_KHR ? 1 : 0;
    PresentLine(*sc);
    return r;
}

// ---- vkGetInstanceProcAddr / vkGetDeviceProcAddr (entry_interception.md 2.2) ----
// A detoured name asked by the GAME (return address in its image) gets the detour: vkGetDeviceProcAddr's driver pointers and
// vkGetInstanceProcAddr's loader trampolines would bypass the export detours. Everyone else -- the loader, layers, the driver, the
// mod -- and every other name get the real pointer.
PFN_vkVoidFunction DetourFor(const char* name)
{
    for (const HookSpec& h : g_hooks)
        if (h.created == MH_OK && *h.original && strcmp(h.name, name) == 0)
            return reinterpret_cast<PFN_vkVoidFunction>(h.detour);
    return reinterpret_cast<PFN_vkVoidFunction>(vkcore::DetourFor(name)); // (VULKAN CORE's, else null)
}

PFN_vkVoidFunction VKAPI_CALL HookedGetInstanceProcAddr(VkInstance instance, const char* name)
{
    const void* ret = _ReturnAddress();
    const PFN_vkVoidFunction real = g_realGetInstanceProcAddr(instance, name);
    if (!real || !name || !InGameImage(ret))
        return real;
    const PFN_vkVoidFunction detour = DetourFor(name);
    return detour ? detour : real;
}

PFN_vkVoidFunction VKAPI_CALL HookedGetDeviceProcAddr(VkDevice device, const char* name)
{
    const void* ret = _ReturnAddress();
    const PFN_vkVoidFunction real = g_realGetDeviceProcAddr(device, name);
    if (!real || !name || !InGameImage(ret))
        return real;
    const PFN_vkVoidFunction detour = DetourFor(name);
    return detour ? detour : real;
}

} // namespace

// DllMain (loader lock held): vulkan-1.dll is already mapped -- a static import of GRB_vulkan.exe; its own DllMain may not have run yet,
// which MinHook doesn't need (entry_interception.md 1.4: the hooks installed there, the exe's import calls hit the detours). Nothing
// else here: no LoadLibrary, no D3D, no OpenVR, no waits, no log line (the report is written at the first vkCreateInstance).
bool InstallEarly(void (*onFirstInstance)())
{
    g_onFirstInstance = onFirstInstance;
    const long long t0 = perf::Now();
    HMODULE vk = GetModuleHandleW(L"vulkan-1.dll");
    if (!vk)
        return false;
    g_mhInit = MH_Initialize();
    if (g_mhInit != MH_OK && g_mhInit != MH_ERROR_ALREADY_INITIALIZED)
        return false;
    for (HookSpec& h : g_hooks)
    {
        h.target = reinterpret_cast<void*>(GetProcAddress(vk, h.name));
        h.created = h.target ? MH_CreateHook(h.target, h.detour, h.original) : MH_ERROR_FUNCTION_NOT_FOUND;
        // (a hook not made leaves its export unpatched: the export itself is then the real function the other detours call)
        if (h.created != MH_OK)
            *h.original = h.target;
    }
    // VULKAN CORE (vkcore.h, 2026-12-30): its object / recording detours created and queued on here, applied in the same pass below.
    vkcore::CreateHooks(vk);
    // (2026-12-30, integration) Queued and applied in ONE pass -- hooks.cpp's HookBatch pattern: each MH_EnableHook freezes the process's
    // threads once (~20 ms here with 4,689 threads system-wide, entry_interception.md 1.4), so one pass instead of eleven freezes. Never
    // MH_ALL_HOOKS: at DllMain time nothing else is created yet, and MH_ApplyQueued only touches hooks whose queued state differs from
    // their enabled state, so nothing created elsewhere later is affected either. If the pass fails part way, each hook is enabled on its
    // own (MH_ERROR_ENABLED there = the pass had reached it).
    for (HookSpec& h : g_hooks)
        if (h.created == MH_OK)
            h.enabled = MH_QueueEnableHook(h.target);
    const MH_STATUS applied = MH_ApplyQueued();
    for (HookSpec& h : g_hooks)
        if (h.created == MH_OK && (applied != MH_OK || h.enabled != MH_OK))
        {
            h.enabled = MH_EnableHook(h.target);
            if (h.enabled == MH_ERROR_ENABLED)
                h.enabled = MH_OK;
        }
    g_installTicks = perf::Now() - t0;
    // Without vkCreateInstance's detour the mod's init would never run: then nothing stays hooked (false = nothing hooked).
    // (verify round, 2026-12-30, vkhost review 4) Queued off in ONE pass (one thread freeze under the loader lock, not one per hook), then
    // removed -- removing a disabled hook needs no freeze. *original goes back to the export only for a hook that is really gone: one still
    // patched in (its disable and its removal failed -- no freeze possible) keeps calling through its trampoline, since the export would be
    // the detour itself again: an endless recursion at the game's first call of it.
    if (g_hooks[0].enabled != MH_OK)
    {
        for (HookSpec& h : g_hooks)
            if (h.created == MH_OK)
                MH_QueueDisableHook(h.target);
        vkcore::AfterApply(false); // (VULKAN CORE: its detours queued off too, taken off in the same pass)
        MH_ApplyQueued();
        for (HookSpec& h : g_hooks)
            if (h.created == MH_OK && MH_RemoveHook(h.target) == MH_OK)
            {
                h.created = h.enabled = MH_ERROR_NOT_CREATED;
                *h.original = h.target; // (its trampoline is gone with it)
            }
        return false;
    }
    // (verify round, 2026-12-30, vkhost review 2) A hook that couldn't be enabled is queued OFF: its queued state = its real one, so hooks.cpp's
    // later MH_ApplyQueued (InstallAll's batch) can't enable it mid-session behind the gates. The gates (above): the swapchain records need
    // the create AND the destroy detour; the eye-sized buffer needs those and the caps, acquire and present detours.
    for (HookSpec& h : g_hooks)
        if (h.created == MH_OK && h.enabled != MH_OK)
            MH_QueueDisableHook(h.target);
    vkcore::AfterApply(true); // (VULKAN CORE: each of its detours on, or queued off when it couldn't be enabled)
    const bool record = HookOn(reinterpret_cast<const void*>(&HookedCreateSwapchain)) && HookOn(reinterpret_cast<const void*>(&HookedDestroySwapchain));
    g_recordSwapchains.store(record);
    g_eyeSizeAllowed.store(record && HookOn(reinterpret_cast<const void*>(&HookedGetSurfaceCaps)) &&
                           HookOn(reinterpret_cast<const void*>(&HookedAcquireNextImage)) && HookOn(reinterpret_cast<const void*>(&HookedQueuePresent)));
    return true;
}

bool Active() { return g_active.load(std::memory_order_acquire); }

bool SizeLatched() { return g_sizeLatched.load(); }

void ReportInstall() { std::call_once(g_installReported, ReportAndStartCore); }

// (verify round, 2026-12-30, vr_runtime review F3) Every live game swapchain's hook fences, waited UNDER g_mutex: no record can go meanwhile
// (the destroy detour erases under it before it frees the fences), and every fence is signalled or pending (the present resets one only
// right before its submit, on this same present thread -- the caller's -- so never inside this wait). The hook submits wait only on the
// game's present semaphores, whose signals are submitted before its present: they finish without the CPU, so the wait is bounded by the
// GPU (2 s cap). Device-wide, because what vr_runtime frees after it is: the slot imports, the AER eye image (handoff.md 4.7).
bool WaitAllHookFences()
{
    if (!g_active.load(std::memory_order_acquire) || !g_dev.fn.vkWaitForFences)
        return true;
    std::lock_guard<std::mutex> lock(g_mutex);
    std::vector<VkFence> live;
    for (const GameSwapchain* sc : g_swapchains)
        for (VkFence f : sc->fences)
            if (f)
                live.push_back(f);
    if (live.empty())
        return true;
    return g_dev.fn.vkWaitForFences(g_dev.device, static_cast<uint32_t>(live.size()), live.data(), VK_TRUE, kIdleWaitNs) == VK_SUCCESS;
}

const DeviceInfo* Device() { return g_active.load(std::memory_order_acquire) ? &g_dev : nullptr; }

// (2026-12-31, NVG LENS CUT IN THE VULKAN HOST; vkhost.h)
void* DeviceProc(const char* name)
{
    if (!name || !g_realGetDeviceProcAddr || !g_active.load(std::memory_order_acquire))
        return nullptr;
    return reinterpret_cast<void*>(g_realGetDeviceProcAddr(g_dev.device, name));
}

bool RecordScopeCapture(void* cbv, uint64_t srcv, int layoutv, uint32_t n)
{
    if (!g_active.load(std::memory_order_acquire) || !g_dev.handOff || !cbv || !srcv || n < 16)
        return false;
    const VkImageLayout layout = static_cast<VkImageLayout>(layoutv);
    if (layout == VK_IMAGE_LAYOUT_UNDEFINED || layout == VK_IMAGE_LAYOUT_PREINITIALIZED)
        return false;
    const VkImage dst = CaptureImageFor(n, true);
    if (!dst)
        return false;
    const DeviceFns& f = g_dev.fn;
    VkCommandBuffer cb = static_cast<VkCommandBuffer>(cbv);
    const VkImage src = reinterpret_cast<VkImage>(srcv);
    VkImageMemoryBarrier b[2] = {{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER}, {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER}};
    // (ours: the finished image, written by the passes / dispatches before -- any stage; then the capture image, read by the last share copy)
    b[0].srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b[0].oldLayout = layout;
    b[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b[0].srcQueueFamilyIndex = b[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b[0].image = src;
    b[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    b[1].srcAccessMask = 0;
    b[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b[1].srcQueueFamilyIndex = b[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b[1].image = dst;
    b[1].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    f.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2, b);
    VkImageCopy c{};
    c.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    c.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    c.extent = {n, n, 1};
    f.vkCmdCopyImage(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    // (back: ours to the pass's initial layout, read by the HUD pass next; the capture image TRANSFER_SRC for the share copy)
    b[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b[0].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b[0].newLayout = layout;
    b[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    f.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 2, b);
    return true;
}

} // namespace bpvr::vkhost
