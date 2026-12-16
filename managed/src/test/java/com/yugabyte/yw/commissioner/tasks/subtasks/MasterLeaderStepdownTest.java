// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks;

import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyLong;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.google.common.net.HostAndPort;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.TaskExecutor;
import com.yugabyte.yw.commissioner.TaskExecutor.RunnableTask;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.services.YBClientService;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.CloudSpecificInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import java.util.HashSet;
import java.util.Set;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.Mock;
import org.mockito.junit.MockitoJUnitRunner;
import org.yb.client.LeaderStepDownResponse;
import org.yb.client.YBClientApi;

@RunWith(MockitoJUnitRunner.class)
public class MasterLeaderStepdownTest extends FakeDBApplication {
  private static final HostAndPort MASTER_0 = HostAndPort.fromParts("10.0.0.1", 7100);
  private static final HostAndPort MASTER_1 = HostAndPort.fromParts("10.0.0.2", 7100);

  @Mock private BaseTaskDependencies mockBaseTaskDependencies;
  @Mock private YBClientService mockYbClientService;
  @Mock private YBClientApi mockYbClient;

  private Universe universe;

  @Before
  public void setUp() throws Exception {
    Customer customer = ModelFactory.testCustomer();
    universe = ModelFactory.createUniverse(customer.getId());
    Set<NodeDetails> nodes = new HashSet<>();
    nodes.add(master("yb-master-0", MASTER_0));
    nodes.add(master("yb-master-1", MASTER_1));
    UniverseDefinitionTaskParams details = universe.getUniverseDetails();
    details.nodeDetailsSet = nodes;
    universe.setUniverseDetails(details);
    universe.save();

    when(mockBaseTaskDependencies.getYbService()).thenReturn(mockYbClientService);
    when(mockYbClientService.getUniverseClient(any())).thenReturn(mockYbClient);
  }

  private static NodeDetails master(String nodeName, HostAndPort hp) {
    NodeDetails node = new NodeDetails();
    node.nodeName = nodeName;
    node.isMaster = true;
    node.cloudInfo = new CloudSpecificInfo();
    node.cloudInfo.private_ip = hp.getHost();
    return node;
  }

  private MasterLeaderStepdown task(String nodeName) {
    MasterLeaderStepdown task = new MasterLeaderStepdown(mockBaseTaskDependencies);
    MasterLeaderStepdown.Params params = new MasterLeaderStepdown.Params();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.nodeName = nodeName;
    task.initialize(params);
    return task;
  }

  private void stepDownSucceeds() throws Exception {
    LeaderStepDownResponse response = mock(LeaderStepDownResponse.class);
    when(response.hasError()).thenReturn(false);
    when(mockYbClient.masterLeaderStepDown()).thenReturn(response);
  }

  @Test
  public void testSkipsWhenNodeIsNotLeader() throws Exception {
    when(mockYbClient.getLeaderMasterHostAndPort()).thenReturn(MASTER_1);
    task("yb-master-0").run();
    verify(mockYbClient, never()).masterLeaderStepDown();
  }

  @Test
  public void testSkipsWhenNodeIsNotInUniverse() throws Exception {
    // A master pod added by the same edit has no node in the universe yet.
    task("yb-master-2").run();
    verify(mockYbClient, never()).getLeaderMasterHostAndPort();
    verify(mockYbClient, never()).masterLeaderStepDown();
  }

  @Test
  public void testStepsDownWhenNodeIsLeader() throws Exception {
    stepDownSucceeds();
    when(mockYbClient.getLeaderMasterHostAndPort()).thenReturn(MASTER_0, MASTER_1);
    task("yb-master-0").run();
    verify(mockYbClient, times(1)).masterLeaderStepDown();
    verify(mockYbClient, times(1)).waitForMasterLeader(anyLong());
  }

  private RunnableTask mockRetryWait() {
    TaskExecutor mockTaskExecutor = mock(TaskExecutor.class);
    RunnableTask runnableTask = mock(RunnableTask.class);
    when(mockBaseTaskDependencies.getTaskExecutor()).thenReturn(mockTaskExecutor);
    when(mockTaskExecutor.getRunnableTask(any())).thenReturn(runnableTask);
    return runnableTask;
  }

  @Test
  public void testStepsDownAgainWhenLeadershipReturns() throws Exception {
    mockRetryWait();
    stepDownSucceeds();
    // Leader at the first try and after the first stepdown, at the retry; then it moves.
    when(mockYbClient.getLeaderMasterHostAndPort())
        .thenReturn(MASTER_0, MASTER_0, MASTER_0, MASTER_1);
    task("yb-master-0").run();
    verify(mockYbClient, times(2)).masterLeaderStepDown();
  }

  @Test
  public void testRetriesWhileLeaderIsUnknown() throws Exception {
    RunnableTask runnableTask = mockRetryWait();
    stepDownSucceeds();
    // No leader at the first try: it waits rather than treating the node as a follower.
    when(mockYbClient.getLeaderMasterHostAndPort()).thenReturn(null, MASTER_0, MASTER_1);
    task("yb-master-0").run();
    verify(runnableTask, times(1)).waitFor(any());
    verify(mockYbClient, times(1)).masterLeaderStepDown();
  }

  @Test
  public void testWithoutNodeStepsDownWhicheverMasterLeads() throws Exception {
    stepDownSucceeds();
    when(mockYbClient.getLeaderMasterUUID()).thenReturn("leader-0", "leader-1");
    task(null).run();
    verify(mockYbClient, times(1)).masterLeaderStepDown();
    verify(mockYbClient, never()).getLeaderMasterHostAndPort();
  }
}
