# tests/tools/Proto1.ps1 -- shared helpers for PROTO-1 socket-level tests.
#
# ASCII only on purpose: Windows PowerShell 5.1 decodes BOM-less scripts as ANSI,
# so non-ASCII comments would be mangled.
#
# Provides:
#   New-RelayConnection / Send-RelayLine / Send-RelayRaw / Read-RelayLine
#   Read-RelayBytes / Close-Quiet
#   Start-RelayDaemon / Stop-RelayDaemon / Stop-OurProcess
#   Test-TcpPortFree / Wait-RelayLogEvent
#   Add-RunLogEntry
#
# Contract references: docs/PROTOCOL.md (PROTO-1), docs/API_CONTRACTS.md 搂4/搂5.

$ErrorActionPreference = 'Stop'

# --------------------------------------------------------------------------
# paths
# --------------------------------------------------------------------------

function Get-RepoRoot {
    param([string]$Start = $PSScriptRoot)
    $d = [System.IO.DirectoryInfo]::new($Start)
    while ($d -ne $null) {
        if (Test-Path (Join-Path $d.FullName 'AGENTS.md')) { return $d.FullName }
        $d = $d.Parent
    }
    throw "repo root (AGENTS.md) not found above $Start"
}

function Get-RelayGoExe {
    $c = @()
    $cmd = Get-Command go -ErrorAction SilentlyContinue
    if ($cmd) { $c += $cmd.Source }
    $c += 'C:\tools\go\bin\go.exe'
    $c += 'C:\Program Files\Go\bin\go.exe'
    foreach ($p in $c) { if ($p -and (Test-Path $p)) { return $p } }
    return $null
}

# --------------------------------------------------------------------------
# TCP / line protocol
# --------------------------------------------------------------------------

function New-RelayConnection {
    param(
        [string]$ServerHost = '127.0.0.1',
        [int]$Port = 17443,
        [int]$TimeoutMs = 3000
    )
    $client = New-Object System.Net.Sockets.TcpClient
    $client.NoDelay = $true
    $iar = $client.BeginConnect($ServerHost, $Port, $null, $null)
    if (-not $iar.AsyncWaitHandle.WaitOne($TimeoutMs, $false)) {
        $client.Close()
        throw "connect timeout after ${TimeoutMs}ms to ${ServerHost}:${Port}"
    }
    try { $client.EndConnect($iar) } catch { $client.Close(); throw "connect failed: $($_.Exception.Message)" }
    $client.Client.ReceiveTimeout = $TimeoutMs
    $client.Client.SendTimeout = $TimeoutMs
    return $client
}

function Send-RelayRaw {
    param($Client, [byte[]]$Bytes)
    if ($null -eq $Bytes -or $Bytes.Length -eq 0) { return }
    $s = $Client.GetStream()
    $s.Write($Bytes, 0, $Bytes.Length)
    $s.Flush()
}

function Send-RelayLine {
    param($Client, [string]$Line)
    $bytes = [System.Text.Encoding]::ASCII.GetBytes($Line + "`r`n")
    Send-RelayRaw -Client $Client -Bytes $bytes
}

# Reads one CRLF (or LF) terminated line. Returns $null on clean EOF.
# Throws on timeout: the caller decides whether a timeout is a failure.
function Read-RelayLine {
    param($Client, [int]$TimeoutMs = 3000)
    $s = $Client.GetStream()
    $s.ReadTimeout = $TimeoutMs
    $acc = New-Object System.Collections.Generic.List[byte]
    while ($true) {
        try {
            $b = $s.ReadByte()
        } catch {
            throw ("read timeout/error after {0}ms ({1} byte(s) buffered): {2}" -f $TimeoutMs, $acc.Count, $_.Exception.Message)
        }
        if ($b -lt 0) {
            if ($acc.Count -eq 0) { return $null }
            return [System.Text.Encoding]::ASCII.GetString($acc.ToArray())
        }
        if ($b -eq 10) {
            $arr = $acc.ToArray()
            if ($arr.Length -gt 0 -and $arr[$arr.Length - 1] -eq 13) {
                if ($arr.Length -eq 1) { return '' }
                $arr = $arr[0..($arr.Length - 2)]
            }
            return [System.Text.Encoding]::ASCII.GetString($arr)
        }
        $acc.Add([byte]$b)
    }
}

