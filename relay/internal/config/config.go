// Package config loads and validates the relayd JSON configuration.
//
// Every value in Config mirrors a knob from docs/PROTOCOL.md §9 (timeouts and
// limits). Defaults are the frozen PROTO-1 defaults; a JSON document only
// overrides the fields it contains.
package config

import (
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"net"
	"os"
	"strconv"
	"strings"
	"time"

	"rdp/relay/internal/proto"
)

// Default values are the frozen PROTO-1 values (docs/PROTOCOL.md §9).
const (
	DefaultListen = ":7443"

	DefaultHandshakeTimeout   = 10 * time.Second
	DefaultClientMatchTimeout = 30 * time.Second
	// The SLOT for a WAIT arrives only after the controlled side accepted the
	// remote-view request, i.e. after a *human* answered an approval dialog.
	// The slot deadline is therefore the approval window, and it must never be
	// shorter than the budget advertised to the client (WaitSec). Keep it equal
	// to DefaultClientMatchTimeout so "advertised" == "enforced".
	DefaultSlotAttachTimeout  = 30 * time.Second
	DefaultControlIdleTimeout = 90 * time.Second
	DefaultControlPingPeriod  = 30 * time.Second
	DefaultDrainTimeout       = 2 * time.Second

	DefaultMaxLineBytes         = proto.MaxLineBytes
	DefaultMaxPendingClients    = 32
	DefaultMaxClientsPerSession = 8
	DefaultMaxSlotsPerSession   = 8

	DefaultLogLevel = "info"
)

// Duration is a time.Duration that encodes as a JSON string such as "10s".
// A bare JSON number is interpreted as milliseconds (handy for tests).
type Duration time.Duration

// Std returns the value as a time.Duration.
func (d Duration) Std() time.Duration { return time.Duration(d) }

// String implements fmt.Stringer.
func (d Duration) String() string { return time.Duration(d).String() }

// MarshalJSON encodes the duration as a quoted Go duration string.
func (d Duration) MarshalJSON() ([]byte, error) {
	return []byte(strconv.Quote(time.Duration(d).String())), nil
}

// UnmarshalJSON accepts a duration string ("200ms", "10s") or a number of
// milliseconds.
func (d *Duration) UnmarshalJSON(data []byte) error {
	data = bytes.TrimSpace(data)
	if len(data) == 0 {
		return errors.New("config: empty duration")
	}
	if data[0] == '"' {
		var s string
		if err := json.Unmarshal(data, &s); err != nil {
			return err
		}
		v, err := time.ParseDuration(s)
		if err != nil {
			return fmt.Errorf("config: invalid duration %q: %w", s, err)
		}
		*d = Duration(v)
		return nil
	}
	if data[0] == 'n' { // null
		return nil
	}
	ms, err := strconv.ParseFloat(string(data), 64)
	if err != nil {
		return fmt.Errorf("config: invalid duration %s: %w", string(data), err)
	}
	*d = Duration(time.Duration(ms * float64(time.Millisecond)))
	return nil
}

// Config is the relayd configuration.
type Config struct {
	// Listen is the TCP listen address, e.g. ":7443" or "0.0.0.0:7443".
	Listen string `json:"listen"`

	// HandshakeTimeout bounds reading the first handshake line.
	HandshakeTimeout Duration `json:"handshakeTimeout"`
	// ClientMatchTimeout is the upper bound of the WAIT->MATCH budget. The value
	// actually advertised as waitTimeoutSec is min(clientMatchTimeout,
	// slotAttachTimeout) (see WaitSec), so a client is never told it may wait
	// longer than the relay will really keep the join.
	ClientMatchTimeout Duration `json:"clientMatchTimeout"`
	// SlotAttachTimeout is how long the relay waits for SLOT after WAIT. For a
	// session with require_approval this is the human approval window, so it
	// must not exceed ClientMatchTimeout (Validate enforces that).
	SlotAttachTimeout Duration `json:"slotAttachTimeout"`
	// ControlIdleTimeout closes a control channel that stays silent (ttlSec).
	ControlIdleTimeout Duration `json:"controlIdleTimeout"`
	// ControlPingPeriod is the relay->server PING interval.
	ControlPingPeriod Duration `json:"controlPingInterval"`
	// DrainTimeout is how long a half-closed tunnel waits for the peer.
	DrainTimeout Duration `json:"drainTimeout"`

	MaxLineBytes         int `json:"maxLineBytes"`
	MaxPendingClients    int `json:"maxPendingClients"`
	MaxClientsPerSession int `json:"maxClientsPerSession"`
	MaxSlotsPerSession   int `json:"maxSlotsPerSession"`

	// LogLevel is one of debug|info|warn|error.
	LogLevel string `json:"logLevel"`
	// LogFile is the log destination path; empty means stderr.
	LogFile string `json:"logFile"`

	// AuthToken, when non-empty, requires every connecting peer to authenticate
	// with "AUTH 1 <token>" before REG/CONN/SLOT. Replaces IP allowlisting.
	AuthToken string `json:"authToken"`
	// TLSCert and TLSKey enable TLS on the relay listener using PEM files.
	TLSCert string `json:"tlsCert"`
	TLSKey  string `json:"tlsKey"`
	// TLSAutoSelfSigned generates an ephemeral ECDSA P-256 certificate on startup
	// when TLSCert/TLSKey are not provided, and logs its SHA-256 fingerprint.
	TLSAutoSelfSigned bool `json:"tlsAutoSelfSigned"`
}

