// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.controllers;

import static com.yugabyte.yw.common.AssertHelper.assertOk;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;
import static play.test.Helpers.contentAsString;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.forms.BackupTableParams;
import com.yugabyte.yw.forms.RestoreBackupParams;
import com.yugabyte.yw.forms.RestoreBackupParams.BackupStorageInfo;
import com.yugabyte.yw.models.Backup;
import com.yugabyte.yw.models.Backup.BackupState;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Restore;
import com.yugabyte.yw.models.RuntimeConfigEntry;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.Users;
import com.yugabyte.yw.models.configs.CustomerConfig;
import com.yugabyte.yw.models.helpers.TaskType;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Date;
import java.util.HashMap;
import java.util.Map;
import java.util.TimeZone;
import java.util.UUID;
import org.junit.Before;
import org.junit.Test;
import play.libs.Json;
import play.mvc.Result;

/**
 * The v1 response fields that {@code BackupUtil} computes: the chain and existence fields of the
 * paged backup list, the universe fields of the paged restore list, and storage location masking
 * in get and in a universe's backup list.
 */
public class BackupsControllerListTest extends FakeDBApplication {

  private Customer customer;
  private Users user;
  private Universe universe;
  private CustomerConfig config;
  private long t0;

  @Before
  public void setUp() {
    customer = ModelFactory.testCustomer();
    user = ModelFactory.testUser(customer);
    universe = ModelFactory.createUniverse("v1-regression", customer.getId());
    config = ModelFactory.createS3StorageConfig(customer, "s3-v1");
    // v1 backups/page has no forceNoAudit route modifier, so the test-only audit check rejects it.
    RuntimeConfigEntry.upsertGlobal("yb.audit.log.verifyLogging", "false");
    // Whole seconds: v1 formats lastIncrementalBackupTime to the second.
    t0 = (System.currentTimeMillis() / 1000) * 1000 - 3_600_000L;
  }

  private Backup backup(UUID universeUUID, UUID configUUID, Backup base, long time) {
    BackupTableParams params = new BackupTableParams();
    params.storageConfigUUID = configUUID;
    params.setUniverseUUID(universeUUID);
    params.setKeyspace("foo");
    params.setTableName("bar");
    params.tableUUID = UUID.randomUUID();
    params.actionType = BackupTableParams.ActionType.CREATE;
    if (base != null) {
      params.baseBackupUUID = base.getBaseBackupUUID();
    }
    Backup backup = Backup.create(customer.getUuid(), params);
    backup.setCreateTime(new Date(time));
    backup.setTaskUUID(UUID.randomUUID());
    backup.save();
    return backup;
  }

  private static String fmt(long time) {
    SimpleDateFormat format = new SimpleDateFormat("yyyy-MM-dd'T'HH:mm:ss'Z'");
    format.setTimeZone(TimeZone.getTimeZone("UTC"));
    return format.format(new Date(time));
  }

  private static String state(BackupState state) {
    return Json.toJson(state).asText();
  }

  private JsonNode post(String path, JsonNode body) {
    Result r =
        doRequestWithAuthTokenAndBody(
            "POST", "/api/customers/" + customer.getUuid() + path, user.createAuthToken(), body);
    assertOk(r);
    return Json.parse(contentAsString(r));
  }

  private JsonNode get(String path) {
    Result r =
        doRequestWithAuthToken(
            "GET", "/api/customers/" + customer.getUuid() + path, user.createAuthToken());
    assertOk(r);
    return Json.parse(contentAsString(r));
  }

  private Map<UUID, JsonNode> pageBackups(ObjectNode filter) {
    ObjectNode body = Json.newObject();
    body.put("direction", "DESC");
    body.put("sortBy", "createTime");
    body.put("offset", 0);
    body.put("limit", 50);
    body.put("needTotalCount", true);
    body.set("filter", filter);
    JsonNode page = post("/backups/page", body);
    Map<UUID, JsonNode> rows = new HashMap<>();
    for (JsonNode row : page.get("entities")) {
      rows.put(UUID.fromString(row.get("commonBackupInfo").get("backupUUID").asText()), row);
    }
    assertEquals(rows.size(), page.get("totalCount").asInt());
    return rows;
  }

