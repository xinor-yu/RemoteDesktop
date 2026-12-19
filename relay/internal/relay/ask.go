package relay

import (
	"crypto/rand"
	"encoding/hex"
	"errors"
	"sort"
	"sync"
	"time"
)

// AskState is the lifecycle of one control request. A pending ask transitions
// to exactly one final state.
type AskState int

// Ask states.
const (
	AskPending AskState = iota
	AskAccepted
	AskDenied
	AskExpired
)

// Ask store errors.
var (
	ErrAskNotFound  = errors.New("ask: not found")
	ErrAskNotTarget = errors.New("ask: sender is not the target")
	ErrAskFinal     = errors.New("ask: already handled")
	ErrAskExpired   = errors.New("ask: expired")
	ErrPairBusy     = errors.New("ask: pair already has a pending request")
	ErrAskBadKey    = errors.New("ask: invalid device id")
)

// Ask is one delivered control request (relay memory only, never persisted).
type Ask struct {
	ID        string
	AskerKey  string
	TargetKey string
	AskerName string
	CreatedAt time.Time
	ExpiresAt time.Time
	State     AskState
	Consumed  bool
}

// AskStore keeps the pending request table; every transition is serialized.
type AskStore struct {
	mu    sync.Mutex
	ttl   time.Duration
	now   func() time.Time
	asks  map[string]*Ask
	pairs map[string]string // unordered pair -> ask id
}

// NewAskStore returns a store with the given lifetime (0 means 30s).
func NewAskStore(ttl time.Duration) *AskStore {
	if ttl <= 0 {
		ttl = 30 * time.Second
	}
	return &AskStore{ttl: ttl, now: time.Now, asks: map[string]*Ask{}, pairs: map[string]string{}}
}

func pairKeyOf(a, b string) string {
	if a > b {
		a, b = b, a
	}
	return a + "|" + b
}

func newAskID() string {
	var b [8]byte
	if _, err := rand.Read(b[:]); err != nil {
		return "00000000deadbeef"
	}
	return hex.EncodeToString(b[:])
}

// Begin records a pending ask. Self-ask is invalid; a pair that already has a
// pending request in either direction is rejected (no auto-negotiation).
// The second return value reports an idempotent repeat of the same direction.
func (s *AskStore) Begin(askerKey, targetKey, askerName string) (*Ask, bool, error) {
	if askerKey == "" || targetKey == "" || askerKey == targetKey {
		return nil, false, ErrAskBadKey
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	now := s.now()
	pk := pairKeyOf(askerKey, targetKey)
	if id, ok := s.pairs[pk]; ok {
		if a, found := s.asks[id]; found && a.State == AskPending && now.Before(a.ExpiresAt) {
			if a.AskerKey == askerKey && a.TargetKey == targetKey {
				return a, true, nil
			}
			return nil, false, ErrPairBusy
		}
		delete(s.pairs, pk)
	}
	a := &Ask{ID: newAskID(), AskerKey: askerKey, TargetKey: targetKey, AskerName: askerName,
		CreatedAt: now, ExpiresAt: now.Add(s.ttl)}
	s.asks[a.ID] = a
	s.pairs[pk] = a.ID
	return a, false, nil
}

// Lookup returns a copy of the ask (diagnostics only).
func (s *AskStore) Lookup(id string) (Ask, bool) {
	s.mu.Lock()
	defer s.mu.Unlock()
	a, ok := s.asks[id]
	if !ok {
		return Ask{}, false
	}
	return *a, true
}

func (s *AskStore) finish(a *Ask, st AskState) {
	a.State = st
	delete(s.pairs, pairKeyOf(a.AskerKey, a.TargetKey))
}

// Resolve applies the target's decision; senderKey is the device id of the
// registered connection that carried ASKRSP (verified by the caller).
func (s *AskStore) Resolve(id, senderKey, decision string) (*Ask, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	a, ok := s.asks[id]
	if !ok {
		return nil, ErrAskNotFound
	}
	if a.TargetKey != senderKey {
		return nil, ErrAskNotTarget
	}
	if a.State != AskPending {
		return nil, ErrAskFinal
	}
	if !s.now().Before(a.ExpiresAt) {
		s.finish(a, AskExpired)
		return nil, ErrAskExpired
	}
	if decision == "accept" {
		s.finish(a, AskAccepted)
	} else {
		s.finish(a, AskDenied)
	}
	out := *a
	return &out, nil
}

// ExpireDue marks every overdue pending ask expired and returns them so both
// sides can be notified exactly once.
func (s *AskStore) ExpireDue() []Ask {
	s.mu.Lock()
	defer s.mu.Unlock()
	now := s.now()
	var out []Ask
	for _, a := range s.asks {
		if a.State == AskPending && !now.Before(a.ExpiresAt) {
			s.finish(a, AskExpired)
			out = append(out, *a)
		}
	}
	sort.Slice(out, func(i, j int) bool { return out[i].ID < out[j].ID })
	return out
}

// TakeGrant consumes the accepted grant belonging to askerKey and returns its
// ask id exactly once.
func (s *AskStore) TakeGrant(askerKey string) (string, bool) {
	s.mu.Lock()
	defer s.mu.Unlock()
	var best *Ask
	now := s.now()
	for _, a := range s.asks {
		if a.AskerKey != askerKey || a.State != AskAccepted || a.Consumed {
			continue
		}
		if !now.Before(a.ExpiresAt) {
			continue
		}
		if best == nil || a.CreatedAt.After(best.CreatedAt) {
			best = a
		}
	}
	if best == nil {
		return "", false
	}
	best.Consumed = true
	return best.ID, true
}

// CancelKey expires pending asks touching key (disconnect / shutdown).
func (s *AskStore) CancelKey(key string) []Ask {
	s.mu.Lock()
	defer s.mu.Unlock()
	var out []Ask
	for _, a := range s.asks {
		if a.State != AskPending || (a.AskerKey != key && a.TargetKey != key) {
			continue
		}
		s.finish(a, AskExpired)
		out = append(out, *a)
	}
	sort.Slice(out, func(i, j int) bool { return out[i].ID < out[j].ID })
	return out
}

// askPruneRetention keeps a finished ask for a short grace period after its
// lifetime ends, so a late ASKRSP still resolves to ErrAskFinal/ErrAskExpired
// instead of ErrAskNotFound. After that the record is dead weight.
const askPruneRetention = 2 * time.Minute

// Prune deletes finished asks whose lifetime ended longer than
// askPruneRetention ago. Without it the store would retain every ask ever seen
// for the whole process lifetime (unbounded memory on a long-running relay).
func (s *AskStore) Prune() int {
	s.mu.Lock()
	defer s.mu.Unlock()
	cutoff := s.now().Add(-askPruneRetention)
	n := 0
	for id, a := range s.asks {
		if a.State != AskPending && a.ExpiresAt.Before(cutoff) {
			delete(s.asks, id)
			n++
		}
	}
	return n
}

// SetClock replaces the clock (tests only).
func (s *AskStore) SetClock(fn func() time.Time) {
	s.mu.Lock()
	s.now = fn
	s.mu.Unlock()
}
