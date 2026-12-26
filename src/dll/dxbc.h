#pragma once
// DXBC SHADER BYTECODE READING (dxbc.cpp, 2026-12-18). Read-only helpers over the bytecode the game hands to
// CreatePixelShader (nvg.cpp's hook; the scan below also CreateVertexShader / CreateComputeShader): the program chunk's token
// stream walked instruction by instruction, for
//  - VRS: ALPHA-TESTED AT FULL RATE (vrs.cpp): which pixel shaders discard or write depth / coverage -- coarse shading
//    evaluates those once per 2x2 / 4x4 block, so alpha-tested foliage turns into screen-fixed blocks;
//  - TAA HISTORY IN MOTION (nvg.cpp): where the TAA's 0.025 motion literal sits, to patch a copy of the shader;
//  - PREVIOUS-CAMERA SHADER SCAN (nvg.cpp, 2026-12-18; diagnostic D of the AER same-eye motion vectors build): which vertex,
//    pixel and compute shaders read given rows of a constant buffer (cb_g_Pass's previous camera), and whether a vertex
//    shader passes those values on in a TEXCOORD (or SV_Position) output; (2026-12-18, "Fix both now") which constant buffer
//    the shader's own reflection binds at that register (CbNameAt).
// Every read is bounds-checked against the given size (and run under a fault guard): a malformed container is "not
// parsed", never a crash.

#include <cstddef>
#include <cstdint>
#include <vector>

