# tests/acceptance/relay_conformance.ps1 -- PROTO-1 conformance vectors against a real relayd.exe.
#
# Implements the 12 consistency vectors of docs/PROTOCOL.md 搂14 plus two extra
# transparency checks, using raw TCP sockets (no client/server binaries needed):
#
#   T-REL-01  happy path REG/CONN/JOIN/SLOT/OK/MATCH + byte transparency
#   T-REL-02  KEY too short                  -> ERR 1003
#   T-REL-03  version != 1                   -> ERR 1001
#   T-REL-04  handshake line > 512B          -> ERR 1002 + disconnect
#   T-REL-05  CONN with no server            -> ERR 1005
#   T-REL-06  duplicate REG (same key)       -> old ERR 1013, new OK
#   T-REL-07  wrong slotToken                -> ERR 1004
#   T-REL-08  stale joinID                   -> ERR 1006
#   T-REL-09  slot never arrives             -> client ERR 1008 (10s)
#   T-REL-10  data-channel half close        -> peer sees EOF <= 3s
#   T-REL-11  3 clients, same token          -> 3 isolated tunnels
#   T-REL-12  control channel dropped        -> paired tunnel survives, new CONN 1005
#   T-REL-13  INVITE prelude passed byte-exact (relay is transparent)
#   T-REL-14  binary payload with NUL/CRLF/high bytes passed byte-exact
#
# Usage:
#   powershell -NoProfile -ExecutionPolicy Bypass -File tests\acceptance\relay_conformance.ps1
# Exit codes: 0 = all PASS, 1 = any FAIL, 2 = SKIP (relayd.exe missing / port busy).

[CmdletBinding()]
param(
    [string]$RelayListen = '127.0.0.1:17461',
    [string]$OutDir = '',
    [string]$RelayExe = ''
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '..\tools\Proto1.ps1')

$root = Get-RepoRoot
if (-not $OutDir) { $OutDir = Join-Path $root 'artifacts\Q-relay' }
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
if (-not $RelayExe) { $RelayExe = Join-Path $root 'build\relay\relayd.exe' }

$listenHost, $listenPort = $RelayListen.Split(':')
$listenPort = [int]$listenPort
$started = Get-Date
$cases = New-Object System.Collections.Generic.List[object]
$relay = $null
$allSockets = New-Object System.Collections.Generic.List[object]

function Add-Case {
    param([string]$Id, [string]$Name, [string]$Status, [string]$Expected, [string]$Actual)
    $cases.Add([pscustomobject]@{ id = $Id; name = $Name; status = $Status; expected = $Expected; actual = $Actual })
    $color = if ($Status -eq 'PASS') { 'Green' } elseif ($Status -eq 'FAIL') { 'Red' } else { 'Yellow' }
    Write-Host ("[{0,-4}] {1} {2}" -f $Status, $Id, $Name) -ForegroundColor $color
    if ($Status -ne 'PASS') { Write-Host "        expected: $Expected" -ForegroundColor DarkGray; Write-Host "        actual  : $Actual" -ForegroundColor DarkGray }
}

function New-Sock {
    $c = New-RelayConnection -ServerHost $listenHost -Port $listenPort
    $allSockets.Add($c)
    return $c
}

function Get-BytesHex { param([byte[]]$b) return [System.BitConverter]::ToString($b) }
function New-PatternBytes {
    param([int]$Count, [int]$Seed)
    $a = New-Object byte[] $Count
    for ($i = 0; $i -lt $Count; $i++) { $a[$i] = [byte]((($i * 37) + $Seed) % 256) }
    return $a
}

