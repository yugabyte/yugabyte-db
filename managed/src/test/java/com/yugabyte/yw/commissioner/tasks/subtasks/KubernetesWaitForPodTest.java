// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.common.KubernetesManager;
import com.yugabyte.yw.common.KubernetesManagerFactory;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.config.impl.SettableRuntimeConfigFactory;
import com.yugabyte.yw.models.Universe;
import io.fabric8.kubernetes.api.model.Pod;
import io.fabric8.kubernetes.api.model.PodBuilder;
import java.time.Duration;
import java.util.Arrays;
import java.util.Collections;
import org.junit.Before;
import org.junit.Test;

public class KubernetesWaitForPodTest extends SubTaskBaseTest {

  // Polls at 0, 10, ..., 300 s with the default timeout.
  private static final int DEFAULT_POLLS = 31;

  private KubernetesManager mockKubernetesManager;
  private Universe universe;
  private TestKubernetesWaitForPod task;

  // Counts waits instead of sleeping; run() is called outside a TaskExecutor here.
  private static class TestKubernetesWaitForPod extends KubernetesWaitForPod {
    int waits = 0;

    TestKubernetesWaitForPod(
        BaseTaskDependencies baseTaskDependencies,
        KubernetesManagerFactory kubernetesManagerFactory) {
      super(baseTaskDependencies, kubernetesManagerFactory);
    }

    @Override
    protected void waitFor(Duration duration) {
      waits++;
    }
  }

  @Before
  public void setUp() {
    super.setUp();
    mockKubernetesManager = mock(KubernetesManager.class);
    KubernetesManagerFactory mockFactory = mock(KubernetesManagerFactory.class);
    when(mockFactory.getManager()).thenReturn(mockKubernetesManager);
    task =
        new TestKubernetesWaitForPod(
            app.injector().instanceOf(BaseTaskDependencies.class), mockFactory);
    KubernetesWaitForPod.Params params = new KubernetesWaitForPod.Params();
    params.commandType = KubernetesWaitForPod.CommandType.WAIT_FOR_POD;
    params.namespace = "test-ns";
    params.podName = "yb-tserver-0";
    params.config = Collections.emptyMap();
    universe = ModelFactory.createUniverse(defaultCustomer.getId());
    params.universeUUID = universe.getUniverseUUID();
    task.initialize(params);
  }

  private static Pod pod(boolean ready) {
    String status = ready ? "True" : "False";
    return new PodBuilder()
        .withNewMetadata()
        .withName("yb-tserver-0")
        .endMetadata()
        .withNewStatus()
        .withPhase("Running")
        .addNewCondition()
        .withType("ContainersReady")
        .withStatus(status)
        .endCondition()
        .addNewCondition()
        .withType("Ready")
        .withStatus(status)
        .endCondition()
        .endStatus()
        .build();
  }

  @Test
  public void testReadyOnFirstPoll() {
    when(mockKubernetesManager.getPodObject(any(), anyString(), anyString())).thenReturn(pod(true));
    task.run();
    verify(mockKubernetesManager, times(1)).getPodObject(any(), anyString(), anyString());
    assertEquals(0, task.waits);
  }

  // A pod whose database container runs but another container is not ready.
  @Test
  public void testNeverReadyFails() {
    when(mockKubernetesManager.getPodObject(any(), anyString(), anyString()))
        .thenReturn(pod(false));
    RuntimeException e = assertThrows(RuntimeException.class, () -> task.run());
    assertTrue(e.getMessage(), e.getMessage().contains("creation taking too long"));
    verify(mockKubernetesManager, times(DEFAULT_POLLS))
        .getPodObject(any(), anyString(), anyString());
    assertEquals(DEFAULT_POLLS - 1, task.waits);
  }

  private void assertNeverReadyPolls(String timeout, int polls) {
    app.injector()
        .instanceOf(SettableRuntimeConfigFactory.class)
        .forUniverse(universe)
        .setValue(UniverseConfKeys.k8sWaitForPodTimeout.getKey(), timeout);
    when(mockKubernetesManager.getPodObject(any(), anyString(), anyString()))
        .thenReturn(pod(false));
    RuntimeException e = assertThrows(RuntimeException.class, () -> task.run());
    // The message reports the time of the last poll: polls are 10 s apart.
    assertTrue(
        e.getMessage(), e.getMessage().contains("not ready after " + (polls - 1) * 10 + " s"));
    verify(mockKubernetesManager, times(polls)).getPodObject(any(), anyString(), anyString());
    assertEquals(polls - 1, task.waits);
  }

  @Test
  public void testConfiguredTimeoutSetsPolls() {
    assertNeverReadyPolls("30 s", 4);
  }

  // A timeout that is not a multiple of the poll interval rounds up, never down.
  @Test
  public void testTimeoutRoundsUpToNextPoll() {
    assertNeverReadyPolls("25 s", 4);
  }

  @Test
  public void testTimeoutUnderPollIntervalWaitsOnce() {
    assertNeverReadyPolls("5 s", 2);
  }

  // Sub-second parts of the timeout also round up.
  @Test
  public void testSubSecondTimeoutRoundsUp() {
    assertNeverReadyPolls("500 ms", 2);
  }

  @Test
  public void testFractionalSecondsPastPollRoundUp() {
    assertNeverReadyPolls("10500 ms", 3);
  }

  @Test
  public void testPodNotFoundFails() {
    when(mockKubernetesManager.getPodObject(any(), anyString(), anyString())).thenReturn(null);
    assertThrows(RuntimeException.class, () -> task.run());
  }

  @Test
  public void testApiErrorsUntilTimeoutFail() {
    when(mockKubernetesManager.getPodObject(any(), anyString(), anyString()))
        .thenThrow(new RuntimeException("connection refused"));
    RuntimeException e = assertThrows(RuntimeException.class, () -> task.run());
    assertTrue(e.getMessage(), e.getMessage().contains("creation taking too long"));
  }

  // The last poll is at the deadline, with no sleep after it.
  @Test
  public void testReadyOnLastPollSucceeds() {
    Pod notReady = pod(false);
    Pod[] rest = new Pod[DEFAULT_POLLS - 1];
    Arrays.fill(rest, notReady);
    rest[DEFAULT_POLLS - 2] = pod(true);
    when(mockKubernetesManager.getPodObject(any(), anyString(), anyString()))
        .thenReturn(notReady, rest);
    task.run();
    verify(mockKubernetesManager, times(DEFAULT_POLLS))
        .getPodObject(any(), anyString(), anyString());
    assertEquals(DEFAULT_POLLS - 1, task.waits);
  }
}
