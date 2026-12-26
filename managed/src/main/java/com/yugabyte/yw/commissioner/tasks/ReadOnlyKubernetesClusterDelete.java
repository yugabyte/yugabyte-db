/*
 * Copyright 2022 YugabyteDB, Inc. and Contributors
 *
 * Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
 * may not use this file except in compliance with the License. You
 * may obtain a copy of the License at
 *
 *     https://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt
 */

package com.yugabyte.yw.commissioner.tasks;

import com.fasterxml.jackson.databind.annotation.JsonDeserialize;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.ITask.Abortable;
import com.yugabyte.yw.commissioner.ITask.Retryable;
import com.yugabyte.yw.commissioner.TaskExecutor.SubTaskGroup;
import com.yugabyte.yw.commissioner.UserTaskDetails;
import com.yugabyte.yw.commissioner.UserTaskDetails.SubTaskGroupType;
import com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesCommandExecutor;
import com.yugabyte.yw.common.KubernetesUtil;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.UniverseInProgressException;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.operator.OperatorStatusUpdater;
import com.yugabyte.yw.common.operator.OperatorStatusUpdater.UniverseState;
import com.yugabyte.yw.common.operator.OperatorStatusUpdaterFactory;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.TaskType;
import java.util.List;
import java.util.Map;
import java.util.Map.Entry;
import java.util.UUID;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.collections4.CollectionUtils;

@Slf4j
@Abortable
@Retryable
public class ReadOnlyKubernetesClusterDelete extends KubernetesTaskBase {
  private final OperatorStatusUpdater kubernetesStatus;

  @Inject
  public ReadOnlyKubernetesClusterDelete(
      BaseTaskDependencies baseTaskDependencies,
      OperatorStatusUpdaterFactory operatorStatusUpdaterFactory) {
    super(baseTaskDependencies);
    this.kubernetesStatus = operatorStatusUpdaterFactory.create();
  }

  @JsonDeserialize(converter = Params.Converter.class)
  public static class Params extends UniverseDefinitionTaskParams {
    public UUID clusterUUID;
    public Boolean isForceDelete = false;

    public static class Converter extends BaseConverter<Params> {}
  }

  public Params params() {
    return (Params) taskParams;
  }

  @Override
  protected void validateUniverseState(Universe universe) {
    try {
      super.validateUniverseState(universe);
    } catch (UniverseInProgressException e) {
      if (!params().isForceDelete) {
        throw e;
      }
    }
  }

  @Override
  protected void createPrecheckTasks(Universe universe) {
    super.createPrecheckTasks(universe);
    // A retry finds no read replica once an earlier attempt got past
    // DeleteClusterFromUniverse; run() then adds only the steps after it.
    if (isFirstTry()
        && CollectionUtils.isEmpty(universe.getUniverseDetails().getReadOnlyClusters())) {
      String msg =
          String.format(
              "Unable to delete ReadOnly cluster from universe %s as "
                  + "it doesn't have any ReadOnly clusters.",
              universe.getName());
      log.error(msg);
      throw new RuntimeException(msg);
    }
    // After a failed create the read replica is inconsistent by definition (e.g. pods that never
    // registered), so these checks would block deleting it.
    if (!isPlacementLockHeldBy(universe, TaskType.ReadOnlyKubernetesClusterCreate)) {
      addBasicPrecheckTasks();
    }
  }

