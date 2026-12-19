package relay

import (
	"bufio"
	"errors"
	"io"
	"net"
	"sync"
	"sync/atomic"
	"time"

	"rdp/relay/internal/proto"
)

// serveClient handles the CONN role: reserve pending, register the join, send
// WAIT + JOIN, wait for the slot, then MATCH and run the byte pump.
func (s *Server) serveClient(c net.Conn, br *bufio.Reader, msg proto.Message, peer string) {
	start := time.Now()
	keyHash := proto.KeyHash(msg.Key)

	if !s.pendingAdd() {
		s.reject(c, roleClient, peer, proto.E(proto.CodeLimit, "pending limit"), "keyHash", keyHash)
		return
	}
	sess := s.lookupSession(keyHash)
	if sess == nil {
		s.releasePending()
		if s.isClosing() {
			s.reject(c, roleClient, peer, proto.E(proto.CodeShuttingDown, "relay shutting down"), "keyHash", keyHash)
			return
		}
		// §4.3: no queueing, tell the client to back off and retry.
		s.reject(c, roleClient, peer, proto.E(proto.CodeNoServer, "no active control"), "keyHash", keyHash)
		return
	}

	// C1: a CONN carrying conn=<token> must present a valid relay-issued token.
	// An invalid token is rejected explicitly - never downgraded to a plain CONN.
	grantID := ""
	if msg.ConnToken != "" {
		askID, terr := s.tokenStore().Consume(msg.ConnToken, keyHash)
		if terr != nil {
			s.releasePending()
			s.reject(c, roleClient, peer, proto.E(proto.CodeBadSlot, "invalid conn token"),
				"keyHash", keyHash, "reason", terr.Error())
			return
		}
		grantID = askID
	}

	j, perr := sess.newJoin(msg.Name, c, br, peer)
	if perr != nil {
		s.releasePending()
		s.reject(c, roleClient, peer, perr, "keyHash", keyHash, "session", sess.id)
		return
	}

	// WAIT must reach the client before the join becomes visible (and long
	// before any MATCH).
	if err := writeLine(c, proto.EncodeWAIT(j.id, s.cfg.WaitSec()), writeTimeout); err != nil {
		s.releasePending()
		s.log.Debug("wait_write_failed", "session", sess.id, "join", j.id, "role", roleClient,
			"peer", peer, "keyHash", keyHash, "err", err.Error())
		return
	}
	if perr := sess.registerJoin(j); perr != nil {
		s.releasePending()
		s.reject(c, roleClient, peer, perr, "keyHash", keyHash, "session", sess.id, "join", j.id)
		return
	}
	// §4.2: tell the server to open a data slot.
	joinLine := proto.EncodeJOIN(j.id, msg.Name)
	if grantID != "" {
		joinLine = proto.EncodeJOINWithGrant(j.id, msg.Name, grantID)
	}
	if err := sess.send(joinLine); err != nil {
		s.log.Warn("join_write_failed", "session", sess.id, "join", j.id, "role", roleControl,
			"peer", sess.peer, "keyHash", keyHash, "err", err.Error())
		s.failJoin(sess, j, proto.CodeNoServer, "join_write_failed")
	}

	s.log.Info("client_wait", "session", sess.id, "join", j.id, "role", roleClient,
		"peer", peer, "client", msg.Name, "keyHash", keyHash,
		"wait_s", s.cfg.WaitSec(), "dur_ms", durMS(start))
	s.logGauge("client_wait")

	// Exactly one outcome: attached slot, or an error code.
	out := <-j.out
	if out.slot == nil {
		if !out.written {
			_ = writeLine(c, proto.EncodeERR(out.code), writeTimeout)
			s.log.Warn("client_aborted", "session", sess.id, "join", j.id, "role", roleClient,
				"peer", peer, "keyHash", keyHash, "code", int(out.code), "reason", "join_failed")
		}
		return
	}
	slot := out.slot
	// Ownership of the slot connection moved to this goroutine.
	s.untrack(slot.conn)

	if err := writeLine(c, proto.EncodeMATCH(j.id), writeTimeout); err != nil {
		s.log.Debug("match_write_failed", "session", sess.id, "join", j.id, "role", roleClient,
			"peer", peer, "err", err.Error())
		sess.dropActive()
		_ = slot.conn.Close()
		return
	}

	s.log.Info("pair", "session", sess.id, "join", j.id, "role", roleClient,
		"peer", peer, "slot_peer", slot.peer, "client", msg.Name, "keyHash", keyHash,
		"dur_ms", durMS(start))
	s.logGauge("pair")

	s.pump(sess, j, &slotConn{conn: c, br: br, peer: peer}, slot)
}

