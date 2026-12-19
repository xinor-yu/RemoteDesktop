# Test report

Executed on 2026-12-19, Windows 11 Home x64, Go 1.27.4, MSVC v143 (VS 2022 BuildTools).

---

## 1. Results summary

| Suite | Command | Result |
|---|---|---|
| Go relay — gofmt | `gofmt -l .` (in `relay/`) | ✅ clean |
| Go relay — vet | `go vet ./...` (in `relay/`) | ✅ 0 issues |
| Go relay — unit/blackbox | `go test -count=1 ./...` (CGO_ENABLED=0) | ✅ 5 packages, 0 failures |
| Go relay — race detector | `go test -race` on `ubuntu-latest` (CI) | ✅ 5 packages, 0 failures (after fix) |
| C++ common library (x64) | `build\x64\Release\common_tests.exe` | ✅ 255 checks, 0 failures |
| C++ extensions (x64) | `build\x64\Release\ext_tests.exe` | ✅ 191 checks, 0 failures |
| C++ common library (x86) | `build\x86\Release\common_tests.exe` | ✅ 255 checks, 0 failures |
| C++ extensions (x86) | `build\x86\Release\ext_tests.exe` | ✅ 191 checks, 0 failures |
| C++ build (x64 + x86, all targets) | `build.ps1 -Target all -Arch both` | ✅ BUILD OK (local and CI) |

---

## 2. Evidence

### Go relay (CGO disabled)

```
ok  rdp/relay/internal/config   0.739s
ok  rdp/relay/internal/obs      0.117s
ok  rdp/relay/internal/proto    0.078s
ok  rdp/relay/internal/relay    9.905s
ok  rdp/relay/tests             3.132s
```

### C++ common library

```
255 checks, 0 failures
ALL TESTS PASSED
```

### C++ extensions

```
191 checks, 0 failures
ALL TESTS PASSED
```

The extensions suite included a live HTTPS download against `example.com`
(`DownloadReal`, `DownloadWildcardHost`) and file-transfer round-trip / tamper cases.

---

## 3. Continuous integration (GitHub Actions)

The first CI run on GitHub ran the suites on clean runners and **found a real defect** that the local
Windows host could not surface:

| Job | Runner | Result |
|---|---|---|
| Relay (Go) — `gofmt -l`, `go vet`, `go test -race` | `ubuntu-latest` | ✅ pass (after the fix below) |
| C++ build & unit tests (x64) | `windows-2022` | ✅ pass |
| C++ build (x86) | `windows-2022` | ✅ pass |

The initial relay job **failed** with a `WARNING: DATA RACE` between:

- a read in `cleanupAsksFor()` (`janitor.go`) of `s.asks` / `s.connTokens`, and
- a write in `tokenStore()` (`ask_wire.go`) performed inside `sync.Once` from another goroutine.

Fix (commit `d7f6cd6`): lazy creation is now guarded by a mutex, and the teardown path reads the
stores through a non-allocating accessor. `go test -race` then passed. This is the reason the
release ships binaries rebuilt after that commit.

---

## 4. Caveats (must be disclosed)

1. **`-race` cannot run on this Windows development host.** The race detector needs cgo and the local
   `cc1.exe` is 32-bit ("64-bit mode not compiled in"). Locally the relay is tested with
   `CGO_ENABLED=0`; the `-race` run happens on Linux in CI (see section 3).
2. **All C++ test binaries were rebuilt from the current source tree** before the final run, so the
   results above correspond to the tagged source (not to an earlier build).
3. **End-to-end / security / weak-network scripts were not re-run in this environment.** They require
   a live RDP sharing session, two machines, or a relay deployment. Their results are recorded in the
   original README verification table and remain reproducible via the documented commands.
4. **No real-device screenshots or demo recording** are included; they cannot be produced without the
   user's physical machines.

---

## 5. How to reproduce

```powershell
# relay
cd relay; go vet ./...; go test -count=1 ./...

# C++
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\build\build-go.ps1 -Target build
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\build\build.ps1 -Target all -Arch x64 -Configuration Release
.\build\x64\Release\common_tests.exe
.\build\x64\Release\ext_tests.exe
```
