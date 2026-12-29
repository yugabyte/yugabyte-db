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

import java.lang.management.ManagementFactory;
import java.net.InetSocketAddress;
import java.sql.Connection;
import java.sql.ResultSet;
import java.sql.SQLException;
import java.sql.Statement;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.TimeUnit;
import java.util.stream.Collectors;

import org.junit.Test;
import static org.yb.AssertionWrappers.assertEquals;
import static org.yb.AssertionWrappers.assertFalse;
import static org.yb.AssertionWrappers.assertNotEquals;
import static org.yb.AssertionWrappers.assertTrue;
import static org.yb.AssertionWrappers.assertNotNull;
import static org.yb.AssertionWrappers.fail;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;
import org.yb.client.TestUtils;
import org.yb.util.RequiresLinux;
import org.yb.minicluster.LogErrorListener;
import org.yb.minicluster.MiniYBClusterBuilder;
import org.yb.pgsql.ConnectionEndpoint;
import org.yb.util.ProcessUtil;

import com.google.common.net.HostAndPort;

@RequiresLinux
@RunWith(value = YBTestRunner.class)
public class TestPgStatActivity extends BaseYsqlConnMgr {

    private static final String QUERY = "SELECT client_addr, client_port, " +
                       "client_hostname, query, application_name FROM " +
                       "pg_stat_activity WHERE backend_type = " +
                       "'yb-conn-mgr worker connection'";
    private static final String expectedApplicationName = "PostgreSQL JDBC Driver";
    private static final String expectedClientHostname = "localhost";

    private static Map<String, String> createTserverFlags(
        boolean isInit, boolean enableAuthBackend) {
        Map<String, String> flags = new HashMap<>();
        flags.put("TEST_ysql_conn_mgr_dowarmup_all_pools_mode", "none");
        flags.put("ysql_pg_conf_csv", "log_hostname=on");
        flags.put("ysql_conn_mgr_log_settings", "log_debug,log_query");

        // Need to do this weird hack as flags set in CustomizeMiniClusterBuilder are not
        // overridden by restartClusterWithFlags for some reason.
        if (!isInit) {
            flags.put("ysql_conn_mgr_use_auth_backend",
                enableAuthBackend ? "true" : "false");
        }
        return flags;
    }

    @Override
    protected void customizeMiniClusterBuilder(MiniYBClusterBuilder builder) {
        super.customizeMiniClusterBuilder(builder);
        builder.addCommonTServerFlags(createTserverFlags(true, false));
    }

    /**
     * Find out all the connections with destHost:destPort using ss command.
     */
    private List<InetSocketAddress> getJvmConnectionsTo(String destHost, int destPort)
            throws Exception {
        String jvmPid = ManagementFactory.getRuntimeMXBean().getName().split("@")[0];
        String output = ProcessUtil.runProcess(
            Arrays.asList("ss", "-tnp", "dst", destHost + ":" + destPort), 30);

        LOG.info("ss output for dest {}:{}:\n{}", destHost, destPort, output);

        List<InetSocketAddress> connections = new ArrayList<>();
        for (String line : output.split("\n")) {
            if (!line.contains("pid=" + jvmPid)) {
                continue;
            }
            // ss -tnp output fields (space-separated):
            // [0] State  [1] Recv-Q  [2] Send-Q
            // [3] Local Address:Port  [4] Peer Address:Port  [5] Process
            String[] fields = line.trim().split("\\s+");
            if (fields.length < 4) {
                continue;
            }
            String localAddrPort = fields[3];
            int lastColon = localAddrPort.lastIndexOf(':');
            if (lastColon < 0) {
                continue;
            }
            String addr = localAddrPort.substring(0, lastColon);
            int port = Integer.parseInt(localAddrPort.substring(lastColon + 1));
            connections.add(new InetSocketAddress(addr, port));
        }
        return connections;
    }

