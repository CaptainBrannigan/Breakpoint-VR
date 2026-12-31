#pragma once
// VULKAN CORE (feature/vulkan, 2026-12-30; user: "Port all the features to vulkan"; analysis\vulkan\feature_port_plan.md). The shared
// interception layer every in-frame feature port builds on, and its first use, the Vulkan frame census:
//  - MinHook detours on more vulkan-1.dll EXPORTS (GRB_vulkan.exe imports all 108 Vulkan functions it uses statically, through jmp
//    thunks into its import slots vk+45455E0..vk+4545938, so the exports see every call -- as vkhost's): object creation / destruction
//    (shader modules, pipelines, render passes, framebuffers, images, image views) always tracked, the command recording and the submits
//    only while a census records. Created and queued from vkhost::InstallEarly in DllMain, applied in its one MH_ApplyQueued pass.
//  - SHADER NAMES: shadercontainer_engine_win64_f_vulkan.dll (the same 4,846 exports as the DX11 container, SPIR-V blobs: sg_<name>_<kind>
//    = the blob's address at the file's preferred base, g_<name>_<kind>_size its size) mapped as a data file at the mod's init and kept;
//    a shader module is named by an exact byte match against the same-sized blobs. Pipelines carry their stages' names.
//  - THE CENSUS: two whole frames of the game's command recording and submits (vkQueuePresentKHR to vkQueuePresentKHR), written to
//    bpvr_vkcensus_N.txt: the submits in order, each command buffer's render passes (their framebuffer images: format, size, usage),
//    pipelines with shader names and draw counts, viewports, scissors, dispatches, copies, blits, clears, image barriers, mapped-memory
//    calls. Taken once automatically 20 s into the first stereo session, and on the dashboard's "Vulkan frame census" button.
// Nothing here writes into the game's image or changes a call: every detour passes its arguments on unchanged -- except where a feature
// port says so (vkCmdBindPipeline: vkglass / vktaa / vkao twins; 2026-12-30, HUD PER EYE IN THE VULKAN HOST: vkCmdSetViewport /
// vkCmdSetScissor in the HUD's passes, vkhudeye.h; 2026-12-30, NIGHT VISION IN THE VULKAN HOST: the thermal look's twins at
// vkCmdBindPipeline, and an NV lighting draw replaced by the lens split's twins, vknvg.h; 2026-12-31, VULKAN HUD CAPTURE: a HUD draw of
// an element on the wrist screen's page left out of the eyes, and the page's runs redrawn into the mod's panel at the HUD command
// buffer's vkEndCommandBuffer, vkhudcap.h -- three more detours: vkCmdBindVertexBuffers, vkCmdBindIndexBuffer, vkCreatePipelineLayout).

#include <windows.h>

#include <cstdint>

namespace bpvr::vkcore {

// DllMain (loader lock), from vkhost::InstallEarly before its MH_ApplyQueued: the detours created and queued on. Returns how many.
int CreateHooks(HMODULE vulkan);
// After that pass: a detour that didn't enable is queued off (as vkhost does with its own); every one off when vkhost gives up.
void AfterApply(bool keep);
// vkhost's vkGet*ProcAddr detours: this module's detour for a name the game asks for, else null.
void* DetourFor(const char* name);
// The mod's init (the first vkCreateInstance, outside the loader lock): the shader container indexed, the install line written.
void Start();
// The present thread, once a present (vkhost's vkQueuePresentKHR detour, after the real present): the census's frame boundary, its
// button and the automatic first census. stereo = the presented frame is a stereo one.
void OnPresent(bool stereo);
// stereo.cpp, at the end of each frame update (RecordLayout, the frame thread): a line in the census timeline while one records --
// what tells which frame update a present shows (the render pose lag). eye -1 = none. (2026-12-30, HUD PER EYE IN THE VULKAN HOST: and
// the newest update's number to vkhudeye.cpp, always -- one atomic store.)
void NoteFrameUpdate(unsigned long long seq, int eye, bool stereo);
// HUD PER EYE IN THE VULKAN HOST (2026-12-30, vkhudeye.cpp): a render pass as vkCreateRenderPass made it -- the census's id (rp#), its
// attachment count, attachments 0 / 1's VkFormat, load op and store op (0 when absent). False = not tracked. Any thread (the object
// lock, shared): vkhudeye caches its answer per render pass.
struct RenderPassDesc
{
    uint32_t id = 0, attachments = 0;
    int format[2] = {}, load[2] = {}, store[2] = {};
};
bool DescribeRenderPass(uint64_t renderPass, RenderPassDesc* out);
// A pipeline's census id and its vertex / fragment shader names ("?" unnamed; a compute pipeline: its cs name as vs). False = not
// tracked. Any thread (shared lock); for logs.
bool DescribePipeline(uint64_t pipeline, uint32_t* id, const char** vs, const char** ps);
// NIGHT VISION IN THE VULKAN HOST (2026-12-30, vknvg.cpp): a shader's SPIR-V from the engine container by its name ("HDRLighting_VIG_ps"),
// the same words as the game's module (the container stays mapped for the session). False before the index is built or for an unknown
// name. Any thread; a linear search -- for the twin builder, not per draw.
bool ContainerWords(const char* name, const uint32_t** words, size_t* count);

} // namespace bpvr::vkcore
