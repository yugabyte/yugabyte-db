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
import static org.yb.AssertionWrappers.assertTrue;
import static org.yb.AssertionWrappers.fail;

import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.EOFException;
import java.net.Socket;
import java.net.SocketException;
import java.net.SocketTimeoutException;
import java.nio.ByteBuffer;
import java.sql.Connection;
import java.sql.ResultSet;
import java.sql.Statement;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Map;
import java.util.Set;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;
import org.yb.minicluster.MiniYBClusterBuilder;
import org.yb.pgsql.ConnectionBuilder;
import org.yb.pgsql.ConnectionEndpoint;
import org.yb.util.RequiresLinux;
import org.yb.ysqlconnmgr.PgWireProtocol.PgMessage;

@RequiresLinux
@RunWith(value = YBTestRunner.class)
public class TestMessageSizeLimits extends BaseYsqlConnMgr {
  // Well below ysql_conn_mgr_auth_msg_timeout (60s), so a connection manager that waits for the
  // declared body instead of rejecting the header fails the test with a socket timeout.
  private static final int SOCKET_TIMEOUT_MS = 5000;
  private static final String PASSWORD = "yugabyte";

  private interface MessageReader {
    PgMessage read() throws Exception;
  }

  private interface ResponseCheck {
    void verify(DataInputStream in) throws Exception;
  }

  @Override
  protected void customizeMiniClusterBuilder(MiniYBClusterBuilder builder) {
    super.customizeMiniClusterBuilder(builder);
    disableWarmupRandomMode(builder);
  }

  @Override
  public ConnectionBuilder connectionBuilderForVerification(ConnectionBuilder builder) {
    return builder.withUser("yugabyte").withPassword(PASSWORD);
  }

  @Test
  public void testOversizedStartupPacket() throws Exception {
    try (Connection bystander = connectBystander();
         Socket socket = openSocket()) {
      DataOutputStream out = new DataOutputStream(socket.getOutputStream());
      out.write(ByteBuffer.allocate(8).putInt(0x27ffffff).putInt(196608).array());
      out.flush();
      DataInputStream in = new DataInputStream(socket.getInputStream());
      expectDropped(() -> PgWireProtocol.readMessage(in));
      assertAlive(bystander);
    }
  }

  @Test
  public void testOversizedMessageAfterAuth() throws Exception {
    try (Connection bystander = connectBystander()) {
      for (int len : new int[] {0x7fffffff, 0x80000000}) {
        try (WireConn c = rawConnBuilder().socketTimeoutMs(SOCKET_TIMEOUT_MS).connect()) {
          c.sendRaw(header('P', len, 1));
          expectDropped(c::readMessage);
        }
        assertAlive(bystander);
      }
    }
  }

  @Test
  public void testOversizedMessageBeforeAuth() throws Exception {
    forEachAuthMode(header('Q', 0x7fffffff, 1), TestMessageSizeLimits::expectDropped);
  }

  // 'p' is the frontend PasswordMessage type, which also carries SASLInitialResponse and
  // SASLResponse. Without the cap, ConnMgr waits up to the 15s auth timeout for the declared
  // body, so the 5s socket timeout fails the test.
  @Test
  public void testAuthMessageOverTokenLimit() throws Exception {
    forEachAuthMode(header('p', 65536, 0), TestMessageSizeLimits::expectDropped);
  }

  @Test
  public void testAuthMessageAtTokenLimit() throws Exception {
    forEachAuthMode(passwordMessage(65535), in -> {
      PgMessage msg = PgWireProtocol.readMessage(in);
      assertEquals("Expected PG to reject the password with an error, got " + msg,
          PgWireProtocol.BE_ERROR_RESPONSE, msg.type);
    });
  }

