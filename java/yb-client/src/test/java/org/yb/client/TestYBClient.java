// Licensed to the Apache Software Foundation (ASF) under one
// or more contributor license agreements.  See the NOTICE file
// distributed with this work for additional information
// regarding copyright ownership.  The ASF licenses this file
// to you under the Apache License, Version 2.0 (the
// "License"); you may not use this file except in compliance
// with the License.  You may obtain a copy of the License at
//
//   http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing,
// software distributed under the License is distributed on an
// "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
// KIND, either express or implied.  See the License for the
// specific language governing permissions and limitations
// under the License.
//
// The following only applies to changes made to this file as part of YugabyteDB development.
//
// Portions Copyright (c) YugabyteDB, Inc.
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
package org.yb.client;

import com.google.common.net.HostAndPort;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Random;
import java.util.Set;
import java.util.UUID;
import org.junit.After;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.ColumnSchema;
import org.yb.CommonNet.HostPortPB;
import org.yb.CommonTypes.TableType;
import org.yb.CommonTypes.YQLDatabase;
import org.yb.Schema;
import org.yb.Type;
import org.yb.WireProtocol.AppStatusPB;
import org.yb.YBTestRunner;
import org.yb.tserver.TserverTypes.TabletServerErrorPB;
import org.yb.util.Pair;
import org.yb.util.ServerInfo;
import org.yb.util.Timeouts;
import org.yb.minicluster.MiniYBClusterParameters;
import static org.yb.AssertionWrappers.assertEquals;
import static org.yb.AssertionWrappers.assertFalse;
import static org.yb.AssertionWrappers.assertNotEquals;
import static org.yb.AssertionWrappers.assertNotNull;
import static org.yb.AssertionWrappers.assertTrue;
import static org.yb.AssertionWrappers.fail;

@RunWith(value=YBTestRunner.class)
public class TestYBClient extends BaseYBClientTest {
  protected static final Logger LOG = LoggerFactory.getLogger(TestYBClient.class);

  private String tableName;

  @After
  public void tearDownAfter() throws Exception {
    // Destroy client and mini cluster after every test, so that a new one is used for the next
    // test.
    destroyClientAndMiniCluster();
  }

  @Before
  public void setTableName() {
    tableName = TestYBClient.class.getName() + "-" + System.currentTimeMillis();
  }

  private void waitForMasterLeader() throws Exception {
    syncClient.waitForMasterLeader(Timeouts.adjustTimeoutSecForBuildType(10000));
  }

  /**
   * Test load balanced check.
   * @throws Exception
   */
  @Test(timeout = 100000)
  public void testIsLoadBalanced() throws Exception {
    LOG.info("Starting testIsLoadBalanced");
    IsLoadBalancedResponse resp = syncClient.getIsLoadBalanced(0 /* numServers */);
    assertFalse(resp.hasError());
  }

  /**
   * Test load balancer idle check.
   * @throws Exception
   */
  @Test(timeout = 100000)
  public void testIsLoadBalancerIdle() throws Exception {
    LOG.info("Starting testIsLoadBalancerIdle");
    IsLoadBalancerIdleResponse resp = syncClient.getIsLoadBalancerIdle();
    assertFalse(resp.hasError());
  }

  /**
   * Test that we can create and destroy client objects (to catch leaking resources).
   * @throws Exception
   */
  @Test(timeout = 100000)
  public void testClientCreateDestroy() throws Exception {
    LOG.info("Starting testClientCreateDestroy");
    YBClient myClient = null;
    for (int i = 0 ; i < 1000; i++) {
      AsyncYBClient aClient = new AsyncYBClient.AsyncYBClientBuilder(masterAddresses)
                                .build();
      myClient = new YBClient(aClient);
      myClient.close();
      myClient = null;
    }
  }

  /**
   * Test Waiting for load balance, with simulated errors.
   * @throws Exception
   */
  @Test(timeout = 100000)
  public void testWaitForLoadBalance() throws Exception {
    syncClient.injectWaitError();
    boolean isBalanced = syncClient.waitForLoadBalance(Long.MAX_VALUE, 0);
    assertTrue(isBalanced);
  }

