# Release checklist

Preparation items for publishing RemoteDesktop v1.0.0 to GitHub.

---

## 1. Repository

- [x] `LICENSE` (MIT)
- [x] `.gitignore` (build/, release/, logs, secrets, toolchains, IDE)
- [x] `.gitattributes` (CRLF/LF normalization)
- [x] English `README.md` + Chinese `README.zh-CN.md`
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

- [x] Tag: `v1.0.0`
- [x] Release notes: see `CHANGELOG.md`
- [x] Assets: the pre-built release package (regenerate via `package.ps1 -Version 1.0.0`)
- [ ] Attach `RemoteDesktop-1.0.0.zip` + `checksums.txt` to the GitHub Release

## 4. Pre-push final checks

- [ ] `git add -A && git status` — confirm no build/, release/, logs, or `.workbuddy/` tracked
- [ ] Secret scan clean (no real IPs, tokens, keys)
- [ ] CI passes on first push
- [ ] `README.md` renders correctly (table of contents links resolve)

## 5. Do NOT do

- Do not force-push or rewrite remote history.
- Do not push the `release/` or `build/` directories (gitignored).
- Do not commit `relay.json`, `*.pem`, or any file with a real token.
