package relay

import (
	"bufio"
	"bytes"
	"crypto/rand"
	"errors"
	"fmt"
	"io"
	"log/slog"
	"net"
	"strings"
	"sync"
	"testing"
	"time"

	"rdp/relay/internal/config"
	"rdp/relay/internal/obs"
	"rdp/relay/internal/proto"
)

const (
	// lineTimeout bounds every handshake line assertion.
	lineTimeout = 5 * time.Second
	// dataTimeout bounds raw tunnel reads (64 KiB payloads).
	dataTimeout = 30 * time.Second
)

// syncBuffer is a concurrency-safe log sink (handlers log from many
// goroutines).
type syncBuffer struct {
	mu sync.Mutex
	b  bytes.Buffer
}

func (s *syncBuffer) Write(p []byte) (int, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.b.Write(p)
}

func (s *syncBuffer) String() string {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.b.String()
}

// harness runs a real relay on a loopback TCP listener.
type harness struct {
	t    *testing.T
	srv  *Server
	addr string
	logs *syncBuffer

	ctrl  *conn
	sid   string
	token string
}

// newHarness starts a relay with test-friendly (but still real) timeouts. A
// mutate callback can override anything before the server starts.
func newHarness(t *testing.T, mutate func(*config.Config)) *harness {
	t.Helper()
	cfg := config.Default()
	cfg.Listen = "127.0.0.1:0" // unused: the test supplies its own listener
	cfg.HandshakeTimeout = config.Duration(2 * time.Second)
	cfg.ClientMatchTimeout = config.Duration(2 * time.Second)
	cfg.SlotAttachTimeout = config.Duration(1 * time.Second)
	cfg.ControlIdleTimeout = config.Duration(10 * time.Second)
	cfg.ControlPingPeriod = config.Duration(5 * time.Second)
	cfg.DrainTimeout = config.Duration(500 * time.Millisecond)
	if mutate != nil {
		mutate(&cfg)
	}

	logs := &syncBuffer{}
	srv, err := New(cfg, obs.New(logs, slog.LevelDebug))
	if err != nil {
		t.Fatalf("New: %v", err)
	}
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatalf("listen: %v", err)
	}
	serveErr := make(chan error, 1)
	go func() { serveErr <- srv.Serve(ln) }()
	t.Cleanup(func() {
		_ = srv.Close()
		if err := <-serveErr; err != nil {
			t.Errorf("Serve returned %v", err)
		}
	})
	return &harness{t: t, srv: srv, addr: ln.Addr().String(), logs: logs}
}

// sendLine writes one handshake line (CRLF appended by the caller's string).
func (h *harness) register(key, name string) (sid, token string) {
	h.t.Helper()
	h.ctrl = h.dial("control")
	h.ctrl.send("REG 1 " + key + " " + name)
	line := h.ctrl.mustLine(lineTimeout)
	fields := strings.Fields(line)
	if len(fields) != 5 || fields[0] != "OK" || fields[1] != "1" {
		h.t.Fatalf("REG reply = %q, want OK 1 <sessionID> <slotToken> <ttlSec>", line)
	}
	h.sid, h.token = fields[2], fields[3]
	if !proto.ValidSessionID(h.sid) {
		h.t.Fatalf("sessionID %q is not 16 lowercase hex chars", h.sid)
	}
	if !proto.ValidSlotToken(h.token) {
		h.t.Fatalf("slotToken %q is not 32 lowercase hex chars", h.token)
	}
	if fields[4] != fmt.Sprint(h.srv.Config().TTLSec()) {
		h.t.Fatalf("ttlSec = %q, want %d", fields[4], h.srv.Config().TTLSec())
	}
	return h.sid, h.token
}

// connClient sends CONN and returns the WAIT joinID.
func (h *harness) connClient(key, name string) (*conn, string) {
	h.t.Helper()
	c := h.dial("client-" + name)
	c.send("CONN 1 " + key + " " + name)
	line := c.mustLine(lineTimeout)
	fields := strings.Fields(line)
	if len(fields) != 4 || fields[0] != "WAIT" || fields[1] != "1" {
		h.t.Fatalf("CONN reply = %q, want WAIT 1 <joinID> <waitTimeoutSec>", line)
	}
	if !proto.ValidJoinID(fields[2]) {
		h.t.Fatalf("joinID %q is not 16 lowercase hex chars", fields[2])
	}
	if fields[3] != fmt.Sprint(h.srv.Config().WaitSec()) {
		h.t.Fatalf("waitTimeoutSec = %q, want %d", fields[3], h.srv.Config().WaitSec())
	}
	return c, fields[2]
}

