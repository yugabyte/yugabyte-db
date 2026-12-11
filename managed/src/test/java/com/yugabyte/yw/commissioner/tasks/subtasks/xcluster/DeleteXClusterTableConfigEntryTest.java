// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks.xcluster;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import com.yugabyte.yw.commissioner.AbstractTaskBase;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.XClusterConfig;
import com.yugabyte.yw.models.XClusterConfig.ConfigType;
import java.util.Set;
import java.util.UUID;
import org.junit.Before;
import org.junit.Test;

public class DeleteXClusterTableConfigEntryTest extends FakeDBApplication {

  private UUID targetUniverseUuid;
  private XClusterConfig xClusterConfig;

  @Before
  public void setUp() {
    Customer defaultCustomer = ModelFactory.testCustomer();
    Universe sourceUniverse =
        ModelFactory.createUniverse("source-universe", defaultCustomer.getId());
    Universe targetUniverse =
        ModelFactory.createUniverse("target-universe", defaultCustomer.getId());
    targetUniverseUuid = targetUniverse.getUniverseUUID();
    xClusterConfig =
        XClusterConfig.create(
            "test-config",
            sourceUniverse.getUniverseUUID(),
            targetUniverseUuid,
            ConfigType.Txn,
            Set.of("table1", "table2", "table3"),
            null /* tableIdsToBootstrap */,
            false /* imported */);
    xClusterConfig.markPitrConfigExternallyOwned(targetUniverseUuid, "db1", null);
    xClusterConfig.markPitrConfigExternallyOwned(targetUniverseUuid, "db2", null);
    // Use the config as a task does, loaded from the database.
    xClusterConfig = XClusterConfig.getOrBadRequest(xClusterConfig.getUuid());
  }

  private void runTask(Set<String> tableIds, Set<String> droppedDatabases) {
    DeleteXClusterTableConfigEntry task =
        AbstractTaskBase.createTask(DeleteXClusterTableConfigEntry.class);
    DeleteXClusterTableConfigEntry.Params params = new DeleteXClusterTableConfigEntry.Params();
    params.setUniverseUUID(targetUniverseUuid);
    params.xClusterConfig = xClusterConfig;
    params.tableIds = tableIds;
    params.droppedDatabases = droppedDatabases;
    task.initialize(params);
    task.run();
  }

  // The PITR config ownership recorded for a database must not outlive the database's
  // membership in the config; it would apply to the PITR config created when the database is
  // added to the config again.
  @Test
  public void testClearsPitrOwnershipRecordOfDroppedDatabases() {
    runTask(Set.of("table1", "table2"), Set.of("db1"));

    XClusterConfig found = XClusterConfig.getOrBadRequest(xClusterConfig.getUuid());
    assertEquals(Set.of("table3"), found.getTableIds());
    assertFalse(found.isPitrConfigExternallyOwned(targetUniverseUuid, "db1"));
    assertTrue(found.isPitrConfigExternallyOwned(targetUniverseUuid, "db2"));
  }

  @Test
  public void testKeepsPitrOwnershipRecordWhenNoDatabaseIsDropped() {
    runTask(Set.of("table1"), null /* droppedDatabases */);

    XClusterConfig found = XClusterConfig.getOrBadRequest(xClusterConfig.getUuid());
    assertEquals(Set.of("table2", "table3"), found.getTableIds());
    assertTrue(found.isPitrConfigExternallyOwned(targetUniverseUuid, "db1"));
    assertTrue(found.isPitrConfigExternallyOwned(targetUniverseUuid, "db2"));
  }
}
