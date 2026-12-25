// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.api.v2;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import api.v2.handlers.BackupAndRestoreHandler;
import com.fasterxml.jackson.databind.JsonNode;
import com.yugabyte.yba.v2.client.ApiClient;
import com.yugabyte.yba.v2.client.ApiException;
import com.yugabyte.yba.v2.client.ApiResponse;
import com.yugabyte.yba.v2.client.Configuration;
import com.yugabyte.yba.v2.client.api.BackupAndRestoreApi;
import com.yugabyte.yba.v2.client.models.RestoreApiFilter;
import com.yugabyte.yba.v2.client.models.RestoreCreateSpec;
import com.yugabyte.yba.v2.client.models.RestoreInfo;
import com.yugabyte.yba.v2.client.models.RestoreItemSpec;
import com.yugabyte.yba.v2.client.models.RestorePagedQuerySpec;
import com.yugabyte.yba.v2.client.models.YBATask;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.forms.BackupTableParams;
import com.yugabyte.yw.forms.RestoreBackupParams;
import com.yugabyte.yw.forms.RestoreBackupParams.BackupStorageInfo;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.SoftwareUpgradeState;
import com.yugabyte.yw.models.Backup;
import com.yugabyte.yw.models.Backup.BackupCategory;
import com.yugabyte.yw.models.Backup.BackupState;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.KmsConfig;
import com.yugabyte.yw.models.Restore;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.Users;
import com.yugabyte.yw.models.configs.CustomerConfig;
import java.util.ArrayList;
import java.util.List;
import java.util.UUID;
import java.util.stream.Collectors;
import org.junit.Before;
import org.junit.Test;
import org.mockito.ArgumentCaptor;
import org.yb.CommonTypes.TableType;
import play.libs.Json;

public class RestoreApiTest extends FakeDBApplication {

  private Customer customer;
  private Universe universe;
  private CustomerConfig storageConfig;
  private BackupAndRestoreApi api;
  private UUID taskUUID;

  @Before
  public void setUp() {
    customer = ModelFactory.testCustomer();
    universe = ModelFactory.createUniverse(customer.getId());
    storageConfig = ModelFactory.createS3StorageConfig(customer, "restore-storage");
    Users user = ModelFactory.testUser(customer);
    ApiClient v2Client = Configuration.getDefaultApiClient();
    String basePath = String.format("http://localhost:%d/api/v2", port);
    v2Client =
        v2Client.setBasePath(basePath).addDefaultHeader("X-AUTH-TOKEN", user.createAuthToken());
    Configuration.setDefaultApiClient(v2Client);
    api = new BackupAndRestoreApi();
    // The real createRestoreTask picks the restore's UUID; BackupHelper is a mock here.
    taskUUID = UUID.randomUUID();
    when(mockBackupHelper.createRestoreTask(eq(customer.getUuid()), any()))
        .thenAnswer(
            invocation -> {
              RestoreBackupParams params = invocation.getArgument(1);
              params.prefixUUID = UUID.randomUUID();
              return taskUUID;
            });
  }

  /** A completed YSQL backup of the universe with one piece per database. */
  private Backup backupOf(String... databases) {
    BackupTableParams params = new BackupTableParams();
    params.storageConfigUUID = storageConfig.getConfigUUID();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.backupType = TableType.PGSQL_TABLE_TYPE;
    params.backupList = new ArrayList<>();
    for (String database : databases) {
      BackupTableParams piece = new BackupTableParams();
      piece.setKeyspace(database);
      piece.storageLocation = "s3://bucket/univ/" + database;
      piece.storageConfigUUID = storageConfig.getConfigUUID();
      params.backupList.add(piece);
    }
    Backup backup = Backup.create(customer.getUuid(), params);
    backup.transitionState(BackupState.Completed);
    return backup;
  }

  private RestoreCreateSpec spec(Backup backup) {
    return new RestoreCreateSpec()
        .backupUuid(backup.getBackupUUID())
        .universeUuid(universe.getUniverseUUID());
  }

  private RestoreBackupParams submitted() {
    ArgumentCaptor<RestoreBackupParams> params = ArgumentCaptor.forClass(RestoreBackupParams.class);
    verify(mockBackupHelper, times(1)).createRestoreTask(eq(customer.getUuid()), params.capture());
    return params.getValue();
  }

  private ApiException createError(RestoreCreateSpec spec, int status) {
    ApiException e =
        assertThrows(ApiException.class, () -> api.createRestore(customer.getUuid(), spec, null));
    assertEquals(status, e.getCode());
    return e;
  }

