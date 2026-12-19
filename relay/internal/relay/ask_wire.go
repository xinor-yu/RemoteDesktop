package relay

import (
	"strings"
	"time"

	"rdp/relay/internal/proto"
)

// askTTL is the lifetime of one control request (PROTOCOL.md extension).
const askTTL = 30 * time.Second

// askStore returns the server-wide pending request table, created on first use
// so the constructor does not need to know about this feature.
func (s *Server) askStore() *AskStore {
	s.storeMu.Lock()
	if s.asks == nil {
		s.asks = NewAskStore(askTTL)
	}
	asks := s.asks
	s.storeMu.Unlock()
	// startJanitor is Once-guarded and idempotent; call it outside the lock so
	// the janitor goroutine never blocks on storeMu.
	s.startJanitor()
	return asks
}

func (s *Server) tokenStore() *ConnTokenStore {
	s.storeMu.Lock()
	defer s.storeMu.Unlock()
	if s.connTokens == nil {
		s.connTokens = NewConnTokenStore(0)
	}
	return s.connTokens
}

// pendingStores returns the lazily created stores without creating them. The
// teardown path must not allocate: it can run concurrently with Shutdown, and
// creating the ask store would also start the janitor goroutine.
func (s *Server) pendingStores() (*AskStore, *ConnTokenStore) {
	s.storeMu.Lock()
	defer s.storeMu.Unlock()
	return s.asks, s.connTokens
}

// handleAskLine dispatches one control line that belongs to the ASK extension.
// It reports whether the line was consumed; unknown lines fall through to the
// regular control parser so ordinary PROTO-1 traffic is untouched.
func (s *Server) handleAskLine(sess *session, line string) bool {
	switch {
	case strings.HasPrefix(line, "ASK "):
		s.handleAsk(sess, line)
		return true
	case strings.HasPrefix(line, "ASKRSP "):
		s.handleAskRsp(sess, line)
		return true
	case strings.HasPrefix(line, "HELP "):
		s.handleHelp(sess, line)
		return true
	}
	return false
}

// handleHelp forwards a reverse-assistance request ("please control my PC"):
//
//	HELP 1 <targetKey> <fromId> <fromName>   ->  target receives: HELPREQ 1 <fromId> <fromName>
func (s *Server) handleHelp(sess *session, line string) {
	fields := strings.Split(line, " ")
	if len(fields) != 5 || fields[0] != "HELP" || fields[1] != "1" || fields[2] == "" || fields[3] == "" {
		_ = sess.send(proto.EncodeERR(proto.CodeBadMessage))
		return
	}
	target := s.lookupSession(proto.KeyHash(fields[2]))
	if target == sess {
		_ = sess.send(proto.EncodeERR(proto.CodeAskSelf))
		return
	}
	if target == nil {
		_ = sess.send(proto.EncodeERR(proto.CodeAskTargetOffline))
		return
	}
	reqLine := []byte("HELPREQ 1 " + fields[3] + " " + fields[4] + "\r\n")
	if derr := target.send(reqLine); derr != nil {
		_ = sess.send(proto.EncodeERR(proto.CodeAskTargetOffline))
		return
	}
	_ = sess.send([]byte("HELPED 1\r\n"))
}

// handleAsk delivers "please control me" from this session to targetKey.
// The asker identity is always sess.keyHash: the wire carries only the target.
func (s *Server) handleAsk(sess *session, line string) {
	m, perr := proto.ParseAskLine(line)
	if perr != nil {
		_ = sess.send(proto.EncodeERR(perr.Code))
		return
	}
	if target := s.lookupSession(proto.KeyHash(m.TargetKey)); target == sess {
		_ = sess.send(proto.EncodeERR(proto.CodeAskSelf))
		return
	}
	target := s.lookupSession(proto.KeyHash(m.TargetKey))
	if target == nil {
		_ = sess.send(proto.EncodeERR(proto.CodeAskTargetOffline))
		return
	}
	ask, _, err := s.askStore().Begin(sess.keyHash, target.keyHash, m.AskerName)
	switch err {
	case nil:
	case ErrPairBusy:
		_ = sess.send(proto.EncodeERR(proto.CodeAskPendingExists))
		return
	case ErrAskBadKey:
		_ = sess.send(proto.EncodeERR(proto.CodeAskSelf))
		return
	default:
		_ = sess.send(proto.EncodeERR(proto.CodeBadMessage))
		return
	}
	// Deliver first: if the target write fails the pending ask must not linger.
	if derr := target.send(proto.EncodeASKREQ(ask.ID, sess.keyHash, m.AskerName)); derr != nil {
		s.askStore().CancelKey(sess.keyHash)
		_ = sess.send(proto.EncodeERR(proto.CodeAskTargetOffline))
		return
	}
	if aerr := sess.send(proto.EncodeASKED(ask.ID)); aerr != nil {
		// The asker is gone; drop the request so the target is not left waiting.
		s.askStore().CancelKey(sess.keyHash)
		if target != nil {
			_ = target.send(proto.EncodeASKRSP(ask.ID, "expired"))
		}
	}
}

// handleAskRsp applies the target's decision and forwards it to the asker.
// The responder identity is sess.keyHash, never a wire field.
func (s *Server) handleAskRsp(sess *session, line string) {
	m, perr := proto.ParseAskLine(line)
	if perr != nil {
		_ = sess.send(proto.EncodeERR(perr.Code))
		return
	}
	ask, err := s.askStore().Resolve(m.AskID, sess.keyHash, m.Decision)
	switch err {
	case nil:
	case ErrAskNotFound:
		_ = sess.send(proto.EncodeERR(proto.CodeAskNotFound))
		return
	case ErrAskNotTarget, ErrAskFinal:
		_ = sess.send(proto.EncodeERR(proto.CodeBadRole))
		return
	case ErrAskExpired:
		_ = sess.send(proto.EncodeASKRSP(m.AskID, "expired"))
		return
	}
	// Accept must hand the target a one-time connection token; without it the
	// acceptance is unusable, so never report a bare "accept".
	decision := m.Decision
	connTok := ""
	if decision == "accept" {
		tok, terr := // The device that will dial in is the asked target; the device that will be
			// connected to is the asker.
			s.tokenStore().Bind(ask.ID, ask.AskerKey, ask.TargetKey)
		if terr != nil {
			s.log.Error("ask_token_bind_failed", "ask", ask.ID, "err", terr.Error())
			decision = "deny"
		} else {
			connTok = tok
		}
	}
	// Forward the outcome to the asker when it is still connected.
	if asker := s.lookupSession(ask.AskerKey); asker != nil {
		if decision == "accept" {
			_ = asker.send(proto.EncodeASKRSPWithToken(ask.ID, decision, connTok))
		} else {
			_ = asker.send(proto.EncodeASKRSP(ask.ID, decision))
		}
	}
	if err != nil {
		_ = sess.send(proto.EncodeERR(proto.CodeBadMessage))
	}
}
