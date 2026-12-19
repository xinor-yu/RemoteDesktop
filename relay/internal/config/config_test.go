package config

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

func TestDefault(t *testing.T) {
	c := Default()
	want := Config{
		Listen:                ":7443",
		HandshakeTimeout:      Duration(10 * time.Second),
		ClientMatchTimeout:    Duration(30 * time.Second),
		SlotAttachTimeout:     Duration(30 * time.Second),
		ControlIdleTimeout:    Duration(90 * time.Second),
		ControlPingPeriod:     Duration(30 * time.Second),
		DrainTimeout:          Duration(2 * time.Second),
		MaxLineBytes:          512,
		MaxPendingClients:     32,
		MaxClientsPerSession:  8,
		MaxSlotsPerSession:    8,
		LogLevel:              "info",
		LogFile:               "",
	}
	if c != want {
		t.Fatalf("Default() = %+v, want %+v", c, want)
	}
	if err := c.Validate(); err != nil {
		t.Fatalf("default config must validate: %v", err)
	}
}

func TestExampleFileMatchesDefaults(t *testing.T) {
	path := filepath.Join("..", "..", "configs", "relay.example.json")
	c, err := Load(path)
	if err != nil {
		t.Fatalf("Load(%s): %v", path, err)
	}
	if c != Default() {
		t.Fatalf("example config drifted from defaults:\n got %+v\nwant %+v", c, Default())
	}
}

func TestParseOverridesKeepDefaults(t *testing.T) {
	c, err := Parse([]byte(`{"listen": "127.0.0.1:17443", "handshakeTimeout": "200ms"}`))
	if err != nil {
		t.Fatal(err)
	}
	if c.Listen != "127.0.0.1:17443" {
		t.Fatalf("listen = %q", c.Listen)
	}
	if c.HandshakeTimeout.Std() != 200*time.Millisecond {
		t.Fatalf("handshakeTimeout = %s", c.HandshakeTimeout)
	}
	if c.ControlIdleTimeout != Duration(90*time.Second) {
		t.Fatalf("defaults were not preserved: %s", c.ControlIdleTimeout)
	}
	if c.MaxPendingClients != 32 {
		t.Fatalf("maxPendingClients = %d", c.MaxPendingClients)
	}
}

func TestParseNumericDurationIsMilliseconds(t *testing.T) {
	c, err := Parse([]byte(`{"handshakeTimeout": 250, "slotAttachTimeout": "0.2s"}`))
	if err != nil {
		t.Fatal(err)
	}
	if c.HandshakeTimeout.Std() != 250*time.Millisecond {
		t.Fatalf("handshakeTimeout = %s", c.HandshakeTimeout)
	}
	if c.SlotAttachTimeout.Std() != 200*time.Millisecond {
		t.Fatalf("slotAttachTimeout = %s", c.SlotAttachTimeout)
	}
}

func TestParseUnknownFieldRejected(t *testing.T) {
	if _, err := Parse([]byte(`{"listen": ":7443", "bogusKnob": 1}`)); err == nil {
		t.Fatal("unknown field must be rejected (typo protection)")
	}
}

func TestParseTrailingDataRejected(t *testing.T) {
	if _, err := Parse([]byte(`{"listen": ":7443"} {"listen": ":1"}`)); err == nil {
		t.Fatal("trailing JSON must be rejected")
	}
}

func TestLoadMissingFile(t *testing.T) {
	if _, err := Load(filepath.Join(t.TempDir(), "nope.json")); err == nil {
		t.Fatal("missing config file must be an error")
	}
}

func TestInvalidConfigs(t *testing.T) {
	tests := []struct {
		name string
		json string
		want string
	}{
		{"bad listen", `{"listen": "not-an-address"}`, "listen"},
		{"bad port", `{"listen": "127.0.0.1:99999"}`, "listen"},
		{"handshake too small", `{"handshakeTimeout": "1ms"}`, "handshakeTimeout"},
		{"handshake too big", `{"handshakeTimeout": "10m"}`, "handshakeTimeout"},
		{"ping not shorter than idle", `{"controlIdleTimeout": "1s", "controlPingInterval": "1s"}`, "controlPingInterval"},
		{"slot attach beyond match", `{"slotAttachTimeout": "40s", "clientMatchTimeout": "30s"}`, "slotAttachTimeout"},
		{"line bytes low", `{"maxLineBytes": 64}`, "maxLineBytes"},
		{"line bytes high", `{"maxLineBytes": 8192}`, "maxLineBytes"},
		{"pending zero becomes default", `{"maxPendingClients": 0}`, ""},
		{"pending negative", `{"maxPendingClients": -1}`, "maxPendingClients"},
		{"clients high", `{"maxClientsPerSession": 1000}`, "maxClientsPerSession"},
		{"slots high", `{"maxSlotsPerSession": 1000}`, "maxSlotsPerSession"},
		{"log level", `{"logLevel": "trace"}`, "logLevel"},
		{"bad duration", `{"handshakeTimeout": "soon"}`, "duration"},
	}
	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			c, err := Parse([]byte(tc.json))
			if tc.want == "" {
				if err != nil {
					t.Fatalf("expected success (zero means default), got %v", err)
				}
				return
			}
			if err == nil {
				t.Fatalf("expected error mentioning %q, got config %+v", tc.want, c)
			}
			if !strings.Contains(err.Error(), tc.want) {
				t.Fatalf("error %q does not mention %q", err, tc.want)
			}
		})
	}
}

