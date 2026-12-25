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

import java.io.BufferedReader;
import java.io.File;
import java.io.IOException;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.sql.Connection;
import java.sql.DriverManager;
import java.sql.Statement;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Properties;

import org.apache.commons.io.FileUtils;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.client.TestUtils;

/**
 * A throwaway stock PostgreSQL server to publish to a YugabyteDB subscriber: initdb into the
 * test's tmp dir, wal_level=logical, a free port, trust auth over TCP only.
 *
 * The binaries come from YB_SUBSCRIPTION_PG_BINDIR, else from the pg_ctl on PATH; bindir()
 * returns null when there is neither, and the caller skips.  Nothing is installed.
 */
public class PgSubscriptionPostgresPublisher {
  private static final Logger LOG = LoggerFactory.getLogger(PgSubscriptionPostgresPublisher.class);

  public static final String HOST = "127.0.0.1";
  public static final String USER = "postgres";

  private final File bindir;
  private final File dataDir;
  private final int port;
  private Thread shutdownHook;
  private boolean stopped;

  private PgSubscriptionPostgresPublisher(File bindir, File dataDir, int port) {
    this.bindir = bindir;
    this.dataDir = dataDir;
    this.port = port;
  }

  /** The directory holding initdb, pg_ctl and postgres, or null if there is none. */
  public static File bindir() {
    String env = System.getenv("YB_SUBSCRIPTION_PG_BINDIR");
    if (env != null && !env.isEmpty()) {
      File dir = new File(env);
      return hasServerBinaries(dir) ? dir : null;
    }
    String path = System.getenv("PATH");
    if (path == null) {
      return null;
    }
    for (String entry : path.split(File.pathSeparator)) {
      File dir = new File(entry);
      if (hasServerBinaries(dir) && !isYugabyte(dir)) {
        return dir;
      }
    }
    return null;
  }

  /** Whether dir has the two binaries start() runs. */
  private static boolean hasServerBinaries(File dir) {
    return new File(dir, "pg_ctl").canExecute() && new File(dir, "initdb").canExecute();
  }

  /** YugabyteDB's own postgres cannot run as a stand-alone server. */
  private static boolean isYugabyte(File dir) {
    try {
      return runForOutput(Arrays.asList(new File(dir, "postgres").getPath(), "--version"))
          .contains("-YB-");
    } catch (Exception e) {
      return true;
    }
  }

  /**
   * initdb and start a server.
   *
   * @param extraConf postgresql.conf lines on top of the logical replication settings
   */
  public static PgSubscriptionPostgresPublisher start(File bindir, List<String> extraConf)
      throws Exception {
    int port = TestUtils.findFreePort(HOST);
    File dataDir = new File(TestUtils.getBaseTmpDir(), "pg-publisher-" + port);
    FileUtils.deleteDirectory(dataDir);
    run(Arrays.asList(new File(bindir, "initdb").getPath(), "-D", dataDir.getPath(),
                      "-U", USER, "--auth=trust", "-E", "UTF8", "--no-locale", "--no-sync"));
    List<String> conf = new ArrayList<>(Arrays.asList(
        "listen_addresses = '" + HOST + "'",
        "port = " + port,
        // A Unix socket under TEST_TMPDIR can pass the 103-byte limit on macOS.
        "unix_socket_directories = ''",
        "wal_level = logical",
        "max_replication_slots = 20",
        "max_wal_senders = 20",
        "max_connections = 100",
        "fsync = off",
        "synchronous_commit = off",
        "full_page_writes = off"));
    conf.addAll(extraConf);
    Files.write(new File(dataDir, "postgresql.conf").toPath(),
                ("\n" + String.join("\n", conf) + "\n").getBytes(StandardCharsets.UTF_8),
                java.nio.file.StandardOpenOption.APPEND);
    PgSubscriptionPostgresPublisher server =
        new PgSubscriptionPostgresPublisher(bindir, dataDir, port);
    run(Arrays.asList(new File(bindir, "pg_ctl").getPath(), "-D", dataDir.getPath(),
                      "-l", new File(dataDir, "server.log").getPath(), "-w", "-t", "60",
                      "start"));
    // The server outlives the JVM unless stopped; @AfterClass does not run if the fork dies.
    Thread hook = new Thread(server::stop);
    Runtime.getRuntime().addShutdownHook(hook);
    server.shutdownHook = hook;
    LOG.info("Started a PostgreSQL publisher ({}) on {}:{}, data in {}", server.version(),
             HOST, port, dataDir);
    return server;
  }

