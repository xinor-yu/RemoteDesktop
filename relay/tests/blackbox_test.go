// Package tests is the black-box integration suite for relayd: it only uses
// the exported relay API (relay.New / Serve / Shutdown) and real loopback TCP
// connections, exactly like an external consumer would.
package tests

import (
	"bufio"
	"bytes"
	"context"
	"crypto/rand"
	"io"
	"log/slog"
	"net"
	"strings"
	"testing"
	"time"

	"rdp/relay/internal/config"
	"rdp/relay/internal/obs"
	"rdp/relay/internal/proto"
	"rdp/relay/internal/relay"
)

type lineConn struct {
	t  *testing.T
	c  net.Conn
	br *bufio.Reader
}

func dial(t *testing.T, addr, name string) *lineConn {
	t.Helper()
	c, err := net.DialTimeout("tcp", addr, 5*time.Second)
	if err != nil {
		t.Fatalf("%s: dial %s: %v", name, addr, err)
	}
	t.Cleanup(func() { _ = c.Close() })
	return &lineConn{t: t, c: c, br: bufio.NewReaderSize(c, 64*1024)}
}

func (l *lineConn) send(line string) {
	l.t.Helper()
	if _, err := io.WriteString(l.c, line+"\r\n"); err != nil {
		l.t.Fatalf("write %q: %v", line, err)
	}
}

func (l *lineConn) readLine() string {
	l.t.Helper()
	_ = l.c.SetReadDeadline(time.Now().Add(5 * time.Second))
	line, err := l.br.ReadString('\n')
	if err != nil {
		l.t.Fatalf("read line: %v", err)
	}
	_ = l.c.SetReadDeadline(time.Time{})
	if !strings.HasSuffix(line, "\r\n") {
		l.t.Fatalf("line %q is not CRLF terminated", line)
	}
	return strings.TrimSuffix(line, "\r\n")
}

func (l *lineConn) write(b []byte) {
	l.t.Helper()
	if _, err := l.c.Write(b); err != nil {
		l.t.Fatalf("raw write: %v", err)
	}
}

func (l *lineConn) readN(n int) []byte {
	l.t.Helper()
	buf := make([]byte, n)
	_ = l.c.SetReadDeadline(time.Now().Add(20 * time.Second))
	if _, err := io.ReadFull(l.br, buf); err != nil {
		l.t.Fatalf("read %d raw bytes: %v", n, err)
	}
	_ = l.c.SetReadDeadline(time.Time{})
	return buf
}

// TestPublicAPIPairingAndShutdown drives the exported API end to end:
// REG -> CONN/WAIT/JOIN -> SLOT/OK/MATCH -> bidirectional bytes -> Shutdown/BYE 1.
func TestPublicAPIPairingAndShutdown(t *testing.T) {
	cfg := config.Default()
	cfg.HandshakeTimeout = config.Duration(2 * time.Second)
	cfg.ClientMatchTimeout = config.Duration(2 * time.Second)
	cfg.SlotAttachTimeout = config.Duration(1 * time.Second)
	cfg.ControlIdleTimeout = config.Duration(10 * time.Second)
	cfg.ControlPingPeriod = config.Duration(5 * time.Second)
	cfg.DrainTimeout = config.Duration(500 * time.Millisecond)

	srv, err := relay.New(cfg, obs.New(io.Discard, slog.LevelInfo))
	if err != nil {
		t.Fatalf("relay.New: %v", err)
	}
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatalf("listen: %v", err)
	}
	serveErr := make(chan error, 1)
	go func() { serveErr <- srv.Serve(ln) }()
	t.Cleanup(func() { _ = srv.Close() })
	addr := ln.Addr().String()

	// Control.
	ctrl := dial(t, addr, "control")
	ctrl.send("REG 1 blackbox-key-1 srv-blackbox")
	ok := ctrl.readLine()
	fields := strings.Fields(ok)
	if len(fields) != 5 || fields[0] != "OK" || fields[1] != "1" {
		t.Fatalf("REG reply = %q", ok)
	}
	if !proto.ValidSessionID(fields[2]) || !proto.ValidSlotToken(fields[3]) {
		t.Fatalf("REG identifiers invalid: %q", ok)
	}
	token := fields[3]

	// Client.
	client := dial(t, addr, "client")
	client.send("CONN 1 blackbox-key-1 viewer-blackbox")
	wait := client.readLine()
	waitFields := strings.Fields(wait)
	if len(waitFields) != 4 || waitFields[0] != "WAIT" || waitFields[1] != "1" {
		t.Fatalf("CONN reply = %q", wait)
	}
	joinID := waitFields[2]
	if got := ctrl.readLine(); got != "JOIN 1 "+joinID+" viewer-blackbox" {
		t.Fatalf("JOIN line = %q", got)
	}

	// Slot.
	slot := dial(t, addr, "slot")
	slot.send("SLOT 1 " + token + " " + joinID)
	if got := slot.readLine(); got != "OK 1" {
		t.Fatalf("SLOT ack = %q", got)
	}
	if got := client.readLine(); got != "MATCH 1 "+joinID {
		t.Fatalf("MATCH = %q", got)
	}

	// Byte transparency with an INVITE prelude in both directions.
	prelude := []byte("INVITE 1 9\r\nBLACKBOX!")
	up := append(prelude, random(t, 4096)...)
	down := random(t, 4096)
	slot.write(up)
	if got := client.readN(len(up)); !bytes.Equal(got, up) {
		t.Fatal("server->client bytes changed in transit")
	}
	client.write(down)
	if got := slot.readN(len(down)); !bytes.Equal(got, down) {
		t.Fatal("client->server bytes changed in transit")
	}

	// A second CONN for an unknown key must be refused with NO_SERVER.
	other := dial(t, addr, "other")
	other.send("CONN 1 blackbox-key-2 viewer-2")
	if got := other.readLine(); got != strings.TrimSuffix(string(proto.EncodeERR(proto.CodeNoServer)), "\r\n") {
		t.Fatalf("unknown key reply = %q", got)
	}

	// Graceful shutdown: BYE 1 on control, then EOF.
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	if err := srv.Shutdown(ctx); err != nil {
		t.Fatalf("Shutdown: %v", err)
	}
	if got := ctrl.readLine(); got != "BYE 1" {
		t.Fatalf("shutdown notice = %q, want BYE 1", got)
	}
	_ = ctrl.c.SetReadDeadline(time.Now().Add(5 * time.Second))
	if _, err := ctrl.br.ReadByte(); err == nil {
		t.Fatal("control still open after shutdown")
	}
	select {
	case err := <-serveErr:
		if err != nil {
			t.Fatalf("Serve returned %v", err)
		}
	case <-time.After(5 * time.Second):
		t.Fatal("Serve did not return after Shutdown")
	}
}

func random(t *testing.T, n int) []byte {
	t.Helper()
	b := make([]byte, n)
	if _, err := rand.Read(b); err != nil {
		t.Fatalf("rand: %v", err)
	}
	return b
}
