# Architecture

This document describes the component structure, data flow, and key design decisions of
RemoteDesktop. It is accurate as of version 1.0.0.

---

## 1. The mental model

This is **not** a "screen capture → encode → send frames → decode → display" program. There is
no such code here.

The real shape is: **a proxy that pretends to be an RDP server on localhost, plus a tunnel that
sews the two machines' localhosts together.** The Windows RDP sharing components do all the media
work; this project replaces the RDP **TCP transport** with a self-built tunnel.

```mermaid
flowchart LR
    subgraph Host["Host machine"]
        RDPs["Windows RDP sharing<br/>127.0.0.1:port"] -->|"real RDP<br/>(encrypted)"| SW["SlotWorker<br/>(loopback pump)"]
    end
    subgraph Viewer["Viewer machine"]
        V["Windows RDP Viewer<br/>ActiveX (IRDPSRAPIViewer)"] -->|"real RDP"| LP["LocalProxy<br/>(loopback listener)"]
    end
    SW <-->|"TCP byte pipe"| RL["relayd (Go)<br/>pairs by device ID"]
    LP <-->|"TCP byte pipe"| RL
```

Three consequences follow:

1. **The media layer is borrowed.** The host's capture/encode is done by the `RDPSession` COM
   object; the viewer's decode/render/input is done by the `RDPViewer` ActiveX control. They speak
   standard RDP with its own encryption, flow control, and state machine.
2. **The relay does not understand RDP.** It only guarantees that two TCP connections are paired
   and their bytes are copied verbatim. It never needs to change when RDP evolves.
3. **The two localhosts are sewn together.** The viewer control connects to whatever address the
   invitation names; we rewrite it to `127.0.0.1:<proxy port>`, so the viewer thinks it is talking
   locally while its bytes actually traverse the tunnel.

---

## 2. Component diagram

```mermaid
flowchart TB
    subgraph App["RemoteDesktop.exe (unified, dual-role)"]
        UW["UnifiedWindow<br/>(Win32 UI, STA)"]
        subgraph ViewerRole["Viewer role"]
            CS["ClientSession"]
            VH["ViewerHost<br/>(OLE IRDPSRAPIViewer)"]
            LP2["LocalProxy"]
        end
        subgraph HostRole["Host role"]
            RC["RelayControl"]
            SA["ServerApp<br/>(RDPSession / SharingSession)"]
            SW2["SlotWorker × N"]
        end
        RM["RelayManager<br/>(embedded relayd)"]
        DISC["Discovery<br/>(UDP 47830)"]
    end

    subgraph Standalone["Standalone binaries"]
        C["RdpClient.exe<br/>(viewer only)"]
        S["RdpServer.exe<br/>(host only)"]
    end

    subgraph Relay["relayd (Go)"]
        RT["session table<br/>keyHash → session"]
        JT["join table<br/>joinID → tunnel"]
        PIPE["byte pipe"]
    end

    subgraph Ext["extensions/ (host side)"]
        CR["command_runner"]
        DR["download_runner"]
        FT["file_transfer"]
    end

    C --> Relay
    S --> Relay
    ViewerRole --> Relay
    HostRole --> Relay
    RM -.-> Relay
    S --> Ext
    HostRole --> Ext
```

---

## 3. Module responsibilities

| Directory | Binary | Responsibility |
|---|---|---|
| `common/` | (library) | Protocol codec, Winsock wrapper, Schannel TLS, structured logging, XML, invitation parse/rewrite, path constraints, SHA-256, UTF conversion, side-channel framing |
| `app/` | `RemoteDesktop.exe` | Unified single-window dual-role client; embedded relay management; LAN discovery; status bar |
| `client/` | `RdpClient.exe` | Standalone viewer: OLE Viewer host, local proxy, invitation read/rewrite, side channel |
| `server/` | `RdpServer.exe` | Standalone host: RDP sharing session, relay control channel, slot worker threads, attendee policy, side-channel server |
| `relay/` | `relayd` | Go relay: PROTO-1 handshake, session/join tables, TLS, token auth, byte pump |
| `extensions/` | (library) | Whitelisted command execution, HTTPS download, file transfer |
| `tests/` | — | Integration / acceptance / security / weak-network scripts and proxy |
| `tools/suite/` | `RdpSuite.exe` | Single-file bundler (client + server + relay embedded) |
| `prototypes/` | — | Early RDP COM capability probes, kept for reference |
| `scripts/` | — | Build (C++/Go), package, test (smoke and matrix) |

