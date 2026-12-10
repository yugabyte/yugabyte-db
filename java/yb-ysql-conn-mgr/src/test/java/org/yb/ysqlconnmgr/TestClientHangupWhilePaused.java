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

import static org.yb.AssertionWrappers.assertLessThan;
import static org.yb.AssertionWrappers.assertTrue;

import java.util.Collections;
import java.util.HashMap;
import java.util.Map;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;
import org.yb.minicluster.MiniYBClusterBuilder;
import org.yb.pgsql.ConnectionEndpoint;
import org.yb.util.RequiresLinux;

/**
 * Tests YSQL Connection Manager noticing a client that goes away while it is paused after a Sync.
 *
 * Conn mgr reads a client paused after its Sync at most until its readahead is full, so the
 * client's FIN or RST can wait on the socket behind bytes conn mgr has not read. Conn mgr must
 * still notice the disconnect, so the client's cleanup cancels the running statement and returns
 * the backend to the pool. Each test runs with a single backend and a 2 s wait before that cancel.
 */
@RequiresLinux
@RunWith(value = YBTestRunner.class)
public class TestClientHangupWhilePaused extends BaseYsqlConnMgr {

  private static final String SLEEP_SQL = "SELECT pg_sleep(60)";

  public TestClientHangupWhilePaused() {
    // Certificates are issued for IP addresses, not hostnames.
    useIpWithCertificate = true;
  }

  @Override
  protected void customizeMiniClusterBuilder(MiniYBClusterBuilder builder) {
    super.customizeMiniClusterBuilder(builder);
    builder.replicationFactor(1);
  }

  @Test
  public void testDisconnectWhilePausedAfterSync() throws Exception {
    restartWithFlags(Collections.emptyMap());
    assertDisconnectWhilePausedCancelsStatement(false, 0);
  }

  // More client bytes after the Sync than the readahead holds, so the FIN waits behind them.
  @Test
  public void testDisconnectWithFullReadaheadWhilePausedAfterSync() throws Exception {
    restartWithFlags(Collections.singletonMap("ysql_conn_mgr_readahead_buffer_size", "64"));
    assertDisconnectWhilePausedCancelsStatement(false, 4096);
  }

  // As above over TLS, with a 64 KB Query so that TLS records stay on the socket ahead of the FIN.
  @Test
  public void testDisconnectWithFullReadaheadWhilePausedAfterSyncWithSsl() throws Exception {
    Map<String, String> flags = new HashMap<>();
    flags.put("use_client_to_server_encryption", "true");
    flags.put("certs_for_client_dir", certsDir());
    flags.put("ysql_conn_mgr_readahead_buffer_size", "64");
    restartWithFlags(flags);
    assertDisconnectWhilePausedCancelsStatement(true, 65536);
  }

  // A client sends Parse/Bind/Execute for an INSERT and a COMMIT, then a Sync, and closes its
  // socket right away, without waiting for the reply. Conn mgr has read the batch before it sees
  // the FIN, so the batch must still run, as Postgres would run it: the INSERT must commit, and
  // the same backend must go back to the pool for the next client. A batch this small reaches the
  // backend whether conn mgr notices the disconnect before or after writing it, because the
  // cleanup flushes what is left; the poll waits for the write only to keep that flush from
  // blocking on a batch larger than the socket buffers, which this test does not cover. Only this
  // first batch is guaranteed: a batch pipelined after its Sync is dropped once conn mgr sees the
  // FIN, as Postgres does once client_connection_check_interval fires.
  //
  // The client must already have a server when it sends the batch, so it keeps a transaction
  // open from an earlier BEGIN. A client without a server loses a batch sent right before it
  // closes: conn mgr reads the EOF right after attaching a server and drops the client before
  // relaying the batch (https://github.com/yugabyte/yugabyte-db/issues/39291).
  @Test
  public void testInsertThenDisconnectWhilePausedAfterSync() throws Exception {
    restartWithFlags(Collections.emptyMap());
    try (WireConn conn = rawConnBuilder().connect()) {
      conn.createPipeline().query("CREATE TABLE paused_hangup_t (k int)").run();
    }

    long startMs;
    int pid;
    try (WireConn conn = rawConnBuilder().connect()) {
      pid = conn.createPipeline()
          .query("BEGIN")
          .query("SELECT pg_backend_pid()").label("pid")
          .run().intValue("pid");
      conn.createPipeline()
          .parse("INSERT INTO paused_hangup_t VALUES (1)").bind().execute()
          .parse("COMMIT").bind().execute()
          .sync()
          .sendWithoutReading();
      startMs = System.currentTimeMillis();
      conn.closeAbruptly();
    }

    try (WireConn conn = rawConnBuilder().connect()) {
      conn.createPipeline()
          .query("SELECT count(*) FROM paused_hangup_t").row("1")
          .query("SELECT pg_backend_pid()").row(String.valueOf(pid))
          .run();
    }
    assertNextClientGotBackendSoon(startMs, "right after an INSERT's Sync");
  }

