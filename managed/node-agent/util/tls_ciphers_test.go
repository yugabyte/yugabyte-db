// Copyright (c) YugabyteDB, Inc.

package util

import (
	"context"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/fips140"
	"crypto/rand"
	"crypto/tls"
	"crypto/x509"
	"math/big"
	"net"
	"os"
	"slices"
	"strings"
	"testing"
	"time"

	"gopkg.in/yaml.v3"
)

const (
	gcmSuite = "TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256"
	cbcSuite = "TLS_ECDHE_RSA_WITH_AES_128_CBC_SHA"
)

func TestParseTLSCipherSuites(t *testing.T) {
	ids, names, err := ParseTLSCipherSuites(
		[]string{" " + gcmSuite, "", gcmSuite, "TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384 "})
	if err != nil {
		t.Fatalf("Unexpected error - %s", err.Error())
	}
	wantNames := []string{gcmSuite, "TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384"}
	if !slices.Equal(names, wantNames) {
		t.Fatalf("Expected names %v, found %v", wantNames, names)
	}
	wantIds := []uint16{
		tls.TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,
		tls.TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384,
	}
	if !slices.Equal(ids, wantIds) {
		t.Fatalf("Expected IDs %v, found %v", wantIds, ids)
	}
	ids, names, err = ParseTLSCipherSuites(nil)
	if err != nil || len(ids) != 0 || len(names) != 0 {
		t.Fatalf("Expected empty results for no names, found %v %v %v", ids, names, err)
	}
	for name, wantErr := range map[string]string{
		"TLS_FOO":                               "Unsupported",
		"TLS_RSA_WITH_RC4_128_SHA":              "insecure",
		"TLS_AES_128_GCM_SHA256":                "TLS 1.3",
		"tls_ecdhe_rsa_with_aes_128_gcm_sha256": "Unsupported",
	} {
		_, _, err := ParseTLSCipherSuites([]string{gcmSuite, name})
		if err == nil || !strings.Contains(err.Error(), wantErr) {
			t.Errorf("Expected error with %q for %s, found %v", wantErr, name, err)
		}
	}
}

func TestServerTLSCipherSuites(t *testing.T) {
	ctx := context.Background()
	config := CurrentConfig()
	t.Cleanup(func() { config.Update(NodeAgentTLSCipherSuitesKey, []string{}) })

	config.Update(NodeAgentTLSCipherSuitesKey, []string{})
	defaultIds, defaultNames := DefaultTLSCipherSuites()
	if got := ServerTLSCipherSuites(ctx, config); !slices.Equal(got, defaultIds) {
		t.Fatalf("Expected the default suites, found %v", got)
	}
	if got := ConfiguredTLSCipherSuites(config); len(got) != 0 {
		t.Fatalf("Expected no configured suites, found %v", got)
	}
	if got := LoadedTLSCipherSuites(); !got.IsDefault ||
		!slices.Equal(got.Names, defaultNames) {
		t.Fatalf("Expected the default suites in use, found %+v", got)
	}

	config.Update(NodeAgentTLSCipherSuitesKey, []string{gcmSuite})
	want := []uint16{tls.TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256}
	if got := ServerTLSCipherSuites(ctx, config); !slices.Equal(got, want) {
		t.Fatalf("Expected %v, found %v", want, got)
	}
	if got := ConfiguredTLSCipherSuites(config); !slices.Equal(got, []string{gcmSuite}) {
		t.Fatalf("Expected %s, found %v", gcmSuite, got)
	}

	// An invalid name is dropped and the valid ones are kept.
	config.Update(NodeAgentTLSCipherSuitesKey, []string{"TLS_FOO", gcmSuite})
	if got := ServerTLSCipherSuites(ctx, config); !slices.Equal(got, want) {
		t.Fatalf("Expected %v, found %v", want, got)
	}
	if got := LoadedTLSCipherSuites(); got.IsDefault ||
		!slices.Equal(got.Names, []string{gcmSuite}) {
		t.Fatalf("Expected %s in use, found %+v", gcmSuite, got)
	}
	if got := ConfiguredTLSCipherSuites(config); !slices.Equal(got, []string{gcmSuite}) {
		t.Fatalf("Expected %s, found %v", gcmSuite, got)
	}
}

func TestDefaultTLSCipherSuites(t *testing.T) {
	ids, names := DefaultTLSCipherSuites()
	if len(ids) != len(names) {
		t.Fatalf("Expected an ID for each name, found %v and %v", ids, names)
	}
	if slices.Contains(names, "TLS_AES_128_GCM_SHA256") {
		t.Fatalf("Expected no TLS 1.3 suites, found %v", names)
	}
	if !slices.Contains(names, gcmSuite) {
		t.Fatalf("Expected %s, found %v", gcmSuite, names)
	}
	if slices.Contains(names, cbcSuite) == fips140.Enabled() {
		t.Fatalf("Expected %s only outside FIPS mode, found %v", cbcSuite, names)
	}
}

// fipsTLS12Suites must be exactly the TLS 1.2 suites Go negotiates in FIPS mode.
func TestFipsTLS12Suites(t *testing.T) {
	if !fips140.Enabled() {
		t.Skip("Needs GODEBUG=fips140=on")
	}
	private, public := GetPublicAndPrivateKey()
	rsaCert, err := tls.X509KeyPair(public, private)
	if err != nil {
		t.Fatalf("Failed to load the test cert - %s", err.Error())
	}
	server := &tls.Config{Certificates: []tls.Certificate{rsaCert, ecdsaTestCert(t)}}
	for _, suite := range tls.CipherSuites() {
		if !slices.Contains(suite.SupportedVersions, tls.VersionTLS12) {
			continue
		}
		works := handshake(t, server, suite.ID) == nil
		if works != slices.Contains(fipsTLS12Suites, suite.ID) {
			t.Errorf("%s: handshake works %t, in fipsTLS12Suites %t", suite.Name, works, !works)
		}
	}
}