    /*
     * Connection manager backends serve client sessions, so like ordinary backends and
     * walsenders they get per-backend I/O and WAL statistics. Uses the default auth passthrough
     * mode, which keeps control backends alive.
     */
    @Test
    public void testPerBackendStats() throws Exception {
        final List<String> connMgrBackendTypes = Arrays.asList(
            "yb-conn-mgr worker connection", "yb-conn-mgr walsender",
            "yb-conn-mgr control connection");

        try (Connection client = getConnectionBuilder()
                 .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
                 .withUser("yugabyte")
                 .withPassword("yugabyte")
                 .connect();
             Connection replication = getConnectionBuilder()
                 .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
                 .withUser("yugabyte")
                 .withPassword("yugabyte")
                 .replicationConnect();
             Connection direct = getConnectionBuilder()
                 .withConnectionEndpoint(ConnectionEndpoint.POSTGRES)
                 .withUser("yugabyte")
                 .withPassword("yugabyte")
                 .connect()) {
            client.createStatement().execute("SELECT 1");
            replication.createStatement().execute("IDENTIFY_SYSTEM");

            Map<String, Integer> seen = new HashMap<>();
            ResultSet rs = direct.createStatement().executeQuery(
                "SELECT a.backend_type, a.pid, " +
                "(SELECT count(*) FROM pg_stat_get_backend_io(a.pid)) AS io_rows, " +
                "(SELECT wal_records FROM pg_stat_get_backend_wal(a.pid)) AS wal_records " +
                "FROM pg_stat_activity a WHERE a.backend_type LIKE 'yb-conn-mgr%'");
            while (rs.next()) {
                String backendType = rs.getString("backend_type");
                String context = backendType + " pid " + rs.getInt("pid");
                assertTrue(context + " should have per-backend I/O stats",
                    rs.getLong("io_rows") > 0);
                assertNotNull(context + " should have per-backend WAL stats",
                    rs.getObject("wal_records"));
                seen.merge(backendType, 1, Integer::sum);
            }
            LOG.info("Connection manager backends checked: {}", seen);
            for (String backendType : connMgrBackendTypes) {
                assertTrue("expected a " + backendType + " backend", seen.containsKey(backendType));
            }
        }
    }

    @Test
    public void testPgStatActivityAuthBackend() throws Exception {
        restartClusterWithFlags(Collections.emptyMap(), createTserverFlags(false, true));
        runPgStatActivityTest();
    }

    @Test
    public void testPgStatActivityAuthPassthrough() throws Exception {
        restartClusterWithFlags(Collections.emptyMap(), createTserverFlags(false, false));
        runPgStatActivityTest();
    }

    private Connection connectViaConnMgr(int tserverIndex) throws Exception {
        return getConnectionBuilder()
            .withTServer(tserverIndex)
            .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
            .withUser("yugabyte")
            .withPassword("yugabyte")
            .connect();
    }

    /*
     * Returns the single JVM -> Ysql Conn Mgr connection present in after but
     * not in before.
     */
    private InetSocketAddress newConnection(List<InetSocketAddress> before,
            List<InetSocketAddress> after) {
        List<InetSocketAddress> added = new ArrayList<>(after);
        added.removeAll(before);
        assertEquals("expected exactly one new JVM connection to Ysql Conn Mgr, got " + added,
            1, added.size());
        return added.get(0);
    }

    private void assertInetClientAddrPort(Connection conn, InetSocketAddress expected)
            throws Exception {
        ResultSet rs = conn.createStatement().executeQuery(
            "SELECT host(inet_client_addr()), inet_client_port()");
        assertTrue(rs.next());
        String clientAddr = rs.getString(1);
        assertNotNull("inet_client_addr() should be populated", clientAddr);
        int clientPort = rs.getInt(2);
        LOG.info("inet_client_addr()={} inet_client_port()={}", clientAddr, clientPort);
        assertEquals("inet_client_addr():inet_client_port() should match the logical client",
            expected, new InetSocketAddress(clientAddr, clientPort));
    }

