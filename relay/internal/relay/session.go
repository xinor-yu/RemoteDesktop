package relay

import (
	"bufio"
	"errors"
	"io"
	"net"
	"sync"
	"time"

	"rdp/relay/internal/proto"
)

// session is one registered Control channel (one KEY / one被控端).
//
// Lock order: Server.mu -> session.mu. Never the reverse. The ready flag is
// guarded by Server.mu (it is flipped once between registration and the OK
// write, and read by CONN lookups).
type session struct {
	srv     *Server
	id      string
	keyHash string // sha256(key) first 8 bytes, hex — never the KEY itself
	name    string
	token   string // session-scoped slotToken (PROTOCOL.md §3, v1.0.1)
	peer    string
	ctrl    net.Conn

	wmu sync.Mutex // serializes writes on ctrl (JOIN/PING/PONG/ERR/BYE)
	mu  sync.Mutex

	closed     bool
	superseded bool
	ready      bool // guarded by srv.mu
	joins      map[string]*join
	active     int // paired tunnels
	slots      int // concurrent SLOT handshakes (not yet OK'ed)
	created    time.Time

	done          chan struct{}
	closeOnce     sync.Once
	supersedeOnce sync.Once
}

// join is one waiting Client (CONN) that has been advertised to the server.
type join struct {
	id      string
	name    string
	peer    string
	conn    net.Conn
	br      *bufio.Reader
	created time.Time
	out     chan joinOutcome
	timer   *time.Timer

	// settled is guarded by session.mu; it makes the attach/timeout/close
	// paths mutually exclusive so the pending gauge and the client outcome
	// are exactly-once.
	settled bool
}

// slotConn is a Server data connection handed from the SLOT goroutine to the
// waiting Client goroutine.
type slotConn struct {
	conn net.Conn
	br   *bufio.Reader
	peer string
}

// joinOutcome is delivered exactly once: either an attached slot or an error
// code that the Client goroutine must report as ERR. written means the ERR line
// was already sent by the session teardown path (single-writer discipline).
type joinOutcome struct {
	slot    *slotConn
	code    proto.Code
	written bool
}

// send writes one line on the control channel. All control writes go through
// this method so lines are never interleaved.
func (sess *session) send(line []byte) error {
	sess.wmu.Lock()
	defer sess.wmu.Unlock()
	if err := sess.ctrl.SetWriteDeadline(time.Now().Add(writeTimeout)); err != nil {
		return err
	}
	_, err := sess.ctrl.Write(line)
	_ = sess.ctrl.SetWriteDeadline(time.Time{})
	return err
}

// registerSession installs sess in both indices and returns the previous
// session with the same keyHash (takeover, §4.1).
func (s *Server) registerSession(sess *session) (old *session) {
	s.mu.Lock()
	defer s.mu.Unlock()
	old = s.sessions[sess.keyHash]
	s.sessions[sess.keyHash] = sess
	s.tokens[sess.token] = sess
	if old != nil && old.token != sess.token {
		delete(s.tokens, old.token)
	}
	return old
}

// markReady publishes the session for CONN lookups. It is called only after
// OK has been written so a client can never be JOINed before the server knows
// its session.
func (s *Server) markReady(sess *session) {
	s.mu.Lock()
	sess.ready = true
	s.mu.Unlock()
}

// lookupSession returns the ready session for a keyHash, if any.
func (s *Server) lookupSession(keyHash string) *session {
	s.mu.Lock()
	defer s.mu.Unlock()
	sess := s.sessions[keyHash]
	if sess == nil || !sess.ready {
		return nil
	}
	return sess
}

// lookupToken returns the session owning a slotToken, if any.
func (s *Server) lookupToken(token string) *session {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.tokens[token]
}

// supersede tells the old control channel that a newer REG took the key
// (§4.1: ERR 1013 first, then close).
func (sess *session) supersede() {
	sess.supersedeOnce.Do(func() {
		sess.mu.Lock()
		sess.superseded = true
		sess.mu.Unlock()
		_ = sess.send(proto.EncodeERR(proto.CodeSuperseded))
		sess.closeWith(proto.CodeSuperseded, "superseded")
	})
}

