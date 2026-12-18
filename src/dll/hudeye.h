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
bool GameReticleDrawn(); // RETICLE LAYER: the game composited its reticle layer in the last 0.4 s (its ADS is on)
// AER WORLD MARKERS (aermark.cpp, 2026-12-17): the HUD per eye is shifting the HUD's draws in alternating eye this frame (on,
// AER, a UI target known) -- the HUD offsets (settings) are part of that shift. Any thread.
bool AerShifting();
// DEPTH OF FIELD IN SCENES (2026-12-17): the game's bokeh DoF's last pass was replaced by the sharp scene (or skipped) in the
// last 2 s -- postfx.cpp's "1st person + scenes: depth blur" note.
bool RecentBokehReplaced();
void RequestReticleHash(uintptr_t view); // RETICLE CHECKSUM: hash this view's pixels (at a coming Present)
uint64_t ReticleHash(uintptr_t view);    // RETICLE CHECKSUM: its hash, 0 = not yet, 1 = empty / unreadable
void ForgetReticleHash(uintptr_t view);  // RETICLE CHECKSUM: its result dropped (the view is being let go)
uintptr_t SrvVtable(); // the D3D11 shader-resource-view vtable (from the first view the game binds)

} // namespace bpvr::hudeye
