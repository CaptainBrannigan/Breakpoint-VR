#pragma once
// NVG LENS CUT IN THE VULKAN HOST (vknvgcut.cpp, 2026-12-31; user: "start the nvg work"; the DX11 feature is nvgcut.cpp + culltrace.cpp's
// learning; the research, scratchpad overnight\research_nvg.md section 4 "3b-A", adjusted by analysis\vulkan\nvg_lenscut_design.md).
// While the cut is on, the player's goggle tubes get a circular hole per eye (the active NVG profile's lens circles, exactly vknvg.cpp's NV
// circles), so NV through the lenses is seen through real holes instead of needing the goggles hidden. Everything hangs off vkcore.cpp's
// vulkan-1.dll export detours (one new one: vkCreateBuffer) -- nothing in the game's image, no game call:
//  - LEARNING (d-pad right + 1.5 s, or "Learn the NVG's parts now"): DX11's 19 frames and votes, the goggles blinked by the engine-level
//    mesh hide (gNvgForceHide). Each vkCmdDrawIndexedIndirect in an eye pass is noted; after the pass a compute GATHER copies its args
//    slots into a host-visible readback (the game's args buffers are storage TEXEL buffers -- no transfer usage needed); direct
//    vkCmdDrawIndexed calls are noted on the CPU. Parts = (index count, start index); the cut buffers = the args buffers they came from;
//    the goggle pipelines = the pipelines that drew them.
//  - SLOT PASS (vkCmdBeginRenderPass, before the real call, after a culling dispatch in that command buffer): DX11's SlotsCS -- the
//    goggles' slots moved into our MIRROR of each cut buffer, their instance counts zeroed in the game's; the game's compute pipeline
//    and compute descriptor sets bound back after.
//  - MIRROR DRAWS: after every cut-buffer indirect draw, the same draw from the mirror -- in an eye pass with the bound pipeline's KILL
//    TWIN for the eye being recorded (the game's fragment shader killed inside the lens circle, early tests stripped; a depth-only one
//    gets a kill fragment shader), elsewhere (shadows) as bound. Direct goggle draws get the kill twin bound for their draw.
//  - Everything switches at the present boundary: a snapshot published in Frame, latched per command buffer at vkBeginCommandBuffer.
// When it can't work (no parts, buffer usage, a failed object, a missing detour) it stays off with one log line, and "NVG: hide the
// goggles while night vision is on" keeps standing in.

#include "vkshared.h"

#include <atomic>
#include <cstdint>

