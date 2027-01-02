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

import static org.yb.AssertionWrappers.*;

import com.google.common.collect.ImmutableMap;
import com.google.common.net.HostAndPort;
import com.google.protobuf.ByteString;

import com.yugabyte.util.PSQLException;

import java.sql.Connection;
import java.sql.SQLException;
import java.sql.Statement;
import java.util.*;
import java.util.concurrent.BrokenBarrierException;
import java.util.concurrent.CyclicBarrier;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.stream.Collectors;
import java.util.stream.Stream;

import org.junit.*;
import org.junit.runner.RunWith;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;

import org.yb.CommonNet;
import org.yb.CommonNet.CloudInfoPB;
import org.yb.YBTestRunner;
import org.yb.client.*;
import org.yb.minicluster.MiniYBCluster;

@RunWith(value = YBTestRunner.class)
public class TestTablespaceProperties extends BaseTablespaceTest {
  private static final Logger LOG = LoggerFactory.getLogger(TestTablespaceProperties.class);

  @Override
  public int getTestMethodTimeoutSec() {
    return getPerfMaxRuntime(1500, 1700, 2000, 2000, 2000);
  }

  @Before
  public void setupTablespaces() {
    customTablespace.dropIfExists(connection);
    customTablespace.create(connection);
  }

  /*
   * Basic Tests
   */
  @Test
  public void sanityTest() throws Exception {
    YBClient client = miniCluster.getClient();

    // Set required YB-Master flags.
    for (HostAndPort hp : miniCluster.getMasters().keySet()) {
      assertTrue(client.setFlag(hp, "enable_ysql_tablespaces_for_placement", "true"));
    }

    createTestData("sanity_test");

    // Verify that the table was created and its tablets were placed
    // according to the tablespace replication info.
    LOG.info("Verify whether tablet replicas were placed correctly at creation time");
    verifyPlacement(false /* skipTransactionTables */);

    // Wait for tablespace info to be refreshed in load balancer.
    Thread.sleep(2 * 1000 * MASTER_REFRESH_TABLESPACE_INFO_SECS);

    addTserversAndWaitForLB();

    // Verify that the loadbalancer also placed the tablets of the table based on the
    // tablespace replication info.
    LOG.info(
        "Verify whether the load balancer maintained the placement of tablet replicas"
            + " after TServers were added");
    verifyPlacement(false /* skipTransactionTables */);

    // Trigger a master leader change.
    LeaderStepDownResponse resp = client.masterLeaderStepDown();
    assertFalse(resp.hasError());

    Thread.sleep(10 * MiniYBCluster.TSERVER_HEARTBEAT_INTERVAL_MS);

    LOG.info("Verify that tablets have been placed correctly even after master leader changed");
    verifyPlacement(false /* skipTransactionTables */);
  }

  @Test
  public void testAlterTablespacePlacementMovesExistingObjects() throws Exception {
    Tablespace alteredTablespace = new Tablespace(tablespaceName, Arrays.asList(2, 3));
    String tableName = "alter_tsp_base";
    String indexName = "alter_tsp_idx";
    String matViewName = "alter_tsp_mv";
    String tablegroupName = "alter_tsp_tgroup";
    String tablegroupTableName = "alter_tsp_tgroup_tbl";
    String partitionedTableName = "alter_tsp_part";
    String partitionName1 = "alter_tsp_part_p1";
    String partitionName2 = "alter_tsp_part_p2";
    // The partitioned parent does not own tablets, so verify its partitions.
    List<String> relations = Arrays.asList(
        tableName, indexName, matViewName, tablegroupTableName, partitionName1, partitionName2);

    try (Statement setupStatement = connection.createStatement()) {
      setupStatement.execute(String.format(
          "CREATE TABLE %s (a int) TABLESPACE %s", tableName, tablespaceName));
      setupStatement.execute(String.format(
          "CREATE INDEX %s ON %s(a) TABLESPACE %s", indexName, tableName, tablespaceName));
      setupStatement.execute(String.format(
          "CREATE MATERIALIZED VIEW %s TABLESPACE %s AS SELECT * FROM %s",
          matViewName, tablespaceName, tableName));
      setupStatement.execute(String.format(
          "CREATE TABLEGROUP %s TABLESPACE %s", tablegroupName, tablespaceName));
      setupStatement.execute(String.format(
          "CREATE TABLE %s (a int) TABLEGROUP %s", tablegroupTableName, tablegroupName));
      setupStatement.execute(String.format(
          "CREATE TABLE %s (a int) PARTITION BY RANGE (a) TABLESPACE %s",
          partitionedTableName, tablespaceName));
      setupStatement.execute(String.format(
          "CREATE TABLE %s PARTITION OF %s FOR VALUES FROM (0) TO (100) TABLESPACE %s",
          partitionName1, partitionedTableName, tablespaceName));
      setupStatement.execute(String.format(
          "CREATE TABLE %s PARTITION OF %s FOR VALUES FROM (100) TO (200) TABLESPACE %s",
          partitionName2, partitionedTableName, tablespaceName));
    }

    try {
      verifyPlacement(relations, customTablespace);

      try (Statement alterStatement = connection.createStatement()) {
        alterStatement.execute(String.format(
            "ALTER TABLESPACE %s SET (replica_placement='%s')",
            tablespaceName, alteredTablespace.toJson()));
      }

      Thread.sleep(2 * 1000 * MASTER_REFRESH_TABLESPACE_INFO_SECS);
      assertTrue(miniCluster.getClient().waitForLoadBalance(
          MASTER_LOAD_BALANCER_WAIT_TIME_MS, miniCluster.getTabletServers().size()));
      verifyPlacement(relations, alteredTablespace);

      try (Statement resetStatement = connection.createStatement()) {
        resetStatement.execute(String.format(
            "ALTER TABLESPACE %s RESET (replica_placement)", tablespaceName));
      }

      Thread.sleep(2 * 1000 * MASTER_REFRESH_TABLESPACE_INFO_SECS);
      assertTrue(miniCluster.getClient().waitForLoadBalance(
          MASTER_LOAD_BALANCER_WAIT_TIME_MS, miniCluster.getTabletServers().size()));
      verifyPlacement(relations, defaultTablespace);
    } finally {
      try (Statement cleanupStatement = connection.createStatement()) {
        cleanupStatement.execute(String.format("DROP TABLE IF EXISTS %s", tablegroupTableName));
        cleanupStatement.execute(String.format("DROP TABLEGROUP IF EXISTS %s", tablegroupName));
        cleanupStatement.execute(String.format("DROP MATERIALIZED VIEW IF EXISTS %s", matViewName));
        cleanupStatement.execute(String.format(
            "DROP TABLE IF EXISTS %s CASCADE", partitionedTableName));
        cleanupStatement.execute(String.format("DROP TABLE IF EXISTS %s CASCADE", tableName));
        cleanupStatement.execute(String.format(
            "ALTER TABLESPACE %s SET (replica_placement='%s')",
            tablespaceName, customTablespace.toJson()));
      }
    }
  }