func ecdsaTestCert(t *testing.T) tls.Certificate {
	t.Helper()
	key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatal(err)
	}
	template := &x509.Certificate{SerialNumber: big.NewInt(1), NotAfter: time.Now().Add(time.Hour)}
	der, err := x509.CreateCertificate(rand.Reader, template, template, &key.PublicKey, key)
	if err != nil {
		t.Fatal(err)
	}
	return tls.Certificate{Certificate: [][]byte{der}, PrivateKey: key}
}

// The suites are saved as a YAML list in the config file, and read back as one.
func TestTLSCipherSuitesSavedAsList(t *testing.T) {
	ctx := context.Background()
	config := CurrentConfig()
	t.Cleanup(func() { config.Update(NodeAgentTLSCipherSuitesKey, []string{}) })
	gcm256 := "TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384"
	if err := config.Update(NodeAgentTLSCipherSuitesKey, []string{gcmSuite, gcm256}); err != nil {
		t.Fatalf("Failed to save - %s", err.Error())
	}
	data, err := os.ReadFile(config.viperInstance.ConfigFileUsed())
	if err != nil {
		t.Fatalf("Failed to read the config file - %s", err.Error())
	}
	var file struct {
		Node struct {
			TLSCipherSuites any `yaml:"tls_cipher_suites"`
		} `yaml:"node"`
	}
	if err := yaml.Unmarshal(data, &file); err != nil {
		t.Fatalf("Failed to parse the config file - %s", err.Error())
	}
	if got, ok := file.Node.TLSCipherSuites.([]any); !ok || len(got) != 2 ||
		got[0] != gcmSuite || got[1] != gcm256 {
		t.Fatalf("Expected a list in the file, found %#v", file.Node.TLSCipherSuites)
	}
	// Read the file again, as a restarted node agent does.
	if err := config.Reload(); err != nil {
		t.Fatalf("Failed to reload - %s", err.Error())
	}
	if got := ConfiguredTLSCipherSuites(config); !slices.Equal(got, []string{gcmSuite, gcm256}) {
		t.Fatalf("Expected [%s %s], found %v", gcmSuite, gcm256, got)
	}
	want := []uint16{
		tls.TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256, tls.TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384}
	if got := ServerTLSCipherSuites(ctx, config); !slices.Equal(got, want) {
		t.Fatalf("Expected %v, found %v", want, got)
	}
}

// handshake connects a TLS 1.2 client that offers only the given suite, and returns the
// handshake error.
func handshake(t *testing.T, serverConfig *tls.Config, suite uint16) error {
	t.Helper()
	listener, err := tls.Listen("tcp", "127.0.0.1:0", serverConfig)
	if err != nil {
		t.Fatalf("Failed to listen - %s", err.Error())
	}
	defer listener.Close()
	go func() {
		conn, err := listener.Accept()
		if err != nil {
			return
		}
		defer conn.Close()
		conn.(*tls.Conn).Handshake()
	}()
	conn, err := tls.DialWithDialer(&net.Dialer{}, "tcp", listener.Addr().String(), &tls.Config{
		InsecureSkipVerify: true,
		MinVersion:         tls.VersionTLS12,
		MaxVersion:         tls.VersionTLS12,
		CipherSuites:       []uint16{suite},
	})
	if err == nil {
		conn.Close()
	}
	return err
}

// The suites are read when the server config is built, so a change applies on restart only.
func TestTlsConfigAppliesCipherSuitesOnRestart(t *testing.T) {
	config := CurrentConfig()
	t.Cleanup(func() { config.Update(NodeAgentTLSCipherSuitesKey, []string{}) })
	config.Update(NodeAgentTLSCipherSuitesKey, []string{})

	private, public := GetPublicAndPrivateKey()
	cert, err := tls.X509KeyPair(public, private)
	if err != nil {
		t.Fatalf("Failed to load the test cert - %s", err.Error())
	}
	serverConfig := TlsConfig(context.TODO(), []tls.Certificate{cert}, nil)
	if serverConfig.GetConfigForClient != nil {
		t.Fatalf("Expected no per-handshake config")
	}
	if err := handshake(t, serverConfig, tls.TLS_ECDHE_RSA_WITH_AES_128_CBC_SHA); err != nil {
		t.Fatalf("Expected CBC to be accepted by default - %s", err.Error())
	}
	// The running server keeps its suites after a change.
	config.Update(NodeAgentTLSCipherSuitesKey, []string{gcmSuite})
	if err := handshake(t, serverConfig, tls.TLS_ECDHE_RSA_WITH_AES_128_CBC_SHA); err != nil {
		t.Fatalf("Expected CBC to be accepted until a restart - %s", err.Error())
	}
	// A restarted server builds its config again.
	serverConfig = TlsConfig(context.TODO(), []tls.Certificate{cert}, nil)
	if err := handshake(t, serverConfig, tls.TLS_ECDHE_RSA_WITH_AES_128_CBC_SHA); err == nil {
		t.Fatalf("Expected CBC to be refused after restricting the suites to %s", gcmSuite)
	}
	if err := handshake(t, serverConfig, tls.TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256); err != nil {
		t.Fatalf("Expected GCM to be accepted - %s", err.Error())
	}
}
