# Builds the Breakpoint VR proxy (x64 dxgi.dll) with the newest MSVC + Windows SDK found (no vcvars needed).
# Output: src\dll\build\dxgi.dll. Then checks its imports: only system DLLs, never openvr_api.dll.
# (2026-12-18, DLSS / DLAA: NVIDIA's NGX SDK linked statically -- nvsdk_ngx_s.lib, the /MT one, which needs advapi32 -- and its
# nvngx_dlss.dll, which NGX loads itself at run time, copied next to the built dxgi.dll.)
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
    "$here\taa.cpp", "$here\postfx.cpp", "$here\readback.cpp", "$here\rendersize.cpp", "$here\hudeye.cpp", "$here\hudcap.cpp", "$here\suntiles.cpp", "$here\culltrace.cpp", "$here\nvgcut.cpp", "$here\skelview.cpp", "$here\slotview.cpp", "$here\scopeview.cpp", "$here\sharpen.cpp", "$here\smaa.cpp", "$here\vehicle.cpp", "$here\nvg.cpp", "$here\gradelog.cpp", "$here\vrs.cpp", "$here\dxbc.cpp", "$here\glass.cpp", "$here\thermalown.cpp","$here\aerconst.cpp", "$here\aermark.cpp", "$here\viewsteer.cpp", "$here\hudsrc.cpp", "$here\vrhud.cpp", "$here\dlss.cpp", "$here\fs.cpp", "$here\phonewatch.cpp", "$here\audiolistener.cpp", "$here\prof.cpp", "$here\phoenixcensus.cpp", "$here\weaponfeel.cpp", "$here\mechsound.cpp", "$here\reloadlearn.cpp", "$here\binoview.cpp", "$here\scoperender.cpp",
    "$mh\buffer.c", "$mh\hook.c", "$mh\trampoline.c", "$mh\hde\hde64.c"
)
& "$bin\cl.exe" /nologo /std:c++17 /EHsc /O2 /MT /W3 /DNOMINMAX /DWIN32_LEAN_AND_MEAN /LD "/Fo$out\\" "/Fe$out\dxgi.dll" $src `
    /link /DEF:"$here\dxgi.def" d3d11.lib user32.lib gdi32.lib advapi32.lib "$root\third_party\nvapi\amd64\nvapi64.lib" `
    "$root\third_party\dlss\lib\Windows_x86_64\x64\nvsdk_ngx_s.lib"
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
# (the runtime DLL is git-ignored, 59 MB: a checkout without it still builds -- DLSS / DLAA, off by default, then reports
# "NGX didn't start" in its dashboard note)
$ngx = "$root\third_party\dlss\lib\Windows_x86_64\rel\nvngx_dlss.dll"
if (Test-Path $ngx) { Copy-Item -Force $ngx "$out\nvngx_dlss.dll" }
else { Write-Host "nvngx_dlss.dll not found ($ngx): not copied -- DLSS / DLAA won't start without it (NVIDIA's DLSS SDK into third_party\dlss)" }
Write-Host "`nImports:"
& "$bin\dumpbin.exe" /nologo /imports "$out\dxgi.dll" | Select-String -Pattern '^\s+\S+\.dll$' | ForEach-Object { $_.Line.Trim() }