function Pair-Tunnel {
    <# Creates a full control+client+slot pairing. Returns a hashtable. #>
    param([string]$Key, [string]$ServerName = 'srv', [string]$ClientName = 'cli')
    $ctl = New-Sock
    Send-RelayLine -Client $ctl -Line "REG 1 $Key $ServerName"
    $ok = ConvertFrom-OkLine (Read-RelayLine -Client $ctl -TimeoutMs 5000)

    $cli = New-Sock
    Send-RelayLine -Client $cli -Line "CONN 1 $Key $ClientName"
    $wait = ConvertFrom-WaitLine (Read-RelayLine -Client $cli -TimeoutMs 5000)
    $joinLine = Wait-RelayLineMatch -Client $ctl -Pattern '^JOIN (1 )?' -TimeoutMs 5000
    $joinInfo = ConvertFrom-JoinLine $joinLine
    $joinId = $joinInfo.Join

    $slot = New-Sock
    Send-RelayLine -Client $slot -Line "SLOT 1 $($ok.Token) $joinId"
    $slotAck = Read-RelayLine -Client $slot -TimeoutMs 5000
    $match = Read-RelayLine -Client $cli -TimeoutMs 5000
    return [pscustomobject]@{
        Control = $ctl; Client = $cli; Slot = $slot
        Ok = $ok; Wait = $wait; JoinId = $joinId; JoinVersion = $joinInfo.Version; SlotAck = $slotAck; Match = $match
        Paired = ($slotAck -eq 'OK 1') -and ($match -eq "MATCH 1 $joinId")
    }
}

Write-Host '=== relay_conformance (PROTO-1 搂14) ===' -ForegroundColor Cyan
Write-Host "relay = $RelayListen"
Write-Host "exe   = $RelayExe"
Write-Host ''

