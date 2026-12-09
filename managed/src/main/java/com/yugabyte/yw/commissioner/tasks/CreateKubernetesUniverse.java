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

import static play.mvc.Http.Status.*;

import com.google.common.cache.Cache;
import com.google.common.cache.CacheBuilder;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.ITask.Abortable;
import com.yugabyte.yw.commissioner.ITask.Retryable;
import com.yugabyte.yw.commissioner.UserTaskDetails.SubTaskGroupType;
import com.yugabyte.yw.commissioner.tasks.subtasks.InstallThirdPartySoftwareK8s;
import com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesCommandExecutor;
import com.yugabyte.yw.common.KubernetesManagerFactory;
import com.yugabyte.yw.common.KubernetesUtil;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.config.CustomerConfKeys;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.common.helm.HelmUtils;
import com.yugabyte.yw.common.operator.OperatorStatusUpdater;
import com.yugabyte.yw.common.operator.OperatorStatusUpdater.UniverseState;
import com.yugabyte.yw.common.operator.OperatorStatusUpdaterFactory;
import com.yugabyte.yw.common.pa.PerfAdvisorService;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.TaskType;
import java.io.IOException;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.TimeUnit;
import java.util.stream.Collectors;
import javax.inject.Inject;
import lombok.AllArgsConstructor;
import lombok.extern.slf4j.Slf4j;

@Slf4j
@Abortable
@Retryable
public class CreateKubernetesUniverse extends KubernetesTaskBase {

  // In-memory password store for ysqlPassword and ycqlPassword.
  private static final Cache<UUID, AuthPasswords> passwordStore =
      CacheBuilder.newBuilder().expireAfterAccess(2, TimeUnit.DAYS).maximumSize(1000).build();

  @AllArgsConstructor
  private static class AuthPasswords {
    public String ycqlPassword;
    public String ysqlPassword;
  }

  private final OperatorStatusUpdater kubernetesStatus;
  private final PerfAdvisorService perfAdvisorService;

  @Inject
  protected CreateKubernetesUniverse(
      BaseTaskDependencies baseTaskDependencies,
      KubernetesManagerFactory kubernetesManagerFactory,
      OperatorStatusUpdaterFactory operatorStatusUpdaterFactory,
      PerfAdvisorService perfAdvisorService) {
    super(baseTaskDependencies, kubernetesManagerFactory);
    this.kubernetesStatus = operatorStatusUpdaterFactory.create();
    this.perfAdvisorService = perfAdvisorService;
  }

  /**
   * Whether the chart, with its defaults for the DB version and the overrides of any of the
   * cluster's AZs, gives the tserver a readiness probe.
   */
  private boolean hasTserverReadinessProbe(Cluster cluster) {
    UserIntent primaryIntent = taskParams().getPrimaryCluster().userIntent;
    try {
      String chartValues =
          kubernetesManagerFactory
              .getManager()
              .helmShowValues(primaryIntent.ybSoftwareVersion, null /* config */);
      return KubernetesUtil.getFinalOverrides(
              cluster, primaryIntent.universeOverrides, primaryIntent.azOverrides)
          .values()
          .stream()
          .anyMatch(
              overrides -> {
                Map<String, Object> values = HelmUtils.convertYamlToMap(chartValues);
                HelmUtils.mergeYaml(values, overrides);
                return KubernetesUtil.isTserverReadinessProbeEnabled(values);
              });
    } catch (IOException | RuntimeException e) {
      // A chart that can't be shown counts as a probe: skipping helm's wait only adds the waits
      // create does itself, and the helm install subtask, which needs the same chart, reports the
      // problem. Universe or AZ overrides that don't parse fail planning later, as they did
      // before. The overrides can hold secrets, and a parse error quotes them, so only the
      // exception's class is logged.
      log.warn(
          "Could not tell whether the tserver readiness probe is on ({}); treating it as on",
          e.getClass().getSimpleName());
      return true;
    }
  }

