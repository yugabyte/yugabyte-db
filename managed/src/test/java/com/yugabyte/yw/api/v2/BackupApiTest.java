// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.api.v2;

import static org.hamcrest.MatcherAssert.assertThat;
import static org.hamcrest.Matchers.containsInAnyOrder;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;

import com.yugabyte.yba.v2.client.ApiClient;
import com.yugabyte.yba.v2.client.ApiException;
import com.yugabyte.yba.v2.client.Configuration;
import com.yugabyte.yba.v2.client.api.BackupAndRestoreApi;
import com.yugabyte.yba.v2.client.models.Backup;
import com.yugabyte.yba.v2.client.models.BackupApiFilter;
import com.yugabyte.yba.v2.client.models.BackupInfo;
import com.yugabyte.yba.v2.client.models.BackupKeyspaceTables;
import com.yugabyte.yba.v2.client.models.BackupPagedQuerySpec;
import com.yugabyte.yba.v2.client.models.BackupState;
import com.yugabyte.yba.v2.client.models.IncrementalBackupPagedQuerySpec;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.backuprestore.BackupUtil;
import com.yugabyte.yw.forms.BackupTableParams;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.Users;
import com.yugabyte.yw.models.configs.CustomerConfig;
import java.util.Date;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import java.util.stream.Collectors;
import org.junit.Before;
import org.junit.Test;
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
}
