// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import static com.yugabyte.yw.common.ModelFactory.createUniverse;
import static com.yugabyte.yw.common.ModelFactory.testCustomer;
import static com.yugabyte.yw.models.TaskInfo.State.Failure;
import static com.yugabyte.yw.models.TaskInfo.State.Success;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyBoolean;
import static org.mockito.ArgumentMatchers.anyLong;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.atLeast;
import static org.mockito.Mockito.inOrder;
import static org.mockito.Mockito.lenient;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.fasterxml.jackson.databind.JsonNode;
import com.google.protobuf.ByteString;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.gflags.GFlagsValidation;
import com.yugabyte.yw.forms.CreatePitrConfigParams;
import com.yugabyte.yw.forms.DrConfigCreateForm.PitrParams;
import com.yugabyte.yw.forms.DrConfigTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.XClusterConfigCreateFormData.BootstrapParams.BootstrapBackupParams;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.CustomerTask.TargetType;
import com.yugabyte.yw.models.DrConfig;
import com.yugabyte.yw.models.PitrConfig;
import com.yugabyte.yw.models.RuntimeConfigEntry;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.Users;
import com.yugabyte.yw.models.XClusterConfig;
import com.yugabyte.yw.models.XClusterConfig.ConfigType;
import com.yugabyte.yw.models.XClusterConfig.XClusterConfigStatusType;
import com.yugabyte.yw.models.configs.CustomerConfig;
import com.yugabyte.yw.models.helpers.CloudSpecificInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import com.yugabyte.yw.models.helpers.TaskType;
import java.util.ArrayList;
import java.util.Comparator;
import java.util.List;
import java.util.Map;
import java.util.Optional;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.stream.Collectors;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.InOrder;
import org.mockito.junit.MockitoJUnitRunner;
import org.yb.CommonTypes.ReplicationErrorPb;
import org.yb.CommonTypes.TableType;
import org.yb.CommonTypes.YQLDatabase;
import org.yb.WireProtocol.AppStatusPB;
import org.yb.cdc.CdcConsumer.ConsumerRegistryPB;
import org.yb.cdc.CdcConsumer.ProducerEntryPB;
import org.yb.cdc.CdcConsumer.ProducerTabletListPB;
import org.yb.cdc.CdcConsumer.StreamEntryPB;
import org.yb.client.GetMasterClusterConfigResponse;
import org.yb.client.GetReplicationStatusResponse;
import org.yb.client.GetXClusterSafeTimeResponse;
import org.yb.client.IsXClusterFailoverDoneResponse;
import org.yb.client.ListNamespacesResponse;
import org.yb.client.ListSnapshotRestorationsResponse;
import org.yb.client.PromoteAutoFlagsResponse;
import org.yb.client.RestoreSnapshotScheduleResponse;
import org.yb.client.SetUniverseReplicationEnabledResponse;
import org.yb.client.SnapshotRestorationInfo;
import org.yb.client.XClusterFailoverResponse;
import org.yb.client.YBClientApi;
import org.yb.master.CatalogEntityInfo;
import org.yb.master.CatalogEntityInfo.SysSnapshotEntryPB.State;
import org.yb.master.MasterClusterOuterClass;
import org.yb.master.MasterReplicationOuterClass.GetXClusterSafeTimeResponsePB.NamespaceSafeTimePB;
import org.yb.master.MasterReplicationOuterClass.ReplicationStatusErrorPB;
import org.yb.master.MasterReplicationOuterClass.ReplicationStatusPB;
import org.yb.master.MasterTypes;
import play.libs.Json;

@RunWith(MockitoJUnitRunner.class)
public class FailoverDrConfigTest extends CommissionerBaseTest {

  private Universe sourceUniverse;
  private Universe targetUniverse;
  private Users defaultUser;
  private YBClientApi mockClient;
  private String namespace1Id;
  private UUID storageConfigUUID;

  @Before
  public void setUp() {
    defaultCustomer = testCustomer("FailoverDrConfigTest-customer");
    defaultUser = ModelFactory.testUser(defaultCustomer);

    JsonNode storageFormData =
        Json.parse(
            "{\"name\": \"Test\", \"configName\": \"Test\", \"type\": "
                + "\"STORAGE\", \"data\": {\"foo\": \"bar\"}}");
    CustomerConfig storageConfig =
        CustomerConfig.createWithFormData(defaultCustomer.getUuid(), storageFormData);
    storageConfigUUID = storageConfig.getConfigUUID();

    UUID sourceUniverseUUID = UUID.randomUUID();
    sourceUniverse = createUniverse("source-universe", sourceUniverseUUID);
    addNodeDetails(sourceUniverse, "1.1.1.1");

    UUID targetUniverseUUID = UUID.randomUUID();
    targetUniverse = createUniverse("target-universe", targetUniverseUUID);
    addNodeDetails(targetUniverse, "2.2.2.2");

    namespace1Id = UUID.randomUUID().toString().replace("-", "");

    mockClient = mock(YBClientApi.class);
    when(mockYBClient.getClientWithConfig(any())).thenReturn(mockClient);
    when(mockOperatorStatusUpdaterFactory.create()).thenReturn(mockOperatorStatusUpdater);

    try {
      GFlagsValidation.AutoFlagsPerServer autoFlagsPerServer =
          new GFlagsValidation.AutoFlagsPerServer();
      autoFlagsPerServer.autoFlagDetails = new ArrayList<>();
      lenient()
          .when(mockGFlagsValidation.extractAutoFlags(anyString(), anyString()))
          .thenReturn(autoFlagsPerServer);
      lenient()
          .when(mockClient.promoteAutoFlags(anyString(), anyBoolean(), anyBoolean()))
          .thenReturn(
              new PromoteAutoFlagsResponse(
                  0,
                  "uuid",
                  MasterClusterOuterClass.PromoteAutoFlagsResponsePB.getDefaultInstance()));

      GetMasterClusterConfigResponse fakeClusterConfigResponse =
          new GetMasterClusterConfigResponse(
              0, "", CatalogEntityInfo.SysClusterConfigEntryPB.getDefaultInstance(), null);
      lenient().when(mockClient.getMasterClusterConfig()).thenReturn(fakeClusterConfigResponse);
    } catch (Exception ignored) {
    }
  }

