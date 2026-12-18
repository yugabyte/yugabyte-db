// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks.xcluster;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.Mockito.when;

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
import org.yb.client.XClusterRemoveNamespaceFromOutboundReplicationGroupResponse;

public class XClusterRemoveNamespaceFromOutboundReplicationGroupTest extends FakeDBApplication {

  private static final String DB1_ID = "00000000000000000000000000000001";
  private static final String DB2_ID = "00000000000000000000000000000002";

  private UUID targetUniverseUuid;
  private XClusterConfig xClusterConfig;

  @Before
  public void setUp() throws Exception {
    Customer defaultCustomer = ModelFactory.testCustomer();
    Universe sourceUniverse =
        ModelFactory.createUniverse("source-universe", defaultCustomer.getId());
    Universe targetUniverse =
        ModelFactory.createUniverse("target-universe", defaultCustomer.getId());
    targetUniverseUuid = targetUniverse.getUniverseUUID();
    xClusterConfig =
        XClusterConfig.create(
            "test-config", sourceUniverse.getUniverseUUID(), targetUniverseUuid, ConfigType.Db);
    xClusterConfig.addNamespaces(Set.of(DB1_ID, DB2_ID));
    xClusterConfig.markPitrConfigExternallyOwned(targetUniverseUuid, "db1", null);
    xClusterConfig.markPitrConfigExternallyOwned(targetUniverseUuid, "db2", null);
    // Use the config as a task does, loaded from the database.
    xClusterConfig = XClusterConfig.getOrBadRequest(xClusterConfig.getUuid());

    when(mockService.getUniverseClient(any())).thenReturn(mockYBClient);
    when(mockYBClient.xClusterRemoveNamespaceFromOutboundReplicationGroup(any(), any()))
        .thenReturn(
            new XClusterRemoveNamespaceFromOutboundReplicationGroupResponse(
                0, "", null /* error */));
  }

  private void runTask(boolean keepEntry) {
    XClusterRemoveNamespaceFromOutboundReplicationGroup task =
        AbstractTaskBase.createTask(XClusterRemoveNamespaceFromOutboundReplicationGroup.class);
    XClusterRemoveNamespaceFromOutboundReplicationGroup.Params params =
        new XClusterRemoveNamespaceFromOutboundReplicationGroup.Params();
    params.setUniverseUUID(targetUniverseUuid);
    params.xClusterConfig = xClusterConfig;
    params.dbToRemove = DB1_ID;
    params.dbNameToRemove = "db1";
    params.keepEntry = keepEntry;
    task.initialize(params);
    task.run();
  }

  // The PITR config ownership recorded for a database must not outlive the database's
  // membership in the config; it would apply to the PITR config created when the database is
  // added to the config again.
  @Test
  public void testClearsPitrOwnershipRecordOfRemovedDatabase() {
    runTask(false /* keepEntry */);

    XClusterConfig found = XClusterConfig.getOrBadRequest(xClusterConfig.getUuid());
    assertEquals(Set.of(DB2_ID), found.getDbIds());
    assertFalse(found.isPitrConfigExternallyOwned(targetUniverseUuid, "db1"));
    assertTrue(found.isPitrConfigExternallyOwned(targetUniverseUuid, "db2"));
  }

  // The database stays in the config, e.g., to be bootstrapped again, so its PITR config is still
  // to be recreated with the recorded ownership.
  @Test
  public void testKeepsPitrOwnershipRecordWhenEntryIsKept() {
    runTask(true /* keepEntry */);

    XClusterConfig found = XClusterConfig.getOrBadRequest(xClusterConfig.getUuid());
    assertEquals(Set.of(DB1_ID, DB2_ID), found.getDbIds());
    assertTrue(found.isPitrConfigExternallyOwned(targetUniverseUuid, "db1"));
    assertTrue(found.isPitrConfigExternallyOwned(targetUniverseUuid, "db2"));
  }
}
