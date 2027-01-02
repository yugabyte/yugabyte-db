/*
 * Copyright (c) YugabyteDB, Inc.
 */

package storageconfigurationutil

import (
	"fmt"
	"net/http"
	"net/http/httptest"
	"net/url"
	"testing"

	"github.com/spf13/cobra"
	"github.com/spf13/viper"
	ybaclient "github.com/yugabyte/platform-go-client"
	ybaAuthClient "github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/client"
)

func TestListStoragePagingFlagsNeedPreview(t *testing.T) {
	for _, preview := range []string{"", "true"} {
		t.Setenv("YBA_FF_PREVIEW", preview)
		cmd := &cobra.Command{}
		AddListPagingFlags(cmd)
		for _, f := range []string{"offset", "limit"} {
			if got := cmd.Flags().Lookup(f) != nil; got != (preview == "true") {
				t.Errorf("YBA_FF_PREVIEW=%q: --%s present = %v", preview, f, got)
			}
		}
		if cmd.Flags().Lookup("page-size") != nil {
			t.Errorf("YBA_FF_PREVIEW=%q: --page-size present; the list is paged on the "+
				"client", preview)
		}
	}
}

// The paging flags apply to the one v1 list call, with no other call. YBA returns the list in
// no fixed order, so with PREVIEW on it is sorted by name, then UUID, in each storage code.
func TestListStorageConfigsPagesOnClient(t *testing.T) {
	t.Setenv("YBA_FF_PREVIEW", "true")
	var calls []string
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		calls = append(calls, r.Method+" "+r.URL.Path)
		w.Header().Set("Content-Type", "application/json")
		_, _ = w.Write([]byte(`[
			{"configUUID":"s4","configName":"d","name":"S3","type":"STORAGE","data":{}},
			{"configUUID":"g1","configName":"b","name":"GCS","type":"STORAGE","data":{}},
			{"configUUID":"s2","configName":"c","name":"S3","type":"STORAGE","data":{}},
			{"configUUID":"x1","configName":"e","name":"SMTP","type":"ALERTS","data":{}},
			{"configUUID":"s3","configName":"d","name":"S3","type":"STORAGE","data":{}},
			{"configUUID":"s1","configName":"a","name":"S3","type":"STORAGE","data":{}}]`))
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

	for _, tc := range []struct {
		code, offset, limit, want string
	}{
		{"S3", "1", "1", "[s2]"},
		{"S3", "0", "0", "[s1 s2 s3 s4]"},
		{"", "1", "2", "[s2 s3]"}, // all codes: S3 first, then GCS
		{"", "4", "0", "[g1]"},
	} {
		calls = nil
		cmd := &cobra.Command{}
		cmd.Flags().String("name", "", "")
		AddListPagingFlags(cmd)
		_ = cmd.Flags().Set("offset", tc.offset)
		_ = cmd.Flags().Set("limit", tc.limit)
		got := listStorageConfigs(cmd, c, tc.code, tc.code)
		if ids := configUUIDs(got); ids != tc.want {
			t.Errorf("code %q offset %s limit %s: got %s, want %s", tc.code, tc.offset,
				tc.limit, ids, tc.want)
		}
		if len(calls) != 1 {
			t.Errorf("calls %v; want one v1 list call", calls)
		}
	}

	// With PREVIEW off, the order stays as YBA returns it.
	t.Setenv("YBA_FF_PREVIEW", "")
	cmd := &cobra.Command{}
	cmd.Flags().String("name", "", "")
	if ids := configUUIDs(listStorageConfigs(cmd, c, "S3", "S3")); ids != "[s4 s2 s3 s1]" {
		t.Errorf("preview off: got %s, want [s4 s2 s3 s1]", ids)
	}
}

func configUUIDs(cs []ybaclient.CustomerConfigUI) string {
	ids := []string{}
	for _, c := range cs {
		ids = append(ids, c.GetConfigUUID())
	}
	return fmt.Sprint(ids)
}
