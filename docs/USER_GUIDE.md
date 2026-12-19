# User guide

---

## 1. Quick start (two machines)

1. Launch `RemoteDesktop.exe` on both machines (optionally `--relay <host>:7443`).
2. The window shows each machine's local device ID.
3. On machine A, enter machine B's ID in "target device ID" and click **Connect**.
4. Machine B shows a consent dialog; click **Allow**.
5. Machine A shows B's desktop (view-only at first).
6. To interact, click **Request control**; B approves, then keyboard/mouse take effect.
7. B can revoke control or disconnect at any time.

---

## 2. Zero-config LAN mode

With no `[relay] host` configured, the client extracts and starts the embedded relay on a random
local port and discovers same-subnet peers over UDP 47830. Both sides on the same subnet can
connect by device ID with no server (the embedded relay is plaintext, no token — trusted LAN only).

---

## 3. Status bar

```text
<session state> | online devices N | Relay <mode> | press ESC to exit fullscreen
```

`Relay` mode shows `内置` (embedded), `外部` (external) or `离线` (offline). On connection failure
the status bar shows which relay stage failed (TLS / token / registration).

---

## 4. Configuration

### 4.1 Client `remotedesktop.ini`

Lookup order: **exe directory (portable)** → `%LOCALAPPDATA%\RdpUnified\remotedesktop.ini`.

```ini
[device]
id=MYPC-3F7A19            ; local device ID, 8..64 alnum/_/-; empty = auto-generate
name=My Computer          ; display name (transliterated on the wire)

[relay]
host=relay.example.com    ; relay address; empty = embedded relay only
port=7443
tls=1
token=<pre-shared token>
tls_pin=<64 hex chars>    ; SHA-256 of relay cert leaf DER

[session]
require_approval=1        ; require consent dialog (keep enabled)
smart_sizing=1

[log]
level=info
file=logs\remotedesktop.log
```

### 4.2 Command line (overrides INI)

```text
--relay <host:port>    --relay-tls        --relay-token <token>   --relay-tls-pin <hex>
--device-id <id>       --name <name>      --connect <deviceID>    --log-level <level>
--no-sharing           --no-approval
```

- `--connect <id>`: auto-connect on startup.
- `--no-sharing`: viewer-only instance (same-machine self-test).
- `--no-approval`: auto-allow consent (automated tests only).

### 4.3 Environment variables

`RDP_RELAY_HOST`, `RDP_RELAY_PORT`, `RDP_RELAY_TLS`, `RDP_RELAY_TOKEN`, `RDP_RELAY_TLS_PIN`,
`RDP_DEVICE_ID`, `RDP_DISPLAY_NAME`.

---

## 5. Logs

| End | Default location |
|---|---|
| Client | `%LOCALAPPDATA%\RdpUnified\logs\remotedesktop.log` (portable mode: `logs\` next to exe) |
| Embedded relay | `logs\relay-auto-<port>.log` next to exe |
| Standalone relay | `-log-file` / `logFile`, or stderr |

Format: `ts=... level=... event=... k=v ...`. No key material, invitation text, or file content is
written.
