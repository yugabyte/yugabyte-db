// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import static com.yugabyte.yw.models.TaskInfo.State.Success;
import static org.hamcrest.CoreMatchers.containsString;
import static org.hamcrest.MatcherAssert.assertThat;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.junit.Assert.fail;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.doReturn;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.spy;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;

import com.google.common.collect.ImmutableList;
import com.yugabyte.yw.commissioner.tasks.params.NodeTaskParams;
import com.yugabyte.yw.commissioner.tasks.params.RotateAccessKeyParams;
import com.yugabyte.yw.commissioner.tasks.subtasks.UpdateMetadataSshKeys;
import com.yugabyte.yw.common.AccessKeyRotationUtilTest;
import com.yugabyte.yw.common.NodeManager.NodeCommandType;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.models.AccessKey;
import com.yugabyte.yw.models.NodeInstance;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import com.yugabyte.yw.models.helpers.TaskType;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.stream.Collectors;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.lang3.StringUtils;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.ArgumentCaptor;
import org.mockito.junit.MockitoJUnitRunner;

@Slf4j
@RunWith(MockitoJUnitRunner.Silent.class)
public class RotateAccessKeyTest extends UniverseModifyBaseTest {

  private static final List<TaskType> ROTATE_ACCESS_KEY_SEQUENCE_PRIMARY_CLUSTER =
      ImmutableList.of(
          TaskType.AddAuthorizedKey, // yugabyte user
          TaskType.AddAuthorizedKey, // centos user
          TaskType.VerifyNodeSSHAccess, // verify yugabyte ssh access
          TaskType.VerifyNodeSSHAccess, // verify centos ssh access
          TaskType.RemoveAuthorizedKey, // centos user
          TaskType.RemoveAuthorizedKey, // yugabyte user
          TaskType.VerifyNodeSSHAccess, // verify yugabyte ssh access
          TaskType.VerifyNodeSSHAccess, // verify centos ssh access
          TaskType.UpdateUniverseAccessKey); // primary cluster

  private static final List<TaskType> ROTATE_ACCESS_KEY_SEQUENCE_WITH_READ_REPLICA =
      ImmutableList.of(
          // primary cluster steps
          TaskType.AddAuthorizedKey, // yugabyte user
          TaskType.AddAuthorizedKey, // centos user
          TaskType.VerifyNodeSSHAccess, // verify yugabyte ssh access
          TaskType.VerifyNodeSSHAccess, // verify centos ssh access
          TaskType.RemoveAuthorizedKey, // centos user
          TaskType.RemoveAuthorizedKey, // yugabyte user
          TaskType.VerifyNodeSSHAccess, // verify yugabyte ssh access
          TaskType.VerifyNodeSSHAccess, // verify centos ssh access
          TaskType.UpdateUniverseAccessKey, // primary cluster

          // read replica steps
          TaskType.AddAuthorizedKey, // yugabyte user
          TaskType.AddAuthorizedKey, // centos user
          TaskType.VerifyNodeSSHAccess, // verify yugabyte ssh access
          TaskType.VerifyNodeSSHAccess, // verify centos ssh access
          TaskType.RemoveAuthorizedKey, // centos user
          TaskType.RemoveAuthorizedKey, // yugabyte user
          TaskType.VerifyNodeSSHAccess, // verify yugabyte ssh access
          TaskType.VerifyNodeSSHAccess, // verify centos ssh access
          TaskType.UpdateUniverseAccessKey); // primary cluster

  private static final List<TaskType> ROTATE_ACCESS_KEY_SEQUENCE_GCP =
      ImmutableList.of(
          TaskType.AddAuthorizedKey, // yugabyte user
          TaskType.AddAuthorizedKey, // sudo user
          TaskType.UpdateMetadataSshKeys, // add the new key to ssh-keys
          TaskType.VerifyNodeSSHAccess, // verify yugabyte ssh access
          TaskType.VerifyNodeSSHAccess, // verify sudo ssh access
          TaskType.RemoveAuthorizedKey, // yugabyte user
          TaskType.RemoveAuthorizedKey, // sudo user
          TaskType.UpdateMetadataSshKeys, // remove the old key from ssh-keys
          TaskType.VerifyNodeSSHAccess, // verify yugabyte ssh access
          TaskType.VerifyNodeSSHAccess, // verify sudo ssh access
          TaskType.UpdateUniverseAccessKey);

