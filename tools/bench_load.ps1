# Loading benchmark: boot, walk into a level (PEGGLE2_AUTOPRESS=A) and total how late frames
# were, from the runtime's "[frames]" lines (logged every 10 s).
# Usage: powershell -NoProfile -ExecutionPolicy Bypass -File tools\bench_load.ps1 [-Runs 3] [-Seconds 45] [-Label name] [-Background] [-Aim] [-Spikes] [-BuildDir build\runtime] [-GameDir path]
#   game late ms   = time past 34.5 ms, summed over every late game frame (VdSwap to VdSwap)
#   shown late ms  = the same for frames reaching the screen (presents of a new frame)
param([int]$Runs = 3, [int]$Seconds = 45, [string]$Label = '', [switch]$Spikes, [switch]$Background, [switch]$Aim, [string]$BuildDir = 'build\runtime', [string]$GameDir = '')

$root = Split-Path -Parent $PSScriptRoot
$runDir = if ([System.IO.Path]::IsPathRooted($BuildDir)) { $BuildDir } else { Join-Path $root $BuildDir }
if (!$GameDir) {
    $GameDir = Join-Path $root 'game'
    if (!(Test-Path "$GameDir\Default.xex")) { $GameDir = Join-Path $runDir 'game' }
}
$GameDir = (Resolve-Path -LiteralPath $GameDir -ErrorAction Stop).Path
if (!(Test-Path "$GameDir\Default.xex")) { throw "Missing Default.xex in $GameDir" }
$rows = @()
for ($i = 1; $i -le $Runs; $i++) {
    # Start-Process inherits this environment. Restore it even if launch fails so
    # an interactive PowerShell session cannot leave later games muted or hidden.
    $settings = @{
        PEGGLE2_AUTOPRESS   = 'A'
        PEGGLE2_PROFILE     = $(if ($Spikes) { 'spikes' } else { $null })
        PEGGLE2_TEST_AIM    = $(if ($Aim) { '1' } else { $null })
        PEGGLE2_TEST_HIDDEN = $(if ($Background) { '1' } else { $null })
        PEGGLE2_TEST_MUTE   = $(if ($Background) { '1' } else { $null })
    }
    $saved = @{}
    try {
        foreach ($key in $settings.Keys) {
            $saved[$key] = [Environment]::GetEnvironmentVariable($key)
            [Environment]::SetEnvironmentVariable($key, $settings[$key])
        }
        $exe = Join-Path $runDir 'Peggle2.exe'
        $p = Start-Process -FilePath $exe -WorkingDirectory $runDir -ArgumentList "`"$GameDir`"" -PassThru -ErrorAction Stop `
            -RedirectStandardOutput (Join-Path $runDir 'bench_stdout.txt') -RedirectStandardError (Join-Path $runDir 'bench_stderr.txt')
    } finally {
        foreach ($key in $saved.Keys) { [Environment]::SetEnvironmentVariable($key, $saved[$key]) }
    }
    $null = $p.Handle
    $alive = -not $p.WaitForExit($Seconds * 1000)
    if ($alive) { $p.Kill(); $p.WaitForExit() }
    $cpu = $p.TotalProcessorTime.TotalSeconds
    Start-Sleep -Milliseconds 300
    $lines = Get-Content (Join-Path $runDir 'peggle2_runtime.log')
    $r = [ordered]@{ Run = $i; GameLate = 0.0; ShownLate = 0.0; Over50 = 0; Over100 = 0; MaxMs = 0.0 }
    foreach ($l in $lines) {
        if ($l -match '\[frames\] game swaps: \d+, avg [\d.]+ ms, max ([\d.]+) ms, late by ([\d.]+) ms.*<=67 (\d+) <=100 (\d+) <=250 (\d+) >250 (\d+)') {
            $r.MaxMs = [Math]::Max($r.MaxMs, [double]$Matches[1])
            $r.GameLate += [double]$Matches[2]
            $r.Over50 += [int]$Matches[3] + [int]$Matches[4] + [int]$Matches[5] + [int]$Matches[6]
            $r.Over100 += [int]$Matches[5] + [int]$Matches[6]
        }
        elseif ($l -match '\[frames\] new frames shown: \d+, avg [\d.]+ ms, max [\d.]+ ms, late by ([\d.]+) ms') {
            $r.ShownLate += [double]$Matches[1]
        }
    }
    $crash = ($lines | Select-String '==== CRASH|==== indirect').Count
    if ($crash -or !$alive -or !$r.MaxMs) { throw "Invalid benchmark run $i. Check $runDir\peggle2_runtime.log" }
    $row = [pscustomobject]$r
    $rows += $row
    Write-Output ("{0} run {1}: game frames late by {2:N0} ms in total ({3} over 50 ms, {4} over 100 ms, worst {5:N1} ms); shown frames late by {6:N0} ms, CPU {7:N1} s" -f `
        $Label, $i, $row.GameLate, $row.Over50, $row.Over100, $row.MaxMs, $row.ShownLate, $cpu)
}
$g = $rows | Measure-Object GameLate -Average -Minimum -Maximum
$s = $rows | Measure-Object ShownLate -Average
Write-Output ("{0} mean: game frames late by {1:N0} ms (min {2:N0}, max {3:N0}), shown frames late by {4:N0} ms, {5:N1} frames over 100 ms per run ({6} runs)" -f `
    $Label, $g.Average, $g.Minimum, $g.Maximum, $s.Average, ($rows | Measure-Object Over100 -Average).Average, $Runs)
