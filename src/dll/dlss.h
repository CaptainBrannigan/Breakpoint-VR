#pragma once
// DLSS / DLAA (dlss.cpp, 2026-12-18; settings::kDlss, off by default; user: "have another task implementing DLSS, turned off by
// default" / "also try implementing DLAA separate, to see which has a better effect"). NVIDIA's DLSS (the NGX SDK, statically
// linked; its nvngx_dlss.dll next to dxgi.dll) over the game's TAA output, per eye. The game's TAA draw is recorded on a worker's
// DEFERRED context, and NGX's D3D11 create / evaluate refuse those (nvsdk_ngx.h 516-518, 656-658) and aren't thread safe, so:
//  - record time (the worker): at the TAA draw the run is kept -- its colour / motion / depth views, its output, the TAA's own
//    constants and jitter -- with whether its inputs were made before this command list (then a gated copy draw into the TAA's
//    output is recorded right after the game's TAA draw) or the TAA draw was the list's last;
//  - execute time (the immediate context, in the hooked ExecuteCommandList): the mod's motion-vector / depth pass, NGX's
//    evaluate and the copy, before or after that list runs, inside a context state of the mod's (SwapDeviceContextState);
//  - Present: NGX's start-up / shut-down, DLSS proper's render-scale lever (heap writes into the game's dynamic-resolution
//    objects: the scene drawn at ~67 / 58 / 50% per axis), the 10 s log and the dashboard note.
// The game's TAA always still runs: off, or any failure, leaves its image. (2026-12-18, user: "Can we get dlaa working in AER?")
// Two-view and AER: a feature per eye (two-view: per view; AER: the main view's runs by the eye each was rendered as, decided per
// run at record time, each eye's feature evaluated on its own frames); flat frames (menus, title, loading) keep the game's TAA.

#include <windows.h>
#include <d3d11.h>

struct IDXGISwapChain;

namespace bpvr::dlss {

bool InOwnWork();                       // thread-local guard: true while the mod's DLSS / NGX work runs on this thread
struct Guard { Guard(); ~Guard(); };    // nestable RAII setter of the guard
bool Wanted();                          // cheap: settings::kDlss != 0 and not disabled by a failure
// record time (any context; the game's worker threads):
void NoteTargets(ID3D11DeviceContext* c, UINT nRtv, ID3D11RenderTargetView* const* rtvs, UINT nUav, ID3D11UnorderedAccessView* const* uavs);
void NoteWork(ID3D11DeviceContext* c);  // a game draw / dispatch was recorded (not ours)
// a game CopyResource / CopySubresourceRegion was recorded (culltrace.cpp; 2026-12-18 review): its texture written in the
// list, and after a TAA draw a copy into its inputs or out of its output counts as work after it
void NoteGameCopy(ID3D11DeviceContext* c, ID3D11Resource* dst, ID3D11Resource* src);
void AfterTaaDraw(ID3D11DeviceContext* c); // right after the game's TAA draw returned (PS = a TAA shader, taa run active)
void OnFinish(ID3D11DeviceContext* c, BOOL restore, ID3D11CommandList* list); // after the game's FinishCommandList succeeded
void OnClearState(ID3D11DeviceContext* c);
void NoteTaaConstants(const void* d, unsigned size);   // aerconst's recognised 192-byte TAA upload, on the recording thread
void NotePassConstants(const void* d, unsigned size);  // aerconst's recognised 1312-byte cb_g_Pass upload, same thread
// execute time (immediate context):
void BeforeExecute(ID3D11DeviceContext* imm, ID3D11CommandList* list);
void AfterExecute(ID3D11DeviceContext* imm, ID3D11CommandList* list);
// Present thread (hooks.cpp, after the real Present returned): NGX init/shutdown, the render-scale lever, logs, notes
void OnPresent(IDXGISwapChain* sc);
float RenderScale();                    // c the scene renders with now (1 when not reduced), for VRS

} // namespace bpvr::dlss
