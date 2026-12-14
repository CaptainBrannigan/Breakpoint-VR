# Extracts named shaders from the game's engine shader container (shadercontainer_engine_win64_f.dll) and disassembles
# them with fxc. The container exports, per shader, sg_<name> (the bytecode, or a pointer to it) and g_<name>_size.
#   .\Extract-ContainerShader.ps1 HDRLighting_THERMAL_ps HDRLighting_ps
#   .\Extract-ContainerShader.ps1 -List Thermal          (names containing "Thermal")
# Output: C:\Dev\VR Mod\Breakpoint\analysis\shaders\<name>.dxbc and <name>.asm
param(
    [Parameter(Position = 0, ValueFromRemainingArguments = $true)][string[]]$Names,
    [string]$List,
    [string]$Container = "E:\SteamLibrary\steamapps\common\Ghost Recon Breakpoint\shadercontainer_engine_win64_f.dll",
    [string]$Out = "C:\Dev\VR Mod\Breakpoint\analysis\shaders"
)
$code = @'
using System; using System.Collections.Generic; using System.IO; using System.Text;
public static class PeExports {
    static byte[] f; static int nsec, secTable; static ulong imageBase;
    static uint U32(long o) { return BitConverter.ToUInt32(f, (int)o); }
    static ushort U16(long o) { return BitConverter.ToUInt16(f, (int)o); }
    public static long Off(uint rva) {
        for (int i = 0; i < nsec; ++i) { long s = secTable + 40 * i; uint va = U32(s + 12), vs = U32(s + 8), raw = U32(s + 20), rs = U32(s + 16);
            if (rva >= va && rva < va + Math.Max(vs, rs)) return raw + (rva - va); }
        return -1;
    }
    public static Dictionary<string, uint> Load(string path) {
        f = File.ReadAllBytes(path); int pe = (int)U32(0x3C); nsec = U16(pe + 6); int opt = pe + 24; int optSize = U16(pe + 20);
        imageBase = BitConverter.ToUInt64(f, opt + 24); secTable = opt + optSize;
        uint expRva = U32(opt + 112); long e = Off(expRva); uint n = U32(e + 24); long funcs = Off(U32(e + 28)), names = Off(U32(e + 32)), ords = Off(U32(e + 36));
        var d = new Dictionary<string, uint>();
        for (uint i = 0; i < n; ++i) { long no = Off(U32(names + 4 * i)); int len = 0; while (f[no + len] != 0) ++len;
            d[Encoding.ASCII.GetString(f, (int)no, len)] = U32(funcs + 4 * U16(ords + 2 * i)); }
        return d;
    }
    public static byte[] Shader(Dictionary<string, uint> d, string name) {
        uint dataRva, sizeRva; if (!d.TryGetValue("sg_" + name, out dataRva) || !d.TryGetValue("g_" + name + "_size", out sizeRva)) return null;
        int size = (int)U32(Off(sizeRva)); long o = Off(dataRva);
        if (!(f[o] == 'D' && f[o + 1] == 'X' && f[o + 2] == 'B' && f[o + 3] == 'C')) { ulong va = BitConverter.ToUInt64(f, (int)o); o = Off((uint)(va - imageBase)); }
        if (o < 0 || !(f[o] == 'D' && f[o + 1] == 'X' && f[o + 2] == 'B' && f[o + 3] == 'C')) return null;
        var b = new byte[size]; Array.Copy(f, o, b, 0, size); return b;
    }
}
'@
Add-Type -TypeDefinition $code
$exports = [PeExports]::Load($Container)
if ($List) {
    $exports.Keys | Where-Object { $_ -like "sg_*" -and $_ -match $List } | ForEach-Object { $_.Substring(3) } | Sort-Object
    return
}
New-Item -ItemType Directory -Force $Out | Out-Null
$fxc = "C:\Program Files (x86)\Windows Kits\10\bin\10.0.22621.0\x64\fxc.exe"
foreach ($n in $Names) {
    $b = [PeExports]::Shader($exports, $n)
    if (-not $b) { "$n : not found"; continue }
    $bin = Join-Path $Out "$n.dxbc"; $asm = Join-Path $Out "$n.asm"
    [System.IO.File]::WriteAllBytes($bin, $b)
    & $fxc /nologo /dumpbin /Fc $asm $bin | Out-Null
    "{0} : {1} bytes -> {2}" -f $n, $b.Length, $asm
}
