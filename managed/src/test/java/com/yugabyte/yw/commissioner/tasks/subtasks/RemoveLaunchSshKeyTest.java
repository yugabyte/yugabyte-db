// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyList;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.yugabyte.yw.cloud.aws.AWSCloudImpl;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.tasks.CommissionerBaseTest;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.models.AccessKey;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.NodeAgent;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.nodeagent.RotateSshKeyInput;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.time.Duration;
import java.util.List;
import java.util.Optional;
import java.util.UUID;
import org.junit.Test;
import org.mockito.ArgumentCaptor;

public class RemoveLaunchSshKeyTest extends CommissionerBaseTest {

  private static final String CURRENT_KEY = "ssh-rsa CURRENT current\n";
  private static final String OLD_KEY = "ssh-rsa OLD old";

  private final AWSCloudImpl mockAwsCloudImpl = mock(AWSCloudImpl.class);
  private final NodeAgent nodeAgent = new NodeAgent();
  private UUID universeUUID;

  private AccessKey createKey(Provider provider, String keyCode, String content)
      throws IOException {
    AccessKey.KeyInfo keyInfo = new AccessKey.KeyInfo();
    keyInfo.keyPairName = keyCode;
    Path path = Files.createTempFile("ssh-key", "pub");
    path.toFile().deleteOnExit();
    Files.writeString(path, content);
    keyInfo.publicKey = path.toString();
    return AccessKey.create(provider.getUuid(), keyCode, keyInfo);
  }

  private NodeDetails createUniverse(Provider provider) throws IOException {
    return createUniverse(provider, "ec2-user");
  }

