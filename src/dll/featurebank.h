#pragma once
// PER-VIEW FEATURE BANKS (2026-12-30; settings::kScopeRenderFeatureBanks, dashboard "Scope render: keep per-view feature buffers
// (experimental)", OFF by default; FUNCTION_MAP "Per-view feature banks"). The render-target churn the scope view causes -- the reason
// for the memory recycling (vkcore.cpp, user: "try recycling") and the DX11 texture recycling (texrecycle.cpp, user: "Build texture
// recycling for DX11 now?" -- "Yes, build it") -- removed at its source. Static research: research_pool.md's DESIGN (A-G) with the
// review's corrections, the facts re-checked in both exes by disassembly on 2026-12-30.
// THE CHURN: about 8 single-slot "Ensure" caches shared by every view keep ONE set of render targets each and compare its size with the
// view being set up (R+0x598 / +0x59C); a different size destroys and re-creates it at once. With the scope view (512 px) and the eye
// view (~2900 x 3104) alternating, every rendered scope frame rebuilds ~24 images twice (census 2: main set img#27145-27170, scope set
// img#27119-27144; DX11: 40 render / depth / UAV targets per scope render). Owners (the same object offsets in both exes):
//   S = [GRB.exe+59B8158 / vk+6233AE8] (the ocean renderer's view targets): [0x00, 0x60) and [0xD8, 0x100);
//   L = [R+0xB30 / R+0xBB8] (the light tiles): [0x28, 0x50);
//   C = [R+0xBF8 / R+0xC78] (GfxVolumetricFogRenderer, the froxels): dims [0x08, 0x14), textures [0x48, 0x68);
//   P = [GRB.exe+5A4F290 / vk+62DBB30 + 0x18] (the low-resolution particles' holder): [0x00, 0x10).
// THE FIX: one bank of those bytes per view role (the scope view's scene renderer, scoperender::SceneRenderer(), against everything
// else), switched where each view's Ensures begin: the render path R's vtable slot 21 (+0xA8; GRB.exe+6C8E50 / vk+707D70), called by
// RenderStartTask (GRB.exe+71CCF0 / vk+75D670) with (R, the view's scene renderer, ..) after R+0x598 is set and before every Ensure --
// NOT slot 6 (the per-view loop: dead in the per-frame job graph both exes run). A heap COPY of R's vtable (InstallO3Vtable's way; the
// game's image is never written) whose slot 21 is ours: on a role change it SAVES the outgoing role's live bytes into its bank and LOADS
// the incoming role's (zeros when it has none: every Ensure takes its null path, the engine's own first-frame state), then forwards the
// engine's own call. Only heap objects are written, never the image statics that hold S and P. No new game call.
// PHASE 0 (log only, whenever the setting is on): counters on R slots 5, 6, 9, 17 (thunks of ours: count + return-address samples) and
// 21 (exact return-address tally), one frame's scene-renderer sequence, the engine's own rebuilds between two slot-21 calls per owner,
// and a creation-stack tally of the images made while the scope output is live (the owners of the rebuilt images no bank covers yet).
// Both hosts (HostAddr; R's two field offsets per host). Built and tested offline only -- untested in game.

#include <cstdint>

namespace bpvr::featurebank {

// Present thread, once a present (hooks.cpp OnPresent in GRB.exe, inside its device block -- deviceId = the game's ID3D11Device;
// vkcore.cpp OnPresent in GRB_vulkan.exe -- deviceId = the game's VkDevice; 0 = not known): the setting -> the install (once the render
// path's table checks out) or the uninstall request (done by our slot 21 itself at its next call with the main bank live); the
// creation tally's gate; the 10 s lines; the dashboard note.
void Frame(uintptr_t deviceId);

// Any thread: the game made an image (vkcore.cpp HCreateImage after the real call succeeded; hooks.cpp CountCreateTexture2D for the
// DX11 render / depth / UAV targets). While the setting is on and the scope output live: its creation stack tallied by the first
// two frames inside the render range past the engine's own texture creation (review round: in DX11 that creation chain sat inside
// the old range and hid every owner). Otherwise one relaxed load.
void NoteCreation(uint32_t width, uint32_t height, uint32_t depthOrLayers, uint32_t format, uint32_t usage);

} // namespace bpvr::featurebank
