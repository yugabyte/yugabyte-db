// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.forms;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;

import com.yugabyte.yw.cloud.PublicCloudConstants.StorageType;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.ProviderInitializer;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.AZOverrides;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ClusterType;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.PartitionInfo;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.PerProcessDetails;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntentOverrides;
import com.yugabyte.yw.models.helpers.CloudSpecificInfo;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.PlacementInfo.PlacementAZ;
import com.yugabyte.yw.models.helpers.PlacementInfo.PlacementCloud;
import com.yugabyte.yw.models.helpers.PlacementInfo.PlacementRegion;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.NoSuchElementException;
import java.util.Set;
import java.util.UUID;
import org.junit.Test;

public class UniverseDefinitionTaskParamsTest extends FakeDBApplication {

  private static final String MASTER_FIELDS_ERROR =
      "masterDeviceInfo and masterInstanceType can only be set when dedicated nodes for "
          + "master and tserver are selected.";

  @Test
  public void validateRejectsMasterDeviceInfoWhenDedicatedNodesDisabled() {
    Cluster cluster =
        buildClusterForMasterFieldsValidation(false, true, false, Common.CloudType.kubernetes);

    IllegalStateException ex =
        assertThrows(
            IllegalStateException.class,
            () -> cluster.validate(false, false, false, false, Collections.emptySet()));

    assertTrue(ex.getMessage().contains(MASTER_FIELDS_ERROR));

    Cluster clusterGcp =
        buildClusterForMasterFieldsValidation(false, true, false, Common.CloudType.gcp);

    IllegalStateException exGcp =
        assertThrows(
            IllegalStateException.class,
            () -> clusterGcp.validate(false, false, false, false, Collections.emptySet()));

    assertTrue(exGcp.getMessage().contains(MASTER_FIELDS_ERROR));
  }

  @Test
  public void validateRejectsMasterInstanceTypeWhenDedicatedNodesDisabled() {
    Cluster cluster =
        buildClusterForMasterFieldsValidation(false, false, true, Common.CloudType.kubernetes);

    IllegalStateException ex =
        assertThrows(
            IllegalStateException.class,
            () -> cluster.validate(false, false, false, false, Collections.emptySet()));

    assertTrue(ex.getMessage().contains(MASTER_FIELDS_ERROR));

    Cluster clusterGcp =
        buildClusterForMasterFieldsValidation(false, false, true, Common.CloudType.gcp);

    IllegalStateException exGcp =
        assertThrows(
            IllegalStateException.class,
            () -> clusterGcp.validate(false, false, false, false, Collections.emptySet()));

    assertTrue(exGcp.getMessage().contains(MASTER_FIELDS_ERROR));
  }

  @Test
  public void validateChecksOnlyNodesInThisCluster() {
    Cluster cluster =
        buildClusterForMasterFieldsValidation(false, false, false, Common.CloudType.aws);
    NodeDetails thisClusterNode = node(cluster.uuid, "m5.large");
    NodeDetails otherClusterEphemeral = node(UUID.randomUUID(), "i3.xlarge");

    // i3 on another cluster is ephemeral; it must not fail this cluster's GP2 storage check.
    cluster.validate(false, false, false, false, Set.of(thisClusterNode, otherClusterEphemeral));

    NodeDetails thisClusterEphemeral = node(cluster.uuid, "i3.xlarge");
    PlatformServiceException storageEx =
        assertThrows(
            PlatformServiceException.class,
            () -> cluster.validate(false, false, false, false, Set.of(thisClusterEphemeral)));
    assertTrue(storageEx.getMessage().contains("ephemeral storage"));

    UserIntent userIntent = new UserIntent();
    TestUtils.specificationProviderInitializer(userIntent, UUID.randomUUID())
        .setProviderType(Common.CloudType.gcp)
        .setInstanceType("n1-standard-2")
        .setDeviceInfo(ApiUtils.getDummyDeviceInfo(1, 1));
    Cluster multicloud = new Cluster(ClusterType.PRIMARY, userIntent);
    multicloud.uuid = UUID.randomUUID();
    multicloud.placementInfo = new PlacementInfo();

    multicloud.validate(false, false, false, false, Set.of(node(UUID.randomUUID(), "m5.large")));

    PlatformServiceException zoneEx =
        assertThrows(
            PlatformServiceException.class,
            () ->
                multicloud.validate(
                    false, false, false, false, Set.of(node(multicloud.uuid, "m5.large"))));
    assertTrue(zoneEx.getMessage().contains("is not in the placement"));
  }

  @Test
  public void validateAllowsMasterFieldsWhenDedicatedNodesEnabled() {
    Cluster cluster =
        buildClusterForMasterFieldsValidation(true, true, true, Common.CloudType.kubernetes);
    cluster.validate(false, false, false, false, Collections.emptySet());
    Cluster clusterGcp =
        buildClusterForMasterFieldsValidation(true, true, true, Common.CloudType.gcp);
    clusterGcp.validate(false, false, false, false, Collections.emptySet());
  }

