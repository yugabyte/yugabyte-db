// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.local;

import static com.yugabyte.yw.models.TaskInfo.State.Success;
import static org.hamcrest.CoreMatchers.containsString;
import static org.hamcrest.MatcherAssert.assertThat;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.YsqlQueryExecutor;
import com.yugabyte.yw.common.config.CustomerConfKeys;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.common.gflags.SpecificGFlags;
import com.yugabyte.yw.controllers.UniverseControllerRequestBinder;
import com.yugabyte.yw.forms.AZUpgradeState;
import com.yugabyte.yw.forms.AZUpgradeStatus;
import com.yugabyte.yw.forms.AZUpgradeStep;
import com.yugabyte.yw.forms.CanaryPauseState;
import com.yugabyte.yw.forms.CanaryUpgradeConfig;
import com.yugabyte.yw.forms.DatabaseUserFormData;
import com.yugabyte.yw.forms.FinalizeUpgradeParams;
import com.yugabyte.yw.forms.GFlagsUpgradeParams;
import com.yugabyte.yw.forms.RollbackUpgradeParams;
import com.yugabyte.yw.forms.SoftwareUpgradeParams;
import com.yugabyte.yw.forms.SoftwareUpgradeProgress;
import com.yugabyte.yw.forms.UniverseConfigureTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.PrevYBSoftwareConfig;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.SoftwareUpgradeState;
import com.yugabyte.yw.forms.UpgradeTaskParams;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.ScopedRuntimeConfig;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.TaskType;
import java.time.Duration;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.Optional;
import java.util.Set;
import java.util.UUID;
import java.util.stream.Collectors;
import org.junit.Before;
import org.junit.Test;
import play.libs.Json;

public class SoftwareUpgradeLocalTest extends LocalProviderUniverseTestBase {

  public static final String OLD_DB_VERSION = "2.20.0.1-b1";
  public static String OLD_DB_VERSION_URL =
      "https://s3.us-west-2.amazonaws.com/uploads.dev.yugabyte.com/"
          + "local-provider-test/2.20.0.1-b1/yugabyte-2.20.0.1-b1-%s-%s.tar.gz";

  public static final String OLD_VERSION_WITH_ROLLBACK = "2.21.0.0-b340";
  private static final String OLD_VERSION_WTH_ROLLBACK_URL =
      "https://s3.us-west-2.amazonaws.com/uploads.dev.yugabyte.com/"
          + "local-provider-test/2.21.0.0-b340/yugabyte-2.21.0.0-b340-%s-%s.tar.gz";

  private static final String PG_15_DB_VERSION = "2025.1.1.0-b73";
  private static final String PG_15_DB_VERSION_URL =
      "https://s3.us-west-2.amazonaws.com/uploads.dev.yugabyte.com/"
          + "local-provider-test/2025.1.1.0-b73/yugabyte-2025.1.1.0-b73-%s-%s.tar.gz";

  private static final String PG_11_DB_VERSION = "2024.2.3.0-b116";
  private static final String PG_11_DB_VERSION_URL =
      "https://software.yugabyte.com/releases/2024.2.3.0/yugabyte-2024.2.3.0-b116-%s-%s.tar.gz";

  @Before
  public void setup() {
    addDBRelease(OLD_VERSION_WITH_ROLLBACK, OLD_VERSION_WTH_ROLLBACK_URL);
    addDBRelease(OLD_DB_VERSION, OLD_DB_VERSION_URL);
    addDBRelease(PG_11_DB_VERSION, PG_11_DB_VERSION_URL);
    addDBRelease(PG_15_DB_VERSION, PG_15_DB_VERSION_URL);
    localNodeManager.addVersionBinPath(
        OLD_VERSION_WITH_ROLLBACK, deriveYBBinPath(OLD_VERSION_WITH_ROLLBACK));
    localNodeManager.addVersionBinPath(OLD_DB_VERSION, deriveYBBinPath(OLD_DB_VERSION));

    localNodeManager.addVersionBinPath(PG_15_DB_VERSION, deriveYBBinPath(PG_15_DB_VERSION));
    localNodeManager.addVersionBinPath(PG_11_DB_VERSION, deriveYBBinPath(PG_11_DB_VERSION));

    runtimeConfService.setKey(
        customer.getUuid(),
        ScopedRuntimeConfig.GLOBAL_SCOPE_UUID,
        GlobalConfKeys.skipVersionChecks.getKey(),
        "true",
        true);
  }

  protected SoftwareUpgradeParams getBaseUpgradeParams() {
    SoftwareUpgradeParams params = new SoftwareUpgradeParams();
    params.expectedUniverseVersion = -1;
    params.sleepAfterMasterRestartMillis = 10000;
    params.sleepAfterTServerRestartMillis = 10000;
    return params;
  }

