#pragma once
// BINOCULARS (2026-12-24; settings.h kBino...; user: "Did you see any sort of binocular type item?" ... "Look into it" ... "Build it
// now"). The game's binoculars (d-pad down, game action 0x37) switch its input to the "Binoculars" action set (3), put the gun
// away, and ask its camera for a narrower field (40 deg vertical against 50 on foot; its zoom in / out steps narrow it further). Its
// camera already follows the headset there (bpvr.log "game camera check" within ~2 deg of the head, pitch too), so its looked-at
// marker and tagging work; but the eyes keep the headset's own field, so nothing looked zoomed. While the set is 3, at Present
// (after the optic's window): each eye's whole picture magnified about where that eye looks straight ahead (the magnified optic's
// way: a copy of the back buffer, no second render). (2026-12-24, user: "Get rid of the eye piece portion": no eyepieces.)
// The magnification is kBinoMag at the field the binoculars opened with, times the game's own zoom from there.

#include "vr_runtime.h"

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;

namespace bpvr::binoview {

// Game thread (stereo.cpp, the main view each frame): the vertical field the game's camera asked for (radians), before the eyes' own.
void NoteGameFov(float vfovRad);
// Game thread (game.cpp IkFrame, every frame): the game's input action set now (-1 unread). Keeps the state and the dashboard note.
void Frame(int inputSet);
// True while the binocular view is up (any thread).
bool Active();
// (2026-12-25) The divisor for the views' field: the magnification while the binoculars are up with "Zoom method: In the render",
// else 1. stereo.cpp divides the field it writes by it; the stamp and the submit crop keep the eye's whole frame.
float RenderZoom();
// The field stereo.cpp wrote to the main view last frame update, so NoteGameFov never takes ours back as the game's.
void NoteOurFov(float vfovRad);
// Present thread, after scopeview::Draw: the eye region(s) the stamp says this frame holds, magnified.
void Draw(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* backBuffer, const vr::FrameStamp& stamp);

} // namespace bpvr::binoview
