// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.api.v2;

import static com.yugabyte.yw.common.AssertHelper.assertBadRequest;
import static com.yugabyte.yw.common.AssertHelper.assertPlatformException;
import static org.hamcrest.MatcherAssert.assertThat;
import static org.hamcrest.Matchers.containsString;
import static org.hamcrest.Matchers.greaterThanOrEqualTo;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertThrows;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;
import static play.mvc.Http.Status.FORBIDDEN;
import static play.mvc.Http.Status.NOT_FOUND;

import api.v2.models.AZUpgradeState;
import api.v2.models.TaskPagedQuerySpec;
import api.v2.models.TaskPagedResp;
import api.v2.models.YBATask;
import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.tasks.CustomerTaskHandler;
import com.yugabyte.yw.forms.SoftwareUpgradeParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.PrevYBSoftwareConfig;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.SoftwareUpgradeState;
import com.yugabyte.yw.forms.UpgradeTaskParams.UpgradeOption;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.Users;
import com.yugabyte.yw.models.filters.TaskFilter;
import com.yugabyte.yw.models.helpers.TaskType;
import java.util.Collections;
import java.util.Date;
import java.util.List;
import java.util.Optional;
import java.util.Set;
import java.util.UUID;
import org.junit.Before;
import org.junit.Test;
import play.libs.Json;
import play.mvc.Result;

public class CustomerTaskHandlerTest extends FakeDBApplication {

  private Customer customer;
  private Users user;
  private Universe universe;
  private CustomerTaskHandler handler;

  @Before
  public void setUp() {
    customer = ModelFactory.testCustomer();
    user = ModelFactory.testUser(customer);
    universe = ModelFactory.createUniverse(customer.getId());
    handler = app.injector().instanceOf(CustomerTaskHandler.class);
  }

  @Test
  public void pageListTasks_returnsPagedRows() {
    ObjectNode responseJson = Json.newObject();
    CustomerTask task =
        createTaskWithStatus(
            universe.getUniverseUUID(),
            CustomerTask.TargetType.Universe,
            CustomerTask.TaskType.Create,
            TaskType.CreateUniverse,
            universe.getName(),
            "Success",
            100.0,
            responseJson);
    when(mockCommissioner.buildTaskStatus(eq(task), any(), any(), any(), any(), any()))
        .thenReturn(Optional.of(responseJson));
    when(mockCommissioner.getUpdatingTaskUUIDsForTargets(any(), any()))
        .thenReturn(Collections.emptyMap());

    TaskPagedQuerySpec spec = new TaskPagedQuerySpec();
    spec.offset(0).limit(10);

    TaskPagedResp resp = handler.pageListTasks(customer.getUuid(), spec);

    assertThat(resp.getTotalCount(), greaterThanOrEqualTo(1));
    assertThat(resp.getEntities().size(), greaterThanOrEqualTo(1));
    assertEquals(task.getTaskUUID(), resp.getEntities().get(0).getInfo().getUuid());
    assertEquals("Universe", resp.getEntities().get(0).getInfo().getTarget());
  }

  @Test
  public void pageListTasks_passesRollbackBlockedUniversesToTaskStatus() {
    ObjectNode responseJson = Json.newObject();
    CustomerTask task =
        createTaskWithStatus(
            universe.getUniverseUUID(),
            CustomerTask.TargetType.Universe,
            CustomerTask.TaskType.Update,
            TaskType.EditKubernetesUniverse,
            universe.getName(),
            "Failure",
            50.0,
            responseJson);
    Set<UUID> blocked = Set.of(universe.getUniverseUUID());
    when(mockCommissioner.getRollbackBlockedUniverseUUIDs(any(), any())).thenReturn(blocked);
    when(mockCommissioner.buildTaskStatus(eq(task), any(), any(), any(), any(), any()))
        .thenReturn(Optional.of(responseJson));
    when(mockCommissioner.getUpdatingTaskUUIDsForTargets(any(), any()))
        .thenReturn(Collections.emptyMap());

    TaskPagedQuerySpec spec = new TaskPagedQuerySpec();
    spec.offset(0).limit(10);
    handler.pageListTasks(customer.getUuid(), spec);

    // The list builds each task's status with the universes the commissioner reports as blocked.
    verify(mockCommissioner).buildTaskStatus(eq(task), any(), any(), any(), eq(blocked), any());
  }