  @Test
  public void testDisabledTablespaces() throws Exception {
    // Create some tables with custom and default placements.
    // These tables will be placed according to their tablespaces
    // by the create table path.
    createTestData("pre_disabling_tblspcs");

    // Disable tablespaces
    YBClient client = miniCluster.getClient();
    for (HostAndPort hp : miniCluster.getMasters().keySet()) {
      assertTrue(client.setFlag(hp, "enable_ysql_tablespaces_for_placement", "false"));
    }

    // At this point, since tablespaces are disabled, the LB will detect that the older
    // tables have not been correctly placed. Wait until the load balancer is active.
    waitForLoadBalancer();

    // Now create some new tables. The table creation path will place these
    // tables according to the cluster config.
    createTestData("disabled_tablespace_test");

    // Verify that both the table creation path and load balancer have placed all the tables
    // based on cluster config.
    LOG.info("Verify placement of tablets after tablespaces have been disabled");
    verifyDefaultPlacementForAll();
  }

  @Test
  public void testLBTablespacePlacement() throws Exception {
    // This test disables using tablespaces at creation time. Thus, the tablets of the table will be
    // incorrectly placed based on cluster config at creation time, and we will rely on the LB to
    // correctly place the table based on its tablespace.
    // Set master flags.
    YBClient client = miniCluster.getClient();
    for (HostAndPort hp : miniCluster.getMasters().keySet()) {
      assertTrue(client.setFlag(hp, "enable_ysql_tablespaces_for_placement", "false"));
    }

    createTestData("test_lb_placement");

    for (HostAndPort hp : miniCluster.getMasters().keySet()) {
      assertTrue(client.setFlag(hp, "enable_ysql_tablespaces_for_placement", "true"));
    }

    // Since the tablespace-id was not checked during creation, the tablet replicas
    // would have been placed wrongly. This condition will be detected by the load
    // balancer. Wait until it starts running to fix these wrongly placed tablets.
    waitForLoadBalancer();

    // Verify that the loadbalancer placed the tablets of the table based on the
    // tablespace replication info. Skip checking transaction tables, as they would
    // not have been created when tablespaces were disabled.
    LOG.info(
        "Verify whether tablet replicas placed incorrectly at creation time are moved to "
            + "their appropriate placement by the load balancer");
    verifyPlacement(true /* skipTransactionTables */);
  }

