#pragma once
// RENDER SIZE (rendersize.cpp): the size the game really renders the scene at -- its G-buffer -- logged whenever it
// changes, so "Game supersampling" and "Render scale" can be checked against what the engine does with them.

struct ID3D11Device;
struct ID3D11DeviceContext;

namespace bpvr::rendersize {

// At hook install, with a dummy device: hooks OMSetRenderTargets on the immediate and the deferred contexts' code.
void Install(ID3D11Device* device, ID3D11DeviceContext* immediate);

// Present thread, with the back buffer's size: logs the G-buffer size when it has changed (event level).
void OnPresent(unsigned backBufferWidth, unsigned backBufferHeight);

} // namespace bpvr::rendersize
