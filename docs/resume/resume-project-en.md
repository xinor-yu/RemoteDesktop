# Resume project description (English)

## One-liner

> Cross-network remote desktop / remote-assistance: two Windows machines without public IPs each run
> one exe and rendezvous through a self-hosted Go relay by device ID to view and control each other —
> viewing and control are separated and globally exclusive. The media layer reuses system RDP; the
> rendezvous layer is a custom protocol.

---

## Resume entry (paste-ready)

**RemoteDesktop — cross-network remote desktop system** · Independent · C++17 / Win32 / Go

- Built a three-tier system (Win32 viewer + Win32 host + Go relay, ~32k LOC) that reuses the Windows
  RDP sharing COM (`IRDPSRAPISharingSession` / `IRDPSRAPIViewer`) for the media layer instead of
  reimplementing codecs, focusing the work on the rendezvous protocol and tunneling.
- Designed the PROTO-1 rendezvous protocol and a zero-dependency Go relay (stdlib only) that pairs
  peers by device ID and forwards raw TCP bytes, supporting 1 host : N viewers; the session table is
  keyed by `sha256(key)[:8]`, so no plaintext key ever touches disk or logs.
- Solved the "host RDP listener is not directly reachable" problem by structurally parsing the
  invitation XML, rewriting its endpoint to `127.0.0.1`, and piping the viewer's traffic through a
  local proxy into the relay tunnel, with re-parse self-validation.
- Security: TLS 1.2/1.3 + pre-shared token (constant-time compare) + certificate fingerprint
  pinning; take-once tokens and an exactly-once join settlement state machine.
- Engineering: `/MT` static CRT (no installer), pure Win32 (no UI framework), embedded relay resource
  verified by SHA-256 on extraction, `k=v` redacted structured logs, weak-network injection tool, and
  automated acceptance scripts.

**Results:** public cross-network two-machine control verified (TLS + token + pin); 1 host : 2 viewers
verified; 255 + 191 C++ assertions and 5 Go test packages all green.

---

## Highlights (interview opener)

1. **Borrow the media layer, build the rendezvous layer.** Screen capture/encode/encrypt/flow-control
   are all reused from system RDP; the engineering goes into rendezvous + TCP tunnel + invitation
   rewriting.
2. **An untrusted relay is safe to host publicly.** The relay only ever sees `sha256(deviceID)[:8]`
   and never parses RDP or XML — the data it holds has no value.
3. **Hard-won lessons.** An attendee must be explicitly set to `CTRL_LEVEL_VIEW` or no frame is sent;
   virtual-channel creation fails both before and after `Connect()` on the measured platform, so the
   side channel is honestly degraded with an opt-in switch.

---

## Do not claim

- ❌ "Implemented side-channel command delivery" (not functional end-to-end)
- ❌ "Supports file transfer / recording / multi-display / file mapping" (no code or not end-to-end)
- ❌ "Supports Windows 7 / 32-bit" (compiles only; not verified on hardware)
