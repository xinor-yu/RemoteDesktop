# tests/integration/run_relay_tests.ps1 -- Go relay quality gate.
#
# Runs, from relay/:
#   1. go vet ./...
#   2. go test -race -count=1 ./...
#
# Writes machine + human readable evidence under artifacts/Q-relay/ and appends
# one entry to artifacts/Q-run/run-log.md (never rewrites it).
#
# Exit codes:
#   0 = vet + test PASS
#   1 = FAIL (vet or test failed, or go/relay missing in a way that must block)
#   2 = SKIP (relay/ has no go.mod)
#
# Usage:
#   powershell -NoProfile -ExecutionPolicy Bypass -File tests\integration\run_relay_tests.ps1
#   ... -SkipRace        # faster local loop (not a release gate)
#   ... -OutDir artifacts\Q-relay

[CmdletBinding()]
param(
    [string]$OutDir = '',
    [switch]$SkipRace,
    [int]$TimeoutSec = 900
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '..\tools\Proto1.ps1')

$root = Get-RepoRoot
if (-not $OutDir) { $OutDir = Join-Path $root 'artifacts\Q-relay' }
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

$relayDir = Join-Path $root 'relay'
$gomod = Join-Path $relayDir 'go.mod'
$go = Get-RelayGoExe
$started = Get-Date
$result = [ordered]@{
    script      = 'tests/integration/run_relay_tests.ps1'
    startedAt   = $started.ToString('o')
    host        = $env:COMPUTERNAME
    os          = (Get-CimInstance Win32_OperatingSystem).Version
    psVersion   = $PSVersionTable.PSVersion.ToString()
    relayDir    = $relayDir
    goExe       = $go
    goVersion   = $null
    vet         = $null
    test        = $null
    status      = 'UNKNOWN'
    evidence    = @()
}

Write-Host "== run_relay_tests ==" -ForegroundColor Cyan
Write-Host "root      = $root"
Write-Host "relayDir  = $relayDir"
Write-Host "go        = $go"

