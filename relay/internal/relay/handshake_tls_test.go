package relay

import (
	"strings"
	"testing"
	"time"

	"rdp/relay/internal/proto"
)

// A TLS ClientHello on the plaintext listener is a configuration mismatch. The
// relay must diagnose it as such (P3): before this check the binary record only
// produced a generic 1002 "line framing" reject, while the peer logged
// "TLS handshake failed" — neither side named the real cause.
func TestTLSClientHelloOnPlaintextListenerIsDiagnosed(t *testing.T) {
	h := newHarness(t, nil)

	c := h.dial("tls")
	// TLS record header: content type 22 (handshake), major version 3, TLS 1.0
	// record version, then a bogus length. Nothing here is a valid PROTO-1 line.
	c.writeRaw([]byte{0x16, 0x03, 0x01, 0x00, 0x2f})

	// The relay answers with the plaintext ERR line on purpose: those non-TLS
	// bytes are what lets a TLS client report "peer sent non-TLS data" instead of
	// a bare connection reset, and it matches pre-existing wire behaviour.
	c.expectErr(proto.CodeBadMessage)
	c.expectEOF(lineTimeout)

	waitFor(t, 2*time.Second, "handshake_tls_mismatch log line", func() bool {
		return strings.Contains(h.logs.String(), "handshake_tls_mismatch")
	})
	if logs := h.logs.String(); !strings.Contains(logs, `"role":"pending"`) {
		t.Fatalf("tls mismatch log must carry role=pending, got %s", logs)
	}

	// The connection must be released, not leaked as a pending handshake.
	waitFor(t, 2*time.Second, "connection released", func() bool { return h.stats().conns == 0 })
}

// A PROTO-1 line that merely starts with a non-letter must still be parsed as a
// handshake (never silently dropped by the TLS sniff).
func TestNonLetterHandshakeStillRejectedAsBadMessage(t *testing.T) {
	h := newHarness(t, nil)
	c := h.dial("garbage")
	c.send("HELO 1 x")
	c.expectErr(proto.CodeBadMessage)
}
