#pragma once
// TAA HISTORY PER EYE (taa.cpp). The game's TAA keeps its history (textures, previous camera, ping-pong index) in one
// post-process object; with our second view it serves both eyes, so each eye blended the other's history (the sideways
// ghost) and, once the eyes differed in size, threw it away every view (no AA, jitter visible).

#include <cstdint>

namespace bpvr::taa {

// Game thread, every stereo frame: finds and hooks the TAA object(s) when needed, logs the state every 10 s.
void OnStereoFrame(uintptr_t mainView, uintptr_t secondView);

// Game thread, every stereo frame: alternating eye renders both eyes in one view (view, 0 = off) -- the TAA then keeps
// a history per eye for it (eye 0 / 1 this frame). The render thread reads it at the frame's TAA run, which live always
// came before the next callback.
void SetAlternating(uintptr_t view, int eye);

// Game thread, alternating eye, right after the callback's UpdateMatrices: records the eye's frame (rendered position,
// current and previous-render blocks) for its TAA run (taa.cpp ALTERNATING EYE).
void NoteAerFrame(uintptr_t view, int eye);
} // namespace bpvr::taa
