// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.upgrade;

import static com.yugabyte.yw.models.TaskInfo.State.Failure;
import static com.yugabyte.yw.models.TaskInfo.State.Success;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertTrue;
import static org.junit.Assert.fail;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyBoolean;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.doThrow;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.google.common.net.HostAndPort;
import com.yugabyte.yw.commissioner.tasks.subtasks.RunYsqlUpgrade;
import com.yugabyte.yw.common.TestHelper;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.config.CustomerConfKeys;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.forms.FinalizeUpgradeParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.TaskType;
import java.util.Comparator;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import java.util.stream.Collectors;
import junitparams.JUnitParamsRunner;
import org.junit.Before;
import org.junit.Rule;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.InjectMocks;
import org.mockito.junit.MockitoJUnit;
import org.mockito.junit.MockitoRule;
import org.yb.WireProtocol.AppStatusPB.ErrorCode;
import org.yb.client.GetYsqlMajorCatalogUpgradeStateResponse;
import org.yb.client.IsInitDbDoneResponse;
import org.yb.client.PromoteAutoFlagsResponse;
import org.yb.client.UpgradeYsqlResponse;
import org.yb.master.MasterAdminOuterClass.YsqlMajorCatalogUpgradeState;
import org.yb.master.MasterClusterOuterClass.PromoteAutoFlagsResponsePB;

@RunWith(JUnitParamsRunner.class)
public class FinalizeUpgradeTest extends UpgradeTaskTest {

  @Rule public MockitoRule rule = MockitoJUnit.rule();

  @InjectMocks private FinalizeUpgrade finalizeUpgrade;

  @Before
  public void setup() {
    finalizeUpgrade.setTaskUUID(UUID.randomUUID());
    try {
      UpgradeYsqlResponse mockUpgradeYsqlResponse = new UpgradeYsqlResponse(1000, "", null);
      when(mockYBClient.getClientWithConfig(any())).thenReturn(mockClient);
      when(mockClient.upgradeYsql(any(HostAndPort.class), anyBoolean()))
          .thenReturn(mockUpgradeYsqlResponse);
      IsInitDbDoneResponse mockIsInitDbDoneResponse =
          new IsInitDbDoneResponse(1000, "", true, true, null, null);
      when(mockClient.getIsInitDbDone()).thenReturn(mockIsInitDbDoneResponse);
      when(mockClient.promoteAutoFlags(anyString(), anyBoolean(), anyBoolean()))
          .thenReturn(
              new PromoteAutoFlagsResponse(
                  0, "uuid", PromoteAutoFlagsResponsePB.getDefaultInstance()));
      when(mockGFlagsValidation.ysqlMajorVersionUpgrade(anyString(), anyString()))
          .thenReturn(false);
    } catch (Exception ignored) {
      fail();
    }

    factory
        .forUniverse(defaultUniverse)
        .setValue(RunYsqlUpgrade.USE_SINGLE_CONNECTION_PARAM, "true");
    factory
        .forUniverse(defaultUniverse)
        .setValue(UniverseConfKeys.autoFlagUpdateSleepTimeInMilliSeconds.getKey(), "0ms");
    UniverseDefinitionTaskParams.PrevYBSoftwareConfig ybSoftwareConfig =
        new UniverseDefinitionTaskParams.PrevYBSoftwareConfig();
    ybSoftwareConfig.setAutoFlagConfigVersion(1);
    ybSoftwareConfig.setSoftwareVersion("2.21.0.0-b1");
    TestHelper.updateUniversePrevSoftwareConfig(defaultUniverse, ybSoftwareConfig);
    TestHelper.updateUniverseIsRollbackAllowed(defaultUniverse, true);
    TestHelper.updateUniverseVersion(defaultUniverse, "2.21.0.0-b2");
    TestHelper.updateUniverseSoftwareUpgradeState(
        defaultUniverse, UniverseDefinitionTaskParams.SoftwareUpgradeState.PreFinalize);
  }