  @Test
  public void pageListTasks_mapsOriginalTaskUuid() {
    UUID originalTaskUuid = UUID.randomUUID();
    ObjectNode responseJson = Json.newObject();
    responseJson.put("originalTaskUUID", originalTaskUuid.toString());
    CustomerTask task =
        createTaskWithStatus(
            universe.getUniverseUUID(),
            CustomerTask.TargetType.Universe,
            CustomerTask.TaskType.Update,
            TaskType.EditUniverse,
            universe.getName(),
            "Running",
            10.0,
            responseJson);
    when(mockCommissioner.buildTaskStatus(eq(task), any(), any(), any(), any(), any()))
        .thenReturn(Optional.of(responseJson));
    when(mockCommissioner.getUpdatingTaskUUIDsForTargets(any(), any()))
        .thenReturn(Collections.emptyMap());

    TaskPagedQuerySpec spec = new TaskPagedQuerySpec();
    spec.offset(0).limit(10);

    TaskPagedResp resp = handler.pageListTasks(customer.getUuid(), spec);

    assertThat(resp.getEntities().size(), greaterThanOrEqualTo(1));
    assertEquals(originalTaskUuid, resp.getEntities().get(0).getInfo().getOriginalTaskUuid());
  }

  @Test
  public void pageListTasks_returnsSoftwareUpgradeProgressWithAzUpgradeState() {
    UUID azUuid = UUID.randomUUID();
    UUID clusterUuid = universe.getUniverseDetails().getPrimaryCluster().uuid;
    ObjectNode responseJson = Json.newObject();
    CustomerTask task =
        createTaskWithStatus(
            universe.getUniverseUUID(),
            CustomerTask.TargetType.Universe,
            CustomerTask.TaskType.SoftwareUpgradeYB,
            TaskType.SoftwareUpgradeYB,
            universe.getName(),
            "Running",
            50.0,
            responseJson);
    responseJson.set("details", softwareUpgradeProgressDetails(azUuid, clusterUuid));
    when(mockCommissioner.buildTaskStatus(eq(task), any(), any(), any(), any(), any()))
        .thenReturn(Optional.of(responseJson));
    when(mockCommissioner.getUpdatingTaskUUIDsForTargets(any(), any()))
        .thenReturn(Collections.emptyMap());

    TaskPagedQuerySpec spec = new TaskPagedQuerySpec();
    spec.offset(0).limit(10);

    TaskPagedResp resp = handler.pageListTasks(customer.getUuid(), spec);

    assertThat(resp.getEntities().size(), greaterThanOrEqualTo(1));
    assertNotNull(resp.getEntities().get(0).getInfo().getDetails());
    assertNotNull(resp.getEntities().get(0).getInfo().getDetails().getSoftwareUpgradeProgress());
    AZUpgradeState az =
        resp.getEntities()
            .get(0)
            .getInfo()
            .getDetails()
            .getSoftwareUpgradeProgress()
            .getMasterAzUpgradeStatesList()
            .get(0);
    assertEquals(azUuid, az.getAzUuid());
    assertEquals("us-west-1a", az.getAzName());
    assertEquals(clusterUuid, az.getClusterUuid());
    assertEquals(AZUpgradeState.ServerTypeEnum.MASTER, az.getServerType());
    assertEquals(AZUpgradeState.StatusEnum.IN_PROGRESS, az.getStatus());
  }

