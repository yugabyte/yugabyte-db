// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.backuprestore.ybc;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyInt;
import static org.mockito.ArgumentMatchers.anyList;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.doNothing;
import static org.mockito.Mockito.doReturn;
import static org.mockito.Mockito.lenient;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.spy;
import static org.mockito.Mockito.timeout;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.KubernetesManagerFactory;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.customer.config.CustomerConfigService;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.common.utils.Pair;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.YbcThrottleParameters;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.InstanceType.InstanceTypeDetails;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.CloudSpecificInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import java.util.Arrays;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import java.util.concurrent.CancellationException;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.stream.Collectors;
import junitparams.JUnitParamsRunner;
import junitparams.Parameters;
import org.apache.commons.lang3.StringUtils;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.client.YbcClient;
import org.yb.ybc.BackupServiceTaskAbortResponse;
import org.yb.ybc.BackupServiceTaskCreateRequest;
import org.yb.ybc.BackupServiceTaskCreateResponse;
import org.yb.ybc.BackupServiceTaskDeleteResponse;
import org.yb.ybc.BackupServiceTaskResultResponse;
import org.yb.ybc.BackupServiceValidateCloudConfigRequest;
import org.yb.ybc.BackupServiceValidateCloudConfigResponse;
import org.yb.ybc.CloudStoreConfig;
import org.yb.ybc.ControllerStatus;
import org.yb.ybc.NonRestartSettableControllerFlags;
import org.yb.ybc.RpcControllerStatus;

@RunWith(JUnitParamsRunner.class)
public class YbcManagerTest extends FakeDBApplication {

  private static final String DSM_TASK_ID = "backup-uuid_YQL_TABLE_TYPE_foo_success_marker";
  private static final String YBC_TASK_ID = "backup-uuid_YQL_TABLE_TYPE_foo";
  private static final String SUCCESS_MARKER_JSON = "{\"snapshot_url\":\"s3://foo/bar\"}";

  private CustomerConfigService mockCustomerConfigService;
  private RuntimeConfGetter mockConfGetter;
  private KubernetesManagerFactory mockKubernetesManagerFactory;
  private YbcManager spyYbcManager;
  private YbcManager ybcManager;

  private Universe testUniverse;
  private Customer testCustomer;

  @Before
  public void setup() {
    mockCustomerConfigService = mock(CustomerConfigService.class);
    mockConfGetter = mock(RuntimeConfGetter.class);
    mockKubernetesManagerFactory = mock(KubernetesManagerFactory.class);
    ybcManager =
        new YbcManager(
            mockYbcClientService,
            mockCustomerConfigService,
            mockConfGetter,
            mockReleaseManager,
            mockNodeManager,
            mockKubernetesManagerFactory,
            mockFileHelperService,
            mockStorageUtilFactory,
            mockGFlagsValidation);
    spyYbcManager = spy(ybcManager);
    testCustomer = ModelFactory.testCustomer();
    testUniverse = ModelFactory.createUniverse(testCustomer.getId());
    ModelFactory.addNodesToUniverse(testUniverse.getUniverseUUID(), 3);
  }

  @Test
  public void testGetYbcClientIpPair() {
    YbcClient mockYbcClient_Ip1 = mock(YbcClient.class);
    YbcClient mockYbcClient_Ip2 = mock(YbcClient.class);
    YbcClient mockYbcClient_Ip3 = mock(YbcClient.class);
    lenient()
        .when(mockYbcClientService.getNewClient(eq("127.0.0.1"), anyInt(), any()))
        .thenReturn(mockYbcClient_Ip1);
    lenient()
        .when(mockYbcClientService.getNewClient(eq("127.0.0.2"), anyInt(), any()))
        .thenReturn(mockYbcClient_Ip2);
    lenient()
        .when(mockYbcClientService.getNewClient(eq("127.0.0.3"), anyInt(), any()))
        .thenReturn(mockYbcClient_Ip3);
    when(spyYbcManager.ybcPingCheck(any(YbcClient.class))).thenReturn(true);
    Pair<YbcClient, String> clientIpPair =
        spyYbcManager.getAvailableYbcClientIpPair(testUniverse.getUniverseUUID(), null);
    assert (clientIpPair.getFirst() != null && StringUtils.isNotBlank(clientIpPair.getSecond()));
    assert (new HashSet<>(Arrays.asList(mockYbcClient_Ip1, mockYbcClient_Ip2, mockYbcClient_Ip3))
        .contains(clientIpPair.getFirst()));
  }

