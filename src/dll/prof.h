#pragma once
// GPU TIME PER VIEW (prof.cpp, 2026-12-19; user: "Get started on the stereo branch, I'll worry about the performance comparisons").
// D3D11 timestamps after every command list the immediate context executes and around the mod's Present-side work, read back 3
// frames later without waiting; each list tagged at record time with the view / output the render path was drawing
// (R = [[GRB.exe+5A4FE08]+0x10]: +0xB58 the view's scene renderer, +0xB50 the output's target set) or, exactly, the TAA run's view.
// Every 10 s: the frame's shared cost, each view's, the back-buffer composites, the Present-side copies (bpvr.log "gpu time").
// TWO IMAGES: the same tags find the switch from our second output's lists to the main output's -- the right eye is captured there.
#include <cstdint>
struct ID3D11DeviceContext;
struct ID3D11CommandList;
struct ID3D11RenderTargetView;
struct ID3D11DepthStencilView;
struct ID3D11Resource;
struct IDXGISwapChain;
namespace bpvr::prof {
struct FrameInfo
{
    int method = 0;              // 0 flat, 1 two views in one image, 2 two images, 3 AER, 4 frame-sequential (2026-12-19), 5 frame-
                                 // sequential both eyes per frame (2026-12-20: the right eye in our second output, captured as in 2)
    uintptr_t mainView = 0, secondView = 0;
    uintptr_t mainSr = 0, secondSr = 0; // the views' scene renderers (view +0xA40)
    uintptr_t mainOutput = 0, secondOutput = 0;
};
void NoteFrame(const FrameInfo& f);          // game thread, every frame update (stereo.cpp RecordLayout)
void NoteSecondImage(ID3D11Resource* image); // any thread: our second output's image (identity only; nullptr = none)
// hudeye.cpp detours (after the DLSS own-work guard)
void OnSetTargets(ID3D11DeviceContext* c, unsigned count, ID3D11RenderTargetView* const* views);
// SCOPE PASSES (2026-12-24): the depth target of the bind about to be reported (rendersize.cpp / hudeye.cpp, before OnSetTargets) --
// a depth-only pass (a shadow cascade) is labelled by it.
void NoteDepth(ID3D11DeviceContext* c, ID3D11DepthStencilView* dsv);
void OnDraw(ID3D11DeviceContext* c, unsigned count);
void OnFinish(ID3D11DeviceContext* c, ID3D11CommandList* list);
void BeforeExecute(ID3D11DeviceContext* immediate, ID3D11CommandList* list);
void AfterExecute(ID3D11DeviceContext* immediate, ID3D11CommandList* list);
// hooks.cpp
enum MarkKind { kMarkCompose, kMarkPasses, kMarkPublish };
void OnPresentStart(IDXGISwapChain* sc);
void Mark(ID3D11DeviceContext* immediate, MarkKind m);
void OnPresentModDone(IDXGISwapChain* sc);
void OnPresentEnd(IDXGISwapChain* sc);
} // namespace bpvr::prof
