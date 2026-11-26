# Builds and runs the VR hands tests (x64, newest MSVC + Windows SDK found; no vcvars needed).
# Usage: & "C:\Dev\VR Mod\Breakpoint\Files\src\tests\build_tests.ps1" [-v]
$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$msvc = Get-ChildItem 'C:\Program Files\Microsoft Visual Studio\*\*\VC\Tools\MSVC\*' -Directory |
    Where-Object { Test-Path "$($_.FullName)\bin\Hostx64\x64\cl.exe" } | Sort-Object Name -Descending | Select-Object -First 1
$kitRoot = 'C:\Program Files (x86)\Windows Kits\10'
$kit = Get-ChildItem "$kitRoot\Include" -Directory | Where-Object { Test-Path "$($_.FullName)\ucrt" } |
    Sort-Object Name -Descending | Select-Object -First 1
$env:INCLUDE = "$($msvc.FullName)\include;$($kit.FullName)\ucrt;$($kit.FullName)\um;$($kit.FullName)\shared"
$env:LIB = "$($msvc.FullName)\lib\x64;$kitRoot\Lib\$($kit.Name)\ucrt\x64;$kitRoot\Lib\$($kit.Name)\um\x64"
$out = Join-Path $here 'build'
New-Item -ItemType Directory -Force $out | Out-Null
$vr = Join-Path $here '..\vr'
$src = @("$here\grip_tests.cpp", "$vr\weapon_grip.cpp", "$vr\holsters.cpp", "$vr\control_layout.cpp", "$vr\hands_controller.cpp")
& "$($msvc.FullName)\bin\Hostx64\x64\cl.exe" /nologo /std:c++17 /EHsc /W4 /permissive- "/Fo$out\\" "/Fe$out\grip_tests.exe" $src
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& "$out\grip_tests.exe" @args
exit $LASTEXITCODE
