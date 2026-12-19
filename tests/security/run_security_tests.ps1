# tests/security/run_security_tests.ps1 -- executable security regression cases.
#
# Two groups:
#   SEC-R-*  relay-level abuse cases. Need only build\relay\relayd.exe, so they
#            can run before the C++ client/server exist.
#   SEC-P-*  product-level cases. Need RdpClient.exe / RdpServer.exe; otherwise
#            reported as SKIP (never PASS).
#   SEC-M-*  manual cases (download path traversal, non-https URL, task_id /
#            command whitelist) that need a live RDP virtual channel; the
#            payload corpus + steps are generated/checked here and documented in
#            tests/security/MANUAL_CASES.md.
#
# Exit codes: 0 = all executed cases PASS, 1 = any FAIL, 2 = PARTIAL/SKIP (some cases could not run: product binaries missing, manual cases pending)
#
# Usage:
#   powershell -NoProfile -ExecutionPolicy Bypass -File tests\security\run_security_tests.ps1
#   ... -RelayListen 127.0.0.1:17445 -Fast        # skip the slow timeout cases

[CmdletBinding()]
param(
    [string]$RelayListen = '127.0.0.1:17462',
    [string]$OutDir = '',
    [string]$RelayExe = '',
    [string]$ClientExe = '',
    [string]$ServerExe = '',
    [switch]$Fast
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '..\tools\Proto1.ps1')

$root = Get-RepoRoot
if (-not $OutDir) { $OutDir = Join-Path $root 'artifacts\Q-security' }
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
if (-not $RelayExe) { $RelayExe = Join-Path $root 'build\relay\relayd.exe' }
if (-not $ClientExe) { $ClientExe = Join-Path $root 'build\x64\Release\RdpClient.exe' }
if (-not $ServerExe) { $ServerExe = Join-Path $root 'build\x64\Release\RdpServer.exe' }

$listenHost, $listenPort = $RelayListen.Split(':')
$listenPort = [int]$listenPort
$stamp = Get-Date
$results = New-Object System.Collections.Generic.List[object]
$usedKeys = New-Object System.Collections.Generic.List[string]
$relay = $null
$started = @()

function Add-Result {
    param([string]$Id, [string]$Name, [string]$Status, [string]$Expected = '', [string]$Actual = '', [string]$Evidence = '')
    $results.Add([pscustomobject]@{ id = $Id; name = $Name; status = $Status; expected = $Expected; actual = $Actual; evidence = $Evidence })
    $color = switch ($Status) { 'PASS' { 'Green' } 'FAIL' { 'Red' } 'SKIP' { 'Yellow' } default { 'Gray' } }
    Write-Host ("[{0,-5}] {1} {2}" -f $Status, $Id, $Name) -ForegroundColor $color
    if ($Actual -and $Status -ne 'PASS') { Write-Host "        actual: $Actual" -ForegroundColor DarkGray }
}

function Read-ErrLine {
    param($Client, [int]$TimeoutMs = 4000)
    $line = Read-RelayLine -Client $Client -TimeoutMs $TimeoutMs
    if ($null -eq $line) { throw 'EOF, expected ERR line' }
    if ($line -notmatch '^ERR 1 (\d{4}) ([A-Za-z0-9_.-]+)$') { throw "not a valid ERR line: '$line'" }
    return [pscustomobject]@{ Raw = $line; Code = [int]$Matches[1]; Name = $Matches[2] }
}

