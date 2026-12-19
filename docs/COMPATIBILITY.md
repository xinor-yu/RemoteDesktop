# Compatibility & verification status

This document records what has actually been verified, and on what environment. Statements of
"build passed" mean only that compilation and linking succeeded — not that the target runs.

---

## 1. Platform matrix

| Item | Environment | Result |
|---|---|---|
| Build (x64 / x86) | Windows 11 Home x64 + MSVC v143 | ✅ Pass (2026-12-07) |
| Common library unit tests | Windows 11 x64 | ✅ Pass (255 checks, 0 failures) |
| Extensions unit tests | Windows 11 x64 | ✅ Pass (191 checks, 0 failures) |
| Relay unit tests / 12 conformance cases | Windows 11 x64 (Go 1.27) | ✅ Pass (5 packages) |
| RDP sharing / Viewer COM capability | Win11 x64 | ✅ Verified locally |
| Host ↔ viewer full loop (picture + input) | Win11 host ↔ Win10 VM (cross-machine, via relay) | ✅ Pass |
| Public cross-network remote control | Two Win11 machines via public relay (TLS + token + pin) | ✅ Verified 2026-12-07 |
| 1 host : 2 viewers | Two viewer instances, one host | ✅ Pass (same machine) |
| Windows 7 SP1 runtime | No physical machine | ⛔ NOT VERIFIED |
| PE (preinstallation environment) | No physical machine | ⛔ NOT VERIFIED |
| x86 runtime | No 32-bit machine | ⛔ NOT VERIFIED (build passes) |
| Real WAN weak network | Local proxy injection only | ⛔ NOT VERIFIED |
| High concurrency / load | Not performed | ⛔ NOT VERIFIED |

---

## 2. Compatibility settings

- `_WIN32_WINNT=0x0601` / `WINVER=0x0601` — Windows 7 SP1 baseline.
- `/MT` static CRT — no VC++ redistributable required on the target.
- Unicode throughout (`UNICODE` / `_UNICODE`).
- The RDP COM event DISPIDs differ between Win7 and Win10/11; this is a real, unverified risk for
  Windows 7 (see [KNOWN_ISSUES.md](KNOWN_ISSUES.md)).

---

## 3. Honesty note

The rows marked ⛔ are not verified and must not be described as working. If you need to claim
Windows 7 or 32-bit support, test it on real hardware first.
