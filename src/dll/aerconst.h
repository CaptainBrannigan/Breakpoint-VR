#pragma once
// AER CONSTANTS AND TEMPORAL PASSES (aerconst.cpp, 2026-12-17; user: "some shaders seem to ghost a bit on head movement. I'd
// like to ensure all shaders are compatible with AER"; plan wf5 aerTemp phases A and B with its check).
//  - A1 TEMPORAL PASS CENSUS: the engine shaders that keep a history or reproject (TAA, bent normals, SSR, water
//    reflections, screen-space shadows, GI, god rays, fog, occlusion reprojection, motion blur, exposure) fingerprinted from
//    the shader container file and counted at every bind -- which of them run at the user's settings.
//  - A3 PASS / FRAME CONSTANTS: the game's cb_g_Pass uploads of the main view (recognised by the double m_EyePositionPrecise
//    against the views' positions this mod wrote), whether their previous-frame matrices are the last frame's (the other
//    eye's in AER); cb_g_Frame's fog and AA jitter; the TAA constants' motion-vector depth threshold.
//  - B1 / B3 (AER only, dashboard "Alternating eye (AER)", off by default): the TAA ignores motion vectors
//    (cb_g_TemporalAA_Constants MaxViewDepthParams.x = 0), the bent-normal AO keeps no history (cb_BentNormal
//    UseTemporalFilter = 0). Off: nothing is written.
// Only D3D-level data: constant buffer contents on their way to the GPU (suntiles.cpp's Map / Unmap / UpdateSubresource
// hooks) and the shaders' bytecode checksums. No game code is called or changed.

#include <cstddef>
#include <cstdint>

namespace bpvr::aerconst {

// nvg.cpp TakePrintsFromFile, while the shader container file is mapped: the census passes' ids and sizes from its exports.
void ReadNames(const unsigned char* base);
// Every CreatePixelShader / CreateComputeShader with an object (nvg.cpp): a census pass's object noted (an address reused by
// another shader forgotten).
void OnShaderMade(const void* code, size_t size, void* shader);
// Every PSSetShader (hudeye.cpp) and CSSetShader (culltrace.cpp), any thread: a census pass bound.
void OnShaderBound(void* shader);
// suntiles.cpp's upload hooks: whether a constant buffer of this size is watched here.
bool Watches(unsigned byteWidth);
// The data of a watched constant buffer before it reaches the GPU (Unmap of a WRITE_DISCARD map, or UpdateSubresource's
// copy): recognised, logged, and changed in place by the AER tests when they are on.
void OnUpload(unsigned byteWidth, void* data);
// Game thread, right after the stereo frame's UpdateMatrices (stereo.cpp): the views' positions this frame (main; the second
// view in two-view), for recognising the main view's pass constants on the render threads.
void NoteViews(uintptr_t mainView, uintptr_t secondView, bool aer, int eye);
// Present thread (suntiles::OnPresent): the census, the samples, the 10 s counts and the dashboard notes.
void OnPresent();

} // namespace bpvr::aerconst