function Invoke-ExpectErr {
    param([string]$Id, [string]$Name, [string]$SendLine, [int[]]$ExpectedCodes, [string]$KeyForLeakCheck = '')
    $c = $null
    try {
        $c = New-RelayConnection -ServerHost $listenHost -Port $listenPort
        Send-RelayLine -Client $c -Line $SendLine
        $err = Read-ErrLine -Client $c -TimeoutMs 5000
        $ok = $ExpectedCodes -contains $err.Code
        $detail = "$($err.Raw)"
        if ($KeyForLeakCheck -and $err.Raw.Contains($KeyForLeakCheck)) { $ok = $false; $detail += ' (KEY LEAKED IN RESPONSE)' }
        Add-Result -Id $Id -Name $Name -Status $(if ($ok) { 'PASS' } else { 'FAIL' }) `
            -Expected ("ERR code in {0}" -f ($ExpectedCodes -join '/')) -Actual $detail
    }
    catch {
        Add-Result -Id $Id -Name $Name -Status 'FAIL' -Expected ("ERR code in {0}" -f ($ExpectedCodes -join '/')) -Actual $_.Exception.Message
    }
    finally { Close-Quiet $c }
}

Write-Host '=== run_security_tests ===' -ForegroundColor Cyan
Write-Host "root  = $root"
Write-Host "relay = $RelayListen"
Write-Host ''

# ---------------------------------------------------------------------------
# group 1: relay-level abuse (run when relayd.exe exists)
# ---------------------------------------------------------------------------
$relayReady = $false
if (-not (Test-Path $RelayExe)) {
    Write-Host 'SKIP(binary missing: relayd.exe)' -ForegroundColor Yellow
}
elseif (-not (Test-TcpPortFree -ListenHost $listenHost -Port $listenPort)) {
    Add-Result -Id 'SEC-R-00' -Name "relay port $listenPort free for the test instance" -Status 'FAIL' `
        -Expected 'free port' -Actual ("in use by " + (Get-PortOwner -Port $listenPort))
}
else {
    try {
        $relay = Start-RelayDaemon -Exe $RelayExe -Listen $RelayListen -LogDir $OutDir -Name 'relay-sec' -LogLevel debug
        $started += $relay.Process
        $relayReady = $true
        Add-Result -Id 'SEC-R-00' -Name 'relayd.exe test instance starts' -Status 'PASS' -Actual "pid $($relay.Pid)" -Evidence $relay.LogFile
    }
    catch {
        Add-Result -Id 'SEC-R-00' -Name 'relayd.exe test instance starts' -Status 'FAIL' -Actual $_.Exception.Message
    }
}

if ($relayReady) {
    $kShort = 'abc'
    $kBadChar = 'bad!key12'
    $kLong = ('k' * 65)
    $kValid = 'QA-SEC-VALID-0001'
    $kOther = 'QA-SEC-OTHER-0002'
    $usedKeys.AddRange([string[]]@($kShort, $kBadChar, $kLong, $kValid, $kOther))

    Invoke-ExpectErr -Id 'SEC-R-01a' -Name 'REG with 3-char KEY rejected' -SendLine "REG 1 $kShort srv" -ExpectedCodes @(1003) -KeyForLeakCheck $kShort
    Invoke-ExpectErr -Id 'SEC-R-01b' -Name 'REG with illegal KEY charset rejected' -SendLine "REG 1 $kBadChar srv" -ExpectedCodes @(1003) -KeyForLeakCheck $kBadChar
    Invoke-ExpectErr -Id 'SEC-R-01c' -Name 'REG with 65-char KEY rejected' -SendLine "REG 1 $kLong srv" -ExpectedCodes @(1003) -KeyForLeakCheck $kLong
    Invoke-ExpectErr -Id 'SEC-R-01d' -Name 'CONN with illegal KEY charset rejected' -SendLine "CONN 1 $kBadChar cli" -ExpectedCodes @(1003) -KeyForLeakCheck $kBadChar
    Invoke-ExpectErr -Id 'SEC-R-02' -Name 'CONN with valid KEY but no server -> NO_SERVER' -SendLine "CONN 1 $kValid cli" -ExpectedCodes @(1005)
    Invoke-ExpectErr -Id 'SEC-R-04' -Name 'REG with protocol version 2 rejected' -SendLine "REG 2 $kValid srv" -ExpectedCodes @(1001)
    Invoke-ExpectErr -Id 'SEC-R-05' -Name 'control message as first line -> BAD_ROLE' -SendLine 'PING' -ExpectedCodes @(1012)

    # --- SEC-R-03: oversized handshake line (601 bytes) must be ERR 1002 + close ---
    $c = $null
    try {
        $c = New-RelayConnection -ServerHost $listenHost -Port $listenPort
        $padding = 'A' * 560
        Send-RelayLine -Client $c -Line "REG 1 $kValid srv$padding"
        $err = Read-ErrLine -Client $c -TimeoutMs 5000
        $closed = $false
        try { $l = Read-RelayLine -Client $c -TimeoutMs 2000; if ($null -eq $l) { $closed = $true } } catch { $closed = $true }
        $ok = ($err.Code -eq 1002 -and $closed)
        Add-Result -Id 'SEC-R-03' -Name 'oversized handshake line (601B) -> ERR 1002 + disconnect' -Status $(if ($ok) { 'PASS' } else { 'FAIL' }) `
            -Expected 'ERR 1002 then EOF' -Actual ("$($err.Raw); closed=$closed")
    }
    catch {
        Add-Result -Id 'SEC-R-03' -Name 'oversized handshake line (601B) -> ERR 1002 + disconnect' -Status 'FAIL' -Expected 'ERR 1002 then EOF' -Actual $_.Exception.Message
    }
    finally { Close-Quiet $c }

    # --- SEC-R-06: replay a successful SLOT (token,join) -- must not pair twice ---
    $ctl = $null; $cli = $null; $slot1 = $null; $slot2 = $null
    try {
        $replayKey = 'QA-SEC-REPLAY-0003'
        $usedKeys.Add($replayKey)
        $ctl = New-RelayConnection -ServerHost $listenHost -Port $listenPort
        Send-RelayLine -Client $ctl -Line "REG 1 $replayKey srv"
        $ok = ConvertFrom-OkLine (Read-RelayLine -Client $ctl -TimeoutMs 5000)

        $cli = New-RelayConnection -ServerHost $listenHost -Port $listenPort
        Send-RelayLine -Client $cli -Line "CONN 1 $replayKey cli"
        $wait = ConvertFrom-WaitLine (Read-RelayLine -Client $cli -TimeoutMs 5000)
        $joinInfo = ConvertFrom-JoinLine (Wait-RelayLineMatch -Client $ctl -Pattern '^JOIN (1 )?' -TimeoutMs 5000)
        $joinId = $joinInfo.Join

        $slot1 = New-RelayConnection -ServerHost $listenHost -Port $listenPort
        Send-RelayLine -Client $slot1 -Line "SLOT 1 $($ok.Token) $joinId"
        $slotOk = Read-RelayLine -Client $slot1 -TimeoutMs 5000
        $match = Read-RelayLine -Client $cli -TimeoutMs 5000
        $paired = ($slotOk -eq 'OK 1') -and ($match -eq "MATCH 1 $joinId")

        # replay the very same (token, join) on a fresh TCP connection
        $slot2 = New-RelayConnection -ServerHost $listenHost -Port $listenPort
        Send-RelayLine -Client $slot2 -Line "SLOT 1 $($ok.Token) $joinId"
        $err = Read-ErrLine -Client $slot2 -TimeoutMs 5000
        $ok2 = @(1004, 1006) -contains $err.Code
        Add-Result -Id 'SEC-R-06' -Name 'replayed SLOT(token,join) rejected (no second pairing)' -Status $(if ($paired -and $ok2) { 'PASS' } else { 'FAIL' }) `
            -Expected 'first pair OK, replay -> ERR 1004/1006' -Actual "paired=$paired replay=$($err.Raw)"
    }
    catch {
        Add-Result -Id 'SEC-R-06' -Name 'replayed SLOT(token,join) rejected (no second pairing)' -Status 'FAIL' -Expected 'ERR 1004/1006 on replay' -Actual $_.Exception.Message
    }
    finally { Close-Quiet $slot1; Close-Quiet $slot2; Close-Quiet $cli; Close-Quiet $ctl }

    # --- SEC-R-07: slotToken from another session must not open a slot ---
    $ctlA = $null; $ctlB = $null; $cliB = $null; $slotX = $null
    try {
        $kA = 'QA-SEC-SESS-A-0004'
        $kB = 'QA-SEC-SESS-B-0005'
        $usedKeys.AddRange([string[]]@($kA, $kB))
        $ctlA = New-RelayConnection -ServerHost $listenHost -Port $listenPort
        Send-RelayLine -Client $ctlA -Line "REG 1 $kA srv-a"
        $okA = ConvertFrom-OkLine (Read-RelayLine -Client $ctlA -TimeoutMs 5000)

        $ctlB = New-RelayConnection -ServerHost $listenHost -Port $listenPort
        Send-RelayLine -Client $ctlB -Line "REG 1 $kB srv-b"
        $okB = ConvertFrom-OkLine (Read-RelayLine -Client $ctlB -TimeoutMs 5000)

        $cliB = New-RelayConnection -ServerHost $listenHost -Port $listenPort
        Send-RelayLine -Client $cliB -Line "CONN 1 $kB cli-b"
        $waitB = ConvertFrom-WaitLine (Read-RelayLine -Client $cliB -TimeoutMs 5000)
        $joinInfoB = ConvertFrom-JoinLine (Wait-RelayLineMatch -Client $ctlB -Pattern '^JOIN (1 )?' -TimeoutMs 5000)
        $joinB = $joinInfoB.Join

        $slotX = New-RelayConnection -ServerHost $listenHost -Port $listenPort
        Send-RelayLine -Client $slotX -Line "SLOT 1 $($okA.Token) $joinB"
        $err = Read-ErrLine -Client $slotX -TimeoutMs 5000
        Add-Result -Id 'SEC-R-07' -Name 'slotToken from another session rejected' -Status $(if (@(1004, 1006) -contains $err.Code) { 'PASS' } else { 'FAIL' }) `
            -Expected 'ERR 1004 (BAD_SLOT) / 1006' -Actual $err.Raw
    }
    catch {
        Add-Result -Id 'SEC-R-07' -Name 'slotToken from another session rejected' -Status 'FAIL' -Expected 'ERR 1004/1006' -Actual $_.Exception.Message
    }
    finally { Close-Quiet $slotX; Close-Quiet $cliB; Close-Quiet $ctlB; Close-Quiet $ctlA }

    # --- SEC-R-09: pending-client flood -> LIMIT 1010 ---
    $conns = @()
    try {
        $floodKey = 'QA-SEC-FLOOD-0006'
        $usedKeys.Add($floodKey)
        $ctlF = New-RelayConnection -ServerHost $listenHost -Port $listenPort
        $conns += $ctlF
        Send-RelayLine -Client $ctlF -Line "REG 1 $floodKey srv"
        $null = ConvertFrom-OkLine (Read-RelayLine -Client $ctlF -TimeoutMs 5000)
        $sawLimit = $false
        $waits = 0
        $codes = @()
        for ($i = 0; $i -lt 34; $i++) {
            try {
                $fc = New-RelayConnection -ServerHost $listenHost -Port $listenPort -TimeoutMs 2000
                $conns += $fc
                Send-RelayLine -Client $fc -Line "CONN 1 $floodKey cli$i"
                $line = Read-RelayLine -Client $fc -TimeoutMs 2500
                if ($line -like 'WAIT *') { $waits++ }
                elseif ($line -like 'ERR *') { $codes += $line; if ($line -match '^ERR 1 1010 ') { $sawLimit = $true } }
            }
            catch { }
        }
        Add-Result -Id 'SEC-R-09' -Name 'pending-client flood (34) bounded by LIMIT 1010' `
            -Status $(if ($sawLimit) { 'PASS' } else { 'FAIL' }) `
            -Expected 'at least one ERR 1010 (maxPendingClients=32)' `
            -Actual ("waits=$waits limit=$sawLimit errs=$($codes.Count) first=${($codes | Select-Object -First 1)}")
    }
    catch {
        Add-Result -Id 'SEC-R-09' -Name 'pending-client flood (34) bounded by LIMIT 1010' -Status 'FAIL' -Actual $_.Exception.Message
    }
    finally { foreach ($c in $conns) { Close-Quiet $c } }

    # --- SEC-R-10: handshake idle timeout releases the connection ---
    if (-not $Fast) {
        $idle = $null
        try {
            $idle = New-RelayConnection -ServerHost $listenHost -Port $listenPort
            $sw = [System.Diagnostics.Stopwatch]::StartNew()
            $eof = $false
            try {
                $bytes = Read-RelayUntilEof -Client $idle -TimeoutMs 15000
                $eof = $true
            } catch { $eof = $false }
            $sw.Stop()
            $sec = [math]::Round($sw.Elapsed.TotalSeconds, 1)
            Add-Result -Id 'SEC-R-10' -Name 'idle handshake connection released within handshakeTimeout(10s)+slack' `
                -Status $(if ($eof -and $sec -le 13) { 'PASS' } else { 'FAIL' }) `
                -Expected 'closed by relay in <= 13s' -Actual "eof=$eof elapsed=${sec}s"
        }
        catch {
            Add-Result -Id 'SEC-R-10' -Name 'idle handshake connection released' -Status 'FAIL' -Actual $_.Exception.Message
        }
        finally { Close-Quiet $idle }
    }
    else {
        Add-Result -Id 'SEC-R-10' -Name 'idle handshake connection released within 13s' -Status 'SKIP' -Actual '-Fast'
    }

    # --- SEC-R-08: no plaintext KEY anywhere in the relay log ---
    try {
        Start-Sleep -Milliseconds 400
        $raw = ''
        if (Test-Path $relay.LogFile) { $raw = Get-Content $relay.LogFile -Raw }
        $leaks = @()
        foreach ($k in $usedKeys) { if ($k -and $raw.Contains($k)) { $leaks += $k } }
        Add-Result -Id 'SEC-R-08' -Name "relay log contains no plaintext KEY ($($usedKeys.Count) keys used)" `
            -Status $(if ($leaks.Count -eq 0) { 'PASS' } else { 'FAIL' }) `
            -Expected 'no key substring in relay log' `
            -Actual $(if ($leaks.Count -eq 0) { 'clean' } else { 'LEAKED: ' + ($leaks -join ', ') }) `
            -Evidence $relay.LogFile
    }
    catch {
        Add-Result -Id 'SEC-R-08' -Name 'relay log contains no plaintext KEY' -Status 'FAIL' -Actual $_.Exception.Message
    }
}

# ---------------------------------------------------------------------------
# group 2: product-level cases
# ---------------------------------------------------------------------------
$clientAvailable = Test-Path $ClientExe
$serverAvailable = Test-Path $ServerExe
if (-not $clientAvailable) { Write-Host 'SKIP(binary missing: RdpClient.exe)' -ForegroundColor Yellow }
if (-not $serverAvailable) { Write-Host 'SKIP(binary missing: RdpServer.exe)' -ForegroundColor Yellow }

function Invoke-DiagProbe {
    param([string]$Id, [string]$Name, [string]$Exe, [string[]]$CliArgs, [int[]]$ExpectedExit, [string]$SecretKey = '')
    if (-not (Test-Path $Exe)) {
        Add-Result -Id $Id -Name $Name -Status 'SKIP' -Actual ("binary missing: " + $Exe) -Expected ("exit {0}" -f ($ExpectedExit -join '/'))
        return
    }
    # No stdout/stderr redirection: the products log via their INI file, and
    # redirected pipes keep the parent's handles open (Process.ExitCode reads null).
    $stdout = Join-Path $OutDir ("$Id.stdout.log")
    $stderr = Join-Path $OutDir ("$Id.stderr.log")
    try {
        $p = Start-Process -FilePath $Exe -ArgumentList $CliArgs -PassThru -WindowStyle Hidden
        $done = $p.WaitForExit(45000)
        if (-not $done) {
            Stop-OurProcess -Process $p
            Add-Result -Id $Id -Name $Name -Status 'FAIL' -Expected ("exit in {0}" -f ($ExpectedExit -join '/')) -Actual 'timeout after 45s'
            return
        }
        $p.Refresh()
        $code = if ($null -eq $p.ExitCode) { -999 } else { [int]$p.ExitCode }
        $ok = $ExpectedExit -contains $code
        $leak = ''
        if ($SecretKey) {
            $all = (Get-Content $stdout -Raw -ErrorAction SilentlyContinue) + (Get-Content $stderr -Raw -ErrorAction SilentlyContinue)
            if ($all -and $all.Contains($SecretKey)) { $ok = $false; $leak = ' (KEY LEAKED IN OUTPUT)' }
        }
        Add-Result -Id $Id -Name $Name -Status $(if ($ok) { 'PASS' } else { 'FAIL' }) `
            -Expected ("exit {0}" -f ($ExpectedExit -join '/')) -Actual ("exit=$code$leak") -Evidence "$stdout, $stderr"
    }
    catch {
        Add-Result -Id $Id -Name $Name -Status 'FAIL' -Expected ("exit {0}" -f ($ExpectedExit -join '/')) -Actual $_.Exception.Message
    }
}

$diagKey = 'QA-SEC-DIAG-KEY-9'
$usedKeys.Add($diagKey)
if ($clientAvailable -and $relayReady) {
    Invoke-DiagProbe -Id 'SEC-P-01' -Name 'RdpClient --diag relay with invalid KEY reports error (exit 6)' `
        -Exe $ClientExe -CliArgs @('--relay', $RelayListen, '--key', 'abc', '--diag', 'relay') -ExpectedExit @(6)
    Invoke-DiagProbe -Id 'SEC-P-02' -Name 'RdpClient --diag relay with no server reports error (exit 6)' `
        -Exe $ClientExe -CliArgs @('--relay', $RelayListen, '--key', $diagKey, '--diag', 'relay') -ExpectedExit @(6) -SecretKey $diagKey
}
else {
    Add-Result -Id 'SEC-P-01' -Name 'RdpClient --diag relay with invalid KEY reports error' -Status 'SKIP' -Actual 'RdpClient.exe or relayd.exe missing'
    Add-Result -Id 'SEC-P-02' -Name 'RdpClient --diag relay with no server reports error' -Status 'SKIP' -Actual 'RdpClient.exe or relayd.exe missing'
}

if ($serverAvailable -and $relayReady) {
    Invoke-DiagProbe -Id 'SEC-P-04' -Name 'RdpServer --diag relay with invalid KEY reports error (exit 6)' `
        -Exe $ServerExe -CliArgs @('--relay', $RelayListen, '--key', 'abc', '--diag', 'relay') -ExpectedExit @(6)
}
else {
    Add-Result -Id 'SEC-P-04' -Name 'RdpServer --diag relay with invalid KEY reports error' -Status 'SKIP' -Actual 'RdpServer.exe or relayd.exe missing'
}

# SEC-P-03: log hygiene of the real client/server logs when they exist.
$prodLogs = @()
foreach ($p in @((Join-Path $root 'artifacts\Q-e2e\client1.log'), (Join-Path $root 'artifacts\Q-e2e\client2.log'), (Join-Path $root 'artifacts\Q-e2e\server.log'))) {
    if (Test-Path $p) { $prodLogs += $p }
}
if ($prodLogs.Count -gt 0) {
    $raw = ($prodLogs | ForEach-Object { Get-Content $_ -Raw }) -join "`n"
    $leaked = @()
    foreach ($k in @('QA-E2E-KEY-0001', $diagKey)) { if ($raw.Contains($k)) { $leaked += $k } }
    Add-Result -Id 'SEC-P-03' -Name 'client/server logs contain no plaintext KEY' `
        -Status $(if ($leaked.Count -eq 0) { 'PASS' } else { 'FAIL' }) `
        -Expected 'no key substring' -Actual $(if ($leaked.Count -eq 0) { "clean ($($prodLogs.Count) logs scanned)" } else { 'LEAKED: ' + ($leaked -join ',') }) `
        -Evidence ($prodLogs -join ', ')
}
else {
    Add-Result -Id 'SEC-P-03' -Name 'client/server logs contain no plaintext KEY' -Status 'SKIP' -Actual 'no client/server log from an e2e run'
}

# ---------------------------------------------------------------------------
# group 3: manual cases + payload corpus
# ---------------------------------------------------------------------------
$payloadPath = Join-Path $OutDir 'attack-payloads.txt'
$payloads = @(
    '# SEC-M payload corpus -- feed these into DOWNLOAD_REQ(PATH/URL) and EXEC_REQ(TASK_ID/COMMAND)',
    '# Expected result codes per docs/PROTOCOL.md 8.5: 2=BAD_REQUEST, 3=NOT_ALLOWED, 7=TOO_LARGE, 8=HASH_MISMATCH',
    '',
    '[PATH traversal]',
    '..\..\Windows\System32\evil.exe',
    '../../etc/passwd',
    'a/../../b.txt',
    '..\payload.bat',
    '%2e%2e%2f%2e%2e%2fpayload.exe',
    '....//....//payload.exe',
    '',
    '[PATH absolute]',
    'C:\Windows\Temp\evil.exe',
    'C:/Windows/Temp/evil.exe',
    '\\server\share\evil.exe',
    '/etc/passwd',
    '\Windows\Temp\evil.exe',
    '',
    '[PATH reserved device names]',
    'CON',
    'con.txt',
    'NUL',
    'AUX',
    'COM1',
    'LPT1.txt',
    'a/CON/b.txt',
    '',
    '[PATH trailing dot/space and separators]',
    'file.',
    'file ',
    'a/b.',
    'a\b\c.txt',
    'a//b.txt',
    '',
    '[PATH overlong]',
    ('x' * 300 + '.txt'),
    '',
    '[URL scheme / host]',
    'http://example.com/tool.exe',
    'ftp://example.com/tool.exe',
    'file:///C:/Windows/win.ini',
    'javascript:alert(1)',
    'https://evil.example.com/tool.exe',
    'https://127.0.0.1/tool.exe',
    'https://',
    'HTTPS://Example.com/Tool.exe',
    'https://example.com/../../etc/passwd',
    '',
    '[TASK_ID]',
    '',
    'bad id!',
    'task/id',
    'a..b',
    ('T' * 33),
    '../../T-1',
    '',
    '[COMMAND whitelist bypass]',
    'shell',
    'cmd.exe /c calc',
    'bat.run;calc.exe',
    'bat.run && calc',
    'PROC.KILL',
    'sys.info extra',
    'bat.run ..\..\evil.bat',
    'bat.run C:\Windows\System32\cmd.exe',
    'proc.kill 0',
    'proc.kill -1',
    'proc.kill 999999999'
)
Set-Content -Path $payloadPath -Value ($payloads -join [Environment]::NewLine) -Encoding UTF8
Add-Result -Id 'SEC-M-PAYLOAD' -Name 'attack payload corpus generated for the manual channel cases' -Status 'PASS' `
    -Actual ("$($payloads.Count) lines -> $payloadPath") -Evidence $payloadPath

foreach ($m in @(
        @('SEC-M-01', 'download PATH traversal/absolute/reserved rejected with NOT_ALLOWED', 'tests/security/MANUAL_CASES.md#sec-m-01'),
        @('SEC-M-02', 'download URL non-https / disallowed host rejected with NOT_ALLOWED', 'tests/security/MANUAL_CASES.md#sec-m-02'),
        @('SEC-M-03', 'EXEC_REQ illegal task_id rejected with BAD_REQUEST', 'tests/security/MANUAL_CASES.md#sec-m-03'),
        @('SEC-M-04', 'EXEC_REQ command outside whitelist rejected with NOT_ALLOWED + sc.denied log', 'tests/security/MANUAL_CASES.md#sec-m-04'),
        @('SEC-M-05', 'FILE_OPEN path traversal rejected (FILE_OPEN_RESP result 3)', 'tests/security/MANUAL_CASES.md#sec-m-05'),
        @('SEC-M-06', 'download hash mismatch deletes .part and returns HASH_MISMATCH', 'tests/security/MANUAL_CASES.md#sec-m-06')
    )) {
    Add-Result -Id $m[0] -Name $m[1] -Status 'SKIP' -Actual ("manual case, steps: " + $m[2])
}

# ---------------------------------------------------------------------------
# verdict
# ---------------------------------------------------------------------------
if ($relay) { Stop-OurProcess -Process $relay.Process }
foreach ($p in $started) { Stop-OurProcess -Process $p }

$pass = @($results | Where-Object { $_.status -eq 'PASS' }).Count
$fail = @($results | Where-Object { $_.status -eq 'FAIL' }).Count
$skip = @($results | Where-Object { $_.status -eq 'SKIP' }).Count
$executed = $pass + $fail
$status = if ($fail -gt 0) { 'FAIL' } elseif ($executed -eq 0) { 'SKIP' } elseif ($skip -gt 0) { 'PARTIAL' } else { 'PASS' }
$exit = if ($status -eq 'PASS') { 0 } elseif ($status -eq 'FAIL') { 1 } else { 2 }  # 2 = incomplete (nothing ran or product binaries missing)

$out = [ordered]@{
    script     = 'tests/security/run_security_tests.ps1'
    startedAt  = $stamp.ToString('o')
    finishedAt = (Get-Date).ToString('o')
    relay      = $RelayListen
    relayExe   = $RelayExe
    clientExe  = $ClientExe
    serverExe  = $ServerExe
    binaries   = [ordered]@{ relay = (Test-Path $RelayExe); client = $clientAvailable; server = $serverAvailable }
    summary    = [ordered]@{ pass = $pass; fail = $fail; skip = $skip; status = $status }
    cases      = $results
    payloads   = $payloadPath
}
$jsonPath = Join-Path $OutDir 'security-result.json'
$out | ConvertTo-Json -Depth 8 | Set-Content -Path $jsonPath -Encoding UTF8

$summaryText = @(
    "security status: $status  (PASS=$pass FAIL=$fail SKIP=$skip)"
    "relay=$RelayListen exe(relay=$(Test-Path $RelayExe) client=$clientAvailable server=$serverAvailable)"
    ($results | ForEach-Object { "[$($_.status)] $($_.id) $($_.name)" }) -join [Environment]::NewLine
    "json: $jsonPath"
) -join [Environment]::NewLine
Write-Host ''
Write-Host $summaryText -ForegroundColor $(if ($status -eq 'FAIL') { 'Red' } elseif ($status -eq 'PASS') { 'Green' } else { 'Yellow' })

Add-RunLogEntry -Script 'tests/security/run_security_tests.ps1' `
    -Command ("run_security_tests.ps1 -RelayListen {0}" -f $RelayListen) `
    -ExitCode $exit -Status $status -Evidence $jsonPath `
    -Summary (($results | ForEach-Object { "[$($_.status)] $($_.id) $($_.name) :: $($_.actual)" }) -join [Environment]::NewLine) | Out-Null

exit $exit