  /**
   * A client sends Parse/Bind/Execute/Sync for a 60 s sleep, followed by a Query of tailBytes
   * characters when tailBytes is above 0, and goes away while conn mgr has it paused on the Sync:
   * once with a FIN and once with a RST. Each time, conn mgr must cancel the sleep and give the
   * backend to the next client within seconds, however much of the Query is still unread.
   *
   * The next client must get the backend that was running the sleep. Only a cancel ends the sleep
   * early and keeps its backend: one that conn mgr closed, or that died, is replaced by a new one.
   */
  private void assertDisconnectWhilePausedCancelsStatement(boolean ssl, int tailBytes)
      throws Exception {
    for (boolean reset : new boolean[] {false, true}) {
      long startMs;
      int pid;
      try (WireConn conn = connBuilder(ssl).connect()) {
        Pipeline pipeline = conn.createPipeline()
            .parse(SLEEP_SQL).bind().execute()
            .sync();
        if (tailBytes > 0) {
          pipeline.query("SELECT '" + String.join("", Collections.nCopies(tailBytes, "a")) + "'");
        }
        pipeline.sendWithoutReading();
        pid = waitForBackendRunning(SLEEP_SQL, ssl);
        // Over TLS, close() can block until conn mgr closes its side, so time from here.
        startMs = System.currentTimeMillis();
        if (reset) {
          conn.resetAbruptly();
        } else {
          conn.closeAbruptly();
        }
      }

      try (WireConn conn = connBuilder(ssl).connect()) {
        conn.createPipeline().query("SELECT pg_backend_pid()").row(String.valueOf(pid)).run();
      }
      assertNextClientGotBackendSoon(startMs, String.format(
          "with a %s while paused after its Sync, with a %d byte Query after the Sync",
          reset ? "RST" : "FIN", tailBytes));
    }
  }

  private WireConn.Builder connBuilder(boolean ssl) {
    WireConn.Builder builder = rawConnBuilder();
    return ssl ? builder.ssl() : builder;
  }

  /**
   * Waits until a backend is running sql and returns its pid. Asks Postgres directly: the pool's
   * only backend is the one running it.
   */
  private int waitForBackendRunning(String sql, boolean ssl) throws Exception {
    try (WireConn conn = connBuilder(ssl).endpoint(ConnectionEndpoint.POSTGRES).connect()) {
      long deadlineMs = System.currentTimeMillis() + 10000;
      while (true) {
        int pid = conn.createPipeline()
            .query("SELECT coalesce(min(pid), 0) FROM pg_stat_activity"
                + " WHERE state = 'active' AND query = '" + sql + "'")
            .label("pid")
            .run().intValue("pid");
        if (pid != 0) {
          return pid;
        }
        assertTrue("No backend is running " + sql, System.currentTimeMillis() < deadlineMs);
        Thread.sleep(100);
      }
    }
  }

  private void assertNextClientGotBackendSoon(long startMs, String how) {
    long elapsedMs = System.currentTimeMillis() - startMs;
    String msg = String.format(
        "The next client got the backend %d ms after a client closed its socket %s",
        elapsedMs, how);
    LOG.info(msg);
    assertLessThan(msg, elapsedMs, 20000L);
  }

  private void restartWithFlags(Map<String, String> extraTserverFlags) throws Exception {
    Map<String, String> flags = new HashMap<>(SINGLE_BACKEND_FLAGS);
    // How long the client's cleanup waits for the statement before cancelling it.
    flags.put("ysql_conn_mgr_wait_timeout_ms", "2000");
    flags.putAll(extraTserverFlags);
    restartClusterWithAdditionalFlags(Collections.emptyMap(), flags);
  }
}
