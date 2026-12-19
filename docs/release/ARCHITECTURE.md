# Architecture (release summary)

This is a condensed architecture summary. The full version with component and sequence diagrams is
[docs/ARCHITECTURE.md](../ARCHITECTURE.md).

---

## One-sentence model

A proxy that pretends to be an RDP server on localhost, plus a tunnel that sews two machines'
localhosts together. Windows RDP components do the media work; this project replaces the RDP TCP
transport with a self-built tunnel.

```text
Host machine                                  Viewer machine
Windows RDP sharing (127.0.0.1:port)          Windows RDP Viewer (ActiveX)
        │                                             │
   SlotWorker (loopback pump)                   LocalProxy (loopback listener)
        │                                             │
        └────────────►  Go relay relayd  ◄────────────┘
                    (pairs by device ID, then bytes only)
```

---

## Components

| Component | Binary | Role |
|---|---|---|
| Unified client | `RemoteDesktop.exe` | Single window, host + viewer, embedded relay, LAN discovery |
| Standalone viewer | `RdpClient.exe` | OLE Viewer host + local proxy + invitation rewrite |
| Standalone host | `RdpServer.exe` | RDP sharing session + relay control + slot workers + attendee policy |
| Relay | `relayd` | PROTO-1 handshake, session/join tables, TLS, token, byte pipe |
| Extensions | (library) | Command exec, HTTPS download, file transfer (host side) |

---

## Key design decisions

1. Reuse RDP instead of reimplementing capture/encode/encrypt/flow-control.
2. The relay is a dumb pipe: it never parses RDP or invitations.
3. Invitation endpoint rewriting turns "connect to peer" into "connect to localhost".
4. Symmetric "real component + proxy" structure on both ends.
5. Exactly-once join settlement in the relay.
