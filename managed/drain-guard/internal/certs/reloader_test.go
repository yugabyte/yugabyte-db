// Copyright (c) YugabyteDB, Inc.

package certs

import (
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/pem"
	"math/big"
	"os"
	"path/filepath"
	"testing"
	"time"
)

// writeKeyPair writes a self-signed certificate for cn and returns its DER bytes.
func writeKeyPair(t *testing.T, certFile, keyFile, cn string, mod time.Time) []byte {
	t.Helper()
	key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatal(err)
	}
	tmpl := &x509.Certificate{
		SerialNumber: big.NewInt(1),
		Subject:      pkix.Name{CommonName: cn},
		NotBefore:    time.Now().Add(-time.Hour),
		NotAfter:     time.Now().Add(time.Hour),
		ExtKeyUsage:  []x509.ExtKeyUsage{x509.ExtKeyUsageClientAuth},
	}
	der, err := x509.CreateCertificate(rand.Reader, tmpl, tmpl, &key.PublicKey, key)
	if err != nil {
		t.Fatal(err)
	}
	keyDER, err := x509.MarshalECPrivateKey(key)
	if err != nil {
		t.Fatal(err)
	}
	files := map[string]*pem.Block{
		certFile: {Type: "CERTIFICATE", Bytes: der},
		keyFile:  {Type: "EC PRIVATE KEY", Bytes: keyDER},
	}
	for name, block := range files {
		if err := os.WriteFile(name, pem.EncodeToMemory(block), 0o600); err != nil {
			t.Fatal(err)
		}
		if err := os.Chtimes(name, mod, mod); err != nil {
			t.Fatal(err)
		}
	}
	return der
}

func TestGetClientCertificateReloads(t *testing.T) {
	dir := t.TempDir()
	certFile, keyFile := filepath.Join(dir, "tls.crt"), filepath.Join(dir, "tls.key")
	first := writeKeyPair(t, certFile, keyFile, "drain_guard", time.Now().Add(-time.Minute))

	r, err := NewReloader(certFile, keyFile)
	if err != nil {
		t.Fatal(err)
	}
	got, err := r.GetClientCertificate(nil)
	if err != nil || string(got.Certificate[0]) != string(first) {
		t.Fatalf("got the wrong certificate (err %v)", err)
	}

	second := writeKeyPair(t, certFile, keyFile, "drain_guard", time.Now())
	if got, _ := r.GetClientCertificate(nil); string(got.Certificate[0]) != string(first) {
		t.Error("reloaded before the check interval")
	}
	r.lastCheck = time.Time{}
	if got, _ := r.GetClientCertificate(nil); string(got.Certificate[0]) != string(second) {
		t.Error("did not reload the rotated certificate")
	}

	// A broken rewrite keeps the previous certificate.
	if err := os.WriteFile(keyFile, []byte("garbage"), 0o600); err != nil {
		t.Fatal(err)
	}
	r.lastCheck = time.Time{}
	if got, _ := r.GetClientCertificate(nil); string(got.Certificate[0]) != string(second) {
		t.Error("lost the certificate after a failed reload")
	}
}
