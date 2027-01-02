/*
 * Copyright (c) YugabyteDB, Inc.
 */

package backup

import (
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"net/url"
	"strings"
	"testing"
	"time"

	"github.com/spf13/cobra"
	"github.com/spf13/viper"
	ybaclient "github.com/yugabyte/platform-go-client"
	ybav2client "github.com/yugabyte/platform-go-client/v2"
	ybaAuthClient "github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/client"
)

// Every field has a different value, so a swapped or dropped field changes the JSON.
func TestToCommonBackupInfo(t *testing.T) {
	created := time.Date(2026, 1, 2, 3, 4, 5, 0, time.UTC)
	updated := created.Add(time.Hour)
	completed := created.Add(2 * time.Hour)
	state := ybav2client.BackupState("Completed")
	in := ybav2client.Backup{
		Spec: &ybav2client.BackupSpec{
			KeyspaceTables: []ybav2client.BackupKeyspaceTables{{
				Keyspace:          ybav2client.PtrString("ks1"),
				AllTables:         ybav2client.PtrBool(true),
				TablesList:        []string{"t1"},
				TableUuidList:     []string{"tu1"},
				BackupSizeInBytes: ybav2client.PtrInt64(7),
				DefaultLocation:   ybav2client.PtrString("s3://b/l"),
				PerRegionLocations: []ybav2client.BackupRegionLocation{{
					Region:   ybav2client.PtrString("r1"),
					Location: ybav2client.PtrString("loc1"),
					HostBase: ybav2client.PtrString("hb1"),
				}},
				BackupPointInTimeRestoreWindow: &ybav2client.BackupPointInTimeRestoreWindow{
					TimestampRetentionWindowStartMillis: ybav2client.PtrInt64(100),
					TimestampRetentionWindowEndMillis:   ybav2client.PtrInt64(200),
				},
			}},
		},
		Info: &ybav2client.BackupInfo{
			Uuid:                   ybav2client.PtrString("b2"),
			BaseBackupUuid:         ybav2client.PtrString("b1"),
			State:                  &state,
			StorageConfigUuid:      ybav2client.PtrString("sc1"),
			KmsConfigUuid:          ybav2client.PtrString("kms1"),
			TaskUuid:               ybav2client.PtrString("task1"),
			CreateTime:             &created,
			UpdateTime:             &updated,
			CompletionTime:         &completed,
			TotalBackupSizeInBytes: ybav2client.PtrInt64(9),
			Sse:                    ybav2client.PtrBool(true),
			TableByTableBackup:     ybav2client.PtrBool(false),
		},
	}
	want := ybaclient.CommonBackupInfo{
		BackupUUID:     "b2",
		BaseBackupUUID: "b1",
		CompletionTime: &completed,
		CreateTime:     &created,
		KmsConfigUUID:  "kms1",
		ResponseList: []ybaclient.KeyspaceTablesList{{
			AllTables: true,
			BackupPointInTimeRestoreWindow: ybaclient.BackupPointInTimeRestoreWindow{
				TimestampRetentionWindowStartMillis: 100,
				TimestampRetentionWindowEndMillis:   200,
			},
			BackupSizeInBytes: 7,
			DefaultLocation:   "s3://b/l",
			Keyspace:          "ks1",
			PerRegionLocations: []ybaclient.RegionLocations{
				{HOST_BASE: "hb1", LOCATION: "loc1", REGION: "r1"},
			},
			TableUUIDList: []string{"tu1"},
			TablesList:    []string{"t1"},
		}},
		Sse:                    true,
		State:                  "Completed",
		StorageConfigUUID:      "sc1",
		TableByTableBackup:     false,
		TaskUUID:               "task1",
		TotalBackupSizeInBytes: 9,
		UpdateTime:             &updated,
	}
	got, _ := json.Marshal(toCommonBackupInfo(in))
	exp, _ := json.Marshal(want)
	if string(got) != string(exp) {
		t.Errorf("got  %s\nwant %s", got, exp)
	}
}

func TestListIncrementalBackupsUsesPagedAPIOnlyWithPreview(t *testing.T) {
	for _, preview := range []string{"", "true"} {
		t.Setenv("YBA_FF_PREVIEW", preview)
		var calls []string
		srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
			calls = append(calls, r.Method+" "+r.URL.Path)
			w.Header().Set("Content-Type", "application/json")
			switch {
			case strings.HasSuffix(r.URL.Path, "/app_version"):
				_, _ = w.Write([]byte(`{"version":"2026.2.0.0-b1"}`))
			case strings.HasSuffix(r.URL.Path, "/list_increments"):
				_, _ = w.Write([]byte(`[]`))
			case strings.HasSuffix(r.URL.Path, "/increments/page"):
				_, _ = w.Write([]byte(`{"entities":[],"hasNext":false,"hasPrev":false}`))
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
		cmd := &cobra.Command{}
		cmd.Flags().String("backup-uuid", "b1", "")
		addPagedIncrementFlags(cmd)
		if got := cmd.Flags().Lookup("limit") != nil; got != (preview == "true") {
			t.Errorf("YBA_FF_PREVIEW=%q: --limit present = %v", preview, got)
		}

		listIncrementalBackups(cmd, c, "b1")
		srv.Close()

		got := strings.Join(calls, ", ")
		usedPaged := strings.Contains(got, "/increments/page")
		usedV1 := strings.Contains(got, "/list_increments")
		if preview == "true" && (!usedPaged || usedV1) {
			t.Errorf("preview on: calls %q; want the paged API only", got)
		}
		if preview == "" && (usedPaged || !usedV1 || strings.Contains(got, "app_version")) {
			t.Errorf("preview off: calls %q; want only the v1 list", got)
		}
	}
}
