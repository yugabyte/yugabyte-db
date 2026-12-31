// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.upgrade;

import static com.yugabyte.yw.common.ApiUtils.getTestUserIntent;
import static com.yugabyte.yw.models.TaskInfo.State.Failure;
import static com.yugabyte.yw.models.TaskInfo.State.Success;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyList;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.ArgumentMatchers.argThat;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.atLeast;
import static org.mockito.Mockito.doAnswer;
import static org.mockito.Mockito.lenient;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import api.v2.mappers.UniverseVMImageUpgradeMapper;
import api.v2.models.UniverseVMImageUpgradeSpec;
import api.v2.models.VMImageClusterSpec;
import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.google.common.collect.ImmutableList;
import com.google.common.collect.ImmutableMap;
import com.google.common.collect.ImmutableSet;
import com.yugabyte.yw.cloud.PublicCloudConstants.Architecture;
import com.yugabyte.yw.cloud.PublicCloudConstants.StorageType;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.MockUpgrade;
import com.yugabyte.yw.commissioner.UpgradeTaskBase;
import com.yugabyte.yw.commissioner.tasks.local.LocalProviderUniverseTestBase;
import com.yugabyte.yw.commissioner.tasks.params.NodeTaskParams;
import com.yugabyte.yw.commissioner.tasks.subtasks.CreateRootVolumes;
import com.yugabyte.yw.commissioner.tasks.subtasks.DoCapacityReservation;
import com.yugabyte.yw.commissioner.tasks.subtasks.ReplaceRootVolume;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.NodeManager;
import com.yugabyte.yw.common.NodeManager.NodeCommandType;
import com.yugabyte.yw.common.NodeUniverseContext;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.ProviderInitializer;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.config.CustomerConfKeys;
import com.yugabyte.yw.common.config.ProviderConfKeys;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.forms.AdditionalServicesStateData;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UpgradeTaskParams;
import com.yugabyte.yw.forms.VMImageUpgradeParams;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.ImageBundle;
import com.yugabyte.yw.models.ImageBundleDetails;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.NodeAgent;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.RuntimeConfigEntry;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.CloudSpecificInfo;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.StateTransitionDetails;
import com.yugabyte.yw.models.helpers.TaskType;
import com.yugabyte.yw.nodeagent.ConfigureServiceOutput;
import io.ebean.DB;
import java.nio.file.Files;
import java.nio.file.Paths;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.Optional;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;
import java.util.function.BiConsumer;
import java.util.function.Function;
import java.util.function.Supplier;
import java.util.stream.Collectors;
import java.util.stream.IntStream;
import java.util.stream.Stream;
import org.apache.commons.lang3.ArrayUtils;
import org.jetbrains.annotations.NotNull;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.ArgumentCaptor;
import org.mockito.ArgumentMatcher;
import org.mockito.InjectMocks;
import org.mockito.Mockito;
import org.mockito.junit.MockitoJUnitRunner;
import play.libs.Json;

@RunWith(MockitoJUnitRunner.class)
public class VMImageUpgradeTest extends UpgradeTaskTest {

  private static class CreateRootVolumesMatcher implements ArgumentMatcher<NodeTaskParams> {
    private final UUID azUUID;

    public CreateRootVolumesMatcher(UUID azUUID) {
      this.azUUID = azUUID;
    }

    @Override
    public boolean matches(NodeTaskParams right) {
      if (!(right instanceof CreateRootVolumes.Params)) {
        return false;
      }

      return right.azUuid.equals(this.azUUID);
    }
  }

  @InjectMocks private VMImageUpgrade vmImageUpgrade;

  @Override
  @Before
  public void setUp() {
    super.setUp();
    setCheckNodesAreSafeToTakeDown(mockClient);
    setFollowerLagMock();
    setUnderReplicatedTabletsMock();
    vmImageUpgrade.setUserTaskUUID(UUID.randomUUID());
    factory.globalRuntimeConf().setValue("yb.checks.leaderless_tablets.enabled", "false");
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    mockLocaleCheckResponse(mockNodeUniverseManager);
    when(mockNodeUniverseManager.runCommand(
            any(NodeUniverseContext.class), eq(ImmutableList.of("cat", "/etc/fstab"))))
        .thenReturn(
            ShellResponse.create(
                0, ShellResponse.RUN_COMMAND_OUTPUT_PREFIX + "UUID=abc /mnt/d0 xfs defaults 0 0"));
  }

  private TaskInfo submitTask(VMImageUpgradeParams requestParams, int version) {
    return submitTask(requestParams, TaskType.VMImageUpgrade, commissioner, version);
  }

  @Test
  public void testVMImageUpgrade() {
    Region secondRegion = Region.create(defaultProvider, "region-2", "Region 2", "yb-image-1");
    AvailabilityZone az4 = AvailabilityZone.createOrThrow(secondRegion, "az-4", "AZ 4", "subnet-4");

    Universe.UniverseUpdater updater =
        universe -> {
          UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
          Cluster primaryCluster = universeDetails.getPrimaryCluster();
          UserIntent userIntent = primaryCluster.userIntent;
          userIntent.regionList = ImmutableList.of(region.getUuid(), secondRegion.getUuid());

          PlacementInfo placementInfo = primaryCluster.placementInfo;
          PlacementInfoUtil.addPlacementZone(az4.getUuid(), placementInfo, 1, 2, false);
          universe.setUniverseDetails(universeDetails);

          for (int idx = userIntent.numNodes + 1; idx <= userIntent.numNodes + 2; idx++) {
            NodeDetails node = new NodeDetails();
            node.nodeIdx = idx;
            node.placementUuid = primaryCluster.uuid;
            node.nodeName = "host-n" + idx;
            node.isMaster = true;
            node.isTserver = true;
            node.cloudInfo = new CloudSpecificInfo();
            node.cloudInfo.private_ip = "10.0.0." + idx;
            node.cloudInfo.cloud = "aws";
            node.cloudInfo.az = az4.getCode();
            node.azUuid = az4.getUuid();
            node.state = NodeDetails.NodeState.Live;
            universeDetails.nodeDetailsSet.add(node);
          }

          for (NodeDetails node : universeDetails.nodeDetailsSet) {
            node.nodeUuid = UUID.randomUUID();
          }

          userIntent.numNodes += 2;
          DeviceInfo deviceInfo = new DeviceInfo();
          deviceInfo.storageType = StorageType.Persistent;
          deviceInfo.numVolumes = 1;
          ProviderInitializer initializer = TestUtils.existingProviderInitializer(userIntent);
          initializer.setProviderType(CloudType.aws);
          initializer.setDeviceInfo(deviceInfo);
        };

    defaultUniverse = Universe.saveDetails(defaultUniverse.getUniverseUUID(), updater);

    VMImageUpgradeParams taskParams = new VMImageUpgradeParams();
    taskParams.clusters = defaultUniverse.getUniverseDetails().clusters;
    taskParams.machineImages.put(region.getUuid(), "test-vm-image-1");
    taskParams.machineImages.put(secondRegion.getUuid(), "test-vm-image-2");

    Map<UUID, List<String>> createVolumeOutput =
        Stream.of(az1, az2, az3)
            .collect(
                Collectors.toMap(
                    az -> az.getUuid(),
                    az ->
                        Collections.singletonList(String.format("root-volume-%s", az.getCode()))));
    // AZ 4 has 2 nodes so return 2 volumes here
    createVolumeOutput.put(az4.getUuid(), Arrays.asList("root-volume-4", "root-volume-5"));

    // Use output for verification and response is the raw string that parses into output.
    Map<UUID, String> createVolumeOutputResponse =
        Stream.of(az1, az2, az3)
            .collect(
                Collectors.toMap(
                    az -> az.getUuid(),
                    az ->
                        String.format(
                            "{\"boot_disks_per_zone\":[\"root-volume-%s\"], "
                                + "\"root_device_name\":\"/dev/sda1\"}",
                            az.getCode())));
    createVolumeOutputResponse.put(
        az4.getUuid(),
        "{\"boot_disks_per_zone\":[\"root-volume-4\", \"root-volume-5\"], "
            + "\"root_device_name\":\"/dev/sda1\"}");

    for (Map.Entry<UUID, String> e : createVolumeOutputResponse.entrySet()) {
      when(mockNodeManager.nodeCommand(
              eq(NodeCommandType.Create_Root_Volumes),
              argThat(new CreateRootVolumesMatcher(e.getKey()))))
          .thenReturn(ShellResponse.create(0, e.getValue()));
    }

    TaskInfo taskInfo = submitTask(taskParams, defaultUniverse.getVersion());
    if (taskInfo.getTaskState() == TaskInfo.State.Failure) {
      throw new IllegalStateException(
          "Task failed " + LocalProviderUniverseTestBase.getAllErrorsStr(taskInfo));
    }
    assertEquals(100.0, taskInfo.getPercentCompleted(), 0);

    List<JsonNode> createRootVolumeParams =
        Arrays.asList(
            Json.newObject()
                .put("numVolumes", "1")
                .put("machineImage", taskParams.machineImages.get(region.getUuid())),
            Json.newObject()
                .put("numVolumes", "1")
                .put("machineImage", taskParams.machineImages.get(region.getUuid())),
            Json.newObject()
                .put("numVolumes", "1")
                .put("machineImage", taskParams.machineImages.get(region.getUuid())),
            Json.newObject()
                .put("numVolumes", "2")
                .put("machineImage", taskParams.machineImages.get(secondRegion.getUuid())));
    List<Integer> nodeOrder = Arrays.asList(1, 3, 4, 5, 2);

    MockUpgrade mockUpgrade = initMockUpgrade();
    mockUpgrade
        .precheckTasks(getPrecheckTasks(true))
        .addSimultaneousTasks(
            TaskType.CreateRootVolumes, createRootVolumeParams.toArray(new JsonNode[0]))
        .upgradeRound(UpgradeTaskParams.UpgradeOption.ROLLING_UPGRADE, true)
        .withContext(getUpgradeContext(mockUpgrade))
        .tserverTasks(
            TaskType.ReplaceRootVolume,
            TaskType.UpdateUniverseFields,
            TaskType.SetupYNP,
            TaskType.YNPProvisioning,
            TaskType.InstallNodeAgent,
            TaskType.SetNodeStatus,
            TaskType.CheckLocale,
            TaskType.CheckGlibc,
            TaskType.AnsibleConfigureServers,
            TaskType.AnsibleClusterServerCtl, // Stop tserver to be safe.
            TaskType.AnsibleConfigureServers // Gflags upgrade for tserver
            )
        .masterTasks(
            TaskType.AnsibleClusterServerCtl, // Stop master to be safe.
            TaskType.AnsibleConfigureServers) // Gflags upgrade for master
        .applyRound()
        .addTask(TaskType.ConfigureNodeExporterTls, null)
        .addTask(TaskType.UpdateUniverseFields, null)
        .addSimultaneousTasks(TaskType.DeleteRootVolumes, nodeOrder.size())
        .addTask(TaskType.MarkUniverseForHealthScriptReUpload, null)
        .verifyTasks(taskInfo.getSubTasks());

    // The captured fstab UUID mapping is passed into each YNP config and cleared from the node once
    // it's upgraded.
    assertNoSavedMappings();
    List<String> uploadedMappings = getUploadedYnpMappings();
    assertEquals(nodeOrder.size(), uploadedMappings.size());
    uploadedMappings.forEach(m -> assertEquals("/mnt/d0=abc", m));
  }

  /** The path_to_uuid_mapping of each YNP config uploaded to a node. */
  private List<String> getUploadedYnpMappings() {
    ArgumentCaptor<String> uploadedSourceCaptor = ArgumentCaptor.forClass(String.class);
    verify(mockNodeUniverseManager, atLeast(1))
        .uploadFileToNode(
            any(NodeUniverseContext.class),
            uploadedSourceCaptor.capture(),
            anyString(),
            anyString());
    return uploadedSourceCaptor.getAllValues().stream()
        .map(
            path -> {
              try {
                return Json.mapper().readTree(Files.readAllBytes(Paths.get(path)));
              } catch (Exception e) {
                return null;
              }
            })
        .filter(node -> node != null && node.has("ynp") && node.has("extra"))
        .map(node -> node.path("extra").path("path_to_uuid_mapping").asText())
        .collect(Collectors.toList());
  }

