# Rendezvous protocol — PROTO-1

This is the single cross-module contract of the project. The wire format is frozen since v1.0.0;
v1.0.4 only adjusted default timeouts.

- **Version:** PROTO-1 v1.0.4
- **Transport:** TCP, default port `7443`
- **Reference implementation:** `relay/internal/relay/` (Go) and `common/src/protocol.cpp` (C++)

---

## 1. Transport and encoding

- The handshake is ASCII text lines, each ending in CRLF.
- A single line is at most **512 bytes** (including CRLF). Oversized lines produce `ERR 1002` and
  a disconnect.
- Fields are separated by a single space; keywords are uppercase; numbers are decimal.
- Only bytes `0x20`–`0x7E` are permitted.
- After pairing, the relay interprets nothing except the `INVITE` preamble.

---

## 2. Identifiers

| Name | Grammar | Notes |
|---|---|---|
| `key` (device ID) | `[A-Za-z0-9_-]{8,64}` | The relay stores only `sha256(key)` truncated to 8 bytes for tables and logs |
| `sessionID` | 16 lowercase hex chars | Allocated on each `REG` |
| `slotToken` | 32 lowercase hex chars | Session-scoped token the host presents when opening a data slot |
| `joinID` | 16 lowercase hex chars | One per viewer connection |
| `serverName` / `clientName` | `[A-Za-z0-9_.-]{1,32}` | For logs and display only; non-ASCII names are transliterated before going on the wire |

---

## 3. Handshake

```text
Server → Relay : REG  1 <key> <serverName>
Relay  → Server: OK   1 <sessionID> <slotToken> <ttlSec>

Client → Relay : CONN 1 <key> <clientName>
Relay  → Client: WAIT 1 <joinID> <waitTimeoutSec>
Relay  → Server: JOIN 1 <joinID> <clientName>
Server → Relay : SLOT 1 <slotToken> <joinID>      (new TCP connection)
Relay  → Server: OK   1                            (this connection becomes raw bytes)
Relay  → Client: MATCH 1 <joinID>                  (this connection becomes raw bytes)
```

Notes:

- A second `REG` for the same device ID is treated as a takeover: the previous control connection
  receives `ERR 1013` and disconnects. This supports restart and privilege re-connect.
- When no host is online, the relay returns `ERR 1005` immediately (no queueing); clients back off
  at 1/2/4/5 seconds.
- The `WAIT` → `SLOT` window defaults to **30 seconds**, which is also the host user's consent time.
- A `(slotToken, joinID)` combination succeeds exactly once.

---

## 4. `INVITE` preamble

After pairing, the host's first action on the data channel is:

```text
INVITE 1 <len>\r\n<len bytes of UTF-8 invitation>
```

The viewer validates and reads exactly `len` bytes, then the stream becomes raw RDP. The relay is
completely transparent to this frame.

---

## 5. Control-channel messages

`JOIN` / `PING` / `PONG` / `ERR` / `BYE` — every message's second field is the version `1`.
A `PING` must be answered with `PONG`. Unknown messages are ignored and debug-logged (reserved for
extension).

---

## 6. Error codes

Error line format: `ERR 1 <code> <text>`; `text` is a short identifier with no sensitive data.

| Code | Name | Trigger | Peer response |
|---|---|---|---|
| 1001 | `BAD_VERSION` | version ≠ 1 | disconnect, prompt upgrade |
| 1002 | `BAD_MESSAGE` | syntax / field / charset / oversized line | disconnect, log |
| 1003 | `INVALID_KEY` | device ID length or charset invalid | disconnect, prompt user |
| 1004 | `BAD_SLOT` | slotToken mismatch or expired | host re-registers |
| 1005 | `NO_SERVER` | no online host for this ID | back off and retry |
| 1006 | `STALE_JOIN` | joinID unknown or expired | ignore |
| 1007 | `UNAUTHORIZED` | token auth failed | check token |
| 1008 | `TIMEOUT` | handshake / slot timeout | disconnect and reconnect |
| 1010 | `LIMIT` | pending/clients/slots limit reached | retry at reduced rate |
| 1011 | `SHUTTING_DOWN` | relay stopping | reconnect later |
| 1012 | `BAD_ROLE` | role does not allow this message | disconnect |
| 1013 | `SUPERSEDED` | same-ID takeover | old host exits or reconnects |

---

## 7. Timeouts and limits (defaults, all configurable)

| Item | Default | Meaning |
|---|---|---|
| `handshakeTimeout` | 10s | first line + handshake read timeout |
| `clientMatchTimeout` | 30s | viewer `WAIT` → `MATCH` |
| `slotAttachTimeout` | 30s | wait for `SLOT`, i.e. the consent window |
| `controlIdleTimeout` | 90s | no control message ⇒ offline |
| `controlPingInterval` | 30s | host heartbeat interval |
| `maxLineBytes` | 512 | handshake line limit |
| `maxPendingClients` | 32 | global unmatched viewer limit |
| `maxClientsPerSession` | 8 | concurrent viewers per host |
| `maxSlotsPerSession` | 8 | incomplete SLOT handshakes per session |
| `drainTimeout` | 2s | wait for the other direction after a one-way EOF |

---

## 8. Disconnect semantics

- Either side closing the data channel: the relay half-closes to the peer immediately, then fully
  releases the pairing after `drainTimeout`.
- Control channel closed: the session is marked closed. Existing tunnels are not immediately
  dropped (viewing continues), but no new connections are accepted.
- Relay stopping: sends `BYE` on all control channels and closes all connections.
- All cleanup is idempotent; tokens expire with the session.

---

## 9. Authentication extension

When a pre-shared token is configured, every connection authenticates first:

```text
Peer → Relay : AUTH 1 <token>
Relay → Peer : AUTHOK 1        (or ERR 1 1007 UNAUTHORIZED)
```

The token comparison is constant-time. See `relay/internal/relay/token.go`.
