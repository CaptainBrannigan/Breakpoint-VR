# Builds and runs the offline skeleton-search check (skeleton_test.cpp, which compiles src\dll\game.cpp in).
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
& "$bin\cl.exe" /nologo /std:c++17 /EHsc /O2 /MT /W3 /DNOMINMAX /DWIN32_LEAN_AND_MEAN "/Fo$out\\" "/Fe$out\skeleton_test.exe" `
    "$here\skeleton_test.cpp" "$here\..\dll\log.cpp"
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& "$out\skeleton_test.exe"
$code = $LASTEXITCODE
Write-Host "`n--- bpvr.log (search log) ---"
Get-Content "$out\bpvr.log"
exit $code
