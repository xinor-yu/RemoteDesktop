# Project audit

Audit of the RemoteDesktop project (version 1.0.0) performed against the actual source and build
artifacts — not against the README's self-description.

---

## 1. Scope and evidence baseline

| Object | Finding |
|---|---|
| `relay/` (Go relay, 31 files) | Complete: PROTO-1 handshake, session/join tables, TLS, token, ASK extension; unit + blackbox tests |
| `common/` (C++ shared library) | Complete: protocol / net / TLS / XML / invitation / paths / SHA-256 / UTF / side-channel framing; 255-assertion test suite |
| `server/` (host) | Complete: SharingSession + event sink + AttendeePolicy + SlotWorker + side-channel server |
| `client/` (viewer) | Complete: OLE Viewer host, LocalProxy, invitation read/rewrite; virtual channel disabled by default (platform limitation) |
| `app/` (unified client) | Complete: single-window dual-role, embedded relay, UDP discovery — the primary deliverable |
| Build artifacts | Present; a fresh x64 Release build succeeds |
| Release package | Five-platform layout + checksums present |
| Tests | Scripts present; unit-test results reproducible (see TEST_REPORT) |

---

## 2. Findings

### Fixed during this audit

| # | Issue | Severity | Resolution |
|---|---|---|---|
| A1 | Real relay IP address leaked in a README example and in `common/tests/common_tests.cpp` | Medium | Replaced with documentation-reserved placeholders (`relay.example.com`, `203.0.113.10`) |
| A2 | Real host IP embedded in a diagnostic string in `server/src/app.cpp` | Low | Replaced with `relay.example.com` |
| A3 | No `LICENSE` | High | Added MIT |
| A4 | No CI | High | Added GitHub Actions (Go on Linux, C++ on Windows x64/x86) |
| A5 | README existed in one language only, with no way to switch | Medium | Chinese `README.md` is the repository default (owner's preference); English translation kept in sync at `README.en.md`, with cross-links in both |
| A6 | README/code referenced ~15 non-existent docs (`PROTOCOL.md`, `SESSION_MODEL.md`, `COMPATIBILITY.md`, …) | High | Created all referenced docs under `docs/` |
| A7 | **Data race** in the relay: `cleanupAsksFor()` read the lazily created `asks` / `connTokens` fields while `tokenStore()` wrote them from another goroutine | High | Found by `go test -race` in CI. Lazy creation is now mutex-guarded and the teardown path uses a non-allocating accessor; `-race` is green |
| A8 | `gofmt` drift in 14 relay files | Low | Formatted, and CI now enforces `gofmt -l` |

### Remaining (disclosed, not hidden)

| # | Issue | Severity | Status |
|---|---|---|---|
| B1 | Side channel (command/download/file-transfer) not functional end-to-end — virtual-channel platform limitation | High | Host complete + tested; viewer disabled by default; documented in `KNOWN_ISSUES.md` |
| B2 | Windows 7 / 32-bit / PE runtime unverified on real hardware | Medium | Documented in `COMPATIBILITY.md` |
| B3 | Real WAN weak-network unverified (only local injection) | Low | Documented |
| B4 | Git author identity exposed a personal email; personal-name artifact present in an untracked release folder | Low | Author amended to a GitHub `noreply` identity before the first push; the artifact folder is untracked and gitignored |
| B5 | No real-device screenshots / demo recording | Medium | Requires the user's physical devices; cannot be fabricated |

---

## 3. Honesty statement

The project's core loop (connect, view, control, multi-viewer, cross-network, TLS+token) is real and
verified. The side-channel chain is host-side complete but not functional end-to-end due to a genuine
platform limitation. The resume materials reflect this exactly and must not be overstated.
