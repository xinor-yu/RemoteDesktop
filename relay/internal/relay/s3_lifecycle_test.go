package relay

import (
	"testing"
	"time"

	"rdp/relay/internal/proto"
)

func TestS3AskerDisconnectNotifiesTarget(t *testing.T) {
	h := newHarness(t, nil)
	a := registerAs(t, h, "DEVICE-AAAA01", "PC-A")
	b := registerAs(t, h, "DEVICE-BBBB02", "PC-B")
	a.send("ASK 1 DEVICE-BBBB02 PC-A")
	b.expectPrefix("ASKREQ 1 ", lineTimeout)
	a.expectPrefix("ASKED 1 ", lineTimeout)
	a.close()
	line := b.expectPrefix("ASKRSP 1 ", lineTimeout)
	if !containsWord(line, "expired") {
		t.Fatalf("target must receive expired, got %q", line)
	}
}

func TestS3TargetDisconnectNotifiesAsker(t *testing.T) {
	h := newHarness(t, nil)
	a := registerAs(t, h, "DEVICE-AAAA01", "PC-A")
	b := registerAs(t, h, "DEVICE-BBBB02", "PC-B")
	a.send("ASK 1 DEVICE-BBBB02 PC-A")
	b.expectPrefix("ASKREQ 1 ", lineTimeout)
	a.expectPrefix("ASKED 1 ", lineTimeout)
	b.close()
	line := a.expectPrefix("ASKRSP 1 ", lineTimeout)
	if !containsWord(line, "expired") {
		t.Fatalf("asker must receive expired, got %q", line)
	}
}

func TestS3TokenRevokedOnDisconnect(t *testing.T) {
	h := newHarness(t, nil)
	a := registerAs(t, h, "DEVICE-AAAA01", "PC-A")
	b := registerAs(t, h, "DEVICE-BBBB02", "PC-B")
	_, token := acceptAndToken(t, a, b)

	// The asked device goes away before it dials in: the token must die too.
	b.close()
	time.Sleep(100 * time.Millisecond)

	c := h.dial("client-late")
	c.send("CONN 1 DEVICE-AAAA01 PC-B conn=" + token)
	c.expectErr(proto.CodeBadSlot)
}

func containsWord(s, w string) bool {
	return len(s) >= len(w) && (s == w || len(s) > len(w)) && stringIndex(s, w) >= 0
}

func stringIndex(s, sub string) int {
	for i := 0; i+len(sub) <= len(s); i++ {
		if s[i:i+len(sub)] == sub {
			return i
		}
	}
	return -1
}