  /** Stops the server and deletes its data, keeping server.log in the tmp dir. */
  public synchronized void stop() {
    if (stopped) {
      return;
    }
    stopped = true;
    if (shutdownHook != null && Thread.currentThread() != shutdownHook) {
      try {
        Runtime.getRuntime().removeShutdownHook(shutdownHook);
      } catch (IllegalStateException e) {
        // The JVM is already shutting down.
      }
    }
    try {
      run(Arrays.asList(new File(bindir, "pg_ctl").getPath(), "-D", dataDir.getPath(),
                        "-m", "immediate", "-w", "stop"));
    } catch (Exception e) {
      LOG.warn("Failed to stop the PostgreSQL publisher", e);
    }
    try {
      File log = new File(dataDir, "server.log");
      if (log.exists()) {
        FileUtils.copyFile(log, new File(dataDir.getPath() + ".log"));
      }
      FileUtils.deleteDirectory(dataDir);
    } catch (IOException e) {
      LOG.warn("Failed to delete " + dataDir, e);
    }
  }

  public int port() {
    return port;
  }

  public String version() throws Exception {
    try (Connection conn = connect("postgres")) {
      return BasePgSubscriptionApplyTest.scalar(conn, "SELECT version()");
    }
  }

  /** The libpq connection string the subscriber uses. */
  public String connstr(String database) {
    return String.format("host=%s port=%d dbname=%s user=%s", HOST, port, database, USER);
  }

  public Connection connect(String database) throws Exception {
    Properties props = new Properties();
    props.setProperty("user", USER);
    props.setProperty("load-balance", "false");
    return DriverManager.getConnection(
        String.format("jdbc:yugabytedb://%s:%d/%s", HOST, port, database), props);
  }

  /**
   * Drops and recreates database, first dropping its slots: a test leaves its slot behind when
   * it fails before the subscription is dropped.
   */
  public void recreateDatabase(String database) throws Exception {
    try (Connection conn = connect("postgres"); Statement stmt = conn.createStatement()) {
      long deadline = System.currentTimeMillis() + 30000;
      while (true) {
        stmt.execute("SELECT pg_terminate_backend(active_pid) FROM pg_replication_slots "
                     + "WHERE active_pid IS NOT NULL");
        try {
          stmt.execute("SELECT pg_drop_replication_slot(slot_name) FROM pg_replication_slots");
          break;
        } catch (Exception e) {
          if (System.currentTimeMillis() > deadline) {
            throw e;
          }
          Thread.sleep(200);
        }
      }
      stmt.execute("DROP DATABASE IF EXISTS " + database + " WITH (FORCE)");
      stmt.execute("CREATE DATABASE " + database);
    }
  }

  private static void run(List<String> cmd) throws Exception {
    runForOutput(cmd);
  }

  private static String runForOutput(List<String> cmd) throws Exception {
    Process p = new ProcessBuilder(cmd).redirectErrorStream(true).start();
    StringBuilder out = new StringBuilder();
    try (BufferedReader r = new BufferedReader(
             new InputStreamReader(p.getInputStream(), StandardCharsets.UTF_8))) {
      String line;
      while ((line = r.readLine()) != null) {
        out.append(line).append('\n');
      }
    }
    int rc = p.waitFor();
    if (rc != 0) {
      throw new IOException(String.join(" ", cmd) + " exited with " + rc + ":\n" + out);
    }
    return out.toString();
  }
}
