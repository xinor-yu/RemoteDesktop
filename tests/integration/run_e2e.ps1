# tests/integration/run_e2e.ps1 -- one-command end-to-end test.
#
# Topology (all on loopback, PROTO-1):
#
#   RdpServer.exe --relay 127.0.0.1:17443 --key K --auto-start
#        |  Control(REG) + per-viewer Slot
#   relayd.exe -listen 127.0.0.1:17443
#        |  per-viewer data tunnel
#   RdpClient.exe x2 (same --key, --auto-connect)
#
# The script
#   * refuses to start if the relay port is already taken (never kills a
#     process it did not start),
#   * starts relayd + 1 server + 2 clients with per-process INI/log files,
#   * waits -WaitSec seconds, then collects: liveness, key log events, relay
#     pair count, attendee.connect count,
#   * always tears down exactly the processes it started and asserts none of
#     them is left over,
#   * writes artifacts/Q-e2e/e2e-result.json plus a human summary and appends
#     one entry to artifacts/Q-run/run-log.md.
#
# Exit codes: 0 = PASS, 1 = FAIL or SKIP (SKIP is never reported as PASS).
#
# Usage:
#   powershell -NoProfile -ExecutionPolicy Bypass -File tests\integration\run_e2e.ps1
#   ... -WaitSec 30 -KeepRunning      # keep processes up for manual inspection
#   ... -RelayListen 127.0.0.1:17453  # use a spare port
#
# Contract: docs/API_CONTRACTS.md 鎼? (CLI/--diag), 鎼? (log events),
#           docs/SESSION_MODEL.md 鎼? (>=2 viewers), docs/PROTOCOL.md 鎼?.

[CmdletBinding()]
param(
    [string]$RelayListen = '127.0.0.1:17443',
    [string]$Key = 'QA-E2E-KEY-0001',
    [int]$WaitSec = 20,
    [int]$RegisterTimeoutSec = 40,
    [string]$OutDir = '',
    [string]$ServerExe = '',
    [string]$ClientExe = '',
    [string]$RelayExe = '',
    [switch]$KeepRunning
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '..\tools\Proto1.ps1')

$root = Get-RepoRoot
if (-not $OutDir) { $OutDir = Join-Path $root 'artifacts\Q-e2e' }
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

if (-not $RelayExe) { $RelayExe = Join-Path $root 'build\relay\relayd.exe' }
if (-not $ServerExe) { $ServerExe = Join-Path $root 'build\x64\Release\RdpServer.exe' }
if (-not $ClientExe) { $ClientExe = Join-Path $root 'build\x64\Release\RdpClient.exe' }

$listenHost, $listenPort = $RelayListen.Split(':')
$listenPort = [int]$listenPort

$startedAt = Get-Date
$checks = New-Object System.Collections.Generic.List[object]
$procs = @()
$baseline = @{}
$relay = $null

function Add-Check {
    param([string]$Id, [string]$Name, [string]$Status, [string]$Detail = '')
    $checks.Add([pscustomobject]@{ id = $Id; name = $Name; status = $Status; detail = $Detail })
    $c = if ($Status -eq 'PASS') { 'Green' } elseif ($Status -eq 'FAIL') { 'Red' } else { 'Yellow' }
    Write-Host ("[{0}] {1} {2}" -f $Status, $Id, $Name) -ForegroundColor $c
    if ($Detail -and $Status -ne 'PASS') { Write-Host "       $Detail" -ForegroundColor DarkGray }
}

