package relay

import (
	"crypto/rand"
	"encoding/hex"
	"errors"
	"sync"
	"time"
)

// ConnToken errors.
var (
	ErrTokenUnknown = errors.New("token: unknown")
	ErrTokenExpired = errors.New("token: expired")
	ErrTokenTarget  = errors.New("token: target mismatch")
	ErrTokenUsed    = errors.New("token: already used")
)

// ConnToken is the C1 one-time connection token issued when a control request
// is accepted. It is bound to askId + askerKey + targetKey and may be consumed
// exactly once, so the relay never has to guess "who connected".
type ConnToken struct {
	Value     string
	AskID     string
	AskerKey  string
	TargetKey string
	ExpiresAt time.Time
	Used      bool
}

// ConnTokenStore hands out and consumes connection tokens.
type ConnTokenStore struct {
	mu     sync.Mutex
	ttl    time.Duration
	now    func() time.Time
	byVal  map[string]*ConnToken
	byAsk  map[string]string // askID -> token value (one live token per ask)
}

// NewConnTokenStore creates a store; ttl <= 0 means 60s.
func NewConnTokenStore(ttl time.Duration) *ConnTokenStore {
	if ttl <= 0 {
		ttl = 60 * time.Second
	}
	return &ConnTokenStore{ttl: ttl, now: time.Now,
		byVal: map[string]*ConnToken{}, byAsk: map[string]string{}}
}

func newTokenValue() (string, error) {
	var b [16]byte
	if _, err := rand.Read(b[:]); err != nil {
		return "", err
	}
	return hex.EncodeToString(b[:]), nil
}

// Bind issues a token for an accepted ask. Re-binding the same ask invalidates
// the previous token, so an ask never has two live tokens.
func (s *ConnTokenStore) Bind(askID, askerKey, targetKey string) (string, error) {
	v, err := newTokenValue()
	if err != nil {
		return "", err
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	if old, ok := s.byAsk[askID]; ok {
		delete(s.byVal, old)
	}
	now := s.now()
	s.byVal[v] = &ConnToken{Value: v, AskID: askID, AskerKey: askerKey, TargetKey: targetKey,
		ExpiresAt: now.Add(s.ttl)}
	s.byAsk[askID] = v
	return v, nil
}

// Consume validates and atomically consumes a token for targetKey.
func (s *ConnTokenStore) Consume(value, targetKey string) (string, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	t, ok := s.byVal[value]
	if !ok {
		return "", ErrTokenUnknown
	}
	if t.Used {
		return "", ErrTokenUsed
	}
	if !s.now().Before(t.ExpiresAt) {
		return "", ErrTokenExpired
	}
	if t.TargetKey != targetKey {
		return "", ErrTokenTarget
	}
	t.Used = true
	delete(s.byAsk, t.AskID)
	return t.AskID, nil
}

// ExpireDue drops every unused token past its deadline and returns how many
// were removed. Consumed tokens are already gone from the maps.
func (s *ConnTokenStore) ExpireDue() int {
	s.mu.Lock()
	defer s.mu.Unlock()
	now := s.now()
	n := 0
	for v, t := range s.byVal {
		if t.Used || now.Before(t.ExpiresAt) {
			continue
		}
		delete(s.byVal, v)
		delete(s.byAsk, t.AskID)
		n++
	}
	return n
}

// RevokeByKey drops unused tokens bound to key (disconnect path). Consumed
// tokens are never restored.
func (s *ConnTokenStore) RevokeByKey(key string) int {
	s.mu.Lock()
	defer s.mu.Unlock()
	n := 0
	for v, t := range s.byVal {
		if t.Used || (t.AskerKey != key && t.TargetKey != key) {
			continue
		}
		delete(s.byVal, v)
		delete(s.byAsk, t.AskID)
		n++
	}
	return n
}

// Pending reports how many unused tokens are still live (diagnostics/tests).
func (s *ConnTokenStore) Pending() int {
	s.mu.Lock()
	defer s.mu.Unlock()
	return len(s.byVal)
}

// SetClock replaces the clock (tests only).
func (s *ConnTokenStore) SetClock(fn func() time.Time) {
	s.mu.Lock()
	s.now = fn
	s.mu.Unlock()
}

