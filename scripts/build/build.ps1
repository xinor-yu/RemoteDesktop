# scripts/build/build.ps1 — single build entry point (C++)
#
# Usage:
#   powershell -NoProfile -ExecutionPolicy Bypass -File scripts\build\build.ps1 -Target all -Arch both -Configuration Release
#   -Target: all | common | tests | client | server | protos | clean
#   -Arch:   x86 | x64 | both
#
# Products:
#   build\<arch>\<Configuration>\<name>.exe
#   build\<arch>\obj\...
#
# Notes:
#   * static CRT (/MT): no VC redist needed on target machines (PE / 差环境)
#   * _WIN32_WINNT=0x0601 (Windows 7 SP1 baseline)
#   * no third-party libraries: ws2_32, user32, gdi32, comctl32, ole32, oleaut32,
#     shell32, shlwapi, advapi32, winhttp, uxtheme, comdlg32, version

[CmdletBinding()]
param(
    [ValidateSet('all', 'common', 'tests', 'exttests', 'client', 'server', 'app', 'protos', 'suite', 'clean')]
    [string]$Target = 'all',
    [ValidateSet('x86', 'x64', 'both')]
    [string]$Arch = 'x64',
    [ValidateSet('Release', 'Debug')]
    [string]$Configuration = 'Release'
)

$ErrorActionPreference = 'Stop'
$script:Root = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
$script:BuildRoot = Join-Path $script:Root 'build'
$script:Failures = New-Object System.Collections.ArrayList

function Write-Step($msg) { Write-Host "==> $msg" -ForegroundColor Cyan }
function Write-Ok($msg)   { Write-Host "    OK  $msg" -ForegroundColor Green }
function Write-Err($msg)  { Write-Host "    ERR $msg" -ForegroundColor Red }

function Find-Msvc {
    $candidates = @()
    $vswhere = 'C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe'
    if (Test-Path $vswhere) {
        $paths = & $vswhere -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2>$null
        foreach ($p in $paths) { $candidates += $p }
    }
    $candidates += 'C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools'
    $candidates += 'C:\Program Files\Microsoft Visual Studio\2022\Community'
    $candidates += 'C:\Program Files\Microsoft Visual Studio\2022\BuildTools'
    foreach ($c in $candidates) {
        if (-not $c) { continue }
        $vcvars = Join-Path $c 'VC\Auxiliary\Build\vcvarsall.bat'
        if (Test-Path $vcvars) { return $vcvars }
    }
    throw 'vcvarsall.bat not found. Install Visual Studio 2022 C++ build tools.'
}

