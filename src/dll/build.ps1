# Builds the Breakpoint VR proxy (x64 dxgi.dll) with the newest MSVC + Windows SDK found (no vcvars needed).
# Output: src\dll\build\dxgi.dll. Then checks its imports: only system DLLs, never openvr_api.dll.
# (2026-12-18, DLSS / DLAA: NVIDIA's NGX SDK linked statically -- nvsdk_ngx_s.lib, the /MT one, which needs advapi32 -- and its
# nvngx_dlss.dll, which NGX loads itself at run time, copied next to the built dxgi.dll.)
# VULKAN HOST (feature/vulkan, 2026-12-30; analysis/vulkan/entry_interception.md 1.5): the same DLL also serves GRB_vulkan.exe, as
# dinput8.dll -- it exports both sets (dxgi.def) and the build copies build\dxgi.dll to build\dinput8.dll; dllmain.cpp's role switch
# makes only dxgi.dll in GRB.exe and dinput8.dll in GRB_vulkan.exe active. vkhost.cpp (the vulkan-1.dll detours) is compiled with the
# Khronos headers (third_party\vulkan\include; VK_NO_PROTOTYPES in the source: NOTHING Vulkan is linked -- every function is resolved
# at run time). d3d11.dll is DELAY-LOADED: as a static import the dinput8.dll copy would load d3d11.dll at GRB_vulkan.exe's start --
# and with it the game folder's dxgi.dll as d3d11's dxgi.dll import -- and keep it loaded all session (the GRB AI Tuner reads
# "d3d11.dll loaded" as a DX11 game). Now d3d11.dll loads at the mod's first D3D11 call (GRB.exe: the dummy device in InstallPresent,
# the game's own d3d11.dll by then). The import check lists the normal and the delay-loaded imports apart.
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
    "$here\vkhost.cpp", "$here\vkcore.cpp", "$here\vkglass.cpp", "$here\vkao.cpp", "$here\vkscope.cpp", "$here\vktaa.cpp", "$here\vkconst.cpp", "$here\vkhudeye.cpp", "$here\vknvg.cpp", "$here\vkhudcap.cpp", "$here\vknvgcut.cpp", "$here\taa.cpp", "$here\postfx.cpp", "$here\readback.cpp", "$here\rendersize.cpp", "$here\hudeye.cpp", "$here\hudcap.cpp", "$here\suntiles.cpp", "$here\culltrace.cpp", "$here\nvgcut.cpp", "$here\skelview.cpp", "$here\slotview.cpp", "$here\scopeview.cpp", "$here\sharpen.cpp", "$here\smaa.cpp", "$here\vehicle.cpp", "$here\nvg.cpp", "$here\gradelog.cpp", "$here\vrs.cpp", "$here\dxbc.cpp", "$here\glass.cpp", "$here\thermalown.cpp","$here\aerconst.cpp", "$here\aermark.cpp", "$here\viewsteer.cpp", "$here\hudsrc.cpp", "$here\vrhud.cpp", "$here\dlss.cpp", "$here\fs.cpp", "$here\phonewatch.cpp", "$here\audiolistener.cpp", "$here\prof.cpp", "$here\phoenixcensus.cpp", "$here\weaponfeel.cpp", "$here\mechsound.cpp", "$here\reloadlearn.cpp", "$here\binoview.cpp", "$here\scoperender.cpp", "$here\texrecycle.cpp", "$here\featurebank.cpp",
    "$mh\buffer.c", "$mh\hook.c", "$mh\trampoline.c", "$mh\hde\hde64.c"
)
& "$bin\cl.exe" /nologo /std:c++17 /EHsc /O2 /MT /W3 /DNOMINMAX /DWIN32_LEAN_AND_MEAN "/I$root\third_party\vulkan\include" /LD "/Fo$out\\" `
    "/Fe$out\dxgi.dll" $src `
    /link /DEF:"$here\dxgi.def" d3d11.lib /DELAYLOAD:d3d11.dll delayimp.lib user32.lib gdi32.lib advapi32.lib `
    "$root\third_party\nvapi\amd64\nvapi64.lib" "$root\third_party\dlss\lib\Windows_x86_64\x64\nvsdk_ngx_s.lib"
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
# (VULKAN HOST: the same file under GRB_vulkan.exe's entry name -- deploy both into the game folder)
Copy-Item -Force "$out\dxgi.dll" "$out\dinput8.dll"
# (the runtime DLL is git-ignored, 59 MB: a checkout without it still builds -- DLSS / DLAA, off by default, then reports
# "NGX didn't start" in its dashboard note)
$ngx = "$root\third_party\dlss\lib\Windows_x86_64\rel\nvngx_dlss.dll"
if (Test-Path $ngx) { Copy-Item -Force $ngx "$out\nvngx_dlss.dll" }
else { Write-Host "nvngx_dlss.dll not found ($ngx): not copied -- DLSS / DLAA won't start without it (NVIDIA's DLSS SDK into third_party\dlss)" }
# (VULKAN HOST: the imports in two lists -- dumpbin prints the delay-load table after "delay load imports"; d3d11.dll must be there and
# not among the normal imports, and vulkan-1.dll / openvr_api.dll / dxgi.dll / dinput8.dll must be in neither)
$normal = @(); $delayed = @(); $inDelay = $false
foreach ($line in (& "$bin\dumpbin.exe" /nologo /imports "$out\dxgi.dll")) {
    if ($line -match 'delay load imports') { $inDelay = $true; continue }
    if ($line -match '^\s+(\S+\.dll)$') { if ($inDelay) { $delayed += $Matches[1] } else { $normal += $Matches[1] } }
}
Write-Host "`nImports:"
$normal | ForEach-Object { $_ }
Write-Host "`nDelay-loaded imports:"
$delayed | ForEach-Object { $_ }
if ($normal -contains 'd3d11.dll') { Write-Host "WARNING: d3d11.dll is a normal import (not delay-loaded)" }
if ($delayed -notcontains 'd3d11.dll') { Write-Host "WARNING: d3d11.dll is not delay-loaded" }
foreach ($bad in @('vulkan-1.dll', 'openvr_api.dll', 'dxgi.dll', 'dinput8.dll')) {
    if (($normal + $delayed) -contains $bad) { Write-Host "WARNING: $bad is imported -- it must only ever be loaded at run time" }
}
Write-Host "`nExports (dxgi.dll's 5 + dinput8.dll's 6):"
& "$bin\dumpbin.exe" /nologo /exports "$out\dxgi.dll" | Select-String -Pattern '^\s+\d+\s+[0-9A-F]+\s+[0-9A-F]{8}\s+(\S+)' |
    ForEach-Object { $_.Matches[0].Groups[1].Value }
