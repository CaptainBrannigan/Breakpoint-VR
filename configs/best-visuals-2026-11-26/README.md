# Best visuals so far (2026-11-26)

The user's verdict after the 2026-11-26 session: **this game graphics setup together with these mod settings is the
best visual experience so far.** Both files are copies taken after that session, right after the game had reverted
GRB.ini for the second time.

| File | Where it goes |
|---|---|
| `GRB.ini` | `C:\Users\Jordan\Documents\My Games\Ghost Recon Breakpoint\GRB.ini` (the game's own settings) |
| `bpvr_settings.ini` | `E:\SteamLibrary\steamapps\common\Ghost Recon Breakpoint\bpvr_settings.ini` (the mod's dashboard tab) |

Restore both with the game closed:

```powershell
Copy-Item "C:\Dev\VR Mod\Breakpoint\Files\configs\best-visuals-2026-11-26\GRB.ini" "$env:USERPROFILE\Documents\My Games\Ghost Recon Breakpoint\GRB.ini"
Copy-Item "C:\Dev\VR Mod\Breakpoint\Files\configs\best-visuals-2026-11-26\bpvr_settings.ini" "E:\SteamLibrary\steamapps\common\Ghost Recon Breakpoint\bpvr_settings.ini"
```

## What makes it work

**Rendering in the mod:** alternating-eye rendering (`AlternatingEye=1`) plus projection mode 2 (`ProjectionMode=2`, exact
off-centre frustum per eye). Each eye has its own TAA history (`TaaPerEyeHistory=1`), and the game's TAA jitter is
kept (`TaaJitter=0`). That combination gave 0 shimmer and 0 ghosting. Modes 0 and 1 blur the whole scene in AER.

**The frame cap:** the game's `FpsLimit=70` is part of the setup. The AER mesh pop-in doesn't appear at 70 fps or
below. It starts around 80 and is worst at 90.

**Game effects the mod overrides** (things the in-game menu can't switch off):

| Effect | In the game | Mod setting | Result |
|---|---|---|---|
| Anti-aliasing | `EnableAntiAliasing=1` | `AntiAliasing=1` | the game's own TAA, per-eye history |
| Temporal Injection | `TemporalInjection=0` | (AA on keeps the game's value) | off |
| Screen-space reflections | `ScreenSpaceReflections=2` | `Reflections=0` | forced off |
| Screen-space shadows | `ScreenSpaceShadows=0` | `ScreenSpaceShadows=0` | off (the right eye got them wrong) |
| Lens flare | not in the menu | `LensFlare=0` | off |
| Global illumination | not in the menu | `GlobalIllumination=1` | the game's |
| Volumetric fog | `VolumetricFog=4` | `VolumetricFog=1` | the game's (it follows the head: open item) |

**Resolution:**
- the window is 3840x2160 (`WindowMode=1`; exclusive fullscreen, `WindowMode=2`, turns the mod's render scale off);
- the mod's `RenderScale=1.5` gives a 5760x3240 back buffer;
- the game's supersampling is 1.25 through the mod's `GameSupersampling=1.25`. The game writes `Supersampling=1.00`
  back into GRB.ini, but the mod sets it again at launch and at stereo start, so the 1.00 in this copy is expected.

**Other game values:** texture 2, LOD 2, terrain 5, grass 2, shadows 3, long-range shadows 2, anisotropy 4, motion blur
off, bloom on, SSS on, cloth off, sharpening on at 1.00, VSync off.

## Known issues with this setup

- **Ambient occlusion is on (`AmbientOcclusion=3`).** SSBC AO assumes a centred view, and projection mode 2 is
  off-centre. AO was the cause of the earlier mode-2 light leak, and the user still sees some leak with this setup, to
  be checked.
- Volumetric fog follows the head.

## Why GRB.ini keeps reverting (not confirmed)

The game keeps a 1-byte file, `BOOT`, next to GRB.ini. It held `0x01` after this session. It was written at 10:22,
about when the frame cap was changed in the menu, not at the 10:13 launch. Other Ubisoft games use a marker like this
to detect a crash after a settings change, and they reset graphics on the next launch. If that is what happens here,
closing the game in a way that skips its clean shutdown (killing it, a crash) would explain both reverts. Restore from
this folder when it happens.
