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

import static org.yb.AssertionWrappers.assertEquals;
import static org.yb.AssertionWrappers.assertFalse;
import static org.yb.AssertionWrappers.assertGreaterThan;
import static org.yb.AssertionWrappers.assertGreaterThanOrEqualTo;
import static org.yb.AssertionWrappers.assertLessThanOrEqualTo;
import static org.yb.AssertionWrappers.assertNotNull;
import static org.yb.AssertionWrappers.assertNull;
import static org.yb.AssertionWrappers.assertTrue;
import static org.yb.AssertionWrappers.fail;

import com.google.common.collect.ImmutableMap;
import com.yugabyte.jdbc.PgArray;
import com.yugabyte.util.PGobject;
import java.io.File;
import java.sql.Connection;
import java.sql.ResultSet;
import java.sql.SQLException;
import java.sql.Statement;
import java.sql.Timestamp;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.ListIterator;
import java.util.Map;
import java.util.Objects;
import java.util.Set;
import java.util.TreeMap;
import java.util.TreeSet;
import java.util.function.BiConsumer;
import java.util.function.Consumer;
import java.util.function.Function;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import java.util.stream.Collectors;
import org.apache.commons.io.FileUtils;
import org.apache.commons.io.LineIterator;
import org.apache.commons.lang3.StringUtils;
import org.apache.commons.lang3.tuple.Pair;
import org.junit.After;
import org.junit.Before;
import org.junit.Ignore;
import org.junit.Rule;
import org.junit.Test;
import org.junit.rules.TestName;
import org.junit.runner.RunWith;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.client.TestUtils;
import org.yb.minicluster.MiniYBClusterBuilder;
import org.yb.minicluster.MiniYBDaemon;
import org.yb.minicluster.YsqlSnapshotVersion;
import org.yb.util.BuildTypeUtil;
import org.yb.util.CatchingThread;
import org.yb.YBTestRunner;
import org.yb.util.SkipOnTSAN;

/**
 * For now, this test covers creation of system and shared system relations that should be created
 * indistinguishable from how initdb does it.
 * <p>
 * System relations are created as shared by specifying {@code TABLESPACE pg_global}, the result
 * being that they are accessible from every database. Implementation-wise, they are created in
 * "template1" DB and the YSQL metadata (stored in pg_xxx tables) is inserted across all DBs.
 * <p>
 * NOTE: Each test in this suite leaves garbage tables in system catalogs!
 */
@RunWith(value=YBTestRunner.class)
public class TestYsqlUpgrade extends BasePgSQLTest {
  @FunctionalInterface
  private interface TableInfoSqlFormatter {
    public String format(TableInfo ti);
  }

  @FunctionalInterface
  private interface ConvertedRowFetcher {
    // Ideally, args should be (String, TableInfo -> Object[]) but in Java that's too much
    // boilerplate

    List<Row> fetch(TableInfoSqlFormatter formatter, boolean replaceSysGeneratedOid)
        throws Exception;

    default public List<Row> fetch(TableInfoSqlFormatter formatter) throws Exception {
      return fetch(formatter, false /* replaceSysGeneratedOid */);
    }
  }

  private class TableInfo {
    public final String name;

    // OIDs, 0 means not known in advance or not applicable.
    private long oid;
    private long typeOid;
    private long arrayTypeOid;

    public final List<Pair<String, Long>> indexes;

    // To be used by rels for which arrayTypeOid is hardcoded (pg_type,
    // pg_attribute, pg_proc, and pg_class).
    public TableInfo(
        String name, long oid, long typeOid, long arrayTypeOid, List<Pair<String, Long>> indexes) {
      this.name = name;
      this.setOid(oid);
      this.setTypeOid(typeOid);
      this.setArrayTypeOid(arrayTypeOid);
      this.indexes = Collections.unmodifiableList(new ArrayList<>(indexes));
    }

    public TableInfo(String name, long oid, long typeOid, List<Pair<String, Long>> indexes) {
      this.name = name;
      this.setOid(oid);
      this.setTypeOid(typeOid);
      this.setArrayTypeOid(0L);
      this.indexes = Collections.unmodifiableList(new ArrayList<>(indexes));
    }

    public long getOid() {
      return oid;
    }

    public void setOid(long oid) {
      this.oid = oid;
    }

    public long getTypeOid() {
      return typeOid;
    }

    public void setTypeOid(long typeOid) {
      this.typeOid = typeOid;
    }

    public long getArrayTypeOid() {
      return arrayTypeOid;
    }

    public void setArrayTypeOid(long arrayTypeOid) {
      this.arrayTypeOid = arrayTypeOid;
    }
  }

  private class ViewInfo extends TableInfo {
    private long ruleOid = 0L;

    public ViewInfo(String name) {
      super(name, 0L, 0L, Collections.emptyList());
    }

    public long getRuleOid() {
      return ruleOid;
    }

    public void setRuleOid(long ruleOid) {
      this.ruleOid = ruleOid;
    }
  }

  /** A "snapshot" (sorted content) of pg_catalog. */
  private class SysCatalogSnapshot {
    /** We expect rows to be sorted according to Row default ordering. */
    public final Map<String, List<Row>> catalog;

    public SysCatalogSnapshot(Map<String, List<Row>> catalog) {
      this.catalog = new TreeMap<>(catalog);
    }

    // reltuples column is filtered out, so column index is one less than normal.
    static final int RELHASOIDS_COL_IDX = 33;

    // Used to ignore the collversion for some rows in pg_collation.
    public static final int COLLNAME_COL_IDX = 1;
    public static final int COLLVERSION_COL_IDX = 11;
  }

  private static final Logger LOG = LoggerFactory.getLogger(TestYsqlUpgrade.class);

  /**
   * Prefix which should be used for all shared tables created in this test. Used to filter out test
   * rels when computing system catalog checksum.
   */
  private static final String SHARED_ENTITY_PREFIX = "pg_yb_test_";

  private static final String CATALOG_VERSION_TABLE        = "pg_yb_catalog_version";
  private static final String MIGRATIONS_TABLE             = "pg_yb_migration";
  private static final String LOGICAL_CLIENT_VERSION_TABLE = "pg_yb_logical_client_version";
  private static final String INVALIDATION_MESSAGES_TABLE  = "pg_yb_invalidation_messages";

  /** Guaranteed to be greated than any real OID, needed for sorted entities to appear at the end */
  private static final long PLACEHOLDER_SYS_OID = 1234567890L;
  private static final long PLACEHOLDER_NORMAL_OID = PLACEHOLDER_SYS_OID - 1;

  /** Static in order to persist between tests. */
  private static int LAST_USED_SYS_OID = 9000;

  private static final int MASTER_REFRESH_TABLESPACE_INFO_SECS = 2;

  private static final int MASTER_LOAD_BALANCER_WAIT_TIME_MS   = 60 * 1000;

  private static final List<Map<String, String>> perTserverZonePlacementFlags = Arrays.asList(
      ImmutableMap.of(
          "placement_cloud", "cloud1",
          "placement_region", "region1",
          "placement_zone", "zone1"),
      ImmutableMap.of(
          "placement_cloud", "cloud2",
          "placement_region", "region2",
          "placement_zone", "zone2"),
      ImmutableMap.of(
          "placement_cloud", "cloud3",
          "placement_region", "region3",
          "placement_zone", "zone3"));

  /** Tests are performed on a fresh database. */
  private final String      customDbName = SHARED_ENTITY_PREFIX + "sys_tables_db";

  private ConnectionBuilder customDbCb;

  private ConnectionBuilder template1Cb;

  /** Since shared relations aren't cleared between tests, we can't reuse names. */
  private String sharedRelName;

  @Rule
  public TestName name = new TestName();

