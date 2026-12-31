# Builds and runs nvgcuttest (NVG LENS CUT IN THE VULKAN HOST, 2026-12-31: the DLL's slot pass / gather compute and the goggles' kill twins
# on a standalone Vulkan device; x64, newest MSVC + Windows SDK found, no vcvars needed). Test shaders compiled with DXC -spirv.
param([string]$Dxc = 'C:\Dev\VR Mod\Tools\dxc_2026_11_26\extracted\bin\x64\dxc.exe')
$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$root = Resolve-Path (Join-Path $here '..\..')
$msvc = Get-ChildItem 'C:\Program Files\Microsoft Visual Studio\*\*\VC\Tools\MSVC\*' -Directory |
    Where-Object { Test-Path "$($_.FullName)\bin\Hostx64\x64\cl.exe" } | Sort-Object Name -Descending | Select-Object -First 1
$kitRoot = 'C:\Program Files (x86)\Windows Kits\10'
$kit = Get-ChildItem "$kitRoot\Include" -Directory | Where-Object { Test-Path "$($_.FullName)\ucrt" } | Sort-Object Name -Descending | Select-Object -First 1
$env:INCLUDE = "$($msvc.FullName)\include;$($kit.FullName)\ucrt;$($kit.FullName)\um;$($kit.FullName)\shared"
$env:LIB = "$($msvc.FullName)\lib\x64;$kitRoot\Lib\$($kit.Name)\ucrt\x64;$kitRoot\Lib\$($kit.Name)\um\x64"
$out = Join-Path $here 'build\nvgcuttest'
New-Item -ItemType Directory -Force $out | Out-Null
$hlsl = @{
    'vs_full'  = 'float4 main(uint id : SV_VertexID) : SV_Position { float2 p = float2((id << 1) & 2, id & 2) * 2.0 - 1.0; return float4(p, 0.5, 1.0); }'
    'ps_early' = '[earlydepthstencil] float4 main(float4 pos : SV_Position) : SV_Target { float4 c = float4(1.0, 0.5, 0.25, 1.0); [branch] if (pos.x > 40.0) { c = float4(0.25, 0.5, 1.0, 1.0); } return c; }'
}
foreach ($k in $hlsl.Keys) { Set-Content -Encoding ascii -Path "$out\$k.hlsl" -Value $hlsl[$k] }
& $Dxc -spirv '-fspv-target-env=vulkan1.0' -T vs_6_0 -E main -Fo "$out\vs_full.spv" "$out\vs_full.hlsl"; if ($LASTEXITCODE) { exit 1 }
& $Dxc -spirv '-fspv-target-env=vulkan1.0' -T ps_6_0 -E main -Fo "$out\ps_early.spv" "$out\ps_early.hlsl"; if ($LASTEXITCODE) { exit 1 }
& "$($msvc.FullName)\bin\Hostx64\x64\cl.exe" /nologo /std:c++17 /EHsc /O2 /W3 /DNOMINMAX /DWIN32_LEAN_AND_MEAN "/I$root\src\dll" `
    "/I$root\third_party\vulkan\include" "/Fo$out\\" "/Fe$out\nvgcuttest.exe" "$here\nvgcuttest.cpp"
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& "$out\nvgcuttest.exe" "$out\vs_full.spv" "$out\ps_early.spv"
exit $LASTEXITCODE