  @Test
  public void testGetYbcClientIpPairOneHealthyNode() {
    YbcClient mockYbcClient_Ip1 = mock(YbcClient.class);
    YbcClient mockYbcClient_Ip2 = mock(YbcClient.class);
    YbcClient mockYbcClient_Ip3 = mock(YbcClient.class);
    lenient()
        .when(mockYbcClientService.getNewClient(eq("127.0.0.1"), anyInt(), any()))
        .thenReturn(mockYbcClient_Ip1);
    lenient()
        .when(mockYbcClientService.getNewClient(eq("127.0.0.2"), anyInt(), any()))
        .thenReturn(mockYbcClient_Ip2);
    lenient()
        .when(mockYbcClientService.getNewClient(eq("127.0.0.3"), anyInt(), any()))
        .thenReturn(mockYbcClient_Ip3);

    when(spyYbcManager.ybcPingCheck(eq(mockYbcClient_Ip2))).thenReturn(true);
    Pair<YbcClient, String> clientIpPair =
        spyYbcManager.getAvailableYbcClientIpPair(testUniverse.getUniverseUUID(), null);
    assert (clientIpPair.getFirst() != null && StringUtils.isNotBlank(clientIpPair.getSecond()));
    assert (clientIpPair.getFirst().equals(mockYbcClient_Ip2));
  }

  @Test
  public void testGetYbcClientIpPairNoHealthyNodes() {
    YbcClient mockYbcClient_Ip1 = mock(YbcClient.class);
    YbcClient mockYbcClient_Ip2 = mock(YbcClient.class);
    YbcClient mockYbcClient_Ip3 = mock(YbcClient.class);
    when(mockYbcClientService.getNewClient(eq("127.0.0.1"), anyInt(), any()))
        .thenReturn(mockYbcClient_Ip1);
    when(mockYbcClientService.getNewClient(eq("127.0.0.2"), anyInt(), any()))
        .thenReturn(mockYbcClient_Ip2);
    when(mockYbcClientService.getNewClient(eq("127.0.0.3"), anyInt(), any()))
        .thenReturn(mockYbcClient_Ip3);

    when(spyYbcManager.ybcPingCheck(any(YbcClient.class))).thenReturn(false);
    assertThrows(
        RuntimeException.class,
        () -> spyYbcManager.getAvailableYbcClientIpPair(testUniverse.getUniverseUUID(), null));
  }

  @Test(expected = Test.None.class)
  public void testValidateCloudConfigWithClientSuccess() {
    YbcClient mockYbcClient = mock(YbcClient.class);
    CloudStoreConfig csConfig = CloudStoreConfig.getDefaultInstance();
    BackupServiceValidateCloudConfigResponse vcsResponse =
        BackupServiceValidateCloudConfigResponse.newBuilder()
            .setStatus(RpcControllerStatus.newBuilder().setCode(ControllerStatus.OK).build())
            .build();
    when(mockYbcClient.backupServiceValidateCloudConfig(
            any(BackupServiceValidateCloudConfigRequest.class)))
        .thenReturn(vcsResponse);
    spyYbcManager.validateCloudConfigWithClient("127.0.0.1", mockYbcClient, csConfig);
  }

  @Test
  public void testValidateCloudConfigWithClientWrongStatusFailure() {
    YbcClient mockYbcClient = mock(YbcClient.class);
    CloudStoreConfig csConfig = CloudStoreConfig.getDefaultInstance();
    BackupServiceValidateCloudConfigResponse vcsResponse =
        BackupServiceValidateCloudConfigResponse.newBuilder()
            .setStatus(
                RpcControllerStatus.newBuilder().setCode(ControllerStatus.CONNECTION_ERROR).build())
            .build();
    when(mockYbcClient.backupServiceValidateCloudConfig(
            any(BackupServiceValidateCloudConfigRequest.class)))
        .thenReturn(vcsResponse);
    RuntimeException ex =
        assertThrows(
            RuntimeException.class,
            () ->
                spyYbcManager.validateCloudConfigWithClient("127.0.0.1", mockYbcClient, csConfig));
    assertTrue(ex.getMessage().contains("CONNECTION_ERROR"));
  }

