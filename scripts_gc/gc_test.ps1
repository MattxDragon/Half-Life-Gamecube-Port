# Build boot.dol, build a test ISO carrying an engine command line, and run it
# hidden in Dolphin. Usage: powershell -File scripts_gc/gc_test.ps1 -Map c1a0 [-MemTrace] [-Seconds 15]
param(
    [string]$Map = "",
    [string]$Pre = "",     # engine args placed before +map (e.g. "+r_picmip 0")
    [switch]$MemTrace,
    [switch]$BigMem,
    [switch]$Dump,
    [switch]$Disc,         # boot the test ISO (disc apploader) instead of boot.dol
    [string]$Bios = "",    # IPL.bin: boot the disc through the real IPL (implies -Disc)
    [int]$Seconds = 15,  # dolphin_run.py hard-caps at 15 s
    [string]$Until = "in game:",
    [string]$Filter = "MEMTRACE\] ----|\[MEM\]|Xash Error|GC-ERR|Host_Error|DSI|ISI|exited|dumped|First GX|maps/.*\.bsp"
)
Set-Location (Split-Path $PSScriptRoot -Parent)
$env:TMP = Join-Path $env:LOCALAPPDATA "Temp"; if ($env:GC_TMP) { $env:TMP = $env:GC_TMP }
$env:TEMP = $env:TMP
$mt = if ($MemTrace) { "GC_MEMTRACE=1" } else { "GC_MEMTRACE=0" }
$bm = if ($BigMem) { "GC_BIGMEM=1" } else { "GC_BIGMEM=0" }
Remove-Item build_gc/xash_gc.elf -ErrorAction SilentlyContinue
Get-ChildItem build_gc -Recurse -Filter "memtrace_gamecube*.o" | Remove-Item  # its flags depend on GC_MEMTRACE  # relink so link-time flags always apply
$out = & make -f Makefile.gamecube -j8 $mt $bm 2>&1 | ForEach-Object { "$_" }
if ($LASTEXITCODE -ne 0) { $out | Select-Object -Last 30; exit 1 }
($out | Where-Object { $_ -match '\berror\b|undefined reference' }) -join "`n"
$args_file = "build_gc/xash_args_test.txt"
if ($Map) { Set-Content -Path $args_file -Value "$Pre +map $Map".Trim() -Encoding ascii } else { Set-Content -Path $args_file -Value "" -Encoding ascii }
python scripts_gc/mk_gc_iso.py --dol build_gc/boot.dol --apploader build_gc/apploader.bin --valve valve --out build_gc/hl_gc_test.iso --args-file $args_file | Out-Null
$cfgargs = @("--iso", "build_gc/hl_gc_test.iso"); if ($BigMem) { $cfgargs += "--bigmem" }; if ($Dump) { $cfgargs += "--dump-frames" }; if ($Bios) { $cfgargs += @("--bios", $Bios); $Disc = $true }
python scripts_gc/dolphin_test_config.py @cfgargs | Out-Null
$runargs = @("--seconds", $Seconds, "--until", $Until); if ($Disc) { $runargs += @("--boot", "build_gc/hl_gc_test.iso") }
python scripts_gc/dolphin_run.py @runargs | Select-String -Pattern $Filter | ForEach-Object { $_.Line }