if (-not (Test-Path $RelayExe)) {
    Write-Host 'SKIP(binary missing: relayd.exe)' -ForegroundColor Yellow
    Add-Case -Id 'T-REL-00' -Name 'relayd.exe available' -Status 'SKIP' -Expected 'exe present' -Actual 'build\relay\relayd.exe missing'
    $status = 'SKIP'
    $exit = 2
}
elseif (-not (Test-TcpPortFree -ListenHost $listenHost -Port $listenPort)) {
    Add-Case -Id 'T-REL-00' -Name "port $listenPort free" -Status 'FAIL' -Expected 'free' -Actual ("in use by " + (Get-PortOwner -Port $listenPort))
    $status = 'FAIL'
    $exit = 1
}
else {
    $relay = Start-RelayDaemon -Exe $RelayExe -Listen $RelayListen -LogDir $OutDir -Name 'relay-conformance' -LogLevel debug
    try {
        # ---------------- T-REL-01 happy path + transparency ----------------
        try {
            $key = 'QA-CONF-HAPPY-0001'
            $t = Pair-Tunnel -Key $key
            $up = New-PatternBytes -Count 1024 -Seed 7
            Send-RelayRaw -Client $t.Client -Bytes $up
            $rx = Read-RelayBytes -Client $t.Slot -Count 1024 -TimeoutMs 5000
            $down = New-PatternBytes -Count 1024 -Seed 99
            Send-RelayRaw -Client $t.Slot -Bytes $down
            $rx2 = Read-RelayBytes -Client $t.Client -Count 1024 -TimeoutMs 5000
            $ok = $t.Paired -and ((Get-BytesHex $up) -eq (Get-BytesHex $rx)) -and ((Get-BytesHex $down) -eq (Get-BytesHex $rx2))
            Add-Case -Id 'T-REL-01' -Name 'happy path OK/WAIT/JOIN/OK/MATCH + 1024B both directions byte-exact' `
                -Status $(if ($ok) { 'PASS' } else { 'FAIL' }) `
                -Expected 'paired, both payloads identical' `
                -Actual ("paired=$($t.Paired) c2s=$((Get-BytesHex $up) -eq (Get-BytesHex $rx)) s2c=$((Get-BytesHex $down) -eq (Get-BytesHex $rx2))")
            Close-Quiet $t.Slot; Close-Quiet $t.Client; Close-Quiet $t.Control
        }
        catch {
            Add-Case -Id 'T-REL-01' -Name 'happy path + byte transparency' -Status 'FAIL' -Expected 'paired' -Actual $_.Exception.Message
        }

        # ---------------- T-REL-02 KEY too short ----------------
        $c = New-Sock
        try {
            Send-RelayLine -Client $c -Line 'REG 1 abc srv'
            $line = Read-RelayLine -Client $c -TimeoutMs 5000
            Add-Case -Id 'T-REL-02' -Name 'KEY too short -> ERR 1003' -Status $(if ($line -match '^ERR 1 1003 ') { 'PASS' } else { 'FAIL' }) `
                -Expected 'ERR 1 1003 INVALID_KEY' -Actual $line
        }
        catch { Add-Case -Id 'T-REL-02' -Name 'KEY too short' -Status 'FAIL' -Expected 'ERR 1003' -Actual $_.Exception.Message }
        finally { Close-Quiet $c }

        # ---------------- T-REL-03 version ----------------
        $c = New-Sock
        try {
            Send-RelayLine -Client $c -Line 'REG 2 QA-CONF-VER-0002 srv'
            $line = Read-RelayLine -Client $c -TimeoutMs 5000
            Add-Case -Id 'T-REL-03' -Name 'version 2 -> ERR 1001' -Status $(if ($line -match '^ERR 1 1001 ') { 'PASS' } else { 'FAIL' }) `
                -Expected 'ERR 1 1001 BAD_VERSION' -Actual $line
        }
        catch { Add-Case -Id 'T-REL-03' -Name 'version 2' -Status 'FAIL' -Expected 'ERR 1001' -Actual $_.Exception.Message }
        finally { Close-Quiet $c }

        # ---------------- T-REL-04 line too long ----------------
        $c = New-Sock
        try {
            Send-RelayLine -Client $c -Line ('REG 1 QA-CONF-LONG-0003 srv' + ('Z' * 550))
            $line = Read-RelayLine -Client $c -TimeoutMs 5000
            $closed = $false
            try { $l2 = Read-RelayLine -Client $c -TimeoutMs 2000; if ($null -eq $l2) { $closed = $true } } catch { $closed = $true }
            $ok = ($line -match '^ERR 1 1002 ') -and $closed
            Add-Case -Id 'T-REL-04' -Name 'handshake line > 512B -> ERR 1002 + disconnect' -Status $(if ($ok) { 'PASS' } else { 'FAIL' }) `
                -Expected 'ERR 1 1002 then EOF' -Actual "$line closed=$closed"
        }
        catch { Add-Case -Id 'T-REL-04' -Name 'line too long' -Status 'FAIL' -Expected 'ERR 1002' -Actual $_.Exception.Message }
        finally { Close-Quiet $c }

        # ---------------- T-REL-05 no server ----------------
        $c = New-Sock
        try {
            Send-RelayLine -Client $c -Line 'CONN 1 QA-CONF-NOSRV-0004 cli'
            $line = Read-RelayLine -Client $c -TimeoutMs 5000
            Add-Case -Id 'T-REL-05' -Name 'CONN with no server -> ERR 1005' -Status $(if ($line -match '^ERR 1 1005 ') { 'PASS' } else { 'FAIL' }) `
                -Expected 'ERR 1 1005 NO_SERVER' -Actual $line
        }
        catch { Add-Case -Id 'T-REL-05' -Name 'no server' -Status 'FAIL' -Expected 'ERR 1005' -Actual $_.Exception.Message }
        finally { Close-Quiet $c }

        # ---------------- T-REL-06 duplicate REG ----------------
        $c1 = New-Sock; $c2 = New-Sock
        try {
            $key = 'QA-CONF-DUP-0005'
            Send-RelayLine -Client $c1 -Line "REG 1 $key srv-old"
            $ok1 = Read-RelayLine -Client $c1 -TimeoutMs 5000
            Send-RelayLine -Client $c2 -Line "REG 1 $key srv-new"
            $ok2 = Read-RelayLine -Client $c2 -TimeoutMs 5000
            $old = Read-RelayLine -Client $c1 -TimeoutMs 5000
            $ok = ($ok1 -like 'OK 1 *') -and ($ok2 -like 'OK 1 *') -and ($old -match '^ERR 1 1013 ')
            Add-Case -Id 'T-REL-06' -Name 'duplicate REG -> old ERR 1013, new OK' -Status $(if ($ok) { 'PASS' } else { 'FAIL' }) `
                -Expected 'old=ERR 1 1013, new=OK' -Actual "old1=$ok1 new=$ok2 oldErr=$old"
        }
        catch { Add-Case -Id 'T-REL-06' -Name 'duplicate REG' -Status 'FAIL' -Expected 'ERR 1013' -Actual $_.Exception.Message }
        finally { Close-Quiet $c2; Close-Quiet $c1 }

        # ---------------- T-REL-07 wrong slotToken ----------------
        $ctl = New-Sock; $cli = New-Sock; $slot = New-Sock
        try {
            $key = 'QA-CONF-BADTOK-0006'
            Send-RelayLine -Client $ctl -Line "REG 1 $key srv"
            $ok = ConvertFrom-OkLine (Read-RelayLine -Client $ctl -TimeoutMs 5000)
            Send-RelayLine -Client $cli -Line "CONN 1 $key cli"
            $wait = ConvertFrom-WaitLine (Read-RelayLine -Client $cli -TimeoutMs 5000)
            $joinInfo = ConvertFrom-JoinLine (Wait-RelayLineMatch -Client $ctl -Pattern '^JOIN (1 )?' -TimeoutMs 5000)
            $join = $joinInfo.Join
            $badToken = 'deadbeefdeadbeefdeadbeefdeadbeef'
            Send-RelayLine -Client $slot -Line "SLOT 1 $badToken $join"
            $line = Read-RelayLine -Client $slot -TimeoutMs 5000
            Add-Case -Id 'T-REL-07' -Name 'wrong slotToken -> ERR 1004' -Status $(if ($line -match '^ERR 1 1004 ') { 'PASS' } else { 'FAIL' }) `
                -Expected 'ERR 1 1004 BAD_SLOT' -Actual $line
        }
        catch { Add-Case -Id 'T-REL-07' -Name 'wrong slotToken' -Status 'FAIL' -Expected 'ERR 1004' -Actual $_.Exception.Message }
        finally { Close-Quiet $slot; Close-Quiet $cli; Close-Quiet $ctl }

        # ---------------- T-REL-08 stale joinID ----------------
        $ctl = New-Sock; $slot = New-Sock
        try {
            $key = 'QA-CONF-STALE-0007'
            Send-RelayLine -Client $ctl -Line "REG 1 $key srv"
            $ok = ConvertFrom-OkLine (Read-RelayLine -Client $ctl -TimeoutMs 5000)
            $unknownJoin = '0123456789abcdef'
            Send-RelayLine -Client $slot -Line "SLOT 1 $($ok.Token) $unknownJoin"
            $line = Read-RelayLine -Client $slot -TimeoutMs 5000
            Add-Case -Id 'T-REL-08' -Name 'SLOT with unknown joinID -> ERR 1006' -Status $(if ($line -match '^ERR 1 1006 ') { 'PASS' } else { 'FAIL' }) `
                -Expected 'ERR 1 1006 STALE_JOIN' -Actual $line
        }
        catch { Add-Case -Id 'T-REL-08' -Name 'stale joinID' -Status 'FAIL' -Expected 'ERR 1006' -Actual $_.Exception.Message }
        finally { Close-Quiet $slot; Close-Quiet $ctl }

        # ---------------- T-REL-09 slot never arrives ----------------
        $ctl = New-Sock; $cli = New-Sock
        try {
            $key = 'QA-CONF-NOSLOT-0008'
            Send-RelayLine -Client $ctl -Line "REG 1 $key srv"
            $ok = ConvertFrom-OkLine (Read-RelayLine -Client $ctl -TimeoutMs 5000)
            Send-RelayLine -Client $cli -Line "CONN 1 $key cli"
            $wait = ConvertFrom-WaitLine (Read-RelayLine -Client $cli -TimeoutMs 5000)
            $sw = [System.Diagnostics.Stopwatch]::StartNew()
            $line = Read-RelayLine -Client $cli -TimeoutMs 15000
            $sw.Stop()
            $sec = [math]::Round($sw.Elapsed.TotalSeconds, 1)
            $ok2 = ($line -match '^ERR 1 1008 ') -and ($sec -ge 8) -and ($sec -le 13)
            Add-Case -Id 'T-REL-09' -Name 'no SLOT within slotAttachTimeout -> client ERR 1008 ~10s' -Status $(if ($ok2) { 'PASS' } else { 'FAIL' }) `
                -Expected 'ERR 1 1008 after ~10s' -Actual "$line after ${sec}s"
        }
        catch { Add-Case -Id 'T-REL-09' -Name 'slot missing timeout' -Status 'FAIL' -Expected 'ERR 1008 ~10s' -Actual $_.Exception.Message }
        finally { Close-Quiet $cli; Close-Quiet $ctl }

        # ---------------- T-REL-10 half close ----------------
        try {
            $t = Pair-Tunnel -Key 'QA-CONF-HALF-0009'
            if (-not $t.Paired) { throw "pairing failed: slot=$($t.SlotAck) match=$($t.Match)" }
            $payload = New-PatternBytes -Count 64 -Seed 3
            Send-RelayRaw -Client $t.Client -Bytes $payload
            $null = Read-RelayBytes -Client $t.Slot -Count 64 -TimeoutMs 5000
            $sw = [System.Diagnostics.Stopwatch]::StartNew()
            $t.Client.Close()          # half close (client -> relay EOF)
            $eof = $false
            try { $trailing = Read-RelayUntilEof -Client $t.Slot -TimeoutMs 5000; $eof = $true } catch { $eof = $false }
            $sw.Stop()
            $sec = [math]::Round($sw.Elapsed.TotalSeconds, 1)
            Add-Case -Id 'T-REL-10' -Name 'data-channel half close -> peer EOF within 3s (drainTimeout 2s)' `
                -Status $(if ($eof -and $sec -le 3.5) { 'PASS' } else { 'FAIL' }) `
                -Expected 'EOF <= 3s' -Actual "eof=$eof elapsed=${sec}s"
            Close-Quiet $t.Slot; Close-Quiet $t.Control
        }
        catch { Add-Case -Id 'T-REL-10' -Name 'half close' -Status 'FAIL' -Expected 'EOF <= 3s' -Actual $_.Exception.Message }

        # ---------------- T-REL-11 three viewers, one server ----------------
        try {
            $key = 'QA-CONF-MULTI-0010'
            $ctl = New-Sock
            Send-RelayLine -Client $ctl -Line "REG 1 $key srv"
            $ok = ConvertFrom-OkLine (Read-RelayLine -Client $ctl -TimeoutMs 5000)
            $pairs = @()
            for ($i = 0; $i -lt 3; $i++) {
                $cli = New-Sock
                Send-RelayLine -Client $cli -Line "CONN 1 $key cli$i"
                $wait = ConvertFrom-WaitLine (Read-RelayLine -Client $cli -TimeoutMs 5000)
                $joinLine = Wait-RelayLineMatch -Client $ctl -Pattern ('^JOIN (1 )?' + [regex]::Escape($wait.Join) + ' ') -TimeoutMs 5000
                $slot = New-Sock
                Send-RelayLine -Client $slot -Line "SLOT 1 $($ok.Token) $($wait.Join)"
                $ack = Read-RelayLine -Client $slot -TimeoutMs 5000
                $match = Read-RelayLine -Client $cli -TimeoutMs 5000
                $pairs += [pscustomobject]@{ i = $i; cli = $cli; slot = $slot; join = $wait.Join; ack = $ack; match = $match }
            }
            $isolated = $true
            foreach ($p in $pairs) {
                $msg = [System.Text.Encoding]::ASCII.GetBytes("viewer-$($p.i)-payload-0123456789")
                Send-RelayRaw -Client $p.cli -Bytes $msg
                $got = Read-RelayBytes -Client $p.slot -Count $msg.Length -TimeoutMs 5000
                if ((Get-BytesHex $msg) -ne (Get-BytesHex $got)) { $isolated = $false }
            }
            $allMatched = @($pairs | Where-Object { $_.ack -ne 'OK 1' -or $_.match -ne "MATCH 1 $($_.join)" }).Count -eq 0
            Add-Case -Id 'T-REL-11' -Name '3 clients, same slotToken -> 3 independent tunnels' `
                -Status $(if ($allMatched -and $isolated) { 'PASS' } else { 'FAIL' }) `
                -Expected '3x OK/MATCH, payloads isolated' -Actual "matched=$allMatched isolated=$isolated joins=$(($pairs | ForEach-Object { $_.join }) -join ',')"
            foreach ($p in $pairs) { Close-Quiet $p.slot; Close-Quiet $p.cli }
            Close-Quiet $ctl
        }
        catch { Add-Case -Id 'T-REL-11' -Name 'multi client isolation' -Status 'FAIL' -Expected '3 tunnels' -Actual $_.Exception.Message }

        # ---------------- T-REL-12 control drop ----------------
        try {
            $t = Pair-Tunnel -Key 'QA-CONF-CTRLDROP-0011'
            if (-not $t.Paired) { throw "pairing failed: slot=$($t.SlotAck) match=$($t.Match)" }
            $t.Control.Close()
            Start-Sleep -Milliseconds 700
            $msg = [System.Text.Encoding]::ASCII.GetBytes('still-alive-after-control-drop')
            Send-RelayRaw -Client $t.Client -Bytes $msg
            $got = Read-RelayBytes -Client $t.Slot -Count $msg.Length -TimeoutMs 5000
            $tunnelSurvives = (Get-BytesHex $msg) -eq (Get-BytesHex $got)
            $c = New-Sock
            Send-RelayLine -Client $c -Line 'CONN 1 QA-CONF-CTRLDROP-0011 cli2'
            $line = Read-RelayLine -Client $c -TimeoutMs 5000
            Close-Quiet $c
            $newRejected = $line -match '^ERR 1 1005 '
            Add-Case -Id 'T-REL-12' -Name 'control drop: paired tunnel survives, new CONN -> ERR 1005' `
                -Status $(if ($tunnelSurvives -and $newRejected) { 'PASS' } else { 'FAIL' }) `
                -Expected 'tunnel echo OK + ERR 1005' -Actual "echo=$tunnelSurvives newConn='$line'"
            Close-Quiet $t.Slot; Close-Quiet $t.Client
        }
        catch { Add-Case -Id 'T-REL-12' -Name 'control drop' -Status 'FAIL' -Expected 'tunnel survives + 1005' -Actual $_.Exception.Message }

        # ---------------- T-REL-13 INVITE prelude transparency ----------------
        try {
            $t = Pair-Tunnel -Key 'QA-CONF-INVITE-0012'
            if (-not $t.Paired) { throw "pairing failed" }
            $xml = '<E><A KH="x" ID="qa"/><C><T ID="1" SID="0"><L P="50593" N="192.168.1.5"/></T></C></E>'
            $payload = [System.Text.Encoding]::UTF8.GetBytes($xml)
            $header = [System.Text.Encoding]::ASCII.GetBytes("INVITE 1 $($payload.Length)`r`n")
            $frame = New-Object byte[] ($header.Length + $payload.Length)
            [Array]::Copy($header, 0, $frame, 0, $header.Length)
            [Array]::Copy($payload, 0, $frame, $header.Length, $payload.Length)
            Send-RelayRaw -Client $t.Slot -Bytes $frame
            $got = Read-RelayBytes -Client $t.Client -Count $frame.Length -TimeoutMs 5000
            $ok = (Get-BytesHex $frame) -eq (Get-BytesHex $got)
            # relay must not have parsed it: no "invite" event in its log
            $inviteEvents = Get-LogMatchCount -Path $relay.LogFile -Pattern 'invite'
            Add-Case -Id 'T-REL-13' -Name 'INVITE prelude + XML passed byte-exact, relay never parses it' `
                -Status $(if ($ok -and $inviteEvents -eq 0) { 'PASS' } else { 'FAIL' }) `
                -Expected "byte-exact $($frame.Length)B, 0 invite log events" -Actual "match=$ok inviteEvents=$inviteEvents"
            Close-Quiet $t.Slot; Close-Quiet $t.Client; Close-Quiet $t.Control
        }
        catch { Add-Case -Id 'T-REL-13' -Name 'INVITE transparency' -Status 'FAIL' -Expected 'byte exact' -Actual $_.Exception.Message }

        # ---------------- T-REL-14 binary payload with NUL/CRLF/high bytes ----------------
        try {
            $t = Pair-Tunnel -Key 'QA-CONF-BINARY-0013'
            if (-not $t.Paired) { throw 'pairing failed' }
            $b = New-Object byte[] 2048
            for ($i = 0; $i -lt $b.Length; $i++) {
                $v = $i % 5
                $b[$i] = switch ($v) { 0 { 0x00 } 1 { 0x0D } 2 { 0x0A } 3 { 0xFF } default { [byte]($i % 256) } }
            }
            Send-RelayRaw -Client $t.Client -Bytes $b
            $got = Read-RelayBytes -Client $t.Slot -Count $b.Length -TimeoutMs 8000
            $ok = (Get-BytesHex $b) -eq (Get-BytesHex $got)
            Add-Case -Id 'T-REL-14' -Name '2048B payload with NUL/CR/LF/0xFF passed byte-exact (no line framing)' `
                -Status $(if ($ok) { 'PASS' } else { 'FAIL' }) -Expected 'byte-exact' -Actual "match=$ok"
            Close-Quiet $t.Slot; Close-Quiet $t.Client; Close-Quiet $t.Control
        }
        catch { Add-Case -Id 'T-REL-14' -Name 'binary transparency' -Status 'FAIL' -Expected 'byte exact' -Actual $_.Exception.Message }
    }
    finally {
        foreach ($s in $allSockets) { Close-Quiet $s }
        if ($relay) { Stop-RelayDaemon -Daemon $relay }
    }

    $fail = @($cases | Where-Object { $_.status -eq 'FAIL' }).Count
    $pass = @($cases | Where-Object { $_.status -eq 'PASS' }).Count
    $skipc = @($cases | Where-Object { $_.status -eq 'SKIP' }).Count
    $status = if ($fail -gt 0) { 'FAIL' } elseif ($skipc -gt 0 -and $pass -eq 0) { 'SKIP' } else { 'PASS' }
    $exit = if ($status -eq 'PASS') { 0 } else { 1 }
}