  @Test
  @Parameters({"2", "2.5"})
  public void testGetNumCoresCustomResourcesK8s(double cores) {
    Universe u =
        ModelFactory.createK8sUniverseCustomCores(
            "TEST-K8s", UUID.randomUUID(), testCustomer.getId(), null, null, true, cores);
    when(mockConfGetter.getGlobalConf(eq(GlobalConfKeys.usek8sCustomResources))).thenReturn(true);
    int hardwareConcurrency =
        spyYbcManager.getCoreCountForTserver(u, u.getTServersInPrimaryCluster().get(0));
    assertEquals(Math.ceil(cores), hardwareConcurrency, 0.00);
  }

  @Test
  public void testGetNumCoresMulticloudVm() {
    // Same instance type code in both providers with different core counts, so a lookup in the
    // wrong provider returns the wrong count.
    String instanceType = "c5.large";
    Provider aws = ModelFactory.awsProvider(testCustomer);
    Provider gcp = ModelFactory.gcpProvider(testCustomer);
    InstanceType.upsert(aws.getUuid(), instanceType, 4, 8.0, new InstanceTypeDetails());
    InstanceType.upsert(gcp.getUuid(), instanceType, 8, 16.0, new InstanceTypeDetails());
    AvailabilityZone awsAz =
        AvailabilityZone.createOrThrow(
            Region.create(aws, "us-west-1", "US West 1", "yb-image"), "az-1", "AZ 1", "subnet-1");
    AvailabilityZone gcpAz =
        AvailabilityZone.createOrThrow(
            Region.create(gcp, "us-west1", "US West 1", "yb-image"), "az-2", "AZ 2", "subnet-2");

    Universe u =
        Universe.saveDetails(
            testUniverse.getUniverseUUID(),
            universe -> {
              UniverseDefinitionTaskParams details = universe.getUniverseDetails();
              Cluster cluster = details.getPrimaryCluster();
              for (Provider p : List.of(aws, gcp)) {
                TestUtils.specificationProviderInitializer(cluster.userIntent, p.getUuid())
                    .setProviderType(p.getCloudCode())
                    .setInstanceType(instanceType);
              }
              cluster.placementInfo = new PlacementInfo();
              PlacementInfoUtil.addPlacementZone(awsAz.getUuid(), cluster.placementInfo);
              PlacementInfoUtil.addPlacementZone(gcpAz.getUuid(), cluster.placementInfo);
              details.nodeDetailsSet = new HashSet<>();
              for (AvailabilityZone az : List.of(awsAz, gcpAz)) {
                NodeDetails node = new NodeDetails();
                node.nodeName = "node-" + az.getCode();
                node.cloudInfo = new CloudSpecificInfo();
                node.cloudInfo.instance_type = instanceType;
                node.isTserver = true;
                node.azUuid = az.getUuid();
                node.placementUuid = cluster.uuid;
                details.nodeDetailsSet.add(node);
              }
              universe.setUniverseDetails(details);
            });
    assertTrue(Util.isMulticloud(u));

    Map<UUID, Integer> coresByAz =
        u.getUniverseDetails().nodeDetailsSet.stream()
            .collect(
                Collectors.toMap(n -> n.azUuid, n -> spyYbcManager.getCoreCountForTserver(u, n)));
    assertEquals(Map.of(awsAz.getUuid(), 4, gcpAz.getUuid(), 8), coresByAz);
  }