// readJoin consumes one JOIN line from the control channel.
func (h *harness) readJoin() (joinID, clientName string) {
	h.t.Helper()
	line := h.ctrl.expectPrefix("JOIN 1 ", lineTimeout)
	fields := strings.Fields(line)
	if len(fields) != 4 {
		h.t.Fatalf("JOIN line = %q, want JOIN 1 <joinID> <clientName>", line)
	}
	return fields[2], fields[3]
}

// openSlot opens a SLOT connection and asserts "OK 1".
func (h *harness) openSlot(token, joinID string) *conn {
	h.t.Helper()
	c := h.dial("slot")
	c.send("SLOT 1 " + token + " " + joinID)
	c.expectExact("OK 1", lineTimeout)
	return c
}

// pair runs CONN -> JOIN -> SLOT -> MATCH and returns both data connections.
func (h *harness) pair(key, clientName string) (client, slot *conn, joinID string) {
	h.t.Helper()
	client, joinID = h.connClient(key, clientName)
	if got, _ := h.readJoin(); got != joinID {
		h.t.Fatalf("JOIN %q does not match WAIT joinID %q", got, joinID)
	}
	slot = h.openSlot(h.token, joinID)
	client.expectExact("MATCH 1 "+joinID, lineTimeout)
	return client, slot, joinID
}

func (h *harness) dial(name string) *conn {
	h.t.Helper()
	c, err := net.DialTimeout("tcp", h.addr, lineTimeout)
	if err != nil {
		h.t.Fatalf("%s: dial %s: %v", name, h.addr, err)
	}
	h.t.Cleanup(func() { _ = c.Close() })
	return &conn{t: h.t, name: name, c: c, br: bufio.NewReaderSize(c, 64*1024)}
}

// stats is a snapshot of the relay registry for leak assertions.
type stats struct {
	sessions int
	conns    int
	pending  int
	active   int
	joins    int
}

func (h *harness) stats() stats {
	h.srv.mu.Lock()
	defer h.srv.mu.Unlock()
	st := stats{sessions: len(h.srv.sessions), conns: len(h.srv.conns), pending: int(h.srv.pending.Load())}
	for _, sess := range h.srv.sessions {
		sess.mu.Lock()
		st.active += sess.active
		st.joins += len(sess.joins)
		sess.mu.Unlock()
	}
	return st
}

func waitFor(t *testing.T, timeout time.Duration, what string, cond func() bool) {
	t.Helper()
	deadline := time.Now().Add(timeout)
	for {
		if cond() {
			return
		}
		if time.Now().After(deadline) {
			t.Fatalf("timed out after %s waiting for %s", timeout, what)
		}
		time.Sleep(5 * time.Millisecond)
	}
}

// conn is a test client with line and raw helpers.
type conn struct {
	t    *testing.T
	name string
	c    net.Conn
	br   *bufio.Reader
}

// send writes one handshake line, appending CRLF when the caller omitted it.
func (c *conn) send(line string) {
	c.t.Helper()
	if err := c.trySend(line); err != nil {
		c.t.Fatalf("%s: write %q: %v", c.name, line, err)
	}
}

func (c *conn) trySend(line string) error {
	if !strings.HasSuffix(line, "\r\n") {
		line += "\r\n"
	}
	_ = c.c.SetWriteDeadline(time.Now().Add(lineTimeout))
	_, err := io.WriteString(c.c, line)
	_ = c.c.SetWriteDeadline(time.Time{})
	return err
}

func (c *conn) readLine(timeout time.Duration) (string, error) {
	if timeout > 0 {
		_ = c.c.SetReadDeadline(time.Now().Add(timeout))
	}
	line, err := c.br.ReadString('\n')
	if err != nil {
		return "", err
	}
	_ = c.c.SetReadDeadline(time.Time{})
	if !strings.HasSuffix(line, "\r\n") {
		return "", fmt.Errorf("%s: line %q is not CRLF terminated", c.name, line)
	}
	return strings.TrimSuffix(line, "\r\n"), nil
}

func (c *conn) mustLine(timeout time.Duration) string {
	c.t.Helper()
	line, err := c.readLine(timeout)
	if err != nil {
		c.t.Fatalf("%s: read line: %v", c.name, err)
	}
	return line
}

