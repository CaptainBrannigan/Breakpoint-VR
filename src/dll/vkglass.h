#pragma once
// GLASS NEAR THE EYE IN THE VULKAN HOST (vkglass.cpp, 2026-12-30; user: "add both glass and scope"; the DX11 feature is glass.cpp /
// dxbc.cpp, see glass.h). The game's glass -- optic lenses, eyewear, visors, windscreens -- is drawn by forge material fragment
// shaders that write exactly one colour target, blended over the scene. In GRB_vulkan.exe they are SPIR-V modules (DXC's: the pixel
// position is the FragCoord built-in, the colour `out.var.SV_Target` at Location 0; DX11's t100 / cb12 -- the clustered lights -- are
// set 1 binding 100 / set 0 binding 12, analysis\vulkan\spvtool). This file:
//  - notes each such module the game makes (vkcore's vkCreateShaderModule detour, the modules the engine container doesn't name) with
//    its words, and each graphics pipeline built from one whose colour attachment 0 blends the way a fade can be applied (premultiplied,
//    additive, straight alpha), its create info deep-copied;
//  - while "Glass near the eye" is on, builds on its own thread a TWIN of each such pipeline: the same create info with the fragment
//    module patched -- before its colour store, f = keep + (1 - keep) * saturate((depth - dist) / 0.1), depth = 1 / FragCoord.w (the
//    pixel's view depth: Vulkan's FragCoord.w is 1 / clip w), the colour scaled by f (straight alpha: its alpha only); Hidden = keep 0;
//  - at vkCmdBindPipeline (vkcore's detour) hands back the twin for the game's pipeline (first person only). Its create info differs
//    only in that module, so its layout and render pass are the game's: descriptor sets and draws stay valid.
// The twins are made with the REAL vkCreateShaderModule / vkCreateGraphicsPipelines (vkcore's trampolines): no detour sees them.

#include "vkshared.h"

namespace bpvr::vkglass {

// The real functions the twins are made / freed with (vkcore, once, at its hooks' creation).
void SetRealFns(PFN_vkCreateShaderModule createModule, PFN_vkDestroyShaderModule destroyModule, PFN_vkCreateGraphicsPipelines createPipelines,
                PFN_vkDestroyPipeline destroyPipeline, PFN_vkDestroyPipelineLayout destroyLayout);
// vkDestroyShaderModule / vkDestroyPipelineLayout (vkcore's detours), before the real call: true = a noted glass pipeline's copy still
// names this module / layout (its twins are made from it) -- the destroy is put off here (done when the last copy naming it goes) and
// the caller must NOT pass it on. (2026-12-30: the first live run's crash -- a mode change rebuilt twins with a destroyed vertex module.)
bool DeferDestroy(VkDevice device, uint64_t handle);
// The same hold for another user (vkao.cpp's AO twins): a game shader module (layout false) or pipeline layout (true) held until
// released -- a game destroy meanwhile is put off (DeferDestroy).
void HoldObject(uint64_t handle, bool layout);
void ReleaseObject(uint64_t handle);
// vkCreateShaderModule (after the real call), for a module the engine container doesn't name: noted when it has the glass shape.
void NoteShaderModule(const VkShaderModuleCreateInfo* ci, VkShaderModule module);
void ForgetShaderModule(VkShaderModule module);
// vkCreateGraphicsPipelines (after the real call), each pipeline made: noted (create info copied) when its fragment module is a noted
// one and its colour attachment 0 blends a fadeable way.
void NotePipeline(VkDevice device, const VkGraphicsPipelineCreateInfo& ci, VkPipeline pipeline);
void ForgetPipeline(VkPipeline pipeline);
// vkCmdBindPipeline (graphics), any thread: the pipeline to bind -- the twin while the feature is on and one is made, else p. Lock-free.
VkPipeline ForBind(VkPipeline p);
// The present thread, once a present: the settings and first-person gate, the twins' generation, the 10 s log.
void Frame();

} // namespace bpvr::vkglass