  @Test
  public void testVMImageUpgradeWithImageBundle() {
    Region secondRegion = Region.create(defaultProvider, "region-2", "Region 2", "yb-image-1");
    AvailabilityZone az4 = AvailabilityZone.createOrThrow(secondRegion, "az-4", "AZ 4", "subnet-4");

    ImageBundleDetails ibDetails = getImageBundleDetails(1, 2);
    ImageBundle bundle = ImageBundle.create(defaultProvider, "ib-1", ibDetails, true);

    Universe.UniverseUpdater updater =
        universe -> {
          UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
          Cluster primaryCluster = universeDetails.getPrimaryCluster();
          UserIntent userIntent = primaryCluster.userIntent;
          userIntent.regionList = ImmutableList.of(region.getUuid(), secondRegion.getUuid());

          PlacementInfo placementInfo = primaryCluster.placementInfo;
          PlacementInfoUtil.addPlacementZone(az4.getUuid(), placementInfo, 1, 2, false);
          universe.setUniverseDetails(universeDetails);

          for (NodeDetails node : universeDetails.nodeDetailsSet) {
            // Updating the region code in the node details.
            node.cloudInfo.region = "region-1";
            node.cloudInfo.cloud = Common.CloudType.aws.toString();
          }

          for (int idx = userIntent.numNodes + 1; idx <= userIntent.numNodes + 2; idx++) {
            NodeDetails node = new NodeDetails();
            node.nodeIdx = idx;
            node.placementUuid = primaryCluster.uuid;
            node.nodeName = "host-n" + idx;
            node.isMaster = true;
            node.isTserver = true;
            node.cloudInfo = new CloudSpecificInfo();
            node.cloudInfo.private_ip = "10.0.0." + idx;
            node.cloudInfo.az = az4.getCode();
            node.cloudInfo.region = "region-2";
            node.cloudInfo.cloud = Common.CloudType.aws.toString();
            node.azUuid = az4.getUuid();
            node.state = NodeDetails.NodeState.Live;
            universeDetails.nodeDetailsSet.add(node);
          }

          for (NodeDetails node : universeDetails.nodeDetailsSet) {
            node.nodeUuid = UUID.randomUUID();
          }

          userIntent.numNodes += 2;
          DeviceInfo deviceInfo = new DeviceInfo();
          deviceInfo.storageType = StorageType.Persistent;
          deviceInfo.numVolumes = 1;
          ProviderInitializer initializer = TestUtils.existingProviderInitializer(userIntent);
          initializer.setProviderType(CloudType.aws);
          initializer.setDeviceInfo(deviceInfo);
        };

    defaultUniverse = Universe.saveDetails(defaultUniverse.getUniverseUUID(), updater);

    VMImageUpgradeParams taskParams = new VMImageUpgradeParams();
    taskParams.clusters = defaultUniverse.getUniverseDetails().clusters;
    taskParams.machineImages = null;
    taskParams.imageBundleUUID = bundle.getUuid();

    // expect a CreateRootVolume for each AZ
    final int expectedRootVolumeCreationTasks = 4;

    Map<UUID, List<String>> createVolumeOutput =
        Stream.of(az1, az2, az3)
            .collect(
                Collectors.toMap(
                    az -> az.getUuid(),
                    az ->
                        Collections.singletonList(String.format("root-volume-%s", az.getCode()))));
    // AZ 4 has 2 nodes so return 2 volumes here
    createVolumeOutput.put(az4.getUuid(), Arrays.asList("root-volume-4", "root-volume-5"));

    // Use output for verification and response is the raw string that parses into output.
    Map<UUID, String> createVolumeOutputResponse =
        Stream.of(az1, az2, az3)
            .collect(
                Collectors.toMap(
                    az -> az.getUuid(),
                    az ->
                        String.format(
                            "{\"boot_disks_per_zone\":[\"root-volume-%s\"], "
                                + "\"root_device_name\":\"/dev/sda1\"}",
                            az.getCode())));
    createVolumeOutputResponse.put(
        az4.getUuid(),
        "{\"boot_disks_per_zone\":[\"root-volume-4\", \"root-volume-5\"], "
            + "\"root_device_name\":\"/dev/sda1\"}");

    for (Map.Entry<UUID, String> e : createVolumeOutputResponse.entrySet()) {
      when(mockNodeManager.nodeCommand(
              eq(NodeCommandType.Create_Root_Volumes),
              argThat(new CreateRootVolumesMatcher(e.getKey()))))
          .thenReturn(ShellResponse.create(0, e.getValue()));
    }

    TaskInfo taskInfo = submitTask(taskParams, defaultUniverse.getVersion());
    if (taskInfo.getTaskState() == TaskInfo.State.Failure) {
      throw new IllegalStateException(
          "Task failed " + LocalProviderUniverseTestBase.getAllErrorsStr(taskInfo));
    }
    assertEquals(100.0, taskInfo.getPercentCompleted(), 0);

    List<JsonNode> createRootVolumeParams =
        Arrays.asList(
            Json.newObject()
                .put("numVolumes", "1")
                .put("machineImage", ibDetails.getRegions().get("region-1").getYbImage()),
            Json.newObject()
                .put("numVolumes", "1")
                .put("machineImage", ibDetails.getRegions().get("region-1").getYbImage()),
            Json.newObject()
                .put("numVolumes", "1")
                .put("machineImage", ibDetails.getRegions().get("region-1").getYbImage()),
            Json.newObject()
                .put("numVolumes", "2")
                .put("machineImage", ibDetails.getRegions().get("region-2").getYbImage()));

    BiConsumer<JsonNode, NodeDetails> sshUserCustomizer =
        (jsonNode, nodeDetails) -> {
          AvailabilityZone zone =
              AvailabilityZone.find
                  .query()
                  .fetch("region")
                  .where()
                  .idEq(nodeDetails.azUuid)
                  .findOne();
          String sshUser = "region-1-ssh-user-override";
          if (zone.getRegion().getCode().equals("region-2")) {
            sshUser = "region-2-ssh-user-override";
          }
          ((ObjectNode) jsonNode).put("sshUser", sshUser);
        };
    MockUpgrade mockUpgrade = initMockUpgrade();
    mockUpgrade
        .precheckTasks(getPrecheckTasks(true))
        .addSimultaneousTasks(
            TaskType.CreateRootVolumes, createRootVolumeParams.toArray(new JsonNode[0]))
        .upgradeRound(UpgradeTaskParams.UpgradeOption.ROLLING_UPGRADE, true)
        .withContext(getUpgradeContext(mockUpgrade))
        .tserverTasks(TaskType.ReplaceRootVolume, TaskType.UpdateUniverseFields)
        // Verifying that these tasks have appropriate sshUser
        .tserverTask(TaskType.SetupYNP, Json.newObject(), sshUserCustomizer)
        .tserverTask(TaskType.YNPProvisioning, Json.newObject(), sshUserCustomizer)
        .tserverTasks(
            TaskType.InstallNodeAgent,
            TaskType.SetNodeStatus,
            TaskType.CheckLocale,
            TaskType.CheckGlibc,
            TaskType.AnsibleConfigureServers,
            TaskType.AnsibleClusterServerCtl, // Stop tserver to be safe.
            TaskType.AnsibleConfigureServers // Gflags upgrade for tserver
            )
        .masterTasks(
            TaskType.AnsibleClusterServerCtl, // Stop master to be safe.
            TaskType.AnsibleConfigureServers) // Gflags upgrade for master
        .applyRound()
        .addTask(TaskType.ConfigureNodeExporterTls, null)
        .addTask(TaskType.UpdateUniverseFields, null)
        .addTask(TaskType.UpdateClusterUserIntent, null)
        .addSimultaneousTasks(TaskType.DeleteRootVolumes, defaultUniverse.getNodes().size())
        .addTask(TaskType.MarkUniverseForHealthScriptReUpload, null)
        .verifyTasks(taskInfo.getSubTasks());
  }

  @Test
  public void testVMImageUpgradeMultiprovider() {
    ImageBundle bundle =
        ImageBundle.create(defaultProvider, "ib-1", getImageBundleDetails(1), true);

    Region secondRegion = Region.create(azuProvider, "region-2", "Region 2", "yb-image-1");
    AvailabilityZone az4 = AvailabilityZone.createOrThrow(secondRegion, "az-4", "AZ 4", "subnet-4");

    // Non-AWS providers use globalYbImage (not per-region images).
    ImageBundleDetails azuIbDetails = new ImageBundleDetails();
    azuIbDetails.setArch(Architecture.x86_64);
    azuIbDetails.setGlobalYbImage("region-2-yb-image");
    azuIbDetails.setSshUser("region-2-ssh-user-override");
    ImageBundle bundle2 = ImageBundle.create(azuProvider, "ib-2", azuIbDetails, true);

    Universe.UniverseUpdater updater =
        universe -> {
          UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
          Cluster primaryCluster = universeDetails.getPrimaryCluster();
          UserIntent userIntent = primaryCluster.userIntent;
          UUID providerUUID = userIntent.maybeGetSingleProviderUUID().get();
          String instanceType = userIntent.getBaseInstanceType(providerUUID);

          ProviderInitializer intentInitializer =
              TestUtils.specificationProviderInitializer(userIntent, providerUUID);
          DeviceInfo awsDeviceInfo = new DeviceInfo();
          awsDeviceInfo.storageType = StorageType.Persistent;
          awsDeviceInfo.numVolumes = 1;
          intentInitializer.setProviderType(CloudType.aws);
          intentInitializer.setInstanceType(instanceType);
          intentInitializer.setDeviceInfo(awsDeviceInfo);

          DeviceInfo azuDeviceInfo = new DeviceInfo();
          azuDeviceInfo.storageType = StorageType.Premium_LRS;
          azuDeviceInfo.volumeSize = 100;
          azuDeviceInfo.numVolumes = 1;
          ProviderInitializer azuInitializer =
              TestUtils.specificationProviderInitializer(userIntent, azuProvider.getUuid());
          azuInitializer.setProviderType(CloudType.azu);
          azuInitializer.setInstanceType("azuInstanceType");
          azuInitializer.setDeviceInfo(azuDeviceInfo);

          PlacementInfo placementInfo = primaryCluster.placementInfo;
          PlacementInfoUtil.addPlacementZone(az4.getUuid(), placementInfo, 1, 2, false);
          universe.setUniverseDetails(universeDetails);

          for (NodeDetails node : universeDetails.nodeDetailsSet) {
            // Updating the region code in the node details.
            node.cloudInfo.region = "region-1";
            node.cloudInfo.cloud = Common.CloudType.aws.toString();
          }

          for (int idx = userIntent.numNodes + 1; idx <= userIntent.numNodes + 2; idx++) {
            NodeDetails node = new NodeDetails();
            node.nodeIdx = idx;
            node.placementUuid = primaryCluster.uuid;
            node.nodeName = "host-n" + idx;
            node.isMaster = true;
            node.isTserver = true;
            node.cloudInfo = new CloudSpecificInfo();
            node.cloudInfo.private_ip = "10.0.0." + idx;
            node.cloudInfo.az = az4.getCode();
            node.cloudInfo.region = "region-2";
            node.cloudInfo.cloud = CloudType.azu.toString();
            node.azUuid = az4.getUuid();
            node.state = NodeDetails.NodeState.Live;
            universeDetails.nodeDetailsSet.add(node);
          }

          for (NodeDetails node : universeDetails.nodeDetailsSet) {
            node.nodeUuid = UUID.randomUUID();
          }

          userIntent.numNodes += 2;
        };

    defaultUniverse = Universe.saveDetails(defaultUniverse.getUniverseUUID(), updater);

    VMImageUpgradeParams taskParams = new VMImageUpgradeParams();
    taskParams.clusters = defaultUniverse.getUniverseDetails().clusters;
    taskParams.machineImages = null;
    taskParams.imageBundles =
        Arrays.asList(
            new VMImageUpgradeParams.ImageBundleUpgradeInfo(),
            new VMImageUpgradeParams.ImageBundleUpgradeInfo());
    taskParams.imageBundles.get(0).setClusterUuid(taskParams.clusters.get(0).uuid);
    taskParams.imageBundles.get(0).setProviderUuid(defaultProvider.getUuid());
    taskParams.imageBundles.get(0).setImageBundleUuid(bundle.getUuid());

    taskParams.imageBundles.get(1).setClusterUuid(taskParams.clusters.get(0).uuid);
    taskParams.imageBundles.get(1).setProviderUuid(azuProvider.getUuid());
    taskParams.imageBundles.get(1).setImageBundleUuid(bundle2.getUuid());

    Map<UUID, List<String>> createVolumeOutput =
        Stream.of(az1, az2, az3)
            .collect(
                Collectors.toMap(
                    az -> az.getUuid(),
                    az ->
                        Collections.singletonList(String.format("root-volume-%s", az.getCode()))));
    // AZ 4 has 2 nodes so return 2 volumes here
    createVolumeOutput.put(az4.getUuid(), Arrays.asList("root-volume-4", "root-volume-5"));

    // Use output for verification and response is the raw string that parses into output.
    Map<UUID, String> createVolumeOutputResponse =
        Stream.of(az1, az2, az3)
            .collect(
                Collectors.toMap(
                    az -> az.getUuid(),
                    az ->
                        String.format(
                            "{\"boot_disks_per_zone\":[\"root-volume-%s\"], "
                                + "\"root_device_name\":\"/dev/sda1\"}",
                            az.getCode())));
    createVolumeOutputResponse.put(
        az4.getUuid(),
        "{\"boot_disks_per_zone\":[\"root-volume-4\", \"root-volume-5\"], "
            + "\"root_device_name\":\"/dev/sda1\"}");

    for (Map.Entry<UUID, String> e : createVolumeOutputResponse.entrySet()) {
      when(mockNodeManager.nodeCommand(
              eq(NodeCommandType.Create_Root_Volumes),
              argThat(new CreateRootVolumesMatcher(e.getKey()))))
          .thenReturn(ShellResponse.create(0, e.getValue()));
    }

    TaskInfo taskInfo = submitTask(taskParams, defaultUniverse.getVersion());
    if (taskInfo.getTaskState() == TaskInfo.State.Failure) {
      throw new IllegalStateException(
          "Task failed " + LocalProviderUniverseTestBase.getAllErrorsStr(taskInfo));
    }
    assertEquals(100.0, taskInfo.getPercentCompleted(), 0);

    String ybImage = bundle.getDetails().getRegions().get(region.getCode()).getYbImage();
    List<JsonNode> createRootVolumeParams =
        Arrays.asList(
            Json.newObject().put("numVolumes", "1").put("machineImage", ybImage),
            Json.newObject().put("numVolumes", "1").put("machineImage", ybImage),
            Json.newObject().put("numVolumes", "1").put("machineImage", ybImage),
            Json.newObject()
                .put("numVolumes", "2")
                // for azure we use global image.
                .put("machineImage", bundle2.getDetails().getGlobalYbImage()));

    BiConsumer<JsonNode, NodeDetails> sshUserCustomizer =
        (jsonNode, nodeDetails) -> {
          AvailabilityZone zone =
              AvailabilityZone.find
                  .query()
                  .fetch("region")
                  .where()
                  .idEq(nodeDetails.azUuid)
                  .findOne();
          String sshUser = "region-1-ssh-user-override";
          if (zone.getRegion().getCode().equals("region-2")) {
            sshUser = "region-2-ssh-user-override";
          }
          ((ObjectNode) jsonNode).put("sshUser", sshUser);
        };
    MockUpgrade mockUpgrade = initMockUpgrade();
    mockUpgrade
        .precheckTasks(getPrecheckTasks(true))
        .addSimultaneousTasks(
            TaskType.CreateRootVolumes, createRootVolumeParams.toArray(new JsonNode[0]))
        .upgradeRound(UpgradeTaskParams.UpgradeOption.ROLLING_UPGRADE, true)
        .withContext(getUpgradeContext(mockUpgrade))
        .tserverTasks(TaskType.ReplaceRootVolume, TaskType.UpdateUniverseFields)
        // Verifying that these tasks have appropriate sshUser
        .tserverTask(TaskType.SetupYNP, Json.newObject(), sshUserCustomizer)
        .tserverTask(TaskType.YNPProvisioning, Json.newObject(), sshUserCustomizer)
        .tserverTasks(
            TaskType.InstallNodeAgent,
            TaskType.SetNodeStatus,
            TaskType.CheckLocale,
            TaskType.CheckGlibc,
            TaskType.AnsibleConfigureServers,
            TaskType.AnsibleClusterServerCtl, // Stop tserver to be safe.
            TaskType.AnsibleConfigureServers // Gflags upgrade for tserver
            )
        .masterTasks(
            TaskType.AnsibleClusterServerCtl, // Stop master to be safe.
            TaskType.AnsibleConfigureServers) // Gflags upgrade for master
        .applyRound()
        .addTask(TaskType.ConfigureNodeExporterTls, null)
        .addTask(TaskType.UpdateUniverseFields, null)
        .addTask(TaskType.UpdateClusterUserIntent, null)
        .addSimultaneousTasks(TaskType.DeleteRootVolumes, defaultUniverse.getNodes().size())
        .addTask(TaskType.MarkUniverseForHealthScriptReUpload, null)
        .verifyTasks(taskInfo.getSubTasks());
  }

