#pragma once
// AER WORLD MARKERS (aermark.cpp, 2026-12-17; settings::kAerMarkerFix). In alternating-eye rendering the game projects each 3D
// world marker through the main view's projection, which then carries ONE eye's off-centre terms, and the HUD per eye moves
// the marker's draw again with the rest of the HUD: the markers were off their targets, differently in each eye. A shadow
// vtable on the 3D marker widget (a heap write of its vtable pointer, as taa.cpp does; no game code touched, no new game call)
// takes each marker's screen position right after the game's own marker update (slot 53, GRB.exe+345F670) and moves it by that
// projection's own off-centre, so after the HUD shift it lands on its target in each eye.

namespace bpvr::aermark {

// Game thread (stereo.cpp's frame callback, every frame, stereo or not; stereoUp = stereo is set up): hooks the marker widget(s)
// while the setting and AER are on, gives them the game's own vtable back otherwise; the dashboard note and the 10 s log.
void Frame(bool stereoUp);

} // namespace bpvr::aermark
