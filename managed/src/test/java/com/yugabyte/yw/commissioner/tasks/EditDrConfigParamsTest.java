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
import static org.mockito.ArgumentMatchers.argThat;
import static org.mockito.Mockito.lenient;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.when;

import com.fasterxml.jackson.databind.JsonNode;
import com.google.protobuf.ByteString;
import com.yugabyte.yw.common.DrConfigStates.SourceUniverseState;
import com.yugabyte.yw.common.DrConfigStates.State;
import com.yugabyte.yw.common.DrConfigStates.TargetUniverseState;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.forms.CreatePitrConfigParams;
import com.yugabyte.yw.forms.DrConfigCreateForm.PitrParams;
import com.yugabyte.yw.forms.DrConfigTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.XClusterConfigCreateFormData.BootstrapParams.BootstrapBackupParams;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.CustomerTask.TargetType;
import com.yugabyte.yw.models.DrConfig;
import com.yugabyte.yw.models.PitrConfig;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.Users;
import com.yugabyte.yw.models.XClusterConfig;
import com.yugabyte.yw.models.XClusterConfig.XClusterConfigStatusType;
import com.yugabyte.yw.models.configs.CustomerConfig;
import com.yugabyte.yw.models.helpers.CloudSpecificInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import com.yugabyte.yw.models.helpers.TaskType;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.stream.Collectors;
import java.util.stream.Stream;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.junit.MockitoJUnitRunner;
import org.yb.CommonTypes.TableType;
import org.yb.CommonTypes.YQLDatabase;
import org.yb.client.CreateSnapshotScheduleResponse;
import org.yb.client.ListNamespacesResponse;
import org.yb.client.ListSnapshotSchedulesResponse;
import org.yb.client.ListSnapshotsResponse;
import org.yb.client.SnapshotInfo;
import org.yb.client.SnapshotScheduleInfo;
import org.yb.client.YBClientApi;
import org.yb.master.CatalogEntityInfo;
import org.yb.master.MasterTypes;
import play.libs.Json;

@RunWith(MockitoJUnitRunner.class)
public class EditDrConfigParamsTest extends CommissionerBaseTest {

  private static final String DB_NAME = "db1";
  private static final String USER_PITR_NAME = "user-pitr";
  private static final long OLD_RETENTION_SEC = 3600L;
  private static final long OLD_INTERVAL_SEC = 600L;
  private static final long NEW_RETENTION_SEC = 7200L;
  private static final long NEW_INTERVAL_SEC = 1200L;

  private Universe sourceUniverse;
  private Universe targetUniverse;
  private Users defaultUser;
  private DrConfig drConfig;
  private XClusterConfig xClusterConfig;
  // Makes the next create snapshot schedule rpc fail; it resets itself once it has failed one.
  private final AtomicBoolean failNextPitrCreation = new AtomicBoolean(false);