  private AccessKey newAccessKey;

  @Override
  @Before
  public void setUp() {
    super.setUp();
    newAccessKey = spy(createAccessKeyForProvider("new-key", defaultProvider));
    doReturn("public-key").when(newAccessKey).getPublicKeyContent();
    for (AccessKey accessKey : AccessKey.getAll(defaultProvider.getUuid())) {
      try {
        Path path = Files.createTempFile("ssh-key", "pub");
        path.toFile().deleteOnExit();
        accessKey.getKeyInfo().publicKey = path.toString();
        accessKey.save();
      } catch (IOException e) {
        fail(e.getMessage());
      }
    }
  }

  private TaskInfo submitTask(RotateAccessKeyParams taskParams) {
    try {
      UUID taskUUID = commissioner.submit(TaskType.RotateAccessKey, taskParams);
      return waitForTask(taskUUID);
    } catch (InterruptedException e) {
      log.error("Failing with error {}", e.getMessage());
      fail();
    }
    return null;
  }

  private void assertTaskSequence(
      List<TaskType> sequence, Map<Integer, List<TaskInfo>> subTasksByPosition) {
    int position = 0;
    assertEquals(sequence.size(), subTasksByPosition.size());
    for (TaskType taskType : sequence) {
      List<TaskInfo> tasks = subTasksByPosition.get(position);
      assertTrue(tasks.size() > 0);
      assertEquals(taskType, tasks.get(0).getTaskType());
      position++;
    }
  }

  private RotateAccessKeyParams createRotateAccessKeyParams(
      Universe universe, AccessKey newAccessKey) {
    RotateAccessKeyParams taskParams =
        new RotateAccessKeyParams(
            defaultCustomer.getUuid(),
            defaultProvider.getUuid(),
            universe.getUniverseUUID(),
            newAccessKey);
    return taskParams;
  }

  @Test
  public void testRotateAccessKeySuccess() {
    RotateAccessKeyParams taskParams = createRotateAccessKeyParams(defaultUniverse, newAccessKey);
    TaskInfo taskInfo = submitTask(taskParams);
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertEquals(Success, taskInfo.getTaskState());
    assertTaskSequence(ROTATE_ACCESS_KEY_SEQUENCE_PRIMARY_CLUSTER, subTasksByPosition);
  }

  @Test
  public void testRotateAccessKeySuccessWithReadReplica() {
    Universe uni1 = createUniverseForProviderWithReadReplica("uni-1", defaultProvider);
    RotateAccessKeyParams taskParams = createRotateAccessKeyParams(uni1, newAccessKey);
    TaskInfo taskInfo = submitTask(taskParams);
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertEquals(Success, taskInfo.getTaskState());
    assertTaskSequence(ROTATE_ACCESS_KEY_SEQUENCE_WITH_READ_REPLICA, subTasksByPosition);
  }

  @Test
  public void testRotateAccessKeyPausedUniverseFailure() {
    AccessKeyRotationUtilTest.setUniversePaused(true, defaultUniverse);
    RotateAccessKeyParams taskParams = createRotateAccessKeyParams(defaultUniverse, newAccessKey);
    PlatformServiceException thrown =
        assertThrows(PlatformServiceException.class, () -> submitTask(taskParams));
    assertThat(thrown.getMessage(), containsString("is paused"));
    AccessKeyRotationUtilTest.setUniversePaused(false, defaultUniverse);
  }

  @Test
  public void testRotateAccessKeyNonLiveFailure() {
    setNodeNonLive(true, defaultUniverse);
    RotateAccessKeyParams taskParams = createRotateAccessKeyParams(defaultUniverse, newAccessKey);
    PlatformServiceException thrown =
        assertThrows(PlatformServiceException.class, () -> submitTask(taskParams));
    assertThat(thrown.getMessage(), containsString("has non-live nodes"));
    setNodeNonLive(false, defaultUniverse);
  }

