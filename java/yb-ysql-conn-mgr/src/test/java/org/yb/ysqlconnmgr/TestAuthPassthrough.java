package org.yb.ysqlconnmgr;

import static org.yb.AssertionWrappers.assertNull;
import static org.yb.AssertionWrappers.assertEquals;
import static org.yb.AssertionWrappers.assertNotNull;
import static org.yb.AssertionWrappers.assertTrue;
import static org.yb.AssertionWrappers.fail;
import static org.yb.ysqlconnmgr.PgWireProtocol.*;

import com.google.gson.JsonObject;
import com.yugabyte.util.PSQLException;
import com.yugabyte.util.ServerErrorMessage;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.sql.Connection;
import java.sql.ResultSet;
import java.sql.SQLException;
import java.sql.Statement;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Properties;
import java.util.Set;
import java.util.concurrent.TimeUnit;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import org.junit.After;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;
import org.yb.util.BuildTypeUtil;
import org.yb.util.RequiresLinux;
import org.yb.minicluster.LogErrorListener;
import org.yb.minicluster.MiniYBClusterBuilder;
import org.yb.pgsql.ConnectionBuilder;
import org.yb.pgsql.ConnectionEndpoint;

@RequiresLinux
@RunWith(value = YBTestRunner.class)
public class TestAuthPassthrough extends BaseYsqlConnMgr {
  final String TEST_USERNAME = "user1";
  final String TEST_PASSWORD = "pwd";
  final String ADMIN_USERNAME = "yugabyte";
  final String ADMIN_PASSWORD = "yugabyte";
  final String WRONG_PASSWORD = "abcd"; // Non-empty wrong password
  // Logged by an auth passthrough control backend each time it prefetches, not when it reuses.
  static final String AUTH_PREFETCH_LOG_LINE = "YB auth passthrough: prefetching catalogs";

  @Override
  protected void customizeMiniClusterBuilder(MiniYBClusterBuilder builder) {
    super.customizeMiniClusterBuilder(builder);
    builder.replicationFactor(1);
    Map<String, String> additionalTserverFlags = new HashMap<String, String>() {
      {
        put("enable_ysql_conn_mgr", "true");
        put("ysql_conn_mgr_use_auth_backend", "false");
        put("ysql_conn_mgr_superuser_sticky", "true");
        put("ysql_enable_auth", "true");
        put("ysql_conn_mgr_alter_guc_adoption_strategy", "connection_static");
        put("ysql_conn_mgr_log_settings", "log_debug,log_query");
      }
    };

    builder.addCommonTServerFlags(additionalTserverFlags);
  }

  @Override
  public ConnectionBuilder connectionBuilderForVerification(ConnectionBuilder builder) {
    return builder.withUser("yugabyte").withPassword("yugabyte");
  }

  @Before
  public void SetupTestUser() throws Exception {
    try (Connection connection = getConnectionBuilder()
             .withConnectionEndpoint(ConnectionEndpoint.POSTGRES)
             .withUser(ADMIN_USERNAME)
             .withPassword(ADMIN_PASSWORD)
             .connect();
        Statement statement = connection.createStatement()) {
      statement.execute("CREATE USER " + TEST_USERNAME + " WITH PASSWORD '" + TEST_PASSWORD + "'");
    }
  }

  @After
  public void cleanUpAfter() throws Exception {
    LOG.info("Cleaning up after {}", getCurrentTestMethodName());
    markClusterNeedsRecreation();
  }

  @Test
  public void testConsecutiveConnections() throws Exception {
    // Connect 5 times in a row
    // each auth attempt should reuse the same control backend.

    ConnMgrLogTailer tailer = ConnMgrLogTailer.create(miniCluster, TSERVER_IDX);
    Set<String> serverIds = new HashSet<>();
    Pattern serverIdPattern =
        Pattern.compile("\\[\\S+ (\\S+) \\S+\\] \\(yb auth passthrough\\)");

    for (int iteration = 0; iteration < 5; iteration++) {
      tailer.skipToEnd();
      try (Connection connection = getConnectionBuilder()
               .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
               .withUser(TEST_USERNAME)
               .withPassword(TEST_PASSWORD)
               .connect();
          Statement statement = connection.createStatement()) {
        statement.executeQuery("SELECT 1");
      }
      String logLine = tailer.waitForLogRegex(
          "\\(yb auth passthrough\\) starting Auth Passthrough", 10, TimeUnit.SECONDS);
      assertNotNull("Expected auth passthrough log line for iteration " + iteration, logLine);
      Matcher m = serverIdPattern.matcher(logLine);
      assertTrue("Could not extract server ID from log line: " + logLine, m.find());
      serverIds.add(m.group(1));
    }

    assertEquals("All auth attempts should use the same control backend", 1, serverIds.size());

    Thread.sleep(2 * STATS_UPDATE_INTERVAL * 1000);
    JsonObject pool = getPool("control_connection", "control_connection");
    assertEquals("Number of physical connections should be 1 after authentication is over.", 1,
        pool.get("idle_physical_connections").getAsInt());
  }

