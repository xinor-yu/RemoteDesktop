package relay

import (
	"bufio"
	"crypto/sha256"
	"crypto/tls"
	"encoding/hex"
	"net"
	"strings"
	"testing"
	"time"

	"rdp/relay/internal/config"
)

func TestTLSAndAuthToken(t *testing.T) {
	cfg := config.Default()
	cfg.Listen = "127.0.0.1:0"
	cfg.AuthToken = "secret-test-token-42"
	cfg.TLSAutoSelfSigned = true

	tlsCfg, fp, err := BuildTLSConfig(cfg)
	if err != nil {
		t.Fatalf("BuildTLSConfig: %v", err)
	}
	if tlsCfg == nil || len(fp) != 64 {
		t.Fatalf("expected valid tls config and 64-hex fingerprint, got fp=%q", fp)
	}

	rawLn, err := net.Listen("tcp", cfg.Listen)
	if err != nil {
		t.Fatalf("listen: %v", err)
	}
	ln := tls.NewListener(rawLn, tlsCfg)

	srv, err := New(cfg, nil)
	if err != nil {
		t.Fatalf("New: %v", err)
	}
	go func() { _ = srv.Serve(ln) }()
	defer func() { _ = srv.Close() }()

	dialTLS := func() (*tls.Conn, *bufio.Reader) {
		c, err := tls.DialWithDialer(&net.Dialer{Timeout: 3 * time.Second}, "tcp", ln.Addr().String(), &tls.Config{
			InsecureSkipVerify: true,
		})
		if err != nil {
			t.Fatalf("tls.Dial: %v", err)
		}
		state := c.ConnectionState()
		if len(state.PeerCertificates) == 0 {
			t.Fatalf("no peer cert")
		}
		got := sha256.Sum256(state.PeerCertificates[0].Raw)
		if hex.EncodeToString(got[:]) != fp {
			t.Fatalf("fingerprint mismatch: got %x want %s", got, fp)
		}
		return c, bufio.NewReader(c)
	}

	// 1. Missing AUTH -> ERR 1 1007 UNAUTHORIZED
	c1, r1 := dialTLS()
	_, _ = c1.Write([]byte("REG 1 TESTDEVICE1 hostA\r\n"))
	line, err := r1.ReadString('\n')
	if err != nil || !strings.HasPrefix(line, "ERR 1 1007 ") {
		t.Fatalf("missing auth: got %q err=%v", line, err)
	}
	_ = c1.Close()

	// 2. Wrong AUTH -> ERR 1 1007 UNAUTHORIZED
	c2, r2 := dialTLS()
	_, _ = c2.Write([]byte("AUTH 1 wrong-token\r\n"))
	line, err = r2.ReadString('\n')
	if err != nil || !strings.HasPrefix(line, "ERR 1 1007 ") {
		t.Fatalf("wrong auth: got %q err=%v", line, err)
	}
	_ = c2.Close()

	// 3. Correct AUTH -> AUTHOK 1 -> REG succeeds
	c3, r3 := dialTLS()
	_, _ = c3.Write([]byte("AUTH 1 secret-test-token-42\r\n"))
	line, err = r3.ReadString('\n')
	if err != nil || strings.TrimSpace(line) != "AUTHOK 1" {
		t.Fatalf("valid auth: got %q err=%v", line, err)
	}
	_, _ = c3.Write([]byte("REG 1 TESTDEVICE1 hostA\r\n"))
	line, err = r3.ReadString('\n')
	if err != nil || !strings.HasPrefix(line, "OK 1 ") {
		t.Fatalf("REG after auth: got %q err=%v", line, err)
	}
	_ = c3.Close()
}