  @Test
  public void negativeTest() throws Exception {
    // Create tablespaces with invalid placement.
    try (Statement setupStatement = connection.createStatement()) {
      // Create a tablespace specifying a cloud that does not exist.
      Tablespace invalid_tblspc =
          new Tablespace(
              "invalid_tblspc",
              2,
              Arrays.asList(
                  new PlacementBlock(2), new PlacementBlock("cloud3", "region1", "zone1", 1)));
      invalid_tblspc.create(connection);

      // Create a tablespace wherein the individual min_num_replicas can be
      // satisfied, but the total replication factor cannot.
      Tablespace insufficient_rf_tblspc =
          new Tablespace(
              "insufficient_rf_tblspc",
              5,
              Arrays.asList(new PlacementBlock(1), new PlacementBlock(2)));
      insufficient_rf_tblspc.create(connection);

      // Create a valid tablespace.
      Tablespace valid_tblspc = new Tablespace("valid_tblspc", Arrays.asList(1, 2));
      valid_tblspc.create(connection);

      // Create a table that can be used for the index test below.
      setupStatement.execute("CREATE TABLE negativeTestTable (a int)");
    }

    final String not_enough_tservers_msg = "Not enough tablet servers in the requested placements";

    // Test creation of table in invalid tablespace.
    executeAndAssertErrorThrown(
        "CREATE TABLE invalidPlacementTable (a int) TABLESPACE invalid_tblspc",
        not_enough_tservers_msg);

    // Test creation of index in invalid tablespace.
    executeAndAssertErrorThrown(
        "CREATE INDEX invalidPlacementIdx ON negativeTestTable(a) TABLESPACE invalid_tblspc",
        not_enough_tservers_msg);

    // Test creation of tablegroup in invalid tablespace.
    executeAndAssertErrorThrown(
        "CREATE TABLEGROUP invalidPlacementTablegroup TABLESPACE invalid_tblspc",
        not_enough_tservers_msg);

    // Test creation of table when the replication factor cannot be satisfied.
    executeAndAssertErrorThrown(
        "CREATE TABLE insufficentRfTable (a int) TABLESPACE insufficient_rf_tblspc",
        not_enough_tservers_msg);

    // Test creation of tablegroup when the replication factor cannot be satisfied.
    executeAndAssertErrorThrown(
        "CREATE TABLEGROUP insufficientRfTablegroup TABLESPACE insufficient_rf_tblspc",
        not_enough_tservers_msg);

    // Test creation of index when the replication factor cannot be satisfied.
    executeAndAssertErrorThrown(
        "CREATE INDEX invalidPlacementIdx ON negativeTestTable(a) "
            + "TABLESPACE insufficient_rf_tblspc",
        not_enough_tservers_msg);

    // Test creation of materialized view when the replication factor cannot be satisfied.
    executeAndAssertErrorThrown(
        "CREATE MATERIALIZED VIEW invalidPlacementMv TABLESPACE insufficient_rf_tblspc AS "
            + "SELECT * FROM negativeTestTable",
        not_enough_tservers_msg);

    // Test ALTER ... SET TABLESPACE

    // Create a table, index, and materialized view in the valid tablespace.
    try (Statement setupStatement = connection.createStatement()) {
      setupStatement.execute("CREATE TABLE validPlacementTable (a int) TABLESPACE valid_tblspc");
      setupStatement.execute(
          "CREATE INDEX validPlacementIdx ON validPlacementTable(a) TABLESPACE valid_tblspc");
      setupStatement.execute(
          "CREATE MATERIALIZED VIEW validPlacementMv TABLESPACE valid_tblspc AS "
              + "SELECT * FROM validPlacementTable");
    }

    // Test ALTER ... SET TABLESPACE to invalid tablespace.
    executeAndAssertErrorThrown(
        "ALTER TABLE validPlacementTable SET TABLESPACE invalid_tblspc", not_enough_tservers_msg);

    executeAndAssertErrorThrown(
        "ALTER INDEX validPlacementIdx SET TABLESPACE invalid_tblspc", not_enough_tservers_msg);

    executeAndAssertErrorThrown(
        "ALTER MATERIALIZED VIEW validPlacementMv SET TABLESPACE invalid_tblspc",
        not_enough_tservers_msg);

    // Test ALTER ... SET TABLESPACE to insufficient replication factor tablespace.
    executeAndAssertErrorThrown(
        "ALTER TABLE validPlacementTable SET TABLESPACE insufficient_rf_tblspc",
        not_enough_tservers_msg);

    executeAndAssertErrorThrown(
        "ALTER INDEX validPlacementIdx SET TABLESPACE insufficient_rf_tblspc",
        not_enough_tservers_msg);

    executeAndAssertErrorThrown(
        "ALTER MATERIALIZED VIEW validPlacementMv SET TABLESPACE insufficient_rf_tblspc",
        not_enough_tservers_msg);

    Tablespace invalidAlterPlacement = new Tablespace(
        "invalid_alter_tblspc",
        2,
        Arrays.asList(new PlacementBlock(2), new PlacementBlock("cloud3", "region1", "zone1", 1)));
    executeAndAssertErrorThrown(
        String.format(
            "ALTER TABLESPACE valid_tblspc SET (replica_placement='%s')",
            invalidAlterPlacement.toJson()),
        not_enough_tservers_msg);

    try (Statement setupStatement = connection.createStatement()) {
      setupStatement.execute("CREATE TABLESPACE alter_validation_tblspc LOCATION '/data'");
    }
    executeAndAssertErrorThrown(
        "ALTER TABLESPACE alter_validation_tblspc "
            + "SET (replica_placement='[{\"cloud\"}]')",
        "JSON parsing of live placement option failed");
    Tablespace readReplicaAlterTblspc =
        new Tablespace("read_replica_alter_tblspc", Collections.singletonList(1));
    executeAndAssertErrorThrown(
        String.format(
            "ALTER TABLESPACE alter_validation_tblspc SET (read_replica_placement='%s')",
            readReplicaAlterTblspc.toJson()),
        "read_replica_placement option requires replica_placement to be set");
    Tablespace validAlterValidationTblspc =
        new Tablespace("valid_alter_validation_tblspc", Arrays.asList(1, 2));
    try (Statement setupStatement = connection.createStatement()) {
      setupStatement.execute(String.format(
          "ALTER TABLESPACE alter_validation_tblspc SET (replica_placement='%s', " +
              "read_replica_placement='%s')",
          validAlterValidationTblspc.toJson(), readReplicaAlterTblspc.toJson()));
    }
    executeAndAssertErrorThrown(
        "ALTER TABLESPACE alter_validation_tblspc RESET (replica_placement)",
        "read_replica_placement option requires replica_placement to be set");
    try (Statement cleanupStatement = connection.createStatement()) {
      cleanupStatement.execute("DROP TABLESPACE alter_validation_tblspc");
    }
  }

