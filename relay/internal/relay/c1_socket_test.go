package relay

import (
	"strings"
	"testing"

	"rdp/relay/internal/proto"
)

// acceptAndToken drives an ASK from a to b, has b accept, and returns the token
// the relay handed to the asker.
func acceptAndToken(t *testing.T, a, b *conn) (askID, token string) {
	t.Helper()
	a.send("ASK 1 DEVICE-BBBB02 PC-A")
	req := b.expectPrefix("ASKREQ 1 ", lineTimeout)
	askID = askIDFrom(t, req)
	a.expectPrefix("ASKED 1 ", lineTimeout)
	b.send("ASKRSP 1 " + askID + " accept")
	rsp := a.expectPrefix("ASKRSP 1 ", lineTimeout)
	if !strings.Contains(rsp, "accept") || !strings.Contains(rsp, "conn=") {
		t.Fatalf("accept reply = %q, want accept with conn=<token>", rsp)
	}
	fields := strings.Fields(rsp)
	token = strings.TrimPrefix(fields[len(fields)-1], "conn=")
	if len(token) != 32 {
		t.Fatalf("token %q is not 32 hex chars", token)
	}
	return askID, token
}

func TestC1AcceptCarriesToken(t *testing.T) {
	h := newHarness(t, nil)
	a := registerAs(t, h, "DEVICE-AAAA01", "PC-A")
	b := registerAs(t, h, "DEVICE-BBBB02", "PC-B")
	acceptAndToken(t, a, b)
}

func TestC1TokenGrantsJoin(t *testing.T) {
	h := newHarness(t, nil)
	a := registerAs(t, h, "DEVICE-AAAA01", "PC-A")
	b := registerAs(t, h, "DEVICE-BBBB02", "PC-B")
	askID, token := acceptAndToken(t, a, b)

	c := h.dial("client-A") // the asker (viewer) connects to the target (sharer) B
	c.send("CONN 1 DEVICE-BBBB02 PC-A conn=" + token)
	c.expectPrefix("WAIT 1 ", lineTimeout)

	line := b.expectPrefix("JOIN 1 ", lineTimeout)
	if !strings.Contains(line, "askgrant="+askID) {
		t.Fatalf("JOIN = %q, want askgrant=%s", line, askID)
	}
}

func TestC1PlainConnHasNoGrant(t *testing.T) {
	h := newHarness(t, nil)
	a := registerAs(t, h, "DEVICE-AAAA01", "PC-A")
	c := h.dial("client-plain")
	c.send("CONN 1 DEVICE-AAAA01 PC-B")
	c.expectPrefix("WAIT 1 ", lineTimeout)
	line := a.expectPrefix("JOIN 1 ", lineTimeout)
	if strings.Contains(line, "askgrant") {
		t.Fatalf("plain CONN must not carry askgrant: %q", line)
	}
	if len(strings.Fields(line)) != 4 {
		t.Fatalf("plain JOIN must stay four fields: %q", line)
	}
}

func TestC1InvalidTokenRejected(t *testing.T) {
	h := newHarness(t, nil)
	registerAs(t, h, "DEVICE-AAAA01", "PC-A")
	c := h.dial("client-bad")
	c.send("CONN 1 DEVICE-AAAA01 PC-B conn=ffffffffffffffffffffffffffffffff")
	c.expectErr(proto.CodeBadSlot)
}

func TestC1TokenSingleUse(t *testing.T) {
	h := newHarness(t, nil)
	a := registerAs(t, h, "DEVICE-AAAA01", "PC-A")
	b := registerAs(t, h, "DEVICE-BBBB02", "PC-B")
	_, token := acceptAndToken(t, a, b)

	c1 := h.dial("client-1")
	c1.send("CONN 1 DEVICE-BBBB02 PC-A conn=" + token)
	c1.expectPrefix("WAIT 1 ", lineTimeout)
	b.expectPrefix("JOIN 1 ", lineTimeout)

	c2 := h.dial("client-2")
	c2.send("CONN 1 DEVICE-BBBB02 PC-A conn=" + token)
	c2.expectErr(proto.CodeBadSlot)
}

func TestC1DenyHasNoToken(t *testing.T) {
	h := newHarness(t, nil)
	a := registerAs(t, h, "DEVICE-AAAA01", "PC-A")
	b := registerAs(t, h, "DEVICE-BBBB02", "PC-B")
	a.send("ASK 1 DEVICE-BBBB02 PC-A")
	req := b.expectPrefix("ASKREQ 1 ", lineTimeout)
	askID := askIDFrom(t, req)
	a.expectPrefix("ASKED 1 ", lineTimeout)
	b.send("ASKRSP 1 " + askID + " deny")
	rsp := a.expectPrefix("ASKRSP 1 ", lineTimeout)
	if strings.Contains(rsp, "conn=") || !strings.Contains(rsp, "deny") {
		t.Fatalf("deny reply = %q, must be deny without token", rsp)
	}
}

