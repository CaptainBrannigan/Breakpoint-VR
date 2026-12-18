# Builds the Breakpoint VR proxy (x64 dxgi.dll) with the newest MSVC + Windows SDK found (no vcvars needed).
# Output: src\dll\build\dxgi.dll. Then checks its imports: only system DLLs, never openvr_api.dll.
$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$root = Resolve-Path (Join-Path $here '..\..')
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
$mh = "$root\third_party\minhook\src"
$src = @(
    "$here\dllmain.cpp", "$here\log.cpp", "$here\game.cpp", "$here\hooks.cpp", "$here\stereo.cpp",
    "$here\vr_runtime.cpp", "$here\vr_input.cpp", "$here\crashlog.cpp", "$here\settings.cpp", "$here\dashboard.cpp",
    "$here\taa.cpp", "$here\postfx.cpp", "$here\readback.cpp", "$here\rendersize.cpp", "$here\hudeye.cpp", "$here\suntiles.cpp", "$here\culltrace.cpp", "$here\nvgcut.cpp", "$here\skelview.cpp", "$here\slotview.cpp", "$here\scopeview.cpp", "$here\sharpen.cpp", "$here\smaa.cpp", "$here\vehicle.cpp", "$here\nvg.cpp", "$here\vrs.cpp", "$here\aerconst.cpp", "$here\aermark.cpp", "$here\viewsteer.cpp", "$here\hudsrc.cpp", "$here\vrhud.cpp",
    "$mh\buffer.c", "$mh\hook.c", "$mh\trampoline.c", "$mh\hde\hde64.c"
)
& "$bin\cl.exe" /nologo /std:c++17 /EHsc /O2 /MT /W3 /DNOMINMAX /DWIN32_LEAN_AND_MEAN /LD "/Fo$out\\" "/Fe$out\dxgi.dll" $src `
    /link /DEF:"$here\dxgi.def" d3d11.lib user32.lib gdi32.lib "$root\third_party\nvapi\amd64\nvapi64.lib"
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
Write-Host "`nImports:"
& "$bin\dumpbin.exe" /nologo /imports "$out\dxgi.dll" | Select-String -Pattern '^\s+\S+\.dll$' | ForEach-Object { $_.Line.Trim() }
