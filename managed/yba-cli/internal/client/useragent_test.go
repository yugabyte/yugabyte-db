/*
 * Copyright (c) YugabyteDB, Inc.
 */

package client

import (
	"net/http"
	"net/http/httptest"
	"net/url"
	"strings"
	"testing"
	"time"

	"github.com/spf13/viper"
)

func TestUserAgentPrefix(t *testing.T) {
	SetVersion("2026.1.0")
	t.Cleanup(func() { SetVersion("0.1.0") })
	tests := map[string]struct {
		value string
		want  string
	}{
		"unset":     {"", "yba-cli/2026.1.0"},
		"blank":     {"   ", "yba-cli/2026.1.0"},
		"set":       {"yba-mcp/0.1 (Claude Code)", "yba-mcp/0.1 (Claude Code) yba-cli/2026.1.0"},
		"trimmed":   {" yba-mcp/0.1 ", "yba-mcp/0.1 yba-cli/2026.1.0"},
		"newline":   {"yba-mcp/0.1\nX-Evil: 1", "yba-cli/2026.1.0"},
		"crlf":      {"yba-mcp/0.1\r\nX-Evil: 1", "yba-cli/2026.1.0"},
		"tab":       {"yba-mcp/0.1\t(x)", "yba-cli/2026.1.0"},
		"non-ascii": {"yba-mcp/0.1 (caf" + string(rune(0xe9)) + ")", "yba-cli/2026.1.0"},
		"max length": {
			strings.Repeat("a", maxUserAgentPrefixLength),
			strings.Repeat("a", maxUserAgentPrefixLength) + " yba-cli/2026.1.0",
		},
		"too long": {strings.Repeat("a", maxUserAgentPrefixLength+1), "yba-cli/2026.1.0"},
	}
	for name, tc := range tests {
		t.Run(name, func(t *testing.T) {
			t.Setenv(userAgentPrefixEnv, tc.value)
			if got := UserAgent(); got != tc.want {
				t.Fatalf("UserAgent() = %q, want %q", got, tc.want)
			}
		})
	}
}

// Every request path, generated or raw, must send the same User-Agent.
func TestUserAgentOnAllClients(t *testing.T) {
	t.Setenv(userAgentPrefixEnv, "yba-mcp/0.1 (test)")
	want := UserAgent()
	if !strings.HasPrefix(want, "yba-mcp/0.1 (test) yba-cli/") {
		t.Fatalf("UserAgent() = %q, want the prefix first", want)
	}

	var got []string
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		got = append(got, r.Header.Get("User-Agent"))
		w.Header().Set("Content-Type", "application/json")
		_, _ = w.Write([]byte("{}"))
	}))
	t.Cleanup(srv.Close)
	u, err := url.Parse(srv.URL)
	if err != nil {
		t.Fatal(err)
	}
	insecure, timeout := viper.Get("insecure"), viper.Get("timeout")
	t.Cleanup(func() {
		viper.Set("insecure", insecure)
		viper.Set("timeout", timeout)
	})
	viper.Set("insecure", true)
	viper.Set("timeout", 30*time.Second)
	c, err := NewAuthAPIClientInitialize(u, "token")
	if err != nil {
		t.Fatal(err)
	}
	c.CustomerUUID = "c1"

	if ua := c.APIClient.GetConfig().UserAgent; ua != want {
		t.Errorf("v1 client User-Agent = %q, want %q", ua, want)
	}
	if ua := c.APIv2Client.GetConfig().UserAgent; ua != want {
		t.Errorf("v2 client User-Agent = %q, want %q", ua, want)
	}

	params := RestAPIParameters{method: http.MethodGet, urlRoute: "x", operationString: "get x"}
	calls := map[string]func(RestAPIParameters) ([]byte, error){
		"RestAPICall":       c.RestAPICall,
		"RestAPICallV2":     c.RestAPICallV2,
		"RestAPICallV1Path": c.RestAPICallV1Path,
	}
	for name, call := range calls {
		got = nil
		if _, err := call(params); err != nil {
			t.Fatalf("%s: %v", name, err)
		}
		if len(got) != 1 || got[0] != want {
			t.Errorf("%s sent User-Agent %q, want %q", name, got, want)
		}
	}
}