---

## 4. Connection sequence

```mermaid
sequenceDiagram
    participant V as Viewer
    participant R as relayd
    participant H as Host
    participant U as Host user

    H->>R: REG 1 &lt;key&gt; &lt;name&gt;
    R->>H: OK 1 &lt;sessionID&gt; &lt;slotToken&gt; &lt;ttl&gt;
    V->>R: CONN 1 &lt;key&gt; &lt;name&gt;
    R->>V: WAIT 1 &lt;joinID&gt; &lt;wait&gt;
    R->>H: JOIN 1 &lt;joinID&gt; &lt;name&gt;
    H->>U: consent dialog (30 s timeout)
    U->>H: allow
    H->>R: SLOT 1 &lt;slotToken&gt; &lt;joinID&gt; (new TCP)
    R->>H: OK 1 (this connection becomes raw)
    R->>V: MATCH 1 &lt;joinID&gt; (this connection becomes raw)
    H->>V: INVITE 1 &lt;len&gt; CRLF &lt;invitation bytes&gt;
    H-->>V: RDP byte stream (pumped)
    V->>H: request control (RDP CtrlLevel INTERACTIVE)
    H->>U: control consent dialog
    U->>H: approve → put_ControlLevel(INTERACTIVE)
    V-->>H: keyboard/mouse input
```

The relay only ever observes `sha256(deviceID)` (first 8 bytes) and the invitation byte length.

---

## 5. Key design decisions

### 5.1 Reuse RDP instead of reimplementing it

Screen capture, dirty-rectangle detection, progressive encoding, bandwidth adaptation, inter-frame
prediction, encryption, and flow control are the hardest 80% of a remote desktop. Reusing
`IRDPSRAPISharingSession` / `IRDPSRAPIViewer` obtains all of them for free and keeps the target
binaries small and dependency-free. The cost is platform coupling and exposure to component bugs.

### 5.2 The relay is a dumb pipe

The relay pairs connections by device ID and then copies bytes. It parses neither RDP nor
invitations. This makes it safe to run on an untrusted host and immune to RDP protocol evolution.

### 5.3 Invitation endpoint rewriting

The `IRDPSRAPIViewer` control dials the endpoint embedded in the invitation XML. The viewer parses
the invitation, rewrites the endpoint to `127.0.0.1:<proxy port>`, re-serializes, and re-parses to
self-validate. This is how "connect to a peer across the internet" becomes "connect to localhost".

### 5.4 Symmetric "real component + proxy" structure

- Host: `RDPSession` (real) + `SlotWorker` (proxy to the tunnel).
- Viewer: `RDPViewer` (real) + `LocalProxy` (proxy from the tunnel).

### 5.5 Exactly-once join settlement

The relay's `settleJoin()` returns the "right to act", making join finalization exactly-once. A
`(slotToken, joinID)` pair can succeed only once, preventing double-pairing and double-release.

### 5.6 Explicit `CTRL_LEVEL_VIEW`

A connected attendee must be explicitly set to `CTRL_LEVEL_VIEW`; otherwise the sharing session
does not send even one frame. This was a measured, hard-won fix (marked `KI-11` in the code).

### 5.7 Single-threaded select pump vs goroutines

C++ uses a single-threaded `select` pump (`common/src/net.cpp`); Go uses two goroutines with
`io.CopyBuffer`. Both are chosen for their respective runtimes.

---

## 6. Data structures (relay)

```mermaid
erDiagram
    SESSION {
        string keyHash "sha256(key)[:8]"
        string sessionID
        string slotToken
        int active "client count"
    }
    JOIN {
        string joinID
        string keyHash
        string clientName
    }
    SESSION ||--o{ JOIN : "has pending joins"
    SESSION ||--o{ SLOT : "owns data slots"
```

For the authoritative definition, see `relay/internal/relay/session.go` and
`relay/internal/relay/server.go`.
