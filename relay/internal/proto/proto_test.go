package proto

import (
	"bufio"
	"bytes"
	"errors"
	"io"
	"strings"
	"testing"
)

// validSlotToken / validJoinID are syntactically valid identifiers used by the
// table tests.
const (
	validSlotToken = "0123456789abcdef0123456789abcdef"
	validJoinID    = "0123456789abcdef"
)

// codeOf reads the code of a parser result. The parser returns the concrete
// *Error type (nil on success), never a nil interface, so take it directly.
func codeOf(t *testing.T, perr *Error) Code {
	t.Helper()
	if perr == nil {
		t.Fatalf("expected a protocol error, got nil")
	}
	return perr.Code
}

// TestParseHandshake is the table-driven conformance test for the first
// handshake line (PROTOCOL.md §2/§3/§4/§11).
func TestParseHandshake(t *testing.T) {
	tests := []struct {
		name    string
		line    string
		want    Kind
		wantErr Code // 0 means success
		check   func(t *testing.T, m Message)
	}{
		{name: "reg ok", line: "REG 1 abcdefgh srv-1", want: KindREG, check: func(t *testing.T, m Message) {
			if m.Version != 1 || m.Key != "abcdefgh" || m.Name != "srv-1" {
				t.Fatalf("unexpected message: %+v", m)
			}
			if m.LineLen != len("REG 1 abcdefgh srv-1") {
				t.Fatalf("LineLen=%d", m.LineLen)
			}
		}},
		{name: "conn ok max name", line: "CONN 1 Abcdefg_9 a2345678901234567890123456789012", want: KindCONN, check: func(t *testing.T, m Message) {
			if m.Kind != KindCONN || m.Key != "Abcdefg_9" {
				t.Fatalf("unexpected message: %+v", m)
			}
		}},
		{name: "slot ok", line: "SLOT 1 " + validSlotToken + " " + validJoinID, want: KindSLOT, check: func(t *testing.T, m Message) {
			if m.Token != validSlotToken || m.JoinID != validJoinID {
				t.Fatalf("unexpected message: %+v", m)
			}
		}},
		{name: "key too short", line: "REG 1 abc X", wantErr: CodeInvalidKey},
		{name: "key empty", line: "REG 1  X", wantErr: CodeBadMessage}, // double space -> empty field
		{name: "key too long", line: "REG 1 " + strings.Repeat("a", 65) + " X", wantErr: CodeInvalidKey},
		{name: "key bad charset", line: "REG 1 abcdefg! X", wantErr: CodeInvalidKey},
		{name: "key space", line: "REG 1 abc defgh X", wantErr: CodeBadMessage}, // 5 fields
		{name: "version 2", line: "REG 2 abcdefgh X", wantErr: CodeBadVersion},
		{name: "version 0", line: "REG 0 abcdefgh X", wantErr: CodeBadVersion},
		{name: "version 01", line: "REG 01 abcdefgh X", wantErr: CodeBadMessage},
		{name: "version alpha", line: "REG x abcdefgh X", wantErr: CodeBadMessage},
		{name: "version negative", line: "REG -1 abcdefgh X", wantErr: CodeBadMessage},
		{name: "too few fields", line: "REG 1 abcdefgh", wantErr: CodeBadMessage},
		{name: "too many fields", line: "REG 1 abcdefgh X extra", wantErr: CodeBadMessage},
		{name: "double space", line: "REG  1 abcdefgh X", wantErr: CodeBadMessage},
		{name: "tab separator", line: "REG\t1 abcdefgh X", wantErr: CodeBadMessage},
		{name: "lowercase keyword", line: "reg 1 abcdefgh X", wantErr: CodeBadMessage},
		{name: "unknown keyword", line: "HELLO 1 abcdefgh X", wantErr: CodeBadMessage},
		{name: "empty line", line: "", wantErr: CodeBadMessage},
		{name: "high bit byte", line: "REG 1 abcdefg\u00e9 X", wantErr: CodeBadMessage},
		{name: "ping as first line", line: "PING", wantErr: CodeBadRole},
		{name: "pong as first line", line: "PONG", wantErr: CodeBadRole},
		{name: "bye as first line", line: "BYE", wantErr: CodeBadRole},
		{name: "name bad charset", line: "REG 1 abcdefgh bad*name", wantErr: CodeBadMessage},
		{name: "name too long", line: "REG 1 abcdefgh " + strings.Repeat("a", 33), wantErr: CodeBadMessage},
		{name: "name empty", line: "REG 1 abcdefgh ", wantErr: CodeBadMessage},
		{name: "slot token not hex", line: "SLOT 1 deadbeef... " + validJoinID, wantErr: CodeBadSlot},
		{name: "slot token short", line: "SLOT 1 deadbeef " + validJoinID, wantErr: CodeBadSlot},
		{name: "slot token uppercase", line: "SLOT 1 0123456789ABCDEF0123456789ABCDEF " + validJoinID, wantErr: CodeBadSlot},
		// joinID is opaque at parse time: the session layer resolves it after
		// the token lookup (bad token -> 1004 wins, unknown join -> 1006).
		{name: "slot join opaque short", line: "SLOT 1 " + validSlotToken + " short", want: KindSLOT, check: func(t *testing.T, m Message) {
			if m.JoinID != "short" {
				t.Fatalf("joinID = %q", m.JoinID)
			}
		}},
		{name: "slot join opaque uppercase", line: "SLOT 1 " + validSlotToken + " 0123456789ABCDEF", want: KindSLOT, check: func(t *testing.T, m Message) {
			if m.JoinID != "0123456789ABCDEF" {
				t.Fatalf("joinID = %q", m.JoinID)
			}
		}},
		{name: "slot bad version", line: "SLOT 3 " + validSlotToken + " " + validJoinID, wantErr: CodeBadVersion},
	}
	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			msg, err := ParseHandshake([]byte(tc.line))
			if tc.wantErr != 0 {
				if got := codeOf(t, err); got != tc.wantErr {
					t.Fatalf("code = %d (%s), want %d (%s); detail=%v", got, got.Text(), tc.wantErr, tc.wantErr.Text(), err)
				}
				return
			}
			if err != nil {
				t.Fatalf("unexpected error: %v", err)
			}
			if msg.Kind != tc.want {
				t.Fatalf("kind = %v, want %v", msg.Kind, tc.want)
			}
			if tc.check != nil {
				tc.check(t, msg)
			}
		})
	}
}

