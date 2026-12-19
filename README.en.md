# RemoteDesktop — cross-network remote desktop / remote assistance

[![CI](https://github.com/xinor-yu/RemoteDesktop/actions/workflows/ci.yml/badge.svg)](https://github.com/xinor-yu/RemoteDesktop/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)
![Platform: Windows](https://img.shields.io/badge/client-Windows%2010%2F11-blue)
![Go](https://img.shields.io/badge/relay-Go%201.21%2B-00ADD8)

> 中文版（默认）：[README.md](README.md)

A **cross-network remote desktop and remote-assistance system** for Windows. Two machines,
each running a single `RemoteDesktop.exe`, rendezvous through a self-hosted relay by **device ID** —
no public IP, no port forwarding, no installers. One side views and (after explicit consent)
controls the other's desktop, reusing Windows' built-in RDP capabilities for the media layer.

The project deliberately does **not** reimplement screen capture, encoding, or the RDP wire
protocol. It focuses the engineering effort where the real problems live: the rendezvous
protocol, NAT-free tunneling, structured rewriting of the RDP invitation, the OLE control
host, and the session/control-right state machine.

- **Languages / stack:** C++17 (Win32, no UI framework) + Go (standard library only)
- **Scale:** ~22,600 lines of C++ across 96 files; ~6,000 lines of Go across 31 files
- **Dependencies:** none beyond Windows system DLLs and the Go standard library
- **License:** MIT

---

## Table of contents

1. [What it does](#1-what-it-does)
2. [Features](#2-features)
3. [Architecture](#3-architecture)
4. [Rendezvous protocol (PROTO-1)](#4-rendezvous-protocol-proto-1)
5. [Building](#5-building)
6. [Running](#6-running)
7. [Testing](#7-testing)
8. [Security design](#8-security-design)
9. [Known limitations](#9-known-limitations)
10. [Repository layout](#10-repository-layout)
11. [Documentation](#11-documentation)
12. [License](#12-license)

---

## 1. What it does

| Goal | How it is achieved |
|---|---|
| See and control a remote desktop | Reuses the Windows COM components `IRDPSRAPISharingSession` (host) and `IRDPSRAPIViewer` (viewer) |
| Rendezvous when neither side has a public IP | A self-hosted Go relay pairs both sides by device ID and transparently forwards TCP bytes |
| Native UI, no install, works in constrained environments | Pure Win32 + common controls + `.rc`, `/MT` static CRT, no registry writes, no service install |
| Minimal dependencies | C++ links Windows system DLLs only; the relay uses the Go standard library only |

---

## 2. Features

### Implemented and verified

- **Single binary, dual role.** One `RemoteDesktop.exe` is both the host and the viewer.
- **Device-ID rendezvous.** First run auto-generates a `<hostname>-<random>` ID written to config;
  the peer connects by ID, never by IP.
- **Host-side consent.** On an incoming connection the host shows an "allow" dialog; a 30-second
  timeout is treated as denial (with an explicit error code).
- **View / control separation.** A connection starts as view-only; the viewer must request control,
  and the host must approve it, before keyboard/mouse input is forwarded.
- **Exclusive, revocable control.** Only one interactive attendee per host at a time; granting a
  new controller first revokes the previous one. The host can revoke at any time.
- **1 host : N viewers.** Each viewer gets an independent RDP tunnel and attendee; one disconnecting
  does not affect the others.
- **Public relay (TLS + token).** The relay supports TLS 1.2/1.3, pre-shared-token auth, and
  client certificate-fingerprint pinning; it can be deployed on a public server.
- **Embedded relay (zero config).** The client ships an embedded `relayd` resource, verified by
  SHA-256 on extraction, started on a random local port — LAN peers connect with no server at all.
- **LAN device discovery.** UDP port 47830 broadcast for same-subnet peers (advisory only).
- **Status bar + structured logs.** A single-line status bar; logs are `k=v` key-value lines with
  sensitive fields redacted.
- **One-click diagnostics.** When the relay is unreachable, the client probes the TLS / token /
  registration stages separately and reports which one failed.
- **Shutdown watchdog.** If an active RDP session blocks exit, it is force-killed within 5 seconds.
- **Side-channel capabilities** (whitelisted command execution, HTTPS download, file transfer) are
  fully implemented on the host side in `extensions/` — see [Known limitations](#9-known-limitations)
  for the viewer-side platform constraint.

### Explicitly out of scope

- No reimplementation of the RDP protocol, screen capture/encoding, or P2P hole punching.
- No Linux/macOS client (the relay is cross-platform; the client depends on Windows RDP COM).
- No process hiding, injection, UAC bypass, or silent persistence.

---

## 3. Architecture

```text
        Viewer (RemoteDesktop.exe)                       Host (RemoteDesktop.exe)
 ┌──────────────────────────────────┐        ┌──────────────────────────────────┐
 │ UnifiedWindow (Win32 UI, STA)    │        │ UnifiedWindow (Win32 UI, STA)    │
 │   ├─ device ID / connect panel   │        │   ├─ local device ID / consent    │
 │   ├─ ViewerHost ── OLE embedded  │        │   ├─ ServerApp ── RDPSession      │
 │   │     IRDPSRAPIViewer control  │        │   │     SharingSession (COM)     │
 │   └─ status bar / log            │        │   └─ status bar / log             │
 │ ClientSession ── CONN/WAIT/MATCH ─┼──┐  ┌──┼── RelayControl ── REG (control)   │
 │ LocalProxy (loopback → tunnel)    │  │  │  │ SlotWorker × N ── SLOT (data)     │
 └──────────────────────────────────┘  │  │  └──────────────────────────────────┘
                                        ▼  ▼
                              ┌───────────────────────────┐
                              │  relayd (Go, TCP 7443)    │
                              │  session table keyHash    │
                              │  join table joinID        │
                              │  byte pipe after match    │
                              └───────────────────────────┘
```

See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) for the module breakdown and
[docs/PROTOCOL.md](docs/PROTOCOL.md) for the full wire protocol.

### One connection, end to end

1. The host opens its local RDP sharing session, generates an invitation, and `REG`isters with the relay.
2. The viewer sends `CONN`; the relay replies `WAIT` and forwards `JOIN` to the host.
3. The host asks the user for consent; on "allow", it opens a new TCP connection and sends `SLOT`.
4. The relay pairs the two connections (`MATCH`); from here both sides are just a byte stream.
5. The host writes an `INVITE <len>` preamble (the raw invitation), then connects its local RDP
   listener and pumps bytes both ways.
6. The viewer reads the preamble, rewrites the invitation endpoint to its own loopback address,
   and hands it to the embedded Viewer control.
7. Viewer ↔ local proxy ↔ relay tunnel ↔ host RDP listener: picture and input all flow through
   this single path.

The relay only ever sees a keyed index (`sha256(deviceID)` truncated to 8 bytes) and the
invitation byte length — it understands neither RDP nor the invitation XML.

---

## 4. Rendezvous protocol (PROTO-1)

Version **v1.0.4**. The line format is frozen since v1.0.0; v1.0.4 only adjusted default timeouts.

- TCP, default port `7443`.
- The handshake is ASCII text lines ending in CRLF, max **512 bytes** per line.
- Fields are single-space separated, keywords uppercase, values decimal; only `0x20`–`0x7E` allowed.
- After pairing, the relay interprets nothing except the `INVITE` preamble.

```
Server → Relay : REG  1 <key> <serverName>
Relay  → Server: OK   1 <sessionID> <slotToken> <ttlSec>

Client → Relay : CONN 1 <key> <clientName>
Relay  → Client: WAIT 1 <joinID> <waitTimeoutSec>
Relay  → Server: JOIN 1 <joinID> <clientName>
Server → Relay : SLOT 1 <slotToken> <joinID>   (new TCP connection)
Relay  → Server: OK   1                          (this connection becomes raw bytes)
Relay  → Client: MATCH 1 <joinID>                (this connection becomes raw bytes)
```

Error codes are defined in [docs/PROTOCOL.md](docs/PROTOCOL.md).

---

## 5. Building

### Requirements

| Component | Version |
|---|---|
| Windows | 10 / 11 (targets Windows 7 SP1+) |
| Visual Studio | 2022 BuildTools (MSVC v143) + C++ workload |
| Windows SDK | 10.0.26100 |
| Go | 1.21+ |
| PowerShell | 5.1+ |

Compile constraints: `/MT` static CRT, `/std:c++17`, `_WIN32_WINNT=0x0601`, Unicode.

### Commands

> Order matters: build the Go relay first, then C++. The unified client embeds the relay binary
> as a resource; building in the wrong order yields a `RemoteDesktop.exe` without the embedded relay.

```powershell
# 1) Go relay + weak-network proxy tool
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\build\build-go.ps1 -Target build

# 1b) three-platform relay for the release package (linux-amd64 / linux-arm64 / windows-amd64)
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\build\build-go.ps1 -Target dist

# 2) all C++ targets (x86 + x64, Release)
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\build\build.ps1 -Target all -Arch both -Configuration Release
```

See [docs/BUILD.md](docs/BUILD.md) for outputs, packaging, and the public-relay deployment guide.

---

## 6. Running

1. Launch `RemoteDesktop.exe` (optionally with `--relay <host>:7443`).
2. The window shows your local device ID; enter the peer's ID and click **Connect**.
3. The peer approves the consent dialog.
4. You see the remote desktop (view-only). Click **Request control** to gain input.
5. The peer can revoke control at any time.

Zero-config LAN mode: with no relay host configured, the client starts the embedded relay on a
random local port and discovers same-subnet peers over UDP 47830.

See [docs/USER_GUIDE.md](docs/USER_GUIDE.md) for configuration, the status bar, and command-line options.

---

## 7. Testing

```powershell
.\build\x64\Release\common_tests.exe          # common library unit tests
.\build\x64\Release\ext_tests.exe             # extensions unit tests
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\build\build-go.ps1 -Target test
powershell -NoProfile -ExecutionPolicy Bypass -File tests\acceptance\relay_conformance.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File tests\integration\run_e2e.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File tests\security\run_security_tests.ps1
```

See [docs/TESTING.md](docs/TESTING.md) for what each suite covers and how to reproduce the results.

---

## 8. Security design

- The relay is treated as **untrusted**: it holds only a truncated hash index and never parses RDP
  or invitations.
- Viewer input is fully untrusted: commands, paths, URLs, and PIDs are validated on the host.
- The host user is the final authority: connect, control, and revocation are all gated on consent.
- Public deployments use TLS 1.2/1.3 + pre-shared token (constant-time compare) + certificate
  fingerprint pinning — no public CA dependency.

See [docs/SECURITY.md](docs/SECURITY.md) for the full threat model and the honest list of
remaining risks.

---

## 9. Known limitations

1. The client depends on Windows RDP COM and runs only on Windows; the relay is cross-platform.
2. A single OS session supports only one sharing session, so same-machine self-tests require
   `--no-sharing` on the viewer instance.
3. The attendee count is bounded by the RDP sharing implementation (default 5).
4. **Side channel (command / download / file transfer) is host-side complete but viewer-side
   disabled by default.** On the measured platform, `CreateVirtualChannel("RDPCMD")` before
   `Connect()` resets the RDP session (~1.5 s in, error 10054) and after `Connect()` returns
   `0x8000FFFF (E_UNEXPECTED)`. See [docs/KNOWN_ISSUES.md](docs/KNOWN_ISSUES.md) for details and
   the opt-in escape hatch.
5. The relay is a single-process in-memory design; a restart drops sessions (clients auto-reconnect).
6. No P2P hole punching — all cross-network traffic traverses the relay (which needs sufficient bandwidth).
7. Rapid control hand-off has a very short race window, absorbed by the host's single-threaded STA.

---

## 10. Repository layout

```text
common/        shared C++ library (protocol / net / TLS / log / XML / invitation / paths / hash / sidechannel)
app/           unified client RemoteDesktop.exe (single window, host + viewer)
client/        standalone viewer RdpClient.exe (Win32 + OLE Viewer host)
server/        standalone host RdpServer.exe (Win32 + RDP sharing session)
relay/         Go relay relayd (PROTO-1, pairing, byte pipe, TLS, token)
extensions/    whitelisted command exec / HTTPS download / file transfer
tests/         integration / acceptance / security / weak-network scripts and proxy
prototypes/    early RDP COM capability prototypes (kept for reference)
scripts/       build (C++/Go), package, test (smoke and matrix)
tools/suite/   single-file bundler (RdpSuite.exe demo)
docs/          architecture, protocol, session model, security, build, testing
```

---

## 11. Documentation

- [Architecture](docs/ARCHITECTURE.md) — module responsibilities and data flow
- [Protocol (PROTO-1)](docs/PROTOCOL.md) — wire format, identifiers, error codes, timeouts
- [Session & control model](docs/SESSION_MODEL.md) — 1:1 / 1:N, control rights, cleanup
- [Security design](docs/SECURITY.md) — trust boundaries, threat model, mitigations
- [Build & deployment](docs/BUILD.md) — build, packaging, public-relay deployment
- [Testing](docs/TESTING.md) — suites, how to reproduce
- [Compatibility](docs/COMPATIBILITY.md) — platform matrix and verification status
- [Known issues](docs/KNOWN_ISSUES.md) — limitations and workarounds
- [User guide](docs/USER_GUIDE.md) — configuration and usage

The default README is in Chinese: [README.md](README.md).

---

## 12. License

[MIT](LICENSE)
