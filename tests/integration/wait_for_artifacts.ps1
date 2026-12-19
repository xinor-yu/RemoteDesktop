# tests/integration/wait_for_artifacts.ps1 -- poll for build outputs and run the matching suite once.
#
# The QA gate must not invent results: when a binary is missing we wait for it
# (default 25 min, 30 s interval) and only then execute the real tests. A
# recompiled binary (size/mtime change) triggers a re-run.
#
# Dispatch table:
#   build\x64\Release\common_tests.exe                 -> run it directly
#   build\relay\relayd.exe                             -> run_relay_tests.ps1
#   build\x64\Release\RdpServer.exe + RdpClient.exe    -> run_e2e.ps1 + run_security_tests.ps1
#
# Every execution is appended to artifacts/Q-run/run-log.md by the callee.
# Writes artifacts/Q-run/watch-events.json + watch-heartbeat.txt so a human can
# see progress. Exit 0 when at least one dispatch happened, 3 when the deadline
# passed without any binary appearing, 1 on unexpected error.
#
# Usage:
#   powershell -NoProfile -ExecutionPolicy Bypass -File tests\integration\wait_for_artifacts.ps1
#   ... -TimeoutMin 25 -IntervalSec 30 -RunNowForExisting

[CmdletBinding()]
param(
    [int]$TimeoutMin = 25,
    [int]$IntervalSec = 30,
    [switch]$RunNowForExisting,
    [string]$OutDir = ''
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '..\tools\Proto1.ps1')

$root = Get-RepoRoot
if (-not $OutDir) { $OutDir = Join-Path $root 'artifacts\Q-run' }
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$heartbeat = Join-Path $OutDir 'watch-heartbeat.txt'
$eventsPath = Join-Path $OutDir 'watch-events.json'

$targets = [ordered]@{
    'common_tests' = Join-Path $root 'build\x64\Release\common_tests.exe'
    'relayd'       = Join-Path $root 'build\relay\relayd.exe'
    'RdpServer'    = Join-Path $root 'build\x64\Release\RdpServer.exe'
    'RdpClient'    = Join-Path $root 'build\x64\Release\RdpClient.exe'
}

function Get-Stamp {
    param([string]$Path)
    if (-not (Test-Path $Path)) { return 'missing' }
    $i = Get-Item $Path
    return ('{0}:{1}' -f $i.Length, $i.LastWriteTimeUtc.Ticks)
}

$state = @{}
foreach ($k in $targets.Keys) { $state[$k] = if ($RunNowForExisting) { 'unseen' } else { Get-Stamp $targets[$k] } }

$events = New-Object System.Collections.Generic.List[object]
$dispatches = 0
$started = Get-Date
$deadline = $started.AddMinutes($TimeoutMin)

function Invoke-Step {
    param([string]$Label, [string]$Script, [string[]]$ScriptArgs)
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    $outLog = Join-Path $OutDir ("{0}-{1}.out.log" -f $Label, (Get-Date -Format 'HHmmss'))
    $argList = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', $Script) + $ScriptArgs
    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    $out = & powershell @argList 2>&1
    $code = $LASTEXITCODE
    $ErrorActionPreference = $prevEap
    $sw.Stop()
    $out | Set-Content -Path $outLog -Encoding UTF8
    $events.Add([pscustomobject]@{
            ts         = (Get-Date).ToString('o')
            label      = $Label
            script     = $Script
            exitCode   = $code
            durationS  = [math]::Round($sw.Elapsed.TotalSeconds, 1)
            outputLog  = $outLog
            tail       = (($out | Select-Object -Last 12) -join [Environment]::NewLine)
        })
    $events | ConvertTo-Json -Depth 5 | Set-Content -Path $eventsPath -Encoding UTF8
    Write-Host ("[dispatch] {0} exit={1} in {2}s -> {3}" -f $Label, $code, [math]::Round($sw.Elapsed.TotalSeconds, 1), $outLog)
    return $code
}

Write-Host "watching for artifacts until $($deadline.ToString('HH:mm:ss')) (interval ${IntervalSec}s)"
foreach ($k in $targets.Keys) { Write-Host ("  {0,-12} {1} {2}" -f $k, $targets[$k], (Get-Stamp $targets[$k])) }