  @Override
  public void run() {
    Throwable th = null;
    try {
      if (isFirstTry()) {
        // Verify the task params.
        verifyParams(UniverseOpType.CREATE);
        // Validate preview flags
        Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
        universe
            .getUniverseDetails()
            .clusters
            .forEach(
                cluster -> {
                  try {
                    String errMsg =
                        GFlagsUtil.checkPreviewGFlagsOnSpecificGFlags(
                            cluster.userIntent.specificGFlags,
                            gFlagsValidation,
                            cluster.userIntent.ybSoftwareVersion);
                    if (errMsg != null) {
                      throw new PlatformServiceException(BAD_REQUEST, errMsg);
                    }
                  } catch (IOException e) {
                    log.error(
                        "Error while checking preview flags on the cluster: {}", cluster.uuid, e);
                    throw new PlatformServiceException(
                        INTERNAL_SERVER_ERROR,
                        "Error while checking preview flags on cluster: " + cluster.uuid);
                  }
                });
        // Fail before any pods are created rather than leave the universe up but unregistered.
        perfAdvisorService.validateAutoRegistrationMemory(universe);
      }
      Cluster primaryCluster = taskParams().getPrimaryCluster();
      boolean cacheYCQLAuthPass =
          primaryCluster.userIntent.enableYCQL
              && primaryCluster.userIntent.enableYCQLAuth
              && !primaryCluster.userIntent.defaultYcqlPassword;
      boolean cacheYSQLAuthPass =
          primaryCluster.userIntent.enableYSQL
              && primaryCluster.userIntent.enableYSQLAuth
              && !primaryCluster.userIntent.defaultYsqlPassword;
      if (cacheYCQLAuthPass || cacheYSQLAuthPass) {
        if (isFirstTry()) {
          if (cacheYSQLAuthPass) {
            ysqlPassword = primaryCluster.userIntent.ysqlPassword;
          }
          if (cacheYCQLAuthPass) {
            ycqlPassword = primaryCluster.userIntent.ycqlPassword;
          }
          passwordStore.put(
              taskParams().getUniverseUUID(), new AuthPasswords(ycqlPassword, ysqlPassword));
        } else {
          log.debug("Reading password for {}", taskParams().getUniverseUUID());
          // Read from the in-memory store on retry.
          AuthPasswords passwords = passwordStore.getIfPresent(taskParams().getUniverseUUID());
          if (passwords == null) {
            throw new RuntimeException(
                "Auth passwords are not found. Platform might have restarted"
                    + " or task might have expired");
          }
          ycqlPassword = passwords.ycqlPassword;
          ysqlPassword = passwords.ysqlPassword;
        }
      }

      Universe universe =
          lockAndFreezeUniverseForUpdate(
              taskParams().expectedUniverseVersion,
              u -> setCommunicationPortsForNodes(true) /* Txn callback */);
      kubernetesStatus.startYBUniverseEventStatus(
          universe,
          taskParams().getKubernetesResourceDetails(),
          TaskType.CreateKubernetesUniverse.name(),
          getUserTaskUUID(),
          UniverseState.CREATING);

      // Set all the in-memory node names first.
      setNodeNames(universe);

      PlacementInfo pi = primaryCluster.getOverallPlacement();

      selectNumMastersAZ(pi);

      // Update the user intent.
      writeUserIntentToUniverse();

      Provider provider = Util.getSingleProvider(taskParams().getPrimaryCluster());

      KubernetesPlacement placement = new KubernetesPlacement(pi, /*isReadOnlyCluster*/ false);

      boolean newNamingStyle = taskParams().useNewHelmNamingStyle;

      String masterAddresses =
          KubernetesUtil.computeMasterAddresses(
              pi,
              placement.masters,
              taskParams().nodePrefix,
              universe.getName(),
              provider,
              taskParams().communicationPorts.masterRpcPort,
              newNamingStyle);

      boolean isMultiAz = PlacementInfoUtil.isMultiAZ(provider);

      // A tserver readiness probe can't pass before the placement is written, so helm must not
      // wait for Ready.
      List<Cluster> readClusters = taskParams().getReadOnlyClusters();
      boolean helmWaitForReady =
          !hasTserverReadinessProbe(primaryCluster)
              && readClusters.stream().noneMatch(this::hasTserverReadinessProbe);

      createPodsTask(
          universe.getName(),
          placement,
          masterAddresses,
          false, /*isReadOnlyCluster*/
          taskParams().isEnableYbc(),
          helmWaitForReady);

      createSingleKubernetesExecutorTask(
          universe.getName(),
          KubernetesCommandExecutor.CommandType.POD_INFO,
          pi,
          false); /*isReadOnlyCluster*/

      installThirdPartyPackagesTaskK8s(
          universe, InstallThirdPartySoftwareK8s.SoftwareUpgradeType.JWT_JWKS);
      Set<NodeDetails> tserversAdded =
          getPodsToAdd(placement, null, ServerType.TSERVER, isMultiAz, false).values().stream()
              .flatMap(nDSet -> nDSet.stream())
              .collect(Collectors.toSet());

      // Check if we need to create read cluster pods also.
      Set<NodeDetails> readOnlyTserversAdded = new HashSet<>();
      KubernetesPlacement readClusterPlacement = null;
      if (readClusters.size() > 1) {
        String msg = "Expected at most 1 read cluster but found " + readClusters.size();
        log.error(msg);
        throw new RuntimeException(msg);
      } else if (readClusters.size() == 1) {
        Cluster readCluster = readClusters.get(0);
        PlacementInfo readClusterPI = readCluster.getOverallPlacement();
        Provider readClusterProvider = Util.getSingleProvider(readCluster);
        CloudType readClusterProviderType = readClusterProvider.getCloudCode();
        if (readClusterProviderType != CloudType.kubernetes) {
          String msg =
              String.format(
                  "Read replica clusters provider type is expected to be kubernetes but found %s",
                  readClusterProviderType.name());
          log.error(msg);
          throw new IllegalArgumentException(msg);
        }

        readClusterPlacement = new KubernetesPlacement(readClusterPI, /*isReadOnlyCluster*/ true);
        // Skip choosing masters from read cluster.
        boolean isReadClusterMultiAz = PlacementInfoUtil.isMultiAZ(readClusterProvider);
        createPodsTask(
            universe.getName(),
            readClusterPlacement,
            masterAddresses,
            true,
            taskParams().isEnableYbc(),
            helmWaitForReady);
        createSingleKubernetesExecutorTask(
            universe.getName(),
            KubernetesCommandExecutor.CommandType.POD_INFO,
            readClusterPI,
            true);
        readOnlyTserversAdded =
            getPodsToAdd(readClusterPlacement, null, ServerType.TSERVER, isReadClusterMultiAz, true)
                .values()
                .stream()
                .flatMap(nDSet -> nDSet.stream())
                .collect(Collectors.toSet());
      }

      // WaitForServer builds its client once, so the cert must exist before it starts.
      createWaitForRpcClientCertTask(getUniverse());

      // Wait for new tablet servers to be responsive.
      Set<NodeDetails> allTserversAdded = new HashSet<>();
      allTserversAdded.addAll(tserversAdded);
      allTserversAdded.addAll(readOnlyTserversAdded);
      createWaitForServersTasks(allTserversAdded, ServerType.TSERVER)
          .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);

      // Install YBC on the pods
      String stableYbcVersion = confGetter.getGlobalConf(GlobalConfKeys.ybcStableVersion);
      if (taskParams().isEnableYbc()) {
        if (!universe.getUniverseDetails().getPrimaryCluster().userIntent.isUseYbdbInbuiltYbc()) {
          installYbcOnThePods(
              tserversAdded,
              false,
              stableYbcVersion,
              taskParams().getPrimaryCluster().userIntent.ybcFlags);
          if (readClusters.size() == 1) {
            installYbcOnThePods(
                readOnlyTserversAdded,
                true,
                stableYbcVersion,
                taskParams().getReadOnlyClusters().get(0).userIntent.ybcFlags);
          }
        } else {
          log.debug("Skipping configure YBC as 'useYBDBInbuiltYbc' is enabled");
        }
        createWaitForYbcServerTask(allTserversAdded);
        createUpdateYbcTask(stableYbcVersion)
            .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
      }

      // Params for master_join_existing_universe gflag update
      Runnable nonRestartMasterGflagUpgrade = null;
      if (KubernetesUtil.isNonRestartGflagsUpgradeSupported(
          primaryCluster.userIntent.ybSoftwareVersion)) {
        KubernetesUpgradeCommonParams gflagsParams =
            new KubernetesUpgradeCommonParams(universe, primaryCluster, confGetter);
        nonRestartMasterGflagUpgrade =
            () ->
                upgradePodsNonRestart(
                    universe.getName(),
                    // Use generated placement since gflagsParams placement will not have masters
                    // populated.
                    placement,
                    masterAddresses,
                    ServerType.MASTER,
                    gflagsParams.getYbSoftwareVersion(),
                    gflagsParams.getUniverseOverrides(),
                    gflagsParams.getAzOverrides(),
                    gflagsParams.isNewNamingStyle(),
                    false /* isReadOnlyCluster */,
                    // Use taskParams here since updated universe details are not available
                    // during subtasks creation.
                    taskParams().isEnableYbc(),
                    stableYbcVersion,
                    helmWaitForReady);
      }

      createRecordNodeExporterTlsTask(primaryCluster.userIntent.ybSoftwareVersion);

      createConfigureUniverseTasks(
          primaryCluster,
          null /* masterNodes */,
          allTserversAdded /* newTservers */,
          nonRestartMasterGflagUpgrade);

      if (!helmWaitForReady) {
        createWaitForReadyReleasesTask(
            universe.getName(), placement, false /* isReadOnlyCluster */);
        if (readClusterPlacement != null) {
          createWaitForReadyReleasesTask(
              universe.getName(), readClusterPlacement, true /* isReadOnlyCluster */);
        }
      }

      if (confGetter.getConfForScope(
          Customer.get(universe.getCustomerId()), CustomerConfKeys.paAutoRegistrationEnabled)) {
        createRegisterUniverseWithPaCollectorTask(universe.getUniverseUUID())
            .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
      }

      // Marks the update of this universe as a success only if all the tasks before it succeeded.
      // This also flips universeDetails.creationSucceeded to true (see UniverseUpdateSucceeded)
      // which is what gates health checks and alert definition creation for this universe.
      createMarkUniverseUpdateSuccessTasks()
          .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
      // Alert definitions are created only after the universe is fully up and marked as
      // successfully created. See the equivalent block in CreateUniverse for the rationale.
      createUnivCreateAlertDefinitionsTask()
          .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
      // Run all the tasks.
      getRunnableTask().runSubTasks();
    } catch (Throwable t) {
      log.error("Error executing task {}, error='{}'", getName(), t.getMessage(), t);
      th = t;
      throw t;
    } finally {
      kubernetesStatus.updateYBUniverseStatus(
          getUniverse(),
          taskParams().getKubernetesResourceDetails(),
          TaskType.CreateKubernetesUniverse.name(),
          getUserTaskUUID(),
          (th != null) ? UniverseState.ERROR_CREATING : UniverseState.READY,
          th);
      unlockUniverseForUpdate();
    }
    log.info("Finished {} task.", getName());
  }
}
