// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.upgrade;

import static com.yugabyte.yw.models.TaskInfo.State.Failure;
import static com.yugabyte.yw.models.TaskInfo.State.Success;
import static org.hamcrest.MatcherAssert.assertThat;
import static org.hamcrest.Matchers.containsString;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotEquals;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyBoolean;
import static org.mockito.ArgumentMatchers.anyList;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.Mockito.doAnswer;
import static org.mockito.Mockito.doReturn;
import static org.mockito.Mockito.when;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.ObjectMapper;
import com.fasterxml.jackson.databind.node.ArrayNode;
import com.google.common.collect.ImmutableList;
import com.google.common.net.HostAndPort;
import com.yugabyte.yw.commissioner.Commissioner;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.NodeUniverseContext;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.gflags.GFlagsValidation;
import com.yugabyte.yw.common.gflags.SpecificGFlags;
import com.yugabyte.yw.common.rollback.GFlagsUpgradeRollbackComputer;
import com.yugabyte.yw.common.rollback.RollbackContext;
import com.yugabyte.yw.common.rollback.RollbackSubmission;
import com.yugabyte.yw.forms.GFlagsUpgradeParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UpgradeTaskParams.UpgradeOption;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.StateTransitionDetails;
import com.yugabyte.yw.models.helpers.TaskType;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.stream.Collectors;
import org.junit.Before;
import org.junit.Test;
import play.libs.Json;

public class RollbackGFlagsUpgradeTest extends UpgradeTaskTest {

  private static final SpecificGFlags BEFORE_FLAGS =
      SpecificGFlags.construct(Map.of("master-flag", "m0"), Map.of("tserver-flag", "t0"));
  private static final SpecificGFlags TARGET_FLAGS =
      SpecificGFlags.construct(
          Map.of("master-flag", "m1", "added-master", "x"), Map.of("tserver-flag", "t1"));

  private GFlagsUpgradeRollbackComputer computer;
  private static final HostAndPort MASTER_LEADER =
      HostAndPort.fromString("10.0.0.2").withDefaultPort(11);
  private final List<String> autoFlags = new ArrayList<>();

  @Override
  @Before
  public void setUp() {
    super.setUp();
    factory.globalRuntimeConf().setValue("yb.task.allow_gflags_upgrade_rollback", "true");
    setUnderReplicatedTabletsMock();
    setFollowerLagMock();
    try {
      when(mockYBClient.getClientWithConfig(any())).thenReturn(mockClient);
      when(mockClient.setFlag(any(), anyString(), anyString(), anyBoolean())).thenReturn(true);
      setCheckNodesAreSafeToTakeDown(mockClient);
      when(mockGFlagsAuditHandler.constructGFlagAuditPayload(any()))
          .thenReturn(new ObjectMapper().createObjectNode());
      org.mockito.stubbing.Answer<ShellResponse> runCommandAnswer =
          inv -> {
            List<String> cmd = inv.getArgument(1);
            if (cmd != null && cmd.toString().contains("df")) {
              return ShellResponse.create(0, "104004792");
            }
            if (cmd != null && cmd.toString().contains("command-execution-test")) {
              return ShellResponse.create(
                  0, ShellResponse.RUN_COMMAND_OUTPUT_PREFIX + " command-execution-test");
            }
            return ShellResponse.create(0, "Command output: Linux x86_64");
          };
      when(mockNodeUniverseManager.runCommand(any(NodeUniverseContext.class), anyList()))
          .thenAnswer(runCommandAnswer);
      when(mockNodeUniverseManager.runCommand(
              any(NodeUniverseContext.class), anyList(), anyBoolean()))
          .thenAnswer(runCommandAnswer);
      when(mockGFlagsValidation.extractAutoFlags(anyString(), any(ServerType.class)))
          .thenAnswer(
              inv -> {
                GFlagsValidation.AutoFlagsPerServer perServer =
                    new GFlagsValidation.AutoFlagsPerServer();
                perServer.autoFlagDetails = new ArrayList<>();
                for (String name : autoFlags) {
                  GFlagsValidation.AutoFlagDetails flag = new GFlagsValidation.AutoFlagDetails();
                  flag.name = name;
                  perServer.autoFlagDetails.add(flag);
                }
                return perServer;
              });
    } catch (Exception e) {
      throw new RuntimeException(e);
    }
    computer = app.injector().instanceOf(GFlagsUpgradeRollbackComputer.class);
  }