  private TaskInfo submitTask(FinalizeUpgradeParams requestParams) {
    return submitTask(requestParams, TaskType.FinalizeUpgrade, commissioner);
  }

  @Test
  public void testFinalizeWithUpgradeSystemCatalog() throws Exception {
    FinalizeUpgradeParams params = new FinalizeUpgradeParams();
    params.setUniverseUUID(defaultUniverse.getUniverseUUID());
    params.upgradeSystemCatalog = true;
    TaskInfo taskInfo = submitTask(params);
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertEquals(9, subTasks.size());
    int position = 0;
    assertTaskType(subTasksByPosition.get(position++), TaskType.UpdateConsistencyCheck);
    assertTaskType(subTasksByPosition.get(position++), TaskType.FreezeUniverse);
    assertTaskType(subTasksByPosition.get(position++), TaskType.SaveSoftwareUpgradeProgress);
    assertTaskType(subTasksByPosition.get(position++), TaskType.UpdateUniverseState);
    assertTaskType(subTasksByPosition.get(position++), TaskType.PromoteAutoFlags);
    assertTaskType(subTasksByPosition.get(position++), TaskType.RunYsqlUpgrade);
    assertTaskType(subTasksByPosition.get(position++), TaskType.EnablePitrConfig);
    assertTaskType(subTasksByPosition.get(position++), TaskType.UpdateUniverseState);
    assertTaskType(subTasksByPosition.get(position++), TaskType.UniverseUpdateSucceeded);
    assertEquals(100.0, taskInfo.getPercentCompleted(), 0);
    assertEquals(Success, taskInfo.getTaskState());
    defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    assertFalse(defaultUniverse.getUniverseDetails().isSoftwareRollbackAllowed);
    assertNull(defaultUniverse.getUniverseDetails().prevYBSoftwareConfig);
    assertEquals(
        UniverseDefinitionTaskParams.SoftwareUpgradeState.Ready,
        defaultUniverse.getUniverseDetails().softwareUpgradeState);
  }

  @Test
  public void testFinalizeWithNoSystemCatalog() {
    FinalizeUpgradeParams params = new FinalizeUpgradeParams();
    params.setUniverseUUID(defaultUniverse.getUniverseUUID());
    params.upgradeSystemCatalog = false;
    TaskInfo taskInfo = submitTask(params);
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertEquals(8, subTasks.size());
    int position = 0;
    assertTaskType(subTasksByPosition.get(position++), TaskType.UpdateConsistencyCheck);
    assertTaskType(subTasksByPosition.get(position++), TaskType.FreezeUniverse);
    assertTaskType(subTasksByPosition.get(position++), TaskType.SaveSoftwareUpgradeProgress);
    assertTaskType(subTasksByPosition.get(position++), TaskType.UpdateUniverseState);
    assertTaskType(subTasksByPosition.get(position++), TaskType.PromoteAutoFlags);
    assertTaskType(subTasksByPosition.get(position++), TaskType.EnablePitrConfig);
    assertTaskType(subTasksByPosition.get(position++), TaskType.UpdateUniverseState);
    assertTaskType(subTasksByPosition.get(position++), TaskType.UniverseUpdateSucceeded);
    assertEquals(100.0, taskInfo.getPercentCompleted(), 0);
    assertEquals(Success, taskInfo.getTaskState());
    defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    assertFalse(defaultUniverse.getUniverseDetails().isSoftwareRollbackAllowed);
    assertNull(defaultUniverse.getUniverseDetails().prevYBSoftwareConfig);
    assertEquals(
        UniverseDefinitionTaskParams.SoftwareUpgradeState.Ready,
        defaultUniverse.getUniverseDetails().softwareUpgradeState);
  }

