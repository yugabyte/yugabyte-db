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

import java.util.Map;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;
import org.yb.util.RequiresReleaseBuild;

/**
 * Runs pg_regress tests covering planner/optimizer estimates.
 */
@RunWith(value=YBTestRunner.class)
public class TestPgRegressPlannerEstimates extends BasePgRegressTest {
    protected Map<String, String> getTServerFlags() {
        Map<String, String> flagMap = super.getTServerFlags();
        // (Auto-Analyze #28057) Query plans change after enabling auto analyze.
        flagMap.put("ysql_enable_auto_analyze", "false");
        // Encourage memstore flush for stabilizing the execution metrics.
        flagMap.put("memstore_size_mb", "1");
        // The default block cache is 50% of the mini cluster's 1GB memory limit (which cannot be
        // raised: MiniYBCluster appends memory_limit_hard_bytes after these flags), and scanning
        // the 1.5GB t1m table of yb.orig.parallel_cost_parity fills it, leaving too little for
        // everything else.
        flagMap.put("db_block_cache_size_bytes", String.valueOf(128L * 1024 * 1024));
        // Let log GC reclaim the t1m load's WAL while it is being written.  The 900s default
        // outlives the test, so every segment is retained and the host free space can fall under
        // reject_writes_min_disk_space_pct.  A low retention needs the xCluster staleness check
        // disabled (0 bypasses it), or every tserver fails flag validation at startup.
        flagMap.put("log_min_seconds_to_retain", "10");
        flagMap.put("xcluster_checkpoint_max_staleness_secs", "0");
        return flagMap;
    }

    // EXPLAIN ANALYZE RocksDB seek/next metrics are unstable in sanitizer and
    // fastdebug builds (see #22052 and #30842), making these estimate checks
    // unreliable there.
    @Test
    @RequiresReleaseBuild
    public void schedule() throws Exception {
        runPgRegressTest("yb_planner_estimates_schedule");
    }
}