  @Test
  public void pagedBackupListChainAndExistenceFields() {
    Backup chained = backup(universe.getUniverseUUID(), config.getConfigUUID(), null, t0);
    Backup inc1 = backup(universe.getUniverseUUID(), config.getConfigUUID(), chained, t0 + 10_000);
    Backup inc2 = backup(universe.getUniverseUUID(), config.getConfigUUID(), chained, t0 + 20_000);
    inc2.transitionState(BackupState.Failed);
    Backup alone = backup(universe.getUniverseUUID(), config.getConfigUUID(), null, t0 + 30_000);
    Backup noUniverse = backup(UUID.randomUUID(), config.getConfigUUID(), null, t0 + 40_000);
    Backup noConfig = backup(universe.getUniverseUUID(), UUID.randomUUID(), null, t0 + 50_000);
    Backup hidden = backup(universe.getUniverseUUID(), config.getConfigUUID(), null, t0 + 60_000);
    hidden.setHidden(true);
    hidden.save();
    Backup restoreRow =
        ModelFactory.restoreBackup(
            customer.getUuid(), universe.getUniverseUUID(), config.getConfigUUID());

    Map<UUID, JsonNode> rows = pageBackups(Json.newObject());
    assertEquals(4, rows.size());
    assertFalse(rows.containsKey(inc1.getBackupUUID()));
    assertFalse(rows.containsKey(hidden.getBackupUUID()));
    assertFalse(rows.containsKey(restoreRow.getBackupUUID()));

    JsonNode c = rows.get(chained.getBackupUUID());
    assertTrue(c.get("hasIncrementalBackups").asBoolean());
    assertEquals(state(BackupState.Failed), c.get("lastBackupState").asText());
    assertEquals(fmt(t0 + 20_000), c.get("lastIncrementalBackupTime").asText());
    assertTrue(c.get("isUniversePresent").asBoolean());
    assertTrue(c.get("isStorageConfigPresent").asBoolean());
    assertEquals(universe.getName(), c.get("universeName").asText());

    JsonNode a = rows.get(alone.getBackupUUID());
    assertFalse(a.get("hasIncrementalBackups").asBoolean());
    assertEquals(state(BackupState.InProgress), a.get("lastBackupState").asText());
    assertEquals(fmt(t0 + 30_000), a.get("lastIncrementalBackupTime").asText());
    assertTrue(a.get("isUniversePresent").asBoolean());
    assertTrue(a.get("isStorageConfigPresent").asBoolean());

    JsonNode u = rows.get(noUniverse.getBackupUUID());
    assertFalse(u.get("isUniversePresent").asBoolean());
    assertTrue(u.get("isStorageConfigPresent").asBoolean());

    JsonNode s = rows.get(noConfig.getBackupUUID());
    assertTrue(s.get("isUniversePresent").asBoolean());
    assertFalse(s.get("isStorageConfigPresent").asBoolean());

    // Filters.
    assertTrue(
        pageBackups((ObjectNode) Json.newObject().put("showHidden", true))
            .containsKey(hidden.getBackupUUID()));
    ObjectNode byUniverse = Json.newObject();
    byUniverse.set("universeUUIDList", Json.newArray().add(universe.getUniverseUUID().toString()));
    assertEquals(3, pageBackups(byUniverse).size());
    ObjectNode byBackup = Json.newObject();
    byBackup.set("backupUUIDList", Json.newArray().add(alone.getBackupUUID().toString()));
    assertEquals(alone.getBackupUUID(), pageBackups(byBackup).keySet().iterator().next());
    ObjectNode byState = Json.newObject();
    byState.set("states", Json.newArray().add(state(BackupState.InProgress)));
    assertEquals(4, pageBackups(byState).size());

    // The v1 incremental list of the chain.
    assertEquals(3, get("/backups/" + chained.getBackupUUID() + "/list_increments").size());
  }