  /*
   * Colocation Tests
   */
  @Test
  public void disallowTableSpaceForIndexOnColocatedTables() throws Exception {
    String customTablegroup = "test_custom_tablegroup";
    final String tablespaceClause = "TABLESPACE " + tablespaceName;
    try (Statement setupStatement = connection.createStatement()) {
      setupStatement.execute(
          String.format("CREATE TABLEGROUP %s %s", customTablegroup, tablespaceClause));

      setupStatement.execute("CREATE TABLE t (a INT, b FLOAT) TABLEGROUP " + customTablegroup);

      // Verify that tablespace cannot be set for an index during creation.
      String errorMsg = "TABLESPACE is not supported for indexes on colocated tables.";
      executeAndAssertErrorThrown("CREATE INDEX t_idx2 ON t(b) " + tablespaceClause, errorMsg);
    }
  }

  @Test
  public void allowTableSpaceForIndexOnColocatedTables() throws Exception {

    // Set the flags to enable colocation with tablespaces.
    YBClient client = miniCluster.getClient();

    // Set required YB-Master flags.
    for (HostAndPort hp : miniCluster.getMasters().keySet()) {
      assertTrue(client.setFlag(hp, "enable_ysql_tablespaces_for_placement", "true"));
    }

    final String tablespaceClause = "TABLESPACE " + tablespaceName;
    final String defaultTablespaceClause = "TABLESPACE " + tablespaceName;
    try (Statement setupStatement = connection.createStatement()) {

      setupStatement.execute("CREATE TABLE t (a INT, b FLOAT) " + tablespaceClause);

      // Verify that tablespace can be set for an index during creation.
      setupStatement.execute("CREATE INDEX t_idx2 ON t(b) " + tablespaceClause);

      // Verify that tablespace can be set for an index, independent of the base
      setupStatement.execute("CREATE INDEX t_idx3 ON t(b) " + defaultTablespaceClause);

      // Verify that tablespace can be set for an index during alter.
      setupStatement.execute("CREATE INDEX t_idx1 ON t(a)");
      setupStatement.execute("ALTER INDEX t_idx1 SET " + tablespaceClause);
    }
  }

  @Test
  public void testTablesOptOutOfColocation() throws Exception {
    final String dbname = "testdatabase";
    try (Statement stmt = connection.createStatement()) {
      stmt.execute(String.format("CREATE DATABASE %s COLOCATED=TRUE", dbname));
    }

    final String colocatedTableName = "colocated_table";
    final String nonColocatedTable = "colocation_opt_out_table";
    final String nonColocatedIndex = "colocation_opt_out_idx";
    final String tablespaceClause = "TABLESPACE " + tablespaceName;
    try (Connection connection2 = getConnectionBuilder().withDatabase(dbname).connect();
        Statement stmt = connection2.createStatement()) {
      stmt.execute(
          String.format(
              "CREATE TABLE %s (h INT PRIMARY KEY, a INT, b FLOAT) WITH (colocated = false) %s",
              nonColocatedTable, tablespaceClause));
      stmt.execute(
          String.format(
              "CREATE INDEX %s ON %s (a) %s",
              nonColocatedIndex, nonColocatedTable, tablespaceClause));
      stmt.execute(
          String.format("CREATE TABLE %s (h INT PRIMARY KEY, a INT, b FLOAT)", colocatedTableName));
    }

    verifyTablePlacement(nonColocatedTable, customTablespace);
    verifyTablePlacement(nonColocatedIndex, customTablespace);

    // Test that ALTER ... SET TABLESPACE works on the non-colocated table/index.
    Tablespace ts1 = new Tablespace("tablespaceOptOutColocation", Collections.singletonList(1));
    ts1.create(connection);

    try (Connection connection2 = getConnectionBuilder().withDatabase(dbname).connect();
        Statement stmt = connection2.createStatement()) {
      stmt.execute(String.format("ALTER TABLE %s SET TABLESPACE %s", nonColocatedTable, ts1.name));
      stmt.execute(String.format("ALTER INDEX %s SET TABLESPACE %s", nonColocatedIndex, ts1.name));
    }

    waitForTablePlacement(nonColocatedTable, ts1);
    waitForTablePlacement(nonColocatedIndex, ts1);
  }