  // A SCRAM client sends a 1100-byte SASLInitialResponse, over PG's 1024-byte SASL limit, in auth
  // passthrough mode with a single control connection. PG rejects it, and the next logins through
  // that same control connection still succeed.
  @Test
  public void testOversizedSaslResponseInAuthPassthrough() throws Exception {
    markClusterNeedsRecreation();
    Map<String, String> flags = new HashMap<>();
    flags.put("ysql_enable_auth", "true");
    flags.put("ysql_conn_mgr_use_auth_backend", "false");
    flags.put("ysql_conn_mgr_control_connection_pool_size", "1");
    restartClusterWithAdditionalFlags(Collections.emptyMap(), flags);

    try (Connection conn = connectBystander();
         Statement stmt = conn.createStatement()) {
      stmt.execute("SET password_encryption = 'scram-sha-256'");
      stmt.execute("CREATE ROLE scram_user LOGIN PASSWORD 'scram_pw'");
    }

    try (Socket socket = openSocket()) {
      DataOutputStream out = new DataOutputStream(socket.getOutputStream());
      DataInputStream in = new DataInputStream(socket.getInputStream());
      out.write(PgWireProtocol.buildStartupMessage("scram_user", "yugabyte", null));
      out.flush();
      PgMessage authRequest = PgWireProtocol.readMessage(in);
      assertEquals("Expected an authentication request, got " + authRequest,
          PgWireProtocol.BE_AUTHENTICATION, authRequest.type);
      assertEquals("Expected AuthenticationSASL", 10,
          ByteBuffer.wrap(authRequest.body).getInt());
      out.write(passwordMessage(1100));
      out.flush();
      expectDropped(in);
    }

    for (int i = 0; i < 5; i++) {
      try (Connection conn = getConnectionBuilder()
               .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
               .withUser("scram_user")
               .withPassword("scram_pw")
               .connect()) {
        assertAlive(conn);
      }
    }
  }

  // The client's own startup packet is within Postgres' 10000 byte limit, but the parameters
  // the connection manager adds push what it sends to Postgres over it. That used to close the
  // connection without a reply.
  @Test
  public void testStartupPacketOverPostgresLimitAfterConnMgrParams() throws Exception {
    markClusterNeedsRecreation();
    for (boolean useAuthBackend : new boolean[] {false, true}) {
      LOG.info("Running with ysql_conn_mgr_use_auth_backend={}", useAuthBackend);
      Map<String, String> flags = new HashMap<>();
      flags.put("ysql_conn_mgr_use_auth_backend", Boolean.toString(useAuthBackend));
      if (!useAuthBackend) {
        // A single control backend makes the check on it below exact.
        flags.put("ysql_conn_mgr_control_connection_pool_size", "1");
      }
      restartClusterWithAdditionalFlags(Collections.emptyMap(), flags);

      try (Connection bystander = connectBystander()) {
        // Auth passthrough keeps its control backend between logins. The rejected login must
        // leave it alone, so it stays in the pool and in sync.
        Set<Integer> controlPidsBefore = null;
        if (!useAuthBackend) {
          controlPidsBefore = controlBackendPids(bystander);
          assertEquals("Expected one control backend", 1, controlPidsBefore.size());
        }

        // The client packet is 9955 bytes without the length field (9959 with it), the
        // connection manager adds at least its reserved parameters to that.
        Map<String, String> params = new HashMap<>();
        params.put("application_name", repeat('x', 9900));
        try (Socket socket = openSocket()) {
          DataOutputStream out = new DataOutputStream(socket.getOutputStream());
          DataInputStream in = new DataInputStream(socket.getInputStream());
          out.write(PgWireProtocol.buildStartupMessage("yugabyte", "yugabyte", params));
          out.flush();
          PgMessage msg = PgWireProtocol.readMessage(in);
          assertEquals("Expected an ErrorResponse, got " + msg,
              PgWireProtocol.BE_ERROR_RESPONSE, msg.type);
          ErrorResponse error = ErrorResponse.parse(msg.body);
          assertEquals("FATAL", error.severity());
          assertEquals("54000", error.sqlstate());
          assertTrue("Unexpected error: " + error,
              error.message().contains("startup packet too large"));
          // That is the only error the client gets.
          try {
            fail("Unexpected message after the FATAL: " + PgWireProtocol.readMessage(in));
          } catch (EOFException | SocketException expected) {
          }
        }
        assertAlive(bystander);
        if (!useAuthBackend) {
          assertEquals("The rejected login replaced or dropped the control backend",
              controlPidsBefore, controlBackendPids(bystander));
        }

        // A packet that still fits after the connection manager adds its parameters is fine.
        try (Connection conn = getConnectionBuilder()
                 .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
                 .withPassword(PASSWORD)
                 .withApplicationName(repeat('x', 9000))
                 .connect()) {
          assertAlive(conn);
        }
      }
    }
  }

