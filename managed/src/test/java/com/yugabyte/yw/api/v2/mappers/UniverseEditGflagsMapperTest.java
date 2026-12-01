package com.yugabyte.yw.api.v2.mappers;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNotSame;
import static org.junit.Assert.assertTrue;

import api.v2.mappers.UniverseEditGFlagsMapper;
import api.v2.models.AvailabilityZoneGFlags;
import api.v2.models.ClusterGFlags;
import api.v2.models.RollMaxBatchSize;
import api.v2.models.UniverseEditGFlags;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.common.gflags.GFlagGroup.GroupName;
import com.yugabyte.yw.common.gflags.SpecificGFlags;
import com.yugabyte.yw.common.gflags.SpecificGFlags.PerProcessFlags;
import com.yugabyte.yw.forms.GFlagsUpgradeParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ClusterType;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import java.math.BigDecimal;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.junit.MockitoJUnitRunner;

@RunWith(MockitoJUnitRunner.class)
public class UniverseEditGflagsMapperTest {
  @Test
  public void testTserverRestartMillisMap() {
    UniverseEditGFlags req = new UniverseEditGFlags();
    req.setSleepAfterTserverRestartMillis(1234567);
    GFlagsUpgradeParams params = new GFlagsUpgradeParams();
    UniverseEditGFlagsMapper.INSTANCE.copyToV1GFlagsUpgradeParams(req, params);
    assertEquals((Object) 1234567, (Object) params.sleepAfterTServerRestartMillis);
  }

  @Test
  public void testUpgradeOptionMapRolling() {
    UniverseEditGFlags req = new UniverseEditGFlags();
    req.setUpgradeOption(UniverseEditGFlags.UpgradeOptionEnum.ROLLING);
    GFlagsUpgradeParams params = new GFlagsUpgradeParams();
    UniverseEditGFlagsMapper.INSTANCE.copyToV1GFlagsUpgradeParams(req, params);
    assertEquals(GFlagsUpgradeParams.UpgradeOption.ROLLING_UPGRADE, params.upgradeOption);
  }

  @Test
  public void testUpgradeOptionMapDefault() {
    UniverseEditGFlags req = new UniverseEditGFlags();
    GFlagsUpgradeParams params = new GFlagsUpgradeParams();
    UniverseEditGFlagsMapper.INSTANCE.copyToV1GFlagsUpgradeParams(req, params);
    assertEquals(GFlagsUpgradeParams.UpgradeOption.ROLLING_UPGRADE, params.upgradeOption);
  }

  @Test
  public void testUpgradeOptionMapNonRolling() {
    UniverseEditGFlags req = new UniverseEditGFlags();
    req.setUpgradeOption(UniverseEditGFlags.UpgradeOptionEnum.NON_ROLLING);
    GFlagsUpgradeParams params = new GFlagsUpgradeParams();
    UniverseEditGFlagsMapper.INSTANCE.copyToV1GFlagsUpgradeParams(req, params);
    assertEquals(GFlagsUpgradeParams.UpgradeOption.NON_ROLLING_UPGRADE, params.upgradeOption);
  }

  @Test
  public void testUpgradeOptionMapNonRestart() {
    UniverseEditGFlags req = new UniverseEditGFlags();
    req.setUpgradeOption(UniverseEditGFlags.UpgradeOptionEnum.NON_RESTART);
    GFlagsUpgradeParams params = new GFlagsUpgradeParams();
    UniverseEditGFlagsMapper.INSTANCE.copyToV1GFlagsUpgradeParams(req, params);
    assertEquals(GFlagsUpgradeParams.UpgradeOption.NON_RESTART_UPGRADE, params.upgradeOption);
  }

  @Test
  public void testRollMaxBatchSizeMap() {
    UniverseEditGFlags req = new UniverseEditGFlags();
    RollMaxBatchSize batchSize = new RollMaxBatchSize();
    batchSize.setPrimaryBatchSize(new BigDecimal(2));
    batchSize.setReadReplicaBatchSize(new BigDecimal(2));
    req.setRollMaxBatchSize(batchSize);
    GFlagsUpgradeParams params = new GFlagsUpgradeParams();
    UniverseEditGFlagsMapper.INSTANCE.copyToV1GFlagsUpgradeParams(req, params);
    assertNotNull(params.rollMaxBatchSize);
    assertEquals(Integer.valueOf(2), params.rollMaxBatchSize.getPrimaryBatchSize());
    assertEquals(Integer.valueOf(2), params.rollMaxBatchSize.getReadReplicaBatchSize());
  }