  // Try logging in after a failed attempt. The control backend *should* have aborted the failed
  // attempt. Specifically, it should not go on to process the startup packet GUC opts and send bacl
  // 'r' ParameterStatus packets. It should be ready for the next auth request.
  @Test
  public void testConnectionFailure() throws Exception {
    try (Connection connection = getConnectionBuilder()
             .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
             .withUser(TEST_USERNAME)
             .withPassword(WRONG_PASSWORD)
             .connect();
        Statement statement = connection.createStatement()) {
      fail("Wrong password login should have failed");
    } catch (SQLException e) {
      LOG.info("Expected login failure. Got error message: ", e);
    }

    Thread.sleep(2*STATS_UPDATE_INTERVAL * 1_000);

    JsonObject pool = getPool("control_connection", "control_connection");

    int num_physical_conn = pool.get("active_physical_connections").getAsInt()
        + pool.get("idle_physical_connections").getAsInt();
    assertEquals("Control backend should not have closed after failed auth ", num_physical_conn, 1);

    try (Connection connection = getConnectionBuilder()
             .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
             .withUser(TEST_USERNAME)
             .withPassword(TEST_PASSWORD)
             .connect();
        Statement statement = connection.createStatement()) {
      statement.executeQuery("SELECT 1");
    }
  }

  // One control backend parses every login's startup "options" with getopt. A login whose options
  // end in a flag-only switch (-e) must not leave getopt state for the next login to resume from.
  @Test
  public void testStartupOptionsAcrossLogins() throws Exception {
    final String searchPath = "getopt_test";
    for (int i = 0; i < 20; i++) {
      assertEquals("\"$user\", public", showSearchPathWithOptions("-e"));
      assertEquals(searchPath, showSearchPathWithOptions("-c search_path=" + searchPath));
    }
  }

  private String showSearchPathWithOptions(String options) throws Exception {
    try (Connection connection = getConnectionBuilder()
             .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
             .withUser(TEST_USERNAME)
             .withPassword(TEST_PASSWORD)
             .withOptions(options)
             .connect();
         Statement statement = connection.createStatement();
         ResultSet rs = statement.executeQuery("SHOW search_path")) {
      assertTrue(rs.next());
      return rs.getString(1);
    }
  }

  // Reproduce the control-backend buffer leak on a mid-relay client disconnect.
  //
  // On a successful auth the control backend reports its GUC state as a burst of
  // ParameterStatus packets followed by ReadyForQuery. If the external client
  // drops the connection after AuthenticationOk but before that burst has been
  // relayed, the connection manager can no longer forward those packets. Before
  // the fix it aborted the relay and returned the control backend to the pool
  // with the remaining ParameterStatus + ReadyForQuery bytes still unread,
  // desyncing the next auth that reused the backend.
  //
  // Auth is disabled (trust) for this test so a raw wire-level client can reach
  // AuthenticationOk without implementing md5/scram. Passthrough still runs
  // (ysql_conn_mgr_use_auth_backend=false), so the GUC ParameterStatus burst is
  // still emitted -- exactly the packets whose relay we interrupt.
  @Test
  public void testClientDisconnectDuringGucRelay() throws Exception {
    Map<String, String> flags = new HashMap<>();
    flags.put("ysql_enable_auth", "false");
    flags.put("ysql_conn_mgr_use_auth_backend", "false");
    restartClusterWithAdditionalFlags(Collections.emptyMap(), flags);

    final String user = "yugabyte";

    // Wire-level client: run the startup handshake only as far as
    // AuthenticationOk, then abruptly reset the connection.
    InetSocketAddress addr = miniCluster.getYsqlConnMgrContactPoints().get(0);
    LOG.info("Connecting raw socket to Odyssey at " + addr);
    try (Socket socket = new Socket()) {
      socket.setTcpNoDelay(true);
      socket.setSoTimeout(30_000);
      // SO_LINGER 0 => close() sends a TCP RST, so the connection manager's next
      // write to this client fails deterministically instead of buffering.
      socket.setSoLinger(true, 0);
      socket.connect(addr);

      DataOutputStream out = new DataOutputStream(socket.getOutputStream());
      DataInputStream in = new DataInputStream(socket.getInputStream());

      out.write(buildStartupMessage(user, "yugabyte", new HashMap<>()));
      out.flush();

      // Read until AuthenticationOk (authType 0). Deliberately do NOT drain to
      // ReadyForQuery: closing here is what strands the GUC ParameterStatus +
      // ReadyForQuery packets on the control backend.
      boolean gotAuthOk = false;
      for (int i = 0; i < 20 && !gotAuthOk; i++) {
        PgMessage msg = readMessage(in);
        LOG.info("Wire client received: " + msg);
        if (msg.type == BE_AUTHENTICATION) {
          int authType = ByteBuffer.wrap(msg.body).getInt(0);
          assertEquals("Expected AuthenticationOk under trust auth", 0, authType);
          gotAuthOk = true;
        } else if (msg.type == BE_ERROR_RESPONSE) {
          fail("Unexpected ErrorResponse during startup: "
              + new String(msg.body, StandardCharsets.UTF_8));
        }
      }
      assertTrue("Did not receive AuthenticationOk from server", gotAuthOk);
    }
    // Socket closed (RST) right after AuthenticationOk, mid GUC relay. Wait for the
    // backend to be reset.
    Thread.sleep(1000);

    // The control backend must have been drained and returned to the pool clean:
    // a fresh connection reusing it should authenticate and run a query. Use a
    // single connection attempt so a desynced backend fails the test instead of
    // being masked by a driver retry.
    ConnectionBuilder builder = getConnectionBuilder();
    int maxAttempts = builder.getMaxConnectionAttempts();
    builder.setMaxConnectionAttempts(1);
    try (Connection connection = builder
             .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
             .withUser(user)
             .connect();
        Statement statement = connection.createStatement()) {
      ResultSet rs = statement.executeQuery("SELECT 1");
      assertTrue("Expected a row from SELECT 1", rs.next());
      assertEquals("Expected SELECT 1 to return 1", 1, rs.getInt(1));
    } finally {
      builder.setMaxConnectionAttempts(maxAttempts);
    }

    // The control backend should have been retained (drained, not closed).
    Thread.sleep(2 * STATS_UPDATE_INTERVAL * 1000);
    JsonObject pool = getPool("control_connection", "control_connection");
    assertNotNull("Expected a control_connection pool", pool);
    int numPhysicalConn = pool.get("active_physical_connections").getAsInt()
        + pool.get("idle_physical_connections").getAsInt();
    assertEquals("Control backend should be retained after client disconnect", 1,
        numPhysicalConn);
  }

