# Full (writable) auto-analysis of GRB_dump.exe in the Breakpoint project. Takes hours; GUI must be closed.
# Backup of the pre-analysis project: C:\Dev\VR Mod\Breakpoint\Ghidra_backup_20261103
$ghidra = "C:\Dev\VR Mod\Tools\ghidra_12.1.2_PUBLIC\support\analyzeHeadless.bat"
$log = "C:\Dev\VR Mod\Breakpoint\analysis\analyze_full.log"
$env:GHIDRA_HEADLESS_MAXMEM = "40G"
& $ghidra "C:\Dev\VR Mod\Breakpoint\Ghidra" Breakpoint -process "GRB_dump.exe" `
    -scriptPath $PSScriptRoot -preScript SetAnalysisOptions.java -postScript CoverageStats.java *> $log
Select-String $log -Pattern 'set |option not found|rsrc size|hist|ERROR|Exception|LockException|ANALYZING|Analysis' | ForEach-Object Line | Select-Object -Last 40