  @Test
  public void testPopulateControllerFlags() {
    Universe u =
        ModelFactory.createK8sUniverseCustomCores(
            "TEST-K8s", UUID.randomUUID(), testCustomer.getId(), null, null, true, 2.5);
    ModelFactory.addNodesToUniverse(u.getUniverseUUID(), 3);
    when(mockConfGetter.getGlobalConf(eq(GlobalConfKeys.usek8sCustomResources))).thenReturn(true);
    YbcClient mockYbcClient = mock(YbcClient.class);
    doReturn(mockYbcClient).when(spyYbcManager).getYbcClient(anyList(), anyInt(), any());
    // Initial flags
    NonRestartSettableControllerFlags.Builder ybcFlagsBuilder =
        NonRestartSettableControllerFlags.newBuilder();
    ybcFlagsBuilder.getDiskFlagsBuilder().setDiskReadBytesPerSec(12345678l);
    ybcFlagsBuilder.getDiskFlagsBuilder().setDiskWriteBytesPerSec(12345678l);
    ybcFlagsBuilder.getThrottleParamsBuilder().setMaxConcurrentUploads(5);
    NonRestartSettableControllerFlags ybcFlags = ybcFlagsBuilder.build();
    doReturn(ybcFlags).when(spyYbcManager).getControllerFlags(any(YbcClient.class));

    // Params to change
    Map<String, Long> paramsToModify = new HashMap<>();
    paramsToModify.put(GFlagsUtil.YBC_DISK_READ_BYTES_PER_SECOND, 123456789l);
    paramsToModify.put(GFlagsUtil.YBC_PER_UPLOAD_OBJECTS, 3l);
    // these are param map defaults and should not lead to change in values
    paramsToModify.put(GFlagsUtil.YBC_MAX_CONCURRENT_UPLOADS, 0l);
    paramsToModify.put(GFlagsUtil.YBC_DISK_WRITE_BYTES_PER_SECOND, -1l);

    NonRestartSettableControllerFlags.Builder paramBuilder =
        NonRestartSettableControllerFlags.newBuilder();
    Cluster c = u.getUniverseDetails().getPrimaryCluster();
    List<NodeDetails> tsNodes =
        u.getNodesInCluster(c.uuid).stream()
            .filter(nD -> nD.isTserver)
            .collect(Collectors.toList());
    Provider p =
        Provider.getOrBadRequest(
            u.getUniverseDetails()
                .getPrimaryCluster()
                .userIntent
                .maybeGetSingleProviderUUID()
                .get());
    spyYbcManager.populateControllerThrottleParamsMap(
        u, p, tsNodes, new HashMap<>(), paramBuilder, paramsToModify, false /* resetToDefaults */);
    // Assert new values
    assertEquals(123456789l, paramBuilder.getDiskFlags().getDiskReadBytesPerSec());
    assertEquals(5, paramBuilder.getThrottleParams().getMaxConcurrentUploads());
    // Assert old values intact for unchanged throttle params
    assertEquals(12345678l, paramBuilder.getDiskFlags().getDiskWriteBytesPerSec());
    assertEquals(3, paramBuilder.getThrottleParams().getPerUploadNumObjects());
  }

  @Test
  public void testPopulateControllerFlagsReset() {
    Universe u =
        ModelFactory.createK8sUniverseCustomCores(
            "TEST-K8s", UUID.randomUUID(), testCustomer.getId(), null, null, true, 2.5);
    ModelFactory.addNodesToUniverse(u.getUniverseUUID(), 3);

    long diskReadBytesDefault = 100000l;
    long diskWriteBytesDefault = 100000l;
    when(mockConfGetter.getGlobalConf(eq(GlobalConfKeys.usek8sCustomResources))).thenReturn(true);
    when(mockConfGetter.getConfForScope(
            any(Universe.class), eq(UniverseConfKeys.defaultDiskIoReadBytesPerSecond)))
        .thenReturn(diskReadBytesDefault);
    when(mockConfGetter.getConfForScope(
            any(Universe.class), eq(UniverseConfKeys.defaultDiskIoWriteBytesPerSecond)))
        .thenReturn(diskWriteBytesDefault);
    YbcClient mockYbcClient = mock(YbcClient.class);
    doReturn(mockYbcClient).when(spyYbcManager).getYbcClient(anyList(), anyInt(), any());
    // Initial flags
    NonRestartSettableControllerFlags.Builder ybcFlagsBuilder =
        NonRestartSettableControllerFlags.newBuilder();
    ybcFlagsBuilder.getDiskFlagsBuilder().setDiskReadBytesPerSec(12345678l);
    ybcFlagsBuilder.getDiskFlagsBuilder().setDiskWriteBytesPerSec(12345678l);
    ybcFlagsBuilder.getThrottleParamsBuilder().setMaxConcurrentUploads(5);
    // Setting to validate this does not change on reset to defaults
    ybcFlagsBuilder.getRetryFlagsBuilder().setMaxRetries(20);
    NonRestartSettableControllerFlags ybcFlags = ybcFlagsBuilder.build();
    doReturn(ybcFlags).when(spyYbcManager).getControllerFlags(any(YbcClient.class));

    // Params to change
    Map<String, Long> paramsToModify = new YbcThrottleParameters().getThrottleFlagsMap();

    NonRestartSettableControllerFlags.Builder paramBuilder =
        NonRestartSettableControllerFlags.newBuilder();
    Cluster c = u.getUniverseDetails().getPrimaryCluster();
    List<NodeDetails> tsNodes =
        u.getNodesInCluster(c.uuid).stream()
            .filter(nD -> nD.isTserver)
            .collect(Collectors.toList());
    Provider p =
        Provider.getOrBadRequest(
            u.getUniverseDetails()
                .getPrimaryCluster()
                .userIntent
                .maybeGetSingleProviderUUID()
                .get());
    spyYbcManager.populateControllerThrottleParamsMap(
        u, p, tsNodes, new HashMap<>(), paramBuilder, paramsToModify, true /* resetToDefaults */);
    // Assert new values in builder
    assertEquals(diskReadBytesDefault, paramBuilder.getDiskFlags().getDiskReadBytesPerSec());
    assertEquals(diskWriteBytesDefault, paramBuilder.getDiskFlags().getDiskWriteBytesPerSec());
    assertEquals(0, paramBuilder.getThrottleParams().getPerUploadNumObjects());
    assertEquals(0, paramBuilder.getThrottleParams().getPerDownloadNumObjects());
    assertEquals(0, paramBuilder.getThrottleParams().getMaxConcurrentUploads());
    assertEquals(0, paramBuilder.getThrottleParams().getMaxConcurrentDownloads());
    // Assert other settings did not change
    assertEquals(20, paramBuilder.getRetryFlags().getMaxRetries());
  }