  @Test
  public void testVMImageUpgradeMulticloudOci() {
    ImageBundle awsBundle =
        ImageBundle.create(defaultProvider, "ib-1", getImageBundleDetails(1), true);
    ImageBundle ociBundle = addOciNodes();
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> u.getNodes().forEach(n -> n.cloudInfo.root_volume = "old-root-" + n.nodeName));
    UUID clusterUuid = defaultUniverse.getUniverseDetails().getPrimaryCluster().uuid;

    VMImageUpgradeParams taskParams = new VMImageUpgradeParams();
    taskParams.clusters = defaultUniverse.getUniverseDetails().clusters;
    taskParams.machineImages = null;
    taskParams.imageBundles =
        Arrays.asList(
            new VMImageUpgradeParams.ImageBundleUpgradeInfo(
                clusterUuid, awsBundle.getUuid(), defaultProvider.getUuid()),
            new VMImageUpgradeParams.ImageBundleUpgradeInfo(
                clusterUuid, ociBundle.getUuid(), ociBundle.getProvider().getUuid()));
    stubAwsRootVolumeCreation();

    TaskInfo taskInfo = submitTask(taskParams, defaultUniverse.getVersion());
    if (taskInfo.getTaskState() == TaskInfo.State.Failure) {
      throw new IllegalStateException(
          "Task failed " + LocalProviderUniverseTestBase.getAllErrorsStr(taskInfo));
    }

    JsonNode awsVolume =
        Json.newObject().put("numVolumes", "1").put("machineImage", "region-1-yb-image");
    MockUpgrade mockUpgrade = initMockUpgrade();
    mockUpgrade
        .precheckTasks(ArrayUtils.add(getPrecheckTasks(true), TaskType.CheckOCIImageEligibility))
        // OCI nodes need no volumes created up front.
        .addSimultaneousTasks(TaskType.CreateRootVolumes, awsVolume, awsVolume, awsVolume)
        .upgradeRound(UpgradeTaskParams.UpgradeOption.ROLLING_UPGRADE, true)
        .withContext(getUpgradeContext(mockUpgrade))
        .tserverTasks(
            TaskType.ReplaceRootVolume,
            TaskType.UpdateUniverseFields,
            TaskType.SetupYNP,
            TaskType.YNPProvisioning,
            TaskType.InstallNodeAgent,
            TaskType.SetNodeStatus,
            TaskType.CheckLocale,
            TaskType.CheckGlibc,
            TaskType.AnsibleConfigureServers,
            TaskType.AnsibleClusterServerCtl,
            TaskType.AnsibleConfigureServers)
        .masterTasks(TaskType.AnsibleClusterServerCtl, TaskType.AnsibleConfigureServers)
        .applyRound()
        .addTask(TaskType.ConfigureNodeExporterTls, null)
        .addTask(TaskType.UpdateUniverseFields, null)
        .addTask(TaskType.UpdateClusterUserIntent, null)
        .addSimultaneousTasks(TaskType.DeleteRootVolumes, defaultUniverse.getNodes().size())
        .addTask(TaskType.MarkUniverseForHealthScriptReUpload, null)
        .verifyTasks(taskInfo.getSubTasks());

    // Both OCI nodes are in one region, so they share the precheck entries.
    JsonNode checkParams = getOciImageCheckParams(taskInfo);
    assertOciBundleImages(checkParams.get("targetImages"), ociBundle.getUuid());
    assertOciBundleImages(
        checkParams.get("currentImages"),
        defaultUniverse
            .getUniverseDetails()
            .getPrimaryCluster()
            .userIntent
            .getImageBundleUUIDForProvider(ociBundle.getProvider().getUuid()));

