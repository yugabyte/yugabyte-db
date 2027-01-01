package org.yb.ysqlconnmgr;

import static org.yb.AssertionWrappers.assertEquals;
import static org.yb.AssertionWrappers.assertNotNull;
import static org.yb.AssertionWrappers.assertTrue;
import static org.yb.AssertionWrappers.fail;

import java.io.IOException;
import java.sql.Connection;
import java.sql.SQLException;
import java.util.Collections;
import java.util.HashMap;
import java.util.Map;
import java.util.Properties;
import java.util.concurrent.TimeUnit;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;
import org.yb.minicluster.MiniYBClusterBuilder;
import org.yb.util.RequiresLinux;
import org.yb.pgsql.ConnectionBuilder;
import org.yb.pgsql.ConnectionEndpoint;
import org.yb.ysqlconnmgr.PgWireProtocol.PgMessage;

@RequiresLinux
@RunWith(value = YBTestRunner.class)
public class TestClientAuthTimeout extends BaseYsqlConnMgr {
  private final int AUTH_MSG_TIMEOUT = 2000; // Shortened to make test faster
  private final int socketTimeout = 20;
  private final int driverSleepTime_ms = AUTH_MSG_TIMEOUT + 500;
  private final String USER = "yugabyte";
  private final String PASS = "yugabyte";
  // A read that restarted the login timeout instead of using what is left of it would keep the
  // connection open past CLOSE_BY_MS after IDLE_BEFORE_MS of idling, or forever when trickled.
  private final int IDLE_BEFORE_MS = AUTH_MSG_TIMEOUT * 3 / 4;
  private final int TRICKLE_INTERVAL_MS = AUTH_MSG_TIMEOUT / 4;
  private final long CLOSE_BY_MS = AUTH_MSG_TIMEOUT * 3L / 2;
  // Server-side work that the login timeout doesn't bound, such as spawning an auth backend on a
  // slow build, can push the close past CLOSE_BY_MS. The deadline is then this long after that
  // step instead: still short of a full timeout restarted at that step.
  private final long STEP_SLACK_MS = AUTH_MSG_TIMEOUT / 2;
  // Shorter idle before the TLS handshake, so a slow handshake still fits in the time left.
  private final int TLS_IDLE_BEFORE_MS = AUTH_MSG_TIMEOUT * 5 / 8;

  @Override
  protected void customizeMiniClusterBuilder(MiniYBClusterBuilder builder) {
    super.customizeMiniClusterBuilder(builder);
    builder.replicationFactor(1);
    Map<String, String> additionalTserverFlags = new HashMap<String, String>() {
      {
        put("ysql_enable_auth", "true");
        put("enable_ysql_conn_mgr", "true");
        put("ysql_conn_mgr_auth_msg_timeout", String.valueOf(AUTH_MSG_TIMEOUT));
      }
    };

    builder.addCommonTServerFlags(additionalTserverFlags);
  }

  @Override
  public ConnectionBuilder connectionBuilderForVerification(ConnectionBuilder builder) {
    return builder.withUser(USER).withPassword(PASS);
  }

  @Test
  public void testClientAuthTimeoutAB() throws Exception {
    restartClusterWithAdditionalFlags(java.util.Collections.emptyMap(),
        java.util.Collections.singletonMap("ysql_conn_mgr_use_auth_backend", "true"));

    Properties props = new Properties();
    props.setProperty("socketTimeout", String.valueOf(socketTimeout));
    props.setProperty("socketFactory", "org.yb.ysqlconnmgr.CloseAfterAuthRequestSocketFactory");
    props.setProperty("socketFactoryDelayMs", String.valueOf(driverSleepTime_ms));
    props.setProperty("socketFactoryCloseAfterAuth", "false");
    ConnectionBuilder builder = getConnectionBuilder();
    int max_attempts = builder.getMaxConnectionAttempts();
    builder.setMaxConnectionAttempts(1);
    try (Connection connection = builder.withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
             .withUser(USER)
             .withPassword(PASS)
             .connect(props)) {
      fail("Should not have been able to log in due to conn mgr auth timeout.");
    } catch (SQLException e) {
      LOG.info("Expected failure: " + e.getMessage());
    } catch (Exception e) {
      fail("Unexpected Exception during authentication: " + e);
    } finally {
      builder.setMaxConnectionAttempts(max_attempts);
    }
  }

