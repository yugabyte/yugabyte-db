/*
 * Copyright (c) YugabyteDB, Inc.
 */

package pitr

import (
	"encoding/json"
	"testing"
	"time"

	ybaclient "github.com/yugabyte/platform-go-client"
	ybav2client "github.com/yugabyte/platform-go-client/v2"
)

// Every field has a different value, so a swapped or dropped field changes the JSON.
func TestToV1PITRConfig(t *testing.T) {
	created := time.Date(2026, 1, 2, 3, 4, 5, 0, time.UTC)
	updated := created.Add(time.Hour)
	tableType := ybav2client.TableType("PGSQL_TABLE_TYPE")
	in := ybav2client.PitrConfig{
		Spec: &ybav2client.PitrConfigSpec{
			Name:                               ybav2client.PtrString("p1"),
			DbName:                             ybav2client.PtrString("db1"),
			TableType:                          &tableType,
			ScheduleInterval:                   ybav2client.PtrInt64(11),
			RetentionPeriod:                    ybav2client.PtrInt64(22),
			IntermittentMinRecoverTimeInMillis: ybav2client.PtrInt64(33),
		},
		Info: &ybav2client.PitrConfigInfo{
			Uuid:                   ybav2client.PtrString("u1"),
			CustomerUuid:           ybav2client.PtrString("c1"),
			MinRecoverTimeInMillis: 44,
			MaxRecoverTimeInMillis: 55,
			State:                  "COMPLETE",
			CreateTime:             &created,
			UpdateTime:             &updated,
			CreatedForDr:           ybav2client.PtrBool(true),
			UsedForXCluster:        ybav2client.PtrBool(false),
			Disabled:               ybav2client.PtrBool(true),
		},
	}
	want := ybaclient.PitrConfig{
		CreateTime:                         &created,
		CreatedForDr:                       ybaclient.PtrBool(true),
		CustomerUUID:                       ybaclient.PtrString("c1"),
		DbName:                             ybaclient.PtrString("db1"),
		Disabled:                           ybaclient.PtrBool(true),
		IntermittentMinRecoverTimeInMillis: ybaclient.PtrInt64(33),
		MaxRecoverTimeInMillis:             55,
		MinRecoverTimeInMillis:             44,
		Name:                               ybaclient.PtrString("p1"),
		RetentionPeriod:                    ybaclient.PtrInt64(22),
		ScheduleInterval:                   ybaclient.PtrInt64(11),
		State:                              "COMPLETE",
		TableType:                          ybaclient.PtrString("PGSQL_TABLE_TYPE"),
		UpdateTime:                         &updated,
		UsedForXCluster:                    ybaclient.PtrBool(false),
		Uuid:                               ybaclient.PtrString("u1"),
	}
	got, _ := json.Marshal(toV1PITRConfig(in))
	exp, _ := json.Marshal(want)
	if string(got) != string(exp) {
		t.Errorf("got  %s\nwant %s", got, exp)
	}
}
