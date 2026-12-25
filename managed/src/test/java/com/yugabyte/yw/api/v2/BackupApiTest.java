// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.api.v2;

import static org.hamcrest.MatcherAssert.assertThat;
import static org.hamcrest.Matchers.containsInAnyOrder;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotEquals;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyBoolean;
import static org.mockito.ArgumentMatchers.argThat;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.ArgumentMatchers.isNull;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import api.v2.handlers.BackupAndRestoreHandler;
import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.yugabyte.yba.v2.client.ApiClient;
import com.yugabyte.yba.v2.client.ApiException;
import com.yugabyte.yba.v2.client.ApiResponse;
import com.yugabyte.yba.v2.client.Configuration;
import com.yugabyte.yba.v2.client.api.BackupAndRestoreApi;
import com.yugabyte.yba.v2.client.models.Backup;
import com.yugabyte.yba.v2.client.models.BackupApiFilter;
import com.yugabyte.yba.v2.client.models.BackupCreateSpec;
import com.yugabyte.yba.v2.client.models.BackupInfo;
import com.yugabyte.yba.v2.client.models.BackupKeyspaceTables;
import com.yugabyte.yba.v2.client.models.BackupPagedQuerySpec;
import com.yugabyte.yba.v2.client.models.BackupScheduleDuration;
import com.yugabyte.yba.v2.client.models.BackupScheduleKeyspace;
import com.yugabyte.yba.v2.client.models.BackupScheduleTableType;
import com.yugabyte.yba.v2.client.models.BackupState;
import com.yugabyte.yba.v2.client.models.IncrementalBackupPagedQuerySpec;
import com.yugabyte.yba.v2.client.models.TimeUnitType;
import com.yugabyte.yba.v2.client.models.YBATask;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.backuprestore.BackupUtil;
import com.yugabyte.yw.common.rbac.Permission;
import com.yugabyte.yw.common.rbac.PermissionInfo.Action;
import com.yugabyte.yw.common.rbac.PermissionInfo.ResourceType;
import com.yugabyte.yw.forms.BackupRequestParams;
import com.yugabyte.yw.forms.BackupTableParams;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.Users;
import com.yugabyte.yw.models.configs.CustomerConfig;
import com.yugabyte.yw.models.helpers.TaskType;
import com.yugabyte.yw.models.helpers.TimeUnit;
import com.yugabyte.yw.models.rbac.ResourceGroup;
import com.yugabyte.yw.models.rbac.ResourceGroup.ResourceDefinition;
import com.yugabyte.yw.models.rbac.Role;
import com.yugabyte.yw.models.rbac.Role.RoleType;
import com.yugabyte.yw.models.rbac.RoleBinding;
import com.yugabyte.yw.models.rbac.RoleBinding.RoleBindingType;
import java.util.Date;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import java.util.stream.Collectors;
import org.junit.Before;
import org.junit.Test;
import org.mockito.ArgumentCaptor;
import org.yb.CommonTypes.TableType;
import play.libs.Json;

public class BackupApiTest extends FakeDBApplication {

  private Customer customer;
  private Universe universe;
  private CustomerConfig storageConfig;
  private BackupAndRestoreApi api;

  @Before
  public void setUp() {
    customer = ModelFactory.testCustomer();
    universe = ModelFactory.createUniverse(customer.getId());
    storageConfig = ModelFactory.createS3StorageConfig(customer, "backup-storage");
    Users user = ModelFactory.testUser(customer);
    ApiClient v2Client = Configuration.getDefaultApiClient();
    String basePath = String.format("http://localhost:%d/api/v2", port);
    v2Client =
        v2Client.setBasePath(basePath).addDefaultHeader("X-AUTH-TOKEN", user.createAuthToken());
    Configuration.setDefaultApiClient(v2Client);
    api = new BackupAndRestoreApi();
  }

  private com.yugabyte.yw.models.Backup fullBackup(Customer owner, UUID universeUUID, long time) {
    CustomerConfig config =
        owner.getUuid().equals(customer.getUuid())
            ? storageConfig
            : ModelFactory.createS3StorageConfig(owner, "other-storage");
    com.yugabyte.yw.models.Backup backup =
        ModelFactory.createBackup(owner.getUuid(), universeUUID, config.getConfigUUID());
    return taken(backup, time);
  }

  private com.yugabyte.yw.models.Backup incrementalBackup(
      com.yugabyte.yw.models.Backup base, long time) {
    BackupTableParams params = new BackupTableParams();
    params.storageConfigUUID = base.getStorageConfigUUID();
    params.setUniverseUUID(base.getUniverseUUID());
    params.setKeyspace("foo");
    params.setTableName("bar");
    params.tableUUID = UUID.randomUUID();
    params.baseBackupUUID = base.getBaseBackupUUID();
    return taken(com.yugabyte.yw.models.Backup.create(base.getCustomerUUID(), params), time);
  }

