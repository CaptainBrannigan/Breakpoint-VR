#pragma once
// HUD PER EYE IN THE VULKAN HOST (vkhudeye.cpp, 2026-12-30; user: "Port all the features to vulkan" -- the DX11 feature is hudeye.cpp,
// user: "Now we need to IPD offset when in stereo"; the AER world markers aermark.cpp, user: in AER "World markers do not" IPD offset).
// In AER every frame renders ONE eye through that eye's own off-centre frustum (Quest 3: left -1.376 .. 0.839) and the game lays its
// HUD out centred in the image -- 0.27 tan, ~15 deg outward of the eye's axis in each eye: an unfusable double HUD (module_gating.md
// 4). GRB_vulkan.exe draws the main HUD straight into the final image (img#1767, A2B10G10R10) in 4 passes a frame of one render pass
// (rp#21: colour A2B10G10R10 LOAD/STORE + D32_SFLOAT_S8_UINT LOAD/STORE, census 2), with Phoenix pipelines only, vkCmdDrawIndexed only,
// every pipeline's viewport dynamic. The backend replays each batched pass on one thread (vk+2C0800 is the only caller of
// vkCmdSetViewport / vkCmdSetScissor / the graphics vkCmdBindDescriptorSets / vkCmdDrawIndexed). So the shift is made at RECORD time,
// in vkcore.cpp's vulkan-1.dll export detours (nothing in the game's image, no game call):
//  - STEP A, THE SHIFT: in a HUD-shaped pass (render area at 0,0, at least 512 wide, not our square scope view; the render pass's
//    attachment 0 A2B10G10R10 LOAD + a depth attachment 1, cached per VkRenderPass -- the game never destroys one), while a Phoenix
//    pipeline (vs Phoenix_VS_*, viewport and scissor dynamic) is bound and the game's viewport covers the render area, the viewport and
//    scissor are handed on moved by (fx W, fy H): fx = (tx - (hl + hr) / 2) / (hr - hl) + HUD offset X %, fy = ((vb + vt) / 2 - ty) /
//    (vt - vb) + HUD offset Y % -- the HUD's centre straight ahead in the eye being recorded (stereo::ViewFrustum(0) / AerFrameEye: the
//    Vulkan render pose lag is 0, so the frame recorded is the newest frame update's; computed once per frame update), (tx, ty) the
//    drone camera's aim in the drone view (TRUE AIM, as hudeye.cpp), fx = 2 (out of the eye) when that aim is behind. The game's own
//    viewport / scissor back at a non-Phoenix bind and before the pass ends (dynamic state outlives the pass).
//  - STEP B, SOFT MASKS: a masked Phoenix draw clips by rows on its pixel position -- set 0 binding 9 (SoftMaskParams0 / 1 [8] at @0 /
//    @128, 512 bytes) and binding 8 (SoftMaskCount, 16 bytes), uniform buffers in the engine's persistently mapped constant ring. A
//    shifted draw with SoftMaskCount > 0 gets its binding-9 block's rows moved with it, in place, once a frame per block: z -= x dx +
//    y dy on ALL 8 Params0 and Params1 rows (blocks are shared by later draws that may use more rows). The block is found from the
//    command buffer's bound set 0 (vkCmdBindDescriptorSets), that set's binding 8 / 9 writes (vkUpdateDescriptorSets) and vkconst's
//    buffer -> memory -> mapped pointer, checked against the ring's own CPU pointer (ring = [[vk+599AB50]+0x40]: CPU base [ring+0x10],
//    VkBuffer [[ring]+0x30]; reads only).
//  - THE AER WORLD MARKERS (aermark.cpp) come on with it in AER (Ready()): AerShifting / DroneShiftNdc take the shift back out of the
//    markers' screen positions, as in GRB.exe.
// Rows: "HUD placed per eye" (kHudPerEye), "HUD offset right / down" (kHudOffsetX / Y), "AER: correct world markers per eye"
// (kAerMarkerFix); "HUD distance" stays hidden (AER's HUD depth is hard-wired to infinity, settings::kHudAerDepth). AER only: two
// views in GRB_vulkan.exe draw one shared HUD. How verified: build only -- untested in game.

#include "vkshared.h"

#include <atomic>
#include <cstdint>

namespace bpvr::vr {
struct FrameStamp;
}