  @Test
  public void validateChecksClientCertGFlagsAgainstPrimarySetting() {
    // A read replica's own intent leaves useNodeToNodeClientCerts false; the primary's applies.
    Cluster cluster =
        buildClusterForMasterFieldsValidation(true, true, true, Common.CloudType.kubernetes);
    cluster.userIntent.tserverGFlags =
        new HashMap<>(Map.of(GFlagsUtil.NODE_TO_NODE_REQUIRED_UID, "yugabyte"));

    cluster.validate(false, false, false, false, Collections.emptySet());
    PlatformServiceException ex =
        assertThrows(
            PlatformServiceException.class,
            () -> cluster.validate(false, false, false, true, Collections.emptySet()));

    assertTrue(ex.getMessage(), ex.getMessage().contains(GFlagsUtil.NODE_TO_NODE_REQUIRED_UID));
  }

  @Test
  public void testUpdateAZVolumeOverrides_BasicCase() {
    // Test basic case: updating volume overrides from other UserIntent
    UserIntent currentIntent = new UserIntent();
    UserIntent otherIntent = new UserIntent();

    UUID az1 = UUID.randomUUID();
    UUID az2 = UUID.randomUUID();
    Set<UUID> azs = new HashSet<>();
    azs.add(az1);
    azs.add(az2);

    // Setup other UserIntent with device info
    UserIntentOverrides otherOverrides = new UserIntentOverrides();
    Map<UUID, AZOverrides> otherAzOverrides = new HashMap<>();

    DeviceInfo deviceInfo1 = new DeviceInfo();
    deviceInfo1.volumeSize = 100;
    deviceInfo1.numVolumes = 1;

    DeviceInfo deviceInfo2 = new DeviceInfo();
    deviceInfo2.volumeSize = 200;
    deviceInfo2.numVolumes = 2;

    AZOverrides azOverride1 = new AZOverrides();
    azOverride1.setDeviceInfo(deviceInfo1);

    AZOverrides azOverride2 = new AZOverrides();
    azOverride2.setDeviceInfo(deviceInfo2);

    otherAzOverrides.put(az1, azOverride1);
    otherAzOverrides.put(az2, azOverride2);
    otherOverrides.setAzOverrides(otherAzOverrides);
    otherIntent.setUserIntentOverrides(otherOverrides);

    // Execute
    currentIntent.updateAZVolumeOverrides(otherIntent, azs, null, false);

    // Verify
    UserIntentOverrides currentOverrides = currentIntent.getUserIntentOverrides();
    assertNotNull(currentOverrides);
    assertNotNull(currentOverrides.getAzOverrides());
    assertEquals(2, currentOverrides.getAzOverrides().size());

    AZOverrides currentAz1 = currentOverrides.getAzOverrides().get(az1);
    assertNotNull(currentAz1);
    assertNotNull(currentAz1.getDeviceInfo());
    assertEquals(Integer.valueOf(100), currentAz1.getDeviceInfo().volumeSize);
    assertEquals(Integer.valueOf(1), currentAz1.getDeviceInfo().numVolumes);

    AZOverrides currentAz2 = currentOverrides.getAzOverrides().get(az2);
    assertNotNull(currentAz2);
    assertNotNull(currentAz2.getDeviceInfo());
    assertEquals(Integer.valueOf(200), currentAz2.getDeviceInfo().volumeSize);
    assertEquals(Integer.valueOf(2), currentAz2.getDeviceInfo().numVolumes);
  }

  @Test
  public void testUpdateAZVolumeOverrides_WithSkipAZs() {
    // Test that skipAZs are properly excluded
    UserIntent currentIntent = new UserIntent();
    UserIntent otherIntent = new UserIntent();

    UUID az1 = UUID.randomUUID();
    UUID az2 = UUID.randomUUID();
    UUID az3 = UUID.randomUUID();
    Set<UUID> azs = new HashSet<>();
    azs.add(az1);
    azs.add(az2);
    azs.add(az3);

    Set<UUID> skipAZs = new HashSet<>();
    skipAZs.add(az2);

    // Setup other UserIntent with device info for all AZs
    UserIntentOverrides otherOverrides = new UserIntentOverrides();
    Map<UUID, AZOverrides> otherAzOverrides = new HashMap<>();

    DeviceInfo deviceInfo1 = new DeviceInfo();
    deviceInfo1.volumeSize = 100;
    DeviceInfo deviceInfo2 = new DeviceInfo();
    deviceInfo2.volumeSize = 200;
    DeviceInfo deviceInfo3 = new DeviceInfo();
    deviceInfo3.volumeSize = 300;

    AZOverrides azOverride1 = new AZOverrides();
    azOverride1.setDeviceInfo(deviceInfo1);
    AZOverrides azOverride2 = new AZOverrides();
    azOverride2.setDeviceInfo(deviceInfo2);
    AZOverrides azOverride3 = new AZOverrides();
    azOverride3.setDeviceInfo(deviceInfo3);

    otherAzOverrides.put(az1, azOverride1);
    otherAzOverrides.put(az2, azOverride2);
    otherAzOverrides.put(az3, azOverride3);
    otherOverrides.setAzOverrides(otherAzOverrides);
    otherIntent.setUserIntentOverrides(otherOverrides);

    // Execute
    currentIntent.updateAZVolumeOverrides(otherIntent, azs, skipAZs, false);

    // Verify: az1 and az3 should be updated, az2 should be skipped
    UserIntentOverrides currentOverrides = currentIntent.getUserIntentOverrides();
    assertNotNull(currentOverrides);
    assertNotNull(currentOverrides.getAzOverrides());
    assertEquals(2, currentOverrides.getAzOverrides().size());

    assertNotNull(currentOverrides.getAzOverrides().get(az1));
    assertNull(currentOverrides.getAzOverrides().get(az2));
    assertNotNull(currentOverrides.getAzOverrides().get(az3));

    assertEquals(
        Integer.valueOf(100),
        currentOverrides.getAzOverrides().get(az1).getDeviceInfo().volumeSize);
    assertEquals(
        Integer.valueOf(300),
        currentOverrides.getAzOverrides().get(az3).getDeviceInfo().volumeSize);
  }