  // A distinct create time per backup orders the chain; rows created in one test can share one.
  private com.yugabyte.yw.models.Backup taken(com.yugabyte.yw.models.Backup backup, long time) {
    backup.setCreateTime(new Date(time));
    backup.setTaskUUID(UUID.randomUUID());
    backup.save();
    return backup;
  }

  private int getError(UUID bUUID) {
    return assertThrows(ApiException.class, () -> api.getBackup(customer.getUuid(), bUUID))
        .getCode();
  }

  private List<UUID> listByTasks(UUID... taskUUIDs) throws ApiException {
    BackupPagedQuerySpec spec = new BackupPagedQuerySpec();
    spec.offset(0).limit(10);
    if (taskUUIDs.length > 0) {
      spec.filter(new BackupApiFilter().taskUuidList(List.of(taskUUIDs)));
    }
    return api.pageListBackups(customer.getUuid(), spec).getEntities().stream()
        .map(b -> b.getInfo().getUuid())
        .collect(Collectors.toList());
  }

  @Test
  public void getsAFullBackupWithItsChain() throws ApiException {
    long now = System.currentTimeMillis();
    com.yugabyte.yw.models.Backup full = fullBackup(customer, universe.getUniverseUUID(), now);
    incrementalBackup(full, now + 1000);
    com.yugabyte.yw.models.Backup newest = incrementalBackup(full, now + 2000);
    newest.transitionState(com.yugabyte.yw.models.Backup.BackupState.Failed);

    Backup backup = api.getBackup(customer.getUuid(), full.getBackupUUID());

    assertEquals(universe.getUniverseUUID(), backup.getSpec().getUniverseUuid());
    assertEquals(customer.getUuid(), backup.getSpec().getCustomerUuid());
    assertEquals("foo", backup.getSpec().getKeyspaceTables().get(0).getKeyspace());
    BackupInfo info = backup.getInfo();
    assertEquals(full.getBackupUUID(), info.getUuid());
    assertEquals(full.getBackupUUID(), info.getBaseBackupUuid());
    assertEquals(full.getTaskUUID(), info.getTaskUuid());
    assertEquals(storageConfig.getConfigUUID(), info.getStorageConfigUuid());
    assertEquals(BackupState.BackupInProgress, info.getState());
    // The chain fields come from its newest backup.
    assertTrue(info.getHasIncrementalBackups());
    assertEquals(now + 2000, info.getLastIncrementalBackupTime().toInstant().toEpochMilli());
    assertEquals(BackupState.BackupFailed, info.getLastBackupState());
    assertTrue(info.getIsUniversePresent());
    assertTrue(info.getIsStorageConfigPresent());
  }

  @Test
  public void getsAnIncrementalBackup() throws ApiException {
    long now = System.currentTimeMillis();
    com.yugabyte.yw.models.Backup full = fullBackup(customer, universe.getUniverseUUID(), now);
    com.yugabyte.yw.models.Backup incremental = incrementalBackup(full, now + 1000);

    BackupInfo info = api.getBackup(customer.getUuid(), incremental.getBackupUUID()).getInfo();

    assertEquals(incremental.getBackupUUID(), info.getUuid());
    assertEquals(full.getBackupUUID(), info.getBaseBackupUuid());
    assertEquals(incremental.getTaskUUID(), info.getTaskUuid());
    assertTrue(info.getHasIncrementalBackups());
  }

  @Test
  public void getsABackupOfADeletedUniverseWithoutIncrements() throws ApiException {
    com.yugabyte.yw.models.Backup backup =
        fullBackup(customer, UUID.randomUUID(), System.currentTimeMillis());

    BackupInfo info = api.getBackup(customer.getUuid(), backup.getBackupUUID()).getInfo();

    assertFalse(info.getHasIncrementalBackups());
    assertEquals(
        backup.getCreateTime().getTime(),
        info.getLastIncrementalBackupTime().toInstant().toEpochMilli());
    assertEquals(BackupState.BackupInProgress, info.getLastBackupState());
    assertFalse(info.getIsUniversePresent());
    assertTrue(info.getIsStorageConfigPresent());
  }

  @Test
  public void getMissing() {
    assertEquals(404, getError(UUID.randomUUID()));

    // Nor is another customer's backup found.
    Customer other = ModelFactory.testCustomer("other-customer");
    Universe otherUniverse = ModelFactory.createUniverse("other-universe", other.getId());
    com.yugabyte.yw.models.Backup otherBackup =
        fullBackup(other, otherUniverse.getUniverseUUID(), System.currentTimeMillis());
    assertEquals(404, getError(otherBackup.getBackupUUID()));

    // Nor the row an older restore task left in the backup table.
    com.yugabyte.yw.models.Backup restoreRow =
        ModelFactory.restoreBackup(
            customer.getUuid(), universe.getUniverseUUID(), storageConfig.getConfigUUID());
    assertEquals(404, getError(restoreRow.getBackupUUID()));

    // Nor an xCluster bootstrap backup that is still hidden.
    com.yugabyte.yw.models.Backup hidden =
        fullBackup(customer, universe.getUniverseUUID(), System.currentTimeMillis());
    hidden.setHidden(true);
    hidden.save();
    assertEquals(404, getError(hidden.getBackupUUID()));
  }

