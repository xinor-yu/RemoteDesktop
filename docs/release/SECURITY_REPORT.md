# Security report

Security review of RemoteDesktop v1.0.0, covering secrets, credentials, and the threat posture.

---

## 1. Secrets / PII scan

Searched tracked files and git history for private keys, tokens, passwords, real IPs, and personal
identifiers.

| Finding | Location | Severity | Resolution |
|---|---|---|---|
| Real relay IP address in a usage example | `README.md`, `common/tests/common_tests.cpp` | Medium | Replaced with `relay.example.com` / `203.0.113.10` |
| Real IP in a diagnostic string | `server/src/app.cpp` | Low | Replaced with `relay.example.com` |
| Personal-name artifact in an untracked release folder | `release/1.0.0/windows-x64/` | Low | Not tracked / not published; recommend local deletion |
| Git author identity exposed a personal email | commit history | Low | Author amended to `xinor-yu <xinor-yu@users.noreply.github.com>` before the first push |

**No private keys, tokens, or passwords are committed.** The example configs use placeholders
(`CHANGE-ME-12345678`, `<pre-shared token>`), and `.gitignore` already excludes `*.pem`, `*.key`,
`secrets/`, and `configs/local.*`.

---

## 2. Confirmed mitigation coverage

Each threat below maps to code that was reviewed (not merely claimed):

| Threat | Where |
|---|---|
| Relay holds only a hash index | `relay/internal/relay/session.go` (keyHash) |
| Token compare is constant-time | `relay/internal/relay/token.go` |
| TLS + fingerprint pinning | `common/src/tls_schannel.cpp`, `relay/internal/relay/tls.go` |
| Whitelisted command exec (no shell concat) | `extensions/src/command_runner.cpp` |
| Path traversal guard | `common/src/paths.cpp`, `extensions/src/file_transfer.cpp` |
| HTTPS-only download + SHA-256 + `.part` rename | `extensions/src/download_runner.cpp` |
| Log redaction | `common/src/log.cpp` |
| Consent + control-right exclusivity | `server/src/attendee_policy.cpp` |

---

## 3. Residual risks (disclosed)

1. Device ID is a rendezvous credential, not strong authentication; keep IDs secret.
2. Token / fingerprint stored in plaintext INI/JSON (filesystem-permission dependent).
3. Download SHA-256 only, no signature.
4. Path checks are string-based; no symlink/junction resolution.
5. No rate limiting on wrong device IDs.
6. Embedded relay is plaintext/no-token (trusted LAN only).

---

## 4. Actions taken before publishing

- All real IP addresses were replaced with documentation-reserved placeholders.
- The single local commit was re-authored as `xinor-yu <xinor-yu@users.noreply.github.com>` before
  the first push (no remote existed at that point, so no shared history was rewritten).
- Personal-name artifacts under `release\` remain untracked and are excluded by `.gitignore`.
