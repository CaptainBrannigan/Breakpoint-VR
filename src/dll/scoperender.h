#pragma once
// SCOPE RENDER, the image side (2026-12-24; settings::kScopeRender; user: "We need a better solution for long range magnified
// optics. What are some options, and would adding a render call at a low resolution keep the performance hit down while giving us
// enough resolution to magnify long distances?"). stereo.cpp (SCOPE RENDER) renders the optic's narrow field along the sight line
// in a view of ours (view3) alone in an off-screen output of ours (O3), N x N; this module holds what the other threads need of it:
//  - the game thread hands over O3's final colour texture (stereo.cpp FindO3Image) and what is live (prof.cpp's tags, vrs.cpp);
//  - the render thread copies O3's image into a capture texture at the switch from O3's command lists to the main output's
//    (prof.cpp, the same point two images / frame-sequential both eyes capture O2's at: with the deferred present the switch of
//    frame N lies between Present N-1 and Present N);
//  - each Present adopts that capture only when the frame's stamp says the scope view rendered that frame (every 2nd frame: the
//    frames between keep the last image), with the camera it was rendered with;
//  - scopeview.cpp draws the adopted image inside the optic's window, reprojected from that camera to this frame's sight line.
// Two capture textures: a capture lands in the one not shown, so a capture that isn't adopted never replaces the shown image.

#include "vr_runtime.h"

#include <cstdint>

struct ID3D11DeviceContext;
struct ID3D11Resource;
struct ID3D11ShaderResourceView;
struct ID3D11Texture2D;

namespace bpvr::scoperender {

// Game thread (stereo.cpp): O3's final colour texture (AddRef'd here, the previous released; nullptr = none). The capture textures are
// made on its device at its size (a typeless twin, viewed UNORM for the 8-bit RGBA / BGRA families).
void SetImage(ID3D11Texture2D* image);
// Game thread (stereo.cpp, every frame update): sizePx > 0 while O3 is live (its view may be skipped), else 0; O3, our scope view and
// its scene renderer (view +0xA40) for prof.cpp's tags.
void NoteLive(int sizePx, uintptr_t output, uintptr_t view, uintptr_t sceneRenderer);
int LiveSize();                 // any thread: the live size, 0 = not live
uintptr_t Output();             // any thread: O3 (0 = not live)
uintptr_t View();               // any thread: our scope view (0 = not live)
uintptr_t SceneRenderer();      // any thread
ID3D11Resource* ImageIdentity(); // any thread: O3's image (identity only; nullptr = none)

// Render thread, the game's immediate context, between command lists (prof.cpp MaybeCaptureScope): O3's image into the capture texture.
void CaptureAtSwitch(ID3D11DeviceContext* immediate);
// Present thread, once a Present before the passes (hooks.cpp OnPresent): this Present's capture adopted for the stamp, or dropped.
// With no capture at all for 60 rendered frames in a row (the tags not working) O3's image is copied here instead (logged).
void OnPresent(ID3D11DeviceContext* context, const vr::FrameStamp& stamp);

// Present thread (scopeview.cpp): the image to show for this stamp and the camera it was rendered with. srv is AddRef'd (the caller
// releases it). False: none for this stamp (not live, another aiming episode, or under 2 rendered frames into it) -- the eye's own
// pixels magnified then, as without the setting.
struct Shown
{
    ID3D11ShaderResourceView* srv = nullptr;
    double pos[3] = {};
    float axes[9] = {}; // right, forward, up
    float tan = 0.0f;   // half field, square
};
bool ForStamp(const vr::FrameStamp& stamp, Shown* out);
// Present thread (scopeview.cpp): counts the frames drawn from the scope image / from the eye's pixels (the 10 s line).
void NoteDrawn(bool fromScopeImage);

} // namespace bpvr::scoperender
