#pragma once
// TAA HISTORY PER EYE (taa.cpp). The game's TAA keeps its history (textures, previous camera, ping-pong index) in one
// post-process object; with our second view it serves both eyes, so each eye blended the other's history (the sideways
// ghost) and, once the eyes differed in size, threw it away every view (no AA, jitter visible).

#include <cstdint>

namespace bpvr::taa {

// Game thread, every stereo frame: finds and hooks the TAA object(s) when needed, logs the state every 10 s.
void OnStereoFrame(uintptr_t mainView, uintptr_t secondView);

// TWO IMAGES (2026-12-19; user: "Get started on the stereo branch, I'll worry about the performance comparisons"; spec
// twoout/spec.md 2.6): game thread, every frame while our second output renders: that output's TAA object -- the post-process
// owner [output+0x48], TAA at owner+0x20 (FUNCTION_MAP "per-output objects") -- checked like a scanned one (LooksLikeTaa) and
// hooked the same way (no memory scan). True once it carries our vtable.
bool HookOutputTaa(uintptr_t output);

// Game thread, every stereo frame: alternating eye renders both eyes in one view (view, 0 = off) -- the TAA then keeps
// a history per eye for it (eye 0 / 1 this frame). The render thread reads it at the frame's TAA run, which live always
// came before the next callback.
void SetAlternating(uintptr_t view, int eye);

// Game thread, alternating eye, right after the callback's UpdateMatrices: records the eye's frame (rendered position,
// current and previous-render blocks) for its TAA run (taa.cpp ALTERNATING EYE).
void NoteAerFrame(uintptr_t view, int eye);

// TAA JITTER (2026-12-17): game thread, every stereo frame right before UpdateMatrices -- the jitter log (pattern, the index
// counter's step, which counter parity each AER eye gets) and, with settings::kAerJitterPattern in AER, the main view's pattern.
// (2026-12-18, TAA JITTER (TWO VIEWS)) With settings::kTwoViewJitter in two-view: the second view's pattern / both views'
// jitter flag (secondView: the second eye's view, 0 when there is none).
void BeforeUpdateMatrices(uintptr_t mainView, uintptr_t secondView, bool aer, int eye);
// TAA JITTER (TWO VIEWS) (2026-12-18): game thread, stereo's teardown (before the flat view's UpdateMatrices): the game's own
// jitter values back in the views (viewsCurrent: the views are still the camera system's), the writing stopped.
void OnStereoStop(uintptr_t mainView, uintptr_t secondView, bool viewsCurrent);

// TAA JITTER CHECK (2026-12-18; aerconst.cpp TaaUpload, the constant upload on the thread running a TAA run): the run's view and
// the jitter its frame was rendered with -- the projection's off-centre terms (row 2 x / y) in the scene renderer's copy
// (sr+0xB0, copied from view +0x460 by the scene setup GRB.exe+4D7070) minus the unjittered ones (view +0x790 +0x40; in AER
// the recorded frame's eye's own +0x790), in NDC -- and the jitter counter at the run. False outside a TAA run (Hook3).
struct RunJitter
{
    uintptr_t view = 0;      // the view the TAA runs for (raw, not the AER eye key)
    unsigned long long seq = 0; // the run's number (one upload counted once per run)
    bool haveNdc = false;
    int why = 0;             // haveNdc false: 1 no scene renderer copy, 2 AER: the frame's eye not recognised
    float ndc[2] = {};       // rendered - unjittered, row 2 x / y
    bool haveCounter = false;
    uint32_t counter = 0;
    // (2026-12-18, DLSS IN AER; user: "Can we get dlaa working in AER?") The run's alternating-eye side exactly as Hook3 took it
    // for its previous-frame patch (read only; dlss.cpp classifies the run by it at record time): aer = the run's view is the
    // alternating view (its TAA constants -- cb5's ReprojectionMatrix -- are then built against `eye`'s own previous render);
    // eye = the eye it was taken as (the scene renderer's pose copy, else the latest frame callback's); eyeDetected = from the
    // pose copy (not the callback's fallback); ownPrev = that eye's previous render was patched in (false: none recorded yet --
    // the run reprojects against the view's own previous frame, the other eye's).
    bool aer = false;
    int eye = -1;
    bool eyeDetected = false;
    bool ownPrev = false;
};
bool CurrentRunJitter(RunJitter* out);

// Any thread (vrs.cpp's G-buffer binds, aerconst.cpp): the eye the alternating view's frame being recorded now was rendered
// as -- from the scene renderer's copy of its pose (the TAA's own test) -- or -1 (not alternating / not recognised).
int AerRenderEye();
} // namespace bpvr::taa
