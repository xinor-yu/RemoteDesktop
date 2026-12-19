package relay

import (
	"bufio"
	"context"
	"crypto/subtle"
	"errors"
	"fmt"
	"log/slog"
	"net"
	"strings"
	"sync"
	"sync/atomic"
	"time"

	"rdp/relay/internal/config"
	"rdp/relay/internal/proto"
)

// ErrServerClosed is returned by Serve after Shutdown/Close.
var ErrServerClosed = errors.New("relay: server closed")

// Connection roles used in logs (PROTOCOL.md §12 role field).
const (
	rolePending = "pending"
	roleControl = "control"
	roleClient  = "client"
	roleSlot    = "slot"
)

// writeTimeout bounds every control/meta line the relay writes.
const writeTimeout = 2 * time.Second

// Server is a PROTO-1 relay. Create it with New, run it with Serve, stop it
// with Shutdown. It is safe for concurrent use.
type Server struct {
	cfg config.Config
	log *slog.Logger

	mu          sync.Mutex
	sessions    map[string]*session // keyHash -> active control session
	tokens      map[string]*session // slotToken -> session
	asks        *AskStore           // pending control requests (ASK)
	connTokens  *ConnTokenStore
	storeMu     sync.Mutex // guards the lazy creation of asks / connTokens
	janitorOnce sync.Once
	janitorStop chan struct{}
	conns       map[net.Conn]string // live connections (for shutdown)
	ln          net.Listener
	closing     bool

	pending atomic.Int32 // globally unpaired clients

	wg       sync.WaitGroup
	shutOnce sync.Once
	shutErr  error
}

// New validates cfg (filling zero values with PROTO-1 defaults) and returns a
// server. A nil logger discards nothing: it falls back to slog.Default().
func New(cfg config.Config, logger *slog.Logger) (*Server, error) {
	cfg.Normalize()
	if err := cfg.Validate(); err != nil {
		return nil, err
	}
	if logger == nil {
		logger = slog.Default()
	}
	if cfg.SlotAttachTimeout.Std() < cfg.ClientMatchTimeout.Std() {
		// Effective and advertised wait are capped by the slot deadline; make the
		// capping visible instead of leaving operators with a phantom budget.
		logger.Warn("wait_budget_capped",
			"slotAttachTimeout", cfg.SlotAttachTimeout.String(),
			"clientMatchTimeout", cfg.ClientMatchTimeout.String(),
			"advertised_wait_s", cfg.WaitSec())
	}
	return &Server{
		cfg:      cfg,
		log:      logger,
		sessions: make(map[string]*session),
		tokens:   make(map[string]*session),
		conns:    make(map[net.Conn]string),
	}, nil
}

// Config returns the effective configuration.
func (s *Server) Config() config.Config { return s.cfg }

// Serve accepts connections on ln until the listener fails or the server is
// shut down. It returns nil after a clean Shutdown.
func (s *Server) Serve(ln net.Listener) error {
	if ln == nil {
		return errors.New("relay: nil listener")
	}
	s.mu.Lock()
	if s.closing {
		s.mu.Unlock()
		_ = ln.Close()
		return ErrServerClosed
	}
	s.ln = ln
	s.mu.Unlock()

	s.log.Info("listening", "addr", ln.Addr().String(), "proto", proto.Version,
		"handshake_ms", s.cfg.HandshakeTimeout.Std().Milliseconds())

	for {
		c, err := ln.Accept()
		if err != nil {
			if s.isClosing() || errors.Is(err, net.ErrClosed) {
				return nil
			}
			var ne net.Error
			if errors.As(err, &ne) && ne.Timeout() {
				// Transient accept timeout (e.g. deadline from a wrapper).
				continue
			}
			return fmt.Errorf("relay: accept: %w", err)
		}
		if s.isClosing() {
			_ = c.Close()
			continue
		}
		s.track(c, rolePending)
		s.wg.Add(1)
		go func() {
			defer s.wg.Done()
			s.handleConn(c)
		}()
	}
}