# Reads exactly $Count bytes (raw phase). Returns byte[]; throws on EOF/timeout.
function Read-RelayBytes {
    param($Client, [int]$Count, [int]$TimeoutMs = 5000)
    $s = $Client.GetStream()
    $s.ReadTimeout = $TimeoutMs
    $buf = New-Object byte[] $Count
    $got = 0
    while ($got -lt $Count) {
        $n = $s.Read($buf, $got, $Count - $got)
        if ($n -le 0) { throw "unexpected EOF after $got/$Count bytes" }
        $got += $n
    }
    return $buf
}

# Reads until EOF (or timeout); used to prove half-close/EOF semantics.
function Read-RelayUntilEof {
    param($Client, [int]$TimeoutMs = 5000)
    $s = $Client.GetStream()
    $s.ReadTimeout = $TimeoutMs
    $acc = New-Object System.Collections.Generic.List[byte]
    $buf = New-Object byte[] 4096
    while ($true) {
        try {
            $n = $s.Read($buf, 0, $buf.Length)
        } catch {
            throw ("no EOF within {0}ms ({1} byte(s) buffered): {2}" -f $TimeoutMs, $acc.Count, $_.Exception.Message)
        }
        if ($n -le 0) { break }
        for ($i = 0; $i -lt $n; $i++) { $acc.Add($buf[$i]) }
    }
    return $acc.ToArray()
}

function Close-Quiet {
    param($Client)
    if ($null -eq $Client) { return }
    try { $Client.Close() } catch { }
}

# Returns @{ Ok=$true; Session=..; Token=..; Ttl=.. } from an "OK 1 s t ttl" line.
function ConvertFrom-OkLine {
    param([string]$Line)
    if (-not $Line) { throw 'empty OK line' }
    $f = $Line -split ' '
    if ($f.Count -ne 5 -or $f[0] -ne 'OK' -or $f[1] -ne '1') { throw "unexpected OK line: '$Line'" }
    return [pscustomobject]@{ Ok = $true; Session = $f[2]; Token = $f[3]; Ttl = [int]$f[4] }
}

function ConvertFrom-WaitLine {
    param([string]$Line)
    if (-not $Line) { throw 'empty WAIT line' }
    $f = $Line -split ' '
    if ($f.Count -ne 4 -or $f[0] -ne 'WAIT' -or $f[1] -ne '1') { throw "unexpected WAIT line: '$Line'" }
    return [pscustomobject]@{ Join = $f[2]; WaitSec = [int]$f[3] }
}

# Reads lines until one matches $Pattern; returns the matching line.
function Wait-RelayLineMatch {
    param($Client, [string]$Pattern, [int]$TimeoutMs = 5000)
    $deadline = (Get-Date).AddMilliseconds($TimeoutMs)
    while ((Get-Date) -lt $deadline) {
        $left = [int](( $deadline - (Get-Date) ).TotalMilliseconds)
        if ($left -lt 50) { $left = 50 }
        $line = Read-RelayLine -Client $Client -TimeoutMs $left
        if ($null -eq $line) { throw "EOF while waiting for /$Pattern/" }
        if ($line -match $Pattern) { return $line }
    }
    throw "timeout waiting for /$Pattern/"
}

# --------------------------------------------------------------------------
# relayd.exe process control (only ever stops processes this script started)
# --------------------------------------------------------------------------

function Test-TcpPortFree {
    param([string]$ListenHost = '127.0.0.1', [int]$Port = 17443)
    $l = $null
    try {
        $l = New-Object System.Net.Sockets.TcpListener([System.Net.IPAddress]::Parse($ListenHost), $Port)
        $l.Start()
        return $true
    } catch {
        return $false
    } finally {
        if ($l) { try { $l.Stop() } catch { } }
    }
}

