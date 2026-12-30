# Copies the built proxy, the 64-bit openvr_api.dll and NVIDIA's nvngx_dlss.dll (DLSS / DLAA, 2026-12-18: NGX loads it from
# the exe folder) into the game folder. -Uninstall removes them again.
# (VULKAN HOST, feature/vulkan, 2026-12-30: the same DLL also goes in as dinput8.dll -- the entry into GRB_vulkan.exe, the game's own
# Vulkan renderer; each copy picks its role from its own file name and the exe: dxgi.dll is the mod in GRB.exe, dinput8.dll the mod in
# GRB_vulkan.exe, every other copy only forwards to the real System32 DLL and stays silent.)
param([string]$Game = 'E:\SteamLibrary\steamapps\common\Ghost Recon Breakpoint', [switch]$Uninstall)
$ErrorActionPreference = 'Stop'
$root = Resolve-Path (Join-Path $PSScriptRoot '..\..')
if ($Uninstall) {
    foreach ($f in 'dxgi.dll', 'dinput8.dll', 'openvr_api.dll', 'nvngx_dlss.dll') { if (Test-Path "$Game\$f") { Remove-Item "$Game\$f"; Write-Host "removed $f" } }
    exit 0
}
if (-not (Test-Path "$Game\GRB.exe")) { throw "GRB.exe not found in $Game" }
Copy-Item -Force "$PSScriptRoot\build\dxgi.dll" "$Game\dxgi.dll"
Copy-Item -Force "$PSScriptRoot\build\dxgi.dll" "$Game\dinput8.dll"
Copy-Item -Force "$root\third_party\openvr\bin\openvr_api.dll" "$Game\openvr_api.dll"
$ngx = "$root\third_party\dlss\lib\Windows_x86_64\rel\nvngx_dlss.dll"
if (Test-Path $ngx) {
    Copy-Item -Force $ngx "$Game\nvngx_dlss.dll"
    Write-Host "installed dxgi.dll + dinput8.dll + openvr_api.dll + nvngx_dlss.dll into $Game (log: $Game\bpvr.log)"
} else {
    # (git-ignored, 59 MB: DLSS / DLAA, off by default, then reports "NGX didn't start" in its dashboard note)
    Write-Host "installed dxgi.dll + dinput8.dll + openvr_api.dll into $Game (log: $Game\bpvr.log); nvngx_dlss.dll not found ($ngx) -- DLSS / DLAA won't start"
}
