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
struct D3D11_BOX;

namespace bpvr::hudeye {

// At hook install, with a dummy device: hooks the viewport / scissor / shader / draw calls on both kinds of context code.
void Install(ID3D11Device* device, ID3D11DeviceContext* immediate);
// rendersize.cpp's OMSetRenderTargets detours (both kinds of context): the bound targets.
void OnSetTargets(ID3D11DeviceContext* c, int kind, unsigned count, ID3D11RenderTargetView* const* views);
// Present thread, every frame: the back buffer (no reference kept) and its size; works out this frame's shift.
void OnPresent(ID3D11Resource* backBuffer, unsigned width, unsigned height);
// HudScaleFrame (game.cpp): the in-game HUD is up (no menu page, no back menu, the HUD manager shows it).
void SetHudInGame(bool on);
bool HudInGame(); // (2026-12-30, HUD PER EYE IN THE VULKAN HOST: vkhudeye.cpp reads it -- HudScaleFrame sets it in both hosts)
bool GameReticleDrawn(); // RETICLE LAYER: the game composited its reticle layer in the last 0.4 s (its ADS is on)
// AER WORLD MARKERS (aermark.cpp, 2026-12-17): the HUD per eye is shifting the HUD's draws in alternating eye this frame (on,
// AER, a UI target known) -- the HUD offsets (settings) are part of that shift. Any thread.
bool AerShifting();
// TRUE AIM (2026-12-24): in the drone / remote camera the per-eye shift also moves the HUD's centre onto the drone camera's forward;
// that part in NDC (x right, y up), 0 outside it (and outside AER). aermark.cpp takes it back out of the world markers. Any thread.
void DroneShiftNdc(float out[2]);
// ROW TRIM (2026-12-18, user: "Trim it next"): with two views trimmed (stereo::RowTrim) the game lays its UI out in the shorter
// view rect, centred there -- about 13 deg low; every draw into the two views' shared UI target is moved up by the frustum's
// vertical off-centre (plus the HUD offsets), whatever "HUD placed per eye" says. True while that shift is on and the UI target
// is known (aermark.cpp then takes the same shift back out of the world markers). Any thread. (2026-12-18, the review: and only
// once a draw in that target has actually been shifted -- not for a stale target after a trim switch, nor one whose draws
// don't fit.)
bool TwoViewShifting();
// DEPTH OF FIELD IN SCENES (2026-12-17): the game's bokeh DoF's last pass was replaced by the sharp scene (or skipped) in the
// last 2 s -- postfx.cpp's "1st person + scenes: depth blur" note.
bool RecentBokehReplaced();
void RequestReticleHash(uintptr_t view); // RETICLE CHECKSUM: hash this view's pixels (at a coming Present)
uint64_t ReticleHash(uintptr_t view);    // RETICLE CHECKSUM: its hash, 0 = not yet, 1 = empty / unreadable
void ForgetReticleHash(uintptr_t view);  // RETICLE CHECKSUM: its result dropped (the view is being let go)
uintptr_t SrvVtable(); // the D3D11 shader-resource-view vtable (from the first view the game binds)
// PHOENIX HUD CENSUS (2026-12-23, phoenixcensus.cpp): the UI textures known now (up to 4, null = none; pointers only). Any thread.
void UiTargets(void* out[4]);
// SOFT MASKS PER EYE (2026-12-23): suntiles.cpp's UpdateSubresource detour (any context, outside the mod's own work): the game's
// writes of the Phoenix soft-mask constants (cb8 count, cb9 rows) copied, so a HUD draw the per-eye shift moves gets its mask rows
// remapped for the move. Before the buffers are learnt: one atomic.
void OnConstantsUpdate(ID3D11DeviceContext* c, ID3D11Resource* dst, const D3D11_BOX* box, const void* src);

} // namespace bpvr::hudeye
