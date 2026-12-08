// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.api.v2;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.CALLS_REAL_METHODS;
import static org.mockito.Mockito.doThrow;
import static org.mockito.Mockito.mockStatic;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import api.v2.handlers.BackupScheduleHandler;
import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.yugabyte.yba.v2.client.ApiClient;
import com.yugabyte.yba.v2.client.ApiException;
import com.yugabyte.yba.v2.client.Configuration;
import com.yugabyte.yba.v2.client.api.BackupScheduleApi;
import com.yugabyte.yba.v2.client.models.BackupSchedule;
import com.yugabyte.yba.v2.client.models.BackupScheduleApiFilter;
import com.yugabyte.yba.v2.client.models.BackupScheduleCronFrequency;
import com.yugabyte.yba.v2.client.models.BackupScheduleDuration;
import com.yugabyte.yba.v2.client.models.BackupScheduleFrequency;
import com.yugabyte.yba.v2.client.models.BackupScheduleFrequencyType;
import com.yugabyte.yba.v2.client.models.BackupScheduleInfo;
import com.yugabyte.yba.v2.client.models.BackupScheduleIntervalFrequency;
import com.yugabyte.yba.v2.client.models.BackupScheduleKeyspace;
import com.yugabyte.yba.v2.client.models.BackupSchedulePagedQuerySpec;
import com.yugabyte.yba.v2.client.models.BackupSchedulePagedResp;
import com.yugabyte.yba.v2.client.models.BackupScheduleResumeSpec;
import com.yugabyte.yba.v2.client.models.BackupScheduleSpec;
import com.yugabyte.yba.v2.client.models.BackupScheduleState;
import com.yugabyte.yba.v2.client.models.BackupScheduleTableType;
import com.yugabyte.yba.v2.client.models.TimeUnitType;
import com.yugabyte.yba.v2.client.models.YBATask;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.commissioner.tasks.MultiTableBackup;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.operator.KubernetesResourceDetails;
import com.yugabyte.yw.forms.BackupRequestParams;
import com.yugabyte.yw.forms.BackupRequestParams.KeyspaceTable;
import com.yugabyte.yw.forms.BackupTableParams;
import com.yugabyte.yw.forms.ITaskParams;
import com.yugabyte.yw.forms.backuprestore.BackupScheduleTaskParams;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.Schedule;
import com.yugabyte.yw.models.ScheduleTask;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.Users;
import com.yugabyte.yw.models.configs.CustomerConfig;
import com.yugabyte.yw.models.helpers.TaskType;
import com.yugabyte.yw.models.helpers.TimeUnit;
import io.ebean.DB;
import java.util.ArrayList;
import java.util.Date;
import java.util.List;
import java.util.UUID;
import org.junit.Before;
import org.junit.Test;
import org.mockito.ArgumentCaptor;
import org.mockito.MockedStatic;
import org.yb.CommonTypes.TableType;
import play.libs.Json;

public class BackupScheduleApiTest extends FakeDBApplication {

  private static final long HOUR = 3600_000L;
  private static final long DAY = 24 * HOUR;

  private Customer customer;
  private BackupScheduleApi backupScheduleApi;

  private Universe universe;
  private CustomerConfig storageConfig;

  @Before
  public void setUp() {
    customer = ModelFactory.testCustomer();
    universe =
        ModelFactory.createUniverse(
            "backed-up",
            UUID.randomUUID(),
            customer.getId(),
            Common.CloudType.aws,
            null,
            null,
            true /* enableYbc */);
    storageConfig = ModelFactory.createS3StorageConfig(customer, "s3");
    when(mockCommissioner.submit(eq(TaskType.CreateBackupSchedule), any(ITaskParams.class)))
        // CustomerTask rows carry a foreign key onto task_info, so the task has to really exist.
        .thenAnswer(invocation -> buildTaskInfo(null, TaskType.CreateBackupSchedule));
    Users user = ModelFactory.testUser(customer);
    ApiClient v2Client = Configuration.getDefaultApiClient();
    String basePath = String.format("http://localhost:%d/api/v2", port);
    v2Client =
        v2Client.setBasePath(basePath).addDefaultHeader("X-AUTH-TOKEN", user.createAuthToken());
    Configuration.setDefaultApiClient(v2Client);
    backupScheduleApi = new BackupScheduleApi();
  }

  /** A CreateBackup schedule, as the current v1 create makes them. */
  private Schedule createBackupSchedule(
      Customer owner, String name, UUID universeUUID, UUID storageConfigUUID) {
    BackupRequestParams params = new BackupRequestParams();
    params.storageConfigUUID = storageConfigUUID;
    params.setUniverseUUID(universeUUID);
    params.backupType = TableType.PGSQL_TABLE_TYPE;
    params.keyspaceTableList = new ArrayList<>();
    return Schedule.create(
        owner.getUuid(),
        universeUUID,
        params,
        TaskType.CreateBackup,
        DAY,
        null,
        true,
        TimeUnit.DAYS,
        name);
  }

  @Test
  public void getsACreateBackupSchedule() throws ApiException {
    UUID universeUUID = UUID.randomUUID();
    UUID storageConfigUUID = UUID.randomUUID();
    UUID kmsConfigUUID = UUID.randomUUID();
    UUID tableUUID = UUID.randomUUID();
    BackupRequestParams params = new BackupRequestParams();
    params.storageConfigUUID = storageConfigUUID;
    params.setUniverseUUID(universeUUID);
    params.backupType = TableType.YQL_TABLE_TYPE;
    KeyspaceTable keyspaceTable = new KeyspaceTable();
    keyspaceTable.keyspace = "ks";
    keyspaceTable.tableUUIDList = List.of(tableUUID);
    params.keyspaceTableList = List.of(keyspaceTable);
    params.incrementalBackupFrequency = HOUR;
    params.incrementalBackupFrequencyTimeUnit = TimeUnit.HOURS;
    params.timeBeforeDelete = 7 * DAY;
    params.expiryTimeUnit = TimeUnit.DAYS;
    params.minNumBackupsToRetain = 3;
    params.kmsConfigUUID = kmsConfigUUID;
    params.sse = true;
    params.tableByTableBackup = true;
    params.enablePointInTimeRestore = true;
    params.setUseRoles(true);
    Schedule schedule =
        Schedule.create(
            customer.getUuid(),
            universeUUID,
            params,
            TaskType.CreateBackup,
            2 * DAY,
            null,
            true,
            TimeUnit.DAYS,
            "daily");
    ScheduleTask.create(UUID.randomUUID(), schedule.getScheduleUUID()).markCompleted();
    ScheduleTask last = ScheduleTask.create(UUID.randomUUID(), schedule.getScheduleUUID());
    Date lastTime = new Date(System.currentTimeMillis() + 1000);
    last.setScheduledTime(lastTime);
    last.save();

    BackupSchedule got =
        backupScheduleApi.getBackupSchedule(customer.getUuid(), schedule.getScheduleUUID());

    BackupScheduleSpec spec = got.getSpec();
    assertEquals("daily", spec.getName());
    assertEquals(universeUUID, spec.getUniverseUuid());
    assertEquals(storageConfigUUID, spec.getStorageConfigUuid());
    assertEquals(BackupScheduleTableType.BackupScheduleTableTypeYCQL, spec.getBackupType());
    assertEquals(
        List.of(new BackupScheduleKeyspace().keyspace("ks").tableUuids(List.of(tableUUID))),
        spec.getKeyspaces());
    BackupScheduleIntervalFrequency frequency =
        (BackupScheduleIntervalFrequency) spec.getFrequency().getActualInstance();
    assertEquals(
        BackupScheduleFrequencyType.BackupScheduleFrequencyInterval, frequency.getFrequencyType());
    assertEquals(duration(2, TimeUnitType.DAYS), frequency.getInterval());
    assertEquals(duration(1, TimeUnitType.HOURS), spec.getIncrementalInterval());
    assertEquals(duration(7, TimeUnitType.DAYS), spec.getRetention());
    assertEquals(Integer.valueOf(3), spec.getMinBackupsToRetain());
    assertEquals(kmsConfigUUID, spec.getKmsConfigUuid());
    assertTrue(spec.getSse());
    assertTrue(spec.getTableByTableBackup());
    assertTrue(spec.getPointInTimeRestore());
    assertTrue(spec.getUseRoles());
    assertFalse(spec.getUseTablespaces());

    BackupScheduleInfo info = got.getInfo();
    assertEquals(schedule.getScheduleUUID(), info.getUuid());
    assertEquals(BackupScheduleState.BackupScheduleActive, info.getState());
    // The last task hasn't completed.
    assertTrue(info.getBackupRunning());
    assertNotNull(info.getNextBackupTime());
    assertNotNull(info.getNextIncrementalBackupTime());
    assertEquals(lastTime.toInstant(), info.getLastBackupTime().toInstant());
    assertFalse(info.getIsKubernetesOperatorControlled());

    last.markCompleted();
    assertFalse(
        backupScheduleApi
            .getBackupSchedule(customer.getUuid(), schedule.getScheduleUUID())
            .getInfo()
            .getBackupRunning());
  }

