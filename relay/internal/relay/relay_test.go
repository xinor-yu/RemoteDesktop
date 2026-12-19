package relay

import (
	"bytes"
	"context"
	"fmt"
	"net"
	"strings"
	"sync"
	"testing"
	"time"

	"rdp/relay/internal/config"
	"rdp/relay/internal/proto"
)

// ---- PROTOCOL.md §14 consistency vectors ----

// Vector 1: 正常一对一 — REG + CONN + SLOT => OK/WAIT/JOIN/OK/MATCH and bytes
// flow unchanged in both directions.
func TestVectorHappyPath(t *testing.T) {
	h := newHarness(t, nil)
	key := "happy-key-0001"
	sid, token := h.register(key, "srv-happy")
	if sid == "" || token == "" {
		t.Fatal("REG must return sessionID and slotToken")
	}

	client, slot, joinID := h.pair(key, "viewer-1")
	if !proto.ValidJoinID(joinID) {
		t.Fatalf("joinID %q", joinID)
	}

	// Server -> Client: INVITE prelude followed by bytes.
	up := append([]byte("INVITE 1 4\r\nabcd"), randomBytes(t, 2048)...)
	slot.writeRaw(up)
	if got := client.readN(len(up)); !bytes.Equal(got, up) {
		t.Fatalf("client received %d bytes that differ from the slot payload", len(got))
	}
	// Client -> Server.
	down := randomBytes(t, 2048)
	client.writeRaw(down)
	if got := slot.readN(len(down)); !bytes.Equal(got, down) {
		t.Fatalf("slot received bytes that differ from the client payload")
	}

	client.close()
	slot.close()
	waitFor(t, 3*time.Second, "tunnel bookkeeping released", func() bool {
		st := h.stats()
		return st.active == 0 && st.pending == 0 && st.joins == 0
	})
}

// Vector 2: KEY 太短 => ERR 1003.
func TestVectorKeyTooShort(t *testing.T) {
	h := newHarness(t, nil)
	c := h.dial("control")
	c.send("REG 1 abc X")
	c.expectErr(proto.CodeInvalidKey)
	c.expectEOF(lineTimeout)
	if st := h.stats(); st.sessions != 0 || st.pending != 0 {
		t.Fatalf("rejected REG must not register anything: %+v", st)
	}
}

// Vector 3: 版本错误 => ERR 1001.
func TestVectorBadVersion(t *testing.T) {
	h := newHarness(t, nil)
	c := h.dial("control")
	c.send("REG 2 abcdefgh srv-1")
	c.expectErr(proto.CodeBadVersion)
	c.expectEOF(lineTimeout)
}

// Vector 4: 行超长 => ERR 1002 and disconnect.
func TestVectorLineTooLong(t *testing.T) {
	h := newHarness(t, nil)
	c := h.dial("control")
	c.send("REG 1 " + strings.Repeat("a", 600) + "\r\n")
	c.expectErr(proto.CodeBadMessage)
	c.expectEOF(lineTimeout)
}

// Vector 5: 无被控端 => ERR 1005.
func TestVectorNoServer(t *testing.T) {
	h := newHarness(t, nil)
	// A session for a different key must not satisfy this CONN.
	h.register("other-key-0001", "srv-other")
	c := h.dial("client")
	c.send("CONN 1 nope-key-0001 viewer")
	c.expectErr(proto.CodeNoServer)
	c.expectEOF(lineTimeout)
}

