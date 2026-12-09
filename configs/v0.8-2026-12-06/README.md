# Settings as of v0.8 (2026-12-06): a backup

`bpvr_settings.ini` here is the user's dashboard settings at v0.8 (commit 4bce6a7). Unlike v0.75, these are NOT the code
defaults (`src/dll/settings.h`); the keys that differ from the defaults:

| Key | This file | Code default |
|---|---|---|
| AnimKeepTorso | 0 | 1 |
| HipsHeightOnly | 0 | 1 |
| HoldRootWhileFiring | 0 | 1 |
| RootMode | 0 | 3 |
| StandingHeightCm | 91 | 141.5 |
| MagGrabRadiusCm | 20 | 7 |
| AdsSpeedForward / Lateral / Backward | 0.85 / 0.75 / 0.60 | 0.70 / 0.65 / 0.50 |

`GRB.ini` is the game's own settings file at the same time (`%USERPROFILE%\Documents\My Games\Ghost Recon
Breakpoint\GRB.ini`), unchanged since v0.75.

The game's ADS view option must still be first person (see `../v0.75-2026-12-03/README.md`).

## Restoring

With the game closed:

```powershell
Copy-Item "C:\Dev\VR Mod\Breakpoint\Files\configs\v0.8-2026-12-06\GRB.ini" "$env:USERPROFILE\Documents\My Games\Ghost Recon Breakpoint\GRB.ini"
```

```powershell
Copy-Item "C:\Dev\VR Mod\Breakpoint\Files\configs\v0.8-2026-12-06\bpvr_settings.ini" "E:\SteamLibrary\steamapps\common\Ghost Recon Breakpoint\bpvr_settings.ini"
```
