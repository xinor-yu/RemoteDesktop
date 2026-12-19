package proto

import (
	"bufio"
	"errors"
	"io"
)

// Framing errors returned by ReadLine. The handshake layer maps both to
// CodeBadMessage (ERR 1002) as required by PROTOCOL.md §2 and §14.
var (
	// ErrLineTooLong means the peer exceeded the configured line bound before
	// sending CRLF. PROTO-1 requires ERR 1002 and disconnect (§2, §14).
	ErrLineTooLong = errors.New("proto: handshake line too long")
	// ErrBadLineEnding means the line was terminated by a bare LF, or a CR was
	// followed by another byte. PROTO-1 requires CRLF (§2).
	ErrBadLineEnding = errors.New("proto: handshake line not terminated by CRLF")
)

// ReadLine reads one CRLF terminated ASCII line from br and returns it without
// the trailing CRLF. maxBytes bounds the complete line including CRLF, so the
// largest accepted payload is maxBytes-2 bytes (510 bytes by default).
//
// EOF before any byte is io.EOF; EOF in the middle of a line is
// io.ErrUnexpectedEOF. ReadLine never consumes bytes past the CRLF, so the
// caller may keep using br for the subsequent raw byte phase (PROTOCOL.md §6).
func ReadLine(br *bufio.Reader, maxBytes int) ([]byte, error) {
	if maxBytes <= 2 {
		return nil, ErrLineTooLong
	}
	buf := make([]byte, 0, 128)
	prevCR := false
	for {
		b, err := br.ReadByte()
		if err != nil {
			if errors.Is(err, io.EOF) && len(buf) > 0 {
				return nil, io.ErrUnexpectedEOF
			}
			return nil, err
		}
		if prevCR {
			if b != '\n' {
				// A CR inside the line is forbidden (§2): no bare CR, no CR CR.
				return nil, ErrBadLineEnding
			}
			// buf holds the payload only; payload + CRLF must fit maxBytes.
			if len(buf)+2 > maxBytes {
				return nil, ErrLineTooLong
			}
			return buf, nil
		}
		switch b {
		case '\r':
			prevCR = true
			continue
		case '\n':
			// Terminator without CR.
			return nil, ErrBadLineEnding
		}
		buf = append(buf, b)
		if len(buf)+2 > maxBytes {
			// No room left for CRLF before the bound: fail fast.
			return nil, ErrLineTooLong
		}
	}
}