  @Test
  public void testFinalizeYsqlMajorUpgrade() throws Exception {
    when(mockSoftwareUpgradeHelper.isYsqlMajorVersionUpgradeRequired(any(), any(), any()))
        .thenReturn(true);
    when(mockSoftwareUpgradeHelper.isSuperUserRequiredForCatalogUpgrade(any(), any(), any()))
        .thenReturn(true);
    when(mockClient.getYsqlMajorCatalogUpgradeState())
        .thenReturn(
            new GetYsqlMajorCatalogUpgradeStateResponse(
                0L, null, null, YsqlMajorCatalogUpgradeState.YSQL_MAJOR_CATALOG_UPGRADE_DONE));
    FinalizeUpgradeParams params = new FinalizeUpgradeParams();
    params.setUniverseUUID(defaultUniverse.getUniverseUUID());
    params.upgradeSystemCatalog = true;
    TaskInfo taskInfo = submitTask(params);
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertEquals(11, subTasks.size());
    int position = 0;
    assertTaskType(subTasksByPosition.get(position++), TaskType.UpdateConsistencyCheck);
    assertTaskType(subTasksByPosition.get(position++), TaskType.FreezeUniverse);
    assertTaskType(subTasksByPosition.get(position++), TaskType.SaveSoftwareUpgradeProgress);
    assertTaskType(subTasksByPosition.get(position++), TaskType.UpdateUniverseState);
    assertTaskType(subTasksByPosition.get(position++), TaskType.FinalizeYsqlMajorCatalogUpgrade);
    assertTaskType(subTasksByPosition.get(position++), TaskType.PromoteAutoFlags);
    assertTaskType(subTasksByPosition.get(position++), TaskType.RunYsqlUpgrade);
    assertTaskType(subTasksByPosition.get(position++), TaskType.ManageCatalogUpgradeSuperUser);
    assertTaskType(subTasksByPosition.get(position++), TaskType.EnablePitrConfig);
    assertTaskType(subTasksByPosition.get(position++), TaskType.UpdateUniverseState);
    assertTaskType(subTasksByPosition.get(position++), TaskType.UniverseUpdateSucceeded);
    assertEquals(100.0, taskInfo.getPercentCompleted(), 0);
    assertEquals(Success, taskInfo.getTaskState());
    defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    assertFalse(defaultUniverse.getUniverseDetails().isSoftwareRollbackAllowed);
    assertNull(defaultUniverse.getUniverseDetails().prevYBSoftwareConfig);
    assertEquals(
        UniverseDefinitionTaskParams.SoftwareUpgradeState.Ready,
        defaultUniverse.getUniverseDetails().softwareUpgradeState);
  }

  @Test
  public void testFinalizeYsqlMajorUpgradeDeletesServerFileRolesOnCloud() throws Exception {
    factory.forCustomer(defaultCustomer).setValue(CustomerConfKeys.cloudEnabled.getKey(), "true");
    when(mockSoftwareUpgradeHelper.isYsqlMajorVersionUpgradeRequired(any(), any(), any()))
        .thenReturn(true);
    when(mockSoftwareUpgradeHelper.isSuperUserRequiredForCatalogUpgrade(any(), any(), any()))
        .thenReturn(true);
    when(mockClient.getYsqlMajorCatalogUpgradeState())
        .thenReturn(
            new GetYsqlMajorCatalogUpgradeStateResponse(
                0L, null, null, YsqlMajorCatalogUpgradeState.YSQL_MAJOR_CATALOG_UPGRADE_DONE));
    FinalizeUpgradeParams params = new FinalizeUpgradeParams();
    params.setUniverseUUID(defaultUniverse.getUniverseUUID());
    params.upgradeSystemCatalog = true;
    TaskInfo taskInfo = submitTask(params);
    assertEquals(Success, taskInfo.getTaskState());
    List<TaskType> taskTypes = subTaskTypesInOrder(taskInfo);
    int deleteRoles = taskTypes.indexOf(TaskType.DeleteServerFileRoles);
    // The catalog accepts changes only once the major upgrade is finalized.
    assertTrue(deleteRoles > taskTypes.indexOf(TaskType.FinalizeYsqlMajorCatalogUpgrade));
    assertTrue(deleteRoles > taskTypes.indexOf(TaskType.PromoteAutoFlags));
    assertTrue(deleteRoles < taskTypes.indexOf(TaskType.ManageCatalogUpgradeSuperUser));
    verify(mockYsqlQueryExecutor).deleteServerFileRoles(any(), eq("template1"));
  }