    Map<String, ReplaceRootVolume.Params> replaced = getReplaceRootVolumeParams();
    assertEquals(defaultUniverse.getNodes().size(), replaced.size());
    for (String nodeName : Arrays.asList("host-n4", "host-n5")) {
      assertEquals("oci-target-image", replaced.get(nodeName).replacementDisk);
      assertFalse(replaced.get(nodeName).forceReplacement);
      assertNull(replaced.get(nodeName).originalRootVolume);
    }
    for (String nodeName : Arrays.asList("host-n1", "host-n2", "host-n3")) {
      assertEquals("old-root-" + nodeName, replaced.get(nodeName).originalRootVolume);
    }
  }

  @Test
  public void testVMImageUpgradeMulticloudRetryRecordsBundleOfFinishedProvider() {
    checkBundleOfFinishedProviderRecorded(false /* rerun */);
  }

  @Test
  public void testVMImageUpgradeMulticloudRerunRecordsBundleOfFinishedProvider() {
    checkBundleOfFinishedProviderRecorded(true /* rerun */);
  }

  /** Fails the upgrade once one provider has finished, then retries or reruns it. */
  private void checkBundleOfFinishedProviderRecorded(boolean rerun) {
    ImageBundle awsBundle =
        ImageBundle.create(defaultProvider, "ib-1", getImageBundleDetails(1), true);
    ImageBundle ociBundle = addOciNodes();
    Supplier<TaskInfo> submit =
        () -> {
          defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
          UUID clusterUuid = defaultUniverse.getUniverseDetails().getPrimaryCluster().uuid;
          VMImageUpgradeParams taskParams = new VMImageUpgradeParams();
          taskParams.clusters = defaultUniverse.getUniverseDetails().clusters;
          taskParams.machineImages = null;
          taskParams.imageBundles =
              Arrays.asList(
                  new VMImageUpgradeParams.ImageBundleUpgradeInfo(
                      clusterUuid, awsBundle.getUuid(), defaultProvider.getUuid()),
                  new VMImageUpgradeParams.ImageBundleUpgradeInfo(
                      clusterUuid, ociBundle.getUuid(), ociBundle.getProvider().getUuid()));
          return submitTask(taskParams, defaultUniverse.getVersion());
        };
    stubAwsRootVolumeCreation();
    Set<String> awsNodes = ImmutableSet.of("host-n1", "host-n2", "host-n3");
    Set<String> ociNodes = ImmutableSet.of("host-n4", "host-n5");
    // Fails one replacement, the first that comes after every node of the other provider was
    // replaced, so that provider finishes before the failure whichever order the nodes go in.
    Set<String> replacedNodes = ConcurrentHashMap.newKeySet();
    AtomicReference<String> failedNode = new AtomicReference<>();
    doAnswer(
            inv -> {
              String nodeName = ((ReplaceRootVolume.Params) inv.getArgument(1)).nodeName;
              Set<String> otherProviderNodes = awsNodes.contains(nodeName) ? ociNodes : awsNodes;
              if (replacedNodes.containsAll(otherProviderNodes)
                  && failedNode.compareAndSet(null, nodeName)) {
                return ShellResponse.create(1, "Failed to update the boot volume");
              }
              replacedNodes.add(nodeName);
              return new ShellResponse();
            })
        .when(mockNodeManager)
        .nodeCommand(eq(NodeCommandType.Replace_Root_Volume), any());

    TaskInfo failedTask = submit.get();
    assertEquals(TaskInfo.State.Failure, failedTask.getTaskState());
    assertNotNull(failedNode.get());
    boolean awsFinished = ociNodes.contains(failedNode.get());
    String finishedImage = awsFinished ? "region-1-yb-image" : "oci-target-image";
    Universe failedUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    // The finished provider's nodes have the target image saved, so a rerun skips them.
    for (String nodeName : awsFinished ? awsNodes : ociNodes) {
      assertEquals(nodeName, finishedImage, failedUniverse.getNode(nodeName).machineImage);
    }
    assertSucceeded(rerun ? submit.get() : retryUpgrade(failedTask));

    UserIntent intent =
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID())
            .getUniverseDetails()
            .getPrimaryCluster()
            .userIntent;
    assertEquals(
        awsBundle.getUuid(), intent.getImageBundleUUIDForProvider(defaultProvider.getUuid()));
    assertEquals(
        ociBundle.getUuid(),
        intent.getImageBundleUUIDForProvider(ociBundle.getProvider().getUuid()));
  }

  @Test
  public void testVMImageUpgradeRerunMustCoverProvidersOfFailedUpgrade() {
    ImageBundle awsBundle =
        ImageBundle.create(defaultProvider, "ib-1", getImageBundleDetails(1), true);
    ImageBundle ociBundle = addOciNodes();
    ImageBundle otherAwsBundle =
        ImageBundle.create(defaultProvider, "ib-other", getImageBundleDetails(1), false);
    stubAwsRootVolumeCreation();
    when(mockNodeManager.nodeCommand(eq(NodeCommandType.Replace_Root_Volume), any()))
        .thenReturn(ShellResponse.create(1, "Failed to update the boot volume"));
    UUID clusterUuid = defaultUniverse.getUniverseDetails().getPrimaryCluster().uuid;
    // No provider UUID: it comes from the bundle.
    VMImageUpgradeParams.ImageBundleUpgradeInfo awsInfo =
        new VMImageUpgradeParams.ImageBundleUpgradeInfo(clusterUuid, awsBundle.getUuid(), null);
    VMImageUpgradeParams.ImageBundleUpgradeInfo ociInfo =
        new VMImageUpgradeParams.ImageBundleUpgradeInfo(clusterUuid, ociBundle.getUuid(), null);
    Function<List<VMImageUpgradeParams.ImageBundleUpgradeInfo>, VMImageUpgradeParams> getParams =
        infos -> {
          defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
          VMImageUpgradeParams params = new VMImageUpgradeParams();
          params.clusters = defaultUniverse.getUniverseDetails().clusters;
          params.machineImages = null;
          params.imageBundles = new ArrayList<>(infos);
          return params;
        };
    TaskInfo failedTask =
        submitTask(getParams.apply(Arrays.asList(awsInfo, ociInfo)), defaultUniverse.getVersion());
    assertEquals(TaskInfo.State.Failure, failedTask.getTaskState());

    assertRerunRefused(
        getParams.apply(Collections.singletonList(ociInfo)),
        clusterUuid,
        defaultProvider.getUuid());
    // machineImages records no bundle for the clusters.
    VMImageUpgradeParams machineImages = getParams.apply(Collections.emptyList());
    machineImages.machineImages = ImmutableMap.of(region.getUuid(), "machine-image");
    assertRerunRefused(machineImages, clusterUuid, defaultProvider.getUuid());

    // Another bundle of the same provider covers it, so the rerun gets to the replacement.
    VMImageUpgradeParams.ImageBundleUpgradeInfo otherAwsInfo =
        new VMImageUpgradeParams.ImageBundleUpgradeInfo(
            clusterUuid, otherAwsBundle.getUuid(), defaultProvider.getUuid());
    assertRerunReplacesVolumes(getParams.apply(Arrays.asList(otherAwsInfo, ociInfo)));
  }

  @Test
  public void testVMImageUpgradeRerunAfterFailedUpgradesBundleIsDeleted() {
    ImageBundle deletedBundle =
        ImageBundle.create(defaultProvider, "ib-1", getImageBundleDetails(1), false);
    ImageBundle ociBundle = addOciNodes();
    ImageBundle otherAwsBundle =
        ImageBundle.create(defaultProvider, "ib-other", getImageBundleDetails(1), true);
    stubAwsRootVolumeCreation();
    when(mockNodeManager.nodeCommand(eq(NodeCommandType.Replace_Root_Volume), any()))
        .thenReturn(ShellResponse.create(1, "Failed to update the boot volume"));
    Function<ImageBundle, VMImageUpgradeParams> getParams =
        awsBundle -> {
          defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
          VMImageUpgradeParams params = new VMImageUpgradeParams();
          params.clusters = defaultUniverse.getUniverseDetails().clusters;
          params.machineImages = null;
          params.imageBundles =
              Stream.of(awsBundle, ociBundle)
                  .map(
                      b ->
                          new VMImageUpgradeParams.ImageBundleUpgradeInfo(
                              params.clusters.get(0).uuid, b.getUuid(), null))
                  .collect(Collectors.toList());
          return params;
        };
    TaskInfo failedTask = submitTask(getParams.apply(deletedBundle), defaultUniverse.getVersion());
    assertEquals(TaskInfo.State.Failure, failedTask.getTaskState());

    deletedBundle.delete();
    // The deleted bundle's provider is unknown, so all of the cluster's providers must be covered.
    UUID clusterUuid = defaultUniverse.getUniverseDetails().getPrimaryCluster().uuid;
    VMImageUpgradeParams ociOnly = getParams.apply(otherAwsBundle);
    ociOnly.imageBundles.remove(0);
    assertRerunRefused(ociOnly, clusterUuid, defaultProvider.getUuid());
    // In the rerun itself, such an entry covers nothing.
    assertRerunRefused(getParams.apply(deletedBundle), clusterUuid, defaultProvider.getUuid());

    assertRerunReplacesVolumes(getParams.apply(otherAwsBundle));
  }

  @Test
  public void testVMImageUpgradeRerunMustCoverClustersOfFailedUpgrade() {
    ImageBundle bundle =
        ImageBundle.create(defaultProvider, "ib-1", getImageBundleDetails(1), true);
    addAwsReadReplica(bundle);
    stubAwsRootVolumeCreation();
    when(mockNodeManager.nodeCommand(eq(NodeCommandType.Replace_Root_Volume), any()))
        .thenReturn(ShellResponse.create(1, "Failed to update the boot volume"));
    UUID primaryUuid = defaultUniverse.getUniverseDetails().getPrimaryCluster().uuid;
    UUID rrUuid = defaultUniverse.getUniverseDetails().getReadOnlyClusters().get(0).uuid;
    // Has entries for the given clusters only, but all clusters in params.
    Function<List<UUID>, VMImageUpgradeParams> getParams =
        clusterUuids -> {
          defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
          VMImageUpgradeParams params = new VMImageUpgradeParams();
          params.clusters = defaultUniverse.getUniverseDetails().clusters;
          params.machineImages = null;
          params.forceVMImageUpgrade = true;
          params.imageBundles =
              clusterUuids.stream()
                  .map(
                      uuid ->
                          new VMImageUpgradeParams.ImageBundleUpgradeInfo(
                              uuid, bundle.getUuid(), null))
                  .collect(Collectors.toList());
          return params;
        };
    // Fails with the read replica left out, so a rerun may leave it out too.
    VMImageUpgradeParams primaryOnly = getParams.apply(Arrays.asList(primaryUuid, rrUuid));
    primaryOnly.clusters =
        Collections.singletonList(defaultUniverse.getUniverseDetails().getPrimaryCluster());
    assertEquals(
        TaskInfo.State.Failure,
        submitTask(primaryOnly, defaultUniverse.getVersion()).getTaskState());
    assertRerunReplacesVolumes(getParams.apply(Collections.singletonList(primaryUuid)));

    // Once a rerun covers the read replica, the next ones must too.
    assertRerunReplacesVolumes(getParams.apply(Arrays.asList(primaryUuid, rrUuid)));
    assertRerunRefused(
        getParams.apply(Collections.singletonList(primaryUuid)), rrUuid, defaultProvider.getUuid());
    // An entry doesn't upgrade a cluster that is not in params.
    VMImageUpgradeParams rrNotInParams = getParams.apply(Arrays.asList(primaryUuid, rrUuid));
    rrNotInParams.clusters =
        Collections.singletonList(defaultUniverse.getUniverseDetails().getPrimaryCluster());
    assertRerunRefused(rrNotInParams, rrUuid, defaultProvider.getUuid());
  }

  @Test
  public void testVMImageUpgradeRerunMustCoverClustersOfFailedMachineImagesUpgrade() {
    ImageBundle bundle =
        ImageBundle.create(defaultProvider, "ib-1", getImageBundleDetails(1), true);
    addAwsReadReplica(bundle);
    stubAwsRootVolumeCreation();
    when(mockNodeManager.nodeCommand(eq(NodeCommandType.Replace_Root_Volume), any()))
        .thenReturn(ShellResponse.create(1, "Failed to update the boot volume"));
    UUID primaryUuid = defaultUniverse.getUniverseDetails().getPrimaryCluster().uuid;
    UUID rrUuid = defaultUniverse.getUniverseDetails().getReadOnlyClusters().get(0).uuid;
    Supplier<VMImageUpgradeParams> getMachineImagesParams =
        () -> {
          defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
          VMImageUpgradeParams params = new VMImageUpgradeParams();
          params.clusters = defaultUniverse.getUniverseDetails().clusters;
          params.machineImages = ImmutableMap.of(region.getUuid(), "machine-image");
          return params;
        };
    Function<List<UUID>, VMImageUpgradeParams> getBundleParams =
        clusterUuids -> {
          VMImageUpgradeParams params = getMachineImagesParams.get();
          params.machineImages = null;
          params.forceVMImageUpgrade = true;
          params.imageBundles =
              clusterUuids.stream()
                  .map(
                      uuid ->
                          new VMImageUpgradeParams.ImageBundleUpgradeInfo(
                              uuid, bundle.getUuid(), null))
                  .collect(Collectors.toList());
          return params;
        };
    assertEquals(
        TaskInfo.State.Failure,
        submitTask(getMachineImagesParams.get(), defaultUniverse.getVersion()).getTaskState());

    assertRerunRefused(
        getBundleParams.apply(Collections.singletonList(primaryUuid)),
        rrUuid,
        defaultProvider.getUuid());
    VMImageUpgradeParams primaryOnly = getMachineImagesParams.get();
    primaryOnly.clusters =
        Collections.singletonList(defaultUniverse.getUniverseDetails().getPrimaryCluster());
    assertRerunRefused(primaryOnly, rrUuid, defaultProvider.getUuid());

    // The same request again covers it, and so do bundles for both clusters.
    assertRerunReplacesVolumes(getMachineImagesParams.get());
    assertRerunReplacesVolumes(getBundleParams.apply(Arrays.asList(primaryUuid, rrUuid)));
    // The last failed upgrade used bundles, so machineImages no longer covers it.
    assertRerunRefused(getMachineImagesParams.get(), primaryUuid, defaultProvider.getUuid());
  }

  private void assertRerunRefused(
      VMImageUpgradeParams params, UUID missingClusterUuid, UUID missingProviderUuid) {
    PlatformServiceException ex =
        assertThrows(
            PlatformServiceException.class, () -> submitTask(params, defaultUniverse.getVersion()));
    assertEquals(400, ex.getHttpStatus());
    assertTrue(
        ex.getMessage(),
        ex.getMessage()
            .contains("cluster " + missingClusterUuid + " provider " + missingProviderUuid));
  }

  /** The rerun is accepted and runs until the replacement, which the caller makes fail. */
  private void assertRerunReplacesVolumes(VMImageUpgradeParams params) {
    TaskInfo rerun = submitTask(params, defaultUniverse.getVersion());
    assertEquals(TaskInfo.State.Failure, rerun.getTaskState());
    assertTrue(
        LocalProviderUniverseTestBase.getAllErrorsStr(rerun),
        rerun.getSubTasks().stream()
            .anyMatch(
                t ->
                    t.getTaskType() == TaskType.ReplaceRootVolume
                        && t.getTaskState() == TaskInfo.State.Failure));
  }

  @Test
  public void testVMImageUpgradeLeavesBundleOfClusterNotInParams() {
    ImageBundle oldBundle =
        ImageBundle.create(defaultProvider, "ib-old", getImageBundleDetails(1), true);
    ImageBundle newBundle =
        ImageBundle.create(defaultProvider, "ib-new", getImageBundleDetails(1), false);
    addAwsReadReplica(oldBundle);
    UniverseDefinitionTaskParams details = defaultUniverse.getUniverseDetails();
    Cluster primary = details.getPrimaryCluster();
    Cluster rr = details.getReadOnlyClusters().get(0);

    VMImageUpgradeParams taskParams = new VMImageUpgradeParams();
    taskParams.clusters = Collections.singletonList(primary);
    taskParams.machineImages = null;
    taskParams.imageBundles =
        Arrays.asList(
            new VMImageUpgradeParams.ImageBundleUpgradeInfo(
                primary.uuid, newBundle.getUuid(), defaultProvider.getUuid()),
            new VMImageUpgradeParams.ImageBundleUpgradeInfo(
                rr.uuid, newBundle.getUuid(), defaultProvider.getUuid()));
    stubAwsRootVolumeCreation();

    assertSucceeded(submitTask(taskParams, defaultUniverse.getVersion()));

    assertEquals(
        ImmutableSet.of("host-n1", "host-n2", "host-n3"), getReplaceRootVolumeParams().keySet());
    details = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getUniverseDetails();
    assertEquals(
        newBundle.getUuid(),
        details
            .getPrimaryCluster()
            .userIntent
            .getImageBundleUUIDForProvider(defaultProvider.getUuid()));
    assertEquals(
        oldBundle.getUuid(),
        details
            .getClusterByUuid(rr.uuid)
            .userIntent
            .getImageBundleUUIDForProvider(defaultProvider.getUuid()));
  }

  /** Adds read replica node host-n4 in region-1, and moves the primary's nodes there. */
  private void addAwsReadReplica(ImageBundle rrBundle) {
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              UserIntent primaryIntent = details.getPrimaryCluster().userIntent;
              DeviceInfo deviceInfo = new DeviceInfo();
              deviceInfo.storageType = StorageType.Persistent;
              deviceInfo.numVolumes = 1;
              TestUtils.existingProviderInitializer(primaryIntent)
                  .setProviderType(CloudType.aws)
                  .setDeviceInfo(deviceInfo);
              for (NodeDetails node : details.nodeDetailsSet) {
                node.cloudInfo.region = "region-1";
                node.cloudInfo.cloud = CloudType.aws.toString();
              }
              UserIntent rrIntent = primaryIntent.clone();
              rrIntent.numNodes = 1;
              rrIntent.replicationFactor = 1;
              rrIntent.setProviderImageBundleUUID(defaultProvider.getUuid(), rrBundle.getUuid());
              Cluster rr = new Cluster(UniverseDefinitionTaskParams.ClusterType.ASYNC, rrIntent);
              rr.placementInfo = new PlacementInfo();
              PlacementInfoUtil.addPlacementZone(az1.getUuid(), rr.placementInfo, 1, 1, false);
              details.clusters.add(rr);
              NodeDetails node = new NodeDetails();
              node.nodeIdx = 4;
              node.placementUuid = rr.uuid;
              node.nodeName = "host-n4";
              node.nodeUuid = UUID.randomUUID();
              node.isTserver = true;
              node.cloudInfo = new CloudSpecificInfo();
              node.cloudInfo.private_ip = "10.0.0.4";
              node.cloudInfo.az = az1.getCode();
              node.cloudInfo.region = "region-1";
              node.cloudInfo.cloud = CloudType.aws.toString();
              node.azUuid = az1.getUuid();
              node.state = NodeDetails.NodeState.Live;
              details.nodeDetailsSet.add(node);
            });
  }

  @Test
  public void testVMImageUpgradeRecordsOnlyBundleNodesUsedForSingleProviderCluster() {
    ImageBundle bundle =
        ImageBundle.create(defaultProvider, "ib-1", getImageBundleDetails(1), true);
    // Nodes of a single-provider cluster take the first entry for it, so the second is never
    // used or validated, even with a bundle of a provider outside the cluster.
    ImageBundle otherProviderBundle =
        ImageBundle.create(
            ModelFactory.ociProvider(defaultCustomer), "ib-oci", getImageBundleDetails(1), true);
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              DeviceInfo deviceInfo = new DeviceInfo();
              deviceInfo.storageType = StorageType.Persistent;
              deviceInfo.numVolumes = 1;
              TestUtils.existingProviderInitializer(details.getPrimaryCluster().userIntent)
                  .setProviderType(CloudType.aws)
                  .setDeviceInfo(deviceInfo);
              for (NodeDetails node : details.nodeDetailsSet) {
                node.cloudInfo.region = "region-1";
                node.cloudInfo.cloud = CloudType.aws.toString();
              }
            });
    UUID clusterUuid = defaultUniverse.getUniverseDetails().getPrimaryCluster().uuid;

    VMImageUpgradeParams taskParams = new VMImageUpgradeParams();
    taskParams.clusters = defaultUniverse.getUniverseDetails().clusters;
    taskParams.machineImages = null;
    taskParams.imageBundles =
        Arrays.asList(
            new VMImageUpgradeParams.ImageBundleUpgradeInfo(
                clusterUuid, bundle.getUuid(), defaultProvider.getUuid()),
            new VMImageUpgradeParams.ImageBundleUpgradeInfo(
                clusterUuid, otherProviderBundle.getUuid(), null));
    stubAwsRootVolumeCreation();

    assertSucceeded(submitTask(taskParams, defaultUniverse.getVersion()));

    UserIntent intent =
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID())
            .getUniverseDetails()
            .getPrimaryCluster()
            .userIntent;
    assertEquals(bundle.getUuid(), intent.getImageBundleUUIDForProvider(defaultProvider.getUuid()));
  }

  private void stubAwsRootVolumeCreation() {
    for (AvailabilityZone az : Arrays.asList(az1, az2, az3)) {
      when(mockNodeManager.nodeCommand(
              eq(NodeCommandType.Create_Root_Volumes),
              argThat(new CreateRootVolumesMatcher(az.getUuid()))))
          .thenAnswer(
              inv -> {
                int numVolumes = ((CreateRootVolumes.Params) inv.getArgument(1)).numVolumes;
                String volumes =
                    IntStream.range(0, numVolumes)
                        .mapToObj(i -> "\"root-volume-" + az.getCode() + "-" + i + "\"")
                        .collect(Collectors.joining(","));
                return ShellResponse.create(
                    0,
                    String.format(
                        "{\"boot_disks_per_zone\":[%s], \"root_device_name\":\"/dev/sda1\"}",
                        volumes));
              });
    }
  }

  @Test
  public void testVMImageUpgradeOciNodesOnTargetImage() {
    ImageBundle ociBundle = addOciNodes();
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> u.getNode("host-n4").machineImage = "oci-target-image");

    TaskInfo taskInfo = submitOciOnlyUpgrade(ociBundle, false);
    assertTrue(
        taskInfo.getSubTasks().stream()
            .noneMatch(t -> t.getTaskType() == TaskType.CreateRootVolumes));
    JsonNode checkParams = getOciImageCheckParams(taskInfo);
    assertOciBundleImages(checkParams.get("targetImages"), ociBundle.getUuid());
    assertEquals(1, checkParams.get("currentImages").size());
    Map<String, ReplaceRootVolume.Params> replaced = getReplaceRootVolumeParams();
    assertEquals(Collections.singleton("host-n5"), replaced.keySet());
    assertFalse(replaced.get("host-n5").forceReplacement);

    // Both nodes now run the target image, so only a forced upgrade replaces their boot volumes.
    Mockito.clearInvocations(mockNodeManager);
    taskInfo = submitOciOnlyUpgrade(ociBundle, true);
    checkParams = getOciImageCheckParams(taskInfo);
    assertOciBundleImages(checkParams.get("currentImages"), ociBundle.getUuid());
    replaced = getReplaceRootVolumeParams();
    assertEquals(ImmutableSet.of("host-n4", "host-n5"), replaced.keySet());
    replaced.values().forEach(p -> assertTrue(p.forceReplacement));
  }

  @Test
  public void testVMImageUpgradeOciRerunAfterFailedReplacement() {
    ImageBundle ociBundle = addOciNodes();
    AtomicBoolean failReplacement = new AtomicBoolean(true);
    AtomicReference<String> failedNode = new AtomicReference<>();
    AtomicBoolean replaced = new AtomicBoolean();
    doAnswer(
            inv -> {
              String nodeName = ((ReplaceRootVolume.Params) inv.getArgument(1)).nodeName;
              if (failReplacement.get()) {
                failedNode.set(nodeName);
                return ShellResponse.create(1, "Failed to update the boot volume");
              }
              if (nodeName.equals(failedNode.get())) {
                replaced.set(true);
              }
              return new ShellResponse();
            })
        .when(mockNodeManager)
        .nodeCommand(eq(NodeCommandType.Replace_Root_Volume), any());
    TaskInfo failedTask = submitOciOnlyUpgradeTask(ociBundle, false);
    assertEquals(TaskInfo.State.Failure, failedTask.getTaskState());
    NodeDetails node =
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getNode(failedNode.get());
    assertEquals(NodeDetails.NodeState.VMImageUpgrade, node.state);
    assertEquals(ImmutableMap.of("/mnt/d0", "abc"), node.pathToUUIDMapping);

    // As after the swap: until the node has its new root volume, its node agent record is gone,
    // and the yugabyte user can't log in to read its fstab.
    doAnswer(
            inv -> {
              if (!replaced.get()) {
                throw new RuntimeException(
                    "Node agent must already be installed and in active state");
              }
              return upgradedNodeAgent(inv.getArgument(0));
            })
        .when(mockNodeAgentClient)
        .getAndUpgradeOrThrow(eq(node.cloudInfo.private_ip));
    failFstabReads(Collections.singleton(failedNode.get()));
    failReplacement.set(false);
    Mockito.clearInvocations(mockNodeManager);

    // A new submission, not a retry.
    TaskInfo rerun = submitOciOnlyUpgrade(ociBundle, false);
    String otherNode = failedNode.get().equals("host-n4") ? "host-n5" : "host-n4";
    List<JsonNode> failedNodeStops = getStopsBeforeReplacement(rerun, failedNode.get());
    assertFalse(failedNodeStops.isEmpty());
    failedNodeStops.forEach(p -> assertTrue(p.toString(), p.get("isIgnoreError").asBoolean()));
    List<JsonNode> otherNodeStops = getStopsBeforeReplacement(rerun, otherNode);
    assertFalse(otherNodeStops.isEmpty());
    otherNodeStops.forEach(p -> assertFalse(p.toString(), p.get("isIgnoreError").asBoolean()));
    assertTrue(getReplaceRootVolumeParams().containsKey(failedNode.get()));
    assertEquals(1, getSubTaskParams(rerun, TaskType.InstallNodeAgent, failedNode.get()).size());
    assertTrue(getSubTaskParams(rerun, TaskType.RunNodeCommand, failedNode.get()).isEmpty());
    assertEquals(1, getSubTaskParams(rerun, TaskType.RunNodeCommand, otherNode).size());
    assertEquals("abc", getYnpMount(rerun, failedNode.get()));
    assertNoSavedMappings();
    checkUniverseNodesStates(defaultUniverse.getUniverseUUID());
  }

  @Test
  public void testVMImageUpgradeOciRerunToOldImageAfterFailedProvisioning() {
    ImageBundle ociBundle = addOciNodes();
    AtomicBoolean failProvisioning = new AtomicBoolean(true);
    lenient()
        .when(
            mockNodeUniverseManager.runCommand(
                any(NodeUniverseContext.class),
                argThat(
                    (List<String> command) ->
                        command != null
                            && command.stream().anyMatch(s -> s.contains("node-agent-provision")))))
        .thenAnswer(
            inv ->
                failProvisioning.get()
                    ? ShellResponse.create(1, "Installation failed")
                    : ShellResponse.create(0, ""));
    TaskInfo failedTask = submitOciOnlyUpgradeTask(ociBundle, false);
    assertEquals(TaskInfo.State.Failure, failedTask.getTaskState());
    failProvisioning.set(false);

    checkRerunToOldImageReplacesUnfinishedNode(NodeDetails.NodeState.VMImageUpgrade);
  }

  @Test
  public void testVMImageUpgradeOciRerunToOldImageAfterAbortOnLiveNode() throws Exception {
    ImageBundle ociBundle = addOciNodes();
    VMImageUpgradeParams taskParams = getOciOnlyUpgradeParams(ociBundle, false);
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = -1;
    taskParams.sleepAfterMasterRestartMillis = 5;
    taskParams.sleepAfterTServerRestartMillis = 5;
    taskParams.creatingUser = defaultUser;
    try {
      setPausePosition(0);
      UUID taskUuid = commissioner.submit(TaskType.VMImageUpgrade, taskParams);
      int livePosition =
          getSubtasks(taskUuid).values().stream()
              .flatMap(List::stream)
              .filter(t -> t.getTaskType() == TaskType.SetNodeState)
              .filter(t -> "Live".equals(t.getTaskParams().path("state").asText()))
              .mapToInt(TaskInfo::getPosition)
              .min()
              .getAsInt();
      // Stops after the first node is set Live, before its new image is recorded.
      clearAbortOrPausePositions();
      setAbortPosition(livePosition + 1);
      commissioner.resumeTask(taskUuid);
      assertEquals(TaskInfo.State.Aborted, waitForTask(taskUuid).getTaskState());
    } finally {
      clearAbortOrPausePositions();
    }

    checkRerunToOldImageReplacesUnfinishedNode(NodeDetails.NodeState.Live);
  }

  @Test
  public void testVMImageUpgradeOciRerunToOldImageAfterFailureWithoutSavedMapping() {
    addOciNodes();
    // As an attempt on an older YBA that doesn't save the mapping leaves nodes it had provisioned.
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              u.getNode("host-n4").state = NodeDetails.NodeState.ServerSetup;
              u.getNode("host-n5").state = NodeDetails.NodeState.SoftwareInstalled;
            });
    assertNoSavedMappings();
    Cluster cluster = defaultUniverse.getUniverseDetails().getPrimaryCluster();
    ImageBundle oldBundle =
        ImageBundle.getOrBadRequest(
            cluster.userIntent.getImageBundleUUIDForProvider(
                cluster.getProviderUUIDForNode(defaultUniverse.getNode("host-n4"))));

    submitOciOnlyUpgrade(oldBundle, false);

    assertEquals(ImmutableSet.of("host-n4", "host-n5"), getReplaceRootVolumeParams().keySet());
    checkUniverseNodesStates(defaultUniverse.getUniverseUUID());
  }

  /**
   * An earlier attempt swapped one OCI node's root volume, but the node's recorded image is still
   * the old one. A rerun to that old image must replace it again, and leave the other nodes alone.
   */
  private void checkRerunToOldImageReplacesUnfinishedNode(NodeDetails.NodeState expectedState) {
    Universe universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    List<NodeDetails> unfinishedNodes =
        universe.getNodes().stream()
            .filter(n -> n.pathToUUIDMapping != null)
            .collect(Collectors.toList());
    assertEquals(1, unfinishedNodes.size());
    NodeDetails unfinishedNode = unfinishedNodes.get(0);
    assertEquals(expectedState, unfinishedNode.state);
    assertNull(unfinishedNode.machineImage);
    assertEquals(ImmutableSet.of(unfinishedNode.nodeName), getReplaceRootVolumeParams().keySet());
    Cluster cluster = universe.getUniverseDetails().getPrimaryCluster();
    ImageBundle oldBundle =
        ImageBundle.getOrBadRequest(
            cluster.userIntent.getImageBundleUUIDForProvider(
                cluster.getProviderUUIDForNode(unfinishedNode)));
    Mockito.clearInvocations(mockNodeManager);

    submitOciOnlyUpgrade(oldBundle, false);

    assertEquals(ImmutableSet.of(unfinishedNode.nodeName), getReplaceRootVolumeParams().keySet());
    assertEquals(
        "oci-current-image",
        Universe.getOrBadRequest(universe.getUniverseUUID())
            .getNode(unfinishedNode.nodeName)
            .machineImage);
    assertNoSavedMappings();
    checkUniverseNodesStates(universe.getUniverseUUID());
  }

  @Test
  public void testRerunKeepsTheFailedAttemptsBeforeState() {
    ImageBundle ociBundle = addOciNodes();
    AtomicInteger replacements = new AtomicInteger();
    doAnswer(
            inv ->
                replacements.incrementAndGet() > 1
                    ? ShellResponse.create(1, "Failed to update the boot volume")
                    : new ShellResponse())
        .when(mockNodeManager)
        .nodeCommand(eq(NodeCommandType.Replace_Root_Volume), any());
    TaskInfo failedTask = submitOciOnlyUpgradeTask(ociBundle, false);
    assertEquals(TaskInfo.State.Failure, failedTask.getTaskState());
    Universe universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    NodeDetails finished =
        universe.getNodes().stream().filter(n -> n.machineImage != null).findFirst().get();
    StateTransitionDetails firstCheckpoint = universe.getStateTransitionDetails();
    assertNull(beforeNode(firstCheckpoint, finished.nodeName).machineImage);
    // VMImageUpgrade can't be rolled back yet.
    assertEquals(Boolean.FALSE, firstCheckpoint.getRollbackSupported());

    // A new submission, not a retry, that fails too.
    TaskInfo rerun = submitOciOnlyUpgradeTask(ociBundle, false);
    assertEquals(TaskInfo.State.Failure, rerun.getTaskState());
    universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    assertEquals(rerun.getUuid(), universe.getUniverseDetails().placementModificationTaskUuid);
    assertNotNull(universe.getNode(finished.nodeName).machineImage);
    StateTransitionDetails checkpoint = universe.getStateTransitionDetails();
    assertNull(beforeNode(checkpoint, finished.nodeName).machineImage);
    assertTrue(checkpoint.isRollbackSafe());
    assertEquals(Boolean.FALSE, checkpoint.getRollbackSupported());
  }

  @Test
  public void testRerunKeepsACheckpointFromAnOlderBuildWithoutTheMarker() {
    ImageBundle ociBundle = addOciNodes();
    AtomicInteger replacements = new AtomicInteger();
    doAnswer(
            inv ->
                replacements.incrementAndGet() > 1
                    ? ShellResponse.create(1, "Failed to update the boot volume")
                    : new ShellResponse())
        .when(mockNodeManager)
        .nodeCommand(eq(NodeCommandType.Replace_Root_Volume), any());
    assertEquals(TaskInfo.State.Failure, submitOciOnlyUpgradeTask(ociBundle, false).getTaskState());
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        u -> u.getStateTransitionDetails().setRollbackSupported(null));
    int replacementsBeforeRerun = replacements.get();

    TaskInfo rerun = submitOciOnlyUpgradeTask(ociBundle, false);
    assertEquals(TaskInfo.State.Failure, rerun.getTaskState());
    // It failed replacing a root volume, past the freeze.
    assertTrue(replacements.get() > replacementsBeforeRerun);
    assertNull(
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID())
            .getStateTransitionDetails()
            .getRollbackSupported());
  }

  /**
   * A rerun's capacity reservation runs after the failed attempt changed nodes, so its failure is
   * not an auto-rollback: the rerun keeps the lock and the attempt's checkpoint.
   */
  @Test
  public void testRerunFailingCapacityReservationKeepsTheCheckpoint() {
    factory
        .globalRuntimeConf()
        .setValue(ProviderConfKeys.enableCapacityReservationAws.getKey(), "true");
    factory.globalRuntimeConf().setValue("yb.task.capacity_reservation.max_retries", "1");
    factory.globalRuntimeConf().setValue("yb.task.capacity_reservation.retry_delay_seconds", "0");
    Region crRegion = prepareOsUpgradeUniverse(defaultProvider, ApiUtils.UTIL_INST_TYPE);
    AtomicInteger replacements = new AtomicInteger();
    doAnswer(
            inv ->
                replacements.incrementAndGet() > 1
                    ? ShellResponse.create(1, "Failed to update the boot volume")
                    : new ShellResponse())
        .when(mockNodeManager)
        .nodeCommand(eq(NodeCommandType.Replace_Root_Volume), any());
    TaskInfo failedTask = submitOsUpgradeWithCapacityReservation(crRegion);
    assertEquals(TaskInfo.State.Failure, failedTask.getTaskState());
    defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    NodeDetails finished =
        defaultUniverse.getNodes().stream().filter(n -> n.machineImage != null).findFirst().get();
    assertNull(
        beforeNode(defaultUniverse.getStateTransitionDetails(), finished.nodeName).machineImage);

    doAnswer(
            inv -> {
              throw new RuntimeException("Insufficient capacity");
            })
        .when(cloudAPI)
        .createCapacityReservation(
            any(), anyString(), anyString(), anyString(), anyString(), any(Integer.class), any());
    // A new submission, not a retry.
    TaskInfo rerun = submitOsUpgradeWithCapacityReservation(crRegion);
    assertEquals(TaskInfo.State.Failure, rerun.getTaskState());
    assertTrue(
        rerun.getSubTasks().stream()
            .anyMatch(
                t ->
                    t.getTaskType() == TaskType.DoCapacityReservation
                        && t.getTaskState() == TaskInfo.State.Failure));
    Universe universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    assertFalse(universe.getUniverseDetails().autoRollbackPerformed);
    assertEquals(rerun.getUuid(), universe.getUniverseDetails().placementModificationTaskUuid);
    assertNotNull(universe.getNode(finished.nodeName).machineImage);
    assertNull(beforeNode(universe.getStateTransitionDetails(), finished.nodeName).machineImage);
  }

  private static NodeDetails beforeNode(StateTransitionDetails checkpoint, String nodeName) {
    return checkpoint.getBeforeUniverseDetails().nodeDetailsSet.stream()
        .filter(n -> n.nodeName.equals(nodeName))
        .findFirst()
        .get();
  }

  @Test
  public void testVMImageUpgradeOciRerunReusesMappingOfEarlierRerun() {
    ImageBundle ociBundle = addOciNodes();
    // A failed replacement leaves the node on its new root volume, without a node agent until a
    // later replacement succeeds.
    Set<String> swappedNodes = ConcurrentHashMap.newKeySet();
    Set<String> ipsWithoutAgent = ConcurrentHashMap.newKeySet();
    AtomicBoolean failNextReplacement = new AtomicBoolean(true);
    doAnswer(
            inv -> {
              String nodeName = ((ReplaceRootVolume.Params) inv.getArgument(1)).nodeName;
              String ip =
                  Universe.getOrBadRequest(defaultUniverse.getUniverseUUID())
                      .getNode(nodeName)
                      .cloudInfo
                      .private_ip;
              if (!swappedNodes.contains(nodeName) && failNextReplacement.getAndSet(false)) {
                swappedNodes.add(nodeName);
                ipsWithoutAgent.add(ip);
                return ShellResponse.create(1, "Failed to update the boot volume");
              }
              ipsWithoutAgent.remove(ip);
              return new ShellResponse();
            })
        .when(mockNodeManager)
        .nodeCommand(eq(NodeCommandType.Replace_Root_Volume), any());
    doAnswer(
            inv -> {
              if (ipsWithoutAgent.contains(inv.<String>getArgument(0))) {
                throw new RuntimeException(
                    "Node agent must already be installed and in active state");
              }
              return upgradedNodeAgent(inv.getArgument(0));
            })
        .when(mockNodeAgentClient)
        .getAndUpgradeOrThrow(anyString());
    failFstabReads(swappedNodes);

    // The first attempt fails on the first node, the rerun on the second, so only the rerun
    // captured the second node's fstab.
    TaskInfo first = submitOciOnlyUpgradeTask(ociBundle, false);
    assertEquals(TaskInfo.State.Failure, first.getTaskState());
    failNextReplacement.set(true);
    TaskInfo second = submitOciOnlyUpgradeTask(ociBundle, false);
    assertEquals(TaskInfo.State.Failure, second.getTaskState());
    assertEquals(2, swappedNodes.size());
    String secondNode =
        getSubTaskParams(second, TaskType.RunNodeCommand, null).get(0).get("nodeName").asText();
    assertEquals(
        ImmutableMap.of("/mnt/d0", "abc"),
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID())
            .getNode(secondNode)
            .pathToUUIDMapping);

    TaskInfo third = submitOciOnlyUpgrade(ociBundle, false);
    List<JsonNode> secondNodeStops = getStopsBeforeReplacement(third, secondNode);
    assertFalse(secondNodeStops.isEmpty());
    secondNodeStops.forEach(p -> assertTrue(p.toString(), p.get("isIgnoreError").asBoolean()));
    assertTrue(getSubTaskParams(third, TaskType.RunNodeCommand, secondNode).isEmpty());
    assertEquals("abc", getYnpMount(third, secondNode));
    assertNoSavedMappings();
    checkUniverseNodesStates(defaultUniverse.getUniverseUUID());
  }

  @Test
  public void testVMImageUpgradeOciReusesSavedMappingOnlyIfMountPointsMatch() {
    ImageBundle ociBundle = addOciNodes();
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              for (String nodeName : ImmutableList.of("host-n4", "host-n5")) {
                u.getNode(nodeName).state = NodeDetails.NodeState.VMImageUpgrade;
              }
              u.getNode("host-n4").pathToUUIDMapping = ImmutableMap.of("/mnt/d0", "saved");
              u.getNode("host-n5").pathToUUIDMapping = ImmutableMap.of("/mnt/d1", "stale");
            });

    TaskInfo taskInfo = submitOciOnlyUpgrade(ociBundle, false);
    assertTrue(getSubTaskParams(taskInfo, TaskType.RunNodeCommand, "host-n4").isEmpty());
    assertEquals("saved", getYnpMount(taskInfo, "host-n4"));
    assertEquals(1, getSubTaskParams(taskInfo, TaskType.RunNodeCommand, "host-n5").size());
    // host-n5's mapping is captured when the task runs, so only its uploaded YNP config has it.
    List<String> uploadedMappings = getUploadedYnpMappings();
    assertEquals(2, uploadedMappings.size());
    assertEquals(
        ImmutableSet.of("/mnt/d0=saved", "/mnt/d0=abc"), ImmutableSet.copyOf(uploadedMappings));
    assertNoSavedMappings();
  }

  @Test
  public void testVMImageUpgradeOciCapturesFstabOfLiveNodeWithMappingLeftOnIt() {
    ImageBundle ociBundle = addOciNodes();
    // As if a run that unfroze the universe left the node out after an earlier attempt saved it.
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> u.getNode("host-n4").pathToUUIDMapping = ImmutableMap.of("/mnt/d0", "left"));

    TaskInfo taskInfo = submitOciOnlyUpgrade(ociBundle, false);
    assertEquals(1, getSubTaskParams(taskInfo, TaskType.RunNodeCommand, "host-n4").size());
    assertEquals(ImmutableList.of("/mnt/d0=abc", "/mnt/d0=abc"), getUploadedYnpMappings());
    assertNoSavedMappings();
  }

  @Test
  public void testVMImageUpgradeOciRetryReusesMappingInOlderRuntimeInfo() {
    ImageBundle ociBundle = addOciNodes();
    AtomicReference<String> swappedNode = new AtomicReference<>();
    TaskInfo failedTask = failUpgradeAsOlderYba(ociBundle, "legacy", swappedNode);

    TaskInfo retry = retryUpgrade(failedTask);
    assertSucceeded(retry);
    assertTrue(getSubTaskParams(retry, TaskType.RunNodeCommand, swappedNode.get()).isEmpty());
    assertFalse(getReplaceRootVolumeParams().containsKey(swappedNode.get()));
    assertEquals("legacy", getYnpMount(retry, swappedNode.get()));
    assertNoSavedMappings();
    checkUniverseNodesStates(defaultUniverse.getUniverseUUID());
  }

  @Test
  public void testVMImageUpgradeOciRetryOfNodeSwappedWithoutMappingSkipsFstab() {
    ImageBundle ociBundle = addOciNodes();
    AtomicReference<String> swappedNode = new AtomicReference<>();
    // As a YBA that swapped root volumes without capturing fstab, such as 2025.2.7, leaves it.
    TaskInfo failedTask = failUpgradeAsOlderYba(ociBundle, null, swappedNode);

    TaskInfo retry = retryUpgrade(failedTask);
    assertSucceeded(retry);
    assertTrue(getSubTaskParams(retry, TaskType.RunNodeCommand, swappedNode.get()).isEmpty());
    assertFalse(getReplaceRootVolumeParams().containsKey(swappedNode.get()));
    // YNP gets no mapping for the swapped node, so it finds the data disks itself.
    List<String> uploadedMappings = getUploadedYnpMappings();
    assertEquals(2, uploadedMappings.size());
    assertEquals(ImmutableSet.of("", "/mnt/d0=abc"), ImmutableSet.copyOf(uploadedMappings));
    assertNoSavedMappings();
    checkUniverseNodesStates(defaultUniverse.getUniverseUUID());
  }

  @Test
  public void testVMImageUpgradeOciRerunReusesMappingTakenFromOlderRuntimeInfo() {
    ImageBundle ociBundle = addOciNodes();
    AtomicReference<String> swappedNode = new AtomicReference<>();
    TaskInfo failedTask = failUpgradeAsOlderYba(ociBundle, "legacy", swappedNode);
    AtomicBoolean failProvisioning = new AtomicBoolean(true);
    lenient()
        .when(
            mockNodeUniverseManager.runCommand(
                argThat(
                    (NodeUniverseContext c) ->
                        c != null && swappedNode.get().equals(c.getNode().nodeName)),
                argThat(
                    (List<String> command) ->
                        command != null
                            && command.stream().anyMatch(s -> s.contains("node-agent-provision")))))
        .thenAnswer(
            inv ->
                failProvisioning.get()
                    ? ShellResponse.create(1, "Installation failed")
                    : ShellResponse.create(0, ""));

    // The retry takes the mapping from the older runtime info, then fails on the swapped node.
    TaskInfo retry = retryUpgrade(failedTask);
    assertEquals(TaskInfo.State.Failure, retry.getTaskState());
    assertEquals(
        ImmutableMap.of("/mnt/d0", "legacy"),
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID())
            .getNode(swappedNode.get())
            .pathToUUIDMapping);
    failProvisioning.set(false);

    // A new submission, which doesn't inherit the runtime info.
    TaskInfo rerun = submitOciOnlyUpgrade(ociBundle, false);
    assertTrue(getSubTaskParams(rerun, TaskType.RunNodeCommand, swappedNode.get()).isEmpty());
    assertEquals("legacy", getYnpMount(rerun, swappedNode.get()));
    assertNoSavedMappings();
    checkUniverseNodesStates(defaultUniverse.getUniverseUUID());
  }

  /**
   * Fails an upgrade at its first root volume replacement, then makes the task look as an older YBA
   * that had swapped that node's root volume would have left it: no mapping on the node, the node
   * in the runtime info's volumeReplacedNodes and, if legacyUuid is set, a mapping in its
   * deviceMappingByNode. The node's fstab can't be read from then on.
   */
  private TaskInfo failUpgradeAsOlderYba(
      ImageBundle ociBundle, String legacyUuid, AtomicReference<String> swappedNode) {
    AtomicBoolean failReplacement = new AtomicBoolean(true);
    doAnswer(
            inv -> {
              if (failReplacement.get()) {
                swappedNode.set(((ReplaceRootVolume.Params) inv.getArgument(1)).nodeName);
                return ShellResponse.create(1, "Failed to update the boot volume");
              }
              return new ShellResponse();
            })
        .when(mockNodeManager)
        .nodeCommand(eq(NodeCommandType.Replace_Root_Volume), any());
    TaskInfo failedTask = submitOciOnlyUpgradeTask(ociBundle, false);
    assertEquals(TaskInfo.State.Failure, failedTask.getTaskState());

    UUID nodeUuid =
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID())
            .getNode(swappedNode.get())
            .getNodeUuid();
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        u -> u.getNode(swappedNode.get()).pathToUUIDMapping = null);
    ObjectNode runtimeInfo = Json.newObject();
    if (legacyUuid != null) {
      runtimeInfo
          .putObject("deviceMappingByNode")
          .putObject(nodeUuid.toString())
          .put("/mnt/d0", legacyUuid);
    }
    runtimeInfo.putArray("volumeReplacedNodes").add(nodeUuid.toString());
    failedTask.setRuntimeInfo(runtimeInfo);
    failedTask.save();
    failFstabReads(Collections.singleton(swappedNode.get()));
    failReplacement.set(false);
    Mockito.clearInvocations(mockNodeManager);
    return failedTask;
  }

  private TaskInfo retryUpgrade(TaskInfo failedTask) {
    VMImageUpgradeParams retryParams =
        Json.fromJson(failedTask.getTaskParams(), VMImageUpgradeParams.class);
    retryParams.setPreviousTaskUUID(failedTask.getUuid());
    retryParams.expectedUniverseVersion = -1;
    retryParams.creatingUser = defaultUser;
    try {
      return waitForTask(commissioner.submit(TaskType.VMImageUpgrade, retryParams));
    } catch (InterruptedException e) {
      throw new RuntimeException(e);
    }
  }

  private static void assertSucceeded(TaskInfo taskInfo) {
    if (taskInfo.getTaskState() != TaskInfo.State.Success) {
      throw new IllegalStateException(
          "Task failed " + LocalProviderUniverseTestBase.getAllErrorsStr(taskInfo));
    }
  }

  private void failFstabReads(Set<String> nodeNames) {
    lenient()
        .when(
            mockNodeUniverseManager.runCommand(
                argThat(
                    (NodeUniverseContext c) ->
                        c != null && nodeNames.contains(c.getNode().nodeName)),
                eq(ImmutableList.of("cat", "/etc/fstab"))))
        .thenReturn(ShellResponse.create(1, "Permission denied (publickey)"));
  }

  private void assertNoSavedMappings() {
    Universe.getOrBadRequest(defaultUniverse.getUniverseUUID())
        .getNodes()
        .forEach(n -> assertNull(n.nodeName, n.pathToUUIDMapping));
  }

  /** Params of the subtasks of the given type, on the given node if it is set. */
  private static List<JsonNode> getSubTaskParams(
      TaskInfo taskInfo, TaskType taskType, String nodeName) {
    return taskInfo.getSubTasks().stream()
        .filter(t -> t.getTaskType() == taskType)
        .map(TaskInfo::getTaskParams)
        .filter(p -> nodeName == null || nodeName.equals(p.path("nodeName").asText()))
        .collect(Collectors.toList());
  }

  private static List<JsonNode> getStopsBeforeReplacement(TaskInfo taskInfo, String nodeName) {
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    int replacePosition =
        subTasks.stream()
            .filter(t -> t.getTaskType() == TaskType.ReplaceRootVolume)
            .filter(t -> nodeName.equals(t.getTaskParams().path("nodeName").asText()))
            .mapToInt(TaskInfo::getPosition)
            .findFirst()
            .getAsInt();
    return subTasks.stream()
        .filter(t -> t.getTaskType() == TaskType.AnsibleClusterServerCtl)
        .filter(t -> t.getPosition() < replacePosition)
        .map(TaskInfo::getTaskParams)
        .filter(p -> nodeName.equals(p.path("nodeName").asText()))
        .filter(p -> "stop".equals(p.path("command").asText()))
        .collect(Collectors.toList());
  }

  private static String getYnpMount(TaskInfo taskInfo, String nodeName) {
    List<JsonNode> params = getSubTaskParams(taskInfo, TaskType.YNPProvisioning, nodeName);
    assertEquals(1, params.size());
    return params.get(0).path("pathToUUIDMapping").path("/mnt/d0").asText();
  }

  @Test
  public void testVMImageUpgradeV2Spec() {
    ImageBundle bundle =
        ImageBundle.create(defaultProvider, "ib-1", getImageBundleDetails(1), true);
    VMImageUpgradeParams params =
        v2VMImageUpgradeParams(
            new VMImageClusterSpec()
                .clusterUuid(defaultUniverse.getUniverseDetails().getPrimaryCluster().uuid)
                .providerUuid(defaultProvider.getUuid())
                .imageBundleUuid(bundle.getUuid()));
    params.verifyParams(defaultUniverse, true);
  }

  @Test
  public void testVMImageUpgradeV2SpecOci() {
    ImageBundle ociBundle = addOciNodes();
    VMImageUpgradeParams params =
        v2VMImageUpgradeParams(
            new VMImageClusterSpec()
                .clusterUuid(defaultUniverse.getUniverseDetails().getPrimaryCluster().uuid)
                .providerUuid(ociBundle.getProvider().getUuid())
                .imageBundleUuid(ociBundle.getUuid()));
    params.verifyParams(defaultUniverse, true);
  }

  /**
   * Maps a v2 vm-image spec onto params, leaving machineImages empty as the v2 API does. The API
   * also starts from the universe's details; verifyParams takes the universe directly, so that part
   * is covered by UniverseUpgradesManagementHandlerTest.
   */
  private static VMImageUpgradeParams v2VMImageUpgradeParams(VMImageClusterSpec bundle) {
    UniverseVMImageUpgradeSpec spec = new UniverseVMImageUpgradeSpec().addImageBundlesItem(bundle);
    VMImageUpgradeParams params = new VMImageUpgradeParams();
    UniverseVMImageUpgradeMapper.INSTANCE.copyToV1VMImageUpgradeParams(spec, params);
    return params;
  }

  @Test
  public void testVMImageUpgradeArchMismatchAws() {
    assertArchMismatchRefused(CloudType.aws);
  }

  @Test
  public void testVMImageUpgradeArchMismatchGcp() {
    assertArchMismatchRefused(CloudType.gcp);
  }

  @Test
  public void testVMImageUpgradeArchMismatchAzu() {
    assertArchMismatchRefused(CloudType.azu);
  }

  @Test
  public void testVMImageUpgradeArchMismatchOci() {
    assertArchMismatchRefused(CloudType.oci);
  }

  /** Moves the universe to an x86_64 bundle on the given cloud and upgrades it to aarch64. */
  private void assertArchMismatchRefused(CloudType cloud) {
    defaultProvider.setCode(cloud.toString());
    defaultProvider.update();
    ImageBundle current =
        ImageBundle.create(defaultProvider, "ib-x86", getImageBundleDetails(1), true);
    ImageBundleDetails armDetails = getImageBundleDetails(1);
    armDetails.setArch(Architecture.aarch64);
    ImageBundle arm = ImageBundle.create(defaultProvider, "ib-arm", armDetails, false);
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              details.arch = Architecture.x86_64;
              UserIntent intent = details.getPrimaryCluster().userIntent;
              intent.providerType = cloud;
              intent.setProviderImageBundleUUID(defaultProvider.getUuid(), current.getUuid());
              details.nodeDetailsSet.forEach(n -> n.cloudInfo.cloud = cloud.toString());
            });

    VMImageUpgradeParams params = new VMImageUpgradeParams();
    params.machineImages = null;
    params.imageBundles =
        Collections.singletonList(
            new VMImageUpgradeParams.ImageBundleUpgradeInfo(
                defaultUniverse.getUniverseDetails().getPrimaryCluster().uuid,
                arm.getUuid(),
                defaultProvider.getUuid()));
    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class, () -> params.verifyParams(defaultUniverse, true));
    assertTrue(e.getMessage(), e.getMessage().contains("is for aarch64"));
  }

  private TaskInfo submitOciOnlyUpgrade(ImageBundle ociBundle, boolean force) {
    TaskInfo taskInfo = submitOciOnlyUpgradeTask(ociBundle, force);
    if (taskInfo.getTaskState() == TaskInfo.State.Failure) {
      throw new IllegalStateException(
          "Task failed " + LocalProviderUniverseTestBase.getAllErrorsStr(taskInfo));
    }
    return taskInfo;
  }

  private TaskInfo submitOciOnlyUpgradeTask(ImageBundle ociBundle, boolean force) {
    VMImageUpgradeParams taskParams = getOciOnlyUpgradeParams(ociBundle, force);
    return submitTask(taskParams, defaultUniverse.getVersion());
  }

  private VMImageUpgradeParams getOciOnlyUpgradeParams(ImageBundle ociBundle, boolean force) {
    defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    VMImageUpgradeParams taskParams = new VMImageUpgradeParams();
    taskParams.clusters = defaultUniverse.getUniverseDetails().clusters;
    taskParams.machineImages = null;
    taskParams.forceVMImageUpgrade = force;
    taskParams.imageBundles =
        Collections.singletonList(
            new VMImageUpgradeParams.ImageBundleUpgradeInfo(
                taskParams.clusters.get(0).uuid,
                ociBundle.getUuid(),
                ociBundle.getProvider().getUuid()));
    return taskParams;
  }

  /**
   * Adds OCI nodes host-n4 and host-n5 in region-2 to the primary cluster, running the image of the
   * universe's OCI bundle, and returns another OCI bundle to upgrade them to.
   */
  private ImageBundle addOciNodes() {
    Provider ociProvider = ModelFactory.ociProvider(defaultCustomer);
    Region ociRegion = Region.create(ociProvider, "region-2", "Region 2", "yb-image-2");
    AvailabilityZone ociAz = AvailabilityZone.createOrThrow(ociRegion, "ad-1", "AD 1", "subnet-4");
    ImageBundle currentBundle =
        ImageBundle.create(
            ociProvider, "ib-oci-current", getOciImageBundleDetails("oci-current-image"), true);
    ImageBundle targetBundle =
        ImageBundle.create(
            ociProvider, "ib-oci-target", getOciImageBundleDetails("oci-target-image"), false);
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              Cluster primary = details.getPrimaryCluster();
              UserIntent intent = primary.userIntent;
              UUID awsProviderUuid = intent.maybeGetSingleProviderUUID().get();
              DeviceInfo deviceInfo = new DeviceInfo();
              deviceInfo.storageType = StorageType.Persistent;
              deviceInfo.numVolumes = 1;
              TestUtils.specificationProviderInitializer(intent, awsProviderUuid)
                  .setProviderType(CloudType.aws)
                  .setInstanceType(intent.getBaseInstanceType(awsProviderUuid))
                  .setDeviceInfo(deviceInfo);
              TestUtils.specificationProviderInitializer(intent, ociProvider.getUuid())
                  .setProviderType(CloudType.oci)
                  .setInstanceType("VM.Standard.E4.Flex")
                  .setDeviceInfo(deviceInfo.clone());
              intent.setProviderImageBundleUUID(ociProvider.getUuid(), currentBundle.getUuid());
              PlacementInfoUtil.addPlacementZone(
                  ociAz.getUuid(), primary.placementInfo, 1, 2, false);
              for (NodeDetails node : details.nodeDetailsSet) {
                node.cloudInfo.region = "region-1";
                node.cloudInfo.cloud = CloudType.aws.toString();
              }
              for (int idx = intent.numNodes + 1; idx <= intent.numNodes + 2; idx++) {
                NodeDetails node = new NodeDetails();
                node.nodeIdx = idx;
                node.placementUuid = primary.uuid;
                node.nodeName = "host-n" + idx;
                node.isMaster = true;
                node.isTserver = true;
                node.cloudInfo = new CloudSpecificInfo();
                node.cloudInfo.private_ip = "10.0.0." + idx;
                node.cloudInfo.az = ociAz.getCode();
                node.cloudInfo.region = ociRegion.getCode();
                node.cloudInfo.cloud = CloudType.oci.toString();
                node.azUuid = ociAz.getUuid();
                node.state = NodeDetails.NodeState.Live;
                details.nodeDetailsSet.add(node);
              }
              for (NodeDetails node : details.nodeDetailsSet) {
                node.nodeUuid = UUID.randomUUID();
              }
              intent.numNodes += 2;
            });
    return targetBundle;
  }

  private static ImageBundleDetails getOciImageBundleDetails(String image) {
    ImageBundleDetails details = new ImageBundleDetails();
    details.setArch(Architecture.x86_64);
    ImageBundleDetails.BundleInfo info = new ImageBundleDetails.BundleInfo();
    info.setYbImage(image);
    info.setIsImageMarketplaceBased(false);
    details.setRegions(new HashMap<>(Collections.singletonMap("region-2", info)));
    return details;
  }

  private static JsonNode getOciImageCheckParams(TaskInfo taskInfo) {
    List<TaskInfo> checks =
        taskInfo.getSubTasks().stream()
            .filter(t -> t.getTaskType() == TaskType.CheckOCIImageEligibility)
            .collect(Collectors.toList());
    assertEquals(1, checks.size());
    return checks.get(0).getTaskParams();
  }

  private static void assertOciBundleImages(JsonNode images, UUID bundleUuid) {
    assertEquals(images.toString(), 1, images.size());
    assertEquals(bundleUuid.toString(), images.get(0).get("imageBundleUuid").asText());
    assertEquals("region-2", images.get(0).get("regionCode").asText());
  }

  private Map<String, ReplaceRootVolume.Params> getReplaceRootVolumeParams() {
    ArgumentCaptor<NodeTaskParams> captor = ArgumentCaptor.forClass(NodeTaskParams.class);
    verify(mockNodeManager, atLeast(1))
        .nodeCommand(eq(NodeCommandType.Replace_Root_Volume), captor.capture());
    return captor.getAllValues().stream()
        .map(p -> (ReplaceRootVolume.Params) p)
        .collect(Collectors.toMap(p -> p.nodeName, p -> p));
  }

  @NotNull
  private static ImageBundleDetails getImageBundleDetails(Integer... regionIds) {
    ImageBundleDetails ibDetails = new ImageBundleDetails();
    ibDetails.setArch(Architecture.x86_64);
    Map<String, ImageBundleDetails.BundleInfo> ibRegionDetailsMap = new HashMap<>();

    for (Integer regionId : regionIds) {
      ImageBundleDetails.BundleInfo bundleInfoRegion1 = new ImageBundleDetails.BundleInfo();

      bundleInfoRegion1.setYbImage("region-" + regionId + "-yb-image");
      bundleInfoRegion1.setSshUserOverride("region-" + regionId + "-ssh-user-override");
      ibRegionDetailsMap.put("region-" + regionId, bundleInfoRegion1);
    }
    ibDetails.setRegions(ibRegionDetailsMap);
    return ibDetails;
  }

  @Test
  public void testVMImageUpgradeRetries() {
    Region secondRegion = Region.create(defaultProvider, "region-2", "Region 2", "yb-image-1");
    AvailabilityZone az4 = AvailabilityZone.createOrThrow(secondRegion, "az-4", "AZ 4", "subnet-4");

    Universe.UniverseUpdater updater =
        universe -> {
          UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
          Cluster primaryCluster = universeDetails.getPrimaryCluster();
          UserIntent userIntent = primaryCluster.userIntent;
          userIntent.regionList = ImmutableList.of(region.getUuid(), secondRegion.getUuid());

          PlacementInfo placementInfo = primaryCluster.placementInfo;
          PlacementInfoUtil.addPlacementZone(az4.getUuid(), placementInfo, 1, 2, false);
          universe.setUniverseDetails(universeDetails);

          for (int idx = userIntent.numNodes + 1; idx <= userIntent.numNodes + 2; idx++) {
            NodeDetails node = new NodeDetails();
            node.nodeIdx = idx;
            node.placementUuid = primaryCluster.uuid;
            node.nodeName = "host-n" + idx;
            node.isMaster = true;
            node.isTserver = true;
            node.cloudInfo = new CloudSpecificInfo();
            node.cloudInfo.private_ip = "10.0.0." + idx;
            node.cloudInfo.cloud = "aws";
            node.cloudInfo.az = az4.getCode();
            node.azUuid = az4.getUuid();
            node.state = NodeDetails.NodeState.Live;
            universeDetails.nodeDetailsSet.add(node);
          }

          for (NodeDetails node : universeDetails.nodeDetailsSet) {
            node.nodeUuid = UUID.randomUUID();
          }

          userIntent.numNodes += 2;
          DeviceInfo deviceInfo = new DeviceInfo();
          deviceInfo.storageType = StorageType.Persistent;
          deviceInfo.numVolumes = 1;
          ProviderInitializer initializer = TestUtils.existingProviderInitializer(userIntent);
          initializer.setProviderType(CloudType.aws);
          initializer.setDeviceInfo(deviceInfo);
        };

    defaultUniverse = Universe.saveDetails(defaultUniverse.getUniverseUUID(), updater);

    VMImageUpgradeParams taskParams = new VMImageUpgradeParams();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.clusters = defaultUniverse.getUniverseDetails().clusters;
    taskParams.machineImages.put(region.getUuid(), "test-vm-image-1");
    taskParams.machineImages.put(secondRegion.getUuid(), "test-vm-image-2");
    taskParams.creatingUser = defaultUser;
    taskParams.expectedUniverseVersion = -1;
    taskParams.sleepAfterMasterRestartMillis = 0;
    taskParams.sleepAfterTServerRestartMillis = 0;
    Map<UUID, List<String>> createVolumeOutput =
        Stream.of(az1, az2, az3)
            .collect(
                Collectors.toMap(
                    az -> az.getUuid(),
                    az ->
                        Collections.singletonList(String.format("root-volume-%s", az.getCode()))));
    // AZ 4 has 2 nodes so return 2 volumes here
    createVolumeOutput.put(az4.getUuid(), Arrays.asList("root-volume-4", "root-volume-5"));

    // Use output for verification and response is the raw string that parses into output.
    Map<UUID, String> createVolumeOutputResponse =
        Stream.of(az1, az2, az3)
            .collect(
                Collectors.toMap(
                    az -> az.getUuid(),
                    az ->
                        String.format(
                            "{\"boot_disks_per_zone\":[\"root-volume-%s\"], "
                                + "\"root_device_name\":\"/dev/sda1\"}",
                            az.getCode())));
    createVolumeOutputResponse.put(
        az4.getUuid(),
        "{\"boot_disks_per_zone\":[\"root-volume-4\", \"root-volume-5\"], "
            + "\"root_device_name\":\"/dev/sda1\"}");

    for (Map.Entry<UUID, String> e : createVolumeOutputResponse.entrySet()) {
      when(mockNodeManager.nodeCommand(
              eq(NodeCommandType.Create_Root_Volumes),
              argThat(new CreateRootVolumesMatcher(e.getKey()))))
          .thenReturn(ShellResponse.create(0, e.getValue()));
    }

    TestUtils.setFakeHttpContext(defaultUser);
    super.verifyTaskRetries(
        defaultCustomer,
        CustomerTask.TaskType.VMImageUpgrade,
        CustomerTask.TargetType.Universe,
        defaultUniverse.getUniverseUUID(),
        TaskType.VMImageUpgrade,
        taskParams,
        false);
    checkUniverseNodesStates(taskParams.getUniverseUUID());
  }

  @Test
  public void testVMImageUpgradeEnableEarlyoom() {
    assertEarlyoomEnabledOnUpgrade(null, true);
  }

  @Test
  public void testVMImageUpgradeEnablesEarlyoomOffByDefault() {
    // As stored by a build without earlyoomDisabledByUser, for a universe created while
    // enable_earlyoom_by_default was off.
    ObjectNode stored = Json.newObject().put("earlyoomEnabled", false);
    stored.set("earlyoomConfig", Json.newObject());
    stored.putNull("perProviderConfig");
    assertEarlyoomEnabledOnUpgrade(stored, true);
  }

  @Test
  public void testVMImageUpgradeKeepsEarlyoomDisabledByUser() {
    ObjectNode stored =
        Json.newObject().put("earlyoomEnabled", false).put("earlyoomDisabledByUser", true);
    stored.set("earlyoomConfig", Json.newObject());
    stored.putNull("perProviderConfig");
    assertEarlyoomEnabledOnUpgrade(stored, false);
  }

  // storedState is the additionalServicesStateData JSON in universe_details_json; null leaves it
  // out. It is written to the column directly so the upgrade reads it the way an older build
  // stored it.
  private void assertEarlyoomEnabledOnUpgrade(ObjectNode storedState, boolean expectEnabled) {
    ObjectNode details = (ObjectNode) Json.toJson(defaultUniverse.getUniverseDetails());
    if (storedState == null) {
      details.remove("additionalServicesStateData");
    } else {
      details.set("additionalServicesStateData", storedState);
    }
    DB.sqlUpdate("update universe set universe_details_json = :details where universe_uuid = :uuid")
        .setParameter("details", Json.stringify(details))
        .setParameter("uuid", defaultUniverse.getUniverseUUID())
        .execute();
    defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    ImageBundleDetails ibDetails = new ImageBundleDetails();
    ibDetails.setArch(Architecture.x86_64);
    ImageBundleDetails.BundleInfo bundleInfoRegion1 = new ImageBundleDetails.BundleInfo();
    Map<String, ImageBundleDetails.BundleInfo> ibRegionDetailsMap = new HashMap<>();
    RuntimeConfigEntry.upsertGlobal(CustomerConfKeys.enableEarlyoomFeature.getKey(), "true");
    RuntimeConfigEntry.upsertGlobal(
        ProviderConfKeys.enableEarlyoomByDefaultForProvider.getKey(), "true");
    RuntimeConfigEntry.upsertGlobal(ProviderConfKeys.enableEarlyoomOnOSUpgrade.getKey(), "true");
    when(mockNodeUniverseManager.maybeUpgradeAndGetNodeAgent(any(), any()))
        .thenReturn(Optional.of(new NodeAgent()));
    when(mockNodeAgentClient.runConfigureEarlyoom(any(), any(), anyString()))
        .thenReturn(ConfigureServiceOutput.newBuilder().setSuccess(true).build());

    bundleInfoRegion1.setYbImage("region-1-yb-image");
    bundleInfoRegion1.setSshUserOverride("region-1-ssh-user-override");
    ibRegionDetailsMap.put("region-1", bundleInfoRegion1);
    ibDetails.setRegions(ibRegionDetailsMap);
    ImageBundle bundle = ImageBundle.create(defaultProvider, "ib-1", ibDetails, true);

    VMImageUpgradeParams taskParams = new VMImageUpgradeParams();
    taskParams.clusters = defaultUniverse.getUniverseDetails().clusters;
    taskParams.machineImages = null;
    taskParams.imageBundleUUID = bundle.getUuid();

    // Use output for verification and response is the raw string that parses into output.
    Map<UUID, String> createVolumeOutputResponse =
        Stream.of(az1, az2, az3)
            .collect(
                Collectors.toMap(
                    az -> az.getUuid(),
                    az ->
                        String.format(
                            "{\"boot_disks_per_zone\":[\"root-volume-%s\"], "
                                + "\"root_device_name\":\"/dev/sda1\"}",
                            az.getCode())));

    for (Map.Entry<UUID, String> e : createVolumeOutputResponse.entrySet()) {
      when(mockNodeManager.nodeCommand(
              eq(NodeCommandType.Create_Root_Volumes),
              argThat(new CreateRootVolumesMatcher(e.getKey()))))
          .thenReturn(ShellResponse.create(0, e.getValue()));
    }

    TaskInfo taskInfo = submitTask(taskParams, defaultUniverse.getVersion());
    assertEquals(Success, taskInfo.getTaskState());

    long configureOOMTasks =
        taskInfo.getSubTasks().stream()
            .filter(t -> t.getTaskType() == TaskType.ConfigureOOMServiceOnNode)
            .count();
    assertEquals(expectEnabled ? defaultUniverse.getNodes().size() : 0, configureOOMTasks);
    defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    AdditionalServicesStateData finalState =
        defaultUniverse.getUniverseDetails().additionalServicesStateData;
    assertEquals(expectEnabled, finalState != null && finalState.isEarlyoomEnabled());
  }

  @Test
  public void testVMImageUpgradeRemovesStaleLaunchKeyByDefault() {
    assertEquals(defaultUniverse.getNodes().size(), countRemoveLaunchSshKeyTasks(null));
  }

  @Test
  public void testVMImageUpgradeSkipsLaunchKeyRemovalWhenTurnedOff() {
    assertEquals(0, countRemoveLaunchSshKeyTasks("false"));
  }

  @Test
  public void testVMImageUpgradeFailsAfterFinishingWhenLaunchKeyRemovalFails() {
    when(mockNodeAgentClient.maybeGetAndUpgrade(anyString()))
        .thenReturn(Optional.of(new NodeAgent()));
    when(mockNodeAgentClient.executeCommand(any(NodeAgent.class), anyList()))
        .thenThrow(new RuntimeException("IMDS unreachable"));

    TaskInfo taskInfo = runUpgradeWithLaunchKeyRemoval(null);

    assertEquals(Failure, taskInfo.getTaskState());
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    assertTrue(
        subTasks.stream()
            .anyMatch(
                t ->
                    t.getTaskType() == TaskType.RemoveLaunchSshKey && t.getTaskState() == Failure));
    // The steps after the removal still ran.
    assertTrue(
        subTasks.stream()
            .anyMatch(
                t ->
                    t.getTaskType() == TaskType.UniverseUpdateSucceeded
                        && t.getTaskState() == Success));
  }

  private long countRemoveLaunchSshKeyTasks(String removeLaunchKey) {
    TaskInfo taskInfo = runUpgradeWithLaunchKeyRemoval(removeLaunchKey);
    assertEquals(Success, taskInfo.getTaskState());
    return taskInfo.getSubTasks().stream()
        .filter(t -> t.getTaskType() == TaskType.RemoveLaunchSshKey)
        .count();
  }

  // removeLaunchKey sets the runtime config key on the provider; null keeps the default.
  private TaskInfo runUpgradeWithLaunchKeyRemoval(String removeLaunchKey) {
    if (removeLaunchKey != null) {
      RuntimeConfigEntry.upsert(
          defaultProvider,
          ProviderConfKeys.removeStaleLaunchKeyOnVmImageUpgrade.getKey(),
          removeLaunchKey);
    }
    when(mockNodeAgentClient.isClientEnabled(any(), any())).thenReturn(true);
    ImageBundleDetails ibDetails = new ImageBundleDetails();
    ibDetails.setArch(Architecture.x86_64);
    ImageBundleDetails.BundleInfo bundleInfo = new ImageBundleDetails.BundleInfo();
    bundleInfo.setYbImage("region-1-yb-image");
    ibDetails.setRegions(ImmutableMap.of("region-1", bundleInfo));
    ImageBundle bundle = ImageBundle.create(defaultProvider, "ib-1", ibDetails, true);

    VMImageUpgradeParams taskParams = new VMImageUpgradeParams();
    taskParams.clusters = defaultUniverse.getUniverseDetails().clusters;
    taskParams.imageBundleUUID = bundle.getUuid();
    for (AvailabilityZone az : List.of(az1, az2, az3)) {
      when(mockNodeManager.nodeCommand(
              eq(NodeCommandType.Create_Root_Volumes),
              argThat(new CreateRootVolumesMatcher(az.getUuid()))))
          .thenReturn(
              ShellResponse.create(
                  0,
                  String.format(
                      "{\"boot_disks_per_zone\":[\"root-volume-%s\"], "
                          + "\"root_device_name\":\"/dev/sda1\"}",
                      az.getCode())));
    }

    return submitTask(taskParams, defaultUniverse.getVersion());
  }

  @Test
  public void testVMImageUpgradeReappliesFederatedIam() {
    // One node is already on the target image, as after an earlier attempt re-imaged it.
    String reimaged = defaultUniverse.getNodes().iterator().next().nodeName;
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        u -> u.getNode(reimaged).machineImage = "region-1-yb-image");
    defaultUniverse = enableFederatedIam(defaultUniverse);
    ImageBundleDetails ibDetails = new ImageBundleDetails();
    ibDetails.setArch(Architecture.x86_64);
    ImageBundleDetails.BundleInfo bundleInfo = new ImageBundleDetails.BundleInfo();
    bundleInfo.setYbImage("region-1-yb-image");
    ibDetails.setRegions(ImmutableMap.of("region-1", bundleInfo));
    ImageBundle bundle = ImageBundle.create(defaultProvider, "ib-1", ibDetails, true);
    VMImageUpgradeParams taskParams = new VMImageUpgradeParams();
    taskParams.clusters = defaultUniverse.getUniverseDetails().clusters;
    taskParams.machineImages = null;
    taskParams.imageBundleUUID = bundle.getUuid();
    for (AvailabilityZone az : Arrays.asList(az1, az2, az3)) {
      when(mockNodeManager.nodeCommand(
              eq(NodeCommandType.Create_Root_Volumes),
              argThat(new CreateRootVolumesMatcher(az.getUuid()))))
          .thenReturn(
              ShellResponse.create(
                  0,
                  String.format(
                      "{\"boot_disks_per_zone\":[\"root-volume-%s\"], "
                          + "\"root_device_name\":\"/dev/sda1\"}",
                      az.getCode())));
    }
    TaskInfo taskInfo = submitTask(taskParams, defaultUniverse.getVersion());
    assertEquals(Success, taskInfo.getTaskState());
    // Every node gets it again, including the one this run skipped for being on the image.
    assertEquals(sortedNodeNames(defaultUniverse.getNodes()), federatedNodeNames(taskInfo));
  }

  @Test
  public void testVMImageUpgradeWithCapacityReservationAws() {
    factory
        .globalRuntimeConf()
        .setValue(ProviderConfKeys.enableCapacityReservationAws.getKey(), "true");
    String instanceType = ApiUtils.UTIL_INST_TYPE;
    Region crRegion = prepareOsUpgradeUniverse(defaultProvider, instanceType);
    TaskInfo taskInfo = submitOsUpgradeWithCapacityReservation(crRegion);
    assertEquals(Success, taskInfo.getTaskState());
    assertTrue(
        taskInfo.getSubTasks().stream()
            .anyMatch(t -> t.getTaskType() == TaskType.DoCapacityReservation));
    assertTrue(
        taskInfo.getSubTasks().stream()
            .anyMatch(t -> t.getTaskType() == TaskType.DeleteCapacityReservation));

    List<String> nodeNames = nodeNamesInAzOrder();
    verifyCapacityReservationAws(
        defaultUniverse.getUniverseUUID(),
        Map.of(instanceType, Map.of("1", new ZoneData("region-1", nodeNames))));
    verifyReplaceRootVolumeReservations(
        Map.of(
            DoCapacityReservation.getZoneInstanceCapacityReservationName(
                defaultUniverse.getUniverseUUID(),
                UniverseDefinitionTaskParams.ClusterType.PRIMARY.name(),
                "az-1",
                instanceType),
            nodeNames));
  }

  @Test
  public void testVMImageUpgradeWithCapacityReservationAzure() {
    factory
        .globalRuntimeConf()
        .setValue(ProviderConfKeys.enableCapacityReservationAzure.getKey(), "true");
    String instanceType = "Standard_D4as_v4";
    Region crRegion = prepareOsUpgradeUniverse(azuProvider, instanceType);
    TaskInfo taskInfo = submitOsUpgradeWithCapacityReservation(crRegion);
    assertEquals(Success, taskInfo.getTaskState());

    List<String> nodeNames = nodeNamesInAzOrder();
    verifyCapacityReservationAZU(
        defaultUniverse.getUniverseUUID(),
        AzureReservationGroup.of(crRegion, Map.of(instanceType, Map.of("1", nodeNames))));
    verifyReplaceRootVolumeReservations(
        Map.of(
            DoCapacityReservation.getCapacityReservationGroupName(
                defaultUniverse.getUniverseUUID(),
                UniverseDefinitionTaskParams.ClusterType.PRIMARY.name(),
                crRegion.getCode()),
            nodeNames));
  }

  @Test
  public void testVMImageUpgradeWithCapacityReservationGcp() throws Exception {
    factory
        .globalRuntimeConf()
        .setValue(ProviderConfKeys.enableCapacityReservationGcp.getKey(), "true");
    String instanceType = "n2-standard-4";
    Region crRegion = prepareOsUpgradeUniverse(gcpProvider, instanceType);
    TaskInfo taskInfo = submitOsUpgradeWithCapacityReservation(crRegion);
    assertEquals(Success, taskInfo.getTaskState());

    List<String> nodeNames = nodeNamesInAzOrder();
    verifyCapacityReservationGcp(
        defaultUniverse.getUniverseUUID(),
        Map.of(instanceType, Map.of("1", new ZoneData("region-1", nodeNames))));

    ArgumentCaptor<String> nameCaptor = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> zoneCaptor = ArgumentCaptor.forClass(String.class);
    Mockito.verify(gcpProjectApiClient, Mockito.atLeast(0))
        .createCapacityReservation(
            nameCaptor.capture(),
            zoneCaptor.capture(),
            Mockito.anyString(),
            Mockito.anyInt(),
            Mockito.anyMap());
    Map<String, String> zoneToName = new HashMap<>();
    for (int idx = 0; idx < nameCaptor.getAllValues().size(); idx++) {
      zoneToName.put(zoneCaptor.getAllValues().get(idx), nameCaptor.getAllValues().get(idx));
    }
    verifyReplaceRootVolumeReservations(Map.of(zoneToName.get("az-1"), nodeNames));
  }

  private Region prepareOsUpgradeUniverse(Provider provider, String instanceType) {
    Region crRegion;
    AvailabilityZone crZone;
    if (provider.getUuid().equals(defaultProvider.getUuid())) {
      crRegion = region;
      crZone = az1;
    } else {
      crRegion = Region.create(provider, "region-1", "region-1", "img");
      crZone = AvailabilityZone.createOrThrow(crRegion, "az-1", "az 1", "subn");
    }
    InstanceType instanceTypeRecord =
        InstanceType.upsert(
            provider.getUuid(), instanceType, 10, 5.5, new InstanceType.InstanceTypeDetails());
    UserIntent userIntent = getTestUserIntent(crRegion, provider, instanceTypeRecord, 3);
    userIntent.universeName = "universe-test";
    userIntent.replicationFactor = 3;
    userIntent.ybSoftwareVersion = "2.21.1.1-b1";
    userIntent.accessKeyCode = "demo-access";
    userIntent.deviceInfo.storageType = StorageType.Persistent;

    PlacementInfo placementInfo = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(crZone.getUuid(), placementInfo, 3, 3, true);

    defaultUniverse =
        ModelFactory.createUniverse(
            "universe-test", defaultCustomer.getId(), provider.getCloudCode());
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            ApiUtils.mockUniverseUpdater(
                userIntent, "universe-test", true /* setMasters */, false, placementInfo));
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            universe ->
                universe
                    .getUniverseDetails()
                    .nodeDetailsSet
                    .forEach(
                        node -> {
                          node.cloudInfo.cloud = provider.getCode();
                          node.cloudInfo.instance_type = instanceType;
                          node.nodeUuid = UUID.randomUUID();
                        }));
    factory
        .forUniverse(defaultUniverse)
        .setValue(UniverseConfKeys.autoFlagUpdateSleepTimeInMilliSeconds.getKey(), "0ms");
    return crRegion;
  }

  private TaskInfo submitOsUpgradeWithCapacityReservation(Region crRegion) {
    Map<UUID, List<String>> volumesByAz = new HashMap<>();
    defaultUniverse
        .getNodes()
        .forEach(
            node ->
                volumesByAz
                    .computeIfAbsent(node.azUuid, x -> new ArrayList<>())
                    .add("root-volume-" + node.nodeName));
    volumesByAz.forEach(
        (azUuid, volumes) -> {
          String bootDisks =
              volumes.stream().map(v -> "\"" + v + "\"").collect(Collectors.joining(", "));
          when(mockNodeManager.nodeCommand(
                  eq(NodeCommandType.Create_Root_Volumes),
                  argThat(new CreateRootVolumesMatcher(azUuid))))
              .thenReturn(
                  ShellResponse.create(
                      0,
                      "{\"boot_disks_per_zone\":["
                          + bootDisks
                          + "], \"root_device_name\":\"/dev/sda1\"}"));
        });

    VMImageUpgradeParams taskParams = new VMImageUpgradeParams();
    taskParams.clusters = defaultUniverse.getUniverseDetails().clusters;
    taskParams.machineImages.put(crRegion.getUuid(), "test-vm-image");
    return submitTask(taskParams, defaultUniverse.getVersion());
  }

  private List<String> nodeNamesInAzOrder() {
    return defaultUniverse.getNodes().stream()
        .map(n -> n.nodeName)
        .sorted()
        .collect(Collectors.toList());
  }

  private void verifyReplaceRootVolumeReservations(Map<String, List<String>> reservationToNodes) {
    int nodeCommandCount =
        (int)
            Mockito.mockingDetails(mockNodeManager).getInvocations().stream()
                .filter(inv -> inv.getMethod().getName().equals("nodeCommand"))
                .count();
    verifyNodeInteractionsCapacityReservation(
        nodeCommandCount,
        NodeManager.NodeCommandType.Replace_Root_Volume,
        params -> ((ReplaceRootVolume.Params) params).capacityReservation,
        reservationToNodes);
  }

  private MockUpgrade initMockUpgrade() {
    return initMockUpgrade(VMImageUpgrade.class);
  }

  private UpgradeTaskBase.UpgradeContext getUpgradeContext(MockUpgrade mockUpgrade) {
    return UpgradeTaskBase.UpgradeContext.builder()
        .runBeforeStopping(false)
        .processInactiveMaster(false)
        .reconfigureMaster(true)
        .nodesAreStopped(true)
        .preAction(
            node -> {
              mockUpgrade.addTask(TaskType.RunNodeCommand, null); // Capture fstab.
            })
        .postAction(
            node -> {
              mockUpgrade.addTask(TaskType.UpdateUniverseFields, null);
            })
        .build();
  }
}
