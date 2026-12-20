#pragma once
// AUDIO LISTENER AT THE EYES (2026-12-20; audiolistener.cpp). Called once per frame from stereo's UpdateEyesLocked (game thread,
// the frame callback) with the centre eye's world position and rows; active false when the eyes aren't ours (stereo off).
namespace bpvr::audiolistener {
void Frame(bool active, const double eye[3], const float right[3], const float forward[3], const float up[3]);
} // namespace bpvr::audiolistener