  /**
   * Test Waiting for load balancer idle, with simulated errors.
   * @throws Exception
   */
  @Test(timeout = 100000)
  public void testWaitForLoadBalancerIdle() throws Exception {
    syncClient.injectWaitError();
    boolean isIdle = syncClient.waitForLoadBalancerIdle(Long.MAX_VALUE);
    assertTrue(isIdle);
  }

  private void testServerReady(HostAndPort hp, boolean isTserver) throws Exception {
    testServerReady(hp, isTserver, false /* slowMaster */);
  }

  private void testServerReady(HostAndPort hp, boolean isTserver, boolean slowMaster)
      throws Exception {
    IsServerReadyResponse resp = syncClient.isServerReady(hp, isTserver);
    assertFalse(resp.hasError());
    assertEquals(resp.getNumNotRunningTablets(), slowMaster ? 1 : 0);
    assertEquals(resp.getCode(), TabletServerErrorPB.Code.UNKNOWN_ERROR);
    assertEquals(resp.getTotalTablets(), isTserver ? 0 : 1);
  }

  /**
   * Test to check tserver readiness status.
   * @throws Exception
   */
  @Test(timeout = 100000)
  public void testTServerReady() throws Exception {
    for (HostAndPort thp : miniCluster.getTabletServers().keySet()) {
      testServerReady(thp, true);
    }
  }

  /**
   * Test to check master readiness status.
   * @throws Exception
   */
  @Test(timeout = 100000)
  public void testMasterReady() throws Exception {
    for (HostAndPort mhp : miniCluster.getMasters().keySet()) {
      testServerReady(mhp, false);
    }
  }

  /**
   * Test to check master not ready status.
   * @throws Exception
   */
  @Test(timeout = 100000)
  public void testMasterNotReady() throws Exception {
    destroyMiniCluster();
    createMiniCluster(3, 3, cb -> {
      // Discard original master/tserver flags
      cb.masterFlags(
          Collections.singletonMap("TEST_simulate_slow_system_tablet_bootstrap_secs", "20"));
      cb.commonTServerFlags(Collections.emptyMap());
    });
    miniCluster.restart(false /* waitForMasterLeader */);
    for (HostAndPort mhp : miniCluster.getMasters().keySet()) {
      testServerReady(mhp, false, true);
    }
    // The flag simulate_slow_system_tablet_bootstrap_secs interferes with graceful shutdown.
    // Kill the daemons ungracefully to avoid hanging on the graceful shutdown path.
    miniCluster.killDaemons();
  }

  /**
   * Test Master Configuration Change operation going from A,B,C to D,E,F.
   * @throws Exception
   */
  @Test(timeout = 100000)
  public void testAllMasterChangeConfig() throws Exception {
    waitForMasterLeader();
    LOG.info("Starting testAllChangeMasterConfig");
    int numBefore = miniCluster.getNumMasters();
    ListMastersResponse listResp = syncClient.listMasters();
    assertEquals(listResp.getMasters().size(), numBefore);
    HostAndPort[] newHp = new HostAndPort[3];
    for (int i = 0; i < 3; i++) {
      newHp[i] = miniCluster.startShellMaster();
    }

    ChangeConfigResponse resp;
    HostAndPort oldHp;
    for (int i = 0; i < 3; i++) {
      LOG.info("Add server {}", newHp[i].toString());
      resp = syncClient.changeMasterConfig(newHp[i].getHost(), newHp[i].getPort(), true);
      assertFalse(resp.hasError());
      oldHp = miniCluster.getMasterHostPort(i);
      LOG.info("Remove server {}", oldHp.toString());
      resp = syncClient.changeMasterConfig(oldHp.getHost(), oldHp.getPort(), false);
      assertFalse(resp.hasError());
    }

    listResp = syncClient.listMasters();
    assertEquals(listResp.getMasters().size(), numBefore);
  }