  private void addNodeDetails(Universe universe, String privateIp) {
    UniverseDefinitionTaskParams details = universe.getUniverseDetails();
    NodeDetails node = new NodeDetails();
    node.nodeName = universe.getName() + "-node";
    node.isMaster = true;
    node.isTserver = true;
    node.state = NodeState.Live;
    node.cloudInfo = new CloudSpecificInfo();
    node.cloudInfo.private_ip = privateIp;
    node.placementUuid = details.getPrimaryCluster().uuid;
    details.nodeDetailsSet.add(node);
    universe.setUniverseDetails(details);
    universe.update();
  }

  private DrConfig createDbScopedDrConfig() {
    return createDbScopedDrConfig(true /* skipSnapshotSchedules */);
  }

  private DrConfig createDbScopedDrConfig(boolean skipSnapshotSchedules) {
    BootstrapBackupParams backupParams = new BootstrapBackupParams();
    backupParams.storageConfigUUID = storageConfigUUID;
    // Being created without snapshot schedules is what FailoverDrConfig uses to detect that the
    // config uses on-demand snapshots for xCluster Failover.
    return DrConfig.create(
        "failover-test-dr",
        sourceUniverse.getUniverseUUID(),
        targetUniverse.getUniverseUUID(),
        backupParams,
        new PitrParams(),
        Set.of(namespace1Id),
        true /* isAutomaticDdlMode */,
        skipSnapshotSchedules);
  }

  private DrConfigTaskParams createFailoverParams(DrConfig drConfig) {
    XClusterConfig oldConfig = drConfig.getActiveXClusterConfig();
    oldConfig.updateStatus(XClusterConfigStatusType.Running);

    XClusterConfig failoverConfig =
        drConfig.addXClusterConfig(
            targetUniverse.getUniverseUUID(),
            sourceUniverse.getUniverseUUID(),
            ConfigType.Db,
            true /* isAutomaticDdlMode */);
    failoverConfig.updateNamespaces(Set.of(namespace1Id));
    drConfig.update();

    return new DrConfigTaskParams(
        drConfig, oldConfig, failoverConfig, Set.of(namespace1Id), Map.of(namespace1Id, 100L));
  }

  private TaskInfo submitTask(DrConfigTaskParams params) {
    try {
      UUID taskUUID = commissioner.submit(TaskType.FailoverDrConfig, params);
      TestUtils.setFakeHttpContext(defaultUser);
      CustomerTask.create(
          defaultCustomer,
          targetUniverse.getUniverseUUID(),
          taskUUID,
          TargetType.DrConfig,
          CustomerTask.TaskType.Failover,
          "failover-test-dr");
      return waitForTask(taskUUID);
    } catch (InterruptedException e) {
      assertNull(e.getMessage());
    }
    return null;
  }

  private void assertUniversesUnlocked() {
    sourceUniverse = Universe.getOrBadRequest(sourceUniverse.getUniverseUUID());
    targetUniverse = Universe.getOrBadRequest(targetUniverse.getUniverseUUID());
    assertFalse("source universe must be unlocked", sourceUniverse.universeIsLocked());
    assertFalse("target universe must be unlocked", targetUniverse.universeIsLocked());
  }