function Get-TargetSpec {
    param([string]$Name)
    $commonSrcs = @(Get-ChildItem (Join-Path $script:Root 'common\src') -Filter *.cpp | ForEach-Object { $_.FullName })
$appSources = @()
$appSources += @(Get-ChildItem (Join-Path $script:Root 'app\src') -Filter *.cpp | ForEach-Object { $_.FullName })
foreach ($f in @('client_session.cpp','config.cpp','invite_reader.cpp','local_proxy.cpp','relay_link.cpp','side_channel.cpp','ui_event.cpp','util.cpp','viewer_host.cpp')) { $appSources += (Join-Path $script:Root ('client\src\' + $f)) }
foreach ($f in @('app.cpp','attendee_policy.cpp','local_endpoint.cpp','relay_control.cpp','sharing.cpp','side_channel_server.cpp','slot_worker.cpp')) { $appSources += (Join-Path $script:Root ('server\src\' + $f)) }
$appSources += $commonSrcs
$appSources += @(Get-ChildItem (Join-Path $script:Root 'extensions\src') -Filter *.cpp -ErrorAction SilentlyContinue | ForEach-Object { $_.FullName })
    $specs = @{
        'common' = @{
            Out        = $null
            Subsystem  = $null
            Sources    = @(Get-ChildItem (Join-Path $script:Root 'common\src') -Filter *.cpp | ForEach-Object { $_.FullName })
            Libs       = @('ws2_32.lib', 'advapi32.lib', 'user32.lib', 'ole32.lib', 'secur32.lib', 'crypt32.lib')
            Resources  = @()
            ExtraDefs  = @()
        }
        'tests'  = @{
            Out        = 'common_tests'
            Subsystem  = 'CONSOLE'
            Sources    = @(Get-ChildItem (Join-Path $script:Root 'common\tests') -Filter *.cpp | ForEach-Object { $_.FullName }) + $commonSrcs
            Libs       = @('ws2_32.lib', 'advapi32.lib', 'secur32.lib', 'crypt32.lib')
            Resources  = @()
            ExtraDefs  = @('/DRDP_SELFTEST=1')
        }
        'app'    = @{
            Out        = 'RemoteDesktop'
            Subsystem  = 'WINDOWS'
            Sources    = $appSources
            Libs       = @('ws2_32.lib', 'user32.lib', 'gdi32.lib', 'comctl32.lib', 'ole32.lib', 'oleaut32.lib', 'shell32.lib', 'shlwapi.lib', 'advapi32.lib', 'uxtheme.lib', 'comdlg32.lib', 'version.lib', 'winhttp.lib', 'iphlpapi.lib', 'secur32.lib', 'crypt32.lib')
            Resources  = @()
            ExtraDefs  = @()
            EmbedRelay = (Join-Path $script:BuildRoot 'relay\relayd.exe')
            PreCompile = @(@{ Src = (Join-Path $script:Root 'server\src\config.cpp'); Obj = 'server_config.obj' })
        }
        'exttests' = @{
            Out        = 'ext_tests'
            Subsystem  = 'CONSOLE'
            Sources    = @(Get-ChildItem (Join-Path $script:Root 'extensions\tests') -Filter *.cpp -ErrorAction SilentlyContinue | ForEach-Object { $_.FullName }) + @(Get-ChildItem (Join-Path $script:Root 'extensions\src') -Filter *.cpp -ErrorAction SilentlyContinue | ForEach-Object { $_.FullName }) + $commonSrcs
            Libs       = @('ws2_32.lib', 'advapi32.lib', 'winhttp.lib', 'shell32.lib', 'secur32.lib', 'crypt32.lib')
            Resources  = @()
            ExtraDefs  = @()
        }
        'client' = @{
            Out        = 'RdpClient'
            Subsystem  = 'WINDOWS'
            Sources    = @(Get-ChildItem (Join-Path $script:Root 'client\src') -Filter *.cpp | ForEach-Object { $_.FullName }) + $commonSrcs
            Libs       = @('ws2_32.lib', 'user32.lib', 'gdi32.lib', 'comctl32.lib', 'ole32.lib', 'oleaut32.lib', 'shell32.lib', 'shlwapi.lib', 'advapi32.lib', 'uxtheme.lib', 'comdlg32.lib', 'version.lib', 'msimg32.lib', 'secur32.lib', 'crypt32.lib')
            Resources  = @(Join-Path $script:Root 'client\resources\client.rc')
            ExtraDefs  = @()
        }
        'server' = @{
            Out        = 'RdpServer'
            Subsystem  = 'WINDOWS'
            Sources    = @(Get-ChildItem (Join-Path $script:Root 'server\src') -Filter *.cpp | ForEach-Object { $_.FullName }) + $commonSrcs + @(Get-ChildItem (Join-Path $script:Root 'extensions\src') -Filter *.cpp -ErrorAction SilentlyContinue | ForEach-Object { $_.FullName })
            Libs       = @('ws2_32.lib', 'user32.lib', 'gdi32.lib', 'comctl32.lib', 'ole32.lib', 'oleaut32.lib', 'shell32.lib', 'shlwapi.lib', 'advapi32.lib', 'uxtheme.lib', 'comdlg32.lib', 'version.lib', 'winhttp.lib', 'iphlpapi.lib', 'secur32.lib', 'crypt32.lib')
            Resources  = @(Join-Path $script:Root 'server\resources\server.rc')
            ExtraDefs  = @()
        }
    }
    if (-not $specs.ContainsKey($Name)) { throw "unknown target '$Name'" }
    return $specs[$Name]
}

function Invoke-Native {
    param([string]$BatchFile, [string]$Label)
    $out = & cmd.exe /c "`"$BatchFile`"" 2>&1
    $code = $LASTEXITCODE
    $text = ($out | Out-String)
    if ($code -ne 0) {
        Write-Err "$Label failed (exit $code)"
        Write-Host $text
        return $false
    }
    # surface warnings so they are not silently ignored
    $warns = $out | Where-Object { $_ -match 'warning (C|LNK)' }
    foreach ($w in $warns) { Write-Host "    warn $w" -ForegroundColor Yellow }
    return $true
}

function Build-One {
    param([string]$VcVars, [string]$ArchName, [string]$TargetName)

    $spec = Get-TargetSpec $TargetName
    $vcArch = if ($ArchName -eq 'x86') { 'x86' } else { 'x64' }
    $outDir = Join-Path $script:BuildRoot "$ArchName\$Configuration"
    $objDir = Join-Path $script:BuildRoot "$ArchName\obj\$TargetName"
    New-Item -ItemType Directory -Force -Path $outDir, $objDir | Out-Null

    $libs = $spec.Libs -join ' '
    $defs = @('/utf-8', '/DUNICODE', '/D_UNICODE', '/DWIN32_LEAN_AND_MEAN', '/D_WIN32_WINNT=0x0601', '/DWINVER=0x0601', '/DNOMINMAX', '/D_CRT_SECURE_NO_WARNINGS') + $spec.ExtraDefs
    if ($Configuration -eq 'Release') {
        $defs += '/DNDEBUG'
        $opt = '/O2'
        $linkOpt = ''
    } else {
        $defs += '/DDEBUG'
        $opt = '/Od /Zi /RTC1'
        $linkOpt = '/DEBUG'
    }
    $archFlag = if ($ArchName -eq 'x86') { '/MACHINE:X86' } else { '/MACHINE:X64' }

    $includes = @(
        (Join-Path $script:Root 'common\include'),
        (Join-Path $script:Root 'client\include'),
        (Join-Path $script:Root 'app\include'),
        (Join-Path $script:Root 'server\include'),
        (Join-Path $script:Root 'server\src'),
        (Join-Path $script:Root 'extensions'),
        (Join-Path $script:Root 'extensions\include')
    ) | ForEach-Object { "/I`"$_`"" }
    $includes = $includes -join ' '

    $srcs = ($spec.Sources | ForEach-Object { "`"$_`"" }) -join ' '
    if (-not $srcs) { throw "target $TargetName has no sources" }

    $exe = Join-Path $outDir ($spec.Out + '.exe')
    $subsystemFlag = if ($spec.Subsystem) { "/SUBSYSTEM:$($spec.Subsystem)" } else { '' }

    # clear stale objects so removed sources do not linger
    Get-ChildItem $objDir -Filter *.obj -ErrorAction SilentlyContinue | Remove-Item -Force
    Get-ChildItem $objDir -Filter *.res -ErrorAction SilentlyContinue | Remove-Item -Force

    $head = @('@echo off', 'chcp 65001 >nul')
    $head += "call `"$VcVars`" $vcArch >nul"
    $head += 'if errorlevel 1 exit /b 2'
    $head += "cd /d `"$script:Root`""

    $compileLines = New-Object System.Collections.Generic.List[string]
    $resObj = $null
    foreach ($rc in $spec.Resources) {
        if (-not (Test-Path $rc)) { continue }
        $resObj = Join-Path $objDir ((Split-Path $rc -Leaf) -replace '\.rc$', '.res')
        $compileLines.Add("rc /nologo /fo `"$resObj`" /I `"$(Split-Path $rc -Parent)`" `"$rc`"")
        $compileLines.Add('if errorlevel 1 exit /b 3')
    }
    $extraRes = $null
    if ($spec.ContainsKey('EmbedRelay') -and (Test-Path $spec.EmbedRelay)) {
        Copy-Item $spec.EmbedRelay (Join-Path $objDir 'relayd_payload.exe') -Force
        $erc = Join-Path $objDir 'relayd_embed.rc'
        Set-Content -Path $erc -Encoding ASCII -Value @('#include <windows.h>', '104 RCDATA "relayd_payload.exe"')
        $extraRes = Join-Path $objDir 'relayd_embed.res'
        $compileLines.Add("cd /d `"$objDir`"")
        $compileLines.Add("rc /nologo /fo `"$extraRes`" `"$erc`"")
        $compileLines.Add('if errorlevel 1 exit /b 3')
        $compileLines.Add("cd /d `"$script:Root`"")
    }
    $compile = "cl /nologo /c $opt /EHsc /std:c++17 /MT /W3 /wd4100 /wd4244 /wd4267 $($defs -join ' ') $includes /Fo`"$objDir\\`" /Fd`"$objDir\\`" $srcs"
    $compileLines.Add($compile)
    $compileLines.Add('if errorlevel 1 exit /b 4')
    if ($spec.ContainsKey('PreCompile')) {
        foreach ($pc in $spec.PreCompile) {
            $preCmd = "cl /nologo /c $opt /EHsc /std:c++17 /MT /W3 /wd4100 /wd4244 /wd4267 $($defs -join ' ') $includes /Fo`"$objDir\\$($pc.Obj)`" /Fd`"$objDir\\`" `"$($pc.Src)`""
            $compileLines.Add($preCmd)
            $compileLines.Add('if errorlevel 1 exit /b 4')
        }
    }
    $compileLines.Add('exit /b 0')

    $bat = Join-Path $objDir 'build.bat'
    [System.IO.File]::WriteAllText($bat, (($head + $compileLines) -join "`r`n"), (New-Object System.Text.UTF8Encoding($false)))

    Write-Step "build $TargetName ($ArchName/$Configuration)"
    $ok = Invoke-Native -BatchFile $bat -Label "$TargetName/$ArchName"
    if (-not $ok) {
        [void]$script:Failures.Add("$TargetName/$ArchName")
        return $false
    }

    if ($spec.Out -eq $null) {
        Write-Ok "$TargetName compiled"
        return $true
    }

    # Second phase: link against the objects that actually exist now.
    $objFiles = (Get-ChildItem $objDir -Filter *.obj | ForEach-Object { "`"$($_.FullName)`"" }) -join ' '
    if (-not $objFiles) {
        Write-Err "$TargetName produced no object files"
        [void]$script:Failures.Add("$TargetName/$ArchName")
        return $false
    }
    $resParts = @()
    if ($resObj -and (Test-Path $resObj)) { $resParts += "`"$resObj`"" }
    if ($extraRes -and (Test-Path $extraRes)) { $resParts += "`"$extraRes`"" }
    $resArg = $resParts -join ' '
    $linkLines = New-Object System.Collections.Generic.List[string]
    $linkLines.Add("cl /nologo /MT $linkOpt /Fe`"$exe`" $objFiles $resArg /link $subsystemFlag $archFlag /LIBPATH:`"$objDir`" $libs")
    $linkLines.Add('if errorlevel 1 exit /b 5')
    $linkLines.Add('exit /b 0')
    $linkBat = Join-Path $objDir 'link.bat'
    [System.IO.File]::WriteAllText($linkBat, (($head + $linkLines) -join "`r`n"), (New-Object System.Text.UTF8Encoding($false)))
    $ok = Invoke-Native -BatchFile $linkBat -Label "$TargetName/$ArchName link"
    if ($ok) {
        Write-Ok "$TargetName -> $exe"
    } else {
        [void]$script:Failures.Add("$TargetName/$ArchName")
    }
    return $ok
}

function Build-Suite {
    param([string]$VcVars, [string]$ArchName)
    $stub = Join-Path $script:Root 'tools\suite\stub.cpp'
    if (-not (Test-Path $stub)) { Write-Step 'suite: stub.cpp not found'; return }
    $outDir = Join-Path $script:BuildRoot "$ArchName\$Configuration"
    $objDir = Join-Path $script:BuildRoot "$ArchName\obj\suite"
    New-Item -ItemType Directory -Force -Path $outDir, $objDir | Out-Null

    $client = Join-Path $outDir 'RdpClient.exe'
    $server = Join-Path $outDir 'RdpServer.exe'
    $relay = Join-Path $script:BuildRoot 'relay\relayd.exe'
    foreach ($p in @($client, $server, $relay)) {
        if (-not (Test-Path $p)) {
            Write-Err "suite: missing payload $p (build client/server/relay first)"
            [void]$script:Failures.Add("suite/$ArchName")
            return
        }
    }

    # Copy payloads next to the stub so the resource script can use plain file names
    # (rc.exe interprets "\x64" inside a quoted path as an escape sequence).
    Copy-Item $client (Join-Path $objDir 'payload_client.exe') -Force
    Copy-Item $server (Join-Path $objDir 'payload_server.exe') -Force
    Copy-Item $relay  (Join-Path $objDir 'payload_relay.exe')  -Force

    $rc = Join-Path $objDir 'suite.rc'
    $rcLines = @(
        '#include <windows.h>',
        '101 RCDATA "payload_client.exe"',
        '102 RCDATA "payload_server.exe"',
        '103 RCDATA "payload_relay.exe"'
    )
    Set-Content -Path $rc -Value ($rcLines -join "`r`n") -Encoding ASCII

    $exe = Join-Path $outDir 'RdpSuite.exe'
    $vcArch = if ($ArchName -eq 'x86') { 'x86' } else { 'x64' }
    $machine = if ($ArchName -eq 'x86') { 'X86' } else { 'X64' }
    $batLines = @(
        '@echo off',
        "call `"$VcVars`" $vcArch >nul",
        'if errorlevel 1 exit /b 2',
        "cd /d `"$objDir`"",
        "cl /nologo /c /O2 /EHsc /std:c++17 /MT /W3 /utf-8 /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN /D_WIN32_WINNT=0x0601 /DNOMINMAX `"$stub`" /Fo`"$objDir\\`"",
        'if errorlevel 1 exit /b 4',
        'rc /nologo /fo suite.res suite.rc',
        'if errorlevel 1 exit /b 3',
        "cl /nologo /MT /Fe`"$exe`" stub.obj suite.res /link /SUBSYSTEM:CONSOLE /MACHINE:$machine ws2_32.lib user32.lib shell32.lib",
        'if errorlevel 1 exit /b 5',
        'exit /b 0'
    )
    $bat = Join-Path $objDir 'build.bat'
    Set-Content -Path $bat -Value ($batLines -join "`r`n") -Encoding ASCII
    Write-Step "build suite bundle ($ArchName/Release)"
    if (Invoke-Native -BatchFile $bat -Label "suite/$ArchName") {
        Write-Ok "RdpSuite.exe -> $exe"
    } else {
        [void]$script:Failures.Add("suite/$ArchName")
    }
}

function Build-Protos {
    param([string]$VcVars, [string]$ArchName)
    $protoDir = Join-Path $script:Root 'prototypes'
    $files = Get-ChildItem $protoDir -Filter 'p0_*.cpp' -ErrorAction SilentlyContinue
    if (-not $files) { Write-Step 'protos: no prototypes found'; return }
    foreach ($f in $files) {
        $name = $f.BaseName
        $outDir = Join-Path $script:BuildRoot "$ArchName\$Configuration"
        $objDir = Join-Path $script:BuildRoot "$ArchName\obj\protos\$name"
        New-Item -ItemType Directory -Force -Path $outDir, $objDir | Out-Null
        $commonSrcs = (Get-ChildItem (Join-Path $script:Root 'common\src') -Filter *.cpp | ForEach-Object { "`"$($_.FullName)`"" }) -join ' '
        $lines = @(
            '@echo off',
            "call `"$VcVars`" $(if ($ArchName -eq 'x86') { 'x86' } else { 'x64' }) >nul",
            'if errorlevel 1 exit /b 2',
            "cd /d `"$script:Root`"",
            "cl /nologo /EHsc /std:c++17 /utf-8 /MT /O2 /W3 /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN /D_WIN32_WINNT=0x0601 /DNOMINMAX /I`"$script:Root\common\include`" `"$($f.FullName)`" $commonSrcs /Fo`"$objDir\\`" /Fe`"$outDir\$name.exe`" /link /SUBSYSTEM:CONSOLE ws2_32.lib ole32.lib oleaut32.lib user32.lib advapi32.lib shell32.lib gdi32.lib wtsapi32.lib secur32.lib crypt32.lib",
            'if errorlevel 1 exit /b 5',
            'exit /b 0'
        )
        $bat = Join-Path $objDir 'build.bat'
        Set-Content -Path $bat -Value ($lines -join "`r`n") -Encoding ASCII
        Write-Step "build prototype $name ($ArchName)"
        if (Invoke-Native -BatchFile $bat -Label $name) { Write-Ok "$name -> $outDir\$name.exe" }
        else { [void]$script:Failures.Add("proto:$name/$ArchName") }
    }
}

# ------------------------------------------------------------------ main
if ($Target -eq 'clean') {
    if (Test-Path $script:BuildRoot) { Remove-Item $script:BuildRoot -Recurse -Force }
    Write-Ok "removed $script:BuildRoot"
    exit 0
}

if (-not (Test-Path (Join-Path $script:Root 'common\src'))) {
    throw "unexpected layout: $script:Root"
}

$vcvars = Find-Msvc
Write-Host "root   = $script:Root"
Write-Host "vcvars = $vcvars"

$archList = if ($Arch -eq 'both') { @('x64', 'x86') } else { @($Arch) }

# common objects are compiled inside every consumer's obj dir, so 'common' alone
# is only a syntax/compile check.
$targets = switch ($Target) {
    'all'    { @('common', 'tests', 'exttests', 'client', 'server', 'app') }
    'common' { @('common') }
    'tests'  { @('tests') }
    'exttests' { @('exttests') }
    'app'      { @('app') }
    'client' { @('client') }
    'server' { @('server') }
    default  { @() }
}

foreach ($archName in $archList) {
    foreach ($t in $targets) { [void](Build-One -VcVars $vcvars -ArchName $archName -TargetName $t) }
    if ($Target -eq 'all' -or $Target -eq 'protos') { Build-Protos -VcVars $vcvars -ArchName $archName }
    if ($Target -eq 'all' -or $Target -eq 'suite') { Build-Suite -VcVars $vcvars -ArchName $archName }
}

Write-Host ''
if ($script:Failures.Count -gt 0) {
    Write-Host ("BUILD FAILED: " + ($script:Failures -join ', ')) -ForegroundColor Red
    exit 1
}
Write-Host 'BUILD OK' -ForegroundColor Green
exit 0













