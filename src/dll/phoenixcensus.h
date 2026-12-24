#pragma once
// PHOENIX HUD CENSUS (phoenixcensus.cpp, 2026-12-23; a logging-only diagnostic, Diagnostics "Phoenix HUD census"). User: "We
// need to find the actual hud object and use those panels to populate our wrist screen". Confirms the research finding that
// each HUD-manager entry's core is one Phoenix movie with its own render list (commands -> one indexed draw each), before the
// per-element wrist panels are built. One press: 3 consecutive Presents of the D3D side (every indexed draw into the UI
// target(s) plus every draw with a Phoenix_* pixel shader, with its state and the CPU copies of its buffers) into
// bpvr_phoenix_draws.txt, 3 game frames of the game side (every HUD-manager entry's core, scene, root widget and render lists)
// into bpvr_phoenix_cores.txt, and "phoenix census:" MATCH lines in bpvr.log pairing each core's command run with a draw run.
// Reads only: no game call, nothing written into GRB.exe's image, no hook on game code (the d3d11 hooks the mod already has).

#include <windows.h>
#include <d3d11.h>

namespace bpvr::phoenixcensus {

// Any thread: a census is running (the draw / map hooks' one-atomic gate).
bool Capturing();
// hudeye.cpp's draw detours (the game's draws, after the HUD shift is applied, before the draw): the bound state. vp = the
// game's own viewport (the hudeye context's, before any HUD shift; nullptr = none recorded).
void OnDraw(ID3D11DeviceContext* c, int ctxSlot, char kind, unsigned count, unsigned start, int base, unsigned instances, void* vs, void* ps,
            ID3D11Resource* rt, bool uiTarget, unsigned rtW, unsigned rtH, unsigned rtFmt, const D3D11_VIEWPORT* vp);
// suntiles.cpp's Map (immediate via readback.cpp, deferred) / Unmap / UpdateSubresource detours: the buffers' CPU contents.
void AfterMap(ID3D11Resource* res, D3D11_MAP type, HRESULT hr, const D3D11_MAPPED_SUBRESOURCE* out);
void BeforeUnmap(ID3D11DeviceContext* c, ID3D11Resource* res);
void OnUpdate(ID3D11DeviceContext* c, ID3D11Resource* dst, const D3D11_BOX* box, const void* src);
// hooks.cpp's Present-side work, every frame: the button, the frame steps.
void OnPresent();
// stereo.cpp's frame callback (the game thread, no lock of ours held), every game frame: the game side's 3 frames.
void GameFrame();

} // namespace bpvr::phoenixcensus
