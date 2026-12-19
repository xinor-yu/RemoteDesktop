# Known issues & limitations

This is the honest, current list. It exists so the project's actual state is clear, including the
things that are *not* done or *not* verified.

---

## 1. Platform & scope

1. The client depends on Windows RDP COM and runs only on Windows; the relay is cross-platform.
2. A single OS session supports only one sharing session, so same-machine self-tests require
   `--no-sharing` on the viewer instance.
3. The attendee count is bounded by the RDP sharing implementation (`CreateInvitation` limit,
   default 5).
4. No P2P hole punching — all cross-network traffic traverses the relay, which therefore needs
   sufficient bandwidth.

---

## 2. Side channel (virtual channel) — the main functional gap

**Status:** host-side complete, viewer-side disabled by default.

The side-channel features (whitelisted command execution, HTTPS download, file transfer) are fully
implemented on the host in `extensions/` and behind `server/src/side_channel_server.cpp`, with
passing unit tests.

The viewer cannot join the channel on the measured platform (Windows 11 26200):

- `CreateVirtualChannel("RDPCMD")` **before** `Connect()` makes the RDP sharing listener reset the
  session ~1.5 s into the handshake (client error 10054).
- Creating it **after** `Connect()` returns `0x8000FFFF (E_UNEXPECTED)`.

The code therefore defaults to "no channel + explicit message" (`client/src/main_window.cpp`),
with an experimental opt-in via `RDP_CLIENT_ENABLE_SIDECHANNEL=1` for platforms where it works.
The host side already tries creating the channel both before and after `Open()`.

**Impact:** command / download / file-transfer features are not usable end-to-end through the
unified client today. They are exercised through `ext_tests.exe` and the standalone `RdpServer.exe`
host-side path.

---

## 3. Runtime gaps

1. The relay is a single-process in-memory design; a restart drops sessions (clients auto-reconnect).
2. Rapid control hand-off has a very short race window, absorbed by the host's single-threaded STA.
3. Windows 7 and 32-bit runtime are not verified on real hardware (see
   [COMPATIBILITY.md](COMPATIBILITY.md)).

---

## 4. Feature gaps (explicitly out of scope)

The following were considered and deliberately not built (do not claim them on a resume):

- Remote interactive shell / terminal (only whitelisted one-shot command execution exists).
- VS remote debugging, AI-assisted remote fixes.
- File mapping (WebDAV / named pipe / SMB), backup upload.
- Screen recording, multi-display streams.
- Process hiding, injection, UAC bypass, silent persistence.