// serveSlot handles the SLOT role: validate token + joinID, acknowledge with
// "OK 1" and hand the raw socket to the waiting client goroutine.
func (s *Server) serveSlot(c net.Conn, br *bufio.Reader, msg proto.Message, peer string, st *connState) {
	start := time.Now()
	sess := s.lookupToken(msg.Token)
	if sess == nil {
		// §4.2: token mismatch or the control session is gone.
		s.reject(c, roleSlot, peer, proto.E(proto.CodeBadSlot, "unknown slot token"))
		return
	}
	if !proto.ValidJoinID(msg.JoinID) {
		// A malformed routing key cannot name any pending join. This is checked
		// after the token so a bad credential is always reported as 1004.
		s.reject(c, roleSlot, peer, proto.E(proto.CodeStaleJoin, "malformed join id"),
			"session", sess.id, "keyHash", sess.keyHash)
		return
	}
	if !sess.beginSlot() {
		s.reject(c, roleSlot, peer, proto.E(proto.CodeLimit, "slot handshake limit"), "session", sess.id)
		return
	}
	defer sess.endSlot()

	j, perr := sess.attach(msg.JoinID, peer)
	if perr != nil {
		s.reject(c, roleSlot, peer, perr, "session", sess.id, "join", msg.JoinID, "keyHash", sess.keyHash)
		return
	}

	// "OK 1" must precede any raw byte on this socket (§4.2).
	if err := writeLine(c, proto.EncodeSlotOK(), writeTimeout); err != nil {
		// Hand the connection over anyway: the pump observes the dead socket
		// on its first write and tears both sides down.
		s.log.Warn("slot_ok_write_failed", "session", sess.id, "join", j.id, "role", roleSlot,
			"peer", peer, "err", err.Error())
	}
	st.handedOff = true
	s.log.Info("pair", "session", sess.id, "join", j.id, "role", roleSlot,
		"peer", peer, "keyHash", sess.keyHash, "dur_ms", durMS(start))

	// Buffered, and this goroutine is the only sender: never blocks.
	j.out <- joinOutcome{slot: &slotConn{conn: c, br: br, peer: peer}}
}

// pump copies bytes in both directions until both sides are done. On the first
// EOF it half-closes the peer (SHUT_WR) and waits up to drainTimeout for the
// other direction, then closes both sockets (§10).
func (s *Server) pump(sess *session, j *join, client, slot *slotConn) {
	start := time.Now()
	_ = client.conn.SetDeadline(time.Time{})
	_ = slot.conn.SetDeadline(time.Time{})

	var c2s, s2c atomic.Int64
	first := make(chan struct{}, 2)
	var wg sync.WaitGroup
	wg.Add(2)

	copyDir := func(dst net.Conn, src *bufio.Reader, counter *atomic.Int64, dir string) {
		defer wg.Done()
		buf := make([]byte, 32*1024)
		n, err := io.CopyBuffer(dst, src, buf)
		counter.Store(n)
		// Signal EOF towards the peer without killing the other direction.
		halfCloseWrite(dst)
		if err != nil && !isBenignIOErr(err) {
			s.log.Debug("pump_dir_end", "session", sess.id, "join", j.id, "dir", dir, "err", err.Error())
		}
		first <- struct{}{}
	}

	go copyDir(slot.conn, client.br, &c2s, "c2s")
	go copyDir(client.conn, slot.br, &s2c, "s2c")

	<-first
	drainTimer := time.NewTimer(s.cfg.DrainTimeout.Std())
	select {
	case <-first:
		drainTimer.Stop()
	case <-drainTimer.C:
		s.log.Warn("drain_timeout", "session", sess.id, "join", j.id,
			"drain_ms", s.cfg.DrainTimeout.Std().Milliseconds())
	}

	_ = client.conn.Close()
	_ = slot.conn.Close()

	finished := make(chan struct{})
	go func() {
		wg.Wait()
		close(finished)
	}()
	select {
	case <-finished:
	case <-time.After(2 * time.Second):
		s.log.Warn("pump_stuck", "session", sess.id, "join", j.id)
	}

	sess.dropActive()
	s.log.Info("tunnel_end", "session", sess.id, "join", j.id, "role", roleClient,
		"peer", client.peer, "slot_peer", slot.peer, "keyHash", sess.keyHash,
		"dur_ms", durMS(start), "bytes_c2s", c2s.Load(), "bytes_s2c", s2c.Load())
	s.logGauge("tunnel_end")
}

// halfCloseWrite shuts down the write side of a TCP connection so the peer
// observes EOF while the reverse direction stays usable.
func halfCloseWrite(c net.Conn) {
	type closeWriter interface{ CloseWrite() error }
	if cw, ok := c.(closeWriter); ok {
		_ = cw.CloseWrite()
	}
}

// isBenignIOErr reports errors that are normal at tunnel teardown.
func isBenignIOErr(err error) bool {
	return err == nil ||
		errors.Is(err, net.ErrClosed) ||
		errors.Is(err, io.ErrClosedPipe)
}

