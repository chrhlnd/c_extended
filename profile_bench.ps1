param(
    [int]$TranspileRuns = 15,
    [int]$BuildRuns = 3
)

$ErrorActionPreference = "Stop"

# Win32 GetProcessMemoryInfo P/Invoke for exact PeakWorkingSetSize after WaitForExit()
Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;

public static class Win32Mem {
    [StructLayout(LayoutKind.Sequential, Size = 72)]
    public struct PROCESS_MEMORY_COUNTERS {
        public uint cb;
        public uint PageFaultCount;
        public UIntPtr PeakWorkingSetSize;
        public UIntPtr WorkingSetSize;
        public UIntPtr QuotaPeakPagedPoolUsage;
        public UIntPtr QuotaPagedPoolUsage;
        public UIntPtr QuotaPeakNonPagedPoolUsage;
        public UIntPtr QuotaNonPagedPoolUsage;
        public UIntPtr PagefileUsage;
        public UIntPtr PeakPagefileUsage;
    }

    [DllImport("psapi.dll", SetLastError = true)]
    public static extern bool GetProcessMemoryInfo(
        IntPtr hProcess,
        out PROCESS_MEMORY_COUNTERS ppsmemCounters,
        uint cb
    );
}
"@

function Measure-CommandStats {
    param(
        [string]$ExePath,
        [string[]]$Arguments,
        [int]$Runs
    )
    $timesMs = @()
    $peakRssKb = @()
    $peakCommitKb = @()

    $fullExe = (Resolve-Path $ExePath).Path

    for ($r = 0; $r -lt $Runs; $r++) {
        $psi = New-Object System.Diagnostics.ProcessStartInfo
        $psi.FileName = $fullExe
        $psi.Arguments = ($Arguments -join " ")
        $psi.UseShellExecute = $false
        $psi.RedirectStandardOutput = $true
        $psi.RedirectStandardError = $true
        $psi.CreateNoWindow = $true

        $sw = [System.Diagnostics.Stopwatch]::StartNew()
        $proc = [System.Diagnostics.Process]::Start($psi)
        $stdout = $proc.StandardOutput.ReadToEnd()
        $stderr = $proc.StandardError.ReadToEnd()
        $proc.WaitForExit()
        $sw.Stop()

        if ($proc.ExitCode -ne 0) {
            throw "Command failed ($ExePath $($psi.Arguments)): exit $($proc.ExitCode)`n$stderr"
        }

        $pmc = New-Object Win32Mem+PROCESS_MEMORY_COUNTERS
        $pmc.cb = [uint32][System.Runtime.InteropServices.Marshal]::SizeOf($pmc)
        $ok = [Win32Mem]::GetProcessMemoryInfo($proc.Handle, [ref]$pmc, $pmc.cb)
        $proc.Dispose()

        $timesMs += $sw.Elapsed.TotalMilliseconds
        if ($ok) {
            $peakRssKb += ([double]$pmc.PeakWorkingSetSize.ToUInt64() / 1024.0)
            $peakCommitKb += ([double]$pmc.PeakPagefileUsage.ToUInt64() / 1024.0)
        }
    }

    $sortedT = $timesMs | Sort-Object
    $medianT = $sortedT[[int]($sortedT.Count / 2)]
    $minT    = $sortedT[0]
    $avgT    = ($timesMs | Measure-Object -Average).Average
    $maxRss  = ($peakRssKb | Measure-Object -Maximum).Maximum
    $avgRss  = ($peakRssKb | Measure-Object -Average).Average
    $avgCom  = ($peakCommitKb | Measure-Object -Average).Average

    return [PSCustomObject]@{
        MinMs      = [math]::Round($minT, 2)
        MedianMs   = [math]::Round($medianT, 2)
        AvgMs      = [math]::Round($avgT, 2)
        AvgRssKB   = [math]::Round($avgRss, 0)
        MaxRssKB   = [math]::Round($maxRss, 0)
        AvgCommitKB = [math]::Round($avgCom, 0)
    }
}

New-Item -ItemType Directory -Force build/bench | Out-Null

Write-Host "=== 1. Building Compiler Binaries (-O2) ===" -ForegroundColor Cyan