while ((Get-Date) -lt $deadline) {
    $now = Get-Date
    Set-Content -Path $heartbeat -Value ("alive {0}  deadline {1}  dispatches {2}" -f $now.ToString('o'), $deadline.ToString('o'), $dispatches) -Encoding UTF8

    # common_tests.exe: run directly
    $p = $targets['common_tests']
    $s = Get-Stamp $p
    if ($s -ne 'missing' -and $s -ne $state['common_tests']) {
        $prevEap = $ErrorActionPreference
        $ErrorActionPreference = 'Continue'
        $out = & $p 2>&1
        $code = $LASTEXITCODE
        $ErrorActionPreference = $prevEap
        $log = Join-Path $OutDir ("common_tests-{0}.log" -f (Get-Date -Format 'HHmmss'))
        $out | Set-Content -Path $log -Encoding UTF8
        $tail = (($out | Select-Object -Last 8) -join [Environment]::NewLine)
        Add-RunLogEntry -Script 'build\x64\Release\common_tests.exe' -Command 'common_tests.exe' -ExitCode $code `
            -Status $(if ($code -eq 0) { 'PASS' } else { 'FAIL' }) -Evidence $log -Summary $tail | Out-Null
        $events.Add([pscustomobject]@{ ts = (Get-Date).ToString('o'); label = 'common_tests'; script = $p; exitCode = $code; durationS = 0; outputLog = $log; tail = $tail })
        $events | ConvertTo-Json -Depth 5 | Set-Content -Path $eventsPath -Encoding UTF8
        Write-Host "[dispatch] common_tests exit=$code"
        $state['common_tests'] = $s
        $dispatches++
    }

    # relayd.exe: go vet + go test (race fallback) gate
    $p = $targets['relayd']
    $s = Get-Stamp $p
    if ($s -ne 'missing' -and $s -ne $state['relayd']) {
        $null = Invoke-Step -Label 'relay-tests' -Script (Join-Path $root 'tests\integration\run_relay_tests.ps1') -ScriptArgs @()
        $state['relayd'] = $s
        $dispatches++
    }

    # server + client: e2e and product security
    $srv = Get-Stamp $targets['RdpServer']
    $cli = Get-Stamp $targets['RdpClient']
    $changed = ($srv -ne 'missing' -and $srv -ne $state['RdpServer']) -or ($cli -ne 'missing' -and $cli -ne $state['RdpClient'])
    if ($srv -ne 'missing' -and $cli -ne 'missing' -and $changed) {
        Write-Host '[dispatch] both client+server present -> e2e'
        $null = Invoke-Step -Label 'e2e' -Script (Join-Path $root 'tests\integration\run_e2e.ps1') -ScriptArgs @()
        Write-Host '[dispatch] security suite'
        $null = Invoke-Step -Label 'security' -Script (Join-Path $root 'tests\security\run_security_tests.ps1') -ScriptArgs @()
        $state['RdpServer'] = $srv
        $state['RdpClient'] = $cli
        $dispatches += 2
    }
    elseif ($changed) {
        # exactly one of them appeared: remember it, keep waiting for the pair
        if ($srv -ne 'missing') { $state['RdpServer'] = $srv }
        if ($cli -ne 'missing') { $state['RdpClient'] = $cli }
        Write-Host "[wait] partial: server=$srv client=$cli (need both for e2e)"
        $events.Add([pscustomobject]@{ ts = (Get-Date).ToString('o'); label = 'partial-binary'; script = ''; exitCode = 0; durationS = 0; outputLog = ''; tail = "server=$srv client=$cli (waiting for both)" })
        $events | ConvertTo-Json -Depth 5 | Set-Content -Path $eventsPath -Encoding UTF8
    }

    $sleepLeft = [int](($deadline - (Get-Date)).TotalSeconds)
    if ($sleepLeft -le 0) { break }
    $nap = [Math]::Min($IntervalSec, $sleepLeft)
    Write-Host ("[wait] {0} no new artifact; next check in {1}s" -f (Get-Date).ToString('HH:mm:ss'), $nap)
    Start-Sleep -Seconds $nap
}

Set-Content -Path $heartbeat -Value ("finished {0}  dispatches {1}" -f (Get-Date).ToString('o'), $dispatches) -Encoding UTF8
$final = @(
    "watcher finished: $($events.Count) event(s), $dispatches dispatch(es)"
    "window: $($started.ToString('o')) -> $((Get-Date).ToString('o'))"
    ($targets.Keys | ForEach-Object { "  {0,-12} {1}" -f $_, (Get-Stamp $targets[$_]) })
) -join [Environment]::NewLine
Write-Host $final
Add-RunLogEntry -Script 'tests/integration/wait_for_artifacts.ps1' `
    -Command ("wait_for_artifacts.ps1 -TimeoutMin {0} -IntervalSec {1}" -f $TimeoutMin, $IntervalSec) `
    -ExitCode $(if ($dispatches -gt 0) { 0 } else { 3 }) `
    -Status $(if ($dispatches -gt 0) { 'DISPATCHED' } else { 'NO-ARTIFACT' }) `
    -Evidence "$eventsPath, $heartbeat" -Summary $final | Out-Null

if ($dispatches -gt 0) { exit 0 }
exit 3