  @Override
  public void run() {
    Throwable th = null;
    try {
      Universe universe = lockAndFreezeUniverseForUpdate(-1, null /* Txn callback */);
      kubernetesStatus.startYBUniverseEventStatus(
          universe,
          taskParams().getKubernetesResourceDetails(),
          TaskType.ReadOnlyKubernetesClusterDelete.name(),
          getUserTaskUUID(),
          UniverseState.EDITING);

      preTaskActions();

      List<Cluster> roClusters = universe.getUniverseDetails().getReadOnlyClusters();
      if (CollectionUtils.isNotEmpty(roClusters)) {
        // We support only one readonly cluster, so using the first one in the list.
        createReadOnlyClusterDeleteTasks(universe, roClusters.get(0));
      }

      // Remove the async_replicas in the cluster config on master leader.
      createPlacementInfoTask(null /* blacklistNodes */)
          .setSubTaskGroupType(UserTaskDetails.SubTaskGroupType.ConfigureUniverse);

      // Create new PDB policy for the universe.
      if (universe.getUniverseDetails().useNewHelmNamingStyle) {
        createPodDisruptionBudgetPolicyTask(false /* deletePDB */);
      }

      // Update the swamper target file.
      createSwamperTargetUpdateTask(false /* removeFile */);

      // Marks the update of this universe as a success only if all the tasks before it succeeded.
      createMarkUniverseUpdateSuccessTasks()
          .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);

      // Run all the tasks.
      getRunnableTask().runSubTasks();
    } catch (Throwable t) {
      log.error("Error executing task {} with error='{}'.", getName(), t.getMessage(), t);
      th = t;
      throw t;
    } finally {
      kubernetesStatus.updateYBUniverseStatus(
          getUniverse(),
          taskParams().getKubernetesResourceDetails(),
          TaskType.ReadOnlyKubernetesClusterDelete.name(),
          getUserTaskUUID(),
          (th != null) ? UniverseState.ERROR_UPDATING : UniverseState.READY,
          th);
      // Mark the update of the universe as done. This will allow future edits/updates to the
      // universe to happen.
      unlockUniverseForUpdate();
    }
    log.info("Finished {} task.", getName());
  }

  /**
   * Adds the subtasks that tear down the read replica's K8s resources and end by removing the
   * cluster from the universe.
   */
  private void createReadOnlyClusterDeleteTasks(Universe universe, Cluster cluster) {
    UUID providerUUID = Util.getSingleProviderUUID(cluster);

    Map<String, String> universeConfig = universe.getConfig();
    // True for all the new and v2 to v3 migrated universes
    // i.e. everything which is using 2.1.8+.
    boolean runHelmDelete = universeConfig.containsKey(Universe.HELM2_LEGACY);

    PlacementInfo pi = cluster.placementInfo;

    Provider provider = Provider.get(providerUUID);

    Map<UUID, Map<String, String>> azToConfig = KubernetesUtil.getConfigPerAZ(pi);

    boolean isMultiAz = PlacementInfoUtil.isMultiAZ(provider);

    SubTaskGroup helmDeletes =
        createSubTaskGroup(KubernetesCommandExecutor.CommandType.HELM_DELETE.getSubTaskGroupName());
    helmDeletes.setSubTaskGroupType(UserTaskDetails.SubTaskGroupType.RemovingUnusedServers);

    SubTaskGroup volumeDeletes =
        createSubTaskGroup(
            KubernetesCommandExecutor.CommandType.VOLUME_DELETE.getSubTaskGroupName());
    volumeDeletes.setSubTaskGroupType(UserTaskDetails.SubTaskGroupType.RemovingUnusedServers);

    SubTaskGroup namespaceDeletes =
        createSubTaskGroup(
            KubernetesCommandExecutor.CommandType.NAMESPACE_DELETE.getSubTaskGroupName());
    namespaceDeletes.setSubTaskGroupType(UserTaskDetails.SubTaskGroupType.RemovingUnusedServers);

    // Handle Namespaced services ownership change/delete
    addHandleKubernetesNamespacedServices(
            true /* readReplicaDelete */,
            null /* universeParams */,
            universe.getUniverseUUID(),
            false /* handleOwnershipChanges */)
        .setSubTaskGroupType(SubTaskGroupType.KubernetesHandleNamespacedService);

    // This value cannot be changed once set during the Universe
    // creation, so we don't allow users to modify it later during
    // edit, upgrade, etc.
    boolean newNamingStyle = universe.getUniverseDetails().useNewHelmNamingStyle;

    for (Entry<UUID, Map<String, String>> entry : azToConfig.entrySet()) {
      UUID azUUID = entry.getKey();
      String azName = isMultiAz ? AvailabilityZone.get(azUUID).getCode() : null;

      Map<String, String> config = entry.getValue();

      String namespace = config.get("KUBENAMESPACE");

      if (runHelmDelete || namespace != null) {
        // Delete the helm deployments.
        helmDeletes.addSubTask(
            createDestroyKubernetesTask(
                universe.getName(),
                universe.getUniverseDetails().nodePrefix,
                azName,
                config,
                KubernetesCommandExecutor.CommandType.HELM_DELETE,
                providerUUID,
                newNamingStyle,
                /*isReadOnlyCluster*/ true));
      }

      // Delete the PVCs created for this AZ.
      volumeDeletes.addSubTask(
          createDestroyKubernetesTask(
              universe.getName(),
              universe.getUniverseDetails().nodePrefix,
              azName,
              config,
              KubernetesCommandExecutor.CommandType.VOLUME_DELETE,
              providerUUID,
              newNamingStyle,
              /*isReadOnlyCluster*/ true));

      // Delete the namespaces of the deployments only if those were
      // created by us.
      // In case of new naming style the namespace can be shared with
      // the primary cluster, so it is handled after this loop.
      if (namespace == null && !newNamingStyle) {
        namespaceDeletes.addSubTask(
            createDestroyKubernetesTask(
                universe.getName(),
                universe.getUniverseDetails().nodePrefix,
                azName,
                config,
                KubernetesCommandExecutor.CommandType.NAMESPACE_DELETE,
                providerUUID,
                newNamingStyle,
                /*isReadOnlyCluster*/ true));
      }
    }

    if (newNamingStyle) {
      addUnusedNamespaceDeletes(
          namespaceDeletes,
          universe,
          azToConfig.values(),
          KubernetesUtil.getConfigPerAZ(
                  universe.getUniverseDetails().getPrimaryCluster().placementInfo)
              .values());
    }

    getRunnableTask().addSubTaskGroup(helmDeletes);
    getRunnableTask().addSubTaskGroup(volumeDeletes);
    getRunnableTask().addSubTaskGroup(namespaceDeletes);

    // Delete old PDB policy for the universe.
    if (newNamingStyle) {
      createPodDisruptionBudgetPolicyTask(true /* deletePDB */);
    }

    // Remove the cluster entry from the universe db entry.
    createDeleteClusterFromUniverseTask(params().clusterUUID)
        .setSubTaskGroupType(SubTaskGroupType.RemovingUnusedServers);
  }

  // TODO this method is present in DestroyKubernetesUniverse.java also
  // RFC: Should we consider creating a base class and move it there?
  protected KubernetesCommandExecutor createDestroyKubernetesTask(
      String universeName,
      String nodePrefix,
      String az,
      Map<String, String> config,
      KubernetesCommandExecutor.CommandType commandType,
      UUID providerUUID,
      boolean newNamingStyle,
      boolean isReadOnlyCluster) {
    KubernetesCommandExecutor.Params params = new KubernetesCommandExecutor.Params();
    params.commandType = commandType;
    params.providerUUID = providerUUID;
    params.isReadOnlyCluster = isReadOnlyCluster;
    params.azCode = az;
    params.isForceDelete = params().isForceDelete;
    params.helmReleaseName =
        KubernetesUtil.getHelmReleaseName(
            nodePrefix, universeName, az, isReadOnlyCluster, newNamingStyle);

    if (config != null) {
      params.config = config;
      // This assumes that the config is az config. It is true in this
      // particular case, all callers just pass az config.
      // params.namespace remains null if config is not passed.
      params.namespace =
          KubernetesUtil.getKubernetesNamespace(
              nodePrefix, az, config, newNamingStyle, isReadOnlyCluster);
    }
    params.setUniverseUUID(taskParams().getUniverseUUID());
    KubernetesCommandExecutor task = createTask(KubernetesCommandExecutor.class);
    task.initialize(params);
    return task;
  }
}