  @Test
  public void listFiltersByTask() throws ApiException {
    long now = System.currentTimeMillis();
    com.yugabyte.yw.models.Backup full = fullBackup(customer, universe.getUniverseUUID(), now);
    com.yugabyte.yw.models.Backup incremental = incrementalBackup(full, now + 1000);
    com.yugabyte.yw.models.Backup unrelated =
        fullBackup(customer, universe.getUniverseUUID(), now + 2000);

    // Without the filter, only full backups.
    assertThat(listByTasks(), containsInAnyOrder(full.getBackupUUID(), unrelated.getBackupUUID()));
    // The task that took an incremental backup finds it.
    assertEquals(List.of(incremental.getBackupUUID()), listByTasks(incremental.getTaskUUID()));
    assertThat(
        listByTasks(full.getTaskUUID(), incremental.getTaskUUID()),
        containsInAnyOrder(full.getBackupUUID(), incremental.getBackupUUID()));
    assertEquals(List.of(), listByTasks(UUID.randomUUID()));

    // Another customer's backup of the same task isn't listed.
    Customer other = ModelFactory.testCustomer("other-customer");
    Universe otherUniverse = ModelFactory.createUniverse("other-universe", other.getId());
    com.yugabyte.yw.models.Backup otherBackup =
        fullBackup(other, otherUniverse.getUniverseUUID(), now);
    otherBackup.setTaskUUID(full.getTaskUUID());
    otherBackup.save();
    assertEquals(List.of(full.getBackupUUID()), listByTasks(full.getTaskUUID()));
  }

  @Test
  public void listsMapEachRowsOwnChain() throws ApiException {
    long now = System.currentTimeMillis();
    com.yugabyte.yw.models.Backup chained = fullBackup(customer, universe.getUniverseUUID(), now);
    incrementalBackup(chained, now + 1000);
    com.yugabyte.yw.models.Backup newest = incrementalBackup(chained, now + 2000);
    newest.transitionState(com.yugabyte.yw.models.Backup.BackupState.Failed);
    com.yugabyte.yw.models.Backup alone = fullBackup(customer, universe.getUniverseUUID(), now);
    com.yugabyte.yw.models.Backup orphan = fullBackup(customer, UUID.randomUUID(), now);

    BackupPagedQuerySpec spec = new BackupPagedQuerySpec();
    spec.offset(0).limit(10);
    Map<UUID, BackupInfo> infos =
        api.pageListBackups(customer.getUuid(), spec).getEntities().stream()
            .collect(Collectors.toMap(b -> b.getInfo().getUuid(), Backup::getInfo));

    BackupInfo chainedInfo = infos.get(chained.getBackupUUID());
    assertTrue(chainedInfo.getHasIncrementalBackups());
    assertEquals(BackupState.BackupFailed, chainedInfo.getLastBackupState());
    assertEquals(now + 2000, chainedInfo.getLastIncrementalBackupTime().toInstant().toEpochMilli());
    BackupInfo aloneInfo = infos.get(alone.getBackupUUID());
    assertFalse(aloneInfo.getHasIncrementalBackups());
    assertEquals(BackupState.BackupInProgress, aloneInfo.getLastBackupState());
    assertTrue(aloneInfo.getIsUniversePresent());
    assertFalse(infos.get(orphan.getBackupUUID()).getIsUniversePresent());

    // Every row of the incremental list belongs to the one chain.
    IncrementalBackupPagedQuerySpec chainSpec = new IncrementalBackupPagedQuerySpec();
    chainSpec.offset(0).limit(10);
    List<BackupInfo> chain =
        api
            .pageListIncrementalBackups(customer.getUuid(), chained.getBackupUUID(), chainSpec)
            .getEntities()
            .stream()
            .map(Backup::getInfo)
            .collect(Collectors.toList());
    assertEquals(3, chain.size());
    for (BackupInfo info : chain) {
      assertTrue(info.getHasIncrementalBackups());
      assertEquals(BackupState.BackupFailed, info.getLastBackupState());
    }
  }

