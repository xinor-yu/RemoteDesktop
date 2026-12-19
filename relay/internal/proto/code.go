// Package proto implements the PROTO-1 handshake line protocol defined in
// docs/PROTOCOL.md (§2 framing, §3 identifiers, §4 handshake, §5 control
// messages, §11 error codes).
//
// The package is deliberately transport-agnostic: it only parses and encodes
// ASCII lines. Relay session logic lives in internal/relay.
package proto

import "fmt"

const (
	// Version is the only protocol version understood by this implementation
	// (PROTOCOL.md §13: the second field of the first handshake line).
	Version = 1

	// MaxLineBytes is the hard default upper bound of one handshake line
	// including the trailing CRLF (PROTOCOL.md §2, §9 maxLineBytes).
	MaxLineBytes = 512

	// CRLF terminates every handshake line.
	CRLF = "\r\n"
)

// Code is a stable PROTO-1 error code (PROTOCOL.md §11).
type Code int

// Error codes from PROTOCOL.md §11. Never renumber: these values are on the wire.
const (
	CodeBadVersion   Code = 1001 // BAD_VERSION  version != 1
	CodeBadMessage   Code = 1002 // BAD_MESSAGE  syntax / field count / charset / line too long
	CodeInvalidKey   Code = 1003 // INVALID_KEY  key length or charset invalid
	CodeBadSlot      Code = 1004 // BAD_SLOT     slotToken mismatch or expired
	CodeNoServer     Code = 1005 // NO_SERVER    no active control channel for the key
	CodeStaleJoin    Code = 1006 // STALE_JOIN   unknown or expired joinID
	CodeTimeout      Code = 1008 // TIMEOUT      a handshake/attach timeout expired
	CodeLimit        Code = 1010 // LIMIT        pending/client/slot limit exceeded
	CodeShuttingDown Code = 1011 // SHUTTING_DOWN relay is stopping
	CodeBadRole      Code = 1012 // BAD_ROLE     message not allowed for this role/state
	CodeSuperseded   Code = 1013 // SUPERSEDED   a newer control channel took over the key

	// Control-request (ASK) extension. Free slots only: 1007 and 1009 are
	// unused, 1014+ were never allocated.
	CodeAskPendingExists Code = 1009 // ASK_PENDING_EXISTS the pair already has a pending request
	CodeAskSelf          Code = 1014 // ASK_SELF           a device cannot ask itself
	CodeAskTargetOffline Code = 1015 // ASK_TARGET_OFFLINE target has no active control channel
	CodeAskNotFound      Code = 1016 // ASK_NOT_FOUND      unknown ask id
	CodeUnauthorized     Code = 1007 // UNAUTHORIZED       missing or invalid relay auth token
)

// Text returns the canonical short identifier of the code as used on the wire
// and in logs, e.g. "INVALID_KEY". Text is restricted to [A-Z0-9_].
func (c Code) Text() string {
	switch c {
	case CodeAskPendingExists:
		return "ASK_PENDING_EXISTS"
	case CodeAskSelf:
		return "ASK_SELF"
	case CodeAskTargetOffline:
		return "ASK_TARGET_OFFLINE"
	case CodeAskNotFound:
		return "ASK_NOT_FOUND"
	case CodeUnauthorized:
		return "UNAUTHORIZED"
	case CodeBadVersion:
		return "BAD_VERSION"
	case CodeBadMessage:
		return "BAD_MESSAGE"
	case CodeInvalidKey:
		return "INVALID_KEY"
	case CodeBadSlot:
		return "BAD_SLOT"
	case CodeNoServer:
		return "NO_SERVER"
	case CodeStaleJoin:
		return "STALE_JOIN"
	case CodeTimeout:
		return "TIMEOUT"
	case CodeLimit:
		return "LIMIT"
	case CodeShuttingDown:
		return "SHUTTING_DOWN"
	case CodeBadRole:
		return "BAD_ROLE"
	case CodeSuperseded:
		return "SUPERSEDED"
	default:
		return "ERROR"
	}
}

// Known reports whether c is one of the PROTO-1 codes.
func (c Code) Known() bool {
	return c.Text() != "ERROR"
}

// Error carries a stable protocol code plus a diagnostic detail that is safe
// to log (it must never contain the KEY or any peer payload).
type Error struct {
	Code   Code
	Detail string
}

func (e *Error) Error() string {
	return fmt.Sprintf("%s (%d): %s", e.Code.Text(), int(e.Code), e.Detail)
}

// E builds a protocol error.
func E(c Code, detail string) *Error {
	return &Error{Code: c, Detail: detail}
}

// CodeOf extracts a Code from err. It reports false for non-protocol errors
// (for those the caller decides locally, e.g. IO errors).
func CodeOf(err error) (Code, bool) {
	if e, ok := err.(*Error); ok {
		return e.Code, true
	}
	return 0, false
}