// Vector 6: 重复 REG => old control gets ERR 1013, new control gets OK.
func TestVectorDuplicateREG(t *testing.T) {
	h := newHarness(t, nil)
	key := "dup-key-000001"
	h.register(key, "srv-old")
	oldCtrl, oldToken := h.ctrl, h.token

	newCtrl := h.dial("control-new")
	newCtrl.send("REG 1 " + key + " srv-new")
	oldCtrl.expectErr(proto.CodeSuperseded)
	oldCtrl.expectEOF(lineTimeout)

	okLine := newCtrl.mustLine(lineTimeout)
	fields := strings.Fields(okLine)
	if len(fields) != 5 || fields[0] != "OK" {
		t.Fatalf("new control got %q, want OK 1 ...", okLine)
	}
	newToken := fields[3]
	if newToken == oldToken {
		t.Fatal("takeover must issue a fresh slotToken")
	}

	// The superseded token is dead.
	dead := h.dial("slot-old-token")
	dead.send("SLOT 1 " + oldToken + " 0123456789abcdef")
	dead.expectErr(proto.CodeBadSlot)

	// The new session pairs and forwards bytes.
	h.ctrl, h.token = newCtrl, newToken
	client, slot, joinID := h.pair(key, "viewer-1")
	payload := randomBytes(t, 1024)
	client.writeRaw(payload)
	if got := slot.readN(len(payload)); !bytes.Equal(got, payload) {
		t.Fatal("takeover session does not forward bytes")
	}
	_ = joinID
}

// Vector 7: slotToken 错误 => ERR 1004, and the pending join survives.
func TestVectorBadSlotToken(t *testing.T) {
	h := newHarness(t, nil)
	key := "badslot-key-0001"
	h.register(key, "srv")
	client, joinID := h.connClient(key, "viewer")
	h.readJoin()

	bad := h.dial("slot-bad-token")
	bad.send("SLOT 1 " + strings.Repeat("deadbeef", 4) + " " + joinID)
	bad.expectErr(proto.CodeBadSlot)

	// The real slot still attaches.
	slot := h.openSlot(h.token, joinID)
	client.expectExact("MATCH 1 "+joinID, lineTimeout)
	p := randomBytes(t, 256)
	slot.writeRaw(p)
	if got := client.readN(len(p)); !bytes.Equal(got, p) {
		t.Fatal("tunnel broken after a bad-token attempt")
	}
}

// Vector 8: joinID 过期 => ERR 1006 (both never-advertised and already-used).
func TestVectorStaleJoin(t *testing.T) {
	h := newHarness(t, nil)
	key := "stale-key-00001"
	h.register(key, "srv")

	// (a) joinID that was never advertised via JOIN.
	s1 := h.dial("slot-never-waited")
	s1.send("SLOT 1 " + h.token + " 0011223344556677")
	s1.expectErr(proto.CodeStaleJoin)

	// (a2) a malformed routing key is "unknown", but only after the credential
	// has been validated: a bad token still wins with 1004 (see below).
	s2 := h.dial("slot-malformed-join")
	s2.send("SLOT 1 " + h.token + " 1")
	s2.expectErr(proto.CodeStaleJoin)
	badBoth := h.dial("slot-bad-token-and-join")
	badBoth.send("SLOT 1 " + strings.Repeat("deadbeef", 4) + " 1")
	badBoth.expectErr(proto.CodeBadSlot)

	// (b) the same (slotToken, joinID) pair can only succeed once.
	client, slot, joinID := h.pair(key, "viewer")
	reuse := h.dial("slot-reuse")
	reuse.send("SLOT 1 " + h.token + " " + joinID)
	reuse.expectErr(proto.CodeStaleJoin)

	// The established tunnel is unaffected.
	p := randomBytes(t, 512)
	client.writeRaw(p)
	if got := slot.readN(len(p)); !bytes.Equal(got, p) {
		t.Fatal("established tunnel broken by a stale SLOT attempt")
	}
}