  @Test
  public void testUpdateAZVolumeOverrides_WithDedicatedMaster() {
    // Test that isDedicatedMaster=true uses MASTER server type
    UserIntent currentIntent = new UserIntent();
    UserIntent otherIntent = new UserIntent();

    UUID az1 = UUID.randomUUID();
    Set<UUID> azs = new HashSet<>();
    azs.add(az1);

    // Setup other UserIntent with per-process device info for both MASTER and TSERVER
    UserIntentOverrides otherOverrides = new UserIntentOverrides();
    Map<UUID, AZOverrides> otherAzOverrides = new HashMap<>();

    DeviceInfo masterDeviceInfo = new DeviceInfo();
    masterDeviceInfo.volumeSize = 100;
    masterDeviceInfo.numVolumes = 1;

    DeviceInfo tserverDeviceInfo = new DeviceInfo();
    tserverDeviceInfo.volumeSize = 200;
    tserverDeviceInfo.numVolumes = 2;

    DeviceInfo azLevelDeviceInfo = new DeviceInfo();
    azLevelDeviceInfo.volumeSize = 50;

    AZOverrides azOverride = new AZOverrides();
    azOverride.setDeviceInfo(azLevelDeviceInfo);

    Map<ServerType, PerProcessDetails> perProcess = new HashMap<>();
    PerProcessDetails masterDetails = new PerProcessDetails();
    masterDetails.setDeviceInfo(masterDeviceInfo);
    PerProcessDetails tserverDetails = new PerProcessDetails();
    tserverDetails.setDeviceInfo(tserverDeviceInfo);

    perProcess.put(ServerType.MASTER, masterDetails);
    perProcess.put(ServerType.TSERVER, tserverDetails);
    azOverride.setPerProcess(perProcess);

    otherAzOverrides.put(az1, azOverride);
    otherOverrides.setAzOverrides(otherAzOverrides);
    otherIntent.setUserIntentOverrides(otherOverrides);

    // Execute with isDedicatedMaster=true
    currentIntent.updateAZVolumeOverrides(otherIntent, azs, null, true);

    // Verify: should use MASTER per-process device info
    UserIntentOverrides currentOverrides = currentIntent.getUserIntentOverrides();
    assertNotNull(currentOverrides);
    AZOverrides currentAz1 = currentOverrides.getAzOverrides().get(az1);
    assertNotNull(currentAz1);

    // AZ-level device info should be copied
    assertNotNull(currentAz1.getDeviceInfo());
    assertEquals(Integer.valueOf(50), currentAz1.getDeviceInfo().volumeSize);

    // Per-process MASTER device info should be copied
    assertNotNull(currentAz1.getPerProcess());
    assertNotNull(currentAz1.getPerProcess().get(ServerType.MASTER));
    DeviceInfo copiedMasterDeviceInfo =
        currentAz1.getPerProcess().get(ServerType.MASTER).getDeviceInfo();
    assertNotNull(copiedMasterDeviceInfo);
    assertEquals(Integer.valueOf(100), copiedMasterDeviceInfo.volumeSize);
    assertEquals(Integer.valueOf(1), copiedMasterDeviceInfo.numVolumes);

    // Assert tserver per-process is null
    assertNull(currentAz1.getPerProcess().get(ServerType.TSERVER));
  }

