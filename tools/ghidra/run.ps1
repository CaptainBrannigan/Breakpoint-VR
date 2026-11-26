# Runs a Ghidra script headless, read-only, against GRB_dump.exe in the Breakpoint project.
# Usage: & "C:\Dev\VR Mod\Breakpoint\Files\tools\ghidra\run.ps1" ExportAllStrings.java
# Script output goes to C:\Dev\VR Mod\Breakpoint\analysis\. The Ghidra GUI must have the project closed (lock).
param([Parameter(Mandatory)][string]$Script, [Parameter(ValueFromRemainingArguments)][string[]]$ScriptArgs)
$ghidra = "C:\Dev\VR Mod\Tools\ghidra_12.1.2_PUBLIC\support\analyzeHeadless.bat"
$log = "C:\Dev\VR Mod\Breakpoint\analysis\headless_last.log"
New-Item -ItemType Directory -Force (Split-Path $log) | Out-Null
$env:GHIDRA_HEADLESS_MAXMEM = "12G"
& $ghidra "C:\Dev\VR Mod\Breakpoint\Ghidra" Breakpoint -process "GRB_dump.exe" -noanalysis -readOnly `
    -scriptPath $PSScriptRoot -postScript $Script @ScriptArgs *> $log
Select-String $log -Pattern 'block |Wrote|ERROR|Exception|LockException' | ForEach-Object Line
