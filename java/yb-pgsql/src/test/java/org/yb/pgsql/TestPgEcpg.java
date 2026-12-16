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
import java.io.InputStreamReader;
import java.sql.Connection;
import java.sql.Statement;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.YBTestRunner;
import org.yb.client.TestUtils;

/**
 * Runs upstream PostgreSQL ECPG (embedded SQL in C) tests that pass against YSQL unchanged.
 *
 * ECPG tests are not built by the postgres build.  This test compiles the ECPG pg_regress and the
 * test programs with make in the postgres build directory, so it needs a C compiler on the machine
 * that runs it.  pg_regress is run with --use-existing, so the databases and roles that the ECPG
 * tests connect to are created here.
 */
@RunWith(value=YBTestRunner.class)
public class TestPgEcpg extends BasePgRegressTestPorted {
  private static final Logger LOG = LoggerFactory.getLogger(TestPgEcpg.class);

  private static final File ECPG_TEST_DIR =
      new File(TestUtils.getBuildRootDir(), "postgres_build/src/interfaces/ecpg/test");
  private static final File ECPG_PG_REGRESS = new File(ECPG_TEST_DIR, "pg_regress");

  // Same names as in src/interfaces/ecpg/test/Makefile (--dbname and --create-role).
  private static final List<String> DATABASES =
      Arrays.asList("ecpg1_regression", "ecpg2_regression");
  private static final List<String> ROLES =
      Arrays.asList("regress_ecpg_user1", "regress_ecpg_user2");

  @Override
  public int getTestMethodTimeoutSec() {
    return 1800;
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

  // Mirrors create_database() and create_role() in pg_regress.c, which are skipped by
  // --use-existing.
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

  @Test
  public void schedule() throws Exception {
    make(ECPG_TEST_DIR, "pg_regress");
    make(new File(ECPG_TEST_DIR, "sql"));
    createDatabasesAndRoles();
    runPgRegressTest(ECPG_TEST_DIR, "yb_ecpg_sql_schedule", 0 /* maxRuntimeMillis */,
                     ECPG_PG_REGRESS);
  }
}