// Vector 9: 槽不出现 => ERR 1008 after slotAttachTimeout (short in tests).
func TestVectorSlotMissing(t *testing.T) {
	h := newHarness(t, func(c *config.Config) {
		c.SlotAttachTimeout = config.Duration(200 * time.Millisecond)
		c.ClientMatchTimeout = config.Duration(2 * time.Second)
	})
	key := "noslot-key-0001"
	h.register(key, "srv")
	client, joinID := h.connClient(key, "viewer")
	h.readJoin()

	start := time.Now()
	client.expectErr(proto.CodeTimeout)
	elapsed := time.Since(start)
	if elapsed < 100*time.Millisecond {
		t.Fatalf("ERR 1008 arrived too early (%s); the timeout was not honoured", elapsed)
	}
	if elapsed > 3*time.Second {
		t.Fatalf("ERR 1008 arrived too late (%s)", elapsed)
	}
	client.expectEOF(lineTimeout)

	// The join is gone: a late SLOT must not resurrect it.
	late := h.dial("slot-late")
	late.send("SLOT 1 " + h.token + " " + joinID)
	late.expectErr(proto.CodeStaleJoin)

	waitFor(t, 2*time.Second, "pending released after timeout", func() bool {
		return h.stats().pending == 0
	})
}

// Vector 10: 数据通道半关闭 — one side closes, the peer sees EOF, the reverse
// direction keeps working until both sides are done, then everything is freed.
func TestVectorHalfClose(t *testing.T) {
	h := newHarness(t, func(c *config.Config) {
		c.DrainTimeout = config.Duration(2 * time.Second)
	})
	key := "half-close-0001"
	h.register(key, "srv")
	client, slot, _ := h.pair(key, "viewer")

	tcp, ok := client.c.(*net.TCPConn)
	if !ok {
		t.Fatalf("test transport is %T, want *net.TCPConn", client.c)
	}
	if err := tcp.CloseWrite(); err != nil {
		t.Fatalf("CloseWrite: %v", err)
	}
	// The slot side observes EOF promptly.
	slot.expectEOF(lineTimeout)
	// ...and can still send on the reverse direction.
	late := []byte("reverse-still-open")
	slot.writeRaw(late)
	if got := client.readN(len(late)); !bytes.Equal(got, late) {
		t.Fatal("reverse direction broken after half close")
	}

	slot.close()
	client.expectEOF(lineTimeout)
	waitFor(t, 4*time.Second, "half-closed tunnel released", func() bool {
		st := h.stats()
		return st.active == 0 && st.pending == 0
	})
}

// Vector 11: 多 Client — one REG, three CONN/SLOT pairs sharing one slotToken,
// each tunnel carrying an INVITE prelude plus >=64 KiB in both directions.
// This also proves Relay transparency: protocol-looking bytes inside the
// payload are forwarded byte for byte.
func TestVectorMultiClientIsolation(t *testing.T) {
	h := newHarness(t, nil)
	key := "multi-key-00001"
	h.register(key, "srv-multi")

	const tunnels = 3
	type tunnel struct {
		client, slot *conn
		joinID       string
		up, down     []byte
	}
	all := make([]*tunnel, 0, tunnels)
	for i := 0; i < tunnels; i++ {
		client, joinID := h.connClient(key, fmt.Sprintf("viewer-%d", i))
		if got, name := h.readJoin(); got != joinID || name != fmt.Sprintf("viewer-%d", i) {
			t.Fatalf("JOIN = %q %q, want %q viewer-%d", got, name, joinID, i)
		}
		slot := h.openSlot(h.token, joinID)
		client.expectExact("MATCH 1 "+joinID, lineTimeout)

		invite := randomBytes(t, 1024)
		header := fmt.Sprintf("INVITE 1 %d\r\n", len(invite))
		// Embedded lines look like a handshake; a relay must never parse them.
		body := append([]byte("REG 1 abcdefgh srv\r\nERR 1 1003 INVALID_KEY\r\nPING 1\r\n"),
			randomBytes(t, 64*1024)...)
		up := append([]byte(header), invite...)
		up = append(up, body...)
		all = append(all, &tunnel{
			client: client, slot: slot, joinID: joinID,
			up: up, down: randomBytes(t, 64*1024),
		})
	}

	// Writers run concurrently (64 KiB does not fit in socket buffers), the
	// test goroutine verifies byte for byte.
	errs := make(chan error, 2*tunnels)
	var wg sync.WaitGroup
	for _, tn := range all {
		wg.Add(1)
		go func(tn *tunnel) {
			defer wg.Done()
			if err := tn.slot.tryWriteRaw(tn.up); err != nil {
				errs <- fmt.Errorf("slot %s write: %w", tn.joinID, err)
			}
			if err := tn.client.tryWriteRaw(tn.down); err != nil {
				errs <- fmt.Errorf("client %s write: %w", tn.joinID, err)
			}
		}(tn)
	}

	for _, tn := range all {
		up := tn.client.readN(len(tn.up))
		if !bytes.Equal(up, tn.up) {
			t.Fatalf("tunnel %s: upstream bytes differ (cross-talk or truncation)", tn.joinID)
		}
		if !bytes.HasPrefix(up, []byte("INVITE 1 1024\r\n")) {
			t.Fatalf("tunnel %s: INVITE prelude was altered", tn.joinID)
		}
		down := tn.slot.readN(len(tn.down))
		if !bytes.Equal(down, tn.down) {
			t.Fatalf("tunnel %s: downstream bytes differ", tn.joinID)
		}
	}
	wg.Wait()
	close(errs)
	for err := range errs {
		t.Error(err)
	}

	// No tunnel may have received extra bytes it does not own.
	for _, tn := range all {
		tn.client.expectNoExtra(150 * time.Millisecond)
		tn.slot.expectNoExtra(50 * time.Millisecond)
	}

	for _, tn := range all {
		tn.client.close()
		tn.slot.close()
	}
	waitFor(t, 5*time.Second, "all tunnels released", func() bool {
		st := h.stats()
		return st.active == 0 && st.pending == 0 && st.joins == 0
	})
}

