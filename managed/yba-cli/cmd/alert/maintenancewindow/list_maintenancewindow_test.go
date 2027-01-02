/*
 * Copyright (c) YugabyteDB, Inc.
 */

package maintenancewindow

import (
	"fmt"
	"net/http"
	"net/http/httptest"
	"net/url"
	"strings"
	"testing"

	"github.com/spf13/cobra"
	"github.com/spf13/viper"
	ybaclient "github.com/yugabyte/platform-go-client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
	ybaAuthClient "github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/client"
)

const windowsJSON = `[{"uuid":"w1","name":"a"},{"uuid":"w2","name":"b"},` +
	`{"uuid":"w3","name":"a"},{"uuid":"w4","name":"a"}]`

func newTestClient(t *testing.T, calls *[]string) (*ybaAuthClient.AuthAPIClient, func()) {
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		*calls = append(*calls, r.Method+" "+r.URL.Path)
		w.Header().Set("Content-Type", "application/json")
		switch {
		case strings.HasSuffix(r.URL.Path, "/maintenance_windows/list"):
			_, _ = w.Write([]byte(windowsJSON))
		case strings.HasSuffix(r.URL.Path, "/maintenance_windows/page"):
			_, _ = w.Write([]byte(`{"entities":` + windowsJSON +
				`,"hasNext":false,"hasPrev":false,"totalCount":4}`))
		default:
			http.NotFound(w, r)
		}
	}))
	u, _ := url.Parse(srv.URL)
	insecure := viper.Get("insecure")
	viper.Set("insecure", true)
	c, err := ybaAuthClient.NewAuthAPIClientInitialize(u, "token")
	viper.Set("insecure", insecure)
	if err != nil {
		t.Fatal(err)
	}
	c.CustomerUUID = "c1"
	return c, srv.Close
}

func windowUUIDs(ws []ybaclient.MaintenanceWindow) string {
	ids := []string{}
	for _, w := range ws {
		ids = append(ids, w.GetUuid())
	}
	return fmt.Sprint(ids)
}

func TestListMaintenanceWindowsUsesPagedAPIOnlyWithPreview(t *testing.T) {
	for _, preview := range []string{"", "true"} {
		t.Setenv("YBA_FF_PREVIEW", preview)
		var calls []string
		c, done := newTestClient(t, &calls)
		cmd := &cobra.Command{}
		util.AddPreviewPagingFlags(cmd, "maintenance windows", "", true)
		if got := cmd.Flags().Lookup("limit") != nil; got != (preview == "true") {
			t.Errorf("YBA_FF_PREVIEW=%q: --limit present = %v", preview, got)
		}
		got := listMaintenanceWindows(cmd, c, ybaclient.MaintenanceWindowApiFilter{}, "a")
		done()
		joined := strings.Join(calls, ", ")
		usedPaged := strings.Contains(joined, "/page")
		if usedPaged != (preview == "true") || windowUUIDs(got) != "[w1 w3 w4]" {
			t.Errorf("YBA_FF_PREVIEW=%q: calls %q, got %s", preview, joined, windowUUIDs(got))
		}
	}
}

// With --name, the list is filtered on the client, so --offset counts matched windows.
func TestListMaintenanceWindowsOffsetCountsNameMatches(t *testing.T) {
	t.Setenv("YBA_FF_PREVIEW", "true")
	var calls []string
	c, done := newTestClient(t, &calls)
	defer done()
	cmd := &cobra.Command{}
	util.AddPreviewPagingFlags(cmd, "maintenance windows", "", true)
	_ = cmd.Flags().Set("offset", "1")
	_ = cmd.Flags().Set("limit", "1")
	got := listMaintenanceWindows(cmd, c, ybaclient.MaintenanceWindowApiFilter{}, "a")
	if windowUUIDs(got) != "[w3]" {
		t.Errorf("got %s; want [w3]", windowUUIDs(got))
	}
}