  @Test
  public void testRollbackGFlagsUpgradeNotRollbackable() {
    assertFalse(Commissioner.canTaskTypeRollback(TaskType.RollbackGFlagsUpgrade));
    assertTrue(Commissioner.canTaskTypeRollback(TaskType.GFlagsUpgrade));
  }

  @Test
  public void testRollbackRestoresSpecificGFlagsAfterFailedRollingUpgrade() {
    setPrimaryFlags(BEFORE_FLAGS);
    TaskInfo failed = failUpgrade(paramsWithPrimaryFlags(TARGET_FLAGS), 2);
    StateTransitionDetails checkpoint = universe().getStateTransitionDetails();
    assertNotNull(checkpoint);
    assertEquals(Boolean.TRUE, checkpoint.getRollbackSupported());
    assertEquals(
        TARGET_FLAGS,
        checkpoint.getTargetUniverseDetails().getPrimaryCluster().userIntent.specificGFlags);
    assertEquals(BEFORE_FLAGS, primaryIntent().specificGFlags);

    RollbackSubmission submission = compute(failed);
    assertEquals(TaskType.RollbackGFlagsUpgrade, submission.getRollbackTaskType());
    TaskInfo rollback = submitRollback(submission);
    assertEquals(Success, rollback.getTaskState());

    List<TaskInfo> confs = gflagConfSubtasks(rollback);
    assertFalse(confs.isEmpty());
    for (TaskInfo conf : confs) {
      Map<String, String> gflags = gflags(conf);
      if (processType(conf) == ServerType.MASTER) {
        assertEquals("m0", gflags.get("master-flag"));
        assertTrue(gflagsToRemove(conf).toString().contains("added-master"));
      } else {
        assertEquals("t0", gflags.get("tserver-flag"));
      }
    }
    assertEquals(BEFORE_FLAGS, primaryIntent().specificGFlags);
    assertRolledBack();
  }

  /**
   * The legacy top-level maps are params fields, not cluster fields; the checkpoint target has them
   * only through GFlagsUpgrade's override.
   */
  @Test
  public void testRollbackRestoresLegacyGFlags() {
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        u -> {
          UserIntent intent = u.getUniverseDetails().getPrimaryCluster().userIntent;
          intent.specificGFlags = null;
          intent.masterGFlags = new HashMap<>(Map.of("master-flag", "m0"));
          intent.tserverGFlags = new HashMap<>(Map.of("tserver-flag", "t0"));
        });
    GFlagsUpgradeParams params = new GFlagsUpgradeParams();
    params.masterGFlags = Map.of("master-flag", "m1", "added-master", "x");
    params.tserverGFlags = Map.of("tserver-flag", "t1");
    params.upgradeOption = UpgradeOption.ROLLING_UPGRADE;
    TaskInfo failed = failUpgrade(params, 2);
    assertEquals(
        "m1",
        universe()
            .getStateTransitionDetails()
            .getTargetUniverseDetails()
            .getPrimaryCluster()
            .userIntent
            .masterGFlags
            .get("master-flag"));

