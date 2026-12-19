package obs

import (
	"bytes"
	"encoding/json"
	"io"
	"log/slog"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func TestJSONFieldNames(t *testing.T) {
	var buf bytes.Buffer
	logger := New(&buf, slog.LevelDebug)
	logger.Info("pair",
		"session", "1a2b3c4d5e6f7081",
		"join", "0011223344556677",
		"role", "client",
		"peer", "127.0.0.1:51234",
		"keyHash", "3f9a1c77deadbeef",
		"dur_ms", 12,
	)

	var rec map[string]any
	if err := json.Unmarshal(buf.Bytes(), &rec); err != nil {
		t.Fatalf("log line is not JSON: %v (%s)", err, buf.String())
	}
	if rec["event"] != "pair" {
		t.Errorf(`event = %v, want "pair" (msg must be renamed to event)`, rec["event"])
	}
	if rec["level"] != "info" {
		t.Errorf(`level = %v, want lowercase "info"`, rec["level"])
	}
	ts, ok := rec["ts"].(string)
	if !ok || !strings.HasSuffix(ts, "Z") || len(ts) != len("2006-01-02T15:04:05.000Z") {
		t.Errorf("ts = %v, want RFC3339 ms UTC like 2026-12-02T18:55:01.123Z", rec["ts"])
	}
	for _, key := range []string{"session", "join", "role", "peer", "keyHash", "dur_ms"} {
		if _, ok := rec[key]; !ok {
			t.Errorf("missing field %q in %s", key, buf.String())
		}
	}
	for _, banned := range []string{"msg", "time"} {
		if _, ok := rec[banned]; ok {
			t.Errorf("slog default field %q must be renamed: %s", banned, buf.String())
		}
	}
}

func TestLevelFilter(t *testing.T) {
	var buf bytes.Buffer
	logger := New(&buf, slog.LevelWarn)
	logger.Info("hidden")
	if buf.Len() != 0 {
		t.Fatalf("info record leaked at warn level: %s", buf.String())
	}
	logger.Warn("shown")
	if !strings.Contains(buf.String(), `"event":"shown"`) {
		t.Fatalf("warn record missing: %s", buf.String())
	}
}

func TestParseLevel(t *testing.T) {
	cases := map[string]slog.Level{
		"":      slog.LevelInfo,
		"debug": slog.LevelDebug,
		"INFO":  slog.LevelInfo,
		"warn":  slog.LevelWarn,
		"error": slog.LevelError,
	}
	for in, want := range cases {
		got, err := ParseLevel(in)
		if err != nil {
			t.Fatalf("ParseLevel(%q): %v", in, err)
		}
		if got != want {
			t.Errorf("ParseLevel(%q) = %v, want %v", in, got, want)
		}
	}
	if _, err := ParseLevel("trace"); err == nil {
		t.Fatal("unknown level must fail")
	}
}

func TestOpenLogFile(t *testing.T) {
	w, closeFn, err := OpenLogFile("")
	if err != nil {
		t.Fatal(err)
	}
	if w != os.Stderr {
		t.Fatal("empty path must mean stderr")
	}
	if err := closeFn(); err != nil {
		t.Fatalf("no-op closer: %v", err)
	}

	path := filepath.Join(t.TempDir(), "relayd.log")
	w, closeFn, err = OpenLogFile(path)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := io.WriteString(w, "line\n"); err != nil {
		t.Fatal(err)
	}
	if err := closeFn(); err != nil {
		t.Fatal(err)
	}
	data, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	if string(data) != "line\n" {
		t.Fatalf("log file content = %q", data)
	}

	if _, _, err := OpenLogFile(filepath.Join(t.TempDir(), "missing", "x.log")); err == nil {
		t.Fatal("unwritable log path must fail loudly")
	}
}