  // Every node is put in an AZ of provider, which the task reads the node's provider from.
  private NodeDetails createUniverse(Provider provider, String sshUserOverride) throws IOException {
    createKey(provider, "current-key", CURRENT_KEY);
    AvailabilityZone az = createAz(provider);
    Universe universe = ModelFactory.createUniverse(defaultCustomer.getId());
    universe = Universe.saveDetails(universe.getUniverseUUID(), ApiUtils.mockUniverseUpdater());
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u -> {
              UserIntent intent = u.getUniverseDetails().getPrimaryCluster().userIntent;
              intent.provider = provider.getUuid().toString();
              intent.accessKeyCode = "current-key";
              for (NodeDetails n : u.getUniverseDetails().nodeDetailsSet) {
                n.azUuid = az.getUuid();
                n.cloudInfo.region = az.getRegion().getCode();
                n.sshUserOverride = sshUserOverride;
              }
            });
    universeUUID = universe.getUniverseUUID();
    return universe.getNodes().iterator().next();
  }

  private AvailabilityZone createAz(Provider provider) {
    Region region = Region.create(provider, provider.getCode() + "-region", "Region", "image");
    return AvailabilityZone.createOrThrow(
        region, provider.getCode() + "-az", "AZ", provider.getCode() + "-subnet");
  }

  private void run(NodeDetails node) {
    RemoveLaunchSshKey.Params params = new RemoveLaunchSshKey.Params();
    params.setUniverseUUID(universeUUID);
    params.nodeName = node.nodeName;
    RemoveLaunchSshKey task = new RemoveLaunchSshKey(mockBaseTaskDependencies, mockAwsCloudImpl);
    task.imdsRetryDelay = Duration.ZERO;
    task.initialize(params);
    task.run();
  }

  private void mockImds(int code, String output) {
    when(mockNodeAgentClient.maybeGetAndUpgrade(anyString())).thenReturn(Optional.of(nodeAgent));
    when(mockNodeAgentClient.executeCommand(any(NodeAgent.class), anyList()))
        .thenReturn(ShellResponse.create(code, output));
  }

  private void verifyRemoved(String key) {
    ArgumentCaptor<RotateSshKeyInput> input = ArgumentCaptor.forClass(RotateSshKeyInput.class);
    verify(mockNodeAgentClient, times(2))
        .runRotateSshKey(eq(nodeAgent), input.capture(), anyString());
    List<RotateSshKeyInput> inputs = input.getAllValues();
    assertEquals("ec2-user", inputs.get(0).getSshUser());
    assertEquals("yugabyte", inputs.get(1).getSshUser());
    for (RotateSshKeyInput i : inputs) {
      assertEquals(key, i.getOldPublicKeyContent());
      assertTrue(i.getNewPublicKeyContent().isEmpty());
    }
  }

  private void verifyNothingRemoved() {
    verify(mockNodeAgentClient, never()).runRotateSshKey(any(), any(), any());
  }

  @Test
  public void testAwsStaleLaunchKeyIsRemovedForBothUsers() throws IOException {
    NodeDetails node = createUniverse(defaultProvider);
    mockImds(0, OLD_KEY + "\n");
    run(node);
    verifyRemoved(OLD_KEY);
    verify(mockAwsCloudImpl, never()).getLaunchKeyPairName(any(), any());
  }

  @Test
  public void testAwsCurrentLaunchKeyIsKept() throws IOException {
    NodeDetails node = createUniverse(defaultProvider);
    // Same key, another comment.
    mockImds(0, "ssh-rsa CURRENT launch-name\n");
    run(node);
    verifyNothingRemoved();
  }

  @Test
  public void testAwsWithoutImdsUsesTheKeyPairName() throws IOException {
    NodeDetails node = createUniverse(defaultProvider);
    createKey(defaultProvider, "old-key", OLD_KEY + "\n");
    mockImds(22, "");
    when(mockAwsCloudImpl.getLaunchKeyPairName(any(), any())).thenReturn("old-key");
    run(node);
    verifyRemoved(OLD_KEY + "\n");
  }

  @Test
  public void testAwsKeyPairThatIsNotAnAccessKeyIsKept() throws IOException {
    NodeDetails node = createUniverse(defaultProvider);
    mockImds(22, "");
    when(mockAwsCloudImpl.getLaunchKeyPairName(any(), any())).thenReturn("customer-key");
    run(node);
    verifyNothingRemoved();
  }

  @Test
  public void testLookupFailureFailsTheTask() throws IOException {
    NodeDetails node = createUniverse(defaultProvider);
    mockImds(22, "");
    when(mockAwsCloudImpl.getLaunchKeyPairName(any(), any()))
        .thenThrow(new RuntimeException("UnauthorizedOperation"));
    assertThrows(RuntimeException.class, () -> run(node));
    verifyNothingRemoved();
  }

  @Test
  public void testAzureImdsFailureFailsTheTask() throws IOException {
    NodeDetails node = createUniverse(azuProvider);
    mockImds(7, "connection refused");
    assertThrows(RuntimeException.class, () -> run(node));
    verify(mockNodeAgentClient, times(3)).executeCommand(any(NodeAgent.class), anyList());
    verifyNothingRemoved();
  }

  @Test
  public void testImdsReadIsRetried() throws IOException {
    NodeDetails node = createUniverse(defaultProvider);
    mockImds(7, "");
    when(mockNodeAgentClient.executeCommand(any(NodeAgent.class), anyList()))
        .thenReturn(ShellResponse.create(7, ""))
        .thenReturn(ShellResponse.create(0, OLD_KEY));
    run(node);
    verify(mockAwsCloudImpl, never()).getLaunchKeyPairName(any(), any());
    verifyRemoved(OLD_KEY);
  }

  @Test
  public void testCurrentKeyWithoutPublicKeyIsSkipped() throws IOException {
    NodeDetails node = createUniverse(defaultProvider);
    // An uploaded key: YBA keeps only its private key.
    AccessKey accessKey = AccessKey.getOrBadRequest(defaultProvider.getUuid(), "current-key");
    accessKey.getKeyInfo().publicKey = null;
    accessKey.save();
    mockImds(0, OLD_KEY);
    run(node);
    verify(mockNodeAgentClient, never()).executeCommand(any(NodeAgent.class), anyList());
    verifyNothingRemoved();
  }

  @Test
  public void testUnparseableCurrentKeyFailsWithoutRemoving() throws IOException {
    NodeDetails node = createUniverse(defaultProvider);
    Files.writeString(
        Path.of(
            AccessKey.getOrBadRequest(defaultProvider.getUuid(), "current-key")
                .getKeyInfo()
                .publicKey),
        "");
    mockImds(0, CURRENT_KEY);
    assertThrows(RuntimeException.class, () -> run(node));
    verifyNothingRemoved();
  }

  @Test
  public void testKeyOfTheNodesOwnProviderIsKept() throws IOException {
    // The node is in the cluster's second provider, which has its own access key.
    NodeDetails node = createUniverse(azuProvider);
    createKey(defaultProvider, "primary-key", "ssh-rsa PRIMARY primary\n");
    Universe.saveDetails(
        universeUUID,
        u -> {
          UserIntent intent = u.getUniverseDetails().getPrimaryCluster().userIntent;
          intent.provider = defaultProvider.getUuid().toString();
          intent.accessKeyCode = "primary-key";
          TestUtils.specificationProviderInitializer(intent, defaultProvider.getUuid())
              .setProviderType(CloudType.aws)
              .setAccessCode("primary-key");
          TestUtils.specificationProviderInitializer(intent, azuProvider.getUuid())
              .setProviderType(CloudType.azu)
              .setAccessCode("current-key");
        });
    mockImds(0, "[{\"keyData\":\"ssh-rsa CURRENT launch\"}]");
    run(node);
    verifyNothingRemoved();
  }

  @Test
  public void testImageDefaultUserWithoutOverride() throws IOException {
    NodeDetails node = createUniverse(defaultProvider, null);
    mockImds(0, OLD_KEY);
    run(node);
    ArgumentCaptor<RotateSshKeyInput> input = ArgumentCaptor.forClass(RotateSshKeyInput.class);
    verify(mockNodeAgentClient, times(2)).runRotateSshKey(any(), input.capture(), anyString());
    assertEquals("ec2-user", input.getAllValues().get(0).getSshUser());
  }

  @Test
  public void testAzureStaleLaunchKeyIsRemoved() throws IOException {
    NodeDetails node = createUniverse(azuProvider);
    mockImds(
        0,
        "[{\"keyData\":\""
            + OLD_KEY
            + "\\r\\n\",\"path\":\"/home/centos/.ssh/authorized_keys\"},"
            + "{\"keyData\":\"ssh-rsa CURRENT\",\"path\":\"/home/centos/.ssh/authorized_keys\"}]");
    run(node);
    verifyRemoved(OLD_KEY);
  }

  @Test
  public void testNoNodeAgentDoesNothing() throws IOException {
    NodeDetails node = createUniverse(defaultProvider);
    when(mockNodeAgentClient.maybeGetAndUpgrade(anyString())).thenReturn(Optional.empty());
    run(node);
    verify(mockNodeAgentClient, never()).executeCommand(any(NodeAgent.class), anyList());
    verifyNothingRemoved();
  }

  @Test
  public void testIsSameKeyIgnoresComments() {
    assertTrue(RemoveLaunchSshKey.isSameKey("ssh-rsa AAA a", "ssh-rsa AAA b\n"));
    assertFalse(RemoveLaunchSshKey.isSameKey("ssh-rsa AAA", "ssh-rsa BBB"));
    assertFalse(RemoveLaunchSshKey.isSameKey("not a key", "not a key"));
  }
}