    TaskInfo rollback = submitRollback(compute(failed));
    assertEquals(Success, rollback.getTaskState());
    assertEquals(Map.of("master-flag", "m0"), primaryIntent().masterGFlags);
    assertEquals(Map.of("tserver-flag", "t0"), primaryIntent().tserverGFlags);
    assertRolledBack();
  }

  @Test
  public void testRollbackOfNonRestartUpgradeThatAddedAFlagRestarts() {
    setPrimaryFlags(BEFORE_FLAGS);
    GFlagsUpgradeParams params = paramsWithPrimaryFlags(TARGET_FLAGS);
    params.upgradeOption = UpgradeOption.NON_RESTART_UPGRADE;
    TaskInfo failed = failUpgrade(params, 2);

    RollbackSubmission submission = compute(failed);
    assertEquals(
        UpgradeOption.ROLLING_UPGRADE,
        ((GFlagsUpgradeParams) submission.getParams()).upgradeOption);
    assertEquals(Success, submitRollback(submission).getTaskState());
    assertRolledBack();
  }

  @Test
  public void testRollbackOfNonRestartUpgradeThatOnlyChangedValuesStaysNonRestart() {
    setPrimaryFlags(BEFORE_FLAGS);
    GFlagsUpgradeParams params =
        paramsWithPrimaryFlags(
            SpecificGFlags.construct(Map.of("master-flag", "m1"), Map.of("tserver-flag", "t1")));
    params.upgradeOption = UpgradeOption.NON_RESTART_UPGRADE;
    TaskInfo failed = failUpgrade(params, 2);
    assertEquals(
        UpgradeOption.NON_RESTART_UPGRADE,
        ((GFlagsUpgradeParams) compute(failed).getParams()).upgradeOption);
  }

  @Test
  public void testRollbackRefusedWhenTheUpgradeChangedAnAutoFlag() {
    autoFlags.add("added_master");
    setPrimaryFlags(BEFORE_FLAGS);
    TaskInfo failed = failUpgrade(paramsWithPrimaryFlags(TARGET_FLAGS), 2);
    PlatformServiceException e =
        assertThrows(PlatformServiceException.class, () -> compute(failed));
    assertThat(e.getMessage(), containsString("changed AutoFlags added_master"));
  }

  @Test
  public void testRollbackAllowedWhenAnAutoFlagIsSetButUnchanged() {
    autoFlags.add("master_flag_unchanged");
    SpecificGFlags before =
        SpecificGFlags.construct(
            Map.of("master-flag", "m0", "master_flag_unchanged", "true"),
            Map.of("tserver-flag", "t0"));
    SpecificGFlags target =
        SpecificGFlags.construct(
            Map.of("master-flag", "m1", "master_flag_unchanged", "true"),
            Map.of("tserver-flag", "t1"));
    setPrimaryFlags(before);
    TaskInfo failed = failUpgrade(paramsWithPrimaryFlags(target), 2);
    assertEquals(Success, submitRollback(compute(failed)).getTaskState());
    assertEquals(before, primaryIntent().specificGFlags);
  }

  @Test
  public void testRollbackRefusedForCheckpointFromABuildWithoutIt() {
    setPrimaryFlags(BEFORE_FLAGS);
    TaskInfo failed = failUpgrade(paramsWithPrimaryFlags(TARGET_FLAGS), 2);
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        u -> u.getStateTransitionDetails().setRollbackSupported(null));
    PlatformServiceException e =
        assertThrows(PlatformServiceException.class, () -> compute(failed));
    assertThat(e.getMessage(), containsString("can't roll it back"));
  }

  @Test
  public void testRollbackRefusedWhileYsqlMajorUpgradeIsIncomplete() {
    setPrimaryFlags(BEFORE_FLAGS);
    TaskInfo failed = failUpgrade(paramsWithPrimaryFlags(TARGET_FLAGS), 2);
    when(mockSoftwareUpgradeHelper.isYsqlMajorUpgradeIncomplete(any())).thenReturn(true);
    PlatformServiceException e =
        assertThrows(PlatformServiceException.class, () -> compute(failed));
    assertThat(e.getMessage(), containsString("YSQL major upgrade is in progress"));
  }

  /**
   * NON_ROLLING, as a rolling rollback still runs the per-node availability checks, which need a
   * leader.
   */
  @Test
  public void testRollbackSkipsConsistencyCheckWhenMastersHaveNoLeader() throws Exception {
    setPrimaryFlags(BEFORE_FLAGS);
    GFlagsUpgradeParams params = paramsWithPrimaryFlags(TARGET_FLAGS);
    params.upgradeOption = UpgradeOption.NON_ROLLING_UPGRADE;
    TaskInfo failed = failUpgrade(params, 2);
    RollbackSubmission submission = compute(failed);
    enableClusterConsistencyCheck();
    when(mockClient.getLeaderMasterHostAndPort()).thenReturn(null);
    TaskInfo rollback = submitRollback(submission);
    assertEquals(Success, rollback.getTaskState());
    assertEquals(0, countSubTasks(rollback, TaskType.CheckForClusterServers));
  }

  /**
   * A failed lookup is not a missing leader: the consistency check still runs. With no leader it is
   * skipped, and the rollback succeeds although the mocked servers would fail the check.
   */
  @Test
  public void testRollbackRunsConsistencyCheckWhenLeaderLookupFails() throws Exception {
    setPrimaryFlags(BEFORE_FLAGS);
    TaskInfo failed = failUpgrade(paramsWithPrimaryFlags(TARGET_FLAGS), 2);
    RollbackSubmission submission = compute(failed);
    enableClusterConsistencyCheck();
    when(mockClient.getLeaderMasterHostAndPort())
        .thenThrow(new RuntimeException("lookup failed"))
        .thenReturn(MASTER_LEADER);
    TaskInfo rollback = submitRollback(submission);
    // The mocked servers don't pass the check, which then fails the rollback.
    assertEquals(Failure, rollback.getTaskState());
    assertEquals(1, countSubTasks(rollback, TaskType.CheckForClusterServers));
  }

  @Test
  public void testRollbackRefusedWhenNotEnabled() {
    factory.globalRuntimeConf().setValue("yb.task.allow_gflags_upgrade_rollback", "false");
    setPrimaryFlags(BEFORE_FLAGS);
    TaskInfo failed = failUpgrade(paramsWithPrimaryFlags(TARGET_FLAGS), 2);
    PlatformServiceException e =
        assertThrows(PlatformServiceException.class, () -> compute(failed));
    assertThat(e.getMessage(), containsString("not enabled"));
  }

  @Test
  public void testRollbackRestoresReadReplicaOwnFlags() {
    setPrimaryFlags(BEFORE_FLAGS);
    UUID readReplica = addReadReplica();
    SpecificGFlags replicaBefore =
        SpecificGFlags.construct(Map.of("master-flag", "m0"), Map.of("tserver-flag", "rr0"));
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        u ->
            u.getUniverseDetails().getClusterByUuid(readReplica).userIntent.specificGFlags =
                replicaBefore);
    GFlagsUpgradeParams params = paramsWithPrimaryFlags(BEFORE_FLAGS);
    params.getClusterByUuid(readReplica).userIntent.specificGFlags =
        SpecificGFlags.construct(
            Map.of("master-flag", "m0"), Map.of("tserver-flag", "rr1", "added-tserver", "y"));
    TaskInfo failed = failUpgrade(params, 2);

    TaskInfo rollback = submitRollback(compute(failed));
    assertEquals(Success, rollback.getTaskState());
    Universe universe = universe();
    List<TaskInfo> confs = gflagConfSubtasks(rollback);
    assertFalse(confs.isEmpty());
    for (TaskInfo conf : confs) {
      NodeDetails node = universe.getNode(conf.getTaskParams().get("nodeName").asText());
      assertEquals(readReplica, node.placementUuid);
      assertEquals("rr0", gflags(conf).get("tserver-flag"));
      assertTrue(gflagsToRemove(conf).toString().contains("added-tserver"));
    }
    assertEquals(
        replicaBefore,
        universe.getUniverseDetails().getClusterByUuid(readReplica).userIntent.specificGFlags);
    assertEquals(BEFORE_FLAGS, primaryIntent().specificGFlags);
    assertRolledBack();
  }

  /**
   * A node left in UpdateGFlags whose processes already hold "before" is set Live, not restarted. A
   * read replica node with its own, unchanged flags stands in for one, since the mocked servers
   * never match their target.
   */
  @Test
  public void testRollbackSetsNodeLeftMidUpdateLiveWithoutRestart() {
    setPrimaryFlags(BEFORE_FLAGS);
    UUID readReplica = addReadReplica();
    SpecificGFlags replicaFlags =
        SpecificGFlags.construct(Map.of("master-flag", "m0"), Map.of("tserver-flag", "rr0"));
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        u ->
            u.getUniverseDetails().getClusterByUuid(readReplica).userIntent.specificGFlags =
                replicaFlags);
    TaskInfo failed = failUpgrade(paramsWithPrimaryFlags(TARGET_FLAGS), 2);
    String leftMidUpdate =
        universe().getUniverseDetails().getNodesInCluster(readReplica).iterator().next().nodeName;
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        u -> u.getNode(leftMidUpdate).state = NodeDetails.NodeState.UpdateGFlags);

    TaskInfo rollback = submitRollback(compute(failed));
    assertEquals(Success, rollback.getTaskState());
    for (TaskInfo conf : gflagConfSubtasks(rollback)) {
      assertNotEquals(leftMidUpdate, conf.getTaskParams().get("nodeName").asText());
    }
    assertEquals(BEFORE_FLAGS, primaryIntent().specificGFlags);
    assertRolledBack();
  }

  /** Persisting the flags never resets an intent field whose flag the rollback removes. */
  @Test
  public void testRollbackRestoresIntentFieldsSyncedFromRemovedFlags() {
    setPrimaryFlags(BEFORE_FLAGS);
    boolean ycqlBefore = primaryIntent().enableYCQL;
    SpecificGFlags target =
        SpecificGFlags.construct(
            Map.of("master-flag", "m1"),
            Map.of("tserver-flag", "t1", "start_cql_proxy", String.valueOf(!ycqlBefore)));
    TaskInfo failed = failUpgrade(paramsWithPrimaryFlags(target), 2);
    // As a failure between persisting the primary's flags and a read replica's leaves it: the
    // persist syncs start_cql_proxy into the intent.
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        u -> {
          UserIntent intent = u.getUniverseDetails().getPrimaryCluster().userIntent;
          intent.specificGFlags = target;
          intent.enableYCQL = !ycqlBefore;
        });

    assertEquals(Success, submitRollback(compute(failed)).getTaskState());
    assertEquals(ycqlBefore, primaryIntent().enableYCQL);
    assertEquals(BEFORE_FLAGS, primaryIntent().specificGFlags);
    assertRolledBack();
  }

  private void setPrimaryFlags(SpecificGFlags flags) {
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> u.getUniverseDetails().getPrimaryCluster().userIntent.specificGFlags = flags);
  }

  private UUID addReadReplica() {
    UserIntent curIntent = primaryIntent();
    UserIntent userIntent = new UserIntent();
    TestUtils.copyProviderFields(curIntent, userIntent, confGetter);
    userIntent.numNodes = 3;
    userIntent.ybSoftwareVersion = curIntent.ybSoftwareVersion;
    userIntent.regionList = ImmutableList.of(region.getUuid());
    PlacementInfo pi = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(az1.getUuid(), pi, 1, 1, false);
    PlacementInfoUtil.addPlacementZone(az2.getUuid(), pi, 1, 1, false);
    PlacementInfoUtil.addPlacementZone(az3.getUuid(), pi, 1, 1, true);
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            ApiUtils.mockUniverseUpdaterWithReadReplica(userIntent, pi));
    return defaultUniverse.getUniverseDetails().getReadOnlyClusters().get(0).uuid;
  }

  private GFlagsUpgradeParams paramsWithPrimaryFlags(SpecificGFlags flags) {
    GFlagsUpgradeParams params = new GFlagsUpgradeParams();
    params.clusters = universe().getUniverseDetails().clusters;
    params.getPrimaryCluster().userIntent.specificGFlags = flags;
    params.upgradeOption = UpgradeOption.ROLLING_UPGRADE;
    return params;
  }

  /** Runs the upgrade, failing its {@code confWrite}-th server.conf write. */
  private TaskInfo failUpgrade(GFlagsUpgradeParams params, int confWrite) {
    AtomicInteger writes = new AtomicInteger();
    doAnswer(
            inv -> {
              if (writes.incrementAndGet() == confWrite) {
                throw new RuntimeException("Failed to write server.conf");
              }
              return null;
            })
        .when(mockNodeAgentClient)
        .runServerGFlags(any(), any(), anyString());
    TaskInfo failed =
        submitTask(params, TaskType.GFlagsUpgrade, commissioner, universe().getVersion());
    assertEquals(Failure, failed.getTaskState());
    doReturn(null).when(mockNodeAgentClient).runServerGFlags(any(), any(), anyString());
    return failed;
  }

  /** application.test.conf turns it off. */
  private void enableClusterConsistencyCheck() {
    factory.forUniverse(defaultUniverse).setValue("yb.task.verify_cluster_state", "true");
  }

  private static long countSubTasks(TaskInfo taskInfo, TaskType type) {
    return taskInfo.getSubTasks().stream().filter(t -> t.getTaskType() == type).count();
  }

  private RollbackSubmission compute(TaskInfo failed) {
    return computer.compute(
        new RollbackContext(defaultCustomer, null, failed, failed.getTaskParams()));
  }

  private TaskInfo submitRollback(RollbackSubmission submission) {
    try {
      return waitForTask(
          commissioner.submit(submission.getRollbackTaskType(), submission.getParams()));
    } catch (InterruptedException e) {
      throw new RuntimeException(e);
    }
  }

  private void assertRolledBack() {
    Universe universe = universe();
    assertNull(universe.getStateTransitionDetails());
    assertNull(universe.getUniverseDetails().placementModificationTaskUuid);
    assertFalse(universe.getUniverseDetails().updateInProgress);
    for (NodeDetails node : universe.getNodes()) {
      assertEquals(node.nodeName, NodeDetails.NodeState.Live, node.state);
    }
  }

  private Universe universe() {
    return Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
  }

  private UserIntent primaryIntent() {
    return universe().getUniverseDetails().getPrimaryCluster().userIntent;
  }

  private static List<TaskInfo> gflagConfSubtasks(TaskInfo taskInfo) {
    return taskInfo.getSubTasks().stream()
        .filter(RollbackGFlagsUpgradeTest::isGFlagsConf)
        .collect(Collectors.toList());
  }

  private static boolean isGFlagsConf(TaskInfo taskInfo) {
    return taskInfo.getTaskType() == TaskType.AnsibleConfigureServers
        && "GFlags".equals(taskInfo.getTaskParams().path("type").asText());
  }

  @SuppressWarnings("unchecked")
  private static Map<String, String> gflags(TaskInfo conf) {
    JsonNode gflags = conf.getTaskParams().get("gflags");
    return gflags == null ? Collections.emptyMap() : Json.fromJson(gflags, Map.class);
  }

  private static ArrayNode gflagsToRemove(TaskInfo conf) {
    return (ArrayNode) conf.getTaskParams().get("gflagsToRemove");
  }

  private static ServerType processType(TaskInfo conf) {
    return ServerType.valueOf(conf.getTaskParams().path("properties").path("processType").asText());
  }
}