// Default returns the frozen PROTO-1 defaults.
func Default() Config {
	return Config{
		Listen:                DefaultListen,
		HandshakeTimeout:      Duration(DefaultHandshakeTimeout),
		ClientMatchTimeout:    Duration(DefaultClientMatchTimeout),
		SlotAttachTimeout:     Duration(DefaultSlotAttachTimeout),
		ControlIdleTimeout:    Duration(DefaultControlIdleTimeout),
		ControlPingPeriod:     Duration(DefaultControlPingPeriod),
		DrainTimeout:          Duration(DefaultDrainTimeout),
		MaxLineBytes:          DefaultMaxLineBytes,
		MaxPendingClients:     DefaultMaxPendingClients,
		MaxClientsPerSession:  DefaultMaxClientsPerSession,
		MaxSlotsPerSession:    DefaultMaxSlotsPerSession,
		LogLevel:              DefaultLogLevel,
		LogFile:               "",
	}
}

// Normalize fills every zero value with its PROTO-1 default. Zero therefore
// means "use the default", both for a zero Config{} and for a JSON document
// that sets a duration to "0s".
func (c *Config) Normalize() {
	d := Default()
	if c.Listen == "" {
		c.Listen = d.Listen
	}
	if c.HandshakeTimeout == 0 {
		c.HandshakeTimeout = d.HandshakeTimeout
	}
	if c.ClientMatchTimeout == 0 {
		c.ClientMatchTimeout = d.ClientMatchTimeout
	}
	if c.SlotAttachTimeout == 0 {
		c.SlotAttachTimeout = d.SlotAttachTimeout
	}
	if c.ControlIdleTimeout == 0 {
		c.ControlIdleTimeout = d.ControlIdleTimeout
	}
	if c.ControlPingPeriod == 0 {
		c.ControlPingPeriod = d.ControlPingPeriod
	}
	if c.DrainTimeout == 0 {
		c.DrainTimeout = d.DrainTimeout
	}
	if c.MaxLineBytes == 0 {
		c.MaxLineBytes = d.MaxLineBytes
	}
	if c.MaxPendingClients == 0 {
		c.MaxPendingClients = d.MaxPendingClients
	}
	if c.MaxClientsPerSession == 0 {
		c.MaxClientsPerSession = d.MaxClientsPerSession
	}
	if c.MaxSlotsPerSession == 0 {
		c.MaxSlotsPerSession = d.MaxSlotsPerSession
	}
	if c.LogLevel == "" {
		c.LogLevel = d.LogLevel
	}
	c.LogLevel = strings.ToLower(c.LogLevel)
}

// Parse decodes a JSON config document on top of the defaults and validates it.
func Parse(data []byte) (Config, error) {
	c := Default()
	dec := json.NewDecoder(bytes.NewReader(data))
	dec.DisallowUnknownFields()
	if err := dec.Decode(&c); err != nil {
		return Config{}, fmt.Errorf("config: decode: %w", err)
	}
	if dec.More() {
		return Config{}, errors.New("config: trailing data after JSON object")
	}
	c.Normalize()
	if err := c.Validate(); err != nil {
		return Config{}, err
	}
	return c, nil
}

// Load reads, parses and validates a JSON config file.
func Load(path string) (Config, error) {
	data, err := os.ReadFile(path)
	if err != nil {
		return Config{}, fmt.Errorf("config: read %s: %w", path, err)
	}
	c, err := Parse(data)
	if err != nil {
		return Config{}, fmt.Errorf("config: %s: %w", path, err)
	}
	return c, nil
}