  @Test
  public void masksStorageLocationsWhenFeaturesHideThem() throws ApiException {
    long now = System.currentTimeMillis();
    com.yugabyte.yw.models.Backup full = fullBackup(customer, universe.getUniverseUUID(), now);
    BackupUtil.RegionLocations region = new BackupUtil.RegionLocations();
    region.REGION = "region-1";
    region.LOCATION = "s3://bucket/region-1";
    BackupTableParams params = full.getBackupInfo();
    params.regionLocations = List.of(region);
    full.setBackupInfo(params);
    full.save();
    incrementalBackup(full, now + 1000);

    BackupKeyspaceTables tables =
        api.getBackup(customer.getUuid(), full.getBackupUUID())
            .getSpec()
            .getKeyspaceTables()
            .get(0);
    assertEquals(full.getBackupInfo().storageLocation, tables.getDefaultLocation());
    assertEquals("s3://bucket/region-1", tables.getPerRegionLocations().get(0).getLocation());

    customer.upsertFeatures(
        Json.parse("{\"universes\":{\"details\":{\"backups\":{\"storageLocation\":\"hidden\"}}}}"));

    tables =
        api.getBackup(customer.getUuid(), full.getBackupUUID())
            .getSpec()
            .getKeyspaceTables()
            .get(0);
    assertEquals(BackupUtil.MASKED_STORAGE_LOCATION, tables.getDefaultLocation());
    assertEquals(
        BackupUtil.MASKED_STORAGE_LOCATION, tables.getPerRegionLocations().get(0).getLocation());
    assertEquals("region-1", tables.getPerRegionLocations().get(0).getRegion());

    BackupPagedQuerySpec spec = new BackupPagedQuerySpec();
    spec.offset(0).limit(10);
    for (Backup listed : api.pageListBackups(customer.getUuid(), spec).getEntities()) {
      assertEquals(
          BackupUtil.MASKED_STORAGE_LOCATION,
          listed.getSpec().getKeyspaceTables().get(0).getDefaultLocation());
    }
    IncrementalBackupPagedQuerySpec chainSpec = new IncrementalBackupPagedQuerySpec();
    chainSpec.offset(0).limit(10);
    List<Backup> chain =
        api.pageListIncrementalBackups(customer.getUuid(), full.getBackupUUID(), chainSpec)
            .getEntities();
    assertEquals(2, chain.size());
    for (Backup listed : chain) {
      assertEquals(
          BackupUtil.MASKED_STORAGE_LOCATION,
          listed.getSpec().getKeyspaceTables().get(0).getDefaultLocation());
    }
  }

  private BackupCreateSpec createSpec() {
    return new BackupCreateSpec()
        .universeUuid(universe.getUniverseUUID())
        .storageConfigUuid(storageConfig.getConfigUUID())
        .backupType(BackupScheduleTableType.BackupScheduleTableTypeYSQL);
  }

  private static JsonNode error(ApiException e) {
    return Json.parse(e.getResponseBody()).get("error");
  }

  private ApiException createError(BackupCreateSpec spec, int status) {
    ApiException e =
        assertThrows(ApiException.class, () -> api.createBackup(customer.getUuid(), spec, null));
    assertEquals(status, e.getCode());
    return e;
  }

  private void assertCreateError(BackupCreateSpec spec, int status, String code) {
    assertEquals(code, error(createError(spec, status)).get("code").asText());
  }

  private BackupRequestParams submittedCreate(int times) {
    ArgumentCaptor<BackupRequestParams> params = ArgumentCaptor.forClass(BackupRequestParams.class);
    verify(mockBackupHelper, times(times))
        .createBackupTask(eq(customer.getUuid()), params.capture());
    return params.getValue();
  }

  private Universe ybcUniverse() {
    return ModelFactory.createUniverse(
        "ybc-" + UUID.randomUUID(),
        UUID.randomUUID(),
        customer.getId(),
        CloudType.aws,
        null,
        null,
        true);
  }

  @Test
  public void createSubmitsTheTaskWithTheNewBackupUuid() throws ApiException {
    UUID taskUUID = UUID.randomUUID();
    when(mockBackupHelper.createBackupTask(eq(customer.getUuid()), any())).thenReturn(taskUUID);
    UUID tableUUID = UUID.randomUUID();
    BackupCreateSpec spec =
        createSpec()
            .backupType(BackupScheduleTableType.BackupScheduleTableTypeYCQL)
            .keyspaces(
                List.of(new BackupScheduleKeyspace().keyspace("ks").tableUuids(List.of(tableUUID))))
            .retention(new BackupScheduleDuration().amount(2L).unit(TimeUnitType.DAYS))
            .sse(true)
            .useTablespaces(true);

    ApiResponse<YBATask> response = api.createBackupWithHttpInfo(customer.getUuid(), spec, null);

    assertEquals(202, response.getStatusCode());
    YBATask task = response.getData();
    assertEquals(taskUUID, task.getTaskUuid());
    BackupRequestParams params = submittedCreate(1);
    assertEquals(task.getResourceUuid(), params.newBackupUUID);
    assertEquals(universe.getUniverseUUID(), params.getUniverseUUID());
    assertEquals(storageConfig.getConfigUUID(), params.storageConfigUUID);
    assertEquals(TableType.YQL_TABLE_TYPE, params.backupType);
    assertEquals("ks", params.keyspaceTableList.get(0).keyspace);
    assertEquals(List.of(tableUUID), params.keyspaceTableList.get(0).tableUUIDList);
    assertEquals(2 * 24 * 3600_000L, params.timeBeforeDelete);
    assertEquals(TimeUnit.DAYS, params.expiryTimeUnit);
    assertTrue(params.sse);
    assertTrue(params.useTablespaces);
    assertNull(params.baseBackupUUID);
    // The task creates the backup; until then there is none.
    assertEquals(404, getError(task.getResourceUuid()));
  }

