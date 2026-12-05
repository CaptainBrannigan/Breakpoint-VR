#pragma once
// HUD PER EYE (hudeye.cpp, 2026-12-04). In stereo both engine views draw the same HUD layout, each centred in its half of
// the back buffer. With the headset's off-centre eye frustums (Quest 3: left -1.376 .. 0.839) that centre is 0.27 tan
// outward of each eye's axis, so the HUD sat beyond infinity. The HUD's draws are moved per eye at the d3d11 level: the
// viewport (and scissor) of every HUD draw on the back buffer is shifted so the HUD's centre lands where a point
// straight ahead at the HUD distance projects in that eye, plus the HUD offsets. System-DLL hooks only (d3d11.dll's
// context code), no game code touched.

#include <cstdint>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Resource;
struct ID3D11RenderTargetView;

namespace bpvr::hudeye {

// At hook install, with a dummy device: hooks the viewport / scissor / shader / draw calls on both kinds of context code.
void Install(ID3D11Device* device, ID3D11DeviceContext* immediate);
// rendersize.cpp's OMSetRenderTargets detours (both kinds of context): the bound targets.
void OnSetTargets(ID3D11DeviceContext* c, int kind, unsigned count, ID3D11RenderTargetView* const* views);
// Present thread, every frame: the back buffer (no reference kept) and its size; works out this frame's shift.
void OnPresent(ID3D11Resource* backBuffer, unsigned width, unsigned height);
// HudScaleFrame (game.cpp): the in-game HUD is up (no menu page, no back menu, the HUD manager shows it).
void SetHudInGame(bool on);

} // namespace bpvr::hudeye
