// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.models.helpers;

import static play.mvc.Http.Status.BAD_REQUEST;

import com.fasterxml.jackson.annotation.JsonIgnore;
import com.fasterxml.jackson.databind.JsonNode;
import com.yugabyte.yw.common.DeltaEvaluator;
import com.yugabyte.yw.common.NodeDetailsArrayComparator;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ClusterType;
import java.util.Comparator;
import java.util.Set;
import java.util.UUID;
import java.util.stream.Collectors;
import java.util.stream.Stream;
import javax.annotation.Nullable;
import lombok.AllArgsConstructor;
import lombok.Data;
import lombok.NoArgsConstructor;
import lombok.ToString;
import play.libs.Json;

/** Captures a before-to-target state transition for an in-flight universe task. */
@Data
@NoArgsConstructor
@AllArgsConstructor
public class StateTransitionDetails {
  private boolean rollbackSafe;

  // Holds the universe's sensitive gflags, such as LDAP bind passwords, in clear, so a log line
  // that prints these details must not print it.
  @ToString.Exclude private JsonNode delta;

  // Whether the build that captured this checkpoint had a rollback for the task that restores it
  // (its TaskRollbackComputer requires state_transition_details). Each such task is expected to
  // mark its checkpoint unsafe where rolling back stops being safe. Null on checkpoints written
  // before this field existed, which Phase 1 rollbacks still accept.
  @Nullable private Boolean rollbackSupported;

  public StateTransitionDetails(boolean rollbackSafe, JsonNode delta) {
    this(rollbackSafe, delta, null);
  }

  /**
   * For task types whose rollback is newer than the checkpoints they wrote: an older build froze
   * them without ending the rollback-safe window, so their rollbackSafe can't be trusted.
   */
  public void requireRollbackSupported() {
    if (!Boolean.TRUE.equals(rollbackSupported)) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Cannot roll back: the task was started by a YBA version that can't roll it back");
    }
  }

  /**
   * Validates that this transition can be rolled back (delta present and still within the safe
   * window). Throws {@link PlatformServiceException} otherwise.
   */
  public void requireRollbackable() {
    if (delta == null || delta.isNull()) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Cannot roll back: state_transition_details.delta is missing");
    }
    if (!rollbackSafe) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Cannot roll back: rollback checkpoint was crossed (rollbackSafe=false)");
    }
    if (isDedicatedNodesChanged()) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Cannot roll back: dedicatedNodes changed (Live tserver gflags were rewritten before"
              + " the rollback checkpoint)");
    }
  }

  /**
   * True when primary {@code dedicatedNodes} differs between before and target. Such edits rewrite
   * Live tserver gflags before {@code MarkRollbackUnsafe}; manual rollback does not re-apply before
   * gflags (same refusal as edit auto-rollback).
   */
  @JsonIgnore
  public boolean isDedicatedNodesChanged() {
    UniverseDefinitionTaskParams before = getBeforeUniverseDetails();
    UniverseDefinitionTaskParams target = getTargetUniverseDetails();
    Cluster beforePrimary = before.getPrimaryCluster();
    Cluster targetPrimary = target.getPrimaryCluster();
    if (beforePrimary == null
        || targetPrimary == null
        || beforePrimary.userIntent == null
        || targetPrimary.userIntent == null) {
      return false;
    }
    return beforePrimary.userIntent.dedicatedNodes != targetPrimary.userIntent.dedicatedNodes;
  }

  /**
   * Reconstructs pre-task universe details from {@code delta}. The delta keeps the target's cluster
   * order, and a checkpoint written by an older build can have the primary after the read replica,
   * so the primary is moved back to the front.
   */
  @JsonIgnore
  public UniverseDefinitionTaskParams getBeforeUniverseDetails() {
    JsonNode beforeJson = DeltaEvaluator.generateOldValue(requireDelta());
    if (beforeJson == null || beforeJson.isNull()) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Cannot roll back: generateOldValue returned null");
    }
    UniverseDefinitionTaskParams before =
        Json.fromJson(beforeJson, UniverseDefinitionTaskParams.class);
    if (before.clusters != null) {
      before.clusters.sort(Comparator.comparing(c -> c.clusterType != ClusterType.PRIMARY));
    }
    return before;
  }

  /** Reconstructs the failed task's target universe details from {@code delta}. */
  @JsonIgnore
  public UniverseDefinitionTaskParams getTargetUniverseDetails() {
    JsonNode targetJson = DeltaEvaluator.generateNewValue(requireDelta());
    if (targetJson == null || targetJson.isNull()) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Cannot roll back: generateNewValue returned null");
    }
    return Json.fromJson(targetJson, UniverseDefinitionTaskParams.class);
  }

  /**
   * The CAs the universe has before and after the task. Reads only those fields, because this is
   * used for every certificate listing and must not fail on a checkpoint from an older build.
   */
  @JsonIgnore
  public Set<UUID> getCertificateUuids() {
    if (delta == null) {
      return Set.of();
    }
    return Stream.of("rootCA", "clientRootCA")
        .map(delta::get)
        .flatMap(
            ca ->
                Stream.of(DeltaEvaluator.generateOldValue(ca), DeltaEvaluator.generateNewValue(ca)))
        .filter(ca -> ca != null && ca.isTextual())
        .map(ca -> UUID.fromString(ca.asText()))
        .collect(Collectors.toSet());
  }

  /**
   * Builds restored pre-task details (edit-owned topology) while keeping the current values of the
   * fields annotated with {@link DeltaEvaluator.DeltaRetainLatest}: the lock fields owned by the
   * current rollback task so {@code unlockUniverseForUpdate} still works, {@code sequenceNumber}
   * advanced by {@code UpdateConsistencyCheck} after freeze, and the fields other tasks write while
   * the failed task waits (YBC version and throttle flags, node agent flags, Perf Advisor
   * registration). Clusters are matched by uuid; a cluster missing in current keeps its own values.
   */
  public UniverseDefinitionTaskParams applyBeforeTo(UniverseDefinitionTaskParams current) {
    UniverseDefinitionTaskParams before = getBeforeUniverseDetails();
    DeltaEvaluator.mergeWithLatest(before, current, new NodeDetailsArrayComparator());
    return before;
  }

  private JsonNode requireDelta() {
    if (delta == null || delta.isNull()) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Cannot roll back: state_transition_details.delta is missing");
    }
    return delta;
  }
}
