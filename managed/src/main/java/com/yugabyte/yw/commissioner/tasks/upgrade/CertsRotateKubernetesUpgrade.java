// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.upgrade;

import static play.mvc.Http.Status.BAD_REQUEST;

import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.ITask.Abortable;
import com.yugabyte.yw.commissioner.ITask.Retryable;
import com.yugabyte.yw.commissioner.ITask.SupportsRunOnlyPrechecks;
import com.yugabyte.yw.commissioner.KubernetesUpgradeTaskBase;
import com.yugabyte.yw.commissioner.UpgradeTaskBase.MastersAndTservers;
import com.yugabyte.yw.commissioner.UpgradeTaskBase.UpgradeContext;
import com.yugabyte.yw.commissioner.UserTaskDetails.SubTaskGroupType;
import com.yugabyte.yw.commissioner.tasks.subtasks.CertReloadTaskCreator;
import com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesCommandExecutor.CommandType;
import com.yugabyte.yw.commissioner.tasks.subtasks.UniverseUpdateRootCert.UpdateRootCertAction;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.certmgmt.CertificateHelper;
import com.yugabyte.yw.common.certmgmt.RpcClientCert;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.common.operator.OperatorStatusUpdaterFactory;
import com.yugabyte.yw.forms.CertsRotateParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ClusterType;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UpgradeTaskParams.UpgradeOption;
import com.yugabyte.yw.models.CertificateInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.XClusterConfig;
import com.yugabyte.yw.models.helpers.NodeDetails;
import java.util.Collections;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.stream.Collectors;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;