// Shutdown stops accepting, sends BYE on every control channel, releases all
// sessions and connections, then waits for handlers until ctx expires.
func (s *Server) Shutdown(ctx context.Context) error {
	s.shutOnce.Do(func() {
		s.mu.Lock()
		s.closing = true
		s.stopJanitor()
		ln := s.ln
		sessions := make([]*session, 0, len(s.sessions))
		for _, sess := range s.sessions {
			sessions = append(sessions, sess)
		}
		s.mu.Unlock()

		if ln != nil {
			_ = ln.Close()
		}
		if len(sessions) > 0 {
			s.log.Info("shutting_down", "sessions", len(sessions), "pending", int(s.pending.Load()))
		}
		for _, sess := range sessions {
			// §10: Relay closing -> BYE to every control channel.
			if err := sess.send(proto.EncodeBYE()); err != nil {
				s.log.Debug("bye_write_failed", "session", sess.id, "role", roleControl,
					"peer", sess.peer, "keyHash", sess.keyHash, "err", err.Error())
			}
			sess.closeWith(proto.CodeShuttingDown, "relay_shutdown")
		}

		s.mu.Lock()
		conns := make([]net.Conn, 0, len(s.conns))
		for c := range s.conns {
			conns = append(conns, c)
		}
		s.mu.Unlock()
		for _, c := range conns {
			_ = c.Close()
		}
	})

	done := make(chan struct{})
	go func() {
		s.wg.Wait()
		close(done)
	}()
	select {
	case <-done:
		return nil
	case <-ctx.Done():
		return fmt.Errorf("relay: shutdown incomplete: %w", ctx.Err())
	}
}

// Close is Shutdown with a bounded background deadline.
func (s *Server) Close() error {
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	return s.Shutdown(ctx)
}

func (s *Server) isClosing() bool {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.closing
}

func (s *Server) track(c net.Conn, role string) {
	s.mu.Lock()
	s.conns[c] = role
	s.mu.Unlock()
}

func (s *Server) untrack(c net.Conn) {
	s.mu.Lock()
	delete(s.conns, c)
	s.mu.Unlock()
}

// connState tracks ownership of a connection across a goroutine handoff. A
// SLOT connection is handed to the waiting client goroutine, which then owns
// closing it.
type connState struct {
	handedOff bool
}

// handleConn reads the first handshake line and dispatches by role.
func (s *Server) handleConn(c net.Conn) {
	st := &connState{}
	defer func() {
		if st.handedOff {
			return
		}
		s.untrack(c)
		_ = c.Close()
	}()

	peer := peerString(c)
	if tc, ok := c.(*net.TCPConn); ok {
		_ = tc.SetNoDelay(true)
		_ = tc.SetKeepAlive(true)
		_ = tc.SetKeepAlivePeriod(30 * time.Second)
	}

	br := bufio.NewReaderSize(c, 8*1024)
	deadline := time.Now().Add(s.cfg.HandshakeTimeout.Std())
	_ = c.SetReadDeadline(deadline)
	// A TLS ClientHello on the plaintext listener is a configuration mismatch, not
	// a malformed PROTO-1 line. Detect it here so both sides name the real cause:
	// the relay used to report a generic 1002 "line framing" reject while the
	// client only saw "TLS handshake failed".
	if lead, perr := br.Peek(3); perr == nil && looksLikeTLSHandshake(lead) {
		s.log.Warn("handshake_tls_mismatch", "role", rolePending, "peer", peer,
			"peer_record", fmt.Sprintf("0x%02x%02x%02x", lead[0], lead[1], lead[2]),
			"hint", "peer sent a TLS ClientHello to a plaintext listener; start relayd with "+
				"-tls/-tls-auto, or reconfigure the peer to connect without TLS")
		// Still answer with the plaintext ERR line: the TLS peer sees a non-TLS
		// record and can report "peer sent non-TLS data" instead of a generic
		// alert or a bare connection reset.
		s.reject(c, rolePending, peer,
			proto.E(proto.CodeBadMessage, "tls clienthello on plaintext listener"),
			"tls_mismatch", true)
		return
	}
	line, err := proto.ReadLine(br, s.cfg.MaxLineBytes)
	if err != nil {
		switch {
		case errors.Is(err, proto.ErrLineTooLong), errors.Is(err, proto.ErrBadLineEnding):
			s.reject(c, rolePending, peer, proto.E(proto.CodeBadMessage, "line framing"))
		case isTimeout(err):
			s.reject(c, rolePending, peer, proto.E(proto.CodeTimeout, "handshake timeout"))
		default:
			s.log.Debug("handshake_read_failed", "role", rolePending, "peer", peer, "err", err.Error())
		}
		return
	}

	// Optional pre-shared token gate: "AUTH 1 <token>".
	// When AuthToken is configured, every connection MUST pass AUTH before REG/CONN/SLOT.
	lineStr := string(line)
	if strings.HasPrefix(lineStr, "AUTH ") || s.cfg.AuthToken != "" {
		fields := strings.Split(lineStr, " ")
		if len(fields) != 3 || fields[0] != "AUTH" || fields[1] != "1" {
			s.reject(c, rolePending, peer, proto.E(proto.CodeUnauthorized, "auth required"))
			return
		}
		if s.cfg.AuthToken != "" && subtle.ConstantTimeCompare([]byte(fields[2]), []byte(s.cfg.AuthToken)) != 1 {
			s.reject(c, rolePending, peer, proto.E(proto.CodeUnauthorized, "invalid auth token"))
			return
		}
		if werr := writeLine(c, []byte("AUTHOK 1\r\n"), writeTimeout); werr != nil {
			s.log.Debug("auth_ok_write_failed", "role", rolePending, "peer", peer, "err", werr.Error())
			return
		}
		_ = c.SetReadDeadline(deadline)
		line, err = proto.ReadLine(br, s.cfg.MaxLineBytes)
		if err != nil {
			switch {
			case errors.Is(err, proto.ErrLineTooLong), errors.Is(err, proto.ErrBadLineEnding):
				s.reject(c, rolePending, peer, proto.E(proto.CodeBadMessage, "line framing"))
			case isTimeout(err):
				s.reject(c, rolePending, peer, proto.E(proto.CodeTimeout, "handshake timeout"))
			default:
				s.log.Debug("handshake_read_failed", "role", rolePending, "peer", peer, "err", err.Error())
			}
			return
		}
	}
	_ = c.SetReadDeadline(time.Time{})

	msg, perr := proto.ParseHandshake(line)
	if perr != nil {
		s.reject(c, rolePending, peer, perr, "line_bytes", len(line)+2)
		return
	}

	switch msg.Kind {
	case proto.KindREG:
		s.serveControl(c, br, msg, peer)
	case proto.KindCONN:
		s.serveClient(c, br, msg, peer)
	case proto.KindSLOT:
		s.serveSlot(c, br, msg, peer, st)
	default:
		// ParseHandshake never returns other kinds.
		s.reject(c, rolePending, peer, proto.E(proto.CodeBadMessage, "unexpected kind"))
	}
}

