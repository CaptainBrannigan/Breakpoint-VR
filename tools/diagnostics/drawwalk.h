#pragma once
// DRAW WALKER (drawwalk.cpp): numbers every draw, dispatch and command-list replay on the game's immediate context
// each frame and hides the ones the dashboard picks, to find which draw renders something.

struct ID3D11Device;
struct ID3D11DeviceContext;

namespace bpvr::drawwalk {

// At hook install, with a dummy device: hooks the context methods (their code is shared by every device).
void Install(ID3D11Device* device, ID3D11DeviceContext* immediate);

// Present thread, before the game's Present: closes the frame (stats, log) and starts numbering the next one.
void OnPresent(ID3D11Device* gameDevice);

// Present thread, after OnPresent: the eye the frame just closed rendered (0 left, 1 right, -1 both), from its stamp,
// for the frame stats' dips.
void NoteFrameEye(int eye);

} // namespace bpvr::drawwalk