  private BackupServiceTaskCreateResponse dsmCreateResponse(ControllerStatus status) {
    return BackupServiceTaskCreateResponse.newBuilder()
        .setStatus(RpcControllerStatus.newBuilder().setCode(status).build())
        .build();
  }

  private BackupServiceTaskResultResponse dsmResultResponse(
      ControllerStatus taskStatus, String metadataJson) {
    return BackupServiceTaskResultResponse.newBuilder()
        .setTaskStatus(taskStatus)
        .setMetadataJson(metadataJson)
        .build();
  }

  private String downloadSuccessMarker(YbcClient ybcClient) {
    return spyYbcManager.downloadSuccessMarker(
        BackupServiceTaskCreateRequest.getDefaultInstance(), DSM_TASK_ID, ybcClient);
  }

  @Test
  public void testDownloadSuccessMarkerTaskAlreadyExistsOnYbc() {
    YbcClient mockYbcClient = mock(YbcClient.class);
    doNothing().when(spyYbcManager).deleteYbcBackupTask(anyString(), any(YbcClient.class));
    when(mockConfGetter.getGlobalConf(eq(GlobalConfKeys.ybcSuccessMarkerDownloadTimeoutSecs)))
        .thenReturn(5);
    // An earlier submit of the same task id already registered the task on YB-Controller.
    when(mockYbcClient.restoreNamespace(any(BackupServiceTaskCreateRequest.class)))
        .thenReturn(dsmCreateResponse(ControllerStatus.EXISTS));
    when(mockYbcClient.backupServiceTaskResult(any()))
        .thenReturn(dsmResultResponse(ControllerStatus.OK, SUCCESS_MARKER_JSON));

    assertEquals(SUCCESS_MARKER_JSON, downloadSuccessMarker(mockYbcClient));
    verify(spyYbcManager, times(1)).deleteYbcBackupTask(eq(DSM_TASK_ID), eq(mockYbcClient));
  }

  @Test
  public void testDownloadSuccessMarkerSuccessDeletesTaskOnce() {
    YbcClient mockYbcClient = mock(YbcClient.class);
    doNothing().when(spyYbcManager).deleteYbcBackupTask(anyString(), any(YbcClient.class));
    when(mockConfGetter.getGlobalConf(eq(GlobalConfKeys.ybcSuccessMarkerDownloadTimeoutSecs)))
        .thenReturn(5);
    when(mockYbcClient.restoreNamespace(any(BackupServiceTaskCreateRequest.class)))
        .thenReturn(dsmCreateResponse(ControllerStatus.OK));
    when(mockYbcClient.backupServiceTaskResult(any()))
        .thenReturn(dsmResultResponse(ControllerStatus.OK, SUCCESS_MARKER_JSON));

    assertEquals(SUCCESS_MARKER_JSON, downloadSuccessMarker(mockYbcClient));
    verify(spyYbcManager, times(1)).deleteYbcBackupTask(eq(DSM_TASK_ID), eq(mockYbcClient));
  }

