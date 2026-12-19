# scripts/build/build-go.ps1 — Go build entry point (relay + test tools)
#
# Usage:
#   powershell -NoProfile -ExecutionPolicy Bypass -File scripts\build\build-go.ps1 -Target build
#   -Target: build | test | vet | all | dist | clean
#
# Products:
#   build\relay\relayd.exe              (relay/cmd/relayd)
#   build\tools\netproxy.exe            (tests/weak-network, if present)
#   build\relay\dist\relayd-*           (linux-amd64 / linux-arm64 / windows-amd64, -Target dist)
#
# Requirements: Go >= 1.21 on PATH or at C:\tools\go\bin\go.exe

[CmdletBinding()]
param(
    [ValidateSet('build', 'test', 'vet', 'all', 'dist', 'clean')]
    [string]$Target = 'all',
    [string]$Configuration = 'Release'
)

$ErrorActionPreference = 'Stop'
$script:Root = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
$script:BuildRoot = Join-Path $script:Root 'build'

function Find-Go {
    $candidates = @()
    $cmd = Get-Command go -ErrorAction SilentlyContinue
    if ($cmd) { $candidates += $cmd.Source }
    $candidates += 'C:\tools\go\bin\go.exe'
    $candidates += 'C:\Program Files\Go\bin\go.exe'
    foreach ($c in $candidates) {
        if ($c -and (Test-Path $c)) { return $c }
    }
    throw 'go.exe not found. Install Go 1.21+ or put it at C:\tools\go\bin\go.exe'
}

function Invoke-Go {
    param([string]$Go, [string]$WorkDir, [string[]]$GoArgs, [string]$Label)
    Write-Host "==> $Label" -ForegroundColor Cyan
    Push-Location $WorkDir
    try {
        & $Go @GoArgs 2>&1 | ForEach-Object { Write-Host "    $_" }
        $code = $LASTEXITCODE
    } finally {
        Pop-Location
    }
    if ($code -ne 0) {
        Write-Host "    FAILED ($Label, exit $code)" -ForegroundColor Red
        return $false
    }
    Write-Host "    OK" -ForegroundColor Green
    return $true
}

$go = Find-Go
Write-Host "root = $script:Root"
Write-Host "go   = $go"
& $go version

$relayDir = Join-Path $script:Root 'relay'
$relayOut = Join-Path $script:BuildRoot 'relay'
$proxyDir = Join-Path $script:Root 'tests\weak-network'
$toolOut = Join-Path $script:BuildRoot 'tools'
$failures = 0

if ($Target -eq 'clean') {
    if (Test-Path $relayOut) { Remove-Item $relayOut -Recurse -Force }
    if (Test-Path $toolOut) { Remove-Item $toolOut -Recurse -Force }
    Write-Host 'cleaned build\relay and build\tools' -ForegroundColor Green
    exit 0
}

if (-not (Test-Path (Join-Path $relayDir 'go.mod'))) {
    Write-Host "relay/go.mod not found; nothing to build" -ForegroundColor Yellow
    exit 1
}

New-Item -ItemType Directory -Force -Path $relayOut | Out-Null

if ($Target -in @('build', 'all')) {
    $ok = Invoke-Go -Go $go -WorkDir $relayDir -Label 'go build relayd' `
        -GoArgs @('build', '-trimpath', '-o', (Join-Path $relayOut 'relayd.exe'), './cmd/relayd')
    if (-not $ok) { $failures++ }
}

if ($Target -in @('vet', 'test', 'all')) {
    $ok = Invoke-Go -Go $go -WorkDir $relayDir -Label 'go vet ./...' -GoArgs @('vet', './...')
    if (-not $ok) { $failures++ }
}

if ($Target -in @('test', 'all')) {
    $ok = Invoke-Go -Go $go -WorkDir $relayDir -Label 'go test -race -count=1 ./...' `
        -GoArgs @('test', '-race', '-count=1', './...')
    if (-not $ok) { $failures++ }
}

# Cross-compiled relay binaries for the release package (-Target dist).
# Static (CGO_ENABLED=0), stripped (-s -w), no runtime dependencies on the target.
if ($Target -eq 'dist') {
    $distOut = Join-Path $relayOut 'dist'
    New-Item -ItemType Directory -Force -Path $distOut | Out-Null

    $saved = @{ CGO_ENABLED = $env:CGO_ENABLED; GOOS = $env:GOOS; GOARCH = $env:GOARCH }
    $cross = @(
        @{ os = 'linux';   arch = 'amd64'; name = 'relayd-linux-amd64' },
        @{ os = 'linux';   arch = 'arm64'; name = 'relayd-linux-arm64' },
        @{ os = 'windows'; arch = 'amd64'; name = 'relayd-windows-amd64.exe' }
    )
    foreach ($c in $cross) {
        $env:CGO_ENABLED = '0'
        $env:GOOS = $c.os
        $env:GOARCH = $c.arch
        $ok = Invoke-Go -Go $go -WorkDir $relayDir -Label ("go build " + $c.name) `
            -GoArgs @('build', '-trimpath', '-ldflags', '-s -w', '-o', (Join-Path $distOut $c.name), './cmd/relayd')
        if (-not $ok) { $failures++ }
    }
    foreach ($k in $saved.Keys) {
        if ($null -eq $saved[$k]) { Remove-Item "Env:$k" -ErrorAction SilentlyContinue }
        else { Set-Item "Env:$k" $saved[$k] }
    }
}

# Optional weak-network proxy used by QA.
if (Test-Path (Join-Path $proxyDir 'go.mod')) {
    New-Item -ItemType Directory -Force -Path $toolOut | Out-Null
    $ok = Invoke-Go -Go $go -WorkDir $proxyDir -Label 'go build netproxy' `
        -GoArgs @('build', '-trimpath', '-o', (Join-Path $toolOut 'netproxy.exe'), '.')
    if (-not $ok) { $failures++ }
}

Write-Host ''
if ($failures -gt 0) {
    Write-Host "GO BUILD FAILED ($failures step(s))" -ForegroundColor Red
    exit 1
}
Write-Host 'GO BUILD OK' -ForegroundColor Green
exit 0