// TestParseControl is the table-driven test for control-channel lines
// (PROTOCOL.md §5): PING/PONG/BYE accepted, handshake directives rejected with
// 1012, everything else ignored for forward compatibility.
func TestParseControl(t *testing.T) {
	tests := []struct {
		name    string
		line    string
		want    Kind
		wantErr Code
	}{
		{name: "ping", line: "PING 1", want: KindPING},
		{name: "pong", line: "PONG 1", want: KindPONG},
		{name: "bye", line: "BYE 1", want: KindBYE},
		{name: "ping without version", line: "PING", wantErr: CodeBadMessage},
		{name: "ping bad version", line: "PING 2", wantErr: CodeBadVersion},
		{name: "ping extra field", line: "PING 1 2", wantErr: CodeBadMessage},
		{name: "ping non numeric version", line: "PING x", wantErr: CodeBadMessage},
		{name: "join is relay to server only", line: "JOIN 1 0123456789abcdef viewer", want: KindUnknown},
		{name: "unknown keyword ignored", line: "HELLO", want: KindUnknown},
		{name: "unknown keyword with fields ignored", line: "STAT 1 2 3", want: KindUnknown},
		{name: "reg on control", line: "REG 1 abcdefgh srv", wantErr: CodeBadRole},
		{name: "conn on control", line: "CONN 1 abcdefgh viewer", wantErr: CodeBadRole},
		{name: "slot on control", line: "SLOT 1 " + validSlotToken + " " + validJoinID, wantErr: CodeBadRole},
		{name: "tab", line: "PING\t1", wantErr: CodeBadMessage},
		{name: "empty", line: "", wantErr: CodeBadMessage},
	}
	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			msg, err := ParseControl([]byte(tc.line))
			if tc.wantErr != 0 {
				if got := codeOf(t, err); got != tc.wantErr {
					t.Fatalf("code = %d, want %d (err=%v)", got, tc.wantErr, err)
				}
				return
			}
			if err != nil {
				t.Fatalf("unexpected error: %v", err)
			}
			if msg.Kind != tc.want {
				t.Fatalf("kind = %v, want %v", msg.Kind, tc.want)
			}
		})
	}
}

func TestEncoders(t *testing.T) {
	tests := []struct {
		name string
		got  []byte
		want string
	}{
		{"ok", EncodeOK("1a2b3c4d5e6f7081", validSlotToken, 90), "OK 1 1a2b3c4d5e6f7081 " + validSlotToken + " 90\r\n"},
		{"slot ok", EncodeSlotOK(), "OK 1\r\n"},
		{"wait", EncodeWAIT(validJoinID, 30), "WAIT 1 " + validJoinID + " 30\r\n"},
		{"match", EncodeMATCH(validJoinID), "MATCH 1 " + validJoinID + "\r\n"},
		{"join", EncodeJOIN(validJoinID, "viewer-1"), "JOIN 1 " + validJoinID + " viewer-1\r\n"},
		{"err 1003", EncodeERR(CodeInvalidKey), "ERR 1 1003 INVALID_KEY\r\n"},
		{"err 1013", EncodeERR(CodeSuperseded), "ERR 1 1013 SUPERSEDED\r\n"},
		{"ping", EncodePING(), "PING 1\r\n"},
		{"pong", EncodePONG(), "PONG 1\r\n"},
		{"bye", EncodeBYE(), "BYE 1\r\n"},
	}
	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			if !bytes.Equal(tc.got, []byte(tc.want)) {
				t.Fatalf("got %q, want %q", tc.got, tc.want)
			}
			if !bytes.HasSuffix(tc.got, []byte(CRLF)) {
				t.Fatalf("encoder output lacks CRLF: %q", tc.got)
			}
		})
	}
}