  // Sends the probe in place of the client's password/SASL response, in both auth modes; the
  // mode is not runtime settable.
  private void forEachAuthMode(byte[] probe, ResponseCheck check) throws Exception {
    markClusterNeedsRecreation();
    for (boolean useAuthBackend : new boolean[] {false, true}) {
      LOG.info("Running with ysql_conn_mgr_use_auth_backend={}", useAuthBackend);
      Map<String, String> flags = new HashMap<>();
      flags.put("ysql_enable_auth", "true");
      flags.put("ysql_conn_mgr_use_auth_backend", Boolean.toString(useAuthBackend));
      restartClusterWithAdditionalFlags(Collections.emptyMap(), flags);

      try (Connection bystander = connectBystander();
           Socket socket = openSocket()) {
        DataOutputStream out = new DataOutputStream(socket.getOutputStream());
        DataInputStream in = new DataInputStream(socket.getInputStream());
        out.write(PgWireProtocol.buildStartupMessage("yugabyte", "yugabyte", null));
        out.flush();
        PgMessage authRequest = PgWireProtocol.readMessage(in);
        assertEquals("Expected an authentication request, got " + authRequest,
            PgWireProtocol.BE_AUTHENTICATION, authRequest.type);
        out.write(probe);
        out.flush();
        check.verify(in);
        assertAlive(bystander);
      }
    }
  }

  private Connection connectBystander() throws Exception {
    return getConnectionBuilder()
        .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
        .withPassword(PASSWORD)
        .connect();
  }

  private Socket openSocket() throws Exception {
    Socket socket = new Socket();
    socket.setSoTimeout(SOCKET_TIMEOUT_MS);
    socket.connect(miniCluster.getYsqlConnMgrContactPoints().get(0));
    return socket;
  }

  private static String repeat(char c, int count) {
    char[] chars = new char[count];
    Arrays.fill(chars, c);
    return new String(chars);
  }

  private static byte[] header(char type, int len, int bodyBytes) {
    ByteBuffer buf = ByteBuffer.allocate(5 + bodyBytes);
    buf.put((byte) type);
    buf.putInt(len);
    return buf.array();
  }

  private static byte[] passwordMessage(int len) {
    byte[] msg = header('p', len, len - 4);
    Arrays.fill(msg, 5, msg.length - 1, (byte) 'a');
    return msg;
  }

  private static void expectDropped(DataInputStream in) throws Exception {
    expectDropped(() -> PgWireProtocol.readMessage(in));
  }

  private static void expectDropped(MessageReader reader) throws Exception {
    try {
      for (;;) {
        PgMessage msg = reader.read();
        LOG.info("Read {} before the connection was dropped", msg);
      }
    } catch (EOFException | SocketException expected) {
    } catch (SocketTimeoutException e) {
      fail("The connection manager kept the connection open instead of rejecting the header");
    }
  }

  // The pids of the control backends, as Postgres sees them. The connection manager's own pool
  // stats would still count a control backend that Postgres has already dropped.
  private static Set<Integer> controlBackendPids(Connection conn) throws Exception {
    Set<Integer> pids = new HashSet<>();
    try (Statement stmt = conn.createStatement();
         ResultSet rs = stmt.executeQuery("SELECT pid FROM pg_stat_activity "
             + "WHERE backend_type = 'yb-conn-mgr control connection'")) {
      while (rs.next()) {
        pids.add(rs.getInt(1));
      }
    }
    return pids;
  }

  // A crash of the connection manager drops every client connection on the node.
  private static void assertAlive(Connection bystander) throws Exception {
    try (Statement stmt = bystander.createStatement();
         ResultSet rs = stmt.executeQuery("SELECT 1")) {
      rs.next();
      assertEquals(1, rs.getInt(1));
    }
  }
}