  @Test
  public void testTableRewrite() throws Exception {
    final String dbname = "testdatabase";
    try (Statement stmt = connection.createStatement()) {
      stmt.execute(String.format("CREATE DATABASE %s COLOCATED=TRUE", dbname));
    }
    final String nonColocatedTable = "colocation_opt_out_table";
    final String nonColocatedIndex = "colocation_opt_out_idx";
    final String regularTable = "testtable";
    final String regularIndex = "testindex";
    final String tablespaceClause = "TABLESPACE " + tablespaceName;

    String[] databases = {dbname, "yugabyte"};
    String[] tables = {nonColocatedTable, regularTable};
    String[] indexes = {nonColocatedIndex, regularIndex};

    for (int i = 0; i < databases.length; i++) {
      try (Connection connection2 = getConnectionBuilder().withDatabase(databases[i]).connect();
        Statement stmt = connection2.createStatement()) {
        stmt.execute(
          String.format(
            "CREATE TABLE %s (h INT, a INT) WITH (colocated = false) %s",
            tables[i], tablespaceClause));
        stmt.execute(
          String.format(
            "CREATE INDEX %s ON %s (a) %s",
            indexes[i], tables[i], tablespaceClause));
        // Perform table rewrite.
        stmt.execute(
          String.format(
            "ALTER TABLE %s ADD PRIMARY KEY (h)",
            tables[i], tables[i]));
      }
      verifyTablePlacement(tables[i], customTablespace);
      verifyTablePlacement(indexes[i], customTablespace);
    }

    // Master failover can outlast the default 30s ysql lease in slow builds; an expired lease
    // kills all pg sessions, including the test connection.
    YBClient client = miniCluster.getClient();
    for (HostAndPort hp : miniCluster.getMasters().keySet()) {
      assertTrue(client.setFlag(hp, "master_ysql_operation_lease_ttl_ms", "90000"));
    }
    // Wait for tservers to refresh their leases with the new TTL.
    Thread.sleep(5000);

    findAndKillMasterLeader();
    waitForMasterLeader(MASTER_LEADER_TIMEOUT_MS);

    // Test that ALTER ... SET TABLESPACE works after table rewrite + master failover.
    Tablespace ts2 = new Tablespace("tablespace_2", Collections.singletonList(1));
    ts2.create(connection);

    for (int i = 0; i < databases.length; i++) {
      try (Connection connection2 = getConnectionBuilder().withDatabase(databases[i]).connect();
        Statement stmt = connection2.createStatement()) {
      stmt.execute(String.format("ALTER TABLE %s SET TABLESPACE %s", tables[i], ts2.name));
      stmt.execute(String.format("ALTER INDEX %s SET TABLESPACE %s", indexes[i], ts2.name));
      }
      waitForTablePlacement(tables[i], ts2);
      waitForTablePlacement(indexes[i], ts2);
    }
  }

  @Test
  public void readReplicaWithTablespaces() throws Exception {
    final YBClient client = miniCluster.getClient();
    // Set required YB-Master flags.
    for (HostAndPort hp : miniCluster.getMasters().keySet()) {
      assertTrue(client.setFlag(hp, "enable_ysql_tablespaces_for_placement", "true"));
    }

    createTestData("read_replica");
    int expectedTServers = miniCluster.getTabletServers().size() + 1;

    LOG.info("Adding a TServer for read-replica cluster");
    PlacementBlock zone1 = new PlacementBlock(1);
    Map<String, String> readReplicaPlacement = new HashMap<>(zone1.toPlacementMap());
    readReplicaPlacement.put("placement_uuid", "readcluster");
    miniCluster.startTServer(readReplicaPlacement);
    miniCluster.waitForTabletServers(expectedTServers);

    CloudInfoPB cloudInfo0 =
        CloudInfoPB.newBuilder()
            .setPlacementCloud("cloud1")
            .setPlacementRegion("region1")
            .setPlacementZone("zone1")
            .build();

    CommonNet.PlacementBlockPB placementBlock0 =
        CommonNet.PlacementBlockPB.newBuilder()
            .setCloudInfo(cloudInfo0)
            .setMinNumReplicas(1)
            .build();

    List<CommonNet.PlacementBlockPB> placementBlocksLive =
        new ArrayList<CommonNet.PlacementBlockPB>();
    placementBlocksLive.add(placementBlock0);

    List<CommonNet.PlacementBlockPB> placementBlocksReadOnly =
        new ArrayList<CommonNet.PlacementBlockPB>();
    placementBlocksReadOnly.add(placementBlock0);

    CommonNet.PlacementInfoPB livePlacementInfo =
        CommonNet.PlacementInfoPB.newBuilder()
            .addAllPlacementBlocks(placementBlocksLive)
            .setNumReplicas(1)
            .setPlacementUuid(ByteString.copyFromUtf8(""))
            .build();

    CommonNet.PlacementInfoPB readOnlyPlacementInfo =
        CommonNet.PlacementInfoPB.newBuilder()
            .addAllPlacementBlocks(placementBlocksReadOnly)
            .setNumReplicas(1)
            .setPlacementUuid(ByteString.copyFromUtf8("readcluster"))
            .build();

    List<CommonNet.PlacementInfoPB> readOnlyPlacements =
        Arrays.asList(readOnlyPlacementInfo);

    ModifyClusterConfigReadReplicas readOnlyOperation =
        new ModifyClusterConfigReadReplicas(client, readOnlyPlacements);
    ModifyClusterConfigLiveReplicas liveOperation =
        new ModifyClusterConfigLiveReplicas(client, livePlacementInfo);

    try {
      LOG.info("Setting read only cluster configuration");
      readOnlyOperation.doCall();

      LOG.info("Setting cluster configuration for live replicas");
      liveOperation.doCall();
    } catch (Exception e) {
      LOG.warn("Failed with error:", e);
      assertTrue(false);
    }

    // Each placement change below is awaited by polling for the expected placement, not with
    // waitForLoadBalancer(): the load balancer can go active and idle before
    // waitForLoadBalancerActive() polls.
    for (final String table : tablesWithDefaultPlacement) {
      waitForAssertion(() -> verifyPlacementForReadReplica(table));
    }

    // The default tables moving shows the balancer saw the new config. Waiting for idle (not
    // active) bounds its current run before checking that custom tables gained no read replicas.
    assertTrue(miniCluster.getClient().waitForLoadBalancerIdle(MASTER_LOAD_BALANCER_WAIT_TIME_MS));
    verifyPlacement(tablesWithCustomPlacement, customTablespace);

    try (Statement alterStatement = connection.createStatement()) {
      alterStatement.execute(String.format(
          "ALTER TABLESPACE %s SET (read_replica_placement='%s')",
          tablespaceName, new Tablespace(
              "read_replica_tablespace", Collections.singletonList(1)).toJson()));
    }
    List<String> customTablesWithoutTransactionTable = tablesWithCustomPlacement.stream()
        .filter(table -> !table.contains("transaction"))
        .collect(Collectors.toList());
    for (final String table : customTablesWithoutTransactionTable) {
      waitForAssertion(
          () -> verifyPlacementForReadReplica(table, customTablespace.numReplicas, 1));
    }

    try (Statement alterStatement = connection.createStatement()) {
      alterStatement.execute(String.format(
          "ALTER TABLESPACE %s RESET (read_replica_placement)", tablespaceName));
    }
    for (final String table : tablesWithCustomPlacement) {
      waitForTablePlacement(table, customTablespace);
    }

    // Alter tables with custom tablespaces to move to pg_default.
    List<String> movedTables = moveCreatedTestDataToDefaultTablespace("read_replica");

    for (final String table : movedTables) {
      waitForAssertion(() -> verifyPlacementForReadReplica(table));
    }
  }

