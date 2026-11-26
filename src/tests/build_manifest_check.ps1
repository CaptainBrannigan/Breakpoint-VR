# Builds manifest_dump.exe, writes the manifest + default bindings into build\json, and parses each as JSON.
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
$json = Join-Path $out 'json'
New-Item -ItemType Directory -Force $json | Out-Null
& "$($msvc.FullName)\bin\Hostx64\x64\cl.exe" /nologo /std:c++17 /EHsc /MT /DNOMINMAX "/Fo$out\\" "/Fe$out\manifest_dump.exe" `
    "$here\manifest_dump.cpp" "$here\..\dll\log.cpp"
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& "$out\manifest_dump.exe" $json
$bad = 0
foreach ($f in Get-ChildItem $json -Filter *.json) {
    try { Get-Content $f.FullName -Raw | ConvertFrom-Json | Out-Null; Write-Host "OK   $($f.Name)" }
    catch { Write-Host "BAD  $($f.Name): $($_.Exception.Message)"; $bad++ }
}
exit $bad
