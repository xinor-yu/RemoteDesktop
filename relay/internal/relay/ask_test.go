package relay

import (
	"testing"
	"time"

	"rdp/relay/internal/proto"
)

func newTestStore() (*AskStore, *time.Time) {
	now := time.Date(2026, 1, 1, 0, 0, 0, 0, time.UTC)
	s := NewAskStore(30 * time.Second)
	s.SetClock(func() time.Time { return now })
	return s, &now
}

func TestAskBeginDeliver(t *testing.T) {
	s, _ := newTestStore()
	a, repeat, err := s.Begin("DEVICE-AAAA01", "DEVICE-BBBB02", "PC-A")
	if err != nil || repeat || a.ID == "" {
		t.Fatalf("begin: %v repeat=%v id=%q", err, repeat, a.ID)
	}
	if a.State != AskPending || a.TargetKey != "DEVICE-BBBB02" {
		t.Fatalf("bad ask: %+v", a)
	}
}

func TestAskTargetOfflineIsCallerConcern(t *testing.T) {
	// The store itself has no notion of liveness: Begin must still succeed so
	// the caller can decide to reject with ASK_TARGET_OFFLINE.
	s, _ := newTestStore()
	if _, _, err := s.Begin("DEVICE-AAAA01", "DEVICE-CCCC03", "PC-A"); err != nil {
		t.Fatalf("begin: %v", err)
	}
}

func TestAskRepeatIsIdempotent(t *testing.T) {
	s, _ := newTestStore()
	a1, _, _ := s.Begin("DEVICE-AAAA01", "DEVICE-BBBB02", "PC-A")
	a2, repeat, err := s.Begin("DEVICE-AAAA01", "DEVICE-BBBB02", "PC-A")
	if err != nil || !repeat || a1.ID != a2.ID {
		t.Fatalf("repeat: err=%v repeat=%v ids=%q/%q", err, repeat, a1.ID, a2.ID)
	}
}

func TestAskOppositeDirectionRejected(t *testing.T) {
	s, _ := newTestStore()
	if _, _, err := s.Begin("DEVICE-AAAA01", "DEVICE-BBBB02", "PC-A"); err != nil {
		t.Fatal(err)
	}
	if _, _, err := s.Begin("DEVICE-BBBB02", "DEVICE-AAAA01", "PC-B"); err != ErrPairBusy {
		t.Fatalf("want ErrPairBusy, got %v", err)
	}
}

func TestAskSelfRejected(t *testing.T) {
	s, _ := newTestStore()
	if _, _, err := s.Begin("DEVICE-AAAA01", "DEVICE-AAAA01", "PC-A"); err != ErrAskBadKey {
		t.Fatalf("want ErrAskBadKey, got %v", err)
	}
}

func TestAskAccept(t *testing.T) {
	s, _ := newTestStore()
	a, _, _ := s.Begin("DEVICE-AAAA01", "DEVICE-BBBB02", "PC-A")
	got, err := s.Resolve(a.ID, "DEVICE-BBBB02", "accept")
	if err != nil || got.State != AskAccepted {
		t.Fatalf("accept: err=%v state=%v", err, got.State)
	}
}

func TestAskDeny(t *testing.T) {
	s, _ := newTestStore()
	a, _, _ := s.Begin("DEVICE-AAAA01", "DEVICE-BBBB02", "PC-A")
	got, err := s.Resolve(a.ID, "DEVICE-BBBB02", "deny")
	if err != nil || got.State != AskDenied {
		t.Fatalf("deny: err=%v state=%v", err, got.State)
	}
}

func TestAskSpoofedSenderRejected(t *testing.T) {
	s, _ := newTestStore()
	a, _, _ := s.Begin("DEVICE-AAAA01", "DEVICE-BBBB02", "PC-A")
	if _, err := s.Resolve(a.ID, "DEVICE-XXXX09", "accept"); err != ErrAskNotTarget {
		t.Fatalf("want ErrAskNotTarget, got %v", err)
	}
	if st, ok := s.Lookup(a.ID); !ok || st.State != AskPending {
		t.Fatalf("ask must stay pending, got %+v", st)
	}
}