  void verifyPlacementForReadReplica(final String table) throws Exception {
    verifyPlacementForReadReplica(table, 1 /* expectedLiveReplicas */,
        1 /* expectedReadReplicas */);
  }

  void verifyPlacementForReadReplica(
      final String table, int expectedLiveReplicas, int expectedReadReplicas) throws Exception {
    LOG.info("Verifying placement for read replica for table " + table);
    final YBClient client = miniCluster.getClient();
    client.waitForReplicaCount(
        getTableFromName(table), expectedLiveReplicas + expectedReadReplicas, DEFAULT_TIMEOUT_MS);

    List<LocatedTablet> tabletLocations =
        getTableFromName(table).getTabletsLocations(DEFAULT_TIMEOUT_MS);

    // Get tablets for table.
    for (LocatedTablet tablet : tabletLocations) {
      List<LocatedTablet.Replica> replicas = tablet.getReplicas();

      long readReplicas =
          replicas.stream().filter(replica -> replica.getRole().contains("READ_REPLICA")).count();

      long liveReplicas = replicas.size() - readReplicas;

      assertEquals(expectedLiveReplicas, liveReplicas);
      assertEquals(expectedReadReplicas, readReplicas);
    }
  }

  @Test
  public void testAlterTableSetTablespace() throws Exception {
    String tableName = "testtable";
    String indexName = "testindex";
    String matViewName = "testmatview";
    try (Statement setupStatement = connection.createStatement()) {
      // Create table.
      setupStatement.execute(String.format("CREATE TABLE %s (a SERIAL)", tableName));

      // Create index.
      setupStatement.execute(String.format("CREATE INDEX %s ON %s(a)", indexName, tableName));

      // Create materialized view.
      setupStatement.execute(
          String.format("CREATE MATERIALIZED VIEW %s AS SELECT * FROM %s", matViewName, tableName));
    }

    // Verify placement.
    LOG.info("Verifying whether tablet replicas were placed correctly at creation time");
    verifyTablePlacement(tableName, defaultTablespace);
    verifyTablePlacement(indexName, defaultTablespace);
    verifyTablePlacement(matViewName, defaultTablespace);

    // Alter tablespace.
    try (Statement setupStatement = connection.createStatement()) {
      // Alter table set tablespace.
      setupStatement.execute(
          String.format("ALTER TABLE %s SET TABLESPACE %s", tableName, tablespaceName));
      // Alter index set tablespace.
      setupStatement.execute(
          String.format("ALTER INDEX %s SET TABLESPACE %s", indexName, tablespaceName));

      // Alter materialized view set tablespace.
      setupStatement.execute(
          String.format(
              "ALTER MATERIALIZED VIEW %s SET TABLESPACE %s", matViewName, tablespaceName));
    }

    // Verify placement.
    LOG.info("Verifying whether tablet replicas were placed correctly after alter");
    waitForTablePlacement(tableName, customTablespace);
    waitForTablePlacement(indexName, customTablespace);
    waitForTablePlacement(matViewName, customTablespace);

    // Refresh materialized view.
    try (Statement setupStatement = connection.createStatement()) {
      setupStatement.execute(String.format("REFRESH MATERIALIZED VIEW %s", matViewName));
    }

    // Verify placement.
    LOG.info("Verifying whether tablet replicas were placed correctly after REFRESH");
    verifyTablePlacement(matViewName, customTablespace);
  }

