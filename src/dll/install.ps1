# Copies the built proxy, the 64-bit openvr_api.dll and NVIDIA's nvngx_dlss.dll (DLSS / DLAA, 2026-12-18: NGX loads it from
# the exe folder) into the game folder. -Uninstall removes them again.
# (VULKAN HOST, feature/vulkan, 2026-12-30: the same DLL also goes in as dinput8.dll -- the entry into GRB_vulkan.exe, the game's own
# Vulkan renderer; each copy picks its role from its own file name and the exe: dxgi.dll is the mod in GRB.exe, dinput8.dll the mod in
# GRB_vulkan.exe, every other copy only forwards to the real System32 DLL and stays silent.)
# (VERIFY ROUND, 2026-12-30, integration_review.md D1: dinput8.dll is also the file name Breakpoint's community plugin loaders use --
# Fox7 Plugin Loader, Priler's GRB Tweaks (src\aimod\NOTES.md). Before, an install overwrote one without a word -- its plugins then
# stopped loading in GRB.exe too -- and -Uninstall deleted whatever dinput8.dll was there. Now a dinput8.dll counts as ours only when it
# holds the export name CreateDXGIFactory2 AND the mod's log banner "Breakpoint VR loaded" (a universal ASI loader exports dxgi.dll's
# names too); any other is kept, once, as dinput8.dll.bpvr_original, which the mod chain-loads by its full path (dllmain.cpp RealDi), so
# both mods run. -Uninstall deletes dinput8.dll only if it is ours, then puts the kept one back.)
param([string]$Game = 'E:\SteamLibrary\steamapps\common\Ghost Recon Breakpoint', [switch]$Uninstall)
$ErrorActionPreference = 'Stop'
$root = Resolve-Path (Join-Path $PSScriptRoot '..\..')
function Test-BpvrDll([string]$Path) {
    (Test-Path -LiteralPath $Path) -and
        (Select-String -LiteralPath $Path -Pattern 'CreateDXGIFactory2' -SimpleMatch -Quiet) -and
        (Select-String -LiteralPath $Path -Pattern 'Breakpoint VR loaded' -SimpleMatch -Quiet)
}
$d8 = Join-Path $Game 'dinput8.dll'
$d8Kept = "$d8.bpvr_original"
if ($Uninstall) {
    foreach ($f in 'dxgi.dll', 'openvr_api.dll', 'nvngx_dlss.dll') { if (Test-Path "$Game\$f") { Remove-Item "$Game\$f"; Write-Host "removed $f" } }
    if (Test-Path -LiteralPath $d8) {
        if (Test-BpvrDll $d8) { Remove-Item -LiteralPath $d8; Write-Host "removed dinput8.dll" }
        else { Write-Warning "dinput8.dll is not Breakpoint VR's (another mod's?): left in place" }
    }
    if (Test-Path -LiteralPath $d8Kept) {
        if (Test-BpvrDll $d8Kept) { Remove-Item -LiteralPath $d8Kept; Write-Host "removed dinput8.dll.bpvr_original (a copy of Breakpoint VR)" }
        elseif ((Test-Path -LiteralPath $d8) -and (Get-FileHash -LiteralPath $d8).Hash -eq (Get-FileHash -LiteralPath $d8Kept).Hash) {
            # (re-review 2026-12-30, S9: the other mod's file was copied back over ours -- the kept one is a duplicate of it)
            Remove-Item -LiteralPath $d8Kept; Write-Host "removed dinput8.dll.bpvr_original (the same file as the dinput8.dll in place)"
        }
        elseif (Test-Path -LiteralPath $d8) { Write-Warning "dinput8.dll.bpvr_original (another mod's dinput8.dll) NOT put back: a dinput8.dll is in the way -- rename it by hand" }
        else { Move-Item -LiteralPath $d8Kept $d8; Write-Host "put back the other mod's dinput8.dll (it was kept as dinput8.dll.bpvr_original)" }
    }
    exit 0
}
if (-not (Test-Path "$Game\GRB.exe")) { throw "GRB.exe not found in $Game" }
# Another mod's dinput8.dll: kept as dinput8.dll.bpvr_original (chain-loaded by the mod). One already kept: the same file goes, a
# different one stops the install -- nothing is overwritten.
if ((Test-Path -LiteralPath $d8) -and -not (Test-BpvrDll $d8)) {
    if (-not (Test-Path -LiteralPath $d8Kept)) {
        Move-Item -LiteralPath $d8 $d8Kept
        Write-Warning ("an existing dinput8.dll (another mod's plugin loader?) was kept as dinput8.dll.bpvr_original: Breakpoint VR loads it " +
            "in turn, from the game's first DirectInput8Create on (if that mod misbehaves now, move dinput8.dll.bpvr_original out of the " +
            "game folder); install.ps1 -Uninstall puts it back as dinput8.dll")
    } elseif ((Get-FileHash -LiteralPath $d8).Hash -eq (Get-FileHash -LiteralPath $d8Kept).Hash) {
        Remove-Item -LiteralPath $d8 # (the very file already kept)
    } elseif (Test-BpvrDll $d8Kept) {
        # (re-review 2026-12-30, S11: the kept file is only a copy of Breakpoint VR -- the other mod's dinput8.dll takes its place)
        Remove-Item -LiteralPath $d8Kept
        Move-Item -LiteralPath $d8 $d8Kept
        Write-Warning ("an existing dinput8.dll (another mod's plugin loader?) was kept as dinput8.dll.bpvr_original, in place of an old copy " +
            "of Breakpoint VR: Breakpoint VR loads it in turn; install.ps1 -Uninstall puts it back as dinput8.dll")
    } else {
        throw "dinput8.dll in $Game is not Breakpoint VR's and dinput8.dll.bpvr_original already holds another one: move one of them away, then run install.ps1 again"
    }
}
Copy-Item -Force "$PSScriptRoot\build\dxgi.dll" "$Game\dxgi.dll"
Copy-Item -Force "$PSScriptRoot\build\dxgi.dll" $d8
Copy-Item -Force "$root\third_party\openvr\bin\openvr_api.dll" "$Game\openvr_api.dll"
$ngx = "$root\third_party\dlss\lib\Windows_x86_64\rel\nvngx_dlss.dll"
if (Test-Path $ngx) {
    Copy-Item -Force $ngx "$Game\nvngx_dlss.dll"
    Write-Host "installed dxgi.dll + dinput8.dll + openvr_api.dll + nvngx_dlss.dll into $Game (log: $Game\bpvr.log)"
} else {
    # (git-ignored, 59 MB: DLSS / DLAA, off by default, then reports "NGX didn't start" in its dashboard note)
    Write-Host "installed dxgi.dll + dinput8.dll + openvr_api.dll into $Game (log: $Game\bpvr.log); nvngx_dlss.dll not found ($ngx) -- DLSS / DLAA won't start"
}