  @Test
  public void testUpdateAZVolumeOverrides_WithTServer() {
    // Test that isDedicatedMaster=false uses TSERVER server type
    UserIntent currentIntent = new UserIntent();
    UserIntent otherIntent = new UserIntent();

    UUID az1 = UUID.randomUUID();
    Set<UUID> azs = new HashSet<>();
    azs.add(az1);

    // Setup other UserIntent with per-process device info
    UserIntentOverrides otherOverrides = new UserIntentOverrides();
    Map<UUID, AZOverrides> otherAzOverrides = new HashMap<>();

    DeviceInfo masterDeviceInfo = new DeviceInfo();
    masterDeviceInfo.volumeSize = 100;

    DeviceInfo tserverDeviceInfo = new DeviceInfo();
    tserverDeviceInfo.volumeSize = 200;
    tserverDeviceInfo.numVolumes = 2;

    AZOverrides azOverride = new AZOverrides();
    Map<ServerType, PerProcessDetails> perProcess = new HashMap<>();
    PerProcessDetails masterDetails = new PerProcessDetails();
    masterDetails.setDeviceInfo(masterDeviceInfo);
    PerProcessDetails tserverDetails = new PerProcessDetails();
    tserverDetails.setDeviceInfo(tserverDeviceInfo);

    perProcess.put(ServerType.MASTER, masterDetails);
    perProcess.put(ServerType.TSERVER, tserverDetails);
    azOverride.setPerProcess(perProcess);

    otherAzOverrides.put(az1, azOverride);
    otherOverrides.setAzOverrides(otherAzOverrides);
    otherIntent.setUserIntentOverrides(otherOverrides);

    // Execute with isDedicatedMaster=false
    currentIntent.updateAZVolumeOverrides(otherIntent, azs, null, false);

    // Verify: should use TSERVER per-process device info
    UserIntentOverrides currentOverrides = currentIntent.getUserIntentOverrides();
    assertNotNull(currentOverrides);
    AZOverrides currentAz1 = currentOverrides.getAzOverrides().get(az1);
    assertNotNull(currentAz1);

    // Per-process TSERVER device info should be copied
    assertNotNull(currentAz1.getPerProcess());
    assertNotNull(currentAz1.getPerProcess().get(ServerType.TSERVER));
    DeviceInfo copiedTserverDeviceInfo =
        currentAz1.getPerProcess().get(ServerType.TSERVER).getDeviceInfo();
    assertNotNull(copiedTserverDeviceInfo);
    assertEquals(Integer.valueOf(200), copiedTserverDeviceInfo.volumeSize);
    assertEquals(Integer.valueOf(2), copiedTserverDeviceInfo.numVolumes);

    // per-process master should be null
    assertNull(currentAz1.getPerProcess().get(ServerType.MASTER));
  }

  @Test
  public void testUpdateAZVolumeOverrides_OtherIntentHasNoOverrides() {
    // Test when other UserIntent has no overrides - should unset current intent's overrides
    UserIntent currentIntent = new UserIntent();
    UserIntent otherIntent = new UserIntent();

    UUID az1 = UUID.randomUUID();
    Set<UUID> azs = new HashSet<>();
    azs.add(az1);

    // Setup currentIntent with initial overrides (AZ-level and per-process)
    UserIntentOverrides currentOverrides = new UserIntentOverrides();
    Map<UUID, AZOverrides> currentAzOverrides = new HashMap<>();

    DeviceInfo currentDeviceInfo = new DeviceInfo();
    currentDeviceInfo.volumeSize = 100;
    currentDeviceInfo.numVolumes = 1;

    DeviceInfo currentTserverDeviceInfo = new DeviceInfo();
    currentTserverDeviceInfo.volumeSize = 200;
    currentTserverDeviceInfo.numVolumes = 2;

    AZOverrides currentAzOverride = new AZOverrides();

    Map<ServerType, PerProcessDetails> currentPerProcess = new HashMap<>();
    PerProcessDetails currentTserverDetails = new PerProcessDetails();
    currentTserverDetails.setDeviceInfo(currentTserverDeviceInfo);
    currentPerProcess.put(ServerType.TSERVER, currentTserverDetails);
    currentAzOverride.setPerProcess(currentPerProcess);

    currentAzOverrides.put(az1, currentAzOverride);
    currentOverrides.setAzOverrides(currentAzOverrides);
    currentIntent.setUserIntentOverrides(currentOverrides);

    // Verify initial state
    assertNotNull(currentIntent.getUserIntentOverrides());
    assertNotNull(currentIntent.getUserIntentOverrides().getAzOverrides().get(az1));
    assertNotNull(
        currentIntent
            .getUserIntentOverrides()
            .getAzOverrides()
            .get(az1)
            .getPerProcess()
            .get(ServerType.TSERVER));
    assertEquals(
        Integer.valueOf(200),
        currentIntent
            .getUserIntentOverrides()
            .getAzOverrides()
            .get(az1)
            .getPerProcess()
            .get(ServerType.TSERVER)
            .getDeviceInfo()
            .volumeSize);

    // otherIntent has no overrides
    otherIntent.setUserIntentOverrides(null);

    // Execute
    currentIntent.updateAZVolumeOverrides(otherIntent, azs, null, false);

    // Verify: current intent's overrides should be unset (deviceInfo and per-process deviceInfo
    // should be null)
    UserIntentOverrides updatedOverrides = currentIntent.getUserIntentOverrides();
    assertNotNull(updatedOverrides);
    assertNull(updatedOverrides.getAzOverrides());
  }

