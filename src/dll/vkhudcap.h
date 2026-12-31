#pragma once
// VULKAN HUD CAPTURE (vkhudcap.cpp, 2026-12-31; user: "Port it" -- the wrist screen's game-HUD pages, hudcap.cpp, in GRB_vulkan.exe;
// analysis\vulkan\hudcap_design.md sections 4-6). The Vulkan backend of hudcap's per-element replay: hudcap.cpp's game side (the
// live elements, their draw steps, the pages) decides which runs of the HUD pass belong to the page the wrist screen shows; this
// module sees the HUD pass being recorded and draws those runs a second time into a panel image of ours, all through vulkan-1.dll
// export detours (vkcore.cpp) and the mod's own driver pointers -- nothing written into the game's image, no game call:
//  - RECORD TIME (the game's job threads, vkcore.cpp's recording detours): per command buffer, the game's bound pipeline, descriptor
//    sets, vertex / index buffer and viewport; in a HUD pass (rp#21: A2B10G10R10 LOAD + D32S8, frame-sized, not the scope view's
//    square) every Phoenix vkCmdDrawIndexed over the whole target is recorded (its run split by a new vertex buffer handle -- the
//    engine renames every HUD buffer each frame -- or start = base = 0) and hudcap::VkHudDraw says whether it is left out of the
//    eyes (the element is on the wrist page). The rp#28 stencil-clear passes between HUD passes are noted as mask-scope markers.
//  - vkEndCommandBuffer of the HUD command buffer, BEFORE the real end: hudcap::VkPlan matches each run to an element by its whole
//    step list and picks the wanted page's runs and mapping; their draws are recorded again into the SAME command buffer, into our
//    2048 x 1152 panel image (2x the 1024 x 576 panel) through a render pass compatible with the game's HUD pass (its deep copy,
//    load / store ops and layouts only changed), viewport = the page rect scaled into the panel's content area; each masked
//    (Textured*) draw gets a set-0 twin whose binding 9 holds the soft-mask rows remapped to our pixels (vkhudeye's in-place
//    per-eye shift undone first), each DistanceField* / LayersBlend draw one whose binding 6 has Gradient / s. Twins and their
//    constants come from one of 4 frame slots (descriptor pool + host-coherent ring + a fence) -- never waited for: a busy slot
//    skips that frame's redraw.
//  - vkQueueSubmit: the HUD command buffer going in -> an empty batch with its slot's fence (signals once it has run).
//  - vkQueuePresentKHR (vkhost.cpp, after the hand-off): hudcap::VkPresent (the API-free frame boundary), then the panel's page dots /
//    grab border (vkCmdClearAttachments) and a 2:1 blit into a D3D11 keyed-mutex texture (the slot device's, R8G8B8A8 1024 x 576,
//    opened by vrhud like DX11's), one submit with ONE keyed memory (acquire 0 / release 1, timeout 0), hudcap::VkPublish.
// All of the mod's own Vulkan calls go through vkhost's DeviceFns / CaptureFns (driver pointers): no detour of ours sees them.
// How verified: build only -- untested in game.

#include "vkshared.h"
#include "vkhudeye.h" // (PhoenixInfo: the Phoenix pipelines vkcore notes for both)

#include <atomic>
#include <cstdint>