  private AccessKey createAccessKeyWithPublicKey(String keyCode, Provider provider, String content)
      throws IOException {
    AccessKey accessKey = createAccessKeyForProvider(keyCode, provider);
    Path path = Files.createTempFile("ssh-key", "pub");
    path.toFile().deleteOnExit();
    Files.writeString(path, content);
    accessKey.getKeyInfo().publicKey = path.toString();
    accessKey.save();
    return accessKey;
  }

  @Test
  public void testRotateAccessKeyGcpUpdatesMetadataSshKeys() throws IOException {
    createAccessKeyWithPublicKey("default-key", gcpProvider, "ssh-rsa OLD\n");
    AccessKey newGcpKey = createAccessKeyWithPublicKey("new-key", gcpProvider, "ssh-rsa NEW\n");
    Universe gcpUniverse = createUniverseForProvider("gcp-universe", gcpProvider);
    RotateAccessKeyParams taskParams =
        new RotateAccessKeyParams(
            defaultCustomer.getUuid(),
            gcpProvider.getUuid(),
            gcpUniverse.getUniverseUUID(),
            newGcpKey);

    TaskInfo taskInfo = submitTask(taskParams);

    assertEquals(Success, taskInfo.getTaskState());
    assertTaskSequence(
        ROTATE_ACCESS_KEY_SEQUENCE_GCP,
        taskInfo.getSubTasks().stream().collect(Collectors.groupingBy(TaskInfo::getPosition)));
    ArgumentCaptor<NodeTaskParams> captor = ArgumentCaptor.forClass(NodeTaskParams.class);
    verify(mockNodeManager, times(6))
        .nodeCommand(eq(NodeCommandType.Update_Metadata_Ssh_Keys), captor.capture());
    Set<String> nodeNames =
        gcpUniverse.getNodes().stream().map(n -> n.nodeName).collect(Collectors.toSet());
    // The subtask groups run in order, so the first three calls add and the last three remove.
    List<UpdateMetadataSshKeys.Params> calls =
        captor.getAllValues().stream()
            .map(p -> (UpdateMetadataSshKeys.Params) p)
            .collect(Collectors.toList());
    for (UpdateMetadataSshKeys.Params add : calls.subList(0, 3)) {
      assertEquals("ssh-rsa NEW\n", add.addPublicKey);
      assertEquals("ssh-rsa OLD\n", add.oldPublicKey);
      assertTrue(StringUtils.isNotBlank(add.sshUser));
      assertNull(add.removePublicKey);
    }
    for (UpdateMetadataSshKeys.Params remove : calls.subList(3, 6)) {
      assertEquals("ssh-rsa OLD\n", remove.removePublicKey);
      assertNull(remove.addPublicKey);
    }
    assertEquals(
        nodeNames, calls.subList(0, 3).stream().map(p -> p.nodeName).collect(Collectors.toSet()));
    assertEquals(
        nodeNames, calls.subList(3, 6).stream().map(p -> p.nodeName).collect(Collectors.toSet()));
  }

  @Test
  public void testRotateAccessKeyNonGcpDoesNotUpdateMetadataSshKeys() {
    TaskInfo taskInfo = submitTask(createRotateAccessKeyParams(defaultUniverse, newAccessKey));

    assertEquals(Success, taskInfo.getTaskState());
    verify(mockNodeManager, never())
        .nodeCommand(eq(NodeCommandType.Update_Metadata_Ssh_Keys), any());
  }

  public void setNodeNonLive(boolean setNonLive, Universe universe) {
    UUID clusterUUID = universe.getUniverseDetails().clusters.get(0).uuid;
    String nodeName =
        universe.getNodesInCluster(clusterUUID).stream()
            .collect(Collectors.toList())
            .get(0)
            .nodeName;
    Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> {
          NodeDetails node = u.getNode(nodeName);
          if (setNonLive) {
            node.state = NodeState.Decommissioned;
          } else {
            node.state = NodeState.Live;
          }
          NodeInstance.maybeGetByName(nodeName)
              .ifPresent(
                  nodeInstance -> {
                    nodeInstance.setState(
                        setNonLive ? NodeInstance.State.FREE : NodeInstance.State.USED);
                    nodeInstance.save();
                  });
        });
  }
}
