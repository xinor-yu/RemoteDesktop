# scripts/package/package.ps1 — assemble the release folder + SHA-256 manifest.
#
# Usage:
#   powershell -NoProfile -ExecutionPolicy Bypass -File scripts\package\package.ps1
#   powershell -NoProfile -ExecutionPolicy Bypass -File scripts\package\package.ps1 -Version 1.0.0
#
# Prerequisites (see README.md §9):
#   scripts\build\build-go.ps1 -Target build      # Windows relay (embedded into RemoteDesktop.exe)
#   scripts\build\build-go.ps1 -Target dist       # Linux/Windows relay binaries for the package
#   scripts\build\build.ps1    -Target all -Arch both -Configuration Release
#
# Layout:
#   release\<version>\windows-x64\      RemoteDesktop.exe, RdpClient.exe, RdpServer.exe, remotedesktop.ini.example
#   release\<version>\windows-x86\      same, 32-bit
#   release\<version>\linux-amd64\      relayd, relay.example.json
#   release\<version>\linux-arm64\      relayd, relay.example.json
#   release\<version>\windows-relay\    relayd.exe, relay.example.json
#   release\<version>\使用说明.txt
#   release\<version>\VERSION.txt
#   release\<version>\checksums.txt
#
# Never copies logs, keys, certificates or invitation files.

[CmdletBinding()]
param(
    [string]$Version = '1.0.0',
    [switch]$Force
)

$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
Set-Location $root
$build = Join-Path $root 'build'
$releaseRoot = Join-Path $root 'release'
$out = Join-Path $releaseRoot $Version

function Say($m) { Write-Host "==> $m" -ForegroundColor Cyan }
function Ok($m) { Write-Host "    OK  $m" -ForegroundColor Green }
function Warn($m) { Write-Host "    !!  $m" -ForegroundColor Yellow }

$missing = New-Object System.Collections.ArrayList

function Copy-Artifact([string]$src, [string]$dstRel) {
    if (-not (Test-Path $src)) {
        [void]$missing.Add($src)
        Warn "MISSING: $src"
        return
    }
    $dst = Join-Path $out $dstRel
    New-Item -ItemType Directory -Force -Path (Split-Path $dst -Parent) | Out-Null
    Copy-Item $src $dst -Force
    Ok ("{0}  ({1:N1} KB)" -f $dstRel, ((Get-Item $src).Length / 1KB))
}

if (Test-Path $out) {
    if (-not $Force) {
        Write-Host "release\$Version already exists. Re-run with -Force to rebuild it." -ForegroundColor Red
        exit 1
    }
    Remove-Item $out -Recurse -Force
}

Say "collecting Windows clients ($Version)"
foreach ($arch in @('x64', 'x86')) {
    Copy-Artifact (Join-Path $build "$arch\Release\RemoteDesktop.exe") "windows-$arch\RemoteDesktop.exe"
    Copy-Artifact (Join-Path $build "$arch\Release\RdpClient.exe") "windows-$arch\RdpClient.exe"
    Copy-Artifact (Join-Path $build "$arch\Release\RdpServer.exe") "windows-$arch\RdpServer.exe"
}

Say "collecting relay binaries"
Copy-Artifact (Join-Path $build 'relay\dist\relayd-linux-amd64') 'linux-amd64\relayd'
Copy-Artifact (Join-Path $build 'relay\dist\relayd-linux-arm64') 'linux-arm64\relayd'
Copy-Artifact (Join-Path $build 'relay\dist\relayd-windows-amd64.exe') 'windows-relay\relayd.exe'

Say "collecting config examples"
$relayExample = Join-Path $root 'relay\configs\relay.example.json'
foreach ($dir in @('linux-amd64', 'linux-arm64', 'windows-relay')) {
    if (Test-Path $relayExample) {
        Copy-Artifact $relayExample "$dir\relay.example.json"
    }
}

# Portable client config, generated here so the package never contains real credentials.
$ini = Join-Path $out 'windows-x64\remotedesktop.ini.example'
@'
; Copy to remotedesktop.ini next to RemoteDesktop.exe (portable mode), then edit.
; Leaving [relay] host empty starts the embedded LAN relay (plaintext, trusted LAN only).

[device]
; 8..64 chars: letters, digits, '_' or '-'. Leave empty to auto-generate on first run.
id=
name=MY-PC

[relay]
host=
port=7443
tls=1
token=
tls_pin=

[session]
require_approval=1
smart_sizing=1