  @Test
  public void createQueryByFilter_dateRangeAndStatus_doesNotThrowAmbiguousCreateTime() {
    ObjectNode responseJson = Json.newObject();
    CustomerTask task =
        createTaskWithStatus(
            universe.getUniverseUUID(),
            CustomerTask.TargetType.Universe,
            CustomerTask.TaskType.Create,
            TaskType.CreateUniverse,
            universe.getName(),
            "Success",
            100.0,
            responseJson);

    Date start = new Date(task.getCreateTime().getTime() - 60_000L);
    Date end = new Date(task.getCreateTime().getTime() + 60_000L);
    // Status filtering joins task_info (also has create_time). The date predicate must qualify
    // customer_task.create_time or Postgres rejects the query as ambiguous.
    List<CustomerTask> found =
        CustomerTask.createQueryByFilter(
                TaskFilter.builder()
                    .customerUUID(customer.getUuid())
                    .dateRangeStart(start)
                    .dateRangeEnd(end)
                    .status(Collections.singleton(TaskInfo.State.Success))
                    .build())
            .findList();

    assertThat(found.size(), greaterThanOrEqualTo(1));
    assertEquals(task.getTaskUUID(), found.get(0).getTaskUUID());

    // Start-only must also apply (open-ended upper bound), including with status join.
    List<CustomerTask> foundStartOnly =
        CustomerTask.createQueryByFilter(
                TaskFilter.builder()
                    .customerUUID(customer.getUuid())
                    .dateRangeStart(start)
                    .status(Collections.singleton(TaskInfo.State.Success))
                    .build())
            .findList();
    assertThat(foundStartOnly.size(), greaterThanOrEqualTo(1));
    assertEquals(
        1, foundStartOnly.stream().filter(t -> t.getTaskUUID().equals(task.getTaskUUID())).count());
  }

  @Test
  public void createQueryByFilter_completionDateRange_excludesNullCompletionTime() {
    ObjectNode responseJson = Json.newObject();
    CustomerTask completed =
        createTaskWithStatus(
            universe.getUniverseUUID(),
            CustomerTask.TargetType.Universe,
            CustomerTask.TaskType.Create,
            TaskType.CreateUniverse,
            universe.getName(),
            "Success",
            100.0,
            responseJson);
    completed.markAsCompleted();
    Date completedAt = completed.getCompletionTime();

    CustomerTask inProgress =
        createTaskWithStatus(
            universe.getUniverseUUID(),
            CustomerTask.TargetType.Universe,
            CustomerTask.TaskType.Update,
            TaskType.EditUniverse,
            universe.getName(),
            "Running",
            50.0,
            responseJson);
    // Leave completion_time null (in-progress). ge/le must not match nulls.

    Date start = new Date(completedAt.getTime() - 60_000L);
    // Start-only: open-ended upper bound; still excludes null completion_time.
    List<CustomerTask> found =
        CustomerTask.createQueryByFilter(
                TaskFilter.builder()
                    .customerUUID(customer.getUuid())
                    .completionDateRangeStart(start)
                    .build())
            .findList();

    assertThat(found.size(), greaterThanOrEqualTo(1));
    assertEquals(
        1, found.stream().filter(t -> t.getTaskUUID().equals(completed.getTaskUUID())).count());
    assertEquals(
        0, found.stream().filter(t -> t.getTaskUUID().equals(inProgress.getTaskUUID())).count());
  }

  @Test
  public void pageListTasks_invalidCustomer() {
    TaskPagedQuerySpec spec = new TaskPagedQuerySpec();
    spec.offset(0).limit(10);

    assertThrows(
        PlatformServiceException.class, () -> handler.pageListTasks(UUID.randomUUID(), spec));
  }

  @Test
  public void pageListTasks_invalidPagination() {
    TaskPagedQuerySpec spec = new TaskPagedQuerySpec();
    spec.offset(-1).limit(10);

    assertThrows(
        PlatformServiceException.class, () -> handler.pageListTasks(customer.getUuid(), spec));
  }