function Get-PortOwner {
    param([int]$Port = 17443)
    try {
        $c = Get-NetTCPConnection -LocalPort $Port -State Listen -ErrorAction Stop
        $p = Get-Process -Id $c.OwningProcess -ErrorAction SilentlyContinue
        if ($p) { return "$($p.ProcessName) (pid $($p.Id))" }
        return "pid $($c.OwningProcess)"
    } catch {
        return 'unknown (Get-NetTCPConnection unavailable or no listener)'
    }
}

<#
 .SYNOPSIS
   Starts build\relay\relayd.exe on $Listen and waits for its "listening" log event.
 .OUTPUTS
   PSCustomObject { Process, Pid, LogFile, OutFile, ErrFile, Listen, StartedAt }
#>
function Start-RelayDaemon {
    param(
        [Parameter(Mandatory = $true)][string]$Exe,
        [string]$Listen = '127.0.0.1:17443',
        [Parameter(Mandatory = $true)][string]$LogDir,
        [string]$Name = 'relayd',
        [string]$LogLevel = 'debug',
        [int]$ReadyTimeoutMs = 10000
    )
    if (-not (Test-Path $Exe)) { throw "relayd.exe not found: $Exe" }
    New-Item -ItemType Directory -Force -Path $LogDir | Out-Null
    $logFile = Join-Path $LogDir "$Name.log"
    $outFile = Join-Path $LogDir "$Name.stdout.log"
    $errFile = Join-Path $LogDir "$Name.stderr.log"
    foreach ($f in @($logFile, $outFile, $errFile)) {
        if (Test-Path $f) { Remove-Item $f -Force -ErrorAction SilentlyContinue }
    }
    $relayArgs = @('-listen', $Listen, '-log-file', $logFile, '-log-level', $LogLevel)
    $p = Start-Process -FilePath $Exe -ArgumentList $relayArgs -PassThru -WindowStyle Hidden `
        -RedirectStandardOutput $outFile -RedirectStandardError $errFile
    $deadline = (Get-Date).AddMilliseconds($ReadyTimeoutMs)
    $ready = $false
    while ((Get-Date) -lt $deadline) {
        Start-Sleep -Milliseconds 100
        if ($p.HasExited) {
            $tail = ''
            if (Test-Path $errFile) { $tail = (Get-Content $errFile -Raw) }
            throw "relayd exited early (code $($p.ExitCode)): $tail"
        }
        if ((Test-Path $logFile) -and ((Get-Content $logFile -Raw -ErrorAction SilentlyContinue) -match '"event":"listening"')) {
            $ready = $true
            break
        }
    }
    if (-not $ready) { Stop-OurProcess -Process $p; throw "relayd did not log 'listening' within ${ReadyTimeoutMs}ms" }
    return [pscustomobject]@{
        Process   = $p
        Pid       = $p.Id
        LogFile   = $logFile
        OutFile   = $outFile
        ErrFile   = $errFile
        Listen    = $Listen
        StartedAt = (Get-Date)
        Name      = $Name
    }
}

function Stop-RelayDaemon {
    param($Daemon)
    if ($null -eq $Daemon) { return }
    Stop-OurProcess -Process $Daemon.Process
}

function Stop-OurProcess {
    param($Process, [int]$TimeoutMs = 5000)
    if ($null -eq $Process) { return }
    try {
        if (-not $Process.HasExited) {
            Stop-Process -Id $Process.Id -Force -ErrorAction SilentlyContinue
        }
        $null = $Process.WaitForExit($TimeoutMs)
    } catch { }
    # Verify it is really gone; report, do not silently ignore.
    $still = Get-Process -Id $Process.Id -ErrorAction SilentlyContinue
    if ($still) { Write-Warning "process $($Process.Id) still alive after Stop-Process" }
}

function Wait-RelayLogEvent {
    param([string]$LogFile, [string]$Pattern, [int]$TimeoutMs = 10000)
    $deadline = (Get-Date).AddMilliseconds($TimeoutMs)
    while ((Get-Date) -lt $deadline) {
        if (Test-Path $LogFile) {
            $raw = Get-Content $LogFile -Raw -ErrorAction SilentlyContinue
            if ($raw -and ($raw -match $Pattern)) { return $true }
        }
        Start-Sleep -Milliseconds 150
    }
    return $false
}

function Get-LogMatchCount {
    param([string]$Path, [string]$Pattern)
    if (-not (Test-Path $Path)) { return 0 }
    $raw = Get-Content $Path -Raw -ErrorAction SilentlyContinue
    if (-not $raw) { return 0 }
    return ([regex]::Matches($raw, $Pattern)).Count
}

# --------------------------------------------------------------------------
# run log (artifacts/Q-run/run-log.md) -- append only, never rewrite
# --------------------------------------------------------------------------

function Add-RunLogEntry {
    param(
        [Parameter(Mandatory = $true)][string]$Script,
        [Parameter(Mandatory = $true)][string]$Command,
        [Parameter(Mandatory = $true)]$ExitCode,
        [string]$Summary = '',
        [string]$Evidence = '',
        [string]$Status = ''
    )
    $root = Get-RepoRoot
    $dir = Join-Path $root 'artifacts\Q-run'
    New-Item -ItemType Directory -Force -Path $dir | Out-Null
    $file = Join-Path $dir 'run-log.md'
    if (-not (Test-Path $file)) {
        $hdr = @(
            '# Q-run -- QA execution log (append only)',
            '',
            'Every real execution of a QA script is appended here: timestamp, command, exit code, output digest.',
            'Entries are written by the scripts themselves (tests/tools/Proto1.ps1 Add-RunLogEntry) and by the QA agent.',
            ''
        )
        Set-Content -Path $file -Value $hdr -Encoding UTF8
    }
    $sb = New-Object System.Text.StringBuilder
    $null = $sb.AppendLine('## ' + (Get-Date).ToString('yyyy-MM-ddTHH:mm:sszzz'))
    $null = $sb.AppendLine('')
    $null = $sb.AppendLine('- script: `' + $Script + '`')
    $null = $sb.AppendLine('- command: `' + $Command + '`')
    if ($Status) { $null = $sb.AppendLine('- status: **' + $Status + '**') }
    $null = $sb.AppendLine('- exit code: `' + $ExitCode + '`')
    if ($Evidence) { $null = $sb.AppendLine('- evidence: ' + $Evidence) }
    if ($Summary) {
        $null = $sb.AppendLine('- output digest:')
        $null = $sb.AppendLine('')
        $null = $sb.AppendLine('```text')
        $null = $sb.AppendLine($Summary.TrimEnd())
        $null = $sb.AppendLine('```')
    }
    $null = $sb.AppendLine('')
    Add-Content -Path $file -Value $sb.ToString() -Encoding UTF8
    return $file
}

