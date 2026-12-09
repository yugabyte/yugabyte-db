// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks;

import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.TaskExecutor;
import com.yugabyte.yw.commissioner.TaskExecutor.RunnableTask;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.services.YBClientService;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.CloudSpecificInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import java.util.ArrayList;
import java.util.List;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.Mock;
import org.mockito.junit.MockitoJUnitRunner;
import org.yb.client.ListTabletServersResponse;
import org.yb.client.YBClientApi;
import org.yb.util.ServerInfo;

@RunWith(MockitoJUnitRunner.Silent.class)
public class WaitForTServerHeartBeatsTest extends FakeDBApplication {
  @Mock private BaseTaskDependencies mockBaseTaskDependencies;
  @Mock private YBClientApi mockClient;
  @Mock private YBClientService mockYbClientService;
  @Mock private TaskExecutor mockTaskExecutor;
  @Mock private RunnableTask mockRunnable;
  @Mock private RuntimeConfGetter mockConfGetter;

  private Universe universe;

  @Before
  public void setUp() {
    Customer customer = ModelFactory.testCustomer();
    universe = ModelFactory.createUniverse(customer.getId());
    when(mockBaseTaskDependencies.getYbService()).thenReturn(mockYbClientService);
    when(mockBaseTaskDependencies.getTaskExecutor()).thenReturn(mockTaskExecutor);
    when(mockTaskExecutor.getRunnableTask(any())).thenReturn(mockRunnable);
    when(mockYbClientService.getUniverseClient(any())).thenReturn(mockClient);
    when(mockBaseTaskDependencies.getConfGetter()).thenReturn(mockConfGetter);
    setMatchByAddress(true);
    setVerifyClusterState(true);
    addNode("n1", "10.0.0.1");
    addNode("n2", "10.0.0.2");
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
  }

  private NodeDetails addNode(String name, String ip) {
    NodeDetails node = new NodeDetails();
    node.nodeName = name;
    node.isTserver = true;
    node.tserverRpcPort = 9100;
    node.cloudInfo = new CloudSpecificInfo();
    node.cloudInfo.private_ip = ip;
    node.placementUuid = universe.getUniverseDetails().getPrimaryCluster().uuid;
    Universe.saveDetails(
        universe.getUniverseUUID(), u -> u.getUniverseDetails().nodeDetailsSet.add(node));
    return node;
  }

  private void setMatchByAddress(boolean value) {
    when(mockConfGetter.getConfForScope(
            any(Universe.class), eq(UniverseConfKeys.waitForTserversByAddress)))
        .thenReturn(value);
  }

  private void setVerifyClusterState(boolean value) {
    when(mockConfGetter.getConfForScope(
            any(Universe.class), eq(UniverseConfKeys.verifyClusterStateBeforeTask)))
        .thenReturn(value);
  }

  private static ListTabletServersResponse registered(String... ips) {
    List<ServerInfo> servers = new ArrayList<>();
    for (String ip : ips) {
      servers.add(new ServerInfo("ts-" + ip, ip, 9100, false, ""));
    }
    ListTabletServersResponse response = mock(ListTabletServersResponse.class);
    when(response.getTabletServersList()).thenReturn(servers);
    return response;
  }

  private void run() {
    WaitForTServerHeartBeats task = new WaitForTServerHeartBeats(mockBaseTaskDependencies);
    WaitForTServerHeartBeats.Params params = new WaitForTServerHeartBeats.Params();
    params.setUniverseUUID(universe.getUniverseUUID());
    task.initialize(params);
    task.run();
  }

  @Test
  public void testPassesWhenEveryTserverIsRegistered() throws Exception {
    ListTabletServersResponse both = registered("10.0.0.1", "10.0.0.2");
    when(mockClient.listTabletServers()).thenReturn(both);

    run();

    verify(mockClient, times(1)).listTabletServers();
  }

