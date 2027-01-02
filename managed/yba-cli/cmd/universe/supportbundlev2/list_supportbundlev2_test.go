/*
 * Copyright (c) YugabyteDB, Inc.
 */

package supportbundlev2

import (
	"testing"

	"github.com/spf13/cobra"
	ybaclient "github.com/yugabyte/platform-go-client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
)

// With PREVIEW off the command has no paging flags. The list reads pages of 500 as before,
// and an empty page ends it even when the server says more pages exist.
func TestListBundlesPreviewOff(t *testing.T) {
	t.Setenv("YBA_FF_PREVIEW", "")
	cmd := &cobra.Command{}
	util.AddPreviewPagingFlags(cmd, "support bundles", "", true)
	var offsets []int32
	fetch := func(offset, limit int32) ([]ybaclient.SupportBundle, bool, error) {
		if limit != supportBundleV2PageSize {
			t.Errorf("page size %d, want %d", limit, supportBundleV2PageSize)
		}
		offsets = append(offsets, offset)
		if offset > 0 {
			return nil, true, nil
		}
		return []ybaclient.SupportBundle{{}, {}}, true, nil
	}
	got := listBundles(cmd, fetch)
	if len(got) != 2 || len(offsets) != 2 || offsets[1] != 2 {
		t.Errorf("got %d bundles, offsets %v; want 2 bundles, offsets [0 2]", len(got), offsets)
	}
}