// serveControl runs the lifetime of a Control connection: REG -> OK, then the
// control message loop, then cleanup.
func (s *Server) serveControl(c net.Conn, br *bufio.Reader, msg proto.Message, peer string) {
	start := time.Now()
	sid, err := proto.NewSessionID()
	if err != nil {
		s.reject(c, roleControl, peer, proto.E(proto.CodeShuttingDown, "session id generation failed"))
		return
	}
	token, err := proto.NewSlotToken()
	if err != nil {
		s.reject(c, roleControl, peer, proto.E(proto.CodeShuttingDown, "slot token generation failed"))
		return
	}

	sess := &session{
		srv:     s,
		id:      sid,
		keyHash: proto.KeyHash(msg.Key), // the only KEY derivative kept
		name:    msg.Name,
		token:   token,
		peer:    peer,
		ctrl:    c,
		joins:   make(map[string]*join),
		created: time.Now(),
		done:    make(chan struct{}),
	}

	old := s.registerSession(sess)
	if old != nil {
		// §4.1: supersede. Log before closing the old session.
		s.log.Info("session_superseded",
			"session", old.id, "new_session", sid, "keyHash", sess.keyHash,
			"role", roleControl, "peer", old.peer, "new_peer", peer,
			"dur_ms", durMS(old.created))
		old.supersede()
	}

	if err := sess.send(proto.EncodeOK(sid, token, s.cfg.TTLSec())); err != nil {
		sess.closeWith(proto.CodeShuttingDown, "ok_write_failed")
		s.log.Warn("register_failed", "session", sid, "keyHash", sess.keyHash,
			"role", roleControl, "peer", peer, "err", err.Error())
		return
	}
	s.markReady(sess)
	s.log.Info("session_open",
		"session", sid, "keyHash", sess.keyHash, "role", roleControl, "peer", peer,
		"server", msg.Name, "ttl_s", s.cfg.TTLSec(), "dur_ms", durMS(start))
	s.logGauge("session_open")

	s.wg.Add(1)
	go func() {
		defer s.wg.Done()
		s.pingLoop(sess)
	}()

	code, reason := s.controlLoop(sess, br)
	sess.closeWith(code, reason)
}

// pingLoop sends PING on the control channel until the session ends. The
// server is expected to answer PONG (PROTOCOL.md §5).
func (s *Server) pingLoop(sess *session) {
	ticker := time.NewTicker(s.cfg.ControlPingPeriod.Std())
	defer ticker.Stop()
	for {
		select {
		case <-sess.done:
			return
		case <-ticker.C:
			if err := sess.send(proto.EncodePING()); err != nil {
				s.log.Debug("ping_write_failed", "session", sess.id, "role", roleControl,
					"peer", sess.peer, "keyHash", sess.keyHash, "err", err.Error())
				sess.closeWith(proto.CodeNoServer, "ping_write_failed")
				return
			}
			s.log.Debug("ping_sent", "session", sess.id, "role", roleControl,
				"peer", sess.peer, "keyHash", sess.keyHash)
		}
	}
}

// controlLoop reads control lines until the peer closes, idles out or
// misbehaves. It returns the code/reason to use for session cleanup.
func (s *Server) controlLoop(sess *session, br *bufio.Reader) (proto.Code, string) {
	for {
		_ = sess.ctrl.SetReadDeadline(time.Now().Add(s.cfg.ControlIdleTimeout.Std()))
		line, err := proto.ReadLine(br, s.cfg.MaxLineBytes)
		if err != nil {
			switch {
			case errors.Is(err, proto.ErrLineTooLong), errors.Is(err, proto.ErrBadLineEnding):
				_ = sess.send(proto.EncodeERR(proto.CodeBadMessage))
				return proto.CodeBadMessage, "bad_message"
			case isTimeout(err):
				// §9 controlIdleTimeout: no message within ttl.
				_ = sess.send(proto.EncodeERR(proto.CodeTimeout))
				return proto.CodeTimeout, "control_idle_timeout"
			case errors.Is(err, io.EOF), errors.Is(err, net.ErrClosed):
				return proto.CodeNoServer, "control_closed"
			default:
				return proto.CodeNoServer, "control_read_error"
			}
		}

		if s.handleAskLine(sess, string(line)) {
			continue
		}

		msg, perr := proto.ParseControl(line)
		if perr != nil {
			_ = sess.send(proto.EncodeERR(perr.Code))
			return perr.Code, "bad_control_line"
		}
		switch msg.Kind {
		case proto.KindPING:
			if err := sess.send(proto.EncodePONG()); err != nil {
				return proto.CodeNoServer, "pong_write_failed"
			}
		case proto.KindPONG:
			// The read deadline refresh is the liveness signal.
		case proto.KindBYE:
			return proto.CodeNoServer, "server_bye"
		default:
			// §5: unknown control messages are ignored, debug logged.
			s.log.Debug("control_unknown", "session", sess.id, "role", roleControl,
				"peer", sess.peer, "keyHash", sess.keyHash, "line_bytes", msg.LineLen)
		}
	}
}