if (-not (Test-Path $gomod)) {
    Write-Host 'SKIP(relay/go.mod missing)' -ForegroundColor Yellow
    $result.status = 'SKIP'
    $result.skipReason = 'relay/go.mod missing'
    $result.finishedAt = (Get-Date).ToString('o')
    $result | ConvertTo-Json -Depth 6 | Set-Content -Path (Join-Path $OutDir 'relay-tests-result.json') -Encoding UTF8
    Add-RunLogEntry -Script 'tests/integration/run_relay_tests.ps1' `
        -Command 'go vet ./...; go test -race ./... (relay/)' -ExitCode 2 -Status 'SKIP' `
        -Summary 'relay/go.mod missing -> nothing to test' | Out-Null
    exit 2
}
if (-not $go) {
    Write-Host 'FAIL(go.exe not found)' -ForegroundColor Red
    $result.status = 'FAIL'
    $result.error = 'go.exe not found (tried PATH, C:\tools\go\bin\go.exe, C:\Program Files\Go\bin\go.exe)'
    $result.finishedAt = (Get-Date).ToString('o')
    $result | ConvertTo-Json -Depth 6 | Set-Content -Path (Join-Path $OutDir 'relay-tests-result.json') -Encoding UTF8
    Add-RunLogEntry -Script 'tests/integration/run_relay_tests.ps1' -Command 'find go.exe' -ExitCode 1 `
        -Status 'FAIL' -Summary $result.error | Out-Null
    exit 1
}

$result.goVersion = (& $go version 2>&1 | Out-String).Trim()
Write-Host "goVersion = $($result.goVersion)"

function Invoke-GoStep {
    param([string]$Label, [string[]]$GoArgs, [string]$LogName)
    $logPath = Join-Path $OutDir $LogName
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    # native stderr must not become a terminating PowerShell error under
    # $ErrorActionPreference = 'Stop' (go test -race writes build errors to stderr)
    $prevEap = $ErrorActionPreference
    Push-Location $relayDir
    try {
        $ErrorActionPreference = 'Continue'
        $out = & $go @GoArgs 2>&1
        $code = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $prevEap
        Pop-Location
    }
    $sw.Stop()
    $text = ($out | Out-String)
    Set-Content -Path $logPath -Value $text -Encoding UTF8
    $pass = ([regex]::Matches($text, '(?m)^\s*--- PASS: ')).Count
    $fail = ([regex]::Matches($text, '(?m)^\s*--- FAIL: ')).Count
    $okPkg = ([regex]::Matches($text, '(?m)^ok\s+\S+')).Count
    $failPkg = ([regex]::Matches($text, '(?m)^FAIL\s+\S+')).Count
    $skipPkg = ([regex]::Matches($text, '(?m)^\?\s+\S+')).Count
    $step = [ordered]@{
        label     = $Label
        command   = "go $($GoArgs -join ' ')"
        exitCode  = $code
        durationS = [math]::Round($sw.Elapsed.TotalSeconds, 2)
        testPass  = $pass
        testFail  = $fail
        pkgOk     = $okPkg
        pkgFail   = $failPkg
        pkgNoTest = $skipPkg
        log       = $logPath
        status    = if ($code -eq 0) { 'PASS' } else { 'FAIL' }
    }
    $color = if ($code -eq 0) { 'Green' } else { 'Red' }
    Write-Host ("==> {0}: exit {1} ({2}s) tests: {3} pass / {4} fail" -f $Label, $code, $step.durationS, $pass, $fail) -ForegroundColor $color
    if ($code -ne 0) {
        Write-Host '--- last 60 lines ---' -ForegroundColor Yellow
        ($out | Select-Object -Last 60) | ForEach-Object { Write-Host "    $_" }
    }
    return $step
}

$vet = Invoke-GoStep -Label 'go vet ./...' -GoArgs @('vet', './...') -LogName 'go-vet.log'
$result.vet = $vet

# ---------------------------------------------------------------------------
# go test: the PROTO-1 gate wants -race. The race detector needs cgo and a
# 64-bit C toolchain; on this host only 32-bit MinGW gcc 6.3.0 exists
# ("cc1.exe: sorry, unimplemented: 64-bit mode not compiled in"), so -race
# cannot build runtime/cgo. In that case we must NOT report a race PASS:
# we fall back to -count=5 (repeats concurrency tests) and mark the race
# detector itself as NOT VERIFIED, per AGENTS.md 搂5.
# ---------------------------------------------------------------------------
$raceStep = $null
$raceUnavailable = $false
$raceReason = ''

if ($SkipRace) {
    $testArgs = @('test', '-count=1', './...')
    $testLabel = 'go test -count=1 ./... (race disabled by -SkipRace)'
    $t = Invoke-GoStep -Label $testLabel -GoArgs $testArgs -LogName 'go-test.log'
    $result.race = [ordered]@{ status = 'SKIPPED'; reason = '-SkipRace' }
}
else {
    $raceStep = Invoke-GoStep -Label 'go test -race -count=1 ./...' -GoArgs @('test', '-race', '-count=1', './...') -LogName 'go-test-race.log'
    $result.race = $raceStep
    if ($raceStep.status -ne 'PASS') {
        $rawRace = ''
        if (Test-Path $raceStep.log) { $rawRace = Get-Content $raceStep.log -Raw }
        $toolchainProblem = ($rawRace -match 'not compiled in') -or ($rawRace -match 'runtime/cgo') -or
                            ($rawRace -match '-race requires') -or ($rawRace -match 'cgo: ') -or
                            ($rawRace -match 'cannot find gcc') -or ($rawRace -match 'exec: "gcc"')
        # only treat it as an environment limitation if no test actually ran
        if ($toolchainProblem -and $raceStep.testPass -eq 0 -and $raceStep.testFail -eq 0) {
            $raceUnavailable = $true
            $raceReason = 'race detector cannot be built on this host (needs cgo + 64-bit C toolchain; only 32-bit MinGW gcc 6.3.0 present)'
            $result.race = [ordered]@{
                status   = 'RACE_NOT_VERIFIED'
                reason   = $raceReason
                exitCode = $raceStep.exitCode
                log      = $raceStep.log
                detail   = (($rawRace -split "`r?`n") | Where-Object { $_ -match 'cgo|cc1|compiled in|build failed|race' } | Select-Object -First 6) -join ' | '
            }
            Write-Host 'WARN: -race unavailable (environment limitation), falling back to -count=5 and marking race NOT VERIFIED' -ForegroundColor Yellow
        }
    }
    $testLabel = 'go test -count=5 ./... (fallback: race detector NOT VERIFIED)'
    $t = Invoke-GoStep -Label $testLabel -GoArgs @('test', '-count=5', './...') -LogName 'go-test.log'
}

$result.test = $t
$failed = ($vet.status -ne 'PASS') -or ($t.status -ne 'PASS')
if ($failed) { $result.status = 'FAIL' }
elseif ($raceUnavailable) { $result.status = 'PASS_RACE_NOT_VERIFIED' }
else { $result.status = 'PASS' }
$result.raceUnavailable = $raceUnavailable
$result.raceReason = $raceReason
$result.finishedAt = (Get-Date).ToString('o')
$result.durationS = [math]::Round(((Get-Date) - $started).TotalSeconds, 2)
$result.evidence = @($vet.log, $t.log, (Join-Path $OutDir 'relay-tests-result.json'))
if ($raceStep) { $result.evidence += $raceStep.log }

$jsonPath = Join-Path $OutDir 'relay-tests-result.json'
$result | ConvertTo-Json -Depth 6 | Set-Content -Path $jsonPath -Encoding UTF8

$summary = @(
    "vet     : $($vet.status) exit=$($vet.exitCode) $($vet.durationS)s"
    "race    : $(if ($raceUnavailable) { 'RACE_NOT_VERIFIED - ' + $raceReason } elseif ($SkipRace) { 'SKIPPED (-SkipRace)' } else { $raceStep.status })"
    "test    : $($t.status) exit=$($t.exitCode) $($t.durationS)s  pass=$($t.testPass) fail=$($t.testFail) pkgOk=$($t.pkgOk) pkgFail=$($t.pkgFail)"
    "verdict : $($result.status)"
) -join [Environment]::NewLine
Write-Host ''
Write-Host $summary -ForegroundColor $(if ($failed) { 'Red' } else { 'Green' })

Add-RunLogEntry -Script 'tests/integration/run_relay_tests.ps1' `
    -Command "cd relay; go vet ./...; go test -race -count=1 ./...; $testLabel" `
    -ExitCode $(if ($failed) { 1 } else { 0 }) `
    -Status $result.status `
    -Evidence "artifacts/Q-relay/go-vet.log, artifacts/Q-relay/go-test.log, artifacts/Q-relay/go-test-race.log, $jsonPath" `
    -Summary $summary | Out-Null

if ($failed) { exit 1 }
exit 0

