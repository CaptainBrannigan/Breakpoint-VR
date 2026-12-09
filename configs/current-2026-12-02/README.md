# Settings as of v0.55 (2026-12-02), before restoring the best-visuals snapshot

Saved before testing whether the shimmer came back from settings drift. To switch back, with the game closed:

```powershell
Copy-Item "C:\Dev\VR Mod\Breakpoint\Files\configs\current-2026-12-02\GRB.ini" "$env:USERPROFILE\Documents\My Games\Ghost Recon Breakpoint\GRB.ini"
```

```powershell
Copy-Item "C:\Dev\VR Mod\Breakpoint\Files\configs\current-2026-12-02\bpvr_settings.ini" "E:\SteamLibrary\steamapps\common\Ghost Recon Breakpoint\bpvr_settings.ini"
```

The v0.55 DLL is saved here too (`dxgi-v0.55.dll`, built from commit cfab39d). The best-visuals build (`acffe4a`) was
installed in its place on 2026-12-02 11:35 (built from a separate worktree, the branch untouched). To go back to v0.55:

```powershell
Copy-Item "C:\Dev\VR Mod\Breakpoint\Files\configs\current-2026-12-02\dxgi-v0.55.dll" "E:\SteamLibrary\steamapps\common\Ghost Recon Breakpoint\dxgi.dll"
```

The old DLL doesn't know today's settings: the first change made in its dashboard rewrites bpvr_settings.ini without
them. Copy the saved bpvr_settings.ini back (above) when returning to v0.55.

## What differed from the best-visuals snapshot (`configs/best-visuals-2026-11-26`)

| Setting | Snapshot (2026-11-26) | Here (2026-12-02) | Where |
|---|---|---|---|
| `FpsLimit` | 70 | 0 (uncapped) | GRB.ini |
| `VolumetricFog` | 4 | 5 | GRB.ini |
| `ShadowQuality` | 3 | 5 | GRB.ini |
| `RenderScale` | 1.5 | 2.0 | bpvr_settings.ini |
| `GameSupersampling` | 1.25 | not a setting any more (v0.55 resets the game's Supersampling above 1.00) | bpvr_settings.ini |

Unchanged between the two: AlternatingEye 1, ProjectionMode 2, TaaPerEyeHistory 1, AntiAliasing 1, Reflections 0,
ScreenSpaceShadows 0, LensFlare 0, GlobalIllumination 1, VolumetricFog (mod) 1.

## What the test changed

- GRB.ini: the snapshot's whole file restored (frame cap 70, fog 4, shadows 3, and its other values).
- bpvr_settings.ini: unchanged. (`RenderScale` went to 1.5 briefly and back to 2.0 at the user's call: with the
  game's supersampling gone, 2.0 stands in for the snapshot's 1.5 x 1.25.)
