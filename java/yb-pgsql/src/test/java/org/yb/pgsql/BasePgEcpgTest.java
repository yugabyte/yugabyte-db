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

import java.io.BufferedReader;
import java.io.File;
import java.io.FileReader;
import java.io.InputStreamReader;
import java.sql.Connection;
import java.sql.Statement;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Map;
import java.util.TreeMap;
import java.util.TreeSet;

import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.client.TestUtils;

/**
 * Base class for tests that run upstream PostgreSQL ECPG (embedded SQL in C) test schedules.
 *
 * ECPG's test driver is the pg_regress program built from src/interfaces/ecpg/test, so the run
 * goes through PgRegressBuilder and PgRegressRunner.  The postgres build does not build the ECPG
 * tests, so runEcpgSchedule() builds that driver and the test programs with make, which needs a C
 * compiler on the machine that runs the test.
 */
public class BasePgEcpgTest extends BasePgSQLTest {
  private static final Logger LOG = LoggerFactory.getLogger(BasePgEcpgTest.class);

  private static final File ECPG_TEST_DIR =
      new File(TestUtils.getBuildRootDir(), "postgres_build/src/interfaces/ecpg/test");
  private static final File ECPG_PG_REGRESS = new File(ECPG_TEST_DIR, "pg_regress");

  // Same names as in src/interfaces/ecpg/test/Makefile (--dbname and --create-role).
  private static final List<String> DATABASES =
      Arrays.asList("ecpg1_regression", "ecpg2_regression");
  private static final List<String> ROLES =
      Arrays.asList("regress_ecpg_user1", "regress_ecpg_user2");

  @Override
  protected Map<String, String> getMasterFlags() {
    Map<String, String> flagMap = super.getMasterFlags();
    flagMap.put("TEST_hide_details_for_pg_regress", "true");
    return flagMap;
  }

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flagMap = super.getTServerFlags();
    flagMap.put("TEST_hide_details_for_pg_regress", "true");
    flagMap.put("yb_enable_read_committed_isolation", "true");
    // The expected output assumes upstream's insertion-order scans; with hash splitting, tests
    // that select without ORDER BY return rows in a different order.
    flagMap.put("TEST_generate_ybrowid_sequentially", "true");
    appendToYsqlPgConf(flagMap, "yb_use_hash_splitting_by_default=false");
    return flagMap;
  }

  private static void make(File dir, String... targets) throws Exception {
    List<String> command = new ArrayList<>(Arrays.asList("make", "-j4"));
    command.addAll(Arrays.asList(targets));
    ProcessBuilder procBuilder =
        new ProcessBuilder(command).directory(dir).redirectErrorStream(true);
    // The postgres makefiles read these, as they do when yb_build.sh runs them.
    procBuilder.environment().put("YB_BUILD_ROOT", TestUtils.getBuildRootDir().toString());
    procBuilder.environment().put("YB_SRC_ROOT", TestUtils.findYbRootDir());

    Process proc = procBuilder.start();
    StringBuilder output = new StringBuilder();
    try (BufferedReader reader = new BufferedReader(new InputStreamReader(proc.getInputStream()))) {
      String line;
      while ((line = reader.readLine()) != null) {
        output.append(line).append('\n');
      }
    }
    int exitCode = proc.waitFor();
    if (exitCode != 0) {
      throw new AssertionError("'" + String.join(" ", command) + "' in " + dir +
                               " failed with exit code " + exitCode + ":\n" + output);
    }
    LOG.info("'{}' in {} succeeded", String.join(" ", command), dir);
  }

  // Test directories named in the schedule, e.g. "sql" for "test: sql/array".
  private static TreeSet<String> testDirs(File schedule) throws Exception {
    TreeSet<String> dirs = new TreeSet<>();
    try (BufferedReader reader = new BufferedReader(new FileReader(schedule))) {
      String line;
      while ((line = reader.readLine()) != null) {
        if (line.startsWith("test: ") && line.contains("/")) {
          dirs.add(line.substring("test: ".length(), line.indexOf('/')));
        }
      }
    }
    return dirs;
  }

  // Mirrors create_database() and create_role() in pg_regress.c, which --use-existing skips.
  private void createDatabasesAndRoles() throws Exception {
    try (Connection conn = getConnectionBuilder().withUser(DEFAULT_PG_USER).connect();
         Statement stmt = conn.createStatement()) {
      for (String db : DATABASES) {
        stmt.execute("CREATE DATABASE \"" + db + "\" TEMPLATE=template0");
        for (String setting :
             Arrays.asList("lc_messages", "lc_monetary", "lc_numeric", "lc_time")) {
          stmt.execute("ALTER DATABASE \"" + db + "\" SET " + setting + " TO 'C'");
        }
        stmt.execute("ALTER DATABASE \"" + db + "\" SET bytea_output TO 'hex'");
        stmt.execute("ALTER DATABASE \"" + db + "\" SET timezone_abbreviations TO 'Default'");
      }
      for (String role : ROLES) {
        stmt.execute("CREATE ROLE \"" + role + "\" WITH LOGIN");
        for (String db : DATABASES) {
          stmt.execute("GRANT ALL ON DATABASE \"" + db + "\" TO \"" + role + "\"");
        }
      }
    }
  }

  protected void runEcpgSchedule(String schedule) throws Exception {
    make(ECPG_TEST_DIR, "pg_regress");
    for (String dir : testDirs(new File(ECPG_TEST_DIR, schedule))) {
      make(new File(ECPG_TEST_DIR, dir));
    }
    createDatabasesAndRoles();

    Map<String, String> envVars = new TreeMap<>();
    // Same workaround as in BasePgRegressTest: looking up a user name by uid can fail in an LDAP
    // environment.
    envVars.put("YB_PG_FALLBACK_SYSTEM_USER_NAME", "yugabyte");

    final int tserverIndex = 0;
    PgRegressRunner runner = new PgRegressRunner(ECPG_TEST_DIR, schedule, 0 /* maxRuntimeMillis */);
    PgRegressBuilder builder = new PgRegressBuilder(ECPG_PG_REGRESS)
        .setDirs(ECPG_TEST_DIR, runner.outputDir())
        .setSchedule(schedule)
        .setUser(DEFAULT_PG_USER)
        .setDatabase("yugabyte")
        .setEnvVars(envVars)
        .setHost(getPgHost(tserverIndex))
        .setPort(isTestRunningWithConnectionManager() ?
            getYsqlConnMgrPort(tserverIndex) : getPgPort(tserverIndex));
    runner.run(builder.getProcessBuilder());
  }
}