  @Test
  public void fillsWhatOlderParamsAndColumnsLack() throws ApiException {
    Schedule schedule =
        createBackupSchedule(customer, "incremental", UUID.randomUUID(), UUID.randomUUID());
    BackupRequestParams params = Json.fromJson(schedule.getTaskParams(), BackupRequestParams.class);
    params.incrementalBackupFrequency = HOUR;
    schedule.setTaskParams(Json.toJson(params));
    schedule.save();
    // Params saved before minNumBackupsToRetain existed, and a schedule from before the next
    // incremental time was stored.
    DB.sqlUpdate(
            "update schedule set task_params = (task_params::jsonb -"
                + " 'minNumBackupsToRetain')::json, next_increment_schedule_task_time = null where"
                + " schedule_uuid = :uuid")
        .setParameter("uuid", schedule.getScheduleUUID())
        .execute();

    BackupSchedule got =
        backupScheduleApi.getBackupSchedule(customer.getUuid(), schedule.getScheduleUUID());

    // v1 runs it with the default.
    assertEquals(Integer.valueOf(3), got.getSpec().getMinBackupsToRetain());
    // The time the scheduler stores on its next run.
    assertNotNull(got.getInfo().getNextIncrementalBackupTime());
    assertFalse(got.getInfo().getBackupRunning());
  }

  @Test
  public void getsAMultiTableBackupScheduleOfTablesWithoutAKeyspace() throws ApiException {
    UUID universeUUID = UUID.randomUUID();
    List<UUID> tables = List.of(UUID.randomUUID(), UUID.randomUUID());
    MultiTableBackup.Params params = new MultiTableBackup.Params();
    params.storageConfigUUID = UUID.randomUUID();
    params.setUniverseUUID(universeUUID);
    params.backupType = TableType.YQL_TABLE_TYPE;
    params.tableUUIDList = tables;
    Schedule schedule =
        Schedule.create(
            customer.getUuid(),
            universeUUID,
            params,
            TaskType.MultiTableBackup,
            DAY,
            null,
            true,
            TimeUnit.DAYS,
            "tables");

    BackupSchedule got =
        backupScheduleApi.getBackupSchedule(customer.getUuid(), schedule.getScheduleUUID());

    // Only those tables, not every keyspace.
    assertEquals(
        List.of(new BackupScheduleKeyspace().tableUuids(tables)), got.getSpec().getKeyspaces());
  }

  private static BackupScheduleDuration duration(long amount, TimeUnitType unit) {
    return new BackupScheduleDuration().amount(amount).unit(unit);
  }

  /** A daily YSQL schedule of the test universe, to the test storage config. */
  private BackupScheduleSpec createSpec(String name) {
    return new BackupScheduleSpec()
        .name(name)
        .universeUuid(universe.getUniverseUUID())
        .storageConfigUuid(storageConfig.getConfigUUID())
        .backupType(BackupScheduleTableType.BackupScheduleTableTypeYSQL)
        .frequency(
            new BackupScheduleFrequency(
                new BackupScheduleIntervalFrequency()
                    .frequencyType(BackupScheduleFrequencyType.BackupScheduleFrequencyInterval)
                    .interval(duration(1, TimeUnitType.DAYS))));
  }

  /** The params of the CreateBackupSchedule task submitted last. */
  private BackupScheduleTaskParams submittedCreate(int submits) {
    ArgumentCaptor<ITaskParams> params = ArgumentCaptor.forClass(ITaskParams.class);
    verify(mockCommissioner, times(submits))
        .submit(eq(TaskType.CreateBackupSchedule), params.capture());
    return (BackupScheduleTaskParams) params.getValue();
  }

  private static JsonNode error(ApiException e) {
    return Json.parse(e.getResponseBody()).get("error");
  }

  @Test
  public void createSubmitsTheTaskWithTheScheduleUuid() throws ApiException {
    UUID tableUUID = UUID.randomUUID();
    BackupScheduleSpec spec =
        createSpec("daily")
            .backupType(BackupScheduleTableType.BackupScheduleTableTypeYCQL)
            .keyspaces(
                List.of(new BackupScheduleKeyspace().keyspace("ks").tableUuids(List.of(tableUUID))))
            .incrementalInterval(duration(2, TimeUnitType.HOURS))
            .retention(duration(1, TimeUnitType.MONTHS))
            .minBackupsToRetain(5)
            .useTablespaces(true);

    YBATask task = backupScheduleApi.createBackupSchedule(customer.getUuid(), spec, null);

    // The task creates the schedule once it holds the universe lock; until then there is none.
    ApiException notYet =
        assertThrows(
            ApiException.class,
            () -> backupScheduleApi.getBackupSchedule(customer.getUuid(), task.getResourceUuid()));
    assertEquals(404, notYet.getCode());
    // The incremental interval is checked against the full backups' one, in milliseconds.
    verify(mockBackupHelper)
        .validateIncrementalScheduleFrequency(eq(2 * HOUR), eq(DAY), any(Universe.class));

    BackupScheduleTaskParams params = submittedCreate(1);
    assertEquals(task.getResourceUuid(), params.newScheduleUUID);
    assertEquals("daily", params.scheduleParams.scheduleName);
    assertEquals(TableType.YQL_TABLE_TYPE, params.scheduleParams.backupType);
    assertEquals(5, params.scheduleParams.minNumBackupsToRetain);
    assertTrue(params.scheduleParams.useTablespaces);
    assertTrue(params.validateStorageConfigInTask);
    assertEquals(customer.getUuid(), params.getCustomerUUID());
    assertEquals(universe.getUniverseUUID(), params.getUniverseUUID());
    assertEquals(DAY, params.scheduleParams.schedulingFrequency);
    assertEquals(TimeUnit.DAYS, params.scheduleParams.frequencyTimeUnit);
    assertEquals(2 * HOUR, params.scheduleParams.incrementalBackupFrequency);
    assertEquals(30 * DAY, params.scheduleParams.timeBeforeDelete);
    assertEquals(TimeUnit.MONTHS, params.scheduleParams.expiryTimeUnit);
    CustomerTask customerTask = CustomerTask.findByTaskUUID(task.getTaskUuid());
    assertEquals(CustomerTask.TargetType.Schedule, customerTask.getTargetType());
    assertEquals(CustomerTask.TaskType.Create, customerTask.getType());
  }

  @Test
  public void createOnACron() throws ApiException {
    BackupScheduleSpec spec =
        createSpec("nightly")
            .frequency(
                new BackupScheduleFrequency(
                    new BackupScheduleCronFrequency()
                        .frequencyType(BackupScheduleFrequencyType.BackupScheduleFrequencyCron)
                        .cronExpression("0 2 * * *")
                        .useLocalTimezone(false)));

    backupScheduleApi.createBackupSchedule(customer.getUuid(), spec, null);

    BackupScheduleTaskParams params = submittedCreate(1);
    assertEquals("0 2 * * *", params.scheduleParams.cronExpression);
    assertFalse(params.scheduleParams.useLocalTimezone);
    assertEquals(0, params.scheduleParams.schedulingFrequency);
  }