  @Test
  public void testOnDemandFailover_Success() throws Exception {
    DrConfig drConfig = createDbScopedDrConfig();
    DrConfigTaskParams params = createFailoverParams(drConfig);

    when(mockClient.xClusterFailover(anyString()))
        .thenReturn(new XClusterFailoverResponse(0, "", null));
    when(mockClient.isXClusterFailoverDone(anyString()))
        .thenReturn(new IsXClusterFailoverDoneResponse(0, "", null, false, null))
        .thenReturn(new IsXClusterFailoverDoneResponse(0, "", null, true, null));

    TaskInfo taskInfo = submitTask(params);
    assertNotNull(taskInfo);
    assertEquals(Success, taskInfo.getTaskState());

    List<TaskType> subtaskTypes =
        taskInfo.getSubTasks().stream().map(TaskInfo::getTaskType).collect(Collectors.toList());

    assertTrue(subtaskTypes.contains(TaskType.XClusterFailoverWithOnDemandSnapshot));
    assertTrue(subtaskTypes.contains(TaskType.DeleteXClusterConfigEntry));
    assertFalse(subtaskTypes.contains(TaskType.RestoreSnapshotSchedule));
    assertFalse(subtaskTypes.contains(TaskType.SetReplicationPaused));

    int waitIdx = subtaskTypes.indexOf(TaskType.XClusterFailoverWithOnDemandSnapshot);
    int deleteIdx = subtaskTypes.indexOf(TaskType.DeleteXClusterConfigEntry);
    assertTrue(
        "XClusterFailoverWithOnDemandSnapshot must precede DeleteXClusterConfigEntry",
        waitIdx < deleteIdx);

    verify(mockClient).xClusterFailover(anyString());

    drConfig.refresh();
    assertEquals(com.yugabyte.yw.common.DrConfigStates.State.Halted, drConfig.getState());

    assertUniversesUnlocked();
  }

  // A config that was created with snapshot schedules but has no PITR config, e.g., because it
  // lost them, must not silently fail over with on-demand snapshots.
  @Test
  public void testFailover_MissingPitrConfigDoesNotUseOnDemandFailover() throws Exception {
    DrConfig drConfig = createDbScopedDrConfig(false /* skipSnapshotSchedules */);
    DrConfigTaskParams params = createFailoverParams(drConfig);
    assertTrue(drConfig.getActiveXClusterConfig().getPitrConfigs().isEmpty());

    when(mockYBClient.getUniverseClient(any())).thenReturn(mockClient);
    ListNamespacesResponse listNamespacesResponse = mock(ListNamespacesResponse.class);
    when(listNamespacesResponse.getNamespacesList())
        .thenReturn(
            List.of(
                MasterTypes.NamespaceIdentifierPB.newBuilder()
                    .setDatabaseType(YQLDatabase.YQL_DATABASE_PGSQL)
                    .setId(ByteString.copyFromUtf8(namespace1Id))
                    .setName("db1")
                    .build()));
    when(mockClient.getNamespacesList()).thenReturn(listNamespacesResponse);

    TaskInfo taskInfo = submitTask(params);
    assertNotNull(taskInfo);
    assertEquals(Failure, taskInfo.getTaskState());
    assertTrue(taskInfo.getErrorMessage(), taskInfo.getErrorMessage().contains("No PITR config"));
    assertTrue(
        taskInfo.getSubTasks().stream()
            .noneMatch(ti -> ti.getTaskType() == TaskType.XClusterFailoverWithOnDemandSnapshot));
    verify(mockClient, never()).xClusterFailover(anyString());

    assertUniversesUnlocked();
  }

  @Test
  public void testOnDemandFailover_CompletesWithDBError() throws Exception {
    DrConfig drConfig = createDbScopedDrConfig();
    DrConfigTaskParams params = createFailoverParams(drConfig);

    when(mockClient.xClusterFailover(anyString()))
        .thenReturn(new XClusterFailoverResponse(0, "", null));
    AppStatusPB failoverError =
        AppStatusPB.newBuilder()
            .setCode(AppStatusPB.ErrorCode.RUNTIME_ERROR)
            .setMessage("Snapshot restoration failed")
            .build();
    when(mockClient.isXClusterFailoverDone(anyString()))
        .thenReturn(new IsXClusterFailoverDoneResponse(0, "", null, true, failoverError));

    TaskInfo taskInfo = submitTask(params);
    assertNotNull(taskInfo);
    assertEquals(Failure, taskInfo.getTaskState());
    assertUniversesUnlocked();
  }

  @Test
  public void testOnDemandFailover_RpcFailure() throws Exception {
    DrConfig drConfig = createDbScopedDrConfig();
    DrConfigTaskParams params = createFailoverParams(drConfig);
    XClusterConfig failoverConfig = params.xClusterConfig;
    UUID oldConfigUUID = params.getOldXClusterConfig().getUuid();

    when(mockClient.xClusterFailover(anyString()))
        .thenThrow(new RuntimeException("Connection refused"));
    when(mockClient.isXClusterFailoverDone(anyString()))
        .thenThrow(new RuntimeException("Status endpoint unreachable"));

    TaskInfo taskInfo = submitTask(params);
    assertNotNull(taskInfo);
    assertEquals(Failure, taskInfo.getTaskState());

    failoverConfig.refresh();
    assertEquals(
        "failoverConfig stays Initialized because it was never activated",
        XClusterConfigStatusType.Initialized,
        failoverConfig.getStatus());

    Optional<XClusterConfig> oldConfig = XClusterConfig.maybeGet(oldConfigUUID);
    assertTrue("old xCluster config should still exist", oldConfig.isPresent());
    assertEquals(XClusterConfigStatusType.DeletionFailed, oldConfig.get().getStatus());

    assertUniversesUnlocked();
  }