    /*
     * Verifies that inet_client_addr() and inet_client_port() return the
     * address of the logical client, not of Ysql Conn Mgr, and follow the
     * logical client when the backend is reused by another one.
     */
    @Test
    public void testInetClientAddrPort() throws Exception {
        final int tserverIndex = 0;
        InetSocketAddress ysqlConnMgrAddr =
            miniCluster.getYsqlConnMgrContactPoints().get(tserverIndex);
        String ysqlConnMgrHost = ysqlConnMgrAddr.getHostName();
        int ysqlConnMgrPort = ysqlConnMgrAddr.getPort();

        PgLogCollector pgLog = new PgLogCollector(SAVED_DEFAULT_WARNING, LOG_MARKER);
        miniCluster.getTabletServers().values()
            .forEach(ts -> ts.getLogPrinter().addErrorListener(pgLog));

        List<InetSocketAddress> before = getJvmConnectionsTo(ysqlConnMgrHost, ysqlConnMgrPort);
        try (Connection conn1 = connectViaConnMgr(tserverIndex)) {
            List<InetSocketAddress> afterConn1 =
                getJvmConnectionsTo(ysqlConnMgrHost, ysqlConnMgrPort);
            InetSocketAddress client1 = newConnection(before, afterConn1);

            try (Connection conn2 = connectViaConnMgr(tserverIndex)) {
                InetSocketAddress client2 = newConnection(afterConn1,
                    getJvmConnectionsTo(ysqlConnMgrHost, ysqlConnMgrPort));

                // Alternate between the clients so that a shared backend is
                // re-attached to a different logical client each time.
                for (int i = 0; i < 3; ++i) {
                    assertInetClientAddrPort(conn1, client1);
                    assertInetClientAddrPort(conn2, client2);
                }

                // The 'g' packet must restore the defaults the 'G' packet set
                // for these PGC_BACKEND GUCs, or the next 'G' warns. Postgres
                // logs in order, so once the marker is seen any such warning
                // has been seen too.
                conn2.createStatement().execute(
                    "DO $$ BEGIN RAISE WARNING '" + LOG_MARKER + "'; END $$");
                assertTrue("marker not found in postgres log",
                    pgLog.waitFor(LOG_MARKER, 30_000));
                assertEquals("unexpected postgres log lines",
                    Collections.emptyList(), pgLog.linesWith(SAVED_DEFAULT_WARNING));
            }
        }
    }

    private static final String ASH_READ_DELAY_FLAG = "TEST_transactional_read_delay_ms";
    private static final int ASH_READ_DELAY_MS = 3000;

    private void setTServerTestFlag(String flag, String value) throws Exception {
        for (HostAndPort tserver : miniCluster.getTabletServers().keySet()) {
            ProcessUtil.runProcess(Arrays.asList(
                TestUtils.findBinary("yb-ts-cli"), "--server_address", tserver.toString(),
                "set_flag", "-force", flag, value), 60 /* timeoutSeconds */);
        }
    }

    /*
     * Runs a write and then a read in the same transaction on the client's own
     * table, so that the queries have the client's own query ids. The read is
     * transactional, so ASH_READ_DELAY_FLAG holds its tserver RPC long enough
     * to be sampled both in postgres and in the tserver.
     */
    private void runAshWorkload(Connection conn, String table) throws Exception {
        conn.setAutoCommit(false);
        try (Statement stmt = conn.createStatement()) {
            stmt.execute("INSERT INTO " + table + " SELECT i FROM generate_series(1, 100) i");
            stmt.execute("SELECT count(*) FROM " + table);
            conn.commit();
        } finally {
            conn.setAutoCommit(true);
        }
    }