  @Test
  public void createNameConflict() {
    Schedule existing =
        createBackupSchedule(customer, "x", universe.getUniverseUUID(), UUID.randomUUID());

    ApiException e =
        assertThrows(
            ApiException.class,
            () ->
                backupScheduleApi.createBackupSchedule(customer.getUuid(), createSpec("x"), null));
    assertEquals(409, e.getCode());
    assertEquals(BackupScheduleHandler.NAME_CONFLICT, error(e).get("code").asText());
    assertEquals(
        existing.getScheduleUUID().toString(), error(e).get("backup_schedule_uuid").asText());
    assertEquals("ACTIVE", error(e).get("backup_schedule_state").asText());
    verify(mockCommissioner, never()).submit(any(TaskType.class), any(ITaskParams.class));
  }

  @Test
  public void createNameConflictWithScheduleGetDoesNotShow() {
    // Not a backup schedule, and a backup schedule without a backup type: get answers 404.
    Schedule.create(
        customer.getUuid(),
        universe.getUniverseUUID(),
        new BackupRequestParams(),
        TaskType.ExternalScript,
        DAY,
        null,
        true,
        TimeUnit.DAYS,
        "script");
    Schedule.create(
        customer.getUuid(),
        universe.getUniverseUUID(),
        new BackupRequestParams(),
        TaskType.CreateBackup,
        DAY,
        null,
        true,
        TimeUnit.DAYS,
        "untyped");

    for (String name : List.of("script", "untyped")) {
      ApiException e =
          assertThrows(
              ApiException.class,
              () ->
                  backupScheduleApi.createBackupSchedule(
                      customer.getUuid(), createSpec(name), null));
      assertEquals(409, e.getCode());
      assertEquals(BackupScheduleHandler.NAME_CONFLICT, error(e).get("code").asText());
      assertFalse(error(e).has("backup_schedule_uuid"));
      assertFalse(error(e).has("backup_schedule_state"));
    }
    verify(mockCommissioner, never()).submit(any(TaskType.class), any(ITaskParams.class));
  }

  @Test
  public void createMissingOrInactiveReferences() {
    assertCreateError(createSpec("a").universeUuid(UUID.randomUUID()), 404);
    // Another customer's universe.
    Customer other = ModelFactory.testCustomer("other-customer");
    assertCreateError(
        createSpec("a").universeUuid(ModelFactory.createUniverse(other.getId()).getUniverseUUID()),
        404);
    assertCreateError(createSpec("a").storageConfigUuid(UUID.randomUUID()), 404);
    assertCreateError(
        createSpec("a")
            .storageConfigUuid(ModelFactory.createS3StorageConfig(other, "other").getConfigUUID()),
        404);

    storageConfig.setState(CustomerConfig.ConfigState.QueuedForDeletion);
    storageConfig.save();
    ApiException e = assertCreateError(createSpec("a"), 409);
    assertEquals(BackupScheduleHandler.STORAGE_CONFIG_NOT_ACTIVE, error(e).get("code").asText());
    verify(mockCommissioner, never()).submit(any(TaskType.class), any(ITaskParams.class));
  }

  @Test
  public void createInvalidSpecs() {
    assertCreateError(
        createSpec("a").backupType(BackupScheduleTableType.BackupScheduleTableTypeREDIS), 400);
    assertCreateError(
        createSpec("a").keyspaces(List.of(new BackupScheduleKeyspace().tableUuids(List.of()))),
        400);
    // Shorter than v1's hour.
    assertCreateError(
        createSpec("a")
            .frequency(
                new BackupScheduleFrequency(
                    new BackupScheduleIntervalFrequency()
                        .frequencyType(BackupScheduleFrequencyType.BackupScheduleFrequencyInterval)
                        .interval(duration(30, TimeUnitType.MINUTES)))),
        400);
    assertCreateError(
        createSpec("a")
            .frequency(
                new BackupScheduleFrequency(
                    new BackupScheduleCronFrequency()
                        .frequencyType(BackupScheduleFrequencyType.BackupScheduleFrequencyCron)
                        .cronExpression("not a cron"))),
        400);
    // Not shorter than the full backups' interval. BackupHelper is a mock in these tests, so it is
    // made to reject the request the way the real one does.
    doThrow(new PlatformServiceException(400, "Incremental backup frequency should be lower"))
        .when(mockBackupHelper)
        .validateIncrementalScheduleFrequency(eq(DAY), eq(DAY), any(Universe.class));
    assertCreateError(createSpec("a").incrementalInterval(duration(1, TimeUnitType.DAYS)), 400);
    assertCreateError(createSpec("a").retention(duration(Long.MAX_VALUE, TimeUnitType.YEARS)), 400);
    assertCreateError(createSpec("a").retention(duration(5, TimeUnitType.NANOSECONDS)), 400);
    verify(mockCommissioner, never()).submit(any(TaskType.class), any(ITaskParams.class));
    assertEquals(
        0, Schedule.getAllByCustomerUUIDAndType(customer.getUuid(), TaskType.CreateBackup).size());
  }

  private ApiException assertCreateError(BackupScheduleSpec spec, int code) {
    ApiException e =
        assertThrows(
            ApiException.class,
            () -> backupScheduleApi.createBackupSchedule(customer.getUuid(), spec, null));
    assertEquals(e.getResponseBody(), code, e.getCode());
    return e;
  }

  @Test
  public void createIsIdempotent() throws ApiException {
    String key = UUID.randomUUID().toString();

    YBATask first =
        backupScheduleApi.createBackupSchedule(customer.getUuid(), createSpec("x"), key);
    YBATask retry =
        backupScheduleApi.createBackupSchedule(customer.getUuid(), createSpec("x"), key);

    assertEquals(first.getTaskUuid(), retry.getTaskUuid());
    assertEquals(first.getResourceUuid(), retry.getResourceUuid());
    submittedCreate(1);
  }

  @Test
  public void createLeavesNoScheduleWhenTheSubmitFails() {
    when(mockCommissioner.submit(eq(TaskType.CreateBackupSchedule), any(ITaskParams.class)))
        .thenThrow(new PlatformServiceException(400, "Universe is paused"));

    assertCreateError(createSpec("x"), 400);

    assertFalse(
        Schedule.maybeGetScheduleByUniverseWithName(
                "x", universe.getUniverseUUID(), customer.getUuid())
            .isPresent());
  }

  @Test
  public void getsAnOlderBackupUniverseScheduleOnACron() throws ApiException {
    UUID universeUUID = UUID.randomUUID();
    UUID tableUUID = UUID.randomUUID();
    BackupTableParams params = new BackupTableParams();
    params.storageConfigUUID = UUID.randomUUID();
    params.setUniverseUUID(universeUUID);
    params.setKeyspace("foo");
    params.backupType = TableType.PGSQL_TABLE_TYPE;
    params.tableUUID = tableUUID;
    Schedule schedule =
        Schedule.create(
            customer.getUuid(),
            universeUUID,
            params,
            TaskType.BackupUniverse,
            0,
            "0 2 * * *",
            false,
            TimeUnit.MINUTES,
            "nightly");
    schedule.setStatus(Schedule.State.Stopped);
    schedule.save();

    BackupSchedule got =
        backupScheduleApi.getBackupSchedule(customer.getUuid(), schedule.getScheduleUUID());

    BackupScheduleSpec spec = got.getSpec();
    assertEquals(BackupScheduleTableType.BackupScheduleTableTypeYSQL, spec.getBackupType());
    assertEquals(
        List.of(new BackupScheduleKeyspace().keyspace("foo").tableUuids(List.of(tableUUID))),
        spec.getKeyspaces());
    BackupScheduleCronFrequency cron =
        (BackupScheduleCronFrequency) spec.getFrequency().getActualInstance();
    assertEquals(BackupScheduleFrequencyType.BackupScheduleFrequencyCron, cron.getFrequencyType());
    assertEquals("0 2 * * *", cron.getCronExpression());
    assertFalse(cron.getUseLocalTimezone());
    assertNull(spec.getIncrementalInterval());
    assertNull(spec.getRetention());
    // Older params carry the v1 default.
    assertEquals(Integer.valueOf(3), spec.getMinBackupsToRetain());
    // A paused (v1 Stopped) schedule has no due times.
    assertEquals(BackupScheduleState.BackupSchedulePaused, got.getInfo().getState());
    assertNull(got.getInfo().getNextBackupTime());
    assertNull(got.getInfo().getLastBackupTime());
  }

