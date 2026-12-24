#pragma once
// BINOCULARS (2026-12-24; settings.h kBino...; user: "Did you see any sort of binocular type item?" ... "Look into it" ... "Build it
// now"). The game's binoculars (d-pad down, game action 0x37) switch its input to the "Binoculars" action set (3), put the gun
// away, and ask its camera for a narrower field (40 deg vertical against 50 on foot; its zoom in / out steps narrow it further). Its
// camera already follows the headset there (bpvr.log "game camera check" within ~2 deg of the head, pitch too), so its looked-at
// marker and tagging work; but the eyes keep the headset's own field, so nothing looked zoomed. While the set is 3, at Present
// (after the optic's window): an eyepiece in front of each eye -- centred where that eye looks straight ahead -- holding the eye's
// own picture magnified about that centre (the magnified optic's way: a copy of the back buffer, no second render), dark outside.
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
// Present thread, after scopeview::Draw: the eyepieces into the eye region(s) the stamp says this frame holds.
void Draw(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* backBuffer, const vr::FrameStamp& stamp);

} // namespace bpvr::binoview