  @Before
  public void setUp() throws Exception {
    defaultCustomer = testCustomer("EditDrConfigParamsTest-customer");
    defaultUser = ModelFactory.testUser(defaultCustomer);

    JsonNode storageFormData =
        Json.parse(
            "{\"name\": \"Test\", \"configName\": \"Test\", \"type\": "
                + "\"STORAGE\", \"data\": {\"foo\": \"bar\"}}");
    UUID storageConfigUUID =
        CustomerConfig.createWithFormData(defaultCustomer.getUuid(), storageFormData)
            .getConfigUUID();

    sourceUniverse = createUniverse("source-universe", UUID.randomUUID());
    addNodeDetails(sourceUniverse, "1.1.1.1");
    targetUniverse = createUniverse("target-universe", UUID.randomUUID());
    addNodeDetails(targetUniverse, "2.2.2.2");

    String namespaceId = UUID.randomUUID().toString().replace("-", "");
    BootstrapBackupParams backupParams = new BootstrapBackupParams();
    backupParams.storageConfigUUID = storageConfigUUID;
    drConfig =
        DrConfig.create(
            "edit-params-test-dr",
            sourceUniverse.getUniverseUUID(),
            targetUniverse.getUniverseUUID(),
            backupParams,
            getPitrParams(OLD_RETENTION_SEC, OLD_INTERVAL_SEC),
            Set.of(namespaceId),
            false /* isAutomaticDdlMode */);
    xClusterConfig = drConfig.getActiveXClusterConfig();
    xClusterConfig.updateStatus(XClusterConfigStatusType.Running);
    setDrStates(
        State.Replicating, SourceUniverseState.ReplicatingData, TargetUniverseState.ReceivingData);

    YBClientApi mockClient = mock(YBClientApi.class);
    // An edit on a halted DR config does not contact the universes.
    lenient().when(mockYBClient.getUniverseClient(any())).thenReturn(mockClient);
    lenient().when(mockOperatorStatusUpdaterFactory.create()).thenReturn(mockOperatorStatusUpdater);

    ListNamespacesResponse listNamespacesResponse = mock(ListNamespacesResponse.class);
    when(listNamespacesResponse.getNamespacesList())
        .thenReturn(
            List.of(
                MasterTypes.NamespaceIdentifierPB.newBuilder()
                    .setDatabaseType(YQLDatabase.YQL_DATABASE_PGSQL)
                    .setId(ByteString.copyFromUtf8(namespaceId))
                    .setName(DB_NAME)
                    .build()));
    lenient().when(mockClient.getNamespacesList()).thenReturn(listNamespacesResponse);

    // A snapshot schedule is created with a new uuid, and it has a complete snapshot right away.
    SnapshotInfo snapshotInfo =
        new SnapshotInfo(
            UUID.randomUUID(), 0L, 0L, CatalogEntityInfo.SysSnapshotEntryPB.State.COMPLETE);
    lenient()
        .when(
            mockClient.createSnapshotSchedule(
                any(), anyString(), anyString(), anyLong(), anyLong()))
        .thenAnswer(
            invocation -> {
              CreateSnapshotScheduleResponse response = mock(CreateSnapshotScheduleResponse.class);
              lenient().when(response.hasError()).thenReturn(failNextPitrCreation.getAndSet(false));
              lenient().when(response.getSnapshotScheduleUUID()).thenReturn(UUID.randomUUID());
              return response;
            });
    lenient()
        .when(mockClient.listSnapshotSchedules(any()))
        .thenAnswer(
            invocation -> {
              UUID scheduleUuid = invocation.getArgument(0);
              ListSnapshotSchedulesResponse response = mock(ListSnapshotSchedulesResponse.class);
              lenient()
                  .when(response.getSnapshotScheduleInfoList())
                  .thenReturn(
                      scheduleUuid == null
                          ? List.of()
                          : List.of(
                              new SnapshotScheduleInfo(
                                  scheduleUuid,
                                  0L,
                                  0L,
                                  List.of(snapshotInfo),
                                  null,
                                  null,
                                  YQLDatabase.YQL_DATABASE_PGSQL)));
              return response;
            });
    ListSnapshotsResponse listSnapshotsResponse = mock(ListSnapshotsResponse.class);
    lenient().when(listSnapshotsResponse.getSnapshotInfoList()).thenReturn(List.of(snapshotInfo));
    lenient().when(mockClient.listSnapshots(any(), anyBoolean())).thenReturn(listSnapshotsResponse);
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

  private void setDrStates(
      State drConfigState,
      SourceUniverseState sourceUniverseState,
      TargetUniverseState targetUniverseState) {
    DrConfig found = DrConfig.getOrBadRequest(drConfig.getUuid());
    found.setState(drConfigState);
    found.update();
    XClusterConfig foundXClusterConfig = XClusterConfig.getOrBadRequest(xClusterConfig.getUuid());
    foundXClusterConfig.setSourceUniverseState(sourceUniverseState);
    foundXClusterConfig.setTargetUniverseState(targetUniverseState);
    foundXClusterConfig.update();
  }

  private void assertStates(
      State drConfigState,
      XClusterConfigStatusType xClusterConfigStatus,
      SourceUniverseState sourceUniverseState,
      TargetUniverseState targetUniverseState) {
    assertEquals(drConfigState, DrConfig.getOrBadRequest(drConfig.getUuid()).getState());
    XClusterConfig found = XClusterConfig.getOrBadRequest(xClusterConfig.getUuid());
    assertEquals(xClusterConfigStatus, found.getStatus());
    assertEquals(sourceUniverseState, found.getSourceUniverseState());
    assertEquals(targetUniverseState, found.getTargetUniverseState());
  }

  private static PitrParams getPitrParams(long retentionPeriodSec, long snapshotIntervalSec) {
    PitrParams pitrParams = new PitrParams();
    pitrParams.retentionPeriodSec = retentionPeriodSec;
    pitrParams.snapshotIntervalSec = snapshotIntervalSec;
    return pitrParams;
  }

  /** Creates a PITR config with the old parameters and attaches it to the xCluster config. */
  private PitrConfig addPitrConfig(Universe universe, boolean createdForDr) {
    PitrConfig pitrConfig = createPitrConfig(universe, createdForDr);
    xClusterConfig.addPitrConfig(pitrConfig);
    return pitrConfig;
  }

  /** Creates a PITR config with the old parameters, attached to no xCluster config. */
  private PitrConfig createPitrConfig(Universe universe, boolean createdForDr) {
    CreatePitrConfigParams params = new CreatePitrConfigParams();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.customerUUID = defaultCustomer.getUuid();
    params.keyspaceName = DB_NAME;
    params.tableType = TableType.PGSQL_TABLE_TYPE;
    params.retentionPeriodInSeconds = OLD_RETENTION_SEC;
    params.intervalInSeconds = OLD_INTERVAL_SEC;
    params.createdForDr = createdForDr;
    // A PITR config that the user creates has a name, by which the user refers to it.
    params.name = createdForDr ? null : USER_PITR_NAME;
    return PitrConfig.create(UUID.randomUUID(), params);
  }

  private TaskInfo editPitrParams() {
    DrConfigTaskParams taskParams =
        new DrConfigTaskParams(
            DrConfig.getOrBadRequest(drConfig.getUuid()),
            null /* bootstrapParams */,
            getPitrParams(NEW_RETENTION_SEC, NEW_INTERVAL_SEC),
            null /* webhookUrls */);
    try {
      UUID taskUUID = commissioner.submit(TaskType.EditDrConfigParams, taskParams);
      TestUtils.setFakeHttpContext(defaultUser);
      CustomerTask.create(
          defaultCustomer,
          sourceUniverse.getUniverseUUID(),
          taskUUID,
          TargetType.DrConfig,
          CustomerTask.TaskType.Edit,
          drConfig.getName());
      return waitForTask(taskUUID);
    } catch (InterruptedException e) {
      assertNull(e.getMessage());
    }
    return null;
  }

  private Map<UUID, PitrConfig> getPitrConfigByUniverseUuid() {
    return XClusterConfig.getOrBadRequest(xClusterConfig.getUuid()).getPitrConfigs().stream()
        .collect(
            Collectors.toMap(
                pitrConfig -> pitrConfig.getUniverse().getUniverseUUID(),
                pitrConfig -> pitrConfig));
  }

  private boolean isPitrConfigExternallyOwned(Universe universe) {
    return XClusterConfig.getOrBadRequest(xClusterConfig.getUuid())
        .isPitrConfigExternallyOwned(universe.getUniverseUUID(), DB_NAME);
  }

  private void assertPitrConfig(PitrConfig pitrConfig, boolean createdForDr) {
    assertNotNull(pitrConfig);
    assertEquals(NEW_RETENTION_SEC, pitrConfig.getRetentionPeriod());
    assertEquals(NEW_INTERVAL_SEC, pitrConfig.getScheduleInterval());
    assertEquals(createdForDr, pitrConfig.isCreatedForDr());
    // A PITR config that replaces one that was not created for DR must be found by the same name.
    assertEquals(createdForDr ? null : USER_PITR_NAME, pitrConfig.getName());
  }

  private void assertDrConfigPitrParams(long retentionPeriodSec, long snapshotIntervalSec) {
    DrConfig found = DrConfig.getOrBadRequest(drConfig.getUuid());
    assertEquals(Long.valueOf(retentionPeriodSec), found.getPitrRetentionPeriodSec());
    assertEquals(Long.valueOf(snapshotIntervalSec), found.getPitrSnapshotIntervalSec());
  }

  // A PITR config that the user had before DR and that DR reused must not become owned by DR when
  // it is recreated with the new parameters; otherwise it would be deleted with the DR config.
  @Test
  public void testEditPitrParamsKeepsOwnership() {
    PitrConfig oldSourcePitr = addPitrConfig(sourceUniverse, true /* createdForDr */);
    PitrConfig oldTargetPitr = addPitrConfig(targetUniverse, false /* createdForDr */);

    TaskInfo taskInfo = editPitrParams();
    assertNotNull(taskInfo);
    assertEquals(Success, taskInfo.getTaskState());

    assertFalse(PitrConfig.maybeGet(oldSourcePitr.getUuid()).isPresent());
    assertFalse(PitrConfig.maybeGet(oldTargetPitr.getUuid()).isPresent());
    Map<UUID, PitrConfig> pitrConfigs = getPitrConfigByUniverseUuid();
    assertEquals(2, pitrConfigs.size());
    assertPitrConfig(pitrConfigs.get(sourceUniverse.getUniverseUUID()), true /* createdForDr */);
    assertPitrConfig(pitrConfigs.get(targetUniverse.getUniverseUUID()), false /* createdForDr */);
    assertDrConfigPitrParams(NEW_RETENTION_SEC, NEW_INTERVAL_SEC);
    assertStates(
        State.Replicating,
        XClusterConfigStatusType.Running,
        SourceUniverseState.ReplicatingData,
        TargetUniverseState.ReceivingData);
    assertFalse(isPitrConfigExternallyOwned(sourceUniverse));
    assertFalse(isPitrConfigExternallyOwned(targetUniverse));
  }

  // The record that carries the ownership of a PITR config from its deletion to its recreation
  // must not outlive the recreation: when that PITR config is gone later and DR has to create one
  // for the database, it is created for DR and must be deleted with the DR config.
  @Test
  public void testPitrCreatedAfterRecreatedPitrIsGoneIsOwnedByDr() {
    addPitrConfig(sourceUniverse, true /* createdForDr */);
    addPitrConfig(targetUniverse, false /* createdForDr */);

    TaskInfo taskInfo = editPitrParams();
    assertNotNull(taskInfo);
    assertEquals(Success, taskInfo.getTaskState());
    PitrConfig recreatedTargetPitr =
        getPitrConfigByUniverseUuid().get(targetUniverse.getUniverseUUID());
    assertPitrConfig(recreatedTargetPitr, false /* createdForDr */);

    recreatedTargetPitr.delete();
    taskInfo = editPitrParams();
    assertNotNull(taskInfo);
    assertEquals(Success, taskInfo.getTaskState());
    Map<UUID, PitrConfig> pitrConfigs = getPitrConfigByUniverseUuid();
    assertEquals(2, pitrConfigs.size());
    assertPitrConfig(pitrConfigs.get(targetUniverse.getUniverseUUID()), true /* createdForDr */);
  }

  // When the edit fails after deleting a PITR config and before recreating it, running the edit
  // again must recreate it, with its ownership, although it is not there to be found anymore.
  @Test
  public void testEditPitrParamsAgainAfterFailureRecreatesDeletedPitr() {
    addPitrConfig(sourceUniverse, true /* createdForDr */);
    addPitrConfig(targetUniverse, false /* createdForDr */);

    failNextPitrCreation.set(true);
    TaskInfo taskInfo = editPitrParams();
    assertNotNull(taskInfo);
    assertEquals(Failure, taskInfo.getTaskState());
    // One PITR config is deleted and not recreated, and the other one is not updated yet.
    assertEquals(1, getPitrConfigByUniverseUuid().size());
    // The DR config must not claim the parameters that were not applied, which also keeps the
    // same edit from being rejected as a no-op.
    assertDrConfigPitrParams(OLD_RETENTION_SEC, OLD_INTERVAL_SEC);
    // The replication is not affected, so the failed edit must not make it look failed.
    assertStates(
        State.Replicating,
        XClusterConfigStatusType.Running,
        SourceUniverseState.ReplicatingData,
        TargetUniverseState.ReceivingData);
    // Only the ownership of the deleted PITR config that was not created for DR is recorded.
    assertTrue(isPitrConfigExternallyOwned(targetUniverse));
    assertFalse(isPitrConfigExternallyOwned(sourceUniverse));

    taskInfo = editPitrParams();
    assertNotNull(taskInfo);
    assertEquals(Success, taskInfo.getTaskState());
    Map<UUID, PitrConfig> pitrConfigs = getPitrConfigByUniverseUuid();
    assertEquals(2, pitrConfigs.size());
    assertPitrConfig(pitrConfigs.get(sourceUniverse.getUniverseUUID()), true /* createdForDr */);
    assertPitrConfig(pitrConfigs.get(targetUniverse.getUniverseUUID()), false /* createdForDr */);
    assertDrConfigPitrParams(NEW_RETENTION_SEC, NEW_INTERVAL_SEC);
    assertFalse(isPitrConfigExternallyOwned(targetUniverse));
    assertStates(
        State.Replicating,
        XClusterConfigStatusType.Running,
        SourceUniverseState.ReplicatingData,
        TargetUniverseState.ReceivingData);
  }

  // A DR config that has lost a PITR config is repaired by editing its PITR parameters.
  @Test
  public void testEditPitrParamsCreatesMissingPitr() {
    addPitrConfig(sourceUniverse, true /* createdForDr */);

    TaskInfo taskInfo = editPitrParams();
    assertNotNull(taskInfo);
    assertEquals(Success, taskInfo.getTaskState());
    Map<UUID, PitrConfig> pitrConfigs = getPitrConfigByUniverseUuid();
    assertEquals(2, pitrConfigs.size());
    assertPitrConfig(pitrConfigs.get(sourceUniverse.getUniverseUUID()), true /* createdForDr */);
    assertPitrConfig(pitrConfigs.get(targetUniverse.getUniverseUUID()), true /* createdForDr */);
    assertTrue(taskInfo.getSubTasks().stream().allMatch(ti -> ti.getTaskState() == Success));
  }

  // Replication stays paused during and after the edit, so the DR config must not be shown as
  // replicating.
  @Test
  public void testEditPitrParamsKeepsDrConfigPaused() {
    addPitrConfig(sourceUniverse, true /* createdForDr */);
    addPitrConfig(targetUniverse, true /* createdForDr */);
    XClusterConfig.getOrBadRequest(xClusterConfig.getUuid()).updatePaused(true);
    setDrStates(
        State.Paused, SourceUniverseState.ReplicationPaused, TargetUniverseState.ReplicationPaused);

    TaskInfo taskInfo = editPitrParams();
    assertNotNull(taskInfo);
    assertEquals(Success, taskInfo.getTaskState());

    assertDrConfigPitrParams(NEW_RETENTION_SEC, NEW_INTERVAL_SEC);
    assertStates(
        State.Paused,
        XClusterConfigStatusType.Running,
        SourceUniverseState.ReplicationPaused,
        TargetUniverseState.ReplicationPaused);
    assertTrue(XClusterConfig.getOrBadRequest(xClusterConfig.getUuid()).isPaused());
  }

  /**
   * Puts the DR config in the state a failover leaves it in: halted, with an xCluster config in the
   * opposite direction that is not set up yet, and with the PITR configs of both universes attached
   * to no xCluster config. The target of that xCluster config is the old primary, which is down.
   *
   * @return The PITR configs by the uuid of their universe
   */
  private Map<UUID, PitrConfig> haltDrConfig() {
    Map<UUID, PitrConfig> pitrConfigs =
        Stream.of(sourceUniverse, targetUniverse)
            .collect(
                Collectors.toMap(
                    Universe::getUniverseUUID,
                    universe -> createPitrConfig(universe, true /* createdForDr */)));
    XClusterConfig.getOrBadRequest(xClusterConfig.getUuid())
        .updateStatus(XClusterConfigStatusType.Initialized);
    setDrStates(State.Halted, SourceUniverseState.Unconfigured, TargetUniverseState.DrFailed);
    lenient()
        .when(mockYBClient.getUniverseClient(argThat(this::isTargetUniverse)))
        .thenThrow(new RuntimeException("The universe is down"));
    return pitrConfigs;
  }

  private boolean isTargetUniverse(Universe universe) {
    return universe != null && universe.getUniverseUUID().equals(targetUniverse.getUniverseUUID());
  }

  private void assertPitrConfigsUntouched(Map<UUID, PitrConfig> pitrConfigs) {
    assertTrue(getPitrConfigByUniverseUuid().isEmpty());
    for (PitrConfig pitrConfig : pitrConfigs.values()) {
      PitrConfig found = PitrConfig.maybeGet(pitrConfig.getUuid()).orElse(null);
      assertNotNull(found);
      assertEquals(OLD_RETENTION_SEC, found.getRetentionPeriod());
      assertEquals(OLD_INTERVAL_SEC, found.getScheduleInterval());
    }
  }

  // After a failover there is no replication until the DR config is repaired, and the old primary
  // may be down. So the edit only stores the parameters, which the restart that repairs the DR
  // config applies, and leaves the DR config halted and its xCluster config not set up.
  @Test
  public void testEditPitrParamsOnHaltedDrConfigOnlyStoresParams() {
    Map<UUID, PitrConfig> pitrConfigs = haltDrConfig();

    TaskInfo taskInfo = editPitrParams();
    assertNotNull(taskInfo);
    assertEquals(Success, taskInfo.getTaskState());

    assertDrConfigPitrParams(NEW_RETENTION_SEC, NEW_INTERVAL_SEC);
    assertPitrConfigsUntouched(pitrConfigs);
    assertStates(
        State.Halted,
        XClusterConfigStatusType.Initialized,
        SourceUniverseState.Unconfigured,
        TargetUniverseState.DrFailed);
  }

  // An xCluster config is failed when the task that sets up its replication failed, for example a
  // restart to repair a halted DR config. The edit is not accepted then, and if it runs anyway, it
  // must not hide that failure.
  @Test
  public void testEditPitrParamsKeepsXClusterConfigFailed() {
    Map<UUID, PitrConfig> pitrConfigs = haltDrConfig();
    XClusterConfig.getOrBadRequest(xClusterConfig.getUuid())
        .updateStatus(XClusterConfigStatusType.Failed);

    TaskInfo taskInfo = editPitrParams();
    assertNotNull(taskInfo);
    assertEquals(Success, taskInfo.getTaskState());

    assertDrConfigPitrParams(NEW_RETENTION_SEC, NEW_INTERVAL_SEC);
    assertPitrConfigsUntouched(pitrConfigs);
    assertStates(
        State.Halted,
        XClusterConfigStatusType.Failed,
        SourceUniverseState.Unconfigured,
        TargetUniverseState.DrFailed);
  }
}