  private static final UUID AZ1 = UUID.randomUUID();
  private static final UUID AZ2 = UUID.randomUUID();

  private static Map<String, String> flags(String key, String value) {
    Map<String, String> map = new HashMap<>();
    map.put(key, value);
    return map;
  }

  private static PerProcessFlags perProcess(
      Map<String, String> master, Map<String, String> tserver) {
    PerProcessFlags perProcessFlags = new PerProcessFlags();
    perProcessFlags.value.put(ServerType.MASTER, master);
    perProcessFlags.value.put(ServerType.TSERVER, tserver);
    return perProcessFlags;
  }

  // Primary cluster with cluster-level flags, overrides for AZ1 and AZ2, and a gflag group.
  private static Cluster currentPrimary() {
    SpecificGFlags specificGFlags = new SpecificGFlags();
    specificGFlags.setPerProcessFlags(
        perProcess(flags("master_flag", "m"), flags("tserver_flag", "t")));
    Map<UUID, PerProcessFlags> perAZ = new HashMap<>();
    perAZ.put(AZ1, perProcess(flags("az1_master", "m1"), flags("az1_tserver", "t1")));
    perAZ.put(AZ2, perProcess(flags("az2_master", "m2"), flags("az2_tserver", "t2")));
    specificGFlags.setPerAZ(perAZ);
    specificGFlags.setGflagGroups(
        new ArrayList<>(List.of(GroupName.ENHANCED_POSTGRES_COMPATIBILITY)));
    UserIntent userIntent = new UserIntent();
    userIntent.specificGFlags = specificGFlags;
    return new Cluster(ClusterType.PRIMARY, userIntent);
  }

  private static Cluster inheritingReadReplica() {
    UserIntent userIntent = new UserIntent();
    userIntent.specificGFlags = SpecificGFlags.constructInherited();
    return new Cluster(ClusterType.ASYNC, userIntent);
  }

  private static List<Cluster> edit(
      List<Cluster> clusters, Map<UUID, ClusterGFlags> universeGFlags) {
    GFlagsUpgradeParams params = new GFlagsUpgradeParams();
    params.clusters.addAll(clusters);
    Map<String, ClusterGFlags> request = new HashMap<>();
    universeGFlags.forEach((uuid, clusterGFlags) -> request.put(uuid.toString(), clusterGFlags));
    UniverseEditGFlags req = new UniverseEditGFlags();
    req.setUniverseGflags(request);
    UniverseEditGFlagsMapper.INSTANCE.copyToV1GFlagsUpgradeParams(req, params);
    return params.clusters;
  }

  private static SpecificGFlags edit(Cluster cluster, ClusterGFlags clusterGFlags) {
    return edit(List.of(cluster), Map.of(cluster.uuid, clusterGFlags))
        .get(0)
        .userIntent
        .specificGFlags;
  }

  // Edits only the read replica of a universe whose primary is currentPrimary().
  private static SpecificGFlags editReadReplica(Cluster readReplica, ClusterGFlags clusterGFlags) {
    return edit(List.of(currentPrimary(), readReplica), Map.of(readReplica.uuid, clusterGFlags))
        .get(1)
        .userIntent
        .specificGFlags;
  }

  private static Map<String, String> clusterFlags(SpecificGFlags gflags, ServerType process) {
    return gflags.getPerProcessFlags().value.get(process);
  }

  private static Map<String, String> azFlags(
      SpecificGFlags gflags, UUID azUuid, ServerType process) {
    return gflags.getPerAZ().get(azUuid).value.get(process);
  }

  @Test
  public void testTserverOnlyKeepsMaster() {
    ClusterGFlags clusterGFlags = new ClusterGFlags();
    clusterGFlags.setTserver(flags("new_tserver_flag", "x"));
    SpecificGFlags result = edit(currentPrimary(), clusterGFlags);
    assertEquals(flags("master_flag", "m"), clusterFlags(result, ServerType.MASTER));
    assertEquals(flags("new_tserver_flag", "x"), clusterFlags(result, ServerType.TSERVER));
    assertFalse(result.isInheritFromPrimary());
  }

  @Test
  public void testEmptyMasterClearsMaster() {
    ClusterGFlags clusterGFlags = new ClusterGFlags();
    clusterGFlags.setMaster(new HashMap<>());
    SpecificGFlags result = edit(currentPrimary(), clusterGFlags);
    assertTrue(clusterFlags(result, ServerType.MASTER).isEmpty());
    assertEquals(flags("tserver_flag", "t"), clusterFlags(result, ServerType.TSERVER));
  }

