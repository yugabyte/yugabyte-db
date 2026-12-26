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

import java.io.File;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Map;
import java.util.TreeMap;

import org.slf4j.Logger;
import org.slf4j.LoggerFactory;

public class BasePgRegressTest extends BasePgSQLTest {
  private static final Logger LOG = LoggerFactory.getLogger(BasePgRegressTest.class);

  // Postgres flags.
  private static final String MASTERS_FLAG = "FLAGS_pggate_master_addresses";
  private static final String YB_ENABLED_IN_PG_ENV_VAR_NAME = "YB_ENABLED_IN_POSTGRES";

  @Override
  protected Map<String, String> getMasterFlags() {
    Map<String, String> flagMap = super.getMasterFlags();
    flagMap.put("TEST_hide_details_for_pg_regress", "true");
    return flagMap;
  }

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flagMap = super.getTServerFlags();
    appendToYsqlPgConf(flagMap, "compute_query_id=regress");
    appendToYsqlPgConf(flagMap, "yb_explain_hide_non_deterministic_fields=on");
    flagMap.put("TEST_hide_details_for_pg_regress", "true");
    // todo(28972): These tests have multiple problems. For now skip graceful shutdown so we can
    // fix the other issues.
    flagMap.put("graceful_shutdown", "false");
    return flagMap;
  }

  private String getYbHostPortList() {
    // Collect host:port for all tservers
    List<String> hostPortList = new ArrayList<>();
    for (int i = 0; i < miniCluster.getNumTServers(); i++) {
      String host = getPgHost(i);
      int port = isTestRunningWithConnectionManager() ?
          getYsqlConnMgrPort(i) : getPgPort(i);
      hostPortList.add(host + ":" + port);
    }
    return String.join(",", hostPortList);
  }

  public void runPgRegressTest(
      File inputDir, String schedule, long maxRuntimeMillis, File executable,
      Boolean use_all_hosts) throws Exception {
    runPgRegress(inputDir, schedule, null /* tests */, Collections.emptyList(), maxRuntimeMillis,
                 executable, use_all_hosts);
  }

  /**
   * Run test after setupTests, as a schedule named scheduleName that is generated in the output
   * directory instead of read from inputDir.  Only test's output is checked: setupTests run for the
   * objects they create, and their output differences are only logged.
   */
  public void runPgRegressTests(
      File inputDir, String scheduleName, List<String> setupTests, String test, File executable)
      throws Exception {
    List<String> tests = new ArrayList<>(setupTests);
    tests.add(test);
    runPgRegress(inputDir, scheduleName, tests, setupTests, 0 /* maxRuntimeMillis */, executable,
                 false /* use_all_hosts */);
  }

  private void runPgRegress(
      File inputDir, String schedule, List<String> tests, List<String> testsWithUncheckedOutput,
      long maxRuntimeMillis, File executable, boolean use_all_hosts) throws Exception {
    final int tserverIndex = 0;
    PgRegressRunner pgRegress = new PgRegressRunner(inputDir, schedule, maxRuntimeMillis)
        .setTestsWithUncheckedOutput(testsWithUncheckedOutput);
    PgRegressBuilder pgRegressBuilder = new PgRegressBuilder(executable)
        .setDirs(inputDir, pgRegress.outputDir());
    if (tests == null) {
      pgRegressBuilder.setSchedule(schedule);
    } else {
      pgRegressBuilder.setTests(schedule, tests);
    }
    pgRegressBuilder
        .setUser(DEFAULT_PG_USER)
        .setDatabase("yugabyte")
        .setEnvVars(getPgRegressEnvVars());
    if (use_all_hosts) {
      LOG.info("Running pg_regress by connecting to PG backends on all tservers: " +
          getYbHostPortList());
      pgRegressBuilder.setYbHostPortList(getYbHostPortList());
    } else {
      LOG.info("Running pg_regress by connecting to just one tserver: " + getPgHost(tserverIndex));
      pgRegressBuilder
        .setHost(getPgHost(tserverIndex))
        .setPort(isTestRunningWithConnectionManager() ?
            getYsqlConnMgrPort(tserverIndex) : getPgPort(tserverIndex));
    }
    ProcessBuilder procBuilder = pgRegressBuilder.getProcessBuilder();
    pgRegress.run(procBuilder);
  }

  public void runPgRegressTest(
      File inputDir, String schedule, long maxRuntimeMillis,
      File executable) throws Exception {
    runPgRegressTest(
        inputDir, schedule, maxRuntimeMillis, executable, false /* use_all_hosts */);
  }

  public void runPgRegressTest(File inputDir, String schedule) throws Exception {
    runPgRegressTest(
        inputDir, schedule, 0 /* maxRuntimeMillis */,
        PgRegressBuilder.PG_REGRESS_EXECUTABLE);
  }

  public void runPgRegressTest(String schedule, long maxRuntimeMillis) throws Exception {
    runPgRegressTest(
        PgRegressBuilder.PG_REGRESS_DIR /* inputDir */, schedule, maxRuntimeMillis,
        PgRegressBuilder.PG_REGRESS_EXECUTABLE, false /* use_all_hosts */);
  }

  public void runPgRegressTest(String schedule) throws Exception {
    runPgRegressTest(schedule, 0 /* maxRuntimeMillis */);
  }

  protected Map<String, String> getPgRegressEnvVars() {
    Map<String, String> pgRegressEnvVars = new TreeMap<>();
    pgRegressEnvVars.put(MASTERS_FLAG, masterAddresses);
    pgRegressEnvVars.put(YB_ENABLED_IN_PG_ENV_VAR_NAME, "1");

    for (Map.Entry<String, String> entry : System.getenv().entrySet()) {
      String envVarName = entry.getKey();
      if (envVarName.startsWith("postgres_FLAGS_")) {
        String downstreamEnvVarName = envVarName.substring(9);
        LOG.info("Found env var " + envVarName + ", setting " + downstreamEnvVarName + " for " +
                 "pg_regress to " + entry.getValue());
        pgRegressEnvVars.put(downstreamEnvVarName, entry.getValue());
      }
    }

    // A temporary workaround for a failure to look up a user name by uid in an LDAP environment.
    pgRegressEnvVars.put("YB_PG_FALLBACK_SYSTEM_USER_NAME", "yugabyte");

    return pgRegressEnvVars;
  }
}