func TestReadLine(t *testing.T) {
	t.Run("simple", func(t *testing.T) {
		br := bufio.NewReader(strings.NewReader("REG 1 abcdefgh srv\r\n"))
		line, err := ReadLine(br, MaxLineBytes)
		if err != nil {
			t.Fatal(err)
		}
		if string(line) != "REG 1 abcdefgh srv" {
			t.Fatalf("line = %q", line)
		}
	})

	t.Run("keeps trailing bytes for raw phase", func(t *testing.T) {
		br := bufio.NewReader(strings.NewReader("OK\r\nRAWBYTES"))
		line, err := ReadLine(br, MaxLineBytes)
		if err != nil {
			t.Fatal(err)
		}
		if string(line) != "OK" {
			t.Fatalf("line = %q", line)
		}
		rest := make([]byte, 8)
		if _, err := io.ReadFull(br, rest); err != nil {
			t.Fatal(err)
		}
		if string(rest) != "RAWBYTES" {
			t.Fatalf("rest = %q", rest)
		}
	})

	t.Run("lf only rejected", func(t *testing.T) {
		br := bufio.NewReader(strings.NewReader("PING\n"))
		if _, err := ReadLine(br, MaxLineBytes); !errors.Is(err, ErrBadLineEnding) {
			t.Fatalf("err = %v, want ErrBadLineEnding", err)
		}
	})

	t.Run("bare cr inside rejected", func(t *testing.T) {
		br := bufio.NewReader(strings.NewReader("PI\rNG\r\n"))
		if _, err := ReadLine(br, MaxLineBytes); !errors.Is(err, ErrBadLineEnding) {
			t.Fatalf("err = %v, want ErrBadLineEnding", err)
		}
	})

	t.Run("exactly max accepted", func(t *testing.T) {
		payload := strings.Repeat("a", MaxLineBytes-2)
		br := bufio.NewReader(strings.NewReader(payload + "\r\n"))
		line, err := ReadLine(br, MaxLineBytes)
		if err != nil {
			t.Fatalf("err = %v", err)
		}
		if len(line) != MaxLineBytes-2 {
			t.Fatalf("len = %d", len(line))
		}
	})

	t.Run("max plus one rejected", func(t *testing.T) {
		payload := strings.Repeat("a", MaxLineBytes-1)
		br := bufio.NewReader(strings.NewReader(payload + "\r\n"))
		if _, err := ReadLine(br, MaxLineBytes); !errors.Is(err, ErrLineTooLong) {
			t.Fatalf("err = %v, want ErrLineTooLong", err)
		}
	})

	t.Run("600 byte line rejected before crlf", func(t *testing.T) {
		br := bufio.NewReader(strings.NewReader(strings.Repeat("A", 600)))
		if _, err := ReadLine(br, MaxLineBytes); !errors.Is(err, ErrLineTooLong) {
			t.Fatalf("err = %v, want ErrLineTooLong", err)
		}
	})

	t.Run("eof", func(t *testing.T) {
		br := bufio.NewReader(strings.NewReader(""))
		if _, err := ReadLine(br, MaxLineBytes); !errors.Is(err, io.EOF) {
			t.Fatalf("err = %v, want io.EOF", err)
		}
	})

	t.Run("truncated", func(t *testing.T) {
		br := bufio.NewReader(strings.NewReader("REG 1"))
		if _, err := ReadLine(br, MaxLineBytes); !errors.Is(err, io.ErrUnexpectedEOF) {
			t.Fatalf("err = %v, want io.ErrUnexpectedEOF", err)
		}
	})

	t.Run("tiny max", func(t *testing.T) {
		br := bufio.NewReader(strings.NewReader("AB\r\n"))
		if _, err := ReadLine(br, 3); !errors.Is(err, ErrLineTooLong) {
			t.Fatalf("err = %v, want ErrLineTooLong", err)
		}
	})
}