  @Test
  public void testOnDemandFailover_IdempotentAfterPriorSuccess() throws Exception {
    DrConfig drConfig = createDbScopedDrConfig();
    DrConfigTaskParams params = createFailoverParams(drConfig);

    when(mockClient.xClusterFailover(anyString()))
        .thenThrow(new RuntimeException("Replication group not found"));
    when(mockClient.isXClusterFailoverDone(anyString()))
        .thenReturn(new IsXClusterFailoverDoneResponse(0, "", null, true, null));

    TaskInfo taskInfo = submitTask(params);
    assertNotNull(taskInfo);
    assertEquals(Success, taskInfo.getTaskState());

    verify(mockClient).xClusterFailover(anyString());
    verify(mockClient).isXClusterFailoverDone(anyString());
    assertUniversesUnlocked();
  }

  @Test
  public void testOnDemandFailover_PriorAttemptFailedOnDB() throws Exception {
    DrConfig drConfig = createDbScopedDrConfig();
    DrConfigTaskParams params = createFailoverParams(drConfig);

    when(mockClient.xClusterFailover(anyString()))
        .thenThrow(new RuntimeException("Replication group not found"));
    AppStatusPB failoverError =
        AppStatusPB.newBuilder()
            .setCode(AppStatusPB.ErrorCode.RUNTIME_ERROR)
            .setMessage("Snapshot restore failed on previous attempt")
            .build();
    when(mockClient.isXClusterFailoverDone(anyString()))
        .thenReturn(new IsXClusterFailoverDoneResponse(0, "", null, true, failoverError));

    TaskInfo taskInfo = submitTask(params);
    assertNotNull(taskInfo);
    assertEquals(Failure, taskInfo.getTaskState());
  }

  @Test
  public void testOnDemandFailover_NullOldConfigOnFirstTry() throws Exception {
    DrConfig drConfig = createDbScopedDrConfig();
    XClusterConfig failoverConfig =
        drConfig.addXClusterConfig(
            targetUniverse.getUniverseUUID(),
            sourceUniverse.getUniverseUUID(),
            ConfigType.Db,
            true /* isAutomaticDdlMode */);
    failoverConfig.updateNamespaces(Set.of(namespace1Id));
    drConfig.update();

    DrConfigTaskParams params =
        new DrConfigTaskParams(
            drConfig, null, failoverConfig, Set.of(namespace1Id), Map.of(namespace1Id, 100L));

    TaskInfo taskInfo = submitTask(params);
    assertNotNull(taskInfo);
    assertEquals(Failure, taskInfo.getTaskState());
  }

  @Test
  public void testOnDemandFailover_RetryAfterOldConfigDeleted() throws Exception {
    DrConfig drConfig = createDbScopedDrConfig();
    DrConfigTaskParams params = createFailoverParams(drConfig);
    TaskInfo previousTask = new TaskInfo(TaskType.FailoverDrConfig, UUID.randomUUID());
    previousTask.setOwner("test");
    previousTask.setTaskParams(Json.newObject());
    previousTask.save();
    params.setPreviousTaskUUID(previousTask.getUuid());
    params.setOldXClusterConfig(null);

    TaskInfo taskInfo = submitTask(params);
    assertNotNull(taskInfo);
    assertEquals(Success, taskInfo.getTaskState());

    verify(mockClient, never()).xClusterFailover(anyString());
    verify(mockClient, never()).isXClusterFailoverDone(anyString());
    assertUniversesUnlocked();
  }

  // Failover params of a config that fails over with PITR, without a safetime in the params.
  private DrConfigTaskParams createPitrFailoverParams() throws Exception {
    DrConfig drConfig = createDbScopedDrConfig(false /* skipSnapshotSchedules */);
    DrConfigTaskParams params = createFailoverParams(drConfig);

    when(mockYBClient.getUniverseClient(any())).thenReturn(mockClient);
    ListNamespacesResponse listNamespacesResponse = mock(ListNamespacesResponse.class);
    when(listNamespacesResponse.getNamespacesList())
        .thenReturn(
            List.of(
                MasterTypes.NamespaceIdentifierPB.newBuilder()
                    .setDatabaseType(YQLDatabase.YQL_DATABASE_PGSQL)
                    .setId(ByteString.copyFromUtf8(namespace1Id))
                    .setName("db1")
                    .build()));
    when(mockClient.getNamespacesList()).thenReturn(listNamespacesResponse);

    return new DrConfigTaskParams(
        drConfig,
        params.getOldXClusterConfig(),
        params.xClusterConfig,
        Set.of(namespace1Id),
        null /* namespaceIdSafetimeEpochUsMap */);
  }

  private PitrConfig createTargetPitrConfig() {
    CreatePitrConfigParams pitrParams = new CreatePitrConfigParams();
    pitrParams.setUniverseUUID(targetUniverse.getUniverseUUID());
    pitrParams.customerUUID = defaultCustomer.getUuid();
    pitrParams.name = "db1-pitr";
    pitrParams.keyspaceName = "db1";
    pitrParams.tableType = TableType.PGSQL_TABLE_TYPE;
    pitrParams.intervalInSeconds = 3600;
    pitrParams.retentionPeriodInSeconds = 86400;
    pitrParams.createdForDr = true;
    return PitrConfig.create(UUID.randomUUID(), pitrParams);
  }

