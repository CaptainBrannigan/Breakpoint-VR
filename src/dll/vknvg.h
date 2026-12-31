#pragma once
// NIGHT VISION IN THE VULKAN HOST (vknvg.cpp, 2026-12-30; user: "Port all the features to vulkan" -- the DX11 feature is nvg.cpp /
// nvgcut.cpp / hudeye.cpp's lighting draw; the verified research, scratchpad overnight\research_nvg.md DESIGN 0-2; its Phase 3, the lens
// cut, is NOT built here). GRB_vulkan.exe's night vision / thermal are variants of the HDR lighting pass: one 3-vertex draw of a pipeline
// PassThrough_vs | HDRLighting_<variant>_ps in a render pass whose only attachment is the final RGB10A2 image (census 1 rp#10 / census 2
// rp#8, 2900x3104; our scope view's is 404x404). Everything here hangs off vkcore.cpp's vulkan-1.dll export detours -- nothing in the
// game's image, no game call:
//  - PHASE 0, THE VISION: every graphics pipeline whose fragment shader the engine container names HDRLighting* / HDRDisplay_HDRLighting*
//    goes into a lock-free table at creation; a bind of one is the DX11 lighting draw's detection (nvg::NoteLightingVariantVk: the NV /
//    thermal ticks and the family's last normal variant), so nvg::NightVisionOn / ThermalOn -- and game.cpp's VisionMode, the NVG grab's
//    target -- work in the Vulkan host. (Thermal also from the main view's +0x98 flag, read only: stereo.cpp.)
//  - PHASE 1, NV ONLY THROUGH THE LENSES (DX11 nvgcut.cpp LensSplitDraw): no stencil here (the lighting pass has one colour attachment
//    and no depth), so pipeline TWINS of each NV lighting pipeline -- its create info deep-copied at creation, the game's modules and
//    layout held (vkglass's hold table), built on our own thread with the REAL create functions: NormFull = the family's normal variant
//    (the last one the game bound, nvg::NormalVariant; one whose descriptors / inputs the NV shader also declares, else its non-LUT
//    twin) in the NV pipeline's create info; NVin[eye] = the NV shader with vknvg_spv.h's kill-outside prologue for that eye's lens circle
//    (the active NVG profile's rows -- DX11 FillCircle's maths -- and the pass viewport); NormOut[eye] (kill inside) only when the NV
//    pipeline blends (the complementary pair). At vkCmdDraw of an NV pipeline in the main lighting pass (frame-sized, its viewport the
//    render area, sides >= 1024, not our scope view), the eye being recorded (stereo::AerFrameEye -- the Vulkan render pose lag is 0):
//    NormFull drawn, then NVin drawn with the scissor narrowed to the circle's box, the game's scissor and pipeline bound back; this eye's
//    lens off and the other's on: NormFull alone (DX11's AER rule); both off, twins not ready, no eye: the game's own draw (counted).
//    Gates as LensSplitDraw: "NV only through the lenses" && "Lens holes in the goggles" && an NVG worn (gNvgModelKey), AER, stereo
//    -- and (2026-12-31, the review) "NVG: hide the goggles while night vision is on": DX11's split runs only with the lens cut's
//    machinery made (nvgcut.cpp g_made); with no holes here the circles would hold the goggles' tubes, so the hide stands in for them.
//  - THE WATCHED PASSES (2026-12-31, the review): vkCmdBindPipeline looks a pipeline up only inside a render pass of a kind a lighting /
//    thermal pipeline was made for (vkCmdBeginRenderPass: the pass's kind cached per VkRenderPass) -- one thread_local compare for every
//    other bind; 1 frame in 32 every pass is looked at, and a lighting / thermal bind outside them is logged.
//  - PHASE 2, THE THERMAL LOOK (DX11 nvg.cpp PatchThermalV): each DepthRangeBlur_ThermalVertical_* pipeline gets a white hot and a black
//    hot twin (vknvg_spv.h's semantic branch flip) once "Thermal look" asks; vkCmdBindPipeline binds the one it asks for.
// How verified: build + src\tests\nvgtest.cpp (both patches on every lighting / thermal shader of the engine container, pipelines made on
// the RTX 4090, the kill's pixels drawn and compared) -- untested in game.

#include "vkshared.h"

#include <atomic>
#include <cstdint>

