// Package obs builds the structured JSON logger used by relayd.
//
// PROTOCOL.md §12 requires the key/value field names ts, level, event, and the
// contextual fields session, join, role, peer, keyHash, dur_ms. The standard
// slog JSON handler emits time/level/msg, so the record is rewritten here:
//
//	time -> ts (RFC3339 with milliseconds, UTC)
//	msg  -> event
//	level-> lowercase string ("info", "debug", ...)
package obs

import (
	"fmt"
	"io"
	"log/slog"
	"os"
	"strings"
	"time"
)

// TimeFormat is the PROTOCOL.md §12 example timestamp layout.
const TimeFormat = "2006-01-02T15:04:05.000Z"

// ParseLevel maps a config string to a slog.Level.
func ParseLevel(s string) (slog.Level, error) {
	switch strings.ToLower(strings.TrimSpace(s)) {
	case "", "info":
		return slog.LevelInfo, nil
	case "debug":
		return slog.LevelDebug, nil
	case "warn", "warning":
		return slog.LevelWarn, nil
	case "error":
		return slog.LevelError, nil
	default:
		return 0, fmt.Errorf("obs: unknown log level %q (want debug|info|warn|error)", s)
	}
}

// New returns a JSON logger writing to w with PROTOCOL.md §12 field names.
func New(w io.Writer, level slog.Level) *slog.Logger {
	return slog.New(slog.NewJSONHandler(w, &slog.HandlerOptions{
		Level: level,
		ReplaceAttr: func(groups []string, a slog.Attr) slog.Attr {
			if len(groups) > 0 {
				return a
			}
			switch a.Key {
			case slog.TimeKey:
				a.Key = "ts"
				if t, ok := a.Value.Any().(time.Time); ok {
					a.Value = slog.StringValue(t.UTC().Format(TimeFormat))
				}
			case slog.MessageKey:
				a.Key = "event"
			case slog.LevelKey:
				if lv, ok := a.Value.Any().(slog.Level); ok {
					a.Value = slog.StringValue(strings.ToLower(lv.String()))
				}
			}
			return a
		},
	}))
}

// OpenLogFile opens (or creates) the log file for appending. The returned
// closer must be called on shutdown. An empty path means stderr.
func OpenLogFile(path string) (io.Writer, func() error, error) {
	if path == "" {
		return os.Stderr, func() error { return nil }, nil
	}
	f, err := os.OpenFile(path, os.O_CREATE|os.O_APPEND|os.O_WRONLY, 0o640)
	if err != nil {
		return nil, nil, fmt.Errorf("obs: open log file %s: %w", path, err)
	}
	return f, f.Close, nil
}