  @Test
  public void testDownloadSuccessMarkerNullCreateResponse() {
    YbcClient mockYbcClient = mock(YbcClient.class);
    doNothing().when(spyYbcManager).deleteYbcBackupTask(anyString(), any(YbcClient.class));
    // YbcClient returns null when it exhausts its own retries.
    when(mockYbcClient.restoreNamespace(any(BackupServiceTaskCreateRequest.class)))
        .thenReturn(null);

    assertNull(downloadSuccessMarker(mockYbcClient));
    verify(mockYbcClient, never()).backupServiceTaskResult(any());
    verify(spyYbcManager, times(1)).deleteYbcBackupTask(eq(DSM_TASK_ID), eq(mockYbcClient));
  }

  @Test
  public void testDownloadSuccessMarkerNullResultResponseKeepsPolling() {
    YbcClient mockYbcClient = mock(YbcClient.class);
    doNothing().when(spyYbcManager).deleteYbcBackupTask(anyString(), any(YbcClient.class));
    when(mockConfGetter.getGlobalConf(eq(GlobalConfKeys.ybcSuccessMarkerDownloadTimeoutSecs)))
        .thenReturn(30);
    when(mockYbcClient.restoreNamespace(any(BackupServiceTaskCreateRequest.class)))
        .thenReturn(dsmCreateResponse(ControllerStatus.OK));
    // First result RPC fails, polling should continue instead of erroring out.
    when(mockYbcClient.backupServiceTaskResult(any()))
        .thenReturn(null, dsmResultResponse(ControllerStatus.OK, SUCCESS_MARKER_JSON));

    assertEquals(SUCCESS_MARKER_JSON, downloadSuccessMarker(mockYbcClient));
    verify(spyYbcManager, times(1)).deleteYbcBackupTask(eq(DSM_TASK_ID), eq(mockYbcClient));
  }

  @Test
  public void testDownloadSuccessMarkerTimeout() {
    YbcClient mockYbcClient = mock(YbcClient.class);
    doNothing().when(spyYbcManager).deleteYbcBackupTask(anyString(), any(YbcClient.class));
    when(mockConfGetter.getGlobalConf(eq(GlobalConfKeys.ybcSuccessMarkerDownloadTimeoutSecs)))
        .thenReturn(1);
    when(mockYbcClient.restoreNamespace(any(BackupServiceTaskCreateRequest.class)))
        .thenReturn(dsmCreateResponse(ControllerStatus.OK));
    when(mockYbcClient.backupServiceTaskResult(any()))
        .thenReturn(dsmResultResponse(ControllerStatus.IN_PROGRESS, ""));

    assertNull(downloadSuccessMarker(mockYbcClient));
    verify(spyYbcManager, times(1)).deleteYbcBackupTask(eq(DSM_TASK_ID), eq(mockYbcClient));
  }

  @Test
  public void testDownloadSuccessMarkerFailureStatus() {
    YbcClient mockYbcClient = mock(YbcClient.class);
    doNothing().when(spyYbcManager).deleteYbcBackupTask(anyString(), any(YbcClient.class));
    when(mockConfGetter.getGlobalConf(eq(GlobalConfKeys.ybcSuccessMarkerDownloadTimeoutSecs)))
        .thenReturn(5);
    when(mockYbcClient.restoreNamespace(any(BackupServiceTaskCreateRequest.class)))
        .thenReturn(dsmCreateResponse(ControllerStatus.OK));
    when(mockYbcClient.backupServiceTaskResult(any()))
        .thenReturn(dsmResultResponse(ControllerStatus.NOT_FOUND, ""));

    assertNull(downloadSuccessMarker(mockYbcClient));
    verify(spyYbcManager, times(1)).deleteYbcBackupTask(eq(DSM_TASK_ID), eq(mockYbcClient));
  }

