#pragma once
// SUN TILES (suntiles.cpp): the game's sun-lighting tile classification constants (cb_g_TileClassificationConsts),
// caught as the game writes them, logged against the eye actually rendered, and -- with kSunTileFix -- their tile
// frustum offset corrected to that eye's off-centre frustum (the mode-2 shadow box and light leak).

#include <d3d11.h>

namespace bpvr::suntiles {

// At hook install, with a dummy device: hooks Unmap and UpdateSubresource (and Map where the deferred contexts' code
// differs from the immediate's; the immediate code's Map is readback.cpp's, which calls AfterMap).
void Install(ID3D11Device* device, ID3D11DeviceContext* immediate);

// From every Map detour, after the original: remembers a WRITE_DISCARD map of a candidate constant buffer.
void AfterMap(ID3D11Resource* res, D3D11_MAP type, HRESULT hr, const D3D11_MAPPED_SUBRESOURCE* out);

// Present thread: the log line every 10 s.
void OnPresent();

} // namespace bpvr::suntiles
