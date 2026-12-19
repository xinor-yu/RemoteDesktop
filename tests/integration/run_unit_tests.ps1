# tests/integration/run_unit_tests.ps1 -- run the common/ unit-test binary.
#
# build\x64\Release\common_tests.exe is the PROTOCOL/XML/invitation/paths/side-channel
# unit suite (common/tests/common_tests.cpp). A non-zero exit code means at least one
# CHECK failed.
#
# Exit codes: 0 = all checks passed, 1 = failures, 2 = binary missing (SKIP).
#
# Usage: powershell -NoProfile -ExecutionPolicy Bypass -File tests\integration\run_unit_tests.ps1

[CmdletBinding()]
param(
    [string]$Exe = '',
    [string]$OutDir = ''
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '..\tools\Proto1.ps1')

$root = Get-RepoRoot
if (-not $OutDir) { $OutDir = Join-Path $root 'artifacts\Q-unit' }
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$exes = if ($Exe) { @($Exe) } else { @(
        (Join-Path $root 'build\x64\Release\common_tests.exe'),
        (Join-Path $root 'build\x64\Release\ext_tests.exe')
    ) }

Write-Host '=== run_unit_tests ===' -ForegroundColor Cyan
Write-Host "exe = $Exe"

$ran = 0
$failedBin = @()
foreach ($Exe in $exes) {
Write-Host "---- $Exe ----"
if (-not (Test-Path $Exe)) {
    Write-Host 'SKIP(binary missing: common_tests.exe)' -ForegroundColor Yellow
    Add-RunLogEntry -Script 'tests/integration/run_unit_tests.ps1' -Command 'common_tests.exe' -ExitCode 2 `
        -Status 'SKIP' -Summary 'build\x64\Release\common_tests.exe missing' | Out-Null
    continue
}

$sw = [System.Diagnostics.Stopwatch]::StartNew()
$prevEap = $ErrorActionPreference
$ErrorActionPreference = 'Continue'
$out = & $Exe 2>&1
$code = $LASTEXITCODE
$ErrorActionPreference = $prevEap
$sw.Stop()

$ran++
$binName = [System.IO.Path]::GetFileNameWithoutExtension($Exe)
$log = Join-Path $OutDir ("{0}.log" -f $binName)
$out | Set-Content -Path $log -Encoding UTF8
$text = ($out | Out-String)
$checks = 0
$failures = 0
if ($text -match '(\d+)\s+checks,\s+(\d+)\s+failures') {
    $checks = [int]$Matches[1]
    $failures = [int]$Matches[2]
}
$status = if ($code -eq 0) { 'PASS' } else { 'FAIL' }
Write-Host ("$binName.exe: exit={0} checks={1} failures={2} in {3}s" -f $code, $checks, $failures, [math]::Round($sw.Elapsed.TotalSeconds, 2)) -ForegroundColor $(if ($code -eq 0) { 'Green' } else { 'Red' })
Write-Host ($out | Select-Object -Last 6)

$json = [ordered]@{
    script    = 'tests/integration/run_unit_tests.ps1'
    exe       = $Exe
    bin       = $binName
    exitCode  = $code
    checks    = $checks
    failures  = $failures
    durationS = [math]::Round($sw.Elapsed.TotalSeconds, 2)
    status    = $status
    log       = $log
}
$jsonPath = Join-Path $OutDir ("{0}-result.json" -f $binName)
$json | ConvertTo-Json | Set-Content -Path $jsonPath -Encoding UTF8

Add-RunLogEntry -Script 'tests/integration/run_unit_tests.ps1' -Command ("build\x64\Release\{0}.exe" -f $binName) `
    -ExitCode $code -Status $status -Evidence "$log, $jsonPath" `
    -Summary ("checks={0} failures={1} exit={2}`n{3}" -f $checks, $failures, $code, (($out | Select-Object -Last 6) -join [Environment]::NewLine)) | Out-Null

if ($code -ne 0) { $failedBin += $binName }
}

if ($ran -eq 0) { Write-Host 'SKIP: no unit-test binary present'; exit 2 }
if ($failedBin.Count -gt 0) { Write-Host ("FAILED: {0}" -f ($failedBin -join ', ')); exit 1 }
Write-Host 'all unit-test binaries passed'
exit 0