  private static GetXClusterSafeTimeResponse safeTimeResponse(String namespaceId, long epochUs) {
    return new GetXClusterSafeTimeResponse(
        0,
        "",
        null,
        List.of(
            NamespaceSafeTimePB.newBuilder()
                .setNamespaceId(namespaceId)
                .setSafeTimeHt(
                    epochUs << XClusterConfigTaskBase.LOGICAL_CLOCK_NUM_BITS_IN_HYBRID_CLOCK)
                .build()));
  }

  // Makes the restore of the snapshot schedule of the PITR config to the safetime succeed.
  private void mockRestoreSnapshotSchedule(PitrConfig pitrConfig, long safetimeEpochUs)
      throws Exception {
    UUID restorationUuid = UUID.randomUUID();
    when(mockClient.listSnapshotRestorations(null))
        .thenReturn(mock(ListSnapshotRestorationsResponse.class));
    RestoreSnapshotScheduleResponse restoreResponse = mock(RestoreSnapshotScheduleResponse.class);
    when(restoreResponse.getRestorationUUID()).thenReturn(restorationUuid);
    when(mockClient.restoreSnapshotSchedule(any(), anyLong())).thenReturn(restoreResponse);
    ListSnapshotRestorationsResponse restoredResponse =
        mock(ListSnapshotRestorationsResponse.class);
    when(restoredResponse.getSnapshotRestorationInfoList())
        .thenReturn(
            List.of(
                new SnapshotRestorationInfo(
                    restorationUuid,
                    UUID.randomUUID(),
                    pitrConfig.getUuid(),
                    TimeUnit.MICROSECONDS.toMillis(safetimeEpochUs),
                    0L,
                    State.RESTORED)));
    when(mockClient.listSnapshotRestorations(restorationUuid)).thenReturn(restoredResponse);
  }

  // A YBDB version that reports the pollers of a paused replication as REPLICATION_PAUSED, but
  // where a tablet can be left without a poller, and so never report it, while the source universe
  // is unreachable.
  private static final String VERSION_WITH_REPLICATION_PAUSED_STATUS = "2025.2.1.0-b100";
  // A YBDB version where every poller of a paused replication reports REPLICATION_PAUSED.
  private static final String VERSION_WITH_PAUSE_WITH_UNREACHABLE_SOURCE = "2026.2.0.0-b100";

  private void setTargetUniverseVersion(String ybSoftwareVersion) {
    UniverseDefinitionTaskParams details = targetUniverse.getUniverseDetails();
    details.getPrimaryCluster().userIntent.ybSoftwareVersion = ybSoftwareVersion;
    targetUniverse.setUniverseDetails(details);
    targetUniverse.update();
  }

  // The cluster config of a target universe that has the paused replication group with the
  // streams.
  private static GetMasterClusterConfigResponse pausedClusterConfigResponse(
      String replicationGroupName, String... streamIds) {
    ProducerEntryPB.Builder replicationGroup = ProducerEntryPB.newBuilder().setDisableStream(true);
    for (String streamId : streamIds) {
      replicationGroup.putStreamMap(
          streamId,
          StreamEntryPB.newBuilder()
              .setConsumerTableId("table-" + streamId)
              .putConsumerProducerTabletMap(
                  "consumer-tablet-" + streamId,
                  ProducerTabletListPB.newBuilder().addTablets("producer-tablet").build())
              .build());
    }
    return new GetMasterClusterConfigResponse(
        0,
        "",
        CatalogEntityInfo.SysClusterConfigEntryPB.newBuilder()
            .setConsumerRegistry(
                ConsumerRegistryPB.newBuilder()
                    .putProducerMap(replicationGroupName, replicationGroup.build()))
            .build(),
        null);
  }

  // The status that the master reports for the table of a stream: the errors of its pollers
  // without the healthy ones.
  private static ReplicationStatusPB replicationStatus(
      String streamId, ReplicationErrorPb... errors) {
    ReplicationStatusPB.Builder status =
        ReplicationStatusPB.newBuilder()
            .setTableId(ByteString.copyFromUtf8("table-" + streamId))
            .setStreamId(ByteString.copyFromUtf8(streamId));
    for (ReplicationErrorPb error : errors) {
      status.addErrors(
          ReplicationStatusErrorPB.newBuilder().setError(error).setErrorDetail("").build());
    }
    return status.build();
  }