  /**
   * Test for Master Configuration Change operations.
   * @throws Exception
   */
  @Test(timeout = 100000)
  public void testChangeMasterConfig() throws Exception {
    // TODO: See if TestName @Rule can be made to work instead of explicit test names.
    waitForMasterLeader();
    LOG.info("Starting testChangeMasterConfig");
    int numBefore = miniCluster.getNumMasters();
    ListMastersResponse listResp = syncClient.listMasters();
    assertEquals(listResp.getMasters().size(), numBefore);
    HostAndPort newHp = miniCluster.startShellMaster();
    ChangeConfigResponse resp = syncClient.changeMasterConfig(
        newHp.getHost(), newHp.getPort(), true);
    assertFalse(resp.hasError());
    int numAfter = miniCluster.getNumMasters();
    assertEquals(numAfter, numBefore + 1);
    listResp = syncClient.listMasters();
    assertEquals(listResp.getMasters().size(), numAfter);
  }

  /**
   * Test for Master Configuration Change operation using host/port.
   * @throws Exception
   */
  @Test(timeout = 100000)
  public void testChangeMasterConfigWithHostPort() throws Exception {
    int numBefore = miniCluster.getNumMasters();
    List<HostAndPort> hostports = miniCluster.getMasterHostPorts();
    HostAndPort leaderHp = BaseYBClientTest.findLeaderMasterHostPort();
    HostAndPort nonLeaderHp = null;
    for (HostAndPort hp : hostports) {
      if (!hp.equals(leaderHp)) {
        nonLeaderHp = hp;
        break;
      }
    }
    LOG.info("Using host/port {}/{}.",nonLeaderHp.getHost(), nonLeaderHp.getPort());
    ChangeConfigResponse resp = syncClient.changeMasterConfig(
        nonLeaderHp.getHost(), nonLeaderHp.getPort(), false, true);
    assertFalse(resp.hasError());
    ListMastersResponse listResp = syncClient.listMasters();
    assertEquals(listResp.getMasters().size(), numBefore - 1);
  }

  /**
   * Test for Master Configuration Change which triggers a leader step down operation.
   * @throws Exception
   */
  @Test(timeout = 100000)
  public void testChangeMasterConfigOfLeader() throws Exception {
    waitForMasterLeader();
    LOG.info("Starting testChangeMasterConfigOfLeader");
    int numBefore = miniCluster.getNumMasters();
    ListMastersResponse listResp = syncClient.listMasters();
    assertEquals(listResp.getMasters().size(), numBefore);
    HostAndPort leaderHp = BaseYBClientTest.findLeaderMasterHostPort();
    ChangeConfigResponse resp = syncClient.changeMasterConfig(
        leaderHp.getHost(), leaderHp.getPort(), false);
    assertFalse(resp.hasError());
    listResp = syncClient.listMasters();
    assertEquals(listResp.getMasters().size(), numBefore - 1);
  }

  /**
   * Test for Master leader step down operation.
   * @throws Exception
   */
  @Test(timeout = 100000)
  public void testLeaderStepDown() throws Exception {
    LOG.info("Starting testLeaderStepDown");
    String leaderUuid = syncClient.getLeaderMasterUUID();
    assertNotNull(leaderUuid);
    ListMastersResponse listResp = syncClient.listMasters();
    int numBefore = listResp.getMasters().size();
    LeaderStepDownResponse resp = syncClient.masterLeaderStepDown();
    assertFalse(resp.hasError());
    // We might have failed due to election taking too long in this instance: https://goo.gl/xYmZDb.
    Thread.sleep(6000);
    TestUtils.waitFor(
        () -> {
          return syncClient.getLeaderMasterUUID() != null;
        }, 20000);

    String newLeaderUuid = syncClient.getLeaderMasterUUID();
    assertNotNull(newLeaderUuid);
    listResp = syncClient.listMasters();
    assertEquals(listResp.getMasters().size(), numBefore);
    // NOTE: This assert could intermittently fail. We will use this test for creating a
    // reproducible test case for JIRA ENG-49.
    LOG.info("New leader uuid " + newLeaderUuid + ", old leader uuid " + leaderUuid);
    assertNotEquals(newLeaderUuid, leaderUuid);
  }