namespace bpvr::vknvg {

namespace detail {
// Set at each present (Frame): NV through the lenses could split the frames recorded next (the settings, an NVG worn, AER, stereo,
// every needed detour on). The recording call-outs' gate: one relaxed load.
inline std::atomic<bool> g_armed{false};
// This thread's command buffer with a lighting pipeline bound while armed (0 = none): vkCmdDraw's one thread_local compare.
extern thread_local uint64_t t_drawCb;
// THE WATCHED PASSES (2026-12-31; the review: vkCmdBindPipeline's call-out probed the pipeline table on every graphics bind -- thousands a
// frame -- against the hard rule's one load outside the feature's active case): this thread's command buffer while it is inside a
// render pass a lighting / thermal pipeline can be bound in (0 = none) -- vkCmdBindPipeline's one thread_local compare. Set at
// vkCmdBeginRenderPass (OnBeginRenderPass), cleared at vkCmdEndRenderPass and vkBegin / vkEndCommandBuffer. t_drawCb is always 0 or
// this one (a lighting bind's draw belongs to its watched pass).
extern thread_local uint64_t t_passCb;
// The vision's detours on (SetReady, DllMain): vkCmdBeginRenderPass's gate -- one relaxed load.
inline std::atomic<bool> g_ready{false};
} // namespace detail

inline bool Ready() { return detail::g_ready.load(std::memory_order_relaxed); }
inline bool Armed() { return detail::g_armed.load(std::memory_order_relaxed); }
inline bool DrawArmed(VkCommandBuffer cb) { return detail::t_drawCb == reinterpret_cast<uint64_t>(cb); }
inline bool BindWatched(VkCommandBuffer cb) { return detail::t_passCb == reinterpret_cast<uint64_t>(cb); }
// vkBeginCommandBuffer / vkEndCommandBuffer, and vkCmdEndRenderPass (before the real call): this buffer's watched pass over, and with it
// its lighting bind's draw (one thread_local load outside a watched pass).
inline void OnCommandBufferBoundary(VkCommandBuffer cb)
{
    if (detail::t_passCb != reinterpret_cast<uint64_t>(cb))
        return;
    detail::t_passCb = 0;
    detail::t_drawCb = 0;
}
inline void OnEndRenderPass(VkCommandBuffer cb) { OnCommandBufferBoundary(cb); }

// ---- vkcore.cpp ----
// CreateHooks: the real functions (the trampolines, or the exports unhooked): twins are made / freed and our own commands recorded
// through them, so no detour of ours sees them.
void SetRealFns(PFN_vkCreateShaderModule createModule, PFN_vkDestroyShaderModule destroyModule, PFN_vkCreateGraphicsPipelines createPipelines,
                PFN_vkDestroyPipeline destroyPipeline, PFN_vkCmdBindPipeline bindPipeline, PFN_vkCmdDraw draw, PFN_vkCmdSetScissor setScissor);
// AfterApply (DllMain, the loader lock: stored only, logged at the first present). detection: the vision's detours on (shader names,
// pipelines, binds); split: the recording detours NV through the lenses needs on too. missing: the ones that aren't.
void SetReady(bool detection, bool split, const char* missing);
// vkCreateGraphicsPipelines, after the real call and outside vkcore's object lock: a pipeline whose fragment shader the container names
// HDRLighting* / HDRDisplay_* / DepthRangeBlur_ThermalVertical_* (fragmentName: "<name>_ps").
void NotePipeline(VkDevice device, const VkGraphicsPipelineCreateInfo& ci, VkPipeline pipeline, const char* fragmentName);
// vkDestroyPipeline, before the real call: its twins retired. Lock-free for a pipeline that isn't one of ours.
void ForgetPipeline(VkPipeline pipeline);
// vkCmdBindPipeline (graphics), before the real call, any thread, only while BindWatched (2026-12-31): the vision's detection, the
// split's state for this command buffer (while armed), and the pipeline to bind -- a thermal look twin, else `bound` (vkglass / vktaa's
// choice). One table probe; on a sampled frame's other pass only that (a lighting / thermal bind there counted and logged).
VkPipeline ForBind(VkCommandBuffer cb, VkPipeline game, VkPipeline bound);
// vkCmdSetViewport / vkCmdSetScissor (while Armed): the game's values for this thread's command buffer.
void OnSetViewport(VkCommandBuffer cb, uint32_t first, uint32_t count, const VkViewport* v);
void OnSetScissor(VkCommandBuffer cb, uint32_t first, uint32_t count, const VkRect2D* s);
// vkCmdBeginRenderPass (after the real call, while Ready; 2026-12-31): the pass WATCHED when its render pass is of a kind a lighting /
// thermal pipeline was made for (its kind cached per VkRenderPass -- one probe a pass begin), or every pass on 1 frame in 32 (the check);
// while armed a watched pass's render area kept for this thread's command buffer.
void OnBeginRenderPass(VkCommandBuffer cb, const VkRenderPassBeginInfo* bi);
// vkCmdDraw (DrawArmed), instead of the real call when it returns true: the split drew in its place (the same arguments).
bool OnDraw(VkCommandBuffer cb, uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex, uint32_t firstInstance);
// The present thread, once a present (vkcore::OnPresent, after the real present): the gates for the frames recorded next, the twins
// wanted, the 10 s line, the dashboard notes, the Vulkan host's night-vision logs (nvg::FrameVk).
void Frame(bool stereo);

// ---- nvg.cpp ----
// nvg::OnDpad in the Vulkan host (d-pad right / the NVG grab's tap): DX11 learns the goggles' parts then (culltrace.cpp, its D3D11
// device). (2026-12-31, NVG LENS CUT IN THE VULKAN HOST: handed on to vknvgcut::RequestLearn -- the learning runs 1.5 s later, as DX11's.)
void RequestLearn();

// ---- vknvgcut.cpp (2026-12-31, NVG LENS CUT IN THE VULKAN HOST) ----
// The lens circle of the eye being drawn (the lens swap applied) in a W x H eye image, exactly as the NV split's twins are made (DX11
// FillCircle's maths, rounded the same way) -- so the goggles' holes and the NV inside them line up. False: that eye's lens is off.
// circle4 = cx, cy, r^2, 1 / sx (vknvg_spv.h's spv::Circle).
bool LensCircle(int eye, uint32_t W, uint32_t H, float circle4[4]);

} // namespace bpvr::vknvg
