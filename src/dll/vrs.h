#pragma once
// VARIABLE-RATE SHADING (vrs.cpp, 2026-12-14; user: "add the variable rate shader as a toggle feature to see if it adds
// performance"). NVIDIA's DX11 variable pixel shading rate (NVAPI, Turing and newer) on the game's G-buffer pass only:
// full rate in the middle of each eye, 2x2 then 4x4 towards the edges (settings::kVrs, kVrsFullPct, kVrsHalfPct).
// (2026-12-17) In AER each eye's surface is centred on that eye's own axis, its rings at the same angles as in two views.

#include <cstddef>

struct ID3D11DeviceContext;
struct ID3D11RenderTargetView;
struct ID3D11PixelShader;

namespace bpvr::vrs {

// Every render target change (rendersize.cpp OMSetRenderTargets, hudeye.cpp OMSetRenderTargetsAndUnorderedAccessViews):
// the G-buffer pass gets the shading rate surface, any other pass after it on that context gets it taken off.
void OnSetTargets(ID3D11DeviceContext* c, unsigned count, ID3D11RenderTargetView* const* views);
bool IsGBufferTargets(unsigned count, ID3D11RenderTargetView* const* views); // (the game's G-buffer bound)
// Before FinishCommandList / ClearState on a context (hudeye.cpp): off, so it never reaches a later pass or list.
void OnEndOfList(ID3D11DeviceContext* c);
// Present thread, once a frame: the dashboard note and the 10 s log.
void Frame();
// VRS: ALPHA-TESTED AT FULL RATE (2026-12-18; settings::kVrsFullRateDiscard). Coarse shading runs a pixel shader once per
// 2x2 / 4x4 block, so a shader that discards (alpha-tested foliage, dither fades) or writes depth / coverage cuts whole
// blocks: screen-fixed stair-steps bigger than the TAA's 3x3 clamp window, which crawl in motion.
//  - NoteShader: every pixel shader made (nvg.cpp's CreatePixelShader hook, and the mod's own copies made past it): its
//    bytecode read (dxbc.cpp) and the object flagged or un-flagged (a reused address is re-judged before it can be bound).
//  - OnPixelShader: every PSSetShader (hudeye.cpp, any context; the game's shader, before any swap): on a context whose
//    G-buffer pass has the shading-rate surface on, the viewport's variable rate off for a flagged shader and back on for
//    the others -- NVAPI only when the wanted state changes on that context.
void NoteShader(const void* code, size_t size, ID3D11PixelShader* ps);
void OnPixelShader(ID3D11DeviceContext* c, ID3D11PixelShader* ps);

} // namespace bpvr::vrs