  private void assertCreateError(RestoreCreateSpec spec, int status, String code) {
    JsonNode error = Json.parse(createError(spec, status).getResponseBody()).get("error");
    assertEquals(code, error.get("code").asText());
  }

  @Test
  public void createRestoresEveryKeyspaceByDefault() throws ApiException {
    Backup backup = backupOf("db1", "db2");

    ApiResponse<YBATask> response =
        api.createRestoreWithHttpInfo(customer.getUuid(), spec(backup), null);

    assertEquals(202, response.getStatusCode());
    assertEquals(taskUUID, response.getData().getTaskUuid());
    RestoreBackupParams params = submitted();
    assertEquals(params.prefixUUID, response.getData().getResourceUuid());
    assertEquals(universe.getUniverseUUID(), params.getUniverseUUID());
    assertEquals(storageConfig.getConfigUUID(), params.storageConfigUUID);
    assertEquals(backup.getCategory(), params.category);
    assertEquals(backup.getBackupUUID(), params.sourceBackupUUID);
    assertTrue(params.validateStorageConfigInTask);
    assertEquals(
        List.of("db1", "db2"),
        params.backupStorageInfoList.stream().map(i -> i.keyspace).collect(Collectors.toList()));
    BackupStorageInfo first = params.backupStorageInfoList.get(0);
    assertEquals("s3://bucket/univ/db1", first.storageLocation);
    assertEquals(TableType.PGSQL_TABLE_TYPE, first.backupType);
  }

  @Test
  public void createRestoresTheChosenKeyspaces() throws ApiException {
    Backup backup = backupOf("db1", "db2");

    api.createRestore(
        customer.getUuid(),
        spec(backup)
            .items(
                List.of(
                    new RestoreItemSpec()
                        .sourceKeyspace("db2")
                        .targetKeyspace("db2_copy")
                        .newOwner("alice")
                        .oldOwner("app_owner")))
            .useRoles(true)
            .restoreToPointInTimeMillis(null),
        null);

    List<BackupStorageInfo> infos = submitted().backupStorageInfoList;
    assertEquals(1, infos.size());
    assertEquals("db2_copy", infos.get(0).keyspace);
    assertEquals("s3://bucket/univ/db2", infos.get(0).storageLocation);
    assertEquals("alice", infos.get(0).newOwner);
    assertEquals("app_owner", infos.get(0).oldOwner);
    assertTrue(infos.get(0).getUseRoles());
  }

  @Test
  public void createSendsTheTablesOfAWholeYcqlKeyspace() throws ApiException {
    Backup backup = backupOf("ks");
    BackupTableParams info = backup.getBackupInfo();
    info.backupType = TableType.YQL_TABLE_TYPE;
    info.backupList.get(0).tableNameList = new ArrayList<>(List.of("t1", "t2"));
    backup.setBackupInfo(info);
    backup.save();

    api.createRestore(customer.getUuid(), spec(backup), null);

    // The task's overwrite check of a YCQL keyspace reads its tables; it's still not selective.
    BackupStorageInfo storageInfo = submitted().backupStorageInfoList.get(0);
    assertEquals(List.of("t1", "t2"), storageInfo.tableNameList);
    assertFalse(storageInfo.selectiveTableRestore);
  }

  @Test
  public void createChecksTheRequest() {
    Backup backup = backupOf("db1", "db2");
    // Invalid input.
    createError(spec(backup).items(List.of(new RestoreItemSpec())), 400);
    createError(
        spec(backup)
            .items(
                List.of(
                    new RestoreItemSpec().sourceKeyspace("db1"),
                    new RestoreItemSpec().sourceKeyspace("db1").targetKeyspace("other"))),
        400);
    createError(
        spec(backup)
            .items(
                List.of(
                    new RestoreItemSpec().sourceKeyspace("db1").targetKeyspace("same"),
                    new RestoreItemSpec().sourceKeyspace("db2").targetKeyspace("same"))),
        400);
    createError(
        spec(backup).items(List.of(new RestoreItemSpec().sourceKeyspace("db1").newOwner("1x"))),
        400);
    createError(
        spec(backup)
            .items(
                List.of(new RestoreItemSpec().sourceKeyspace("db1").oldOwner("x|y").newOwner("a"))),
        400);
    // Not found.
    assertCreateError(
        spec(backup).backupUuid(UUID.randomUUID()), 404, BackupAndRestoreHandler.BACKUP_NOT_FOUND);
    assertCreateError(
        spec(backup).universeUuid(UUID.randomUUID()),
        404,
        BackupAndRestoreHandler.UNIVERSE_NOT_FOUND);
    assertCreateError(
        spec(backup).storageConfigUuid(UUID.randomUUID()),
        404,
        BackupAndRestoreHandler.STORAGE_CONFIG_NOT_FOUND);
    Customer other = ModelFactory.testCustomer("other-customer");
    Universe otherUniverse = ModelFactory.createUniverse("other-universe", other.getId());
    assertCreateError(
        spec(backup).universeUuid(otherUniverse.getUniverseUUID()),
        404,
        BackupAndRestoreHandler.UNIVERSE_NOT_FOUND);
    assertCreateError(
        spec(backup).kmsConfigUuid(UUID.randomUUID()),
        404,
        BackupAndRestoreHandler.KMS_CONFIG_NOT_FOUND);
    KmsConfig othersKms =
        ModelFactory.createKMSConfig(other.getUuid(), "SMARTKEY", Json.newObject(), "others");
    createError(spec(backup).kmsConfigUuid(othersKms.getConfigUUID()), 404);
    verify(mockBackupHelper, never()).createRestoreTask(any(), any());
  }