namespace bpvr::vkhudcap {

namespace detail {
// Set at each present: ready (every detour, function and resource) && hudcap::Active(). The recording call-outs' gate.
inline std::atomic<bool> g_track{false};
// Command buffers with a slot here (claimed while tracking, not ended yet) and frame slots holding a recorded redraw: the begin / end /
// submit call-outs run while either is non-zero, so state is always released.
inline std::atomic<int> g_live{0};
inline std::atomic<int> g_recorded{0};
} // namespace detail
// vkcore.cpp's recording detours: one relaxed load -- false = nothing here runs for the call.
inline bool Tracking() { return detail::g_track.load(std::memory_order_relaxed); }
inline bool HasState()
{
    return detail::g_live.load(std::memory_order_relaxed) > 0 || detail::g_recorded.load(std::memory_order_relaxed) > 0;
}
inline bool HasRecordedSlots() { return detail::g_recorded.load(std::memory_order_relaxed) > 0; }

// ---- vkcore.cpp ----
// AfterApply (DllMain, the loader lock: stored only, said at the first present): every detour the capture needs is on.
void SetReady(bool ready, const char* missing);
// Creation detours (any thread, after a successful real call, outside vkcore's object lock): HUD-shaped render passes deep-copied;
// the Phoenix pipelines (their layout, shader family, dynamic state); the pipeline layouts' set-0 descriptor set layout.
void NoteRenderPass(VkRenderPass rp, const VkRenderPassCreateInfo* ci);
void NotePipeline(const vkhudeye::PhoenixInfo& p);
void ForgetPipeline(VkPipeline p); // vkDestroyPipeline, before the real call (lock-free for the rest)
void NotePipelineLayout(VkPipelineLayout layout, const VkPipelineLayoutCreateInfo* ci);
void ForgetPipelineLayout(VkPipelineLayout layout); // vkDestroyPipelineLayout, before the real call
// Recording detours (gated on Tracking() in vkcore unless said). vkBeginCommandBuffer (Tracking || HasState, before the real call):
// the buffer's slot claimed / cleared, a redraw recorded in its earlier recording dropped; flags = its VkCommandBufferBeginInfo's (a
// buffer not begun ONE_TIME_SUBMIT may run again unrecorded: its redraw's frame slot waits for its next begin). vkEndCommandBuffer
// (Tracking || HasState, BEFORE vkhudeye's and the real end): the redraw recorded, the slot released.
void OnBeginCommandBuffer(VkCommandBuffer cb, VkCommandBufferUsageFlags flags);
void BeforeEndCommandBuffer(VkCommandBuffer cb);
void AfterBeginRenderPass(VkCommandBuffer cb, const VkRenderPassBeginInfo* bi); // after the real begin and vkhudeye's (Tracking || HasState)
void BeforeEndRenderPass(VkCommandBuffer cb);                                     // before vkhudeye's (Tracking || HasState)
void OnBindPipeline(VkCommandBuffer cb, VkPipeline gamePipeline);                 // graphics; the game's handle
void OnBindDescriptorSets(VkCommandBuffer cb, VkPipelineLayout layout, uint32_t first, uint32_t n, const VkDescriptorSet* sets, uint32_t dynCount);
void OnBindVertexBuffers(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer* buffers, const VkDeviceSize* offsets);
void OnBindIndexBuffer(VkCommandBuffer cb, VkBuffer buffer, VkDeviceSize offset, VkIndexType type);
void OnSetViewport(VkCommandBuffer cb, uint32_t first, uint32_t count, const VkViewport* v); // the GAME's values, before vkhudeye's
// After vkhudeye::BeforeDrawIndexed, before the real call: true = leave the game's draw out (its element is on the wrist page).
bool OnDrawIndexed(VkCommandBuffer cb, uint32_t count, uint32_t inst, uint32_t first, int32_t vtxOff, uint32_t firstInst);
void OnUpdateDescriptorSets(uint32_t count, const VkWriteDescriptorSet* writes); // binding 6 / 8 / 9 uniform-buffer writes noted
// vkQueueSubmit, after the real call (HasRecordedSlots): a command buffer holding a recorded redraw went in -> its slot's fence.
void AfterQueueSubmit(VkQueue queue, uint32_t submitCount, const VkSubmitInfo* submits, VkResult result);

// ---- vkhost.cpp ----
// The game's present (HookedQueuePresent, right after HandOver, before the real present; inside the game's graphics-queue lock):
// readiness, hudcap::VkPresent, Tracking for the frames recorded next, the resources, the hand-off, the logs. family = the queue's
// family (VK_QUEUE_FAMILY_IGNORED when not known: no hand-off).
void OnPresent(VkQueue queue, uint32_t family);

} // namespace bpvr::vkhudcap
