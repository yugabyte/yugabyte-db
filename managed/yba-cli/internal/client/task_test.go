/*
 * Copyright (c) YugabyteDB, Inc.
 */

package client

import (
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"net/url"
	"strings"
	"testing"
	"time"

	"github.com/spf13/viper"
)

func newTaskStatusClient(t *testing.T, status string) *AuthAPIClient {
	t.Helper()
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "application/json")
		_ = json.NewEncoder(w).Encode(map[string]interface{}{
			"status":  status,
			"title":   "Software Upgrade",
			"percent": 50.0,
			"details": map[string]interface{}{"taskDetails": []interface{}{}},
		})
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
	return c
}

// A paused task does not change until it is resumed, so the wait must end at once and
// must not report success.
func TestWaitForTaskStopsOnPaused(t *testing.T) {
	for name, wait := range map[string]func(*AuthAPIClient) error{
		"ci":          func(c *AuthAPIClient) error { return c.WaitForTaskCI("t1", "Upgrading") },
		"progressbar": func(c *AuthAPIClient) error { return c.WaitForTaskProgressBar("t1", "Up") },
	} {
		t.Run(name, func(t *testing.T) {
			err := wait(newTaskStatusClient(t, "Paused"))
			if err == nil || !strings.Contains(err.Error(), "paused") {
				t.Fatalf("got %v, want a paused error", err)
			}
		})
	}
}

func TestWaitForTaskSuccess(t *testing.T) {
	if err := newTaskStatusClient(t, "Success").WaitForTaskCI("t1", "Upgrading"); err != nil {
		t.Fatalf("got %v, want nil", err)
	}
}