  /** Test ALTER TABLE SET TABLESPACE running concurrently with the load balancer. */
  @Test
  public void testAlterConcurrentWithLoadBalancer() throws Exception {
    String tableName = "testtable";
    String indexName = "testindex";
    String matViewName = "testmatview";
    try (Statement setupStatement = connection.createStatement()) {
      // Create table.
      setupStatement.execute(String.format("CREATE TABLE %s (a SERIAL)", tableName));

      // Create index.
      setupStatement.execute(String.format("CREATE INDEX %s ON %s(a)", indexName, tableName));

      // Create materialized view.
      setupStatement.execute(
        String.format("CREATE MATERIALIZED VIEW %s AS SELECT * FROM %s", matViewName, tableName));
    }

    // Verify placement.
    LOG.info("Verifying whether tablet replicas were placed correctly at creation time");
    verifyTablePlacement(tableName, defaultTablespace);
    verifyTablePlacement(indexName, defaultTablespace);
    verifyTablePlacement(matViewName, defaultTablespace);

    // Alter tablespace.
    try (Statement setupStatement = connection.createStatement()) {
      // Alter table set tablespace.
      setupStatement.execute(
        String.format("ALTER TABLE %s SET TABLESPACE %s", tableName, tablespaceName));
      // Alter index set tablespace.
      setupStatement.execute(
        String.format("ALTER INDEX %s SET TABLESPACE %s", indexName, tablespaceName));

      // Alter materialized view set tablespace.
      setupStatement.execute(
        String.format(
          "ALTER MATERIALIZED VIEW %s SET TABLESPACE %s", matViewName, tablespaceName));
    }

    LOG.info("Waiting for the loadbalancer to become active...");
    assertTrue(
      miniCluster.getClient().waitForLoadBalancerActive(MASTER_LOAD_BALANCER_WAIT_TIME_MS));

    // Alter tablespace concurrently with the load balancer.
    try (Statement setupStatement = connection.createStatement()) {
      // Alter table set tablespace.
      setupStatement.execute(
        String.format("ALTER TABLE %s SET TABLESPACE %s", tableName, defaultTablespace.name));
      // Alter index set tablespace.
      setupStatement.execute(
        String.format("ALTER INDEX %s SET TABLESPACE %s", indexName, defaultTablespace.name));

      // Alter materialized view set tablespace.
      setupStatement.execute(
        String.format(
          "ALTER MATERIALIZED VIEW %s SET TABLESPACE %s", matViewName, defaultTablespace.name));
    }

    LOG.info("Waiting for the load balancer to become idle...");
    assertTrue(miniCluster.getClient().waitForLoadBalancerIdle(
      MASTER_LOAD_BALANCER_WAIT_TIME_MS));

    // Verify placement.
    LOG.info("Verifying whether tablet replicas were placed correctly after alter");

    verifyTablePlacement(tableName, defaultTablespace);
    verifyTablePlacement(indexName, defaultTablespace);
    verifyTablePlacement(matViewName, defaultTablespace);
  }

  /**
   * Geo-partitioned table test
   *
   * <p>Creates a table with two partitions, each with its own tablespace, then moves one of the
   * partitions to a new tablespace.
   */
  @Test
  public void testTablespacePartitioning() throws Exception {
    // Create original tablespace with a single placement block on cloud1.region1.zone1
    Tablespace ts1 = new Tablespace("testTablespaceZone1", Collections.singletonList(1));
    ts1.create(connection);

    // Create new tablespace with a single placment block on cloud2.region2.zone2
    Tablespace ts2 = new Tablespace("testTablespaceZone2", Collections.singletonList(2));
    ts2.create(connection);

    // Create new tablespace with a single placment block on cloud3.region3.zone3
    Tablespace ts3 = new Tablespace("testTablespaceZone3", Collections.singletonList(3));
    ts3.create(connection);

    // Create a table with two partitions, each with its own tablespace.
    final String table = "geo_partition_test_table";
    try (Statement stmt = connection.createStatement()) {
      // Create partitioned table.
      stmt.execute(String.format("CREATE TABLE %s (a int) PARTITION BY RANGE (a)", table));

      // Create partitions.
      stmt.execute(
          String.format(
              "CREATE TABLE %s_p1 PARTITION OF %s FOR VALUES FROM (0) TO (100) TABLESPACE %s",
              table, table, ts1.name));

      stmt.execute(
          String.format(
              "CREATE TABLE %s_p2 PARTITION OF %s FOR VALUES FROM (100) TO (200) TABLESPACE %s",
              table, table, ts2.name));

      // Create indexes on the partitions.
      stmt.execute(
          String.format(
              "CREATE INDEX %s_idx_p1 ON %s_p1(a) TABLESPACE %s", table, table, ts1.name));

      stmt.execute(
          String.format(
              "CREATE INDEX %s_idx_p2 ON %s_p2(a) TABLESPACE %s", table, table, ts2.name));
    }

    LOG.info("Verifying whether tablet replicas were placed correctly at creation time");
    verifyTablePlacement("geo_partition_test_table_p1", ts1);
    verifyTablePlacement("geo_partition_test_table_p2", ts2);
    verifyTablePlacement("geo_partition_test_table_idx_p1", ts1);
    verifyTablePlacement("geo_partition_test_table_idx_p2", ts2);

    // Execute the ALTER TABLE SET TABLESPACE command
    LOG.info("Moving table to new tablespace" + tablespaceName);
    try (Statement stmt = connection.createStatement()) {
      stmt.execute(String.format("ALTER TABLE %s_p2 SET TABLESPACE %s", table, ts3.name));
      stmt.execute(String.format("ALTER INDEX %s_idx_p2 SET TABLESPACE %s", table, ts3.name));
    }

    LOG.info("Verifying whether tablet replicas were moved to the new tablespace");
    waitForTablePlacement("geo_partition_test_table_p2", ts3);
    waitForTablePlacement("geo_partition_test_table_idx_p2", ts3);

    // Verify that the tablets for the other partition were not moved.
    verifyTablePlacement("geo_partition_test_table_p1", ts1);
    verifyTablePlacement("geo_partition_test_table_idx_p1", ts1);
  }