    /*
     * Checks that the ASH samples of the queries on table report the expected
     * logical client. The samples of the tserver RPCs are on the node that
     * served them, so every node's view is checked. A tserver sample may lack
     * a client address, but each postgres sample must have it, and both kinds
     * must have samples with it.
     */
    private void assertAshClientNodeIp(Connection conn, String table,
            InetSocketAddress expected) throws Exception {
        List<String> queryIds = new ArrayList<>();
        try (ResultSet rs = conn.createStatement().executeQuery(
                "SELECT queryid FROM pg_stat_statements WHERE query LIKE '%" + table + "%'")) {
            while (rs.next()) {
                queryIds.add(rs.getString(1));
            }
        }
        assertFalse("expected queries on " + table + " in pg_stat_statements",
            queryIds.isEmpty());

        Map<String, Integer> samplesByComponent = new HashMap<>();
        for (int i = 0; i < NUM_TSERVER; ++i) {
            try (Connection nodeConn = getConnectionBuilder()
                    .withTServer(i)
                    .withConnectionEndpoint(ConnectionEndpoint.POSTGRES)
                    .connect();
                 ResultSet rs = nodeConn.createStatement().executeQuery(
                    "SELECT wait_event_component, wait_event, client_node_ip" +
                    " FROM yb_active_session_history WHERE query_id IN (" +
                    String.join(", ", queryIds) + ")")) {
                while (rs.next()) {
                    String component = rs.getString("wait_event_component");
                    String clientNodeIp = rs.getString("client_node_ip");
                    LOG.info("node {} {} {} client_node_ip={}", i, component,
                        rs.getString("wait_event"), clientNodeIp);
                    if (clientNodeIp == null) {
                        assertFalse("postgres samples should have client_node_ip",
                            "YSQL".equals(component));
                        continue;
                    }
                    // ip:port for IPv4, [ip]:port for IPv6.
                    int lastColon = clientNodeIp.lastIndexOf(':');
                    String addr = clientNodeIp.substring(0, lastColon).replaceAll("[\\[\\]]", "");
                    int port = Integer.parseInt(clientNodeIp.substring(lastColon + 1));
                    assertEquals("client_node_ip should match the logical client",
                        expected, new InetSocketAddress(addr, port));
                    samplesByComponent.merge(component, 1, Integer::sum);
                }
            }
        }
        assertTrue("expected YSQL samples with client_node_ip, got " + samplesByComponent,
            samplesByComponent.getOrDefault("YSQL", 0) > 0);
        assertTrue("expected TServer samples with client_node_ip, got " + samplesByComponent,
            samplesByComponent.getOrDefault("TServer", 0) > 0);
    }

    /*
     * Verifies that yb_active_session_history reports the address and port of
     * the logical client, not of Ysql Conn Mgr, both in postgres and in the
     * tserver, and follows the logical client when the backend is reused by
     * another one.
     */
    @Test
    public void testAshClientNodeIp() throws Exception {
        final int tserverIndex = 0;
        InetSocketAddress ysqlConnMgrAddr =
            miniCluster.getYsqlConnMgrContactPoints().get(tserverIndex);
        String ysqlConnMgrHost = ysqlConnMgrAddr.getHostName();
        int ysqlConnMgrPort = ysqlConnMgrAddr.getPort();
        // Unique table names, so that the query ids match only this run's samples.
        String suffix = Long.toString(System.currentTimeMillis());
        String table1 = "ash_t1_" + suffix;
        String table2 = "ash_t2_" + suffix;

        List<InetSocketAddress> before = getJvmConnectionsTo(ysqlConnMgrHost, ysqlConnMgrPort);
        try (Connection conn1 = connectViaConnMgr(tserverIndex)) {
            List<InetSocketAddress> afterConn1 =
                getJvmConnectionsTo(ysqlConnMgrHost, ysqlConnMgrPort);
            InetSocketAddress client1 = newConnection(before, afterConn1);

            try (Connection conn2 = connectViaConnMgr(tserverIndex)) {
                InetSocketAddress client2 = newConnection(afterConn1,
                    getJvmConnectionsTo(ysqlConnMgrHost, ysqlConnMgrPort));

                conn1.createStatement().execute("CREATE TABLE " + table1 + " (k INT)");
                conn2.createStatement().execute("CREATE TABLE " + table2 + " (k INT)");

                setTServerTestFlag(ASH_READ_DELAY_FLAG, String.valueOf(ASH_READ_DELAY_MS));
                try {
                    // Alternate between the clients so that a shared backend is
                    // re-attached to a different logical client each time.
                    for (int i = 0; i < 2; ++i) {
                        runAshWorkload(conn1, table1);
                        runAshWorkload(conn2, table2);
                    }
                } finally {
                    setTServerTestFlag(ASH_READ_DELAY_FLAG, "0");
                }
                assertAshClientNodeIp(conn1, table1, client1);
                assertAshClientNodeIp(conn2, table2, client2);
            }
        }
    }

