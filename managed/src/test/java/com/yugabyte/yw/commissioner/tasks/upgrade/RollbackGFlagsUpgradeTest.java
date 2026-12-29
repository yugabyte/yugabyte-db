// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.upgrade;

import static com.yugabyte.yw.models.TaskInfo.State.Aborted;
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
import static org.mockito.ArgumentMatchers.anyMap;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.ArgumentMatchers.argThat;
import static org.mockito.ArgumentMatchers.endsWith;
import static org.mockito.Mockito.clearInvocations;
import static org.mockito.Mockito.doAnswer;
import static org.mockito.Mockito.doReturn;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.ObjectMapper;
import com.fasterxml.jackson.databind.node.ArrayNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.google.common.collect.ImmutableList;
import com.google.common.collect.ImmutableMap;
import com.google.common.net.HostAndPort;
import com.yugabyte.yw.commissioner.Commissioner;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.commissioner.tasks.XClusterConfigTaskBase;
import com.yugabyte.yw.commissioner.tasks.subtasks.AnsibleConfigureServers;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.NodeUniverseContext;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.gflags.GFlagDetails;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.common.gflags.GFlagsValidation;
import com.yugabyte.yw.common.gflags.SpecificGFlags;
import com.yugabyte.yw.common.rollback.GFlagsUpgradeRollbackComputer;
import com.yugabyte.yw.common.rollback.RollbackContext;
import com.yugabyte.yw.common.rollback.RollbackSubmission;
import com.yugabyte.yw.forms.BackupRequestParams;
import com.yugabyte.yw.forms.GFlagsUpgradeParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UpgradeTaskParams.UpgradeOption;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.NodeAgent;
import com.yugabyte.yw.models.Schedule;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.StateTransitionDetails;
import com.yugabyte.yw.models.helpers.TaskType;
import com.yugabyte.yw.models.helpers.exporters.audit.AuditLogConfig;
import com.yugabyte.yw.models.helpers.exporters.audit.YSQLAuditConfig;
import com.yugabyte.yw.nodeagent.ServerControlInput;
import com.yugabyte.yw.nodeagent.ServerControlOutput;
import com.yugabyte.yw.nodeagent.ServerControlType;
import com.yugabyte.yw.nodeagent.ServerGFlagsInput;
import java.net.URI;
import java.time.Duration;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.function.Predicate;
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

  private static final SpecificGFlags FAKE_SERVER_FLAGS =
      SpecificGFlags.construct(Map.of("master_flag", "m0"), Map.of("tserver_flag", "t0"));
  private static final SpecificGFlags ADDED_TSERVER_FLAG =
      SpecificGFlags.construct(
          Map.of("master_flag", "m0"), Map.of("tserver_flag", "t0", "added_tserver", "x"));

  private static final SpecificGFlags CHANGED_TSERVER_FLAG =
      SpecificGFlags.construct(Map.of("master_flag", "m0"), Map.of("tserver_flag", "t1"));

  private GFlagsUpgradeRollbackComputer computer;
  private static final HostAndPort MASTER_LEADER =
      HostAndPort.fromString("10.0.0.2").withDefaultPort(11);
  private static final Map<String, String> FLAGS_YBA_ALSO_SETS =
      ImmutableMap.<String, String>builder()
          .put(GFlagsUtil.YSQL_HBA_CONF_CSV, "host all all 0.0.0.0/0 md5")
          .put(GFlagsUtil.YSQL_PG_CONF_CSV, "log_connections=on")
          .put(GFlagsUtil.UNDEFOK, "user_flag")
          .put(GFlagsUtil.ALLOWED_PREVIEW_FLAGS_CSV, "user_preview")
          .put(GFlagsUtil.TIMESTAMP_HISTORY_RETENTION_INTERVAL_SEC, "900")
          .put(GFlagsUtil.PSQL_PROXY_BIND_ADDRESS, "0.0.0.0:5433")
          .put(XClusterConfigTaskBase.XCLUSTER_ROOT_CERTS_DIR_GFLAG, "/user-certs")
          .build();

  private final List<String> autoFlags = new ArrayList<>();
  private final Map<String, String> flagDefaults = new HashMap<>();
  private FakeServers fakeServers;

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
      when(mockGFlagsAuditHandler.constructGFlagAuditPayload(
              any(GFlagsUpgradeParams.class), anyMap()))
          .thenReturn(new ObjectMapper().createObjectNode());
      org.mockito.stubbing.Answer<ShellResponse> runCommandAnswer =
          inv -> {
            List<String> cmd = inv.getArgument(1);
            if (fakeServers != null && cmd != null && cmd.get(0).equals("cat")) {
              return fakeServers.readServerConf(inv.getArgument(0), cmd.get(1));
            }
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
      when(mockGFlagsValidation.extractGFlags(anyString(), anyString(), anyBoolean()))
          .thenAnswer(
              inv ->
                  flagDefaults.entrySet().stream()
                      .map(
                          e -> {
                            GFlagDetails flag = new GFlagDetails();
                            flag.name = e.getKey();
                            flag.defaultValue = e.getValue();
                            return flag;
                          })
                      .collect(Collectors.toList()));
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
    assertTrue(countSubTasks(rollback, TaskType.CheckNodeDataDirDiskSpace) > 0);
    assertEquals(Map.of("master-flag", "m0"), primaryIntent().masterGFlags);
    assertEquals(Map.of("tserver-flag", "t0"), primaryIntent().tserverGFlags);
    assertRolledBack();
  }

  /** With a flag that YBA generates a value for once the user doesn't set it, and a preview one. */
  @Test
  public void testRollbackOfNonRestartUpgradeThatAddedFlagsResetsThemWithoutRestart()
      throws Exception {
    flagDefaults.put("added_tserver", "");
    flagDefaults.put("added_preview", "false");
    flagDefaults.put(GFlagsUtil.ALLOWED_PREVIEW_FLAGS_CSV, "");
    flagDefaults.put(GFlagsUtil.METRIC_NODE_NAME, "build-host:9000");
    startFakeServers();
    Map<String, String> nodeNames = fakeServers.runningValues(GFlagsUtil.METRIC_NODE_NAME);
    TaskInfo failed =
        failNonRestartUpgrade(
            Map.of(
                "tserver_flag",
                "t1",
                "added_tserver",
                "x",
                "added_preview",
                "true",
                GFlagsUtil.ALLOWED_PREVIEW_FLAGS_CSV,
                "added_preview",
                GFlagsUtil.METRIC_NODE_NAME,
                "custom"));
    int tservers = universe().getTServers().size();
    assertEquals(tservers - 1, fakeServers.runningWith("added_preview", "true").size());

    RollbackSubmission submission = compute(failed);
    assertEquals(
        UpgradeOption.NON_RESTART_UPGRADE,
        ((GFlagsUpgradeParams) submission.getParams()).upgradeOption);
    assertEquals(Success, submitRollback(submission).getTaskState());
    assertEquals(tservers, fakeServers.runningWith("tserver_flag", "t0").size());
    assertEquals(tservers, fakeServers.runningWith("added_tserver", "").size());
    assertEquals(tservers, fakeServers.runningWith("added_preview", "false").size());
    assertEquals(
        tservers, fakeServers.runningWith(GFlagsUtil.ALLOWED_PREVIEW_FLAGS_CSV, "").size());
    assertEquals(nodeNames, fakeServers.runningValues(GFlagsUtil.METRIC_NODE_NAME));
    assertEquals(Collections.emptySet(), fakeServers.stopped);
    fakeServers.serverConfs.forEach(
        (server, conf) -> assertFalse(server, conf.containsKey("added_tserver")));
    assertRolledBack();
  }

  /** Without the user setting them, each of these has the value that a YBA feature gives it. */
  @Test
  public void testRollbackOfNonRestartUpgradeThatAddedFlagsYbaAlsoSets() throws Exception {
    enableFeaturesThatSetGFlags();
    startFakeServers();
    Map<String, Map<String, String>> before = fakeServers.runningOrDefault();
    failNonRestartUpgradeAndRollBack(FLAGS_YBA_ALSO_SETS);
    assertEquals(before, fakeServers.runningOrDefault());
  }

  /** The user's values stay the same, but server.conf also has YBA's part of them. */
  @Test
  public void testRollbackOfNonRestartUpgradeKeepsYbasPartOfAFlag() throws Exception {
    enableFeaturesThatSetGFlags();
    startFakeServers();
    upgradeFakeServers(
        SpecificGFlags.construct(
            Map.of("master_flag", "m0"),
            ImmutableMap.<String, String>builder()
                .putAll(FLAGS_YBA_ALSO_SETS)
                .put("tserver_flag", "t0")
                .build()));
    Map<String, Map<String, String>> before = fakeServers.runningOrDefault();
    failNonRestartUpgradeAndRollBack(FLAGS_YBA_ALSO_SETS);
    assertEquals(before, fakeServers.runningOrDefault());
  }

  private void failNonRestartUpgradeAndRollBack(Map<String, String> tserverFlags) {
    TaskInfo failed =
        failNonRestartUpgrade(
            ImmutableMap.<String, String>builder()
                .putAll(tserverFlags)
                .put("tserver_flag", "t1")
                .build());
    assertEquals(
        universe().getTServers().size() - 1, fakeServers.runningWith("tserver_flag", "t1").size());
    assertEquals(Success, submitRollback(compute(failed)).getTaskState());
    assertEquals(Collections.emptySet(), fakeServers.stopped);
    assertRolledBack();
  }

  /** YSQL auth, connection pooling, audit logs, xCluster and point-in-time restore. */
  private void enableFeaturesThatSetGFlags() {
    FLAGS_YBA_ALSO_SETS.keySet().forEach(flag -> flagDefaults.put(flag, ""));
    YSQLAuditConfig ysqlAuditConfig = new YSQLAuditConfig();
    ysqlAuditConfig.setEnabled(true);
    AuditLogConfig auditLogConfig = new AuditLogConfig();
    auditLogConfig.setYsqlAuditConfig(ysqlAuditConfig);
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        u -> {
          UserIntent userIntent = u.getUniverseDetails().getPrimaryCluster().userIntent;
          userIntent.enableYSQLAuth = true;
          userIntent.enableConnectionPooling = true;
          userIntent.auditLogConfig = auditLogConfig;
          u.getUniverseDetails().xClusterInfo.sourceRootCertDirPath = "/yugabyte-tls-producer";
        });
    BackupRequestParams backupParams = new BackupRequestParams();
    backupParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    backupParams.storageConfigUUID =
        ModelFactory.createS3StorageConfig(defaultCustomer, "gflags-rollback").getConfigUUID();
    backupParams.enablePointInTimeRestore = true;
    backupParams.schedulingFrequency = Duration.ofDays(1).toMillis();
    TestUtils.setFakeHttpContext(defaultUser);
    Schedule.create(
        defaultCustomer.getUuid(),
        backupParams,
        TaskType.CreateBackup,
        backupParams.schedulingFrequency,
        null);
  }

  @Test
  public void testRollbackOfNonRestartUpgradeRefusedWhenAnAddedFlagCannotBeReset() {
    flagDefaults.put("added_tserver", "0");
    flagDefaults.put("num_concurrent_backfills_allowed", "-1");
    flagDefaults.put("tablet_overhead_size_percentage", "-1000");
    setPrimaryFlags(BEFORE_FLAGS);
    GFlagsUpgradeParams params =
        paramsWithPrimaryFlags(
            SpecificGFlags.construct(
                Map.of("master-flag", "m0"),
                Map.of(
                    "tserver-flag", "t0",
                    "added_tserver", "1",
                    "hidden-flag", "1",
                    "num_concurrent_backfills_allowed", "1",
                    "tablet_overhead_size_percentage", "12")));
    params.upgradeOption = UpgradeOption.NON_RESTART_UPGRADE;
    TaskInfo failed = failUpgrade(params, 2);
    PlatformServiceException e =
        assertThrows(PlatformServiceException.class, () -> compute(failed));
    assertThat(
        e.getMessage(),
        containsString(
            "Cannot remove TSERVER gflags hidden_flag, num_concurrent_backfills_allowed,"
                + " tablet_overhead_size_percentage without a restart"));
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

  /** The upgrade fails after it persisted its flags, which turned YCQL off in the intent too. */
  @Test
  public void testRollbackPutsBackAFlagTheUpgradeRemoved() throws Exception {
    startFakeServers();
    Map<String, Map<String, String>> confsBefore = new HashMap<>(fakeServers.serverConfs);
    Set<String> tservers = fakeServers.runningWith("tserver_flag", "t0");
    assertEquals(3, tservers.size());
    TaskInfo failed =
        failUpgrade(
            paramsWithPrimaryFlags(SpecificGFlags.construct(Map.of("master_flag", "m0"), Map.of())),
            2);
    assertEquals(2, fakeServers.runningWith("tserver_flag", "t0").size());

    assertEquals(Success, submitRollback(compute(failed)).getTaskState());
    assertEquals(confsBefore, fakeServers.serverConfs);
    assertEquals(tservers, fakeServers.runningWith("tserver_flag", "t0"));
    assertRolledBack();
  }

  @Test
  public void testRollbackAfterPersistRestoresServerConfs() throws Exception {
    startFakeServers();
    Map<String, Map<String, String>> confsBefore = new HashMap<>(fakeServers.serverConfs);
    assertTrue(primaryIntent().enableYCQL);
    Map<String, String> tserverFlags = Map.of("tserver_flag", "t0", "start_cql_proxy", "false");
    SpecificGFlags target = SpecificGFlags.construct(Map.of("master_flag", "m0"), tserverFlags);
    TaskInfo failed = failUpgrade(paramsWithPrimaryFlags(target), 6);
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        u -> {
          UserIntent intent = u.getUniverseDetails().getPrimaryCluster().userIntent;
          intent.specificGFlags = target;
          intent.enableYCQL = false;
        });
    Set<String> onTarget = fakeServers.runningWith("start_cql_proxy", "false");
    Set<String> expected = new HashSet<>(onTarget);
    expected.addAll(tserversLeftMidUpdate());
    fakeServers.stopped.clear();

    assertEquals(Success, submitRollback(compute(failed)).getTaskState());
    assertEquals(confsBefore, fakeServers.serverConfs);
    assertTrue(primaryIntent().enableYCQL);
    // Not the whole cluster, although the rollback changes the intent.
    assertTrue(fakeServers.stopped.toString(), expected.containsAll(fakeServers.stopped));
    assertTrue(fakeServers.stopped.toString(), fakeServers.stopped.containsAll(onTarget));
    assertRolledBack();
  }

  @Test
  public void testRollbackFailsKmsCheckBeforeRestartingMasters() {
    TaskInfo rollback = rollbackWithKmsDown(false /* keyCached */);
    assertEquals(Failure, rollback.getTaskState());
    assertEquals(Failure, getKmsCheck(rollback).getTaskState());
    assertEquals(0, countSubTasks(rollback, TaskType.AnsibleClusterServerCtl));
  }

  @Test
  public void testRollbackWithCachedKeySkipsKmsCheck() {
    TaskInfo rollback = rollbackWithKmsDown(true /* keyCached */);
    assertEquals(Success, rollback.getTaskState());
    assertNoKmsCheck(rollback);
    assertRolledBack();
  }

  private TaskInfo rollbackWithKmsDown(boolean keyCached) {
    setPrimaryFlags(BEFORE_FLAGS);
    RollbackSubmission submission = compute(failUpgrade(paramsWithPrimaryFlags(TARGET_FLAGS), 2));
    setUpUniverseKeyInKms(defaultUniverse.getUniverseUUID(), false /* kmsWorks */);
    if (keyCached) {
      cacheUniverseKey(defaultUniverse.getUniverseUUID());
    }
    return submitRollback(submission);
  }

  @Test
  public void testRollbackRetries() {
    verifyRollbackRetries(UpgradeOption.ROLLING_UPGRADE);
  }

  @Test
  public void testNonRollingRollbackRetries() {
    verifyRollbackRetries(UpgradeOption.NON_ROLLING_UPGRADE);
  }

  /** The mocked servers never match their target, so every retry acts on all of them. */
  private void verifyRollbackRetries(UpgradeOption upgradeOption) {
    setPrimaryFlags(BEFORE_FLAGS);
    GFlagsUpgradeParams params = paramsWithPrimaryFlags(TARGET_FLAGS);
    params.upgradeOption = upgradeOption;
    RollbackSubmission submission = compute(failUpgrade(params, 2));
    GFlagsUpgradeParams rollbackParams = (GFlagsUpgradeParams) submission.getParams();
    rollbackParams.sleepAfterMasterRestartMillis = 0;
    rollbackParams.sleepAfterTServerRestartMillis = 0;
    rollbackParams.creatingUser = defaultUser;
    TestUtils.setFakeHttpContext(defaultUser);
    super.verifyTaskRetries(
        defaultCustomer,
        submission.getCustomerTaskType(),
        CustomerTask.TargetType.Universe,
        defaultUniverse.getUniverseUUID(),
        submission.getRollbackTaskType(),
        rollbackParams,
        false);
    assertEquals(BEFORE_FLAGS, primaryIntent().specificGFlags);
    assertRolledBack();
  }

  /**
   * A server.conf is rewritten before its process stops. A rollback aborted in between leaves the
   * process on the flag the failed upgrade added, with nothing on disk to show it.
   */
  @Test
  public void testRetryRestartsProcessStillRunningAnAddedFlag() throws Exception {
    startFakeServers();
    TaskInfo failed = failUpgrade(paramsWithPrimaryFlags(ADDED_TSERVER_FLAG), 2);
    Set<String> onTarget = fakeServers.runningWith("added_tserver");
    assertEquals(onTarget.toString(), 1, onTarget.size());

    TaskInfo aborted = abortRollbackBeforeFirst(TaskType.AnsibleClusterServerCtl, compute(failed));
    assertEquals(onTarget, fakeServers.runningWith("added_tserver"));
    fakeServers.stopped.clear();

    assertEquals(Success, retry(aborted).getTaskState());
    assertEquals(Collections.emptySet(), fakeServers.runningWith("added_tserver"));
    assertEquals(onTarget, fakeServers.stopped);
    assertRolledBack();
  }

  /** The universe's own flags are still "before" when the upgrade failed before persisting. */
  @Test
  public void testRollbackIsAuditedAgainstTheFailedUpgradesFlags() {
    setPrimaryFlags(BEFORE_FLAGS);
    TaskInfo failed = failUpgrade(paramsWithPrimaryFlags(TARGET_FLAGS), 2);
    assertEquals(BEFORE_FLAGS, primaryIntent().specificGFlags);
    clearInvocations(mockGFlagsAuditHandler);

    assertEquals(Success, submitRollback(compute(failed)).getTaskState());
    UUID primary = universe().getUniverseDetails().getPrimaryCluster().uuid;
    verify(mockGFlagsAuditHandler)
        .constructGFlagAuditPayload(
            argThat(
                (GFlagsUpgradeParams params) ->
                    BEFORE_FLAGS.equals(params.getPrimaryCluster().userIntent.specificGFlags)),
            argThat(
                (Map<UUID, Cluster> old) ->
                    TARGET_FLAGS.equals(old.get(primary).userIntent.specificGFlags)));
  }

  /** The process is back on its old flags before yb-controller is started again. */
  @Test
  public void testRetryStartsControllerThatAFailedRollbackLeftStopped() throws Exception {
    startFakeServers();
    GFlagsUpgradeParams params = paramsWithPrimaryFlags(ADDED_TSERVER_FLAG);
    params.setYbcInstalled(true);
    TaskInfo failed = failUpgrade(params, 2);
    String controller =
        fakeServers.runningWith("added_tserver").iterator().next().split("/")[0] + "/controller";
    assertTrue(fakeServers.controllers.contains(controller));

    fakeServers.failStartOf = controller;
    RollbackSubmission submission = compute(failed);
    TaskInfo rollback = submitRollback(submission);
    assertEquals(Failure, rollback.getTaskState());
    fakeServers.failStartOf = null;
    assertEquals(Collections.emptySet(), fakeServers.runningWith("added_tserver"));
    assertFalse(fakeServers.controllers.contains(controller));
    CustomerTask.create(
        defaultCustomer,
        defaultUniverse.getUniverseUUID(),
        rollback.getUuid(),
        CustomerTask.TargetType.Universe,
        submission.getCustomerTaskType(),
        defaultUniverse.getName());

    assertEquals(Success, retry(rollback).getTaskState());
    assertTrue(fakeServers.controllers.contains(controller));
    assertRolledBack();
  }

  /** NON_ROLLING rewrites every server.conf before it stops anything. */
  @Test
  public void testRetryOfNonRollingRestartsEveryProcessStillRunningAnAddedFlag() throws Exception {
    startFakeServers();
    GFlagsUpgradeParams params = paramsWithPrimaryFlags(ADDED_TSERVER_FLAG);
    params.upgradeOption = UpgradeOption.NON_ROLLING_UPGRADE;
    fakeServers.failStartOf = universe().getTServers().get(0).cloudInfo.private_ip + "/tserver";
    TaskInfo failed =
        submitTask(params, TaskType.GFlagsUpgrade, commissioner, universe().getVersion());
    assertEquals(Failure, failed.getTaskState());
    fakeServers.failStartOf = null;
    int tservers = universe().getTServers().size();
    assertEquals(tservers - 1, fakeServers.runningWith("added_tserver").size());

    TaskInfo aborted = abortRollbackBeforeFirst(TaskType.AnsibleClusterServerCtl, compute(failed));
    assertEquals(tservers - 1, fakeServers.runningWith("added_tserver").size());

    assertEquals(Success, retry(aborted).getTaskState());
    assertEquals(Collections.emptySet(), fakeServers.runningWith("added_tserver"));
    assertEquals(tservers, fakeServers.runningWith("tserver_flag").size());
    assertRolledBack();
  }

  /** NON_RESTART rewrites server.conf before it sets the flags in memory. */
  @Test
  public void testRetryOfNonRestartResetsEveryValueInMemoryWithoutRestart() throws Exception {
    flagDefaults.put("added_tserver", "0");
    startFakeServers();
    TaskInfo failed = failNonRestartUpgrade(Map.of("tserver_flag", "t1", "added_tserver", "x"));
    int tservers = universe().getTServers().size();
    assertEquals(tservers - 1, fakeServers.runningWith("tserver_flag", "t1").size());

    TaskInfo aborted = abortRollbackBeforeFirst(TaskType.SetFlagInMemory, compute(failed));
    assertEquals(tservers - 1, fakeServers.runningWith("tserver_flag", "t1").size());
    assertEquals(tservers - 1, fakeServers.runningWith("added_tserver", "x").size());

    assertEquals(Success, retry(aborted).getTaskState());
    assertEquals(tservers, fakeServers.runningWith("tserver_flag", "t0").size());
    // The first tserver never got it.
    assertEquals(tservers - 1, fakeServers.runningWith("added_tserver", "0").size());
    assertEquals(Collections.emptySet(), fakeServers.runningWith("added_tserver", "x"));
    assertEquals(Collections.emptySet(), fakeServers.stopped);
    assertRolledBack();
  }

  /** /varz lists every flag, so an added flag at its default value looks the same everywhere. */
  @Test
  public void testRollbackSkipsUnreachedProcessWhenTheAddedFlagIsAtItsDefault() throws Exception {
    startFakeServers();
    fakeServers.defaults.put("added_tserver", "x");
    TaskInfo failed = failUpgrade(paramsWithPrimaryFlags(ADDED_TSERVER_FLAG), 2);
    Set<String> onTarget = fakeServers.runningWith("added_tserver");
    fakeServers.stopped.clear();

    assertEquals(Success, submitRollback(compute(failed)).getTaskState());
    assertEquals(onTarget, fakeServers.stopped);
    assertRolledBack();
  }

  /** With YSQL auth on, YBA sets ysql_hba_conf_csv, which /varz masks. */
  @Test
  public void testRollbackSkipsUnreachedProcessWhenYsqlAuthIsOn() throws Exception {
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              UserIntent intent = u.getUniverseDetails().getPrimaryCluster().userIntent;
              intent.enableYSQL = true;
              intent.enableYSQLAuth = true;
            });
    startFakeServers();
    assertFalse(fakeServers.runningWith("ysql_hba_conf_csv").isEmpty());
    fakeServers.masked.add("ysql_hba_conf_csv");
    TaskInfo failed = failUpgrade(paramsWithPrimaryFlags(ADDED_TSERVER_FLAG), 2);
    Set<String> onTarget = fakeServers.runningWith("added_tserver");
    // The second node's server.conf was not rewritten, but it is left mid-update.
    Set<String> expected = new HashSet<>(onTarget);
    expected.addAll(tserversLeftMidUpdate());
    assertEquals(expected.toString(), 2, expected.size());
    fakeServers.stopped.clear();

    assertEquals(Success, submitRollback(compute(failed)).getTaskState());
    assertEquals(expected, fakeServers.stopped);
    assertRolledBack();
  }

  @Test
  public void testRetryRestartsProcessStillRunningAnAddedSensitiveFlag() throws Exception {
    startFakeServers();
    fakeServers.masked.add("added_tserver");
    TaskInfo failed = failUpgrade(paramsWithPrimaryFlags(ADDED_TSERVER_FLAG), 2);
    assertEquals(1, fakeServers.runningWith("added_tserver").size());

    TaskInfo aborted = abortRollbackBeforeFirst(TaskType.AnsibleClusterServerCtl, compute(failed));
    assertEquals(1, fakeServers.runningWith("added_tserver").size());

    assertEquals(Success, retry(aborted).getTaskState());
    assertEquals(Collections.emptySet(), fakeServers.runningWith("added_tserver"));
    assertRolledBack();
  }

  @Test
  public void testRetryRestartsProcessStillRunningAChangedSensitiveValue() throws Exception {
    startFakeServers();
    fakeServers.masked.add("tserver_flag");
    TaskInfo failed = failUpgrade(paramsWithPrimaryFlags(CHANGED_TSERVER_FLAG), 2);
    assertEquals(1, fakeServers.runningWith("tserver_flag", "t1").size());

    TaskInfo aborted = abortRollbackBeforeFirst(TaskType.AnsibleClusterServerCtl, compute(failed));
    assertEquals(1, fakeServers.runningWith("tserver_flag", "t1").size());

    assertEquals(Success, retry(aborted).getTaskState());
    assertEquals(Collections.emptySet(), fakeServers.runningWith("tserver_flag", "t1"));
    assertRolledBack();
  }

  /**
   * The master's restart sets the node back to Live. A rollback aborted after that, with the node's
   * tserver still to be restarted, leaves it Live with a server.conf the tserver doesn't run with.
   */
  @Test
  public void testRollbackRestartsLiveNodeStillRunningAChangedSensitiveValue() throws Exception {
    startFakeServers();
    fakeServers.masked.add("tserver_flag");
    TaskInfo failed = failUpgrade(paramsWithPrimaryFlags(CHANGED_TSERVER_FLAG), 2);
    String server = fakeServers.runningWith("tserver_flag", "t1").iterator().next();
    assertFalse(tserversLeftMidUpdate().contains(server));
    Map<String, String> conf = new HashMap<>(fakeServers.serverConfs.get(server));
    conf.put("tserver_flag", "t0");
    fakeServers.serverConfs.put(server, conf);

    assertEquals(Success, submitRollback(compute(failed)).getTaskState());
    assertEquals(Collections.emptySet(), fakeServers.runningWith("tserver_flag", "t1"));
    assertRolledBack();
  }

  /**
   * A flag this upgrade doesn't touch can still differ on a node an earlier one left mid-update.
   */
  @Test
  public void testRollbackRestartsProcessLeftMidUpdateWithAStaleSensitiveValue() throws Exception {
    startFakeServers();
    fakeServers.masked.add("tserver_flag");
    TaskInfo failed = failUpgrade(paramsWithPrimaryFlags(ADDED_TSERVER_FLAG), 2);
    String server = tserversLeftMidUpdate().iterator().next();
    Map<String, String> stale = new HashMap<>(fakeServers.running.get(server));
    stale.put("tserver_flag", "stale");
    fakeServers.running.put(server, stale);

    assertEquals(Success, submitRollback(compute(failed)).getTaskState());
    assertEquals(Collections.emptySet(), fakeServers.runningWith("tserver_flag", "stale"));
    assertRolledBack();
  }

  /** The forward task shares the check when yb.task.verify_gflags_on_node is on. */
  @Test
  public void testRetryOfForwardUpgradeRestartsProcessStillRunningADroppedFlag() throws Exception {
    verifyForwardRetryRestartsProcessesStillRunningADroppedFlag(
        UpgradeOption.ROLLING_UPGRADE, 1 /* confsRewritten */);
  }

  /** Every server.conf is already on the target, so only the running flags show what is left. */
  @Test
  public void testRetryOfNonRollingForwardUpgradeRestartsEveryProcessStillRunningADroppedFlag()
      throws Exception {
    verifyForwardRetryRestartsProcessesStillRunningADroppedFlag(
        UpgradeOption.NON_ROLLING_UPGRADE, universe().getTServers().size());
  }

  private void verifyForwardRetryRestartsProcessesStillRunningADroppedFlag(
      UpgradeOption upgradeOption, int confsRewritten) throws Exception {
    startFakeServers();
    upgradeFakeServers(ADDED_TSERVER_FLAG);
    factory.globalRuntimeConf().setValue("yb.task.verify_gflags_on_node", "true");
    GFlagsUpgradeParams params = paramsWithPrimaryFlags(FAKE_SERVER_FLAGS);
    params.upgradeOption = upgradeOption;
    params.setUniverseUUID(defaultUniverse.getUniverseUUID());
    params.expectedUniverseVersion = universe().getVersion();
    params.creatingUser = defaultUser;
    TestUtils.setFakeHttpContext(defaultUser);
    TaskInfo aborted =
        abortRollbackBeforeFirst(
            TaskType.AnsibleClusterServerCtl,
            new RollbackSubmission(
                TaskType.GFlagsUpgrade, params, CustomerTask.TaskType.GFlagsUpgrade));
    Set<String> tservers = fakeServers.runningWith("added_tserver");
    assertEquals(universe().getTServers().size(), tservers.size());
    assertEquals(
        confsRewritten,
        tservers.stream()
            .filter(server -> !fakeServers.serverConfs.get(server).containsKey("added_tserver"))
            .count());
    assertEquals(Collections.emptySet(), fakeServers.stopped);

    assertEquals(Success, retry(aborted).getTaskState());
    assertEquals(Collections.emptySet(), fakeServers.runningWith("added_tserver"));
    assertEquals(tservers, fakeServers.stopped);
  }

  /** Only the memory ratio is an extra in server.conf; the tablet count is the user's own. */
  @Test
  public void testRollbackSkipsUnreachedMasterWithAUserSetTabletCount() throws Exception {
    startFakeServers();
    fakeServers.appended.put("default_memory_limit_to_ram_ratio", "0.10");
    Map<String, String> masterFlags =
        Map.of("master_flag", "m0", "transaction_table_num_tablets", "3");
    Map<String, String> tserverFlags = Map.of("tserver_flag", "t0");
    upgradeFakeServers(SpecificGFlags.construct(masterFlags, tserverFlags));
    Map<String, String> withAdded = new HashMap<>(masterFlags);
    withAdded.put("added_master", "x");
    TaskInfo failed =
        failUpgrade(paramsWithPrimaryFlags(SpecificGFlags.construct(withAdded, tserverFlags)), 2);
    Set<String> onTarget = fakeServers.runningWith("added_master");
    fakeServers.stopped.clear();

    assertEquals(Success, submitRollback(compute(failed)).getTaskState());
    assertEquals(onTarget, fakeServers.stopped);
    assertRolledBack();
  }

  /** An abort before the first stop leaves the flags in a server.conf that no process has read. */
  @Test
  public void testRollbackDropsExtraServerConfFlagsThatTheUpgradeAdded() throws Exception {
    startFakeServers();
    Map<String, Map<String, String>> confsBefore = new HashMap<>(fakeServers.serverConfs);
    GFlagsUpgradeParams params =
        paramsWithPrimaryFlags(
            SpecificGFlags.construct(
                Map.of("master_flag", "m0"),
                Map.of(
                    "tserver_flag",
                    "t0",
                    "default_memory_limit_to_ram_ratio",
                    "0.5",
                    "transaction_table_num_tablets",
                    "3")));
    params.setUniverseUUID(defaultUniverse.getUniverseUUID());
    params.expectedUniverseVersion = universe().getVersion();
    params.creatingUser = defaultUser;
    TestUtils.setFakeHttpContext(defaultUser);
    TaskInfo aborted =
        abortRollbackBeforeFirst(
            TaskType.AnsibleClusterServerCtl,
            new RollbackSubmission(
                TaskType.GFlagsUpgrade, params, CustomerTask.TaskType.GFlagsUpgrade));
    assertNotEquals(confsBefore, fakeServers.serverConfs);
    assertEquals(Collections.emptySet(), fakeServers.stopped);

    assertEquals(Success, submitRollback(compute(aborted)).getTaskState());
    assertEquals(confsBefore, fakeServers.serverConfs);
    assertRolledBack();
  }

  /** The checkpoint has the rerun's target, so the rollback also undoes what only it changed. */
  @Test
  public void testRollbackAfterARerunWithOtherFlagsUndoesBothAttempts() throws Exception {
    startFakeServers();
    failUpgrade(paramsWithPrimaryFlags(ADDED_TSERVER_FLAG), 2);
    assertEquals(1, fakeServers.runningWith("added_tserver").size());
    SpecificGFlags rerunFlags =
        SpecificGFlags.construct(
            Map.of("master_flag", "m1"), Map.of("tserver_flag", "t0", "other_tserver", "y"));
    TaskInfo rerun = failUpgrade(paramsWithPrimaryFlags(rerunFlags), 2);
    assertEquals(1, fakeServers.runningWith("master_flag", "m1").size());
    assertEquals(1, fakeServers.runningWith("added_tserver").size());
    StateTransitionDetails checkpoint = universe().getStateTransitionDetails();
    assertEquals(
        rerunFlags,
        checkpoint.getTargetUniverseDetails().getPrimaryCluster().userIntent.specificGFlags);
    assertEquals(
        FAKE_SERVER_FLAGS,
        checkpoint.getBeforeUniverseDetails().getPrimaryCluster().userIntent.specificGFlags);

    assertEquals(Success, submitRollback(compute(rerun)).getTaskState());
    assertEquals(Collections.emptySet(), fakeServers.runningWith("added_tserver"));
    assertEquals(Collections.emptySet(), fakeServers.runningWith("master_flag", "m1"));
    assertEquals(FAKE_SERVER_FLAGS, primaryIntent().specificGFlags);
    assertRolledBack();
  }

  @Test
  public void testRollbackAfterPersistRestoresLegacyGFlagsOfAnUpgradeToSpecificOnes() {
    UUID readReplica = addReadReplica();
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        u -> {
          for (Cluster cluster : u.getUniverseDetails().clusters) {
            cluster.userIntent.specificGFlags = null;
            cluster.userIntent.masterGFlags = new HashMap<>(Map.of("master-flag", "m0"));
            cluster.userIntent.tserverGFlags = new HashMap<>(Map.of("tserver-flag", "t0"));
          }
        });
    GFlagsUpgradeParams params = paramsWithPrimaryFlags(TARGET_FLAGS);
    params.getClusterByUuid(readReplica).userIntent.specificGFlags =
        SpecificGFlags.constructInherited();
    TaskInfo failed = failUpgrade(params, 6);
    // As if it had failed after UpdateAndPersistGFlags.
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        u -> {
          for (Cluster cluster : u.getUniverseDetails().clusters) {
            cluster.userIntent.specificGFlags =
                params.getClusterByUuid(cluster.uuid).userIntent.specificGFlags;
            cluster.userIntent.masterGFlags = TARGET_FLAGS.getGFlags(null, ServerType.MASTER);
            cluster.userIntent.tserverGFlags = TARGET_FLAGS.getGFlags(null, ServerType.TSERVER);
          }
        });

    TaskInfo rollback = submitRollback(compute(failed));
    assertEquals(Success, rollback.getTaskState());
    List<TaskInfo> confs = gflagConfSubtasks(rollback);
    assertFalse(confs.isEmpty());
    for (TaskInfo conf : confs) {
      if (processType(conf) == ServerType.MASTER) {
        assertEquals("m0", gflags(conf).get("master-flag"));
      } else {
        assertEquals("t0", gflags(conf).get("tserver-flag"));
      }
    }
    for (Cluster cluster : universe().getUniverseDetails().clusters) {
      assertNull(cluster.userIntent.specificGFlags);
      assertEquals(Map.of("master-flag", "m0"), cluster.userIntent.masterGFlags);
      assertEquals(Map.of("tserver-flag", "t0"), cluster.userIntent.tserverGFlags);
    }
    assertRolledBack();
  }

  @Test
  public void testRollbackSkipsPrechecksWhenTheFailedUpgradeDid() {
    setPrimaryFlags(BEFORE_FLAGS);
    GFlagsUpgradeParams params = paramsWithPrimaryFlags(TARGET_FLAGS);
    params.skipNodeChecks = true;
    RollbackSubmission submission = compute(failUpgrade(params, 2));
    // The mocked servers don't pass it, as testRollbackRunsConsistencyCheckWhenLeaderLookupFails
    // shows.
    enableClusterConsistencyCheck();
    TaskInfo rollback = submitRollback(submission);
    assertEquals(Success, rollback.getTaskState());
    assertEquals(0, countSubTasks(rollback, TaskType.CheckForClusterServers));
    assertEquals(0, countSubTasks(rollback, TaskType.CheckNodeDataDirDiskSpace));
    assertEquals(0, countSubTasks(rollback, TaskType.CheckNodeCommandExecution));
    assertRolledBack();
  }

  private Set<String> tserversLeftMidUpdate() {
    return universe().getTServers().stream()
        .filter(n -> n.state == NodeDetails.NodeState.UpdateGFlags)
        .map(n -> n.cloudInfo.private_ip + "/tserver")
        .collect(Collectors.toSet());
  }

  private void upgradeFakeServers(SpecificGFlags flags) {
    TaskInfo upgrade =
        submitTask(
            paramsWithPrimaryFlags(flags),
            TaskType.GFlagsUpgrade,
            commissioner,
            universe().getVersion());
    assertEquals(Success, upgrade.getTaskState());
    fakeServers.stopped.clear();
  }

  /**
   * Puts every server on FAKE_SERVER_FLAGS through a real upgrade, so its flags match the target.
   */
  private void startFakeServers() throws Exception {
    setPrimaryFlags(
        SpecificGFlags.construct(
            Map.of("master_flag", "initial"), Map.of("tserver_flag", "initial")));
    fakeServers = new FakeServers();
    upgradeFakeServers(FAKE_SERVER_FLAGS);
  }

  private TaskInfo abortRollbackBeforeFirst(TaskType subtask, RollbackSubmission submission)
      throws Exception {
    try {
      setPausePosition(0);
      UUID taskUuid = commissioner.submit(submission.getRollbackTaskType(), submission.getParams());
      CustomerTask.create(
          defaultCustomer,
          defaultUniverse.getUniverseUUID(),
          taskUuid,
          CustomerTask.TargetType.Universe,
          submission.getCustomerTaskType(),
          defaultUniverse.getName());
      waitForTaskPaused(taskUuid);
      // The subtasks after the freeze are only created once it has run.
      setPausePosition(firstSubTaskPosition(taskUuid, TaskType.FreezeUniverse) + 1);
      commissioner.resumeTask(taskUuid);
      waitForTaskPaused(taskUuid);
      clearAbortOrPausePositions();
      setAbortPosition(firstSubTaskPosition(taskUuid, subtask));
      commissioner.resumeTask(taskUuid);
      TaskInfo aborted = waitForTask(taskUuid);
      assertEquals(Aborted, aborted.getTaskState());
      return aborted;
    } finally {
      clearAbortOrPausePositions();
    }
  }

  private TaskInfo retry(TaskInfo task) throws Exception {
    return waitForTask(
        customerTaskManager
            .retryCustomerTask(defaultCustomer.getUuid(), task.getUuid())
            .getTaskUUID());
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
              if (fakeServers != null) {
                fakeServers.writeServerConf(inv.getArgument(0), inv.getArgument(1));
              }
              return null;
            })
        .when(mockNodeAgentClient)
        .runServerGFlags(any(), any(), anyString());
    TaskInfo failed =
        submitTask(params, TaskType.GFlagsUpgrade, commissioner, universe().getVersion());
    assertEquals(Failure, failed.getTaskState());
    if (fakeServers != null) {
      fakeServers.mockServerConfWrites();
    } else {
      doReturn(null).when(mockNodeAgentClient).runServerGFlags(any(), any(), anyString());
    }
    return failed;
  }

  /** Changes the tservers' flags in memory on all but the first one. */
  private TaskInfo failNonRestartUpgrade(Map<String, String> tserverFlags) {
    GFlagsUpgradeParams params =
        paramsWithPrimaryFlags(SpecificGFlags.construct(Map.of("master_flag", "m0"), tserverFlags));
    params.upgradeOption = UpgradeOption.NON_RESTART_UPGRADE;
    fakeServers.failSetFlagOn = universe().getTServers().get(0).cloudInfo.private_ip + "/tserver";
    TaskInfo failed =
        submitTask(params, TaskType.GFlagsUpgrade, commissioner, universe().getVersion());
    assertEquals(Failure, failed.getTaskState());
    fakeServers.failSetFlagOn = null;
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

  /**
   * Servers with a server.conf and running flags of their own, so the verify-on-node check can find
   * a process unchanged. A process picks up its server.conf only when it starts, and single flags
   * through setFlag. Keys are {@code <ip>/<master|tserver>}.
   */
  private class FakeServers {
    private final Map<String, Map<String, String>> serverConfs = new ConcurrentHashMap<>();
    private final Map<String, Map<String, String>> running = new ConcurrentHashMap<>();
    private final Map<String, String> defaults = new ConcurrentHashMap<>();
    private final Map<String, String> appended = new ConcurrentHashMap<>();
    private final Set<String> masked = ConcurrentHashMap.newKeySet();
    private final Set<String> stopped = ConcurrentHashMap.newKeySet();
    private final Set<String> controllers = ConcurrentHashMap.newKeySet();
    private volatile String failStartOf;
    private volatile String failSetFlagOn;

    private FakeServers() throws Exception {
      mockServerConfWrites();
      RuntimeConfGetter confGetter = app.injector().instanceOf(RuntimeConfGetter.class);
      doAnswer(
              inv -> {
                Universe universe = inv.getArgument(1);
                NodeDetails node = inv.getArgument(2);
                AnsibleConfigureServers.Params params = inv.getArgument(3);
                Map<String, String> platformGFlags =
                    GFlagsUtil.getAllDefaultGFlags(
                        params,
                        universe,
                        universe.getCluster(node.placementUuid).userIntent,
                        inv.getArgument(5),
                        confGetter);
                GFlagsUtil.processUserGFlags(
                    node, inv.getArgument(4), platformGFlags, false, confGetter, params);
                return null;
              })
          .when(mockNodeManager)
          .processGFlags(any(), any(), any(), any(), any(), anyBoolean());
      doAnswer(
              inv -> {
                ServerControlInput input = inv.getArgument(1);
                String server = key(inv.getArgument(0), input.getServerName());
                if (server.endsWith("/controller")) {
                  if (input.getControlType() == ServerControlType.STOP) {
                    controllers.remove(server);
                  } else if (server.equals(failStartOf)) {
                    throw new RuntimeException("Failed to start");
                  } else {
                    controllers.add(server);
                  }
                } else if (input.getControlType() == ServerControlType.STOP) {
                  stopped.add(server);
                  running.remove(server);
                } else if (server.equals(failStartOf)) {
                  throw new RuntimeException("Failed to start");
                } else {
                  running.put(server, serverConfs.get(server));
                }
                return ServerControlOutput.getDefaultInstance();
              })
          .when(mockNodeAgentClient)
          .runServerControl(any(), any(), any());
      doAnswer(
              inv -> {
                setFlag(inv.getArgument(0), inv.getArgument(1), inv.getArgument(2));
                return true;
              })
          .when(mockClient)
          .setFlag(any(), anyString(), anyString(), anyBoolean());
      when(mockNodeUIApiHelper.getRequest(endsWith("/api/v1/varz")))
          .thenAnswer(inv -> varz(inv.getArgument(0)));
    }

    private void mockServerConfWrites() {
      doAnswer(
              inv -> {
                writeServerConf(inv.getArgument(0), inv.getArgument(1));
                return null;
              })
          .when(mockNodeAgentClient)
          .runServerGFlags(any(), any(), anyString());
    }

    private void writeServerConf(NodeAgent nodeAgent, ServerGFlagsInput input) {
      Map<String, String> conf = new HashMap<>(appended);
      conf.putAll(input.getGflagsMap());
      serverConfs.put(key(nodeAgent, input.getServerName()), conf);
    }

    private ShellResponse readServerConf(NodeUniverseContext context, String path) {
      String server = path.contains("/master/") ? "master" : "tserver";
      String conf =
          serverConfs
              .getOrDefault(context.getNode().cloudInfo.private_ip + "/" + server, Map.of())
              .entrySet()
              .stream()
              .map(e -> "--" + e.getKey() + "=" + e.getValue())
              .collect(Collectors.joining("\n"));
      return ShellResponse.create(0, ShellResponse.RUN_COMMAND_OUTPUT_PREFIX + "\n" + conf);
    }

    private void setFlag(HostAndPort address, String name, String value) {
      NodeDetails node = universe().getNodeByPrivateIP(address.getHost());
      String server =
          address.getHost()
              + "/"
              + (address.getPort() == node.masterRpcPort ? "master" : "tserver");
      if (server.equals(failSetFlagOn)) {
        throw new RuntimeException("Failed to set the flag");
      }
      running.computeIfPresent(
          server,
          (k, flags) -> {
            if (name.equals(GFlagsUtil.ALLOWED_PREVIEW_FLAGS_CSV)
                && !value.contains("added_preview")
                && "true".equals(flags.get("added_preview"))) {
              throw new RuntimeException("added_preview is in preview and not at its default");
            }
            Map<String, String> updated = new HashMap<>(flags);
            updated.put(name, value);
            return updated;
          });
    }

    private JsonNode varz(String url) {
      URI uri = URI.create(url);
      NodeDetails node = universe().getNodeByPrivateIP(uri.getHost());
      String server = uri.getPort() == node.masterHttpPort ? "master" : "tserver";
      Map<String, String> set = running.get(uri.getHost() + "/" + server);
      if (set == null) {
        throw new RuntimeException("Connection refused");
      }
      Map<String, String> all = new HashMap<>(defaults);
      all.putAll(set);
      ObjectNode varz = Json.newObject();
      ArrayNode flags = varz.putArray("flags");
      all.forEach(
          (name, value) ->
              flags
                  .addObject()
                  .put("name", name)
                  .put("value", masked.contains(name) ? "***" : value)
                  .put("type", value.equals(defaults.get(name)) ? "Default" : "Custom"));
      return varz;
    }

    /** By server, with the default of every flag that has one in flagDefaults and isn't set. */
    private Map<String, Map<String, String>> runningOrDefault() {
      Map<String, Map<String, String>> result = new HashMap<>();
      running.forEach(
          (server, flags) -> {
            Map<String, String> values = new HashMap<>(flagDefaults);
            values.putAll(flags);
            result.put(server, values);
          });
      return result;
    }

    private Set<String> runningWith(String flag) {
      return runningWith(flags -> flags.containsKey(flag));
    }

    private Set<String> runningWith(String flag, String value) {
      return runningWith(flags -> value.equals(flags.get(flag)));
    }

    private Map<String, String> runningValues(String flag) {
      return running.entrySet().stream()
          .collect(Collectors.toMap(Map.Entry::getKey, e -> e.getValue().get(flag)));
    }

    private Set<String> runningWith(Predicate<Map<String, String>> predicate) {
      return running.entrySet().stream()
          .filter(e -> predicate.test(e.getValue()))
          .map(Map.Entry::getKey)
          .collect(Collectors.toSet());
    }

    private String key(NodeAgent nodeAgent, String serverName) {
      return nodeAgent.getIp()
          + "/"
          + (serverName.contains("master")
              ? "master"
              : serverName.contains("controller") ? "controller" : "tserver");
    }
  }
}
