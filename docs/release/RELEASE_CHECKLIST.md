# Release checklist

Preparation items for publishing RemoteDesktop v1.0.0 to GitHub.

---

## 1. Repository

- [x] `LICENSE` (MIT)
- [x] `.gitignore` (build/, release/, logs, secrets, toolchains, IDE)
- [x] `.gitattributes` (CRLF/LF normalization)
- [x] Chinese `README.md` (repository default) + English `README.en.md`
- [x] `docs/` (architecture, protocol, session, security, build, testing, compatibility, known issues, user guide)
- [x] `.github/workflows/ci.yml` (Go on Linux, C++ on Windows x64/x86)
- [x] `docs/release/` (this set)
- [x] `.gitignore` anchored so `docs/release/` is tracked while `/build/` and `/release/` are not
- [x] Git author identity set to `xinor-yu <xinor-yu@users.noreply.github.com>`
- [x] Personal-name artifacts left untracked (not published)

## 2. Repository metadata (GitHub settings)

- **Repository:** `https://github.com/xinor-yu/RemoteDesktop` (public)
- **Description:**
  `Cross-network remote desktop / remote assistance for Windows — reuses Windows RDP for media, a self-hosted Go relay for rendezvous. C++17 + Go, zero third-party dependencies.`
- **Topics:** `remote-desktop` `rdp` `windows` `win32` `cpp` `golang` `relay` `remote-assistance` `tls` `network-programming`
- **Default branch:** `master`
- **License:** MIT

## 3. Release (v1.0.0)

- [x] Tag: `v1.0.0` — re-pointed to the final commit (`e5dcf6d`) after the CI-discovered race fix.
      The tag existed for a few minutes with no Release attached and no consumers, so re-pointing it
      was the correct way to keep tag, source, and binaries identical. No branch history was rewritten.
- [x] Release notes: `CHANGELOG.md` + the GitHub Release description
- [x] Assets uploaded: `RemoteDesktop-1.0.0.zip` (17 files: x64/x86 clients, three relay platforms,
      checksums, VERSION, quick-start) and `RemoteDesktop-1.0.0-checksums.txt`
- [x] Release URL: https://github.com/xinor-yu/RemoteDesktop/releases/tag/v1.0.0

## 4. Pre-push final checks

- [x] `git add -A && git status` — no `build/`, `release/`, logs, or `.workbuddy/` tracked
- [x] Secret scan clean (no real IPs, tokens, keys); packaged binaries scanned too
- [x] CI passes (Go `gofmt`/`vet`/`-race` on Linux; C++ x64 + unit tests, and C++ x86 on Windows)
- [x] `README.md` renders with working table-of-contents anchors

## 5. Do NOT do

- Do not force-push or rewrite remote history.
- Do not push the `release/` or `build/` directories (gitignored).
- Do not commit `relay.json`, `*.pem`, or any file with a real token.
