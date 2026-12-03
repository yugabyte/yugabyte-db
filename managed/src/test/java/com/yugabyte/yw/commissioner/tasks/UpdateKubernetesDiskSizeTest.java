// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import static com.yugabyte.yw.common.ApiUtils.getTestUserIntent;
import static com.yugabyte.yw.common.ModelFactory.createUniverse;
import static com.yugabyte.yw.models.TaskInfo.State.Success;
import static org.junit.Assert.assertEquals;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyBoolean;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.google.common.collect.ImmutableList;
import com.google.common.collect.ImmutableMap;
import com.google.common.net.HostAndPort;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.ProviderInitializer;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.forms.ResizeNodeParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UpgradeTaskParams.UpgradeOption;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.TaskType;
import io.fabric8.kubernetes.api.model.Quantity;
import java.util.Collections;
import java.util.HashMap;
import java.util.UUID;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.junit.MockitoJUnitRunner;
import org.yb.client.YBClientApi;
import play.libs.Json;

@RunWith(MockitoJUnitRunner.class)
public class UpdateKubernetesDiskSizeTest extends CommissionerBaseTest {

  private static final String NODE_PREFIX = "demo-universe";
  private static final int PRIMARY_DISK_SIZE = 100;
  private static final int RR_DISK_SIZE = 100;

  private Universe defaultUniverse;

  @Before
  public void setUp() throws Exception {
    when(mockOperatorStatusUpdaterFactory.create()).thenReturn(mockOperatorStatusUpdater);
    kubernetesProvider.setConfigMap(new HashMap<>(ImmutableMap.of("KUBECONFIG", "test")));
    kubernetesProvider.save();
    Region region =
        Region.create(kubernetesProvider, "region-1", "PlacementRegion 1", "default-image");
    AvailabilityZone az =
        AvailabilityZone.createOrThrow(region, "az-1", "PlacementAZ 1", "subnet-1");
    InstanceType instanceType =
        InstanceType.upsert(
            kubernetesProvider.getUuid(),
            "c3.xlarge",
            10,
            5.5,
            new InstanceType.InstanceTypeDetails());
    UserIntent userIntent =
        getTestUserIntent(region, kubernetesProvider, instanceType, 3, PRIMARY_DISK_SIZE, 0);
    userIntent.replicationFactor = 3;
    userIntent.masterGFlags = new HashMap<>();
    userIntent.tserverGFlags = new HashMap<>();
    userIntent.universeName = NODE_PREFIX;
    userIntent.ybSoftwareVersion = "2.17.0.0-b1";
    PlacementInfo primaryPlacement = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(az.getUuid(), primaryPlacement, 3, 3, true);
    defaultUniverse = createUniverse(defaultCustomer.getId());
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        ApiUtils.mockUniverseUpdater(
            userIntent, NODE_PREFIX, true /* setMasters */, false, primaryPlacement));
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        u -> {
          UniverseDefinitionTaskParams details = u.getUniverseDetails();
          details.useNewHelmNamingStyle = true;
          u.setUniverseDetails(details);
        });
    defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    defaultUniverse.updateConfig(
        ImmutableMap.of(Universe.HELM2_LEGACY, Universe.HelmLegacy.V3.toString()));
    defaultUniverse.save();
    addReadReplica(region, az);

    YBClientApi mockClient = mock(YBClientApi.class);
    when(mockYBClient.getUniverseClient(any())).thenReturn(mockClient);
    when(mockClient.getLeaderMasterHostAndPort()).thenReturn(HostAndPort.fromHost("192.0.2.1"));
    setLeaderlessTabletsMock();
    when(mockKubernetesManager.getStorageClassName(any(), any(), any(), anyBoolean(), anyBoolean()))
        .thenReturn("standard");
    when(mockKubernetesManager.storageClassAllowsExpansion(any(), eq("standard"))).thenReturn(true);
  }

  private void addReadReplica(Region region, AvailabilityZone az) {
    UserIntent rrIntent = new UserIntent();
    rrIntent.numNodes = 1;
    rrIntent.replicationFactor = 1;
    ProviderInitializer providerInitializer =
        TestUtils.getProviderInitializerForTests(rrIntent, kubernetesProvider.getUuid());
    providerInitializer.setProviderType(Common.CloudType.kubernetes);
    providerInitializer.setAccessCode("demo-access");
    providerInitializer.setDeviceInfo(ApiUtils.getDummyDeviceInfo(1, RR_DISK_SIZE));
    rrIntent.ybSoftwareVersion =
        defaultUniverse.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion;
    rrIntent.regionList = Collections.singletonList(region.getUuid());
    PlacementInfo rrPlacement = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(az.getUuid(), rrPlacement, 1, 1, true);
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            ApiUtils.mockUniverseUpdaterWithReadReplica(rrIntent, rrPlacement));
  }

  private ResizeNodeParams resizeParams() {
    UniverseDefinitionTaskParams details = defaultUniverse.getUniverseDetails();
    ResizeNodeParams params = new ResizeNodeParams();
    params.setUniverseUUID(defaultUniverse.getUniverseUUID());
    params.expectedUniverseVersion = -1;
    params.upgradeOption = UpgradeOption.ROLLING_UPGRADE;
    params.nodePrefix = details.nodePrefix;
    params.nodeDetailsSet = details.nodeDetailsSet;
    params.clusters =
        ImmutableList.of(
            Json.fromJson(Json.toJson(details.getPrimaryCluster()), Cluster.class),
            Json.fromJson(Json.toJson(details.getReadOnlyClusters().get(0)), Cluster.class));
    return params;
  }

  private TaskInfo submitTask(ResizeNodeParams params) throws InterruptedException {
    UUID taskUUID = commissioner.submit(TaskType.UpdateKubernetesDiskSize, params);
    CustomerTask.create(
        defaultCustomer,
        defaultUniverse.getUniverseUUID(),
        taskUUID,
        CustomerTask.TargetType.Universe,
        CustomerTask.TaskType.ResizeNode,
        "fake-name");
    return waitForTask(taskUUID);
  }

  private static int tserverVolumeSize(Cluster cluster) {
    return cluster.userIntent.deviceInfo.volumeSize;
  }

  // Each cluster is resized to its own requested size, not the primary's.
  @Test
  public void testResizeReadReplicaOnly() throws Exception {
    int newRrSize = RR_DISK_SIZE + 50;
    ResizeNodeParams params = resizeParams();
    params.getReadOnlyClusters().get(0).userIntent.deviceInfo.volumeSize = newRrSize;
    // Before the expand the PVC has the old size, after it the new one.
    when(mockKubernetesManager.getPVCSizeList(any(), any(), any(), any(), anyBoolean()))
        .thenReturn(
            ImmutableList.of(new Quantity(RR_DISK_SIZE + "Gi")),
            ImmutableList.of(new Quantity(newRrSize + "Gi")));

    TaskInfo taskInfo = submitTask(params);

    assertEquals(taskInfo.getErrorMessage(), Success, taskInfo.getTaskState());
    verify(mockKubernetesManager, times(1))
        .expandPVC(
            any(), any(), any(), any(), eq("yb-tserver"), eq(newRrSize + "Gi"), anyBoolean());
    verify(mockKubernetesManager, never())
        .expandPVC(any(), any(), any(), any(), eq("yb-master"), any(), anyBoolean());
    UniverseDefinitionTaskParams details =
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getUniverseDetails();
    assertEquals(newRrSize, tserverVolumeSize(details.getReadOnlyClusters().get(0)));
    assertEquals(PRIMARY_DISK_SIZE, tserverVolumeSize(details.getPrimaryCluster()));
  }
}
