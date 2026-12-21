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
import java.io.IOException;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Map;

import org.junit.After;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.junit.runners.Parameterized;
import org.yb.YBParameterizedTestRunner;
import org.yb.client.TestUtils;

/**
 * Runs each upstream test listed in a yb_single_tests file by itself, on a fresh cluster, as its
 * own JUnit case.  An area directory (src/test/regress, src/test/isolation, src/pl/plpgsql/src,
 * contrib/<ext> or src/test/modules/<mod>) holds a yb_single_tests file for the tests of that area
 * that YB runs unmodified.  Each line is "<test> [<setup test>,...]": the setup tests, from the
 * same directory, run first in the same pg_regress call, for a test that reads objects other
 * tests create.  Only the test's own output is checked; a setup test is often one whose output
 * differs on YB, and it runs only for the objects it creates.
 */
@RunWith(value = YBParameterizedTestRunner.class)
public class TestPgRegressSingle extends BasePgRegressTest {
  private static final String INDEX_FILE_NAME = "yb_single_tests";
  private static final File PG_BUILD_DIR = new File(TestUtils.getBuildRootDir(), "postgres_build");

  private final String name;
  private final File inputDir;
  private final String test;
  private final List<String> setupTests;
  private final boolean ported;

  public TestPgRegressSingle(
      String name, File inputDir, String test, List<String> setupTests, boolean ported) {
    this.name = name;
    this.inputDir = inputDir;
    this.test = test;
    this.setupTests = setupTests;
    this.ported = ported;
  }

  @Parameterized.Parameters(name = "{0}")
  public static List<Object[]> parameters() throws IOException {
    List<Object[]> cases = new ArrayList<>();
    // Like the schedule-based classes: contrib tests run without the ported-test flags, all other
    // areas with them.
    addCases(cases, "regress", PgRegressBuilder.PG_REGRESS_DIR, true);
    addCases(cases, "isolation", PgRegressBuilder.PG_ISOLATION_REGRESS_DIR, true);
    addCases(cases, "plpgsql", new File(PG_BUILD_DIR, "src/pl/plpgsql/src"), true);
    for (File dir : subdirs(new File(PG_BUILD_DIR, "contrib"))) {
      addCases(cases, "contrib_" + dir.getName(), dir, false);
    }
    for (File dir : subdirs(new File(PG_BUILD_DIR, "src/test/modules"))) {
      addCases(cases, "modules_" + dir.getName(), dir, true);
    }
    return cases;
  }

  private static File[] subdirs(File dir) {
    File[] subdirs = dir.listFiles(File::isDirectory);
    if (subdirs == null) {
      return new File[0];
    }
    Arrays.sort(subdirs);
    return subdirs;
  }

  private static void addCases(List<Object[]> cases, String area, File dir, boolean ported)
      throws IOException {
    File index = new File(dir, INDEX_FILE_NAME);
    if (!index.exists()) {
      return;
    }
    for (String line : Files.readAllLines(index.toPath())) {
      line = line.trim();
      if (line.isEmpty() || line.startsWith("#")) {
        continue;
      }
      String[] fields = line.split("\\s+");
      if (fields.length > 2) {
        throw new IllegalArgumentException(index + ": expected <test> [<setup>,...]: " + line);
      }
      List<String> setupTests =
          fields.length == 2 ? Arrays.asList(fields[1].split(",")) : new ArrayList<>();
      // The name is the CI test descriptor's parameter, so keep it free of path separators.
      cases.add(new Object[]{area + "_" + fields[0], dir, fields[0], setupTests, ported});
    }
  }

  @Override
  public int getTestMethodTimeoutSec() {
    return 1800;
  }

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flagMap = super.getTServerFlags();
    if (ported) {
      BasePgRegressTestPorted.addPortedTServerFlags(flagMap);
    }
    return flagMap;
  }

  // Give every case a new cluster: the next case may need other flags, must not see what this one
  // left behind, and must not inherit a cluster this one hung or crashed.  restart() would keep
  // the data.
  @After
  public void recreateClusterForNextCase() {
    markClusterNeedsRecreation();
  }

  @Test
  public void test() throws Exception {
    File executable = new File(inputDir, "specs/" + test + ".spec").exists()
        ? PgRegressBuilder.PG_ISOLATION_REGRESS_EXECUTABLE
        : PgRegressBuilder.PG_REGRESS_EXECUTABLE;
    // pg_regress writes into a directory named after the schedule, which must not exist yet, so
    // each case needs its own name.
    runPgRegressTests(inputDir, "yb_single_" + name, setupTests, test, executable);
  }
}
