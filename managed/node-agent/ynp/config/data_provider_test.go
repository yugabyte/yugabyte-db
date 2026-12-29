// Copyright (c) YugabyteDB, Inc.

package config

import (
	"context"
	"net/http"
	"net/http/httptest"
	"node-agent/util"
	"slices"
	"testing"
)

func TestFetchNodeAgentTLSCipherSuites(t *testing.T) {
	const gcm = "TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256"
	const gcm256 = "TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384"
	keyPath := util.RuntimeConfigEndpoint(
		"c1", util.GlobalRuntimeConfigScopeUuid, nodeAgentTLSCipherSuitesRuntimeKey)
	tests := []struct {
		name    string
		status  int
		body    string
		want    []string
		wantErr bool
	}{
		{"set", http.StatusOK, `["` + gcm + `", "` + gcm256 + `", "` + gcm + `"]`,
			[]string{gcm, gcm256}, false},
		{"default", http.StatusOK, "[]", []string{}, false},
		// Only a value set outside the API validator can be invalid.
		{"invalid", http.StatusOK, `["TLS_AES_128_GCM_SHA256"]`, nil, true},
		// A YBA from before the key returns 404 for it.
		{"unknown key", http.StatusNotFound, `{"error":"No mutable key found"}`, nil, true},
	}
	for _, test := range tests {
		t.Run(test.name, func(t *testing.T) {
			server := httptest.NewServer(http.HandlerFunc(
				func(w http.ResponseWriter, r *http.Request) {
					if r.URL.Path != keyPath {
						http.NotFound(w, r)
						return
					}
					w.WriteHeader(test.status)
					w.Write([]byte(test.body))
				}))
			defer server.Close()
			got, err := fetchNodeAgentTLSCipherSuites(
				context.Background(), server.URL, "api-key", true /* skipTlsVerify */, "c1")
			if (err != nil) != test.wantErr {
				t.Fatalf(
					"fetchNodeAgentTLSCipherSuites() error = %v, wantErr %v",
					err,
					test.wantErr,
				)
			}
			if !slices.Equal(got, test.want) {
				t.Fatalf("fetchNodeAgentTLSCipherSuites() = %q, want %q", got, test.want)
			}
		})
	}
}

func TestNodeAgentTLSCipherSuitesResolver(t *testing.T) {
	ctx := context.Background()
	ciphers := []string{
		"TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256",
		"TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384",
	}
	dataProvider := &MockDataProvider{tlsCipherSuites: ciphers}
	gen := NewYNPConfigGenerator(ctx, &Args{}, dataProvider)
	if err := gen.registerResolvers(); err != nil {
		t.Fatalf("Failed to register resolvers: %v", err)
	}
	value, err := gen.resolvers["ynp_node_agent_tls_cipher_suites"](ctx, dataProvider)
	if err != nil {
		t.Fatalf("Unexpected error: %v", err)
	}
	if got, ok := value.([]string); !ok || !slices.Equal(got, ciphers) {
		t.Fatalf("Expected %q, got %#v", ciphers, value)
	}
}
