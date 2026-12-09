#pragma once
// SCOPE VIEW (2026-12-09; settings.h OPTIC PROFILES; ported from the MOHW mod's lens picture, user: "the first iteration
// to be the same as the MOHW one where we use the render we already have and don't call a second render, with the
// limitation that zoomed optics lose clarity due to pixels"). At Present, before the frame is handed to SteamVR: for each
// eye rendered in this frame (its half of the back buffer), the optic's window -- a disc on the gun (game.cpp OPTICS) --
// projected with that eye's camera and frustum from the frame's stamp, and drawn by shaders/scope_view.hlsl:
//   - holographic: a red dot where this eye sees the zero point (the shot line at the zero range), only inside the
//     window -- no parallax, zeroed wherever the eye is;
//   - magnified: inside the window, this eye's own picture magnified about the zero point (sampled from a copy of the
//     back buffer: the glass is see-through by SCOPE GLASS), with a duplex crosshair on it.

#include "vr_runtime.h"

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;

namespace bpvr::scopeview {

// Present thread, before vr::PublishEyes: draws the optic into the eye half / halves the stamp says this frame holds.
void Draw(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* backBuffer, const vr::FrameStamp& stamp);

} // namespace bpvr::scopeview