  @Test
  public void testUpdateAZVolumeOverrides_CurrentIntentHasNoOverrides() {
    // Test when current UserIntent has no overrides initially
    UserIntent currentIntent = new UserIntent();
    UserIntent otherIntent = new UserIntent();

    UUID az1 = UUID.randomUUID();
    Set<UUID> azs = new HashSet<>();
    azs.add(az1);

    // Setup other UserIntent with device info
    UserIntentOverrides otherOverrides = new UserIntentOverrides();
    Map<UUID, AZOverrides> otherAzOverrides = new HashMap<>();

    DeviceInfo deviceInfo = new DeviceInfo();
    deviceInfo.volumeSize = 100;

    AZOverrides azOverride = new AZOverrides();
    azOverride.setDeviceInfo(deviceInfo);
    otherAzOverrides.put(az1, azOverride);
    otherOverrides.setAzOverrides(otherAzOverrides);
    otherIntent.setUserIntentOverrides(otherOverrides);

    // currentIntent has no overrides
    currentIntent.setUserIntentOverrides(null);

    // Execute
    currentIntent.updateAZVolumeOverrides(otherIntent, azs, null, false);

    // Verify: current intent should now have overrides
    UserIntentOverrides currentOverrides = currentIntent.getUserIntentOverrides();
    assertNotNull(currentOverrides);
    assertNotNull(currentOverrides.getAzOverrides());
    assertEquals(1, currentOverrides.getAzOverrides().size());

    AZOverrides currentAz1 = currentOverrides.getAzOverrides().get(az1);
    assertNotNull(currentAz1);
    assertNotNull(currentAz1.getDeviceInfo());
    assertEquals(Integer.valueOf(100), currentAz1.getDeviceInfo().volumeSize);
  }

  @Test
  public void testUpdateAZVolumeOverrides_OnlyPerProcessDeviceInfo() {
    // Test when only per-process device info exists (no AZ-level device info)
    UserIntent currentIntent = new UserIntent();
    UserIntent otherIntent = new UserIntent();

    UUID az1 = UUID.randomUUID();
    Set<UUID> azs = new HashSet<>();
    azs.add(az1);

    // Setup other UserIntent with only per-process device info
    UserIntentOverrides otherOverrides = new UserIntentOverrides();
    Map<UUID, AZOverrides> otherAzOverrides = new HashMap<>();

    DeviceInfo tserverDeviceInfo = new DeviceInfo();
    tserverDeviceInfo.volumeSize = 200;

    AZOverrides azOverride = new AZOverrides();
    // No AZ-level device info
    azOverride.setDeviceInfo(null);

    Map<ServerType, PerProcessDetails> perProcess = new HashMap<>();
    PerProcessDetails tserverDetails = new PerProcessDetails();
    tserverDetails.setDeviceInfo(tserverDeviceInfo);
    perProcess.put(ServerType.TSERVER, tserverDetails);
    azOverride.setPerProcess(perProcess);

    otherAzOverrides.put(az1, azOverride);
    otherOverrides.setAzOverrides(otherAzOverrides);
    otherIntent.setUserIntentOverrides(otherOverrides);

    // Execute
    currentIntent.updateAZVolumeOverrides(otherIntent, azs, null, false);

    // Verify: per-process device info should be copied, AZ-level should be null
    UserIntentOverrides currentOverrides = currentIntent.getUserIntentOverrides();
    assertNotNull(currentOverrides);
    AZOverrides currentAz1 = currentOverrides.getAzOverrides().get(az1);
    assertNotNull(currentAz1);

    // AZ-level device info should be null
    assertNull(currentAz1.getDeviceInfo());

    // Per-process TSERVER device info should be copied
    assertNotNull(currentAz1.getPerProcess());
    assertNotNull(currentAz1.getPerProcess().get(ServerType.TSERVER));
    DeviceInfo copiedTserverDeviceInfo =
        currentAz1.getPerProcess().get(ServerType.TSERVER).getDeviceInfo();
    assertNotNull(copiedTserverDeviceInfo);
    assertEquals(Integer.valueOf(200), copiedTserverDeviceInfo.volumeSize);
  }