// Vector 12: 控制通道断开 — paired tunnels keep working, new CONN gets 1005.
func TestVectorControlDrop(t *testing.T) {
	h := newHarness(t, nil)
	key := "drop-key-000001"
	h.register(key, "srv")
	client, slot, _ := h.pair(key, "viewer")

	h.ctrl.close()
	waitFor(t, 3*time.Second, "session removed after control drop", func() bool {
		return h.stats().sessions == 0
	})

	// Both directions still forward.
	p1 := randomBytes(t, 8192)
	client.writeRaw(p1)
	if got := slot.readN(len(p1)); !bytes.Equal(got, p1) {
		t.Fatal("client->slot broken after control drop")
	}
	p2 := randomBytes(t, 8192)
	slot.writeRaw(p2)
	if got := client.readN(len(p2)); !bytes.Equal(got, p2) {
		t.Fatal("slot->client broken after control drop")
	}

	// No new pairing is possible.
	c := h.dial("client-after-drop")
	c.send("CONN 1 " + key + " viewer-2")
	c.expectErr(proto.CodeNoServer)
	c.expectEOF(lineTimeout)

	s := h.dial("slot-after-drop")
	s.send("SLOT 1 " + h.token + " 0011223344556677")
	s.expectErr(proto.CodeBadSlot)

	// The tunnel survives until its own endpoints finish.
	client.close()
	slot.close()
	waitFor(t, 3*time.Second, "tunnel released", func() bool {
		return h.stats().active == 0
	})
}

// Extra vector: BAD_ROLE (1012) — control messages as first line and handshake
// messages on an established control channel.
func TestVectorBadRole(t *testing.T) {
	h := newHarness(t, nil)

	c := h.dial("ping-first")
	c.send("PING 1\r\n")
	c.expectErr(proto.CodeBadRole)
	c.expectEOF(lineTimeout)

	key := "badrole-key-001"
	h.register(key, "srv")
	h.ctrl.send("REG 1 " + key + " srv-again\r\n")
	h.ctrl.expectErr(proto.CodeBadRole)
	h.ctrl.expectEOF(lineTimeout)
	waitFor(t, 2*time.Second, "session closed after role violation", func() bool {
		return h.stats().sessions == 0
	})
}

