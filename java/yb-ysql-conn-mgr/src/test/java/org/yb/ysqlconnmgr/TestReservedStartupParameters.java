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

import static org.yb.AssertionWrappers.assertEquals;
import static org.yb.AssertionWrappers.assertNotNull;
import static org.yb.AssertionWrappers.assertTrue;
import static org.yb.AssertionWrappers.fail;

import com.google.gson.JsonObject;
import java.sql.Connection;
import java.sql.ResultSet;
import java.sql.SQLException;
import java.sql.Statement;
import java.util.Collections;
import java.util.Map;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;
import org.yb.minicluster.MiniYBClusterBuilder;
import org.yb.pgsql.ConnectionEndpoint;
import org.yb.util.RequiresLinux;

@RequiresLinux
@RunWith(value = YBTestRunner.class)
public class TestReservedStartupParameters extends BaseYsqlConnMgr {

  @Override
  protected void customizeMiniClusterBuilder(MiniYBClusterBuilder builder) {
    super.customizeMiniClusterBuilder(builder);
    builder.replicationFactor(1);
  }

  private static final int SOCKET_TIMEOUT_MS = 10000;
  private static final String[][] RESERVED_PARAMETERS = {
    {"yb_ycm_internal_use_tserver_key_auth", "1"},
    {"yb_ycm_internal_is_client_ysqlconnmgr", "1"},
    {"yb_ycm_internal_authonly", "1"},
    {"yb_ycm_internal_is_control_conn", "1"},
    {"yb_ycm_internal_auth_remote_host", "192.0.2.1"},
    {"yb_ycm_internal_logical_conn_type", "E"},
    {"yb_ycm_internal_client_cert", "1"},
    {"yb_ycm_internal_future_parameter", "1"},
    {"yb_ycm_internal_client_addr", "192.168.1.1"},
    {"yb_ycm_internal_client_port", "9432"},
    {"yb_ycm_internal_server_addr", "192.0.2.1"},
    {"yb_ycm_internal_server_port", "9433"},
    // A second end marker, after the connection manager's own.
    {"yb_ycm_internal_end", "1"},
    {"yb_conn_mgr_client_hostname", "example.com"},
    // Only internal connections may set this. An invalid value is a FATAL in the backend that
    // parses it, and a valid one must not be silently dropped.
    {"yb_internal_conn_kind", "bogus"},
    {"yb_internal_conn_kind", "relcache_init"},
  };

  public TestReservedStartupParameters() {
    // Required for TLS connections to resolve correctly in the test environment;
    // certificates are issued for IP addresses, not hostnames.
    useIpWithCertificate = true;
  }

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flagMap = super.getTServerFlags();
    flagMap.put("use_client_to_server_encryption", "true");
    flagMap.put("certs_for_client_dir", certsDir());
    return flagMap;
  }

  private static boolean errorContains(Throwable error, String expected) {
    for (Throwable cause = error; cause != null; cause = cause.getCause()) {
      if (cause.getMessage() != null && cause.getMessage().contains(expected)) {
        return true;
      }
    }
    return false;
  }

  /*
   * Below test validates startup parameters passed via "options" flag to database
   * are rejected. In auth passthrough this fails only the logical connection; the shared
   * control backend stays up.
   */
  @Test
  public void testRejectsConnectionManagerStartupParameters() throws Exception {
    for (String[] parameter : RESERVED_PARAMETERS) {
      // Not JDBC: it does not wait for the server to close a rejected connection, so the next
      // attempt could spawn a second control backend. TLS: the HBA only lets hostssl clients in.
      ErrorResponse error = rawConnBuilder()
          .ssl()
          .socketTimeoutMs(SOCKET_TIMEOUT_MS)
          .startupParam("options", "-c " + parameter[0] + "=" + parameter[1])
          .connectExpectingErrorAfterAuth();
      assertReservedError(parameter[0], error);
    }

    assertControlBackendUp();
  }

  /*
   * Reserved parameters in "options" are rejected wherever they appear in the string, in both
   * auth passthrough and auth backend modes.
   */
  @Test
  public void testRejectsReservedParametersAfterOtherSwitch() throws Exception {
    assertReservedParametersAfterOtherSwitchRejected();

    restartClusterWithAdditionalFlags(Collections.emptyMap(),
        Collections.singletonMap("ysql_conn_mgr_use_auth_backend", "true"));
    // Later tests expect auth passthrough.
    markClusterNeedsRecreation();
    assertReservedParametersAfterOtherSwitchRejected();
  }

  private void assertReservedParametersAfterOtherSwitchRejected() throws Exception {
    String[][] legacyParameters = {
      {"yb_is_client_ysqlconnmgr", "1"},
      {"yb_use_tserver_key_auth", "1"},
    };
    for (String[][] parameters : new String[][][] {RESERVED_PARAMETERS, legacyParameters}) {
      for (String[] parameter : parameters) {
        try (Connection connection = getConnectionBuilder()
                 .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
                 .withOptions("-e -c " + parameter[0] + "=" + parameter[1])
                 .connect()) {
          fail("Reserved startup parameter accepted: " + parameter[0]);
        } catch (SQLException error) {
          assertTrue("Unexpected error for startup parameter " + parameter[0] + ": " + error,
              errorContains(error, "startup parameter \"" + parameter[0] + "\" is reserved"));
        }
      }
    }

    // Other switches in "options" still work.
    try (Connection connection = getConnectionBuilder()
             .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
             .withOptions("-e -c work_mem=8MB")
             .connect();
         Statement stmt = connection.createStatement()) {
      ResultSet rs = stmt.executeQuery("SHOW work_mem");
      assertTrue(rs.next());
      assertTrue("work_mem not applied: " + rs.getString(1), rs.getString(1).equals("8MB"));
    }
  }

  /*
   * Below test validates startup parameters passed directy as key value pair in connection string
   * gets rejected by connection manager. In auth passthrough this fails only the logical
   * connection; the shared control backend stays up.
   */
  @Test
  public void testRejectsRawConnectionManagerStartupParameters() throws Exception {
    for (String[] parameter : RESERVED_PARAMETERS) {
      assertReservedParameterRejected(parameter[0], parameter[1]);
    }

    assertControlBackendUp();
  }

  // Send a NON-SSL request to connection manager by explictly setting the startup
  // parameter for forwarding conn type in client startup message.
  @Test
  public void testCannotOverrideLogicalConnectionType() throws Exception {
    assertReservedParameterRejected("yb_ycm_internal_logical_conn_type", "E");
  }

  private void assertControlBackendUp() throws Exception {
    Thread.sleep(2 * STATS_UPDATE_INTERVAL * 1_000);
    JsonObject pool = getPool("control_connection", "control_connection");
    assertNotNull("Expected a control_connection pool", pool);
    assertEquals("Control backend should stay up after rejecting reserved parameters", 1,
        pool.get("active_physical_connections").getAsInt()
            + pool.get("idle_physical_connections").getAsInt());
  }

  private void assertReservedParameterRejected(String name, String value) throws Exception {
    ErrorResponse error = rawConnBuilder()
        .socketTimeoutMs(SOCKET_TIMEOUT_MS)
        .startupParam(name, value)
        .connectExpectingError();
    assertReservedError(name, error);
  }

  private static void assertReservedError(String name, ErrorResponse error) {
    assertTrue("Unexpected error for startup parameter " + name + ": " + error,
        error.toString().contains(
            "startup parameter \"" + name + "\" is reserved"));
  }
}