  @Test
  public void reportsOperatorManagedSchedules() throws ApiException {
    // Created by the operator from a BackupSchedule custom resource: only the params say so.
    BackupRequestParams params = new BackupRequestParams();
    params.storageConfigUUID = UUID.randomUUID();
    params.setUniverseUUID(UUID.randomUUID());
    params.backupType = TableType.PGSQL_TABLE_TYPE;
    params.setKubernetesResourceDetails(new KubernetesResourceDetails("nightly", "yb"));
    Schedule fromResource =
        Schedule.create(customer.getUuid(), params, TaskType.CreateBackup, DAY, null);
    // Imported into the operator: the column is set.
    Schedule imported =
        createBackupSchedule(customer, "imported", UUID.randomUUID(), UUID.randomUUID());
    imported.setIsKubernetesOperatorControlled(true);
    Schedule plain = createBackupSchedule(customer, "plain", UUID.randomUUID(), UUID.randomUUID());

    assertTrue(operatorManaged(fromResource));
    assertTrue(operatorManaged(imported));
    assertFalse(operatorManaged(plain));
  }

  private boolean operatorManaged(Schedule schedule) throws ApiException {
    return backupScheduleApi
        .getBackupSchedule(customer.getUuid(), schedule.getScheduleUUID())
        .getInfo()
        .getIsKubernetesOperatorControlled();
  }

  @Test
  public void getMissing() {
    assertEquals(404, getError(UUID.randomUUID()));

    // A schedule that runs something else isn't a backup schedule.
    Schedule script =
        Schedule.create(
            customer.getUuid(),
            UUID.randomUUID(),
            new BackupTableParams(),
            TaskType.ExternalScript,
            HOUR,
            null,
            true,
            TimeUnit.HOURS,
            "script");
    assertEquals(404, getError(script.getScheduleUUID()));

    // Nor is another customer's.
    Customer other = ModelFactory.testCustomer("other-customer");
    Schedule otherSchedule =
        createBackupSchedule(other, "other", UUID.randomUUID(), UUID.randomUUID());
    assertEquals(404, getError(otherSchedule.getScheduleUUID()));
  }

  @Test
  public void getsAnOlderRedisSchedule() throws ApiException {
    Schedule schedule = createRedisSchedule();
    assertEquals(
        BackupScheduleTableType.BackupScheduleTableTypeREDIS,
        backupScheduleApi
            .getBackupSchedule(customer.getUuid(), schedule.getScheduleUUID())
            .getSpec()
            .getBackupType());
  }

  private Schedule createRedisSchedule() {
    BackupTableParams params = new BackupTableParams();
    params.storageConfigUUID = UUID.randomUUID();
    params.setUniverseUUID(UUID.randomUUID());
    params.backupType = TableType.REDIS_TABLE_TYPE;
    return Schedule.create(customer.getUuid(), params, TaskType.MultiTableBackup, 1000, null);
  }

  private int getError(UUID bsUUID) {
    return assertThrows(
            ApiException.class,
            () -> backupScheduleApi.getBackupSchedule(customer.getUuid(), bsUUID))
        .getCode();
  }

  private List<String> list(BackupScheduleApiFilter filter) throws ApiException {
    BackupSchedulePagedQuerySpec query = new BackupSchedulePagedQuerySpec();
    query.setFilter(filter);
    return names(backupScheduleApi.pageListBackupSchedules(customer.getUuid(), query));
  }

  private static List<String> names(BackupSchedulePagedResp page) {
    return page.getEntities().stream().map(s -> s.getSpec().getName()).toList();
  }

  @Test
  public void listWithFilters() throws ApiException {
    UUID universe1 = UUID.randomUUID();
    UUID universe2 = UUID.randomUUID();
    UUID config1 = UUID.randomUUID();
    UUID config2 = UUID.randomUUID();
    createBackupSchedule(customer, "b-daily", universe1, config1);
    Schedule paused = createBackupSchedule(customer, "A-weekly", universe1, config2);
    paused.setStatus(Schedule.State.Stopped);
    paused.save();
    Schedule failed = createBackupSchedule(customer, "c-failed", universe2, config1);
    failed.setStatus(Schedule.State.Error);
    failed.save();
    // v1's older schedules count too.
    ModelFactory.createScheduleBackup(customer.getUuid(), universe2, config2);
    Schedule.create(
        customer.getUuid(),
        universe1,
        new BackupTableParams(),
        TaskType.ExternalScript,
        HOUR,
        null,
        true,
        TimeUnit.HOURS,
        "script");
    createBackupSchedule(ModelFactory.testCustomer("other-customer"), "other", universe1, config1);

    List<String> all = list(null);
    assertEquals(4, all.size());
    // By name, case-insensitive; the older schedule's generated name starts with "schedule-".
    assertEquals(List.of("A-weekly", "b-daily", "c-failed"), all.subList(0, 3));
    assertTrue(all.get(3).startsWith("schedule-"));

    assertEquals(List.of("b-daily"), list(new BackupScheduleApiFilter().name("b-daily")));
    assertEquals(
        List.of("A-weekly", "b-daily"),
        list(new BackupScheduleApiFilter().universeUuids(List.of(universe1))));
    // The storage config is matched in the task params, of both v1 shapes.
    List<String> withConfig2 =
        list(new BackupScheduleApiFilter().storageConfigUuids(List.of(config2)));
    assertEquals(2, withConfig2.size());
    assertEquals("A-weekly", withConfig2.get(0));
    assertEquals(
        List.of("b-daily", "c-failed"),
        list(new BackupScheduleApiFilter().storageConfigUuids(List.of(config1))));
    assertEquals(
        List.of("A-weekly"),
        list(
            new BackupScheduleApiFilter()
                .states(List.of(BackupScheduleState.BackupSchedulePaused))));
    assertEquals(
        List.of("c-failed"),
        list(
            new BackupScheduleApiFilter()
                .states(List.of(BackupScheduleState.BackupScheduleError))
                .storageConfigUuids(List.of(config1))));
    assertEquals(
        List.of(),
        list(new BackupScheduleApiFilter().storageConfigUuids(List.of(UUID.randomUUID()))));

    BackupSchedulePagedQuerySpec page = new BackupSchedulePagedQuerySpec();
    page.setLimit(2);
    page.setOffset(1);
    page.setDirection(BackupSchedulePagedQuerySpec.DirectionEnum.DESC);
    BackupSchedulePagedResp resp =
        backupScheduleApi.pageListBackupSchedules(customer.getUuid(), page);
    assertEquals(List.of("c-failed", "b-daily"), names(resp));
    assertEquals(Integer.valueOf(4), resp.getTotalCount());
    assertTrue(resp.getHasNext());
    assertTrue(resp.getHasPrev());
  }

  /** An Active, daily, incremental YSQL schedule of the test universe kept for a week. */
  private Schedule editableSchedule(String name, boolean pointInTimeRestore) {
    BackupRequestParams params = new BackupRequestParams();
    params.scheduleName = name;
    params.customerUUID = customer.getUuid();
    params.storageConfigUUID = storageConfig.getConfigUUID();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.backupType = TableType.PGSQL_TABLE_TYPE;
    params.keyspaceTableList = new ArrayList<>();
    params.schedulingFrequency = DAY;
    params.frequencyTimeUnit = TimeUnit.DAYS;
    params.incrementalBackupFrequency = HOUR;
    params.incrementalBackupFrequencyTimeUnit = TimeUnit.HOURS;
    params.timeBeforeDelete = 7 * DAY;
    params.expiryTimeUnit = TimeUnit.DAYS;
    params.enablePointInTimeRestore = pointInTimeRestore;
    params.parallelism = 4;
    return Schedule.create(
        customer.getUuid(),
        universe.getUniverseUUID(),
        params,
        TaskType.CreateBackup,
        DAY,
        null,
        true,
        TimeUnit.DAYS,
        name);
  }

  private BackupScheduleSpec specOf(Schedule schedule) throws ApiException {
    return backupScheduleApi
        .getBackupSchedule(customer.getUuid(), schedule.getScheduleUUID())
        .getSpec();
  }

