# Matches the skeleton records' 32-bit ids (bytes 12-15) against hashes of every string in strings_all.tsv.
param([string]$Records, [string]$Strings, [string]$Out)
Add-Type -TypeDefinition @"
using System;
public static class H {
    static uint[] table;
    static H() {
        table = new uint[256];
        for (uint i = 0; i < 256; i++) { uint c = i; for (int k = 0; k < 8; k++) c = (c & 1) != 0 ? 0xEDB88320u ^ (c >> 1) : c >> 1; table[i] = c; }
    }
    public static uint Crc(byte[] b) { uint c = 0xFFFFFFFFu; foreach (byte x in b) c = table[(c ^ x) & 0xFF] ^ (c >> 8); return c ^ 0xFFFFFFFFu; }
    public static uint CrcNoXor(byte[] b) { uint c = 0xFFFFFFFFu; foreach (byte x in b) c = table[(c ^ x) & 0xFF] ^ (c >> 8); return c; }
    public static uint Fnv(byte[] b) { uint h = 2166136261u; foreach (byte x in b) { h ^= x; h *= 16777619u; } return h; }
    public static uint Fnv1(byte[] b) { uint h = 2166136261u; foreach (byte x in b) { h *= 16777619u; h ^= x; } return h; }
}
"@
$ids = @{}
foreach ($line in Get-Content $Records) {
    $f = $line -split '\s+'
    if ($f.Count -lt 9) { continue }
    $id = [Convert]::ToUInt32($f[8] + $f[7], 16)
    $ids[$id] = [int]$f[0]
}
"ids: $($ids.Count)"
$found = @{}
$variants = 0
foreach ($line in [System.IO.File]::ReadLines($Strings)) {
    $s = ($line -split "`t")[-1]
    if ($s.Length -lt 2 -or $s.Length -gt 64) { continue }
    foreach ($v in @($s, $s.ToLowerInvariant(), $s.ToUpperInvariant())) {
        $b = [System.Text.Encoding]::ASCII.GetBytes($v)
        foreach ($kind in @('crc', 'crcnx', 'fnv1a', 'fnv1')) {
            $h = switch ($kind) { 'crc' { [H]::Crc($b) } 'crcnx' { [H]::CrcNoXor($b) } 'fnv1a' { [H]::Fnv($b) } 'fnv1' { [H]::Fnv1($b) } }
            $variants++
            if ($ids.ContainsKey($h)) {
                $bone = $ids[$h]
                if (-not $found.ContainsKey($bone)) { $found[$bone] = "$kind $v" }
            }
        }
    }
}
"variants hashed: $variants, bones named: $($found.Count)"
$found.GetEnumerator() | Sort-Object Name | ForEach-Object { "{0,4} {1}" -f $_.Name, $_.Value } | Set-Content $Out
Get-Content $Out | Select-Object -First 60
