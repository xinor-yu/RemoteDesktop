# Changelog

All notable changes to RemoteDesktop are documented here.

## [1.0.0] — 2026-12-07

### Added

- Unified dual-role client `RemoteDesktop.exe` (single window, host + viewer).
- Standalone viewer `RdpClient.exe` and host `RdpServer.exe`.
- Go relay `relayd` implementing PROTO-1 rendezvous (v1.0.4).
- Embedded relay resource with SHA-256 verification and LAN zero-config mode.
- LAN device discovery over UDP 47830.
- TLS 1.2/1.3, pre-shared token auth, and certificate fingerprint pinning.
- View/control separation with exclusive, revocable control rights.
- 1 host : N viewers with independent tunnels.
- Whitelisted command execution, HTTPS download, and file transfer (host side, `extensions/`).
- Structured `k=v` redacted logging and one-click relay diagnostics.
- Unit tests (C++ common + extensions, Go relay), integration / acceptance / security / weak-network
  scripts, and a weak-network injection tool.

### Engineering hygiene (release preparation)

- Chinese `README.md` (repository default) + English `README.en.md`.
- Full `docs/` set (architecture, protocol, session, security, build, testing, compatibility,
  known issues, user guide).
- MIT `LICENSE`.
- GitHub Actions CI (Go on Linux, C++ on Windows x64/x86).
- Release documentation under `docs/release/` and resume materials under `docs/resume/`.
- Removed a real relay IP from documentation and test literals.

### Fixed

- **Data race in the relay's lazy stores** (found by `go test -race` in CI, not reproducible on the
  development host). `cleanupAsksFor` read `asks` / `connTokens` directly while `askStore` /
  `tokenStore` wrote them from another goroutine. Lazy creation is now guarded by a mutex and the
  teardown path uses a read-only accessor that never allocates or starts the janitor.
- `gofmt` drift across the relay package; CI now enforces `gofmt -l` on every push.

### Known limitations

- Side channel (command / download / file transfer) is host-side complete but viewer-side disabled
  due to a Windows RDP virtual-channel platform limitation (see `docs/KNOWN_ISSUES.md`).
- Windows 7 / 32-bit / PE runtime unverified on real hardware.