  /**
   * After a master leader stepdown, listSnapshotRestorations on the same client must still find
   * the restoration on the new leader.
   */
  @Test(timeout = 200000)
  public void testListSnapshotRestorationsAfterLeaderStepDown() throws Exception {
    UUID scheduleUuid = syncClient.createSnapshotSchedule(
        YQLDatabase.YQL_DATABASE_CQL, DEFAULT_KEYSPACE_NAME,
        600 /* retentionInSecs */, 1 /* timeIntervalInSecs */).getSnapshotScheduleUUID();
    TestUtils.waitFor(() -> {
      List<SnapshotScheduleInfo> schedules =
          syncClient.listSnapshotSchedules(scheduleUuid).getSnapshotScheduleInfoList();
      return !schedules.isEmpty() && !schedules.get(0).getSnapshotInfoList().isEmpty();
    }, 30000);
    // The restore time must be later than the minimum allowed restore time.
    Thread.sleep(2000);
    UUID restorationUuid = syncClient.restoreSnapshotSchedule(
        scheduleUuid, System.currentTimeMillis()).getRestorationUUID();
    assertNotNull(restorationUuid);
    TestUtils.waitFor(() -> {
      return !syncClient.listSnapshotRestorations(restorationUuid)
          .getSnapshotRestorationInfoList().isEmpty();
    }, 30000);

    String oldLeaderUuid = syncClient.getLeaderMasterUUID();
    assertFalse(syncClient.masterLeaderStepDown().hasError());
    TestUtils.waitFor(() -> {
      String uuid = syncClient.getLeaderMasterUUID();
      return uuid != null && !uuid.equals(oldLeaderUuid);
    }, 30000);

    // Restorations first: a schedules call would refresh the client's cached leader.
    List<SnapshotRestorationInfo> restorations =
        syncClient.listSnapshotRestorations(restorationUuid).getSnapshotRestorationInfoList();
    assertFalse("listSnapshotRestorations returned an empty list after leader stepdown",
        restorations.isEmpty());
    assertEquals(restorationUuid, restorations.get(0).getRestorationUUID());

    ListSnapshotSchedulesResponse schedulesResp = syncClient.listSnapshotSchedules(null);
    assertFalse(schedulesResp.hasError());
    assertEquals(1, schedulesResp.getSnapshotScheduleInfoList().size());
  }

  /**
   * Asking the leader for a restoration id it does not know is an error, not an empty list.
   */
  @Test(timeout = 100000)
  public void testListSnapshotRestorationsUnknownIdIsNotFound() throws Exception {
    UUID unknownUuid = UUID.randomUUID();
    try {
      syncClient.listSnapshotRestorations(unknownUuid);
      fail("listSnapshotRestorations(" + unknownUuid + ") did not throw");
    } catch (MasterErrorException e) {
      assertEquals(AppStatusPB.ErrorCode.NOT_FOUND, e.error.getStatus().getCode());
    }
  }