  @Test
  public void testFinalizeFailsWhenServerFileRolesDeletionFails() throws Exception {
    factory.forCustomer(defaultCustomer).setValue(CustomerConfKeys.cloudEnabled.getKey(), "true");
    when(mockSoftwareUpgradeHelper.isYsqlMajorVersionUpgradeRequired(any(), any(), any()))
        .thenReturn(true);
    when(mockClient.getYsqlMajorCatalogUpgradeState())
        .thenReturn(
            new GetYsqlMajorCatalogUpgradeStateResponse(
                0L, null, null, YsqlMajorCatalogUpgradeState.YSQL_MAJOR_CATALOG_UPGRADE_DONE));
    doThrow(new RuntimeException("ysqlsh failed"))
        .when(mockYsqlQueryExecutor)
        .deleteServerFileRoles(any(), any());
    FinalizeUpgradeParams params = new FinalizeUpgradeParams();
    params.setUniverseUUID(defaultUniverse.getUniverseUUID());
    params.upgradeSystemCatalog = true;
    TaskInfo taskInfo = submitTask(params);
    assertEquals(Failure, taskInfo.getTaskState());
    defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    assertEquals(
        UniverseDefinitionTaskParams.SoftwareUpgradeState.FinalizeFailed,
        defaultUniverse.getUniverseDetails().softwareUpgradeState);
  }

  @Test
  public void testFinalizeWithoutYsqlMajorUpgradeKeepsServerFileRolesOnCloud() throws Exception {
    factory.forCustomer(defaultCustomer).setValue(CustomerConfKeys.cloudEnabled.getKey(), "true");
    FinalizeUpgradeParams params = new FinalizeUpgradeParams();
    params.setUniverseUUID(defaultUniverse.getUniverseUUID());
    params.upgradeSystemCatalog = true;
    TaskInfo taskInfo = submitTask(params);
    assertEquals(Success, taskInfo.getTaskState());
    assertFalse(subTaskTypesInOrder(taskInfo).contains(TaskType.DeleteServerFileRoles));
    verify(mockYsqlQueryExecutor, never()).deleteServerFileRoles(any(), any());
  }

  private List<TaskType> subTaskTypesInOrder(TaskInfo taskInfo) {
    return taskInfo.getSubTasks().stream()
        .sorted(Comparator.comparing(TaskInfo::getPosition))
        .map(TaskInfo::getTaskType)
        .collect(Collectors.toList());
  }

  @Test
  public void testFinalizeFailsWhenMasterRefusesAutoFlagPromotion() throws Exception {
    when(mockClient.promoteAutoFlags(anyString(), anyBoolean(), anyBoolean()))
        .thenReturn(
            promoteAutoFlagsErrorResponse(ErrorCode.ILLEGAL_STATE, TSERVERS_NOT_UPGRADED_MESSAGE));
    FinalizeUpgradeParams params = new FinalizeUpgradeParams();
    params.setUniverseUUID(defaultUniverse.getUniverseUUID());
    params.upgradeSystemCatalog = false;
    TaskInfo taskInfo = submitTask(params);

    assertEquals(Failure, taskInfo.getTaskState());
    assertTrue(
        taskInfo.getSubTasks().stream()
            .anyMatch(
                task ->
                    task.getTaskType() == TaskType.PromoteAutoFlags
                        && task.getTaskState() == Failure));
    defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    assertEquals(
        UniverseDefinitionTaskParams.SoftwareUpgradeState.FinalizeFailed,
        defaultUniverse.getUniverseDetails().softwareUpgradeState);
  }

