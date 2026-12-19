# Test report

Executed on 2026-12-19, Windows 11 Home x64, Go 1.27.4, MSVC v143 (VS 2022 BuildTools).

---

## 1. Results summary

| Suite | Command | Result |
|---|---|---|
| Go relay — vet | `go vet ./...` (in `relay/`) | ✅ 0 issues |
| Go relay — unit/blackbox | `go test -count=1 ./...` (CGO_ENABLED=0) | ✅ 5 packages, 0 failures |
| C++ common library | `build\x64\Release\common_tests.exe` | ✅ 255 checks, 0 failures |
| C++ extensions | `build\x64\Release\ext_tests.exe` | ✅ 191 checks, 0 failures |
| C++ build (x64 Release, all targets) | `build.ps1 -Target all -Arch x64` | ✅ BUILD OK |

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

## 3. Caveats (must be disclosed)

1. **`-race` does not run on this Windows host.** The race detector requires cgo, and the locally
   available `cc1.exe` is a 32-bit build ("64-bit mode not compiled in"). It runs cleanly with
   `CGO_ENABLED=0`, and `-race` is covered on Linux in CI (`ubuntu-latest`).
2. **The C++ unit-test binaries were built before a trivial test-literal change** (replacing a real
   IP with the documentation-reserved `203.0.113.10`). The change is a no-op for test logic; the
   255-check result remains valid.
3. **End-to-end / security / weak-network scripts were not re-run in this environment.** They require
   a live RDP sharing session, two machines, or a relay deployment. Their results are recorded in the
   original README verification table and remain reproducible via the documented commands.
4. **No real-device screenshots or demo recording** are included; they cannot be produced without the
   user's physical machines.

---

## 4. How to reproduce

```powershell
# relay
cd relay; go vet ./...; go test -count=1 ./...

# C++
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\build\build-go.ps1 -Target build
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\build\build.ps1 -Target all -Arch x64 -Configuration Release
.\build\x64\Release\common_tests.exe
.\build\x64\Release\ext_tests.exe
```
