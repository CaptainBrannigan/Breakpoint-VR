# Copies the built proxy and the 64-bit openvr_api.dll into the game folder. -Uninstall removes them again.
param([string]$Game = 'E:\SteamLibrary\steamapps\common\Ghost Recon Breakpoint', [switch]$Uninstall)
$ErrorActionPreference = 'Stop'
$root = Resolve-Path (Join-Path $PSScriptRoot '..\..')
if ($Uninstall) {
    foreach ($f in 'dxgi.dll', 'openvr_api.dll') { if (Test-Path "$Game\$f") { Remove-Item "$Game\$f"; Write-Host "removed $f" } }
    exit 0
}
if (-not (Test-Path "$Game\GRB.exe")) { throw "GRB.exe not found in $Game" }
Copy-Item -Force "$PSScriptRoot\build\dxgi.dll" "$Game\dxgi.dll"
Copy-Item -Force "$root\third_party\openvr\bin\openvr_api.dll" "$Game\openvr_api.dll"
Write-Host "installed dxgi.dll + openvr_api.dll into $Game (log: $Game\bpvr.log)"