func TestValidators(t *testing.T) {
	keyTests := []struct {
		in   string
		want bool
	}{
		{"abcdefgh", true},
		{"ABCdef_9-", true},
		{strings.Repeat("a", 64), true},
		{strings.Repeat("a", 65), false},
		{"abcdefg", false},
		{"", false},
		{"abc defgh", false},
		{"abcdefg!", false},
		{"abcdefg\u00e9", false},
	}
	for _, tc := range keyTests {
		if got := ValidKey(tc.in); got != tc.want {
			t.Errorf("ValidKey(%q) = %v, want %v", tc.in, got, tc.want)
		}
	}

	nameTests := []struct {
		in   string
		want bool
	}{
		{"srv-1", true},
		{"a.b_c-D9", true},
		{strings.Repeat("a", 32), true},
		{strings.Repeat("a", 33), false},
		{"", false},
		{"a b", false},
		{"a/b", false},
	}
	for _, tc := range nameTests {
		if got := ValidName(tc.in); got != tc.want {
			t.Errorf("ValidName(%q) = %v, want %v", tc.in, got, tc.want)
		}
	}

	if !ValidSessionID(validJoinID) || ValidSessionID("0123456789ABCDEF") || ValidSessionID("0123") {
		t.Error("ValidSessionID mismatch")
	}
	if !ValidJoinID(validJoinID) || ValidJoinID(validSlotToken) {
		t.Error("ValidJoinID mismatch")
	}
	if !ValidSlotToken(validSlotToken) || ValidSlotToken(validJoinID) {
		t.Error("ValidSlotToken mismatch")
	}
	if ValidLine([]byte("PING\n")) || ValidLine([]byte{'P', 0x7f}) {
		t.Error("ValidLine accepted invalid bytes")
	}
	if !ValidLine([]byte("~ OK")) {
		t.Error("ValidLine rejected valid bytes")
	}
}

func TestKeyHash(t *testing.T) {
	// sha256("abc") = ba7816bf8f01cfea414140de...
	if got, want := KeyHash("abc"), "ba7816bf8f01cfea"; got != want {
		t.Fatalf("KeyHash(abc) = %q, want %q", got, want)
	}
	if len(KeyHash("abcdefgh")) != 16 {
		t.Fatalf("keyHash must be 16 hex chars, got %q", KeyHash("abcdefgh"))
	}
	if KeyHash("abcdefgh") == KeyHash("abcdefgi") {
		t.Fatal("keyHash collision on distinct keys")
	}
}

func TestNewIDs(t *testing.T) {
	seen := map[string]bool{}
	for i := 0; i < 100; i++ {
		id, err := NewJoinID()
		if err != nil {
			t.Fatal(err)
		}
		if !ValidJoinID(id) {
			t.Fatalf("bad joinID %q", id)
		}
		if seen[id] {
			t.Fatalf("duplicate joinID %q", id)
		}
		seen[id] = true
	}
	sid, err := NewSessionID()
	if err != nil || !ValidSessionID(sid) {
		t.Fatalf("session id %q err=%v", sid, err)
	}
	tok, err := NewSlotToken()
	if err != nil || !ValidSlotToken(tok) {
		t.Fatalf("slot token %q err=%v", tok, err)
	}
	if _, err := NewID(0); err == nil {
		t.Fatal("NewID(0) must fail")
	}
	if _, err := NewID(33); err == nil {
		t.Fatal("NewID(33) must fail")
	}
}

func TestCodeTable(t *testing.T) {
	want := map[Code]string{
		CodeBadVersion: "BAD_VERSION", CodeBadMessage: "BAD_MESSAGE", CodeInvalidKey: "INVALID_KEY",
		CodeBadSlot: "BAD_SLOT", CodeNoServer: "NO_SERVER", CodeStaleJoin: "STALE_JOIN",
		CodeTimeout: "TIMEOUT", CodeLimit: "LIMIT", CodeShuttingDown: "SHUTTING_DOWN",
		CodeBadRole: "BAD_ROLE", CodeSuperseded: "SUPERSEDED",
	}
	for code, text := range want {
		if code.Text() != text {
			t.Errorf("Code(%d).Text() = %q, want %q", int(code), code.Text(), text)
		}
		if !code.Known() {
			t.Errorf("Code(%d) should be known", int(code))
		}
	}
	if got := Code(9999).Text(); got != "ERROR" {
		t.Errorf("unknown code text = %q", got)
	}
	if Code(9999).Known() {
		t.Error("Code(9999) must not be known")
	}
	if _, ok := CodeOf(errors.New("io")); ok {
		t.Error("CodeOf must reject non-protocol errors")
	}
	if c, ok := CodeOf(E(CodeLimit, "x")); !ok || c != CodeLimit {
		t.Errorf("CodeOf = %v,%v", c, ok)
	}
}