// Extra vector: LIMIT (1010) for the global pending cap and the per-session
// client cap.
func TestVectorLimitPending(t *testing.T) {
	h := newHarness(t, func(c *config.Config) { c.MaxPendingClients = 1 })
	key := "limit-pending-01"
	h.register(key, "srv")

	first, joinID := h.connClient(key, "viewer-1") // pending == 1
	second := h.dial("client-limit")
	second.send("CONN 1 " + key + " viewer-2")
	second.expectErr(proto.CodeLimit)

	// The admitted client still pairs normally.
	if got, _ := h.readJoin(); got != joinID {
		t.Fatalf("JOIN %q != %q", got, joinID)
	}
	slot := h.openSlot(h.token, joinID)
	first.expectExact("MATCH 1 "+joinID, lineTimeout)
	waitFor(t, 2*time.Second, "pending released on attach", func() bool {
		return h.stats().pending == 0
	})
	_ = slot
}

func TestVectorLimitClientsPerSession(t *testing.T) {
	h := newHarness(t, func(c *config.Config) { c.MaxClientsPerSession = 1 })
	key := "limit-clients-01"
	h.register(key, "srv")

	first, joinID := h.connClient(key, "viewer-1")
	second := h.dial("client-over")
	second.send("CONN 1 " + key + " viewer-2")
	second.expectErr(proto.CodeLimit)

	if got, _ := h.readJoin(); got != joinID {
		t.Fatalf("JOIN %q != %q", got, joinID)
	}
	h.openSlot(h.token, joinID)
	first.expectExact("MATCH 1 "+joinID, lineTimeout)

	// Active tunnels count towards the same per-session budget.
	third := h.dial("client-over-2")
	third.send("CONN 1 " + key + " viewer-3")
	third.expectErr(proto.CodeLimit)
}

// Extra vector: the maxSlotsPerSession budget bounds concurrent SLOT
// handshakes (white-box, because a SLOT handshake is not externally holdable).
func TestSlotHandshakeLimit(t *testing.T) {
	h := newHarness(t, func(c *config.Config) { c.MaxSlotsPerSession = 1 })
	key := "slotlimit-key-1"
	h.register(key, "srv")

	sess := h.srv.lookupSession(proto.KeyHash(key))
	if sess == nil {
		// OK is written before the session becomes CONN-visible; give the
		// registration a moment.
		waitFor(t, 2*time.Second, "session ready", func() bool {
			return h.srv.lookupSession(proto.KeyHash(key)) != nil
		})
		sess = h.srv.lookupSession(proto.KeyHash(key))
	}
	if !sess.beginSlot() {
		t.Fatal("first concurrent SLOT handshake must be admitted")
	}
	if sess.beginSlot() {
		t.Fatal("second concurrent SLOT handshake must be rejected (1010)")
	}
	sess.endSlot()
	if !sess.beginSlot() {
		t.Fatal("endSlot must return the budget")
	}
	sess.endSlot()
}

// ---- timeouts, keepalive, shutdown, log hygiene ----

// Handshake timeout: a silent connection is rejected with ERR 1008.
func TestHandshakeTimeout(t *testing.T) {
	h := newHarness(t, func(c *config.Config) {
		c.HandshakeTimeout = config.Duration(200 * time.Millisecond)
	})
	c := h.dial("silent")
	start := time.Now()
	c.expectErr(proto.CodeTimeout)
	elapsed := time.Since(start)
	if elapsed < 100*time.Millisecond || elapsed > 3*time.Second {
		t.Fatalf("handshake timeout after %s, want ~200ms", elapsed)
	}
	c.expectEOF(lineTimeout)
}