# Build C11 version (Stage-0)
$cSrcs = @("src/lexer.c", "src/parser.c", "src/checker.c", "src/codegen.c", "src/main.c")
& gcc -std=c11 -Wall -Wextra -Werror -O2 @cSrcs -o build/bench/ce_c.exe
if ($LASTEXITCODE -ne 0) { throw "Failed building ce_c.exe" }

# Build CE Stage-1 -> Stage-2 (bounds-checked)
& .\build\bench\ce_c.exe build selfhost/main.ce -o build/bench/ce_stage1.exe -O2
if ($LASTEXITCODE -ne 0) { throw "Failed building ce_stage1.exe" }

& .\build\bench\ce_stage1.exe build selfhost/main.ce -o build/bench/ce_ce.exe -O2
if ($LASTEXITCODE -ne 0) { throw "Failed building ce_ce.exe" }

# Build CE Stage-2 with -DCE_NO_BOUNDS_CHECK
& .\build\bench\ce_stage1.exe build selfhost/main.ce -o build/bench/ce_ce_unchecked.exe -O2 -DCE_NO_BOUNDS_CHECK
if ($LASTEXITCODE -ne 0) { throw "Failed building ce_ce_unchecked.exe" }

# Create stripped copies for true code+data size comparison
Copy-Item build/bench/ce_c.exe build/bench/ce_c_stripped.exe -Force
Copy-Item build/bench/ce_ce.exe build/bench/ce_ce_stripped.exe -Force
Copy-Item build/bench/ce_ce_unchecked.exe build/bench/ce_ce_unchecked_stripped.exe -Force
& strip build/bench/ce_c_stripped.exe
& strip build/bench/ce_ce_stripped.exe
& strip build/bench/ce_ce_unchecked_stripped.exe

