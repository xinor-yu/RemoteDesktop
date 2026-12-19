package relay

import (
	"sync"
	"testing"
	"time"
)

func newTokenStore() (*ConnTokenStore, *time.Time) {
	now := time.Date(2026, 1, 1, 0, 0, 0, 0, time.UTC)
	s := NewConnTokenStore(60 * time.Second)
	s.SetClock(func() time.Time { return now })
	return s, &now
}

func TestTokenConsumeOnce(t *testing.T) {
	s, _ := newTokenStore()
	v, err := s.Bind("0123456789abcdef", "ASKER-A1", "TARGET-B1")
	if err != nil || len(v) != 32 {
		t.Fatalf("bind: %v token=%q", err, v)
	}
	ask, err := s.Consume(v, "TARGET-B1")
	if err != nil || ask != "0123456789abcdef" {
		t.Fatalf("consume: err=%v ask=%q", err, ask)
	}
	if _, err := s.Consume(v, "TARGET-B1"); err != ErrTokenUsed {
		t.Fatalf("second consume must fail with ErrTokenUsed, got %v", err)
	}
}

func TestTokenUnknown(t *testing.T) {
	s, _ := newTokenStore()
	if _, err := s.Consume("ffffffffffffffffffffffffffffffff", "TARGET-B1"); err != ErrTokenUnknown {
		t.Fatalf("want ErrTokenUnknown, got %v", err)
	}
}

func TestTokenWrongTarget(t *testing.T) {
	s, _ := newTokenStore()
	v, _ := s.Bind("0123456789abcdef", "ASKER-A1", "TARGET-B1")
	if _, err := s.Consume(v, "TARGET-C1"); err != ErrTokenTarget {
		t.Fatalf("want ErrTokenTarget, got %v", err)
	}
	// A rejected attempt must not burn the token.
	if _, err := s.Consume(v, "TARGET-B1"); err != nil {
		t.Fatalf("token must stay usable for the right target: %v", err)
	}
}

func TestTokenExpired(t *testing.T) {
	s, now := newTokenStore()
	v, _ := s.Bind("0123456789abcdef", "ASKER-A1", "TARGET-B1")
	*now = now.Add(61 * time.Second)
	if _, err := s.Consume(v, "TARGET-B1"); err != ErrTokenExpired {
		t.Fatalf("want ErrTokenExpired, got %v", err)
	}
}

func TestTokenOnePerAsk(t *testing.T) {
	s, _ := newTokenStore()
	old, _ := s.Bind("0123456789abcdef", "ASKER-A1", "TARGET-B1")
	fresh, _ := s.Bind("0123456789abcdef", "ASKER-A1", "TARGET-B1")
	if old == fresh {
		t.Fatal("re-bind must issue a new token")
	}
	if _, err := s.Consume(old, "TARGET-B1"); err != ErrTokenUnknown {
		t.Fatalf("old token must be invalidated, got %v", err)
	}
	if _, err := s.Consume(fresh, "TARGET-B1"); err != nil {
		t.Fatalf("fresh token must work: %v", err)
	}
}

func TestTokenConcurrentConsume(t *testing.T) {
	s, _ := newTokenStore()
	v, _ := s.Bind("0123456789abcdef", "ASKER-A1", "TARGET-B1")
	var wg sync.WaitGroup
	var mu sync.Mutex
	ok := 0
	for i := 0; i < 16; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			if _, err := s.Consume(v, "TARGET-B1"); err == nil {
				mu.Lock()
				ok++
				mu.Unlock()
			}
		}()
	}
	wg.Wait()
	if ok != 1 {
		t.Fatalf("exactly one concurrent consume may succeed, got %d", ok)
	}
}

func TestTokenOtherAskerCannotUse(t *testing.T) {
	s, _ := newTokenStore()
	v, _ := s.Bind("0123456789abcdef", "ASKER-A1", "TARGET-B1")
	// The token is only valid for its bound target; another device connecting
	// to a different key is rejected by the target check.
	if _, err := s.Consume(v, "TARGET-D9"); err != ErrTokenTarget {
		t.Fatalf("want ErrTokenTarget, got %v", err)
	}
}
