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
import static org.yb.AssertionWrappers.assertNull;
import static org.yb.AssertionWrappers.assertTrue;
import static org.yb.AssertionWrappers.fail;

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
import java.util.Set;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;
import org.yb.minicluster.MiniYBClusterBuilder;
import org.yb.pgsql.ConnectionBuilder;
import org.yb.pgsql.ConnectionEndpoint;
import org.yb.util.RequiresLinux;

/**
 * pg_stat_ssl and the sslinfo functions through YSQL Connection Manager.
 *
 * A backend's own connection is conn mgr's Unix socket, so what these report has to be the TLS
 * details of the logical client's connection to conn mgr, which conn mgr forwards on every attach.
 * The reference is what the same client gets when it connects to PostgreSQL directly.
 *
 * ssl_client_dn_field(), ssl_issuer_field() and ssl_extension_info() need the certificate itself,
 * which is not forwarded, and are not covered here.
 */
@RequiresLinux
@RunWith(value = YBTestRunner.class)
public class TestLogicalClientSslInfo extends BaseYsqlConnMgr {

  // What sslinfo says about the session's own connection. The backend pid comes first.
  private static final String SSLINFO_QUERY =
      "SELECT pg_backend_pid(), ssl_is_used(), ssl_version(), ssl_cipher(), "
      + "ssl_client_cert_present(), ssl_client_serial()::text, ssl_client_dn(), ssl_issuer_dn()";

  // What pg_stat_ssl shows for the backend serving the statement.
  private static final String PG_STAT_SSL_QUERY =
      "SELECT pid, ssl, version, cipher, bits, client_dn, client_serial::text, issuer_dn "
      + "FROM pg_stat_ssl WHERE pid = pg_backend_pid()";

  // Columns of SSLINFO_QUERY, after the pid is dropped.
  private static final int SSL_IS_USED = 0;
  private static final int SSL_VERSION = 1;
  private static final int SSL_CLIENT_CERT_PRESENT = 3;
  private static final int SSL_CLIENT_SERIAL = 4;
  private static final int SSL_CLIENT_DN = 5;
  private static final int SSL_ISSUER_DN = 6;

  /** The ways a client can reach conn mgr, as far as TLS goes. */
  private enum ClientKind {
    // TLS, presenting test_certs' ysql.crt (CN=yugabyte).
    CERT,
    // TLS, presenting test_certs' ysql_non_ascii.crt, whose subject has a non-ASCII character.
    CERT_NON_ASCII,
    // TLS without a client certificate.
    TLS,
    // No encryption.
    PLAIN
  }

  public TestLogicalClientSslInfo() {
    // Certificates in test_certs are issued for IP addresses, not hostnames.
    useIpWithCertificate = true;
  }

