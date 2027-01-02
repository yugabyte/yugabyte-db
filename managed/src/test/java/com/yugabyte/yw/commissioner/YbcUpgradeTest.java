// Copyright (c) YugabyteDB, Inc

package com.yugabyte.yw.commissioner;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertSame;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyInt;
import static org.mockito.ArgumentMatchers.anyList;
import static org.mockito.ArgumentMatchers.anySet;
import static org.mockito.ArgumentMatchers.argThat;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.atLeastOnce;
import static org.mockito.Mockito.doNothing;
import static org.mockito.Mockito.doThrow;
import static org.mockito.Mockito.lenient;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.typesafe.config.Config;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.tasks.payload.NodeAgentRpcPayload;
import com.yugabyte.yw.commissioner.tasks.subtasks.AnsibleClusterServerCtl;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.KubernetesManagerFactory;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.NodeAgentClient;
import com.yugabyte.yw.common.NodeManager;
import com.yugabyte.yw.common.NodeUniverseContext;
import com.yugabyte.yw.common.NodeUniverseManager;
import com.yugabyte.yw.common.PlatformScheduler;
import com.yugabyte.yw.common.ReleaseManager;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.backuprestore.ybc.YbcProcessHelper.ExtraYbcProcessException;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.Universe.UniverseUpdater;
import com.yugabyte.yw.models.helpers.CloudSpecificInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.TaskType;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.List;
import java.util.Set;
import java.util.UUID;
import java.util.stream.Collectors;
import org.junit.After;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.ArgumentCaptor;
import org.mockito.Mock;
import org.mockito.MockedStatic;
import org.mockito.Mockito;
import org.mockito.junit.MockitoJUnitRunner;
import org.yb.client.YbcClient;
import org.yb.ybc.ControllerStatus;
import org.yb.ybc.RpcControllerStatus;
import org.yb.ybc.UpgradeResponse;
import org.yb.ybc.UpgradeResultResponse;
import org.yb.ybc.VersionResponse;

@RunWith(MockitoJUnitRunner.Silent.class)
public class YbcUpgradeTest extends FakeDBApplication {

  @Mock PlatformScheduler mockPlatformScheduler;
  @Mock RuntimeConfGetter mockConfGetter;
  @Mock Config mockAppConfig;
  @Mock NodeUniverseManager mockNodeUniverseManager;
  @Mock NodeManager mockNodeManager;
  @Mock ReleaseManager mockReleaseManager;
  @Mock KubernetesManagerFactory mockKubernetesManagerFactory;
  @Mock NodeAgentRpcPayload mockNodeAgentRpcPayload;
  @Mock NodeAgentClient mockNodeAgentClient;

  MockedStatic<Util> mockedUtil;

  private YbcClient mockYbcClient;
  private YbcClient mockYbcClient2;
  private Customer defaultCustomer;
  private Universe defaultUniverse;
  private YbcUpgrade ybcUpgrade;

  private final String NEW_YBC_VERSION = "2.0.0-b1";

  @Before
  public void setUp() {
    defaultCustomer = ModelFactory.testCustomer();
    defaultUniverse =
        ModelFactory.createUniverse(
            "Test-Universe-1",
            UUID.randomUUID(),
            defaultCustomer.getId(),
            CloudType.aws,
            null,
            null,
            true);
    when(mockConfGetter.getGlobalConf(eq(GlobalConfKeys.ybcNodeBatchSize))).thenReturn(1);
    when(mockConfGetter.getGlobalConf(eq(GlobalConfKeys.ybcUniverseBatchSize))).thenReturn(1);
    when(mockConfGetter.getGlobalConf(GlobalConfKeys.maxYbcUpgradePollResultTries)).thenReturn(2);
    when(mockConfGetter.getGlobalConf(GlobalConfKeys.ybcUpgradePollResultSleepMs)).thenReturn(10L);
    when(mockConfGetter.getConfForScope(
            any(Universe.class), eq(UniverseConfKeys.ybcAllowScheduledUpgrade)))
        .thenReturn(true);
    when(mockYbcManager.getStableYbcVersion()).thenReturn(NEW_YBC_VERSION);

    // A node with no YBC left after the stop and exactly one after the start.
    lenient()
        .when(mockNodeUniverseManager.runCommand(any(NodeUniverseContext.class), anyList()))
        .thenAnswer(inv -> ybcCommandResponse(inv.getArgument(1), "", "1234"));
    lenient().when(mockYbcManager.getYbcPackageTmpLocation(any(), any(), any())).thenReturn("/tmp");
    lenient().when(mockNodeUniverseManager.getYbHomeDir(any(), any())).thenReturn("/home/yugabyte");
    mockYbcClient = mock(YbcClient.class);
    mockYbcClient2 = mock(YbcClient.class);
    ybcUpgrade =
        new YbcUpgrade(
            mockAppConfig,
            mockPlatformScheduler,
            mockConfGetter,
            mockYbcClientService,
            mockYbcManager,
            mockNodeUniverseManager,
            mockNodeManager,
            mockNodeAgentRpcPayload,
            mockNodeAgentClient);

    mockedUtil = Mockito.mockStatic(Util.class);
    mockedUtil.when(() -> Util.getNodeHomeDir(any(), any())).thenReturn("/home/yugabyte");
    mockedUtil.when(() -> Util.isKubernetesBasedUniverse(any(Universe.class))).thenCallRealMethod();
  }

