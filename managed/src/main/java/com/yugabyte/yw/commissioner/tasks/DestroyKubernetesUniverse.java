/*
 * Copyright 2019 YugabyteDB, Inc. and Contributors
 *
 * Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
 * may not use this file except in compliance with the License. You
 * may obtain a copy of the License at
 *
 *     https://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt
 */

package com.yugabyte.yw.commissioner.tasks;

import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.ITask.Abortable;
import com.yugabyte.yw.commissioner.ITask.Retryable;
import com.yugabyte.yw.commissioner.TaskExecutor.SubTaskGroup;
import com.yugabyte.yw.commissioner.UserTaskDetails;
import com.yugabyte.yw.commissioner.UserTaskDetails.SubTaskGroupType;
import com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesCommandExecutor;
import com.yugabyte.yw.common.KubernetesUtil;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.ScheduleUtil;
import com.yugabyte.yw.common.SupportBundleUtil;
import com.yugabyte.yw.common.UniverseInProgressException;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.XClusterUniverseService;
import com.yugabyte.yw.common.operator.OperatorStatusUpdater;
import com.yugabyte.yw.common.operator.OperatorStatusUpdater.UniverseState;
import com.yugabyte.yw.common.operator.OperatorStatusUpdaterFactory;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ClusterType;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.Backup;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.CommonUtils;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.TaskType;
import java.io.IOException;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Map.Entry;
import java.util.Set;
import java.util.UUID;
import java.util.stream.Collectors;
import java.util.stream.Stream;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.lang3.StringUtils;

@Slf4j
@Abortable
@Retryable
public class DestroyKubernetesUniverse extends DestroyUniverse {

  private final XClusterUniverseService xClusterUniverseService;
  private final OperatorStatusUpdater kubernetesStatus;
  private final SupportBundleUtil supportBundleUtil;