function Get-LogDigest {
    param([string[]]$Paths, [int]$MaxLines = 25)
    $out = @()
    foreach ($p in $Paths) {
        if ($p -and (Test-Path $p)) {
            $out += "--- $p ---"
            $out += (Get-Content $p -Tail $MaxLines -ErrorAction SilentlyContinue)
        }
    }
    return ($out -join [Environment]::NewLine)
}


# Parses a control-channel JOIN line. PROTOCOL 1.0.3 §5: "JOIN 1 <joinID> <clientName>"
# (every message carries the version as the 2nd field). The 1.0.1 shape without
# the version field is still accepted so the harness reports, not crashes, if a
# component lags behind the frozen spec.
function ConvertFrom-JoinLine {
    param([string]$Line)
    if (-not $Line) { throw 'empty JOIN line' }
    $f = $Line -split ' '
    if ($f[0] -ne 'JOIN') { throw "not a JOIN line: '$Line'" }
    if ($f.Count -eq 4 -and $f[1] -eq '1') {
        return [pscustomobject]@{ Join = $f[2]; ClientName = $f[3]; Version = 1; Raw = $Line }
    }
    if ($f.Count -eq 3) {
        return [pscustomobject]@{ Join = $f[1]; ClientName = $f[2]; Version = 0; Raw = $Line }
    }
    throw ("unexpected JOIN shape (fields={0}): '{1}'" -f $f.Count, $Line)
}