  // Verify that a password change in pg_authid is picked up by auth passthrough
  // and the old password is rejected despite tserver response cache prefetching.
  @Test
  public void testPasswordChangeWithCache() throws Exception {
    final String user = TEST_USERNAME;
    final String oldPassword = TEST_PASSWORD;
    final String newPassword = "new_pwd";

    withAuthCacheCluster(adminStmt -> {
      try {
        recreateLoginRole(adminStmt, user, oldPassword);

        assertLoginWithPasswordResult(user, oldPassword, true);

        adminStmt.execute("ALTER ROLE " + user + " PASSWORD '" + newPassword + "'");

        assertLoginWithPasswordResult(user, newPassword, true);
        assertLoginWithPasswordResult(user, oldPassword, false);
      } finally {
        adminStmt.execute("DROP ROLE IF EXISTS " + user);
      }
    });
  }

  // Verify that revoking login privilege (ALTER ROLE ... NOLOGIN) is enforced
  // through prefetched pg_authid and not masked by stale cache entries.
  @Test
  public void testNoLoginRevokeWithCache() throws Exception {
    final String user = TEST_USERNAME;
    withAuthCacheCluster(adminStmt -> {
      try {
        recreateLoginRole(adminStmt, user, TEST_PASSWORD);
        assertLoginResult(user, TEST_PASSWORD, true);

        adminStmt.execute("ALTER ROLE " + user + " NOLOGIN");
        assertLoginResult(user, TEST_PASSWORD, false);
      } finally {
        adminStmt.execute("DROP ROLE IF EXISTS " + user);
      }
    });
  }

  // Verify that restoring login privilege (ALTER ROLE ... LOGIN) after NOLOGIN
  // is correctly reflected through the prefetched auth cache.
  @Test
  public void testLoginRestoreWithCache() throws Exception {
    final String user = TEST_USERNAME;
    withAuthCacheCluster(adminStmt -> {
      try {
        recreateLoginRole(adminStmt, user, TEST_PASSWORD);
        assertLoginResult(user, TEST_PASSWORD, true);

        adminStmt.execute("ALTER ROLE " + user + " NOLOGIN");
        assertLoginResult(user, TEST_PASSWORD, false);

        adminStmt.execute("ALTER ROLE " + user + " LOGIN");
        assertLoginResult(user, TEST_PASSWORD, true);
      } finally {
        adminStmt.execute("DROP ROLE IF EXISTS " + user);
      }
    });
  }

  // Verify that dropping a role prevents login even when the role was recently
  // cached in the tserver response cache during a prior successful auth.
  @Test
  public void testDroppedRoleWithCache() throws Exception {
    final String user = TEST_USERNAME;
    withAuthCacheCluster(adminStmt -> {
      recreateLoginRole(adminStmt, user, TEST_PASSWORD);
      assertLoginResult(user, TEST_PASSWORD, true);

      adminStmt.execute("DROP ROLE " + user);
      assertLoginWithPasswordResult(user, TEST_PASSWORD, false);
    });
  }

  // Verify that revoking CONNECT privilege on the database is enforced through
  // prefetched pg_database ACLs and not bypassed by stale cache.
  @Test
  public void testConnectPrivRevokeWithCache() throws Exception {
    final String user = TEST_USERNAME;
    withAuthCacheCluster(adminStmt -> {
      try {
        recreateLoginRole(adminStmt, user, TEST_PASSWORD);
        assertLoginResult(user, TEST_PASSWORD, true);

        adminStmt.execute("REVOKE CONNECT ON DATABASE yugabyte FROM PUBLIC");
        adminStmt.execute("REVOKE CONNECT ON DATABASE yugabyte FROM " + user);
        assertLoginResult(user, TEST_PASSWORD, false);
      } finally {
        adminStmt.execute("GRANT CONNECT ON DATABASE yugabyte TO PUBLIC");
        adminStmt.execute("REVOKE ALL ON DATABASE yugabyte FROM " + user);
        adminStmt.execute("DROP ROLE IF EXISTS " + user);
      }
    });
  }

  // Verify that setting rolvaliduntil to a past timestamp causes auth to reject
  // the role, even when the password itself is correct and was previously cached.
  @Test
  public void testValidUntilExpiryWithCache() throws Exception {
    final String user = TEST_USERNAME;
    withAuthCacheCluster(adminStmt -> {
      try {
        recreateLoginRole(adminStmt, user, TEST_PASSWORD);
        assertLoginResult(user, TEST_PASSWORD, true);

        adminStmt.execute("ALTER ROLE " + user + " VALID UNTIL '2000-01-01'");
        assertLoginResult(user, TEST_PASSWORD, false);
      } finally {
        adminStmt.execute("DROP ROLE IF EXISTS " + user);
      }
    });
  }

