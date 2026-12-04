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

import com.google.common.collect.ImmutableMap;
import com.yugabyte.yw.commissioner.tasks.subtasks.TransferXClusterCerts;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.NodeUniverseContext;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.certmgmt.CertConfigType;
import com.yugabyte.yw.forms.CertsRotateParams;
import com.yugabyte.yw.forms.CertsRotateParams.CertRotationType;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UpgradeTaskParams.UpgradeOption;
import com.yugabyte.yw.models.CertificateInfo;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.XClusterConfig;
import com.yugabyte.yw.models.helpers.TaskType;
import java.io.File;
import java.nio.charset.StandardCharsets;
import java.util.Date;
import java.util.List;
import java.util.UUID;
import java.util.concurrent.CopyOnWriteArrayList;
import java.util.stream.Collectors;
import javax.annotation.Nullable;
import org.apache.commons.io.FileUtils;
import org.junit.Before;
import org.junit.Test;

public class CertsRotateKubernetesUpgradeTest extends KubernetesUpgradeTaskTest {

  private static final String OLD_CA = "old root CA\n";
  private static final String NEW_CA = "new root CA\n";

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
    factory.globalRuntimeConf().setValue("yb.checks.leaderless_tablets.enabled", "false");
    when(mockConfig.getBoolean(TransferXClusterCerts.K8S_TLS_SUPPORT_CONFIG_KEY)).thenReturn(true);
    when(mockNodeUniverseManager.runCommand(any(NodeUniverseContext.class), anyList()))
        .thenReturn(ShellResponse.create(0, ""));
    setupUniverseSingleAZ(false /* setMasters */, true /* mockGetLeaderMaster */);
    oldRootCA = createRootCA("old", OLD_CA);
    newRootCA = createRootCA("new", NEW_CA);
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              details.getPrimaryCluster().userIntent.enableNodeToNodeEncrypt = true;
              details.getPrimaryCluster().userIntent.enableClientToNodeEncrypt = true;
              details.rootCA = oldRootCA;
              details.rootAndClientRootCASame = true;
              details.xClusterInfo.sourceRootCertDirPath =
                  "/mnt/disk0/yw-data/yugabyte-tls-producer";
              u.setUniverseDetails(details);
            },
            false /* incrementVersion */);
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
              details.xClusterInfo.sourceRootCertDirPath =
                  hasCertsDir ? "/home/yugabyte/yugabyte-tls-producer" : null;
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

  private CertsRotateParams rootCARotationParams() {
    CertsRotateParams params = new CertsRotateParams();
    params.rootCA = newRootCA;
    params.setClientRootCA(newRootCA);
    params.rootAndClientRootCASame = true;
    params.rootCARotationType = CertRotationType.RootCert;
    params.upgradeOption = UpgradeOption.ROLLING_UPGRADE;
    params.setUniverseUUID(defaultUniverse.getUniverseUUID());
    params.clusters = defaultUniverse.getUniverseDetails().clusters;
    params.nodePrefix = NODE_PREFIX;
    params.expectedUniverseVersion = -1;
    params.sleepAfterMasterRestartMillis = 0;
    params.sleepAfterTServerRestartMillis = 0;
    return params;
  }

  private TaskInfo rotateRootCA() {
    return submitTask(rootCARotationParams(), TaskType.CertsRotateKubernetesUpgrade, commissioner);
  }

  private void assertPeerUnlockedAndNotFrozen(@Nullable UUID updatingTaskUuid) {
    UniverseDefinitionTaskParams details =
        Universe.getOrBadRequest(peer.getUniverseUUID()).getUniverseDetails();
    assertFalse(details.updateInProgress);
    assertEquals(updatingTaskUuid, details.updatingTaskUUID);
  }

  private static List<Integer> positionsOf(TaskInfo taskInfo, TaskType taskType) {
    return taskInfo.getSubTasks().stream()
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

  @Test
  public void testRootCARotationGivesXClusterTargetBothCAsBeforeNewServerCerts() {
    createPeer(true /* hasCertsDir */, true /* hotReloadable */);
    XClusterConfig.create("repl", defaultUniverse.getUniverseUUID(), peer.getUniverseUUID());

    TaskInfo taskInfo = rotateRootCA();

    assertEquals(TaskInfo.State.Success, taskInfo.getTaskState());
    // MultiCert, MultiCertReverse, Reset.
    List<Integer> rootCertUpdates = positionsOf(taskInfo, TaskType.UniverseUpdateRootCert);
    assertEquals(3, rootCertUpdates.size());
    List<Integer> transfers = positionsOf(taskInfo, TaskType.TransferXClusterCerts);
    assertEquals(2, transfers.size());
    // Before MultiCertReverse, after which the pods come up with certs of the new CA.
    assertTrue(rootCertUpdates.get(0) < transfers.get(0));
    assertTrue(transfers.get(0) < rootCertUpdates.get(1));
    assertTrue(transfers.get(1) > positionsOf(taskInfo, TaskType.UniverseSetTlsParams).get(0));

    int peerNodes = peer.getNodes().size();
    assertEquals(2 * peerNodes, subTasksOnPeer(taskInfo, TaskType.TransferXClusterCerts).size());
    // Masters and tservers, once per transfer.
    int peerServers = peer.getMasters().size() + peer.getTServersInPrimaryCluster().size();
    assertEquals(2 * peerServers, subTasksOnPeer(taskInfo, TaskType.NodeCertReloadTask).size());
    List<Integer> reloads = positionsOf(taskInfo, TaskType.NodeCertReloadTask);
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
    createPeer(true /* hasCertsDir */, true /* hotReloadable */);
    XClusterConfig xClusterConfig =
        XClusterConfig.create("repl", peer.getUniverseUUID(), defaultUniverse.getUniverseUUID());
    // create() keeps only the Txn type.
    xClusterConfig.setType(XClusterConfig.ConfigType.Db);
    xClusterConfig.update();

    TaskInfo taskInfo = rotateRootCA();

    assertEquals(TaskInfo.State.Success, taskInfo.getTaskState());
    assertEquals(
        2 * peer.getNodes().size(),
        subTasksOnPeer(taskInfo, TaskType.TransferXClusterCerts).size());
    assertEquals(OLD_CA + NEW_CA, uploadedToPeer.get(0));
    assertEquals(NEW_CA, uploadedToPeer.get(uploadedToPeer.size() - 1));
  }

  @Test
  public void testRootCARotationRetriesWithXClusterPeer() {
    createPeer(true /* hasCertsDir */, true /* hotReloadable */);
    XClusterConfig.create("repl", defaultUniverse.getUniverseUUID(), peer.getUniverseUUID());

    verifyTaskRetries(
        defaultCustomer,
        CustomerTask.TaskType.CertsRotate,
        CustomerTask.TargetType.Universe,
        defaultUniverse.getUniverseUUID(),
        TaskType.CertsRotateKubernetesUpgrade,
        rootCARotationParams());

    assertEquals(
        newRootCA,
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getUniverseDetails().rootCA);
    for (String uploaded : uploadedToPeer) {
      assertTrue(uploaded, uploaded.contains(NEW_CA));
    }
    assertEquals(NEW_CA, uploadedToPeer.get(uploadedToPeer.size() - 1));
    assertPeerUnlockedAndNotFrozen(null);
  }

  @Test
  public void testRootCARotationRetriesAfterAnotherTaskFreezesXClusterPeer() throws Exception {
    createPeer(true /* hasCertsDir */, true /* hotReloadable */);
    XClusterConfig.create("repl", defaultUniverse.getUniverseUUID(), peer.getUniverseUUID());
    UUID taskUuid;
    try {
      // Pause past the freeze for the rest of the subtasks to exist, then abort after the peer
      // gets the bundle of both CAs.
      setPausePosition(0);
      taskUuid = commissioner.submit(TaskType.CertsRotateKubernetesUpgrade, rootCARotationParams());
      CustomerTask.create(
          defaultCustomer,
          defaultUniverse.getUniverseUUID(),
          taskUuid,
          CustomerTask.TargetType.Universe,
          CustomerTask.TaskType.CertsRotate,
          "fake-name");
      waitForTaskPaused(taskUuid);
      setPausePosition(firstSubTaskPosition(taskUuid, TaskType.FreezeUniverse) + 1);
      commissioner.resumeTask(taskUuid);
      waitForTaskPaused(taskUuid);
      setAbortPosition(firstSubTaskPosition(taskUuid, TaskType.TransferXClusterCerts) + 1);
      commissioner.resumeTask(taskUuid);
      assertEquals(TaskInfo.State.Aborted, waitForTask(taskUuid).getTaskState());
    } finally {
      clearAbortOrPausePositions();
    }
    UUID otherTaskUuid = UUID.randomUUID();
    Universe.saveDetails(
        peer.getUniverseUUID(),
        u -> {
          UniverseDefinitionTaskParams details = u.getUniverseDetails();
          details.updatingTaskUUID = otherTaskUuid;
          u.setUniverseDetails(details);
        });

    CustomerTask retry = customerTaskManager.retryCustomerTask(defaultCustomer.getUuid(), taskUuid);

    assertEquals(TaskInfo.State.Success, waitForTask(retry.getTaskUUID()).getTaskState());
    assertEquals(NEW_CA, uploadedToPeer.get(uploadedToPeer.size() - 1));
    assertPeerUnlockedAndNotFrozen(otherTaskUuid);
  }

  @Test
  public void testRootCARotationCopiesToXClusterPeerThatCannotHotReload() {
    createPeer(true /* hasCertsDir */, false /* hotReloadable */);
    XClusterConfig.create("repl", defaultUniverse.getUniverseUUID(), peer.getUniverseUUID());

    TaskInfo taskInfo = rotateRootCA();

    assertEquals(TaskInfo.State.Success, taskInfo.getTaskState());
    assertEquals(
        2 * peer.getNodes().size(),
        subTasksOnPeer(taskInfo, TaskType.TransferXClusterCerts).size());
    assertEquals(0, subTasksOnPeer(taskInfo, TaskType.NodeCertReloadTask).size());
  }

  @Test
  public void testRootCARotationFailsBeforeAnyChangeWhenXClusterPeerHasNoCertsDir() {
    createPeer(false /* hasCertsDir */, true /* hotReloadable */);
    XClusterConfig.create("repl", defaultUniverse.getUniverseUUID(), peer.getUniverseUUID());

    TaskInfo taskInfo = rotateRootCA();

    assertEquals(TaskInfo.State.Failure, taskInfo.getTaskState());
    assertTrue(positionsOf(taskInfo, TaskType.UniverseUpdateRootCert).isEmpty());
    assertEquals(
        oldRootCA,
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getUniverseDetails().rootCA);
  }

  @Test
  public void testRootCARotationWithoutXClusterTransfersNothing() {
    TaskInfo taskInfo = rotateRootCA();

    assertEquals(TaskInfo.State.Success, taskInfo.getTaskState());
    assertTrue(positionsOf(taskInfo, TaskType.TransferXClusterCerts).isEmpty());
    assertTrue(uploadedToPeer.isEmpty());
  }
}
