# Feature matrix

Legend: ✅ implemented & verified · 🟡 implemented, not end-to-end / not verified · ⛔ not implemented

---

## Core remote desktop

| Feature | Status | Notes |
|---|---|---|
| Three-tier architecture (viewer + host + relay) | ✅ | Verified |
| Remote viewing (picture) | ✅ | Via `IRDPSRAPIViewer` |
| Remote input (keyboard/mouse) | ✅ | Via RDP control level INTERACTIVE |
| Cross-network rendezvous by device ID | ✅ | Public relay verified |
| 1 host : N viewers | ✅ | Independent tunnel per viewer |
| View/control separation + consent | ✅ | Connect + control both gated |
| Exclusive, revocable control | ✅ | Global mutual exclusion |
| Embedded relay (zero config) | ✅ | SHA-256 verified, random port |
| LAN discovery (UDP 47830) | ✅ | Advisory only |

---

## Side channel & extensions

| Feature | Status | Notes |
|---|---|---|
| Whitelisted command execution | 🟡 | Host complete + tested; viewer channel disabled |
| HTTPS download (allowlist, size, SHA-256) | 🟡 | Host complete + tested; viewer channel disabled |
| File transfer (chunked, path-guarded) | 🟡 | Host complete + tested; viewer channel disabled |
| Virtual channel (`RDPCMD`) | 🟡 | Host creates it; viewer cannot join (platform) |

---

## Relay

| Feature | Status | Notes |
|---|---|---|
| PROTO-1 handshake | ✅ | v1.0.4 |
| TLS 1.2/1.3 | ✅ | |
| Pre-shared token auth (constant-time) | ✅ | |
| Certificate fingerprint pinning | ✅ | |
| Exactly-once join settlement | ✅ | |
| Takeover (`SUPERSEDED`) | ✅ | |
| Limits (pending/clients/slots) | ✅ | |

---

## Engineering & quality

| Feature | Status | Notes |
|---|---|---|
| `/MT` static CRT, no installer | ✅ | |
| Pure Win32, no UI framework | ✅ | |
| Structured redacted logging | ✅ | |
| Automated unit tests (C++ + Go) | ✅ | 255 + 191 checks + 5 Go packages |
| Integration / acceptance / security scripts | ✅ | |
| Weak-network injection tool | ✅ | Local loopback only |
| GitHub Actions CI | ✅ | Added in this release |
| LICENSE | ✅ | MIT |
| English + Chinese README | ✅ | |

---

## Explicitly out of scope (⛔)

Interactive shell/terminal · VS remote debugging · AI-assisted remote fixes · file mapping
(WebDAV/SMB) · backup upload · screen recording · multi-display streams · P2P hole punching ·
process hiding / injection / UAC bypass / silent persistence.
