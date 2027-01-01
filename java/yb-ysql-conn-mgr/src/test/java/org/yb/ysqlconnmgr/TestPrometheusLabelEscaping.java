// Copyright (c) YugabyteDB, Inc.
//
// Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except
// in compliance with the License. You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software distributed under the License
// is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express
// or implied. See the License for the specific language governing permissions and limitations
// under the License.
//

package org.yb.ysqlconnmgr;

import static org.yb.AssertionWrappers.assertTrue;
import static org.yb.AssertionWrappers.fail;

import java.net.URL;
import java.sql.Connection;
import java.sql.Statement;
import java.util.ArrayList;
import java.util.List;
import java.util.Scanner;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;
import org.yb.client.TestUtils;
import org.yb.minicluster.MiniYBDaemon;
import org.yb.pgsql.ConnectionEndpoint;
import org.yb.util.RequiresLinux;

/**
 * The YSQL webserver's /prometheus-metrics reports every Connection Manager pool with its role and
 * database names in the "user" and "database" labels. The text format needs '"' and '\' escaped in
 * a label value. One unescaped name makes Prometheus reject the whole scrape, so the node loses
 * all its YSQL metrics for as long as that pool is reported.
 */
@RequiresLinux
@RunWith(value = YBTestRunner.class)
public class TestPrometheusLabelEscaping extends BaseYsqlConnMgr {
  // A '"' in the middle ends the label value early, and a '\' at the end swallows its closing
  // quote.
  private static final String ROLE_NAME = "prom\"role\\";
  private static final String DB_NAME = "prom\"db\\";

  // The same names as the text format must carry them: user="prom\"role\\" and
  // database="prom\"db\\".
  private static final String USER_LABEL = "user=\"prom\\\"role\\\\\"";
  private static final String DATABASE_LABEL = "database=\"prom\\\"db\\\\\"";

  private static final String POOL_METRIC = "ysql_conn_mgr_active_clients{";
  private static final int NUM_RETRIES = 5;

  private static String quoteIdentifier(String name) {
    return "\"" + name.replace("\"", "\"\"") + "\"";
  }

  private String scrapePrometheusMetrics() throws Exception {
    String host = getPgHost(TSERVER_IDX);
    for (MiniYBDaemon ts : miniCluster.getTabletServers().values()) {
      if (!host.equals(ts.getLocalhostIP())) {
        continue;
      }
      URL url = new URL(
          String.format("http://%s:%d/prometheus-metrics", host, ts.getPgsqlWebPort()));
      try (Scanner scanner = new Scanner(url.openConnection().getInputStream())) {
        return scanner.useDelimiter("\\A").next();
      }
    }
    fail("Found no tserver at " + host);
    return null;
  }

  @Test
  public void testRoleAndDatabaseLabels() throws Exception {
    try (Connection conn = connectToPostgres();
         Statement stmt = conn.createStatement()) {
      stmt.execute("CREATE DATABASE " + quoteIdentifier(DB_NAME));
      stmt.execute("CREATE ROLE " + quoteIdentifier(ROLE_NAME) + " LOGIN");
    }

    // Retry, as the new role and database can take a moment to be visible to a new login.
    try (Connection conn = connectWithRetries(
             getConnectionBuilder()
                 .withTServer(TSERVER_IDX)
                 .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
                 .withDatabase(DB_NAME)
                 .withUser(ROLE_NAME),
             NUM_RETRIES);
         Statement stmt = conn.createStatement()) {
      stmt.execute("SELECT 1");

      // Connection Manager publishes a new pool on its next stats tick. /connections is JSON, so
      // it reports these names correctly with or without the escaping under test.
      TestUtils.waitFor(() -> getPool(DB_NAME, ROLE_NAME) != null, 30000);

      List<String> poolLines = new ArrayList<>();
      boolean found = false;
      for (String line : scrapePrometheusMetrics().split("\n")) {
        if (!line.startsWith(POOL_METRIC)) {
          continue;
        }
        poolLines.add(line);
        found |= line.contains(USER_LABEL) && line.contains(DATABASE_LABEL);
      }
      assertTrue(
          String.format("Found no %s line with %s and %s among: %s",
              POOL_METRIC, USER_LABEL, DATABASE_LABEL, poolLines),
          found);
    }
  }
}
