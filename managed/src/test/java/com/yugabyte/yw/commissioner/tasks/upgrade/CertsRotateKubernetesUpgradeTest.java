// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.upgrade;

import static com.yugabyte.yw.common.TestHelper.createTempFile;
import static org.junit.Assert.assertEquals;
import static org.mockito.Mockito.when;

import com.yugabyte.yw.common.certmgmt.CertConfigType;
import com.yugabyte.yw.forms.CertsRotateParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UpgradeTaskParams.UpgradeOption;
import com.yugabyte.yw.models.CertificateInfo;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.TaskInfo.State;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.TaskType;
import java.util.Date;
import java.util.List;
import java.util.Objects;
import java.util.Optional;
import java.util.UUID;
import java.util.function.ToIntFunction;
import java.util.stream.Collectors;
import org.junit.After;
import org.junit.Before;
import org.junit.Test;

public class CertsRotateKubernetesUpgradeTest extends KubernetesUpgradeTaskTest {

  private UUID oldRootCA;
  private UUID newRootCA;

  @Before
  public void setUp() {
    super.setUp();
    setFollowerLagMock();
    setUnderReplicatedTabletsMock();
    when(mockOperatorStatusUpdaterFactory.create()).thenReturn(mockOperatorStatusUpdater);
    factory.globalRuntimeConf().setValue("yb.checks.leaderless_tablets.enabled", "false");
    setupUniverseSingleAZ(false /* setMasters */, true /* mockGetLeaderMaster */);
    // The contents differ so that MultiCert builds a bundle of the two.
    oldRootCA = createRootCA("old", "old root CA\n");
    newRootCA = createRootCA("new", "new root CA\n");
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

  private static List<Integer> positionsOf(UUID taskUuid, TaskType taskType) {
    return TaskInfo.getOrBadRequest(taskUuid).getSubTasks().stream()
        .filter(t -> t.getTaskType() == taskType)
        .map(TaskInfo::getPosition)
        .distinct()
        .sorted()
        .collect(Collectors.toList());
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
}
