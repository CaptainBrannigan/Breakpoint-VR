# Builds the GRB AI Tuner (x64 version.dll proxy) with the newest MSVC + Windows SDK found (no vcvars needed), the same
# compiler setup as the VR mod's src\dll\build.ps1. Output: src\aimod\build\version.dll.
# The menu's shaders (shaders\overlay.hlsl) are compiled with the SDK's fxc into shaders\overlay_vs.h / overlay_ps.h when
# fxc is there (the headers are kept in the repository, so a machine without fxc still builds).
# Fails on any shader compiler / compiler / assembler / linker warning, then checks the imports: Windows' always-present
# system DLLs only -- never version.dll itself (that would load this file again instead of the real one), and never the
# DLLs the mod reaches at run time only when the game has them (d3d11, dxgi, dinput8, XInput, openvr_api).
$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$msvc = Get-ChildItem 'C:\Program Files\Microsoft Visual Studio\*\*\VC\Tools\MSVC\*' -Directory |
    Where-Object { Test-Path "$($_.FullName)\bin\Hostx64\x64\cl.exe" } | Sort-Object Name -Descending | Select-Object -First 1
$kitRoot = 'C:\Program Files (x86)\Windows Kits\10'
$kit = Get-ChildItem "$kitRoot\Include" -Directory | Where-Object { Test-Path "$($_.FullName)\ucrt" } |
    Sort-Object Name -Descending | Select-Object -First 1
$bin = "$($msvc.FullName)\bin\Hostx64\x64"
$env:INCLUDE = "$($msvc.FullName)\include;$($kit.FullName)\ucrt;$($kit.FullName)\um;$($kit.FullName)\shared"
$env:LIB = "$($msvc.FullName)\lib\x64;$kitRoot\Lib\$($kit.Name)\ucrt\x64;$kitRoot\Lib\$($kit.Name)\um\x64"
$out = Join-Path $here 'build'
New-Item -ItemType Directory -Force $out | Out-Null

$warnings = @()
function Invoke-Tool([string]$exe, [string[]]$toolArgs) {
    $lines = & $exe @toolArgs 2>&1 | ForEach-Object { "$_" }
    $code = $LASTEXITCODE
    $lines | ForEach-Object { Write-Host $_ }
    $script:warnings += $lines | Where-Object { $_ -match '(?i)\bwarning\b|\berror\b' }
    if ($code -ne 0) { exit $code }
}

# Shaders (fxc from the newest SDK bin folder that has one).
$fxc = Get-ChildItem "$kitRoot\bin" -Directory -ErrorAction SilentlyContinue | Sort-Object Name -Descending |
    ForEach-Object { "$($_.FullName)\x64\fxc.exe" } | Where-Object { Test-Path $_ } | Select-Object -First 1
$hlsl = "$here\shaders\overlay.hlsl"
if ($fxc) {
    Invoke-Tool $fxc @('/nologo', '/O3', '/T', 'vs_4_0', '/E', 'VSMain', '/Vn', 'g_overlayVs', '/Fh', "$here\shaders\overlay_vs.h", $hlsl)
    Invoke-Tool $fxc @('/nologo', '/O3', '/T', 'ps_4_0', '/E', 'PSMain', '/Vn', 'g_overlayPs', '/Fh', "$here\shaders\overlay_ps.h", $hlsl)
} else {
    Write-Host 'fxc not found: using the shader headers in shaders\ as they are'
}

Invoke-Tool "$bin\ml64.exe" @('/nologo', '/c', "/Fo$out\proxy_stubs.obj", "$here\proxy_stubs.asm")

$src = @(
    "$here\proxy.cpp", "$here\engine.cpp", "$here\behaviour.cpp", "$here\db.cpp", "$here\reflect.cpp", "$here\catalogue.cpp",
    "$here\settings.cpp", "$here\mem.cpp", "$here\log.cpp",
    "$here\ui.cpp", "$here\ui_menu.cpp", "$here\ui_source.cpp", "$here\overlay.cpp", "$here\input.cpp", "$here\vr_tab.cpp"
)
Invoke-Tool "$bin\cl.exe" (@('/nologo', '/std:c++17', '/EHsc', '/O2', '/MT', '/W3', '/DNOMINMAX', '/DWIN32_LEAN_AND_MEAN', '/LD',
    "/Fo$out\\", "/Fe$out\version.dll") + $src + @("$out\proxy_stubs.obj", '/link', "/DEF:$here\version.def", 'kernel32.lib',
    'user32.lib', 'gdi32.lib', 'dxguid.lib'))

if ($warnings.Count) {
    Write-Host "`nBuild produced warnings/errors (treated as a failed build):" -ForegroundColor Red
    $warnings | ForEach-Object { Write-Host "  $_" }
    exit 1
}

Write-Host "`nImports:"
$imports = & "$bin\dumpbin.exe" /nologo /imports "$out\version.dll" | Select-String -Pattern '^\s+\S+\.dll$' | ForEach-Object { $_.Line.Trim() }
$imports | ForEach-Object { Write-Host "  $_" }
if ($imports | Where-Object { $_ -ieq 'version.dll' }) { Write-Host 'version.dll imports itself' -ForegroundColor Red; exit 1 }
$runtimeOnly = $imports | Where-Object { $_ -match '(?i)^(d3d11|dxgi|dinput8|xinput.*|openvr_api)\.dll$' }
if ($runtimeOnly) { Write-Host "imports a DLL it may only reach at run time: $runtimeOnly" -ForegroundColor Red; exit 1 }
Write-Host "`nExports:"
& "$bin\dumpbin.exe" /nologo /exports "$out\version.dll" | Select-String -Pattern '^\s+\d+\s+[0-9A-F]+\s' | ForEach-Object { Write-Host "  $($_.Line.Trim())" }
Write-Host "`nBuilt $out\version.dll"