// Control keepalive: the relay PINGs, answers PING with PONG and stays alive.
func TestControlPing(t *testing.T) {
	h := newHarness(t, func(c *config.Config) {
		c.ControlPingPeriod = config.Duration(100 * time.Millisecond)
		c.ControlIdleTimeout = config.Duration(3 * time.Second)
	})
	key := "ping-key-000001"
	h.register(key, "srv")

	// The relay must send PING 1 on its own schedule.
	h.ctrl.expectExact("PING 1", 2*time.Second)
	h.ctrl.send("PONG 1\r\n")

	// And answer a server PING with PONG (interleaved with relay PINGs).
	h.ctrl.send("PING 1\r\n")
	deadline := time.Now().Add(2 * time.Second)
	for {
		line := h.ctrl.mustLine(time.Until(deadline))
		if line == "PONG 1" {
			break
		}
		if line != "PING 1" {
			t.Fatalf("unexpected control line %q", line)
		}
		h.ctrl.send("PONG 1\r\n")
	}
	if st := h.stats(); st.sessions != 1 {
		t.Fatalf("session must survive keepalive, stats=%+v", st)
	}
}

// Graceful shutdown: BYE on the control channel, ERR 1011 for waiting clients.
func TestGracefulShutdownBYE(t *testing.T) {
	h := newHarness(t, nil)
	key := "bye-key-0000001"
	h.register(key, "srv")
	client, joinID := h.connClient(key, "viewer")
	if got, _ := h.readJoin(); got != joinID {
		t.Fatalf("JOIN %q != %q", got, joinID)
	}

	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	if err := h.srv.Shutdown(ctx); err != nil {
		t.Fatalf("Shutdown: %v", err)
	}

	h.ctrl.expectExact("BYE 1", lineTimeout)
	h.ctrl.expectEOF(lineTimeout)
	client.expectErr(proto.CodeShuttingDown)
	client.expectEOF(lineTimeout)
}

// The KEY must never appear in the logs; keyHash must.
func TestKeyNeverLogged(t *testing.T) {
	h := newHarness(t, nil)
	key := "VerySecret_Key-42"
	h.register(key, "srv-secret")
	client, joinID := h.connClient(key, "viewer")
	if got, _ := h.readJoin(); got != joinID {
		t.Fatalf("JOIN %q != %q", got, joinID)
	}
	h.openSlot(h.token, joinID)
	client.expectExact("MATCH 1 "+joinID, lineTimeout)
	client.close()
	waitFor(t, 2*time.Second, "tunnel released", func() bool { return h.stats().active == 0 })

	logs := h.logs.String()
	if strings.Contains(logs, key) {
		t.Fatalf("KEY leaked into logs:\n%s", logs)
	}
	if !strings.Contains(logs, proto.KeyHash(key)) {
		t.Fatalf("keyHash missing from logs:\n%s", logs)
	}
	for _, want := range []string{
		`"ts":`, `"level":"info"`, `"event":"session_open"`,
		`"session":"` + h.sid + `"`, `"role":"control"`, `"peer":"`,
	} {
		if !strings.Contains(logs, want) {
			t.Fatalf("log schema missing %s in:\n%s", want, logs)
		}
	}
}

// 20 clients pair concurrently on 20 independent sessions; -race must be quiet
// and every byte must arrive intact.
func TestConcurrentPairing20(t *testing.T) {
	h := newHarness(t, nil)
	const clients = 20

	errs := make(chan error, clients)
	var wg sync.WaitGroup
	for i := 0; i < clients; i++ {
		wg.Add(1)
		go func(i int) {
			defer wg.Done()
			if err := pairOnce(h.addr,
				fmt.Sprintf("conc-key-%04d", i),
				fmt.Sprintf("srv-%02d", i),
				fmt.Sprintf("viewer-%02d", i)); err != nil {
				errs <- fmt.Errorf("client %d: %w", i, err)
			}
		}(i)
	}
	wg.Wait()
	close(errs)
	failures := 0
	for err := range errs {
		failures++
		t.Error(err)
	}
	if failures != 0 {
		t.Fatalf("%d/%d concurrent clients failed", failures, clients)
	}

	waitFor(t, 15*time.Second, "registry empty after concurrent pairing", func() bool {
		st := h.stats()
		return st.sessions == 0 && st.conns == 0 && st.pending == 0 && st.active == 0
	})
}