    /*
     * Runs one query on conn and verifies what Ysql Conn Mgr did to attach it to
     * the backend: no reset, no GUCs sent, and the logical client info sent only
     * if expectInfoSent. The tag is logged after the attach, so once it is seen
     * every line about the attach has been seen too.
     */
    private void assertAttach(ConnMgrLogTailer tailer, Connection conn, int backendPid,
            int clientPort, boolean expectInfoSent) throws Exception {
        String tag = "attach_" + (++attachCount);
        tailer.skipToEnd();
        ResultSet rs = conn.createStatement().executeQuery(
            "SELECT '" + tag + "', pid, inet_client_port(), client_port " +
            "FROM pg_stat_activity WHERE pid = pg_backend_pid()");
        assertTrue(rs.next());
        assertEquals("backend should be shared", backendPid, rs.getInt("pid"));
        assertEquals("inet_client_port()", clientPort, rs.getInt("inet_client_port"));
        assertEquals("pg_stat_activity.client_port", clientPort, rs.getInt("client_port"));

        assertNotNull(tag + " not logged", tailer.waitForLogRegex(tag, 30, TimeUnit.SECONDS));
        tailer.assertNoMatch("deploy: Reset to transaction backend default");
        tailer.assertNoMatch("deploy: query_count=[1-9]");
        assertNotNull(tag + ": no deploy logged",
            tailer.waitForLogRegex("deploy: query_count=0", 0, TimeUnit.SECONDS));
        assertEquals(tag + ": logical client info sent", expectInfoSent,
            tailer.waitForLogRegex("sent logical client info packet", 0, TimeUnit.SECONDS)
                != null);
    }

    private int attachCount = 0;

    /*
     * Verifies that two clients that differ only in their port share a backend
     * without a reset or a GUC deploy, and that the logical client info is sent
     * when the client changes, and only then.
     */
    @Test
    public void testClientPortDoesNotCauseReset() throws Exception {
        restartClusterWithAdditionalFlags(Collections.emptyMap(), SINGLE_BACKEND_FLAGS);
        ConnMgrLogTailer tailer = ConnMgrLogTailer.create(miniCluster, TSERVER_IDX);

        try (Connection conn1 = connectViaConnMgr(TSERVER_IDX);
             Connection conn2 = connectViaConnMgr(TSERVER_IDX)) {
            // The first attach of each client deploys its startup GUCs.
            int pid = queryInt(conn1.createStatement(), "SELECT pg_backend_pid()");
            int port1 = queryInt(conn1.createStatement(), "SELECT inet_client_port()");
            int port2 = queryInt(conn2.createStatement(), "SELECT inet_client_port()");
            assertNotEquals("clients should have different ports", port1, port2);
            conn2.createStatement().execute("SELECT 'setup_done'");
            assertNotNull("setup_done not logged",
                tailer.waitForLogRegex("setup_done", 30, TimeUnit.SECONDS));

            for (int i = 0; i < 3; ++i) {
                assertAttach(tailer, conn1, pid, port1, true /* expectInfoSent */);
                assertAttach(tailer, conn1, pid, port1, false /* expectInfoSent */);
                assertAttach(tailer, conn2, pid, port2, true /* expectInfoSent */);
                assertAttach(tailer, conn2, pid, port2, false /* expectInfoSent */);
            }
        }
    }

    private void assertInetServerAddrPort(Connection conn, InetSocketAddress expected)
            throws Exception {
        ResultSet rs = conn.createStatement().executeQuery(
            "SELECT host(inet_server_addr()), inet_server_port()");
        assertTrue(rs.next());
        String serverAddr = rs.getString(1);
        assertNotNull("inet_server_addr() should be populated", serverAddr);
        int serverPort = rs.getInt(2);
        LOG.info("inet_server_addr()={} inet_server_port()={}", serverAddr, serverPort);
        assertEquals("inet_server_addr():inet_server_port() should match Ysql Conn Mgr",
            expected, new InetSocketAddress(serverAddr, serverPort));
    }