  @Test
  public void createChecksTheRequest() {
    assertEquals(
        400,
        createError(
                createSpec().backupType(BackupScheduleTableType.BackupScheduleTableTypeREDIS), 400)
            .getCode());
    createError(createSpec().keyspaces(List.of(new BackupScheduleKeyspace())), 400);
    createError(createSpec().keyspaces(List.of(new BackupScheduleKeyspace().keyspace(" "))), 400);
    createError(createSpec().backupType(null), 400);
    createError(
        createSpec()
            .retention(new BackupScheduleDuration().amount(1L).unit(TimeUnitType.NANOSECONDS)),
        400);
    createError(
        createSpec()
            .retention(
                new BackupScheduleDuration().amount(Long.MAX_VALUE).unit(TimeUnitType.YEARS)),
        400);
    createError(createSpec().universeUuid(UUID.randomUUID()), 404);
    Customer other = ModelFactory.testCustomer("other-customer");
    Universe otherUniverse = ModelFactory.createUniverse("other-universe", other.getId());
    createError(createSpec().universeUuid(otherUniverse.getUniverseUUID()), 404);
    createError(createSpec().storageConfigUuid(UUID.randomUUID()), 404);
    createError(
        createSpec()
            .baseBackupUuid(UUID.randomUUID())
            .universeUuid(ybcUniverse().getUniverseUUID()),
        404);

    storageConfig.setState(CustomerConfig.ConfigState.QueuedForDeletion);
    storageConfig.save();
    assertCreateError(createSpec(), 409, BackupAndRestoreHandler.STORAGE_CONFIG_NOT_ACTIVE);
    storageConfig.setState(CustomerConfig.ConfigState.Active);
    storageConfig.save();

    Universe.saveDetails(
        universe.getUniverseUUID(), u -> u.getUniverseDetails().updateInProgress = true);
    assertCreateError(createSpec(), 409, BackupAndRestoreHandler.UNIVERSE_LOCKED);
    verify(mockBackupHelper, never()).createBackupTask(any(), any());
  }

