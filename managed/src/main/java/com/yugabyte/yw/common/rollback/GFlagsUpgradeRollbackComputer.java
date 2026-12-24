// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.rollback;

import static play.mvc.Http.Status.BAD_REQUEST;

import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.SoftwareUpgradeHelper;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.common.gflags.GFlagsValidation;
import com.yugabyte.yw.forms.GFlagsUpgradeParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UpgradeTaskParams.UpgradeOption;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.CommonUtils;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.StateTransitionDetails;
import com.yugabyte.yw.models.helpers.TaskType;
import java.util.Arrays;
import java.util.EnumMap;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Map;
import java.util.Objects;
import java.util.Set;
import java.util.TreeSet;
import java.util.stream.Collectors;
import javax.inject.Inject;
import javax.inject.Singleton;
import lombok.extern.slf4j.Slf4j;
import play.libs.Json;

/**
 * Builds a {@link com.yugabyte.yw.commissioner.tasks.upgrade.RollbackGFlagsUpgrade} submission for
 * a failed {@link TaskType#GFlagsUpgrade}: the failed params with every cluster's flags set back to
 * the {@code before} captured in {@code state_transition_details}. Gated behind {@code
 * yb.task.allow_gflags_upgrade_rollback}.
 *
 * <p>Refused when the request changed an AutoFlag: some AutoFlag classes are not safe to demote,
 * and customers usually promote AutoFlags with yb-admin, outside YBA.
 */
@Singleton
@Slf4j
public class GFlagsUpgradeRollbackComputer implements TaskRollbackComputer {

  public static final TaskType ROLLBACK_TASK_TYPE = TaskType.RollbackGFlagsUpgrade;

  private final RuntimeConfGetter confGetter;
  private final GFlagsValidation gFlagsValidation;
  private final SoftwareUpgradeHelper softwareUpgradeHelper;

  @Inject
  public GFlagsUpgradeRollbackComputer(
      RuntimeConfGetter confGetter,
      GFlagsValidation gFlagsValidation,
      SoftwareUpgradeHelper softwareUpgradeHelper) {
    this.confGetter = confGetter;
    this.gFlagsValidation = gFlagsValidation;
    this.softwareUpgradeHelper = softwareUpgradeHelper;
  }

  @Override
  public boolean isEnabled() {
    return confGetter.getGlobalConf(GlobalConfKeys.allowGFlagsUpgradeRollback);
  }

  @Override
  public TaskType rollbackTaskType() {
    return ROLLBACK_TASK_TYPE;
  }

  @Override
  public boolean requiresStateTransitionDetails() {
    return true;
  }

