# Maps the shader container as an image (no DllMain, no imports resolved) and writes the named shaders' bytecode out,
# then disassembles each with fxc. Args: -Dll <path> -Out <dir> -Names a,b,c. A name is the export without "sg_":
# "TemporalAA_ps", "HZB_vs"; a name without a stage suffix means a compute shader ("ClusterCulling" = ClusterCulling_cs).
param([string]$Dll, [string]$Out, [string[]]$Names)
$ErrorActionPreference = 'Stop'
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class Sc {
    [DllImport("kernel32", SetLastError = true, CharSet = CharSet.Unicode)]
    public static extern IntPtr LoadLibraryExW(string path, IntPtr file, uint flags);
    [DllImport("kernel32", SetLastError = true, CharSet = CharSet.Ansi)]
    public static extern IntPtr GetProcAddress(IntPtr module, string name);
}
'@
$h = [Sc]::LoadLibraryExW($Dll, [IntPtr]::Zero, 1) # DONT_RESOLVE_DLL_REFERENCES
if ($h -eq [IntPtr]::Zero) { throw "LoadLibraryEx failed: $([Runtime.InteropServices.Marshal]::GetLastWin32Error())" }
New-Item -ItemType Directory -Force $Out | Out-Null
$fxc = 'C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64\fxc.exe'
foreach ($n in $Names) {
    $full = if ($n -match '_(cs|ps|vs|gs|hs|ds)$') { $n } else { "${n}_cs" }
    $p = [Sc]::GetProcAddress($h, "sg_$full")
    $s = [Sc]::GetProcAddress($h, "g_${full}_size")
    if ($p -eq [IntPtr]::Zero -or $s -eq [IntPtr]::Zero) { Write-Host "$n : export missing"; continue }
    $size = [Runtime.InteropServices.Marshal]::ReadInt32($s)
    $code = [Runtime.InteropServices.Marshal]::ReadIntPtr($p)
    $bytes = New-Object byte[] $size
    [Runtime.InteropServices.Marshal]::Copy($code, $bytes, 0, $size)
    $magic = [Text.Encoding]::ASCII.GetString($bytes, 0, 4)
    $file = Join-Path $Out "$n.cso"
    [IO.File]::WriteAllBytes($file, $bytes)
    Write-Host "$n : $size bytes, magic $magic"
    if ($magic -eq 'DXBC') { & $fxc /nologo /dumpbin $file /Fc (Join-Path $Out "$n.asm") | Out-Null }
}