  @Test
  public void pageListTasks_malformedFilterDate_returnsBadRequest() {
    ObjectNode body = Json.newObject().put("offset", 0).put("limit", 10);
    body.set("filter", Json.newObject().put("date_range_start", "not-a-date"));

    Result result =
        assertPlatformException(
            () ->
                doRequestWithAuthTokenAndBody(
                    "POST",
                    String.format("/api/v2/customers/%s/tasks/page", customer.getUuid()),
                    user.createAuthToken(),
                    body));
    assertBadRequest(result, "Invalid value for 'filter.date_range_start'");
  }

  private static ObjectNode softwareUpgradeProgressDetails(UUID azUuid, UUID clusterUuid) {
    ObjectNode azState =
        Json.newObject()
            .put("azUUID", azUuid.toString())
            .put("azName", "us-west-1a")
            .put("serverType", "MASTER")
            .put("clusterUUID", clusterUuid.toString())
            .put("status", "IN_PROGRESS");

    ObjectNode progress =
        Json.newObject()
            .put("isCanaryUpgrade", false)
            .<ObjectNode>set("masterAZUpgradeStatesList", Json.newArray().add(azState))
            .set("tserverAZUpgradeStatesList", Json.newArray());

    return Json.newObject().set("softwareUpgradeProgress", progress);
  }

  private CustomerTask createTaskWithStatus(
      UUID targetUUID,
      CustomerTask.TargetType targetType,
      CustomerTask.TaskType taskType,
      TaskType taskInfoType,
      String targetName,
      String status,
      double percentComplete,
      ObjectNode responseJson) {
    UUID taskUUID = UUID.randomUUID();
    TestUtils.setFakeHttpContext(user);
    TaskInfo taskInfo = new TaskInfo(taskInfoType, null);
    taskInfo.setUuid(taskUUID);
    taskInfo.setTaskParams(Json.newObject());
    taskInfo.setOwner("");
    taskInfo.setTaskState(TaskInfo.State.valueOf(status));
    taskInfo.save();
    CustomerTask task =
        CustomerTask.create(customer, targetUUID, taskUUID, targetType, taskType, targetName);
    responseJson.put("status", status);
    responseJson.put("percent", percentComplete);
    responseJson.put("abortable", false);
    responseJson.put("retryable", false);
    responseJson.put("canRollback", false);
    return task;
  }

  @Test
  public void retryTask_failedEditUniverse_returnsRetryYBATask() {
    UniverseDefinitionTaskParams params = new UniverseDefinitionTaskParams();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.clusters = universe.getUniverseDetails().clusters;
    JsonNode paramsJson = Json.toJson(params);

    UUID taskUUID = UUID.randomUUID();
    TaskInfo failed = new TaskInfo(TaskType.EditUniverse, null);
    failed.setUuid(taskUUID);
    failed.setTaskParams(paramsJson);
    failed.setOwner("");
    failed.setYbaVersion(Util.getYbaVersion());
    failed.setTaskState(TaskInfo.State.Failure);
    failed.save();
    CustomerTask.create(
        customer,
        universe.getUniverseUUID(),
        taskUUID,
        CustomerTask.TargetType.Universe,
        CustomerTask.TaskType.Update,
        universe.getName());
    // Ownership: failed edit must own placement modification for retryability.
    Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> {
          u.getUniverseDetails().placementModificationTaskUuid = taskUUID;
          u.getUniverseDetails().updateInProgress = false;
        });

    UUID retryTaskUUID = UUID.randomUUID();
    TaskInfo retryInfo = new TaskInfo(TaskType.EditUniverse, null);
    retryInfo.setUuid(retryTaskUUID);
    retryInfo.setTaskParams(Json.newObject());
    retryInfo.setOwner("");
    retryInfo.setYbaVersion(Util.getYbaVersion());
    retryInfo.setTaskState(TaskInfo.State.Created);
    retryInfo.save();

    when(mockCommissioner.getTaskParams(taskUUID)).thenReturn(paramsJson);
    when(mockCommissioner.submit(eq(TaskType.EditUniverse), any())).thenReturn(retryTaskUUID);
    // FakeDBApplication mocks Commissioner; retryability runs through this mock.
    when(mockCommissioner.isTaskRetryable(any(), any())).thenReturn(true);