  // ---------------------------------------------------------------------------
  // Warm auth prefetcher tests.
  //
  // In auth passthrough mode the auth catalog table prefetcher (pg_authid, pg_auth_members,
  // pg_database, pg_db_role_setting, ...) is kept started on the control backend across auths. Its
  // entries are prefetched again when a DDL bumps the shared catalog version or once
  // pg_cache_response_trust_auth_lifetime_limit_ms has passed since they were prefetched.
  //
  // Dropped roles, password changes, NOLOGIN and CONNECT revocation are covered by the *WithCache
  // tests above, whose auth passthrough pass runs this same configuration.
  // ---------------------------------------------------------------------------

  // A newly created role must be able to log in even though the control backend
  // has prefetched entries from before the CREATE ROLE.
  @Test
  public void testWarmPrefetcherCreateRoleVisible() throws Exception {
    final String newUser = "warm_new_user";
    withAuthPassthroughCacheCluster(adminStmt -> {
      try {
        // Recreate the warm-up role on the freshly restarted cluster, then log
        // in to warm the control backend's prefetcher.
        recreateLoginRole(adminStmt, TEST_USERNAME, TEST_PASSWORD);
        assertLoginResult(TEST_USERNAME, TEST_PASSWORD, true);
        recreateLoginRole(adminStmt, newUser, TEST_PASSWORD);
        assertLoginResult(newUser, TEST_PASSWORD, true);
      } finally {
        adminStmt.execute("DROP ROLE IF EXISTS " + newUser);
        adminStmt.execute("DROP ROLE IF EXISTS " + TEST_USERNAME);
      }
    });
  }

  // A global-impact DDL run from a connection to another database must reach the control backend,
  // which runs on the internal connection database (ysql_conn_mgr_internal_conn_db).
  @Test
  public void testWarmPrefetcherCrossDatabaseRoleVisible() throws Exception {
    final String db = "warm_db_b";
    final String newUser = "warm_xdb_user";
    withAuthPassthroughCacheCluster(adminStmt -> {
      try {
        adminStmt.execute("CREATE DATABASE " + db);
        // Warm the control backend's prefetcher.
        assertLoginResult(ADMIN_USERNAME, ADMIN_PASSWORD, true);

        try (Connection dbConn = getConnectionBuilder()
                 .withConnectionEndpoint(ConnectionEndpoint.POSTGRES)
                 .withUser(ADMIN_USERNAME)
                 .withPassword(ADMIN_PASSWORD)
                 .withDatabase(db)
                 .connect();
             Statement dbStmt = dbConn.createStatement()) {
          dbStmt.execute("CREATE ROLE " + newUser + " LOGIN PASSWORD '" + TEST_PASSWORD + "'");
        }
        assertLoginResult(newUser, TEST_PASSWORD, true);
      } finally {
        adminStmt.execute("DROP ROLE IF EXISTS " + newUser);
      }
    });
  }

  // Logins with no catalog version bump between them must share one prefetch, and a DDL must make
  // the next login prefetch again. The other tests here pass even if every auth prefetches anew.
  @Test
  public void testWarmPrefetcherReusedUntilDdl() throws Exception {
    final String user = TEST_USERNAME;
    withAuthPassthroughCacheCluster(adminStmt -> {
      PgLogListener listener = new PgLogListener(AUTH_PREFETCH_LOG_LINE);
      miniCluster.getTabletServers().values()
          .forEach(ts -> ts.getLogPrinter().addErrorListener(listener));
      try {
        recreateLoginRole(adminStmt, user, TEST_PASSWORD);
        long versionBeforeDdl = getTemplate1CatalogVersion(adminStmt);
        loginUntilAuthPrefetchAt(listener, user, versionBeforeDdl);
        assertLoginResult(user, TEST_PASSWORD, true);
        assertLoginResult(user, TEST_PASSWORD, true);

        adminStmt.execute("ALTER ROLE " + user + " CONNECTION LIMIT 10");
        long versionAfterDdl = getTemplate1CatalogVersion(adminStmt);
        List<Long> versions = loginUntilAuthPrefetchAt(listener, user, versionAfterDdl);

        assertEquals("Expected the logins before the DDL to share one prefetch, got versions "
            + versions, 1, Collections.frequency(versions, versionBeforeDdl));
        assertEquals("Expected one prefetch after the DDL, got versions " + versions,
            1, Collections.frequency(versions, versionAfterDdl));
      } finally {
        adminStmt.execute("DROP ROLE IF EXISTS " + user);
      }
    });
  }

  // Reuse must also stop once pg_cache_response_trust_auth_lifetime_limit_ms has passed, so that
  // with no DDL the next login prefetches again at the same version.
  @Test
  public void testWarmPrefetcherReuseExpires() throws Exception {
    final String user = TEST_USERNAME;
    final int lifetimeMs = 10_000;
    Map<String, String> flags = new HashMap<>();
    flags.put("pg_cache_response_trust_auth_lifetime_limit_ms", Integer.toString(lifetimeMs));
    withAuthPassthroughCacheCluster(flags, adminStmt -> {
      PgLogListener listener = new PgLogListener(AUTH_PREFETCH_LOG_LINE);
      miniCluster.getTabletServers().values()
          .forEach(ts -> ts.getLogPrinter().addErrorListener(listener));
      try {
        recreateLoginRole(adminStmt, user, TEST_PASSWORD);
        long version = getTemplate1CatalogVersion(adminStmt);
        loginUntilAuthPrefetchAt(listener, user, version);
        assertLoginResult(user, TEST_PASSWORD, true);

        Thread.sleep(lifetimeMs + 1_000);
        List<Long> versions = getAuthPrefetchVersions(listener);
        assertEquals("Expected the login within the lifetime to reuse, got versions " + versions,
            1, Collections.frequency(versions, version));

        assertLoginResult(user, TEST_PASSWORD, true);
        versions = findAuthPrefetchAt(listener, version, 2, 10_000);
        assertNotNull("Expected a new prefetch at version " + version + " after the lifetime",
            versions);
      } finally {
        adminStmt.execute("DROP ROLE IF EXISTS " + user);
      }
    });
  }