  private static BackupScheduleFrequency cron(String expression) {
    return new BackupScheduleFrequency(
        new BackupScheduleCronFrequency()
            .frequencyType(BackupScheduleFrequencyType.BackupScheduleFrequencyCron)
            .cronExpression(expression)
            .useLocalTimezone(true));
  }

  /** The params of the EditBackupSchedule task submitted last. */
  private BackupScheduleTaskParams submittedEdit(int submits) {
    ArgumentCaptor<ITaskParams> params = ArgumentCaptor.forClass(ITaskParams.class);
    verify(mockCommissioner, times(submits))
        .submit(eq(TaskType.EditBackupSchedule), params.capture());
    return (BackupScheduleTaskParams) params.getValue();
  }

  private ApiException assertEditError(Schedule schedule, BackupScheduleSpec spec, int code) {
    ApiException e =
        assertThrows(
            ApiException.class,
            () ->
                backupScheduleApi.editBackupSchedule(
                    customer.getUuid(), schedule.getScheduleUUID(), spec, null));
    assertEquals(e.getResponseBody(), code, e.getCode());
    return e;
  }

  @Test
  public void editSubmitsTheMergedParams() throws ApiException {
    when(mockCommissioner.submit(eq(TaskType.EditBackupSchedule), any(ITaskParams.class)))
        .thenAnswer(invocation -> buildTaskInfo(null, TaskType.EditBackupSchedule));
    Schedule schedule = editableSchedule("daily", false);
    // As get returns it, with a new frequency, incremental interval and retention.
    BackupScheduleSpec spec =
        specOf(schedule)
            .frequency(cron("0 2 * * *"))
            .incrementalInterval(duration(30, TimeUnitType.MINUTES))
            .retention(duration(1, TimeUnitType.MONTHS));

    YBATask task =
        backupScheduleApi.editBackupSchedule(
            customer.getUuid(), schedule.getScheduleUUID(), spec, null);

    assertEquals(schedule.getScheduleUUID(), task.getResourceUuid());
    BackupScheduleTaskParams params = submittedEdit(1);
    assertEquals(schedule.getScheduleUUID(), params.getScheduleUUID());
    assertEquals(customer.getUuid(), params.getCustomerUUID());
    assertEquals(universe.getUniverseUUID(), params.getUniverseUUID());
    assertEquals("0 2 * * *", params.scheduleParams.cronExpression);
    assertEquals(0, params.scheduleParams.schedulingFrequency);
    assertEquals(30 * 60_000L, params.scheduleParams.incrementalBackupFrequency);
    assertEquals(TimeUnit.MINUTES, params.scheduleParams.incrementalBackupFrequencyTimeUnit);
    assertEquals(30 * DAY, params.scheduleParams.timeBeforeDelete);
    assertEquals(TimeUnit.MONTHS, params.scheduleParams.expiryTimeUnit);
    // The rest of the stored params stays.
    assertEquals(storageConfig.getConfigUUID(), params.scheduleParams.storageConfigUUID);
    assertEquals(4, params.scheduleParams.parallelism);
    assertEquals("daily", params.scheduleParams.scheduleName);
    CustomerTask customerTask = CustomerTask.findByTaskUUID(task.getTaskUuid());
    assertEquals(CustomerTask.TargetType.Schedule, customerTask.getTargetType());
    assertEquals(CustomerTask.TaskType.Update, customerTask.getType());
  }

  @Test
  public void editRejectsWhatItCantChange() throws ApiException {
    Schedule schedule = editableSchedule("daily", false);
    BackupScheduleSpec spec = specOf(schedule);
    assertEditError(schedule, specOf(schedule).name("renamed"), 400);
    assertEditError(schedule, specOf(schedule).storageConfigUuid(UUID.randomUUID()), 400);
    assertEditError(
        schedule,
        specOf(schedule).keyspaces(List.of(new BackupScheduleKeyspace().keyspace("db"))),
        400);
    assertEditError(schedule, specOf(schedule).sse(true), 400);
    assertEditError(schedule, specOf(schedule).minBackupsToRetain(5), 400);
    // Incremental backups can't be turned off, nor the retention removed.
    assertEditError(schedule, specOf(schedule).incrementalInterval(null), 400);
    assertEditError(schedule, specOf(schedule).retention(null), 400);
    // Nor can a cron's timezone change, which the task doesn't apply.
    BackupScheduleFrequency utcCron = cron("0 2 * * *");
    ((BackupScheduleCronFrequency) utcCron.getActualInstance()).useLocalTimezone(false);
    assertEditError(schedule, specOf(schedule).frequency(utcCron), 400);
    assertEquals(Integer.valueOf(3), spec.getMinBackupsToRetain());

    // Schedules of the older backup tasks.
    Schedule older =
        ModelFactory.createScheduleBackup(
            customer.getUuid(), universe.getUniverseUUID(), storageConfig.getConfigUUID());
    assertEditError(older, specOf(older), 400);
    verify(mockCommissioner, never())
        .submit(eq(TaskType.EditBackupSchedule), any(ITaskParams.class));
  }

  @Test
  public void editTakesOmittedDefaultsAndAnOlderRedisSchedule() throws ApiException {
    when(mockCommissioner.submit(eq(TaskType.EditBackupSchedule), any(ITaskParams.class)))
        .thenAnswer(invocation -> buildTaskInfo(null, TaskType.EditBackupSchedule));
    // Omitted options and min_backups_to_retain count as their defaults, so they are unchanged.
    Schedule schedule = editableSchedule("sparse", false);
    BackupScheduleSpec sparse =
        specOf(schedule)
            .minBackupsToRetain(null)
            .sse(null)
            .tableByTableBackup(null)
            .pointInTimeRestore(null)
            .useTablespaces(null)
            .useRoles(null)
            .frequency(cron("0 2 * * *"));
    backupScheduleApi.editBackupSchedule(
        customer.getUuid(), schedule.getScheduleUUID(), sparse, null);
    assertEquals("0 2 * * *", submittedEdit(1).scheduleParams.cronExpression);

    // An older Redis CreateBackup schedule is edited with its own spec.
    Schedule redis = editableSchedule("redis", false);
    ObjectNode params = redis.getTaskParams().deepCopy();
    params.put("backupType", TableType.REDIS_TABLE_TYPE.name());
    redis.setTaskParams(params);
    redis.save();
    BackupScheduleSpec redisSpec = specOf(redis);
    assertEquals(BackupScheduleTableType.BackupScheduleTableTypeREDIS, redisSpec.getBackupType());
    backupScheduleApi.editBackupSchedule(
        customer.getUuid(), redis.getScheduleUUID(), redisSpec.frequency(cron("0 3 * * *")), null);
    assertEquals("0 3 * * *", submittedEdit(2).scheduleParams.cronExpression);
  }

