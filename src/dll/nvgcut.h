#pragma once
// NVG LENS CUT (nvgcut.cpp, 2026-12-11): real holes at the lenses in the goggles' own draws, inside the game's render.
// The goggles' mesh parts (learnt: culltrace.cpp) are moved out of the game's GPU-written indirect draw arguments by a
// compute pass (shaders/nvg_cut.hlsl SlotsCS) and drawn again from our own arguments with a stencil test that rejects a
// lens circle, written into the eye's depth-stencil just before. v3: the circle lives in a per-context scope (written at
// the context's first cut draw, cleared before it changes or clears its depth target or ends its command list), other
// draws in the scope get our bit masked out of their stencil state, and the GPU picks the eye (its count of eye-target
// clears this frame).

#include <d3d11.h>

#include <array>
#include <cstdint>
#include <vector>

namespace bpvr::nvgcut {

using IndirectFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Buffer*, UINT);
using DrawFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT);

// The args buffers the goggles' parts were learnt in (culltrace.cpp).
void SetArgsBuffers(void* a, void* b);
// Cut on, parts known, args buffers known.
bool Active();
bool IsCutBuffer(ID3D11Buffer* args);
// Any Dispatch on a context (culltrace.cpp's hook): its next cut draw re-runs the slot pass.
void OnDispatch(ID3D11DeviceContext* c);
// In place of a game DrawIndexedInstancedIndirect from a cut buffer (hudeye.cpp): the slot pass if needed, the lens
// circle (once per scope), the game's draw, our draw of the goggles with the stencil test. aerEye: the
// alternating-eye frame's eye, -1 with two views.
// around (optional; GLASS NEAR THE EYE, 2026-12-24, live: "using night vision broke the connection" -- with goggles worn every gear
// draw came through here and glass was never applied): called with phase 0 right before the game's own draw and phase 1 right after
// it (not around our goggles' slots draw), on this context, with `state`.
using AroundFn = void (*)(ID3D11DeviceContext* c, int phase, void* state);
void Draw(ID3D11DeviceContext* c, ID3D11Buffer* args, UINT offset, IndirectFn original, int aerEye, AroundFn around = nullptr,
          void* state = nullptr);
// Before a ClearDepthStencilView (culltrace.cpp): the scope's circle ends; an eye target's clear ticks the GPU's view count.
void OnClearDsv(ID3D11DeviceContext* c, ID3D11DepthStencilView* dsv, UINT flags);
// Before OMSetRenderTargets(AndUnorderedAccessViews) (rendersize.cpp, hudeye.cpp): a new depth target ends the scope.
void OnSetTargets(ID3D11DeviceContext* c, ID3D11DepthStencilView* dsv);
// Before FinishCommandList / ExecuteCommandList / ClearState (hudeye.cpp): the scope ends; the next list re-runs the slot pass.
void OnFinish(ID3D11DeviceContext* c);
void OnExecute(ID3D11DeviceContext* c);
void OnClearState(ID3D11DeviceContext* c);
// Around every other draw (hudeye.cpp): inside a scope, a stencil state touching our bit runs with that bit masked out.
struct OtherDraw
{
    ID3D11DepthStencilState* game = nullptr;
    UINT ref = 0;
};
OtherDraw BeforeOtherDraw(ID3D11DeviceContext* c);
void AfterOtherDraw(ID3D11DeviceContext* c, const OtherDraw& t);
// Present thread.
// (stale parts, 2026-12-11) No goggle slot moved for 1.5 s while the cut is on; the last read count; a snapshot of the
// args slots {index count, start index} of the next views drawn (Present thread: TakeSnapshot true once read).
// NV ONLY THROUGH THE LENSES: the lighting pass split -- normal outside the lens circles, the bound NV / thermal shader
// inside; false = not split (the caller draws as usual).
// (outside / inside: the shaders drawn around / inside the circles; nullptr = the bound one)
bool LensSplitDraw(ID3D11DeviceContext* c, ID3D11PixelShader* outside, ID3D11PixelShader* inside, UINT count, UINT start, DrawFn original, int aerEye);
bool Stale();
int LastMoved();
void RequestSnapshot();
bool TakeSnapshot(std::vector<std::array<uint32_t, 2>>* out);
void Frame();

} // namespace bpvr::nvgcut
