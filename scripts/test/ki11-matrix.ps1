# scripts/test/ki11-matrix.ps1 — KI-11 round 3 matrix runner.
#
# For each variant x iteration:
#   p0_server_events (server, STA + event sink + framebuffer)  -> invitation.txt
#   p0_byte_dump     (TCP proxy that logs FIN/RST direction)   -> forwards to the real listener
#   RdpClient --diag viewer --direct --invite <address-rewritten invitation>
#
# Variants (one variable at a time):
#   baseline  - no change
#   color32   - RDP_KI11_COLOR32=1  -> IRDPSRAPIViewer::RequestColorDepthChange(32) after Connect
#   nosmart   - RDP_KI11_NOSMART=1  -> put_SmartSizing(FALSE) before Connect
#   reqctrl   - RDP_KI11_REQCTRL=1  -> RequestControl() after Connect
#   grant     - server calls put_ControlLevel(CTRL_LEVEL_INTERACTIVE) on attendee connect
#
# Usage:
#   powershell -NoProfile -ExecutionPolicy Bypass -File scripts\test\ki11-matrix.ps1
#   ... -Variants baseline,color32 -Iterations 1 -HoldSec 12

[CmdletBinding()]
param(
    [string[]]$Variants = @('baseline', 'color32', 'nosmart', 'reqctrl', 'grant'),
    [int]$Iterations = 3,
    [int]$HoldSec = 12,
    [string]$OutRoot = 'artifacts\ki11\matrix',
    [string]$ClientIp = '192.168.5.3'
)

$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
Set-Location $root
New-Item -ItemType Directory -Force -Path $OutRoot | Out-Null
if ($Variants.Count -eq 1 -and $Variants[0] -match ',') { $Variants = $Variants[0] -split ',' }
$rows = New-Object System.Collections.ArrayList

function Stop-Quiet($p) {
    if ($p -and -not $p.HasExited) { try { Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue } catch {} }
}