  @Test
  public void editConflicts() throws ApiException {
    Schedule creating = editableSchedule("creating", false);
    BackupScheduleSpec creatingSpec = specOf(creating);
    creating.setStatus(Schedule.State.Creating);
    creating.save();
    ApiException e = assertEditError(creating, creatingSpec, 409);
    assertEquals(BackupScheduleHandler.BUSY, error(e).get("code").asText());
    assertEquals("CREATING", error(e).get("backup_schedule_state").asText());

    // A schedule in ERROR can only be deleted.
    Schedule failed = editableSchedule("failed", false);
    BackupScheduleSpec failedSpec = specOf(failed);
    failed.setStatus(Schedule.State.Error);
    failed.save();
    e = assertEditError(failed, failedSpec, 409);
    assertEquals(BackupScheduleHandler.NOT_EDITABLE, error(e).get("code").asText());
    assertEquals("ERROR", error(e).get("backup_schedule_state").asText());

    // An older YBA left it in v1's internal Paused state: retrying doesn't help.
    Schedule stuck = editableSchedule("stuck", false);
    BackupScheduleSpec stuckSpec = specOf(stuck);
    stuck.setStatus(Schedule.State.Paused);
    stuck.save();
    e = assertEditError(stuck, stuckSpec, 409);
    assertEquals(BackupScheduleHandler.NOT_EDITABLE, error(e).get("code").asText());
    assertEquals("PAUSED", error(e).get("backup_schedule_state").asText());

    // The Kubernetes operator manages it: edit its custom resource. Imported into the operator.
    Schedule operated = editableSchedule("operated", false);
    BackupScheduleSpec operatedSpec = specOf(operated);
    operated.setIsKubernetesOperatorControlled(true);
    e = assertEditError(operated, operatedSpec, 409);
    assertEquals(BackupScheduleHandler.OPERATOR_CONTROLLED, error(e).get("code").asText());
    assertEquals(
        operated.getScheduleUUID().toString(), error(e).get("backup_schedule_uuid").asText());
    // Created by the operator from a custom resource: only its params say so.
    Schedule fromResource = editableSchedule("from-resource", false);
    BackupScheduleSpec fromResourceSpec = specOf(fromResource);
    ObjectNode params = fromResource.getTaskParams().deepCopy();
    params.set("kubernetesResourceDetails", Json.toJson(new KubernetesResourceDetails("bs", "yb")));
    fromResource.setTaskParams(params);
    fromResource.save();
    e = assertEditError(fromResource, fromResourceSpec, 409);
    assertEquals(BackupScheduleHandler.OPERATOR_CONTROLLED, error(e).get("code").asText());

    // Another task holds it.
    Schedule held = editableSchedule("held", false);
    BackupScheduleSpec heldSpec = specOf(held);
    Schedule.modifyScheduleRunningAndSave(customer.getUuid(), held.getScheduleUUID(), true);
    e = assertEditError(held, heldSpec, 409);
    assertEquals(BackupScheduleHandler.BUSY, error(e).get("code").asText());
    assertEquals("ACTIVE", error(e).get("backup_schedule_state").asText());

    // A point-in-time-restore schedule while a task holds the universe.
    Schedule pit = editableSchedule("pit", true);
    BackupScheduleSpec pitSpec = specOf(pit);
    Universe.saveDetails(
        universe.getUniverseUUID(), u -> u.getUniverseDetails().updateInProgress = true);
    e = assertEditError(pit, pitSpec, 409);
    assertEquals(BackupScheduleHandler.UNIVERSE_LOCKED, error(e).get("code").asText());
    assertEquals(universe.getUniverseUUID().toString(), error(e).get("universe_uuid").asText());
    verify(mockCommissioner, never())
        .submit(eq(TaskType.EditBackupSchedule), any(ITaskParams.class));
  }

  @Test
  public void editMissing() throws ApiException {
    Schedule schedule = editableSchedule("daily", false);
    BackupScheduleSpec spec = specOf(schedule);
    ApiException e =
        assertThrows(
            ApiException.class,
            () ->
                backupScheduleApi.editBackupSchedule(
                    customer.getUuid(), UUID.randomUUID(), spec, null));
    assertEquals(404, e.getCode());
    // Another customer's.
    Customer other = ModelFactory.testCustomer("other-customer");
    Schedule otherSchedule =
        createBackupSchedule(other, "other", UUID.randomUUID(), UUID.randomUUID());
    assertEditError(otherSchedule, spec, 404);
  }

  private BackupSchedule pause(Schedule schedule) throws ApiException {
    return backupScheduleApi.pauseBackupSchedule(customer.getUuid(), schedule.getScheduleUUID());
  }

  private BackupSchedule resume(Schedule schedule, Boolean runBackupNow) throws ApiException {
    return backupScheduleApi.resumeBackupSchedule(
        customer.getUuid(),
        schedule.getScheduleUUID(),
        runBackupNow == null ? null : new BackupScheduleResumeSpec().runBackupNow(runBackupNow));
  }

  private Schedule reload(Schedule schedule) {
    return Schedule.getOrBadRequest(customer.getUuid(), schedule.getScheduleUUID());
  }

  @Test
  public void pauseAndResume() throws ApiException {
    Schedule schedule = editableSchedule("daily", false);

    BackupSchedule paused = pause(schedule);
    assertEquals(BackupScheduleState.BackupSchedulePaused, paused.getInfo().getState());
    assertNull(paused.getInfo().getNextBackupTime());
    assertEquals(Schedule.State.Stopped, reload(schedule).getStatus());
    // Again: nothing changes.
    assertEquals(BackupScheduleState.BackupSchedulePaused, pause(schedule).getInfo().getState());
    assertEquals(Schedule.State.Stopped, reload(schedule).getStatus());

    BackupSchedule resumed = resume(schedule, null);
    assertEquals(BackupScheduleState.BackupScheduleActive, resumed.getInfo().getState());
    assertNotNull(resumed.getInfo().getNextBackupTime());
    assertEquals(Schedule.State.Active, reload(schedule).getStatus());
    // Again: nothing changes.
    assertEquals(
        BackupScheduleState.BackupScheduleActive, resume(schedule, true).getInfo().getState());
    assertFalse(reload(schedule).isBacklogStatus());

    // A running scheduled backup doesn't block a pause: it only stops the next ones.
    ScheduleTask.create(UUID.randomUUID(), schedule.getScheduleUUID());
    assertEquals(BackupScheduleState.BackupSchedulePaused, pause(schedule).getInfo().getState());
  }

  @Test
  public void resumeRunsAnOverdueBackupWhenAsked() throws ApiException {
    Date past = new Date(System.currentTimeMillis() - DAY);
    Schedule now = editableSchedule("now", false);
    pause(now);
    now = reload(now);
    now.updateNextScheduleTaskTime(past);
    Schedule later = editableSchedule("later", false);
    pause(later);
    later = reload(later);
    later.updateNextScheduleTaskTime(past);

    resume(now, true);
    resume(later, false);

    // As v1: the overdue backup runs at the next scheduler run.
    assertTrue(reload(now).isBacklogStatus());
    assertFalse(reload(later).isBacklogStatus());
    assertTrue(reload(later).getNextScheduleTaskTime().after(new Date()));
  }

  private ApiException assertToggleError(Schedule schedule, boolean pause, int code) {
    ApiException e =
        assertThrows(
            ApiException.class,
            () -> {
              if (pause) {
                pause(schedule);
              } else {
                resume(schedule, null);
              }
            });
    assertEquals(e.getResponseBody(), code, e.getCode());
    return e;
  }

  @Test
  public void pauseAndResumeConflicts() throws ApiException {
    for (Schedule.State state :
        List.of(Schedule.State.Creating, Schedule.State.Editing, Schedule.State.Deleting)) {
      Schedule schedule = editableSchedule("busy-" + state, false);
      schedule.setStatus(state);
      schedule.save();
      for (boolean pause : List.of(true, false)) {
        ApiException e = assertToggleError(schedule, pause, 409);
        assertEquals(BackupScheduleHandler.BUSY, error(e).get("code").asText());
      }
    }

    Schedule failed = editableSchedule("failed", false);
    failed.setStatus(Schedule.State.Error);
    failed.save();
    for (boolean pause : List.of(true, false)) {
      ApiException e = assertToggleError(failed, pause, 409);
      assertEquals(BackupScheduleHandler.NOT_EDITABLE, error(e).get("code").asText());
      assertEquals("ERROR", error(e).get("backup_schedule_state").asText());
    }

    Schedule operated = editableSchedule("operated", false);
    operated.setIsKubernetesOperatorControlled(true);
    for (boolean pause : List.of(true, false)) {
      ApiException e = assertToggleError(operated, pause, 409);
      assertEquals(BackupScheduleHandler.OPERATOR_CONTROLLED, error(e).get("code").asText());
    }

    // Another task holds it: no pause, as in v1.
    Schedule held = editableSchedule("held", false);
    Schedule.modifyScheduleRunningAndSave(customer.getUuid(), held.getScheduleUUID(), true);
    ApiException e = assertToggleError(held, true, 409);
    assertEquals(BackupScheduleHandler.BUSY, error(e).get("code").asText());
    assertEquals(Schedule.State.Active, reload(held).getStatus());

    // v1's internal Paused is PAUSED: pausing it changes nothing, and it can't be resumed.
    Schedule internal = editableSchedule("internal", false);
    internal.setStatus(Schedule.State.Paused);
    internal.save();
    assertEquals(BackupScheduleState.BackupSchedulePaused, pause(internal).getInfo().getState());
    e = assertToggleError(internal, false, 409);
    assertEquals(BackupScheduleHandler.NOT_EDITABLE, error(e).get("code").asText());
    assertEquals("PAUSED", error(e).get("backup_schedule_state").asText());
    assertEquals(Schedule.State.Paused, reload(internal).getStatus());
  }