  @Test
  public void testDownloadSuccessMarkerAbortPropagates() {
    YbcClient mockYbcClient = mock(YbcClient.class);
    doNothing().when(spyYbcManager).deleteYbcBackupTask(anyString(), any(YbcClient.class));
    when(mockConfGetter.getGlobalConf(eq(GlobalConfKeys.ybcSuccessMarkerDownloadTimeoutSecs)))
        .thenReturn(30);
    when(mockYbcClient.restoreNamespace(any(BackupServiceTaskCreateRequest.class)))
        .thenReturn(dsmCreateResponse(ControllerStatus.OK));
    // Interrupting the task thread makes the polling wait throw, which surfaces as a
    // CancellationException from RetryTaskUntilCondition.
    when(mockYbcClient.backupServiceTaskResult(any()))
        .thenAnswer(
            invocation -> {
              Thread.currentThread().interrupt();
              return dsmResultResponse(ControllerStatus.IN_PROGRESS, "");
            });

    CancellationException ce =
        assertThrows(CancellationException.class, () -> downloadSuccessMarker(mockYbcClient));
    assertTrue(ce.getMessage().contains(DSM_TASK_ID));
    verify(spyYbcManager, times(1)).deleteYbcBackupTask(eq(DSM_TASK_ID), eq(mockYbcClient));
  }

  private YbcClient mockCleanupClient() {
    when(mockConfGetter.getGlobalConf(GlobalConfKeys.ybcClientCleanupDeadlineMs)).thenReturn(60000);
    YbcClient mockYbcClient = mock(YbcClient.class);
    when(mockYbcClientService.getNewCleanupClient(eq("127.0.0.1"), anyInt(), any()))
        .thenReturn(mockYbcClient);
    doNothing().when(spyYbcManager).deleteYbcBackupTask(anyString(), any(YbcClient.class));
    return mockYbcClient;
  }

  private void stopYbcTask(boolean abort) {
    spyYbcManager.stopYbcTask(testUniverse.getUniverseUUID(), "127.0.0.1", YBC_TASK_ID, abort);
  }

  @Test
  public void testStopYbcTaskFromInterruptedThread() {
    YbcClient mockYbcClient = mockCleanupClient();
    AtomicBoolean interruptedDuringAbort = new AtomicBoolean(true);
    when(mockYbcClient.backupServiceTaskAbort(any()))
        .thenAnswer(
            invocation -> {
              interruptedDuringAbort.set(Thread.currentThread().isInterrupted());
              return BackupServiceTaskAbortResponse.newBuilder()
                  .setStatus(RpcControllerStatus.newBuilder().setCode(ControllerStatus.OK))
                  .build();
            });
    when(mockYbcClient.backupServiceTaskResult(any()))
        .thenReturn(dsmResultResponse(ControllerStatus.ABORT, ""));

    // The parent task interrupts a subtask still running at its abort time.
    Thread.currentThread().interrupt();
    boolean interruptedAfter;
    try {
      stopYbcTask(true);
    } finally {
      interruptedAfter = Thread.interrupted();
    }

    assertFalse(interruptedDuringAbort.get());
    assertTrue(interruptedAfter);
    verify(spyYbcManager, times(1)).deleteYbcBackupTask(eq(YBC_TASK_ID), eq(mockYbcClient));
    verify(mockYbcClientService, times(1)).closeClient(mockYbcClient);
  }

  @Test
  public void testStopYbcTaskDeletesWhenAbortGetsNoResponse() {
    YbcClient mockYbcClient = mockCleanupClient();
    // YbcClient returns null when the RPC fails, e.g. on DEADLINE_EXCEEDED.
    when(mockYbcClient.backupServiceTaskAbort(any())).thenReturn(null);

    stopYbcTask(true);

    verify(mockYbcClient, never()).backupServiceTaskResult(any());
    verify(spyYbcManager, times(1)).deleteYbcBackupTask(eq(YBC_TASK_ID), eq(mockYbcClient));
  }

  @Test
  public void testStopYbcTaskWithoutAbortOnlyDeletes() {
    YbcClient mockYbcClient = mockCleanupClient();

    stopYbcTask(false);

    verify(mockYbcClient, never()).backupServiceTaskAbort(any());
    verify(spyYbcManager, times(1)).deleteYbcBackupTask(eq(YBC_TASK_ID), eq(mockYbcClient));
  }

