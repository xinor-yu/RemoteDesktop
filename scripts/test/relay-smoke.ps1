# scripts/test/relay-smoke.ps1 — PROTO-1 manual smoke test against a real relayd.exe
#
# Exercises: REG -> OK, CONN -> WAIT + JOIN on control, SLOT -> OK + MATCH,
# then byte-level transparency in both directions (including an INVITE-like prelude).
#
# Usage:
#   powershell -NoProfile -ExecutionPolicy Bypass -File scripts\test\relay-smoke.ps1
#   -RelayExe build\relay\relayd.exe -Port 17443 -Key 12345678 -Artifacts artifacts\p0-05

[CmdletBinding()]
param(
    [string]$RelayExe = 'build\relay\relayd.exe',
    [int]$Port = 17443,
    [string]$Key = '12345678',
    [string]$Artifacts = 'artifacts\p0-05',
    [int]$ByteCount = 65536
)

$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
Set-Location $root
New-Item -ItemType Directory -Force -Path $Artifacts | Out-Null
$log = Join-Path $Artifacts 'relay-smoke.log'
$relayLog = Join-Path $Artifacts 'relayd.log'

function Log([string]$msg) {
    $line = "[{0}] {1}" -f (Get-Date -Format 'HH:mm:ss.fff'), $msg
    Write-Host $line
    Add-Content -Path $log -Value $line -Encoding UTF8
}

function New-Conn([int]$port) {
    $c = New-Object System.Net.Sockets.TcpClient
    $c.NoDelay = $true
    $c.Connect('127.0.0.1', $port)
    return $c
}

function Send-Line($client, [string]$line) {
    $bytes = [Text.Encoding]::ASCII.GetBytes($line + "`r`n")
    $client.GetStream().Write($bytes, 0, $bytes.Length)
    $client.GetStream().Flush()
}

function Read-Line($client) {
    $sb = New-Object System.Text.StringBuilder
    $stream = $client.GetStream()
    $one = New-Object byte[] 1
    while ($true) {
        $n = $stream.Read($one, 0, 1)
        if ($n -le 0) { throw 'connection closed while reading a line' }
        if ($one[0] -eq 10) { break }
        if ($one[0] -ne 13) { [void]$sb.Append([char]$one[0]) }
    }
    return $sb.ToString()
}

function Read-Exact($client, [int]$count, [int]$timeoutMs = 10000) {
    $stream = $client.GetStream()
    $stream.ReadTimeout = $timeoutMs
    $buf = New-Object byte[] $count
    $off = 0
    while ($off -lt $count) {
        $n = $stream.Read($buf, $off, $count - $off)
        if ($n -le 0) { throw "unexpected EOF after $off/$count bytes" }
        $off += $n
    }
    return $buf
}

if (-not (Test-Path $RelayExe)) { throw "relay exe not found: $RelayExe" }
if (Test-Path $log) { Remove-Item $log -Force }
if (Test-Path $relayLog) { Remove-Item $relayLog -Force }

Log "starting relay: $RelayExe -listen 127.0.0.1:$Port"
$relay = Start-Process -FilePath (Resolve-Path $RelayExe) `
    -ArgumentList @('-listen', "127.0.0.1:$Port", '-log-level', 'debug', '-log-file', (Join-Path $root $relayLog)) `
    -PassThru -WindowStyle Hidden