  @Test
  public void resumeWithoutRunBackupNowClearsABacklog() throws ApiException {
    // The scheduler skipped a due full and incremental backup before the pause.
    Schedule schedule = editableSchedule("backlog", false);
    schedule.updateBacklogStatus(true);
    schedule.updateIncrementBacklogStatus(true);
    pause(schedule);
    assertTrue(reload(schedule).isBacklogStatus());

    resume(schedule, false);

    assertFalse(reload(schedule).isBacklogStatus());
    assertFalse(reload(schedule).isIncrementBacklogStatus());
  }

  @Test
  public void pauseAndResumeOfAScheduleDeletedMeanwhile() {
    BackupScheduleHandler handler = app.injector().instanceOf(BackupScheduleHandler.class);
    for (boolean pause : List.of(true, false)) {
      Schedule schedule = editableSchedule("deleted-" + pause, false);
      if (!pause) {
        schedule.setStatus(Schedule.State.Stopped);
        schedule.save();
      }
      UUID bsUUID = schedule.getScheduleUUID();
      // Deleted after the handler's 404 check, before the locked update loads it.
      try (MockedStatic<Schedule> mocked = mockStatic(Schedule.class, CALLS_REAL_METHODS)) {
        mocked
            .when(() -> Schedule.getOrBadRequest(customer.getUuid(), bsUUID))
            .thenAnswer(
                invocation -> {
                  // Committed by another thread, as a concurrent delete is: this thread's
                  // transaction rolls back with the 400.
                  Thread deleter =
                      new Thread(() -> Schedule.maybeGet(bsUUID).ifPresent(Schedule::delete));
                  deleter.start();
                  deleter.join();
                  return invocation.callRealMethod();
                });
        PlatformServiceException e =
            assertThrows(
                PlatformServiceException.class,
                () -> {
                  if (pause) {
                    handler.pauseBackupSchedule(customer.getUuid(), bsUUID);
                  } else {
                    handler.resumeBackupSchedule(customer.getUuid(), bsUUID, null);
                  }
                });
        assertEquals(404, e.getHttpStatus());
      }
    }
  }

  @Test
  public void pauseAndResumeMissing() {
    Schedule missing = editableSchedule("missing", false);
    missing.delete();
    assertToggleError(missing, true, 404);
    assertToggleError(missing, false, 404);
    Schedule otherSchedule =
        createBackupSchedule(
            ModelFactory.testCustomer("other-customer"),
            "other",
            UUID.randomUUID(),
            UUID.randomUUID());
    assertToggleError(otherSchedule, true, 404);
    assertToggleError(otherSchedule, false, 404);
  }

  /** Submits of the delete task record a task with its params, as the commissioner does. */
  private void mockDeleteSubmit() {
    for (TaskType type :
        List.of(TaskType.DeleteBackupSchedule, TaskType.DeleteBackupScheduleKubernetes)) {
      when(mockCommissioner.submit(eq(type), any(ITaskParams.class)))
          .thenAnswer(
              invocation -> {
                TaskInfo taskInfo = new TaskInfo(type, null);
                taskInfo.setTaskParams(Json.toJson(invocation.getArgument(1)));
                taskInfo.setOwner("test-owner");
                taskInfo.save();
                return taskInfo.getUuid();
              });
    }
  }

  /** An incomplete edit task of the schedule, recorded as v1's edit records it. */
  private void queueEdit(Schedule schedule) {
    TaskInfo taskInfo = new TaskInfo(TaskType.EditBackupSchedule, null);
    taskInfo.setTaskParams(
        Json.newObject().put("scheduleUUID", schedule.getScheduleUUID().toString()));
    taskInfo.setOwner("test-owner");
    taskInfo.save();
    CustomerTask.create(
        customer,
        schedule.getOwnerUUID(),
        taskInfo.getUuid(),
        CustomerTask.TargetType.Schedule,
        CustomerTask.TaskType.Update,
        schedule.getScheduleName());
  }

  @Test
  public void queuedEditsAndDeletesExcludeEachOther() throws ApiException {
    mockDeleteSubmit();
    // An edit is queued: no delete.
    Schedule edited = editableSchedule("edited", false);
    queueEdit(edited);
    ApiException e = assertDeleteError(edited, 409);
    assertEquals(BackupScheduleHandler.BUSY, error(e).get("code").asText());
    // Nor another edit.
    e = assertEditError(edited, specOf(edited), 409);
    assertEquals(BackupScheduleHandler.BUSY, error(e).get("code").asText());

    // A delete is queued: no edit, pause or resume.
    Schedule deleted = editableSchedule("deleted", false);
    BackupScheduleSpec deletedSpec = specOf(deleted);
    backupScheduleApi.deleteBackupSchedule(customer.getUuid(), deleted.getScheduleUUID(), null);
    e = assertEditError(deleted, deletedSpec, 409);
    assertEquals(BackupScheduleHandler.BUSY, error(e).get("code").asText());
    e = assertToggleError(deleted, true, 409);
    assertEquals(BackupScheduleHandler.BUSY, error(e).get("code").asText());
    Schedule pausedDeleted = editableSchedule("paused-deleted", false);
    pausedDeleted.setStatus(Schedule.State.Stopped);
    pausedDeleted.save();
    backupScheduleApi.deleteBackupSchedule(
        customer.getUuid(), pausedDeleted.getScheduleUUID(), null);
    e = assertToggleError(pausedDeleted, false, 409);
    assertEquals(BackupScheduleHandler.BUSY, error(e).get("code").asText());
  }

  @Test
  public void aRepeatGetsTheQueuedKubernetesDeleteTask() throws ApiException {
    mockDeleteSubmit();
    Universe.saveDetails(
        universe.getUniverseUUID(),
        u ->
            u.getUniverseDetails().getPrimaryCluster().userIntent.providerType =
                Common.CloudType.kubernetes);
    Schedule schedule = editableSchedule("on-kubernetes", false);

    YBATask task =
        backupScheduleApi.deleteBackupSchedule(
            customer.getUuid(), schedule.getScheduleUUID(), null);
    YBATask repeat =
        backupScheduleApi.deleteBackupSchedule(
            customer.getUuid(), schedule.getScheduleUUID(), null);

    assertEquals(task.getTaskUuid(), repeat.getTaskUuid());
    verify(mockCommissioner, times(1))
        .submit(eq(TaskType.DeleteBackupScheduleKubernetes), any(ITaskParams.class));
    verify(mockCommissioner, never())
        .submit(eq(TaskType.DeleteBackupSchedule), any(ITaskParams.class));
  }

  private BackupScheduleTaskParams submittedDelete(int submits) {
    ArgumentCaptor<ITaskParams> params = ArgumentCaptor.forClass(ITaskParams.class);
    verify(mockCommissioner, times(submits))
        .submit(eq(TaskType.DeleteBackupSchedule), params.capture());
    return (BackupScheduleTaskParams) params.getValue();
  }

  private ApiException assertDeleteError(Schedule schedule, int code) {
    ApiException e =
        assertThrows(
            ApiException.class,
            () ->
                backupScheduleApi.deleteBackupSchedule(
                    customer.getUuid(), schedule.getScheduleUUID(), null));
    assertEquals(e.getResponseBody(), code, e.getCode());
    return e;
  }

