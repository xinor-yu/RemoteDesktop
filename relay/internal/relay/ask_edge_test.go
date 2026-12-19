package relay

import (
	"strings"
	"testing"
	"time"

	"rdp/relay/internal/proto"
)

// A one-time token is bound to the accepted ask's target. Presenting it to a
// different device must be rejected, and the rejection must not consume it.
func TestAskTokenBoundToTarget(t *testing.T) {
	h := newHarness(t, nil)
	a := registerAs(t, h, "DEVICE-AAAA01", "PC-A")
	b := registerAs(t, h, "DEVICE-BBBB02", "PC-B")
	registerAs(t, h, "DEVICE-CCCC03", "PC-C")
	askID, token := acceptAndToken(t, a, b)

	// Wrong target: the token was issued for B, so a CONN to C is rejected.
	wrong := h.dial("client-to-C")
	wrong.send("CONN 1 DEVICE-CCCC03 PC-A conn=" + token)
	wrong.expectErr(proto.CodeBadSlot)

	// The failed attempt must not burn the token: it still works for B.
	right := h.dial("client-to-B")
	right.send("CONN 1 DEVICE-BBBB02 PC-A conn=" + token)
	right.expectPrefix("WAIT 1 ", lineTimeout)
	line := b.expectPrefix("JOIN 1 ", lineTimeout)
	if !strings.Contains(line, "askgrant="+askID) {
		t.Fatalf("JOIN = %q, want askgrant=%s", line, askID)
	}
}

// Two askers may target the same device concurrently: each gets its own ask id,
// its own ASKED and its own outcome; the requests do not cross-talk.
func TestAskConcurrentDifferentAskers(t *testing.T) {
	h := newHarness(t, nil)
	a := registerAs(t, h, "DEVICE-AAAA01", "PC-A")
	b := registerAs(t, h, "DEVICE-BBBB02", "PC-B")
	c := registerAs(t, h, "DEVICE-CCCC03", "PC-C")

	a.send("ASK 1 DEVICE-BBBB02 PC-A")
	c.send("ASK 1 DEVICE-BBBB02 PC-C")

	hashA, hashC := proto.KeyHash("DEVICE-AAAA01"), proto.KeyHash("DEVICE-CCCC03")
	byAsker := map[string]string{} // asker key hash -> ask id
	for i := 0; i < 2; i++ {
		req := b.expectPrefix("ASKREQ 1 ", lineTimeout)
		f := strings.Fields(req)
		if len(f) != 5 {
			t.Fatalf("ASKREQ = %q", req)
		}
		byAsker[f[3]] = f[2]
	}
	if byAsker[hashA] == "" || byAsker[hashC] == "" || byAsker[hashA] == byAsker[hashC] {
		t.Fatalf("concurrent ASKREQ ids wrong: %+v", byAsker)
	}

	if got := askIDFrom(t, a.expectPrefix("ASKED 1 ", lineTimeout)); got != byAsker[hashA] {
		t.Fatalf("ASKED(A) id %q != %q", got, byAsker[hashA])
	}
	if got := askIDFrom(t, c.expectPrefix("ASKED 1 ", lineTimeout)); got != byAsker[hashC] {
		t.Fatalf("ASKED(C) id %q != %q", got, byAsker[hashC])
	}

	// B accepts A's request and denies C's: each asker sees only its own result.
	b.send("ASKRSP 1 " + byAsker[hashA] + " accept")
	b.send("ASKRSP 1 " + byAsker[hashC] + " deny")
	if out := a.expectPrefix("ASKRSP 1 "+byAsker[hashA], lineTimeout); !strings.Contains(out, "accept") {
		t.Fatalf("A outcome = %q, want accept", out)
	}
	if out := c.expectPrefix("ASKRSP 1 "+byAsker[hashC], lineTimeout); !strings.Contains(out, "deny") {
		t.Fatalf("C outcome = %q, want deny", out)
	}
}

// If the asker disconnects while the request is pending, the target must be told
// it expired so its dialog does not hang forever.
func TestAskAskerDisconnectNotifiesTarget(t *testing.T) {
	h := newHarness(t, nil)
	a := registerAs(t, h, "DEVICE-AAAA01", "PC-A")
	b := registerAs(t, h, "DEVICE-BBBB02", "PC-B")

	a.send("ASK 1 DEVICE-BBBB02 PC-A")
	req := b.expectPrefix("ASKREQ 1 ", lineTimeout)
	askID := askIDFrom(t, req)
	a.expectPrefix("ASKED 1 ", lineTimeout)

	_ = a.c.Close()
	b.expectPrefix("ASKRSP 1 "+askID+" expired", lineTimeout)
}

// If the target disconnects while the request is pending, the asker must be told
// it expired so its waiting state clears.
func TestAskTargetDisconnectNotifiesAsker(t *testing.T) {
	h := newHarness(t, nil)
	a := registerAs(t, h, "DEVICE-AAAA01", "PC-A")
	b := registerAs(t, h, "DEVICE-BBBB02", "PC-B")

	a.send("ASK 1 DEVICE-BBBB02 PC-A")
	req := b.expectPrefix("ASKREQ 1 ", lineTimeout)
	askID := askIDFrom(t, req)
	a.expectPrefix("ASKED 1 ", lineTimeout)

	_ = b.c.Close()
	a.expectPrefix("ASKRSP 1 "+askID+" expired", lineTimeout)
}

// A repeated ASK for the same pending pair is idempotent: the relay re-answers
// the same ask id instead of creating a second request.
func TestAskSocketRepeatIsIdempotent(t *testing.T) {
	h := newHarness(t, nil)
	a := registerAs(t, h, "DEVICE-AAAA01", "PC-A")
	b := registerAs(t, h, "DEVICE-BBBB02", "PC-B")

	a.send("ASK 1 DEVICE-BBBB02 PC-A")
	first := askIDFrom(t, b.expectPrefix("ASKREQ 1 ", lineTimeout))
	a.expectPrefix("ASKED 1 ", lineTimeout)

	a.send("ASK 1 DEVICE-BBBB02 PC-A")
	second := askIDFrom(t, b.expectPrefix("ASKREQ 1 ", lineTimeout))
	if second != first {
		t.Fatalf("repeat ASK created a new id: %q -> %q", first, second)
	}
	if got := askIDFrom(t, a.expectPrefix("ASKED 1 ", lineTimeout)); got != first {
		t.Fatalf("repeat ASKED id %q != %q", got, first)
	}
}

// A finished ask must be pruned eventually: otherwise the store keeps every ask
// ever seen for the lifetime of the relay process.
func TestAskStorePrunesFinishedAsks(t *testing.T) {
	s, now := newTestStore()
	for i := 0; i < 4; i++ {
		a, _, err := s.Begin("DEVICE-AAAA01", "DEVICE-BBBB02", "PC-A")
		if err != nil {
			t.Fatalf("begin %d: %v", i, err)
		}
		if _, err := s.Resolve(a.ID, "DEVICE-BBBB02", "deny"); err != nil {
			t.Fatalf("resolve %d: %v", i, err)
		}
		// Move past the TTL so the next Begin is not blocked by the pair guard.
		*now = now.Add(31 * time.Second)
	}
	if len(s.asks) < 4 {
		t.Fatalf("expected 4 retained asks, got %d", len(s.asks))
	}
	// Well past expiry + retention: everything finished must be pruned.
	*now = now.Add(5 * time.Minute)
	if n := s.Prune(); n != 4 {
		t.Fatalf("Prune removed %d, want 4", n)
	}
	if len(s.asks) != 0 {
		t.Fatalf("asks not pruned: %d left", len(s.asks))
	}
}