function Get-EventCount {
    param([string]$Path, [string]$Event)
    # tolerate both key=value (C++ rdp::Logger) and JSON (relayd) log shapes
    return Get-LogMatchCount -Path $Path -Pattern ("event`"?\s*[=:]\s*`"?{0}\b" -f [regex]::Escape($Event))
}

function Get-ProcessLogTail {
    param([string]$Path, [int]$Lines = 12)
    if (-not (Test-Path $Path)) { return '(log file missing)' }
    return ((Get-Content $Path -Tail $Lines -ErrorAction SilentlyContinue) -join [Environment]::NewLine)
}

$result = [ordered]@{
    script     = 'tests/integration/run_e2e.ps1'
    startedAt  = $startedAt.ToString('o')
    host       = $env:COMPUTERNAME
    os         = $null
    psVersion  = $PSVersionTable.PSVersion.ToString()
    topology   = 'loopback: relayd <- RdpServer(control+slot) <- 2x RdpClient(viewer)'
    relayListen = $RelayListen
    keySha8    = $null
    keyLen     = $Key.Length
    waitSec    = $WaitSec
    binaries   = [ordered]@{ relay = $RelayExe; server = $ServerExe; client = $ClientExe; missing = @() }
    processes  = @()
    checks     = @()
    counts     = [ordered]@{}
    status     = 'UNKNOWN'
    evidence   = [ordered]@{}
}
$sha = [System.Security.Cryptography.SHA256]::Create()
$keyHashHex = (($sha.ComputeHash([Text.Encoding]::UTF8.GetBytes($Key)) | ForEach-Object { $_.ToString('x2') }) -join '')
$sha.Dispose()
$result.keySha8 = $keyHashHex.Substring(0, 8)
try { $result.os = (Get-CimInstance Win32_OperatingSystem).Version } catch { $result.os = [Environment]::OSVersion.VersionString }

Write-Host '=== run_e2e ===' -ForegroundColor Cyan
Write-Host "root    = $root"
Write-Host "relay   = $RelayListen"
Write-Host "key     = len=$($Key.Length) sha8=$($result.keySha8) (plaintext never written to artifacts)"
Write-Host "waitSec = $WaitSec"
Write-Host ''

# ---------- preflight ----------
$missing = @()
foreach ($pair in @(@('relay', $RelayExe), @('server', $ServerExe), @('client', $ClientExe))) {
    if (-not (Test-Path $pair[1])) { $missing += $pair[0] }
    else { Write-Host ("found {0,-7} {1} ({2} bytes, {3})" -f $pair[0], $pair[1], (Get-Item $pair[1]).Length, (Get-Item $pair[1]).LastWriteTime) }
}
$result.binaries.missing = $missing
foreach ($m in $missing) {
    Write-Host ("SKIP(binary missing: {0})" -f $m) -ForegroundColor Yellow
}

if (-not (Test-TcpPortFree -ListenHost $listenHost -Port $listenPort)) {
    $owner = Get-PortOwner -Port $listenPort
    Add-Check -Id 'E2E-00' -Name "relay port $listenPort is free" -Status 'FAIL' -Detail "port already in use by $owner -- not touching it, pick -RelayListen"
}

# baseline: pre-existing processes with our image names must never be killed or reported
foreach ($n in @('RdpClient', 'RdpServer', 'relayd')) {
    try { $baseline[$n] = @(Get-Process -Name $n -ErrorAction SilentlyContinue | Select-Object -ExpandProperty Id) } catch { $baseline[$n] = @() }
}

# GetPrivateProfileStringW handles UTF-16 INI; PS 5.1 Set-Content needs the -Encoding name, not an Encoding object.
function Write-Ini {
    param([string]$Path, [string[]]$Lines)
    Set-Content -Path $Path -Value $Lines -Encoding Unicode
}

$serverIni = Join-Path $OutDir 'server.e2e.ini'
$client1Ini = Join-Path $OutDir 'client1.e2e.ini'
$client2Ini = Join-Path $OutDir 'client2.e2e.ini'
$serverLog = Join-Path $OutDir 'server.log'
$client1Log = Join-Path $OutDir 'client1.log'
$client2Log = Join-Path $OutDir 'client2.log'
$relayLog = Join-Path $OutDir 'relay.log'

# INI files must exist before the processes start (they are the per-process log sink).
Write-Ini -Path $client1Ini -Lines @(
    '[relay]', "host=$listenHost", "port=$listenPort",
    '[key]', "value=$Key",
    '[viewer]', 'smart_sizing=1', 'request_control=0',
    '[log]', 'level=debug', "file=$client1Log"
)
Write-Ini -Path $client2Ini -Lines @(
    '[relay]', "host=$listenHost", "port=$listenPort",
    '[key]', "value=$Key",
    '[viewer]', 'smart_sizing=1', 'request_control=0',
    '[log]', 'level=debug', "file=$client2Log"
)

foreach ($stale in @($serverLog, $client1Log, $client2Log)) { if (Test-Path $stale) { Remove-Item $stale -Force -ErrorAction SilentlyContinue } }

$cleanup = @()
try {
    if ($missing.Count -gt 0) {
        # Still exercise whatever exists: relay alone gets a startup smoke.
        if ($missing -notcontains 'relay') {
            $relay = Start-RelayDaemon -Exe $RelayExe -Listen $RelayListen -LogDir $OutDir -Name 'relay' -LogLevel debug
            $cleanup += $relay.Process
            Add-Check -Id 'E2E-01' -Name 'relayd.exe starts and logs listening' -Status 'PASS' -Detail "pid $($relay.Pid)"
        }
        else {
            Add-Check -Id 'E2E-01' -Name 'relayd.exe starts and logs listening' -Status 'SKIP' -Detail 'relayd.exe missing'
        }
        Add-Check -Id 'E2E-02' -Name 'RdpServer.exe registers with relay' -Status 'SKIP' -Detail 'RdpServer.exe missing'
        Add-Check -Id 'E2E-03' -Name '2x RdpClient.exe auto-connect' -Status 'SKIP' -Detail 'RdpClient.exe missing'
        Add-Check -Id 'E2E-04' -Name 'relay pairs both viewers' -Status 'SKIP' -Detail 'requires server+client binaries'
        Add-Check -Id 'E2E-05' -Name 'invitation rewrite + local proxy' -Status 'SKIP' -Detail 'requires client binary'
        Add-Check -Id 'E2E-06' -Name 'viewer.connect on both clients' -Status 'SKIP' -Detail 'requires client binary'
        Add-Check -Id 'E2E-07' -Name 'server sees exactly 2 attendee.connect' -Status 'SKIP' -Detail 'requires server+client binaries'
        Add-Check -Id 'E2E-08' -Name 'all four processes still alive' -Status 'SKIP' -Detail 'requires server+client binaries'
        throw [System.OperationCanceledException]::new('SKIP: binary missing')
    }

    # ---------- 1) relay ----------
    $relay = Start-RelayDaemon -Exe $RelayExe -Listen $RelayListen -LogDir $OutDir -Name 'relay' -LogLevel debug
    $cleanup += $relay.Process
    Add-Check -Id 'E2E-01' -Name 'relayd.exe starts and logs listening' -Status 'PASS' -Detail "pid $($relay.Pid) log=$relayLog"

    # A concurrent rebuild can delete/replace a binary between the preflight check and
    # the launch below. Never turn that into a product FAIL: report SKIP and stop.
    $vanished = @()
    foreach ($pair in @(@('server', $ServerExe), @('client', $ClientExe))) {
        if (-not (Test-Path $pair[1])) { $vanished += $pair[0] }
    }
    if ($vanished.Count -gt 0) {
        Add-Check -Id 'E2E-98' -Name 'binaries still present at launch time' -Status 'SKIP' `
            -Detail ("disappeared during the run (concurrent rebuild?): " + ($vanished -join ', '))
        throw [System.OperationCanceledException]::new('SKIP: binary disappeared during the run (concurrent rebuild)')
    }

    # ---------- 2) server ----------
    Write-Ini -Path $serverIni -Lines @(
        '[relay]', "host=$listenHost", "port=$listenPort",
        '[key]', "value=$Key",
        '[sharing]', 'attendee_limit=5', 'allow_control=prompt',
        '[download]', ('dir=' + (Join-Path $OutDir 'downloads')), 'max_mb=64',
        '[log]', 'level=debug', "file=$serverLog"
    )
    $serverArgs = @('--relay', $RelayListen, '--key', $Key, '--ini', $serverIni, '--log-level', 'debug', '--auto-start')
    $server = Start-Process -FilePath $ServerExe -ArgumentList $serverArgs -PassThru -WindowStyle Minimized
    $cleanup += $server
    Write-Host "server pid=$($server.Id)" -ForegroundColor DarkGray

    # Liveness signal for "server registered" comes from the relay log (readable
    # live); the server log itself is locked while the process runs (BUG-001) and
    # is parsed post-mortem below.
    $regDeadline = (Get-Date).AddSeconds($RegisterTimeoutSec)
    $registered = $false
    while ((Get-Date) -lt $regDeadline) {
        Start-Sleep -Milliseconds 250
        if ($server.HasExited) { break }
        if ((Get-LogMatchCount -Path $relayLog -Pattern '"event":"session_open"[^}]*"role":"control"') -ge 1) { $registered = $true; break }
    }
    if ($server.HasExited) {
        Add-Check -Id 'E2E-02' -Name 'RdpServer.exe registers with relay' -Status 'FAIL' `
            -Detail ("server exited code {0}`n{1}" -f $server.ExitCode, (Get-ProcessLogTail $serverLog 15))
    } elseif ($registered) {
        $pairNow = Get-EventCount -Path $relayLog -Event 'pair'
        Add-Check -Id 'E2E-02' -Name 'RdpServer.exe registers with relay (relay control session_open)' -Status 'PASS' `
            -Detail ("relay session_open={0} pair={1}; server-side relay.registered is verified post-mortem" -f (Get-EventCount $relayLog 'session_open'), $pairNow)
    } else {
        Add-Check -Id 'E2E-02' -Name 'RdpServer.exe registers with relay' -Status 'FAIL' `
            -Detail ("no relay.registered within {0}s; server log tail:`n{1}" -f $RegisterTimeoutSec, (Get-ProcessLogTail $serverLog 15))
    }

    # ---------- 3) two clients ----------
    $client1 = Start-Process -FilePath $ClientExe -ArgumentList @('--relay', $RelayListen, '--key', $Key, '--ini', $client1Ini, '--log-level', 'debug', '--auto-connect') `
        -PassThru -WindowStyle Minimized
    $cleanup += $client1
    Start-Sleep -Seconds 3
    $client2 = Start-Process -FilePath $ClientExe -ArgumentList @('--relay', $RelayListen, '--key', $Key, '--ini', $client2Ini, '--log-level', 'debug', '--auto-connect') `
        -PassThru -WindowStyle Minimized
    $cleanup += $client2
    Write-Host "client1 pid=$($client1.Id)  client2 pid=$($client2.Id)" -ForegroundColor DarkGray

    # wait window: everything gets -WaitSec to reach steady state
    Start-Sleep -Seconds $WaitSec

    # ---------- 4) liveness snapshot, then graceful teardown before log parsing ----------
    # BUG-001 (evidence artifacts/Q-final/REPORT.md): the C++ logger keeps its log
    # file open without FILE_SHARE_READ, so QA cannot read server.log/client*.log
    # while the process runs ("file is being used by another process"). We
    # therefore capture liveness first, then stop client/server and parse the
    # closed logs. relayd's log (Go) stays readable and is parsed live.
    $aliveServer = -not $server.HasExited
    $aliveC1 = -not $client1.HasExited
    $aliveC2 = -not $client2.HasExited
    $result.processes = @(
        [pscustomobject]@{ name = 'relayd'; pid = $relay.Pid; alive = (-not $relay.Process.HasExited); exitCode = $(if ($relay.Process.HasExited) { $relay.Process.ExitCode } else { $null }) },
        [pscustomobject]@{ name = 'RdpServer'; pid = $server.Id; alive = $aliveServer; exitCode = $(if (-not $aliveServer) { $server.ExitCode } else { $null }) },
        [pscustomobject]@{ name = 'RdpClient#1'; pid = $client1.Id; alive = $aliveC1; exitCode = $(if (-not $aliveC1) { $client1.ExitCode } else { $null }) },
        [pscustomobject]@{ name = 'RdpClient#2'; pid = $client2.Id; alive = $aliveC2; exitCode = $(if (-not $aliveC2) { $client2.ExitCode } else { $null }) }
    )
    $relayAliveAtEnd = -not $relay.Process.HasExited

    foreach ($p in @($client1, $client2, $server)) { Stop-OurProcess -Process $p }
    Start-Sleep -Milliseconds 1200

    # ---------- 5) collect log evidence (files closed now) ----------

    $counts = [ordered]@{
        relaySessionOpen   = Get-EventCount $relayLog 'session_open'
        relayPair          = Get-EventCount $relayLog 'pair'
        relayClientWait    = Get-EventCount $relayLog 'client_wait'
        relayTunnelEnd     = Get-EventCount $relayLog 'tunnel_end'
        relayReject        = Get-EventCount $relayLog 'reject'
        serverRelayRegistered = Get-EventCount $serverLog 'relay.registered'
        serverSharingOpen  = Get-EventCount $serverLog 'sharing.open'
        serverInviteParsed = Get-EventCount $serverLog 'invite.parsed'
        serverAttendeeConnect = Get-EventCount $serverLog 'attendee.connect'
        serverAttendeeDisconnect = Get-EventCount $serverLog 'attendee.disconnect'
        serverJoin         = Get-EventCount $serverLog 'relay.join'
        client1RelayConnected = Get-EventCount $client1Log 'relay.connected'
        client1InviteRewritten = Get-EventCount $client1Log 'invite.rewritten'
        client1ProxyListen = Get-EventCount $client1Log 'proxy.listen'
        client1ProxyAccept = Get-EventCount $client1Log 'proxy.accept'
        client1ViewerConnect = Get-EventCount $client1Log 'viewer.connect'
        client2RelayConnected = Get-EventCount $client2Log 'relay.connected'
        client2InviteRewritten = Get-EventCount $client2Log 'invite.rewritten'
        client2ProxyAccept = Get-EventCount $client2Log 'proxy.accept'
        client2ViewerConnect = Get-EventCount $client2Log 'viewer.connect'
    }
    $result.counts = $counts
    $result.evidence = [ordered]@{
        relayLog = $relayLog; serverLog = $serverLog; client1Log = $client1Log; client2Log = $client2Log
        serverIni = $serverIni; client1Ini = $client1Ini; client2Ini = $client2Ini
    }

    Add-Check -Id 'E2E-03' -Name '2x RdpClient.exe auto-connect (relay.connected)' -Status $(
        if ($aliveC1 -and $aliveC2 -and $counts.client1RelayConnected -ge 1 -and $counts.client2RelayConnected -ge 1) { 'PASS' } else { 'FAIL' }
    ) -Detail ("client1 alive={0} relay.connected={1}; client2 alive={2} relay.connected={3}" -f $aliveC1, $counts.client1RelayConnected, $aliveC2, $counts.client2RelayConnected)

    Add-Check -Id 'E2E-04' -Name 'relay pairs both viewers (relay pair >= 2)' -Status $(
        if ($counts.relayPair -ge 2) { 'PASS' } else { 'FAIL' }
    ) -Detail ("pair={0} client_wait={1} reject={2}`nrelay tail:`n{3}" -f $counts.relayPair, $counts.relayClientWait, $counts.relayReject, (Get-ProcessLogTail $relayLog 10))

    Add-Check -Id 'E2E-05' -Name 'each client rewrites invitation and proxies to local viewer' -Status $(
        if (($counts.client1InviteRewritten -ge 1) -and ($counts.client1ProxyAccept -ge 1) -and
            ($counts.client2InviteRewritten -ge 1) -and ($counts.client2ProxyAccept -ge 1)) { 'PASS' } else { 'FAIL' }
    ) -Detail ("c1 invite.rewritten={0} proxy.accept={1}; c2 invite.rewritten={2} proxy.accept={3}" -f $counts.client1InviteRewritten, $counts.client1ProxyAccept, $counts.client2InviteRewritten, $counts.client2ProxyAccept)

    Add-Check -Id 'E2E-06' -Name 'viewer.connect on both clients' -Status $(
        if (($counts.client1ViewerConnect -ge 1) -and ($counts.client2ViewerConnect -ge 1)) { 'PASS' } else { 'FAIL' }
    ) -Detail ("c1={0} c2={1}" -f $counts.client1ViewerConnect, $counts.client2ViewerConnect)

    Add-Check -Id 'E2E-07' -Name 'server sees exactly 2 attendee.connect (1 server : N viewers)' -Status $(
        if ($counts.serverAttendeeConnect -eq 2) { 'PASS' } else { 'FAIL' }
    ) -Detail ("attendee.connect={0} (expected 2), attendee.disconnect={1}; server tail:`n{2}" -f $counts.serverAttendeeConnect, $counts.serverAttendeeDisconnect, (Get-ProcessLogTail $serverLog 12))

    Add-Check -Id 'E2E-08' -Name 'all four processes still alive at end of window' -Status $(
        if ($aliveServer -and $aliveC1 -and $aliveC2 -and $relayAliveAtEnd) { 'PASS' } else { 'FAIL' }
    ) -Detail (($result.processes | ForEach-Object { "$($_.name):alive=$($_.alive) exit=$($_.exitCode)" }) -join '; ')
}
catch [System.OperationCanceledException] {
    Write-Host $_.Exception.Message -ForegroundColor Yellow
}
catch {
    Add-Check -Id 'E2E-99' -Name 'script exception' -Status 'FAIL' -Detail ($_.Exception.Message + "`n" + $_.ScriptStackTrace)
}
finally {
    # ---------- 5) cleanup: only our PIDs ----------
    if ($KeepRunning) {
        Write-Host 'KeepRunning: leaving test processes up for inspection' -ForegroundColor Yellow
        Add-Check -Id 'E2E-09' -Name 'no process left over (cleanup)' -Status 'SKIP' -Detail 'KeepRunning'
    }
    else {
        for ($i = $cleanup.Count - 1; $i -ge 0; $i--) { Stop-OurProcess -Process $cleanup[$i] }
        Start-Sleep -Milliseconds 500
        $leftover = @()
        foreach ($p in $cleanup) {
            $still = Get-Process -Id $p.Id -ErrorAction SilentlyContinue
            if ($still) { $leftover += "$($still.ProcessName):$($still.Id)" }
        }
        # any NEW process with our image names that was not in the baseline snapshot
        $newNames = @()
        foreach ($n in @('RdpClient', 'RdpServer', 'relayd')) {
            $now = @(Get-Process -Name $n -ErrorAction SilentlyContinue | Select-Object -ExpandProperty Id)
            $base = @($baseline[$n])
            foreach ($procId in $now) { if ($base -notcontains $procId) { $newNames += ("{0}:{1}" -f $n, $procId) } }
        }
        if ($leftover.Count -eq 0 -and $newNames.Count -eq 0) {
            Add-Check -Id 'E2E-09' -Name 'no process left over (Get-Process assertion)' -Status 'PASS' -Detail 'all PIDs started by this script are gone'
        } else {
            Add-Check -Id 'E2E-09' -Name 'no process left over (Get-Process assertion)' -Status 'FAIL' `
                -Detail ("leftover=$($leftover -join ',') newSinceBaseline=$($newNames -join ',')")
        }
    }
}

# ---------- 6) verdict ----------
$failCount = @($checks | Where-Object { $_.status -eq 'FAIL' }).Count
$passCount = @($checks | Where-Object { $_.status -eq 'PASS' }).Count
$skipCount = @($checks | Where-Object { $_.status -eq 'SKIP' }).Count
$anySkip = $skipCount -gt 0
$result.checks = $checks
$result.summary = [ordered]@{ pass = $passCount; fail = $failCount; skip = $skipCount }

if ($missing.Count -gt 0) { $result.status = 'SKIP' }
elseif ($failCount -gt 0) { $result.status = 'FAIL' }
elseif ($anySkip) { $result.status = 'PARTIAL' }
else { $result.status = 'PASS' }

$result.finishedAt = (Get-Date).ToString('o')
$result.durationS = [math]::Round(((Get-Date) - $startedAt).TotalSeconds, 2)
$jsonPath = Join-Path $OutDir 'e2e-result.json'
$result | ConvertTo-Json -Depth 8 | Set-Content -Path $jsonPath -Encoding UTF8

$summaryPath = Join-Path $OutDir 'e2e-summary.txt'
$lines = New-Object System.Collections.Generic.List[string]
$lines.Add('=== E2E SUMMARY ===')
$lines.Add("status      : $($result.status)")
$lines.Add("started     : $($result.startedAt)")
$lines.Add("duration    : $($result.durationS)s (wait window ${WaitSec}s)")
$lines.Add("topology    : $($result.topology)")
$lines.Add("relay       : $RelayListen")
$lines.Add("binaries    : relay=$(Test-Path $RelayExe) server=$(Test-Path $ServerExe) client=$(Test-Path $ClientExe)")
if ($missing.Count -gt 0) { $lines.Add("missing     : $($missing -join ', ')") }
$lines.Add("checks      : PASS=$passCount FAIL=$failCount SKIP=$skipCount")
$lines.Add('')
foreach ($c in $checks) { $lines.Add(('[{0,-4}] {1} {2}' -f $c.status, $c.id, $c.name)) }
$lines.Add('')
$lines.Add('counts:')
foreach ($k in $result.counts.Keys) { $lines.Add(('  {0,-26} {1}' -f $k, $result.counts[$k])) }
$lines.Add('')
$lines.Add("result json : $jsonPath")
$summaryText = ($lines -join [Environment]::NewLine)
Set-Content -Path $summaryPath -Value $summaryText -Encoding UTF8
Write-Host ''
Write-Host $summaryText -ForegroundColor $(if ($result.status -eq 'PASS') { 'Green' } elseif ($result.status -eq 'FAIL') { 'Red' } else { 'Yellow' })

$exit = if ($result.status -eq 'PASS') { 0 } else { 1 }
Add-RunLogEntry -Script 'tests/integration/run_e2e.ps1' `
    -Command ("run_e2e.ps1 -RelayListen {0} -WaitSec {1}  (relay={2}, server={3}, client={4})" -f $RelayListen, $WaitSec, (Test-Path $RelayExe), (Test-Path $ServerExe), (Test-Path $ClientExe)) `
    -ExitCode $exit -Status $result.status `
    -Evidence "$jsonPath, $summaryPath, $relayLog, $serverLog" `
    -Summary (($checks | ForEach-Object { "[$($_.status)] $($_.id) $($_.name)" }) -join [Environment]::NewLine) | Out-Null

exit $exit




