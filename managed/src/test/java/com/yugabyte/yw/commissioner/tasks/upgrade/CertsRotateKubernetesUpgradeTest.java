// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.upgrade;

import static com.yugabyte.yw.common.TestHelper.createTempFile;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyList;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.Mockito.doAnswer;
import static org.mockito.Mockito.when;

import com.fasterxml.jackson.databind.JsonNode;
import com.google.common.collect.ImmutableMap;
import com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesCommandExecutor.CommandType;
import com.yugabyte.yw.commissioner.tasks.subtasks.TransferXClusterCerts;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.NodeUniverseContext;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.certmgmt.CertConfigType;
import com.yugabyte.yw.forms.CertsRotateParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UpgradeTaskParams.UpgradeOption;
import com.yugabyte.yw.models.CertificateInfo;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.TaskInfo.State;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.XClusterConfig;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.TaskType;
import java.io.File;
import java.nio.charset.StandardCharsets;
import java.util.Date;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Optional;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.CopyOnWriteArrayList;
import java.util.function.Consumer;
import java.util.function.ToIntFunction;
import java.util.stream.Collectors;
import javax.annotation.Nullable;
import org.apache.commons.io.FileUtils;
import org.junit.After;
import org.junit.Before;
import org.junit.Test;
import play.libs.Json;

public class CertsRotateKubernetesUpgradeTest extends KubernetesUpgradeTaskTest {

  private static final String OLD_CA = "old root CA\n";
  private static final String NEW_CA = "new root CA\n";
  // Where YBA puts certs_for_cdc_dir on the peer's VM provider.
  private static final String PEER_CERTS_DIR = "/home/yugabyte/yugabyte-tls-producer";

  private UUID oldRootCA;
  private UUID newRootCA;
  private Universe peer;
  // Contents of the files uploaded to the peer's nodes, in upload order. A subtask group uploads
  // to all nodes in parallel.
  private final List<String> uploadedToPeer = new CopyOnWriteArrayList<>();

  @Before
  public void setUp() {
    super.setUp();
    setFollowerLagMock();
    setUnderReplicatedTabletsMock();
    when(mockOperatorStatusUpdaterFactory.create()).thenReturn(mockOperatorStatusUpdater);
    factory.globalRuntimeConf().setValue("yb.checks.leaderless_tablets.enabled", "false");
    when(mockConfig.getBoolean(TransferXClusterCerts.K8S_TLS_SUPPORT_CONFIG_KEY)).thenReturn(true);
    when(mockNodeUniverseManager.runCommand(any(NodeUniverseContext.class), anyList()))
        .thenReturn(ShellResponse.create(0, ""));
    setupUniverseSingleAZ(false /* setMasters */, true /* mockGetLeaderMaster */);
    // The contents differ so that MultiCert builds a bundle of the two.
    oldRootCA = createRootCA("old", OLD_CA);
    newRootCA = createRootCA("new", NEW_CA);
  }

  @After
  public void clearPositions() {
    clearAbortOrPausePositions();
  }

  private UUID createRootCA(String name, String content) {
    try {
      UUID uuid = UUID.randomUUID();
      String certPath = createTempFile("k8s_certs_rotate_" + name + "_" + uuid + ".crt", content);
      String keyPath = createTempFile("k8s_certs_rotate_" + name + "_" + uuid + ".key", "key");
      CertificateInfo.create(
          uuid,
          defaultCustomer.getUuid(),
          "k8s-certs-rotate-" + name + "-" + uuid,
          new Date(),
          new Date(),
          keyPath,
          certPath,
          CertConfigType.SelfSigned);
      return uuid;
    } catch (Exception e) {
      throw new RuntimeException(e);
    }
  }