  @Override
  protected void customizeMiniClusterBuilder(MiniYBClusterBuilder builder) {
    super.customizeMiniClusterBuilder(builder);
    builder.replicationFactor(1);
  }

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flagMap = super.getTServerFlags();
    flagMap.put("use_client_to_server_encryption", "true");
    flagMap.put("certs_for_client_dir", certsDir());
    return flagMap;
  }

  private ConnectionBuilder builderFor(ClientKind kind, ConnectionEndpoint endpoint) {
    ConnectionBuilder builder = getConnectionBuilder().withConnectionEndpoint(endpoint);
    switch (kind) {
      case CERT:
        return builder
            .withSslMode("require")
            .withSslCert(String.format("%s/ysql.crt", certsDir()))
            .withSslKey(String.format("%s/ysql.key.der", certsDir()))
            .withSslRootCert(String.format("%s/ca.crt", certsDir()));
      case CERT_NON_ASCII:
        return builder
            .withSslMode("require")
            .withSslCert(String.format("%s/ysql_non_ascii.crt", certsDir()))
            .withSslKey(String.format("%s/ysql_non_ascii.key.der", certsDir()))
            .withSslRootCert(String.format("%s/ca.crt", certsDir()));
      case TLS:
        return builder.withSslMode("require");
      default:
        return builder.withSslMode("disable");
    }
  }

  // Runs a query that returns one row whose first column is the backend pid. Returns the other
  // columns as strings, and records the pid.
  private static List<String> fetchRow(Statement stmt, String query, Set<Integer> pids)
      throws Exception {
    try (ResultSet rs = stmt.executeQuery(query)) {
      assertTrue("expected a row from: " + query, rs.next());
      pids.add(rs.getInt(1));
      List<String> row = new ArrayList<>();
      for (int i = 2; i <= rs.getMetaData().getColumnCount(); i++) {
        row.add(rs.getString(i));
      }
      return row;
    }
  }

  /*
   * One backend serves all the clients of the pool, which is what makes this a test of the values
   * being switched on attach: a client must never see the TLS details of the one served before
   * it. The hba rule lets all the kinds of client in as the same role.
   */
  private void restartWithSingleBackend(boolean enableAuthBackend) throws Exception {
    Map<String, String> tserverFlags = new HashMap<>(SINGLE_BACKEND_FLAGS);
    tserverFlags.put("ysql_hba_conf_csv", "host all all all trust");
    tserverFlags.put("ysql_conn_mgr_use_auth_backend", enableAuthBackend ? "true" : "false");
    restartClusterWithAdditionalFlags(Collections.emptyMap(), tserverFlags);

    try (Connection conn = builderFor(ClientKind.PLAIN, ConnectionEndpoint.POSTGRES).connect();
         Statement stmt = conn.createStatement()) {
      stmt.execute("CREATE EXTENSION IF NOT EXISTS sslinfo");
    }
  }

  @Test
  public void testSslInfoMatchesDirectConnectionAuthBackend() throws Exception {
    restartWithSingleBackend(true /* enableAuthBackend */);
    runSslInfoMatchesDirectConnection();
  }

  @Test
  public void testSslInfoMatchesDirectConnectionAuthPassthrough() throws Exception {
    restartWithSingleBackend(false /* enableAuthBackend */);
    runSslInfoMatchesDirectConnection();
  }

  private void runSslInfoMatchesDirectConnection() throws Exception {
    // What each kind of client sees when it connects to PostgreSQL directly.
    Map<ClientKind, List<String>> expectedSslInfo = new HashMap<>();
    Map<ClientKind, List<String>> expectedPgStatSsl = new HashMap<>();
    for (ClientKind kind : ClientKind.values()) {
      try (Connection conn = builderFor(kind, ConnectionEndpoint.POSTGRES).connect();
           Statement stmt = conn.createStatement()) {
        Set<Integer> pids = new HashSet<>();
        expectedSslInfo.put(kind, fetchRow(stmt, SSLINFO_QUERY, pids));
        expectedPgStatSsl.put(kind, fetchRow(stmt, PG_STAT_SSL_QUERY, pids));
        LOG.info("Direct connection, {} client: sslinfo {}, pg_stat_ssl {}", kind,
            expectedSslInfo.get(kind), expectedPgStatSsl.get(kind));
      }
    }

    // Make sure the reference itself tells the clients apart.
    List<String> cert = expectedSslInfo.get(ClientKind.CERT);
    assertEquals("t", cert.get(SSL_IS_USED));
    assertTrue("unexpected TLS version: " + cert.get(SSL_VERSION),
        cert.get(SSL_VERSION).startsWith("TLSv1."));
    assertEquals("t", cert.get(SSL_CLIENT_CERT_PRESENT));
    assertTrue("unexpected client serial: " + cert.get(SSL_CLIENT_SERIAL),
        cert.get(SSL_CLIENT_SERIAL).matches("\\d+"));
    assertTrue("unexpected client DN: " + cert.get(SSL_CLIENT_DN),
        cert.get(SSL_CLIENT_DN).contains("CN=yugabyte"));
    assertTrue("unexpected issuer DN: " + cert.get(SSL_ISSUER_DN),
        cert.get(SSL_ISSUER_DN).contains("CN="));

    // The names are base64 encoded on their way through conn mgr so that they are not converted
    // to the client's encoding, which only matters for a name that is not ASCII.
    List<String> nonAscii = expectedSslInfo.get(ClientKind.CERT_NON_ASCII);
    assertEquals("t", nonAscii.get(SSL_CLIENT_CERT_PRESENT));
    assertTrue("expected a non-ASCII client DN: " + nonAscii.get(SSL_CLIENT_DN),
        nonAscii.get(SSL_CLIENT_DN).contains("CN=y\u00fcgabyte"));
    assertTrue("client DN should differ from the ASCII one: " + nonAscii.get(SSL_CLIENT_DN),
        !nonAscii.get(SSL_CLIENT_DN).equals(cert.get(SSL_CLIENT_DN)));

    List<String> tls = expectedSslInfo.get(ClientKind.TLS);
    assertEquals("t", tls.get(SSL_IS_USED));
    assertEquals("f", tls.get(SSL_CLIENT_CERT_PRESENT));
    assertNull(tls.get(SSL_CLIENT_DN));

    List<String> plain = expectedSslInfo.get(ClientKind.PLAIN);
    assertEquals("f", plain.get(SSL_IS_USED));
    assertNull(plain.get(SSL_VERSION));
    assertEquals("f", plain.get(SSL_CLIENT_CERT_PRESENT));

    // Covers every switch from one kind of client to another on the shared backend.
    ClientKind[] order = {
        ClientKind.CERT, ClientKind.TLS, ClientKind.PLAIN, ClientKind.CERT_NON_ASCII,
        ClientKind.CERT, ClientKind.PLAIN, ClientKind.TLS, ClientKind.CERT_NON_ASCII,
        ClientKind.CERT,
    };

    Map<ClientKind, Connection> conns = new HashMap<>();
    Set<Integer> pids = new HashSet<>();
    try {
      for (ClientKind kind : ClientKind.values()) {
        conns.put(kind, builderFor(kind, ConnectionEndpoint.YSQL_CONN_MGR).connect());
      }

      for (ClientKind kind : order) {
        try (Statement stmt = conns.get(kind).createStatement()) {
          assertEquals("sslinfo of the " + kind + " client through conn mgr",
              expectedSslInfo.get(kind), fetchRow(stmt, SSLINFO_QUERY, pids));
          assertEquals("pg_stat_ssl of the " + kind + " client through conn mgr",
              expectedPgStatSsl.get(kind), fetchRow(stmt, PG_STAT_SSL_QUERY, pids));
        }
      }
    } finally {
      for (Connection conn : conns.values()) {
        conn.close();
      }
    }

    assertEquals("the clients were expected to share one backend, got pids " + pids,
        1, pids.size());
  }

  /*
   * The values come from conn mgr alone: a client cannot set them itself.
   */
  @Test
  public void testClientCannotSetSslInfo() throws Exception {
    restartWithSingleBackend(false /* enableAuthBackend */);

    try (Connection conn = builderFor(ClientKind.CERT, ConnectionEndpoint.YSQL_CONN_MGR).connect();
         Statement stmt = conn.createStatement()) {
      Set<Integer> pids = new HashSet<>();
      List<String> before = fetchRow(stmt, SSLINFO_QUERY, pids);
      assertEquals("t", before.get(SSL_CLIENT_CERT_PRESENT));

      String[] statements = {
          "SET yb_ycm_internal_client_ssl_version = ''",
          "SET yb_ycm_internal_client_ssl_cipher = 'none'",
          "SET yb_ycm_internal_client_ssl_bits = 0",
          "SET yb_ycm_internal_client_ssl_client_dn = ''",
          "SET yb_ycm_internal_client_ssl_client_serial = '1'",
          "SET yb_ycm_internal_client_ssl_issuer_dn = ''",
          "SELECT set_config('yb_ycm_internal_client_ssl_client_serial', '1', false)",
          "RESET yb_ycm_internal_client_ssl_client_dn",
      };
      for (String statement : statements) {
        try {
          stmt.execute(statement);
          fail("expected '" + statement + "' to fail");
        } catch (SQLException e) {
          assertTrue("unexpected error for '" + statement + "': " + e.getMessage(),
              e.getMessage().contains("cannot be set after connection start"));
        }
      }

      // RESET ALL succeeds but must leave them alone.
      stmt.execute("RESET ALL");
      assertEquals(before, fetchRow(stmt, SSLINFO_QUERY, pids));
    }
  }
}
