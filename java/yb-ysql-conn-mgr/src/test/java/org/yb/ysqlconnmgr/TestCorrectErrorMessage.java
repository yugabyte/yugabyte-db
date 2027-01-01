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

import com.yugabyte.util.PSQLException;
import java.io.EOFException;
import java.net.SocketException;
import java.sql.Connection;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;
import org.yb.minicluster.MiniYBClusterBuilder;
import org.yb.util.RequiresLinux;
import org.yb.pgsql.ConnectionBuilder;
import org.yb.pgsql.ConnectionEndpoint;
import org.yb.ysqlconnmgr.PgWireProtocol.PgMessage;
import static org.yb.AssertionWrappers.assertEquals;
import static org.yb.AssertionWrappers.assertTrue;
import static org.yb.AssertionWrappers.fail;

@RequiresLinux
@RunWith(value = YBTestRunner.class)
public class TestCorrectErrorMessage extends BaseYsqlConnMgr {
  private static final String CUSTOM_PG_HBA_CONFIG =
      "host    yugabyte    yugabyte   all   md5, " +
      "host    wrong_db    yugabyte    all    trust, " +
      "host    all    yugabyte     all    md5, " +
      "host    all    wrong_user   all   trust, " +
      "host    all    all          all    trust";

  private static final String WRONG_USER_ERR_STRING = "role \"wrong_user\" does not exist";
  private static final String WRONG_DB_ERR_STRING = "database \"wrong_db\" does not exist";


  @Override
  protected void customizeMiniClusterBuilder(MiniYBClusterBuilder builder) {
    super.customizeMiniClusterBuilder(builder);

    // At max there should be only one connection in the control connection pool.
    // pool size of control connection = ysql_max_connections / 10
    builder.addCommonTServerFlag("ysql_max_connections", "15");
    builder.addCommonTServerFlag("ysql_hba_conf_csv", CUSTOM_PG_HBA_CONFIG);
  }

  @Override
  public ConnectionBuilder connectionBuilderForVerification(ConnectionBuilder builder) {
    return builder.withUser("yugabyte").withPassword("yugabyte");
  }

  public void checkBrokenControlConnection() throws Exception {
    try (Connection connection =
        getConnectionBuilder().withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
                              .withUser("yugabyte")
                              .withPassword("yugabyte")
                              .connect()) {
    };
  }

  // GH #19781: If the authentication fails, the control connection gets broken and next time when
  // any client attempts making connection
  // "broken server connection" error message is received.
  // This test ensures that client can retry making connection without getting "broken server
  // connection" error message.
  @Test
  public void testNoBrokenConnAfterAuthFailed() throws Exception {
    try {
      getConnectionBuilder().withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
                            .withDatabase("yugabyte")
                            .withUser("yugabyte")
                            .withPassword("wrong password")
                            .connect();
      fail("Did not expected to login with a wrong password");
    } catch (Exception e) {
      LOG.info("Got an expected error message", e);
    }

    checkBrokenControlConnection();
  }

  @Test
  public void testWrongUserErrMsg() throws Exception {
    try (Connection connection =
        getConnectionBuilder().withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
                              .withUser("wrong_user")
                              .withPassword("yugabyte")
                              .connect()) {
      fail("Did not expected to login with a wrong username");
    } catch (Exception e) {
      assertTrue("Got wrong error message", e.getMessage().contains(WRONG_USER_ERR_STRING));
    }

    checkBrokenControlConnection();
  }

  @Test
  public void testWrongDbErrMsg() throws Exception {
    try (Connection connection =
        getConnectionBuilder().withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
                              .withUser("yugabyte")
                              .withDatabase("wrong_db")
                              .connect()) {
      fail("Did not expected to login with a wrong db");
    } catch (PSQLException e) {
      // The whole message, so an internal error that merely mentions the database fails.
      assertEquals("Wrong error message",
                   WRONG_DB_ERR_STRING, e.getServerErrorMessage().getMessage());
      assertEquals("Wrong SQLSTATE", "3D000" /* undefined_database */, e.getSQLState());
    }

    checkBrokenControlConnection();
  }

  // Logs in as a role that does not exist, with %08x and %% in its name.
  // The FATAL message shows the name as it was sent.
  @Test
  public void testFormatCharsInLoginErrMsg() throws Exception {
    final String user = "no_user_%08x.%08x.%08x.%08x_%%";
    try (Connection connection =
        getConnectionBuilder().withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
                              .withUser(user)
                              .withPassword("yugabyte")
                              .connect()) {
      fail("Did not expect to login with a wrong username");
    } catch (Exception e) {
      assertTrue("Got wrong error message: " + e.getMessage(),
                 e.getMessage().contains("role \"" + user + "\" does not exist"));
    }

    checkBrokenControlConnection();
  }

  // In auth backend mode, the error Postgres rejects a login with used to be followed by a generic
  // "failed to connect to remote server". Drivers stop at the first error, so this reads the raw
  // protocol.
  @Test
  public void testSingleErrorInAuthBackendMode() throws Exception {
    restartClusterWithAdditionalFlags(Collections.emptyMap(),
        Collections.singletonMap("ysql_conn_mgr_use_auth_backend", "true"));

    List<ErrorResponse> errors = new ArrayList<>();
    try (WireConn conn = rawConnBuilder().open()) {
      conn.sendRaw(PgWireProtocol.buildStartupMessage("wrong_user", "yugabyte", null));
      for (;;) {
        PgMessage msg = conn.readMessage();
        if (msg.type == PgWireProtocol.BE_ERROR_RESPONSE) {
          errors.add(ErrorResponse.parse(msg.body));
        }
      }
    } catch (EOFException | SocketException expected) {
    }
    assertEquals("Expected exactly one error, got " + errors, 1, errors.size());
    assertTrue("Got wrong error message: " + errors,
               errors.get(0).message().contains(WRONG_USER_ERR_STRING));

    checkBrokenControlConnection();
  }
}