Write-Host "`n=== 2. Source Code Size Comparison ===" -ForegroundColor Cyan
$cFiles = Get-ChildItem src/*.c, src/*.h
$ceFiles = Get-ChildItem selfhost/*.ce
$cLines = ($cFiles | Get-Content | Measure-Object -Line).Lines
$cBytes = ($cFiles | Measure-Object -Property Length -Sum).Sum
$ceLines = ($ceFiles | Get-Content | Measure-Object -Line).Lines
$ceBytes = ($ceFiles | Measure-Object -Property Length -Sum).Sum

$srcTable = @(
    [PSCustomObject]@{ Implementation = "C11 (src/)";        Files = $cFiles.Count;  Lines = $cLines;  Bytes = $cBytes;  KB = [math]::Round($cBytes / 1024.0, 1) },
    [PSCustomObject]@{ Implementation = "CE  (selfhost/)";   Files = $ceFiles.Count; Lines = $ceLines; Bytes = $ceBytes; KB = [math]::Round($ceBytes / 1024.0, 1) }
)
$srcTable | Format-Table -AutoSize

Write-Host "=== 3. Final Binary Size Comparison (-O2) ===" -ForegroundColor Cyan
$bins = @(
    @{ Name = "ce_c.exe (C11)";                  Raw = "build/bench/ce_c.exe";            Stripped = "build/bench/ce_c_stripped.exe" },
    @{ Name = "ce_ce.exe (CE, bounds-checked)";  Raw = "build/bench/ce_ce.exe";           Stripped = "build/bench/ce_ce_stripped.exe" },
    @{ Name = "ce_ce.exe (CE, no-bounds-check)"; Raw = "build/bench/ce_ce_unchecked.exe"; Stripped = "build/bench/ce_ce_unchecked_stripped.exe" }
)
$binTable = foreach ($b in $bins) {
    $rawSz = (Get-Item $b.Raw).Length
    $strSz = (Get-Item $b.Stripped).Length
    [PSCustomObject]@{
        Binary      = $b.Name
        RawBytes    = $rawSz
        RawKB       = [math]::Round($rawSz / 1024.0, 1)
        StrippedB   = $strSz
        StrippedKB  = [math]::Round($strSz / 1024.0, 1)
    }
}
$binTable | Format-Table -AutoSize

Write-Host "=== 4. Benchmark A: Frontend Check+Transpile of selfhost/main.ce (all 8 modules, $TranspileRuns runs) ===" -ForegroundColor Cyan
# Warmup
& .\build\bench\ce_c.exe selfhost/main.ce -o build/bench/warm.c | Out-Null
& .\build\bench\ce_ce.exe selfhost/main.ce -o build/bench/warm.c | Out-Null
& .\build\bench\ce_ce_unchecked.exe selfhost/main.ce -o build/bench/warm.c | Out-Null

$tC   = Measure-CommandStats -ExePath "build/bench/ce_c.exe"            -Arguments @("selfhost/main.ce", "-o", "build/bench/out_c.c")  -Runs $TranspileRuns
$tCE  = Measure-CommandStats -ExePath "build/bench/ce_ce.exe"           -Arguments @("selfhost/main.ce", "-o", "build/bench/out_ce.c") -Runs $TranspileRuns
$tCEU = Measure-CommandStats -ExePath "build/bench/ce_ce_unchecked.exe" -Arguments @("selfhost/main.ce", "-o", "build/bench/out_ceu.c") -Runs $TranspileRuns

$transpileTable = @(
    [PSCustomObject]@{ Compiler = "ce_c (C11)";               MinMs = $tC.MinMs;   MedianMs = $tC.MedianMs;   AvgMs = $tC.AvgMs;   PeakRSS_KB = $tC.AvgRssKB;   PeakCommit_KB = $tC.AvgCommitKB },
    [PSCustomObject]@{ Compiler = "ce_ce (CE checked)";       MinMs = $tCE.MinMs;  MedianMs = $tCE.MedianMs;  AvgMs = $tCE.AvgMs;  PeakRSS_KB = $tCE.AvgRssKB;  PeakCommit_KB = $tCE.AvgCommitKB },
    [PSCustomObject]@{ Compiler = "ce_ce (CE unchecked)";     MinMs = $tCEU.MinMs; MedianMs = $tCEU.MedianMs; AvgMs = $tCEU.AvgMs; PeakRSS_KB = $tCEU.AvgRssKB; PeakCommit_KB = $tCEU.AvgCommitKB }
)
$transpileTable | Format-Table -AutoSize

Write-Host "=== 5. Benchmark B: Transpile ALL 8 selfhost/*.ce modules individually ($TranspileRuns runs) ===" -ForegroundColor Cyan
$mods = @("arena", "file", "ast", "lexer", "parser", "checker", "codegen", "main")
$allC_ms = 0.0; $allCE_ms = 0.0; $allCEU_ms = 0.0
$maxC_rss = 0; $maxCE_rss = 0; $maxCEU_rss = 0
foreach ($m in $mods) {
    $r1 = Measure-CommandStats -ExePath "build/bench/ce_c.exe"            -Arguments @("selfhost/$m.ce", "-o", "build/bench/m_c_$m.c")   -Runs $TranspileRuns
    $r2 = Measure-CommandStats -ExePath "build/bench/ce_ce.exe"           -Arguments @("selfhost/$m.ce", "-o", "build/bench/m_ce_$m.c")  -Runs $TranspileRuns
    $r3 = Measure-CommandStats -ExePath "build/bench/ce_ce_unchecked.exe" -Arguments @("selfhost/$m.ce", "-o", "build/bench/m_ceu_$m.c") -Runs $TranspileRuns
    $allC_ms   += $r1.MedianMs
    $allCE_ms  += $r2.MedianMs
    $allCEU_ms += $r3.MedianMs
    if ($r1.MaxRssKB -gt $maxC_rss)   { $maxC_rss = $r1.MaxRssKB }
    if ($r2.MaxRssKB -gt $maxCE_rss)  { $maxCE_rss = $r2.MaxRssKB }
    if ($r3.MaxRssKB -gt $maxCEU_rss) { $maxCEU_rss = $r3.MaxRssKB }
}
$allModsTable = @(
    [PSCustomObject]@{ Compiler = "ce_c (C11)";           SumMedianMs = [math]::Round($allC_ms, 2);   MaxPeakRSS_KB = $maxC_rss },
    [PSCustomObject]@{ Compiler = "ce_ce (CE checked)";   SumMedianMs = [math]::Round($allCE_ms, 2);  MaxPeakRSS_KB = $maxCE_rss },
    [PSCustomObject]@{ Compiler = "ce_ce (CE unchecked)"; SumMedianMs = [math]::Round($allCEU_ms, 2); MaxPeakRSS_KB = $maxCEU_rss }
)
$allModsTable | Format-Table -AutoSize

Write-Host "=== 6. Benchmark C: Full 'ce build selfhost/main.ce -O2' (includes GCC link, $BuildRuns runs) ===" -ForegroundColor Cyan
$bC   = Measure-CommandStats -ExePath "build/bench/ce_c.exe"            -Arguments @("build", "selfhost/main.ce", "-o", "build/bench/b_c.exe", "-O2")   -Runs $BuildRuns
$bCE  = Measure-CommandStats -ExePath "build/bench/ce_ce.exe"           -Arguments @("build", "selfhost/main.ce", "-o", "build/bench/b_ce.exe", "-O2")  -Runs $BuildRuns
$bCEU = Measure-CommandStats -ExePath "build/bench/ce_ce_unchecked.exe" -Arguments @("build", "selfhost/main.ce", "-o", "build/bench/b_ceu.exe", "-O2") -Runs $BuildRuns

$buildTable = @(
    [PSCustomObject]@{ Compiler = "ce_c (C11)";           MinMs = $bC.MinMs;   MedianMs = $bC.MedianMs;   AvgMs = $bC.AvgMs;   DriverPeakRSS_KB = $bC.AvgRssKB },
    [PSCustomObject]@{ Compiler = "ce_ce (CE checked)";   MinMs = $bCE.MinMs;  MedianMs = $bCE.MedianMs;  AvgMs = $bCE.AvgMs;  DriverPeakRSS_KB = $bCE.AvgRssKB },
    [PSCustomObject]@{ Compiler = "ce_ce (CE unchecked)"; MinMs = $bCEU.MinMs; MedianMs = $bCEU.MedianMs; AvgMs = $bCEU.AvgMs; DriverPeakRSS_KB = $bCEU.AvgRssKB }
)
$buildTable | Format-Table -AutoSize

Write-Host "=== 7. Benchmark D: Frontend --check-only of selfhost/main.ce (lex + parse + checker, no codegen, $TranspileRuns runs) ===" -ForegroundColor Cyan
$chkC   = Measure-CommandStats -ExePath "build/bench/ce_c.exe"            -Arguments @("selfhost/main.ce", "--check-only") -Runs $TranspileRuns
$chkCE  = Measure-CommandStats -ExePath "build/bench/ce_ce.exe"           -Arguments @("selfhost/main.ce", "--check-only") -Runs $TranspileRuns
$chkCEU = Measure-CommandStats -ExePath "build/bench/ce_ce_unchecked.exe" -Arguments @("selfhost/main.ce", "--check-only") -Runs $TranspileRuns

$checkTable = @(
    [PSCustomObject]@{ Compiler = "ce_c (C11)";           MinMs = $chkC.MinMs;   MedianMs = $chkC.MedianMs;   AvgMs = $chkC.AvgMs;   CodegenDeltaMs = [math]::Round($tC.MedianMs - $chkC.MedianMs, 2);     PeakRSS_KB = $chkC.AvgRssKB },
    [PSCustomObject]@{ Compiler = "ce_ce (CE checked)";   MinMs = $chkCE.MinMs;  MedianMs = $chkCE.MedianMs;  AvgMs = $chkCE.AvgMs;  CodegenDeltaMs = [math]::Round($tCE.MedianMs - $chkCE.MedianMs, 2);   PeakRSS_KB = $chkCE.AvgRssKB },
    [PSCustomObject]@{ Compiler = "ce_ce (CE unchecked)"; MinMs = $chkCEU.MinMs; MedianMs = $chkCEU.MedianMs; AvgMs = $chkCEU.AvgMs; CodegenDeltaMs = [math]::Round($tCEU.MedianMs - $chkCEU.MedianMs, 2); PeakRSS_KB = $chkCEU.AvgRssKB }
)
$checkTable | Format-Table -AutoSize
