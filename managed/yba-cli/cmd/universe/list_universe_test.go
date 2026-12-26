/*
 * Copyright (c) YugabyteDB, Inc.
 */

package universe

import (
	"fmt"
	"net/http"
	"net/http/httptest"
	"net/url"
	"testing"

	"github.com/spf13/cobra"
	"github.com/spf13/viper"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
	ybaAuthClient "github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/client"
)

// With PREVIEW on, --offset and --limit apply to the one v1 list call, with no call per
// universe. YBA returns the list in no fixed order, so it is sorted by name first. With
// PREVIEW off, the flags do not exist and the order stays as YBA returns it.
func TestListUniversesPagesOnClientOnlyWithPreview(t *testing.T) {
	var calls []string
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		calls = append(calls, r.Method+" "+r.URL.Path)
		w.Header().Set("Content-Type", "application/json")
		_, _ = w.Write([]byte(`[{"universeUUID":"u3","name":"c"},` +
			`{"universeUUID":"u1","name":"a"},{"universeUUID":"u2","name":"b"}]`))
	}))
	defer srv.Close()
	u, _ := url.Parse(srv.URL)
	insecure := viper.Get("insecure")
	viper.Set("insecure", true)
	c, err := ybaAuthClient.NewAuthAPIClientInitialize(u, "token")
	viper.Set("insecure", insecure)
	if err != nil {
		t.Fatal(err)
	}
	c.CustomerUUID = "c1"

	for _, preview := range []string{"", "true"} {
		t.Setenv("YBA_FF_PREVIEW", preview)
		calls = nil
		cmd := &cobra.Command{}
		cmd.Flags().StringP("name", "n", "", "")
		util.AddPreviewPagingFlags(cmd, "universes", "", false)
		want := "[u3 u1 u2]"
		if preview == "true" {
			_ = cmd.Flags().Set("offset", "1")
			_ = cmd.Flags().Set("limit", "1")
			want = "[u2]"
		} else if cmd.Flags().Lookup("limit") != nil {
			t.Fatal("preview off: --limit present")
		}
		ids := []string{}
		for _, u := range listUniverses(cmd, c) {
			ids = append(ids, u.GetUniverseUUID())
		}
		if fmt.Sprint(ids) != want || len(calls) != 1 {
			t.Errorf("YBA_FF_PREVIEW=%q: got %v after calls %v; want %s after one call",
				preview, ids, calls, want)
		}
	}
}
