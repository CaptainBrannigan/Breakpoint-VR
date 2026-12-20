#pragma once
// AER CONSTANTS AND TEMPORAL PASSES (aerconst.cpp, 2026-12-17; user: "some shaders seem to ghost a bit on head movement. I'd
// like to ensure all shaders are compatible with AER"; plan wf5 aerTemp phases A and B with its check).
//  - A1 TEMPORAL PASS CENSUS: the engine shaders that keep a history or reproject (TAA, bent normals, SSR, water
//    reflections, screen-space shadows, GI, god rays, fog, occlusion reprojection, motion blur, exposure) fingerprinted from
//    the shader container file and counted at every bind -- which of them run at the user's settings.
//  - A3 PASS / FRAME CONSTANTS: the game's cb_g_Pass uploads of the main view (recognised by the double m_EyePositionPrecise
//    against the views' positions this mod wrote), whether their previous-frame matrices are the last frame's (the other
//    eye's in AER); cb_g_Frame's fog and AA jitter; the TAA constants' motion-vector depth threshold.
//  - B1 / B3 (AER only, dashboard "Alternating eye (AER)", off by default): the TAA ignores motion vectors
//    (cb_g_TemporalAA_Constants MaxViewDepthParams.x = 0), the bent-normal AO keeps no history (cb_BentNormal
//    UseTemporalFilter = 0). Off: nothing is written.
//  - (2026-12-18) TAA JITTER CHECK AND TAA SETTINGS (read only, two-view and AER): per TAA run, the jitter its frame was
//    rendered with (taa.h RunJitter) against the TAA constants' SubPixelJitter, every 10 s; the TAA's sizes, rejection and
//    min-live terms and the dynamic resolution ratio at a change and every 60 s.
//  - (2026-12-18) AER: MOTION VECTORS PER EYE (settings::kAerMotionPerEye, dashboard "AER: motion vectors per eye", off by
//    default in the test build; user: "the hands and gun are a bit shimmery ... like they aren't always there" -- "Fix them
//    next"): in AER the main view's cb_g_Pass previous camera (@64, @848, @576, @512: the G-buffer motion vectors' other half)
//    is the other eye's frame; on, each upload gets its own eye's last frame instead (aerconst.cpp, every write behind
//    per-upload checks). Two-view and flat: read only -- the same values predicted and checked against the game's (diagnostic
//    A). A 10 s proof line each; each cb_g_Pass buffer's last upload kept for diagnostic C (PassBufferStatus).
//    (2026-12-18, user: "Fix both now"; session 16:05-16:15: would patch 0 %, every S stale, diagnostic A a = 0) the same eye's
//    previous frame is its previous MAIN frame -- the one with the source kind, never the frame update's odd upload (another
//    @32 and kind, one a frame update); a stale S counted by the check that fired, with its age / distance; the odd uploads
//    described in a 10 s "MV frames" line.
// Only D3D-level data: constant buffer contents on their way to the GPU (suntiles.cpp's Map / Unmap / UpdateSubresource
// hooks) and the shaders' bytecode checksums. No game code is called or changed.

#include <cstddef>
#include <cstdint>

namespace bpvr::aerconst {

// nvg.cpp TakePrintsFromFile, while the shader container file is mapped: the census passes' ids and sizes from its exports.
void ReadNames(const unsigned char* base);
// Every CreatePixelShader / CreateComputeShader with an object (nvg.cpp): a census pass's object noted (an address reused by
// another shader forgotten).
void OnShaderMade(const void* code, size_t size, void* shader);
// Every PSSetShader (hudeye.cpp) and CSSetShader (culltrace.cpp), any thread: a census pass bound.
void OnShaderBound(void* shader);
// suntiles.cpp's upload hooks: whether a constant buffer of this size is watched here.
bool Watches(unsigned byteWidth);
// The data of a watched constant buffer before it reaches the GPU (Unmap of a WRITE_DISCARD map, or UpdateSubresource's
// copy): recognised, logged, and changed in place by the AER tests when they are on. (2026-12-18, MV PER EYE) dst = the
// buffer it goes to (the ID3D11Resource / ID3D11Buffer pointer), nullptr when not known: diagnostic C's status table.
// (2026-12-20, COLUMN TRIM) ctx = the context it was written on (Unmap / UpdateSubresource's), nullptr when not known.
void OnUpload(unsigned byteWidth, void* data, const void* dst = nullptr, const void* ctx = nullptr);
// COLUMN TRIM (2026-12-20; user: "Trim the right eye's unused columns inside two-view ... build this"). Two-view only, recorded
// while the column trim is on: PassView = which view (0 main, 1 second) the cb_g_Pass contents in `buffer` belong to as context
// `ctx` last uploaded them (else the newest upload into it on any context, else the context's last recognised view); -1 unknown
// or not a view's (a shadow pass). ContextView = the view of the last recognised cb_g_Pass upload on that context, -1 unknown.
// Any thread (a small lock).
int PassView(const void* ctx, const void* buffer);
int ContextView(const void* ctx);
// Game thread, right after the stereo frame's UpdateMatrices (stereo.cpp): the views' positions this frame (main; the second
// view in two-view), for recognising the main view's pass constants on the render threads.
void NoteViews(uintptr_t mainView, uintptr_t secondView, bool aer, int eye);
// Present thread (suntiles::OnPresent): the census, the samples, the 10 s counts and the dashboard notes.
void OnPresent();
// TAA HISTORY IN MOTION (2026-12-18; nvg.cpp HookedCreatePixelShader): the census name of a TAA pixel shader's bytecode (one of
// the container's TemporalAA_*_ps exports, by id + size), nullptr when it isn't one. Any thread (the census names are
// read-only once ReadNames has run, before the game makes its shaders).
const char* TaaPixelShaderName(const void* code, size_t size);

// AER: MOTION VECTORS PER EYE, DIAGNOSTIC C (2026-12-18; asked at the 6-target G-buffer's bind, rendersize.cpp / hudeye.cpp).
// The last upload into this ID3D11Buffer (cb_g_Pass, 1312 bytes, through suntiles.cpp's hooks, recorded while MvDiagActive):
// 0 never seen, 1 main view patched, 2 main view not patched, 3 not a main-view upload. Any thread, lock-free. (2026-12-18
// review: each such upload's status also goes to rendersize::OnMvPassUpload -- counted when that recording thread's targets
// are the G-buffer.)
constexpr int kPassNeverSeen = 0, kPassPatched = 1, kPassNotPatched = 2, kPassNotMainView = 3;
int PassBufferStatus(const void* buffer);
// True while AER stereo runs (any "AER: motion vectors per eye" value; set at each Present): diagnostic C runs only then.
bool MvDiagActive();

} // namespace bpvr::aerconst
