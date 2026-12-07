// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import static com.yugabyte.yw.common.ApiUtils.getTestUserIntent;
import static com.yugabyte.yw.common.ModelFactory.createUniverse;
import static com.yugabyte.yw.models.TaskInfo.State.Success;
import static org.junit.Assert.assertEquals;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyBoolean;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.doAnswer;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.google.common.collect.ImmutableList;
import com.google.common.collect.ImmutableMap;
import com.google.common.net.HostAndPort;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.KubernetesUtil;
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
import java.util.Map;
import java.util.UUID;
import java.util.concurrent.ConcurrentHashMap;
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
  private static final int RR_DISK_SIZE = 80;

  private Universe defaultUniverse;
  private String primaryRelease;
  private String rrRelease;
  // PVC size per "<helm release>/<app>", as the mocked k8s reports it.
  private final Map<String, String> pvcSizes = new ConcurrentHashMap<>();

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
    primaryRelease = helmReleaseName(false /* isReadOnlyCluster */);
    rrRelease = helmReleaseName(true /* isReadOnlyCluster */);

    YBClientApi mockClient = mock(YBClientApi.class);
    when(mockYBClient.getUniverseClient(any())).thenReturn(mockClient);
    when(mockClient.getLeaderMasterHostAndPort()).thenReturn(HostAndPort.fromHost("192.0.2.1"));
    setLeaderlessTabletsMock();
    when(mockKubernetesManager.getStorageClassName(any(), any(), any(), anyBoolean(), anyBoolean()))
        .thenReturn("standard");
    when(mockKubernetesManager.storageClassAllowsExpansion(any(), eq("standard"))).thenReturn(true);
    mockPvcSizes();
  }

  private String helmReleaseName(boolean isReadOnlyCluster) {
    UniverseDefinitionTaskParams details = defaultUniverse.getUniverseDetails();
    return KubernetesUtil.getHelmReleaseName(
        details.nodePrefix,
        defaultUniverse.getName(),
        null /* azName: single-AZ provider */,
        isReadOnlyCluster,
        details.useNewHelmNamingStyle);
  }

  // Each PVC starts at its cluster's disk size and takes the size of the last expandPVC call on it.
  private void mockPvcSizes() {
    pvcSizes.put(primaryRelease + "/yb-master", PRIMARY_DISK_SIZE + "Gi");
    pvcSizes.put(primaryRelease + "/yb-tserver", PRIMARY_DISK_SIZE + "Gi");
    pvcSizes.put(rrRelease + "/yb-tserver", RR_DISK_SIZE + "Gi");
    when(mockKubernetesManager.getPVCSizeList(any(), any(), any(), any(), anyBoolean()))
        .thenAnswer(
            inv -> {
              String key = inv.getArgument(2) + "/" + inv.getArgument(3);
              String size = pvcSizes.get(key);
              if (size == null) {
                throw new IllegalStateException("Unexpected PVC lookup for " + key);
              }
              return ImmutableList.of(new Quantity(size));
            });
    doAnswer(
            inv -> {
              pvcSizes.put(inv.getArgument(3) + "/" + inv.getArgument(4), inv.getArgument(5));
              return true;
            })
        .when(mockKubernetesManager)
        .expandPVC(any(), any(), any(), any(), any(), any(), anyBoolean());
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

  private void verifyExpanded(String release, String app, int sizeGi) {
    verify(mockKubernetesManager, times(1))
        .expandPVC(any(), any(), any(), eq(release), eq(app), eq(sizeGi + "Gi"), anyBoolean());
  }

  private void verifyExpandCount(int count) {
    verify(mockKubernetesManager, times(count))
        .expandPVC(any(), any(), any(), any(), any(), any(), anyBoolean());
  }

  @Test
  public void testResizeReadReplicaOnly() throws Exception {
    int newRrSize = RR_DISK_SIZE + 50;
    ResizeNodeParams params = resizeParams();
    params.getReadOnlyClusters().get(0).userIntent.deviceInfo.volumeSize = newRrSize;

    TaskInfo taskInfo = submitTask(params);

    assertEquals(taskInfo.getErrorMessage(), Success, taskInfo.getTaskState());
    verifyExpanded(rrRelease, "yb-tserver", newRrSize);
    verifyExpandCount(1);
    UniverseDefinitionTaskParams details =
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getUniverseDetails();
    assertEquals(newRrSize, tserverVolumeSize(details.getReadOnlyClusters().get(0)));
    assertEquals(PRIMARY_DISK_SIZE, tserverVolumeSize(details.getPrimaryCluster()));
  }

  // Each cluster is resized to its own requested size, not the primary's.
  @Test
  public void testResizeBothClusters() throws Exception {
    int newPrimarySize = PRIMARY_DISK_SIZE + 20;
    int newRrSize = RR_DISK_SIZE + 50;
    ResizeNodeParams params = resizeParams();
    params.getPrimaryCluster().userIntent.deviceInfo.volumeSize = newPrimarySize;
    params.getReadOnlyClusters().get(0).userIntent.deviceInfo.volumeSize = newRrSize;

    TaskInfo taskInfo = submitTask(params);

    assertEquals(taskInfo.getErrorMessage(), Success, taskInfo.getTaskState());
    // The primary has no dedicated masters, so its masters share the tserver disk spec.
    verifyExpanded(primaryRelease, "yb-master", newPrimarySize);
    verifyExpanded(primaryRelease, "yb-tserver", newPrimarySize);
    verifyExpanded(rrRelease, "yb-tserver", newRrSize);
    verifyExpandCount(3);
    UniverseDefinitionTaskParams details =
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getUniverseDetails();
    assertEquals(newRrSize, tserverVolumeSize(details.getReadOnlyClusters().get(0)));
    assertEquals(newPrimarySize, tserverVolumeSize(details.getPrimaryCluster()));
  }
}