namespace bpvr::vkhudeye {

namespace detail {
// Set at each present (Frame): the setting, the Vulkan host, AER, a stereo frame, every detour on. The recording call-outs' gate.
inline std::atomic<bool> g_track{false};
} // namespace detail
// vkcore.cpp's recording detours (thousands of calls a frame on ~8 threads): one relaxed load -- false = nothing here runs for the call.
inline bool Tracking() { return detail::g_track.load(std::memory_order_relaxed); }

// ---- vkcore.cpp ----
// CreateHooks: the real vkCmdSetViewport / vkCmdSetScissor (the trampolines): our shifted values and the game's own put back go
// through them, so no detour sees them.
void SetRealFns(PFN_vkCmdSetViewport setViewport, PFN_vkCmdSetScissor setScissor);
// AfterApply (DllMain, the loader lock: stored only, logged at the first present): every detour the feature needs is on -- else it
// stays off for the session; missing = the ones that aren't.
void SetReady(bool ready, const char* missing);
// vkCreateGraphicsPipelines, after the real call and outside vkcore's object lock: a pipeline whose vertex shader is Phoenix_VS_*.
struct PhoenixInfo
{
    uint64_t pipeline = 0, renderPass = 0;
    uint32_t id = 0;                    // the census's pipe#
    const char* vs = "?";
    const char* ps = "?";
    bool dynViewport = false, dynScissor = false;
    int depthTest = -1, depthWrite = -1, stencilTest = -1; // (-1: no depth-stencil state given)
    // (2026-12-31, VULKAN HUD CAPTURE; user: "Port it": the pipeline's VkPipelineLayout, ci.layout -- vkhudcap.cpp allocates its set-0
    // twins with that layout's set 0; unused here)
    uint64_t layout = 0;
};
void NotePhoenix(const PhoenixInfo& p);
void ForgetPhoenix(VkPipeline p); // vkDestroyPipeline, before the real call
// vkBeginCommandBuffer (while Tracking): the command buffer's slot claimed / cleared. vkEndCommandBuffer (always): released.
void OnBeginCommandBuffer(VkCommandBuffer cb);
void OnEndCommandBuffer(VkCommandBuffer cb);
// vkCmdBeginRenderPass, after the real call (while Tracking): a HUD pass recognised; the shift applied when the carried-over pipeline
// is Phoenix. vkCmdEndRenderPass, before the real call (always; one thread_local load outside a HUD pass): the game's state back.
void AfterBeginRenderPass(VkCommandBuffer cb, const VkRenderPassBeginInfo* bi);
void BeforeEndRenderPass(VkCommandBuffer cb);
// vkCmdBindPipeline (graphics), after the real call (while Tracking): gamePipeline = the game's own handle (not a glass / TAA twin).
void AfterBindPipeline(VkCommandBuffer cb, VkPipeline gamePipeline);
// vkCmdSetViewport / vkCmdSetScissor, before the real call (always): the game's value stored for its command buffer; returns what to
// hand on -- the game's array, or `scratch` (cap entries) with entry 0 moved.
const VkViewport* ForSetViewport(VkCommandBuffer cb, uint32_t first, uint32_t count, const VkViewport* v, VkViewport* scratch, uint32_t cap);
const VkRect2D* ForSetScissor(VkCommandBuffer cb, uint32_t first, uint32_t count, const VkRect2D* r, VkRect2D* scratch, uint32_t cap);
// vkCmdDrawIndexed, before the real call (while Tracking): STEP B for a shifted draw.
void BeforeDrawIndexed(VkCommandBuffer cb);
// vkCmdBindDescriptorSets (while Tracking; graphics, firstSet 0): the command buffer's set 0 -- bound sets outlive render passes.
void OnBindDescriptorSets(VkCommandBuffer cb, VkDescriptorSet set0);
// vkUpdateDescriptorSets (while Tracking): binding 8 (16 bytes) / 9 (512 bytes) uniform-buffer writes noted for their set.
void OnUpdateDescriptorSets(uint32_t writeCount, const VkWriteDescriptorSet* writes);
// vkcore::NoteFrameUpdate (stereo.cpp RecordLayout, the game thread, inside stereo's state lock): the newest frame update's number --
// one atomic store, nothing else.
void NoteFrameUpdate(unsigned long long seq);

// ---- vkhudcap.cpp (2026-12-31, VULKAN HUD CAPTURE; user: "Port it") ----
// A binding-9 soft-mask block (its CPU address) STEP B moved in place this frame: true + the move (dx, dy in pixels) written into it
// (z -= x dx + y dy on rows 0-15) -- the capture, reading the block at vkEndCommandBuffer, adds it back before its own remap. False:
// not moved this frame (the rows are the game's). Any thread (g_setMutex).
bool BlockShift(uintptr_t rowsAt, float* dx, float* dy);

// ---- vkhost.cpp ----
// The present thread, right after hooks::VulkanFrameBegin: the frame boundary (the eye check against the presented stamp, the
// per-frame maps cleared, the constant ring's pointer read), Tracking for the frames recorded next, the logs and the dashboard note.
// width / height: the game's swapchain extent.
void Frame(const vr::FrameStamp& stamp, uint32_t width, uint32_t height);

// ---- aermark.cpp (any thread) ----
// Every detour this needs is on (SetReady): the marker fix may hook the widget in AER.
bool Ready();
// The shift is on for the newest frame update and a HUD pass was shifted in the last 500 ms (hudeye::AerShifting's role).
bool AerShifting();
// The drone part of the shift in NDC (x right, y up) for the newest frame update -- computed on demand, 0 outside the drone view.
void DroneShiftNdc(float out[2]);

} // namespace bpvr::vkhudeye