  @Test
  public void createRefusesWhatTheUniverseCantTake() {
    // Without YB-Controller: no incremental or point-in-time-restore backup.
    assertCreateError(
        createSpec().pointInTimeRestore(true), 422, BackupAndRestoreHandler.YBC_REQUIRED);
    com.yugabyte.yw.models.Backup full =
        fullBackup(customer, universe.getUniverseUUID(), System.currentTimeMillis());
    assertCreateError(
        createSpec().baseBackupUuid(full.getBackupUUID()),
        422,
        BackupAndRestoreHandler.YBC_REQUIRED);

    Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> u.getUniverseDetails().getPrimaryCluster().userIntent.enableYCQL = false);
    assertCreateError(
        createSpec().backupType(BackupScheduleTableType.BackupScheduleTableTypeYCQL),
        422,
        BackupAndRestoreHandler.BACKUP_TYPE_DISABLED);

    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    universe.updateConfig(Map.of(Universe.TAKE_BACKUPS, "false"));
    universe.save();
    assertCreateError(createSpec(), 422, BackupAndRestoreHandler.BACKUPS_DISABLED);
    verify(mockBackupHelper, never()).createBackupTask(any(), any());
  }

  @Test
  public void createAnIncrementalBackup() throws ApiException {
    when(mockBackupHelper.createBackupTask(eq(customer.getUuid()), any()))
        .thenReturn(UUID.randomUUID());
    Universe ybc = ybcUniverse();
    long now = System.currentTimeMillis();
    com.yugabyte.yw.models.Backup base = fullBackup(customer, ybc.getUniverseUUID(), now);
    BackupCreateSpec spec =
        createSpec().universeUuid(ybc.getUniverseUUID()).baseBackupUuid(base.getBackupUUID());

    // Not before the chain has a completed backup.
    assertCreateError(spec, 422, BackupAndRestoreHandler.NO_COMPLETED_BACKUP_IN_CHAIN);
    base.transitionState(com.yugabyte.yw.models.Backup.BackupState.Completed);

    // Only a full backup of the same universe and storage configuration.
    com.yugabyte.yw.models.Backup incremental = incrementalBackup(base, now + 1000);
    assertCreateError(
        spec.baseBackupUuid(incremental.getBackupUUID()),
        422,
        BackupAndRestoreHandler.BASE_BACKUP_MISMATCH);
    com.yugabyte.yw.models.Backup ofAnother =
        fullBackup(customer, ybcUniverse().getUniverseUUID(), now);
    ofAnother.transitionState(com.yugabyte.yw.models.Backup.BackupState.Completed);
    assertCreateError(
        spec.baseBackupUuid(ofAnother.getBackupUUID()),
        422,
        BackupAndRestoreHandler.BASE_BACKUP_MISMATCH);
    CustomerConfig otherConfig = ModelFactory.createS3StorageConfig(customer, "other-config");
    assertCreateError(
        spec.baseBackupUuid(base.getBackupUUID()).storageConfigUuid(otherConfig.getConfigUUID()),
        422,
        BackupAndRestoreHandler.BASE_BACKUP_MISMATCH);

    YBATask task =
        api.createBackup(
            customer.getUuid(), spec.storageConfigUuid(storageConfig.getConfigUUID()), null);
    BackupRequestParams params = submittedCreate(1);
    assertEquals(base.getBackupUUID(), params.baseBackupUUID);
    assertEquals(task.getResourceUuid(), params.newBackupUUID);
  }

  private ApiException deleteError(UUID bUUID, UUID storageConfigUUID, int status) {
    ApiException e =
        assertThrows(
            ApiException.class,
            () -> api.deleteBackup(customer.getUuid(), bUUID, storageConfigUUID, null));
    assertEquals(status, e.getCode());
    return e;
  }

  private void assertDeleteError(UUID bUUID, int status, String code, String field, Object value) {
    JsonNode error = error(deleteError(bUUID, null, status));
    assertEquals(code, error.get("code").asText());
    assertEquals(String.valueOf(value), error.get(field).asText());
  }

  private com.yugabyte.yw.models.Backup completed(com.yugabyte.yw.models.Backup backup) {
    backup.transitionState(com.yugabyte.yw.models.Backup.BackupState.Completed);
    return backup;
  }

  @Test
  public void deleteSubmitsTheTask() throws ApiException {
    UUID taskUUID = UUID.randomUUID();
    when(mockBackupHelper.submitDeleteBackupTask(any(), any(), anyBoolean(), any(), any(), any()))
        .thenReturn(taskUUID);
    com.yugabyte.yw.models.Backup backup =
        completed(fullBackup(customer, universe.getUniverseUUID(), System.currentTimeMillis()));

    ApiResponse<YBATask> response =
        api.deleteBackupWithHttpInfo(customer.getUuid(), backup.getBackupUUID(), null, null);

    assertEquals(202, response.getStatusCode());
    assertEquals(taskUUID, response.getData().getTaskUuid());
    assertEquals(backup.getBackupUUID(), response.getData().getResourceUuid());
    verify(mockBackupHelper)
        .submitDeleteBackupTask(
            argThat(c -> c.getUuid().equals(customer.getUuid())),
            argThat(b -> b.getBackupUUID().equals(backup.getBackupUUID())),
            eq(false),
            isNull(),
            eq(universe.getUniverseUUID()),
            isNull());

    // An override goes to the task, which records it; the request doesn't.
    CustomerConfig override = ModelFactory.createS3StorageConfig(customer, "override");
    api.deleteBackup(customer.getUuid(), backup.getBackupUUID(), override.getConfigUUID(), null);
    verify(mockBackupHelper)
        .submitDeleteBackupTask(
            any(), any(), eq(false), eq(override.getConfigUUID()), any(), any());
    backup.refresh();
    assertEquals(storageConfig.getConfigUUID(), backup.getStorageConfigUUID());
  }

  @Test
  public void deleteRefuses() {
    long now = System.currentTimeMillis();
    deleteError(UUID.randomUUID(), null, 404);
    Customer other = ModelFactory.testCustomer("other-customer");
    Universe otherUniverse = ModelFactory.createUniverse("other-universe", other.getId());
    deleteError(fullBackup(other, otherUniverse.getUniverseUUID(), now).getBackupUUID(), null, 404);
    com.yugabyte.yw.models.Backup hidden =
        completed(fullBackup(customer, universe.getUniverseUUID(), now));
    hidden.setHidden(true);
    hidden.save();
    deleteError(hidden.getBackupUUID(), null, 404);

    com.yugabyte.yw.models.Backup running = fullBackup(customer, universe.getUniverseUUID(), now);
    assertDeleteError(
        running.getBackupUUID(),
        409,
        BackupAndRestoreHandler.BACKUP_IN_PROGRESS,
        "backup_uuid",
        running.getBackupUUID());

    // A full backup whose incremental backup is being taken.
    com.yugabyte.yw.models.Backup full =
        completed(fullBackup(customer, universe.getUniverseUUID(), now));
    com.yugabyte.yw.models.Backup taking = incrementalBackup(full, now + 1000);
    assertDeleteError(
        full.getBackupUUID(),
        409,
        BackupAndRestoreHandler.BACKUP_IN_PROGRESS,
        "backup_uuid",
        taking.getBackupUUID());
    taking.transitionState(com.yugabyte.yw.models.Backup.BackupState.Completed);
    assertDeleteError(
        taking.getBackupUUID(),
        422,
        BackupAndRestoreHandler.INCREMENTAL_BACKUP_NOT_DELETABLE,
        "base_backup_uuid",
        full.getBackupUUID());

    com.yugabyte.yw.models.Backup queued =
        completed(fullBackup(customer, universe.getUniverseUUID(), now));
    queued.transitionState(com.yugabyte.yw.models.Backup.BackupState.QueuedForDeletion);
    assertDeleteError(
        queued.getBackupUUID(),
        409,
        BackupAndRestoreHandler.BACKUP_DELETING,
        "backup_state",
        com.yugabyte.yw.models.Backup.BackupState.QueuedForDeletion);

    com.yugabyte.yw.models.Backup noConfig =
        completed(fullBackup(customer, universe.getUniverseUUID(), now));
    UUID goneConfig = UUID.randomUUID();
    noConfig.setStorageConfigUUID(goneConfig);
    noConfig.save();
    assertDeleteError(
        noConfig.getBackupUUID(),
        422,
        BackupAndRestoreHandler.STORAGE_CONFIG_NOT_FOUND,
        "storage_config_uuid",
        goneConfig);
    deleteError(noConfig.getBackupUUID(), UUID.randomUUID(), 404);
    verify(mockBackupHelper, never())
        .submitDeleteBackupTask(any(), any(), anyBoolean(), any(), any(), any());
  }

  private UUID deleteTaskOf(
      com.yugabyte.yw.models.Backup backup, TaskType type, UUID storageConfigUUID) {
    UUID taskUUID = buildTaskInfo(null, type);
    TaskInfo taskInfo = TaskInfo.getOrBadRequest(taskUUID);
    ObjectNode params =
        Json.newObject()
            .put("customerUUID", customer.getUuid().toString())
            .put("backupUUID", backup.getBackupUUID().toString());
    if (storageConfigUUID != null) {
      params.put("storageConfigUUID", storageConfigUUID.toString());
    }
    taskInfo.setTaskParams(params);
    taskInfo.setTaskState(TaskInfo.State.Running);
    taskInfo.save();
    return taskUUID;
  }

  @Test
  public void aRepeatDeleteGetsTheTaskStillQueueingIt() throws ApiException {
    long now = System.currentTimeMillis();
    com.yugabyte.yw.models.Backup full =
        completed(fullBackup(customer, universe.getUniverseUUID(), now));
    com.yugabyte.yw.models.Backup failed = incrementalBackup(full, now + 1000);
    failed.transitionState(com.yugabyte.yw.models.Backup.BackupState.Failed);
    UUID queueing = deleteTaskOf(full, TaskType.DeleteBackupYb, null);

    YBATask repeat = api.deleteBackup(customer.getUuid(), full.getBackupUUID(), null, null);
    assertEquals(queueing, repeat.getTaskUuid());
    assertEquals(full.getBackupUUID(), repeat.getResourceUuid());
    // The full backup's delete also deletes its incremental backups.
    YBATask ofIncremental =
        api.deleteBackup(customer.getUuid(), failed.getBackupUUID(), null, null);
    assertEquals(queueing, ofIncremental.getTaskUuid());
    // Not with another storage configuration than the task deletes the files with.
    CustomerConfig override = ModelFactory.createS3StorageConfig(customer, "override");
    JsonNode error = error(deleteError(full.getBackupUUID(), override.getConfigUUID(), 409));
    assertEquals(BackupAndRestoreHandler.BACKUP_DELETING, error.get("code").asText());
    assertEquals(queueing.toString(), error.get("task_uuid").asText());

    // v1's older delete deletes the backup itself, queuing nothing: not a task to return.
    com.yugabyte.yw.models.Backup v1Deleting =
        completed(fullBackup(customer, universe.getUniverseUUID(), now));
    UUID v1Task = deleteTaskOf(v1Deleting, TaskType.DeleteBackup, null);
    error = error(deleteError(v1Deleting.getBackupUUID(), null, 409));
    assertEquals(BackupAndRestoreHandler.BACKUP_DELETING, error.get("code").asText());
    assertEquals(v1Task.toString(), error.get("task_uuid").asText());
    // v1 deleteYb writes its override into the backup and submits the task without it.
    com.yugabyte.yw.models.Backup overridden =
        completed(fullBackup(customer, universe.getUniverseUUID(), now));
    BackupTableParams info = overridden.getBackupInfo();
    info.storageConfigUUID = override.getConfigUUID();
    overridden.updateBackupInfo(info);
    UUID v1YbTask = deleteTaskOf(overridden, TaskType.DeleteBackupYb, null);
    assertEquals(
        v1YbTask,
        api.deleteBackup(
                customer.getUuid(), overridden.getBackupUUID(), override.getConfigUUID(), null)
            .getTaskUuid());
    verify(mockBackupHelper, never())
        .submitDeleteBackupTask(any(), any(), anyBoolean(), any(), any(), any());

    // Not a universe destroy's subtask, which the task API doesn't know: this delete submits its
    // own task.
    when(mockBackupHelper.submitDeleteBackupTask(any(), any(), anyBoolean(), any(), any(), any()))
        .thenReturn(UUID.randomUUID());
    com.yugabyte.yw.models.Backup destroying =
        completed(fullBackup(customer, universe.getUniverseUUID(), now));
    UUID subtask = deleteTaskOf(destroying, TaskType.DeleteBackupYb, null);
    TaskInfo subtaskInfo = TaskInfo.getOrBadRequest(subtask);
    subtaskInfo.setParentUuid(buildTaskInfo(null, TaskType.DestroyUniverse));
    subtaskInfo.save();
    assertNotEquals(
        subtask,
        api.deleteBackup(customer.getUuid(), destroying.getBackupUUID(), null, null).getTaskUuid());

    // Once a task has queued it, there is no task to return.
    com.yugabyte.yw.models.Backup queued =
        completed(fullBackup(customer, universe.getUniverseUUID(), now));
    queued.transitionState(com.yugabyte.yw.models.Backup.BackupState.QueuedForDeletion);
    assertDeleteError(
        queued.getBackupUUID(),
        409,
        BackupAndRestoreHandler.BACKUP_DELETING,
        "backup_state",
        com.yugabyte.yw.models.Backup.BackupState.QueuedForDeletion);
  }

  @Test
  public void deleteChecksTheStorageConfigOverride() {
    com.yugabyte.yw.models.Backup backup =
        completed(fullBackup(customer, universe.getUniverseUUID(), System.currentTimeMillis()));
    BackupTableParams info = backup.getBackupInfo();
    info.storageConfigType = com.yugabyte.yw.models.Backup.StorageConfigType.S3;
    backup.setBackupInfo(info);
    backup.save();

    CustomerConfig inactive = ModelFactory.createS3StorageConfig(customer, "inactive");
    inactive.setState(CustomerConfig.ConfigState.QueuedForDeletion);
    inactive.save();
    JsonNode error = error(deleteError(backup.getBackupUUID(), inactive.getConfigUUID(), 409));
    assertEquals(BackupAndRestoreHandler.STORAGE_CONFIG_NOT_ACTIVE, error.get("code").asText());

    CustomerConfig gcs = ModelFactory.createGcsStorageConfig(customer, "gcs");
    error = error(deleteError(backup.getBackupUUID(), gcs.getConfigUUID(), 422));
    assertEquals(BackupAndRestoreHandler.STORAGE_CONFIG_TYPE_MISMATCH, error.get("code").asText());
    verify(mockBackupHelper, never())
        .submitDeleteBackupTask(any(), any(), anyBoolean(), any(), any(), any());
  }

  @Test
  public void aRoleScopedToTheUniverseCanCreateAndDelete() throws ApiException {
    mutableConfigFactory.globalRuntimeConf().setValue("yb.rbac.use_new_authz", "true");
    try {
      Users scoped = ModelFactory.testUser(customer, "scoped@customer.com", Users.Role.ConnectOnly);
      Role role =
          Role.create(
              customer.getUuid(),
              "backup-universe",
              "Backs up one universe",
              RoleType.Custom,
              new HashSet<>(
                  List.of(
                      new Permission(ResourceType.UNIVERSE, Action.BACKUP_RESTORE),
                      new Permission(ResourceType.OTHER, Action.DELETE))));
      ResourceDefinition universes =
          ResourceDefinition.builder()
              .resourceType(ResourceType.UNIVERSE)
              .resourceUUIDSet(new HashSet<>(List.of(universe.getUniverseUUID())))
              .build();
      ResourceDefinition customers =
          ResourceDefinition.builder()
              .resourceType(ResourceType.OTHER)
              .resourceUUIDSet(new HashSet<>(List.of(customer.getUuid())))
              .build();
      RoleBinding.create(
          scoped,
          RoleBindingType.Custom,
          role,
          new ResourceGroup(new HashSet<>(List.of(universes, customers))));
      ApiClient client =
          new ApiClient()
              .setBasePath(String.format("http://localhost:%d/api/v2", port))
              .addDefaultHeader("X-AUTH-TOKEN", scoped.createAuthToken());
      BackupAndRestoreApi scopedApi = new BackupAndRestoreApi(client);
      when(mockBackupHelper.createBackupTask(eq(customer.getUuid()), any()))
          .thenReturn(UUID.randomUUID());
      when(mockBackupHelper.submitDeleteBackupTask(any(), any(), anyBoolean(), any(), any(), any()))
          .thenReturn(UUID.randomUUID());
      long now = System.currentTimeMillis();
      Universe outside = ModelFactory.createUniverse("outside", customer.getId());

      // The universe of the request body, which v2 spells universe_uuid.
      scopedApi.createBackup(customer.getUuid(), createSpec(), null);
      ApiException denied =
          assertThrows(
              ApiException.class,
              () ->
                  scopedApi.createBackup(
                      customer.getUuid(),
                      createSpec().universeUuid(outside.getUniverseUUID()),
                      null));
      assertEquals(401, denied.getCode());

      // The universe of the backup row.
      com.yugabyte.yw.models.Backup mine =
          completed(fullBackup(customer, universe.getUniverseUUID(), now));
      scopedApi.deleteBackup(customer.getUuid(), mine.getBackupUUID(), null, null);
      com.yugabyte.yw.models.Backup notMine =
          completed(fullBackup(customer, outside.getUniverseUUID(), now));
      denied =
          assertThrows(
              ApiException.class,
              () ->
                  scopedApi.deleteBackup(customer.getUuid(), notMine.getBackupUUID(), null, null));
      assertEquals(401, denied.getCode());
    } finally {
      mutableConfigFactory.globalRuntimeConf().setValue("yb.rbac.use_new_authz", "false");
    }
  }
}
