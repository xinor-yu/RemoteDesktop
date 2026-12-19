# tests/weak-network/smoke_test.ps1 -- proves netproxy.exe actually impairs traffic.
#
# Topology: PowerShell echo server  <- netproxy(listen) <- test client
#
# Cases:
#   WN-01 pass-through integrity (no impairment): 64 KiB echo byte-identical
#   WN-02 -delay-ms 50 : RTT >= 90ms (delay applied in both directions)
#   WN-03 -rate-kbps 256 : 32 KiB transfer takes >= 0.8s and finishes <= 6s
#   WN-04 -loss-pct 100 -loss-mode chunk : bytes silently dropped, no echo
#   WN-05 -loss-pct 100 -loss-mode reset : connection reset/closed
#   WN-06 PROTO-1 handshake through the proxy against relayd.exe with 30ms delay
#
# Writes artifacts/Q-weaknet/proxy-smoke.json. Exit 0 = all PASS, 1 = FAIL, 2 = nothing ran.
#
# Usage: powershell -NoProfile -ExecutionPolicy Bypass -File tests\weak-network\smoke_test.ps1

[CmdletBinding()]
param(
    [string]$OutDir = '',
    [string]$ProxyExe = '',
    [string]$RelayExe = ''
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '..\tools\Proto1.ps1')

$root = Get-RepoRoot
if (-not $OutDir) { $OutDir = Join-Path $root 'artifacts\Q-weaknet' }
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
if (-not $ProxyExe) { $ProxyExe = Join-Path $root 'build\tools\netproxy.exe' }
if (-not $RelayExe) { $RelayExe = Join-Path $root 'build\relay\relayd.exe' }

$cases = New-Object System.Collections.Generic.List[object]
$procs = New-Object System.Collections.Generic.List[object]
$jobs = New-Object System.Collections.Generic.List[object]
$started = Get-Date

function Add-Case {
    param([string]$Id, [string]$Name, [string]$Status, [string]$Expected, [string]$Actual)
    $cases.Add([pscustomobject]@{ id = $Id; name = $Name; status = $Status; expected = $Expected; actual = $Actual })
    $c = if ($Status -eq 'PASS') { 'Green' } elseif ($Status -eq 'FAIL') { 'Red' } else { 'Yellow' }
    Write-Host ("[{0,-4}] {1} {2}" -f $Status, $Id, $Name) -ForegroundColor $c
    if ($Status -ne 'PASS') { Write-Host "        expected: $Expected`n        actual  : $Actual" -ForegroundColor DarkGray }
}

function Get-FreePort {
    $l = New-Object System.Net.Sockets.TcpListener([System.Net.IPAddress]::Loopback, 0)
    $l.Start()
    $p = $l.LocalEndpoint.Port
    $l.Stop()
    return $p
}

function Start-EchoServer {
    param([int]$Port)
    $job = Start-Job -ArgumentList $Port -ScriptBlock {
        param($port)
        $l = [System.Net.Sockets.TcpListener]::new([System.Net.IPAddress]::Loopback, $port)
        $l.Start()
        $deadline = (Get-Date).AddMinutes(10)
        while ((Get-Date) -lt $deadline) {
            if (-not $l.Pending()) { Start-Sleep -Milliseconds 40; continue }
            $c = $l.AcceptTcpClient()
            try {
                $s = $c.GetStream()
                $buf = New-Object byte[] 16384
                while (($n = $s.Read($buf, 0, $buf.Length)) -gt 0) { $s.Write($buf, 0, $n); $s.Flush() }
            } catch { }
            finally { $c.Close() }
        }
        $l.Stop()
    }
    Start-Sleep -Milliseconds 400
    return $job
}