  @Test
  public void testUpdateAZVolumeOverrides_MultipleAZsWithMixedConfig() {
    // Test multiple AZs with different configurations
    UserIntent currentIntent = new UserIntent();
    UserIntent otherIntent = new UserIntent();

    UUID az1 = UUID.randomUUID();
    UUID az2 = UUID.randomUUID();
    UUID az3 = UUID.randomUUID();
    Set<UUID> azs = new HashSet<>();
    azs.add(az1);
    azs.add(az2);
    azs.add(az3);

    // Setup other UserIntent with different configs for each AZ
    UserIntentOverrides otherOverrides = new UserIntentOverrides();
    Map<UUID, AZOverrides> otherAzOverrides = new HashMap<>();

    // AZ1: Only AZ-level device info
    DeviceInfo deviceInfo1 = new DeviceInfo();
    deviceInfo1.volumeSize = 100;
    AZOverrides azOverride1 = new AZOverrides();
    azOverride1.setDeviceInfo(deviceInfo1);

    // AZ2: Only per-process device info
    DeviceInfo tserverDeviceInfo2 = new DeviceInfo();
    tserverDeviceInfo2.volumeSize = 200;
    AZOverrides azOverride2 = new AZOverrides();
    Map<ServerType, PerProcessDetails> perProcess2 = new HashMap<>();
    PerProcessDetails tserverDetails2 = new PerProcessDetails();
    tserverDetails2.setDeviceInfo(tserverDeviceInfo2);
    perProcess2.put(ServerType.TSERVER, tserverDetails2);
    azOverride2.setPerProcess(perProcess2);

    // AZ3: Both AZ-level and per-process device info
    DeviceInfo deviceInfo3 = new DeviceInfo();
    deviceInfo3.volumeSize = 300;
    DeviceInfo tserverDeviceInfo3 = new DeviceInfo();
    tserverDeviceInfo3.volumeSize = 350;
    AZOverrides azOverride3 = new AZOverrides();
    azOverride3.setDeviceInfo(deviceInfo3);
    Map<ServerType, PerProcessDetails> perProcess3 = new HashMap<>();
    PerProcessDetails tserverDetails3 = new PerProcessDetails();
    tserverDetails3.setDeviceInfo(tserverDeviceInfo3);
    perProcess3.put(ServerType.TSERVER, tserverDetails3);
    azOverride3.setPerProcess(perProcess3);

    otherAzOverrides.put(az1, azOverride1);
    otherAzOverrides.put(az2, azOverride2);
    otherAzOverrides.put(az3, azOverride3);
    otherOverrides.setAzOverrides(otherAzOverrides);
    otherIntent.setUserIntentOverrides(otherOverrides);

    // Execute
    currentIntent.updateAZVolumeOverrides(otherIntent, azs, null, false);

    // Verify all three AZs
    UserIntentOverrides currentOverrides = currentIntent.getUserIntentOverrides();
    assertNotNull(currentOverrides);
    assertEquals(3, currentOverrides.getAzOverrides().size());

    // AZ1: Only AZ-level
    AZOverrides currentAz1 = currentOverrides.getAzOverrides().get(az1);
    assertNotNull(currentAz1);
    assertNotNull(currentAz1.getDeviceInfo());
    assertEquals(Integer.valueOf(100), currentAz1.getDeviceInfo().volumeSize);
    assertNull(currentAz1.getPerProcess());

    // AZ2: Only per-process
    AZOverrides currentAz2 = currentOverrides.getAzOverrides().get(az2);
    assertNotNull(currentAz2);
    assertNull(currentAz2.getDeviceInfo());
    assertNotNull(currentAz2.getPerProcess());
    assertNotNull(currentAz2.getPerProcess().get(ServerType.TSERVER));
    assertEquals(
        Integer.valueOf(200),
        currentAz2.getPerProcess().get(ServerType.TSERVER).getDeviceInfo().volumeSize);

    // AZ3: Both
    AZOverrides currentAz3 = currentOverrides.getAzOverrides().get(az3);
    assertNotNull(currentAz3);
    assertNotNull(currentAz3.getDeviceInfo());
    assertEquals(Integer.valueOf(300), currentAz3.getDeviceInfo().volumeSize);
    assertNotNull(currentAz3.getPerProcess());
    assertNotNull(currentAz3.getPerProcess().get(ServerType.TSERVER));
    assertEquals(
        Integer.valueOf(350),
        currentAz3.getPerProcess().get(ServerType.TSERVER).getDeviceInfo().volumeSize);
  }

  @Test
  public void testUnsetCgroupSize_ClearsCgroupSizeFromAZOverrides() {
    // Test that cgroupSize is cleared from AZ overrides when other fields exist
    UserIntentOverrides overrides = new UserIntentOverrides();
    Map<UUID, AZOverrides> azOverrides = new HashMap<>();

    UUID az1 = UUID.randomUUID();
    DeviceInfo deviceInfo = new DeviceInfo();
    deviceInfo.volumeSize = 100;

    AZOverrides azOverride = new AZOverrides();
    azOverride.setCgroupSize(1024);
    azOverride.setDeviceInfo(deviceInfo);

    azOverrides.put(az1, azOverride);
    overrides.setAzOverrides(azOverrides);

    // Verify initial state
    assertEquals(Integer.valueOf(1024), overrides.getAzOverrides().get(az1).getCgroupSize());

    // Execute
    overrides.unsetCgroupSize();

    // Verify: cgroupSize should be cleared, but other fields should remain
    assertNotNull(overrides.getAzOverrides());
    AZOverrides updatedAzOverride = overrides.getAzOverrides().get(az1);
    assertNotNull(updatedAzOverride);
    assertNull(updatedAzOverride.getCgroupSize());
    assertNotNull(updatedAzOverride.getDeviceInfo());
    assertEquals(Integer.valueOf(100), updatedAzOverride.getDeviceInfo().volumeSize);
  }

  @Test
  public void testUnsetCgroupSize_RemovesOverridesWhenCgroupSizeWasOnlyValue() {
    // Test that azOverrides becomes null when cgroupSize was the only value set
    UserIntentOverrides overrides = new UserIntentOverrides();
    Map<UUID, AZOverrides> azOverrides = new HashMap<>();

    UUID az1 = UUID.randomUUID();
    AZOverrides azOverride = new AZOverrides();
    azOverride.setCgroupSize(2048);

    azOverrides.put(az1, azOverride);
    overrides.setAzOverrides(azOverrides);

    // Verify initial state
    assertNotNull(overrides.getAzOverrides());
    assertEquals(Integer.valueOf(2048), overrides.getAzOverrides().get(az1).getCgroupSize());

    // Execute
    overrides.unsetCgroupSize();

    // Verify: azOverrides should be null since cgroupSize was the only value
    assertNull(overrides.getAzOverrides());
  }