func TestAskUnknownID(t *testing.T) {
	s, _ := newTestStore()
	if _, err := s.Resolve("ffffffffffffffff", "DEVICE-BBBB02", "accept"); err != ErrAskNotFound {
		t.Fatalf("want ErrAskNotFound, got %v", err)
	}
}

func TestAskExpiredResponseRejected(t *testing.T) {
	s, now := newTestStore()
	a, _, _ := s.Begin("DEVICE-AAAA01", "DEVICE-BBBB02", "PC-A")
	*now = now.Add(31 * time.Second)
	if _, err := s.Resolve(a.ID, "DEVICE-BBBB02", "accept"); err != ErrAskExpired {
		t.Fatalf("want ErrAskExpired, got %v", err)
	}
	if st, _ := s.Lookup(a.ID); st.State != AskExpired {
		t.Fatalf("want expired state, got %v", st.State)
	}
}

func TestAskDoubleResponseRejected(t *testing.T) {
	s, _ := newTestStore()
	a, _, _ := s.Begin("DEVICE-AAAA01", "DEVICE-BBBB02", "PC-A")
	if _, err := s.Resolve(a.ID, "DEVICE-BBBB02", "accept"); err != nil {
		t.Fatal(err)
	}
	if _, err := s.Resolve(a.ID, "DEVICE-BBBB02", "deny"); err != ErrAskFinal {
		t.Fatalf("want ErrAskFinal, got %v", err)
	}
}

func TestAskAskerDisconnectCleans(t *testing.T) {
	s, _ := newTestStore()
	a, _, _ := s.Begin("DEVICE-AAAA01", "DEVICE-BBBB02", "PC-A")
	out := s.CancelKey("DEVICE-AAAA01")
	if len(out) != 1 || out[0].ID != a.ID {
		t.Fatalf("cancel: %+v", out)
	}
	if st, _ := s.Lookup(a.ID); st.State != AskExpired {
		t.Fatalf("want expired, got %v", st.State)
	}
	if _, _, err := s.Begin("DEVICE-BBBB02", "DEVICE-AAAA01", "PC-B"); err != nil {
		t.Fatalf("pair must be free after cleanup: %v", err)
	}
}

func TestAskTargetDisconnectCleans(t *testing.T) {
	s, _ := newTestStore()
	s.Begin("DEVICE-AAAA01", "DEVICE-BBBB02", "PC-A")
	if out := s.CancelKey("DEVICE-BBBB02"); len(out) != 1 {
		t.Fatalf("cancel: %+v", out)
	}
}

func TestAskTimeoutNotifiesOnce(t *testing.T) {
	s, now := newTestStore()
	a, _, _ := s.Begin("DEVICE-AAAA01", "DEVICE-BBBB02", "PC-A")
	*now = now.Add(31 * time.Second)
	first := s.ExpireDue()
	if len(first) != 1 || first[0].ID != a.ID || first[0].State != AskExpired {
		t.Fatalf("first expire: %+v", first)
	}
	if second := s.ExpireDue(); len(second) != 0 {
		t.Fatalf("must expire once, got %+v", second)
	}
}

func TestAskGrantOnce(t *testing.T) {
	s, _ := newTestStore()
	a, _, _ := s.Begin("DEVICE-AAAA01", "DEVICE-BBBB02", "PC-A")
	if _, err := s.Resolve(a.ID, "DEVICE-BBBB02", "accept"); err != nil {
		t.Fatal(err)
	}
	id, ok := s.TakeGrant("DEVICE-AAAA01")
	if !ok || id != a.ID {
		t.Fatalf("grant: ok=%v id=%q want %q", ok, id, a.ID)
	}
	if _, ok := s.TakeGrant("DEVICE-AAAA01"); ok {
		t.Fatal("grant must be single use")
	}
}