  // DDL churn: interleave password changes with logins so the control backend goes through repeated
  // stop -> refresh -> re-prefetch cycles, then check that the final auth state (final password,
  // then a DROP) is observed rather than a stale warm cache.
  @Test
  public void testWarmPrefetcherDdlChurn() throws Exception {
    final String user = TEST_USERNAME;
    final int churnCount = 50;
    final int loginEvery = 10;
    withAuthPassthroughCacheCluster(adminStmt -> {
      try {
        recreateLoginRole(adminStmt, user, TEST_PASSWORD);
        assertLoginResult(user, TEST_PASSWORD, true);

        String finalPassword = TEST_PASSWORD;
        for (int i = 0; i < churnCount; i++) {
          finalPassword = "churn_pwd_" + i;
          adminStmt.execute(
              "ALTER ROLE " + user + " PASSWORD '" + finalPassword + "'");
          if ((i + 1) % loginEvery == 0 && i + 1 < churnCount) {
            assertLoginWithPasswordResult(user, finalPassword, true);
          }
        }

        // Only the final password (pg_authid.rolpassword) must authenticate;
        // the original warm-cached password must be rejected.
        assertLoginWithPasswordResult(user, finalPassword, true);
        assertLoginWithPasswordResult(user, TEST_PASSWORD, false);

        adminStmt.execute("DROP ROLE " + user);
        assertLoginWithPasswordResult(user, finalPassword, false);
      } finally {
        adminStmt.execute("DROP ROLE IF EXISTS " + user);
      }
    });
  }

  @FunctionalInterface
  private interface AdminAction {
    void run(Statement adminStatement) throws Exception;
  }

  // Runs the supplied action with a direct-to-PG admin connection against a cluster that has the
  // tserver response cache enabled for auth, once per authentication mode.
  //
  // The response cache for auth was introduced for auth backend mode, where a fresh backend
  // authenticates every logical connection, and was later extended to auth passthrough, where a
  // pooled control backend does it. Both can answer from state that is only refreshed when the
  // node's shared memory catalog version advances -- the cached prefetch is keyed on that version,
  // and a pooled backend's catalog caches are invalidated by it -- so a privilege DDL has to reach
  // it before returning. The modes are covered here rather than in the class flags because
  // ysql_conn_mgr_use_auth_backend is not runtime settable.
  private void withAuthCacheCluster(AdminAction action) throws Exception {
    for (boolean useAuthBackend : new boolean[] {false, true}) {
      LOG.info("Running with ysql_conn_mgr_use_auth_backend={}", useAuthBackend);
      Map<String, String> flags = new HashMap<>();
      flags.put("ysql_enable_read_request_cache_for_connection_auth", "true");
      flags.put("ysql_conn_mgr_use_auth_backend", Boolean.toString(useAuthBackend));
      restartClusterWithAdditionalFlags(Collections.EMPTY_MAP, flags);

      runWithAdminConnection(action);
    }
  }

  // As withAuthCacheCluster, but auth passthrough only: the auth catalog table prefetcher is only
  // kept started across authentications on an auth passthrough control backend, so auth backend
  // mode is not covered here.
  private void withAuthPassthroughCacheCluster(AdminAction action) throws Exception {
    withAuthPassthroughCacheCluster(Collections.emptyMap(), action);
  }

  private void withAuthPassthroughCacheCluster(Map<String, String> extraFlags,
      AdminAction action) throws Exception {
    Map<String, String> flags = new HashMap<>(extraFlags);
    flags.put("ysql_enable_read_request_cache_for_connection_auth", "true");
    flags.put("ysql_conn_mgr_use_auth_backend", "false");
    restartClusterWithAdditionalFlags(Collections.emptyMap(), flags);

    runWithAdminConnection(action);
  }

  private void runWithAdminConnection(AdminAction action) throws Exception {
    try (Connection adminConn = getConnectionBuilder()
             .withConnectionEndpoint(ConnectionEndpoint.POSTGRES)
             .withUser(ADMIN_USERNAME)
             .withPassword(ADMIN_PASSWORD)
             .connect();
         Statement adminStmt = adminConn.createStatement()) {
      action.run(adminStmt);
    }
  }

  private void recreateLoginRole(Statement adminStatement, String user, String password)
      throws SQLException {
    try {
      adminStatement.execute("DROP ROLE IF EXISTS " + user);
      adminStatement.execute("CREATE ROLE " + user + " LOGIN PASSWORD '" + password + "'");
    } catch (SQLException e) {
      LOG.error("Got exception while recreating login role", e);
      fail();
    }
  }

