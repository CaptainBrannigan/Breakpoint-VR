#pragma once
// TAA HISTORY IN MOTION IN THE VULKAN HOST (feature/vulkan, 2026-12-30; user: "we don't have ... the 2x-4x aa history option"; DX11:
// nvg.cpp, settings::kTaaMotionHistory). The game's TemporalAA_*_ps keep little history under head motion (the current frame's weight
// rises with 0.025 x the motion in pixels). Per TAA graphics pipeline two twins are made -- the fragment module patched to 0.0125 (2x
// longer history) and 0.00625 (4x) by vktaa_spv.h -- and vkCmdBindPipeline binds the one the setting asks for (vkcore.cpp), the game's
// own when off or outside first person. Modules named TemporalAA_*_ps by the shader container (vkcore's names); the pipelines' create
// infos deep-copied, their game modules / layout held (vkglass's hold table) while a copy lives.

#include "vkshared.h"

namespace bpvr::vktaa {

void SetRealFns(PFN_vkCreateShaderModule createModule, PFN_vkDestroyShaderModule destroyModule, PFN_vkCreateGraphicsPipelines createPipelines,
                PFN_vkDestroyPipeline destroyPipeline);
// vkcore.cpp: a module the container names TemporalAA_*_ps (its words kept), and its end.
void NoteModule(const VkShaderModuleCreateInfo* ci, VkShaderModule module, const char* name);
void ForgetModule(VkShaderModule module);
// vkcore.cpp: a graphics pipeline made (kept when its fragment module is a noted TAA one), and its end.
void NotePipeline(VkDevice device, const VkGraphicsPipelineCreateInfo& ci, VkPipeline pipeline);
void ForgetPipeline(VkPipeline pipeline);
// vkcore.cpp's vkCmdBindPipeline (graphics): the twin for the setting, else p. Lock-free.
VkPipeline ForBind(VkPipeline p);
// Present thread, once a frame: the setting / first-person gate, its 10 s line.
void Frame();

} // namespace bpvr::vktaa