# write results (also on the early-SKIP path)
$passCount = @($cases | Where-Object { $_.status -eq 'PASS' }).Count
$failCount = @($cases | Where-Object { $_.status -eq 'FAIL' }).Count
$skipCount = @($cases | Where-Object { $_.status -eq 'SKIP' }).Count
$out = [ordered]@{
    script     = 'tests/acceptance/relay_conformance.ps1'
    startedAt  = $started.ToString('o')
    finishedAt = (Get-Date).ToString('o')
    relay      = $RelayListen
    exe        = $RelayExe
    summary    = [ordered]@{ pass = $passCount; fail = $failCount; skip = $skipCount; status = $status }
    cases      = $cases
    relayLog   = $(if ($relay) { $relay.LogFile } else { $null })
}
$jsonPath = Join-Path $OutDir 'proto-conformance.json'
$out | ConvertTo-Json -Depth 6 | Set-Content -Path $jsonPath -Encoding UTF8

$summaryText = @(
    "conformance: $status  (PASS=$passCount FAIL=$failCount SKIP=$skipCount)"
    ($cases | ForEach-Object { "[$($_.status)] $($_.id) $($_.name)" }) -join [Environment]::NewLine
    "json: $jsonPath"
) -join [Environment]::NewLine
Write-Host ''
Write-Host $summaryText -ForegroundColor $(if ($status -eq 'FAIL') { 'Red' } elseif ($status -eq 'PASS') { 'Green' } else { 'Yellow' })

Add-RunLogEntry -Script 'tests/acceptance/relay_conformance.ps1' `
    -Command ("relay_conformance.ps1 -RelayListen {0}" -f $RelayListen) `
    -ExitCode $exit -Status $status -Evidence $jsonPath `
    -Summary (($cases | ForEach-Object { "[$($_.status)] $($_.id) $($_.name) :: $($_.actual)" }) -join [Environment]::NewLine) | Out-Null

exit $exit