  @Before
  public void beforeTestYsqlUpgrade() throws Exception {
    sharedRelName = SHARED_ENTITY_PREFIX + "shared_" + Math.abs(name.getMethodName().hashCode());

    createDbConnections();

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE DATABASE " + customDbName);
    }
  }

  @After
  public void afterTestYsqlUpgrade() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      setSystemRelsModificationGuc(stmt, false);
    }
  }

  @Test
  public void creatingSystemRelsByNonSuperuser() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE ROLE non_su LOGIN PASSWORD 'pwd'");
    }

    try (Connection con = getConnectionBuilder().withUser("non_su").withPassword("pwd").connect();
         Statement stmt = con.createStatement()) {
      runInvalidQuery(stmt, "SET ysql_upgrade_mode TO true",
          "permission denied to set parameter");
      runInvalidQuery(stmt, "SET yb_test_system_catalogs_creation TO true",
          "permission denied to set parameter");

      runInvalidQuery(stmt,
          "CREATE TABLE pg_catalog.pg_yb_sys_fail(v int) WITH ("
              + "  table_oid = " + newSysOid()
              + ", row_type_oid = " + newSysOid()
              + ")",
          "permission denied for schema pg_catalog");

      runInvalidQuery(stmt,
          "CREATE TABLE pg_catalog." + SHARED_ENTITY_PREFIX + "shared_fail(v int) WITH ("
              + "  table_oid = " + newSysOid()
              + ", row_type_oid = " + newSysOid()
              + ") TABLESPACE pg_global",
          "permission denied for schema pg_catalog");
    }
  }

  @Test
  public void creatingSharedRelsCreatesThemEverywhere() throws Exception {
    // Since shared relations actually reside in template1, let's create one right there
    // for good measure.
    // Note that we don't change a connection, expecting existing connections to pick up
    // sys catalog changes.
    try (Connection conTpl = template1Cb.connect();
         Connection conUsr = customDbCb.connect();
         Statement stmtTpl = conTpl.createStatement();
         Statement stmtUsr = conUsr.createStatement()) {
      setSystemRelsModificationGuc(stmtTpl, true);

      long pkIndexOid = newSysOid();
      long relationOid = newSysOid();

      String createSharedRelSql = "CREATE TABLE pg_catalog." + sharedRelName + " ("
          + "  oid oid NOT NULL"
          + ", c1 int"
          + ", c2 timestamp with time zone NOT NULL"
          + ", c3 date CONSTRAINT " + sharedRelName + "_c3_idx UNIQUE"
          + "    WITH (table_oid = " + newSysOid() + ")"
          + ", CONSTRAINT " + sharedRelName + "_pk PRIMARY KEY (oid DESC)"
          + "    WITH (table_oid = " + pkIndexOid + ")"
          + ") WITH ("
          + "  table_oid = " + relationOid
          + ", row_type_oid = " + newSysOid()
          + ") TABLESPACE pg_global";
      LOG.info("Executing '{}'", createSharedRelSql);
      stmtTpl.execute(createSharedRelSql);
      LOG.info("Created shared relation {}", sharedRelName);

      // We expect template1 and user databases to be ABSOLUTELY identical.
      //
      // We exclude pg_amproc though. The reason for this is that, for template1,
      // returned regproc objects are (for some reason) not prefixed with pg_catalog schema name,
      // so we'd see a mismatch like "expected 'xxx', found 'pg_catalog.xxx'".
      // Since it's not relevant to the changes, excluding it seems fine.
      List<String> pgTables = getRowList(stmtTpl,
          "SELECT tablename FROM pg_tables"
              + " WHERE schemaname = 'pg_catalog' AND tablename != 'pg_amproc'")
                  .stream().map(row -> row.getString(0)).collect(Collectors.toList());

      assertTrue("Shared relation isn't found in information_schema!",
          pgTables.contains(sharedRelName));

      LOG.info("Checking whether {} system tables match each other", pgTables.size());
      for (String pgTable : pgTables) {
        List<Row> rowsTpl = getRowList(stmtTpl, "SELECT * FROM " + pgTable);
        List<Row> rowsUsr = getRowList(stmtUsr, "SELECT * FROM " + pgTable);
        Collections.sort(rowsTpl);
        Collections.sort(rowsUsr);
        assertRows("Mismatch found in table " + pgTable, rowsTpl, rowsUsr);
      }

      LOG.info("Checking if INSERT is propagated correctly");
      String ts1 = "2001-02-03 01:02:03";
      String ts2 = "2002-03-04";
      // write -> template1
      // read  <- user DB
      executeSystemTableDml(stmtTpl, String.format("INSERT INTO %s VALUES " +
          "(pg_nextoid(%d, 'oid', %d), 1, '%s', '%s')",
          sharedRelName, relationOid, pkIndexOid, ts1, ts2));
      assertQuery(stmtUsr, "SELECT c1, c2, c3 FROM " + sharedRelName,
          new Row(1, Timestamp.valueOf(ts1), new SimpleDateFormat("yyyy-MM-dd").parse(ts2)));

      assertAllOidsAreSysGenerated(stmtUsr, sharedRelName);
    }
  }

  /** Create a shared relation just like pg_database and verify they look the same. */
  @Test
  public void creatingSharedRelsIsLikeInitdb() throws Exception {
    TableInfo origTi = new TableInfo("pg_database", 1262L, 1248L,
        Arrays.asList(
            Pair.of("pg_database_datname_index", 2671L),
            Pair.of("pg_database_oid_index", 2672L)));

    TableInfo newTi = new TableInfo(SHARED_ENTITY_PREFIX + "database_2", newSysOid(), newSysOid(),
        Arrays.asList(
            Pair.of(SHARED_ENTITY_PREFIX + "database_2_datname_index", newSysOid()),
            Pair.of(SHARED_ENTITY_PREFIX + "database_2_oid_index", newSysOid())));

    try (Connection connB = customDbCb.connect();
         Statement stmtA = connection.createStatement();
         Statement stmtB = connB.createStatement()) {
      setSystemRelsModificationGuc(stmtA, true);

      String createRelSql = "CREATE TABLE pg_catalog." + newTi.name + " ("
          + "  oid            oid       NOT NULL"
          + ", datname        name      NOT NULL"
          + ", datdba         oid       NOT NULL"
          + ", encoding       integer   NOT NULL"
          + ", datlocprovider \"char\"  NOT NULL"
          + ", datistemplate  boolean   NOT NULL"
          + ", datallowconn   boolean   NOT NULL"
          + ", dathasloginevt boolean   NOT NULL"
          + ", datconnlimit   integer   NOT NULL"
          + ", datfrozenxid   xid       NOT NULL"
          + ", datminmxid     xid       NOT NULL"
          + ", dattablespace  oid       NOT NULL"
          + ", datcollate     text      NOT NULL COLLATE \"C\""
          + ", datctype       text      NOT NULL COLLATE \"C\""
          + ", datlocale      text COLLATE \"C\""
          + ", daticurules    text COLLATE \"C\""
          + ", datcollversion text COLLATE \"C\""
          + ", datacl         aclitem[]"
          + ", CONSTRAINT " + newTi.indexes.get(1).getLeft() + " PRIMARY KEY (oid ASC)"
          + "    WITH (table_oid = " + newTi.indexes.get(1).getRight() + ")"
          + ") WITH ("
          + "  table_oid = " + newTi.getOid()
          + ", row_type_oid = " + newTi.getTypeOid()
          + ") TABLESPACE pg_global";
      LOG.info("Executing '{}'", createRelSql);
      stmtA.execute(createRelSql);

      // Create pg_database_2_datname_index (don't do this inline for diversity).
      String createIndexSql = "CREATE UNIQUE INDEX " + newTi.indexes.get(0).getLeft()
          + " "
          + "ON pg_catalog." + newTi.name + " (datname) WITH ("
          + "  table_oid = " + newTi.indexes.get(0).getRight()
          + ") TABLESPACE pg_global";
      LOG.info("Executing '{}'", createIndexSql);
      stmtA.execute(createIndexSql);
      LOG.info("Created unique index {}", newTi.indexes.get(0).getLeft());

      assertTablesAreSimilar(origTi, newTi, stmtA, stmtB, true /* checkViewDefinition */);
    }
  }

  /** Create a system relation just like pg_class and verify they look the same. */
  @Test
  public void creatingSystemRelsIsLikeInitdb() throws Exception {
    TableInfo origTi = new TableInfo("pg_class", 1259L, 83L, 273L,
        Arrays.asList(
            Pair.of("pg_class_oid_index", 2662L),
            Pair.of("pg_class_relname_nsp_index", 2663L),
            Pair.of("pg_class_tblspc_relfilenode_index", 3455L)));

    TableInfo newTi = new TableInfo("pg_class_2", newSysOid(), newSysOid(),
        Arrays.asList(
            Pair.of("pg_class_2_oid_index", newSysOid()),
            Pair.of("pg_class_2_relname_nsp_index", newSysOid()),
            Pair.of("pg_class_2_tblspc_relfilenode_index", newSysOid())));

    try (Connection conn = customDbCb.connect();
         Statement stmtA = conn.createStatement();
         Statement stmtB = conn.createStatement()) {
      setSystemRelsModificationGuc(stmtA, true);

      String createRelSql = "CREATE TABLE pg_catalog." + newTi.name + " ("
          + "  oid                 oid       NOT NULL"
          + ", relname             name      NOT NULL"
          + ", relnamespace        oid       NOT NULL"
          + ", reltype             oid       NOT NULL"
          + ", reloftype           oid       NOT NULL"
          + ", relowner            oid       NOT NULL"
          + ", relam               oid       NOT NULL"
          + ", relfilenode         oid       NOT NULL"
          + ", reltablespace       oid       NOT NULL"
          + ", relpages            integer   NOT NULL"
          + ", reltuples           real      NOT NULL"
          + ", relallvisible       integer   NOT NULL"
          + ", relallfrozen        integer   NOT NULL"
          + ", reltoastrelid       oid       NOT NULL"
          + ", relhasindex         boolean   NOT NULL"
          + ", relisshared         boolean   NOT NULL"
          + ", relpersistence      \"char\"  NOT NULL"
          + ", relkind             \"char\"  NOT NULL"
          + ", relnatts            smallint  NOT NULL"
          + ", relchecks           smallint  NOT NULL"
          + ", relhasrules         boolean   NOT NULL"
          + ", relhastriggers      boolean   NOT NULL"
          + ", relhassubclass      boolean   NOT NULL"
          + ", relrowsecurity      boolean   NOT NULL"
          + ", relforcerowsecurity boolean   NOT NULL"
          + ", relispopulated      boolean   NOT NULL"
          + ", relreplident        \"char\"  NOT NULL"
          + ", relispartition      boolean   NOT NULL"
          + ", relrewrite          oid       NOT NULL"
          + ", relfrozenxid        xid       NOT NULL"
          + ", relminmxid          xid       NOT NULL"
          + ", relacl              aclitem[]"
          + ", reloptions          text[] COLLATE \"C\""
          + ", relpartbound        pg_node_tree COLLATE \"C\""
          + ", CONSTRAINT " + newTi.indexes.get(0).getLeft() + " PRIMARY KEY (oid ASC)"
          + "    WITH (table_oid = " + newTi.indexes.get(0).getRight() + ")"
          + ") WITH ("
          + "  table_oid = " + newTi.getOid()
          + ", row_type_oid = " + newTi.getTypeOid()
          + ")";
      LOG.info("Executing '{}'", createRelSql);
      stmtA.execute(createRelSql);

      {
        String createIndexSql = "CREATE UNIQUE INDEX " + newTi.indexes.get(1).getLeft() + " "
            + "ON pg_catalog." + newTi.name + " (relname ASC, relnamespace ASC) WITH ("
            + "  table_oid = " + newTi.indexes.get(1).getRight()
            + ")";
        LOG.info("Executing '{}'", createIndexSql);
        stmtA.execute(createIndexSql);
        LOG.info("Created unique index {}", newTi.indexes.get(1).getLeft());
      }

      {
        String createIndexSql = "CREATE INDEX " + newTi.indexes.get(2).getLeft() + " "
            + "ON pg_catalog." + newTi.name + " (reltablespace ASC, relfilenode ASC) WITH ("
            + "  table_oid = " + newTi.indexes.get(2).getRight()
            + ")";
        LOG.info("Executing '{}'", createIndexSql);
        stmtA.execute(createIndexSql);
        LOG.info("Created index {}", newTi.indexes.get(2).getLeft());
      }

      assertTablesAreSimilar(origTi, newTi, stmtA, stmtB, true /* checkViewDefinition */);
    }
  }

  @Test
  public void creatingSystemRelsDontFireTriggers() throws Exception {
    try (Connection conn = customDbCb.connect();
         Statement stmt = conn.createStatement()) {
      stmt.execute("CREATE TABLE evt_trig_table (id serial PRIMARY KEY, evt_trig_name text)");
      stmt.execute("CREATE OR REPLACE FUNCTION evt_trig_fn()"
          + "  RETURNS event_trigger AS $$"
          + "  BEGIN"
          + "    INSERT INTO evt_trig_table (evt_trig_name) VALUES (TG_EVENT);"
          + "  END;"
          + "  $$ LANGUAGE plpgsql");
      stmt.execute("CREATE EVENT TRIGGER evt_ddl_start"
          + " ON ddl_command_start EXECUTE PROCEDURE evt_trig_fn()");
      stmt.execute("CREATE EVENT TRIGGER evt_ddl_end"
          + " ON ddl_command_end EXECUTE PROCEDURE evt_trig_fn()");
      stmt.execute("CREATE EVENT TRIGGER evt_rewr"
          + " ON table_rewrite EXECUTE PROCEDURE evt_trig_fn()");
      stmt.execute("CREATE EVENT TRIGGER evt_drop"
          + " ON sql_drop EXECUTE PROCEDURE evt_trig_fn()");

      setSystemRelsModificationGuc(stmt, true);

      // Create a simple system relation.
      stmt.execute("CREATE TABLE pg_catalog.simple_system_table ("
          + "  id int"
          + ", CONSTRAINT simple_system_table_pk PRIMARY KEY (id ASC)"
          + "    WITH (table_oid = " + newSysOid() + ")"
          + ") WITH ("
          + "  table_oid = " + newSysOid()
          + ", row_type_oid = " + newSysOid()
          + ")");

      // Create a simple SHARED system relation.
      stmt.execute("CREATE TABLE pg_catalog." + sharedRelName + " ("
          + "  id int"
          + ", CONSTRAINT " + sharedRelName + "_pk PRIMARY KEY (id ASC)"
          + "    WITH (table_oid = " + newSysOid() + ")"
          + ") WITH ("
          + "  table_oid = " + newSysOid()
          + ", row_type_oid = " + newSysOid()
          + ") TABLESPACE pg_global");

      assertNoRows(stmt, "SELECT * FROM evt_trig_table");
    }
  }

  @SkipOnTSAN
  @Test
  public void creatingSystemRelsAfterFailure() throws Exception {
    try (Connection conn = customDbCb.connect();
         Statement stmt = conn.createStatement()) {
      setSystemRelsModificationGuc(stmt, true);

      String ddlSql = "CREATE TABLE pg_catalog.simple_system_table ("
          + "  id int"
          + ", CONSTRAINT simple_system_table_pk PRIMARY KEY (id ASC)"
          + "    WITH (table_oid = " + newSysOid() + ")"
          + ") WITH ("
          + "  table_oid = " + newSysOid()
          + ", row_type_oid = " + newSysOid()
          + ")";

      stmt.execute("SET yb_test_fail_next_ddl TO 1");
      runInvalidQuery(stmt, ddlSql, "Failed DDL operation as requested");

      // Letting CatalogManagerBgTasks do the cleanup.
      Thread.sleep(BuildTypeUtil.adjustTimeout(5000));
      stmt.execute(ddlSql);

      String selectSql = "SELECT * FROM simple_system_table";
      assertNoRows(stmt, selectSql);
      executeSystemTableDml(stmt, "INSERT INTO simple_system_table VALUES (2), (1), (3)");
      assertQuery(stmt, selectSql, new Row(1), new Row(2), new Row(3));
    }
  }

  @Test
  public void sharedRelsIndexesWork() throws Exception {
    try (Connection conTpl = template1Cb.connect();
         Connection conUsr = customDbCb.connect();
         Statement stmtTpl = conTpl.createStatement();
         Statement stmtUsr = conUsr.createStatement()) {
      setSystemRelsModificationGuc(stmtTpl, true);

      String createSharedRelSql = "CREATE TABLE pg_catalog." + sharedRelName + " ("
          + "  id int"
          + ", v int"
          + ", CONSTRAINT " + sharedRelName + "_pk PRIMARY KEY (id ASC)"
          + "    WITH (table_oid = " + newSysOid() + ")"
          + ") WITH ("
          + "  table_oid = " + newSysOid()
          + ", row_type_oid = " + newSysOid()
          + ") TABLESPACE pg_global";
      LOG.info("Executing '{}'", createSharedRelSql);
      stmtTpl.execute(createSharedRelSql);
      LOG.info("Created shared relation {}", sharedRelName);

      // Inserting some data before creating index.
      executeSystemTableDml(stmtTpl,
          String.format("INSERT INTO %s VALUES (1, 10), (2, 20), (3, 30)", sharedRelName));

      // Creating index.
      String sharedIndexName = sharedRelName + "_idx";
      String createSharedIndexSql = "CREATE INDEX " + sharedIndexName
          + " ON pg_catalog." + sharedRelName + " (v ASC)"
          + " WITH (table_oid = " + newSysOid() + ")";
      LOG.info("Executing '{}'", createSharedIndexSql);
      stmtTpl.execute(createSharedIndexSql);
      LOG.info("Created shared index {}", sharedIndexName);

      // Create index concurrently is not supported for system catalog.
      String sharedIndexNameConcurrently = sharedIndexName + "_concurrently";
      String createConcurrentIndexSql = "CREATE INDEX CONCURRENTLY " + sharedIndexNameConcurrently
          + " ON pg_catalog." + sharedRelName + " (v ASC)"
          + " WITH (table_oid = " + newSysOid() + ")";
      runInvalidQuery(stmtTpl, createConcurrentIndexSql,
          "CREATE INDEX CONCURRENTLY is currently not supported for system catalog");

      // Checking index flags.
      String indexFlagsSql = "SELECT indislive, indisready, indisvalid FROM pg_index"
          + " WHERE indexrelid = '" + sharedIndexName + "'::regclass";
      assertQuery(stmtTpl, indexFlagsSql, new Row(true, true, true));
      assertQuery(stmtUsr, indexFlagsSql, new Row(true, true, true));

      // Checking if the index is shared.
      String isSharedSql = "SELECT relisshared FROM pg_class"
          + " WHERE relname = '" + sharedIndexName + "'";
      assertQuery(stmtUsr, isSharedSql, new Row(true));
      assertQuery(stmtTpl, isSharedSql, new Row(true));

      String query = "SELECT v FROM " + sharedRelName + " WHERE v > 15";
      assertTrue(isIndexOnlyScan(stmtUsr, query, sharedIndexName));
      assertQuery(stmtUsr, query,
          new Row(20),
          new Row(30));
      assertTrue(isIndexOnlyScan(stmtTpl, query, sharedIndexName));
      assertQuery(stmtTpl, query,
          new Row(20),
          new Row(30));

      // Another insert after index is in place already.
      // This time we write into user DB and read from template1.
      setSystemRelsModificationGuc(stmtUsr, true);
      executeSystemTableDml(stmtUsr, String.format("INSERT INTO %s VALUES (4, 40)", sharedRelName));
      assertTrue(isIndexOnlyScan(stmtUsr, query, sharedIndexName));
      assertQuery(stmtUsr, query,
          new Row(20),
          new Row(30),
          new Row(40));
      assertTrue(isIndexOnlyScan(stmtTpl, query, sharedIndexName));
      assertQuery(stmtTpl, query,
          new Row(20),
          new Row(30),
          new Row(40));
    }
  }

  /** Create a system view just like pg_stats and verify they look the same. */
  @Test
  public void creatingSystemViewsIsLikeInitdb() throws Exception {
    ViewInfo origTi = new ViewInfo("pg_stats");

    ViewInfo newTi = new ViewInfo("pg_stats_2");

    try (Connection conn = customDbCb.connect();
         Statement stmtA = conn.createStatement();
         Statement stmtB = conn.createStatement()) {
      setSystemRelsModificationGuc(stmtA, true);

      String createViewSql = "CREATE VIEW pg_catalog." + newTi.name + " WITH ("
          + "  security_barrier = true"
          + ", use_initdb_acl = true"
          + ") AS"
          + " SELECT"
          + "     nspname AS schemaname,"
          + "     relname AS tablename,"
          + "     attrelid AS tableid,"
          + "     attname AS attname,"
          + "     attnum,"
          + "     stainherit AS inherited,"
          + "     stanullfrac AS null_frac,"
          + "     stawidth AS avg_width,"
          + "     stadistinct AS n_distinct,"
          + "     CASE"
          + "         WHEN stakind1 = 1 THEN stavalues1"
          + "         WHEN stakind2 = 1 THEN stavalues2"
          + "         WHEN stakind3 = 1 THEN stavalues3"
          + "         WHEN stakind4 = 1 THEN stavalues4"
          + "         WHEN stakind5 = 1 THEN stavalues5"
          + "     END AS most_common_vals,"
          + "     CASE"
          + "         WHEN stakind1 = 1 THEN stanumbers1"
          + "         WHEN stakind2 = 1 THEN stanumbers2"
          + "         WHEN stakind3 = 1 THEN stanumbers3"
          + "         WHEN stakind4 = 1 THEN stanumbers4"
          + "         WHEN stakind5 = 1 THEN stanumbers5"
          + "     END AS most_common_freqs,"
          + "     CASE"
          + "         WHEN stakind1 = 2 THEN stavalues1"
          + "         WHEN stakind2 = 2 THEN stavalues2"
          + "         WHEN stakind3 = 2 THEN stavalues3"
          + "         WHEN stakind4 = 2 THEN stavalues4"
          + "         WHEN stakind5 = 2 THEN stavalues5"
          + "     END AS histogram_bounds,"
          + "     CASE"
          + "         WHEN stakind1 = 3 THEN stanumbers1[1]"
          + "         WHEN stakind2 = 3 THEN stanumbers2[1]"
          + "         WHEN stakind3 = 3 THEN stanumbers3[1]"
          + "         WHEN stakind4 = 3 THEN stanumbers4[1]"
          + "         WHEN stakind5 = 3 THEN stanumbers5[1]"
          + "     END AS correlation,"
          + "     CASE"
          + "         WHEN stakind1 = 4 THEN stavalues1"
          + "         WHEN stakind2 = 4 THEN stavalues2"
          + "         WHEN stakind3 = 4 THEN stavalues3"
          + "         WHEN stakind4 = 4 THEN stavalues4"
          + "         WHEN stakind5 = 4 THEN stavalues5"
          + "     END AS most_common_elems,"
          + "     CASE"
          + "         WHEN stakind1 = 4 THEN stanumbers1"
          + "         WHEN stakind2 = 4 THEN stanumbers2"
          + "         WHEN stakind3 = 4 THEN stanumbers3"
          + "         WHEN stakind4 = 4 THEN stanumbers4"
          + "         WHEN stakind5 = 4 THEN stanumbers5"
          + "     END AS most_common_elem_freqs,"
          + "     CASE"
          + "         WHEN stakind1 = 5 THEN stanumbers1"
          + "         WHEN stakind2 = 5 THEN stanumbers2"
          + "         WHEN stakind3 = 5 THEN stanumbers3"
          + "         WHEN stakind4 = 5 THEN stanumbers4"
          + "         WHEN stakind5 = 5 THEN stanumbers5"
          + "     END AS elem_count_histogram,"
          + "     CASE"
          + "         WHEN stakind1 = 6 THEN stavalues1"
          + "         WHEN stakind2 = 6 THEN stavalues2"
          + "         WHEN stakind3 = 6 THEN stavalues3"
          + "         WHEN stakind4 = 6 THEN stavalues4"
          + "         WHEN stakind5 = 6 THEN stavalues5"
          + "     END AS range_length_histogram,"
          + "     CASE"
          + "         WHEN stakind1 = 6 THEN stanumbers1[1]"
          + "         WHEN stakind2 = 6 THEN stanumbers2[1]"
          + "         WHEN stakind3 = 6 THEN stanumbers3[1]"
          + "         WHEN stakind4 = 6 THEN stanumbers4[1]"
          + "         WHEN stakind5 = 6 THEN stanumbers5[1]"
          + "     END AS range_empty_frac,"
          + "     CASE"
          + "         WHEN stakind1 = 7 THEN stavalues1"
          + "         WHEN stakind2 = 7 THEN stavalues2"
          + "         WHEN stakind3 = 7 THEN stavalues3"
          + "         WHEN stakind4 = 7 THEN stavalues4"
          + "         WHEN stakind5 = 7 THEN stavalues5"
          + "     END AS range_bounds_histogram"
          + " FROM pg_statistic s JOIN pg_class c ON (c.oid = s.starelid)"
          + "      JOIN pg_attribute a ON (c.oid = attrelid AND attnum = s.staattnum)"
          + "      LEFT JOIN pg_namespace n ON (n.oid = c.relnamespace)"
          + " WHERE NOT attisdropped"
          + " AND has_column_privilege(c.oid, a.attnum, 'select')"
          + " AND (c.relrowsecurity = false OR NOT row_security_active(c.oid));";

      LOG.info("Executing '{}'", createViewSql);
      stmtA.execute(createViewSql);

      assertTablesAreSimilar(origTi, newTi, stmtA, stmtB, true /* checkViewDefinition */);
    }
  }

  /**
   * CREATE OR REPLACE VIEW should filter out upgrade-specific reloptions on both CREATE and REPLACE
   * paths.
   */
  @Test
  public void viewReloptionsAreFilteredOnReplace() throws Exception {
    String viewName = "replaceable_system_view";

    try (Connection conn = customDbCb.connect();
         Statement stmt = conn.createStatement()) {
      setSystemRelsModificationGuc(stmt, true);

      String createViewSql = "CREATE OR REPLACE VIEW pg_catalog." + viewName + " WITH ("
          + "  security_barrier = true"
          + ", use_initdb_acl = true"
          + ") AS SELECT 1";

      String getReloptionsSql = "SELECT reloptions FROM pg_class"
          + " WHERE oid = 'pg_catalog." + viewName + "'::regclass";

      // CREATE part.
      LOG.info("Executing '{}'", createViewSql);
      stmt.execute(createViewSql);

      assertQuery(stmt, getReloptionsSql,
          new Row(Arrays.asList("security_barrier=true")));

      // REPLACE part.
      LOG.info("Executing '{}' again", createViewSql);
      stmt.execute(createViewSql);

      assertQuery(stmt, getReloptionsSql,
          new Row(Arrays.asList("security_barrier=true")));
    }
  }

  /**
   * When view is queried for the first time, it's definition is cached in various caches.
   * <p>
   * When this view is replaced, those caches should be properly updated across every connection.
   */
  @Test
  public void replacingViewKeepsCacheConsistent() throws Exception {
    try (Connection conn1 = customDbCb.connect();
         Connection conn2 = customDbCb.connect();
         Connection conn3 = customDbCb.withTServer(1).connect();
         Statement stmt1 = conn1.createStatement();
         Statement stmt2 = conn2.createStatement();
         Statement stmt3 = conn2.createStatement()) {
      setSystemRelsModificationGuc(stmt1, true);

      String createViewSqlPat =
          "CREATE OR REPLACE VIEW pg_catalog.test_view_to_change"
              + " WITH (use_initdb_acl = true)"
              + " AS %s";
      String selectFromViewSql =
          "SELECT * FROM test_view_to_change";

      stmt1.execute(String.format(createViewSqlPat, "SELECT 10 AS a"));

      // Wait for the new catalog version to propagate. Otherwise the
      // next SELECT queries will not see the newly created system view
      // 'test_view_to_change' because YSQL allows negative caching
      // for system tables or system views.
      waitForTServerHeartbeat();

      assertQuery(stmt1, selectFromViewSql, new Row(10));
      assertQuery(stmt2, selectFromViewSql, new Row(10));
      assertQuery(stmt3, selectFromViewSql, new Row(10));

      stmt1.execute(String.format(createViewSqlPat, "SELECT 20 AS a, 30 as b"));

      // Wait for the new catalog version to propagate.
      waitForTServerHeartbeat();

      assertQuery(stmt1, selectFromViewSql, new Row(20, 30));
      assertQuery(stmt2, selectFromViewSql, new Row(20, 30));
      assertQuery(stmt3, selectFromViewSql, new Row(20, 30));
    }
  }

  /**
   * Creating a shared relation inserts its array type, with an auto-assigned OID, into every
   * database. A backend of another database that has already assigned OIDs in upgrade mode must
   * not assign that OID again.
   */
  @Test
  public void sharedRelOidIsNotReusedByOtherDb() throws Exception {
    String otherDbName = SHARED_ENTITY_PREFIX + "sys_tables_db2";
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE DATABASE " + otherDbName);
    }
    try (Connection conOther = getConnectionBuilder().withDatabase(otherDbName).connect();
         Connection conUsr = customDbCb.connect();
         Statement stmtOther = conOther.createStatement();
         Statement stmtUsr = conUsr.createStatement()) {
      setSystemRelsModificationGuc(stmtOther, true);
      setSystemRelsModificationGuc(stmtUsr, true);

      String createViewSqlPat = "CREATE VIEW pg_catalog.%s"
          + " WITH (use_initdb_acl = true) AS SELECT 1 AS x";

      // Assign the same OIDs in both databases, as a migration does.
      stmtOther.execute(String.format(createViewSqlPat, "test_oid_view_1"));
      stmtUsr.execute(String.format(createViewSqlPat, "test_oid_view_1"));

      // The array type gets the next OID, in every database.
      stmtOther.execute("CREATE TABLE pg_catalog." + sharedRelName + " (v int) WITH ("
          + "  table_oid = " + newSysOid()
          + ", row_type_oid = " + newSysOid()
          + ") TABLESPACE pg_global");

      stmtUsr.execute(String.format(createViewSqlPat, "test_oid_view_2"));

      assertNoRows(stmtUsr, "WITH o AS ("
          + " SELECT oid FROM pg_class UNION ALL"
          + " SELECT oid FROM pg_type UNION ALL"
          + " SELECT oid FROM pg_rewrite)"
          + " SELECT oid FROM o GROUP BY oid HAVING count(*) > 1");
    }
  }

  /**
   * Creating a shared relation inserts its array type and constraints, with OIDs that template1
   * assigns, into every database. A database whose system OIDs are ahead of template1's, because a
   * migration that acts only in some databases assigned OIDs there, must not end up with two
   * objects with the same OID.
   */
  @Test
  public void sharedRelOidIsFreeInEveryDb() throws Exception {
    recreateWithYsqlVersion(YsqlSnapshotVersion.OLDEST);
    createDbConnections();
    // The old snapshot has no yb_system, so the bootstrap's CREATE DATABASE runs here. Let it
    // finish before this test's CREATE DATABASE and the migrations.
    waitForListenNotifyBootstrap();
    String dbName = SHARED_ENTITY_PREFIX + "ahead_db";
    try (Connection conn = template1Cb.connect(); Statement stmt = conn.createStatement()) {
      stmt.execute("CREATE DATABASE " + dbName);
    }
    // Move the database's system OIDs ahead of template1's, as ALTER EXTENSION pg_hint_plan UPDATE
    // in V82 does in the databases that have pg_hint_plan.
    try (Connection conn = getConnectionBuilder().withDatabase(dbName).connect();
         Statement stmt = conn.createStatement()) {
      setSystemRelsModificationGuc(stmt, true);
      stmt.execute("CREATE VIEW pg_catalog.test_oid_ahead_view"
          + " WITH (use_initdb_acl = true) AS SELECT 1 AS x");
      // Make V111, which comes after V109, assign an OID in the database: its ALTER EXTENSION
      // pg_partman UPDATE recreates a procedure that the database lacks. pg_partman needs a
      // function that V111 adds, so add it first.
      stmt.execute("CREATE FUNCTION pg_catalog.yb_pg_partman_check_native_txn_ddl_and_locks()"
          + " RETURNS boolean LANGUAGE internal"
          + " AS 'yb_pg_partman_check_native_txn_ddl_and_locks'");
      stmt.execute("CREATE EXTENSION pg_partman");
      String proc = "run_analyze(boolean, boolean, text)";
      stmt.execute("ALTER EXTENSION pg_partman DROP PROCEDURE " + proc);
      stmt.execute("DROP PROCEDURE " + proc);
      setAllowNonDdlTxnsGuc(stmt, true);
      stmt.execute("UPDATE pg_extension SET extversion = '4.7.4' WHERE extname = 'pg_partman'");
    }

    // The migrations include V109, which creates a shared relation with an array type and a
    // primary key constraint, and V111.
    runMigrations(false /* useSingleConnection */);

    for (String db : Arrays.asList("template1", dbName)) {
      try (Connection conn = getConnectionBuilder().withDatabase(db).connect();
           Statement stmt = conn.createStatement()) {
        // List each duplicate OID with the objects that share it, as catalog:name. Every view's
        // rule is named _RETURN, so name a rule's relation too.
        List<Row> duplicates = getRowList(stmt, "WITH o AS ("
            + " SELECT 'pg_class' cat, oid, relname::text nm FROM pg_class UNION ALL"
            + " SELECT 'pg_type', oid, typname::text FROM pg_type UNION ALL"
            + " SELECT 'pg_proc', oid, proname::text FROM pg_proc UNION ALL"
            + " SELECT 'pg_constraint', oid, conname::text FROM pg_constraint UNION ALL"
            + " SELECT 'pg_rewrite', oid, rulename || ' on ' || ev_class::regclass"
            + " FROM pg_rewrite)"
            + " SELECT oid, string_agg(cat || ':' || nm, ', ' ORDER BY cat) FROM o"
            + " GROUP BY oid HAVING count(*) > 1 ORDER BY oid");
        assertRows("Duplicate OIDs in " + db, Collections.emptyList(), duplicates);
      }
    }
  }

  /**
   * V116 updates citext from upstream 1.8, which has no lsm operator class, to 1.8-yb-1.0. Without
   * that class, the type cache resolves citext to lsm text_ops, so sorting and DISTINCT compare
   * case-sensitively.
   */
  @Test
  public void citextMigrationAddsLsmOpclass() throws Exception {
    recreateWithYsqlVersion(YsqlSnapshotVersion.OLDEST);
    createDbConnections();
    waitForListenNotifyBootstrap();
    String dbName = SHARED_ENTITY_PREFIX + "citext_db";
    try (Connection conn = template1Cb.connect(); Statement stmt = conn.createStatement()) {
      stmt.execute("CREATE DATABASE " + dbName);
    }
    String distinctSql = "SELECT count(DISTINCT x)::int FROM unnest('{b,A,a,B}'::citext[]) x";
    String lsmOpclassSql = "SELECT c.opcname FROM pg_opclass c JOIN pg_am a ON a.oid = c.opcmethod"
        + " WHERE a.amname = 'lsm' AND c.opcintype = 'citext'::regtype AND c.opcdefault";

    // Upstream 1.8 cannot be installed, so turn 1.8-yb-1.0 into it.
    try (Connection conn = getConnectionBuilder().withDatabase(dbName).connect();
         Statement stmt = conn.createStatement()) {
      stmt.execute("CREATE EXTENSION citext");
      stmt.execute("ALTER EXTENSION citext DROP OPERATOR CLASS citext_ops USING lsm");
      stmt.execute("ALTER EXTENSION citext DROP OPERATOR FAMILY citext_ops USING lsm");
      stmt.execute("DROP OPERATOR FAMILY citext_ops USING lsm");
      setSystemRelsModificationGuc(stmt, true);
      setAllowNonDdlTxnsGuc(stmt, true);
      stmt.execute("UPDATE pg_extension SET extversion = '1.8' WHERE extname = 'citext'");
    }
    try (Connection conn = getConnectionBuilder().withDatabase(dbName).connect();
         Statement stmt = conn.createStatement()) {
      assertNoRows(stmt, lsmOpclassSql);
      assertQuery(stmt, distinctSql, new Row(4));
    }

    runMigrations(false /* useSingleConnection */);

    try (Connection conn = getConnectionBuilder().withDatabase(dbName).connect();
         Statement stmt = conn.createStatement()) {
      assertQuery(stmt, "SELECT extversion FROM pg_extension WHERE extname = 'citext'",
          new Row("1.8-yb-1.0"));
      assertQuery(stmt, lsmOpclassSql, new Row("citext_ops"));
      assertQuery(stmt, distinctSql, new Row(2));
    }
  }

  /**
   * V117 sets the yb_xcluster_ddl_replication extension's event triggers to ENABLE ALWAYS in
   * databases where the extension was installed before its script did that, and leaves other event
   * triggers alone.
   */
  @Test
  public void xClusterDdlReplicationTriggersMigratedToAlways() throws Exception {
    recreateWithYsqlVersion(YsqlSnapshotVersion.OLDEST);
    createDbConnections();
    waitForListenNotifyBootstrap();
    String dbName = SHARED_ENTITY_PREFIX + "xcluster_ddl_db";
    try (Connection conn = template1Cb.connect(); Statement stmt = conn.createStatement()) {
      stmt.execute("CREATE DATABASE " + dbName);
    }
    String extTriggersSql = "SELECT e.evtname, e.evtenabled FROM pg_event_trigger e"
        + " JOIN pg_depend d ON d.classid = 'pg_event_trigger'::regclass AND d.objid = e.oid"
        + " AND d.deptype = 'e'"
        + " JOIN pg_extension x ON x.oid = d.refobjid"
        + " WHERE x.extname = 'yb_xcluster_ddl_replication' ORDER BY e.evtname";
    String userTriggerSql =
        "SELECT evtenabled FROM pg_event_trigger WHERE evtname = 'user_ddl_start_trigger'";

    List<String> extTriggerNames;
    try (Connection conn = getConnectionBuilder().withDatabase(dbName).connect();
         Statement stmt = conn.createStatement()) {
      stmt.execute("CREATE EXTENSION yb_xcluster_ddl_replication");
      extTriggerNames = getRowList(stmt, extTriggersSql)
          .stream().map(row -> row.getString(0)).collect(Collectors.toList());
      assertEquals(6, extTriggerNames.size());
      // Turn the current install into an older one, whose triggers have the default setting.
      for (String name : extTriggerNames) {
        stmt.execute("ALTER EVENT TRIGGER " + name + " ENABLE");
      }
      stmt.execute("CREATE FUNCTION user_ddl_start() RETURNS event_trigger"
          + " LANGUAGE plpgsql AS $$ BEGIN END $$");
      stmt.execute("CREATE EVENT TRIGGER user_ddl_start_trigger ON ddl_command_start"
          + " EXECUTE FUNCTION user_ddl_start()");
    }
    try (Connection conn = getConnectionBuilder().withDatabase(dbName).connect();
         Statement stmt = conn.createStatement()) {
      assertRows(
          extTriggerNames.stream().map(name -> new Row(name, "O")).collect(Collectors.toList()),
          getRowList(stmt, extTriggersSql));
    }

    runMigrations(false /* useSingleConnection */);

    try (Connection conn = getConnectionBuilder().withDatabase(dbName).connect();
         Statement stmt = conn.createStatement()) {
      assertRows(
          extTriggerNames.stream().map(name -> new Row(name, "A")).collect(Collectors.toList()),
          getRowList(stmt, extTriggersSql));
      assertQuery(stmt, userTriggerSql, new Row("O"));
    }
  }

  @Test
  public void insertOnConflictWithOidsWorks() throws Exception {
    try (Connection conn = customDbCb.connect();
         Statement stmt = conn.createStatement()) {
      setSystemRelsModificationGuc(stmt, true);

      String commonCreateSqlPattern = "CREATE TABLE pg_catalog.%s ("
          + "  oid oid NOT NULL"
          + ", v1 int  NOT NULL"
          + ", v2 text NOT NULL"
          + ", CONSTRAINT %s_pk PRIMARY KEY (oid ASC)"
          + "    WITH (table_oid = %d)"
          + ") WITH ("
          + "  table_oid = %d"
          + ", row_type_oid = %d"
          + ")";

      Map<String, Long> tableOidMap = new HashMap<>();
      Map<String, Long> indexOidMap = new HashMap<>();
      String nonSharedRelName = "pg_yb_nonshared_insert";

      {
        long indexOid = newSysOid();
        indexOidMap.put(sharedRelName, indexOid);
        long tableOid = newSysOid();
        tableOidMap.put(sharedRelName, tableOid);
        String createSharedRelSql = String.format(commonCreateSqlPattern,
            sharedRelName, sharedRelName, indexOid, tableOid, newSysOid()) +
            " TABLESPACE pg_global";
        LOG.info("Executing '{}'", createSharedRelSql);
        stmt.execute(createSharedRelSql);
      }

      {
        long indexOid = newSysOid();
        indexOidMap.put(nonSharedRelName, indexOid);
        long tableOid = newSysOid();
        tableOidMap.put(nonSharedRelName, tableOid);
        String createNonSharedRelSql = String.format(commonCreateSqlPattern,
            nonSharedRelName, nonSharedRelName, indexOid, tableOid, newSysOid());
        LOG.info("Executing '{}'", createNonSharedRelSql);
        stmt.execute(createNonSharedRelSql);
      }

      for (String tableName : Arrays.asList(nonSharedRelName, sharedRelName)) {
        String selectSql = "SELECT * FROM " + tableName;

        assertNoRows(stmt, selectSql);

        // Insert something.
        executeSystemTableDml(stmt,
            "INSERT INTO " + tableName + " (oid, v1, v2) VALUES (123, 111, 't1')");
        assertQuery(stmt, selectSql,
            new Row(123, 111, "t1"));

        // Insert something conflicting, with and without ON CONFLICT DO NOTHING.
        String conflictingInsertSql = "INSERT INTO " + tableName + " (oid, v1, v2)"
            + " VALUES (123, -1, 'Nope')";
        runInvalidSystemQuery(stmt, conflictingInsertSql,
            "duplicate key value violates unique constraint \"" + tableName + "_pk\"");
        runInvalidSystemQuery(stmt, conflictingInsertSql
            + " ON CONFLICT (oid) DO UPDATE SET v2 = 'No!'",
            "only ON CONFLICT DO NOTHING can be used in YSQL upgrade");
        stmt.execute(conflictingInsertSql + " ON CONFLICT DO NOTHING");
        assertQuery(stmt, selectSql,
            new Row(123, 111, "t1"));

        // Insert non-conflicting row with ON CONFLICT DO NOTHING.
        executeSystemTableDml(stmt, "INSERT INTO " + tableName + " (oid, v1, v2)"
            + " VALUES (234, 222, 't2') ON CONFLICT DO NOTHING");
        assertQuery(stmt, selectSql,
            new Row(123, 111, "t1"),
            new Row(234, 222, "t2"));

        executeSystemTableDml(stmt, "DELETE FROM " + tableName);
        assertNoRows(stmt, selectSql);

        // Insert without explicit oid value.
        long tableOid = tableOidMap.get(tableName);
        long indexOid = indexOidMap.get(tableName);
        executeSystemTableDml(stmt, String.format("INSERT INTO " + tableName +
            " VALUES (pg_nextoid(%d, 'oid', %d), 333, 't3')", tableOid, indexOid));
        assertQuery(stmt, "SELECT v1, v2 FROM " + tableName + " ORDER BY oid",
            new Row(333, "t3"));
        assertAllOidsAreSysGenerated(stmt, tableName);
      }
    }
  }

  /**
   * Tests that basic DML operations on system tables also update Postgres system caches.
   * <p>
   * This test is not limited to YSQL upgrade.
   */
  @Test
  public void dmlsUpdatePgCache() throws Exception {
    // (DB-13032) This test touches system tables, so enable stickiness for
    // superuser connections when Connection Manager is enabled.
    if (isTestRunningWithConnectionManager()) {
      enableStickySuperuserConnsAndRestartCluster();
      beforeTestYsqlUpgrade();
    }
    // Querying pg_sequence_parameters involves pg_sequence cache lookup, not an actual table scan.
    // Let's use this fact to make sure INSERT, UPDATE and DELETE properly update this cache.
    try (Connection conn = customDbCb.connect();
         Statement stmt = conn.createStatement()) {
      setAllowNonDdlTxnsGuc(stmt, true);

      String getCachedIncrementSql =
          "SELECT increment FROM pg_sequence_parameters('my_seq'::regclass)";

      stmt.execute("CREATE SEQUENCE my_seq INCREMENT BY 1");
      assertOneRow(stmt, getCachedIncrementSql, 1);

      // Single-row UPDATE
      stmt.execute("UPDATE pg_sequence SET seqincrement = 20 WHERE seqrelid = 'my_seq'::regclass");
      assertOneRow(stmt, getCachedIncrementSql, 20);

      // Mutli-row UPDATE
      stmt.execute("UPDATE pg_sequence SET seqincrement = 21");
      assertOneRow(stmt, getCachedIncrementSql, 21);

      // Single-row DELETE
      stmt.execute("DELETE FROM pg_sequence WHERE seqrelid = 'my_seq'::regclass");
      runInvalidQuery(stmt, getCachedIncrementSql, "cache lookup failed for sequence");

      // INSERT
      stmt.execute("INSERT INTO pg_sequence VALUES "
          + "('my_seq'::regclass, 'bigint'::regtype, 1, 30, 9223372036854775807, 1, 1, false)");
      assertOneRow(stmt, getCachedIncrementSql, 30);

      // Multi-row DELETE
      stmt.execute("DELETE FROM pg_sequence");
      runInvalidQuery(stmt, getCachedIncrementSql, "cache lookup failed for sequence");
    }
  }

  /**
   * Clear applied migrations table, re-run migrations and expect nothing to change from reapplying
   * migrations.
   */
  @SkipOnTSAN
  @Test
  public void upgradeIsIdempotent() throws Exception {
    recreateWithYsqlVersion(YsqlSnapshotVersion.OLDEST);
    createDbConnections();
    // yb_system must be in both compared snapshots.
    waitForListenNotifyBootstrap();

    upgradeCheckingIdempotency(false /* useSingleConnection */);
  }

  /**
   * Clear applied migrations table, re-run migrations and expect nothing to change from reapplying
   * migrations.
   * <p>
   * Single-connection variant of {@code upgradeIsIdempotent} test, also ensures there's never too
   * many connections opened.
   */
  @SkipOnTSAN
  @Test
  public void upgradeIsIdempotentSingleConn() throws Exception {
    MiniYBDaemon tserver = (MiniYBDaemon) miniCluster.getTabletServers().values().toArray()[0];
    String value = tserver.getFlag("ysql_enable_auto_analyze");
    LOG.info("ysql_enable_auto_analyze has value {}", value);
    boolean auto_analyze_enabled = value.equals("true");

    recreateWithYsqlVersion(YsqlSnapshotVersion.OLDEST);
    createDbConnections();
    // yb_system must be in both compared snapshots, and the bootstrap's backend must not be counted
    // as an upgrade connection.
    waitForListenNotifyBootstrap();

    // Ensures there's never more that one connection opened by an upgrade.
    CatchingThread connCounter = new CatchingThread("Connection counter", () -> {
      assertEquals(3, miniCluster.getNumTServers());

      String countOtherConnsSql = "SELECT COUNT(*) from pg_stat_activity"
          + " WHERE backend_type = 'client backend'"
          + " AND pid <> pg_backend_pid()";

      try (Connection conn1 = getConnectionBuilder().withTServer(0).connect();
           Statement stmt1 = conn1.createStatement();
           Connection conn2 = getConnectionBuilder().withTServer(1).connect();
           Statement stmt2 = conn2.createStatement();
           Connection conn3 = getConnectionBuilder().withTServer(2).connect();
           Statement stmt3 = conn3.createStatement()) {
        List<Statement> stmts = Arrays.asList(stmt1, stmt2, stmt3);

        while (!Thread.interrupted()) {
          long totalNumConns = 0;
          for (int tserverIdx = 0; tserverIdx < 3; ++tserverIdx) {
            long numConns = getSingleRow(stmts.get(tserverIdx), countOtherConnsSql).getLong(0);
            LOG.info("Tserver #{} has {} connections", tserverIdx, numConns);
            totalNumConns += numConns;
          }

          // We expect to have up to 3 or 4 other connections:
          // * BasePgSQLTest#connection (always active).
          // * An upgrade connection (picks an arbitrary tserver once, and connects/disconnects
          //   to it during work).
          // * Idempotency checking worker connection.
          // * Auto analyze connection.
          assertLessThanOrEqualTo(totalNumConns, auto_analyze_enabled ? 4L : 3L);
          Thread.sleep(500);
        }
      }
    });

    connCounter.start();
    upgradeCheckingIdempotency(true /* useSingleConnection */);
    connCounter.finish();
  }

  /**
   * Verify that applying migrations to and old initdb snapshot transforms pg_catalog to a state
   * equivalent to a fresh initdb.
   * <p>
   * If you see this test failing, please make sure you've added a new YSQL migration as described
   * in {@code src/yb/yql/pgwrapper/ysql_migrations/README.md}.
   */
  @SkipOnTSAN
  @Test
  public void migratingIsEquivalentToReinitdb() throws Exception {
    final SysCatalogSnapshot preSnapshotCustom, preSnapshotTemplate1;
    createPgTablegroupTableIfNotExists();
    checkColumnIndexes();

    try (Connection conn = customDbCb.connect();
         Statement stmt = conn.createStatement()) {
      preSnapshotCustom = takeSysCatalogSnapshot(stmt);
    }
    try (Connection conn = template1Cb.connect();
         Statement stmt = conn.createStatement()) {
      preSnapshotTemplate1 = takeSysCatalogSnapshot(stmt);
    }

    recreateWithYsqlVersion(YsqlSnapshotVersion.OLDEST);
    createDbConnections();

    // yb_system must be in every snapshot compared.
    waitForListenNotifyBootstrap();

    boolean snapshot_has_pg_yb_tablegroup = false;

    try (Connection conn = template1Cb.connect();
         Statement stmt = conn.createStatement()) {
      List<Row> rows = getRowList(
          stmt, "SELECT * FROM pg_class WHERE relname = 'pg_yb_tablegroup'");
      snapshot_has_pg_yb_tablegroup = rows.size() > 0;
      String snapshotPath = System.getProperty("ysql_sys_catalog_snapshot_path");
      // We expect user provided snapshot path contains the version string as part of the
      // snapshot directory. As an example, for a 2.14.13.0 release build, it can be
      // /tmp/initial_sys_catalog_snapshot_2.14.13.0_release. NOTE: this needs to be an
      // absolute path because anything like $HOME and ~ are not expanded.
      // We also assume that any initdb created sys catalog snapshot other than 2.0.9.0,
      // migrations table is there.
      String migrationTableQuery =
          "SELECT oid, relname FROM pg_class WHERE relname = '" + MIGRATIONS_TABLE + "'";
      List<Row> migrationTableRows = getRowList(stmt.executeQuery(migrationTableQuery));
      assertFalse(migrationTableRows.isEmpty());
      stmt.execute("CREATE DATABASE " + customDbName);
    }

    // For example, if we upgrade from initdb-created 2.14 snapshot, there
    // is no pg_tablegroup but pg_yb_tablegroup is already there.
    if (snapshot_has_pg_yb_tablegroup) {
      createPgTablegroupTableIfNotExists();
    }
    runMigrations(false /* useSingleConnection */);

    final SysCatalogSnapshot postSnapshotCustom, postSnapshotTemplate1;
    try (Connection conn = customDbCb.connect();
         Statement stmt = conn.createStatement()) {
      postSnapshotCustom = takeSysCatalogSnapshot(stmt);
    }
    try (Connection conn = template1Cb.connect();
         Statement stmt = conn.createStatement()) {
      postSnapshotTemplate1 = takeSysCatalogSnapshot(stmt);
    }

    assertYbbasectidIsConsistent("template1");
    assertYbbasectidIsConsistent(customDbName);

    assertMigrationsWorked(preSnapshotCustom, postSnapshotCustom);
    assertMigrationsWorked(preSnapshotTemplate1, postSnapshotTemplate1);

    assertEquals("Maximum system-generated OID differs between databases!"
        + " Migration bug?",
        getMaxSysGeneratedOid(postSnapshotTemplate1),
        getMaxSysGeneratedOid(postSnapshotCustom));
  }

  /** Test that migrations run without error in a geo-partitioned setup. */
  @SkipOnTSAN
  @Test
  public void migrationInGeoPartitionedSetup() throws Exception {
    setupGeoPartitioning();
    runMigrations(false /* useSingleConnection */);
  }

  //
  // Helpers
  //

  /** Ensure migration filename comment makes sense. */
  @SkipOnTSAN
  @Test
  public void migrationFilenameComment() throws Exception {
    Pattern commentRe = Pattern.compile("^# .*(V(\\d+)\\.?(\\d+)?__\\S+__\\S+.sql)$");
    Pattern recordRe = Pattern.compile("^\\{ major => '(\\d+)', minor => '(\\d+)',");

    File datFile = new File(
        TestUtils.getBuildRootDir(), "postgres_build/src/include/catalog/pg_yb_migration.dat");
    assertTrue(datFile + " does not exist", datFile.exists());

    LineIterator it = FileUtils.lineIterator(datFile);
    try {
      String filename = null, commentMajor = null, commentMinor = null;
      while (it.hasNext()) {
        Matcher matcher = commentRe.matcher(it.nextLine());
        if (matcher.find()) {
          filename     = matcher.group(1);
          commentMajor = matcher.group(2);
          commentMinor = matcher.group(3) == null ? "0" : matcher.group(3);
          break;
        }
      }
      assertNotNull("Failed to find migration filename comment line", filename);

      // Check that a file with that filename exists.
      File migrationFile = new File(TestUtils.getBuildRootDir(),
                                    "share/ysql_migrations/" + filename);
      assertTrue("Migration file " + filename + " does not exist", migrationFile.exists());

      // Get record version.  Record line comes right after comment line:
      //         | # For better version control conflict detection, list latest migration filename
      // comment | # here: V19__6560__pg_collation_icu_70.sql
      // record  | { major => '19', minor => '0', name => '<baseline>', time_applied => '_null_' }
      assertTrue("Expected line after filename comment line", it.hasNext());
      String recordLine = it.nextLine();
      Matcher matcher = recordRe.matcher(recordLine);
      assertTrue(recordLine + " does not match regex " + recordRe, matcher.find());
      String recordMajor = matcher.group(1);
      String recordMinor = matcher.group(2);

      // Check comment version matches record version.
      assertEquals("Major version mismatch between comment and record:", commentMajor, recordMajor);
      assertEquals("Minor version mismatch between comment and record:", commentMinor, recordMinor);
    } finally {
      it.close();
    }
  }

  /** Invalid stuff which doesn't belong to other test cases. */
  @Test
  public void invalidUpgradeActions() throws Exception {
    try (Connection conn = customDbCb.connect();
         Statement stmt = conn.createStatement()) {
      setSystemRelsModificationGuc(stmt, true);

      runInvalidQuery(stmt, "CREATE DATABASE " + customDbName + "_2",
          "CREATE DATABASE is disallowed in YSQL upgrade mode");
    }
  }

  /** Helper for creating db connections used in tests.  */
  public void createDbConnections() {
    customDbCb  = getConnectionBuilder().withDatabase(customDbName);
    template1Cb = getConnectionBuilder().withDatabase("template1");
  }

  /** Helper for upgradeIsIdempotent test. */
  public void upgradeCheckingIdempotency(boolean useSingleConnection) throws Exception {
    final int lastHardcodedMigrationVersion = 8;
    try (Connection conn = template1Cb.connect();
         Statement stmt = conn.createStatement()) {
      stmt.execute("CREATE DATABASE " + customDbName);
    }
    createPgTablegroupTableIfNotExists();
    runMigrations(useSingleConnection);

    // Ignore pg_yb_catalog_version because we bump current_version disregarding
    // IF NOT EXISTS clause (whether the entity is actually created doesn't matter).
    // For pg_yb_migration, verify that all migrations were applied.
    try (Connection conn = customDbCb.connect();
         Statement stmt = conn.createStatement()) {
      // Create an extra catalog object to push the OID high-water mark past the objects that
      // migrations create, so this idempotency check actually exercises OID stability. An
      // unconditional DROP VIEW + CREATE reuses the same OID only while that view is the highest
      // (dropping it reverts the mark); once something higher exists, re-applying assigns a new
      // OID and pg_catalog diverges. System-generated OIDs are assigned only in upgrade mode.
      setSystemRelsModificationGuc(stmt, true);
      stmt.execute("CREATE VIEW pg_catalog.yb_test_idempotency_oid_bump"
          + " WITH (use_initdb_acl = true) AS SELECT 1 AS a");
      setSystemRelsModificationGuc(stmt, false);

      SysCatalogSnapshot preSnapshot = takeSysCatalogSnapshot(stmt);
      final int latestMajorVersion = preSnapshot.catalog.get(MIGRATIONS_TABLE)
          .get(preSnapshot.catalog.get(MIGRATIONS_TABLE).size() - 1).getInt(0);
      final int latestMinorVersion = preSnapshot.catalog.get(MIGRATIONS_TABLE)
          .get(preSnapshot.catalog.get(MIGRATIONS_TABLE).size() - 1).getInt(1);
      // totalMigrations does not include <baseline> entry.
      final int totalMigrations = preSnapshot.catalog.get(MIGRATIONS_TABLE).size() - 1;
      final int baselineMajorVersion = preSnapshot.catalog.get(MIGRATIONS_TABLE)
          .get(0).getInt(0);
      final int baselineMinorVersion = preSnapshot.catalog.get(MIGRATIONS_TABLE)
          .get(0).getInt(1);
      final String baselineName = preSnapshot.catalog.get(MIGRATIONS_TABLE)
          .get(0).getString(2);
      assertEquals(baselineName, "<baseline>");

      // Make sure the latest version is at least as big as the last hardcoded one (it will be
      // greater if more migrations were introduced after YSQL upgrade is released).
      assertTrue(latestMajorVersion >= lastHardcodedMigrationVersion);

      // The oldest snapshot that we upgrade from should still have a non-zero major version.
      assertGreaterThan(baselineMajorVersion, 0);
      // This allows only running the migrations that come after the initdb
      // snapshot. For example, if the initdb snapshot is 43.1 (for release
      // 2.20.3.1), we will run migrations V44, V45, ..., etc.
      executeSystemTableDml(stmt, "DELETE FROM " + MIGRATIONS_TABLE +
                                    " WHERE name != '<baseline>'");
      runMigrations(useSingleConnection);

      SysCatalogSnapshot postSnapshot = takeSysCatalogSnapshot(stmt);
      List<Row> appliedMigrations = postSnapshot.catalog.get(MIGRATIONS_TABLE);
      if (baselineMajorVersion == 0) {
        assertEquals("Expected an entry for the last hardcoded migration"
            + " and each migration past that!",
            totalMigrations - lastHardcodedMigrationVersion + 1,
            appliedMigrations.size());
        assertEquals(
            lastHardcodedMigrationVersion,
            appliedMigrations
                .get(0).getInt(0).intValue());
      } else {
        assertEquals("Expected an entry for the <baseline> migration"
            + " and each migration past that!",
            totalMigrations + 1,
            appliedMigrations.size());
        // Since we kept the first <baseline> row at index 0, the first applied
        // migration starts from index 1.
        if (totalMigrations > 0) {
          assertEquals(
            preSnapshot.catalog.get(MIGRATIONS_TABLE).get(1).getInt(0).intValue(),
            appliedMigrations.get(1).getInt(0).intValue());
        }
      }
      assertEquals(
          latestMajorVersion,
          appliedMigrations
              .get(postSnapshot.catalog.get(MIGRATIONS_TABLE).size() - 1).getInt(0).intValue());
      assertEquals(
          latestMinorVersion,
          appliedMigrations
              .get(postSnapshot.catalog.get(MIGRATIONS_TABLE).size() - 1).getInt(1).intValue());
      preSnapshot.catalog.remove(MIGRATIONS_TABLE);
      preSnapshot.catalog.remove(CATALOG_VERSION_TABLE);
      postSnapshot.catalog.remove(MIGRATIONS_TABLE);
      postSnapshot.catalog.remove(CATALOG_VERSION_TABLE);

      // Some migration script contains a DDL such as CREATE OR REPLACE VIEW, which is
      // not skipped when the migration script is run again (In contrast, CREATE TABLE
      // IF NOT EXISTS will skip re-executing CREATE TABLE when run again). Re-executing
      // the DDL will leave different rows in pg_yb_invalidation_messages.
      preSnapshot.catalog.remove(INVALIDATION_MESSAGES_TABLE);
      postSnapshot.catalog.remove(INVALIDATION_MESSAGES_TABLE);

      assertSysCatalogSnapshotsEquals(preSnapshot, postSnapshot);
    }
  }

  @Override
  protected void customizeMiniClusterBuilder(MiniYBClusterBuilder builder) {
    super.customizeMiniClusterBuilder(builder);
    builder.addMasterFlag("ysql_tablespace_info_refresh_secs",
                          Integer.toString(MASTER_REFRESH_TABLESPACE_INFO_SECS));
    builder.addCommonFlag("log_ysql_catalog_versions", "true");

    builder.perTServerFlags(perTserverZonePlacementFlags);
  }

  /** Ensure that both functions have a singular dependency - a pin dependency of a same kind. */
  private void assertProcPinDependences(
      Statement stmt,
      String expectedFunctionName,
      String actualFunctionName) throws Exception {
    String sqlPat = "SELECT * FROM pg_depend"
        + " WHERE refclassid = 'pg_proc'::regclass"
        + " AND refobjid = '%s'::regproc";
    Row expectedPgProcRow = getSingleRow(stmt, String.format(sqlPat, expectedFunctionName));
    Row actualPgProcRow = getSingleRow(stmt, String.format(sqlPat, actualFunctionName));
    // We expect function OIDs to mismatch, so let's counter that.
    expectedPgProcRow.elems.set(expectedPgProcRow.columnNames.indexOf("refobjid"), 0L);
    actualPgProcRow.elems.set(actualPgProcRow.columnNames.indexOf("refobjid"), 0L);
    assertRow(expectedPgProcRow, actualPgProcRow);
    // Is this actually a pin dependency?
    assertEquals("p", actualPgProcRow.getString(6));
  }

  /** Ensure that pg_tablegroup table exists. */
  private void createPgTablegroupTableIfNotExists() throws Exception {
    final String query =
        "CREATE TABLE IF NOT EXISTS pg_catalog.pg_tablegroup (\n" +
            "  oid        oid         NOT NULL,\n" +
            "  grpname    name        NOT NULL,\n" +
            "  grpowner   oid         NOT NULL,\n" +
            "  grpacl     aclitem[],\n" +
            "  grpoptions text[],\n" +
            "  CONSTRAINT pg_tablegroup_oid_index PRIMARY KEY (oid ASC)\n" +
            "    WITH (table_oid = 8001)\n" +
            ") WITH (\n" +
            "  table_oid = 8000,\n" +
            "  row_type_oid = 8002\n" +
            ")";
    try (Connection conn = customDbCb.connect();
         Statement stmt = conn.createStatement()) {
      setSystemRelsModificationGuc(stmt, true);
      // We need this until we can drop tables in migrations.
      // When we create the DB by reinitdb, the pg_tablegroup table does not exist.
      // When we upgrade the DB from an old snapshot, the pg_tablegroup table does exist.
      // To reconcile this, we can either create it in the reinitdb DB before taking the snapshot,
      // or delete the table from the upgraded snapshot
      // However, other system tables like pg_attribute are modified by the creation of this table,
      // and so we can't simply remove it from the snapshot. So it is much simpler to create this
      // table again than to try to remove all traces of it ever existing.
      executeSystemTableDml(stmt, query);
    }
    try (Connection conn = template1Cb.connect();
         Statement stmt = conn.createStatement()) {
      setSystemRelsModificationGuc(stmt, true);
      executeSystemTableDml(stmt, query);
    }
  }

  /**
   * Assert that tables (represented by two instancs of {@link TableInfo}) are the same, minus
   * obvious differences in OIDs and names.
   * <p>
   * Both tables should have indexes listed in the same order.
   * <p>
   * JDBC statements for querying info about original and new table could be different.
   * <p>
   * If OIDs for {@link TableInfo} are zeros, they will be determined at runtime - and verified to
   * be in the system generated OIDs range.
   *
   * @param checkViewDefinition
   *          whether {@code pg_get_viewdef} should be checked, should be true unless views were
   *          deliberately created using different query.
   */
  private void assertTablesAreSimilar(
      TableInfo origTi,
      TableInfo newTi,
      Statement stmtForOrig,
      Statement stmtForNew,
      boolean checkViewDefinition) throws Exception {
    assertEquals("Invalid table definition", origTi.indexes.size(), newTi.indexes.size());
    assertEquals("TableInfos are of different class!", origTi.getClass(), newTi.getClass());

    // For BKI_BOOTSTRAP relations (the ones present in pg_class.dat), default
    // values are used for columns relfilenode, relfrozenxid, and relminmxidand.
    // These column values are expected to mismatch that of newTi's.
    // If we want to test creating a similar table, we'd have to ignore these
    // mismatches.
    boolean bootstrapRelation = //
        Arrays.asList("pg_type", "pg_attribute", "pg_proc", "pg_class").contains(origTi.name);

    // Determine OIDs for tables if not predefined.
    for (TableInfo ti : Arrays.asList(origTi, newTi)) {
      if (ti.getOid() == 0) {
        Row row = getSingleRow(stmtForNew, "SELECT oid, reltype FROM pg_class"
            + " WHERE relname = '" + ti.name + "'"
            + " AND relnamespace = 'pg_catalog'::regnamespace");
        ti.setOid(row.getLong(0));
        ti.setTypeOid(row.getLong(1));
        assertSysGeneratedOid(ti.getOid());
        assertSysGeneratedOid(ti.getTypeOid());
      }

      if (ti.getArrayTypeOid() == 0) {
        Row row = getSingleRow(stmtForNew,
            "SELECT typarray FROM pg_type WHERE oid = " + ti.getTypeOid());
        ti.setArrayTypeOid(row.getLong(0));
        assertSysGeneratedOid(ti.getArrayTypeOid());
      }

      if (ti instanceof ViewInfo) {
        ViewInfo vi = (ViewInfo) ti;
        vi.setRuleOid(getSingleRow(stmtForNew, "SELECT oid FROM pg_rewrite"
            + " WHERE ev_class = " + ti.oid + " AND is_instead = true").getLong(0));
        assertSysGeneratedOid(vi.getRuleOid());
      }
    }

    // Functions to fetch rows from system tables corresponding to the original and new table
    // respectively, that transforms them to "look" like they belong to the same table - replaces
    // names and OIDs, etc - thus making them comparable
    // Also changes/removes values expected to mismatch due to PG vs YB difference.

    ConvertedRowFetcher fetchExpected = (TableInfoSqlFormatter formatter,
        boolean replaceSysGeneratedOid) -> {
      String sql = formatter.format(origTi);
      LOG.info("Executing '{}'", sql);
      return getRowList(stmtForOrig, sql)
          .stream()
          .map(r -> excluded(r, "reltuples"))
          .map(r -> bootstrapRelation ? excluded(r, "relfilenode") : r)
          .map(r -> excluded(r, "relacl")) // pg_class.relacl will be compared separately.
          .map(r -> excluded(r, "initprivs")) // pg_init_privs.initprivs will be compared separately.
          .map(r -> bootstrapRelation ? excluded(r, "relfrozenxid") : r)
          .map(r -> bootstrapRelation ? excluded(r, "relminmxid") : r)
          .map(r -> (replaceSysGeneratedOid && r.getColumnName(0).equals("oid") &&
              isSysGeneratedOid(r.getLong(0)) ? replaced(r, r.getLong(0), PLACEHOLDER_SYS_OID) : r))
          .collect(Collectors.toList());
    };

    ConvertedRowFetcher fetchActual = (TableInfoSqlFormatter formatter,
        boolean replaceSysGeneratedOid) -> {
      List<Row> rows = getRowList(stmtForNew, formatter.format(newTi));
      return rows.stream()
          .map(r -> excluded(r, "reltuples"))
          .map(r -> excluded(r, "relacl")) // pg_class.relacl will be compared separately.
          .map(r -> excluded(r, "initprivs")) // pg_init_privs.initprivs will be compared separately.
          .map(r -> bootstrapRelation ? excluded(r, "relfilenode") : r)
          .map(r -> replaced(r, newTi.getOid(), origTi.getOid()))
          .map(r -> replaced(r, newTi.getTypeOid(), origTi.getTypeOid()))
          .map(r -> replaced(r, newTi.getArrayTypeOid(), origTi.getArrayTypeOid()))
          .map(r -> bootstrapRelation ? excluded(r, "relfrozenxid") : r)
          .map(r -> bootstrapRelation ? excluded(r, "relminmxid") : r)
          .map(r -> origTi instanceof ViewInfo
              ? replaced(r, ((ViewInfo) newTi).getRuleOid(), ((ViewInfo) origTi).getRuleOid())
              : r)
          .map(r -> replacedString(r, newTi.name, origTi.name))
          .map(r -> {
            for (int i = 0; i < newTi.indexes.size(); ++i) {
              r = replaced(r, newTi.indexes.get(i).getRight(), origTi.indexes.get(i).getRight());
            }
            return r;
          })
          .map(r -> (replaceSysGeneratedOid && r.getColumnName(0).equals("oid") &
              isSysGeneratedOid(r.getLong(0)) ? replaced(r, r.getLong(0), PLACEHOLDER_SYS_OID) : r))
          .collect(Collectors.toList());
    };

    {
      // pg_class and pg_type (for rel and indexes), as well as pg_get_viewdef (view query)
      String sql = "SELECT cl.oid, cl.*, tp.oid, tp.*"
          + (checkViewDefinition ? ", pg_get_viewdef(cl.oid)" : "")
          + " FROM pg_class cl"
          + " LEFT JOIN pg_type tp ON cl.oid = tp.typrelid"
          + " WHERE cl.oid = %d ORDER By cl.oid, tp.oid";
      {
        TableInfoSqlFormatter fmt = (ti) -> String.format(sql, ti.getOid());
        assertRows(origTi.name,
            fetchExpected.fetch(fmt), fetchActual.fetch(fmt));
      }
      for (int i = 0; i < origTi.indexes.size(); ++i) {
        final int fi = i;
        TableInfoSqlFormatter fmt = (ti) -> String.format(sql, ti.indexes.get(fi).getRight());
        assertRows(newTi.indexes.get(i).getLeft(),
            fetchExpected.fetch(fmt), fetchActual.fetch(fmt));
      }
    }

    {
      // pg_class.relacl
      String sql = "SELECT unnest(relacl::text[]) FROM pg_class WHERE oid = %d ORDER BY 1";
      {
        TableInfoSqlFormatter fmt = (ti) -> String.format(sql, ti.getOid());
        assertRows(origTi.name,
            fetchExpected.fetch(fmt), fetchActual.fetch(fmt));
      }
      for (int i = 0; i < origTi.indexes.size(); ++i) {
        final int fi = i;
        TableInfoSqlFormatter fmt = (ti) -> String.format(sql, ti.indexes.get(fi).getRight());
        assertRows(newTi.indexes.get(i).getLeft(),
            fetchExpected.fetch(fmt), fetchActual.fetch(fmt));
      }
    }

    {
      // pg_attributes and pg_attrdef
      String sql = "SELECT * FROM pg_attribute attr"
          + " LEFT JOIN pg_attrdef def ON def.adrelid = attr.attrelid AND def.adnum = attr.attnum"
          + " WHERE attr.attrelid = %d ORDER BY attr.attnum";
      TableInfoSqlFormatter fmt = (ti) -> String.format(sql, ti.getOid());
      assertRows("attributes",
          fetchExpected.fetch(fmt), fetchActual.fetch(fmt));
    }

    {
      // pg_index
      String sql = "SELECT * FROM pg_index idx"
          + " WHERE idx.indrelid = %d ORDER BY idx.indexrelid";
      TableInfoSqlFormatter fmt = (ti) -> String.format(sql, ti.getOid());
      assertRows("pg_index",
          fetchExpected.fetch(fmt), fetchActual.fetch(fmt));
    }

    {
      // pg_constraints
      String sql = "SELECT * FROM pg_constraint"
          + " WHERE conrelid = %d ORDER BY conname";
      TableInfoSqlFormatter fmt = (ti) -> String.format(sql, ti.getOid());
      assertRows("pg_constraint",
          fetchExpected.fetch(fmt, true /* replaceSysGeneratedOid */),
          fetchActual.fetch(fmt, true /* replaceSysGeneratedOid */));
    }

    {
      // pg_depend (for rel, type, rule and indexes)
      String sql = "SELECT * FROM pg_depend"
          + " WHERE objid = %d OR refobjid = %d"
          + " ORDER BY classid, objid, objsubid, refclassid, refobjid, refobjsubid, deptype";
      {
        TableInfoSqlFormatter fmt = (ti) -> String.format(sql, ti.getOid(), ti.getOid());
        assertRows("pg_depend for " + newTi.name,
            fetchExpected.fetch(fmt), fetchActual.fetch(fmt));
      }
      {
        TableInfoSqlFormatter fmt = (ti) -> String.format(sql, ti.getTypeOid(), ti.getTypeOid());
        assertRows("pg_depend for type of " + newTi.name,
            fetchExpected.fetch(fmt), fetchActual.fetch(fmt));
      }
      if (origTi instanceof ViewInfo) {
        TableInfoSqlFormatter fmt = (ti) ->
            String.format(sql, ((ViewInfo) ti).getRuleOid(), ((ViewInfo) ti).getRuleOid());
        assertRows("pg_depend for view rewrite rule of " + newTi.name,
            fetchExpected.fetch(fmt), fetchActual.fetch(fmt));
      }
      for (int i = 0; i < origTi.indexes.size(); ++i) {
        final int fi = i;
        TableInfoSqlFormatter fmt = //
            (ti) -> String.format(sql,
                ti.indexes.get(fi).getRight(),
                ti.indexes.get(fi).getRight());
        assertRows("pg_depend for " + newTi.indexes.get(i).getLeft(),
            fetchExpected.fetch(fmt), fetchActual.fetch(fmt));
      }
    }

    {
      // pg_shdepend (for rel, type and indexes)
      String sql = "SELECT * FROM pg_shdepend"
          + " WHERE objid = %d OR refobjid = %d"
          + " ORDER BY dbid, classid, objid, objsubid, refclassid, refobjid, deptype";
      {
        TableInfoSqlFormatter fmt = (ti) -> String.format(sql, ti.getOid(), ti.getOid());
        assertRows("pg_shdepend for " + newTi.name,
            fetchExpected.fetch(fmt), fetchActual.fetch(fmt));
      }
      {
        TableInfoSqlFormatter fmt = (ti) -> String.format(sql, ti.getTypeOid(), ti.getTypeOid());
        assertRows("pg_shdepend for type",
            fetchExpected.fetch(fmt), fetchActual.fetch(fmt));
      }
      for (int i = 0; i < origTi.indexes.size(); ++i) {
        final int fi = i;
        TableInfoSqlFormatter fmt = //
            (ti) -> String.format(sql,
                ti.indexes.get(fi).getRight(),
                ti.indexes.get(fi).getRight());
        assertRows("pg_shdepend for " + newTi.indexes.get(i).getLeft(),
            fetchExpected.fetch(fmt), fetchActual.fetch(fmt));
      }
    }

    {
      // pg_init_privs (for rel, type and indexes)
      String sql = "SELECT * FROM pg_init_privs"
          + " WHERE objoid IN (%s)"
          + " ORDER BY objoid";
      TableInfoSqlFormatter fmt = (ti) -> {
        List<Long> list = new ArrayList<>(Arrays.asList(ti.getOid(), ti.getTypeOid()));
        list.addAll(ti.indexes.stream().map(p -> p.getRight()).collect(Collectors.toList()));
        return String.format(sql, StringUtils.join(list, ","));
      };
      assertRows("pg_init_privs",
          fetchExpected.fetch(fmt), fetchActual.fetch(fmt));
    }

    {
      // pg_init_privs.initprivs
      String sql = "SELECT objoid, unnest(initprivs::text[]) FROM pg_init_privs"
          + " WHERE objoid IN (%s)"
          + " ORDER BY 2";
      TableInfoSqlFormatter fmt = (ti) -> {
        List<Long> list = new ArrayList<>(Arrays.asList(ti.getOid(), ti.getTypeOid()));
        list.addAll(ti.indexes.stream().map(p -> p.getRight()).collect(Collectors.toList()));
        return String.format(sql, StringUtils.join(list, ","));
      };
      assertRows("pg_init_privs",
          fetchExpected.fetch(fmt), fetchActual.fetch(fmt));
    }
  }

  /** Returns a new row with certain column removed. */
  private Row excluded(Row row, String colNameToRemove) {
    Row row2 = row.clone();
    ListIterator<String> colNamesIter = row2.columnNames.listIterator();
    ListIterator<Object> elemsIter = row2.elems.listIterator();
    while (colNamesIter.hasNext()) {
      String currColName = colNamesIter.next();
      elemsIter.next();
      if (currColName.equals(colNameToRemove)) {
        colNamesIter.remove();
        elemsIter.remove();
      }
    }
    return row2;
  }

  /** Returns a new row with certain column retained. */
  private Row retained(Row row, String colNameToRetain) {
    Row row2 = row.clone();
    ListIterator<String> colNamesIter = row2.columnNames.listIterator();
    ListIterator<Object> elemsIter = row2.elems.listIterator();
    while (colNamesIter.hasNext()) {
      String currColName = colNamesIter.next();
      elemsIter.next();
      if (!currColName.equals(colNameToRetain)) {
        colNamesIter.remove();
        elemsIter.remove();
      }
    }
    return row2;
  }

  /** Returns a new row with all occurrences of one value replaced with another. */
  private <T> Row replaced(Row row, T from, T to) {
    Row row2 = row.clone();
    ListIterator<Object> iter = row2.elems.listIterator();
    while (iter.hasNext()) {
      Object curr = iter.next();
      if (Objects.equals(curr, from)) {
        iter.set(to);
      }
    }
    return row2;
  }

  /** Returns a new row with substring replaced in all string columns. */
  private Row replacedString(Row row, String what, String replacement) {
    Row row2 = row.clone();
    ListIterator<Object> iter = row2.elems.listIterator();
    while (iter.hasNext()) {
      Object curr = iter.next();
      if (curr instanceof String && ((String) curr).contains(what)) {
        iter.set(((String) curr).replace(what, replacement));
      }
    }
    return row2;
  }

  /**
   * Take a "snapshot" (sorted content) of current pg_catalog state, filtering out test relations
   * and databases.
   */
  private SysCatalogSnapshot takeSysCatalogSnapshot(Statement stmt) throws Exception {
    String testRelOidsCsv = getRowList(stmt.executeQuery("SELECT oid"
        + " FROM pg_class"
        + " WHERE relname LIKE '" + SHARED_ENTITY_PREFIX + "%'"))
            .stream()
            .map(r -> r.getLong(0).toString())
            .collect(Collectors.joining(","));
    if (testRelOidsCsv.isEmpty()) {
      // SQL IN clause cannot be empty, use a safe placeholder value (OIDs are >= 0).
      testRelOidsCsv = "-1";
    }

    List<Row> tablesInfo = getSortedRowList(stmt.executeQuery("SELECT relname"
        + " FROM pg_class"
        + " WHERE relnamespace = 'pg_catalog'::regnamespace"
        + " AND relkind = 'r'"
        + " AND oid NOT IN (" + testRelOidsCsv + ")"));

    Map<String, List<Row>> catalog = new HashMap<>();

    for (Row tableInfoRow : tablesInfo) {
      String tableName = tableInfoRow.getString(0);
      // Different runs of ANALYZE on catalog tables can result in different statistics,
      // and we don't know the state of existing clusters,
      // so we don't provide YSQL migration scripts for catalog statistics.
      // Thus, exclude capturing pg_statistic catalog from "snapshot".
      if (tableName.equals("pg_statistic")) {
        continue;
      }
      String query;
      // Filter out stuff created for shared entities.
      switch (tableName) {
        // Databases
        case "pg_database":
          query = "SELECT * FROM pg_database"
              + " WHERE datname NOT LIKE '" + SHARED_ENTITY_PREFIX + "%'";
          break;
        case "pg_shdepend":
          query = "SELECT sd.* FROM pg_shdepend sd"
              + " LEFT JOIN pg_database db ON sd.classid = 'pg_database'::regclass"
              + "   AND sd.objid = db.oid"
              + " WHERE (db.oid IS NULL OR db.datname NOT LIKE '" + SHARED_ENTITY_PREFIX + "%')";
          break;

        // Tables
        case "pg_class":
          query = "SELECT c.*, "
              + "EXISTS (SELECT 1 FROM pg_attribute a "
              + "        WHERE a.attrelid = c.oid AND a.attname = 'oid') "
              + "    AND relkind = 'r' AS relhasoids "
              + "FROM pg_class c "
              + "WHERE c.oid NOT IN (" + testRelOidsCsv + ")";
          break;
        case "pg_index":
          query = "SELECT * FROM pg_index"
              + " WHERE indrelid NOT IN (" + testRelOidsCsv + ")";
          break;
        case "pg_attribute":
          query = "SELECT * FROM pg_attribute"
              + " WHERE attrelid NOT IN (" + testRelOidsCsv + ")";
          break;
        case "pg_type":
          query = "SELECT * FROM pg_type"
              + " WHERE typrelid NOT IN (" + testRelOidsCsv + ")";
          break;
        case "pg_init_privs":
          query = "SELECT ip.* FROM pg_init_privs ip"
              + " LEFT JOIN pg_class c ON ip.classoid = 'pg_class'::regclass"
              + "   AND ip.objoid = c.oid"
              + " WHERE (c.oid IS NULL OR c.oid NOT IN (" + testRelOidsCsv + "))";
          break;
        case "pg_depend":
          query = "SELECT d.* FROM pg_depend d"
              + " LEFT JOIN pg_class c ON d.refclassid = 'pg_class'::regclass"
              + "   AND d.refobjid = c.oid"
              + " LEFT JOIN pg_type t  ON d.refclassid = 'pg_type'::regclass"
              + "   AND d.refobjid = t.oid"
              + " WHERE (c.oid IS NULL OR c.oid NOT IN (" + testRelOidsCsv + "))"
              + "   AND (t.typrelid IS NULL OR t.typrelid NOT IN (" + testRelOidsCsv + "))";
          break;

        default:
          query = String.format("SELECT * FROM %s", tableName);
      }
      List<Row> rows = getSortedRowList(stmt.executeQuery(query));
      catalog.put(
          tableName,
          rows.stream()
              .map(r -> excluded(r, "reltuples"))
              .collect(Collectors.toList()));
    }

    return new SysCatalogSnapshot(catalog);
  }

  private void assertSysCatalogSnapshotsEquals(
      SysCatalogSnapshot expected,
      SysCatalogSnapshot actual) throws Exception {
    if (expected.catalog.size() > actual.catalog.size()) {
      Set<String> difference = new TreeSet<>(expected.catalog.keySet());
      difference.removeAll(actual.catalog.keySet());
      fail("Tables lost: " + difference);
    }
    if (expected.catalog.size() < actual.catalog.size()) {
      Set<String> difference = new TreeSet<>(actual.catalog.keySet());
      difference.removeAll(expected.catalog.keySet());
      fail("Unexpected tables found: " + difference);
    }

    for (String tableName : expected.catalog.keySet()) {
      assertRows(tableName + ":", expected.catalog.get(tableName), actual.catalog.get(tableName));
    }
  }

  private void setSystemRelsModificationGuc(Statement stmt, boolean value) throws Exception {
    stmt.execute("SET ysql_upgrade_mode TO " + Boolean.toString(value));
    stmt.execute("SET yb_test_system_catalogs_creation TO " + Boolean.toString(value));
  }

  private void setAllowNonDdlTxnsGuc(Statement stmt, boolean value) throws Exception {
    stmt.execute("SET yb_non_ddl_txn_for_sys_tables_allowed TO " + Boolean.toString(value));
  }

  /** Since YB expects OIDs to never get reused, we need to always pick a previously unused OID. */
  private long newSysOid() {
    return ++LAST_USED_SYS_OID;
  }

  /** Whether this OID looks like it was auto-generated during initdb. */
  private boolean isSysGeneratedOid(Long oid) {
    return oid >= FIRST_BOOTSTRAP_OID && oid < FIRST_NORMAL_OID;
  }

  private void assertAllOidsAreSysGenerated(Statement stmt, String tableName) throws Exception {
    List<Row> rows = getRowList(stmt, "SELECT oid FROM " + tableName + " ORDER BY oid");
    assertTrue("Expected all rows in " + tableName
        + " to have system-generated OIDs assigned: " + rows,
        rows.stream().allMatch(r -> isSysGeneratedOid(r.getLong(0))));
  }

  private void assertSysGeneratedOid(Long oid) throws Exception {
    assertTrue(oid + " is not generated in system OID range", isSysGeneratedOid(oid));
  }

  private Long getMaxSysGeneratedOid(SysCatalogSnapshot snapshot) {
    return snapshot.catalog.get("pg_class").stream()
        .filter((classRow) -> classRow.getBoolean(SysCatalogSnapshot.RELHASOIDS_COL_IDX))
        .mapToLong((classRow) -> {
          String tableName = classRow.getString(1);
          return snapshot.catalog.get(tableName).stream()
              .mapToLong((r) -> r.getLong(0))
              .filter(this::isSysGeneratedOid)
              .max().orElse(0L);
        })
        .max().orElse(0L);
  }

  private void assertSameAcl(Row reinitdbRow, Row migratedRow) {
    assertEquals(reinitdbRow.elems.size(), 1);
    assertEquals(migratedRow.elems.size(), 1);
    Object re = reinitdbRow.elems.get(0);
    Object me = migratedRow.elems.get(0);
    if (re != null && me != null) {
      assertTrue(re instanceof PgArray);
      assertTrue(me instanceof PgArray);
      PgArray rpa = (PgArray)re;
      PgArray mpa = (PgArray)me;
      try {
        Object[] ra = (Object[]) rpa.getArray();
        Object[] ma = (Object[]) mpa.getArray();
        // Build an array of string representations
        String[] ras = Arrays.stream(ra).map(Object::toString).toArray(String[]::new);
        String[] mas = Arrays.stream(ma).map(Object::toString).toArray(String[]::new);
        Arrays.sort(ras);
        Arrays.sort(mas);
        if (!Arrays.equals(ras, mas)) {
          LOG.error("ras {} {}", ras, ras.length);
          LOG.error("mas {} {}", mas, ras.length);
          fail();
        }
      } catch (Exception e) {
        fail("Test failed because of exception " + e);
      }
    } else {
      assertNull(re);
      assertNull(me);
    }
  }

  /**
   * Given two system catalog snapshots (fresh one created by reinitdb, and an older one migrated to
   * the latest), verify that they are equivalent for all practical purposes (e.g. OIDs from
   * auto-generated range might differ).
   * <p>
   * Main idea here is simple - we "resolve" OIDs referenced in system table rows, replacing them
   * with entity names, so that values can be compared ignoring OID differences.
   * <p>
   * Also check that migration populates history table up to the latest.
   */
  private void assertMigrationsWorked(
      SysCatalogSnapshot freshSnapshot,
      SysCatalogSnapshot migratedSnapshot) {
    assertCollectionSizes("Migrated table set differs from the fresh one!",
        freshSnapshot.catalog.keySet(), migratedSnapshot.catalog.keySet());

    {
      // Reinitdb migrations table has just one baseline row.
      List<Row> reinitdbMigrations = freshSnapshot.catalog.get(MIGRATIONS_TABLE);
      assertEquals(
          "Expected \"fresh\" migrations table to have just one row, got " + reinitdbMigrations,
          1, reinitdbMigrations.size());

      // Applied migrations table has a baseline row
      // followed by rows for all migrations (up to the latest).
      List<Row> appliedMigrations = migratedSnapshot.catalog.get(MIGRATIONS_TABLE);
      final int initialMajorVersion = appliedMigrations.get(0).getInt(0);
      final int initialMinorVersion = appliedMigrations.get(0).getInt(1);
      final int latestMajorVersion = reinitdbMigrations.get(0).getInt(0);
      final int latestMinorVersion = reinitdbMigrations.get(0).getInt(1);
      final int totalMigrations = latestMajorVersion + latestMinorVersion - initialMajorVersion;
      assertRow(new Row(latestMajorVersion, latestMinorVersion, "<baseline>", null),
                reinitdbMigrations.get(0));
      assertEquals(
          "Expected applied migrations table to have exactly "
              + (totalMigrations + 1) + " rows, got " + appliedMigrations,
          totalMigrations + 1, appliedMigrations.size());
      assertRow(new Row(initialMajorVersion, initialMinorVersion, "<baseline>", null),
                appliedMigrations.get(0));
      int previousMajorVersion = initialMajorVersion;
      int previousMinorVersion = initialMinorVersion;
      for (int i = 1; i <= totalMigrations; ++i) {
        // Rows should be like [1, 0, 'V1__...', <recent timestamp in ms>]
        Row migrationRow = appliedMigrations.get(i);
        final int majorVersion = migrationRow.getInt(0);
        final int minorVersion = migrationRow.getInt(1);
        assertGreaterThanOrEqualTo(majorVersion, initialMajorVersion);
        assertLessThanOrEqualTo(majorVersion, latestMajorVersion);
        if (majorVersion != previousMajorVersion) {
          assertEquals(previousMajorVersion + 1, majorVersion);
          assertEquals(0, minorVersion);
        } else {
          assertEquals(previousMinorVersion + 1, minorVersion);
        }

        String migrationNamePrefix;
        if (minorVersion > 0) {
          migrationNamePrefix = "V" + majorVersion + "." + minorVersion + "__";
        } else {
          migrationNamePrefix = "V" + majorVersion + "__";
        }
        assertTrue(migrationRow.getString(2).startsWith(migrationNamePrefix));
        assertTrue("Expected migration timestamp to be at most 10 mins old!",
            migrationRow.getLong(3) != null &&
                System.currentTimeMillis() - migrationRow.getLong(3) < 10 * 60 * 1000);

        previousMajorVersion = majorVersion;
        previousMinorVersion = minorVersion;
      }
    }

    Map<String, Row> pgClassByNameMap = freshSnapshot.catalog.get("pg_class").stream()
        .collect(Collectors.toMap((r) -> r.getString(1), (r) -> r));

    // Replace referenced OIDs with entity names, do a few more simplifications.
    Function<SysCatalogSnapshot, SysCatalogSnapshot> simplifyCatalogSnapshot = (snapshot) -> {
      Map<Long, String> pgTypeNameByOidMap = snapshot.catalog.get("pg_type").stream()
          .collect(Collectors.toMap((r) -> r.getLong(0), (r) -> r.getString(1)));
      Map<Long, String> pgOpfamilyNameByOidMap = snapshot.catalog.get("pg_opfamily").stream()
          .collect(Collectors.toMap((r) -> r.getLong(0), (r) -> r.getString(2)));
      Map<Long, String> pgAuthidNameByOidMap = snapshot.catalog.get("pg_authid").stream()
          .collect(Collectors.toMap((r) -> r.getLong(0), (r) -> r.getString(1)));

      Map<Long, Map<Long, String>> entityNamesMap = snapshot.catalog.get("pg_class").stream()
          .filter((classRow) -> classRow.getBoolean(SysCatalogSnapshot.RELHASOIDS_COL_IDX))
          .collect(Collectors.toMap(
              (classRow) -> classRow.getLong(0),
              (classRow) -> {
                String tableName = classRow.getString(1);
                return snapshot.catalog.get(tableName).stream()
                    .collect(Collectors.toMap(
                        (r) -> r.getLong(0),
                        (r) -> {
                          switch (tableName) {
                            case "pg_amop":
                            case "pg_amproc":
                              return String.format("%s for %s",
                                  tableName,
                                  pgOpfamilyNameByOidMap.get(r.getLong(1)));
                            case "pg_cast":
                              return String.format("pg_cast for %s->%s",
                                  pgTypeNameByOidMap.get(r.getLong(1)),
                                  pgTypeNameByOidMap.get(r.getLong(2)));
                            case "pg_auth_members":
                              return String.format("%s member of %s",
                                  pgAuthidNameByOidMap.get(r.getLong(2)),
                                  pgAuthidNameByOidMap.get(r.getLong(1)));
                            case "pg_opclass":
                            case "pg_opfamily":
                              return r.getString(2);
                            default:
                              return r.getString(1);
                          }
                        }));
              }));

      Map<String, List<Row>> simplifiedCatalog = new HashMap<>();
      snapshot.catalog.forEach((tableName, rows) -> {
        simplifiedCatalog.put(tableName, copyWithResolvedOids(tableName, rows, entityNamesMap));
      });
      // Replace auto-generated OIDs with placeholders so that comparison is
      // not sensitive to the exact OID values.
      simplifiedCatalog.forEach((tableName, rows) -> {
        if (pgClassByNameMap.get(tableName).getBoolean(SysCatalogSnapshot.RELHASOIDS_COL_IDX)) {
          LOG.info("Processing table: {}", tableName);
          rows.forEach((r) -> {
            long oid = r.getLong(0);
            // yb_system is a system database but gets a normal OID on
            // upgraded clusters where the bg task creates it at runtime.
            boolean isSystemOid = isSysGeneratedOid(oid)
                || (tableName.equals("pg_database") && "yb_system".equals(r.getString(1)));
            if (isSystemOid)
              r.elems.set(0, PLACEHOLDER_SYS_OID);
            else if (oid >= FIRST_NORMAL_OID)
              r.elems.set(0, PLACEHOLDER_NORMAL_OID);
          });
          Collections.sort(rows);
        }
      });
      return new SysCatalogSnapshot(simplifiedCatalog);
    };

    SysCatalogSnapshot simplifiedFreshSnapshot = simplifyCatalogSnapshot.apply(freshSnapshot);
    SysCatalogSnapshot simplifiedMigratedSnapshot = simplifyCatalogSnapshot.apply(migratedSnapshot);

    List<String> tablesToSkip = Arrays.asList(
      MIGRATIONS_TABLE, CATALOG_VERSION_TABLE, LOGICAL_CLIENT_VERSION_TABLE,
      INVALIDATION_MESSAGES_TABLE);

    simplifiedMigratedSnapshot.catalog.forEach((tableName, migratedRows) -> {
      if (tablesToSkip.contains(tableName))
        return;

      List<Row> reinitdbRows = simplifiedFreshSnapshot.catalog.get(tableName);

      assertCollectionSizes("Table '" + tableName + "' has different size after migration!",
          reinitdbRows, migratedRows);

      for (int i = 0; i < migratedRows.size(); ++i) {
        Row reinitdbRow = reinitdbRows.get(i);
        Row migratedRow = migratedRows.get(i);
        if (tableName.equals("pg_collation") &&
            reinitdbRow.getString(SysCatalogSnapshot.COLLNAME_COL_IDX).startsWith("en_US")) {
          /*
           * Different flavors of Linux have different versions of libc,
           * which provides the en_US.utf8 collation.
           * We're comparing the current snapshot to one generated on an Alma8 machine,
           * so we might get a mismatch in the collversion column. Ignore it for now.
           */
          String reinitdbCollVersion =
              reinitdbRow.getString(SysCatalogSnapshot.COLLVERSION_COL_IDX);
          String migratedCollVersion =
              migratedRow.getString(SysCatalogSnapshot.COLLVERSION_COL_IDX);
          if ("2.34".equals(reinitdbCollVersion) && "2.28".equals(migratedCollVersion)) {
            reinitdbRow.elems.set(SysCatalogSnapshot.COLLVERSION_COL_IDX, null);
            migratedRow.elems.set(SysCatalogSnapshot.COLLVERSION_COL_IDX, null);
          }
        }
        // PG15 and PG11 initdb generate different default privileges for relacl of pg_class:
        // PG11: {=r/postgres,postgres=arwdDxt/postgres}
        // PG15: {postgres=arwdDxt/postgres,=r/postgres}
        // So we cannot simply compare the as strings.
        // Similar changes happen for initprivs column of table pg_init_privs.
        // Also, pg_proc.prosqlbody can contain oids which can change on view creation.
        if (tableName.equals("pg_class")) {
          assertRow("Table '" + tableName + "': ",
                    excluded(reinitdbRow, "relacl"),
                    excluded(migratedRow, "relacl"));
          assertSameAcl(retained(reinitdbRow, "relacl"), retained(migratedRow, "relacl"));
        } else if (tableName.equals("pg_init_privs")) {
          assertRow("Table '" + tableName + "': ",
                    excluded(reinitdbRow, "initprivs"),
                    excluded(migratedRow, "initprivs"));
          assertSameAcl(retained(reinitdbRow, "initprivs"), retained(migratedRow, "initprivs"));
        } else if (tableName.equals("pg_proc")) {
          assertRow("Table '" + tableName + "': ",
                    excluded(reinitdbRow, "prosqlbody"),
                    excluded(migratedRow, "prosqlbody"));
        } else if (tableName.equals("pg_authid")) {
          // Handle password format differences between fresh initdb (SCRAM-SHA-256)
          // and migrated clusters (MD5). This is expected because migrations don't
          // automatically convert existing passwords.
          assertRow("Table '" + tableName + "': ",
                    excluded(reinitdbRow, "rolpassword"),
                    excluded(migratedRow, "rolpassword"));
          // For now, skip password comparison since format conversion isn't automatic
        } else {
          assertRow("Table '" + tableName + "': ", reinitdbRow, migratedRow);
        }
      }
    });
  }

  /**
   * Check that we have the right constants for column indexes in pg_collation.
   */
  private void checkColumnIndexes() throws Exception {
    try (Connection conn = customDbCb.connect();
          Statement stmt = conn.createStatement()) {
      ResultSet rs = stmt.executeQuery(
          "SELECT attnum FROM pg_attribute WHERE attrelid = 'pg_collation'::regclass " +
          "AND attname = 'collname'");
      rs.next();

      // attnums are 1-indexed, so we need to add 1 to the expected value.
      assertEquals(SysCatalogSnapshot.COLLNAME_COL_IDX + 1, rs.getInt(1));

      rs = stmt.executeQuery(
          "SELECT attnum FROM pg_attribute WHERE attrelid = 'pg_collation'::regclass " +
          "AND attname = 'collversion'");
      rs.next();
      assertEquals(SysCatalogSnapshot.COLLVERSION_COL_IDX + 1, rs.getInt(1));
    }
  }

  /**
   * In issue #12258 we found that index's ybbasectid referencing table's ybctid was broken for
   * shared inserts (operations used to insert a row across all databases) and indexed tables
   * without primary key.
   * <p>
   * This test ensures this is no longer the case.
   */
  private void assertYbbasectidIsConsistent(String databaseName) throws Exception {
    try (Connection conn = getConnectionBuilder().withDatabase(databaseName).connect();
         Statement stmt = conn.createStatement()) {
      // pg_depend has no primary key, so we use it and its pg_depend_reference_index to ensure
      // index consistency after upgrade.
      String seqScanSql = "SELECT * FROM pg_depend";
      assertFalse(isIndexScan(stmt, seqScanSql, "" /* should not use any index */));
      List<Row> seqScanRows =
          getRowList(stmt, seqScanSql)
              .stream()
              .filter(r -> r.getLong(3) == 1259L /* pg_class oid*/)
              .filter(r -> r.getLong(4) >= FIRST_YB_OID && r.getLong(4) < FIRST_BOOTSTRAP_OID)
              .sorted()
              .collect(Collectors.toList());

      // Without a fix for #12258, this query results in "DocKey(...) not found in indexed table".
      String indexScanSql =
          "SELECT * FROM pg_depend"
              + " WHERE refclassid = 1259"
              + " AND refobjid >= " + FIRST_YB_OID
              + " AND refobjid < " + FIRST_BOOTSTRAP_OID;
      assertTrue(isIndexScan(stmt, indexScanSql, "pg_depend_reference_index"));
      List<Row> indexScanRows = getRowList(stmt, indexScanSql);
      Collections.sort(indexScanRows);

      assertEquals(seqScanRows, indexScanRows);
    }
  }

  /** Returns the deep copy with referenced OIDs replaced with entity names. */
  private List<Row> copyWithResolvedOids(
      String tableName,
      List<Row> rows,
      Map<Long, Map<Long, String>> entityNamesMap) {
    List<Row> copy = deepCopyRows(rows);

    if (copy.isEmpty())
      return copy;

    final long pgTypeOid = 1247;
    final long pgProcOid = 1255;
    final long pgClassOid = 1259;
    final long pgLanguageOid = 2612;
    final long pgForeignServerOid = 1417;
    final long pgForeignDataWrapperOid = 2328;
    final long pgNamespaceOid = 2615;
    final long pgTsDictOid = 3600;
    final long pgTsConfigOid = 3602;
    final long pgTsTemplateOid = 3764;

    Map<Long, String> flatEntityNamesMap = new HashMap<>();
    entityNamesMap.values().forEach(flatEntityNamesMap::putAll);

    /** Replace OIDs at the given position with resolved entity names from the given catalog. */
    BiConsumer<Integer, Map<Long, String>> replace = (oidColIdx, catalogRowByOidMap) -> {
      for (Row row : copy) {
        Long oid = row.getLong(oidColIdx);
        if (oid != null && oid != 0L) {
          assertTrue("Unknown OID " + oid, catalogRowByOidMap.containsKey(oid));
          row.elems.set(oidColIdx, catalogRowByOidMap.get(oid));
        } else {
          row.elems.set(oidColIdx, null);
        }
      }
    };

    /**
     * Given two OID columns, one denoting a table and the other - an entity in that table, replace
     * an entity OID with its resolved name.
     */
    BiConsumer<Integer, Integer> replaceByClass = (regclassColIdx, oidColIdx) -> {
      for (Row row : copy) {
        Long classOid = row.getLong(regclassColIdx);
        if (classOid != null && classOid != 0L) {
          assertTrue("Unknown pg_class OID " + classOid, entityNamesMap.containsKey(classOid));
          Long entityOid = row.getLong(oidColIdx);
          assertTrue(entityOid != null && entityOid > 0L);
          row.elems.set(oidColIdx, entityNamesMap.get(classOid).get(entityOid));
        } else {
          row.elems.set(oidColIdx, null);
        }
      }
    };

    /**
     * In pg_node_tree string-wrapping structure:
     * <ul>
     * <li>Replace auto-generated OIDs with resolved names.
     * <li>Replace values for :location, :stmt_location and :stmt_len with placeholders.
     * </ul>
     * Format the result as a plain string. We don't care about minor formatting losses as long as
     * it's consistent.
     */
    Consumer<Integer> simplifyPgNodeTree = (nodeTreeColIdx) -> {
      for (Row row : copy) {
        Object nodeTreeObj = row.get(nodeTreeColIdx);
        if (nodeTreeObj == null) {
          continue;
        }
        String nodeTree = ((PGobject) nodeTreeObj).getValue();
        String[] nodeTreeParts = nodeTree.split("\\s+");
        for (int i = 0; i < nodeTreeParts.length; i++) {
          if (nodeTreeParts[i].matches("1\\d{4}\\)?" /* 10000 to 19999 for simplicity */)) {
            /* There may be ending ')' such as "13032)" and we need to remove the trailing ')'. */
            long oid = Long.parseLong(nodeTreeParts[i].replaceAll("\\)", ""));
            if (isSysGeneratedOid(oid)) {
              nodeTreeParts[i] = flatEntityNamesMap.get(oid);
            }
          } else if (nodeTreeParts[i].equals(":location")) {
            nodeTreeParts[i + 1] = "<location>";
          } else if (nodeTreeParts[i].equals(":stmt_location")) {
            nodeTreeParts[i + 1] = "<stmt_location>";
          } else if (nodeTreeParts[i].equals(":stmt_len")) {
            nodeTreeParts[i + 1] = "<stmt_len>";
          }
        }
        row.elems.set(nodeTreeColIdx, StringUtils.join(nodeTreeParts, " "));
      }
    };

    // NOTE: There are definitely more tables requiring special treatment like that, but those
    //       aren't affected by migrations, so we don't care (yet).
    switch (tableName) {
      case "pg_class":
        replace.accept(2 /* relnamespace */, entityNamesMap.get(pgNamespaceOid));
        replace.accept(3 /* reltype */, entityNamesMap.get(pgTypeOid));
        replace.accept(7 /* relfilenode */, entityNamesMap.get(pgClassOid));
        break;
      case "pg_type":
        replace.accept(2 /* typnamespace */, entityNamesMap.get(pgNamespaceOid));
        replace.accept(11 /* typrelid */, entityNamesMap.get(pgClassOid));
        replace.accept(13 /* typelem */, entityNamesMap.get(pgTypeOid));
        replace.accept(14 /* typarray */, entityNamesMap.get(pgTypeOid));
        break;
      case "pg_attribute":
        replace.accept(0 /* attrelid */, entityNamesMap.get(pgClassOid));
        replace.accept(2 /* atttypid */, entityNamesMap.get(pgTypeOid));
        break;
      case "pg_description":
      case "pg_shdescription":
      case "pg_init_privs":
        replaceByClass.accept(1 /* classoid */, 0 /* objoid */);
        break;
      case "pg_depend":
        replaceByClass.accept(0 /* classid */, 1 /* objid */);
        replaceByClass.accept(3 /* refclassid */, 4 /* refobjid */);
        break;
      case "pg_rewrite":
        replace.accept(2 /* ev_class */, entityNamesMap.get(pgClassOid));
        simplifyPgNodeTree.accept(7 /* ev_action */);
        break;
      case "pg_constraint":
        replace.accept(2 /* connamespace */, entityNamesMap.get(pgNamespaceOid));
        replace.accept(9 /* contypid */, entityNamesMap.get(pgTypeOid));
        break;
      case "pg_language":
        replace.accept(5 /* lanplcallfoid */, entityNamesMap.get(pgProcOid));
        replace.accept(6 /* laninline */, entityNamesMap.get(pgProcOid));
        replace.accept(7 /* lanvalidator */, entityNamesMap.get(pgProcOid));
        break;
      case "pg_proc":
        replace.accept(2 /* pronamespace */, entityNamesMap.get(pgNamespaceOid));
        replace.accept(4 /* prolang */, entityNamesMap.get(pgLanguageOid));
        simplifyPgNodeTree.accept(23 /* proargdefaults */);
        break;
      case "pg_ts_dict":
        replace.accept(4 /* dicttemplate */, entityNamesMap.get(pgTsTemplateOid));
        break;
      case "pg_ts_config_map":
        replace.accept(0 /* mapcfg */, entityNamesMap.get(pgTsConfigOid));
        replace.accept(3 /* mapdict */, entityNamesMap.get(pgTsDictOid));
        break;
      case "pg_foreign_data_wrapper":
        replace.accept(3 /* fdwhandler */, entityNamesMap.get(pgProcOid));
        replace.accept(4 /* fdwvalidator */, entityNamesMap.get(pgProcOid));
        break;
      case "pg_foreign_server":
        replace.accept(3 /* srvfdw */, entityNamesMap.get(pgForeignDataWrapperOid));
        break;
      case "pg_foreign_table":
        replace.accept(0 /* ftrelid */, entityNamesMap.get(pgClassOid));
        replace.accept(1 /* ftserver */, entityNamesMap.get(pgForeignServerOid));
        break;
      default:
        return copy;
    }
    Collections.sort(copy);
    return copy;
  }

  private void runMigrations(boolean useSingleConnection) throws Exception {
    // Set upgrade timeout to 7 (11) minutes, adjusted.
    // Single-connection upgrade takes longer because of new connection overhead.
    long timeoutMs = BuildTypeUtil.adjustTimeout((useSingleConnection ? 11 : 7) * 60 * 1000);
    List<String> command = new ArrayList<>(Arrays.asList(
        TestUtils.findBinary("yb-admin"),
        "--master_addresses",
        masterAddresses,
        "-timeout_ms",
        String.valueOf(timeoutMs),
        "upgrade_ysql"));
    if (useSingleConnection) {
      command.add("use_single_connection");
    }
    List<String> lines = runProcess(command);
    String joined = String.join("\n", lines);
    if (!joined.toLowerCase().contains("successfully upgraded")) {
      throw new IllegalStateException("Unexpected migrations result: " + joined);
    }

    // upgrade_ysql applies migrations through a single tserver. Other tservers learn about new
    // catalog versions from master only on their next heartbeat.
    // Wait for the heartbeat to propagate to ensure that backends on other tservers don't have a
    // stale catalog version. This is useful in tests where such backends issue DDLs soon after the
    // migrations to test the upgrade.
    waitForTServerHeartbeat();
  }

  private void setupGeoPartitioning() throws Exception {
    // Setup tablespaces and tables to emulate a geo-partitioned setup.
    try (Statement stmt = connection.createStatement()) {
      for (Map<String, String> tserverPlacement : perTserverZonePlacementFlags) {
        String cloud = tserverPlacement.get("placement_cloud");
        String region = tserverPlacement.get("placement_region");
        String zone = tserverPlacement.get("placement_zone");
        String suffix = cloud + "_" + region + "_" + zone;

        stmt.execute(
            "CREATE TABLESPACE tablespace_" + suffix + " WITH (replica_placement=" +
            "'{\"num_replicas\": 1, \"placement_blocks\":" +
            "[{\"cloud\":\"" + cloud + "\",\"region\":\"" + region + "\",\"zone\":\"" + zone +
            "\",\"min_num_replicas\":1}]}')");
        stmt.execute("CREATE TABLE table_" + suffix + " (a int) TABLESPACE tablespace_" + suffix);
      }
    }

    // Wait for tablespace info to be refreshed in load balancer.
    Thread.sleep(MASTER_REFRESH_TABLESPACE_INFO_SECS * 1000); // TODO(esheng) 2x?

    int expectedTServers = miniCluster.getTabletServers().size() + 1;
    miniCluster.startTServer(perTserverZonePlacementFlags.get(1));
    miniCluster.waitForTabletServers(expectedTServers);

    // Wait for loadbalancer to run.
    assertTrue(miniCluster.getClient().waitForLoadBalancerActive(
      MASTER_LOAD_BALANCER_WAIT_TIME_MS));

    // Wait for load balancer to become idle.
    assertTrue(miniCluster.getClient().waitForLoadBalance(Long.MAX_VALUE, expectedTServers));
  }

  @Test
  public void updatePgNodeTreeType() throws Exception {
    try (Connection conn = customDbCb.connect();
        Statement stmt = conn.createStatement()) {
      setSystemRelsModificationGuc(stmt, true);

      String value = "({CONST :consttype 16 :consttypmod -1 :constcollid 0 :constlen 1 "
          + ":constbyval true :constisnull false :location -1 :constvalue 1 [ 0 0 0 0 0 0 0 0 ]})";
      String condition = "WHERE proname = 'yb_is_database_colocated' AND pronamespace = "
          + "'pg_catalog'::regnamespace";
      String ddlSql = "UPDATE pg_catalog.pg_proc SET proargdefaults = '" + value + "' " + condition;
      executeSystemTableDml(stmt, ddlSql);
      assertQuery(stmt, "SELECT proargdefaults FROM pg_catalog.pg_proc " + condition,
          new Row(value));

    }
  }
}
