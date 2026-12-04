#pragma once
// GAME POST EFFECTS the menu has no switch for (postfx.cpp): depth of field.

namespace bpvr::postfx {

// Game thread, every frame (stereo.cpp FrameUpdate): finds / hooks the depth-of-field effect object when needed.
void Frame();

} // namespace bpvr::postfx
