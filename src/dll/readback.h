#pragma once
// GPU READBACKS (readback.cpp): the AER pop-in fix. The game reads some GPU results back with Map(READ,
// DO_NOT_WAIT); while kWaitForGpuReadbacks is on, those Maps wait for the GPU instead of coming back "still drawing".

struct ID3D11DeviceContext;
struct ID3D11Resource;
struct D3D11_BOX;

namespace bpvr::readback {

// At hook install, with a dummy device's immediate context: hooks Map (its code is d3d11's, shared with the game's).
void Install(ID3D11DeviceContext* immediate);

// Present thread: a detail-level line every 60 s (how many readbacks waited, and for how long). Also runs the REFRESH
// TERRAIN TILES button (settings.h) when it was pressed.
// (TERRAIN TILE COUNTERS IN VULKAN, 2026-12-30: GRB_vulkan.exe calls it from hooks.cpp VulkanFrameBegin -- the vkQueuePresentKHR
// detour's thread, inside the game's queue lock; the button's row stays hidden there until the user OKs its byte write.)
void OnPresent();

// TERRAIN TILE COUNTERS (readback.cpp, 2026-12-14 evening): Present thread, every frame while VR is connected (stereo =
// stereo runs this frame). Read-only: samples the terrain virtual texture's request / tile counters, and every 5 s while
// stereo runs (and the 3 windows after it stops) logs them with the VT readback Maps counted in the Map hook.
// Also the TERRAIN READBACK HOLD's per-frame state (on in two-view stereo only), its dashboard note and its one-session trace.
// (TERRAIN TILE COUNTERS IN VULKAN, 2026-12-30: also from VulkanFrameBegin after the stamp -- the counters and their 5 s line only,
// "(Vulkan; ...)": no Map counters, no hold, no trace, no hold note there; the VT's reads can't fail in that exe.)
void TerrainFrame(bool stereo);

// TERRAIN READBACK HOLD (readback.cpp, settings::kTerrainReadbackHold, 2026-12-15): called first in the copy hooks
// (culltrace.cpp CopySubresourceRegion / CopyResource, immediate and deferred contexts, any thread). True = the copy is
// held back (a terrain readback slot the game hasn't read yet): the caller returns without calling the original.
// whole = CopyResource (offsets and box unused). D3D calls only.
bool HoldVtCopy(ID3D11DeviceContext* c, ID3D11Resource* dst, unsigned dstSub, unsigned x, unsigned y, unsigned z, ID3D11Resource* src,
                unsigned srcSub, const D3D11_BOX* box, bool whole);

} // namespace bpvr::readback
