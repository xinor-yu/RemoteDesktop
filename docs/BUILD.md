# Build & deployment

This document covers building from source, producing a release package, and deploying the public
relay on Linux.

---

## 1. Environment

| Component | Version |
|---|---|
| Windows | 10 / 11 (targets Windows 7 SP1+) |
| Visual Studio | 2022 BuildTools (MSVC v143) + C++ workload |
| Windows SDK | 10.0.26100 |
| Go | 1.21+ |
| PowerShell | 5.1+ |

Compile constraints: `/MT` static CRT, `/std:c++17`, `_WIN32_WINNT=0x0601`, Unicode.

---

## 2. Build order

> Order matters: build the Go relay first, then C++. The unified client embeds the relay binary as
> a resource; building in the wrong order yields a `RemoteDesktop.exe` without the embedded relay
> (~1 MB instead of ~11 MB).

```powershell
# 1) Go relay + weak-network proxy tool
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\build\build-go.ps1 -Target build

# 1b) three-platform relay for the release package (linux-amd64 / linux-arm64 / windows-amd64, static, stripped)
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\build\build-go.ps1 -Target dist

# 2) all C++ targets (x86 + x64, Release)
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\build\build.ps1 -Target all -Arch both -Configuration Release
```

Build a single module: `-Target common | tests | exttests | client | server | app | protos | suite | clean`.

---

## 3. Products

```text
build\x64\Release\RemoteDesktop.exe   unified client (embedded relay, ~11 MB uncompressed)
build\x64\Release\RdpClient.exe       standalone viewer
build\x64\Release\RdpServer.exe       standalone host
build\x64\Release\RdpSuite.exe        single-file demo bundle (client+server+relay)
build\x64\Release\common_tests.exe    common library unit tests
build\x64\Release\ext_tests.exe       extensions unit tests
build\relay\relayd.exe                Windows relay
build\tools\netproxy.exe              weak-network proxy (test tool)
```

`build\x86\Release\` holds the corresponding 32-bit products.

---

## 4. Release package

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\package\package.ps1 -Version 1.0.0
```

Produces `release\1.0.0\`:

```text
release\1.0.0\
├── windows-x64\     RemoteDesktop.exe, RdpClient.exe, RdpServer.exe, remotedesktop.ini.example
├── windows-x86\     same, 32-bit
├── linux-amd64\     relayd, relay.example.json
├── linux-arm64\     relayd, relay.example.json
├── windows-relay\   relayd.exe, relay.example.json
├── 使用说明.txt
├── VERSION.txt
└── checksums.txt    SHA-256 of every file
```

The packaging script strips logs, certificates, keys, and invitation files — the release package
contains no credentials.

---

## 5. Public relay deployment (Linux)

Example for Ubuntu 22.04 / x86_64, verified on a public Linux server.

### 5.1 Install directory and account

```bash
sudo install -d -m 0755 /opt/rdp-relay /etc/rdp-relay
sudo useradd --system --no-create-home --shell /usr/sbin/nologin rdprelay
sudo install -m 0755 relayd /opt/rdp-relay/relayd
sudo chown rdprelay:rdprelay /opt/rdp-relay/relayd
```

### 5.2 Self-signed certificate (SAN must include the server IP)

```bash
sudo install -d -m 0755 /etc/rdp-relay/tls
sudo openssl req -x509 -newkey rsa:2048 -nodes -days 825 \
  -keyout /etc/rdp-relay/tls/relay-key.pem \
  -out    /etc/rdp-relay/tls/relay-cert.pem \
  -subj "/CN=rdp-relay" \
  -addext "subjectAltName=IP:<public_ip>,DNS:localhost" \
  -addext "extendedKeyUsage=serverAuth"
sudo chown root:rdprelay /etc/rdp-relay/tls/*.pem
sudo chmod 640 /etc/rdp-relay/tls/relay-key.pem
sudo chmod 644 /etc/rdp-relay/tls/relay-cert.pem

# fingerprint the client must configure (lowercase 64 hex chars)
openssl x509 -in /etc/rdp-relay/tls/relay-cert.pem -outform DER | sha256sum | cut -c1-64
```

### 5.3 Pre-shared token

```bash
umask 077
openssl rand -hex 32 > /root/relay-auth-token.txt
```

### 5.4 Configuration

Write `/etc/rdp-relay/relay.json` (see `relay/configs/relay.example.json` for the full schema) with
the certificate paths and `authToken`.

### 5.5 systemd service

```ini
[Unit]
Description=RDP Relay Server
After=network-online.target
Wants=network-online.target

[Service]
Type=simple
User=rdprelay
Group=rdprelay
ExecStart=/opt/rdp-relay/relayd -config /etc/rdp-relay/relay.json
Restart=on-failure
RestartSec=2
TimeoutStopSec=15
LimitNOFILE=65536
NoNewPrivileges=true
PrivateTmp=true
ProtectSystem=full
ProtectHome=true

[Install]
WantedBy=multi-user.target
```

```bash
sudo systemctl daemon-reload && sudo systemctl enable --now relayd
journalctl -u relayd -n 3 --no-pager
```

Startup logs should contain `"event":"startup"`, `"tls":true`, `"tls_fp_sha256":"<...>"`, and
`"auth_required":true`.

### 5.6 Firewall and verification

Open inbound TCP 7443 (no UDP). Any front proxy must be a TCP L4 forwarder (an L7 proxy breaks the
line protocol).

```bash
# without a token, must be rejected (expect ERR 1 1007 UNAUTHORIZED)
printf 'REG 1 aaaaaaaa probe\r\n' | timeout 5 \
  openssl s_client -quiet -connect 127.0.0.1:7443 -servername localhost 2>/dev/null

# with the correct token, expect AUTHOK 1
printf "AUTH 1 $(cat /root/relay-auth-token.txt)\r\nREG 1\r\n" | timeout 5 \
  openssl s_client -quiet -connect 127.0.0.1:7443 -servername localhost 2>/dev/null
```

### 5.7 Rollback

Back up before replacing the binary (`cp -a relayd relayd.bak.$(date +%Y%m%d%H%M)`). When rolling
back to a build that does not recognize `tlsCert`, the config must be rolled back too — otherwise
`DisallowUnknownFields` makes startup fail.
