#pragma once
// RENDER SIZE (rendersize.cpp): the size the game really renders the scene at -- its G-buffer -- logged whenever it
// changes, so "Game supersampling" and "Render scale" can be checked against what the engine does with them.

struct ID3D11Device;
struct ID3D11DeviceContext;

namespace bpvr::rendersize {

// At hook install, with a dummy device: hooks OMSetRenderTargets on the immediate and the deferred contexts' code.
void Install(ID3D11Device* device, ID3D11DeviceContext* immediate);

// Present thread, with the back buffer's size: logs the G-buffer size when it has changed (event level); the velocity
// G-buffer cb2 line below every 10 s while it ran.
void OnPresent(unsigned backBufferWidth, unsigned backBufferHeight);

// VELOCITY G-BUFFER CB2 (2026-12-18; diagnostic C of the AER same-eye motion vectors build, read only, AER only): at each bind
// of the 6-target G-buffer, the vertex shaders' cb2 looked up in aerconst's upload table (aerconst::PassBufferStatus); RT5's
// format once. MvTaaCheckPending: true while the once-per-AER-start TAA check waits (one relaxed load: hudeye.cpp's draw
// hooks test it first). OnMvTaaDraw: hudeye.cpp, at the game's TAA draw (IsTaaDraw) while it waits -- whether its t14 is RT5.
bool MvTaaCheckPending();
void OnMvTaaDraw(ID3D11DeviceContext* c);
// (2026-12-18 review) aerconst.cpp's upload hook, each cb_g_Pass upload while aerconst::MvDiagActive, on the recording thread:
// counted when this thread's last target bind was the 6-target G-buffer (status as aerconst::PassBufferStatus) -- what the
// G-buffer's lists are given after their bind, which the bind-time look-up can't see. One thread-local read otherwise.
void OnMvPassUpload(int status);

} // namespace bpvr::rendersize