    // Verifies that inet_server_addr() and inet_server_port() return the
    // Ysql Conn Mgr address the logical client connected to, not the address
    // of the socket between Ysql Conn Mgr and the backend.
    @Test
    public void testInetServerAddrPort() throws Exception {
        final int tserverIndex = 0;
        InetSocketAddress ysqlConnMgrAddr =
            miniCluster.getYsqlConnMgrContactPoints().get(tserverIndex);

        try (Connection conn = connectViaConnMgr(tserverIndex)) {
            assertInetServerAddrPort(conn, ysqlConnMgrAddr);
        }
    }

    private static final String SAVED_DEFAULT_WARNING = "ysql_conn_mgr_saved_default already set";
    private static final String LOG_MARKER = "TestPgStatActivity log marker";

    /* Keeps the tserver log lines that contain one of the given substrings. */
    private static class PgLogCollector implements LogErrorListener {
        private final List<String> substrings;
        private final List<String> lines = new ArrayList<>();

        PgLogCollector(String... substrings) {
            this.substrings = Arrays.asList(substrings);
        }

        @Override
        public void handleLine(String line) {
            if (substrings.stream().anyMatch(line::contains)) {
                synchronized (lines) {
                    lines.add(line);
                    lines.notifyAll();
                }
            }
        }

        @Override
        public void reportErrorsAtEnd() {}

        List<String> linesWith(String substring) {
            synchronized (lines) {
                return lines.stream().filter(l -> l.contains(substring))
                    .collect(Collectors.toList());
            }
        }

        boolean waitFor(String substring, long timeoutMs) throws InterruptedException {
            long deadline = System.currentTimeMillis() + timeoutMs;
            synchronized (lines) {
                while (linesWith(substring).isEmpty()) {
                    long waitMs = deadline - System.currentTimeMillis();
                    if (waitMs <= 0) {
                        return false;
                    }
                    lines.wait(waitMs);
                }
                return true;
            }
        }
    }

    /*
     * Verifies that a client cannot override the logical client details that
     * Ysql Conn Mgr forwards, since inet_client_addr(), inet_client_port() and
     * pg_stat_activity report them.
     */
    @Test
    public void testClientCannotSetConnMgrClientInfo() throws Exception {
        final int tserverIndex = 0;
        InetSocketAddress ysqlConnMgrAddr =
            miniCluster.getYsqlConnMgrContactPoints().get(tserverIndex);
        String ysqlConnMgrHost = ysqlConnMgrAddr.getHostName();
        int ysqlConnMgrPort = ysqlConnMgrAddr.getPort();

        List<InetSocketAddress> before = getJvmConnectionsTo(ysqlConnMgrHost, ysqlConnMgrPort);
        try (Connection conn = connectViaConnMgr(tserverIndex)) {
            InetSocketAddress client = newConnection(before,
                getJvmConnectionsTo(ysqlConnMgrHost, ysqlConnMgrPort));

            String[] statements = {
                "SET yb_ycm_internal_client_addr = '192.0.2.1'",
                "SET yb_ycm_internal_client_port = 4242",
                "SET yb_conn_mgr_client_hostname = 'example.com'",
                "SELECT set_config('yb_ycm_internal_client_addr', '192.0.2.1', false)",
                // Clearing them would make inet_client_addr() fall back to
                // Ysql Conn Mgr's own socket.
                "SET yb_ycm_internal_client_addr = ''",
                "SET yb_ycm_internal_client_port = -1",
                "RESET yb_ycm_internal_client_addr",
                "SET yb_ycm_internal_server_addr = '192.0.2.1'",
                "SET yb_ycm_internal_server_port = 4242",
                "SET yb_ycm_internal_server_addr = ''",
            };
            for (String stmt : statements) {
                try {
                    conn.createStatement().execute(stmt);
                    fail("expected '" + stmt + "' to fail");
                } catch (SQLException e) {
                    assertTrue("unexpected error for '" + stmt + "': " + e.getMessage(),
                        e.getMessage().contains("cannot be set after connection start"));
                }
            }
            // RESET ALL succeeds but must leave them alone.
            conn.createStatement().execute("RESET ALL");
            assertInetClientAddrPort(conn, client);
            assertInetServerAddrPort(conn, ysqlConnMgrAddr);
        }
    }