  @Test
  public void testStopYbcTaskSurvivesInterruptDuringCleanup() throws Exception {
    YbcClient mockYbcClient = mockCleanupClient();
    CountDownLatch abortSent = new CountDownLatch(1);
    CountDownLatch callerInterrupted = new CountDownLatch(1);
    AtomicBoolean abortInterrupted = new AtomicBoolean(true);
    when(mockYbcClient.backupServiceTaskAbort(any()))
        .thenAnswer(
            invocation -> {
              abortSent.countDown();
              callerInterrupted.await(10, TimeUnit.SECONDS);
              abortInterrupted.set(Thread.currentThread().isInterrupted());
              return BackupServiceTaskAbortResponse.newBuilder()
                  .setStatus(RpcControllerStatus.newBuilder().setCode(ControllerStatus.OK))
                  .build();
            });
    when(mockYbcClient.backupServiceTaskResult(any()))
        .thenReturn(dsmResultResponse(ControllerStatus.ABORT, ""));
    AtomicBoolean interruptedAfter = new AtomicBoolean();
    Thread subtask =
        new Thread(
            () -> {
              stopYbcTask(true);
              interruptedAfter.set(Thread.currentThread().isInterrupted());
            });

    subtask.start();
    assertTrue(abortSent.await(10, TimeUnit.SECONDS));
    // The parent's interrupt at the abort time, while the abort RPC is in flight.
    subtask.interrupt();
    callerInterrupted.countDown();
    subtask.join(10000);

    assertFalse(subtask.isAlive());
    assertFalse(abortInterrupted.get());
    assertTrue(interruptedAfter.get());
    verify(spyYbcManager, times(1)).deleteYbcBackupTask(eq(YBC_TASK_ID), eq(mockYbcClient));
  }

  @Test
  public void testStopYbcTaskSkipsDeleteWhenAbortOutlivesDeadline() {
    YbcClient mockYbcClient = mockCleanupClient();
    when(mockConfGetter.getGlobalConf(GlobalConfKeys.ybcClientCleanupDeadlineMs)).thenReturn(1000);
    // As YbcClient does when the interrupt lands while it waits to retry: it swallows the
    // interrupt and returns null.
    when(mockYbcClient.backupServiceTaskAbort(any()))
        .thenAnswer(
            invocation -> {
              try {
                Thread.sleep(10000);
              } catch (InterruptedException e) {
              }
              return null;
            });

    stopYbcTask(true);

    verify(mockYbcClientService, timeout(5000)).closeClient(mockYbcClient);
    verify(spyYbcManager, never()).deleteYbcBackupTask(anyString(), any(YbcClient.class));
  }

  @Test
  public void testStopYbcTaskIsCutAtDeadline() {
    when(mockConfGetter.getGlobalConf(GlobalConfKeys.ybcClientCleanupDeadlineMs)).thenReturn(1000);
    YbcClient mockYbcClient = mock(YbcClient.class);
    when(mockYbcClientService.getNewCleanupClient(eq("127.0.0.1"), anyInt(), any()))
        .thenReturn(mockYbcClient);
    when(mockYbcClient.backupServiceTaskAbort(any()))
        .thenReturn(
            BackupServiceTaskAbortResponse.newBuilder()
                .setStatus(RpcControllerStatus.newBuilder().setCode(ControllerStatus.OK))
                .build());
    when(mockYbcClient.backupServiceTaskResult(any()))
        .thenReturn(dsmResultResponse(ControllerStatus.IN_PROGRESS, ""));
    // The task never stops, so the delete would be retried every 5s for 50s.
    when(mockYbcClient.backupServiceTaskDelete(any()))
        .thenReturn(
            BackupServiceTaskDeleteResponse.newBuilder()
                .setStatus(RpcControllerStatus.newBuilder().setCode(ControllerStatus.IN_PROGRESS))
                .build());

    long startNanos = System.nanoTime();
    ybcManager.stopYbcTask(testUniverse.getUniverseUUID(), "127.0.0.1", YBC_TASK_ID, true);
    long elapsedMs = TimeUnit.NANOSECONDS.toMillis(System.nanoTime() - startNanos);

    // Returned at the deadline, before the first retry, and the cleanup stopped there too.
    assertTrue("took " + elapsedMs + "ms", elapsedMs >= 1000 && elapsedMs < 5000);
    verify(mockYbcClientService, timeout(5000)).closeClient(mockYbcClient);
    verify(mockYbcClient, times(1)).backupServiceTaskDelete(any());
  }
}
