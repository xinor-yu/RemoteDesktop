# Session & control-right model

This document describes how sessions, viewers, and control rights are modelled and cleaned up.

---

## 1. One-to-one

One host = one RDP sharing session + one control connection. Each viewer = one independent data
slot + one independent RDP connection.

It is **not allowed** to fan a single RDP byte stream out to multiple viewers: RDP is a stateful,
encrypted, flow-controlled bidirectional session, and duplicating its bytes would corrupt the state
machine. Multi-viewer is instead achieved by giving each viewer its own tunnel and having the
sharing session accept multiple attendees.

---

## 2. Control-right rules

| Rule | Behaviour |
|---|---|
| Connect = view | An attendee is set to read-only on connect (otherwise the session sends no picture at all) |
| Request control | Viewer clicks "Request control" → host dialog → approve promotes to interactive |
| Global exclusivity | Only one interactive attendee per host at a time; granting a new controller first revokes the previous one |
| Revocation | The host can demote the controller to read-only at any time; the UI shows the current controller |
| Release on disconnect | Controller disconnect, session close, or process exit all clear the controller state |

### State transitions

```mermaid
stateDiagram-v2
    [*] --> Disconnected
    Disconnected --> Connecting: CONN
    Connecting --> Waiting: WAIT
    Waiting --> Matched: MATCH
    Matched --> ViewOnly: attendee joined (CTRL_LEVEL_VIEW)
    ViewOnly --> ControlRequested: request control
    ControlRequested --> Interactive: host approves
    Interactive --> ViewOnly: host revokes
    ViewOnly --> Disconnected: tunnel close
    Interactive --> Disconnected: tunnel close / process exit
```

The exclusivity logic lives in `server/src/attendee_policy.cpp`: a new controller's approval first
revokes the old controller, and a failure rolls back to restore the old controller — avoiding a
"nobody can control" state.

---

## 3. Authorization flow (two consent gates)

There are two independent consent gates. Both default to "deny on timeout".

```mermaid
flowchart TD
    A[Viewer sends CONN] --> B{host online?}
    B -- no --> E1[ERR 1005 NO_SERVER]
    B -- yes --> C[Host shows connect-consent dialog]
    C --> D{user answers in 30s?}
    D -- no --> E2[tunnel closed: timeout]
    D -- allow --> F[MATCH + view-only]
    D -- deny --> E3[tunnel closed: denied]
    F --> G[Viewer clicks Request control]
    G --> H[Host shows control-consent dialog]
    H --> I{user approves?}
    I -- yes --> J[revoke old controller, then promote to INTERACTIVE]
    I -- no --> K[stay view-only]
    J --> L[Viewer has exclusive input]
    L --> M[Host can revoke at any time → back to view-only]
```

- **Connect consent** gates the rendezvous itself (the 30 s `slotAttachTimeout` window).
- **Control consent** gates input; approval first revokes the previous interactive attendee, and a
  failed promotion rolls back to the previous controller.

---

## 4. Failure and cleanup

| Scenario | User-visible result | Cleanup action |
|---|---|---|
| Relay unreachable | Status bar shows "cannot reach relay" + diagnostic conclusion | close socket, no leaked threads |
| Invalid device ID | Format error before connecting | no connection attempted |
| Host offline | "peer offline", automatic backoff retry | close socket |
| 30 s no consent | "peer did not approve in time" | close tunnel |
| Malformed invitation | "invitation format unsupported" | close tunnel, release OLE object |
| Tunnel broken | Reason shown, no auto-reconnect (avoids accidental takeover) | stop proxy → close tunnel → release control |

---

## 5. Multi-viewer (1 host : N viewers)

Each viewer holds an independent slot and attendee. The host's `SlotWorker` threads each pump one
tunnel; the sharing session accepts multiple attendees up to its configured limit. One viewer
disconnecting does not affect the others.
