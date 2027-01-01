// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertThrows;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.argThat;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.yugabyte.yw.commissioner.AbstractTaskBase;
import com.yugabyte.yw.commissioner.tasks.CommissionerBaseTest;
import com.yugabyte.yw.commissioner.tasks.params.NodeTaskParams;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.impl.SettableRuntimeConfigFactory;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import io.grpc.Status;
import io.grpc.StatusRuntimeException;
import java.util.List;
import org.junit.Before;
import org.junit.Test;

public class UpdateNodeAgentServerConfigTest extends CommissionerBaseTest {
  private static final String GCM = "TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256";

  private Universe universe;
  private NodeDetails node;

  @Before
  public void setUp() {
    universe = ModelFactory.createUniverse(defaultCustomer.getId());
    universe = Universe.saveDetails(universe.getUniverseUUID(), ApiUtils.mockUniverseUpdater());
    node = universe.getNodes().iterator().next();
  }

  private void setCiphers(String value) {
    app.injector()
        .instanceOf(SettableRuntimeConfigFactory.class)
        .globalRuntimeConf()
        .setObject(GlobalConfKeys.nodeAgentServerAllowedTlsCiphers.getKey(), value);
  }

  private void runTask() {
    NodeTaskParams params = new NodeTaskParams();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.nodeName = node.nodeName;
    UpdateNodeAgentServerConfig task =
        AbstractTaskBase.createTask(UpdateNodeAgentServerConfig.class);
    task.initialize(params);
    task.run();
  }

  @Test
  public void testSendsCleanedUpCiphers() {
    setCiphers("[\" " + GCM + "\", \"" + GCM + "\"]");
    when(mockNodeAgentClient.updateServerConfig(any(), any())).thenReturn(List.of(GCM));
    runTask();
    // The node agent is looked up, and upgraded if needed, by the node's IP.
    verify(mockNodeAgentClient).getAndUpgradeOrThrow(node.cloudInfo.private_ip);
    verify(mockNodeAgentClient)
        .updateServerConfig(
            argThat(n -> n.getIp().equals(node.cloudInfo.private_ip)), eq(List.of(GCM)));
  }

  @Test
  public void testSendsEmptyListForDefault() {
    setCiphers("[]");
    when(mockNodeAgentClient.updateServerConfig(any(), any())).thenReturn(List.of());
    runTask();
    verify(mockNodeAgentClient).updateServerConfig(any(), eq(List.of()));
  }

  @Test
  public void testFailsWithoutNodeAgent() {
    when(mockNodeAgentClient.getAndUpgradeOrThrow(node.cloudInfo.private_ip))
        .thenThrow(new IllegalStateException("Node agent must already be installed"));
    assertThrows(IllegalStateException.class, this::runTask);
    verify(mockNodeAgentClient, never()).updateServerConfig(any(), any());
  }

  @Test
  public void testFailsWhenNodeAgentRejects() {
    when(mockNodeAgentClient.updateServerConfig(any(), any()))
        .thenThrow(new StatusRuntimeException(Status.UNAVAILABLE));
    StatusRuntimeException e = assertThrows(StatusRuntimeException.class, this::runTask);
    assertEquals(Status.Code.UNAVAILABLE, e.getStatus().getCode());
  }
}