function Run-One([string]$variant, [int]$i) {
    $dir = Join-Path $OutRoot ("{0}-{1}" -f $variant, $i)
    New-Item -ItemType Directory -Force -Path $dir | Out-Null
    $invite = Join-Path $dir 'invitation.txt'
    Remove-Item $invite -ErrorAction SilentlyContinue

    $serverArgs = @($invite, "$($HoldSec + 8)")
    if ($variant -eq 'grant') { $serverArgs += 'grant' }
    if ($variant -eq 'view') { $serverArgs += 'view' }
    if ($variant -eq 'grantview') { $serverArgs += 'grant-view' }
    $server = Start-Process -FilePath '.\build\x64\Release\p0_server_events.exe' -ArgumentList $serverArgs `
        -PassThru -RedirectStandardOutput (Join-Path $dir 'server.out') -RedirectStandardError (Join-Path $dir 'server.err')
    for ($k = 0; $k -lt 60; $k++) { Start-Sleep -Milliseconds 300; if (Test-Path $invite) { break } }
    if (-not (Test-Path $invite)) { Stop-Quiet $server; return $null }
    Start-Sleep -Milliseconds 700

    $raw = Get-Content $invite -Raw -Encoding UTF8
    $m = [regex]::Matches($raw, '<L P="(\d+)" N="(\d+\.\d+\.\d+\.\d+)"/>')
    if ($m.Count -eq 0) { Stop-Quiet $server; return $null }
    $port = $m[0].Groups[1].Value
    $realIp = $m[0].Groups[2].Value

    $dumper = Start-Process -FilePath '.\build\x64\Release\p0_byte_dump.exe' `
        -ArgumentList @($ClientIp, $port, $realIp, $port, "$($HoldSec + 6)") `
        -PassThru -RedirectStandardOutput (Join-Path $dir 'dumper.out') -RedirectStandardError (Join-Path $dir 'dumper.err')
    Start-Sleep -Milliseconds 1500

    $rewritten = [regex]::Replace($raw, '<L P="\d+" N="[^"]*"/>', '')
    $rewritten = $rewritten -replace '</T></C></E>', ('<L P="' + $port + '" N="' + $ClientIp + '"/></T></C></E>')
    [System.IO.File]::WriteAllText((Join-Path $dir 'rewritten.txt'), $rewritten, (New-Object System.Text.UTF8Encoding($false)))

    # one variable at a time
    foreach ($v in 'RDP_KI11_COLOR32', 'RDP_KI11_NOSMART', 'RDP_KI11_REQCTRL') { Remove-Item "env:$v" -ErrorAction SilentlyContinue }
    if ($variant -eq 'color32') { $env:RDP_KI11_COLOR32 = '1' }
    if ($variant -eq 'nosmart') { $env:RDP_KI11_NOSMART = '1' }
    if ($variant -eq 'reqctrl') { $env:RDP_KI11_REQCTRL = '1' }
    $clientLog = Join-Path $root 'build\x64\Release\logs\client.log'
    $logStart = 0
    if (Test-Path $clientLog) { $logStart = (Get-Item $clientLog).Length }
    $client = Start-Process -FilePath '.\build\x64\Release\RdpClient.exe' `
        -ArgumentList @('--diag', 'viewer', '--direct', '--invite', (Join-Path $dir 'rewritten.txt'), '--out', $dir, '--log-level', 'debug') `
        -PassThru -RedirectStandardOutput (Join-Path $dir 'client.out') -RedirectStandardError (Join-Path $dir 'client.err')
    Start-Sleep -Seconds ($HoldSec + 2)
    Stop-Quiet $client
    Stop-Quiet $dumper
    Start-Sleep -Milliseconds 300
    Stop-Quiet $server
    foreach ($v in 'RDP_KI11_COLOR32', 'RDP_KI11_NOSMART', 'RDP_KI11_REQCTRL') { Remove-Item "env:$v" -ErrorAction SilentlyContinue }

    # ---- parse evidence ----
    $clientLines = @()
    if (Test-Path $clientLog) {
        $fs = [System.IO.File]::Open($clientLog, 'Open', 'Read', 'ReadWrite')
        try {
            if ($logStart -lt $fs.Length) { [void]$fs.Seek($logStart, 'Begin') }
            $reader = New-Object System.IO.StreamReader($fs, [Text.Encoding]::UTF8)
            $text = $reader.ReadToEnd()
            $clientLines = @($text -split "`r?`n" | Where-Object { $_ -ne '' })
        } finally { $fs.Dispose() }
    }
    $events = @()
    foreach ($line in $clientLines) {
        if ($line -match 'event=viewer\.event dispid=(\d+)') { $events += [int]$Matches[1] }
    }
    $connectOk = ($clientLines | Where-Object { $_ -match 'event=viewer\.connect .*S_OK' }).Count -gt 0
    $connectFail = ($clientLines | Where-Object { $_ -match 'event=viewer\.connect .*0x' }).Count -gt 0
    $saw305 = $events -contains 305
    $saw325 = $events -contains 325
    $saw306 = $events -contains 306
    $saw308 = $events -contains 308
    $saw304 = $events -contains 304

    $serverOut = @()
    if (Test-Path (Join-Path $dir 'server.out')) { $serverOut = Get-Content (Join-Path $dir 'server.out') -Encoding UTF8 }
    $attendees1 = ($serverOut | Where-Object { $_ -match 'attendees=1' }).Count -gt 0
    $fbOk = ($serverOut | Where-Object { $_ -match 'fb=ok' }).Count -gt 0
    $grantLog = ($serverOut | Where-Object { $_ -match 'attendee\.grant_control' } | Select-Object -First 1)

    $dumpOut = @()
    if (Test-Path (Join-Path $dir 'dumper.out')) { $dumpOut = Get-Content (Join-Path $dir 'dumper.out') -Encoding UTF8 }
    $closes = @($dumpOut | Where-Object { $_ -match '^CLOSE ' })
    $firstClose = $closes | Select-Object -First 1
    $u2v = ($dumpOut | Where-Object { $_ -match 'listener->viewer total=(\d+)' } | ForEach-Object { [int]$Matches[1] } | Select-Object -Last 1)
    $v2u = ($dumpOut | Where-Object { $_ -match 'viewer->listener total=(\d+)' } | ForEach-Object { [int]$Matches[1] } | Select-Object -Last 1)
    $ki11Lines = @($clientLines | Where-Object { $_ -match 'ki11\.' })

    $row = [pscustomobject]@{
        variant         = $variant
        iter            = $i
        connectOk       = $connectOk
        connectFail     = $connectFail
        saw305          = $saw305
        saw325          = $saw325
        saw306          = $saw306
        saw308          = $saw308
        saw304          = $saw304
        attendee        = $attendees1
        fbOk            = $fbOk
        u2vBytes        = $u2v
        v2uBytes        = $v2u
        firstClose      = $firstClose
        grant           = $grantLog
        ki11            = ($ki11Lines -join ' | ')
        dir             = $dir
    }
    $row | ConvertTo-Json -Compress | Add-Content -Path (Join-Path $OutRoot 'rows.jsonl') -Encoding UTF8
    return $row
}

Remove-Item (Join-Path $OutRoot 'rows.jsonl') -ErrorAction SilentlyContinue
foreach ($variant in $Variants) {
    for ($i = 1; $i -le $Iterations; $i++) {
        Write-Host ("== {0} #{1} ==" -f $variant, $i) -ForegroundColor Cyan
        $row = Run-One $variant $i
        if ($row) {
            [void]$rows.Add($row)
            Write-Host ("   connectOk={0} 305={1} 325={2} 306={3} attendee={4} fb={5} u2v={6} v2u={7}" -f `
                $row.connectOk, $row.saw305, $row.saw325, $row.saw306, $row.attendee, $row.fbOk, $row.u2vBytes, $row.v2uBytes)
            if ($row.firstClose) { Write-Host ("   firstClose: {0}" -f $row.firstClose) }
        } else {
            Write-Host "   SKIP (no invitation)" -ForegroundColor Yellow
        }
    }
}

$summary = $rows | Format-Table -AutoSize | Out-String -Width 240
$summary | Set-Content -Path (Join-Path $OutRoot 'summary.txt') -Encoding UTF8
Write-Host $summary