  // The safetime advances until the replication is paused, so the PITR path must restore to the
  // safetime read after the pause, not to one read while the subtasks are being created.
  @Test
  public void testPitrFailover_RestoresToSafetimeReadAfterPause() throws Exception {
    DrConfigTaskParams params = createPitrFailoverParams();
    PitrConfig pitrConfig = createTargetPitrConfig();

    // The safetime is 1s until the replication is paused, and 5s after that.
    long safetimeBeforePauseUs = 1_000_000L;
    long safetimeAfterPauseUs = 5_000_000L;
    AtomicBoolean replicationPaused = new AtomicBoolean(false);
    when(mockClient.setUniverseReplicationEnabled(anyString(), eq(false)))
        .thenAnswer(
            invocation -> {
              replicationPaused.set(true);
              return new SetUniverseReplicationEnabledResponse(0, "", null);
            });
    when(mockClient.getXClusterSafeTime())
        .thenAnswer(
            invocation ->
                safeTimeResponse(
                    namespace1Id,
                    replicationPaused.get() ? safetimeAfterPauseUs : safetimeBeforePauseUs));

    mockRestoreSnapshotSchedule(pitrConfig, safetimeAfterPauseUs);

    TaskInfo taskInfo = submitTask(params);
    assertNotNull(taskInfo);

    InOrder inOrder = inOrder(mockClient);
    inOrder.verify(mockClient).setUniverseReplicationEnabled(anyString(), eq(false));
    inOrder
        .verify(mockClient)
        .restoreSnapshotSchedule(
            pitrConfig.getUuid(), TimeUnit.MICROSECONDS.toMillis(safetimeAfterPauseUs));
    verify(mockClient, never())
        .restoreSnapshotSchedule(
            pitrConfig.getUuid(), TimeUnit.MICROSECONDS.toMillis(safetimeBeforePauseUs));

    List<TaskType> subtaskTypes =
        taskInfo.getSubTasks().stream()
            .sorted(Comparator.comparing(TaskInfo::getPosition))
            .map(TaskInfo::getTaskType)
            .collect(Collectors.toList());
    int pauseIdx = subtaskTypes.indexOf(TaskType.SetReplicationPaused);
    int fetchSafetimeIdx = subtaskTypes.indexOf(TaskType.FetchXClusterSafetime);
    int restoreIdx = subtaskTypes.indexOf(TaskType.RestoreSnapshotSchedule);
    assertTrue(
        "SetReplicationPaused must precede FetchXClusterSafetime",
        pauseIdx >= 0 && pauseIdx < fetchSafetimeIdx);
    assertTrue(
        "FetchXClusterSafetime must precede RestoreSnapshotSchedule",
        fetchSafetimeIdx < restoreIdx);
    // The restore subtask is saved before the safetime is fetched, and must be saved again with
    // the time it restored to.
    TaskInfo restoreSubTask =
        taskInfo.getSubTasks().stream()
            .filter(subTask -> subTask.getTaskType() == TaskType.RestoreSnapshotSchedule)
            .findFirst()
            .orElseThrow();
    assertEquals(
        TimeUnit.MICROSECONDS.toMillis(safetimeAfterPauseUs),
        restoreSubTask.getTaskParams().get("restoreTimeInMillis").asLong());
    assertEquals(taskInfo.getErrorMessage(), Success, taskInfo.getTaskState());
    assertUniversesUnlocked();
  }

  // A failover that cannot be done must fail before it pauses the replication.
  @Test
  public void testPitrFailover_MissingSafetimeFailsBeforePause() throws Exception {
    DrConfigTaskParams params = createPitrFailoverParams();
    createTargetPitrConfig();
    when(mockClient.getXClusterSafeTime())
        .thenReturn(new GetXClusterSafeTimeResponse(0, "", null, List.of()));

    TaskInfo taskInfo = submitTask(params);
    assertNotNull(taskInfo);
    assertEquals(Failure, taskInfo.getTaskState());
    assertTrue(taskInfo.getErrorMessage(), taskInfo.getErrorMessage().contains("No safetime"));
    verify(mockClient, never()).setUniverseReplicationEnabled(anyString(), anyBoolean());
    verify(mockClient, never()).restoreSnapshotSchedule(any(), anyLong());
    assertUniversesUnlocked();
  }