  private void assertLoginResult(String user, String password, boolean shouldSucceed)
      throws Exception {
    try (Connection connection = getConnectionBuilder()
             .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
             .withUser(user)
             .withPassword(password)
             .connect();
         Statement statement = connection.createStatement()) {
      if (!shouldSucceed) {
        fail("Expected login to fail for user \"" + user + "\"");
      }
      statement.executeQuery("SELECT 1");
    } catch (SQLException e) {
      if (shouldSucceed) {
        fail("Expected login to succeed for user \"" + user + "\", got: " + e.getMessage());
      }
    }
  }

  // The auth prefetch is keyed on template1's catalog version (see the 'A' handler in postgres.c).
  private long getTemplate1CatalogVersion(Statement stmt) throws SQLException {
    try (ResultSet rs = stmt.executeQuery(
             "SELECT current_version FROM pg_yb_catalog_version WHERE db_oid = 1")) {
      assertTrue("Expected a catalog version row for template1", rs.next());
      return rs.getLong(1);
    }
  }

  // Logs in as `user` until an auth prefetch at catalog `version` is logged, and returns the
  // versions of all auth prefetches logged so far. Until `version` reaches this tserver a login
  // reuses the previous prefetch, which logs nothing, so extra logins add no prefetch at `version`.
  private List<Long> loginUntilAuthPrefetchAt(PgLogListener listener, String user, long version)
      throws Exception {
    for (int attempt = 0; attempt < 10; attempt++) {
      assertLoginResult(user, TEST_PASSWORD, true);
      List<Long> versions = findAuthPrefetchAt(listener, version, 1, 1_000);
      if (versions != null) {
        return versions;
      }
    }
    fail("No auth prefetch at catalog version " + version + " was logged");
    return null;
  }

  // Waits up to `timeoutMs` for `count` auth prefetches at `version` to be logged, then returns the
  // versions of all auth prefetches logged so far, or null on timeout. Lines from one control
  // backend arrive in order, so every prefetch before the last one counted is included.
  private List<Long> findAuthPrefetchAt(PgLogListener listener, long version, int count,
      long timeoutMs) throws InterruptedException {
    long deadline = System.currentTimeMillis() + timeoutMs;
    while (true) {
      List<Long> versions = getAuthPrefetchVersions(listener);
      if (Collections.frequency(versions, version) >= count) {
        return versions;
      }
      if (System.currentTimeMillis() > deadline) {
        return null;
      }
      Thread.sleep(100);
    }
  }

  // Returns the versions of the auth prefetches logged so far, in order.
  private List<Long> getAuthPrefetchVersions(PgLogListener listener) {
    Pattern versionPattern = Pattern.compile(
        Pattern.quote(AUTH_PREFETCH_LOG_LINE) + " at shared catalog version (\\d+)");
    List<Long> versions = new ArrayList<>();
    for (String line : listener.getLines()) {
      Matcher m = versionPattern.matcher(line);
      if (m.find()) {
        versions.add(Long.parseLong(m.group(1)));
      }
    }
    return versions;
  }

  private void assertLoginWithPasswordResult(String user, String password, boolean shouldSucceed)
      throws Exception {
    try (Connection connection = getConnectionBuilder()
             .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
             .withUser(user)
             .withPassword(password)
             .connect();
         Statement statement = connection.createStatement()) {
      if (!shouldSucceed) {
        fail("Expected login attempt to fail for user \"" + user + "\"");
      }
      ResultSet resultSet = statement.executeQuery("SELECT 1");
      assertEquals("Expected one row from SELECT 1", true, resultSet.next());
      assertEquals("Expected SELECT 1 result value", 1, resultSet.getInt(1));
    } catch (SQLException e) {
      if (shouldSucceed) {
        fail("Expected login attempt to succeed for user \"" + user + "\", got: "
            + e.getMessage());
      }
      String message = e.getMessage();
      if (message == null ||
          !message.contains("password authentication failed for user \"" + user + "\"")) {
        fail("Expected password-authentication failure for user \"" + user
            + "\", got: " + message);
      }
    }
  }

  // Helper functions to get & set GUC values or defaults. Exceptions are propagated to the caller.
  private void SetGUC(String user, String password, String gucName, String gucValue,
      Boolean setDefault) throws Exception {
    try (Connection connection = getConnectionBuilder()
             .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
             .withUser(user)
             .withPassword(password)
             .connect();
        Statement statement = connection.createStatement()) {
      String alter = "";
      if (setDefault) {
        alter = "ALTER ROLE " + user + " ";
      }
      statement.execute(alter + "SET " + gucName + " = '" + gucValue + "'");
    }
  }

  private String GetGUC(String user, String password, String gucName) throws Exception {
    try (Connection connection = getConnectionBuilder()
             .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
             .withUser(user)
             .withPassword(password)
             .connect();
        Statement statement = connection.createStatement()) {
      ResultSet res = statement.executeQuery("SHOW " + gucName);
      if (res.next()) {
        return res.getString(1);
      }
    }

    return "";
  }

  private String GetGUCFromConnection(Connection conn, String gucName) throws Exception {
    try (Statement statement = conn.createStatement()) {
      ResultSet res = statement.executeQuery("SHOW " + gucName);
      if (res.next()) {
        return res.getString(1);
      }
    }

    return "";
  }