// looksLikeTLSHandshake reports whether b starts with a TLS record header that
// can only be a ClientHello (content type 22, major version 3). PROTO-1 lines
// always start with an ASCII letter, so this can never misclassify them.
func looksLikeTLSHandshake(b []byte) bool {
	return len(b) >= 2 && b[0] == 0x16 && b[1] == 0x03
}

// reject writes ERR <code> and logs the rejection. It never logs the KEY.
func (s *Server) reject(c net.Conn, role, peer string, perr *proto.Error, extra ...any) {
	_ = writeLine(c, proto.EncodeERR(perr.Code), writeTimeout)
	attrs := []any{
		"code", int(perr.Code),
		"codeName", perr.Code.Text(),
		"role", role,
		"peer", peer,
		"reason", perr.Detail,
	}
	attrs = append(attrs, extra...)
	s.log.Warn("reject", attrs...)
}

// writeLine writes one protocol line with a write deadline.
func writeLine(c net.Conn, line []byte, timeout time.Duration) error {
	if timeout > 0 {
		if err := c.SetWriteDeadline(time.Now().Add(timeout)); err != nil {
			return err
		}
	}
	_, err := c.Write(line)
	if timeout > 0 {
		_ = c.SetWriteDeadline(time.Time{})
	}
	return err
}

func peerString(c net.Conn) string {
	if a := c.RemoteAddr(); a != nil {
		return a.String()
	}
	return "unknown"
}

func isTimeout(err error) bool {
	var ne net.Error
	return errors.As(err, &ne) && ne.Timeout()
}

// logGauge records the current registry sizes (PROTOCOL.md §12 gauge).
func (s *Server) logGauge(reason string) {
	if !s.log.Enabled(context.Background(), slog.LevelDebug) {
		return
	}
	s.mu.Lock()
	sessions := len(s.sessions)
	conns := len(s.conns)
	s.mu.Unlock()
	s.log.Debug("gauge", "why", reason, "sessions", sessions, "conns", conns, "pending", int(s.pending.Load()))
}

func durMS(since time.Time) int64 { return time.Since(since).Milliseconds() }