  @Test
  public void testClientAuthTimeoutAP() throws Exception {
    restartClusterWithAdditionalFlags(java.util.Collections.emptyMap(),
        java.util.Collections.singletonMap("ysql_conn_mgr_use_auth_backend", "false"));

    Properties props = new Properties();
    props.setProperty("socketTimeout", String.valueOf(socketTimeout));
    props.setProperty("socketFactory", "org.yb.ysqlconnmgr.CloseAfterAuthRequestSocketFactory");
    props.setProperty("socketFactoryDelayMs", String.valueOf(driverSleepTime_ms));
    props.setProperty("socketFactoryCloseAfterAuth", "false");
    ConnectionBuilder builder = getConnectionBuilder();
    int max_attempts = builder.getMaxConnectionAttempts();
    builder.setMaxConnectionAttempts(1);
    try (Connection connection = builder.withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
             .withUser(USER)
             .withPassword(PASS)
             .connect(props)) {
      fail("Should not have been able to log in due to conn mgr auth timeout.");
    } catch (SQLException e) {
      LOG.info("Expected failure: " + e.getMessage());
    } catch (Exception e) {
      fail("Unexpected Exception during authentication: " + e);
    } finally {
      builder.setMaxConnectionAttempts(max_attempts);
    }
  }

  // Logs in with a client that waits 2.5 s before answering the password request. That fails
  // with the 2 s timeout. After ysql_conn_mgr_auth_msg_timeout is raised to 10 s at runtime,
  // the same login succeeds. After it is lowered back to 2 s, it fails again.
  @Test
  public void testClientAuthTimeoutRuntimeChange() throws Exception {
    assertLoginFails();

    setAuthMsgTimeout(10000);
    try (Connection connection = delayedLoginBuilder().connect(delayedLoginProps())) {
      LOG.info("Logged in after raising ysql_conn_mgr_auth_msg_timeout");
    }

    setAuthMsgTimeout(AUTH_MSG_TIMEOUT);
    assertLoginFails();
  }

  private void setAuthMsgTimeout(int timeoutMs) throws Exception {
    ConnMgrLogTailer tailer = ConnMgrLogTailer.create(miniCluster, 0);
    setServerFlagOnAll("ysql_conn_mgr_auth_msg_timeout", String.valueOf(timeoutMs));
    assertNotNull("Expected odyssey to reload its config",
        tailer.waitForLogRegex("reconfigure rules", 10, TimeUnit.SECONDS));
  }

  private Properties delayedLoginProps() {
    Properties props = new Properties();
    props.setProperty("socketTimeout", String.valueOf(socketTimeout));
    props.setProperty("socketFactory", "org.yb.ysqlconnmgr.CloseAfterAuthRequestSocketFactory");
    props.setProperty("socketFactoryDelayMs", String.valueOf(driverSleepTime_ms));
    props.setProperty("socketFactoryCloseAfterAuth", "false");
    return props;
  }

  private ConnectionBuilder delayedLoginBuilder() {
    return getConnectionBuilder().withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
        .withUser(USER)
        .withPassword(PASS);
  }

  private void assertLoginFails() throws Exception {
    ConnectionBuilder builder = delayedLoginBuilder();
    builder.setMaxConnectionAttempts(1);
    try (Connection connection = builder.connect(delayedLoginProps())) {
      fail("Should not have been able to log in due to conn mgr auth timeout.");
    } catch (SQLException e) {
      LOG.info("Expected failure: " + e.getMessage());
    }
  }

  // A client that connects and sends nothing is closed after the login timeout.
  @Test
  public void testIdleClientTimesOut() throws Exception {
    long startNanos = System.nanoTime();
    try (WireConn conn = WireConn.builder(miniCluster).open()) {
      assertClosedInTime(conn, startNanos);
    }
  }

  // Idles, then sends an SSLRequest, which is refused because this cluster has TLS off. The
  // following startup read must get only what is left of the login timeout.
  @Test
  public void testStartupAfterSslRequestTimesOut() throws Exception {
    long startNanos = System.nanoTime();
    try (WireConn conn = WireConn.builder(miniCluster).open()) {
      Thread.sleep(IDLE_BEFORE_MS);
      conn.sendSslRequest();
      assertEquals((int) 'N', conn.readByte());
      assertClosedInTime(conn, startNanos);
    }
  }