  // A pause RPC that follows one that timed out returns before the pollers stop, and the safetime
  // advances until they do. So the PITR path must restore to the safetime read after every stream
  // reports that it is paused.
  @Test
  public void testPitrFailover_WaitsForPollersToStopBeforeReadingSafetime() throws Exception {
    setTargetUniverseVersion(VERSION_WITH_REPLICATION_PAUSED_STATUS);
    DrConfigTaskParams params = createPitrFailoverParams();
    PitrConfig pitrConfig = createTargetPitrConfig();
    String replicationGroupName = params.getOldXClusterConfig().getReplicationGroupName();

    // The safetime is 1s until the replication is paused, 5s while a poller is still running,
    // and 7s after all of them have stopped.
    long safetimeBeforePauseUs = 1_000_000L;
    long safetimeBeforePollersStopUs = 5_000_000L;
    long safetimeAfterPollersStopUs = 7_000_000L;
    AtomicBoolean replicationPaused = new AtomicBoolean(false);
    AtomicBoolean pollersStopped = new AtomicBoolean(false);
    when(mockClient.setUniverseReplicationEnabled(anyString(), eq(false)))
        .thenAnswer(
            invocation -> {
              replicationPaused.set(true);
              return new SetUniverseReplicationEnabledResponse(0, "", null);
            });
    // The subtasks that delete the replication run after the pollers have stopped; as in the
    // other tests, they get a cluster config without the replication group.
    GetMasterClusterConfigResponse emptyClusterConfigResponse = mockClient.getMasterClusterConfig();
    when(mockClient.getMasterClusterConfig())
        .thenAnswer(
            invocation ->
                pollersStopped.get()
                    ? emptyClusterConfigResponse
                    : pausedClusterConfigResponse(replicationGroupName, "stream1", "stream2"));
    // stream1 is paused from the start. stream2 is first not reported, then has a healthy poller,
    // then has one poller that stopped and one that did not, and then is paused.
    List<List<ReplicationStatusPB>> replicationStatuses =
        List.of(
            List.of(replicationStatus("stream1", ReplicationErrorPb.REPLICATION_PAUSED)),
            List.of(
                replicationStatus("stream1", ReplicationErrorPb.REPLICATION_PAUSED),
                replicationStatus("stream2")),
            List.of(
                replicationStatus("stream1", ReplicationErrorPb.REPLICATION_PAUSED),
                replicationStatus(
                    "stream2",
                    ReplicationErrorPb.REPLICATION_PAUSED,
                    ReplicationErrorPb.REPLICATION_ERROR_UNINITIALIZED)),
            List.of(
                replicationStatus("stream1", ReplicationErrorPb.REPLICATION_PAUSED),
                replicationStatus("stream2", ReplicationErrorPb.REPLICATION_PAUSED)));
    AtomicInteger replicationStatusCalls = new AtomicInteger();
    when(mockClient.getReplicationStatus(replicationGroupName))
        .thenAnswer(
            invocation -> {
              int call = replicationStatusCalls.getAndIncrement();
              if (call == replicationStatuses.size() - 1) {
                pollersStopped.set(true);
              }
              return new GetReplicationStatusResponse(0, "", null, replicationStatuses.get(call));
            });
    when(mockClient.getXClusterSafeTime())
        .thenAnswer(
            invocation ->
                safeTimeResponse(
                    namespace1Id,
                    pollersStopped.get()
                        ? safetimeAfterPollersStopUs
                        : replicationPaused.get()
                            ? safetimeBeforePollersStopUs
                            : safetimeBeforePauseUs));
    mockRestoreSnapshotSchedule(pitrConfig, safetimeAfterPollersStopUs);

    TaskInfo taskInfo = submitTask(params);
    assertNotNull(taskInfo);
    assertEquals(taskInfo.getErrorMessage(), Success, taskInfo.getTaskState());

    assertEquals(replicationStatuses.size(), replicationStatusCalls.get());
    verify(mockClient)
        .restoreSnapshotSchedule(
            pitrConfig.getUuid(), TimeUnit.MICROSECONDS.toMillis(safetimeAfterPollersStopUs));
    verify(mockClient, never())
        .restoreSnapshotSchedule(
            pitrConfig.getUuid(), TimeUnit.MICROSECONDS.toMillis(safetimeBeforePollersStopUs));
    assertUniversesUnlocked();
  }

  // The safetime is not final while a poller is running, so the failover must fail, not restore.
  @Test
  public void testPitrFailover_FailsWhenPollersDoNotStop() throws Exception {
    setTargetUniverseVersion(VERSION_WITH_PAUSE_WITH_UNREACHABLE_SOURCE);
    RuntimeConfigEntry.upsert(
        targetUniverse,
        UniverseConfKeys.xclusterReplicationPausedWaitTimeout.getKey(),
        "2 seconds");
    DrConfigTaskParams params = createPitrFailoverParams();
    createTargetPitrConfig();
    String replicationGroupName = params.getOldXClusterConfig().getReplicationGroupName();

    when(mockClient.setUniverseReplicationEnabled(anyString(), eq(false)))
        .thenReturn(new SetUniverseReplicationEnabledResponse(0, "", null));
    when(mockClient.getMasterClusterConfig())
        .thenReturn(pausedClusterConfigResponse(replicationGroupName, "stream1", "stream2"));
    // The poller of stream2 keeps running.
    when(mockClient.getReplicationStatus(replicationGroupName))
        .thenReturn(
            new GetReplicationStatusResponse(
                0,
                "",
                null,
                List.of(
                    replicationStatus("stream1", ReplicationErrorPb.REPLICATION_PAUSED),
                    replicationStatus("stream2"))));
    when(mockClient.getXClusterSafeTime()).thenReturn(safeTimeResponse(namespace1Id, 1_000_000L));

    TaskInfo taskInfo = submitTask(params);
    assertNotNull(taskInfo);
    assertEquals(Failure, taskInfo.getTaskState());
    TaskInfo fetchSafetimeSubTask =
        taskInfo.getSubTasks().stream()
            .filter(subTask -> subTask.getTaskType() == TaskType.FetchXClusterSafetime)
            .findFirst()
            .orElseThrow();
    assertEquals(Failure, fetchSafetimeSubTask.getTaskState());
    assertTrue(
        fetchSafetimeSubTask.getErrorMessage(),
        fetchSafetimeSubTask.getErrorMessage().contains("The pollers of streams [stream2]"));
    // The safetime is read only to check that it exists, before the replication is paused.
    verify(mockClient).getXClusterSafeTime();
    verify(mockClient, never()).restoreSnapshotSchedule(any(), anyLong());
    assertUniversesUnlocked();
  }