  @Test
  public void deleteSubmitsTheTaskAndARepeatGetsIt() throws ApiException {
    mockDeleteSubmit();
    Schedule schedule = editableSchedule("daily", false);

    YBATask task =
        backupScheduleApi.deleteBackupSchedule(
            customer.getUuid(), schedule.getScheduleUUID(), null);

    assertEquals(schedule.getScheduleUUID(), task.getResourceUuid());
    BackupScheduleTaskParams params = submittedDelete(1);
    assertEquals(schedule.getScheduleUUID(), params.getScheduleUUID());
    assertEquals(customer.getUuid(), params.getCustomerUUID());
    // v1's delete task records its customer task against the universe.
    CustomerTask customerTask = CustomerTask.findByTaskUUID(task.getTaskUuid());
    assertEquals(CustomerTask.TaskType.Delete, customerTask.getType());
    assertEquals(CustomerTask.TargetType.Schedule, customerTask.getTargetType());

    // While the task deletes it, a repeated delete gets the same task.
    schedule = reload(schedule);
    schedule.setStatus(Schedule.State.Deleting);
    schedule.save();
    YBATask repeat =
        backupScheduleApi.deleteBackupSchedule(
            customer.getUuid(), schedule.getScheduleUUID(), null);
    assertEquals(task.getTaskUuid(), repeat.getTaskUuid());
    submittedDelete(1);

    // DELETING with no delete task running.
    TaskInfo taskInfo = TaskInfo.getOrBadRequest(task.getTaskUuid());
    taskInfo.setTaskState(TaskInfo.State.Success);
    taskInfo.save();
    ApiException e = assertDeleteError(schedule, 409);
    assertEquals(BackupScheduleHandler.BUSY, error(e).get("code").asText());
    assertEquals("DELETING", error(e).get("backup_schedule_state").asText());

    // Once the task removed it.
    schedule.delete();
    assertDeleteError(schedule, 404);
  }

  @Test
  public void aRepeatGetsTheQueuedDeleteTask() throws ApiException {
    mockDeleteSubmit();
    Schedule schedule = editableSchedule("queued", true);
    YBATask task =
        backupScheduleApi.deleteBackupSchedule(
            customer.getUuid(), schedule.getScheduleUUID(), null);

    // The task is queued: the schedule is still ACTIVE.
    assertEquals(Schedule.State.Active, reload(schedule).getStatus());
    YBATask repeat =
        backupScheduleApi.deleteBackupSchedule(
            customer.getUuid(), schedule.getScheduleUUID(), null);
    assertEquals(task.getTaskUuid(), repeat.getTaskUuid());

    // The task has started: it holds the schedule and the universe, before it sets DELETING.
    Schedule.modifyScheduleRunningAndSave(customer.getUuid(), schedule.getScheduleUUID(), true);
    Universe.saveDetails(
        universe.getUniverseUUID(), u -> u.getUniverseDetails().updateInProgress = true);
    repeat =
        backupScheduleApi.deleteBackupSchedule(
            customer.getUuid(), schedule.getScheduleUUID(), null);
    assertEquals(task.getTaskUuid(), repeat.getTaskUuid());
    submittedDelete(1);
  }

  @Test
  public void deletesPausedErrorAndOlderSchedules() throws ApiException {
    mockDeleteSubmit();
    Schedule paused = editableSchedule("paused", false);
    paused.setStatus(Schedule.State.Stopped);
    paused.save();
    backupScheduleApi.deleteBackupSchedule(customer.getUuid(), paused.getScheduleUUID(), null);
    assertEquals(paused.getScheduleUUID(), submittedDelete(1).getScheduleUUID());

    // A schedule in ERROR, as a failed create or edit leaves it.
    Schedule failed = editableSchedule("failed", false);
    failed.setStatus(Schedule.State.Error);
    failed.save();
    backupScheduleApi.deleteBackupSchedule(customer.getUuid(), failed.getScheduleUUID(), null);
    assertEquals(failed.getScheduleUUID(), submittedDelete(2).getScheduleUUID());

    // A schedule of an older backup task.
    Schedule older =
        ModelFactory.createScheduleBackup(
            customer.getUuid(), universe.getUniverseUUID(), storageConfig.getConfigUUID());
    backupScheduleApi.deleteBackupSchedule(customer.getUuid(), older.getScheduleUUID(), null);
    assertEquals(older.getScheduleUUID(), submittedDelete(3).getScheduleUUID());
  }

  @Test
  public void deleteConflicts() throws ApiException {
    mockDeleteSubmit();
    for (Schedule.State state : List.of(Schedule.State.Creating, Schedule.State.Editing)) {
      Schedule schedule = editableSchedule("in-" + state, false);
      schedule.setStatus(state);
      schedule.save();
      ApiException e = assertDeleteError(schedule, 409);
      assertEquals(BackupScheduleHandler.BUSY, error(e).get("code").asText());
    }
    // An older YBA left it in v1's internal Paused: retrying doesn't help.
    Schedule stuck = editableSchedule("stuck", false);
    stuck.setStatus(Schedule.State.Paused);
    stuck.save();
    ApiException stuckError = assertDeleteError(stuck, 409);
    assertEquals(BackupScheduleHandler.NOT_EDITABLE, error(stuckError).get("code").asText());
    assertEquals("PAUSED", error(stuckError).get("backup_schedule_state").asText());

    // Another task holds it.
    Schedule held = editableSchedule("held", false);
    Schedule.modifyScheduleRunningAndSave(customer.getUuid(), held.getScheduleUUID(), true);
    ApiException e = assertDeleteError(held, 409);
    assertEquals(BackupScheduleHandler.BUSY, error(e).get("code").asText());

    // A backup it started is running.
    Schedule running = editableSchedule("running", false);
    UUID backupTask = buildTaskInfo(null, TaskType.CreateBackup);
    TaskInfo backupInfo = TaskInfo.getOrBadRequest(backupTask);
    backupInfo.setTaskState(TaskInfo.State.Running);
    backupInfo.save();
    ScheduleTask.create(backupTask, running.getScheduleUUID());
    e = assertDeleteError(running, 409);
    assertEquals(BackupScheduleHandler.BACKUP_RUNNING, error(e).get("code").asText());
    assertEquals(backupTask.toString(), error(e).get("task_uuid").asText());

    // The Kubernetes operator manages it.
    Schedule operated = editableSchedule("operated", false);
    operated.setIsKubernetesOperatorControlled(true);
    e = assertDeleteError(operated, 409);
    assertEquals(BackupScheduleHandler.OPERATOR_CONTROLLED, error(e).get("code").asText());

    // A point-in-time-restore schedule while a task holds the universe.
    Schedule pit = editableSchedule("pit", true);
    Universe.saveDetails(
        universe.getUniverseUUID(), u -> u.getUniverseDetails().updateInProgress = true);
    e = assertDeleteError(pit, 409);
    assertEquals(BackupScheduleHandler.UNIVERSE_LOCKED, error(e).get("code").asText());
    assertEquals(universe.getUniverseUUID().toString(), error(e).get("universe_uuid").asText());
    // A schedule without point_in_time_restore doesn't wait for the universe.
    Schedule plain = editableSchedule("plain", false);
    backupScheduleApi.deleteBackupSchedule(customer.getUuid(), plain.getScheduleUUID(), null);
    assertEquals(plain.getScheduleUUID(), submittedDelete(1).getScheduleUUID());
  }

  @Test
  public void deleteIgnoresABackupWhoseCompletionWasNeverRecorded() throws ApiException {
    mockDeleteSubmit();
    // The last task has no completed time, but its task finished.
    Schedule finished = editableSchedule("finished", false);
    UUID finishedTask = buildTaskInfo(null, TaskType.CreateBackup);
    TaskInfo finishedInfo = TaskInfo.getOrBadRequest(finishedTask);
    finishedInfo.setTaskState(TaskInfo.State.Success);
    finishedInfo.save();
    ScheduleTask.create(finishedTask, finished.getScheduleUUID());
    backupScheduleApi.deleteBackupSchedule(customer.getUuid(), finished.getScheduleUUID(), null);
    assertEquals(finished.getScheduleUUID(), submittedDelete(1).getScheduleUUID());

    // Nor does one whose task is gone.
    Schedule orphaned = editableSchedule("orphaned", false);
    ScheduleTask.create(UUID.randomUUID(), orphaned.getScheduleUUID());
    backupScheduleApi.deleteBackupSchedule(customer.getUuid(), orphaned.getScheduleUUID(), null);
    assertEquals(orphaned.getScheduleUUID(), submittedDelete(2).getScheduleUUID());
  }

  @Test
  public void deleteMissing() {
    Schedule missing = editableSchedule("missing", false);
    missing.delete();
    assertDeleteError(missing, 404);
    Schedule otherSchedule =
        createBackupSchedule(
            ModelFactory.testCustomer("other-customer"),
            "other",
            UUID.randomUUID(),
            UUID.randomUUID());
    assertDeleteError(otherSchedule, 404);
    verify(mockCommissioner, never())
        .submit(eq(TaskType.DeleteBackupSchedule), any(ITaskParams.class));
  }
}
