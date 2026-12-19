package relay

import (
	"time"

	"rdp/relay/internal/proto"
)

// askJanitorPeriod is how often expired asks and tokens are reaped.
const askJanitorPeriod = 5 * time.Second

// startJanitor launches the single cleanup goroutine. It is started lazily on
// first use and always stopped from Shutdown, so no goroutine survives a
// server shutdown.
func (s *Server) startJanitor() {
	s.janitorOnce.Do(func() {
		s.janitorStop = make(chan struct{})
		s.wg.Add(1)
		go func() {
			defer s.wg.Done()
			t := time.NewTicker(askJanitorPeriod)
			defer t.Stop()
			for {
				select {
				case <-s.janitorStop:
					return
				case <-t.C:
					for _, a := range s.askStore().ExpireDue() {
						s.notifyAskExpired(a)
					}
					if n := s.askStore().Prune(); n > 0 {
						s.log.Debug("ask_pruned", "count", n)
					}
					// tokenStore() lazily initializes the store, so this is safe
					// even when no token was ever bound (connTokens may be nil).
					if n := s.tokenStore().ExpireDue(); n > 0 {
						s.log.Debug("token_expired", "count", n)
					}
				}
			}
		}()
	})
}

// stopJanitor is idempotent and safe to call when the janitor never started.
func (s *Server) stopJanitor() {
	if s.janitorStop != nil {
		select {
		case <-s.janitorStop:
		default:
			close(s.janitorStop)
		}
	}
}

// notifyAskExpired tells whichever side is still connected that the request is
// over. Missing peers are ignored: a disconnect already cleaned its own side.
func (s *Server) notifyAskExpired(a Ask) {
	if want := a.AskerKey; want != "" {
		if sess := s.lookupSession(want); sess != nil {
			_ = sess.send(proto.EncodeASKRSP(a.ID, "expired"))
		}
	}
	if want := a.TargetKey; want != "" {
		if sess := s.lookupSession(want); sess != nil {
			_ = sess.send(proto.EncodeASKRSP(a.ID, "expired"))
		}
	}
}

// cleanupAsksFor releases every pending request touching keyHash and revokes
// unused connection tokens. Called from the session teardown path.
//
// It must read the stores through pendingStores: the fields are written
// concurrently by the first askStore/tokenStore call, so reading them directly
// here is a data race.
func (s *Server) cleanupAsksFor(keyHash string) {
	asks, tokens := s.pendingStores()
	if asks != nil {
		for _, a := range asks.CancelKey(keyHash) {
			s.notifyAskExpired(a)
		}
	}
	if tokens != nil {
		if n := tokens.RevokeByKey(keyHash); n > 0 {
			s.log.Info("token_revoked", "keyHash", keyHash, "count", n)
		}
	}
}
