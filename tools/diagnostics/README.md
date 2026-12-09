# Retired diagnostics (not built)

Moved out of `src/dll` on 2026-11-26, once the AER pop-in was fixed (`src/dll/readback.cpp`). Their dashboard settings
were removed too, so they won't compile as they are. To use one again: add it back to `src/dll/build.ps1`, put its
settings back in `settings.h` / `settings.cpp`, and call it from `hooks.cpp` / `stereo.cpp` as before.

- `drawwalk.cpp` / `.h`: the draw walker and the frame stats.
  - The walker hides the game's draws by number (immediate-context units) or by GPU batch slot (indirect args
    offset).
  - The frame stats log one-frame draw dips against the same eye's neighbours. On a dip they name the missing batch
    slots, the short command lists with their render targets and recording times, and a list map.
  - They also track the game's Map(READ) readbacks and GetData query calls, and the dips against camera FOV and
    turn rate.
  - Hooks: MinHook on the D3D11 context methods (draws, dispatches, ExecuteCommandList, FinishCommandList,
    OMSetRenderTargets, Map, GetData).
  - Needs `stereo::CameraForStats` (removed) and `hooks.cpp` calling `OnPresent` / `NoteFrameEye`.
- `cull.cpp` / `.h`: the GPU occlusion switch.
  - While stereo ran, it pointed the game's occlusion culling compute shaders at their no-occlusion twins (a data
    pointer swap).
  - Live it didn't change the AER pop-in.
- `optic_tests.cpp` (retired 2026-12-09, user: "strip out the other debug settings for testing this but save them"):
  the optic glass / body culling investigation -- the Optic ADS test (GetStance callers, ADS flags, real ADS at hip
  speed), the Optic glass test (LOD node bits, the LOD object's "nearest LOD" bit, the LOD object walk with its
  dashboard candidate notes, the per-second LOD detail log), the Optic draw test (draw category / pass bits) and the
  per-frame optic LOD / piece flag traces. The file is the removed code verbatim inside `#if 0`, with where each block
  sat; its header lists the small edits mode 4 made elsewhere. What stayed: `ScopeGlassFrame` ("Scope glass clears
  within").