  @Test
  public void getAndListMaskStorageLocations() {
    Backup backup = backup(universe.getUniverseUUID(), config.getConfigUUID(), null, t0);
    String location = backup.getBackupInfo().storageLocation;
    assertFalse(location.isEmpty());

    assertEquals(
        location,
        get("/backups/" + backup.getBackupUUID())
            .get("backupInfo")
            .get("storageLocation")
            .asText());
    JsonNode listed = get("/universes/" + universe.getUniverseUUID() + "/backups");
    assertEquals(location, listed.get(0).get("backupInfo").get("storageLocation").asText());

    customer.upsertFeatures(
        Json.parse("{\"universes\":{\"details\":{\"backups\":{\"storageLocation\":\"hidden\"}}}}"));

    assertEquals(
        "**********",
        get("/backups/" + backup.getBackupUUID())
            .get("backupInfo")
            .get("storageLocation")
            .asText());
    listed = get("/universes/" + universe.getUniverseUUID() + "/backups");
    assertEquals("**********", listed.get(0).get("backupInfo").get("storageLocation").asText());
  }

  private Restore restore(UUID targetUniverseUUID, Backup source) {
    RestoreBackupParams params = new RestoreBackupParams();
    params.customerUUID = customer.getUuid();
    params.setUniverseUUID(targetUniverseUUID);
    params.storageConfigUUID = config.getConfigUUID();
    params.backupStorageInfoList = new ArrayList<>();
    BackupStorageInfo storageInfo = new BackupStorageInfo();
    storageInfo.storageLocation = source.getBackupInfo().storageLocation;
    storageInfo.keyspace = source.getBackupInfo().getKeyspace();
    params.backupStorageInfoList.add(storageInfo);
    JsonNode paramsJson = Json.toJson(params);
    TaskInfo taskInfo = new TaskInfo(TaskType.RestoreBackup, null);
    taskInfo.setTaskParams(paramsJson);
    taskInfo.setOwner("");
    taskInfo.setTaskState(TaskInfo.State.Success);
    UUID taskUUID = UUID.randomUUID();
    taskInfo.setUuid(taskUUID);
    taskInfo.save();
    Restore restore = Restore.create(taskUUID, params);
    restore.setState(Restore.State.Completed);
    restore.save();
    return restore;
  }

  @Test
  public void pagedRestoreListUniverseFields() {
    Backup fromUniverse = backup(universe.getUniverseUUID(), config.getConfigUUID(), null, t0);
    Backup fromGone = backup(UUID.randomUUID(), config.getConfigUUID(), null, t0);
    Restore present = restore(universe.getUniverseUUID(), fromUniverse);
    Restore sourceGone = restore(universe.getUniverseUUID(), fromGone);
    Restore targetGone = restore(UUID.randomUUID(), fromUniverse);

    ObjectNode body = Json.newObject();
    body.put("direction", "DESC");
    body.put("sortBy", "createTime");
    body.put("offset", 0);
    body.put("limit", 50);
    body.set("filter", Json.newObject());
    Map<UUID, JsonNode> rows = new HashMap<>();
    for (JsonNode row : post("/restore/page", body).get("entities")) {
      rows.put(UUID.fromString(row.get("restoreUUID").asText()), row);
    }

    JsonNode p = rows.get(present.getRestoreUUID());
    assertTrue(p.get("isSourceUniversePresent").asBoolean());
    assertEquals(universe.getName(), p.get("targetUniverseName").asText());
    assertEquals(universe.getName(), p.get("sourceUniverseName").asText());

    JsonNode s = rows.get(sourceGone.getRestoreUUID());
    assertFalse(s.get("isSourceUniversePresent").asBoolean());
    assertEquals(universe.getName(), s.get("targetUniverseName").asText());

    JsonNode t = rows.get(targetGone.getRestoreUUID());
    assertTrue(t.get("isSourceUniversePresent").asBoolean());
    assertEquals("", t.get("targetUniverseName").asText());
  }
}
