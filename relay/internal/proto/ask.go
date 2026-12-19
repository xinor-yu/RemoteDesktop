package proto

import (
	"regexp"
	"strconv"
	"strings"
)

// Control-request messages (PROTO-1 extension; version stays 1):
//
//	ASK    1 <targetKey> <askerName>        client -> relay (identity from the connection)
//	ASKED  1 <askId>                        relay  -> client
//	ASKREQ 1 <askId> <askerKey> <askerName> relay  -> target
//	ASKRSP 1 <askId> accept|deny|expired    target -> relay -> asker
//
// The JOIN line gains one optional trailing field "askgrant=<askId>". It is
// written by the relay only, never supplied by a client.

var (
	askKeyRe  = regexp.MustCompile(`^[A-Za-z0-9_-]{8,64}$`)
	askIDRe   = regexp.MustCompile(`^[0-9a-f]{16}$`)
	connTokRe = regexp.MustCompile(`^[0-9a-f]{32}$`) // C1 one-time connection token
	askNameRe = regexp.MustCompile(`^[^\x00-\x1f]{1,64}$`)
)

// AskMsg is one parsed control-request line.
type AskMsg struct {
	Kind      string // ASK, ASKED, ASKREQ, ASKRSP
	AskID     string
	TargetKey string // ASK only: the device the request is addressed to
	AskerKey  string // ASKREQ only: filled by the relay, never by the client
	AskerName string
	Decision  string // accept, deny, expired (ASKRSP only)
	ConnToken string // ASKRSP accept only: relay-issued one-time token
}

func encodeAskLine(kind string, parts ...string) []byte {
	return []byte(kind + " " + strconv.Itoa(Version) + " " + strings.Join(parts, " ") + CRLF)
}

// EncodeASK asks the relay to deliver a control request for targetKey. The
// asker identity is never taken from the wire: the relay binds it to the
// authenticated control connection that sent the line.
func EncodeASK(targetKey, askerName string) []byte {
	return encodeAskLine("ASK", targetKey, askerName)
}

// EncodeASKED acknowledges that ASK has been delivered to the target.
func EncodeASKED(askID string) []byte { return encodeAskLine("ASKED", askID) }

// EncodeASKREQ forwards a delivered request to the target control connection.
func EncodeASKREQ(askID, askerKey, askerName string) []byte {
	return encodeAskLine("ASKREQ", askID, askerKey, askerName)
}

// EncodeASKRSP carries accept/deny/expired in either direction.
func EncodeASKRSP(askID, decision string) []byte {
	return encodeAskLine("ASKRSP", askID, decision)
}

// EncodeASKRSPWithToken is the relay-only accept form carrying the one-time
// connection token the target must present in CONN.
func EncodeASKRSPWithToken(askID, decision, token string) []byte {
	return []byte("ASKRSP " + strconv.Itoa(Version) + " " + askID + " " + decision + " conn=" + token + CRLF)
}

// ParseAskLine parses one of the four control-request lines.
func ParseAskLine(line string) (*AskMsg, *Error) {
	fields := strings.Fields(strings.TrimRight(line, "\r\n"))
	if len(fields) < 2 {
		return nil, E(CodeBadMessage, "ask: missing version")
	}
	v, perr := parseVersion(fields[1])
	if perr != nil {
		return nil, perr
	}
	if v != Version {
		return nil, E(CodeBadVersion, "ask: version")
	}
	m := &AskMsg{Kind: fields[0]}
	switch fields[0] {
	case "ASK":
		if len(fields) != 4 || !askKeyRe.MatchString(fields[2]) || !askNameRe.MatchString(fields[3]) {
			return nil, E(CodeBadMessage, "ask: fields")
		}
		m.TargetKey, m.AskerName = fields[2], fields[3]
	case "ASKED":
		if len(fields) != 3 || !askIDRe.MatchString(fields[2]) {
			return nil, E(CodeBadMessage, "asked: fields")
		}
		m.AskID = fields[2]
	case "ASKREQ":
		if len(fields) != 5 || !askIDRe.MatchString(fields[2]) || !askKeyRe.MatchString(fields[3]) ||
			!askNameRe.MatchString(fields[4]) {
			return nil, E(CodeBadMessage, "askreq: fields")
		}
		m.AskID, m.AskerKey, m.AskerName = fields[2], fields[3], fields[4]
	case "ASKRSP":
		// ASKRSP 1 <askId> accept conn=<token> is the relay-issued form; the
		// client never sends the conn= form back to the relay.
		if (len(fields) != 4 && len(fields) != 5) || !askIDRe.MatchString(fields[2]) {
			return nil, E(CodeBadMessage, "askrsp: fields")
		}
		if len(fields) == 5 {
			if !strings.HasPrefix(fields[4], "conn=") || !connTokRe.MatchString(strings.TrimPrefix(fields[4], "conn=")) {
				return nil, E(CodeBadMessage, "askrsp: conn token")
			}
			m.ConnToken = strings.TrimPrefix(fields[4], "conn=")
		}
		switch fields[3] {
		case "accept", "deny", "expired":
		default:
			return nil, E(CodeBadMessage, "askrsp: decision")
		}
		m.AskID, m.Decision = fields[2], fields[3]
	default:
		return nil, E(CodeBadMessage, "ask: kind")
	}
	return m, nil
}




