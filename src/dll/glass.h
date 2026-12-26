#pragma once
// GLASS NEAR THE EYE (glass.cpp, 2026-12-24; untested in game). User: "Also try to see if you can narrow down the glass shader
// for things like the optics, sunglasses, etc. If we can either hide that pass or make it more transparent we don't have to
// worry about hiding the optic mesh to see through its".
// The game's glass (optic lenses, eyewear, visors, windows) is drawn by stripped forward material pixel shaders: outputs exactly
// SV_Target0 (or SV_Target0 + SV_Target1), an SV_Position input whose .w is the pixel's linear view depth (dxbc.h ReadGlass).
// Each one the game makes is noted (bytecode kept); while settings::kGlassNearMode is set, a draw with one is made with a
// patched copy -- Hidden: pixels nearer than settings::kGlassNearDist discarded; Faded: their colour / alpha scaled to
// kGlassNearFadePct (a colour second target lerped toward clear) -- bound for that draw only, the game's shader put back right
// after. Copies are made lazily, on a worker thread, through the ORIGINAL CreatePixelShader (no new game calls; D3D only).
// "Player gear" (settings::kGlassScope 0) = the draw's vertex shader is a character one (reads cb_g_Pass row 81,
// m_CharacterExtendedNearClipDistance -- the characters' near clip).

#include <cstddef>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11PixelShader;
struct ID3D11VertexShader;
struct ID3D11ClassLinkage;

namespace bpvr::glass {

using CreatePsFn = long(__stdcall*)(ID3D11Device*, const void*, size_t, ID3D11ClassLinkage*, ID3D11PixelShader**);

// nvg.cpp HookedCreatePixelShader, every pixel shader the game makes (after the original): a glass candidate is kept (its
// bytecode copied), any other shader at that address forgotten. create = the ORIGINAL CreatePixelShader (the copies are made
// with it, never through the hook).
void NotePixelShader(ID3D11Device* device, const void* code, size_t size, ID3D11PixelShader* ps, CreatePsFn create);
// nvg.cpp HookedCreateVertexShader: the character vertex shaders flagged by address.
void NoteVertexShader(const void* code, size_t size, ID3D11VertexShader* vs);
// hudeye.cpp's draw detours (DrawIndexed 'I', DrawIndexedInstanced 'i', DrawIndexedInstancedIndirect 'X'), any thread, right
// before the game's draw: the copy to bind for this draw in place of the context's pixel shader ps (vs = its vertex shader),
// null = draw the game's. One int test while the setting is off. The caller binds it with the original PSSetShader and binds
// ps back after the draw.
ID3D11PixelShader* ForDraw(ID3D11DeviceContext* c, void* vs, void* ps, char kind);
// hudeye.cpp: a draw on the NVG lens cut's own path with a candidate (left as the game's; counted).
void NoteSkippedNvgDraw(void* ps);
// (2026-12-24, THERMAL: COOL YOUR OWN BODY -- thermalown.cpp's "Characters only") vs is a character vertex shader (reads
// cb_g_Pass row 81, noted at its creation whatever the glass setting). Any thread, lock-free.
bool IsCharacterVs(void* vs);
void Frame(); // at Present: the 5 s log, the dashboard note

} // namespace bpvr::glass