  // Sends the startup packet one byte at a time. Each byte arrives well within the login timeout,
  // but the whole read must still end when the timeout runs out.
  @Test
  public void testTrickledStartupPacketTimesOut() throws Exception {
    long startNanos = System.nanoTime();
    try (WireConn conn = WireConn.builder(miniCluster).open()) {
      conn.sendTrickled(PgWireProtocol.buildStartupMessage(USER, USER, null),
          TRICKLE_INTERVAL_MS);
      assertClosedInTime(conn, startNanos);
    }
  }

  // With TLS on, idles before the SSLRequest and then either never starts the TLS handshake or
  // never sends the startup packet after it. Both must end at the login timeout.
  @Test
  public void testTlsLoginTimesOut() throws Exception {
    useIpWithCertificate = true;
    Map<String, String> tserverFlags = new HashMap<>();
    tserverFlags.put("use_client_to_server_encryption", "true");
    tserverFlags.put("certs_for_client_dir", certsDir());
    restartClusterWithAdditionalFlags(Collections.emptyMap(), tserverFlags);

    long startNanos = System.nanoTime();
    try (WireConn conn = WireConn.builder(miniCluster).open()) {
      Thread.sleep(IDLE_BEFORE_MS);
      conn.sendSslRequest();
      assertEquals((int) 'S', conn.readByte());
      assertClosedInTime(conn, startNanos);
    }

    startNanos = System.nanoTime();
    try (WireConn plain = WireConn.builder(miniCluster).open()) {
      Thread.sleep(TLS_IDLE_BEFORE_MS);
      try (WireConn conn = plain.startTls()) {
        assertClosedInTime(conn, startNanos);
      }
    }
  }

  // Idles before the startup packet, then never answers the password request in auth passthrough
  // mode. The password read must get only what is left of the login timeout.
  @Test
  public void testAuthPassthroughLoginTimesOut() throws Exception {
    assertPasswordReadTimesOut();
  }

  // Same as testAuthPassthroughLoginTimesOut, with the auth backend.
  @Test
  public void testAuthBackendLoginTimesOut() throws Exception {
    restartClusterWithAdditionalFlags(Collections.emptyMap(),
        Collections.singletonMap("ysql_conn_mgr_use_auth_backend", "true"));
    assertPasswordReadTimesOut();
  }

  private void assertPasswordReadTimesOut() throws Exception {
    ConnMgrLogTailer tailer = ConnMgrLogTailer.create(miniCluster, 0);
    long startNanos = System.nanoTime();
    try (WireConn conn = WireConn.builder(miniCluster).open()) {
      Thread.sleep(IDLE_BEFORE_MS);
      conn.sendStartup();
      expectAuthRequest(conn);
      assertClosedInTime(conn, startNanos, System.nanoTime());
    }
    // The read fails because the login ran out of time, so it must be reported as a timeout, not
    // as a read error.
    assertNotNull("No auth timeout logged",
        tailer.waitForLogRegex("Timeout during auth packet read from client \\(login time \\d+ ms,"
            + " limit " + AUTH_MSG_TIMEOUT + " ms\\)", 10, TimeUnit.SECONDS));
  }

  private static void expectAuthRequest(WireConn conn) throws IOException {
    PgMessage msg = conn.readMessage();
    assertEquals("Expected an authentication request, got " + msg,
        PgWireProtocol.BE_AUTHENTICATION, msg.type);
  }

  private void assertClosedInTime(WireConn conn, long startNanos) throws IOException {
    assertClosedInTime(conn, startNanos, startNanos);
  }

  // stepDoneNanos is when the server finished the last step it took part in, e.g. sent the
  // password request.
  private void assertClosedInTime(WireConn conn, long startNanos, long stepDoneNanos)
      throws IOException {
    long closeByMs = Math.max(CLOSE_BY_MS,
        (stepDoneNanos - startNanos) / 1_000_000L + STEP_SLACK_MS);
    long elapsedMs = (System.nanoTime() - startNanos) / 1_000_000L;
    boolean closed = elapsedMs < closeByMs && conn.awaitClose(closeByMs - elapsedMs);
    elapsedMs = (System.nanoTime() - startNanos) / 1_000_000L;
    LOG.info("Connection closed: " + closed + " after " + elapsedMs + " ms (deadline "
        + closeByMs + " ms)");
    assertTrue("Login was still open after " + elapsedMs + " ms", closed);
  }
}
