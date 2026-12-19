# Testing

This document describes each test suite, what it covers, and how to reproduce the results.

---

## 1. Suites

| Suite | Command | What it covers |
|---|---|---|
| Common C++ unit tests | `.\build\x64\Release\common_tests.exe` | protocol codec, Winsock, Schannel TLS, XML, invitation parse/rewrite, paths, SHA-256, UTF, side-channel framing |
| Extensions C++ unit tests | `.\build\x64\Release\ext_tests.exe` | whitelisted command exec, HTTPS download (real + simulated), file transfer |
| Go relay tests | `go test -race -count=1 ./...` (in `relay/`) | config, obs, proto, relay pairing/session/token/TLS/ASK |
| Relay conformance | `tests\acceptance\relay_conformance.ps1` | PROTO-1 wire-level conformance (12 cases) |
| End-to-end | `tests\integration\run_e2e.ps1` | full host ↔ viewer loop through a relay |
| Security | `tests\security\run_security_tests.ps1` | TLS / token / pin / rejection paths |
| Smoke | `scripts\test\relay-smoke.ps1` | quick relay bring-up smoke test |
| Weak-network | `scripts\test\ki11-matrix.ps1` + `tests\weak-network\` | latency / jitter / loss / rate injection |

---

## 2. Full command set

```powershell
.\build\x64\Release\common_tests.exe
.\build\x64\Release\ext_tests.exe
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\build\build-go.ps1 -Target test
powershell -NoProfile -ExecutionPolicy Bypass -File tests\acceptance\relay_conformance.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File tests\integration\run_e2e.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File tests\security\run_security_tests.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\test\relay-smoke.ps1
```

---

## 3. Reproducing results

### Go relay

```powershell
cd relay
go vet ./...
go test -count=1 ./...          # CGO-free
go test -race -count=1 ./...    # needs a 64-bit C toolchain (Linux CI / Go 1.21+)
```

### C++ unit tests

Build first (see [BUILD.md](BUILD.md)), then run `common_tests.exe` and `ext_tests.exe`. Both exit
non-zero on any failure and print a per-check summary.

`ext_tests.exe` includes a live HTTPS download test against `example.com`; the 30-second command
timeout case is skipped unless `RDP_EXT_TEST_TIMEOUT=1` is set.

---

## 4. Continuous integration

[`.github/workflows/ci.yml`](../.github/workflows/ci.yml) runs the Go relay tests on Linux
(`go vet` + `go test -race`) and the C++ build + unit tests on Windows (x64 and x86).

---

## 5. Weak-network caveat

The weak-network tool injects latency / loss / rate on a **local loopback** connection. It does
not equal a real wide-area network. This is stated explicitly in the tool and must not be
misrepresented as real-WAN testing.
