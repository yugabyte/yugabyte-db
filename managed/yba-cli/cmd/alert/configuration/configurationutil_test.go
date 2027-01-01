/*
 * Copyright (c) YugabyteDB, Inc.
 */

package configuration

import (
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"net/url"
	"reflect"
	"strings"
	"sync/atomic"
	"testing"

	"github.com/spf13/viper"
	ybaclient "github.com/yugabyte/platform-go-client"
	ybaAuthClient "github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/client"
)

// alertConfigFixtures holds overlapping, case-only and duplicate names, oldest first.
var alertConfigFixtures = []map[string]string{
	{"uuid": "u-old", "name": "p1", "createTime": "2026-01-01T00:00:00Z"},
	{"uuid": "u-other", "name": "p1-other", "createTime": "2026-02-01T00:00:00Z"},
	{"uuid": "u-upper", "name": "P1", "createTime": "2026-03-01T00:00:00Z"},
	{"uuid": "u-new", "name": "p1", "createTime": "2026-04-01T00:00:00Z"},
}

// fakeListAlertConfigs serves the fixtures that contain the filter name in any case, like the
// server's ilike. It returns the number of list calls made.
func fakeListAlertConfigs(t *testing.T) (*ybaAuthClient.AuthAPIClient, func() int32) {
	t.Helper()
	var calls int32
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.URL.Path != "/api/v1/customers/c1/alert_configurations/list" {
			http.NotFound(w, r)
			return
		}
		atomic.AddInt32(&calls, 1)
		var f ybaclient.AlertConfigurationApiFilter
		if err := json.NewDecoder(r.Body).Decode(&f); err != nil {
			t.Errorf("decode filter: %v", err)
		}
		out := make([]map[string]string, 0)
		for _, a := range alertConfigFixtures {
			if strings.Contains(strings.ToLower(a["name"]), strings.ToLower(f.GetName())) {
				out = append(out, a)
			}
		}
		w.Header().Set("Content-Type", "application/json")
		_ = json.NewEncoder(w).Encode(out)
	}))
	t.Cleanup(srv.Close)
	u, _ := url.Parse(srv.URL)
	insecure := viper.Get("insecure")
	t.Cleanup(func() { viper.Set("insecure", insecure) })
	viper.Set("insecure", true)
	c, err := ybaAuthClient.NewAuthAPIClientInitialize(u, "token")
	if err != nil {
		t.Fatal(err)
	}
	c.CustomerUUID = "c1"
	return c, func() int32 { return atomic.LoadInt32(&calls) }
}

func uuidsOf(alerts []ybaclient.AlertConfiguration) []string {
	uuids := make([]string, 0, len(alerts))
	for _, a := range alerts {
		uuids = append(uuids, a.GetUuid())
	}
	return uuids
}

func TestFindAlertConfigurationsByName(t *testing.T) {
	c, calls := fakeListAlertConfigs(t)
	tests := []struct {
		name string
		want []string
	}{
		{"p1", []string{"u-new", "u-upper", "u-old"}},
		{"P1", []string{"u-new", "u-upper", "u-old"}},
		{"p1-other", []string{"u-other"}},
		{"p", []string{}},
		{"missing", []string{}},
	}
	for _, tc := range tests {
		got := uuidsOf(findAlertConfigurationsByName(c, tc.name, "Describe"))
		if !reflect.DeepEqual(got, tc.want) {
			t.Errorf("find %q = %v, want %v", tc.name, got, tc.want)
		}
	}
	if got := calls(); got != int32(len(tests)) {
		t.Errorf("list calls = %d, want one per lookup (%d)", got, len(tests))
	}
}

func TestUniqueAlertConfiguration(t *testing.T) {
	c, _ := fakeListAlertConfigs(t)

	for name, want := range map[string]string{"p1-other": "u-other", "P1-OTHER": "u-other"} {
		a, err := uniqueAlertConfiguration(findAlertConfigurationsByName(c, name, "Delete"), name)
		if err != nil || a.GetUuid() != want {
			t.Errorf("unique %q = %q, %v; want %q", name, a.GetUuid(), err, want)
		}
	}

	// p1 and P1 differ only by case, so they are duplicates too.
	_, err := uniqueAlertConfiguration(findAlertConfigurationsByName(c, "p1", "Delete"), "p1")
	if err == nil || !strings.Contains(err.Error(), "u-new, u-upper, u-old") {
		t.Errorf("unique p1 error = %v, want one that lists u-new, u-upper, u-old", err)
	}

	_, err = uniqueAlertConfiguration(
		findAlertConfigurationsByName(c, "missing", "Delete"), "missing")
	if err == nil || !strings.Contains(err.Error(), "no alert policy") {
		t.Errorf("unique missing error = %v, want not found", err)
	}
}