  /**
   * Test for changing the universe config.
   * @throws Exception
   */
  @Test(timeout = 100000)
  public void testChangeMasterClusterConfig() throws Exception {
    LOG.info("Starting testChangeMasterClusterConfig");
    GetMasterClusterConfigResponse resp = syncClient.getMasterClusterConfig();
    assertFalse(resp.hasError());
    // Config starts at 0 and gets bumped with every write.
    assertEquals(0, resp.getConfig().getVersion());
    assertEquals(0, resp.getConfig().getServerBlacklist().getHostsList().size());

    // Prepare some hosts.
    HostPortPB host1 = HostPortPB.newBuilder().setHost("host1").setPort(0).build();
    HostPortPB host2 = HostPortPB.newBuilder().setHost("host2").setPort(0).build();
    List<HostPortPB> hosts = new ArrayList<HostPortPB>();
    hosts.add(host1);
    hosts.add(host2);
    // Add the hosts to the config.
    ModifyMasterClusterConfigBlacklist operation =
        new ModifyMasterClusterConfigBlacklist(syncClient, hosts, true);
    try {
      operation.doCall();
    } catch (Exception e) {
      LOG.warn("Failed with error:", e);
      assertTrue(false);
    }
    // Check the new config info.
    resp = syncClient.getMasterClusterConfig();
    assertFalse(resp.hasError());
    assertEquals(1, resp.getConfig().getVersion());
    assertEquals(2, resp.getConfig().getServerBlacklist().getHostsList().size());
    // Modify the blacklist again and remove host2 by issuing a remove with a list of just one
    // element: host2.
    hosts.remove(host1);
    operation = new ModifyMasterClusterConfigBlacklist(syncClient, hosts, false);
    try {
      operation.doCall();
    } catch (Exception e) {
      LOG.warn("Failed with error:", e);
      assertTrue(false);
    }
    // Check the config one last time.
    resp = syncClient.getMasterClusterConfig();
    assertFalse(resp.hasError());
    assertEquals(2, resp.getConfig().getVersion());
    List<HostPortPB> responseHosts = resp.getConfig().getServerBlacklist().getHostsList();
    assertEquals(1, responseHosts.size());
    HostPortPB responseHost = responseHosts.get(0);
    assertEquals(host1.getHost(), responseHost.getHost());
    assertEquals(host1.getPort(), responseHost.getPort());
  }

  /**
   * Test for changing the universe config's replication factor.
   * @throws Exception
   */
  @Test(timeout = 100000)
  public void testChangeClusterConfigRF() throws Exception {
    GetMasterClusterConfigResponse resp = syncClient.getMasterClusterConfig();
    assertFalse(resp.hasError());
    // Config starts at 0 and gets bumped with every write.
    assertEquals(0, resp.getConfig().getVersion());
    assertEquals(0, resp.getConfig().getReplicationInfo().getLiveReplicas().getNumReplicas());

    // Change the RF of the config.
    ModifyClusterConfigReplicationFactor operation =
        new ModifyClusterConfigReplicationFactor(syncClient, 5);
    try {
      operation.doCall();
    } catch (Exception e) {
      LOG.warn("Failed with error:", e);
      assertTrue(false);
    }
    // Check the new config info.
    resp = syncClient.getMasterClusterConfig();
    assertFalse(resp.hasError());
    assertEquals(1, resp.getConfig().getVersion());
    assertEquals(5, resp.getConfig().getReplicationInfo().getLiveReplicas().getNumReplicas());

    // Reduce the RF of the config.
    operation = new ModifyClusterConfigReplicationFactor(syncClient, 3);
    try {
      operation.doCall();
    } catch (Exception e) {
      LOG.warn("Failed with error:", e);
      assertTrue(false);
    }
    // Check the new config info.
    resp = syncClient.getMasterClusterConfig();
    assertFalse(resp.hasError());
    assertEquals(2, resp.getConfig().getVersion());
    assertEquals(3, resp.getConfig().getReplicationInfo().getLiveReplicas().getNumReplicas());
  }