  private static NodeDetails node(UUID placementUuid, String instanceType) {
    NodeDetails node = new NodeDetails();
    node.placementUuid = placementUuid;
    node.nodeName = "n-" + UUID.randomUUID();
    node.azUuid = UUID.randomUUID();
    node.cloudInfo = new CloudSpecificInfo();
    node.cloudInfo.instance_type = instanceType;
    return node;
  }

  private Cluster buildClusterForMasterFieldsValidation(
      boolean dedicatedNodes,
      boolean setMasterDeviceInfo,
      boolean setMasterInstanceType,
      Common.CloudType cloudType) {
    UserIntent userIntent = new UserIntent();
    ProviderInitializer pi =
        TestUtils.getProviderInitializerForTests(userIntent, UUID.randomUUID())
            .setProviderType(cloudType)
            .setDeviceInfo(ApiUtils.getDummyDeviceInfo(1, 100));
    userIntent.dedicatedNodes = dedicatedNodes;
    if (setMasterDeviceInfo) {
      pi.setMasterDeviceInfo(ApiUtils.getDummyDeviceInfo(1, 50));
    }
    if (setMasterInstanceType) {
      pi.setMasterInstanceType("m5.large");
    }
    if (cloudType.equals(Common.CloudType.kubernetes)) {
      pi.updateDeviceInfo(di -> di.storageType = null);
      if (setMasterDeviceInfo) {
        pi.updateMasterDeviceInfo(mdi -> mdi.storageType = null);
      }
    } else if (cloudType.equals(Common.CloudType.gcp)) {
      pi.updateDeviceInfo(di -> di.storageType = StorageType.Persistent);
      if (setMasterDeviceInfo) {
        pi.updateMasterDeviceInfo(mdi -> mdi.storageType = StorageType.Persistent);
      }
    }
    Cluster cluster = new Cluster(ClusterType.PRIMARY, userIntent);
    cluster.uuid = UUID.randomUUID();
    cluster.placementInfo = new PlacementInfo();
    return cluster;
  }

  private static DeviceInfo baseDeviceInfoWithStorageClass() {
    DeviceInfo base = new DeviceInfo();
    base.volumeSize = 375;
    base.numVolumes = 1;
    base.mountPoints = "/mnt/d0";
    base.storageType = StorageType.Persistent;
    base.storageClass = "standard";
    return base;
  }

  @Test
  public void mergeDeviceInfosKeepsBaseStorageClassWhenOverrideIsBlank() {
    DeviceInfo base = baseDeviceInfoWithStorageClass();
    // A partially populated override, e.g. the v2 resize API's per-process storage_spec, which
    // maps only volumeSize. `storageClass` is "" from the field initializer, not null.
    DeviceInfo override = new DeviceInfo();
    override.volumeSize = 380;

    DeviceInfo merged = UserIntent.mergeDeviceInfos(base, override);

    assertEquals("standard", merged.storageClass);
    assertEquals((Object) 380, merged.volumeSize);
    // Fields the override leaves null still come from the base.
    assertEquals((Object) 1, merged.numVolumes);
    assertEquals("/mnt/d0", merged.mountPoints);
    assertEquals(StorageType.Persistent, merged.storageType);
  }

  @Test
  public void mergeDeviceInfosKeepsBaseStorageClassWhenOverrideIsNull() {
    DeviceInfo base = baseDeviceInfoWithStorageClass();
    DeviceInfo override = new DeviceInfo();
    override.volumeSize = 380;
    override.storageClass = null;

    assertEquals("standard", UserIntent.mergeDeviceInfos(base, override).storageClass);
  }

  @Test
  public void mergeDeviceInfosAppliesOverriddenStorageClass() {
    DeviceInfo base = baseDeviceInfoWithStorageClass();
    DeviceInfo override = new DeviceInfo();
    override.storageClass = "premium";

    // Only a blank storage class means "not overriden"; a real one must still win.
    assertEquals("premium", UserIntent.mergeDeviceInfos(base, override).storageClass);
  }

  private static PlacementCloud addPlacementCloud(PlacementInfo placementInfo) {
    PlacementCloud cloud = new PlacementCloud();
    cloud.uuid = UUID.randomUUID();
    placementInfo.cloudList.add(cloud);
    return cloud;
  }

  private static UUID addPlacementRegion(PlacementCloud cloud, int numAzs) {
    PlacementRegion region = new PlacementRegion();
    region.uuid = UUID.randomUUID();
    for (int i = 0; i < numAzs; i++) {
      PlacementAZ az = new PlacementAZ();
      az.uuid = UUID.randomUUID();
      region.azList.add(az);
    }
    cloud.regionList.add(region);
    return region.uuid;
  }

  private static Cluster clusterWithPlacement(PlacementInfo placementInfo) {
    Cluster cluster = new Cluster(ClusterType.PRIMARY, new UserIntent());
    cluster.placementInfo = placementInfo;
    return cluster;
  }