    YBATask result = handler.retryTask(customer.getUuid(), taskUUID);

    assertEquals(retryTaskUUID, result.getTaskUuid());
    assertEquals(universe.getUniverseUUID(), result.getResourceUuid());
  }

  @Test
  public void retryTask_customerNotFound_throwsNotFound() {
    PlatformServiceException ex =
        assertThrows(
            PlatformServiceException.class,
            () -> handler.retryTask(UUID.randomUUID(), UUID.randomUUID()));
    assertEquals(NOT_FOUND, ex.getHttpStatus());
  }

  @Test
  public void retryTask_taskNotFound_throwsNotFound() {
    PlatformServiceException ex =
        assertThrows(
            PlatformServiceException.class,
            () -> handler.retryTask(customer.getUuid(), UUID.randomUUID()));
    assertEquals(NOT_FOUND, ex.getHttpStatus());
  }

  @Test
  public void retryTask_notRetryable_throwsForbidden() {
    UUID taskUUID = UUID.randomUUID();
    TaskInfo taskInfo = new TaskInfo(TaskType.EditUniverse, null);
    taskInfo.setUuid(taskUUID);
    taskInfo.setTaskParams(
        Json.newObject().put("universeUUID", universe.getUniverseUUID().toString()));
    taskInfo.setOwner("");
    taskInfo.setYbaVersion(Util.getYbaVersion());
    // Success is not an ERROR_STATE, so isTaskRetryable returns false.
    taskInfo.setTaskState(TaskInfo.State.Success);
    taskInfo.save();
    CustomerTask.create(
        customer,
        universe.getUniverseUUID(),
        taskUUID,
        CustomerTask.TargetType.Universe,
        CustomerTask.TaskType.Update,
        universe.getName());

    PlatformServiceException ex =
        assertThrows(
            PlatformServiceException.class, () -> handler.retryTask(customer.getUuid(), taskUUID));
    assertEquals(FORBIDDEN, ex.getHttpStatus());
  }

  @Test
  public void rollbackTask_failedSoftwareUpgrade_returnsRollbackYBATask() {
    // Put the universe in the state a failed, rollback-capable software upgrade leaves it in.
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams d = u.getUniverseDetails();
              d.softwareUpgradeState = SoftwareUpgradeState.UpgradeFailed;
              d.isSoftwareRollbackAllowed = true;
              PrevYBSoftwareConfig prev = new PrevYBSoftwareConfig();
              prev.setSoftwareVersion("2.21.0.0-b1");
              d.prevYBSoftwareConfig = prev;
              d.updateInProgress = false;
              u.setUniverseDetails(d);
            });

    SoftwareUpgradeParams params = new SoftwareUpgradeParams();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.clusters = universe.getUniverseDetails().clusters;
    params.upgradeOption = UpgradeOption.ROLLING_UPGRADE;
    params.ybSoftwareVersion = "2.21.0.0-b2";
    JsonNode paramsJson = Json.toJson(params);

    UUID taskUUID = UUID.randomUUID();
    TaskInfo failed = new TaskInfo(TaskType.SoftwareUpgradeYB, null);
    failed.setUuid(taskUUID);
    failed.setTaskParams(paramsJson);
    failed.setOwner("");
    failed.setYbaVersion(Util.getYbaVersion());
    failed.setTaskState(TaskInfo.State.Failure);
    failed.save();
    CustomerTask.create(
        customer,
        universe.getUniverseUUID(),
        taskUUID,
        CustomerTask.TargetType.Universe,
        CustomerTask.TaskType.SoftwareUpgrade,
        universe.getName());

    // commissioner.submit is mocked, so create the backing TaskInfo the rollback CustomerTask's
    // foreign key references.
    UUID rollbackTaskUUID = UUID.randomUUID();
    TaskInfo rollbackInfo = new TaskInfo(TaskType.RollbackUpgrade, null);
    rollbackInfo.setUuid(rollbackTaskUUID);
    rollbackInfo.setTaskParams(Json.newObject());
    rollbackInfo.setOwner("");
    rollbackInfo.setYbaVersion(Util.getYbaVersion());
    rollbackInfo.setTaskState(TaskInfo.State.Created);
    rollbackInfo.save();

    when(mockCommissioner.canTaskRollbackDetailed(any())).thenReturn(true);
    when(mockCommissioner.getTaskParams(taskUUID)).thenReturn(paramsJson);
    when(mockCommissioner.submit(eq(TaskType.RollbackUpgrade), any())).thenReturn(rollbackTaskUUID);

    YBATask result = handler.rollbackTask(customer.getUuid(), taskUUID);

    // The V2 rollback returns a task handle pointing at the submitted rollback task + universe.
    assertEquals(rollbackTaskUUID, result.getTaskUuid());
    assertEquals(universe.getUniverseUUID(), result.getResourceUuid());
  }

  @Test
  public void rollbackTask_operatorOwnedUniverse_throwsForbidden() {
    when(mockCommissioner.isRollbackBlockedByOperator(any(CustomerTask.class))).thenReturn(true);
    UUID taskUUID = UUID.randomUUID();
    TaskInfo failed = new TaskInfo(TaskType.EditKubernetesUniverse, null);
    failed.setUuid(taskUUID);
    failed.setTaskParams(Json.newObject());
    failed.setOwner("");
    failed.setYbaVersion(Util.getYbaVersion());
    failed.setTaskState(TaskInfo.State.Failure);
    failed.save();
    CustomerTask.create(
        customer,
        universe.getUniverseUUID(),
        taskUUID,
        CustomerTask.TargetType.Universe,
        CustomerTask.TaskType.Update,
        universe.getName());
    // The task is eligible for rollback, so only the operator check can reject it.
    when(mockCommissioner.canTaskRollbackDetailed(any())).thenReturn(true);

    PlatformServiceException ex =
        assertThrows(
            PlatformServiceException.class,
            () -> handler.rollbackTask(customer.getUuid(), taskUUID));

    assertEquals(FORBIDDEN, ex.getHttpStatus());
    assertThat(ex.getMessage(), containsString("controlled by kubernetes operator"));
    verify(mockCommissioner, never()).submit(any(), any());
  }

  @Test
  public void rollbackTask_customerNotFound_throwsNotFound() {
    PlatformServiceException ex =
        assertThrows(
            PlatformServiceException.class,
            () -> handler.rollbackTask(UUID.randomUUID(), UUID.randomUUID()));
    assertEquals(NOT_FOUND, ex.getHttpStatus());
  }

  @Test
  public void rollbackTask_taskNotFound_throwsNotFound() {
    PlatformServiceException ex =
        assertThrows(
            PlatformServiceException.class,
            () -> handler.rollbackTask(customer.getUuid(), UUID.randomUUID()));
    assertEquals(NOT_FOUND, ex.getHttpStatus());
  }

  @Test
  public void rollbackTask_notRollbackable_throwsForbidden() {
    UUID taskUUID = UUID.randomUUID();
    TaskInfo taskInfo = new TaskInfo(TaskType.EditUniverse, null);
    taskInfo.setUuid(taskUUID);
    taskInfo.setTaskParams(Json.newObject());
    taskInfo.setOwner("");
    taskInfo.setYbaVersion(Util.getYbaVersion());
    taskInfo.save();
    CustomerTask.create(
        customer,
        universe.getUniverseUUID(),
        taskUUID,
        CustomerTask.TargetType.Universe,
        CustomerTask.TaskType.Update,
        universe.getName());
    when(mockCommissioner.canTaskRollbackDetailed(any())).thenReturn(false);

    PlatformServiceException ex =
        assertThrows(
            PlatformServiceException.class,
            () -> handler.rollbackTask(customer.getUuid(), taskUUID));
    assertEquals(FORBIDDEN, ex.getHttpStatus());
  }
}
