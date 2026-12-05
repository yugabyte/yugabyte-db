// Copyright (c) YugabyteDB, Inc.
//
// Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except
// in compliance with the License.  You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software distributed under the License
// is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express
// or implied.  See the License for the specific language governing permissions and limitations
// under the License.
//
package org.yb.pgsql;

import java.util.Arrays;
import java.util.List;
import java.util.Map;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.minicluster.MiniYBClusterBuilder;
import org.yb.YBTestRunner;
import org.yb.util.SkipOnTSAN;

import com.google.common.collect.ImmutableMap;

/**
 * Runs the pg_regress test suite on YB code.
 */
@SkipOnTSAN
@RunWith(value=YBTestRunner.class)
public class TestPgRegressTablespaces extends BasePgRegressTest {
  private List<Map<String, String>> perTserverZonePlacementFlags = Arrays.asList(
      ImmutableMap.of(
          "placement_cloud", "cloud1",
          "placement_region", "region1",
          "placement_zone", "zone1"),
      ImmutableMap.of(
          "placement_cloud", "cloud1",
          "placement_region", "region1",
          "placement_zone", "zone2"),
      ImmutableMap.of(
          "placement_cloud", "cloud1",
          "placement_region", "region2",
          "placement_zone", "zone1"),
      ImmutableMap.of(
          "placement_cloud", "cloud2",
          "placement_region", "region1",
          "placement_zone", "zone1"));

  private Map<String, String> masterFlags =
    ImmutableMap.of(
        "placement_cloud", "cloud1",
        "placement_region", "region1",
        "placement_zone", "zone1");

  @Override
  protected void customizeMiniClusterBuilder(MiniYBClusterBuilder builder) {
    super.customizeMiniClusterBuilder(builder);
    builder.enablePgTransactions(true);
    builder.perTServerFlags(perTserverZonePlacementFlags);
    builder.numTservers(perTserverZonePlacementFlags.size());
    builder.addMasterFlags(masterFlags);
    // The schedule exercises the tablespace storage_tier option, which is behind the
    // tiered-storage preview flag.
    builder.addCommonFlag("enable_tiered_storage", "true");
    builder.addCommonFlag("allowed_preview_flags_csv", "enable_tiered_storage");
    // Widen the race in which the load balancer adds replicas to an RF1 transaction status table
    // of a dropped tablespace (its placement falls back to RF3 until the table is deleted):
    // WAL sync latency delays the ADD_SERVER commit past the remote bootstrap snapshot, so the
    // new replica gets a config without itself, and the sleep before opening it lets the leader
    // assign hybrid times to later operations before the new replica starts.
    builder.addMasterFlag("TEST_delay_delete_txn_table_with_missing_tablespace_ms", "10000");
    builder.addCommonTServerFlag("TEST_sleep_before_open_remote_bootstrapped_tablet_ms", "1000");
    builder.addCommonTServerFlag("log_inject_latency", "true");
    builder.addCommonTServerFlag("log_inject_latency_ms_mean", "20");
    builder.addCommonTServerFlag("log_inject_latency_ms_stddev", "0");
  }

  @Override
  public int getTestMethodTimeoutSec() {
    return 5000;
  }

  @Test
  public void testPgRegressTablespaces() throws Exception {
    runPgRegressTest("yb_tablespaces_schedule");
  }
}