    /*
     * Verifies that pg_stat_activity shows the correct information of logical
     * client connections via Ysql Conn Mgr.
     */
    private void runPgStatActivityTest() throws Exception {
        final int tserverIndex = 0;
        InetSocketAddress ysqlConnMgrAddr =
            miniCluster.getYsqlConnMgrContactPoints().get(tserverIndex);
        String ysqlConnMgrHost = ysqlConnMgrAddr.getHostName();
        int ysqlConnMgrPort = ysqlConnMgrAddr.getPort();
        LOG.info("Ysql Conn Mgr address: {}:{}", ysqlConnMgrHost, ysqlConnMgrPort);
        String expectedClientAddr = null;
        int expectedClientPort = 0;

        try (Connection conn = getConnectionBuilder()
            .withTServer(tserverIndex)
            .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
            .withUser("yugabyte")
            .withPassword("yugabyte")
            .connect())
        {
            // Snapshot JVM -> Ysql Conn Mgr connections after the connection is established.
            List<InetSocketAddress> jvmConnections =
                getJvmConnectionsTo(ysqlConnMgrHost, ysqlConnMgrPort);
            assertFalse("expected at least one JVM connection to Ysql Conn Mgr",
                jvmConnections.isEmpty());
            LOG.info("JVM connections to Ysql Conn Mgr {}:{}: {}",
                ysqlConnMgrHost, ysqlConnMgrPort, jvmConnections);

            ResultSet rs = conn.createStatement().executeQuery(QUERY);
            rs.next();
            do {
                String clientAddr = rs.getString("client_addr");
                assertNotNull("client_addr should be populated", clientAddr);
                int clientPort = rs.getInt("client_port");
                assertTrue("client_port should be a valid port number",
                    clientPort > 0 && clientPort < 65536);
                LOG.info("pg_stat_activity client_addr={} client_port={}", clientAddr, clientPort);

                InetSocketAddress reported = new InetSocketAddress(clientAddr, clientPort);
                assertTrue(
                    "pg_stat_activity client_addr:client_port (" + clientAddr + ":" + clientPort +
                    ") should match a JVM connection to Ysql Conn Mgr " + jvmConnections,
                    jvmConnections.contains(reported));

                expectedClientAddr = clientAddr;
                expectedClientPort = clientPort;

                String clientHostname = rs.getString("client_hostname");
                assertEquals("client_hostname should be populated",
                    expectedClientHostname, clientHostname);

                String query = rs.getString("query");
                assertEquals("query should match", QUERY, query);

                String applicationName = rs.getString("application_name");
                assertEquals("application_name should match",
                    expectedApplicationName, applicationName);
            }
            while (rs.next());
        }

        // After logical connection is disconnected, the backend entry should
        // contain the stale client information in pg_stat_activity.
        try (Connection conn = getConnectionBuilder()
            .withTServer(tserverIndex)
            .withConnectionEndpoint(ConnectionEndpoint.POSTGRES)
            .withUser("yugabyte")
            .withPassword("yugabyte")
            .connect())
        {
            ResultSet rs = conn.createStatement().executeQuery(QUERY);
            rs.next();
            do {
                String clientAddr = rs.getString("client_addr");
                assertEquals("client_addr should match",
                    expectedClientAddr, clientAddr);
                int clientPort = rs.getInt("client_port");
                assertEquals("client_port should match",
                    expectedClientPort, clientPort);
                String clientHostname = rs.getString("client_hostname");
                assertEquals("client_hostname should match",
                    expectedClientHostname, clientHostname);
                String query = rs.getString("query");
                assertEquals("query should match", QUERY, query);
                String applicationName = rs.getString("application_name");
                assertEquals("application_name should match",
                    expectedApplicationName, applicationName);
            }
            while (rs.next());
        }
    }
}
