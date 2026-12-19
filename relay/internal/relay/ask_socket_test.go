package relay

import (
	"strings"
	"testing"
	"time"

	"rdp/relay/internal/proto"
)

// registerAs opens a second (or third) control connection and registers key.
// The harness only keeps one control connection, so ask tests manage extra ones.
func registerAs(t *testing.T, h *harness, key, name string) *conn {
	t.Helper()
	c := h.dial("control-" + name)
	c.send("REG 1 " + key + " " + name)
	line := c.mustLine(lineTimeout)
	fields := strings.Fields(line)
	if len(fields) != 5 || fields[0] != "OK" {
		t.Fatalf("REG reply = %q, want OK", line)
	}
	return c
}

func askIDFrom(t *testing.T, line string) string {
	t.Helper()
	fields := strings.Fields(line)
	if len(fields) < 3 {
		t.Fatalf("line %q has no ask id", line)
	}
	return fields[2]
}

// ASK reaches the relay and is delivered to the target with the asker identity
// taken from the authenticated connection, not from the wire.
func TestAskSocketDeliversToTarget(t *testing.T) {
	h := newHarness(t, nil)
	a := registerAs(t, h, "DEVICE-AAAA01", "PC-A")
	b := registerAs(t, h, "DEVICE-BBBB02", "PC-B")

	a.send("ASK 1 DEVICE-BBBB02 PC-A")

	req := b.expectPrefix("ASKREQ 1 ", lineTimeout)
	fields := strings.Fields(req)
	if len(fields) != 5 || fields[3] != proto.KeyHash("DEVICE-AAAA01") || fields[4] != "PC-A" {
		t.Fatalf("ASKREQ = %q, want asker identity bound to the connection", req)
	}
	asked := a.expectPrefix("ASKED 1 ", lineTimeout)
	if askIDFrom(t, asked) != fields[2] {
		t.Fatalf("ASKED id %q != ASKREQ id %q", askIDFrom(t, asked), fields[2])
	}
}

func TestAskSocketTargetOffline(t *testing.T) {
	h := newHarness(t, nil)
	a := registerAs(t, h, "DEVICE-AAAA01", "PC-A")
	a.send("ASK 1 DEVICE-ZZZZ99 PC-A")
	a.expectErr(proto.CodeAskTargetOffline)
}

func TestAskSocketSelfRejected(t *testing.T) {
	h := newHarness(t, nil)
	a := registerAs(t, h, "DEVICE-AAAA01", "PC-A")
	a.send("ASK 1 DEVICE-AAAA01 PC-A")
	a.expectErr(proto.CodeAskSelf)
}

// Accept is forwarded to the asker exactly once.
func TestAskSocketAcceptForwarded(t *testing.T) {
	h := newHarness(t, nil)
	a := registerAs(t, h, "DEVICE-AAAA01", "PC-A")
	b := registerAs(t, h, "DEVICE-BBBB02", "PC-B")

	a.send("ASK 1 DEVICE-BBBB02 PC-A")
	req := b.expectPrefix("ASKREQ 1 ", lineTimeout)
	askID := askIDFrom(t, req)
	a.expectPrefix("ASKED 1 ", lineTimeout)

	b.send("ASKRSP 1 " + askID + " accept")
	out := a.expectPrefix("ASKRSP 1 ", lineTimeout)
	if !strings.Contains(out, "accept") || askIDFrom(t, out) != askID {
		t.Fatalf("ASKRSP to asker = %q, want accept for %s", out, askID)
	}
	// A second response must not produce a second result.
	b.send("ASKRSP 1 " + askID + " deny")
	b.expectErr(proto.CodeBadRole)
	a.expectNoExtra(150 * time.Millisecond)
}

// A device that is not the target cannot answer someone else's request.
func TestAskSocketSpoofedResponseRejected(t *testing.T) {
	h := newHarness(t, nil)
	a := registerAs(t, h, "DEVICE-AAAA01", "PC-A")
	b := registerAs(t, h, "DEVICE-BBBB02", "PC-B")
	c := registerAs(t, h, "DEVICE-CCCC03", "PC-C")

	a.send("ASK 1 DEVICE-BBBB02 PC-A")
	req := b.expectPrefix("ASKREQ 1 ", lineTimeout)
	askID := askIDFrom(t, req)
	a.expectPrefix("ASKED 1 ", lineTimeout)

	c.send("ASKRSP 1 " + askID + " accept")
	c.expectErr(proto.CodeBadRole)
	a.expectNoExtra(150 * time.Millisecond)

	// The real target can still answer afterwards.
	b.send("ASKRSP 1 " + askID + " accept")
	if got := a.expectPrefix("ASKRSP 1 ", lineTimeout); !strings.Contains(got, "accept") {
		t.Fatalf("real target response not forwarded: %q", got)
	}
}

func TestAskSocketUnknownID(t *testing.T) {
	h := newHarness(t, nil)
	b := registerAs(t, h, "DEVICE-BBBB02", "PC-B")
	b.send("ASKRSP 1 0123456789abcdef accept")
	b.expectErr(proto.CodeAskNotFound)
}

// A pair may only have one pending direction at a time.
func TestAskSocketPairBusy(t *testing.T) {
	h := newHarness(t, nil)
	a := registerAs(t, h, "DEVICE-AAAA01", "PC-A")
	b := registerAs(t, h, "DEVICE-BBBB02", "PC-B")

	a.send("ASK 1 DEVICE-BBBB02 PC-A")
	b.expectPrefix("ASKREQ 1 ", lineTimeout)
	b.send("ASK 1 DEVICE-AAAA01 PC-B")
	b.expectErr(proto.CodeAskPendingExists)
}

// The janitor must survive a pending ASK that expires without a token ever being
// bound: in that path the connection-token store stays nil, and the janitor used
// to nil-dereference it. The target must still be told the request expired.
func TestAskSocketExpiryWithoutToken(t *testing.T) {
	h := newHarness(t, nil)
	a := registerAs(t, h, "DEVICE-AAAA01", "PC-A")
	b := registerAs(t, h, "DEVICE-BBBB02", "PC-B")

	a.send("ASK 1 DEVICE-BBBB02 PC-A")
	req := b.expectPrefix("ASKREQ 1 ", lineTimeout)
	askID := askIDFrom(t, req)
	a.expectPrefix("ASKED 1 ", lineTimeout)

	// Fast-forward the store clock so the next janitor tick (<=5s) sees the ask as
	// expired. No token was bound, so connTokens stays nil in this path.
	h.srv.askStore().SetClock(func() time.Time { return time.Now().Add(40 * time.Second) })

	// expectPrefix skips interleaved keepalive PING/PONG and is bounded by the
	// timeout, so one tick of the 5s janitor plus slack is covered.
	b.expectPrefix("ASKRSP 1 "+askID+" expired", 12*time.Second)
}


