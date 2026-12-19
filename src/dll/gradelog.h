#pragma once
// COLOUR AND GRAIN LOG (gradelog.cpp, 2026-12-17; user: the image "feels muddy", find what lowers clarity). Read only: every
// 5 s the constants of two game passes are copied on the GPU as the game draws them and logged at Present once read back --
// - the tone map (HDRLighting*, cb5 cb_g_HDR, 224 bytes): the vignette strength (m_CameraParams.x), the colour LUT blend,
//   the colour controls after the tone curve (m_ColorParams: offset, saturation, contrast, gamma) and vibrance;
// - the game's sharpening (SharpenCS* / CAS_FILTER compute, cb5 cb_g_Sharpen, 112 bytes): its strength, the saturation it
//   applies (m_Params.z) and its frame-seeded noise terms.
// A line when the values change, and every 60 s. Nothing is written to the game.

struct ID3D11DeviceContext;
struct IDXGISwapChain;

namespace bpvr::gradelog {

// A lighting pass draw (nvg.cpp OnLightingDraw, any thread): the tone map's constants copied if a capture is due.
// variant = nvg's lighting variant index, name its shader's name, scene = a normal scene variant (not NV / thermal / gamma).
void OnLightingDraw(ID3D11DeviceContext* c, int variant, const char* name, bool scene);

// Every compute Dispatch / DispatchIndirect (culltrace.cpp's hooks, any thread): the sharpening's constants copied if a
// capture is due and the bound compute shader is one of the game's sharpening shaders. Costs one atomic load otherwise.
void OnDispatch(ID3D11DeviceContext* c);

// Present (hooks.cpp): arms the captures, reads finished copies back, logs.
void Frame(IDXGISwapChain* swapChain);

} // namespace bpvr::gradelog