@Slf4j
@Abortable
@Retryable
public class CertsRotateKubernetesUpgrade extends KubernetesUpgradeTaskBase
    implements SupportsRunOnlyPrechecks {

  @Inject
  protected CertsRotateKubernetesUpgrade(
      BaseTaskDependencies baseTaskDependencies,
      OperatorStatusUpdaterFactory operatorStatusUpdaterFactory) {
    super(baseTaskDependencies, operatorStatusUpdaterFactory);
  }

  @Override
  protected CertsRotateParams taskParams() {
    return (CertsRotateParams) taskParams;
  }

  @Override
  public SubTaskGroupType getTaskSubGroupType() {
    return SubTaskGroupType.RotatingCert;
  }

  @Override
  protected void createPrecheckTasks(Universe universe) {
    super.createPrecheckTasks(universe);
    if (taskParams().rootCARotationType == null
        || taskParams().rootCARotationType == CertsRotateParams.CertRotationType.None) {
      throw new RuntimeException("RootCA rotation type is not set");
    }
    if (taskParams().rootCARotationType == CertsRotateParams.CertRotationType.RootCert) {
      checkXClusterPeersCanTakeRootCert(universe);
    }
    // Steps 1 to 2a present the current root CA's client cert. If YBA has none, its issuer
    // already signs with another CA, and every server would refuse YBA. A retry after Reset is
    // already on the new CA and waits for its cert instead.
    if (taskParams().rootCARotationType == CertsRotateParams.CertRotationType.RootCert
        && RpcClientCert.isClientCertRequired(universe)) {
      try {
        getInstanceOf(RpcClientCert.class).load(universe);
      } catch (RuntimeException e) {
        boolean afterReset = isOnRequestedRootCA(universe);
        throw new PlatformServiceException(
            BAD_REQUEST,
            "YugabyteDB Anywhere has no client certificate issued by the universe's current root"
                + " CA, which its servers require ("
                + GFlagsUtil.USE_CLIENT_CERTIFICATES
                + "): "
                + e.getMessage()
                + (afterReset
                    ? ". Wait for cert-manager to reissue the universe's certificates from the new"
                        + " root CA, or fix its issuer, then retry the rotation."
                    : ". Point the cert-manager issuer back at the current root CA, wait for"
                        + " cert-manager to reissue the universe's certificates, then move the"
                        + " issuer to the new CA and retry the rotation."));
      }
    }
    if (CertificateHelper.checkNode2NodeCertsExpiry(getUniverse())) {
      if (taskParams().upgradeOption != UpgradeOption.NON_ROLLING_UPGRADE) {
        throw new RuntimeException(
            "Node-to-node certificates are expired, only non-rolling upgrade is supported");
      }
    } else {
      addBasicPrecheckTasks();
    }
  }

  @Override
  public void run() {
    runUpgrade(
        () -> {
          taskParams().verifyParams(getUniverse(), isFirstTry());
          Universe universe = getUniverse();

          if (taskParams().rootCARotationType == CertsRotateParams.CertRotationType.RootCert) {
            createRootCertRotationTask(universe);
          } else if (taskParams().rootCARotationType
              == CertsRotateParams.CertRotationType.ServerCert) {
            createServerCertRotationTask(universe);
          } else {
            throw new RuntimeException("Invalid rootCA rotation type");
          }
          // The node_exporter sidecar's scrape scheme follows the TLS the restarted pods render.
          // Only these paths restart the pods on the re-rendered template: a rolling server-cert
          // rotation deletes them onto the old revision, and a non-restart one restarts none.
          if (taskParams().upgradeOption == UpgradeOption.NON_ROLLING_UPGRADE
              || (taskParams().upgradeOption == UpgradeOption.ROLLING_UPGRADE
                  && taskParams().rootCARotationType
                      == CertsRotateParams.CertRotationType.RootCert)) {
            createSwamperTargetUpdateTask(false /* removeFile */);
          }
        });
  }

  private boolean isOnRequestedRootCA(Universe universe) {
    return taskParams().rootCA != null
        && taskParams().rootCA.equals(universe.getUniverseDetails().rootCA);
  }

  // A retry after MultiCert must reuse the universe's bundle, not copy it: MultiCertReverse gives
  // only that record the new CA's key, and Reset deletes only that record.
  private UUID getOrCreateTemporaryRootCA(Universe universe) {
    UUID currentRootCA = universe.getUniverseDetails().rootCA;
    CertificateInfo current = currentRootCA == null ? null : CertificateInfo.get(currentRootCA);
    if (current != null && CertificateInfo.isTemporary(current)) {
      return currentRootCA;
    }
    return CertificateHelper.getTemporaryRootCAUUID(universe);
  }

  private void createRootCertRotationTask(Universe universe) {
    // xCluster peers verify this universe's servers against their own copy of its root CA.
    Map<UUID, List<XClusterConfig>> xClusterPeers = lockXClusterPeersHoldingRootCert(universe);

    // A retry after Reset is already on the requested CA, we can skip steps 1 to 3
    if (!isOnRequestedRootCA(universe)) {
      // Step 1: Create temporary multi-cert with old cert first, new cert later
      // This ensures node certs are still generated with old rootCA
      UUID temporaryRootCAUUID = getOrCreateTemporaryRootCA(universe);
      createUniverseUpdateRootCertTask(UpdateRootCertAction.MultiCert, temporaryRootCAUUID);

      // The universe's root CA is now the old and new CAs together. Peers must trust both before
      // step 2a, which brings up servers with certs of the new CA while the rest still use the old.
      createTransferRootCertToXClusterPeersTasks(universe, xClusterPeers, getTaskSubGroupType());

      // Step 1a: Update pods with temporary multi-cert
      createRotateCertTask(universe, temporaryRootCAUUID, true /* useExistingServerCert */);

      // Step 2: Reverse the cert order - new cert first, old cert later
      // This ensures node certs are generated with new rootCA and not old rootCA
      createUniverseUpdateRootCertTask(
          UpdateRootCertAction.MultiCertReverse, null /* temporaryRootCAUUID */);

      // Step 2a: Update pods with reversed multi-cert
      createRotateCertTask(universe, temporaryRootCAUUID);

      // Step 3: Reset to use only the new rootCA
      createUniverseUpdateRootCertTask(UpdateRootCertAction.Reset, null /* temporaryRootCAUUID */);
    }

    // YBA presents the new CA's client cert from here on; step 3a's pods stop trusting the old one.
    createWaitForRpcClientCertTask(universe);

    // Step 3a: Update pods with final new rootCA
    createRotateCertTask(universe, taskParams().rootCA);

    // Update TLS parameters in the universe
    createUniverseSetTlsParamsTask(getTaskSubGroupType());

    // Peers drop the old CA.
    createTransferRootCertToXClusterPeersTasks(universe, xClusterPeers, getTaskSubGroupType());
  }

  private void createServerCertRotationTask(Universe universe) {
    createRotateCertTask(universe, taskParams().rootCA);

    // Update TLS parameters in the universe
    createUniverseSetTlsParamsTask(getTaskSubGroupType());
  }

  private void createRotateCertTask(Universe universe, UUID rootCAUUID) {
    createRotateCertTask(universe, rootCAUUID, false);
  }

  private void createRotateCertTask(
      Universe universe, UUID rootCAUUID, boolean useExistingServerCert) {
    UserIntent userIntent = universe.getUniverseDetails().getPrimaryCluster().userIntent;
    String stableYbcVersion = confGetter.getGlobalConf(GlobalConfKeys.ybcStableVersion);
    UpgradeContext upgradeContext = getUpgradeContext(rootCAUUID, useExistingServerCert);
    if (taskParams().upgradeOption == UpgradeOption.NON_RESTART_UPGRADE) {
      createNonRestartUpgradeTask(universe, upgradeContext);
      createKubernetesCertHotReloadTask(universe, getUserTaskUUID());
    } else if (taskParams().upgradeOption == UpgradeOption.ROLLING_UPGRADE) {
      // Update the certs
      CommandType rollCommandType = CommandType.HELM_UPGRADE;
      if (taskParams().rootCARotationType == CertsRotateParams.CertRotationType.ServerCert) {
        // The root CA is unchanged, so the pod template is too and a HELM_UPGRADE roll would
        // restart nothing. Re-render the cert secrets without a restart, then delete the pods in
        // rolling order. Root CA rotation must stay on HELM_UPGRADE: it is the only path that
        // honors useExistingServerCert.
        createNonRestartUpgradeTask(universe, upgradeContext);
        rollCommandType = CommandType.POD_DELETE;
      }
      createUpgradeTask(
          getUniverse(),
          userIntent.ybSoftwareVersion,
          true /* upgradeMasters */,
          true /* upgradeTservers */,
          rollCommandType,
          getUniverse().isYbcEnabled(),
          stableYbcVersion,
          upgradeContext);
    } else {
      createNonRollingUpgradeTask(
          universe,
          userIntent.ybSoftwareVersion,
          true /* upgradeMasters */,
          true /* upgradeTservers */,
          getUniverse().isYbcEnabled(),
          stableYbcVersion,
          upgradeContext);
    }
  }

  private void createKubernetesCertHotReloadTask(Universe universe, UUID userTaskUuid) {
    MastersAndTservers nodes = getNodesToBeRestarted();
    log.info(
        "Creating Kubernetes cert reload task for {} master nodes and {} tserver nodes",
        nodes.mastersList.size(),
        nodes.tserversList.size());

    CertReloadTaskCreator taskCreator =
        new CertReloadTaskCreator(
            universe.getUniverseUUID(),
            userTaskUuid,
            getRunnableTask(),
            getTaskExecutor(),
            nodes.mastersList);

    // Execute the cert reload tasks for both masters and tservers
    taskCreator.run(nodes.mastersList, Collections.singleton(ServerType.MASTER));
    taskCreator.run(nodes.tserversList, Collections.singleton(ServerType.TSERVER));

    // Handle YBC if enabled
    if (universe.isYbcEnabled()) {
      String stableYbcVersion = confGetter.getGlobalConf(GlobalConfKeys.ybcStableVersion);
      for (UniverseDefinitionTaskParams.Cluster cluster : universe.getUniverseDetails().clusters) {
        Set<NodeDetails> tservers =
            universe.getTserversInCluster(cluster.uuid).stream().collect(Collectors.toSet());
        if (!universe.getUniverseDetails().getPrimaryCluster().userIntent.isUseYbdbInbuiltYbc()) {
          installYbcOnThePods(
              tservers,
              cluster.clusterType.equals(ClusterType.ASYNC),
              stableYbcVersion,
              universe.getUniverseDetails().getPrimaryCluster().userIntent.ybcFlags);
          performYbcAction(tservers, false, "stop");
        }
        createWaitForYbcServerTask(tservers);
      }
    }
  }

  private UpgradeContext getUpgradeContext(UUID rootCAUUID) {
    return UpgradeContext.builder().rootCAUUID(rootCAUUID).build();
  }

  private UpgradeContext getUpgradeContext(UUID rootCAUUID, boolean useExistingServerCert) {
    return UpgradeContext.builder()
        .rootCAUUID(rootCAUUID)
        .useExistingServerCert(useExistingServerCert)
        .build();
  }
}
