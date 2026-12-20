# Builds and runs the GRB AI Tuner's offline tests (no game needed), in src\aimod\build\tests:
#  - aimod_tests.exe: the engine pieces (Judy reader, reflection, paths, values, write guard, page-checked reads, hook
#    detection, settings and their scale limits, the catalogue and its curves);
#  - engine_tests.exe: the engine's passes on synthetic records (restores re-resolved, values the game keeps resetting,
#    memory shared by two records, the detection speed curve scales, the safe start, refused writes);
#  - ui_preview.exe: the menu with a fake data source -- every page drawn (preview_*.bmp / .png) and driven by mouse,
#    keyboard and controller navigation, the effects checked;
#  - overlay_test.exe: the in-game overlay and input layers on this machine's real D3D11 / DXGI / DirectInput (Present
#    chaining, drawing, pipeline state kept, input taken and blocked, everything put back);
#  - coexist_test.exe: the overlay's Present hook together with Breakpoint VR's kind of hook (MinHook), both orders;
#  - proxy_smoke.exe: the built version.dll loaded into a non-game process (needs src\aimod\build.ps1 to have run).
$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$mod = Split-Path $here -Parent
$msvc = Get-ChildItem 'C:\Program Files\Microsoft Visual Studio\*\*\VC\Tools\MSVC\*' -Directory |
    Where-Object { Test-Path "$($_.FullName)\bin\Hostx64\x64\cl.exe" } | Sort-Object Name -Descending | Select-Object -First 1
$kitRoot = 'C:\Program Files (x86)\Windows Kits\10'
$kit = Get-ChildItem "$kitRoot\Include" -Directory | Where-Object { Test-Path "$($_.FullName)\ucrt" } |
    Sort-Object Name -Descending | Select-Object -First 1
$bin = "$($msvc.FullName)\bin\Hostx64\x64"
$env:INCLUDE = "$($msvc.FullName)\include;$($kit.FullName)\ucrt;$($kit.FullName)\um;$($kit.FullName)\shared"
$env:LIB = "$($msvc.FullName)\lib\x64;$kitRoot\Lib\$($kit.Name)\ucrt\x64;$kitRoot\Lib\$($kit.Name)\um\x64"
$out = Join-Path $mod 'build\tests'
New-Item -ItemType Directory -Force $out | Out-Null

function Build-Test([string]$name, [string[]]$sources, [string[]]$libs, [string[]]$defines) {
    $lines = & "$bin\cl.exe" /nologo /std:c++17 /EHsc /O2 /MT /W3 /DNOMINMAX /DWIN32_LEAN_AND_MEAN @defines "/Fo$out\\" "/Fe$out\$name.exe" @sources @libs 2>&1 | ForEach-Object { "$_" }
    $code = $LASTEXITCODE
    $lines | ForEach-Object { Write-Host $_ }
    if ($code -ne 0) { exit $code }
    if ($lines | Where-Object { $_ -match '(?i)\bwarning\b' }) { Write-Host "warnings in the $name build" -ForegroundColor Red; exit 1 }
}

Build-Test 'aimod_tests' @("$here\aimod_tests.cpp", "$mod\db.cpp", "$mod\mem.cpp", "$mod\reflect.cpp", "$mod\catalogue.cpp", "$mod\settings.cpp", "$mod\log.cpp") @() @('/DBPAI_TESTS')
& "$out\aimod_tests.exe"
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

# The engine's passes on synthetic records (restores, giving up, shared memory, the curve scales, the safe start,
# refused writes).
Build-Test 'engine_tests' @("$here\engine_tests.cpp", "$mod\engine.cpp", "$mod\behaviour.cpp", "$mod\db.cpp", "$mod\mem.cpp", "$mod\reflect.cpp", "$mod\catalogue.cpp", "$mod\settings.cpp", "$mod\log.cpp") @('user32.lib') @('/DBPAI_TESTS')
& "$out\engine_tests.exe"
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Build-Test 'ui_preview' @("$here\ui_preview.cpp", "$mod\ui_menu.cpp", "$mod\behaviour.cpp", "$mod\catalogue.cpp", "$mod\settings.cpp", "$mod\log.cpp") @('user32.lib', 'gdi32.lib') @()
& "$out\ui_preview.exe" "$out"
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
# The preview images as PNG too (for viewing).
Add-Type -AssemblyName System.Drawing
Get-ChildItem "$out\preview_*.bmp" | ForEach-Object {
    $img = [System.Drawing.Image]::FromFile($_.FullName)
    $img.Save(($_.FullName -replace '\.bmp$', '.png'), [System.Drawing.Imaging.ImageFormat]::Png)
    $img.Dispose()
}

Build-Test 'overlay_test' @("$here\overlay_test.cpp", "$mod\overlay.cpp", "$mod\input.cpp", "$mod\log.cpp", "$mod\mem.cpp") @('user32.lib', 'gdi32.lib', 'd3d11.lib', 'dxguid.lib', 'dinput8.lib') @()
& "$out\overlay_test.exe"
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

# Coexistence with Breakpoint VR's Present hook (MinHook, as the VR mod uses it), in both orders.
$mh = Resolve-Path (Join-Path $mod '..\..\third_party\minhook\src')
Build-Test 'coexist_test' @("$here\coexist_test.cpp", "$mod\overlay.cpp", "$mod\log.cpp", "$mod\mem.cpp", "$mh\buffer.c", "$mh\hook.c", "$mh\trampoline.c", "$mh\hde\hde64.c") @('user32.lib', 'gdi32.lib', 'd3d11.lib') @()
& "$out\coexist_test.exe" vr-first
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& "$out\coexist_test.exe" vr-last
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

# The proxy itself (needs src\aimod\build.ps1 to have run): loaded into a non-game process, forwarded exports checked.
$dll = Join-Path $mod "build\version.dll"
if (Test-Path $dll) {
    Build-Test 'proxy_smoke' @("$here\proxy_smoke.cpp") @() @()
    & "$out\proxy_smoke.exe" $dll
}
exit $LASTEXITCODE