  // Test that GUC state does not bleed between txn and control backends and that defaults get
  // applied correctly.
  // This test deals with the GUC sources PGS_S_SESSION and PGC_S_[GLOBAL/DATABASE/USER] only and
  // explicitly does not make use of the startup packet (which would be PGC_S_CLIENT) for setting
  // GUCs.
  @Test
  public void testGUCResetAndDefaults() throws Exception {
    {
      // Assert that new connections are not polluted with GUC assigments from existing connections.
      SetGUC(TEST_USERNAME, TEST_PASSWORD, "debug_pretty_print", "off", false);
      String gucValue = GetGUC(TEST_USERNAME, TEST_PASSWORD, "debug_pretty_print");
      assertEquals("GUC value should not be overridden for a new connection", "on", gucValue);
    }
    {
      // Assert that new connections get the correct defaults
      SetGUC(TEST_USERNAME, TEST_PASSWORD, "debug_pretty_print", "off", true);
      String gucValue = GetGUC(TEST_USERNAME, TEST_PASSWORD, "debug_pretty_print");
      assertEquals("New connection should get updated GUC defaults", "off", gucValue);
    }
    {
      // Assert that other users aren't affected by an ALTER ROLE command for a given user.
      String gucValue = GetGUC(ADMIN_USERNAME, ADMIN_PASSWORD, "debug_pretty_print");
      assertEquals(
          "GUC defaults should not bleed across users for user-specific defaults", "on", gucValue);
    }
    {
      // Assert that a logged in non-superuser cannot set superuser-only GUCs.
      try {
        SetGUC(TEST_USERNAME, TEST_PASSWORD, "track_counts", "off", false);
        fail("Non-superuser should not be able to set PGC_SUSET context GUCs");
      } catch (SQLException e) {
        LOG.info("Expected failure to set GUC. Got exception: ", e);
      }
    }
  }

  // Test that GUC vars specified in the startup packet are applied correctly (with appropriate
  // privilege checks) and that they do not bleed across authentication attempts.
  @Test
  public void testGUCOptsInStartupPacket() throws Exception {
    Properties props = new Properties();
    props.put("options", "-c debug_pretty_print=off");
    try (Connection connection = getConnectionBuilder()
             .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
             .withUser(TEST_USERNAME)
             .withPassword(TEST_PASSWORD)
             .connect(props)) {
      String gucValue = GetGUCFromConnection(connection, "debug_pretty_print");
      assertEquals("GUC values should be applied from startup packet", "off", gucValue);
    }

    try (Connection connection = getConnectionBuilder()
             .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
             .withUser(TEST_USERNAME)
             .withPassword(TEST_PASSWORD)
             .connect()) {
      String gucValue = GetGUCFromConnection(connection, "debug_pretty_print");
      assertEquals(
          "GUC values applied from startup packet should not bleed across clients", "on", gucValue);
    }

    Properties props_su = new Properties();
    props_su.put("options", "-c track_counts=off");
    try (Connection connection = getConnectionBuilder()
             .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
             .withUser(TEST_USERNAME)
             .withPassword(TEST_PASSWORD)
             .connect(props_su)) {
      fail("Should not be able to log in while setting PGC_SUSET GUC var from non superuser.");
    } catch (SQLException e) {
      LOG.info(
          "Expected failure when setting PGC_SUSET GUC var in startup packet. Got exception: ", e);
    }
  }

  // An invalid startup option fails only that logical connection: the client gets a FATAL with the
  // same SQLSTATE and message as on a direct connection (conn mgr does not forward the DETAIL or
  // HINT), and the same control backend serves the next login and applies its options.
  @Test
  public void testInvalidStartupOptionKeepsControlBackend() throws Exception {
    // {options, expected message}
    String[][] cases = {
        {"-c work_mem=invalid", "invalid value for parameter \"work_mem\""},
        {"-c no_such_guc=1", "unrecognized configuration parameter \"no_such_guc\""},
        {"-c work_mem", "-c work_mem requires a value"},
        {"-e extra", "invalid command-line argument for server process: extra"},
        // The WARNING that carries the error must still reach conn mgr.
        {"-c client_min_messages=error -c work_mem=invalid",
         "invalid value for parameter \"work_mem\""},
    };

    ConnMgrLogTailer tailer = ConnMgrLogTailer.create(miniCluster, TSERVER_IDX);
    Set<String> serverIds = new HashSet<>();

    for (String[] testCase : cases) {
      tailer.skipToEnd();
      Properties props = new Properties();
      props.put("options", testCase[0]);
      try (Connection connection = getConnectionBuilder()
               .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
               .withUser(TEST_USERNAME)
               .withPassword(TEST_PASSWORD)
               .connect(props)) {
        fail("Connection with options '" + testCase[0] + "' should fail");
      } catch (PSQLException e) {
        ServerErrorMessage error = e.getServerErrorMessage();
        assertNotNull("No server error for '" + testCase[0] + "': " + e, error);
        assertEquals("FATAL", error.getSeverity());
        assertTrue("Unexpected error for '" + testCase[0] + "': " + e,
            error.getMessage().contains(testCase[1]));
      }
      serverIds.add(waitForAuthPassthroughServerId(tailer));
      // The client gets the FATAL while conn mgr still drains the control backend; wait for the
      // rejection, logged after the backend is back in the pool, so the next login can reuse it.
      assertNotNull("Expected auth rejection log line for '" + testCase[0] + "'",
          tailer.waitForLogRegex("host based authentication rejected",
              BuildTypeUtil.adjustTimeout(10), TimeUnit.SECONDS));
    }

    tailer.skipToEnd();
    Properties props = new Properties();
    props.put("options", "-c work_mem=8MB");
    try (Connection connection = getConnectionBuilder()
             .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
             .withUser(TEST_USERNAME)
             .withPassword(TEST_PASSWORD)
             .connect(props);
        Statement statement = connection.createStatement();
        ResultSet rs = statement.executeQuery("SHOW work_mem")) {
      assertTrue(rs.next());
      assertEquals("8MB", rs.getString(1));
    }
    serverIds.add(waitForAuthPassthroughServerId(tailer));

    assertEquals("All auth attempts should use the same control backend", 1, serverIds.size());
  }