  @Test(timeout = 100000)
  public void testAffinitizedLeaders() throws Exception {
    destroyMiniCluster();
    createMiniCluster(3, 3, cb -> {
      cb.addCommonTServerFlag("placement_cloud", "testCloud");
      cb.addCommonTServerFlag("placement_region", "testRegion");
      cb.perTServerFlags(Arrays.asList(
          Collections.singletonMap("placement_zone", "testZone0"),
          Collections.singletonMap("placement_zone", "testZone1"),
          Collections.singletonMap("placement_zone", "testZone2")));
    });
    LOG.info("created mini cluster");

    List<org.yb.CommonNet.CloudInfoPB> leaders = new ArrayList<org.yb.CommonNet.CloudInfoPB>();

    org.yb.CommonNet.CloudInfoPB.Builder cloudInfoBuilder = org.yb.CommonNet.CloudInfoPB.
        newBuilder().setPlacementCloud("testCloud").setPlacementRegion("testRegion");

    org.yb.CommonNet.CloudInfoPB ci0 = cloudInfoBuilder.setPlacementZone("testZone0").build();
    org.yb.CommonNet.CloudInfoPB ci1 = cloudInfoBuilder.setPlacementZone("testZone1").build();
    org.yb.CommonNet.CloudInfoPB ci2 = cloudInfoBuilder.setPlacementZone("testZone2").build();

    // First, making the first two zones affinitized leaders.
    leaders.add(ci0);
    leaders.add(ci1);

    ModifyClusterConfigAffinitizedLeaders operation =
        new ModifyClusterConfigAffinitizedLeaders(syncClient, leaders);
    try {
      operation.doCall();
    } catch (Exception e) {
      LOG.warn("Failed with error:", e);
      assertTrue(false);
    }

    List<ColumnSchema> columns = new ArrayList<>(hashKeySchema.getColumns());
    Schema newSchema = new Schema(columns);
    CreateTableOptions tableOptions = new CreateTableOptions().setNumTablets(8);
    syncClient.createTable(DEFAULT_KEYSPACE_NAME, "AffinitizedLeaders", newSchema, tableOptions);

    assertTrue(syncClient.waitForAreLeadersOnPreferredOnlyCondition(DEFAULT_TIMEOUT_MS));

    leaders.clear();
    //Now make only the third zone an affinitized leader.
    leaders.add(ci2);

    operation = new ModifyClusterConfigAffinitizedLeaders(syncClient, leaders);
    try {
      operation.doCall();
    } catch (Exception e) {
      LOG.warn("Failed with error:", e);
      assertTrue(false);
    }

    assertTrue(syncClient.waitForAreLeadersOnPreferredOnlyCondition(DEFAULT_TIMEOUT_MS));

    // Now have no affinitized leaders, should balance 2, 3, 3.
    leaders.clear();
    operation = new ModifyClusterConfigAffinitizedLeaders(syncClient, leaders);
    try {
      operation.doCall();
    } catch (Exception e) {
      LOG.warn("Failed with error:", e);
      assertTrue(false);
    }

    assertTrue(syncClient.waitForAreLeadersOnPreferredOnlyCondition(DEFAULT_TIMEOUT_MS));

    // Now balance all affinitized leaders, should take no balancing steps.
    leaders.add(ci0);
    leaders.add(ci1);
    leaders.add(ci2);
    operation = new ModifyClusterConfigAffinitizedLeaders(syncClient, leaders);
    try {
      operation.doCall();
    } catch (Exception e) {
      LOG.warn("Failed with error:", e);
      assertTrue(false);
    }

    assertTrue(syncClient.waitForAreLeadersOnPreferredOnlyCondition(DEFAULT_TIMEOUT_MS));
  }

  /**
   * Test creating, opening and deleting a redis table through a YBClient.
   */
  @Test(timeout = 100000)
  public void testRedisTable() throws Exception {
    LOG.info("Starting testRedisTable");
    String redisTableName = YBClient.REDIS_DEFAULT_TABLE_NAME;
    YBTable table = syncClient.createRedisTable(redisTableName);
    assertFalse(syncClient.getTablesList().getTablesList().isEmpty());
    assertTrue(syncClient.getTablesList().getTablesList().contains(redisTableName));
    assertEquals(TableType.REDIS_TABLE_TYPE, table.getTableType());

    table = syncClient.openTable(YBClient.REDIS_KEYSPACE_NAME, redisTableName);
    assertEquals(redisSchema.getColumnCount(), table.getSchema().getColumnCount());
    assertEquals(TableType.REDIS_TABLE_TYPE, table.getTableType());
    assertEquals(YBClient.REDIS_KEYSPACE_NAME, table.getKeyspace());

    syncClient.deleteTable(YBClient.REDIS_KEYSPACE_NAME, redisTableName);
    assertFalse(syncClient.getTablesList().getTablesList().contains(tableName));
  }