func (c *conn) expectPrefix(prefix string, timeout time.Duration) string {
	c.t.Helper()
	// Keepalive PING/PONG frames are an independent control-channel heartbeat and
	// may interleave with any assertion (especially on a loaded machine). Skip
	// them, but keep the request bounded so a missing message still fails fast.
	deadline := time.Now().Add(timeout)
	for {
		left := time.Until(deadline)
		if left <= 0 {
			c.t.Fatalf("%s: timed out waiting for prefix %q after %s", c.name, prefix, timeout)
		}
		line := c.mustLine(left)
		if line == "PING 1" || line == "PONG 1" {
			continue
		}
		if !strings.HasPrefix(line, prefix) {
			c.t.Fatalf("%s: got %q, want prefix %q", c.name, line, prefix)
		}
		return line
	}
}

func (c *conn) expectExact(want string, timeout time.Duration) {
	c.t.Helper()
	if got := c.mustLine(timeout); got != want {
		c.t.Fatalf("%s: got %q, want %q", c.name, got, want)
	}
}

// expectErr asserts the exact PROTO-1 error line for code.
func (c *conn) expectErr(code proto.Code) {
	c.t.Helper()
	want := strings.TrimSuffix(string(proto.EncodeERR(code)), "\r\n")
	got := c.mustLine(lineTimeout)
	if got != want {
		c.t.Fatalf("%s: got %q, want %q", c.name, got, want)
	}
}

func (c *conn) expectEOF(timeout time.Duration) {
	c.t.Helper()
	_ = c.c.SetReadDeadline(time.Now().Add(timeout))
	_, err := c.br.ReadByte()
	if err == nil {
		c.t.Fatalf("%s: expected EOF, got another byte", c.name)
	}
	if errors.Is(err, io.EOF) || errors.Is(err, net.ErrClosed) {
		return
	}
	msg := strings.ToLower(err.Error())
	if strings.Contains(msg, "reset") || strings.Contains(msg, "closed") || strings.Contains(msg, "aborted") {
		return
	}
	c.t.Fatalf("%s: expected EOF, got %v", c.name, err)
}

func (c *conn) writeRaw(b []byte) {
	c.t.Helper()
	if err := c.tryWriteRaw(b); err != nil {
		c.t.Fatalf("%s: raw write %d bytes: %v", c.name, len(b), err)
	}
}

func (c *conn) tryWriteRaw(b []byte) error {
	_ = c.c.SetWriteDeadline(time.Now().Add(dataTimeout))
	_, err := c.c.Write(b)
	_ = c.c.SetWriteDeadline(time.Time{})
	return err
}

func (c *conn) readN(n int) []byte {
	c.t.Helper()
	buf := make([]byte, n)
	_ = c.c.SetReadDeadline(time.Now().Add(dataTimeout))
	if _, err := io.ReadFull(c.br, buf); err != nil {
		c.t.Fatalf("%s: read %d raw bytes: %v", c.name, n, err)
	}
	_ = c.c.SetReadDeadline(time.Time{})
	return buf
}

// expectNoExtra asserts that no further byte arrives within timeout. It is the
// per-tunnel cross-talk check: a tunnel must never receive foreign bytes.
func (c *conn) expectNoExtra(timeout time.Duration) {
	c.t.Helper()
	_ = c.c.SetReadDeadline(time.Now().Add(timeout))
	b, err := c.br.ReadByte()
	_ = c.c.SetReadDeadline(time.Time{})
	if err == nil {
		c.t.Fatalf("%s: received unexpected extra byte %q", c.name, b)
	}
	if !isTimeout(err) {
		c.t.Fatalf("%s: expected a silent tunnel, got %v", c.name, err)
	}
}

func (c *conn) close() { _ = c.c.Close() }

func randomBytes(t *testing.T, n int) []byte {
	t.Helper()
	b := make([]byte, n)
	if _, err := rand.Read(b); err != nil {
		t.Fatalf("rand: %v", err)
	}
	return b
}

// ---- concurrency-safe mini client used by parallel tests ----

type rawClient struct {
	c  net.Conn
	br *bufio.Reader
}

func dialRaw(addr string) (*rawClient, error) {
	c, err := net.DialTimeout("tcp", addr, lineTimeout)
	if err != nil {
		return nil, err
	}
	return &rawClient{c: c, br: bufio.NewReaderSize(c, 64*1024)}, nil
}

func (r *rawClient) close() { _ = r.c.Close() }

func (r *rawClient) send(line string) error {
	if !strings.HasSuffix(line, "\r\n") {
		line += "\r\n"
	}
	_ = r.c.SetWriteDeadline(time.Now().Add(dataTimeout))
	_, err := io.WriteString(r.c, line)
	_ = r.c.SetWriteDeadline(time.Time{})
	return err
}

