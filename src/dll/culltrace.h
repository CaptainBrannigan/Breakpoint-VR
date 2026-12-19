#pragma once
// CULLING TRACE (culltrace.cpp, 2026-12-11): what the game's GPU culling reads, and which CPU uploads change when the
// goggles are hidden. The indirect draw arguments are written by compute shaders on the GPU (12:20 log: every args
// buffer is a UAV + DRAWINDIRECT_ARGS, no CPU access), so the NVG draws can't be told apart at the draw call. The CPU
// still uploads the object / draw records the culling reads: this finds the compute dispatches that write an args
// buffer (their shader, inputs, constants) and diffs every upload (Map WRITE_DISCARD / UpdateSubresource) over frames
// with the goggles shown, hidden (settings::gNvgForceHide) and shown again. Output: bpvr_culltrace.txt + log lines.

#include <d3d11.h>

namespace bpvr::culltrace {

// At hook install, with the game's device / immediate context: CS bindings, Dispatch, the buffer copies.
void Install(ID3D11Device* device, ID3D11DeviceContext* immediate);
// OWN COPIES (2026-12-17): true around a CopyResource the mod issues itself on a game context (gradelog.cpp) -- this
// thread's next copies go straight to D3D, past the terrain readback hold and the trace. Set back to false after.
void SetOwnCopy(bool on);

// From the Map / Unmap / UpdateSubresource detours (suntiles.cpp, readback.cpp): cheap unless a trace is running.
void AfterMap(ID3D11Resource* res, D3D11_MAP type, HRESULT hr, const D3D11_MAPPED_SUBRESOURCE* out);
void BeforeUnmap(ID3D11Resource* res);
void BeforeUpdate(ID3D11Resource* dst, const D3D11_BOX* box, const void* src);
// v2: every DrawIndexedInstancedIndirect (hudeye.cpp): which args slots each frame drew; NVG part learning copies its slot.
void OnIndirectDraw(ID3D11DeviceContext* c, void* args, unsigned offset);

// Present thread: the dashboard button, the frame steps, the result.
void Frame();
// NVG PART LEARNING: a d-pad right press (nvg.cpp) -- learn the current NVG's parts a moment later, if needed.
void RequestLearn(unsigned long long atTick);

} // namespace bpvr::culltrace