  @Test
  public void testOmittedAzGflagsAndGroupsKept() {
    ClusterGFlags clusterGFlags = new ClusterGFlags();
    clusterGFlags.setTserver(flags("new_tserver_flag", "x"));
    SpecificGFlags result = edit(currentPrimary(), clusterGFlags);
    assertEquals(currentPrimary().userIntent.specificGFlags.getPerAZ(), result.getPerAZ());
    assertEquals(List.of(GroupName.ENHANCED_POSTGRES_COMPATIBILITY), result.getGflagGroups());
  }

  @Test
  public void testEmptyGflagGroupsClearsGroups() {
    ClusterGFlags clusterGFlags = new ClusterGFlags();
    clusterGFlags.setGflagGroups(new ArrayList<>());
    SpecificGFlags result = edit(currentPrimary(), clusterGFlags);
    assertTrue(result.getGflagGroups().isEmpty());
  }

  @Test
  public void testAzEntryTserverOnlyKeepsAzMasterAndOtherAzs() {
    AvailabilityZoneGFlags azGFlags = new AvailabilityZoneGFlags();
    azGFlags.setTserver(flags("new_az1_tserver", "x"));
    ClusterGFlags clusterGFlags = new ClusterGFlags();
    clusterGFlags.setAzGflags(Map.of(AZ1.toString(), azGFlags));
    SpecificGFlags result = edit(currentPrimary(), clusterGFlags);
    assertEquals(flags("az1_master", "m1"), azFlags(result, AZ1, ServerType.MASTER));
    assertEquals(flags("new_az1_tserver", "x"), azFlags(result, AZ1, ServerType.TSERVER));
    assertEquals(flags("az2_master", "m2"), azFlags(result, AZ2, ServerType.MASTER));
    assertEquals(flags("az2_tserver", "t2"), azFlags(result, AZ2, ServerType.TSERVER));
    assertEquals(flags("master_flag", "m"), clusterFlags(result, ServerType.MASTER));
    assertEquals(flags("tserver_flag", "t"), clusterFlags(result, ServerType.TSERVER));
  }

  @Test
  public void testEmptyAzGflagsKeepsAzOverrides() {
    ClusterGFlags clusterGFlags = new ClusterGFlags();
    clusterGFlags.setAzGflags(new HashMap<>());
    SpecificGFlags result = edit(currentPrimary(), clusterGFlags);
    assertEquals(currentPrimary().userIntent.specificGFlags.getPerAZ(), result.getPerAZ());
    assertEquals(flags("master_flag", "m"), clusterFlags(result, ServerType.MASTER));
  }

  @Test
  public void testCurrentGFlagsNotMutated() {
    Cluster cluster = currentPrimary();
    SpecificGFlags current = cluster.userIntent.specificGFlags;
    Map<String, String> currentMaster = clusterFlags(current, ServerType.MASTER);
    Map<String, String> currentAz1Master = azFlags(current, AZ1, ServerType.MASTER);
    AvailabilityZoneGFlags azGFlags = new AvailabilityZoneGFlags();
    azGFlags.setMaster(new HashMap<>());
    ClusterGFlags clusterGFlags = new ClusterGFlags();
    clusterGFlags.setMaster(new HashMap<>());
    clusterGFlags.setAzGflags(Map.of(AZ1.toString(), azGFlags));
    SpecificGFlags result = edit(cluster, clusterGFlags);
    assertNotSame(current, result);
    assertEquals(flags("master_flag", "m"), currentMaster);
    assertEquals(flags("az1_master", "m1"), currentAz1Master);
    assertEquals(currentPrimary().userIntent.specificGFlags, current);
  }

  @Test
  public void testInheritingReadReplicaTserverOnlyKeepsPrimaryFlags() {
    ClusterGFlags clusterGFlags = new ClusterGFlags();
    clusterGFlags.setTserver(flags("rr_tserver", "t"));
    SpecificGFlags result = editReadReplica(inheritingReadReplica(), clusterGFlags);
    assertFalse(result.isInheritFromPrimary());
    assertEquals(flags("rr_tserver", "t"), clusterFlags(result, ServerType.TSERVER));
    assertEquals(flags("master_flag", "m"), clusterFlags(result, ServerType.MASTER));
    assertEquals(currentPrimary().userIntent.specificGFlags.getPerAZ(), result.getPerAZ());
    assertEquals(List.of(GroupName.ENHANCED_POSTGRES_COMPATIBILITY), result.getGflagGroups());
  }