// Validate checks the address, timeouts, limits and log level. All violations
// are reported together.
func (c Config) Validate() error {
	var problems []string
	add := func(format string, args ...any) {
		problems = append(problems, fmt.Sprintf(format, args...))
	}

	if msg := checkListen(c.Listen); msg != "" {
		add("%s", msg)
	}

	checkDur := func(name string, d time.Duration, min, max time.Duration) {
		if d < min || d > max {
			add("%s must be within [%s, %s], got %s", name, min, max, d)
		}
	}
	checkDur("handshakeTimeout", c.HandshakeTimeout.Std(), 50*time.Millisecond, 5*time.Minute)
	checkDur("clientMatchTimeout", c.ClientMatchTimeout.Std(), 50*time.Millisecond, 10*time.Minute)
	checkDur("slotAttachTimeout", c.SlotAttachTimeout.Std(), 50*time.Millisecond, 10*time.Minute)
	checkDur("controlIdleTimeout", c.ControlIdleTimeout.Std(), 100*time.Millisecond, 24*time.Hour)
	checkDur("controlPingInterval", c.ControlPingPeriod.Std(), 50*time.Millisecond, time.Hour)
	checkDur("drainTimeout", c.DrainTimeout.Std(), 50*time.Millisecond, time.Minute)

	if c.ControlPingPeriod.Std() >= c.ControlIdleTimeout.Std() {
		add("controlPingInterval (%s) must be shorter than controlIdleTimeout (%s)",
			c.ControlPingPeriod, c.ControlIdleTimeout)
	}
	if c.SlotAttachTimeout.Std() > c.ClientMatchTimeout.Std() {
		add("slotAttachTimeout (%s) must not exceed clientMatchTimeout (%s): the client would be "+
			"dropped before the slot deadline", c.SlotAttachTimeout, c.ClientMatchTimeout)
	}
	if c.MaxLineBytes < 128 || c.MaxLineBytes > 4096 {
		add("maxLineBytes must be within [128, 4096], got %d", c.MaxLineBytes)
	}
	if c.MaxPendingClients < 1 || c.MaxPendingClients > 4096 {
		add("maxPendingClients must be within [1, 4096], got %d", c.MaxPendingClients)
	}
	if c.MaxClientsPerSession < 1 || c.MaxClientsPerSession > 128 {
		add("maxClientsPerSession must be within [1, 128], got %d", c.MaxClientsPerSession)
	}
	if c.MaxSlotsPerSession < 1 || c.MaxSlotsPerSession > 128 {
		add("maxSlotsPerSession must be within [1, 128], got %d", c.MaxSlotsPerSession)
	}
	switch c.LogLevel {
	case "debug", "info", "warn", "error":
	default:
		add("logLevel must be one of debug|info|warn|error, got %q", c.LogLevel)
	}
	if (c.TLSCert == "") != (c.TLSKey == "") {
		add("tlsCert and tlsKey must both be set or both be empty")
	}
	if c.AuthToken != "" {
		if len(c.AuthToken) > 128 || strings.ContainsAny(c.AuthToken, " \t\r\n") {
			add("authToken must be 1..128 non-whitespace characters")
		}
	}
	if len(problems) == 0 {
		return nil
	}
	return fmt.Errorf("config: %s", strings.Join(problems, "; "))
}

// checkListen validates a host:port listen address. It returns "" when valid.
func checkListen(addr string) string {
	if addr == "" {
		return "listen must not be empty"
	}
	host, port, err := net.SplitHostPort(addr)
	if err != nil {
		return fmt.Sprintf("listen %q is not host:port: %v", addr, err)
	}
	if host != "" {
		if ip := net.ParseIP(host); ip == nil {
			// Allow hostnames as well as IP literals.
			if strings.ContainsAny(host, " /\\") {
				return fmt.Sprintf("listen %q has an invalid host", addr)
			}
		}
	}
	n, err := strconv.Atoi(port)
	if err != nil || n < 0 || n > 65535 {
		return fmt.Sprintf("listen %q has an invalid port", addr)
	}
	return ""
}

// WaitSec is waitTimeoutSec advertised to the client: whole seconds, at least 1.
//
// It is the effective WAIT->MATCH deadline the relay enforces, i.e. the slot
// attach deadline (min with clientMatchTimeout, which Validate keeps in the
// same order). Advertising ClientMatchTimeout alone used to break that
// invariant: the default advertised 30s while the join was killed after 10s.
func (c Config) WaitSec() int {
	d := c.ClientMatchTimeout.Std()
	if slot := c.SlotAttachTimeout.Std(); slot > 0 && slot < d {
		d = slot
	}
	return ceilSec(d)
}

// TTLSec is ttlSec advertised to the server: whole seconds, at least 1.
func (c Config) TTLSec() int { return ceilSec(c.ControlIdleTimeout.Std()) }

func ceilSec(d time.Duration) int {
	if d <= 0 {
		return 1
	}
	sec := int((d + time.Second - 1) / time.Second)
	if sec < 1 {
		sec = 1
	}
	return sec
}
