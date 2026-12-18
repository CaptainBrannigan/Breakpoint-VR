#pragma once
// VARIABLE-RATE SHADING (vrs.cpp, 2026-12-14; user: "add the variable rate shader as a toggle feature to see if it adds
// performance"). NVIDIA's DX11 variable pixel shading rate (NVAPI, Turing and newer) on the game's G-buffer pass only:
// full rate in the middle of each eye, 2x2 then 4x4 towards the edges (settings::kVrs, kVrsFullPct, kVrsHalfPct).
// (2026-12-17) In AER each eye's surface is centred on that eye's own axis, its rings at the same angles as in two views.

struct ID3D11DeviceContext;
struct ID3D11RenderTargetView;

namespace bpvr::vrs {

// Every render target change (rendersize.cpp OMSetRenderTargets, hudeye.cpp OMSetRenderTargetsAndUnorderedAccessViews):
// the G-buffer pass gets the shading rate surface, any other pass after it on that context gets it taken off.
void OnSetTargets(ID3D11DeviceContext* c, unsigned count, ID3D11RenderTargetView* const* views);
bool IsGBufferTargets(unsigned count, ID3D11RenderTargetView* const* views); // (the game's G-buffer bound)
// Before FinishCommandList / ClearState on a context (hudeye.cpp): off, so it never reaches a later pass or list.
void OnEndOfList(ID3D11DeviceContext* c);
// Present thread, once a frame: the dashboard note and the 10 s log.
void Frame();

} // namespace bpvr::vrs