namespace bpvr::dxbc {

struct PsFeatures
{
    bool parsed = false;      // the container and its program chunk were read to the end
    bool discard = false;     // a discard_z / discard_nz instruction (HLSL clip / discard: alpha test, dither fades)
    bool depthOut = false;    // writes oDepth / oDepthGE / oDepthLE (SV_Depth*, output signature or dcl_output)
    bool coverageOut = false; // writes oMask (SV_Coverage, output signature or dcl_output)
};
// A pixel shader's features that coarse (variable-rate) shading can't evaluate per pixel.
PsFeatures ReadPsFeatures(const void* code, size_t size);

// Every immediate 32-bit operand value equal to `value` in the program's instructions (declarations and custom data
// skipped): the byte offset of each from the start of the bytecode, at most `cap` written. Returns how many were found,
// or -1 when the container or an instruction's operands couldn't be walked (then nothing is reliable).
int FindImmediate32(const void* code, size_t size, uint32_t value, size_t* offsets, int cap);

// PREVIOUS-CAMERA SHADER SCAN (2026-12-18): the reads of constant buffer `slot`'s rows (16-byte registers) listed in
// rows[0..rowCount) by the program's instructions; with outputs (vertex shaders), also whether a value read from them reaches
// a TEXCOORD / SV_Position output -- a forward walk that follows the values through the temp registers per component (best
// effort: see dxbc.cpp READS CB ROWS).
struct CbRowReads
{
    bool parsed = false;       // the container and every instruction's operands were walked to the end
    int reads = 0;             // operands reading cb<slot> at one of the rows (an immediate row, or a register-indexed array's base)
    int dynamic = 0;           // operands reading cb<slot> at a register-indexed row whose base isn't one of them (rows unknown)
    bool texcoordFrom = false; // (outputs) a TEXCOORD output written from a value read from those rows
    bool positionFrom = false; // (outputs) SV_Position written from one
};
CbRowReads ReadsCbRows(const void* code, size_t size, uint32_t slot, const uint32_t* rows, int rowCount, bool outputs);

// (2026-12-18, user: "Fix both now" -- diagnostic D failed its k = 0 pass on two compute shaders that read cb2's rows, while cb2
// needn't be cb_g_Pass in them) The name of the constant buffer bound at register b<slot>, from the shader's reflection chunk
// (RDEF): 1 = found (written to name, cut to cap - 1, anything unprintable as '?'), 0 = the RDEF binds no constant buffer at
// that register, -1 = no RDEF (stripped) or a malformed one. In SM 4.0-5.0 bytecode (all D3D11 can load) an operand's cb#
// is that register.
int CbNameAt(const void* code, size_t size, uint32_t slot, char* name, size_t cap);

// GLASS NEAR THE EYE (2026-12-24, glass.cpp; user: "Also try to see if you can narrow down the glass shader for things like the
// optics, sunglasses, etc. If we can either hide that pass or make it more transparent we don't have to worry about hiding the
// optic mesh to see through its"). The game's glass has no shader name (every material shader is stripped); it is told by its
// shape: a stripped pixel shader whose outputs are exactly SV_Target0, or SV_Target0 + SV_Target1 (the G-buffer materials write
// 5-6 targets), with an SV_Position input -- whose .w is the pixel's linear view depth (the forward materials' fog takes its
// froxel slice from log(v0.w)). Lit = it declares the clustered lights' t100 or cb12 (the game's own emissive / holo reticles
// are unlit constant-colour translucents).
struct GlassInfo
{
    bool parsed = false;      // the signatures and every instruction's operands were walked
    bool stripped = false;    // no RDEF chunk (forge material shaders; the engine container's shaders keep their reflection)
    bool targetsOk = false;   // output signature = exactly SV_Target0, or SV_Target0 + SV_Target1 (no depth / coverage / other)
    int targets = 0;          // 1 or 2 (with targetsOk)
    int posReg = -1;          // SV_Position's input register (-1: none)
    bool posDeclared = false; // a dcl_input_ps_siv for that register
    bool posW = false;        // ... that declares .w (else the copies widen it)
    bool lit = false;         // declares t100 or cb12
    bool o1Depth = false;     // (two targets) o1 written by an `and` (the depth-type second target: the fade leaves it)
    bool patchable = false;   // the copies can be made (why says why not)
    const char* why = "";
    unsigned o0Mask = 0, o1Mask = 0; // their dcl_output masks
    unsigned temps = 0;       // dcl_temps (0 = none declared)
};
GlassInfo ReadGlass(const void* code, size_t size);
// The patched copy of a glass shader's bytecode (kind 0 = HIDE: `lt r.x, v.w, dist` + `discard_nz r.x` before its first
// instruction; kind 1 = FADE: every o0 / colour-o1 write redirected to new temps, and before every ret
//   f = keep + (1 - keep) * saturate((v.w - dist) / 0.1)    (keep inside dist, the game's 0.1 m further out)
//   o0 = t0 * f;  o1.xyz = lerp(1, t1.xyz, f), o1.w = t1.w  (the colour-type second target: a transmittance, toward clear)
// ; kind 2 = FADE ALPHA (2026-12-24, for a straight-alpha SrcBlend SRC_ALPHA target 0): the same, but o0.xyz = t0.xyz and
// o0.w = t0.w * f -- scaling rgb too would fade the colour by f squared; no o0.w written = no copy; kinds 3 / 4 (2026-12-24,
// review: target 1 blended as target 0) = 1 / 2 with the colour o1 scaled like o0 -- o1 = t1 * f, or o1.w = t1.w * f -- instead
// of lerped toward 1; no colour o1 / no o1.w for 4 = no copy). dist in metres, keep 0..1. The container's chunk sizes / offsets / total rebuilt; its checksum (bytes 4..19) NOT
// recomputed -- the caller does. Read from a buffer the caller owns (no fault guard). false + why = no copy.
bool MakeGlassCopy(const void* code, size_t size, int kind, float dist, float keep, std::vector<uint8_t>* out, const char** why);

// THERMAL: COOL YOUR OWN BODY (2026-12-24, thermalown.cpp; user: "Thermal: the player's own heat glow ... go ahead"). Offline
// (analysis\thermal_*): every material pixel shader writes thermal heat through ONE instruction,
//   movc o0.xyz, cb1[82].zzzz, rH.xyzx, rAlbedo.xyzx      (cb1[82].z = cb_g_Frame m_ThermalVision)
// -- heat is per material (cb3), so the only per-player handle is the pixel's depth. A candidate: a pixel shader writing 5 or 6
// render targets (the G-buffer; disjoint from glass's 1-2) with such a movc -- opcode 0x37 without extended opcode tokens, its
// destination o0 with x in its mask, its first source cb1[82] selecting z (operand token 0x00208AA6 .zzzz or 0x0020802A .z), its
// second source not an immediate (the forward shaders' l(0): nothing to scale).
struct ThermalOwnInfo
{
    bool parsed = false;      // the container and every instruction's length were walked
    int targets = 0;          // distinct o# registers declared by dcl_output
    int sites = 0;            // heat movc instructions (with a non-immediate heat operand)
    int posReg = -1;          // SV_Position's input register (-1: none)
    bool posDeclared = false; // a dcl_input_ps_siv for it (else the copy inserts one, .w)
    bool candidate = false;   // 5-6 targets and at least one site
    bool patchable = false;   // the copy can be made (why says why not)
    const char* why = "";
};
ThermalOwnInfo ReadThermalOwn(const void* code, size_t size);
// The patched copy: before each heat movc
//   mad_sat rF.x, vP.wwww, l(1 / ramp), l(-dist / ramp)
//   mad     rF.x, rF.x, l(1 - keep), l(keep)
//   mov     rT.<the movc's mask>, <its heat operand, as is>
//   mul     rT.x, rT.x, rF.x
// and the movc's heat operand rewritten to rT.xyzw -- heat red scaled by keep + (1 - keep) * saturate((depth - dist) / ramp);
// dcl_temps + 2 (or one inserted), SV_Position's dcl widened to .w (or inserted: linear noperspective), its ISGN rw mask .w set,
// the program length / chunk size / total size / later chunk offsets fixed. The checksum (bytes 4..19) NOT recomputed -- the
// caller does. dist / ramp in metres, keep 0..1. false + why = no copy.
bool MakeThermalOwnCopy(const void* code, size_t size, float dist, float ramp, float keep, std::vector<uint8_t>* out, const char** why);

} // namespace bpvr::dxbc