  private static String waitForAuthPassthroughServerId(ConnMgrLogTailer tailer) throws Exception {
    String logLine = tailer.waitForLogRegex(
        "\\(yb auth passthrough\\) starting Auth Passthrough", 10, TimeUnit.SECONDS);
    assertNotNull("Expected auth passthrough log line", logLine);
    Matcher m =
        Pattern.compile("\\[\\S+ (\\S+) \\S+\\] \\(yb auth passthrough\\)").matcher(logLine);
    assertTrue("Could not extract server ID from log line: " + logLine, m.find());
    return m.group(1);
  }

  // Verify that the auth passthrough path emits the expected "connection received"
  // and "connection authorized" log lines when log_connections is enabled.
  // Restarts the cluster with log_connections=on as connection logging happens
  // before GUCs are parsed.
  @Test
  public void testAuthPassthroughConnectionLogging() throws Exception {

    // Attach a listener to capture PG log lines from each tserver.
    PgLogListener listener = new PgLogListener();
    miniCluster.getTabletServers().entrySet()
        .forEach(entry -> entry.getValue().getLogPrinter().addErrorListener(listener));

    checkIfAuthLogLineEmitted(listener, 10_000, false);

    // Restart with log_connections enabled (PGC_SU_BACKEND).
    Map<String, String> flags = new HashMap<>();
    flags.put("ysql_pg_conf_csv", "log_connections=on");
    restartClusterWithAdditionalFlags(Collections.emptyMap(), flags);

    listener.clear();
    miniCluster.getTabletServers().entrySet()
        .forEach(entry -> entry.getValue().getLogPrinter().addErrorListener(listener));

    // Recreate the test role on the fresh cluster.
    SetupTestUser();

    checkIfAuthLogLineEmitted(listener, 10_000, true);


  }

  private void checkIfAuthLogLineEmitted(PgLogListener listener, long timeout_ms,
    boolean expect_success) throws Exception {
    // Connect via the connection manager to trigger the auth passthrough path.
    try (Connection connection = getConnectionBuilder()
             .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
             .withUser(TEST_USERNAME)
             .withPassword(TEST_PASSWORD)
             .connect();
         Statement statement = connection.createStatement()) {
      statement.executeQuery("SELECT 1");
    }

    // Check if the "connection received" log line was emitted.
    String received = listener.waitForSubstring(
        "connection received (Auth Passthrough): host=", timeout_ms);
    if (expect_success) {
      assertNotNull("Expected 'connection received (Auth Passthrough)' log line", received);
    } else {
      assertNull("Expected no 'connection received (Auth Passthrough)' log line", received);
    }

    // Assert that the "connection authorized" log line was emitted with the
    // correct user and the "(via Auth Passthrough)" suffix.
    String authorized = listener.waitForSubstring(
        "connection authorized: user=" + TEST_USERNAME, timeout_ms);
    if (expect_success) {
      assertTrue("Expected '(via Auth Passthrough)' in authorized log line",
        authorized != null && authorized.contains("(via Auth Passthrough)"));
    } else {
      // Ideally, we shouldn't see *any* log line for newly authorized conns
      assertNull("Expected no 'connection authorized' log line", authorized);
    }
  }

  /**
   * LogErrorListener that captures PostgreSQL log lines containing a marker
   * (by default "Auth Passthrough") from the tserver's LogPrinter stream.
   *
   * Only lines matching the marker are buffered to avoid unbounded memory
   * growth from the full tserver log output. Callers use
   * {@link #waitForSubstring} to block until a line containing a given
   * substring appears or a timeout expires.
   */
  private static class PgLogListener implements LogErrorListener {
    private static final String AUTH_PASSTHROUGH_MARKER = "Auth Passthrough";

    private final String marker;
    private final List<String> lines = new ArrayList<>();
    private final Object lock = new Object();

    PgLogListener() {
      this(AUTH_PASSTHROUGH_MARKER);
    }

    PgLogListener(String marker) {
      this.marker = marker;
    }

    @Override
    public void handleLine(String line) {
      if (!line.contains(marker)) {
        return;
      }
      synchronized (lock) {
        lines.add(line);
        lock.notifyAll();
      }
    }

    @Override
    public void reportErrorsAtEnd() {}

    /**
     * Blocks until a buffered line containing {@code substring} is found,
     * or {@code timeoutMs} elapses. Returns the matching line, or
     * {@code null} on timeout.
     */
    public String waitForSubstring(String substring, long timeoutMs)
        throws InterruptedException {
      long deadline = System.nanoTime() + timeoutMs * 1_000_000L;
      int scanFrom = 0;

      while (true) {
        synchronized (lock) {
          for (int i = scanFrom; i < lines.size(); i++) {
            if (lines.get(i).contains(substring)) {
              return lines.get(i);
            }
          }
          scanFrom = lines.size();

          long waitMs = (deadline - System.nanoTime()) / 1_000_000L;
          if (waitMs <= 0) {
            return null;
          }
          lock.wait(waitMs);
        }
      }
    }

    public List<String> getLines() {
      synchronized (lock) {
        return new ArrayList<>(lines);
      }
    }

    public void clear() {
      synchronized (lock) {
        lines.clear();
      }
    }
  }

}