  @Override
  public RollbackSubmission compute(RollbackContext context) {
    if (!isEnabled()) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Rollback of GFlagsUpgrade tasks is not enabled. Set"
              + " yb.task.allow_gflags_upgrade_rollback to enable it.");
    }
    GFlagsUpgradeParams failedParams =
        Json.fromJson(context.getOldTaskParams(), GFlagsUpgradeParams.class);
    Universe universe = Universe.getOrBadRequest(failedParams.getUniverseUUID());
    // As for a retry of the failed upgrade, which CustomerTaskManager refuses then.
    if (softwareUpgradeHelper.isYsqlMajorUpgradeIncomplete(universe)) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Cannot roll back gflags upgrade as YSQL major upgrade is in progress.");
    }
    StateTransitionDetails details = universe.getStateTransitionDetails();
    if (details == null) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Cannot roll back gflags upgrade: state_transition_details is missing (no delta was"
              + " captured on freeze)");
    }
    details.requireRollbackable();
    details.requireRollbackSupported();
    UniverseDefinitionTaskParams before = details.getBeforeUniverseDetails();
    UniverseDefinitionTaskParams target = details.getTargetUniverseDetails();
    rejectAutoFlagChanges(universe, before, target);

    GFlagsUpgradeParams rollbackParams =
        Json.fromJson(Json.toJson(failedParams), GFlagsUpgradeParams.class);
    rollbackParams.clusters =
        Arrays.asList(Json.fromJson(Json.toJson(before.clusters), Cluster[].class));
    Cluster beforePrimary = before.getPrimaryCluster();
    rollbackParams.masterGFlags = copyOrEmpty(beforePrimary.userIntent.masterGFlags);
    rollbackParams.tserverGFlags = copyOrEmpty(beforePrimary.userIntent.tserverGFlags);
    rollbackParams.upgradeOption =
        rollbackUpgradeOption(failedParams.upgradeOption, universe, before, target);
    if (rollbackParams.upgradeOption == UpgradeOption.NON_RESTART_UPGRADE) {
      requireAddedFlagsRemovableInMemory(universe, before, target);
    }
    // Skip the optimistic version check for this programmatically submitted task.
    rollbackParams.expectedUniverseVersion = -1;
    return new RollbackSubmission(
        ROLLBACK_TASK_TYPE,
        rollbackParams,
        CustomerTask.TaskType.RollbackGFlagsUpgrade,
        false /* setPreviousTaskUUID */);
  }

  /**
   * As the failed task, except that emergency_repair_mode can only change in a non-rolling upgrade.
   */
  private static UpgradeOption rollbackUpgradeOption(
      UpgradeOption failedOption,
      Universe universe,
      UniverseDefinitionTaskParams before,
      UniverseDefinitionTaskParams target) {
    boolean[] changesNonRollingOnlyFlag = {false};
    forEachNodeFlags(
        universe,
        before,
        target,
        (serverType, beforeFlags, targetFlags) -> {
          for (String flag : GFlagsUtil.GFLAGS_ALLOWED_ONLY_IN_NON_ROLLING_UPGRADE) {
            if (!Objects.equals(beforeFlags.get(flag), targetFlags.get(flag))) {
              changesNonRollingOnlyFlag[0] = true;
            }
          }
        });
    return changesNonRollingOnlyFlag[0] ? UpgradeOption.NON_ROLLING_UPGRADE : failedOption;
  }

  /**
   * A non-restart rollback sets the flags that the upgrade added back to their defaults. Refuses
   * when that can't be done for one of them, rather than restart a universe that the upgrade would
   * not have.
   */
  private void requireAddedFlagsRemovableInMemory(
      Universe universe, UniverseDefinitionTaskParams before, UniverseDefinitionTaskParams target) {
    String version = universe.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion;
    Map<ServerType, Set<String>> added = new EnumMap<>(ServerType.class);
    forEachNodeFlags(
        universe,
        before,
        target,
        (serverType, beforeFlags, targetFlags) ->
            added
                .computeIfAbsent(serverType, t -> new HashSet<>())
                .addAll(GFlagsUtil.getDroppedGFlags(targetFlags, beforeFlags)));
    added.forEach(
        (serverType, flags) -> {
          try {
            GFlagsUtil.getInMemoryDefaults(gFlagsValidation, version, serverType, flags);
          } catch (PlatformServiceException e) {
            throw new PlatformServiceException(
                BAD_REQUEST,
                "Cannot roll back non-restart gflags upgrade: "
                    + e.getMessage()
                    + ". Instead, finish it as a rolling upgrade, then remove them with another"
                    + " one.");
          }
        });
  }

  /**
   * Refuses when an AutoFlag's value differs between {@code before} and target on any node,
   * whatever its class. AutoFlags that are set but left unchanged don't block the rollback.
   */
  private void rejectAutoFlagChanges(
      Universe universe, UniverseDefinitionTaskParams before, UniverseDefinitionTaskParams target) {
    String version = universe.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion;
    if (!CommonUtils.isAutoFlagSupported(version)) {
      return;
    }
    Map<ServerType, Set<String>> autoFlags = new HashMap<>();
    autoFlags.put(ServerType.MASTER, autoFlagNames(version, ServerType.MASTER));
    autoFlags.put(ServerType.TSERVER, autoFlagNames(version, ServerType.TSERVER));
    Set<String> changed = new TreeSet<>();
    forEachNodeFlags(
        universe,
        before,
        target,
        (serverType, beforeFlags, targetFlags) ->
            autoFlags.get(serverType).stream()
                .filter(flag -> !Objects.equals(beforeFlags.get(flag), targetFlags.get(flag)))
                .forEach(changed::add));
    if (!changed.isEmpty()) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Cannot roll back gflags upgrade: it changed AutoFlags "
              + String.join(", ", changed)
              + ", which may not be safe to demote");
    }
  }

  private Set<String> autoFlagNames(String version, ServerType serverType) {
    try {
      return gFlagsValidation.extractAutoFlags(version, serverType).autoFlagDetails.stream()
          .map(flag -> flag.name)
          .collect(Collectors.toSet());
    } catch (Exception e) {
      log.error("Failed to read the AutoFlags of version {}", version, e);
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Cannot roll back gflags upgrade: failed to read the AutoFlags of version " + version);
    }
  }

  /** The DB reads a dash in a flag name as an underscore; AutoFlag names use underscores. */
  private static Map<String, String> normalizeNames(Map<String, String> flags) {
    Map<String, String> result = new HashMap<>();
    flags.forEach((name, value) -> result.put(GFlagsUtil.canonicalGFlagName(name), value));
    return result;
  }

  private static void forEachNodeFlags(
      Universe universe,
      UniverseDefinitionTaskParams before,
      UniverseDefinitionTaskParams target,
      NodeFlagsConsumer consumer) {
    for (NodeDetails node : universe.getNodes()) {
      Cluster beforeCluster = before.getClusterByUuid(node.placementUuid);
      Cluster targetCluster = target.getClusterByUuid(node.placementUuid);
      if (beforeCluster == null || targetCluster == null) {
        continue;
      }
      for (ServerType serverType : new ServerType[] {ServerType.MASTER, ServerType.TSERVER}) {
        if (serverType == ServerType.MASTER ? !node.isMaster : !node.isTserver) {
          continue;
        }
        consumer.accept(
            serverType,
            normalizeNames(
                GFlagsUtil.getGFlagsForNode(node, serverType, beforeCluster, before.clusters)),
            normalizeNames(
                GFlagsUtil.getGFlagsForNode(node, serverType, targetCluster, target.clusters)));
      }
    }
  }

  /** Gets each master and tserver process's flags in {@code before} and in the target. */
  private interface NodeFlagsConsumer {
    void accept(
        ServerType serverType, Map<String, String> beforeFlags, Map<String, String> targetFlags);
  }

  private static Map<String, String> copyOrEmpty(Map<String, String> flags) {
    return flags == null ? new HashMap<>() : new HashMap<>(flags);
  }
}