  // On a YBDB version where a tablet can be left without a poller while the source universe is
  // unreachable, its stream never reports that it is paused. Failing would block every retry of
  // the failover, so it must wait for the timeout and then restore.
  @Test
  public void testPitrFailover_ContinuesWhenPollersDoNotStopOnVersionWithoutPauseFix()
      throws Exception {
    setTargetUniverseVersion(VERSION_WITH_REPLICATION_PAUSED_STATUS);
    RuntimeConfigEntry.upsert(
        targetUniverse,
        UniverseConfKeys.xclusterReplicationPausedWaitTimeout.getKey(),
        "2 seconds");
    DrConfigTaskParams params = createPitrFailoverParams();
    PitrConfig pitrConfig = createTargetPitrConfig();
    String replicationGroupName = params.getOldXClusterConfig().getReplicationGroupName();

    // The safetime is 1s until the replication is paused, and 5s after that.
    long safetimeBeforePauseUs = 1_000_000L;
    long safetimeAfterPauseUs = 5_000_000L;
    AtomicBoolean replicationPaused = new AtomicBoolean(false);
    AtomicBoolean safetimeFetchedAfterPause = new AtomicBoolean(false);
    when(mockClient.setUniverseReplicationEnabled(anyString(), eq(false)))
        .thenAnswer(
            invocation -> {
              replicationPaused.set(true);
              return new SetUniverseReplicationEnabledResponse(0, "", null);
            });
    // The subtasks that delete the replication run after the safetime is fetched; as in the other
    // tests, they get a cluster config without the replication group.
    GetMasterClusterConfigResponse emptyClusterConfigResponse = mockClient.getMasterClusterConfig();
    when(mockClient.getMasterClusterConfig())
        .thenAnswer(
            invocation ->
                safetimeFetchedAfterPause.get()
                    ? emptyClusterConfigResponse
                    : pausedClusterConfigResponse(replicationGroupName, "stream1", "stream2"));
    // The tablet of stream2 has no poller, so the master keeps the last status of the old one.
    when(mockClient.getReplicationStatus(replicationGroupName))
        .thenReturn(
            new GetReplicationStatusResponse(
                0,
                "",
                null,
                List.of(
                    replicationStatus("stream1", ReplicationErrorPb.REPLICATION_PAUSED),
                    replicationStatus(
                        "stream2", ReplicationErrorPb.REPLICATION_SOURCE_UNREACHABLE))));
    when(mockClient.getXClusterSafeTime())
        .thenAnswer(
            invocation -> {
              if (!replicationPaused.get()) {
                return safeTimeResponse(namespace1Id, safetimeBeforePauseUs);
              }
              safetimeFetchedAfterPause.set(true);
              return safeTimeResponse(namespace1Id, safetimeAfterPauseUs);
            });
    mockRestoreSnapshotSchedule(pitrConfig, safetimeAfterPauseUs);

    TaskInfo taskInfo = submitTask(params);
    assertNotNull(taskInfo);
    assertEquals(taskInfo.getErrorMessage(), Success, taskInfo.getTaskState());

    // It polls once a second until the timeout of two seconds.
    verify(mockClient, atLeast(2)).getReplicationStatus(replicationGroupName);
    InOrder inOrder = inOrder(mockClient);
    inOrder.verify(mockClient).setUniverseReplicationEnabled(anyString(), eq(false));
    inOrder.verify(mockClient, atLeast(2)).getReplicationStatus(replicationGroupName);
    inOrder
        .verify(mockClient)
        .restoreSnapshotSchedule(
            pitrConfig.getUuid(), TimeUnit.MICROSECONDS.toMillis(safetimeAfterPauseUs));
    assertUniversesUnlocked();
  }

  // Setting the timeout to zero is the way to fail over without waiting for the pollers.
  @Test
  public void testPitrFailover_ZeroTimeoutSkipsWaitingForPollers() throws Exception {
    setTargetUniverseVersion(VERSION_WITH_REPLICATION_PAUSED_STATUS);
    RuntimeConfigEntry.upsert(
        targetUniverse,
        UniverseConfKeys.xclusterReplicationPausedWaitTimeout.getKey(),
        "0 seconds");
    DrConfigTaskParams params = createPitrFailoverParams();
    PitrConfig pitrConfig = createTargetPitrConfig();

    long safetimeUs = 5_000_000L;
    when(mockClient.setUniverseReplicationEnabled(anyString(), eq(false)))
        .thenReturn(new SetUniverseReplicationEnabledResponse(0, "", null));
    when(mockClient.getXClusterSafeTime()).thenReturn(safeTimeResponse(namespace1Id, safetimeUs));
    mockRestoreSnapshotSchedule(pitrConfig, safetimeUs);

    TaskInfo taskInfo = submitTask(params);
    assertNotNull(taskInfo);
    assertEquals(taskInfo.getErrorMessage(), Success, taskInfo.getTaskState());
    verify(mockClient, never()).getReplicationStatus(anyString());
    verify(mockClient)
        .restoreSnapshotSchedule(pitrConfig.getUuid(), TimeUnit.MICROSECONDS.toMillis(safetimeUs));
    assertUniversesUnlocked();
  }
}
