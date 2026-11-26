#pragma once
// GPU OCCLUSION SWITCH (cull.cpp): while stereo runs with kGpuOcclusion off, the game's GPU culling shaders that test
// against the Hi-Z depth buffer are swapped for their no-occlusion twins in its shader table.

namespace bpvr::cull {

// Game thread, every stereo frame: finds the shader table once (background scan), applies kGpuOcclusion.
void OnStereoFrame();

// Game thread, when stereo stops: the game's own culling shaders back.
void Restore();

} // namespace bpvr::cull
