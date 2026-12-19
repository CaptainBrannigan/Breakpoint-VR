#pragma once
// DXBC SHADER BYTECODE READING (dxbc.cpp, 2026-12-18). Read-only helpers over the bytecode the game hands to
// CreatePixelShader (nvg.cpp's hook; the scan below also CreateVertexShader / CreateComputeShader): the program chunk's token
// stream walked instruction by instruction, for
//  - VRS: ALPHA-TESTED AT FULL RATE (vrs.cpp): which pixel shaders discard or write depth / coverage -- coarse shading
//    evaluates those once per 2x2 / 4x4 block, so alpha-tested foliage turns into screen-fixed blocks;
//  - TAA HISTORY IN MOTION (nvg.cpp): where the TAA's 0.025 motion literal sits, to patch a copy of the shader;
//  - PREVIOUS-CAMERA SHADER SCAN (nvg.cpp, 2026-12-18; diagnostic D of the AER same-eye motion vectors build): which vertex,
//    pixel and compute shaders read given rows of a constant buffer (cb_g_Pass's previous camera), and whether a vertex
//    shader passes those values on in a TEXCOORD (or SV_Position) output.
// Every read is bounds-checked against the given size (and run under a fault guard): a malformed container is "not
// parsed", never a crash.

#include <cstddef>
#include <cstdint>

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

} // namespace bpvr::dxbc
