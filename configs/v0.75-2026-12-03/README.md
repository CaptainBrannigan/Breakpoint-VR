# Settings as of v0.75 (2026-12-03): the defaults

`bpvr_settings.ini` here is the user's dashboard settings at v0.75, and the v0.75 code defaults (`src/dll/settings.h`)
are these same values: a fresh install without an ini behaves like this file. The obsolete keys from before v0.75
(`AdsKeepBody`, `AdsStanceMask`, `AdsCameraMode`) were taken out; `CancelAdsCamera=1` replaces `AdsCameraMode=3`.

`GRB.ini` is the game's own settings file at the same time (`%USERPROFILE%\Documents\My Games\Ghost Recon
Breakpoint\GRB.ini`): windowed 3840x2160, no frame cap, game AA + sharpening on, Supersampling 1.00, shadows 3,
volumetric fog 3, screen-space reflections 2, screen-space shadows 0, motion blur 0.

## Game option the mod needs (not in GRB.ini)

**The game's ADS view option must be set to first person**, not over the shoulder (in the game's options menu; it is not
in GRB.ini). The ADS hooks (Cancel ADS camera, the aim behaviors, ADS from alignment, the
shooter-stance root hold) were all built and tested with first-person ADS; the over-the-shoulder ADS likely uses other aim
behaviors / camera setups and may break them.

## Restoring

With the game closed:

```powershell
Copy-Item "C:\Dev\VR Mod\Breakpoint\Files\configs\v0.75-2026-12-03\GRB.ini" "$env:USERPROFILE\Documents\My Games\Ghost Recon Breakpoint\GRB.ini"
```

```powershell
Copy-Item "C:\Dev\VR Mod\Breakpoint\Files\configs\v0.75-2026-12-03\bpvr_settings.ini" "E:\SteamLibrary\steamapps\common\Ghost Recon Breakpoint\bpvr_settings.ini"
```

`StandingHeightCm` (141.5) is this user's standing eye height: others should set their own (0 = use the recenter's).