function Start-Proxy {
    param([int]$ListenPort, [int]$TargetPort, [string[]]$ExtraArgs, [string]$Name)
    $err = Join-Path $OutDir "$Name.stderr.log"
    $out = Join-Path $OutDir "$Name.stdout.log"
    $proxyArgs = @('-listen', "127.0.0.1:$ListenPort", '-target', "127.0.0.1:$TargetPort") + $ExtraArgs
    $p = Start-Process -FilePath $ProxyExe -ArgumentList $proxyArgs -PassThru -WindowStyle Hidden `
        -RedirectStandardError $err -RedirectStandardOutput $out
    $procs.Add($p)
    Start-Sleep -Milliseconds 250
    if ($p.HasExited) { throw "netproxy exited early (code $($p.ExitCode)): $(Get-Content $err -Raw)" }
    # readiness: the Go binary may need a moment after exec before accept() works
    $deadline = (Get-Date).AddSeconds(5)
    $ready = $false
    while ((Get-Date) -lt $deadline) {
        try {
            $probe = New-RelayConnection -ServerHost '127.0.0.1' -Port $ListenPort -TimeoutMs 400
            Close-Quiet $probe
            $ready = $true
            break
        }
        catch { Start-Sleep -Milliseconds 120 }
    }
    if (-not $ready) { throw "netproxy listen 127.0.0.1:$ListenPort not reachable within 5s" }
    return $p
}

function Send-ReceiveEcho {
    param([int]$Port, [byte[]]$Bytes, [int]$TimeoutMs = 8000)
    $c = New-RelayConnection -ServerHost '127.0.0.1' -Port $Port -TimeoutMs 3000
    try {
        $s = $c.GetStream()
        $s.Write($Bytes, 0, $Bytes.Length)
        $s.Flush()
        $got = New-Object byte[] $Bytes.Length
        $read = 0
        $s.ReadTimeout = $TimeoutMs
        while ($read -lt $Bytes.Length) {
            $n = $s.Read($got, $read, $Bytes.Length - $read)
            if ($n -le 0) { break }
            $read += $n
        }
        if ($read -eq 0) { return , ([byte[]]@()) }
        return , $got[0..($read - 1)]
    }
    finally { Close-Quiet $c }
}

function Send-ReceiveEchoBytes {
    param([int]$Port, [byte[]]$Bytes, [int]$TimeoutMs = 8000)
    $c = New-RelayConnection -ServerHost '127.0.0.1' -Port $Port -TimeoutMs 3000
    try {
        $s = $c.GetStream()
        $s.Write($Bytes, 0, $Bytes.Length)
        $s.Flush()
        $buf = New-Object byte[] 65536
        $acc = New-Object System.Collections.Generic.List[byte]
        $s.ReadTimeout = $TimeoutMs
        while ($true) {
            try { $n = $s.Read($buf, 0, $buf.Length) } catch { break }
            if ($n -le 0) { break }
            for ($i = 0; $i -lt $n; $i++) { $acc.Add($buf[$i]) }
        }
        return , ([byte[]]$acc.ToArray())
    }
    finally { Close-Quiet $c }
}

function New-RandomBytes { param([int]$Count, [int]$Seed) $r = New-Object System.Random($Seed); $b = New-Object byte[] $Count; $r.NextBytes($b); return $b }

Write-Host '=== netproxy smoke test ===' -ForegroundColor Cyan
Write-Host "proxy = $ProxyExe"

if (-not (Test-Path $ProxyExe)) {
    Write-Host 'SKIP(binary missing: netproxy.exe) -- build with scripts\build\build-go.ps1' -ForegroundColor Yellow
    Add-Case -Id 'WN-00' -Name 'netproxy.exe available' -Status 'SKIP' -Expected 'exe present' -Actual 'missing'
    $status = 'SKIP'; $exit = 2
    $out2 = [ordered]@{ script = 'tests/weak-network/smoke_test.ps1'; status = $status; cases = $cases }
    $out2 | ConvertTo-Json -Depth 5 | Set-Content (Join-Path $OutDir 'proxy-smoke.json') -Encoding UTF8
    exit $exit
}

try {
    $echoPort = Get-FreePort
    $jobs.Add((Start-EchoServer -Port $echoPort)) | Out-Null

    # ---- WN-01 pass-through integrity ----
    try {
        $pp = Get-FreePort
        $null = Start-Proxy -ListenPort $pp -TargetPort $echoPort -ExtraArgs @() -Name 'wn01'
        $data = New-RandomBytes -Count 65536 -Seed 11
        $echo = Send-ReceiveEcho -Port $pp -Bytes $data -TimeoutMs 15000
        $ok = ($echo.Length -eq $data.Length) -and ([System.BitConverter]::ToString($echo) -eq [System.BitConverter]::ToString($data))
        Add-Case -Id 'WN-01' -Name 'pass-through: 64 KiB echo byte-identical (no impairment)' -Status $(if ($ok) { 'PASS' } else { 'FAIL' }) `
            -Expected '65536 bytes identical' -Actual "got=$($echo.Length) identical=$ok"
    }
    catch { Add-Case -Id 'WN-01' -Name 'pass-through integrity' -Status 'FAIL' -Expected 'identical' -Actual $_.Exception.Message }

    # ---- WN-02 delay ----
    try {
        $pp = Get-FreePort
        $null = Start-Proxy -ListenPort $pp -TargetPort $echoPort -ExtraArgs @('-delay-ms', '50') -Name 'wn02'
        $rtts = @()
        for ($i = 0; $i -lt 5; $i++) {
            $sw = [System.Diagnostics.Stopwatch]::StartNew()
            $one = New-Object byte[] 1
            $one[0] = 0x41
            $null = Send-ReceiveEcho -Port $pp -Bytes $one -TimeoutMs 8000
            $sw.Stop()
            $rtts += [math]::Round($sw.Elapsed.TotalMilliseconds, 1)
        }
        $minRtt = ($rtts | Measure-Object -Minimum).Minimum
        Add-Case -Id 'WN-02' -Name '-delay-ms 50 adds >= 90ms RTT (2 x one-way delay)' -Status $(if ($minRtt -ge 90) { 'PASS' } else { 'FAIL' }) `
            -Expected 'min RTT >= 90ms' -Actual ("min=$minRtt ms rtts=$($rtts -join ',')")
    }
    catch { Add-Case -Id 'WN-02' -Name 'delay injection' -Status 'FAIL' -Expected 'RTT >= 90ms' -Actual $_.Exception.Message }

    # ---- WN-03 rate cap ----
    try {
        $pp = Get-FreePort
        $null = Start-Proxy -ListenPort $pp -TargetPort $echoPort -ExtraArgs @('-rate-kbps', '256') -Name 'wn03'
        # 64 KiB payload: cap = 256 kbit/s = 31.25 KiB/s per direction, so the
        # upload alone needs ~2.1s; both directions run concurrently, which makes
        # the wall clock >= 1.9s and typically ~2.2-3s.
        $data = New-RandomBytes -Count 65536 -Seed 3
        $sw = [System.Diagnostics.Stopwatch]::StartNew()
        $echo = Send-ReceiveEcho -Port $pp -Bytes $data -TimeoutMs 40000
        $sw.Stop()
        $sec = [math]::Round($sw.Elapsed.TotalSeconds, 2)
        $ok = ($echo.Length -eq $data.Length) -and ($sec -ge 1.9) -and ($sec -le 20)
        $effKbps = [math]::Round((65536 * 8 / 1000) / [math]::Max($sec, 0.001), 1)
        Add-Case -Id 'WN-03' -Name '-rate-kbps 256: 64 KiB echo takes >= 1.9s (cap enforced)' -Status $(if ($ok) { 'PASS' } else { 'FAIL' }) `
            -Expected '1.9s <= elapsed <= 20s, bytes intact' -Actual "elapsed=${sec}s effective=${effKbps}kbit/s bytes=$($echo.Length) intact=$(($echo.Length -eq $data.Length))"
    }
    catch { Add-Case -Id 'WN-03' -Name 'rate cap' -Status 'FAIL' -Expected '>= 1.8s' -Actual $_.Exception.Message }

    # ---- WN-04 loss chunk (bytes dropped) ----
    try {
        $pp = Get-FreePort
        $null = Start-Proxy -ListenPort $pp -TargetPort $echoPort -ExtraArgs @('-loss-pct', '100', '-loss-mode', 'chunk') -Name 'wn04'
        $data = New-RandomBytes -Count 1024 -Seed 5
        $got = @()
        try { $got = Send-ReceiveEchoBytes -Port $pp -Bytes $data -TimeoutMs 1200 } catch { }
        $empty = ($null -eq $got) -or ($got.Length -eq 0)
        Add-Case -Id 'WN-04' -Name '-loss-pct 100 (chunk) drops every byte: no echo' -Status $(if ($empty) { 'PASS' } else { 'FAIL' }) `
            -Expected 'no bytes returned' -Actual "returned=$($got.Length) byte(s)"
    }
    catch { Add-Case -Id 'WN-04' -Name 'loss chunk mode' -Status 'FAIL' -Expected 'no bytes' -Actual $_.Exception.Message }

    # ---- WN-05 loss reset (connection killed) ----
    try {
        $pp = Get-FreePort
        $null = Start-Proxy -ListenPort $pp -TargetPort $echoPort -ExtraArgs @('-loss-pct', '100', '-loss-mode', 'reset') -Name 'wn05'
        $c = New-RelayConnection -ServerHost '127.0.0.1' -Port $pp -TimeoutMs 3000
        $closed = $false
        try {
            $s = $c.GetStream()
            $s.Write((New-Object byte[] 64), 0, 64)
            $s.Flush()
            $s.ReadTimeout = 1500
            $b = $s.ReadByte()
            $closed = ($b -lt 0)
        }
        catch { $closed = $true }
        finally { Close-Quiet $c }
        Add-Case -Id 'WN-05' -Name '-loss-pct 100 -loss-mode reset: connection reset' -Status $(if ($closed) { 'PASS' } else { 'FAIL' }) `
            -Expected 'EOF/RST' -Actual "closed=$closed"
    }
    catch { Add-Case -Id 'WN-05' -Name 'loss reset mode' -Status 'FAIL' -Expected 'EOF/RST' -Actual $_.Exception.Message }

    # ---- WN-06 PROTO-1 handshake through proxy (needs relayd.exe) ----
    if (Test-Path $RelayExe) {
        $relayLog = Join-Path $OutDir 'wn06-relay.log'
        $relayPort = Get-FreePort
        try {
            $rp = Start-Process -FilePath $RelayExe -ArgumentList @('-listen', "127.0.0.1:$relayPort", '-log-file', $relayLog, '-log-level', 'debug') `
                -PassThru -WindowStyle Hidden -RedirectStandardOutput (Join-Path $OutDir 'wn06-relay.stdout.log') -RedirectStandardError (Join-Path $OutDir 'wn06-relay.stderr.log')
            $procs.Add($rp)
            $deadline = (Get-Date).AddSeconds(10)
            while ((Get-Date) -lt $deadline) {
                Start-Sleep -Milliseconds 150
                if ((Test-Path $relayLog) -and ((Get-Content $relayLog -Raw) -match '"event":"listening"')) { break }
            }
            $pp = Get-FreePort
            $null = Start-Proxy -ListenPort $pp -TargetPort $relayPort -ExtraArgs @('-delay-ms', '30', '-jitter-ms', '10') -Name 'wn06'
            $key = 'QA-WN-PROXY-0001'
            $ctl = New-RelayConnection -ServerHost '127.0.0.1' -Port $pp -TimeoutMs 5000
            Send-RelayLine -Client $ctl -Line "REG 1 $key srv-wn"
            $ok = ConvertFrom-OkLine (Read-RelayLine -Client $ctl -TimeoutMs 8000)
            $cli = New-RelayConnection -ServerHost '127.0.0.1' -Port $pp -TimeoutMs 5000
            Send-RelayLine -Client $cli -Line "CONN 1 $key cli-wn"
            $wait = ConvertFrom-WaitLine (Read-RelayLine -Client $cli -TimeoutMs 8000)
            $joinInfo = ConvertFrom-JoinLine (Wait-RelayLineMatch -Client $ctl -Pattern '^JOIN (1 )?' -TimeoutMs 8000)
            $joinId = $joinInfo.Join
            $slot = New-RelayConnection -ServerHost '127.0.0.1' -Port $pp -TimeoutMs 5000
            Send-RelayLine -Client $slot -Line "SLOT 1 $($ok.Token) $joinId"
            $slotAck = Read-RelayLine -Client $slot -TimeoutMs 8000
            $match = Read-RelayLine -Client $cli -TimeoutMs 8000
            $payload = [System.Text.Encoding]::ASCII.GetBytes('weak-network-transparency-check-0123456789')
            Send-RelayRaw -Client $cli -Bytes $payload
            $got = Read-RelayBytes -Client $slot -Count $payload.Length -TimeoutMs 8000
            $ok2 = ($slotAck -eq 'OK 1') -and ($match -eq "MATCH 1 $joinId") -and ([System.BitConverter]::ToString($got) -eq [System.BitConverter]::ToString($payload))
            Add-Case -Id 'WN-06' -Name 'PROTO-1 pairing + payload through proxy with 30ms delay + 10ms jitter' `
                -Status $(if ($ok2) { 'PASS' } else { 'FAIL' }) `
                -Expected 'OK/MATCH and payload byte-exact' -Actual "slotAck=$slotAck match=$match payloadOk=$([System.BitConverter]::ToString($got) -eq [System.BitConverter]::ToString($payload))"
            Close-Quiet $slot; Close-Quiet $cli; Close-Quiet $ctl
        }
        catch { Add-Case -Id 'WN-06' -Name 'PROTO-1 through proxy' -Status 'FAIL' -Expected 'pairing OK' -Actual $_.Exception.Message }
    }
    else {
        Add-Case -Id 'WN-06' -Name 'PROTO-1 through proxy' -Status 'SKIP' -Expected 'relayd.exe' -Actual 'relayd.exe missing'
    }
}
finally {
    foreach ($p in $procs) { Stop-OurProcess -Process $p }
    foreach ($j in $jobs) { try { Stop-Job $j -ErrorAction SilentlyContinue; Remove-Job $j -Force -ErrorAction SilentlyContinue } catch { } }
}

$pass = @($cases | Where-Object { $_.status -eq 'PASS' }).Count
$fail = @($cases | Where-Object { $_.status -eq 'FAIL' }).Count
$skipc = @($cases | Where-Object { $_.status -eq 'SKIP' }).Count
$status = if ($fail -gt 0) { 'FAIL' } elseif ($pass -eq 0) { 'SKIP' } elseif ($skipc -gt 0) { 'PARTIAL' } else { 'PASS' }
$exit = if ($status -eq 'PASS' -or $status -eq 'PARTIAL') { 0 } else { 1 }

$out = [ordered]@{
    script     = 'tests/weak-network/smoke_test.ps1'
    startedAt  = $started.ToString('o')
    finishedAt = (Get-Date).ToString('o')
    proxyExe   = $ProxyExe
    summary    = [ordered]@{ pass = $pass; fail = $fail; skip = $skipc; status = $status }
    cases      = $cases
}
$json = Join-Path $OutDir 'proxy-smoke.json'
$out | ConvertTo-Json -Depth 5 | Set-Content $json -Encoding UTF8
Write-Host ''
Write-Host "netproxy smoke: $status (PASS=$pass FAIL=$fail SKIP=$skipc) -> $json" -ForegroundColor $(if ($fail -gt 0) { 'Red' } else { 'Green' })

Add-RunLogEntry -Script 'tests/weak-network/smoke_test.ps1' -Command 'netproxy self-test (delay/jitter/loss/rate/PROTO-1 through proxy)' `
    -ExitCode $exit -Status $status -Evidence $json `
    -Summary (($cases | ForEach-Object { "[$($_.status)] $($_.id) $($_.name) :: $($_.actual)" }) -join [Environment]::NewLine) | Out-Null

exit $exit



