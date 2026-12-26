#pragma once
// THERMAL: COOL YOUR OWN BODY (thermalown.cpp, 2026-12-24; untested in game). User: "Thermal: the player's own heat glow ... go
// ahead". In thermal the player's own arms, gun and gear glow right in front of the eyes. Heat is written into the G-buffer's
// albedo red by the material pixel shaders through one `movc o0.xyz, cb1[82].zzzz, rHeat, rAlbedo` each (dxbc.h ReadThermalOwn);
// heat is per material, so the handle is the pixel's depth. Each such shader the game makes is noted (bytecode kept); while
// real thermal is on (nvg::ThermalOn -- the game's own thermal lighting pass ran; not the faked lens-only one), in first person,
// with settings::kThermalOwnCool, a draw with one is made with a patched copy (dxbc::MakeThermalOwnCopy: heat scaled to
// kThermalOwnKeepPct within kThermalOwnDist of the eye, a 0.25 m soft edge beyond) bound for that draw only, the game's shader
// put back right after (hudeye.cpp, chained with GLASS NEAR THE EYE's swap: a shader is never both). Scope "Characters only"
// (kThermalOwnScope 0): only draws whose vertex shader is a character one (glass::IsCharacterVs). Copies are made lazily on a
// worker thread through the ORIGINAL CreatePixelShader (no new game calls; D3D only, no game memory written).

#include "glass.h"

#include <cstddef>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11PixelShader;

namespace bpvr::thermalown {

using CreatePsFn = glass::CreatePsFn;

// nvg.cpp HookedCreatePixelShader, every pixel shader the game makes (after the original): a G-buffer shader with a heat movc is
// kept (its bytecode copied), any other shader at that address forgotten. create = the ORIGINAL CreatePixelShader.
void NotePixelShader(ID3D11Device* device, const void* code, size_t size, ID3D11PixelShader* ps, CreatePsFn create);
// True while copies are swapped in this frame (setting on, real thermal on, first person; set at Present). One atomic load.
bool Active();
// hudeye.cpp's draw detours ('I' DrawIndexed, 'i' DrawIndexedInstanced, 'X' DrawIndexedInstancedIndirect / the NVG lens cut's
// draw), any thread, right before the game's draw: the copy to bind in place of the context's pixel shader ps (vs = its vertex
// shader), null = draw the game's. The caller binds it with the original PSSetShader and binds ps back after the draw.
ID3D11PixelShader* ForDraw(ID3D11DeviceContext* c, void* vs, void* ps, char kind);
void Frame(); // at Present: the active state, the 5 s log, the dashboard note

} // namespace bpvr::thermalown
