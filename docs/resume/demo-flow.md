# Project demo flow (演示流程)

A ~3-minute demo script that shows the core value in order. Requires two Windows machines
(or one machine + one VM). Record it for the resume / interview.

---

## Setup

1. Build or take the release package (`release/1.0.0/windows-x64/`).
2. Copy `RemoteDesktop.exe` to machine A (viewer) and machine B (host).
3. Start a relay (embedded LAN mode works if both are on the same subnet; otherwise a public relay).

---

## Demo script

| # | Step | What to show / say |
|---|---|---|
| 1 | Launch on both machines | Show the auto-generated device ID at the top |
| 2 | On A, enter B's device ID, click Connect | "I don't need B's IP — just the device ID." |
| 3 | B shows the consent dialog | Point out "connect requires explicit consent; 30 s timeout = deny" |
| 4 | Click Allow | A shows B's desktop, **view-only** |
| 5 | Click Request control on A | B shows a second consent dialog for control |
| 6 | Approve on B | Now A's mouse/keyboard control B |
| 7 | B clicks Revoke | Control returns to view-only instantly |
| 8 | (Optional) Second viewer C connects | Show 1 host : N viewers, independent tunnels |
| 9 | Close A | B stays up; no zombie window (watchdog) |

---

## Talking points (what each step proves)

- Steps 1–4: cross-network rendezvous + consent + view-only.
- Steps 5–6: view/control separation + second consent gate.
- Step 7: exclusive, revocable control.
- Step 8: multi-viewer isolation.
- Step 9: clean teardown.

---

## If asked about the side channel

Honestly state the virtual-channel limitation (see `docs/KNOWN_ISSUES.md`): host-side command /
download / file-transfer are implemented and unit-tested, but the viewer cannot join the `RDPCMD`
channel on the measured platform, so it is disabled by default with an opt-in switch.