namespace bpvr::vknvgcut {

namespace detail {
// Learning or the cut on (Frame): vkBeginCommandBuffer starts tracking a command buffer -- one relaxed load otherwise.
inline std::atomic<bool> g_engaged{false};
// THE TRACKED COMMAND BUFFERS (2026-12-31, the first live test's flicker: they were per THREAD, 4 a thread, so a thread that begins 5
// buffers before recording them -- census 2: thread 512 begins #42..#46 in a row -- or a buffer ended on another thread than the one that
// began it pushed live buffers out mid-recording ("command buffers given up" ~34 a frame): a buffer whose slot pass had zeroed the
// goggles' instances then lost its mirror draws -- the goggles gone from that pass -- the flicker). Now one table for the process, keyed
// by the command buffer, claimed at vkBeginCommandBuffer and freed at vkEndCommandBuffer on whatever thread; never taken from a live
// buffer. This thread's last hit is cached (t_cb / t_idx, checked against the table's key).
constexpr int kCbTable = 512;
inline std::atomic<uint64_t> g_cbKey[kCbTable];
inline std::atomic<int> g_cbOpen{0}; // (tracked buffers open now)
inline std::atomic<uint32_t> g_cbClaims{0}; // (claims so far: this thread's "not tracked" answer holds only until the next claim)
extern thread_local uint64_t t_cb;
extern thread_local int t_idx;
extern thread_local uint64_t t_miss;
extern thread_local uint32_t t_missAt;
bool SwitchTo(uint64_t cb);
} // namespace detail

inline bool Engaged() { return detail::g_engaged.load(std::memory_order_relaxed); }

// The recording call-outs' gate: one relaxed load while no buffer is tracked; else this thread's cached hit (a thread_local compare and
// a relaxed load), or the table's probe.
inline bool Tracked(VkCommandBuffer cb)
{
    const uint64_t c = reinterpret_cast<uint64_t>(cb);
    if (!c || detail::g_cbOpen.load(std::memory_order_relaxed) <= 0)
        return false;
    if (detail::t_cb == c && detail::t_idx >= 0 && detail::g_cbKey[detail::t_idx].load(std::memory_order_relaxed) == c)
        return true;
    if (detail::t_miss == c && detail::t_missAt == detail::g_cbClaims.load(std::memory_order_relaxed))
        return false; // (looked up already, no claim since: still not tracked)
    return detail::SwitchTo(c);
}

// vkCmdDrawIndexedIndirect of an UNTRACKED command buffer while Engaged (2026-12-31, the flicker's proof counter): a draw from a cut
// buffer there is counted ("cut-buffer draws in untracked command buffers") -- it should stay 0.
void NoteUntrackedIndirect(VkBuffer buffer);

// ---- vkcore.cpp / vkhost.cpp ----
// AfterApply (DllMain: stored only, said at the first present): every detour the cut needs is on; missing = the ones that aren't.
void SetReady(bool ready, const char* missing);
// vkhost's present (each frame): the swapchain extent = the eye image's size.
void NoteFrameSize(uint32_t width, uint32_t height);
// vkCreateShaderModule (after the real call), a module the engine container doesn't name: its words kept while it lives (the twins need
// them: the game destroys its modules right after making its pipelines). vkDestroyShaderModule: forgotten.
void NoteModule(const VkShaderModuleCreateInfo* ci, VkShaderModule module);
void ForgetModule(VkShaderModule module);
// vkCreateGraphicsPipelines (after the real call, outside vkcore's lock), a pipeline whose vertex shader the container doesn't name (a
// forge material): its create info copied, its shaders' words kept -- a goggle pipeline's kill twins are made from it later.
void NotePipeline(VkDevice device, const VkGraphicsPipelineCreateInfo& ci, VkPipeline pipeline);
// vkCreateComputePipelines: a culling pipeline (ClusteredInstanceCulling* / IndexedInstanceCulling* / FillBatchInstanceBuffer*).
void NoteCulling(VkPipeline pipeline);
// vkDestroyPipeline (before the real call).
void ForgetPipeline(VkPipeline pipeline);
// vkCreateBuffer (after the real call): an indirect-args buffer's size and usage. vkDestroyBuffer (before the real call).
void NoteBuffer(VkBuffer buffer, const VkBufferCreateInfo* ci);
void ForgetBuffer(VkBuffer buffer);
// vkBeginCommandBuffer (before the real call): tracked while Engaged, latching this frame's snapshot / learn frame. vkEndCommandBuffer.
void OnBeginCommandBuffer(VkCommandBuffer cb);
void OnEndCommandBuffer(VkCommandBuffer cb); // (Tracked)
// vkCmdBeginRenderPass, before the real call (Tracked): the pass's kind (an eye pass?) and the slot pass when a culling dispatch came
// since the last one. vkCmdEndRenderPass, after the real call (Tracked): the learning's gather.
void BeforeBeginRenderPass(VkCommandBuffer cb, const VkRenderPassBeginInfo* bi);
void AfterEndRenderPass(VkCommandBuffer cb);
// vkCmdBindPipeline, after the real call (Tracked): the game's pipeline and the one actually bound.
void OnBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline game, VkPipeline bound);
// vkCmdBindDescriptorSets (Tracked, compute only): recorded to be bound back after our compute.
void OnBindComputeSets(VkCommandBuffer cb, VkPipelineLayout layout, uint32_t first, uint32_t n, const VkDescriptorSet* sets, uint32_t dn,
                       const uint32_t* doffs);
// vkCmdDispatch / vkCmdDispatchIndirect (Tracked): a culling dispatch makes the next render pass begin run the slot pass.
void OnDispatch(VkCommandBuffer cb);
// vkCmdDrawIndexedIndirect, after the real call (Tracked): the mirror draw (or the learning's note).
void AfterDrawIndexedIndirect(VkCommandBuffer cb, VkBuffer buffer, VkDeviceSize offset, uint32_t count, uint32_t stride);
// vkCmdDrawIndexed (Tracked), instead of the real call when it returns true (a goggle part drawn with its kill twin).
bool OnDrawIndexed(VkCommandBuffer cb, uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex, int32_t vertexOffset, uint32_t firstInstance);
// The present thread, once a present (vkcore::OnPresent): the learning's steps, the snapshot for the frames recorded next, the twins
// wanted, the logs and notes.
void Frame(bool stereo);

// ---- vknvg.cpp / game.cpp ----
// d-pad right / the NVG grab's tap (vknvg::RequestLearn): learn at `atTick` if this NVG's parts aren't known this session.
void RequestLearn(unsigned long long atTick);
// The cut was drawing holes at the last present (active, with a kill twin made for every goggle pipeline): vknvg's split gate, game.cpp's
// hide (settings::gNvgCutVk) yields to it.
bool Holes();

} // namespace bpvr::vknvgcut