try {
    $ready = $false
    for ($i = 0; $i -lt 50; $i++) {
        Start-Sleep -Milliseconds 200
        try { $probe = New-Conn $Port; $probe.Close(); $ready = $true; break } catch { }
    }
    if (-not $ready) { throw 'relay did not start listening' }
    Log "relay up (pid=$($relay.Id))"

    # 1. control channel
    $ctrl = New-Conn $Port
    Send-Line $ctrl "REG 1 $Key smoke-server"
    $ok = Read-Line $ctrl
    Log "control <- $ok"
    if ($ok -notmatch '^OK 1 ([0-9a-f]{16}) ([0-9a-f]{32}) (\d+)$') { throw "bad OK line: $ok" }
    $session = $Matches[1]
    $token = $Matches[2]
    Log "session=$session slotToken=$($token.Substring(0,8))..."

    # 2. client data channel
    $cli = New-Conn $Port
    Send-Line $cli "CONN 1 $Key smoke-client"
    $wait = Read-Line $cli
    Log "client  <- $wait"
    if ($wait -notmatch '^WAIT 1 ([0-9a-f]{16}) (\d+)$') { throw "bad WAIT line: $wait" }
    $join = $Matches[1]

    $joinLine = Read-Line $ctrl
    Log "control <- $joinLine"
    if ($joinLine -ne "JOIN 1 $join smoke-client") { throw "bad JOIN line: $joinLine" }

    # 3. server slot channel
    $slot = New-Conn $Port
    Send-Line $slot "SLOT 1 $token $join"
    $slotOk = Read-Line $slot
    Log "slot    <- $slotOk"
    if ($slotOk -notmatch '^OK 1') { throw "bad SLOT ack: $slotOk" }
    $match = Read-Line $cli
    Log "client  <- $match"
    if ($match -ne "MATCH 1 $join") { throw "bad MATCH line: $match" }

    # 4. byte transparency: server -> client (INVITE prelude + payload)
    $inviteBody = 'HELLO-INVITE-' + ([Guid]::NewGuid().ToString('N'))
    $prelude = "INVITE 1 $($inviteBody.Length)`r`n$inviteBody"
    $preludeBytes = [Text.Encoding]::ASCII.GetBytes($prelude)
    $slot.GetStream().Write($preludeBytes, 0, $preludeBytes.Length)
    $slot.GetStream().Flush()
    $back = Read-Exact $cli $preludeBytes.Length
    if ([Convert]::ToBase64String($back) -ne [Convert]::ToBase64String($preludeBytes)) {
        throw 'prelude bytes changed in transit'
    }
    Log "server->client prelude: $($preludeBytes.Length) bytes identical"

    # 5. random payload both directions
    $rng = [Security.Cryptography.RandomNumberGenerator]::Create()
    $up = New-Object byte[] $ByteCount
    $down = New-Object byte[] $ByteCount
    $rng.GetBytes($up)
    $rng.GetBytes($down)

    # client -> slot (write from a background job so both directions can flow)
    $job = Start-Job -ScriptBlock {
        param($port, $bytes)
        $c = New-Object System.Net.Sockets.TcpClient
        $c.Connect('127.0.0.1', $port)
        $c.Close()
    } -ArgumentList $Port, $up
    $cli.GetStream().Write($up, 0, $up.Length)
    $cli.GetStream().Flush()
    $gotUp = Read-Exact $slot $ByteCount
    Wait-Job $job | Out-Null; Remove-Job $job
    if ([Convert]::ToBase64String($gotUp) -ne [Convert]::ToBase64String($up)) { throw 'client->server payload changed' }
    Log "client->server $ByteCount bytes identical"

    $slot.GetStream().Write($down, 0, $down.Length)
    $slot.GetStream().Flush()
    $gotDown = Read-Exact $cli $ByteCount
    if ([Convert]::ToBase64String($gotDown) -ne [Convert]::ToBase64String($down)) { throw 'server->client payload changed' }
    Log "server->client $ByteCount bytes identical"

    # 6. cleanup and session release
    $cli.Close(); $slot.Close(); $ctrl.Close()
    Start-Sleep -Milliseconds 800
    Log "all connections closed; relay alive=$(-not $relay.HasExited)"
    Log 'RESULT=PASS'
    $code = 0
} catch {
    Log "ERROR: $($_.Exception.Message)"
    Log 'RESULT=FAIL'
    $code = 1
} finally {
    if ($relay -and -not $relay.HasExited) { Stop-Process -Id $relay.Id -Force -ErrorAction SilentlyContinue }
    Get-Job | Remove-Job -Force -ErrorAction SilentlyContinue
}
exit $code