func (r *rawClient) line() (string, error) {
	_ = r.c.SetReadDeadline(time.Now().Add(lineTimeout))
	line, err := r.br.ReadString('\n')
	if err != nil {
		return "", err
	}
	_ = r.c.SetReadDeadline(time.Time{})
	if !strings.HasSuffix(line, "\r\n") {
		return "", fmt.Errorf("line %q is not CRLF terminated", line)
	}
	return strings.TrimSuffix(line, "\r\n"), nil
}

func (r *rawClient) writeRaw(b []byte) error {
	_ = r.c.SetWriteDeadline(time.Now().Add(dataTimeout))
	_, err := r.c.Write(b)
	_ = r.c.SetWriteDeadline(time.Time{})
	return err
}

func (r *rawClient) readN(n int) ([]byte, error) {
	buf := make([]byte, n)
	_ = r.c.SetReadDeadline(time.Now().Add(dataTimeout))
	if _, err := io.ReadFull(r.br, buf); err != nil {
		return nil, err
	}
	_ = r.c.SetReadDeadline(time.Time{})
	return buf, nil
}

// pairOnce runs a complete REG/CONN/SLOT/MATCH handshake and echoes a payload
// in both directions. It is safe to call from parallel goroutines and never
// touches *testing.T.
func pairOnce(addr, key, srvName, cliName string) error {
	ctrl, err := dialRaw(addr)
	if err != nil {
		return fmt.Errorf("control dial: %w", err)
	}
	defer ctrl.close()
	if err := ctrl.send("REG 1 " + key + " " + srvName + "\r\n"); err != nil {
		return fmt.Errorf("REG: %w", err)
	}
	okLine, err := ctrl.line()
	if err != nil {
		return fmt.Errorf("REG reply: %w", err)
	}
	okFields := strings.Fields(okLine)
	if len(okFields) != 5 || okFields[0] != "OK" {
		return fmt.Errorf("REG reply = %q", okLine)
	}
	token := okFields[3]

	client, err := dialRaw(addr)
	if err != nil {
		return fmt.Errorf("client dial: %w", err)
	}
	defer client.close()
	if err := client.send("CONN 1 " + key + " " + cliName + "\r\n"); err != nil {
		return fmt.Errorf("CONN: %w", err)
	}
	waitLine, err := client.line()
	if err != nil {
		return fmt.Errorf("CONN reply: %w", err)
	}
	waitFields := strings.Fields(waitLine)
	if len(waitFields) != 4 || waitFields[0] != "WAIT" {
		return fmt.Errorf("CONN reply = %q", waitLine)
	}
	joinID := waitFields[2]

	joinLine, err := ctrl.line()
	if err != nil {
		return fmt.Errorf("JOIN: %w", err)
	}
	if joinLine != "JOIN 1 "+joinID+" "+cliName {
		return fmt.Errorf("JOIN line = %q, want JOIN 1 %s %s", joinLine, joinID, cliName)
	}

	slot, err := dialRaw(addr)
	if err != nil {
		return fmt.Errorf("slot dial: %w", err)
	}
	defer slot.close()
	if err := slot.send("SLOT 1 " + token + " " + joinID + "\r\n"); err != nil {
		return fmt.Errorf("SLOT: %w", err)
	}
	if line, err := slot.line(); err != nil || line != "OK 1" {
		return fmt.Errorf("SLOT reply = %q, err=%v", line, err)
	}
	if line, err := client.line(); err != nil || line != "MATCH 1 "+joinID {
		return fmt.Errorf("client MATCH = %q, err=%v", line, err)
	}

	up := make([]byte, 8*1024)
	down := make([]byte, 8*1024)
	if _, err := rand.Read(up); err != nil {
		return err
	}
	if _, err := rand.Read(down); err != nil {
		return err
	}
	errCh := make(chan error, 1)
	go func() { errCh <- slot.writeRaw(up) }()
	if err := client.writeRaw(down); err != nil {
		return fmt.Errorf("client write: %w", err)
	}
	gotDown, err := slot.readN(len(down))
	if err != nil || !bytes.Equal(gotDown, down) {
		return fmt.Errorf("slot received corrupted bytes (err=%v)", err)
	}
	if err := <-errCh; err != nil {
		return fmt.Errorf("slot write: %w", err)
	}
	gotUp, err := client.readN(len(up))
	if err != nil || !bytes.Equal(gotUp, up) {
		return fmt.Errorf("client received corrupted bytes (err=%v)", err)
	}
	return nil
}