  @Test
  public void testSoftwareUpgradeWithNoRollbackSupport() throws InterruptedException {
    useDBVersion(OLD_DB_VERSION);
    UniverseDefinitionTaskParams.UserIntent userIntent = getDefaultUserIntent();
    userIntent.ybSoftwareVersion = OLD_DB_VERSION;
    userIntent.specificGFlags = SpecificGFlags.construct(GFLAGS, GFLAGS);
    Universe universe = createUniverse(userIntent);
    initAndStartPayload(universe);
    SoftwareUpgradeParams params = getBaseUpgradeParams();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.ybSoftwareVersion = PG_11_DB_VERSION;
    TaskInfo taskInfo =
        waitForTask(
            upgradeUniverseHandler.upgradeDBVersion(
                params, customer, Universe.getOrBadRequest(universe.getUniverseUUID())));
    assertEquals(TaskInfo.State.Success, taskInfo.getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(SoftwareUpgradeState.Ready, universe.getUniverseDetails().softwareUpgradeState);
    assertFalse(universe.getUniverseDetails().isSoftwareRollbackAllowed);
    verifyPayload();

    Optional<ObjectNode> doneStatus = getTaskStatus(taskInfo.getUuid());
    assertTrue(doneStatus.isPresent());
    assertFalse(
        "Task status API should omit softwareUpgradeProgress after a successful standard upgrade",
        doneStatus.get().path("details").has("softwareUpgradeProgress"));
  }

  @Test
  public void testRollbackUpgrade() throws InterruptedException {
    useDBVersion(OLD_VERSION_WITH_ROLLBACK);
    UniverseDefinitionTaskParams.UserIntent userIntent = getDefaultUserIntent();
    userIntent.ybSoftwareVersion = OLD_VERSION_WITH_ROLLBACK;
    userIntent.specificGFlags = SpecificGFlags.construct(GFLAGS, GFLAGS);
    Universe universe = createUniverse(userIntent);
    initAndStartPayload(universe);
    runtimeConfService.setKey(
        customer.getUuid(),
        universe.getUniverseUUID(),
        UniverseConfKeys.useNodesAreSafeToTakeDown.getKey(),
        "false",
        true);
    SoftwareUpgradeParams params = getBaseUpgradeParams();
    params.ybSoftwareVersion = PG_11_DB_VERSION;
    params.setUniverseUUID(universe.getUniverseUUID());
    TaskInfo taskInfo =
        waitForTask(
            upgradeUniverseHandler.upgradeDBVersion(
                params, customer, Universe.getOrBadRequest(universe.getUniverseUUID())));
    assertEquals(TaskInfo.State.Success, taskInfo.getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertTrue(universe.getUniverseDetails().isSoftwareRollbackAllowed);
    RollbackUpgradeParams rollbackParams = new RollbackUpgradeParams();
    rollbackParams.setUniverseUUID(universe.getUniverseUUID());
    rollbackParams.expectedUniverseVersion = -1;
    taskInfo =
        waitForTask(
            upgradeUniverseHandler.rollbackUpgrade(
                rollbackParams, customer, Universe.getOrBadRequest(universe.getUniverseUUID())));
    assertEquals(TaskInfo.State.Success, taskInfo.getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(SoftwareUpgradeState.Ready, universe.getUniverseDetails().softwareUpgradeState);
    assertFalse(universe.getUniverseDetails().isSoftwareRollbackAllowed);
    verifyPayload();
  }

  @Test
  public void testFinalizeUpgrade() throws InterruptedException {
    useDBVersion(OLD_VERSION_WITH_ROLLBACK);
    UniverseDefinitionTaskParams.UserIntent userIntent = getDefaultUserIntent();
    userIntent.specificGFlags = SpecificGFlags.construct(GFLAGS, GFLAGS);
    userIntent.ybSoftwareVersion = OLD_VERSION_WITH_ROLLBACK;
    Universe universe = createUniverse(userIntent);
    initAndStartPayload(universe);
    runtimeConfService.setKey(
        customer.getUuid(),
        universe.getUniverseUUID(),
        UniverseConfKeys.useNodesAreSafeToTakeDown.getKey(),
        "false",
        true);
    SoftwareUpgradeParams params = getBaseUpgradeParams();
    params.ybSoftwareVersion = PG_11_DB_VERSION;
    params.setUniverseUUID(universe.getUniverseUUID());
    TaskInfo taskInfo =
        waitForTask(
            upgradeUniverseHandler.upgradeDBVersion(
                params, customer, Universe.getOrBadRequest(universe.getUniverseUUID())));
    assertEquals(TaskInfo.State.Success, taskInfo.getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertTrue(universe.getUniverseDetails().isSoftwareRollbackAllowed);
    verifyPayload();
    if (!universe.getUniverseDetails().softwareUpgradeState.equals(SoftwareUpgradeState.Ready)) {
      FinalizeUpgradeParams finalizeUpgradeParams = new FinalizeUpgradeParams();
      finalizeUpgradeParams.setUniverseUUID(universe.getUniverseUUID());
      finalizeUpgradeParams.expectedUniverseVersion = -1;
      taskInfo =
          waitForTask(
              upgradeUniverseHandler.finalizeUpgrade(
                  finalizeUpgradeParams,
                  customer,
                  Universe.getOrBadRequest(universe.getUniverseUUID())));
      assertEquals(TaskInfo.State.Success, taskInfo.getTaskState());
      universe = Universe.getOrBadRequest(universe.getUniverseUUID());
      assertEquals(SoftwareUpgradeState.Ready, universe.getUniverseDetails().softwareUpgradeState);
      assertFalse(universe.getUniverseDetails().isSoftwareRollbackAllowed);
    }
  }

  @Test
  public void testPG15SoftwareUpgradeRollback() throws InterruptedException {
    useDBVersion(PG_11_DB_VERSION);
    UniverseDefinitionTaskParams.UserIntent userIntent = getDefaultUserIntent();
    userIntent.specificGFlags = SpecificGFlags.construct(GFLAGS, GFLAGS);
    userIntent.ybSoftwareVersion = PG_11_DB_VERSION;
    Universe universe = createUniverse(userIntent);
    initAndStartPayload(universe);
    runtimeConfService.setKey(
        customer.getUuid(),
        universe.getUniverseUUID(),
        UniverseConfKeys.useNodesAreSafeToTakeDown.getKey(),
        "false",
        true);
    runtimeConfService.setKey(
        customer.getUuid(),
        universe.getUniverseUUID(),
        UniverseConfKeys.allowDowngrades.getKey(),
        "true",
        true);
    SoftwareUpgradeParams params = getBaseUpgradeParams();
    params.ybSoftwareVersion = PG_15_DB_VERSION;
    params.setUniverseUUID(universe.getUniverseUUID());
    TaskInfo taskInfo =
        waitForTask(
            upgradeUniverseHandler.upgradeDBVersion(
                params, customer, Universe.getOrBadRequest(universe.getUniverseUUID())));
    assertEquals(TaskInfo.State.Success, taskInfo.getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertTrue(universe.getUniverseDetails().isSoftwareRollbackAllowed);
    RollbackUpgradeParams rollbackParams = new RollbackUpgradeParams();
    rollbackParams.setUniverseUUID(universe.getUniverseUUID());
    rollbackParams.expectedUniverseVersion = -1;
    taskInfo =
        waitForTask(
            upgradeUniverseHandler.rollbackUpgrade(
                rollbackParams, customer, Universe.getOrBadRequest(universe.getUniverseUUID())));
    assertEquals(TaskInfo.State.Success, taskInfo.getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(SoftwareUpgradeState.Ready, universe.getUniverseDetails().softwareUpgradeState);
    assertFalse(universe.getUniverseDetails().isSoftwareRollbackAllowed);
    verifyPayload();
  }

  @Test
  public void testPG15SoftwareUpgradeFinalize() throws InterruptedException {
    useDBVersion(PG_11_DB_VERSION);
    UniverseDefinitionTaskParams.UserIntent userIntent = getDefaultUserIntent();
    userIntent.specificGFlags = SpecificGFlags.construct(GFLAGS, GFLAGS);
    userIntent.ybSoftwareVersion = PG_11_DB_VERSION;
    userIntent.enableYSQL = true;
    userIntent.ysqlPassword = "password&123";
    Universe universe = createUniverse(userIntent);
    initAndStartPayload(universe);
    runtimeConfService.setKey(
        customer.getUuid(),
        universe.getUniverseUUID(),
        UniverseConfKeys.useNodesAreSafeToTakeDown.getKey(),
        "false",
        true);
    runtimeConfService.setKey(
        customer.getUuid(),
        universe.getUniverseUUID(),
        UniverseConfKeys.allowDowngrades.getKey(),
        "true",
        true);
    SoftwareUpgradeParams params = getBaseUpgradeParams();
    params.ybSoftwareVersion = PG_15_DB_VERSION;
    params.setUniverseUUID(universe.getUniverseUUID());
    TaskInfo taskInfo =
        waitForTask(
            upgradeUniverseHandler.upgradeDBVersion(
                params, customer, Universe.getOrBadRequest(universe.getUniverseUUID())));
    assertEquals(TaskInfo.State.Success, taskInfo.getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertTrue(universe.getUniverseDetails().isSoftwareRollbackAllowed);
    FinalizeUpgradeParams finalizeUpgradeParams = new FinalizeUpgradeParams();
    finalizeUpgradeParams.setUniverseUUID(universe.getUniverseUUID());
    finalizeUpgradeParams.expectedUniverseVersion = -1;
    taskInfo =
        waitForTask(
            upgradeUniverseHandler.finalizeUpgrade(
                finalizeUpgradeParams,
                customer,
                Universe.getOrBadRequest(universe.getUniverseUUID())));
    assertEquals(TaskInfo.State.Success, taskInfo.getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(SoftwareUpgradeState.Ready, universe.getUniverseDetails().softwareUpgradeState);
    assertFalse(universe.getUniverseDetails().isSoftwareRollbackAllowed);
  }

  @Test
  public void testCreateDbUserDeletesServerFileRolesOnPG15() throws InterruptedException {
    useDBVersion(PG_15_DB_VERSION);
    UniverseDefinitionTaskParams.UserIntent userIntent = getDefaultUserIntent();
    userIntent.specificGFlags =
        SpecificGFlags.construct(GFLAGS, Map.of(GFlagsUtil.TMP_DIRECTORY, ""));
    userIntent.ybSoftwareVersion = PG_15_DB_VERSION;
    userIntent.enableYSQL = true;
    userIntent.ysqlPassword = "password&123";
    Universe universe = createUniverse(userIntent);
    waitForServerFileRoles(universe, 3);
    settableRuntimeConfigFactory
        .forCustomer(customer)
        .setValue(CustomerConfKeys.cloudEnabled.getKey(), "true");
    YsqlQueryExecutor ysqlQueryExecutor = app.injector().instanceOf(YsqlQueryExecutor.class);
    ysqlQueryExecutor.createUser(universe, dbUserForm("db_admin"));
    waitForServerFileRoles(universe, 0);
    // The roles are already gone here.
    ysqlQueryExecutor.createRestrictedUser(universe, dbUserForm("db_restricted"));
    waitForServerFileRoles(universe, 0);
    initYSQL(universe);
    verifyYSQL(universe);
  }

  @Test
  public void testPG15SoftwareUpgradeFinalizeDeletesServerFileRoles() throws InterruptedException {
    useDBVersion(PG_11_DB_VERSION);
    UniverseDefinitionTaskParams.UserIntent userIntent = getDefaultUserIntent();
    userIntent.specificGFlags =
        SpecificGFlags.construct(GFLAGS, Map.of(GFlagsUtil.TMP_DIRECTORY, ""));
    userIntent.ybSoftwareVersion = PG_11_DB_VERSION;
    userIntent.enableYSQL = true;
    userIntent.ysqlPassword = "password&123";
    Universe universe = createUniverse(userIntent);
    initYSQL(universe);
    settableRuntimeConfigFactory
        .forCustomer(customer)
        .setValue(CustomerConfKeys.cloudEnabled.getKey(), "true");
    app.injector().instanceOf(YsqlQueryExecutor.class).createUser(universe, dbUserForm("db_admin"));
    waitForServerFileRoles(universe, 0);
    settableRuntimeConfigFactory
        .forUniverse(universe)
        .setValue(UniverseConfKeys.useNodesAreSafeToTakeDown.getKey(), "false");
    SoftwareUpgradeParams params = getBaseUpgradeParams();
    params.ybSoftwareVersion = PG_15_DB_VERSION;
    params.setUniverseUUID(universe.getUniverseUUID());
    params.clusters = universe.getUniverseDetails().clusters;
    TaskInfo taskInfo =
        waitForTask(
            upgradeUniverseHandler.upgradeDBVersion(
                params, customer, Universe.getOrBadRequest(universe.getUniverseUUID())));
    assertEquals(TaskInfo.State.Success, taskInfo.getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    waitForServerFileRoles(universe, 3);
    FinalizeUpgradeParams finalizeUpgradeParams = new FinalizeUpgradeParams();
    finalizeUpgradeParams.setUniverseUUID(universe.getUniverseUUID());
    finalizeUpgradeParams.clusters = universe.getUniverseDetails().clusters;
    finalizeUpgradeParams.expectedUniverseVersion = -1;
    taskInfo =
        waitForTask(
            upgradeUniverseHandler.finalizeUpgrade(finalizeUpgradeParams, customer, universe));
    assertEquals(TaskInfo.State.Success, taskInfo.getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(SoftwareUpgradeState.Ready, universe.getUniverseDetails().softwareUpgradeState);
    waitForServerFileRoles(universe, 0);
    verifyYSQL(universe);
  }

  private DatabaseUserFormData dbUserForm(String username) {
    DatabaseUserFormData form = new DatabaseUserFormData();
    form.dbName = "yugabyte";
    form.username = username;
    form.password = "Password123!";
    return form;
  }

  // Other nodes learn of a catalog change from the next master heartbeat, so poll every node.
  private void waitForServerFileRoles(Universe universe, int expectedCount) {
    doWithRetry(
        Duration.ofSeconds(1),
        Duration.ofSeconds(30),
        () -> {
          for (NodeDetails node : universe.getUniverseDetails().nodeDetailsSet) {
            ShellResponse response =
                localNodeUniverseManager.runYsqlCommand(
                    node,
                    universe,
                    "yugabyte",
                    "SELECT 'roles=' || count(*) FROM pg_roles WHERE rolname IN"
                        + " ('pg_read_server_files', 'pg_write_server_files',"
                        + " 'pg_execute_server_program')",
                    10,
                    universe
                        .getUniverseDetails()
                        .getPrimaryCluster()
                        .userIntent
                        .isYSQLAuthEnabled());
            if (!response.isSuccess()
                || !response.getMessage().contains("roles=" + expectedCount)) {
              throw new RuntimeException(node.nodeName + ": " + response.getMessage());
            }
          }
        });
  }

  /**
   * YCQL-only + TLS finalize across the PG11 to PG15 boundary. Dedicated nodes are required on
   * local provider so {@code isSuperUserRequiredForCatalogUpgrade} matches the Kubernetes path that
   * used to schedule {@code ManageCatalogUpgradeSuperUser} and fail talking to port 5433.
   */
  @Test
  public void testPG15SoftwareUpgradeFinalizeYcqlOnlyWithTls() throws InterruptedException {
    useDBVersion(PG_11_DB_VERSION);
    UniverseDefinitionTaskParams.UserIntent userIntent = getDefaultUserIntent();
    userIntent.specificGFlags = SpecificGFlags.construct(GFLAGS, GFLAGS);
    userIntent.ybSoftwareVersion = PG_11_DB_VERSION;
    userIntent.enableYSQL = false;
    userIntent.enableYCQL = true;
    userIntent.enableYCQLAuth = true;
    userIntent.ycqlPassword = "Pass@123";
    ApiUtils.configureDedicatedMasterFields(userIntent);
    Universe universe = createUniverse(userIntent);
    initYCQL(universe, true, "Pass@123");
    runtimeConfService.setKey(
        customer.getUuid(),
        universe.getUniverseUUID(),
        UniverseConfKeys.useNodesAreSafeToTakeDown.getKey(),
        "false",
        true);
    runtimeConfService.setKey(
        customer.getUuid(),
        universe.getUniverseUUID(),
        UniverseConfKeys.allowDowngrades.getKey(),
        "true",
        true);
    SoftwareUpgradeParams params = getBaseUpgradeParams();
    params.ybSoftwareVersion = PG_15_DB_VERSION;
    params.setUniverseUUID(universe.getUniverseUUID());
    TaskInfo taskInfo =
        waitForTask(
            upgradeUniverseHandler.upgradeDBVersion(
                params, customer, Universe.getOrBadRequest(universe.getUniverseUUID())));
    assertEquals(TaskInfo.State.Success, taskInfo.getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertTrue(universe.getUniverseDetails().isSoftwareRollbackAllowed);
    FinalizeUpgradeParams finalizeUpgradeParams = new FinalizeUpgradeParams();
    finalizeUpgradeParams.setUniverseUUID(universe.getUniverseUUID());
    finalizeUpgradeParams.expectedUniverseVersion = -1;
    taskInfo =
        waitForTask(
            upgradeUniverseHandler.finalizeUpgrade(
                finalizeUpgradeParams,
                customer,
                Universe.getOrBadRequest(universe.getUniverseUUID())));
    assertEquals(TaskInfo.State.Success, taskInfo.getTaskState());
    assertTrue(
        "ManageCatalogUpgradeSuperUser should not run when YSQL is disabled",
        taskInfo.getSubTasks().stream()
            .noneMatch(s -> s.getTaskType() == TaskType.ManageCatalogUpgradeSuperUser));
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(SoftwareUpgradeState.Ready, universe.getUniverseDetails().softwareUpgradeState);
    assertFalse(universe.getUniverseDetails().isSoftwareRollbackAllowed);
    verifyYCQL(universe, true, "Pass@123");
  }

  @Test
  public void testCanarySoftwareUpgradeMasterPauseThenFirstAzPause() throws InterruptedException {
    useDBVersion(OLD_VERSION_WITH_ROLLBACK);
    UniverseDefinitionTaskParams.UserIntent userIntent = getDefaultUserIntent();
    userIntent.ybSoftwareVersion = OLD_VERSION_WITH_ROLLBACK;
    userIntent.specificGFlags = SpecificGFlags.construct(GFLAGS, GFLAGS);
    Universe universe = createUniverse(userIntent);
    initAndStartPayload(universe);
    runtimeConfService.setKey(
        customer.getUuid(),
        universe.getUniverseUUID(),
        UniverseConfKeys.useNodesAreSafeToTakeDown.getKey(),
        "false",
        true);
    runtimeConfService.setKey(
        customer.getUuid(),
        universe.getUniverseUUID(),
        UniverseConfKeys.enableCanaryUpgrade.getKey(),
        "true",
        true);

    UniverseDefinitionTaskParams.Cluster primaryCluster =
        universe.getUniverseDetails().getPrimaryCluster();
    List<UUID> azOrder =
        PlacementInfoUtil.getAZsSortedByNumNodes(primaryCluster.getOverallPlacement()).stream()
            .map(az -> az.uuid)
            .collect(Collectors.toList());
    assertTrue("Expected multi-AZ placement for canary AZ steps", azOrder.size() >= 3);
    UUID firstAz = azOrder.get(0);

    List<AZUpgradeStep> steps = new ArrayList<>();
    for (UUID azUuid : azOrder) {
      AZUpgradeStep step = new AZUpgradeStep();
      step.azUUID = azUuid;
      step.pauseAfterTserverUpgrade = azUuid.equals(firstAz);
      steps.add(step);
    }

    SoftwareUpgradeParams params = getBaseUpgradeParams();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.ybSoftwareVersion = PG_11_DB_VERSION;
    params.sleepAfterMasterRestartMillis = 2000;
    params.sleepAfterTServerRestartMillis = 2000;
    params.clusters.add(primaryCluster);
    params.canaryUpgradeConfig = new CanaryUpgradeConfig();
    params.canaryUpgradeConfig.pauseAfterMasters = true;
    params.canaryUpgradeConfig.primaryClusterAZSteps = steps;

    UUID taskUuid =
        upgradeUniverseHandler.upgradeDBVersion(
            params, customer, Universe.getOrBadRequest(universe.getUniverseUUID()));
    TaskInfo taskInfo = waitForTask(taskUuid, 500, 3600);
    assertEquals(TaskInfo.State.Paused, taskInfo.getTaskState());

    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(SoftwareUpgradeState.Paused, universe.getUniverseDetails().softwareUpgradeState);
    UniverseDefinitionTaskParams dAfterMasterPause = universe.getUniverseDetails();
    assertTrue(dAfterMasterPause.updateSucceeded);
    assertNull(dAfterMasterPause.updatingTaskUUID);
    assertNull(dAfterMasterPause.updatingTask);
    assertEquals(taskUuid, dAfterMasterPause.placementModificationTaskUuid);
    PrevYBSoftwareConfig prev = universe.getUniverseDetails().prevYBSoftwareConfig;
    assertNotNull(prev);
    assertTrue(allMasterAzsCompleted(prev));
    assertTrue(
        "No tserver AZs completed yet after master pause",
        countPrimaryCompletedTserverAzs(prev, universe) == 0);

    assertNotNull(prev.getTserverAZUpgradeStatesList());
    assertFalse(
        "Expected non-empty tserver AZ progress after initial snapshot",
        prev.getTserverAZUpgradeStatesList().isEmpty());
    UUID primaryUuid = primaryCluster.uuid;
    for (AZUpgradeState s : prev.getTserverAZUpgradeStatesList()) {
      if (primaryUuid.equals(s.getClusterUUID())) {
        assertEquals(
            "Tserver AZs should be NOT_STARTED after master pause",
            AZUpgradeStatus.NOT_STARTED,
            s.getStatus());
      }
    }

    assertTaskStatusSoftwareUpgradeProgressMatchesUniverse(taskUuid, universe);

    UUID resumedUuid =
        upgradeUniverseHandler.resumeCanarySoftwareUpgrade(
            customer.getUuid(), universe.getUniverseUUID(), taskUuid);
    taskInfo = waitForTask(resumedUuid, 500, 3600);
    assertEquals(TaskInfo.State.Paused, taskInfo.getTaskState());

    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(SoftwareUpgradeState.Paused, universe.getUniverseDetails().softwareUpgradeState);
    UniverseDefinitionTaskParams dAfterAzPause = universe.getUniverseDetails();
    assertTrue(dAfterAzPause.updateSucceeded);
    assertNull(dAfterAzPause.updatingTaskUUID);
    assertNull(dAfterAzPause.updatingTask);
    assertEquals(resumedUuid, dAfterAzPause.placementModificationTaskUuid);
    prev = universe.getUniverseDetails().prevYBSoftwareConfig;
    assertNotNull(prev);
    assertTrue(
        "First AZ should be in completed AZs after tserver pause",
        primaryTserverAzCompleted(prev, universe, firstAz));

    assertTaskStatusSoftwareUpgradeProgressMatchesUniverse(resumedUuid, universe);

    UUID resumed2Uuid =
        upgradeUniverseHandler.resumeCanarySoftwareUpgrade(
            customer.getUuid(), universe.getUniverseUUID(), resumedUuid);
    TaskInfo finalTask = waitForTask(resumed2Uuid, universe);
    assertEquals(Success, finalTask.getTaskState());

    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(
        SoftwareUpgradeState.PreFinalize, universe.getUniverseDetails().softwareUpgradeState);
    UniverseDefinitionTaskParams dPreFinalize = universe.getUniverseDetails();
    assertNull(dPreFinalize.placementModificationTaskUuid);
    assertNull(dPreFinalize.updatingTaskUUID);
    assertNull(dPreFinalize.updatingTask);

    assertTaskStatusSoftwareUpgradeProgressMatchesUniverse(finalTask.getUuid(), universe);

    FinalizeUpgradeParams finalizeUpgradeParams = new FinalizeUpgradeParams();
    finalizeUpgradeParams.setUniverseUUID(universe.getUniverseUUID());
    finalizeUpgradeParams.expectedUniverseVersion = -1;
    TaskInfo finalizeTaskInfo =
        waitForTask(
            upgradeUniverseHandler.finalizeUpgrade(
                finalizeUpgradeParams,
                customer,
                Universe.getOrBadRequest(universe.getUniverseUUID())));
    assertEquals(Success, finalizeTaskInfo.getTaskState());

    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(SoftwareUpgradeState.Ready, universe.getUniverseDetails().softwareUpgradeState);
    assertFalse(universe.getUniverseDetails().isSoftwareRollbackAllowed);
    UniverseDefinitionTaskParams dReady = universe.getUniverseDetails();
    assertNull(dReady.updatingTaskUUID);
    assertNull(dReady.placementModificationTaskUuid);
    assertNull(dReady.updatingTask);

    Optional<ObjectNode> statusAfterFinalize = getTaskStatus(finalTask.getUuid());
    assertTrue(statusAfterFinalize.isPresent());
    assertFalse(
        "Task status should omit softwareUpgradeProgress after finalize completes",
        statusAfterFinalize.get().path("details").has("softwareUpgradeProgress"));
  }

  /**
   * Reproduces PLAT-20769: canary upgrade on a universe with a read replica configured with all
   * four pause points (after masters, between primary AZs, between primary and RR, between RR AZs).
   * Walks every pause and verifies that the executor honors the RR-AZ pause as well, not just the
   * primary-cluster pauses. The RR cluster uses RF=3 across multiple AZs.
   */
  @Test
  public void testCanarySoftwareUpgradeWithReadReplicaAllFourPauses() throws InterruptedException {
    useDBVersion(OLD_VERSION_WITH_ROLLBACK);
    UniverseDefinitionTaskParams.UserIntent userIntent = getDefaultUserIntent();
    userIntent.ybSoftwareVersion = OLD_VERSION_WITH_ROLLBACK;
    userIntent.numNodes = 4;
    userIntent.specificGFlags = SpecificGFlags.construct(GFLAGS, GFLAGS);
    Universe universe = createUniverse(userIntent);

    UniverseDefinitionTaskParams.UserIntent rrIntent = getDefaultUserIntent();
    rrIntent.ybSoftwareVersion = OLD_VERSION_WITH_ROLLBACK;
    rrIntent.numNodes = 3;
    // RF=3 with three nodes matches a typical RR topology and spreads t-servers across multiple
    // AZs (RF=1 with two nodes can collapse to a single AZ, which would defeat per-AZ pause tests).
    rrIntent.replicationFactor = 3;
    doAddReadReplica(universe, rrIntent);
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    initAndStartPayload(universe);

    runtimeConfService.setKey(
        customer.getUuid(),
        universe.getUniverseUUID(),
        UniverseConfKeys.useNodesAreSafeToTakeDown.getKey(),
        "false",
        true);
    runtimeConfService.setKey(
        customer.getUuid(),
        universe.getUniverseUUID(),
        UniverseConfKeys.enableCanaryUpgrade.getKey(),
        "true",
        true);

    UniverseDefinitionTaskParams.Cluster primaryCluster =
        universe.getUniverseDetails().getPrimaryCluster();
    UniverseDefinitionTaskParams.Cluster rrCluster =
        universe.getUniverseDetails().getReadOnlyClusters().get(0);
    UUID rrClusterUuid = rrCluster.uuid;

    List<UUID> azOrder =
        PlacementInfoUtil.getAZsSortedByNumNodes(primaryCluster.getOverallPlacement()).stream()
            .map(az -> az.uuid)
            .collect(Collectors.toList());
    assertTrue("Expected primary cluster placement with at least 3 AZs", azOrder.size() >= 3);
    UUID firstPrimaryAz = azOrder.get(0);
    UUID lastPrimaryAz = azOrder.get(azOrder.size() - 1);

    List<UUID> rrAzOrder =
        PlacementInfoUtil.getAZsSortedByNumNodes(rrCluster.getOverallPlacement()).stream()
            .map(az -> az.uuid)
            .collect(Collectors.toList());
    assertTrue("Expected RF=3 read replica placement across at least 3 AZs", rrAzOrder.size() >= 3);
    UUID firstRrAz = rrAzOrder.get(0);

    List<AZUpgradeStep> primarySteps = new ArrayList<>();
    for (UUID azUuid : azOrder) {
      AZUpgradeStep step = new AZUpgradeStep();
      step.azUUID = azUuid;
      // Pause after first primary AZ (between AZ1 and AZ2) and after the last primary AZ
      // (between primary t-servers and RR t-servers).
      step.pauseAfterTserverUpgrade = azUuid.equals(firstPrimaryAz) || azUuid.equals(lastPrimaryAz);
      primarySteps.add(step);
    }

    List<AZUpgradeStep> rrSteps = new ArrayList<>();
    for (UUID azUuid : rrAzOrder) {
      AZUpgradeStep step = new AZUpgradeStep();
      step.azUUID = azUuid;
      step.pauseAfterTserverUpgrade = azUuid.equals(firstRrAz);
      rrSteps.add(step);
    }

    SoftwareUpgradeParams params = getBaseUpgradeParams();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.ybSoftwareVersion = PG_11_DB_VERSION;
    params.sleepAfterMasterRestartMillis = 2000;
    params.sleepAfterTServerRestartMillis = 2000;
    params.clusters.add(primaryCluster);
    params.canaryUpgradeConfig = new CanaryUpgradeConfig();
    params.canaryUpgradeConfig.pauseAfterMasters = true;
    params.canaryUpgradeConfig.primaryClusterAZSteps = primarySteps;
    params.canaryUpgradeConfig.readReplicaClusterAZSteps = rrSteps;

    UUID taskUuid =
        upgradeUniverseHandler.upgradeDBVersion(
            params, customer, Universe.getOrBadRequest(universe.getUniverseUUID()));
    TaskInfo taskInfo = waitForTask(taskUuid, 500, 3600);

    // Pause #1: after masters.
    assertEquals(TaskInfo.State.Paused, taskInfo.getTaskState());
    assertCanaryPauseSubtaskStates(taskUuid);
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(SoftwareUpgradeState.Paused, universe.getUniverseDetails().softwareUpgradeState);
    UniverseDefinitionTaskParams dAfterMasters = universe.getUniverseDetails();
    assertTrue(dAfterMasters.updateSucceeded);
    assertNull(dAfterMasters.updatingTaskUUID);
    assertNull(dAfterMasters.updatingTask);
    assertEquals(taskUuid, dAfterMasters.placementModificationTaskUuid);
    PrevYBSoftwareConfig prev = universe.getUniverseDetails().prevYBSoftwareConfig;
    assertNotNull(prev);
    assertEquals(CanaryPauseState.PAUSED_AFTER_MASTERS, prev.getCanaryPauseState());
    assertTrue("Masters should all be completed at pause #1", allMasterAzsCompleted(prev));
    assertEquals(
        "No primary tserver AZs should be completed at pause #1",
        0,
        countPrimaryCompletedTserverAzs(prev, universe));
    assertEquals(
        "No RR tserver AZs should be completed at pause #1",
        0,
        countRrCompletedTserverAzs(prev, rrClusterUuid));

    // Pause #2: after first primary t-server AZ.
    UUID resumed1 =
        upgradeUniverseHandler.resumeCanarySoftwareUpgrade(
            customer.getUuid(), universe.getUniverseUUID(), taskUuid);
    taskInfo = waitForTask(resumed1, 500, 3600);
    assertEquals(TaskInfo.State.Paused, taskInfo.getTaskState());
    assertCanaryPauseSubtaskStates(resumed1);
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(SoftwareUpgradeState.Paused, universe.getUniverseDetails().softwareUpgradeState);
    assertEquals(resumed1, universe.getUniverseDetails().placementModificationTaskUuid);
    prev = universe.getUniverseDetails().prevYBSoftwareConfig;
    assertNotNull(prev);
    assertEquals(CanaryPauseState.PAUSED_AFTER_TSERVERS_AZ, prev.getCanaryPauseState());
    assertTrue(
        "First primary AZ should be completed at pause #2",
        primaryTserverAzCompleted(prev, universe, firstPrimaryAz));
    assertEquals(
        "Exactly one primary AZ should be completed at pause #2",
        1,
        countPrimaryCompletedTserverAzs(prev, universe));
    assertEquals(
        "No RR AZs should be completed at pause #2",
        0,
        countRrCompletedTserverAzs(prev, rrClusterUuid));

    // Pause #3: after last primary t-server AZ (between primary and RR).
    UUID resumed2 =
        upgradeUniverseHandler.resumeCanarySoftwareUpgrade(
            customer.getUuid(), universe.getUniverseUUID(), resumed1);
    taskInfo = waitForTask(resumed2, 500, 3600);
    assertEquals(TaskInfo.State.Paused, taskInfo.getTaskState());
    assertCanaryPauseSubtaskStates(resumed2);
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(SoftwareUpgradeState.Paused, universe.getUniverseDetails().softwareUpgradeState);
    assertEquals(resumed2, universe.getUniverseDetails().placementModificationTaskUuid);
    prev = universe.getUniverseDetails().prevYBSoftwareConfig;
    assertNotNull(prev);
    assertEquals(CanaryPauseState.PAUSED_AFTER_TSERVERS_AZ, prev.getCanaryPauseState());
    assertEquals(
        "All primary AZs should be completed at pause #3",
        azOrder.size(),
        countPrimaryCompletedTserverAzs(prev, universe));
    assertEquals(
        "No RR AZs should be completed at pause #3",
        0,
        countRrCompletedTserverAzs(prev, rrClusterUuid));

    // Pause #4: after first RR t-server AZ. This is the PLAT-20769 bug verification: today the
    // executor races past this checkpoint and finishes the upgrade.
    UUID resumed3 =
        upgradeUniverseHandler.resumeCanarySoftwareUpgrade(
            customer.getUuid(), universe.getUniverseUUID(), resumed2);
    taskInfo = waitForTask(resumed3, 500, 3600);
    assertEquals(
        "Upgrade must pause between RR t-server AZs (PLAT-20769)",
        TaskInfo.State.Paused,
        taskInfo.getTaskState());
    assertCanaryPauseSubtaskStates(resumed3);
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(SoftwareUpgradeState.Paused, universe.getUniverseDetails().softwareUpgradeState);
    assertEquals(resumed3, universe.getUniverseDetails().placementModificationTaskUuid);
    prev = universe.getUniverseDetails().prevYBSoftwareConfig;
    assertNotNull(prev);
    assertEquals(CanaryPauseState.PAUSED_AFTER_TSERVERS_AZ, prev.getCanaryPauseState());
    assertEquals(
        "All primary AZs should still be completed at pause #4",
        azOrder.size(),
        countPrimaryCompletedTserverAzs(prev, universe));
    assertTrue(
        "First RR AZ should be completed at pause #4",
        rrTserverAzCompleted(prev, rrClusterUuid, firstRrAz));
    assertEquals(
        "Exactly one RR AZ should be completed at pause #4",
        1,
        countRrCompletedTserverAzs(prev, rrClusterUuid));

    // Final resume: completes the upgrade.
    UUID resumed4 =
        upgradeUniverseHandler.resumeCanarySoftwareUpgrade(
            customer.getUuid(), universe.getUniverseUUID(), resumed3);
    TaskInfo finalTask = waitForTask(resumed4, universe);
    assertEquals(Success, finalTask.getTaskState());

    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(
        SoftwareUpgradeState.PreFinalize, universe.getUniverseDetails().softwareUpgradeState);
    UniverseDefinitionTaskParams dPreFinalize = universe.getUniverseDetails();
    assertNull(dPreFinalize.placementModificationTaskUuid);
    assertNull(dPreFinalize.updatingTaskUUID);
    assertNull(dPreFinalize.updatingTask);
  }

  /**
   * Canary upgrade with {@link CanaryUpgradeConfig#pauseAfterMasters} and no per-AZ tserver pauses,
   * left in {@link SoftwareUpgradeState#Paused} after masters complete (multi-AZ).
   * Retry-after-failure progress preservation for canary is covered in
   * SoftwareUpgradeYBTest#testCanaryFailedRetryPreservesCompletedTserverAzProgress.
   */
  private Universe createUniversePausedAfterCanaryMasterPhase() throws InterruptedException {
    useDBVersion(OLD_VERSION_WITH_ROLLBACK);
    UniverseDefinitionTaskParams.UserIntent userIntent = getDefaultUserIntent();
    userIntent.ybSoftwareVersion = OLD_VERSION_WITH_ROLLBACK;
    userIntent.specificGFlags = SpecificGFlags.construct(GFLAGS, GFLAGS);
    Universe universe = createUniverse(userIntent);
    initAndStartPayload(universe);
    runtimeConfService.setKey(
        customer.getUuid(),
        universe.getUniverseUUID(),
        UniverseConfKeys.useNodesAreSafeToTakeDown.getKey(),
        "false",
        true);
    runtimeConfService.setKey(
        customer.getUuid(),
        universe.getUniverseUUID(),
        UniverseConfKeys.enableCanaryUpgrade.getKey(),
        "true",
        true);

    UniverseDefinitionTaskParams.Cluster primaryCluster =
        universe.getUniverseDetails().getPrimaryCluster();
    List<UUID> azOrder =
        PlacementInfoUtil.getAZsSortedByNumNodes(primaryCluster.getOverallPlacement()).stream()
            .map(az -> az.uuid)
            .collect(Collectors.toList());
    assertTrue("Expected multi-AZ placement for canary AZ steps", azOrder.size() >= 3);

    List<AZUpgradeStep> steps = new ArrayList<>();
    for (UUID azUuid : azOrder) {
      AZUpgradeStep step = new AZUpgradeStep();
      step.azUUID = azUuid;
      step.pauseAfterTserverUpgrade = false;
      steps.add(step);
    }

    SoftwareUpgradeParams params = getBaseUpgradeParams();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.ybSoftwareVersion = PG_11_DB_VERSION;
    params.sleepAfterMasterRestartMillis = 2000;
    params.sleepAfterTServerRestartMillis = 2000;
    params.clusters.add(primaryCluster);
    params.canaryUpgradeConfig = new CanaryUpgradeConfig();
    params.canaryUpgradeConfig.pauseAfterMasters = true;
    params.canaryUpgradeConfig.primaryClusterAZSteps = steps;

    UUID taskUuid =
        upgradeUniverseHandler.upgradeDBVersion(
            params, customer, Universe.getOrBadRequest(universe.getUniverseUUID()));
    TaskInfo taskInfo = waitForTask(taskUuid, 500, 3600);
    assertEquals(TaskInfo.State.Paused, taskInfo.getTaskState());

    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(SoftwareUpgradeState.Paused, universe.getUniverseDetails().softwareUpgradeState);
    return universe;
  }

  @Test
  public void testCanaryUpgradePauseThenRollback() throws InterruptedException {
    Universe universe = createUniversePausedAfterCanaryMasterPhase();

    RollbackUpgradeParams rollbackParams = new RollbackUpgradeParams();
    rollbackParams.setUniverseUUID(universe.getUniverseUUID());
    rollbackParams.expectedUniverseVersion = -1;
    TaskInfo rollbackTask =
        waitForTask(
            upgradeUniverseHandler.rollbackUpgrade(
                rollbackParams, customer, Universe.getOrBadRequest(universe.getUniverseUUID())));
    assertEquals(Success, rollbackTask.getTaskState());

    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(SoftwareUpgradeState.Ready, universe.getUniverseDetails().softwareUpgradeState);
    assertEquals(
        OLD_VERSION_WITH_ROLLBACK,
        universe.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion);
    verifyPayload();
  }

  @Test
  public void testScaleUpBlockedDuringCanaryPauseAllowedAfterPreFinalize()
      throws InterruptedException {
    Universe universe = createUniversePausedAfterCanaryMasterPhase();
    int originalNumNodes = universe.getUniverseDetails().getPrimaryCluster().userIntent.numNodes;
    UUID pausedTaskUuid = universe.getUniverseDetails().placementModificationTaskUuid;
    assertNotNull(pausedTaskUuid);

    changeNumberOfNodesInPrimary(universe, 1);
    final Universe universeForEdit = universe;
    PlatformServiceException editWhilePaused =
        assertThrows(
            PlatformServiceException.class,
            () ->
                universeCRUDHandler.update(
                    customer,
                    Universe.getOrBadRequest(universeForEdit.getUniverseUUID()),
                    universeForEdit.getUniverseDetails()));
    assertThat(editWhilePaused.getMessage(), containsString("paused canary software upgrade"));

    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(SoftwareUpgradeState.Paused, universe.getUniverseDetails().softwareUpgradeState);
    assertEquals(pausedTaskUuid, universe.getUniverseDetails().placementModificationTaskUuid);
    assertFalse(universe.getUniverseDetails().updateInProgress);
    assertEquals(
        originalNumNodes, universe.getUniverseDetails().getPrimaryCluster().userIntent.numNodes);

    UUID resumedUuid =
        upgradeUniverseHandler.resumeCanarySoftwareUpgrade(
            customer.getUuid(), universe.getUniverseUUID(), pausedTaskUuid);
    TaskInfo resumeTask = waitForTask(resumedUuid, 500, 3600);
    assertEquals(Success, resumeTask.getTaskState());

    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(
        SoftwareUpgradeState.PreFinalize, universe.getUniverseDetails().softwareUpgradeState);
    UniverseDefinitionTaskParams dPreFinalize = universe.getUniverseDetails();
    assertNull(dPreFinalize.placementModificationTaskUuid);
    assertNull(dPreFinalize.updatingTaskUUID);
    assertNull(dPreFinalize.updatingTask);

    Universe fresh = Universe.getOrBadRequest(universe.getUniverseUUID());
    changeNumberOfNodesInPrimary(fresh, 1);
    UUID editTaskUuid =
        universeCRUDHandler.update(
            customer,
            Universe.getOrBadRequest(fresh.getUniverseUUID()),
            fresh.getUniverseDetails());
    TaskInfo editInfo = waitForTask(editTaskUuid, fresh);
    assertEquals(Success, editInfo.getTaskState());

    Universe afterEdit = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(
        originalNumNodes + 1,
        afterEdit.getUniverseDetails().getPrimaryCluster().userIntent.numNodes);
    verifyUniverseState(afterEdit);
  }

  @Test
  public void testCanaryPauseBlocksGFlagsAndEditUniverse() throws InterruptedException {
    Universe universe = createUniversePausedAfterCanaryMasterPhase();

    runtimeConfService.setKey(
        customer.getUuid(),
        universe.getUniverseUUID(),
        UniverseConfKeys.allowGFlagsOverrideDuringPreFinalize.getKey(),
        "true",
        true);

    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    GFlagsUpgradeParams gFlagsUpgradeParams =
        UniverseControllerRequestBinder.deepCopy(
            universe.getUniverseDetails(), GFlagsUpgradeParams.class);
    gFlagsUpgradeParams.setUniverseUUID(universe.getUniverseUUID());
    gFlagsUpgradeParams.upgradeOption = UpgradeTaskParams.UpgradeOption.ROLLING_UPGRADE;
    gFlagsUpgradeParams.expectedUniverseVersion = universe.getVersion();
    gFlagsUpgradeParams.clusters = universe.getUniverseDetails().clusters;
    gFlagsUpgradeParams.sleepAfterMasterRestartMillis = 10000;
    gFlagsUpgradeParams.sleepAfterTServerRestartMillis = 10000;
    Map<String, String> master = new HashMap<>(GFLAGS);
    master.put("load_balancer_max_over_replicated_tablets", "16");
    Map<String, String> tserver = new HashMap<>(GFLAGS);
    tserver.put("load_balancer_max_over_replicated_tablets", "16");
    gFlagsUpgradeParams.getPrimaryCluster().userIntent.specificGFlags =
        SpecificGFlags.construct(master, tserver);

    // After canary pause the upgrade task leaves the per-universe queue; the next task runs
    // immediately and validateParams fails inside TaskExecutor.submit before a UUID is returned,
    // so the handler throws PlatformServiceException synchronously (not an async failed task).
    final UUID gflagsUniverseUuid = universe.getUniverseUUID();
    PlatformServiceException gflagsEx =
        assertThrows(
            PlatformServiceException.class,
            () ->
                upgradeUniverseHandler.upgradeGFlags(
                    gFlagsUpgradeParams, customer, Universe.getOrBadRequest(gflagsUniverseUuid)));
    assertThat(gflagsEx.getMessage(), containsString("paused canary software upgrade"));

    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    changeNumberOfNodesInPrimary(universe, 1);
    final Universe universeForEdit = universe;
    PlatformServiceException editEx =
        assertThrows(
            PlatformServiceException.class,
            () ->
                universeCRUDHandler.update(
                    customer,
                    Universe.getOrBadRequest(universeForEdit.getUniverseUUID()),
                    universeForEdit.getUniverseDetails()));
    assertThat(editEx.getMessage(), containsString("paused canary software upgrade"));

    RollbackUpgradeParams rollbackParams = new RollbackUpgradeParams();
    rollbackParams.setUniverseUUID(universe.getUniverseUUID());
    rollbackParams.expectedUniverseVersion = -1;
    TaskInfo rollbackTask =
        waitForTask(
            upgradeUniverseHandler.rollbackUpgrade(
                rollbackParams, customer, Universe.getOrBadRequest(universe.getUniverseUUID())));
    assertEquals(Success, rollbackTask.getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(SoftwareUpgradeState.Ready, universe.getUniverseDetails().softwareUpgradeState);
  }

  private void changeNumberOfNodesInPrimary(Universe universe, int increment) {
    UniverseDefinitionTaskParams.Cluster cluster =
        universe.getUniverseDetails().getPrimaryCluster();
    cluster.userIntent.numNodes += increment;
    PlacementInfoUtil.updateUniverseDefinition(
        universe.getUniverseDetails(),
        customer.getId(),
        cluster.uuid,
        UniverseConfigureTaskParams.ClusterOperationType.EDIT);
  }

  /**
   * Task status JSON matching {@link com.yugabyte.yw.commissioner.Commissioner#buildTaskStatus}
   * without {@link com.yugabyte.yw.commissioner.Commissioner#mayGetStatus}, which uses PostgreSQL
   * {@code ::jsonb} SQL that H2 cannot run in local tests.
   */
  private Optional<ObjectNode> getTaskStatus(UUID taskUUID) {
    CustomerTask task = CustomerTask.find.query().where().eq("task_uuid", taskUUID).findOne();
    if (task == null) {
      return Optional.empty();
    }
    TaskInfo taskInfo = task.getTaskInfo();
    Map<UUID, Set<String>> updatingTasks = new HashMap<>();
    Map<UUID, Set<String>> placementLockTasks = new HashMap<>();
    Map<UUID, CustomerTask> lastTaskByTarget = new HashMap<>();
    lastTaskByTarget.put(
        task.getTargetUUID(), CustomerTask.getLastTaskByTargetUuid(task.getTargetUUID()));
    return commissioner.buildTaskStatus(
        task,
        taskInfo.getSubTasks(),
        updatingTasks,
        placementLockTasks,
        Set.of() /* rollbackBlockedTargets */,
        lastTaskByTarget);
  }

  /**
   * At canary pause: root is Paused; at least one child succeeded. Un-run preview tail rows may
   * remain Created until resume prunes them by position.
   */
  private void assertCanaryPauseSubtaskStates(UUID activeRootTaskUuid) {
    assertTrue(getTaskStatus(activeRootTaskUuid).isPresent());
    TaskInfo root = TaskInfo.getOrBadRequest(activeRootTaskUuid);
    assertEquals(TaskInfo.State.Paused, root.getTaskState());
    assertTrue(
        "Expected at least one completed subtask at pause",
        root.getSubTasks().stream().anyMatch(s -> s.getTaskState() == Success));
  }

  /**
   * Ensures task status (via {@link #getTaskStatus}) exposes the same {@link
   * SoftwareUpgradeProgress} as {@link SoftwareUpgradeProgress#fromPrevYBSoftwareConfigIfPresent}
   * on the universe (task monitoring / UI poll path).
   */
  private void assertTaskStatusSoftwareUpgradeProgressMatchesUniverse(
      UUID taskUuid, Universe universe) {
    PrevYBSoftwareConfig prev = universe.getUniverseDetails().prevYBSoftwareConfig;
    SoftwareUpgradeProgress expected =
        SoftwareUpgradeProgress.fromPrevYBSoftwareConfigIfPresent(prev);
    assertNotNull(expected);
    Optional<ObjectNode> opt = getTaskStatus(taskUuid);
    assertTrue(opt.isPresent());
    JsonNode details = opt.get().path("details");
    assertTrue(
        "Task status should include softwareUpgradeProgress while upgrade is in progress",
        details.has("softwareUpgradeProgress"));
    SoftwareUpgradeProgress actual =
        Json.fromJson(details.get("softwareUpgradeProgress"), SoftwareUpgradeProgress.class);
    assertEquals(expected, actual);
  }

  private static boolean allMasterAzsCompleted(PrevYBSoftwareConfig prev) {
    if (prev.getMasterAZUpgradeStatesList() == null
        || prev.getMasterAZUpgradeStatesList().isEmpty()) {
      return false;
    }
    return prev.getMasterAZUpgradeStatesList().stream()
        .allMatch(s -> s.getStatus() == AZUpgradeStatus.COMPLETED);
  }

  private static boolean primaryTserverAzCompleted(
      PrevYBSoftwareConfig prev, Universe universe, UUID azUuid) {
    UUID primaryUuid = universe.getUniverseDetails().getPrimaryCluster().uuid;
    if (prev.getTserverAZUpgradeStatesList() == null) {
      return false;
    }
    return prev.getTserverAZUpgradeStatesList().stream()
        .anyMatch(
            s ->
                primaryUuid.equals(s.getClusterUUID())
                    && azUuid.equals(s.getAzUUID())
                    && s.getStatus() == AZUpgradeStatus.COMPLETED);
  }

  private static long countPrimaryCompletedTserverAzs(PrevYBSoftwareConfig prev, Universe u) {
    UUID primaryUuid = u.getUniverseDetails().getPrimaryCluster().uuid;
    if (prev.getTserverAZUpgradeStatesList() == null) {
      return 0;
    }
    return prev.getTserverAZUpgradeStatesList().stream()
        .filter(
            s ->
                primaryUuid.equals(s.getClusterUUID())
                    && s.getStatus() == AZUpgradeStatus.COMPLETED)
        .map(AZUpgradeState::getAzUUID)
        .distinct()
        .count();
  }

  private static boolean rrTserverAzCompleted(
      PrevYBSoftwareConfig prev, UUID rrClusterUuid, UUID azUuid) {
    if (prev.getTserverAZUpgradeStatesList() == null) {
      return false;
    }
    return prev.getTserverAZUpgradeStatesList().stream()
        .anyMatch(
            s ->
                rrClusterUuid.equals(s.getClusterUUID())
                    && azUuid.equals(s.getAzUUID())
                    && s.getStatus() == AZUpgradeStatus.COMPLETED);
  }

  private static long countRrCompletedTserverAzs(PrevYBSoftwareConfig prev, UUID rrClusterUuid) {
    if (prev.getTserverAZUpgradeStatesList() == null) {
      return 0;
    }
    return prev.getTserverAZUpgradeStatesList().stream()
        .filter(
            s ->
                rrClusterUuid.equals(s.getClusterUUID())
                    && s.getStatus() == AZUpgradeStatus.COMPLETED)
        .map(AZUpgradeState::getAzUUID)
        .distinct()
        .count();
  }
}
