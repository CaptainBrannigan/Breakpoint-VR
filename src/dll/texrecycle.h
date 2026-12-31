#pragma once
// DX11 TEXTURE RECYCLING WHILE THE SCOPE VIEW RUNS (2026-12-30; user: "Build texture recycling for DX11 now?" -- "Yes, build it").
// With our scope output live the engine's size-keyed render-target pool recreates both views' targets every frame (live: ~12,000-13,000
// render / depth / UAV targets per 10 s while aiming, ~0 otherwise -- the texture churn line). While recycling is on (the scope output
// live, then 3 s), each such target the game makes gets one extra reference of ours; a later CreateTexture2D with the identical
// description is handed a kept texture whose only reference left is ours (the game, its views and the pipeline let it go -- D3D11's
// views and bindings hold the resource), instead of a new one. When recycling stops every reference of ours is let go.
// nvg.cpp's CreateTexture2D detour calls Take / Note; stereo.cpp's frame update SetWanted; hooks.cpp's Present Frame.

struct ID3D11Texture2D;
struct D3D11_TEXTURE2D_DESC;
struct D3D11_SUBRESOURCE_DATA;

namespace bpvr::texrecycle {

// Game thread, each frame update: the scope output is live (recycling stays on 3 s after the last true).
void SetWanted(bool on);
bool Active();
// The detour, before the real call: true = *out is a kept texture (AddRef'd for the caller).
bool Take(const D3D11_TEXTURE2D_DESC* desc, const D3D11_SUBRESOURCE_DATA* init, ID3D11Texture2D** out);
// The detour, after a real call that succeeded: a target worth keeping gets our reference.
void Note(const D3D11_TEXTURE2D_DESC* desc, const D3D11_SUBRESOURCE_DATA* init, ID3D11Texture2D* tex);
// Present: off -> every reference of ours let go; a line every 10 s while anything happened.
void Frame();

} // namespace bpvr::texrecycle