  @After
  public void TearDown() {
    mockedUtil.close();
  }

  // Answers the YBC process commands of YbcProcessHelper with the given PIDs (still running after
  // the stop, running after the start). Any other command gets an empty success.
  private static ShellResponse ybcCommandResponse(
      List<String> command, String leftAfterStop, String pidsAfterStart) {
    String cmd = String.join(" ", command);
    String prefix = ShellResponse.RUN_COMMAND_OUTPUT_PREFIX + "\n";
    if (cmd.contains("YBC_LEFT:")) {
      return ShellResponse.create(0, prefix + "YBC_STOPPED:\nYBC_LEFT:" + leftAfterStop);
    }
    if (cmd.contains("YBC_PIDS:")) {
      return ShellResponse.create(0, prefix + "YBC_PIDS:" + pidsAfterStart);
    }
    return ShellResponse.create(0, "");
  }

  private void assertUpgradeFailsWithYbcProcesses(String leftAfterStop, String pidsAfterStart) {
    when(mockNodeManager.nodeCommand(any(), any())).thenReturn(ShellResponse.create(0, "{}"));
    lenient()
        .when(mockNodeUniverseManager.runCommand(any(NodeUniverseContext.class), anyList()))
        .thenAnswer(inv -> ybcCommandResponse(inv.getArgument(1), leftAfterStop, pidsAfterStart));
    // A poll would find the new version, as it may when it reaches the new process of a pair.
    // The upgrade must fail anyway.
    UpgradeResultResponse upgradeResultResponse =
        UpgradeResultResponse.newBuilder()
            .setStatus(ControllerStatus.COMPLETE)
            .setCurrentYbcVersion(NEW_YBC_VERSION)
            .build();
    lenient().when(mockYbcClient.UpgradeResult(any())).thenReturn(upgradeResultResponse);
    lenient()
        .when(mockYbcClientService.getNewClient(any(), anyInt(), any()))
        .thenReturn(mockYbcClient);
    String oldYbcVersion = defaultUniverse.getUniverseDetails().getYbcSoftwareVersion();
    ybcUpgrade.scheduleRunner();
    assertEquals(
        oldYbcVersion,
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID())
            .getUniverseDetails()
            .getYbcSoftwareVersion());
  }

  @Test
  public void testUpgradeFailsWhenOldYbcSurvivesStop() {
    assertUpgradeFailsWithYbcProcesses("4321" /* leftAfterStop */, "1234" /* pidsAfterStart */);
  }

  @Test
  public void testUpgradeFailsWhenTwoYbcRunAfterStart() {
    assertUpgradeFailsWithYbcProcesses("" /* leftAfterStop */, "1234 5678" /* pidsAfterStart */);
  }

  @Test
  public void testStartFollowsStopWhenKillAllFails() {
    lenient()
        .when(mockNodeUniverseManager.runCommand(any(NodeUniverseContext.class), anyList()))
        .thenReturn(ShellResponse.create(1, "connection reset"));
    String oldYbcVersion = defaultUniverse.getUniverseDetails().getYbcSoftwareVersion();
    ybcUpgrade.scheduleRunner();
    assertEquals(
        oldYbcVersion,
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID())
            .getUniverseDetails()
            .getYbcSoftwareVersion());
    // The failed kill-all fails the node, but YBC is still started again.
    verify(mockNodeAgentRpcPayload, atLeastOnce())
        .setupServerControlBits(
            any(),
            any(),
            argThat(
                p ->
                    p instanceof AnsibleClusterServerCtl.Params
                        && "start".equals(((AnsibleClusterServerCtl.Params) p).command)));
  }

  @Test
  public void testUpgradeYbcThrowsOnStrayYbc() {
    lenient()
        .when(mockNodeUniverseManager.runCommand(any(NodeUniverseContext.class), anyList()))
        .thenAnswer(inv -> ybcCommandResponse(inv.getArgument(1), "", "1234 5678"));
    // UpgradeYbc's own checks may pass on such a node, so the error must reach it.
    assertThrows(
        ExtraYbcProcessException.class,
        () -> ybcUpgrade.upgradeYBC(defaultUniverse.getUniverseUUID(), NEW_YBC_VERSION, true));
  }

  @Test
  public void testUpgradeYbcKeepsOtherNodeFailuresCaught() throws Exception {
    lenient()
        .when(mockNodeUniverseManager.runCommand(any(NodeUniverseContext.class), anyList()))
        .thenReturn(ShellResponse.create(1, "connection reset"));
    // UpgradeYbc with validateOnlyLiveNodes must get past a node that is down.
    ybcUpgrade.upgradeYBC(defaultUniverse.getUniverseUUID(), NEW_YBC_VERSION, true);
  }

  @Test
  public void testKillAllThenStartKeepsKillAllError() {
    RuntimeException killAllError = new RuntimeException("yb-controller-server is still running");
    RuntimeException startError = new RuntimeException("node agent unreachable");
    List<String> ran = new ArrayList<>();
    RuntimeException thrown =
        assertThrows(
            RuntimeException.class,
            () ->
                YbcUpgrade.killAllThenStart(
                    () -> {
                      throw killAllError;
                    },
                    () -> {
                      ran.add("start");
                      throw startError;
                    }));
    assertSame(killAllError, thrown);
    assertSame(startError, thrown.getSuppressed()[0]);
    assertEquals(List.of("start"), ran);

    ran.clear();
    RuntimeException killAllOnly = new RuntimeException("pgrep failed with exit 2");
    thrown =
        assertThrows(
            RuntimeException.class,
            () ->
                YbcUpgrade.killAllThenStart(
                    () -> {
                      throw killAllOnly;
                    },
                    () -> ran.add("start")));
    assertSame(killAllOnly, thrown);
    assertEquals(0, thrown.getSuppressed().length);
    assertEquals(List.of("start"), ran);
  }

  @Test
  public void testUpgradeSuccess() {
    ShellResponse response = ShellResponse.create(0, "{}");
    when(mockNodeManager.nodeCommand(any(), any())).thenReturn(response);
    UpgradeResultResponse upgradeResultResponse =
        UpgradeResultResponse.newBuilder()
            .setStatus(ControllerStatus.COMPLETE)
            .setCurrentYbcVersion(NEW_YBC_VERSION)
            .build();
    when(mockYbcClient.UpgradeResult(any())).thenReturn(upgradeResultResponse);
    when(mockYbcClientService.getNewClient(any(), anyInt(), any())).thenReturn(mockYbcClient);
    ybcUpgrade.scheduleRunner();
    assertEquals(
        NEW_YBC_VERSION,
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID())
            .getUniverseDetails()
            .getYbcSoftwareVersion());
  }

  @Test
  public void testUpgradeRequestFailure() {
    when(mockYbcClient.Upgrade(any())).thenReturn(null);
    when(mockYbcClientService.getNewClient(any(), anyInt(), any())).thenReturn(mockYbcClient);
    String oldYbcVersion = defaultUniverse.getUniverseDetails().getYbcSoftwareVersion();
    ybcUpgrade.scheduleRunner();
    assertEquals(
        oldYbcVersion,
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID())
            .getUniverseDetails()
            .getYbcSoftwareVersion());
  }

  @Test
  public void testIgnoreFewUpgradeWithUniverseBatchSize() {
    ShellResponse response = ShellResponse.create(0, "{}");
    when(mockNodeManager.nodeCommand(any(), any())).thenReturn(response);
    Universe universe =
        ModelFactory.createUniverse(
            "Test-Universe-2",
            UUID.randomUUID(),
            defaultCustomer.getId(),
            CloudType.aws,
            null,
            null,
            true);
    String oldYbcVersion = universe.getUniverseDetails().getYbcSoftwareVersion();
    UpgradeResponse resp =
        UpgradeResponse.newBuilder()
            .setStatus(RpcControllerStatus.newBuilder().setCode(ControllerStatus.OK).build())
            .build();
    when(mockYbcClient.Upgrade(any())).thenReturn(resp);
    UpgradeResultResponse upgradeResultResponse =
        UpgradeResultResponse.newBuilder()
            .setStatus(ControllerStatus.COMPLETE)
            .setCurrentYbcVersion(NEW_YBC_VERSION)
            .build();
    when(mockYbcClient.UpgradeResult(any())).thenReturn(upgradeResultResponse);
    when(mockYbcClientService.getNewClient(any(), anyInt(), any())).thenReturn(mockYbcClient);
    new YbcUpgrade(
            mockAppConfig,
            mockPlatformScheduler,
            mockConfGetter,
            mockYbcClientService,
            mockYbcManager,
            mockNodeUniverseManager,
            mockNodeManager,
            mockNodeAgentRpcPayload,
            mockNodeAgentClient)
        .scheduleRunner();
    Set<String> universeYbcVersions = new HashSet<>();
    universeYbcVersions.add(
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID())
            .getUniverseDetails()
            .getYbcSoftwareVersion());
    universeYbcVersions.add(
        Universe.getOrBadRequest(universe.getUniverseUUID())
            .getUniverseDetails()
            .getYbcSoftwareVersion());
    Set<String> expectedUniversesYbcVersions = new HashSet<>();
    expectedUniversesYbcVersions.add(oldYbcVersion);
    expectedUniversesYbcVersions.add(NEW_YBC_VERSION);
    assertEquals(expectedUniversesYbcVersions, universeYbcVersions);
  }

  @Test
  public void testIgnoreFewUpgradeWithNodeBatchSize() {
    ShellResponse response = ShellResponse.create(0, "{}");
    when(mockNodeManager.nodeCommand(any(), any())).thenReturn(response);
    Universe universe =
        ModelFactory.createUniverse(
            "Test-Universe-2",
            UUID.randomUUID(),
            defaultCustomer.getId(),
            CloudType.aws,
            null,
            null,
            true);
    String oldYbcVersion = universe.getUniverseDetails().getYbcSoftwareVersion();
    UpgradeResponse resp =
        UpgradeResponse.newBuilder()
            .setStatus(RpcControllerStatus.newBuilder().setCode(ControllerStatus.OK).build())
            .build();
    when(mockYbcClient.Upgrade(any())).thenReturn(resp);
    UpgradeResultResponse upgradeResultResponse =
        UpgradeResultResponse.newBuilder()
            .setStatus(ControllerStatus.COMPLETE)
            .setCurrentYbcVersion(NEW_YBC_VERSION)
            .build();
    when(mockYbcClient.UpgradeResult(any())).thenReturn(upgradeResultResponse);
    when(mockYbcClientService.getNewClient(any(), anyInt(), any())).thenReturn(mockYbcClient);
    when(mockConfGetter.getGlobalConf(eq(GlobalConfKeys.ybcNodeBatchSize))).thenReturn(1);
    when(mockConfGetter.getGlobalConf(eq(GlobalConfKeys.ybcUniverseBatchSize))).thenReturn(2);
    new YbcUpgrade(
            mockAppConfig,
            mockPlatformScheduler,
            mockConfGetter,
            mockYbcClientService,
            mockYbcManager,
            mockNodeUniverseManager,
            mockNodeManager,
            mockNodeAgentRpcPayload,
            mockNodeAgentClient)
        .scheduleRunner();
    Set<String> universeYbcVersions = new HashSet<>();
    universeYbcVersions.add(
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID())
            .getUniverseDetails()
            .getYbcSoftwareVersion());
    universeYbcVersions.add(
        Universe.getOrBadRequest(universe.getUniverseUUID())
            .getUniverseDetails()
            .getYbcSoftwareVersion());
    Set<String> expectedUniversesYbcVersions = new HashSet<>();
    expectedUniversesYbcVersions.add(oldYbcVersion);
    expectedUniversesYbcVersions.add(NEW_YBC_VERSION);
    assertEquals(expectedUniversesYbcVersions, universeYbcVersions);
  }

  @Test
  public void testUpgradeAllWithUniverseBatchSize() {
    ShellResponse response = ShellResponse.create(0, "{}");
    when(mockNodeManager.nodeCommand(any(), any())).thenReturn(response);
    Universe universe =
        ModelFactory.createUniverse(
            "Test-Universe-3",
            UUID.randomUUID(),
            defaultCustomer.getId(),
            CloudType.aws,
            null,
            null,
            true);
    UpgradeResponse resp =
        UpgradeResponse.newBuilder()
            .setStatus(RpcControllerStatus.newBuilder().setCode(ControllerStatus.OK).build())
            .build();
    when(mockYbcClient.Upgrade(any())).thenReturn(resp);
    UpgradeResultResponse upgradeResultResponse =
        UpgradeResultResponse.newBuilder()
            .setStatus(ControllerStatus.COMPLETE)
            .setCurrentYbcVersion(NEW_YBC_VERSION)
            .build();
    when(mockYbcClient.UpgradeResult(any())).thenReturn(upgradeResultResponse);
    when(mockYbcClientService.getNewClient(any(), anyInt(), any())).thenReturn(mockYbcClient);
    when(mockConfGetter.getGlobalConf(eq(GlobalConfKeys.ybcNodeBatchSize))).thenReturn(4);
    when(mockConfGetter.getGlobalConf(eq(GlobalConfKeys.ybcUniverseBatchSize))).thenReturn(2);
    new YbcUpgrade(
            mockAppConfig,
            mockPlatformScheduler,
            mockConfGetter,
            mockYbcClientService,
            mockYbcManager,
            mockNodeUniverseManager,
            mockNodeManager,
            mockNodeAgentRpcPayload,
            mockNodeAgentClient)
        .scheduleRunner();
    assertEquals(
        NEW_YBC_VERSION,
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID())
            .getUniverseDetails()
            .getYbcSoftwareVersion());
    assertEquals(
        NEW_YBC_VERSION,
        Universe.getOrBadRequest(universe.getUniverseUUID())
            .getUniverseDetails()
            .getYbcSoftwareVersion());
  }

  @Test
  public void testUpgradeFailedUniverse() {
    when(mockNodeManager.nodeCommand(any(), any())).thenReturn(ShellResponse.create(1, "{}"));
    doThrow(new RuntimeException()).when(mockYbcManager).waitForYbc(any(), anySet());
    String oldYbcVersion = defaultUniverse.getUniverseDetails().getYbcSoftwareVersion();
    ybcUpgrade.scheduleRunner();
    assertEquals(
        oldYbcVersion,
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID())
            .getUniverseDetails()
            .getYbcSoftwareVersion());
    ybcUpgrade.scheduleRunner();
    assertEquals(
        oldYbcVersion,
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID())
            .getUniverseDetails()
            .getYbcSoftwareVersion());

    UpgradeResultResponse upgradeResultResponse =
        UpgradeResultResponse.newBuilder()
            .setStatus(ControllerStatus.COMPLETE)
            .setCurrentYbcVersion(NEW_YBC_VERSION)
            .build();
    when(mockYbcClient.UpgradeResult(any())).thenReturn(upgradeResultResponse);
    when(mockYbcClientService.getNewClient(any(), anyInt(), any())).thenReturn(mockYbcClient);
    when(mockNodeManager.nodeCommand(any(), any())).thenReturn(ShellResponse.create(0, "{}"));
    doNothing().when(mockYbcManager).waitForYbc(any(), anySet());
    ybcUpgrade.scheduleRunner();
    assertEquals(
        NEW_YBC_VERSION,
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID())
            .getUniverseDetails()
            .getYbcSoftwareVersion());
  }

  @Test
  public void testUpgradeRequestOnUnreachableNodes() {
    when(mockNodeManager.nodeCommand(any(), any())).thenReturn(ShellResponse.create(0, "{}"));
    UpgradeResultResponse upgradeResultResponse =
        UpgradeResultResponse.newBuilder()
            .setStatus(ControllerStatus.COMPLETE)
            .setCurrentYbcVersion(NEW_YBC_VERSION)
            .build();
    UpgradeResultResponse upgradeResultResponseFail =
        UpgradeResultResponse.newBuilder()
            .setStatus(ControllerStatus.COMPLETE)
            .setCurrentYbcVersion(defaultUniverse.getUniverseDetails().getYbcSoftwareVersion())
            .build();
    when(mockYbcClient.UpgradeResult(any())).thenReturn(upgradeResultResponse);
    List<NodeDetails> nodes = new ArrayList<>(defaultUniverse.getNodes());
    when(mockYbcClientService.getNewClient(
            eq(nodes.get(0).cloudInfo.private_ip),
            eq(defaultUniverse.getUniverseDetails().communicationPorts.ybControllerrRpcPort),
            any()))
        .thenReturn(mockYbcClient);
    when(mockYbcClient2.UpgradeResult(any())).thenReturn(upgradeResultResponseFail);
    when(mockYbcClientService.getNewClient(
            eq(nodes.get(1).cloudInfo.private_ip),
            eq(defaultUniverse.getUniverseDetails().communicationPorts.ybControllerrRpcPort),
            any()))
        .thenReturn(mockYbcClient2);
    String oldYbcVersion = defaultUniverse.getUniverseDetails().getYbcSoftwareVersion();
    ybcUpgrade.scheduleRunner();
    assertEquals(
        oldYbcVersion,
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID())
            .getUniverseDetails()
            .getYbcSoftwareVersion());
    when(mockYbcClient2.UpgradeResult(any())).thenReturn(upgradeResultResponse);
    when(mockYbcClientService.getNewClient(
            eq(nodes.get(1).cloudInfo.private_ip),
            eq(defaultUniverse.getUniverseDetails().communicationPorts.ybControllerrRpcPort),
            any()))
        .thenReturn(mockYbcClient2);
    ybcUpgrade.scheduleRunner();
    ybcUpgrade.scheduleRunner();
    assertEquals(
        NEW_YBC_VERSION,
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID())
            .getUniverseDetails()
            .getYbcSoftwareVersion());
  }

  @Test
  public void testDisabledScheduledUniverseUpgrade() {
    ShellResponse response = ShellResponse.create(0, "{}");
    when(mockNodeManager.nodeCommand(any(), any())).thenReturn(response);
    when(mockConfGetter.getConfForScope(
            any(Universe.class), eq(UniverseConfKeys.ybcAllowScheduledUpgrade)))
        .thenReturn(false);
    String oldYbcVersion = defaultUniverse.getUniverseDetails().getYbcSoftwareVersion();
    ybcUpgrade.scheduleRunner();
    assertEquals(
        oldYbcVersion,
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID())
            .getUniverseDetails()
            .getYbcSoftwareVersion());

    UpgradeResponse resp =
        UpgradeResponse.newBuilder()
            .setStatus(RpcControllerStatus.newBuilder().setCode(ControllerStatus.OK).build())
            .build();
    when(mockYbcClient.Upgrade(any())).thenReturn(resp);
    UpgradeResultResponse upgradeResultResponse =
        UpgradeResultResponse.newBuilder()
            .setStatus(ControllerStatus.COMPLETE)
            .setCurrentYbcVersion(NEW_YBC_VERSION)
            .build();
    when(mockYbcClient.UpgradeResult(any())).thenReturn(upgradeResultResponse);
    when(mockYbcClientService.getNewClient(any(), anyInt(), any())).thenReturn(mockYbcClient);
    when(mockConfGetter.getConfForScope(
            any(Universe.class), eq(UniverseConfKeys.ybcAllowScheduledUpgrade)))
        .thenReturn(true);
    ybcUpgrade.scheduleRunner();
    assertEquals(
        NEW_YBC_VERSION,
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID())
            .getUniverseDetails()
            .getYbcSoftwareVersion());
  }

  @Test
  public void testGetUniverseNodeYbcVersions() {
    String version = "2.0.0";
    when(mockYbcClient.version(any()))
        .thenReturn(VersionResponse.newBuilder().setServerVersion(version).build());
    when(mockYbcClientService.getNewClient(any(), anyInt(), any())).thenReturn(mockYbcClient);
    List<String> ybcVersions = ybcUpgrade.getUniverseNodeYbcVersions(defaultUniverse, false);
    assertEquals(2, ybcVersions.size());
    assertEquals(version, ybcVersions.get(0));
    assertEquals(version, ybcVersions.get(1));
  }

  @Test
  public void testGetUniverseNodeYbcVersionsOnlyLiveTrueWithNullClient() {
    String version = "2.0.0";
    List<NodeDetails> nodes = new ArrayList<>(defaultUniverse.getNodes());
    // For the first node, return a valid client; for the second, return null
    when(mockYbcClient.version(any()))
        .thenReturn(VersionResponse.newBuilder().setServerVersion(version).build());
    when(mockYbcClientService.getNewClient(
            eq(nodes.get(0).cloudInfo.private_ip),
            eq(defaultUniverse.getUniverseDetails().communicationPorts.ybControllerrRpcPort),
            any()))
        .thenReturn(mockYbcClient);
    when(mockYbcClientService.getNewClient(
            eq(nodes.get(1).cloudInfo.private_ip),
            eq(defaultUniverse.getUniverseDetails().communicationPorts.ybControllerrRpcPort),
            any()))
        .thenReturn(null);
    List<String> ybcVersions = ybcUpgrade.getUniverseNodeYbcVersions(defaultUniverse, true);
    // Only one live node should return a version
    assertEquals(1, ybcVersions.size());
    assertEquals(version, ybcVersions.get(0));
  }

  @Test
  public void testGetUniverseNodeYbcVersionsOnlyLiveFalseWithNullClient() {
    String version = "2.0.0";
    List<NodeDetails> nodes = new ArrayList<>(defaultUniverse.getNodes());
    // For the first node, return a valid client; for the second, return null
    when(mockYbcClient.version(any()))
        .thenReturn(VersionResponse.newBuilder().setServerVersion(version).build());
    when(mockYbcClientService.getNewClient(
            eq(nodes.get(0).cloudInfo.private_ip),
            eq(defaultUniverse.getUniverseDetails().communicationPorts.ybControllerrRpcPort),
            any()))
        .thenReturn(mockYbcClient);
    when(mockYbcClientService.getNewClient(
            eq(nodes.get(1).cloudInfo.private_ip),
            eq(defaultUniverse.getUniverseDetails().communicationPorts.ybControllerrRpcPort),
            any()))
        .thenReturn(null);
    List<String> ybcVersions = ybcUpgrade.getUniverseNodeYbcVersions(defaultUniverse, false);
    // Both nodes should return a version, but the second one will be "UNKNOWN"
    assertEquals(2, ybcVersions.size());
    assertEquals(version, ybcVersions.get(0));
    assertEquals("UNKNOWN", ybcVersions.get(1));
  }

  @Test
  public void testYbcUpgradeNotAllowedOnInbuiltYbc() {
    UniverseUpdater updater =
        u -> {
          UniverseDefinitionTaskParams params = u.getUniverseDetails();
          params.setEnableYbc(true);
          params.setYbcInstalled(true);
          params.setYbcSoftwareVersion("2.0.0-b0");
          params.getPrimaryCluster().userIntent.setUseYbdbInbuiltYbc(true);
        };
    defaultUniverse = Universe.saveDetails(defaultUniverse.getUniverseUUID(), updater);
    assertFalse(ybcUpgrade.canUpgradeYBCOnK8s(defaultUniverse, NEW_YBC_VERSION));
  }

  @Test
  public void testPollUpgradeTaskResultSkipsMasterOnlyNodes() {
    String masterIp = "10.0.0.99";
    addNode(defaultUniverse, "yb-master-0", masterIp, true /* isMaster */, false /* isTserver */);

    UpgradeResultResponse upgradeResultResponse =
        UpgradeResultResponse.newBuilder()
            .setStatus(ControllerStatus.COMPLETE)
            .setCurrentYbcVersion(NEW_YBC_VERSION)
            .build();
    when(mockYbcClient.UpgradeResult(any())).thenReturn(upgradeResultResponse);
    when(mockYbcClientService.getNewClient(any(), anyInt(), any())).thenReturn(mockYbcClient);
    when(mockYbcClientService.getNewClient(eq(masterIp), anyInt(), any()))
        .thenThrow(new AssertionError("must not poll YBC on master-only nodes"));

    assertTrue(
        ybcUpgrade.pollUpgradeTaskResult(
            defaultUniverse.getUniverseUUID(), NEW_YBC_VERSION, true /* verbose */));
    verify(mockYbcClientService, never()).getNewClient(eq(masterIp), anyInt(), any());
  }

  @Test
  public void testPollUpgradeTaskResultDoesNotSkipStoppedNodes() {
    String stoppedIp = "10.0.0.98";
    addNode(
        defaultUniverse, "yb-tserver-2", stoppedIp, false /* isMaster */, false /* isTserver */);

    UpgradeResultResponse upgradeResultResponse =
        UpgradeResultResponse.newBuilder()
            .setStatus(ControllerStatus.COMPLETE)
            .setCurrentYbcVersion(NEW_YBC_VERSION)
            .build();
    when(mockYbcClient.UpgradeResult(any())).thenReturn(upgradeResultResponse);
    when(mockYbcClientService.getNewClient(any(), anyInt(), any())).thenReturn(mockYbcClient);
    when(mockYbcClient2.UpgradeResult(any())).thenReturn(null);
    when(mockYbcClientService.getNewClient(eq(stoppedIp), anyInt(), any()))
        .thenReturn(mockYbcClient2);

    // Skipping it would stamp the universe while this node stays on the old version (PLAT-20970).
    assertFalse(
        ybcUpgrade.pollUpgradeTaskResult(
            defaultUniverse.getUniverseUUID(), NEW_YBC_VERSION, true /* verbose */));
    verify(mockYbcClientService).getNewClient(eq(stoppedIp), anyInt(), any());
  }

  @Test
  public void testGetUniverseNodeYbcVersionsSkipsMasterOnlyNodes() {
    addNode(
        defaultUniverse, "yb-master-0", "10.0.0.99", true /* isMaster */, false /* isTserver */);
    defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    String version = "2.0.0";
    when(mockYbcClient.version(any()))
        .thenReturn(VersionResponse.newBuilder().setServerVersion(version).build());
    when(mockYbcClientService.getNewClient(any(), anyInt(), any())).thenReturn(mockYbcClient);

    List<String> ybcVersions = ybcUpgrade.getUniverseNodeYbcVersions(defaultUniverse, false);
    assertEquals(2, ybcVersions.size());
    assertEquals(version, ybcVersions.get(0));
    assertEquals(version, ybcVersions.get(1));
  }

  @Test
  public void testUpgradeYbcSkipsMasterOnlyNodesButNotStoppedNodes() throws Exception {
    addNode(
        defaultUniverse, "yb-master-0", "10.0.0.99", true /* isMaster */, false /* isTserver */);
    addNode(
        defaultUniverse, "yb-tserver-2", "10.0.0.98", false /* isMaster */, false /* isTserver */);

    ybcUpgrade.upgradeYBC(defaultUniverse.getUniverseUUID(), NEW_YBC_VERSION, true /* force */);

    ArgumentCaptor<NodeDetails> captor = ArgumentCaptor.forClass(NodeDetails.class);
    verify(mockYbcManager, atLeastOnce())
        .getAnsibleConfigureYbcServerTaskParams(any(), captor.capture(), any(), any(), any());
    List<String> upgraded =
        captor.getAllValues().stream().map(n -> n.nodeName).collect(Collectors.toList());
    assertFalse(upgraded.contains("yb-master-0"));
    // A stopped tserver has isTserver false too, but it must still be upgraded (PLAT-20970).
    assertTrue(upgraded.contains("yb-tserver-2"));
  }

  @Test
  public void testCanUpgradeYbcOnK8sBlockedByCreateBackupLock() {
    lockUniverse(TaskType.CreateBackup);
    assertFalse(ybcUpgrade.canUpgradeYBCOnK8s(defaultUniverse, NEW_YBC_VERSION));
  }

  @Test
  public void testCanUpgradeYbcOnK8sBlockedByCreateBackupScheduleKubernetesLock() {
    lockUniverse(TaskType.CreateBackupScheduleKubernetes);
    assertFalse(ybcUpgrade.canUpgradeYBCOnK8s(defaultUniverse, NEW_YBC_VERSION));
  }

  @Test
  public void testCanUpgradeYbcOnK8sAllowedWhenUnlocked() {
    defaultUniverse = Universe.saveDetails(defaultUniverse.getUniverseUUID(), ybcEnabledUpdater());
    assertTrue(ybcUpgrade.canUpgradeYBCOnK8s(defaultUniverse, NEW_YBC_VERSION));
  }

  @Test
  public void testUpgradeYbcOnK8sSkipsWhenUniverseLockedAfterScheduling() throws Exception {
    // scheduleRunner selects universes before acting on them, so the lock can land in between.
    lockUniverse(TaskType.CreateBackup);

    ybcUpgrade.upgradeYbcOnK8s(
        defaultUniverse.getUniverseUUID(), NEW_YBC_VERSION, false /* force */);

    verify(mockYbcManager, never()).copyYbcPackagesOnK8s(any(), any(), any(), any(), any());
    assertFalse(ybcUpgrade.checkYBCUpgradeProcessExistsOnK8s(defaultUniverse.getUniverseUUID()));
  }

  @Test
  public void testUpgradeYbcOnK8sDoesNotLeakInFlightFlagForInbuiltYbc() throws Exception {
    UniverseUpdater updater =
        u -> {
          UniverseDefinitionTaskParams params = u.getUniverseDetails();
          params.setEnableYbc(true);
          params.setYbcInstalled(true);
          params.setYbcSoftwareVersion("2.0.0-b0");
          params.getPrimaryCluster().userIntent.setUseYbdbInbuiltYbc(true);
        };
    defaultUniverse = Universe.saveDetails(defaultUniverse.getUniverseUUID(), updater);

    ybcUpgrade.upgradeYbcOnK8s(
        defaultUniverse.getUniverseUUID(), NEW_YBC_VERSION, true /* force */);

    // A flag stranded here would block every later InstallYbcSoftwareOnK8s on this universe.
    assertFalse(ybcUpgrade.checkYBCUpgradeProcessExistsOnK8s(defaultUniverse.getUniverseUUID()));
  }

  private UniverseUpdater ybcEnabledUpdater() {
    return u -> {
      UniverseDefinitionTaskParams params = u.getUniverseDetails();
      params.setEnableYbc(true);
      params.setYbcInstalled(true);
      params.setYbcSoftwareVersion("2.0.0-b0");
    };
  }

  private void lockUniverse(TaskType updatingTask) {
    UniverseUpdater updater =
        u -> {
          UniverseDefinitionTaskParams params = u.getUniverseDetails();
          params.setEnableYbc(true);
          params.setYbcInstalled(true);
          params.setYbcSoftwareVersion("2.0.0-b0");
          params.updateInProgress = true;
          params.updatingTask = updatingTask;
        };
    defaultUniverse = Universe.saveDetails(defaultUniverse.getUniverseUUID(), updater);
  }

  private void addNode(
      Universe universe, String nodeName, String ip, boolean isMaster, boolean isTserver) {
    UniverseUpdater updater =
        u -> {
          UniverseDefinitionTaskParams params = u.getUniverseDetails();
          NodeDetails node = new NodeDetails();
          node.nodeName = nodeName;
          node.nodeUuid = UUID.randomUUID();
          node.cloudInfo = new CloudSpecificInfo();
          node.cloudInfo.private_ip = ip;
          node.isMaster = isMaster;
          node.isTserver = isTserver;
          node.placementUuid = params.getPrimaryCluster().uuid;
          params.nodeDetailsSet.add(node);
        };
    Universe.saveDetails(universe.getUniverseUUID(), updater);
  }
}
