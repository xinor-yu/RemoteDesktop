package proto

import (
	"crypto/rand"
	"crypto/sha256"
	"encoding/hex"
)

// Identifier syntax from PROTOCOL.md §3.
const (
	KeyMinLen      = 8
	KeyMaxLen      = 64
	NameMaxLen     = 32
	SessionIDBytes = 8  // 16 lowercase hex chars
	SlotTokenBytes = 16 // 32 lowercase hex chars
	JoinIDBytes    = 8  // 16 lowercase hex chars
)

func isAlphaNum(c byte) bool {
	return c >= 'A' && c <= 'Z' || c >= 'a' && c <= 'z' || c >= '0' && c <= '9'
}

// isLowerHex reports whether c is [0-9a-f]. PROTO-1 identifiers are lowercase.
func isLowerHex(c byte) bool {
	return c >= '0' && c <= '9' || c >= 'a' && c <= 'f'
}

func allHex(s string) bool {
	for i := 0; i < len(s); i++ {
		if !isLowerHex(s[i]) {
			return false
		}
	}
	return true
}

// ValidKey reports whether key matches [A-Za-z0-9_-]{8,64} (§3).
func ValidKey(key string) bool {
	if len(key) < KeyMinLen || len(key) > KeyMaxLen {
		return false
	}
	for i := 0; i < len(key); i++ {
		c := key[i]
		if !isAlphaNum(c) && c != '_' && c != '-' {
			return false
		}
	}
	return true
}

// ValidName reports whether a serverName/clientName matches
// [A-Za-z0-9_.-]{1,32} (§3).
func ValidName(name string) bool {
	if len(name) == 0 || len(name) > NameMaxLen {
		return false
	}
	for i := 0; i < len(name); i++ {
		c := name[i]
		if !isAlphaNum(c) && c != '_' && c != '-' && c != '.' {
			return false
		}
	}
	return true
}

// ValidSessionID reports whether s is a 16 character lowercase hex sessionID.
func ValidSessionID(s string) bool {
	return len(s) == 2*SessionIDBytes && allHex(s)
}

// ValidJoinID reports whether s is a 16 character lowercase hex joinID.
func ValidJoinID(s string) bool {
	return len(s) == 2*JoinIDBytes && allHex(s)
}

// ValidSlotToken reports whether s is a 32 character lowercase hex slotToken.
func ValidSlotToken(s string) bool {
	return len(s) == 2*SlotTokenBytes && allHex(s)
}

// KeyHash returns the only derivation of a KEY that the relay may keep or log:
// the first 8 bytes of sha256(key) as lowercase hex (16 characters, §3, §12).
func KeyHash(key string) string {
	sum := sha256.Sum256([]byte(key))
	return hex.EncodeToString(sum[:8])
}

// NewID returns n cryptographically random bytes encoded as lowercase hex.
// n must be in [1,32].
func NewID(n int) (string, error) {
	if n < 1 || n > 32 {
		return "", E(CodeBadMessage, "id size out of range")
	}
	buf := make([]byte, n)
	if _, err := rand.Read(buf); err != nil {
		return "", err
	}
	return hex.EncodeToString(buf), nil
}

// NewSessionID returns a fresh 16 hex character sessionID.
func NewSessionID() (string, error) { return NewID(SessionIDBytes) }

// NewSlotToken returns a fresh 32 hex character slotToken.
func NewSlotToken() (string, error) { return NewID(SlotTokenBytes) }

// NewJoinID returns a fresh 16 hex character joinID.
func NewJoinID() (string, error) { return NewID(JoinIDBytes) }

// ValidLine reports whether every byte of line is in the printable ASCII range
// 0x20..0x7E required by §2 (no TAB, no CR/LF, no high-bit bytes).
func ValidLine(line []byte) bool {
	for _, b := range line {
		if b < 0x20 || b > 0x7e {
			return false
		}
	}
	return true
}