  // Create stores the raw clientRootCA only when client-to-node TLS is on.
  private void enableTls(boolean clientToNode) {
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              details.getPrimaryCluster().userIntent.enableNodeToNodeEncrypt = true;
              details.getPrimaryCluster().userIntent.enableClientToNodeEncrypt = clientToNode;
              details.rootCA = oldRootCA;
              details.setClientRootCA(clientToNode ? oldRootCA : null);
              details.rootAndClientRootCASame = true;
              u.setUniverseDetails(details);
            },
            false /* incrementVersion */);
  }

  private void createPeer(boolean hasCertsDir, boolean hotReloadable) {
    UUID peerRootCA = createRootCA("peer", "peer root CA\n");
    peer = ModelFactory.createUniverse("peer", defaultCustomer.getId());
    Universe.saveDetails(peer.getUniverseUUID(), ApiUtils.mockUniverseUpdater("peer"));
    peer =
        Universe.saveDetails(
            peer.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              details.updateInProgress = false;
              details.getPrimaryCluster().userIntent.enableNodeToNodeEncrypt = true;
              details.rootCA = peerRootCA;
              details.xClusterInfo.sourceRootCertDirPath = hasCertsDir ? PEER_CERTS_DIR : null;
              u.setUniverseDetails(details);
            });
    peer.updateConfig(
        ImmutableMap.of(Universe.KEY_CERT_HOT_RELOADABLE, String.valueOf(hotReloadable)));
    peer.save();
    // Read when uploaded, as the rotation deletes its temporary bundle of the two CAs.
    doAnswer(
            inv -> {
              Universe universe = inv.getArgument(1);
              if (peer.getUniverseUUID().equals(universe.getUniverseUUID())) {
                uploadedToPeer.add(
                    FileUtils.readFileToString(
                        new File((String) inv.getArgument(2)), StandardCharsets.UTF_8));
              }
              return null;
            })
        .when(mockNodeUniverseManager)
        .uploadFileToNode(any(), any(), anyString(), anyString(), anyString());
  }

  // As the handler builds it: it sets clientRootCA only when client-to-node TLS is on.
  private CertsRotateParams rotationParams(boolean clientToNode) {
    CertsRotateParams params = new CertsRotateParams();
    params.rootCA = newRootCA;
    if (clientToNode) {
      params.setClientRootCA(newRootCA);
    }
    params.rootAndClientRootCASame = true;
    // Set by the handler's verifyParams, before the task's prechecks read it.
    params.rootCARotationType = CertsRotateParams.CertRotationType.RootCert;
    params.upgradeOption = UpgradeOption.ROLLING_UPGRADE;
    params.setUniverseUUID(defaultUniverse.getUniverseUUID());
    params.clusters = defaultUniverse.getUniverseDetails().clusters;
    params.nodePrefix = NODE_PREFIX;
    params.expectedUniverseVersion = 2;
    params.sleepAfterMasterRestartMillis = 5;
    params.sleepAfterTServerRestartMillis = 5;
    return params;
  }

  private TaskInfo rotateRootCA() {
    return submitTask(
        rotationParams(true /* clientToNode */),
        TaskType.CertsRotateKubernetesUpgrade,
        commissioner);
  }

  private static List<Integer> positionsOf(UUID taskUuid, TaskType taskType) {
    return TaskInfo.getOrBadRequest(taskUuid).getSubTasks().stream()
        .filter(t -> t.getTaskType() == taskType)
        .map(TaskInfo::getPosition)
        .distinct()
        .sorted()
        .collect(Collectors.toList());
  }

  private List<TaskInfo> subTasksOnPeer(TaskInfo taskInfo, TaskType taskType) {
    return taskInfo.getSubTasks().stream()
        .filter(t -> t.getTaskType() == taskType)
        .filter(
            t ->
                peer.getUniverseUUID()
                    .toString()
                    .equals(t.getTaskParams().path("universeUUID").asText()))
        .collect(Collectors.toList());
  }

  private void assertPeerUnlockedAndNotFrozen(@Nullable UUID updatingTaskUuid) {
    UniverseDefinitionTaskParams details =
        Universe.getOrBadRequest(peer.getUniverseUUID()).getUniverseDetails();
    assertFalse(details.updateInProgress);
    assertEquals(updatingTaskUuid, details.updatingTaskUUID);
  }

  /**
   * Starts the rotation and aborts it at the subtask position {@code abortAt} picks from the
   * planned subtasks, which exist only once the universe is frozen.
   */
  private UUID rotateAndAbort(CertsRotateParams params, ToIntFunction<UUID> abortAt)
      throws Exception {
    setPausePosition(0);
    UUID taskUuid = commissioner.submit(TaskType.CertsRotateKubernetesUpgrade, params);
    CustomerTask.create(
        defaultCustomer,
        defaultUniverse.getUniverseUUID(),
        taskUuid,
        CustomerTask.TargetType.Universe,
        CustomerTask.TaskType.CertsRotate,
        "fake-name");
    awaitPause(taskUuid);
    Optional<Integer> freeze = positionsOf(taskUuid, TaskType.FreezeUniverse).stream().findFirst();
    if (freeze.isPresent()) {
      setPausePosition(freeze.get() + 1);
      commissioner.resumeTask(taskUuid);
      awaitPause(taskUuid);
    }
    setAbortPosition(abortAt.applyAsInt(taskUuid));
    commissioner.resumeTask(taskUuid);
    TaskInfo taskInfo = waitForTask(taskUuid);
    clearAbortOrPausePositions();
    assertEquals(State.Aborted, taskInfo.getTaskState());
    return taskUuid;
  }

  private void awaitPause(UUID taskUuid) throws Exception {
    try {
      waitForTaskPaused(taskUuid);
    } catch (RuntimeException e) {
      TaskInfo taskInfo = waitForTask(taskUuid);
      throw new AssertionError(
          "Task ended before the pause: "
              + taskInfo.getTaskState()
              + " "
              + taskInfo.getErrorMessage(),
          e);
    }
  }

  private TaskInfo retry(UUID taskUuid) throws Exception {
    CustomerTask retry = customerTaskManager.retryCustomerTask(defaultCustomer.getUuid(), taskUuid);
    TaskInfo taskInfo = waitForTask(retry.getTaskUUID());
    assertEquals(taskInfo.getErrorMessage(), State.Success, taskInfo.getTaskState());
    return taskInfo;
  }

  private void updatePeer(Consumer<UniverseDefinitionTaskParams> update) {
    Universe.saveDetails(
        peer.getUniverseUUID(),
        u -> {
          UniverseDefinitionTaskParams details = u.getUniverseDetails();
          update.accept(details);
          u.setUniverseDetails(details);
        });
  }

  private void assertRotationFailsBeforeAnyChange(String expectedError) {
    TaskInfo taskInfo = rotateRootCA();

    assertEquals(State.Failure, taskInfo.getTaskState());
    assertTrue(taskInfo.getErrorMessage(), taskInfo.getErrorMessage().contains(expectedError));
    assertTrue(positionsOf(taskInfo.getUuid(), TaskType.FreezeUniverse).isEmpty());
    UniverseDefinitionTaskParams details = universe().getUniverseDetails();
    assertEquals(oldRootCA, details.rootCA);
    assertFalse(details.updateInProgress);
    assertEquals(null, details.placementModificationTaskUuid);
    assertTrue(uploadedToPeer.isEmpty());
  }

  private Universe universe() {
    return Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
  }

  // All rows: the certificate list hides temporary bundles.
  private int certificateCount() {
    return CertificateInfo.getAll().size();
  }

  // Abort right after Reset, before the final roll. The universe is already on the new CA, which
  // the no-change check used to reject on every retry.
  @Test
  public void testRetryAfterResetFinishesTheRotation() throws Exception {
    enableTls(false /* clientToNode */);
    UUID taskUuid =
        rotateAndAbort(
            rotationParams(false /* clientToNode */),
            uuid -> positionsOf(uuid, TaskType.UniverseUpdateRootCert).get(2) + 1);
    assertEquals(newRootCA, universe().getUniverseDetails().rootCA);
    int certificates = certificateCount();

    TaskInfo retry = retry(taskUuid);

    // No copy of the new CA is left in the certificate list, and only the final roll is left.
    assertEquals(certificates, certificateCount());
    assertEquals(List.of(), positionsOf(retry.getUuid(), TaskType.UniverseUpdateRootCert));
    assertEquals(1, positionsOf(retry.getUuid(), TaskType.UniverseSetTlsParams).size());
    assertEquals(newRootCA, universe().getUniverseDetails().rootCA);
  }

  // With client-to-node TLS on, UniverseSetTlsParams also stores the new clientRootCA.
  @Test
  public void testRetryAfterTlsParamsUpdateWithClientToNodeTls() throws Exception {
    enableTls(true /* clientToNode */);
    UUID taskUuid =
        rotateAndAbort(
            rotationParams(true /* clientToNode */),
            uuid -> positionsOf(uuid, TaskType.UniverseSetTlsParams).get(0) + 1);
    assertEquals(newRootCA, universe().getUniverseDetails().getClientRootCA());
    int certificates = certificateCount();

    TaskInfo retry = retry(taskUuid);

    assertEquals(certificates, certificateCount());
    assertEquals(List.of(), positionsOf(retry.getUuid(), TaskType.UniverseUpdateRootCert));
    assertEquals(newRootCA, universe().getUniverseDetails().rootCA);
    assertEquals(newRootCA, universe().getUniverseDetails().getClientRootCA());
  }

  // Abort before MultiCertReverse, which gives the temporary bundle the new CA's key. The retry
  // runs every step again, on that same bundle.
  @Test
  public void testRetryBeforeResetReusesTheTemporaryBundle() throws Exception {
    enableTls(false /* clientToNode */);
    int certificates = certificateCount();
    UUID taskUuid =
        rotateAndAbort(
            rotationParams(false /* clientToNode */),
            uuid -> positionsOf(uuid, TaskType.UniverseUpdateRootCert).get(1));
    UUID bundle = universe().getUniverseDetails().rootCA;

    TaskInfo retry = retry(taskUuid);

    List<Integer> rootCertUpdates = positionsOf(retry.getUuid(), TaskType.UniverseUpdateRootCert);
    assertEquals(3, rootCertUpdates.size());
    int reset = rootCertUpdates.get(2);
    List<String> rollRootCAs =
        retry.getSubTasks().stream()
            .filter(t -> t.getTaskType() == TaskType.KubernetesCommandExecutor)
            .filter(t -> t.getPosition() < reset)
            .map(t -> t.getTaskParams().path("rootCA").asText(null))
            .filter(Objects::nonNull)
            .distinct()
            .collect(Collectors.toList());
    assertEquals(List.of(bundle.toString()), rollRootCAs);
    // Reset deleted the bundle, and no copy of it is left.
    assertEquals(certificates, certificateCount());
    assertEquals(newRootCA, universe().getUniverseDetails().rootCA);
  }

  @Test
  public void testRootCARotationGivesXClusterTargetBothCAsBeforeNewServerCerts() {
    enableTls(true /* clientToNode */);
    createPeer(true /* hasCertsDir */, true /* hotReloadable */);
    XClusterConfig.create("repl", defaultUniverse.getUniverseUUID(), peer.getUniverseUUID());

    TaskInfo taskInfo = rotateRootCA();

    assertEquals(taskInfo.getErrorMessage(), State.Success, taskInfo.getTaskState());
    // MultiCert, MultiCertReverse, Reset.
    List<Integer> rootCertUpdates =
        positionsOf(taskInfo.getUuid(), TaskType.UniverseUpdateRootCert);
    assertEquals(3, rootCertUpdates.size());
    List<Integer> transfers = positionsOf(taskInfo.getUuid(), TaskType.TransferXClusterCerts);
    assertEquals(2, transfers.size());
    // Before MultiCertReverse, after which the pods come up with certs of the new CA.
    assertTrue(rootCertUpdates.get(0) < transfers.get(0));
    assertTrue(transfers.get(0) < rootCertUpdates.get(1));
    assertTrue(
        transfers.get(1) > positionsOf(taskInfo.getUuid(), TaskType.UniverseSetTlsParams).get(0));

    int peerNodes = peer.getNodes().size();
    assertEquals(2 * peerNodes, subTasksOnPeer(taskInfo, TaskType.TransferXClusterCerts).size());
    // Masters and tservers, once per transfer.
    int peerServers = peer.getMasters().size() + peer.getTServersInPrimaryCluster().size();
    assertEquals(2 * peerServers, subTasksOnPeer(taskInfo, TaskType.NodeCertReloadTask).size());
    List<Integer> reloads = positionsOf(taskInfo.getUuid(), TaskType.NodeCertReloadTask);
    for (int transfer : transfers) {
      assertTrue(reloads.contains(transfer + 1));
    }

    assertEquals(2 * peerNodes, uploadedToPeer.size());
    for (int i = 0; i < peerNodes; i++) {
      assertEquals(OLD_CA + NEW_CA, uploadedToPeer.get(i));
      assertEquals(NEW_CA, uploadedToPeer.get(peerNodes + i));
    }
  }

  @Test
  public void testRootCARotationGivesDbScopedSourceTheNewCA() {
    enableTls(true /* clientToNode */);
    // As the target, this universe's restarted pods get a copy of the source's root CA there.
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        u -> {
          UniverseDefinitionTaskParams details = u.getUniverseDetails();
          details.xClusterInfo.sourceRootCertDirPath = "/mnt/disk0/yw-data/yugabyte-tls-producer";
          u.setUniverseDetails(details);
        },
        false /* incrementVersion */);
    createPeer(true /* hasCertsDir */, true /* hotReloadable */);
    XClusterConfig xClusterConfig =
        XClusterConfig.create("repl", peer.getUniverseUUID(), defaultUniverse.getUniverseUUID());
    // create() keeps only the Txn type.
    xClusterConfig.setType(XClusterConfig.ConfigType.Db);
    xClusterConfig.update();

    TaskInfo taskInfo = rotateRootCA();

    assertEquals(taskInfo.getErrorMessage(), State.Success, taskInfo.getTaskState());
    assertEquals(
        2 * peer.getNodes().size(),
        subTasksOnPeer(taskInfo, TaskType.TransferXClusterCerts).size());
    assertEquals(OLD_CA + NEW_CA, uploadedToPeer.get(0));
    assertEquals(NEW_CA, uploadedToPeer.get(uploadedToPeer.size() - 1));
  }

  @Test
  public void testRootCARotationRetriesWithXClusterPeer() {
    enableTls(true /* clientToNode */);
    createPeer(true /* hasCertsDir */, true /* hotReloadable */);
    XClusterConfig.create("repl", defaultUniverse.getUniverseUUID(), peer.getUniverseUUID());

    verifyTaskRetries(
        defaultCustomer,
        CustomerTask.TaskType.CertsRotate,
        CustomerTask.TargetType.Universe,
        defaultUniverse.getUniverseUUID(),
        TaskType.CertsRotateKubernetesUpgrade,
        rotationParams(true /* clientToNode */));

    assertEquals(newRootCA, universe().getUniverseDetails().rootCA);
    for (String uploaded : uploadedToPeer) {
      assertTrue(uploaded, uploaded.contains(NEW_CA));
    }
    assertEquals(NEW_CA, uploadedToPeer.get(uploadedToPeer.size() - 1));
    assertPeerUnlockedAndNotFrozen(null);
  }

  @Test
  public void testRootCARotationRetriesAfterAnotherTaskFreezesXClusterPeer() throws Exception {
    enableTls(true /* clientToNode */);
    createPeer(true /* hasCertsDir */, true /* hotReloadable */);
    XClusterConfig.create("repl", defaultUniverse.getUniverseUUID(), peer.getUniverseUUID());
    // Abort after the peer gets the bundle of both CAs.
    UUID taskUuid =
        rotateAndAbort(
            rotationParams(true /* clientToNode */),
            uuid -> positionsOf(uuid, TaskType.TransferXClusterCerts).get(0) + 1);
    UUID otherTaskUuid = UUID.randomUUID();
    Universe.saveDetails(
        peer.getUniverseUUID(),
        u -> {
          UniverseDefinitionTaskParams details = u.getUniverseDetails();
          details.updatingTaskUUID = otherTaskUuid;
          u.setUniverseDetails(details);
        });

    retry(taskUuid);

    assertEquals(NEW_CA, uploadedToPeer.get(uploadedToPeer.size() - 1));
    assertPeerUnlockedAndNotFrozen(otherTaskUuid);
  }

  @Test
  public void testRootCARotationCopiesToXClusterPeerThatCannotHotReload() {
    enableTls(true /* clientToNode */);
    createPeer(true /* hasCertsDir */, false /* hotReloadable */);
    XClusterConfig.create("repl", defaultUniverse.getUniverseUUID(), peer.getUniverseUUID());

    TaskInfo taskInfo = rotateRootCA();

    assertEquals(taskInfo.getErrorMessage(), State.Success, taskInfo.getTaskState());
    assertEquals(
        2 * peer.getNodes().size(),
        subTasksOnPeer(taskInfo, TaskType.TransferXClusterCerts).size());
    assertEquals(0, subTasksOnPeer(taskInfo, TaskType.NodeCertReloadTask).size());
  }

  @Test
  public void testRootCARotationFailsBeforeAnyChangeWhenXClusterPeerHasNoCertsDir() {
    enableTls(true /* clientToNode */);
    createPeer(false /* hasCertsDir */, true /* hotReloadable */);
    XClusterConfig.create("repl", defaultUniverse.getUniverseUUID(), peer.getUniverseUUID());

    assertRotationFailsBeforeAnyChange("Set certs_for_cdc_dir to " + PEER_CERTS_DIR);
  }

  // Locking the peer would fail only after this universe is frozen.
  @Test
  public void testRootCARotationFailsBeforeAnyChangeWhenXClusterPeerIsLocked() {
    enableTls(true /* clientToNode */);
    createPeer(true /* hasCertsDir */, true /* hotReloadable */);
    XClusterConfig.create("repl", defaultUniverse.getUniverseUUID(), peer.getUniverseUUID());
    updatePeer(details -> details.updateInProgress = true);

    assertRotationFailsBeforeAnyChange("is being updated by another task");
  }

  @Test
  public void testRootCARotationFailsBeforeAnyChangeWhenXClusterPeerAwaitsRetry() {
    enableTls(true /* clientToNode */);
    createPeer(true /* hasCertsDir */, true /* hotReloadable */);
    XClusterConfig.create("repl", defaultUniverse.getUniverseUUID(), peer.getUniverseUUID());
    // The peer's own root CA rotation failed.
    TaskInfo failedTask = new TaskInfo(TaskType.CertsRotateKubernetesUpgrade, null);
    failedTask.setTaskParams(
        Json.newObject().put("universeUUID", peer.getUniverseUUID().toString()));
    failedTask.setOwner("");
    failedTask.setYbaVersion(Util.getYbaVersion());
    failedTask.setTaskState(State.Failure);
    failedTask.save();
    updatePeer(details -> details.placementModificationTaskUuid = failedTask.getUuid());

    assertRotationFailsBeforeAnyChange("a previous task CertsRotateKubernetesUpgrade failed");
  }

  @Test
  public void testRootCARotationFailsBeforeAnyChangeWhenXClusterPeerIsPaused() {
    enableTls(true /* clientToNode */);
    createPeer(true /* hasCertsDir */, true /* hotReloadable */);
    XClusterConfig.create("repl", defaultUniverse.getUniverseUUID(), peer.getUniverseUUID());
    updatePeer(details -> details.universePaused = true);

    assertRotationFailsBeforeAnyChange("is paused");
  }

  @Test
  public void testRootCARotationFailsBeforeAnyChangeWhenXClusterPeerHasNodeDown() {
    enableTls(true /* clientToNode */);
    createPeer(true /* hasCertsDir */, true /* hotReloadable */);
    XClusterConfig.create("repl", defaultUniverse.getUniverseUUID(), peer.getUniverseUUID());
    String stoppedNode = peer.getNodes().iterator().next().nodeName;
    Universe.saveDetails(
        peer.getUniverseUUID(), u -> u.getNode(stoppedNode).state = NodeDetails.NodeState.Stopped);

    assertRotationFailsBeforeAnyChange(stoppedNode + " (Stopped)");
  }

  @Test
  public void testRootCARotationWithoutXClusterTransfersNothing() {
    enableTls(true /* clientToNode */);

    TaskInfo taskInfo = rotateRootCA();

    assertEquals(taskInfo.getErrorMessage(), State.Success, taskInfo.getTaskState());
    assertTrue(positionsOf(taskInfo.getUuid(), TaskType.TransferXClusterCerts).isEmpty());
    assertTrue(uploadedToPeer.isEmpty());
  }

  @Test
  public void testCertHotReloadGivesReadReplicaPodsTheirOwnYbcFlags() throws Exception {
    enableTls(true /* clientToNode */);
    // Non-restart rotation needs a version with cert reload.
    setImmutableYbcUniverseState(
        false /* useYbdbInbuiltYbc */,
        "2025.2.0.0-b1",
        UniverseDefinitionTaskParams.SoftwareUpgradeState.Ready);
    Cluster readReplica = addReadReplicaCluster();
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              details.setEnableYbc(true);
              details.setYbcInstalled(true);
              details.getPrimaryCluster().userIntent.ybcFlags = new HashMap<>(Map.of("v", "1"));
              details.getClusterByUuid(readReplica.uuid).userIntent.ybcFlags =
                  new HashMap<>(Map.of("v", "1", "max_concurrent_uploads", "4"));
              // The cert hot reload needs masters to reload.
              details.nodeDetailsSet.stream()
                  .filter(n -> n.placementUuid.equals(details.getPrimaryCluster().uuid))
                  .forEach(n -> n.isMaster = true);
              u.setUniverseDetails(details);
            },
            false /* incrementVersion */);
    CertsRotateParams params = rotationParams(true /* clientToNode */);
    params.upgradeOption = UpgradeOption.NON_RESTART_UPGRADE;
    params.clusters = defaultUniverse.getUniverseDetails().clusters;
    // Adding the read replica bumped the universe version past what submitTask expects.
    params.expectedUniverseVersion = -1;

    TaskInfo taskInfo =
        waitForTask(commissioner.submit(TaskType.CertsRotateKubernetesUpgrade, params));

    assertEquals(taskInfo.getErrorMessage(), State.Success, taskInfo.getTaskState());
    Set<String> readReplicaPods =
        universe().getTserversInCluster(readReplica.uuid).stream()
            .map(n -> n.nodeName)
            .collect(Collectors.toSet());
    List<JsonNode> copyPackages =
        taskInfo.getSubTasks().stream()
            .filter(t -> t.getTaskType() == TaskType.KubernetesCommandExecutor)
            .map(TaskInfo::getTaskParams)
            .filter(p -> CommandType.COPY_PACKAGE.name().equals(p.path("commandType").asText()))
            .collect(Collectors.toList());
    assertTrue(
        copyPackages.stream()
            .anyMatch(p -> readReplicaPods.contains(p.path("ybcServerName").asText())));
    for (JsonNode p : copyPackages) {
      String pod = p.path("ybcServerName").asText();
      String uploads = p.path("ybcGflags").path("max_concurrent_uploads").asText(null);
      assertEquals(pod, readReplicaPods.contains(pod) ? "4" : null, uploads);
    }
  }
}