  @Test
  public void testWaitsUntilEveryTserverIsRegistered() throws Exception {
    ListTabletServersResponse n1Only = registered("10.0.0.1");
    ListTabletServersResponse both = registered("10.0.0.1", "10.0.0.2");
    when(mockClient.listTabletServers()).thenReturn(n1Only).thenReturn(both);

    run();

    verify(mockClient, times(2)).listTabletServers();
    verify(mockRunnable, times(1)).waitFor(any());
  }

  @Test
  public void testEntryOfAnotherAddressDoesNotCount() throws Exception {
    ListTabletServersResponse leftover = registered("10.0.0.1", "10.0.0.9");
    ListTabletServersResponse both = registered("10.0.0.1", "10.0.0.2");
    when(mockClient.listTabletServers()).thenReturn(leftover).thenReturn(both);

    run();

    verify(mockClient, times(2)).listTabletServers();
  }

  @Test
  public void testDeadEntryCounts() throws Exception {
    List<ServerInfo> servers = new ArrayList<>();
    servers.add(new ServerInfo("ts-1", "10.0.0.1", 9100, false, "ALIVE"));
    servers.add(new ServerInfo("ts-2", "10.0.0.2", 9100, false, "DEAD"));
    ListTabletServersResponse oneDead = mock(ListTabletServersResponse.class);
    when(oneDead.getTabletServersList()).thenReturn(servers);
    when(mockClient.listTabletServers()).thenReturn(oneDead);

    run();

    verify(mockClient, times(1)).listTabletServers();
  }

  @Test
  public void testMatchesAnyRegisteredAddress() throws Exception {
    List<ServerInfo> servers = new ArrayList<>();
    servers.add(new ServerInfo("ts-1", "10.0.0.1", 9100, false, ""));
    ServerInfo overridden = new ServerInfo("ts-2", "172.16.0.9", 9100, false, "");
    overridden.setRegisteredHosts(List.of("172.16.0.9", "127.0.0.1", "10.0.0.2"));
    servers.add(overridden);
    ListTabletServersResponse response = mock(ListTabletServersResponse.class);
    when(response.getTabletServersList()).thenReturn(servers);
    when(mockClient.listTabletServers()).thenReturn(response);

    run();

    verify(mockClient, times(1)).listTabletServers();
  }

  @Test
  public void testCountsEntriesWhenMatchByAddressIsOff() throws Exception {
    setMatchByAddress(false);
    ListTabletServersResponse oneEntry = mock(ListTabletServersResponse.class);
    when(oneEntry.getTabletServersCount()).thenReturn(1);
    ListTabletServersResponse otherAddresses = registered("10.0.0.8", "10.0.0.9");
    when(otherAddresses.getTabletServersCount()).thenReturn(2);
    when(mockClient.listTabletServers()).thenReturn(oneEntry).thenReturn(otherAddresses);

    run();

    verify(mockClient, times(2)).listTabletServers();
  }

  @Test
  public void testCountsEntriesWhenClusterStateCheckIsOff() throws Exception {
    setVerifyClusterState(false);
    ListTabletServersResponse oneEntry = mock(ListTabletServersResponse.class);
    when(oneEntry.getTabletServersCount()).thenReturn(1);
    ListTabletServersResponse otherAddresses = registered("10.0.0.8", "10.0.0.9");
    when(otherAddresses.getTabletServersCount()).thenReturn(2);
    when(mockClient.listTabletServers()).thenReturn(oneEntry).thenReturn(otherAddresses);

    run();

    verify(mockClient, times(2)).listTabletServers();
  }

  @Test
  public void testMatchesSecondaryIp() throws Exception {
    addNode("n3", "10.0.0.3");
    Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> u.getNode("n3").cloudInfo.secondary_private_ip = "10.1.0.5");
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    ListTabletServersResponse all = registered("10.0.0.1", "10.0.0.2", "10.1.0.5");
    when(mockClient.listTabletServers()).thenReturn(all);

    run();

    verify(mockClient, times(1)).listTabletServers();
  }
}