  /**
   * Test creating a CQL keyspace through a YBClient.
   */
  @Test(timeout = 100000)
  public void testKeySpace() throws Exception {
    LOG.info("Starting KeySpaceTable");
    // Check that we can create a keyspace.
    CreateKeyspaceResponse resp = syncClient.createKeyspace("testKeySpace");
    assertFalse(resp.hasError());
 }

  /**
   * Test creating and deleting a table through a YBClient.
   */
  @Test(timeout = 100000)
  public void testCreateDeleteTable() throws Exception {
    LOG.info("Starting testCreateDeleteTable");
    // Check that we can create a table.
    syncClient.createTable(DEFAULT_KEYSPACE_NAME, tableName, hashKeySchema,
                           new CreateTableOptions());
    assertFalse(syncClient.getTablesList().getTablesList().isEmpty());
    assertTrue(syncClient.getTablesList().getTablesList().contains(tableName));

    // Check that we can delete it.
    syncClient.deleteTable(DEFAULT_KEYSPACE_NAME, tableName);
    assertFalse(syncClient.getTablesList().getTablesList().contains(tableName));

    // Check that we can re-recreate it, with a different schema.
    List<ColumnSchema> columns = new ArrayList<>(hashKeySchema.getColumns());
    columns.add(new ColumnSchema.ColumnSchemaBuilder("one more", Type.STRING).build());
    Schema newSchema = new Schema(columns);
    syncClient.createTable(DEFAULT_KEYSPACE_NAME, tableName, newSchema);

    // Check that we can open a table and see that it has the new schema.
    YBTable table = syncClient.openTable(DEFAULT_KEYSPACE_NAME, tableName);
    assertEquals(newSchema.getColumnCount(), table.getSchema().getColumnCount());
  }

  /**
   * Test proper number of tables is returned by YBClient.
   */
  @Test(timeout = 100000)
  public void testGetTablesList() throws Exception {
    LOG.info("Starting testGetTablesList");
    assertTrue(syncClient.getTablesList().getTableInfoList().isEmpty());

    // Check that YEDIS tables are created and retrieved properly.
    String redisTableName = YBClient.REDIS_DEFAULT_TABLE_NAME;
    syncClient.createRedisTable(redisTableName);
    assertFalse(syncClient.getTablesList().getTablesList().isEmpty());
    assertTrue(syncClient.getTablesList().getTablesList().contains(redisTableName));

    // Check that non-YEDIS tables are created and retrieved properly.
    syncClient.createTable(DEFAULT_KEYSPACE_NAME, tableName, hashKeySchema,
                           new CreateTableOptions());
    assertFalse(syncClient.getTablesList().getTablesList().isEmpty());
    assertTrue(syncClient.getTablesList().getTablesList().contains(tableName));
  }

  @Test(timeout = 100000)
  public void testEncryptionClientCommands() throws Exception {
    LOG.info("Starting testEncryptionClientCommands");

    final String keyId1 = "key1";
    final String keyId2 = "key2";

    Map<String, byte[]> universeKeys = new HashMap<>();
    byte[] bytes = new byte[32];
    new Random().nextBytes(bytes);
    universeKeys.put(keyId1, bytes);
    for (HostAndPort hp : miniCluster.getMasterHostPorts()) {
      syncClient.addUniverseKeys(universeKeys, hp);
      syncClient.waitForMasterHasUniverseKeyInMemory(10000, keyId1, hp);
      assertFalse(syncClient.hasUniverseKeyInMemory(keyId2, hp));
    }

    syncClient.enableEncryptionAtRestInMemory(keyId1);
    Pair<Boolean, String> status = syncClient.isEncryptionEnabled();
    assertTrue(status.getFirst());
    assertEquals(status.getSecond(), keyId1);
    LOG.info("finished first");

    // Now, lets trigger a key rotation.
    new Random().nextBytes(bytes);

    universeKeys.clear();
    universeKeys.put(keyId2, bytes);
    for (HostAndPort hp : miniCluster.getMasterHostPorts()) {
      LOG.info("Processing add 2nd time");
      syncClient.addUniverseKeys(universeKeys, hp);
      syncClient.waitForMasterHasUniverseKeyInMemory(10000, keyId2, hp);
      assertTrue(syncClient.hasUniverseKeyInMemory(keyId1, hp));
    }

    syncClient.enableEncryptionAtRestInMemory(keyId2);
    status = syncClient.isEncryptionEnabled();
    assertTrue(status.getFirst());
    assertEquals(status.getSecond(), keyId2);
  }

