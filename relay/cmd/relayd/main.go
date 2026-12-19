// Command relayd is the PROTO-1 relay server.
//
// Configuration precedence (later wins):
//
//	built-in PROTO-1 defaults
//	JSON file from -config / RDP_RELAY_CONFIG
//	environment (RDP_RELAY_LISTEN, RDP_RELAY_LOG_LEVEL, RDP_RELAY_LOG_FILE)
//	explicit command line flags
//
// SIGINT / CTRL+C / SIGTERM trigger a graceful shutdown: BYE on every control
// channel, then all connections are closed (PROTOCOL.md §10).
package main

import (
	"context"
	"crypto/tls"
	"flag"
	"fmt"
	"net"
	"os"
	"os/signal"
	"strings"
	"syscall"
	"time"

	"rdp/relay/internal/config"
	"rdp/relay/internal/obs"
	"rdp/relay/internal/relay"
)

// version is reported by -version; it tracks the frozen protocol revision.
const version = "relayd 1.0.0 (PROTO-1)"

func main() {
	if err := run(); err != nil {
		fmt.Fprintf(os.Stderr, "relayd: %v\n", err)
		os.Exit(1)
	}
}

func run() error {
	fs := flag.NewFlagSet("relayd", flag.ContinueOnError)
	fs.SetOutput(os.Stderr)
	listenFlag := fs.String("listen", "", "TCP listen address (default :7443)")
	configFlag := fs.String("config", "", "path to a JSON config file")
	logLevelFlag := fs.String("log-level", "", "log level: debug|info|warn|error")
	logFileFlag := fs.String("log-file", "", "log file path (default stderr)")
	authTokenFlag := fs.String("auth-token", "", "pre-shared access token required from all peers")
	tlsCertFlag := fs.String("tls-cert", "", "path to TLS server certificate PEM file")
	tlsKeyFlag := fs.String("tls-key", "", "path to TLS server private key PEM file")
	tlsAutoFlag := fs.Bool("tls-auto", false, "enable TLS with an auto-generated self-signed certificate")
	versionFlag := fs.Bool("version", false, "print version and exit")
	if err := fs.Parse(os.Args[1:]); err != nil {
		return err
	}
	if *versionFlag {
		fmt.Println(version)
		return nil
	}

	cfg := config.Default()

	configPath := firstNonEmpty(*configFlag, os.Getenv("RDP_RELAY_CONFIG"))
	if configPath != "" {
		loaded, err := config.Load(configPath)
		if err != nil {
			return err
		}
		cfg = loaded
	}

	if v := os.Getenv("RDP_RELAY_LISTEN"); v != "" {
		cfg.Listen = v
	}
	if v := os.Getenv("RDP_RELAY_LOG_LEVEL"); v != "" {
		cfg.LogLevel = v
	}
	if v := os.Getenv("RDP_RELAY_LOG_FILE"); v != "" {
		cfg.LogFile = v
	}
	if v := os.Getenv("RDP_RELAY_AUTH_TOKEN"); v != "" {
		cfg.AuthToken = v
	}
	if v := os.Getenv("RDP_RELAY_TLS_CERT"); v != "" {
		cfg.TLSCert = v
	}
	if v := os.Getenv("RDP_RELAY_TLS_KEY"); v != "" {
		cfg.TLSKey = v
	}
	if v := strings.ToLower(os.Getenv("RDP_RELAY_TLS_AUTO")); v == "1" || v == "true" || v == "yes" {
		cfg.TLSAutoSelfSigned = true
	}

	// Only flags the operator actually typed override env/config.
	set := make(map[string]bool, fs.NArg())
	fs.Visit(func(f *flag.Flag) { set[f.Name] = true })
	if set["listen"] {
		cfg.Listen = *listenFlag
	}
	if set["log-level"] {
		cfg.LogLevel = *logLevelFlag
	}
	if set["log-file"] {
		cfg.LogFile = *logFileFlag
	}
	if set["auth-token"] {
		cfg.AuthToken = *authTokenFlag
	}
	if set["tls-cert"] {
		cfg.TLSCert = *tlsCertFlag
	}
	if set["tls-key"] {
		cfg.TLSKey = *tlsKeyFlag
	}
	if set["tls-auto"] {
		cfg.TLSAutoSelfSigned = *tlsAutoFlag
	}

	cfg.Normalize()
	if err := cfg.Validate(); err != nil {
		return err
	}

	level, err := obs.ParseLevel(cfg.LogLevel)
	if err != nil {
		return err
	}
	logWriter, closeLog, err := obs.OpenLogFile(cfg.LogFile)
	if err != nil {
		return err
	}
	defer func() { _ = closeLog() }()
	logger := obs.New(logWriter, level)

	srv, err := relay.New(cfg, logger)
	if err != nil {
		return err
	}

	tlsCfg, tlsFP, err := relay.BuildTLSConfig(cfg)
	if err != nil {
		return err
	}

	ln, err := net.Listen("tcp", cfg.Listen)
	if err != nil {
		return fmt.Errorf("relayd: listen %s: %w", cfg.Listen, err)
	}
	if tlsCfg != nil {
		ln = tls.NewListener(ln, tlsCfg)
	}
	logger.Info("startup",
		"addr", ln.Addr().String(),
		"config", configPath,
		"log_file", cfg.LogFile,
		"tls", tlsCfg != nil,
		"tls_fp_sha256", tlsFP,
		"auth_required", cfg.AuthToken != "",
		"handshake_ms", cfg.HandshakeTimeout.Std().Milliseconds(),
		"client_match_ms", cfg.ClientMatchTimeout.Std().Milliseconds(),
		"slot_attach_ms", cfg.SlotAttachTimeout.Std().Milliseconds(),
		"control_idle_ms", cfg.ControlIdleTimeout.Std().Milliseconds(),
		"max_pending", cfg.MaxPendingClients,
		"max_clients_per_session", cfg.MaxClientsPerSession,
		"max_slots_per_session", cfg.MaxSlotsPerSession,
	)

	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()

	serveErr := make(chan error, 1)
	go func() { serveErr <- srv.Serve(ln) }()

	select {
	case err := <-serveErr:
		if err != nil {
			return err
		}
		return nil
	case <-ctx.Done():
		logger.Info("shutdown", "reason", "signal")
	}

	shutdownCtx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	if err := srv.Shutdown(shutdownCtx); err != nil {
		logger.Error("shutdown_failed", "err", err.Error())
		return err
	}
	if err := <-serveErr; err != nil {
		return err
	}
	logger.Info("stopped")
	return nil
}

func firstNonEmpty(values ...string) string {
	for _, v := range values {
		if v != "" {
			return v
		}
	}
	return ""
}