  @Inject
  public DestroyKubernetesUniverse(
      BaseTaskDependencies baseTaskDependencies,
      XClusterUniverseService xClusterUniverseService,
      SupportBundleUtil supportBundleUtil,
      OperatorStatusUpdaterFactory operatorStatusUpdaterFactory) {
    super(baseTaskDependencies, xClusterUniverseService, supportBundleUtil);
    this.xClusterUniverseService = xClusterUniverseService;
    this.kubernetesStatus = operatorStatusUpdaterFactory.create();
    this.supportBundleUtil = supportBundleUtil;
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
  public void run() {
    Universe universe = lockAndFreezeUniverseForUpdate(-1, null /* Txn callback */);
    try {
      kubernetesStatus.startYBUniverseEventStatus(
          universe,
          params().getKubernetesResourceDetails(),
          TaskType.DestroyKubernetesUniverse.name(),
          getUserTaskUUID(),
          UniverseState.DELETING);
      // Delete xCluster configs involving this universe and put the locked universes to
      // lockedUniversesUuidList.
      createDeleteXClusterConfigSubtasksAndLockOtherUniverses();

      Set<Universe> xClusterConnectedUniverseSet = new HashSet<>();
      xClusterConnectedUniverseSet.add(universe);
      lockedXClusterUniversesUuidSet.forEach(
          uuid -> {
            xClusterConnectedUniverseSet.add(Universe.getOrBadRequest(uuid));
          });

      if (xClusterConnectedUniverseSet.stream()
          .anyMatch(
              univ ->
                  CommonUtils.isReleaseBefore(
                      Util.YBDB_ROLLBACK_DB_VERSION,
                      univ.getUniverseDetails()
                          .getPrimaryCluster()
                          .userIntent
                          .ybSoftwareVersion))) {

        // Promote auto flags on all universes which were blocked due to the xCluster config.
        // No need to pass excludeXClusterConfigSet as they are updated with status DeletedUniverse.
        createPromoteAutoFlagsAndLockOtherUniversesForUniverseSet(
            lockedXClusterUniversesUuidSet,
            Stream.of(universe.getUniverseUUID()).collect(Collectors.toSet()),
            xClusterUniverseService,
            new HashSet<>() /* excludeXClusterConfigSet */,
            params().isForceDelete);
      }

      if (params().isDeleteBackups) {
        List<Backup> backupList =
            Backup.fetchBackupToDeleteByUniverseUUID(
                params().customerUUID, universe.getUniverseUUID());
        createDeleteBackupYbTasks(backupList, params().customerUUID)
            .setSubTaskGroupType(SubTaskGroupType.DeletingBackup);
      }

      // No-op unless the universe is registered with a PA Collector.
      createUnregisterUniverseFromPaCollectorTask(universe.getUniverseUUID())
          .setSubTaskGroupType(SubTaskGroupType.RemovingUnusedServers);

      if (universe.getUniverseDetails().useNewHelmNamingStyle) {
        createPodDisruptionBudgetPolicyTask(true /* deletePDB */)
            .setSubTaskGroupType(SubTaskGroupType.RemovingPodDisruptionBudgetPolicy);
      }

      // cleanup the supportBundles if any
      deleteSupportBundle(universe.getUniverseUUID());

      // Delete all schedules.
      ScheduleUtil.deleteAllSchedulesForUnivere(universe);

      preTaskActions();

      Map<String, String> universeConfig = universe.getConfig();
      // True for all the new and v2 to v3 migrated universes
      // i.e. everything which is using 2.1.8+.
      boolean runHelmDelete = universeConfig.containsKey(Universe.HELM2_LEGACY);

      // Cleanup the kms_history table
      createDestroyEncryptionAtRestTask()
          .setSubTaskGroupType(UserTaskDetails.SubTaskGroupType.RemovingUnusedServers);

      SubTaskGroup namespacedServicesDelete =
          createSubTaskGroup(
              KubernetesCommandExecutor.CommandType.NAMESPACED_SVC_DELETE.getSubTaskGroupName(),
              UserTaskDetails.SubTaskGroupType.RemovingUnusedServers);

      // Try to unify this with the edit remove pods/deployments flow. Currently delete is
      // tied down to a different base class which makes params porting not straight-forward.
      SubTaskGroup helmDeletes =
          createSubTaskGroup(
              KubernetesCommandExecutor.CommandType.HELM_DELETE.getSubTaskGroupName());
      helmDeletes.setSubTaskGroupType(UserTaskDetails.SubTaskGroupType.RemovingUnusedServers);

      SubTaskGroup volumeDeletes =
          createSubTaskGroup(
              KubernetesCommandExecutor.CommandType.VOLUME_DELETE.getSubTaskGroupName());
      volumeDeletes.setSubTaskGroupType(UserTaskDetails.SubTaskGroupType.RemovingUnusedServers);

      // Storage left in namespaces the provider sets, by releases no longer in the placement.
      SubTaskGroup providerNamespaceVolumeDeletes = createProviderNamespaceVolumeDeletes(universe);

      SubTaskGroup namespaceDeletes =
          createSubTaskGroup(
              KubernetesCommandExecutor.CommandType.NAMESPACE_DELETE.getSubTaskGroupName());
      namespaceDeletes.setSubTaskGroupType(UserTaskDetails.SubTaskGroupType.RemovingUnusedServers);

      for (UniverseDefinitionTaskParams.Cluster cluster : universe.getUniverseDetails().clusters) {
        UniverseDefinitionTaskParams.UserIntent userIntent = cluster.userIntent;

        PlacementInfo pi = cluster.placementInfo;

        Provider provider = Util.getSingleProvider(cluster);

        Map<UUID, Map<String, String>> azToConfig = KubernetesUtil.getConfigPerAZ(pi);
        boolean isMultiAz = PlacementInfoUtil.isMultiAZ(provider);

        Set<UUID> namespaceServiceOwners;
        try {
          namespaceServiceOwners =
              KubernetesUtil.getNSScopedServiceOwners(
                  universe.getUniverseDetails(), universe.getConfig(), cluster.clusterType);
        } catch (IOException e) {
          throw new RuntimeException("Parsing overrides failed!", e.getCause());
        }

        for (Entry<UUID, Map<String, String>> entry : azToConfig.entrySet()) {
          UUID azUUID = entry.getKey();
          String azName = isMultiAz ? AvailabilityZone.getOrBadRequest(azUUID).getCode() : null;

          Map<String, String> config = entry.getValue();

          if (namespaceServiceOwners.contains(azUUID)) {
            namespacedServicesDelete.addSubTask(
                createDeleteKubernetesNamespacedServiceTask(
                    universe.getName(),
                    config,
                    universe.getUniverseDetails().nodePrefix,
                    azName,
                    null /* serviceNames */));
          }

          String namespace = config.get("KUBENAMESPACE");

          if (runHelmDelete || namespace != null) {
            // Delete the helm deployments.
            helmDeletes.addSubTask(
                createDestroyKubernetesTask(
                    universe.getUniverseDetails().nodePrefix,
                    universe.getName(),
                    universe.getUniverseDetails().useNewHelmNamingStyle,
                    azName,
                    config,
                    KubernetesCommandExecutor.CommandType.HELM_DELETE,
                    provider.getUuid(),
                    cluster.clusterType == ClusterType.ASYNC));
          }

          // Delete the PVCs created for this AZ.
          volumeDeletes.addSubTask(
              createDestroyKubernetesTask(
                  universe.getUniverseDetails().nodePrefix,
                  universe.getName(),
                  universe.getUniverseDetails().useNewHelmNamingStyle,
                  azName,
                  config,
                  KubernetesCommandExecutor.CommandType.VOLUME_DELETE,
                  provider.getUuid(),
                  cluster.clusterType == ClusterType.ASYNC));

          // TODO(bhavin192): delete the pull secret as well? As of now,
          // we depend on the fact that, deleting the namespace will
          // delete the pull secret. That won't be the case with
          // providers which have KUBENAMESPACE paramter in the AZ
          // config. How to find the pull secret name? Should we delete
          // it when we have multiple releases in one namespace?. It is
          // possible that same provider is creating multiple releases
          // in one namespace. Tracked here:
          // https://github.com/yugabyte/yugabyte-db/issues/7012

          // Delete the namespaces of the deployments only if those were
          // created by us.
          if (namespace == null) {
            namespaceDeletes.addSubTask(
                createDestroyKubernetesTask(
                    universe.getUniverseDetails().nodePrefix,
                    universe.getName(),
                    universe.getUniverseDetails().useNewHelmNamingStyle,
                    azName,
                    config,
                    KubernetesCommandExecutor.CommandType.NAMESPACE_DELETE,
                    provider.getUuid(),
                    cluster.clusterType == ClusterType.ASYNC));
          }
        }
      }

      if (universe.getUniverseDetails().useNewHelmNamingStyle) {
        // Namespaces left in K8s clusters that earlier edits removed the universe from.
        List<Map<String, String>> placementConfigs = new ArrayList<>();
        List<Map<String, String>> otherZoneConfigs = new ArrayList<>();
        for (UniverseDefinitionTaskParams.Cluster cluster :
            universe.getUniverseDetails().clusters) {
          Map<UUID, Map<String, String>> azToConfig =
              KubernetesUtil.getConfigPerAZ(cluster.placementInfo);
          placementConfigs.addAll(azToConfig.values());
          KubernetesUtil.getConfigPerProviderZone(Util.getSingleProvider(cluster))
              .forEach(
                  (azUUID, config) -> {
                    if (!azToConfig.containsKey(azUUID)) {
                      otherZoneConfigs.add(config);
                    }
                  });
        }
        addUnusedNamespaceDeletes(namespaceDeletes, universe, otherZoneConfigs, placementConfigs);
      }

      getRunnableTask().addSubTaskGroup(namespacedServicesDelete);
      getRunnableTask().addSubTaskGroup(helmDeletes);
      getRunnableTask().addSubTaskGroup(volumeDeletes);
      getRunnableTask().addSubTaskGroup(providerNamespaceVolumeDeletes);
      getRunnableTask().addSubTaskGroup(namespaceDeletes);

      // Create tasks to remove the universe entry from the Universe table.
      createRemoveUniverseEntryTask()
          .setSubTaskGroupType(UserTaskDetails.SubTaskGroupType.RemovingUnusedServers);

      // Update the swamper target file.
      createSwamperTargetUpdateTask(true /* removeFile */);

      // Run all the tasks.
      getRunnableTask().runSubTasks();
      // TODO Temporary fix to get the current changes pass.
      // Retry may fail because the universe record is already deleted.
      kubernetesStatus.updateYBUniverseStatus(
          universe,
          params().getKubernetesResourceDetails(),
          TaskType.DestroyKubernetesUniverse.name(),
          getUserTaskUUID(),
          UniverseState.DELETING,
          null);
    } catch (Throwable t) {
      if (universe != null) {
        try {
          kubernetesStatus.updateYBUniverseStatus(
              universe,
              params().getKubernetesResourceDetails(),
              TaskType.DestroyKubernetesUniverse.name(),
              getUserTaskUUID(),
              UniverseState.DELETING,
              t);
        } finally {
          // If for any reason destroy fails we would just unlock the universe for update
          try {
            unlockUniverseForUpdate();
          } catch (Throwable t1) {
            // Ignore the error
          }
        }
      }
      log.error("Error executing task {} with error='{}'.", getName(), t.getMessage(), t);
      throw t;
    } finally {
      unlockXClusterUniverses(lockedXClusterUniversesUuidSet, params().isForceDelete);
    }
    log.info("Finished {} task.", getName());
  }

  /**
   * Creates one VOLUME_DELETE per namespace that the universe's providers set on zones outside the
   * placement, covering the releases this universe could have had in those zones. Zones in the
   * placement are deleted by the regular VOLUME_DELETE, and zones without a set namespace by the
   * namespace delete.
   */
  private SubTaskGroup createProviderNamespaceVolumeDeletes(Universe universe) {
    SubTaskGroup subTaskGroup =
        createSubTaskGroup(
            KubernetesCommandExecutor.CommandType.VOLUME_DELETE.getSubTaskGroupName(),
            UserTaskDetails.SubTaskGroupType.RemovingUnusedServers);
    UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
    Map<List<String>, KubernetesCommandExecutor.Params> paramsByNamespace = new LinkedHashMap<>();
    for (UniverseDefinitionTaskParams.Cluster cluster : universeDetails.clusters) {
      Provider provider = Util.getSingleProvider(cluster);
      boolean isMultiAz = PlacementInfoUtil.isMultiAZ(provider);
      boolean isReadOnlyCluster = cluster.clusterType == ClusterType.ASYNC;
      Set<UUID> placementAZs = KubernetesUtil.getConfigPerAZ(cluster.placementInfo).keySet();
      for (Entry<UUID, Map<String, String>> entry :
          KubernetesUtil.getConfigPerProviderZone(provider).entrySet()) {
        Map<String, String> config = entry.getValue();
        String namespace = config.get("KUBENAMESPACE");
        if (placementAZs.contains(entry.getKey()) || StringUtils.isBlank(namespace)) {
          continue;
        }
        String azName =
            isMultiAz ? AvailabilityZone.getOrBadRequest(entry.getKey()).getCode() : null;
        KubernetesCommandExecutor.Params params =
            paramsByNamespace.computeIfAbsent(
                List.of(config.get("KUBECONFIG"), namespace),
                k -> {
                  KubernetesCommandExecutor.Params p = new KubernetesCommandExecutor.Params();
                  p.commandType = KubernetesCommandExecutor.CommandType.VOLUME_DELETE;
                  p.providerUUID = provider.getUuid();
                  p.universeName = universe.getName();
                  p.config = config;
                  p.namespace = namespace;
                  p.helmReleaseNames = new LinkedHashSet<>();
                  p.isForceDelete = params().isForceDelete;
                  p.setUniverseUUID(universe.getUniverseUUID());
                  return p;
                });
        params.helmReleaseNames.add(
            KubernetesUtil.getHelmReleaseName(
                universeDetails.nodePrefix,
                universe.getName(),
                azName,
                isReadOnlyCluster,
                universeDetails.useNewHelmNamingStyle));
      }
    }
    for (KubernetesCommandExecutor.Params params : paramsByNamespace.values()) {
      KubernetesCommandExecutor task = createTask(KubernetesCommandExecutor.class);
      task.initialize(params);
      subTaskGroup.addSubTask(task);
    }
    return subTaskGroup;
  }

  protected KubernetesCommandExecutor createDestroyKubernetesTask(
      String nodePrefix,
      String universeName,
      boolean newNamingStyle,
      String az,
      Map<String, String> config,
      KubernetesCommandExecutor.CommandType commandType,
      UUID providerUUID,
      boolean isReadOnlyCluster) {
    KubernetesCommandExecutor.Params params = new KubernetesCommandExecutor.Params();
    params.commandType = commandType;
    params.providerUUID = providerUUID;
    params.isReadOnlyCluster = isReadOnlyCluster;
    params.universeName = universeName;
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
    params.setUniverseUUID(params().getUniverseUUID());
    KubernetesCommandExecutor task = createTask(KubernetesCommandExecutor.class);
    task.initialize(params);
    return task;
  }
}