  @Test
  public void testFinalizeYsqlMajorUpgradeWithStaleUniverseVersion() throws Exception {
    // PLAT-23182: older builds could leave PreFinalize with the old version still in the user
    // intent. Finalize has to take the upgrade's target from prevYBSoftwareConfig instead.
    UniverseDefinitionTaskParams.PrevYBSoftwareConfig ybSoftwareConfig =
        new UniverseDefinitionTaskParams.PrevYBSoftwareConfig();
    ybSoftwareConfig.setAutoFlagConfigVersion(1);
    ybSoftwareConfig.setSoftwareVersion("2.21.0.0-b1");
    ybSoftwareConfig.setTargetUpgradeSoftwareVersion("2.21.0.0-b2");
    TestHelper.updateUniversePrevSoftwareConfig(defaultUniverse, ybSoftwareConfig);
    TestHelper.updateUniverseVersion(defaultUniverse, "2.21.0.0-b1");
    when(mockSoftwareUpgradeHelper.isYsqlMajorVersionUpgradeRequired(
            any(), eq("2.21.0.0-b1"), eq("2.21.0.0-b2")))
        .thenReturn(true);
    when(mockClient.getYsqlMajorCatalogUpgradeState())
        .thenReturn(
            new GetYsqlMajorCatalogUpgradeStateResponse(
                0L, null, null, YsqlMajorCatalogUpgradeState.YSQL_MAJOR_CATALOG_UPGRADE_DONE));
    FinalizeUpgradeParams params = new FinalizeUpgradeParams();
    params.setUniverseUUID(defaultUniverse.getUniverseUUID());
    TaskInfo taskInfo = submitTask(params);

    assertEquals(Success, taskInfo.getTaskState());
    assertTrue(
        taskInfo.getSubTasks().stream()
            .anyMatch(t -> t.getTaskType() == TaskType.FinalizeYsqlMajorCatalogUpgrade));
    // The target is recorded, since finalize clears prevYBSoftwareConfig, its only other record.
    UniverseDefinitionTaskParams details =
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getUniverseDetails();
    assertEquals(
        UniverseDefinitionTaskParams.SoftwareUpgradeState.Ready, details.softwareUpgradeState);
    assertNull(details.prevYBSoftwareConfig);
    assertEquals("2.21.0.0-b2", details.getPrimaryCluster().userIntent.ybSoftwareVersion);
  }

  @Test
  public void testFinalizeKeepsRecordedVersion() {
    FinalizeUpgradeParams params = new FinalizeUpgradeParams();
    params.setUniverseUUID(defaultUniverse.getUniverseUUID());
    TaskInfo taskInfo = submitTask(params);

    assertEquals(Success, taskInfo.getTaskState());
    assertTrue(
        taskInfo.getSubTasks().stream()
            .noneMatch(t -> t.getTaskType() == TaskType.UpdateSoftwareVersion));
    assertEquals(
        "2.21.0.0-b2",
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID())
            .getUniverseDetails()
            .getPrimaryCluster()
            .userIntent
            .ybSoftwareVersion);
  }

  @Test
  public void testFinalizeRetries() {
    FinalizeUpgradeParams taskParams = new FinalizeUpgradeParams();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = -1;
    taskParams.creatingUser = defaultUser;
    TestUtils.setFakeHttpContext(defaultUser);
    super.verifyTaskRetries(
        defaultCustomer,
        CustomerTask.TaskType.FinalizeUpgrade,
        CustomerTask.TargetType.Universe,
        defaultUniverse.getUniverseUUID(),
        TaskType.FinalizeUpgrade,
        taskParams,
        false);
    checkUniverseNodesStates(taskParams.getUniverseUUID());
    defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    assertFalse(defaultUniverse.getUniverseDetails().isSoftwareRollbackAllowed);
    assertNull(defaultUniverse.getUniverseDetails().prevYBSoftwareConfig);
    assertEquals(
        UniverseDefinitionTaskParams.SoftwareUpgradeState.Ready,
        defaultUniverse.getUniverseDetails().softwareUpgradeState);
  }
}
