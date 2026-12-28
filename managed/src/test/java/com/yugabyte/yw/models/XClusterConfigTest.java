// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.models;

import static com.yugabyte.yw.common.ModelFactory.createUniverse;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertTrue;

import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.forms.CreatePitrConfigParams;
import com.yugabyte.yw.models.XClusterConfig.ConfigType;
import com.yugabyte.yw.models.XClusterConfig.TableType;
import com.yugabyte.yw.models.XClusterConfig.XClusterConfigStatusType;
import com.yugabyte.yw.models.XClusterTableConfig.Status;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashSet;
import java.util.LinkedHashSet;
import java.util.Set;
import java.util.UUID;
import org.junit.Before;
import org.junit.Test;
import org.yb.CommonTypes;

public class XClusterConfigTest extends FakeDBApplication {
  private Universe sourceUniverse;
  private Universe targetUniverse;
  private Customer defaultCustomer;

  @Before
  public void setUp() {
    defaultCustomer = ModelFactory.testCustomer();
    sourceUniverse = createUniverse("source Universe");
    targetUniverse = createUniverse("target Universe");
  }

  @Test
  public void testMarkPitrConfigExternallyOwned() {
    XClusterConfig xClusterConfig =
        XClusterConfig.create(
            "xcluster config",
            sourceUniverse.getUniverseUUID(),
            targetUniverse.getUniverseUUID(),
            XClusterConfigStatusType.Initialized,
            false /* imported */);
    assertFalse(
        xClusterConfig.isPitrConfigExternallyOwned(targetUniverse.getUniverseUUID(), "db1"));

    xClusterConfig.markPitrConfigExternallyOwned(targetUniverse.getUniverseUUID(), "db1", "pitr1");
    xClusterConfig.markPitrConfigExternallyOwned(targetUniverse.getUniverseUUID(), "db2", null);
    xClusterConfig.markPitrConfigExternallyOwned(sourceUniverse.getUniverseUUID(), "db1", null);
    // Marking is idempotent.
    xClusterConfig.markPitrConfigExternallyOwned(targetUniverse.getUniverseUUID(), "db1", "pitr1");

    // It must survive a reload because it is read by a later attempt of the task.
    XClusterConfig found = XClusterConfig.getOrBadRequest(xClusterConfig.getUuid());
    assertTrue(found.isPitrConfigExternallyOwned(targetUniverse.getUniverseUUID(), "db1"));
    assertTrue(found.isPitrConfigExternallyOwned(targetUniverse.getUniverseUUID(), "db2"));
    assertTrue(found.isPitrConfigExternallyOwned(sourceUniverse.getUniverseUUID(), "db1"));
    assertFalse(found.isPitrConfigExternallyOwned(sourceUniverse.getUniverseUUID(), "db2"));
    assertFalse(found.isPitrConfigExternallyOwned(targetUniverse.getUniverseUUID(), "db3"));
    // The name of the deleted PITR config is kept for the one that replaces it.
    assertEquals(
        "pitr1", found.getExternallyOwnedPitrConfigName(targetUniverse.getUniverseUUID(), "db1"));
    assertNull(found.getExternallyOwnedPitrConfigName(targetUniverse.getUniverseUUID(), "db2"));
    assertNull(found.getExternallyOwnedPitrConfigName(targetUniverse.getUniverseUUID(), "db3"));
  }

  private PitrConfig createPitrConfig(Universe universe, String dbName) {
    CreatePitrConfigParams params = new CreatePitrConfigParams();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.customerUUID = defaultCustomer.getUuid();
    params.keyspaceName = dbName;
    params.tableType = CommonTypes.TableType.PGSQL_TABLE_TYPE;
    params.retentionPeriodInSeconds = 3600L;
    params.intervalInSeconds = 600L;
    return PitrConfig.create(UUID.randomUUID(), params);
  }

  // Once a PITR config is attached for the database, its ownership is recorded on the PITR config
  // itself; a leftover record would apply to a PITR config created for the database later.
  @Test
  public void testAddPitrConfigClearsExternallyOwnedRecord() {
    UUID xClusterConfigUuid =
        XClusterConfig.create(
                "xcluster config",
                sourceUniverse.getUniverseUUID(),
                targetUniverse.getUniverseUUID(),
                XClusterConfigStatusType.Initialized,
                false /* imported */)
            .getUuid();
    XClusterConfig xClusterConfig = XClusterConfig.getOrBadRequest(xClusterConfigUuid);
    xClusterConfig.markPitrConfigExternallyOwned(targetUniverse.getUniverseUUID(), "db1", null);
    xClusterConfig.markPitrConfigExternallyOwned(targetUniverse.getUniverseUUID(), "db2", null);
    xClusterConfig.markPitrConfigExternallyOwned(sourceUniverse.getUniverseUUID(), "db1", null);

    PitrConfig pitrConfig = createPitrConfig(targetUniverse, "db1");
    xClusterConfig.addPitrConfig(pitrConfig);

    XClusterConfig found = XClusterConfig.getOrBadRequest(xClusterConfigUuid);
    assertEquals(1, found.getPitrConfigs().size());
    assertFalse(found.isPitrConfigExternallyOwned(targetUniverse.getUniverseUUID(), "db1"));
    assertTrue(found.isPitrConfigExternallyOwned(targetUniverse.getUniverseUUID(), "db2"));
    assertTrue(found.isPitrConfigExternallyOwned(sourceUniverse.getUniverseUUID(), "db1"));

    // Attaching a PITR config that is already attached still clears the record.
    found.markPitrConfigExternallyOwned(targetUniverse.getUniverseUUID(), "db1", null);
    found.addPitrConfig(pitrConfig);
    found = XClusterConfig.getOrBadRequest(xClusterConfigUuid);
    assertEquals(1, found.getPitrConfigs().size());
    assertFalse(found.isPitrConfigExternallyOwned(targetUniverse.getUniverseUUID(), "db1"));
  }

