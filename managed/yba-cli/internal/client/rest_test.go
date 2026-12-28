/*
 * Copyright (c) YugabyteDB, Inc.
 */

package client

import (
	"net/http"
	"net/http/httptest"
	"net/url"
	"testing"
	"time"
)

func slowServerClient(t *testing.T, delay, clientTimeout time.Duration) *AuthAPIClient {
	t.Helper()
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		time.Sleep(delay)
		w.Write([]byte(`{}`))
	}))
	t.Cleanup(srv.Close)
	u, err := url.Parse(srv.URL)
	if err != nil {
		t.Fatal(err)
	}
	return &AuthAPIClient{
		RestClient: &RestAPIClient{
			Client: &http.Client{Timeout: clientTimeout},
			Host:   u.Host,
			Scheme: u.Scheme,
		},
	}
}

// A call that sets timeout outlives the client's own timeout; create relies on this because the
// server can read the DB tarball within the request.
func TestRestAPICallTimeoutOverridesClientTimeout(t *testing.T) {
	a := slowServerClient(t, 200*time.Millisecond, 50*time.Millisecond)
	params := RestAPIParameters{method: http.MethodPost, urlRoute: "x", operationString: "test"}

	if _, err := a.RestAPICall(params); err == nil {
		t.Error("without timeout: got no error, want the client's timeout")
	}

	params.timeout = 5 * time.Second
	if _, err := a.RestAPICall(params); err != nil {
		t.Errorf("with timeout: %v", err)
	}
	if got := a.RestClient.Client.Timeout; got != 50*time.Millisecond {
		t.Errorf("shared client timeout changed to %s", got)
	}
}