// newJoin creates a waiting client. The caller has already reserved one
// pending slot; registerJoin publishes it after WAIT has been written, so the
// session teardown path is the only other writer on the client socket.
func (sess *session) newJoin(name string, c net.Conn, br *bufio.Reader, peer string) (*join, *proto.Error) {
	id, err := proto.NewJoinID()
	if err != nil {
		return nil, proto.E(proto.CodeShuttingDown, "join id generation failed")
	}
	sess.mu.Lock()
	defer sess.mu.Unlock()
	if sess.closed || sess.superseded {
		return nil, proto.E(proto.CodeNoServer, "session closed")
	}
	if len(sess.joins)+sess.active >= sess.srv.cfg.MaxClientsPerSession {
		return nil, proto.E(proto.CodeLimit, "client limit per session")
	}
	return &join{
		id:      id,
		name:    name,
		peer:    peer,
		conn:    c,
		br:      br,
		created: time.Now(),
		out:     make(chan joinOutcome, 1),
	}, nil
}

// registerJoin publishes j and arms the slot-attach timer. The entry is
// visible before the timer can fire, so a fast SLOT is never missed.
func (sess *session) registerJoin(j *join) *proto.Error {
	sess.mu.Lock()
	defer sess.mu.Unlock()
	if sess.closed || sess.superseded {
		return proto.E(proto.CodeNoServer, "session closed")
	}
	if len(sess.joins)+sess.active >= sess.srv.cfg.MaxClientsPerSession {
		return proto.E(proto.CodeLimit, "client limit per session")
	}
	sess.joins[j.id] = j
	j.timer = time.AfterFunc(sess.srv.cfg.SlotAttachTimeout.Std(), func() {
		sess.srv.timeoutJoin(sess, j)
	})
	return nil
}

// timeoutJoin expires a waiting client (ERR 1008) exactly once.
func (s *Server) timeoutJoin(sess *session, j *join) {
	if !sess.settleJoin(j, proto.CodeTimeout) {
		return
	}
	s.releasePending()
	j.out <- joinOutcome{code: proto.CodeTimeout}
	s.log.Warn("client_timeout", "session", sess.id, "join", j.id, "role", roleClient,
		"peer", j.peer, "keyHash", sess.keyHash, "dur_ms", durMS(j.created))
}

// failJoin aborts a waiting client with a specific code exactly once.
func (s *Server) failJoin(sess *session, j *join, code proto.Code, reason string) {
	if !sess.settleJoin(j, code) {
		return
	}
	s.releasePending()
	j.out <- joinOutcome{code: code}
	s.log.Warn("client_aborted", "session", sess.id, "join", j.id, "role", roleClient,
		"peer", j.peer, "keyHash", sess.keyHash, "code", int(code), "reason", reason)
}

// settleJoin removes j from the waiting map and marks it settled. It reports
// whether this caller won the race.
func (sess *session) settleJoin(j *join, code proto.Code) bool {
	sess.mu.Lock()
	defer sess.mu.Unlock()
	if j.settled {
		return false
	}
	j.settled = true
	delete(sess.joins, j.id)
	if j.timer != nil {
		j.timer.Stop()
	}
	return true
}