  @Test
  public void testClearExternallyOwnedPitrConfigs() {
    XClusterConfig xClusterConfig =
        XClusterConfig.create(
            "xcluster config",
            sourceUniverse.getUniverseUUID(),
            targetUniverse.getUniverseUUID(),
            XClusterConfigStatusType.Initialized,
            false /* imported */);
    xClusterConfig.markPitrConfigExternallyOwned(targetUniverse.getUniverseUUID(), "db1", null);
    xClusterConfig.markPitrConfigExternallyOwned(targetUniverse.getUniverseUUID(), "db2", null);
    xClusterConfig.markPitrConfigExternallyOwned(sourceUniverse.getUniverseUUID(), "db1", null);

    xClusterConfig.clearExternallyOwnedPitrConfigs(Set.of("db1", "db3"));

    XClusterConfig found = XClusterConfig.getOrBadRequest(xClusterConfig.getUuid());
    assertFalse(found.isPitrConfigExternallyOwned(targetUniverse.getUniverseUUID(), "db1"));
    assertFalse(found.isPitrConfigExternallyOwned(sourceUniverse.getUniverseUUID(), "db1"));
    assertTrue(found.isPitrConfigExternallyOwned(targetUniverse.getUniverseUUID(), "db2"));

    found.clearExternallyOwnedPitrConfigs(Set.of("db2"));
    found = XClusterConfig.getOrBadRequest(xClusterConfig.getUuid());
    assertFalse(found.isPitrConfigExternallyOwned(targetUniverse.getUniverseUUID(), "db2"));
  }

  @Test
  public void testCreateDbScopedXCluster() {
    Set<String> sourceDbIds = new HashSet<String>(Arrays.asList("db1", "db2"));
    XClusterConfig xClusterConfig =
        XClusterConfig.create(
            "xcluster config",
            sourceUniverse.getUniverseUUID(),
            targetUniverse.getUniverseUUID(),
            XClusterConfigStatusType.Initialized,
            false /* imported */);
    xClusterConfig.addNamespaces(sourceDbIds);
    xClusterConfig.setTableType(TableType.YSQL);
    // Dr is only based on transactional or db scoped replication.
    xClusterConfig.setType(ConfigType.Db);
    xClusterConfig.update();

    XClusterConfig found = XClusterConfig.getOrBadRequest(xClusterConfig.getUuid());
    assertEquals(xClusterConfig.getUuid(), found.getUuid());
    assertEquals(sourceDbIds.size(), found.getDbIds().size());
    assertEquals(TableType.YSQL, found.getTableType());
    assertEquals(ConfigType.Db, found.getType());
  }

  @Test
  public void testAddRemoveNamespaces() {
    Set<String> dbIdsToAdd = new HashSet<String>(Arrays.asList("db1", "db2", "db3"));
    XClusterConfig xClusterConfig =
        XClusterConfig.create(
            "xcluster config",
            sourceUniverse.getUniverseUUID(),
            targetUniverse.getUniverseUUID(),
            XClusterConfigStatusType.Initialized,
            false /* imported */);
    xClusterConfig.addNamespaces(dbIdsToAdd);
    Set<String> dbIdsToRemove = new HashSet<String>(Arrays.asList("db1", "db2"));

    XClusterConfig addConfig = XClusterConfig.getOrBadRequest(xClusterConfig.getUuid());
    assertEquals(3, addConfig.getNamespaces().size());
    addConfig.removeNamespaces(dbIdsToRemove);
    XClusterConfig removeConfig = XClusterConfig.getOrBadRequest(xClusterConfig.getUuid());
    assertEquals(1, removeConfig.getNamespaces().size());
  }

  @Test
  public void testXClusterTablesSortedByCode() {
    XClusterConfig xClusterConfig =
        XClusterConfig.create(
            "xcluster config",
            sourceUniverse.getUniverseUUID(),
            targetUniverse.getUniverseUUID(),
            XClusterConfigStatusType.Initialized,
            false /* imported */);

    XClusterTableConfig running = new XClusterTableConfig();
    running.setStatus(Status.Running);
    XClusterTableConfig extraTableOnTarget = new XClusterTableConfig();
    extraTableOnTarget.setStatus(Status.ExtraTableOnTarget);
    XClusterTableConfig droppedFromSource = new XClusterTableConfig();
    droppedFromSource.setStatus(Status.DroppedFromSource);
    XClusterTableConfig unableToFetch = new XClusterTableConfig();
    unableToFetch.setStatus((Status.UnableToFetch));
    Set<XClusterTableConfig> tableConfigs =
        new HashSet<>(Arrays.asList(running, extraTableOnTarget, droppedFromSource, unableToFetch));
    xClusterConfig.setTables(tableConfigs);

    LinkedHashSet<XClusterTableConfig> sortedTablesSet =
        (LinkedHashSet) xClusterConfig.getTableDetails();
    ArrayList<XClusterTableConfig> sortedTablesList = new ArrayList<>(sortedTablesSet);
    assertEquals(Status.ExtraTableOnTarget, sortedTablesList.get(0).getStatus());
    assertEquals(Status.DroppedFromSource, sortedTablesList.get(1).getStatus());
    assertEquals(Status.UnableToFetch, sortedTablesList.get(2).getStatus());
    assertEquals(Status.Running, sortedTablesList.get(3).getStatus());
  }
}