  @Test
  public void getAllRegionUUIDsKeepsPlacementOrderAcrossClouds() {
    PlacementInfo placementInfo = new PlacementInfo();
    List<UUID> expected = new ArrayList<>();
    // Enough regions that a hash-ordered set would almost surely reorder them.
    for (int c = 0; c < 2; c++) {
      PlacementCloud cloud = addPlacementCloud(placementInfo);
      for (int r = 0; r < 5; r++) {
        expected.add(addPlacementRegion(cloud, 2 /* numAzs */));
      }
    }
    Cluster cluster = clusterWithPlacement(placementInfo);

    // Several AZs per region must still yield each region once.
    assertEquals(expected, new ArrayList<>(cluster.getAllRegionUUIDs()));
  }

  private static UUID addPlacementRegion(PlacementCloud cloud, String code) {
    UUID uuid = addPlacementRegion(cloud, 1 /* numAzs */);
    cloud.regionList.get(cloud.regionList.size() - 1).code = code;
    return uuid;
  }

  private static PlacementCloud addPlacementCloud(PlacementInfo placementInfo, UUID providerUUID) {
    PlacementCloud cloud = addPlacementCloud(placementInfo);
    cloud.uuid = providerUUID;
    return cloud;
  }

  @Test
  public void getFirstRegionUUIDPicksLowestCodeOfDefaultProvider() {
    List<UUID> providers = new ArrayList<>(List.of(UUID.randomUUID(), UUID.randomUUID()));
    Collections.sort(providers);
    UUID defaultProvider = providers.get(0);
    UUID otherProvider = providers.get(1);

    PlacementInfo placementInfo = new PlacementInfo();
    // The other provider's region comes first and has the lowest code overall.
    addPlacementRegion(addPlacementCloud(placementInfo, otherProvider), "a-region");
    PlacementCloud defaultCloud = addPlacementCloud(placementInfo, defaultProvider);
    addPlacementRegion(defaultCloud, "z-region");
    UUID expected = addPlacementRegion(defaultCloud, "m-region");

    Cluster cluster = clusterWithPlacement(placementInfo);
    cluster.userIntent.getOrCreateProviderSpecification(defaultProvider);
    cluster.userIntent.getOrCreateProviderSpecification(otherProvider);

    assertEquals(expected, Util.getFirstRegionUUID(cluster));
  }

  @Test
  public void getFirstRegionUUIDSkipsProviderWithoutAZs() {
    List<UUID> providers = new ArrayList<>(List.of(UUID.randomUUID(), UUID.randomUUID()));
    Collections.sort(providers);
    UUID unplacedProvider = providers.get(0);
    UUID placedProvider = providers.get(1);

    PlacementInfo placementInfo = new PlacementInfo();
    UUID expected =
        addPlacementRegion(addPlacementCloud(placementInfo, placedProvider), "a-region");

    Cluster cluster = clusterWithPlacement(placementInfo);
    // The lowest-UUID provider has a spec but no AZ in the placement.
    cluster.userIntent.getOrCreateProviderSpecification(unplacedProvider);
    cluster.userIntent.getOrCreateProviderSpecification(placedProvider);

    assertEquals(expected, Util.getFirstRegionUUID(cluster));
  }

  @Test
  public void getFirstRegionUUIDUsesPartitionsWhenPresent() {
    UUID provider = UUID.randomUUID();

    PlacementInfo ignored = new PlacementInfo();
    addPlacementRegion(addPlacementCloud(ignored, provider), "a-region");
    Cluster cluster = clusterWithPlacement(ignored);
    cluster.userIntent.provider = provider.toString();

    PlacementInfo partitionPlacement = new PlacementInfo();
    UUID partitionRegion =
        addPlacementRegion(addPlacementCloud(partitionPlacement, provider), "b-region");
    PartitionInfo partition = new PartitionInfo();
    partition.setName("p1");
    partition.setDefaultPartition(true);
    partition.setPlacement(partitionPlacement);
    cluster.setPartitions(List.of(partition));

    assertEquals(Set.of(partitionRegion), cluster.getAllRegionUUIDs());
    assertEquals(partitionRegion, Util.getFirstRegionUUID(cluster));
  }

  @Test
  public void getFirstRegionUUIDThrowsWithoutPlacement() {
    // A provider is required: without one getDefaultProviderUUID throws before the placement
    // is looked at.
    UUID provider = UUID.randomUUID();

    Cluster noPlacement = clusterWithPlacement(null);
    noPlacement.userIntent.provider = provider.toString();
    assertTrue(noPlacement.getAllRegionUUIDs().isEmpty());
    NoSuchElementException e =
        assertThrows(NoSuchElementException.class, () -> Util.getFirstRegionUUID(noPlacement));
    assertEquals("No placement for cluster " + noPlacement.uuid, e.getMessage());

    Cluster emptyPlacement = clusterWithPlacement(new PlacementInfo());
    emptyPlacement.userIntent.provider = provider.toString();
    assertTrue(emptyPlacement.getAllRegionUUIDs().isEmpty());
    e = assertThrows(NoSuchElementException.class, () -> Util.getFirstRegionUUID(emptyPlacement));
    assertEquals(
        "No regions of provider " + provider + " in placement for cluster " + emptyPlacement.uuid,
        e.getMessage());
  }
}
