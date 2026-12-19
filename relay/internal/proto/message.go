package proto

import (
	"strconv"
	"strings"
)

// Kind enumerates the PROTO-1 handshake / control message kinds.
type Kind uint8

// Message kinds. KindREG, KindCONN and KindSLOT may only appear as the first
// line of a connection (they select the connection role); KindPING, KindPONG
// and KindBYE are control-channel messages only (PROTOCOL.md §4, §5).
const (
	KindUnknown Kind = iota
	KindREG
	KindCONN
	KindSLOT
	KindPING
	KindPONG
	KindBYE
)

// String returns the wire keyword of the kind ("" for KindUnknown).
func (k Kind) String() string {
	switch k {
	case KindREG:
		return "REG"
	case KindCONN:
		return "CONN"
	case KindSLOT:
		return "SLOT"
	case KindPING:
		return "PING"
	case KindPONG:
		return "PONG"
	case KindBYE:
		return "BYE"
	default:
		return ""
	}
}

// Message is a parsed handshake or control line.
//
// It intentionally carries no raw line: a REG line contains the KEY, and the
// KEY must never be logged or retained (PROTOCOL.md §3, §12). LineLen is safe
// to log.
type Message struct {
	Kind      Kind
	Version   int
	Key       string // REG / CONN only — never log
	Name      string // serverName (REG) / clientName (CONN)
	Token     string // slotToken (SLOT)
	ConnToken string // one-time connection token (CONN conn=<token>), never logged
	JoinID    string // joinID (SLOT)
	LineLen   int
}

// splitFields validates §2 encoding (printable ASCII, single-space separated,
// no empty fields) and splits the line.
func splitFields(line []byte) ([]string, *Error) {
	if len(line) == 0 {
		return nil, E(CodeBadMessage, "empty line")
	}
	if !ValidLine(line) {
		return nil, E(CodeBadMessage, "charset not printable ascii")
	}
	fields := strings.Split(string(line), " ")
	for _, f := range fields {
		if f == "" {
			return nil, E(CodeBadMessage, "empty field")
		}
	}
	return fields, nil
}

// parseVersion validates the version field. A syntactically valid but different
// version is CodeBadVersion (1001); a non-numeric field is CodeBadMessage.
func parseVersion(s string) (int, *Error) {
	if s == "" {
		return 0, E(CodeBadMessage, "missing version")
	}
	if len(s) > 1 && s[0] == '0' {
		// Canonical decimal only: "01" is not the version field "1".
		return 0, E(CodeBadMessage, "version leading zero")
	}
	n := 0
	for i := 0; i < len(s); i++ {
		c := s[i]
		if c < '0' || c > '9' {
			return 0, E(CodeBadMessage, "version not decimal")
		}
		n = n*10 + int(c-'0')
		if n > 9999 {
			return 0, E(CodeBadMessage, "version out of range")
		}
	}
	if n != Version {
		return n, E(CodeBadVersion, "version not 1")
	}
	return n, nil
}

// ParseHandshake parses the first line of a connection. Only REG, CONN and SLOT
// are legal there. A control-only message (PING/PONG/BYE) as first line is a
// role violation -> 1012; an unknown keyword or malformed line -> 1002.
//
// Identifier syntax:
//   - key           invalid  -> 1003 INVALID_KEY
//   - serverName/clientName invalid -> 1002 (syntax)
//   - slotToken     invalid  -> 1004 BAD_SLOT (credential cannot be valid)
//   - joinID        invalid  -> 1002 (syntax); well formed but unknown -> 1006
func ParseHandshake(line []byte) (Message, *Error) {
	msg := Message{LineLen: len(line)}
	fields, perr := splitFields(line)
	if perr != nil {
		return msg, perr
	}
	switch fields[0] {
	case "REG", "CONN":
		// CONN may carry one optional trailing "conn=<token>" field (C1
		// one-time connection token); REG must stay exactly four fields.
		if len(fields) != 4 && !(fields[0] == "CONN" && len(fields) == 5) {
			return msg, E(CodeBadMessage, "expect 4 fields")
		}
		msg.Kind = KindREG
		if fields[0] == "CONN" {
			msg.Kind = KindCONN
		}
		v, perr := parseVersion(fields[1])
		if perr != nil {
			return msg, perr
		}
		msg.Version = v
		if !ValidKey(fields[2]) {
			return msg, E(CodeInvalidKey, "key syntax or length")
		}
		msg.Key = fields[2]
		if !ValidName(fields[3]) {
			return msg, E(CodeBadMessage, "name syntax")
		}
		msg.Name = fields[3]
		if len(fields) == 5 {
			if !strings.HasPrefix(fields[4], "conn=") || !connTokRe.MatchString(strings.TrimPrefix(fields[4], "conn=")) {
				return msg, E(CodeBadMessage, "conn token syntax")
			}
			msg.ConnToken = strings.TrimPrefix(fields[4], "conn=")
		}
		return msg, nil
	case "SLOT":
		if len(fields) != 4 {
			return msg, E(CodeBadMessage, "expect 4 fields")
		}
		msg.Kind = KindSLOT
		v, perr := parseVersion(fields[1])
		if perr != nil {
			return msg, perr
		}
		msg.Version = v
		if !ValidSlotToken(fields[2]) {
			return msg, E(CodeBadSlot, "slot token syntax")
		}
		msg.Token = fields[2]
		// joinID syntax is intentionally opaque here: the session layer checks
		// it only *after* the slotToken lookup, so a bad credential always
		// wins with 1004 and a bad routing key yields 1006 (PROTOCOL §4.2.2).
		msg.JoinID = fields[3]
		return msg, nil
	case "PING", "PONG", "BYE":
		return msg, E(CodeBadRole, "control message as first line")
	default:
		return msg, E(CodeBadMessage, "unknown keyword")
	}
}