  @Test
  public void testPartitionIndexTablespaces() throws Exception {
    Tablespace ts1 = new Tablespace("partition_ts1", Collections.singletonList(1));
    Tablespace ts2 = new Tablespace("partition_ts2", Collections.singletonList(2));
    Tablespace ts3 = new Tablespace("partition_ts3", Collections.singletonList(3));
    ts1.create(connection);
    ts2.create(connection);
    ts3.create(connection);

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE TABLE index_part (a int, b int) PARTITION BY RANGE (a)");
      stmt.execute("CREATE TABLE index_part1 PARTITION OF index_part " +
          "FOR VALUES FROM (0) TO (10) TABLESPACE " + ts1.name);
      // Exercise recursion over existing partitions with and without an explicit tablespace.
      stmt.execute("CREATE INDEX index_part_b_idx ON index_part (b) TABLESPACE " + ts3.name);
      stmt.execute("CREATE UNIQUE INDEX index_part_a_b_idx ON index_part (a, b)");
      stmt.execute("CREATE TABLE index_part2 PARTITION OF index_part " +
          "FOR VALUES FROM (10) TO (20) TABLESPACE " + ts2.name);
      stmt.execute("CREATE TABLE index_part3 (a int, b int) TABLESPACE " + ts1.name);
      stmt.execute("ALTER TABLE index_part ATTACH PARTITION index_part3 " +
          "FOR VALUES FROM (20) TO (30)");
      try {
        stmt.execute("SET default_tablespace TO " + ts3.name);
        stmt.execute("CREATE TABLE index_part4 PARTITION OF index_part " +
            "FOR VALUES FROM (30) TO (40) TABLESPACE pg_default");
      } finally {
        stmt.execute("RESET default_tablespace");
      }
    }

    for (String partition : Arrays.asList("index_part1", "index_part3")) {
      verifyPlacement(Arrays.asList(partition, partition + "_b_idx", partition + "_a_b_idx"), ts1);
    }
    verifyPlacement(Arrays.asList("index_part2", "index_part2_b_idx", "index_part2_a_b_idx"), ts2);
    verifyPlacement(
        Arrays.asList("index_part4", "index_part4_b_idx", "index_part4_a_b_idx"), defaultTablespace);
  }

  @Test
  public void testAlterTableSetTablespaceWithPlacementUuid() throws Exception {
    setPlacementUuid("placement_uuid");
    try {
      testAlterTableWithPlacementUuidHelper();
    } finally {
      // Unset the placementUuid for future tests.
      setPlacementUuid("");
    }
  }

  /**
   * Test that we can drop a tablespace after moving all objects out of it
   * using ALTER TABLE SET TABLESPACE.
   */
  @Test
  public void testAlterTableMovesPkAndDropOldTablespace() throws Exception {
    Tablespace src = new Tablespace("ts_pk_src", Collections.singletonList(1));
    Tablespace dst = new Tablespace("ts_pk_dst", Collections.singletonList(1));
    src.create(connection);
    dst.create(connection);

    // Test moving a single object out of a tablespace and then dropping the tablespace.
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE TABLE t_pk (a INT PRIMARY KEY) TABLESPACE " + src.name);
      stmt.execute("ALTER TABLE t_pk SET TABLESPACE " + dst.name);
      stmt.execute("DROP TABLESPACE " + src.name);
    }

    // Test dropping a tablespace after moving all objects out using
    // ALTER TABLE ALL IN TABLESPACE.
    src.create(connection);
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE TABLE t_pk_2 (a INT PRIMARY KEY) TABLESPACE " + src.name);

      stmt.execute("CREATE TABLE t_pk_part (a INT PRIMARY KEY) PARTITION BY RANGE (a) TABLESPACE "
        + src.name);
      stmt.execute(
        "CREATE TABLE t_pk_part_p1 PARTITION OF t_pk_part FOR VALUES FROM (0) TO (100) TABLESPACE "
          + src.name);
      stmt.execute(
        "CREATE TABLE t_pk_part_p2 PARTITION OF t_pk_part FOR VALUES FROM (100) TO (200) "
          + "TABLESPACE " + src.name);
      stmt.execute(
        "CREATE TABLE t_pk_part_p3 PARTITION OF t_pk_part FOR VALUES FROM (200) TO (300);");
    }

    // ALTER TABLE ALL IN TABLESPACE without CASCADE should move all objects out of the tablespace,
    // including the PK index.
    try (Statement stmt = connection.createStatement()) {
      stmt.execute(
        "ALTER TABLE ALL IN TABLESPACE " + src.name + " SET TABLESPACE " + dst.name);
      stmt.execute("DROP TABLESPACE " + src.name);
    }
  }

  private void testAlterTableWithPlacementUuidHelper() throws Exception {
    // Create a table.
    final String testTable = "test_table";
    try (Statement setupStatement = connection.createStatement()) {
      setupStatement.execute(String.format("CREATE TABLE %s (a SERIAL)", testTable));
    }

    LOG.info("Verifying whether tablet replicas were placed correctly at creation time");
    verifyTablePlacement(testTable, defaultTablespace);

    // Execute the ALTER TABLE SET TABLESPACE command
    setupTablespaces();
    LOG.info("Moving test_table to new tablespace " + tablespaceName);
    try (Statement setupStatement = connection.createStatement()) {
      setupStatement.execute(
          String.format("ALTER TABLE %s SET TABLESPACE %s", testTable, tablespaceName));
    }

    LOG.info("Verifying whether tablet replicas were moved to the new tablespace");
    waitForTablePlacement(testTable, customTablespace);
  }
}