  /**
   * Test that the master refuses to remove a blacklisted, drained tablet server while it is live,
   * and removes it once it is killed and has missed heartbeats.
   */
  @Test(timeout = 1200000)
  public void testRemoveTabletServer() throws Exception {
    LOG.info("Starting testRemoveTabletServer");
    // By default the master reports blacklist progress as 0 for 2 minutes after its election, and
    // refuses removal until the killed tserver's 2-minute xCluster-guarded lease runs out. The
    // lease duration is not a runtime flag, so restart the cluster.
    Map<String, String> masterFlags = new HashMap<>();
    masterFlags.put("tserver_unresponsive_timeout_ms", "10000");
    masterFlags.put("xcluster_guarded_lease_duration_ms", "5000");
    masterFlags.put("blacklist_progress_initial_delay_secs", "0");
    destroyClientAndMiniCluster();
    createMiniCluster(masterFlags, Collections.emptyMap());
    Set<HostAndPort> before = new HashSet<>(miniCluster.getTabletServers().keySet());
    miniCluster.startTServer(new HashMap<>());
    assertTrue(miniCluster.waitForTabletServers(NUM_TABLET_SERVERS + 1));
    HostAndPort target = null;
    for (HostAndPort hp : miniCluster.getTabletServers().keySet()) {
      if (!before.contains(hp)) {
        target = hp;
      }
    }
    assertNotNull(target);

    String uuid = null;
    for (ServerInfo server : syncClient.listTabletServers().getTabletServersList()) {
      if (server.getHost().equals(target.getHost())
          && server.getPort() == target.getPort()) {
        uuid = server.getUuid();
        assertEquals(target.getHost(), server.getPrivateRpcHost());
      }
    }
    assertNotNull(uuid);

    List<HostPortPB> hosts = new ArrayList<>();
    hosts.add(HostPortPB.newBuilder().setHost(target.getHost()).setPort(target.getPort()).build());
    new ModifyMasterClusterConfigBlacklist(syncClient, hosts, true /* isAdd */).doCall();
    // A balancer run that began before the blacklist can still add a replica to the target, so
    // also wait for the balancer to go idle.
    TestUtils.waitFor(() -> {
      GetLoadMovePercentResponse resp = syncClient.getLoadMoveCompletion();
      if (resp.getPercentCompleted() < 100 || resp.getRemaining() != 0) {
        return false;
      }
      try {
        // Throws while the balancer is still active.
        return !syncClient.getIsLoadBalancerIdle().hasError();
      } catch (MasterErrorException e) {
        return false;
      }
    }, 180000);

    try {
      syncClient.removeTabletServer(uuid);
      fail("The master removed a live tablet server");
    } catch (MasterErrorException e) {
      assertTrue(e.getMessage(), e.getMessage().contains("because it is live"));
    }

    miniCluster.killTabletServerOnHostPort(target);
    // The master refuses until the tablet server has missed heartbeats for
    // tserver_unresponsive_timeout_ms, and then while it may still hold an xCluster lease.
    final String removedUuid = uuid;
    TestUtils.waitFor(() -> {
      try {
        syncClient.removeTabletServer(removedUuid);
        return true;
      } catch (MasterErrorException e) {
        LOG.info("Not removed yet: " + e.getMessage());
        return false;
      }
    }, 180000, 5000);

    for (ServerInfo server : syncClient.listTabletServers().getTabletServersList()) {
      assertNotEquals(removedUuid, server.getUuid());
    }
  }
}