// ParseControl parses one line received on an established control channel.
//
// PING/PONG/BYE are returned as messages. Handshake directives (REG/CONN/SLOT)
// are a role violation -> 1012. Any other keyword is returned as KindUnknown
// with a nil error: PROTOCOL.md §5 requires unknown control messages to be
// ignored (and logged at debug level) for forward compatibility.
func ParseControl(line []byte) (Message, *Error) {
	msg := Message{LineLen: len(line)}
	fields, perr := splitFields(line)
	if perr != nil {
		return msg, perr
	}
	switch fields[0] {
	case "PING", "PONG", "BYE":
		// PROTO-1 v1.0.3 §5: every message carries the version as field 2.
		if len(fields) != 2 {
			return msg, E(CodeBadMessage, "control message expects a version field")
		}
		v, perr := parseVersion(fields[1])
		if perr != nil {
			return msg, perr
		}
		msg.Version = v
		msg.Kind = KindPING
		switch fields[0] {
		case "PONG":
			msg.Kind = KindPONG
		case "BYE":
			msg.Kind = KindBYE
		}
		return msg, nil
	case "REG", "CONN", "SLOT":
		return msg, E(CodeBadRole, "handshake message on control channel")
	default:
		msg.Kind = KindUnknown
		return msg, nil
	}
}

// ---- encoders (all include CRLF) ----

// EncodeOK encodes the REG acknowledgement:
// OK 1 <sessionID> <slotToken> <ttlSec>
func EncodeOK(sessionID, slotToken string, ttlSec int) []byte {
	return []byte("OK " + strconv.Itoa(Version) + " " + sessionID + " " + slotToken + " " + strconv.Itoa(ttlSec) + CRLF)
}

// EncodeSlotOK encodes the empty SLOT acknowledgement: OK 1
func EncodeSlotOK() []byte {
	return []byte("OK " + strconv.Itoa(Version) + CRLF)
}

// EncodeWAIT encodes WAIT 1 <joinID> <waitTimeoutSec>.
func EncodeWAIT(joinID string, waitSec int) []byte {
	return []byte("WAIT " + strconv.Itoa(Version) + " " + joinID + " " + strconv.Itoa(waitSec) + CRLF)
}

// EncodeMATCH encodes MATCH 1 <joinID>.
func EncodeMATCH(joinID string) []byte {
	return []byte("MATCH " + strconv.Itoa(Version) + " " + joinID + CRLF)
}

// EncodeJOINWithGrant encodes the extended control-channel line
//
//	JOIN 1 <joinID> <clientName> askgrant=<askId>
//
// The extra field is written only by the relay, and only when a control
// request has been accepted for this pairing. EncodeJOIN keeps emitting the
// original three-field form so ordinary connections are byte-identical.
func EncodeJOINWithGrant(joinID, clientName, askID string) []byte {
	return []byte("JOIN " + strconv.Itoa(Version) + " " + joinID + " " + clientName + " askgrant=" + askID + CRLF)
}

// EncodeJOIN encodes the control-channel JOIN 1 <joinID> <clientName>.
func EncodeJOIN(joinID, clientName string) []byte {
	return []byte("JOIN " + strconv.Itoa(Version) + " " + joinID + " " + clientName + CRLF)
}

// EncodeERR encodes ERR 1 <code> <text>.
func EncodeERR(code Code) []byte {
	return []byte("ERR " + strconv.Itoa(Version) + " " + strconv.Itoa(int(code)) + " " + code.Text() + CRLF)
}

// EncodePING encodes the keepalive probe: PING 1.
func EncodePING() []byte { return []byte("PING " + strconv.Itoa(Version) + CRLF) }

// EncodePONG encodes the keepalive answer: PONG 1.
func EncodePONG() []byte { return []byte("PONG " + strconv.Itoa(Version) + CRLF) }

// EncodeBYE encodes the graceful-shutdown notification: BYE 1.
func EncodeBYE() []byte { return []byte("BYE " + strconv.Itoa(Version) + CRLF) }
