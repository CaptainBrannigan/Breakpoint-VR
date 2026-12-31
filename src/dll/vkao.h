#pragma once
// AO: THE EYE'S FRUSTUM IN THE VULKAN HOST (vkao.cpp, 2026-12-30; user: "Ambient Occlusion is having that same issue we had a long time
// ago, where one eye is different than the other"; the DX11 fix is nvg.cpp / culltrace.cpp, settings::kSsbcFix "AO: eye's frustum",
// FUNCTION_MAP "AO (SSBC): the eye's frustum"). The game's AO compute shader SSBC_ComputeAO_cs rebuilds view positions with a CENTRED
// projection: ndc = uv * (2, -2) + (-1, 1). Each eye's frustum is off-centre, so its AO is wrong -- differently per eye. In SPIR-V both
// sites (the centre pixel and the samples) add one OpConstantComposite (-1, 1); a twin compute pipeline whose composite holds the eye's
// (x, y) = (2 hl / (hr - hl), 2 vt / (vt - vb)) -- nvg.cpp's SsbcLiterals -- is bound in place of the game's while that eye renders.
//  - NoteModule / NotePipeline: vkcore's creation detours (the module named SSBC_ComputeAO_cs by the engine container);
//  - Prepare: stereo.cpp's frame update (as nvg::PrepareSsbc), the eyes' frusta -- twins queued for new (x, y) pairs (8 a session);
//  - ForBind: vkcore's vkCmdBindPipeline (compute): the twin for this frame's eye (stereo::ViewFrustum(0) -- AER, the render pose lag 0
//    of the Vulkan host: the frame being recorded is the newest frame update's).

#include "vkshared.h"

#include <cstdint>
#include <vector>

// (2026-12-30, user: "we don't have the sun tile fix for light leaks") A second family, the same machinery: the sun-lighting tile
// classification DeferredLightingTilingGenRectList_cs, its tile frustum's .xy replaced by the eye's (hl, -vt) (vkao_spv.h PatchSunTiles;
// DX11 suntiles.cpp, settings::kSunTileFix "Sun tiles: eye's frustum").

namespace bpvr::vkao {

enum Family
{
    kAo = 0,  // SSBC_ComputeAO_cs (settings::kSsbcFix)
    kSun = 1, // DeferredLightingTilingGenRectList_cs (settings::kSunTileFix)
    kFamilies = 2,
};

void SetRealFns(PFN_vkCreateShaderModule createModule, PFN_vkDestroyShaderModule destroyModule, PFN_vkCreateComputePipelines createPipelines);
void SetDestroyPipeline(PFN_vkDestroyPipeline destroyPipeline);
// vkao_spv.h's PatchSsbc (here so the builder and the offline check share one entry)
bool PatchSsbcWords(const std::vector<uint32_t>& in, float x, float y, std::vector<uint32_t>* out, const char** why);
void NoteModule(const VkShaderModuleCreateInfo* ci, VkShaderModule module, int family);
void ForgetModule(VkShaderModule module);
void NotePipeline(VkDevice device, const VkComputePipelineCreateInfo& ci, VkPipeline pipeline);
void ForgetPipeline(VkPipeline pipeline);
// The game thread, each frame update (Vulkan host only does anything): the eyes' frusta {hl, hr, vb, vt}, count 1 or 2.
void Prepare(const float frusta[][4], int count);
// Any thread, a compute bind: the pipeline to bind. Lock-free.
VkPipeline ForBind(VkPipeline p);
// The present thread: the 10 s log.
void Frame();

} // namespace bpvr::vkao