  @Test
  public void createRefusesWhatCantBeRestored() {
    Backup backup = backupOf("db1");
    assertCreateError(
        spec(backup).items(List.of(new RestoreItemSpec().sourceKeyspace("missing"))),
        422,
        BackupAndRestoreHandler.KEYSPACE_NOT_IN_BACKUP);
    // Only a YCQL backup taken with YB-Controller restores some tables.
    assertCreateError(
        spec(backup)
            .items(List.of(new RestoreItemSpec().sourceKeyspace("db1").tables(List.of("t")))),
        422,
        BackupAndRestoreHandler.SELECTIVE_RESTORE_UNSUPPORTED);
    assertCreateError(
        spec(backup).restoreToPointInTimeMillis(System.currentTimeMillis()),
        422,
        BackupAndRestoreHandler.POINT_IN_TIME_NOT_ENABLED);
    CustomerConfig gcs = ModelFactory.createGcsStorageConfig(customer, "gcs");
    BackupTableParams info = backup.getBackupInfo();
    info.storageConfigType = Backup.StorageConfigType.S3;
    backup.setBackupInfo(info);
    backup.save();
    assertCreateError(
        spec(backup).storageConfigUuid(gcs.getConfigUUID()),
        422,
        BackupAndRestoreHandler.STORAGE_CONFIG_TYPE_MISMATCH);

    Backup running = backupOf("db1");
    running.setState(BackupState.InProgress);
    running.save();
    assertCreateError(spec(running), 422, BackupAndRestoreHandler.BACKUP_NOT_COMPLETED);

    Backup ybc = backupOf("db1");
    ybc.setCategory(BackupCategory.YB_CONTROLLER);
    ybc.save();
    assertCreateError(spec(ybc), 422, BackupAndRestoreHandler.YBC_REQUIRED);

    Backup configGone = backupOf("db1");
    configGone.setStorageConfigUUID(UUID.randomUUID());
    configGone.save();
    assertCreateError(spec(configGone), 422, BackupAndRestoreHandler.STORAGE_CONFIG_NOT_FOUND);

    Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> u.getUniverseDetails().getPrimaryCluster().userIntent.enableYSQL = false);
    assertCreateError(spec(backup), 422, BackupAndRestoreHandler.BACKUP_TYPE_DISABLED);
    verify(mockBackupHelper, never()).createRestoreTask(any(), any());
  }

  @Test
  public void createWaitsForTheUniverseAndTheStorageConfig() {
    Backup backup = backupOf("db1");
    storageConfig.setState(CustomerConfig.ConfigState.QueuedForDeletion);
    storageConfig.save();
    assertCreateError(spec(backup), 409, BackupAndRestoreHandler.STORAGE_CONFIG_NOT_ACTIVE);
    storageConfig.setState(CustomerConfig.ConfigState.Active);
    storageConfig.save();

    Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> u.getUniverseDetails().softwareUpgradeState = SoftwareUpgradeState.Upgrading);
    assertCreateError(spec(backup), 409, BackupAndRestoreHandler.UPGRADE_IN_PROGRESS);
    Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> {
          u.getUniverseDetails().softwareUpgradeState = SoftwareUpgradeState.Ready;
          u.getUniverseDetails().updateInProgress = true;
        });
    assertCreateError(spec(backup), 409, BackupAndRestoreHandler.UNIVERSE_LOCKED);
    verify(mockBackupHelper, never()).createRestoreTask(any(), any());
  }

  private Restore restoreOf(Backup backup, Customer owner, UUID universeUUID) {
    RestoreBackupParams params = new RestoreBackupParams();
    params.prefixUUID = UUID.randomUUID();
    params.customerUUID = owner.getUuid();
    params.setUniverseUUID(universeUUID);
    params.storageConfigUUID = storageConfig.getConfigUUID();
    params.sourceBackupUUID = backup == null ? null : backup.getBackupUUID();
    params.backupStorageInfoList = new ArrayList<>();
    BackupStorageInfo storageInfo = new BackupStorageInfo();
    storageInfo.keyspace = "db1";
    storageInfo.storageLocation = "s3://bucket/univ/db1";
    params.backupStorageInfoList.add(storageInfo);
    return Restore.create(
        buildTaskInfo(null, com.yugabyte.yw.models.helpers.TaskType.RestoreBackup), params);
  }

  private int getError(UUID rUUID) {
    return assertThrows(ApiException.class, () -> api.getRestore(customer.getUuid(), rUUID))
        .getCode();
  }

  @Test
  public void getsARestore() throws ApiException {
    Backup backup = backupOf("db1");
    Restore restore = restoreOf(backup, customer, universe.getUniverseUUID());

    RestoreInfo info = api.getRestore(customer.getUuid(), restore.getRestoreUUID()).getInfo();

    assertEquals(restore.getRestoreUUID(), info.getUuid());
    assertEquals(universe.getUniverseUUID(), info.getUniverseUuid());
    assertEquals(restore.getTaskUUID(), info.getTaskUuid());
    assertEquals(backup.getBackupUUID(), info.getBackupUuid());
    // A restore created with a backup's storage locations, as v1's are, names no backup.
    Restore v1Restore = restoreOf(null, customer, universe.getUniverseUUID());
    assertNull(
        api.getRestore(customer.getUuid(), v1Restore.getRestoreUUID()).getInfo().getBackupUuid());
  }

  @Test
  public void getMissing() {
    assertEquals(404, getError(UUID.randomUUID()));
    Customer other = ModelFactory.testCustomer("other-customer");
    Universe otherUniverse = ModelFactory.createUniverse("other-universe", other.getId());
    assertEquals(
        404, getError(restoreOf(null, other, otherUniverse.getUniverseUUID()).getRestoreUUID()));
    Restore hidden = restoreOf(null, customer, universe.getUniverseUUID());
    hidden.setHidden(true);
    hidden.update();
    assertEquals(404, getError(hidden.getRestoreUUID()));
  }

  private List<UUID> listRestores(RestoreApiFilter filter) throws ApiException {
    RestorePagedQuerySpec spec = new RestorePagedQuerySpec();
    spec.offset(0).limit(10);
    spec.filter(filter);
    return api.pageListRestores(customer.getUuid(), spec).getEntities().stream()
        .map(r -> r.getInfo().getUuid())
        .collect(Collectors.toList());
  }

  @Test
  public void listFiltersByTaskAndBackup() throws ApiException {
    Backup backup = backupOf("db1");
    Restore ofBackup = restoreOf(backup, customer, universe.getUniverseUUID());
    Restore other = restoreOf(backupOf("db1"), customer, universe.getUniverseUUID());

    assertEquals(
        List.of(ofBackup.getRestoreUUID()),
        listRestores(new RestoreApiFilter().backupUuidList(List.of(backup.getBackupUUID()))));
    assertEquals(
        List.of(other.getRestoreUUID()),
        listRestores(new RestoreApiFilter().taskUuidList(List.of(other.getTaskUUID()))));
  }

  @Test
  public void createIsForAUniverseWithYbcToo() throws ApiException {
    Universe ybcUniverse =
        ModelFactory.createUniverse(
            "ybc-" + UUID.randomUUID(),
            UUID.randomUUID(),
            customer.getId(),
            CloudType.aws,
            null,
            null,
            true);
    Backup ybc = backupOf("ks");
    ybc.setCategory(BackupCategory.YB_CONTROLLER);
    BackupTableParams info = ybc.getBackupInfo();
    info.backupType = TableType.YQL_TABLE_TYPE;
    ybc.setBackupInfo(info);
    ybc.save();
    api.createRestore(
        customer.getUuid(),
        spec(ybc)
            .universeUuid(ybcUniverse.getUniverseUUID())
            .items(List.of(new RestoreItemSpec().sourceKeyspace("ks").tables(List.of("t1")))),
        null);
    RestoreBackupParams params = submitted();
    assertEquals(BackupCategory.YB_CONTROLLER, params.category);
    // A YCQL backup taken with YB-Controller restores some of its tables.
    assertTrue(params.backupStorageInfoList.get(0).selectiveTableRestore);
    assertEquals(List.of("t1"), params.backupStorageInfoList.get(0).tableNameList);
  }
}