func TestNegativeDurationRejected(t *testing.T) {
	if _, err := Parse([]byte(`{"drainTimeout": "-1s"}`)); err == nil {
		t.Fatal("negative drainTimeout must reset to default or fail validation")
	}
}

func TestValidateReportsAllProblems(t *testing.T) {
	c := Default()
	c.Listen = "bad"
	c.MaxLineBytes = 1
	c.LogLevel = "verbose"
	err := c.Validate()
	if err == nil {
		t.Fatal("expected validation error")
	}
	msg := err.Error()
	for _, want := range []string{"listen", "maxLineBytes", "logLevel"} {
		if !strings.Contains(msg, want) {
			t.Fatalf("validation error %q does not mention %q", msg, want)
		}
	}
}

func TestDurationJSONRoundTrip(t *testing.T) {
	var d Duration
	if err := d.UnmarshalJSON([]byte(`"1m30s"`)); err != nil {
		t.Fatal(err)
	}
	if d.Std() != 90*time.Second {
		t.Fatalf("got %s", d)
	}
	out, err := d.MarshalJSON()
	if err != nil {
		t.Fatal(err)
	}
	if string(out) != `"1m30s"` {
		t.Fatalf("marshal = %s", out)
	}
	if err := d.UnmarshalJSON([]byte(`true`)); err == nil {
		t.Fatal("boolean duration must fail")
	}
}

func TestSecHelpers(t *testing.T) {
	c := Default()
	if got := c.WaitSec(); got != 30 {
		t.Fatalf("WaitSec = %d", got)
	}
	if got := c.TTLSec(); got != 90 {
		t.Fatalf("TTLSec = %d", got)
	}
	c.ClientMatchTimeout = Duration(150 * time.Millisecond)
	c.ControlIdleTimeout = Duration(100 * time.Millisecond)
	if got := c.WaitSec(); got != 1 {
		t.Fatalf("WaitSec (sub-second) = %d, want 1", got)
	}
	if got := c.TTLSec(); got != 1 {
		t.Fatalf("TTLSec (sub-second) = %d, want 1", got)
	}
}

func TestLoadExampleFromDisk(t *testing.T) {
	// Guard against the example silently disappearing from the repo.
	path := filepath.Join("..", "..", "configs", "relay.example.json")
	if _, err := os.Stat(path); err != nil {
		t.Fatalf("example config missing: %v", err)
	}
}

// P4: the advertised waitTimeoutSec must not exceed the deadline the relay
// really enforces (slotAttachTimeout). The old default advertised 30s while the
// join was killed after 10s, so a human approval prompt had only 10s.
func TestAdvertisedWaitIsTheEnforcedSlotDeadline(t *testing.T) {
	c := Default()
	if DefaultSlotAttachTimeout > DefaultClientMatchTimeout {
		t.Fatalf("defaults advertise %s but enforce %s",
			DefaultClientMatchTimeout, DefaultSlotAttachTimeout)
	}
	if got := c.SlotAttachTimeout.Std(); got != 30*time.Second {
		t.Fatalf("default slotAttachTimeout = %s, want 30s (approval window)", got)
	}
	if got := c.WaitSec(); got != 30 {
		t.Fatalf("default WaitSec = %d, want 30", got)
	}

	// A shorter slot deadline always caps the advertised wait.
	c.SlotAttachTimeout = Duration(5 * time.Second)
	if got := c.WaitSec(); got != 5 {
		t.Fatalf("WaitSec with slotAttachTimeout=5s = %d, want 5", got)
	}
	if err := c.Validate(); err != nil {
		t.Fatalf("5s slot deadline must be valid: %v", err)
	}

	// ...and a slot deadline above the client budget is rejected outright.
	c.SlotAttachTimeout = Duration(2 * time.Minute)
	if err := c.Validate(); err == nil {
		t.Fatal("slotAttachTimeout > clientMatchTimeout must be rejected")
	}
}