func TestAskGrantRequiresAccept(t *testing.T) {
	s, _ := newTestStore()
	s.Begin("DEVICE-AAAA01", "DEVICE-BBBB02", "PC-A")
	if _, ok := s.TakeGrant("DEVICE-AAAA01"); ok {
		t.Fatal("pending ask must not yield a grant")
	}
}

func TestAskGrantExpiresWithAsk(t *testing.T) {
	s, now := newTestStore()
	a, _, _ := s.Begin("DEVICE-AAAA01", "DEVICE-BBBB02", "PC-A")
	s.Resolve(a.ID, "DEVICE-BBBB02", "accept")
	*now = now.Add(31 * time.Second)
	if _, ok := s.TakeGrant("DEVICE-AAAA01"); ok {
		t.Fatal("expired grant must not be usable")
	}
}

func TestAskConcurrentBegin(t *testing.T) {
	s, _ := newTestStore()
	type res struct {
		ask    *Ask
		repeat bool
		err    error
	}
	out := make(chan res, 8)
	for i := 0; i < 8; i++ {
		i := i
		go func() {
			asker, target := "DEVICE-AAAA01", "DEVICE-BBBB02"
			if i%2 == 1 {
				asker, target = target, asker
			}
			a, repeat, err := s.Begin(asker, target, "PC")
			out <- res{a, repeat, err}
		}()
	}
	created, repeats := 0, 0
	for i := 0; i < 8; i++ {
		r := <-out
		if r.err == nil && r.ask != nil && !r.repeat {
			created++
		} else if r.err == nil && r.ask != nil && r.repeat {
			repeats++
		} else if r.err != nil && r.err != ErrPairBusy {
			t.Fatalf("unexpected error: %v", r.err)
		}
	}
	// Exactly one link may be published for the pair; the opposite direction
	// and every racing duplicate must be rejected or folded into it.
	if created != 1 || repeats+created != 4 && (repeats+created)%4 != 0 {
		t.Fatalf("want exactly one published ask, got created=%d repeats=%d", created, repeats)
	}
}

func TestAskAfterFinalPairIsFree(t *testing.T) {
	s, _ := newTestStore()
	a, _, _ := s.Begin("DEVICE-AAAA01", "DEVICE-BBBB02", "PC-A")
	if _, err := s.Resolve(a.ID, "DEVICE-BBBB02", "deny"); err != nil {
		t.Fatal(err)
	}
	if _, _, err := s.Begin("DEVICE-BBBB02", "DEVICE-AAAA01", "PC-B"); err != nil {
		t.Fatalf("pair must be reusable after a final state: %v", err)
	}
}
func TestAskProtoRoundTrip(t *testing.T) {
	line := string(proto.EncodeASKREQ("0123456789abcdef", "DEVICE-AAAA01", "PC-A"))
	m, err := proto.ParseAskLine(line)
	if err != nil {
		t.Fatalf("parse: %v", err)
	}
	if m.Kind != "ASKREQ" || m.AskID != "0123456789abcdef" || m.AskerKey != "DEVICE-AAAA01" {
		t.Fatalf("bad msg: %+v", m)
	}
	if _, err := proto.ParseAskLine("ASKRSP 1 0123456789abcdef maybe"); err == nil {
		t.Fatal("bad decision must be rejected")
	}
	if am, err := proto.ParseAskLine(string(proto.EncodeASK("DEVICE-BBBB02", "PC-A"))); err != nil ||
		am.TargetKey != "DEVICE-BBBB02" || am.AskerKey != "" {
		t.Fatalf("ASK must carry the target only, got %+v err=%v", am, err)
	}
	if _, err := proto.ParseAskLine("ASKRSP 2 0123456789abcdef accept"); err == nil {
		t.Fatal("bad version must be rejected")
	}
}