// beginSlot reserves one concurrent SLOT handshake for the session.
func (sess *session) beginSlot() bool {
	sess.mu.Lock()
	defer sess.mu.Unlock()
	if sess.closed || sess.superseded {
		return false
	}
	if sess.slots >= sess.srv.cfg.MaxSlotsPerSession {
		return false
	}
	sess.slots++
	return true
}

func (sess *session) endSlot() {
	sess.mu.Lock()
	if sess.slots > 0 {
		sess.slots--
	}
	sess.mu.Unlock()
}

// attach binds a SLOT connection to a waiting join. It reports the join to
// deliver the outcome to, or a protocol error for the slot connection.
// The (slotToken, joinID) pair is consumed here: a second SLOT for the same
// joinID finds no entry and gets STALE_JOIN (PROTOCOL.md §3 v1.0.1).
func (sess *session) attach(joinID string, peer string) (*join, *proto.Error) {
	sess.mu.Lock()
	if sess.closed || sess.superseded {
		sess.mu.Unlock()
		return nil, proto.E(proto.CodeBadSlot, "session closed")
	}
	j := sess.joins[joinID]
	if j == nil || j.settled {
		sess.mu.Unlock()
		return nil, proto.E(proto.CodeStaleJoin, "unknown or expired join")
	}
	j.settled = true
	delete(sess.joins, joinID)
	sess.active++
	if j.timer != nil {
		j.timer.Stop()
	}
	sess.mu.Unlock()

	sess.srv.releasePending()
	return j, nil
}

func (sess *session) dropActive() {
	sess.mu.Lock()
	if sess.active > 0 {
		sess.active--
	}
	sess.mu.Unlock()
}

// closeWith releases the session exactly once: it fails every waiting client
// with code, removes both indices, stops the ping loop and closes the control
// connection. Paired data tunnels are intentionally left running (§10).
func (sess *session) closeWith(code proto.Code, reason string) {
	sess.closeOnce.Do(func() {
		srv := sess.srv

		sess.mu.Lock()
		sess.closed = true
		fails := make([]*join, 0, len(sess.joins))
		for id, j := range sess.joins {
			if j.settled {
				continue
			}
			j.settled = true
			delete(sess.joins, id)
			fails = append(fails, j)
		}
		sess.mu.Unlock()

		for _, j := range fails {
			srv.releasePending()
			if j.timer != nil {
				j.timer.Stop()
			}
			// The teardown path owns the ERR write for still-waiting clients:
			// the handler is blocked on j.out, so this is the only writer and
			// the reason reaches the client even when sockets are closed next.
			_ = writeLine(j.conn, proto.EncodeERR(code), writeTimeout)
			j.out <- joinOutcome{code: code, written: true}
			srv.log.Info("client_aborted", "session", sess.id, "join", j.id, "role", roleClient,
				"peer", j.peer, "keyHash", sess.keyHash, "code", int(code), "reason", reason)
		}

		srv.mu.Lock()
		if srv.sessions[sess.keyHash] == sess {
			delete(srv.sessions, sess.keyHash)
		}
		if srv.tokens[sess.token] == sess {
			delete(srv.tokens, sess.token)
		}
		srv.mu.Unlock()

		// Lifecycle cleanup: drop pending asks and unused tokens for this
		// key, notifying whichever peer is still connected.
		srv.cleanupAsksFor(sess.keyHash)

		close(sess.done)
		_ = sess.ctrl.Close()
		srv.log.Info("session_close",
			"session", sess.id, "keyHash", sess.keyHash, "role", roleControl,
			"peer", sess.peer, "server", sess.name, "reason", reason,
			"code", int(code), "codeName", code.Text(), "dur_ms", durMS(sess.created))
		srv.logGauge("session_close")
	})
}

// pendingAdd reserves one global pending-client slot (ERR 1010 beyond the cap).
func (s *Server) pendingAdd() bool {
	for {
		n := s.pending.Load()
		if int(n) >= s.cfg.MaxPendingClients {
			return false
		}
		if s.pending.CompareAndSwap(n, n+1) {
			return true
		}
	}
}

func (s *Server) releasePending() {
	if n := s.pending.Add(-1); n < 0 {
		// Defensive: never let the gauge go negative.
		s.pending.Store(0)
	}
}



