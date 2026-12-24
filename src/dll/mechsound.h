#pragma once
// MECHANISM SOUNDS (2026-12-24, v0.1; game.cpp RELOAD MECHANICS; user: "ideally I'd like to be able to spawn the noise of a
// charging handle pulled to the rear or a magazine slid in, but I think the animation just starts a sound file that plays
// throughout"). The game's sounds are numeric Wwise event ids from its data (the one PostEvent caller GRB.exe+14098B0; no
// event names in the exe), and posting one would be a NEW game call -- so the mod plays its OWN files: <game>\bpvr_sounds\*.wav
// (PCM 8 / 16 / 24 / 32-bit or float, mono or stereo) through XAudio2 2.9 (xaudio2_9.dll, part of Windows; loaded at run time,
// no import added), on the default Windows output device. A missing file plays nothing.
// Names: "<kind>_<event>.wav" first (kind ar / ak / lmg / pistol / side), then "<event>.wav". Events: handle_back,
// handle_forward, bolt_release, bolt_lock, mag_out, mag_in, cover_open, cover_close, belt_grab, belt_place.

namespace bpvr::mechsound {

// Queue a sound (any thread; returns at once). kind may be nullptr. volume 0..1.
void Play(const char* kind, const char* event, float volume);
// The files found (for the dashboard note / log): the count, 0 before the first Play or when the folder is missing.
int FilesFound();

} // namespace bpvr::mechsound
