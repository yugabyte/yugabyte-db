// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.inOrder;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.yugabyte.yw.commissioner.AbstractTaskBase;
import com.yugabyte.yw.commissioner.tasks.CommissionerBaseTest;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.export.TelemetryConfig;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.nodeagent.InstallOtelCollectorInput;
import com.yugabyte.yw.nodeagent.RefreshLogPurgeInput;
import java.util.HashMap;
import org.junit.Before;
import org.junit.Test;
import org.mockito.ArgumentCaptor;
import org.mockito.InOrder;

public class ManageOtelCollectorTest extends CommissionerBaseTest {

  private Universe universe;
  private NodeDetails node;

  @Before
  public void setUp() {
    universe = ModelFactory.createUniverse(defaultCustomer.getId());
    universe = Universe.saveDetails(universe.getUniverseUUID(), ApiUtils.mockUniverseUpdater());
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u ->
                u.getUniverseDetails().getPrimaryCluster().userIntent.provider =
                    defaultProvider.getUuid().toString());
    node = universe.getNodes().iterator().next();
  }

  private void runTask(boolean otelCollectorEnabled) {
    UserIntent userIntent = universe.getUniverseDetails().getPrimaryCluster().userIntent;
    ManageOtelCollector.Params params = new ManageOtelCollector.Params();
    params.nodeName = node.nodeName;
    params.setUniverseUUID(universe.getUniverseUUID());
    params.azUuid = node.azUuid;
    params.otelCollectorEnabled = otelCollectorEnabled;
    // No export enabled, so an install takes the disable path and uploads nothing.
    params.telemetryConfig = new TelemetryConfig();
    params.deviceInfo = userIntent.deviceInfo;
    params.gflags = new HashMap<>();
    ManageOtelCollector task = AbstractTaskBase.createTask(ManageOtelCollector.class);
    task.initialize(params);
    task.run();
  }

  // Audit-log changes on a universe with no collector must still reach the purge script.
  @Test
  public void noCollector_refreshesPurgeScriptOnly() {
    runTask(false);
    ArgumentCaptor<RefreshLogPurgeInput> input =
        ArgumentCaptor.forClass(RefreshLogPurgeInput.class);
    verify(mockNodeAgentClient, times(1))
        .runRefreshLogPurge(any(), input.capture(), eq("yugabyte"));
    assertEquals(defaultProvider.getYbHome(), input.getValue().getYbHomeDir());
    verify(mockNodeAgentClient, never()).runInstallOtelCollector(any(), any(), any());
  }

  // The refresh runs after the install, so its failure cannot block the disable.
  @Test
  public void collector_refreshesPurgeScriptAfterInstall() {
    runTask(true);
    InOrder order = inOrder(mockNodeAgentClient);
    ArgumentCaptor<InstallOtelCollectorInput> install =
        ArgumentCaptor.forClass(InstallOtelCollectorInput.class);
    order.verify(mockNodeAgentClient).runInstallOtelCollector(any(), install.capture(), any());
    order.verify(mockNodeAgentClient).runRefreshLogPurge(any(), any(), eq("yugabyte"));
    assertTrue(install.getValue().getDisableCollector());
    // A current agent gets no purge fields, so it does not refresh twice.
    assertEquals("", install.getValue().getYcqlAuditLogLevel());
  }

  @Test
  public void refreshFailure_stillSendsDisable() {
    when(mockNodeAgentClient.runRefreshLogPurge(any(), any(), any()))
        .thenThrow(new RuntimeException("node down"));
    assertThrows(RuntimeException.class, () -> runTask(true));
    ArgumentCaptor<InstallOtelCollectorInput> install =
        ArgumentCaptor.forClass(InstallOtelCollectorInput.class);
    verify(mockNodeAgentClient).runInstallOtelCollector(any(), install.capture(), any());
    assertTrue(install.getValue().getDisableCollector());
  }
}
