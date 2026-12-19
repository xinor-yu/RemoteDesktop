package relay

import (
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/sha256"
	"crypto/tls"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/hex"
	"fmt"
	"math/big"
	"net"
	"time"

	"rdp/relay/internal/config"
)

// BuildTLSConfig constructs a server TLS configuration from cfg.
// Returns (nil, "", nil) when TLS is disabled.
// When enabled, returns the *tls.Config and the lowercase hex SHA-256
// fingerprint of the leaf certificate DER bytes (for client pinning).
func BuildTLSConfig(cfg config.Config) (*tls.Config, string, error) {
	if cfg.TLSCert == "" && cfg.TLSKey == "" && !cfg.TLSAutoSelfSigned {
		return nil, "", nil
	}

	var cert tls.Certificate
	var leafDER []byte
	var err error

	if cfg.TLSCert != "" && cfg.TLSKey != "" {
		cert, err = tls.LoadX509KeyPair(cfg.TLSCert, cfg.TLSKey)
		if err != nil {
			return nil, "", fmt.Errorf("relay: load tls keypair: %w", err)
		}
		if len(cert.Certificate) == 0 {
			return nil, "", fmt.Errorf("relay: empty certificate chain")
		}
		leafDER = cert.Certificate[0]
	} else {
		cert, leafDER, err = generateSelfSignedCert()
		if err != nil {
			return nil, "", fmt.Errorf("relay: generate self-signed cert: %w", err)
		}
	}

	sum := sha256.Sum256(leafDER)
	fp := hex.EncodeToString(sum[:])

	tlsCfg := &tls.Config{
		Certificates: []tls.Certificate{cert},
		MinVersion:   tls.VersionTLS12,
	}
	return tlsCfg, fp, nil
}

func generateSelfSignedCert() (tls.Certificate, []byte, error) {
	priv, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		return tls.Certificate{}, nil, err
	}
	serialLimit := new(big.Int).Lsh(big.NewInt(1), 128)
	serial, err := rand.Int(rand.Reader, serialLimit)
	if err != nil {
		return tls.Certificate{}, nil, err
	}
	now := time.Now().UTC()
	tmpl := &x509.Certificate{
		SerialNumber: serial,
		Subject: pkix.Name{
			CommonName:   "rdp-relay",
			Organization: []string{"RDP Relay Self-Signed"},
		},
		NotBefore:             now.Add(-5 * time.Minute),
		NotAfter:              now.Add(10 * 365 * 24 * time.Hour),
		KeyUsage:              x509.KeyUsageDigitalSignature | x509.KeyUsageKeyEncipherment,
		ExtKeyUsage:           []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth},
		BasicConstraintsValid: true,
		DNSNames:              []string{"localhost", "rdp-relay"},
		IPAddresses:           []net.IP{net.ParseIP("127.0.0.1"), net.ParseIP("::1")},
	}
	der, err := x509.CreateCertificate(rand.Reader, tmpl, tmpl, &priv.PublicKey, priv)
	if err != nil {
		return tls.Certificate{}, nil, err
	}
	cert := tls.Certificate{
		Certificate: [][]byte{der},
		PrivateKey:  priv,
	}
	return cert, der, nil
}