  @Test
  public void testInheritingReadReplicaAzGflagsOnlyKeepsPrimaryFlags() {
    AvailabilityZoneGFlags azGFlags = new AvailabilityZoneGFlags();
    azGFlags.setTserver(flags("rr_az1_tserver", "x"));
    ClusterGFlags clusterGFlags = new ClusterGFlags();
    clusterGFlags.setAzGflags(Map.of(AZ1.toString(), azGFlags));
    SpecificGFlags result = editReadReplica(inheritingReadReplica(), clusterGFlags);
    assertFalse(result.isInheritFromPrimary());
    assertEquals(flags("master_flag", "m"), clusterFlags(result, ServerType.MASTER));
    assertEquals(flags("tserver_flag", "t"), clusterFlags(result, ServerType.TSERVER));
    assertEquals(flags("az1_master", "m1"), azFlags(result, AZ1, ServerType.MASTER));
    assertEquals(flags("rr_az1_tserver", "x"), azFlags(result, AZ1, ServerType.TSERVER));
    assertEquals(flags("az2_tserver", "t2"), azFlags(result, AZ2, ServerType.TSERVER));
  }

  @Test
  public void testInheritingReadReplicaGflagGroupsOnlyKeepsPrimaryFlags() {
    ClusterGFlags clusterGFlags = new ClusterGFlags();
    clusterGFlags.setGflagGroups(new ArrayList<>());
    SpecificGFlags result = editReadReplica(inheritingReadReplica(), clusterGFlags);
    assertFalse(result.isInheritFromPrimary());
    assertTrue(result.getGflagGroups().isEmpty());
    assertEquals(flags("tserver_flag", "t"), clusterFlags(result, ServerType.TSERVER));
    assertEquals(currentPrimary().userIntent.specificGFlags.getPerAZ(), result.getPerAZ());
  }

  @Test
  public void testReadReplicaWithoutGFlagsKeepsPrimaryFlags() {
    Cluster readReplica = new Cluster(ClusterType.ASYNC, new UserIntent());
    ClusterGFlags clusterGFlags = new ClusterGFlags();
    clusterGFlags.setTserver(flags("rr_tserver", "t"));
    SpecificGFlags result = editReadReplica(readReplica, clusterGFlags);
    assertFalse(result.isInheritFromPrimary());
    assertEquals(flags("rr_tserver", "t"), clusterFlags(result, ServerType.TSERVER));
    assertEquals(flags("master_flag", "m"), clusterFlags(result, ServerType.MASTER));
  }

  @Test
  public void testInheritingReadReplicaUsesPrimaryFlagsBeforeEdit() {
    Cluster primary = currentPrimary();
    Cluster readReplica = inheritingReadReplica();
    ClusterGFlags primaryGFlags = new ClusterGFlags();
    primaryGFlags.setTserver(new HashMap<>());
    ClusterGFlags readReplicaGFlags = new ClusterGFlags();
    readReplicaGFlags.setMaster(flags("rr_master", "m"));
    List<Cluster> result =
        edit(
            List.of(primary, readReplica),
            Map.of(primary.uuid, primaryGFlags, readReplica.uuid, readReplicaGFlags));
    SpecificGFlags primaryResult = result.get(0).userIntent.specificGFlags;
    SpecificGFlags readReplicaResult = result.get(1).userIntent.specificGFlags;
    assertTrue(clusterFlags(primaryResult, ServerType.TSERVER).isEmpty());
    assertEquals(flags("tserver_flag", "t"), clusterFlags(readReplicaResult, ServerType.TSERVER));
    assertEquals(flags("rr_master", "m"), clusterFlags(readReplicaResult, ServerType.MASTER));
  }

  @Test
  public void testNullCurrentGFlags() {
    Cluster cluster = new Cluster(ClusterType.PRIMARY, new UserIntent());
    ClusterGFlags clusterGFlags = new ClusterGFlags();
    clusterGFlags.setMaster(flags("master_flag", "m"));
    SpecificGFlags result = edit(cluster, clusterGFlags);
    assertEquals(flags("master_flag", "m"), clusterFlags(result, ServerType.MASTER));
    assertEquals(Collections.emptyMap(), result.getGFlags(null, ServerType.TSERVER));
  }
}