[log]
level=info
file=logs\remotedesktop.log
'@ | Set-Content -Path $ini -Encoding UTF8
Copy-Item $ini (Join-Path $out 'windows-x86\remotedesktop.ini.example') -Force
Ok 'windows-*\remotedesktop.ini.example'

Say "writing usage notes"
$usage = @(
    "远程桌面系统 RemoteDesktop $Version",
    "====================================",
    "",
    "一、文件说明",
    "  windows-x64\  64 位客户端（Win10/11 必选；Win7 x64 未实机验证）",
    "  windows-x86\  32 位客户端",
    "  linux-amd64\  公网中继 relayd（x86_64 服务器）",
    "  linux-arm64\  公网中继 relayd（ARM64 服务器）",
    "  windows-relay\ Windows 版中继（可选）",
    "",
    "二、快速开始（两台 Windows 电脑）",
    "  1. 各自运行 RemoteDesktop.exe；",
    "  2. 窗口顶部显示本机设备 ID，把它告诉对方；",
    "  3. 在「目标设备 ID」填入对方 ID，点「连接」；",
    "  4. 被控端弹窗点「允许」；",
    "  5. 需要操作时点「请求控制」，被控端批准后键鼠生效。",
    "",
    "  未配置中继时，程序会在本机启动内嵌中继并通过局域网发现互联，",
    "  仅限同一网段且可信的网络使用（明文、无令牌）。",
    "",
    "三、公网使用",
    "  1. 在公网服务器放行 TCP 7443，按 README 第 8 章部署 linux-amd64\relayd；",
    "  2. 在客户端同目录新建 remotedesktop.ini：",
    "       [relay]",
    "       host=<服务器地址>",
    "       port=7443",
    "       tls=1",
    "       token=<与服务器 authToken 相同的令牌>",
    "       tls_pin=<服务器证书 SHA-256 指纹，64 位小写十六进制>",
    "  3. 令牌与指纹缺失时连接会被拒绝或提示证书不匹配。",
    "",
    "四、日志与排错",
    "  日志：%LOCALAPPDATA%\RdpUnified\logs\remotedesktop.log",
    "  连接失败时状态栏会显示中继诊断结论（TLS / 令牌 / 注册哪一段失败）。",
    "",
    "五、注意",
    "  本发布包不含任何令牌、证书或私钥；请勿把 remotedesktop.ini 里的令牌提交到公开仓库。"
)
Set-Content -Path (Join-Path $out '使用说明.txt') -Value $usage -Encoding UTF8
Ok '使用说明.txt'

Say "version stamp"
$stamp = @(
    "RemoteDesktop $Version",
    "built:  $((Get-Date).ToUniversalTime().ToString('yyyy-MM-ddTHH:mm:ssZ'))",
    "commit: $(try { (git rev-parse --short HEAD) } catch { 'n/a' })",
    "proto:  PROTO-1 v1.0.4"
)
Set-Content -Path (Join-Path $out 'VERSION.txt') -Value $stamp -Encoding UTF8
Ok 'VERSION.txt'

# Safety net: never ship logs / certificates / invitation dumps.
$bad = Get-ChildItem $out -Recurse -File | Where-Object {
    $_.Extension -in @('.log', '.etl', '.dmp', '.pem', '.key', '.p12', '.pfx') -or $_.Name -match 'invitation.*\.txt$'
}
if ($bad) {
    foreach ($b in $bad) { Remove-Item $b.FullName -Force }
    Warn "removed $($bad.Count) suspicious file(s) from the package"
}

Say "checksums"
$files = Get-ChildItem $out -Recurse -File | Where-Object { $_.Name -ne 'checksums.txt' } | Sort-Object FullName
$lines = foreach ($f in $files) {
    $h = (Get-FileHash -Path $f.FullName -Algorithm SHA256).Hash.ToLower()
    $rel = $f.FullName.Substring($out.Length + 1).Replace('\', '/')
    "$h  $rel"
}
$lines | Set-Content -Path (Join-Path $out 'checksums.txt') -Encoding ASCII
Ok ("checksums.txt ({0} files)" -f $lines.Count)

$totalMb = [math]::Round(((Get-ChildItem $out -Recurse -File | Measure-Object Length -Sum).Sum / 1MB), 1)
Write-Host ''
Write-Host ("release\{0}  ({1} MB)" -f $Version, $totalMb) -ForegroundColor Green

if ($missing.Count -gt 0) {
    Warn "package is INCOMPLETE; missing $($missing.Count) artifact(s)"
    foreach ($m in $missing) { Write-Host "      - $m" }
    exit 2
}
Write-Host 'PACKAGE OK' -ForegroundColor Green
exit 0
