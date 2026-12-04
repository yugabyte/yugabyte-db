// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks;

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
import io.fabric8.kubernetes.api.model.ContainerStateBuilder;
import io.fabric8.kubernetes.api.model.Pod;
import io.fabric8.kubernetes.api.model.PodBuilder;
import io.fabric8.kubernetes.api.model.Service;
import io.fabric8.kubernetes.api.model.ServiceBuilder;
import java.time.Duration;
import java.util.Collections;
import java.util.List;
import org.junit.Before;
import org.junit.Test;

public class KubernetesCheckNumPodTest extends SubTaskBaseTest {

  private static final int MAX_POLLS = 10;

  private KubernetesManager mockKubernetesManager;
  private KubernetesCheckNumPod task;

  // Skips the sleep; run() is called outside a TaskExecutor here.
  private static class TestKubernetesCheckNumPod extends KubernetesCheckNumPod {
    TestKubernetesCheckNumPod(
        BaseTaskDependencies baseTaskDependencies,
        KubernetesManagerFactory kubernetesManagerFactory) {
      super(baseTaskDependencies, kubernetesManagerFactory);
    }

    @Override
    protected void waitFor(Duration duration) {}
  }

  @Before
  public void setUp() {
    super.setUp();
    mockKubernetesManager = mock(KubernetesManager.class);
    KubernetesManagerFactory mockFactory = mock(KubernetesManagerFactory.class);
    when(mockFactory.getManager()).thenReturn(mockKubernetesManager);
    task =
        new TestKubernetesCheckNumPod(
            app.injector().instanceOf(BaseTaskDependencies.class), mockFactory);
    KubernetesCheckNumPod.Params params = new KubernetesCheckNumPod.Params();
    params.commandType = KubernetesCheckNumPod.CommandType.WAIT_FOR_PODS;
    params.helmReleaseName = "test-release";
    params.namespace = "test-ns";
    params.podNum = 2;
    params.config = Collections.emptyMap();
    task.initialize(params);
  }

  @Test
  public void testCountNeverMatchesFails() {
    when(mockKubernetesManager.getPodInfos(any(), anyString(), anyString()))
        .thenReturn(List.of(new Pod()));
    RuntimeException e = assertThrows(RuntimeException.class, () -> task.run());
    assertTrue(e.getMessage(), e.getMessage().contains("start taking too long"));
    verify(mockKubernetesManager, times(MAX_POLLS)).getPodInfos(any(), anyString(), anyString());
  }

  // Count matching on the last allowed poll must succeed; the old iters >= MAX guard threw here.
  @Test
  public void testCountMatchesOnLastPollSucceeds() {
    List<Pod> one = List.of(new Pod());
    when(mockKubernetesManager.getPodInfos(any(), anyString(), anyString()))
        .thenReturn(one, one, one, one, one, one, one, one, one, List.of(new Pod(), new Pod()));
    task.run();
    verify(mockKubernetesManager, times(MAX_POLLS)).getPodInfos(any(), anyString(), anyString());
  }

  private void initLoadBalancerWait() {
    KubernetesCheckNumPod.Params params = new KubernetesCheckNumPod.Params();
    params.commandType = KubernetesCheckNumPod.CommandType.WAIT_FOR_READY_RELEASE;
    params.helmReleaseName = "test-release";
    params.namespace = "test-ns";
    params.config = Collections.emptyMap();
    task.initialize(params);
    // 20 s at 10 s per poll: polls at 0, 10 and 20 s.
    when(mockKubernetesManager.getTimeoutSecs(any())).thenReturn(20L);
  }

  private static Service service(String name, String type, boolean hasIngress) {
    ServiceBuilder builder =
        new ServiceBuilder()
            .withNewMetadata()
            .withName(name)
            .endMetadata()
            .withNewSpec()
            .withType(type)
            .endSpec();
    if (hasIngress) {
      builder
          .withNewStatus()
          .withNewLoadBalancer()
          .addNewIngress()
          .withIp("10.0.0.1")
          .endIngress()
          .endLoadBalancer()
          .endStatus();
    }
    return builder.build();
  }

  @Test
  public void testLoadBalancerAddressedOnLastPollSucceeds() {
    initLoadBalancerWait();
    List<Service> pending =
        List.of(
            service("yb-tserver-service", "LoadBalancer", false),
            service("yb-tservers", "ClusterIP", false));
    when(mockKubernetesManager.getServices(any(), anyString(), anyString()))
        .thenReturn(pending, pending, List.of(service("yb-tserver-service", "LoadBalancer", true)));
    task.run();
    verify(mockKubernetesManager, times(3)).getServices(any(), anyString(), anyString());
  }

  @Test
  public void testLoadBalancerNeverAddressedFails() {
    initLoadBalancerWait();
    when(mockKubernetesManager.getServices(any(), anyString(), anyString()))
        .thenReturn(List.of(service("yb-master-ui", "LoadBalancer", false)));
    RuntimeException e = assertThrows(RuntimeException.class, () -> task.run());
    assertTrue(e.getMessage(), e.getMessage().contains("[yb-master-ui]"));
    verify(mockKubernetesManager, times(3)).getServices(any(), anyString(), anyString());
  }

  private void initRunningPodsWait(int podNum) {
    KubernetesCheckNumPod.Params params = new KubernetesCheckNumPod.Params();
    params.commandType = KubernetesCheckNumPod.CommandType.WAIT_FOR_RUNNING_PODS;
    params.helmReleaseName = "test-release";
    params.namespace = "test-ns";
    params.podNum = podNum;
    params.config = Collections.emptyMap();
    task.initialize(params);
    // 20 s at 10 s per poll: polls at 0, 10 and 20 s.
    when(mockKubernetesManager.getTimeoutSecs(any())).thenReturn(20L);
  }

  @Test
  public void testReadyReleaseWaitsForReadyPods() {
    KubernetesCheckNumPod.Params params = new KubernetesCheckNumPod.Params();
    params.commandType = KubernetesCheckNumPod.CommandType.WAIT_FOR_READY_RELEASE;
    params.helmReleaseName = "test-release";
    params.namespace = "test-ns";
    params.podNum = 1;
    params.config = Collections.emptyMap();
    task.initialize(params);
    when(mockKubernetesManager.getTimeoutSecs(any())).thenReturn(0L);
    // Running but not Ready: the probe has not passed yet.
    when(mockKubernetesManager.getPodInfos(any(), anyString(), anyString()))
        .thenReturn(List.of(pod("yb-tserver-0", true, false)));
    RuntimeException e = assertThrows(RuntimeException.class, () -> task.run());
    assertTrue(e.getMessage(), e.getMessage().contains("not ready: [yb-tserver-0]"));
  }

  private static Pod pod(String name, boolean running, boolean terminating) {
    PodBuilder builder =
        new PodBuilder()
            .withNewMetadata()
            .withName(name)
            .withDeletionTimestamp(terminating ? "2026-12-04T00:00:00Z" : null)
            .endMetadata()
            .withNewStatus()
            .withPhase(running ? "Running" : "Pending")
            .addNewContainerStatus()
            .withName("yb-tserver")
            .withState(
                running
                    ? new ContainerStateBuilder().withNewRunning().endRunning().build()
                    : new ContainerStateBuilder().withNewWaiting().endWaiting().build())
            .endContainerStatus()
            .endStatus();
    return builder.build();
  }

  @Test
  public void testRunningPodsOnLastPollSucceeds() {
    initRunningPodsWait(2);
    List<Pod> starting =
        List.of(pod("yb-master-0", true, false), pod("yb-tserver-0", false, false));
    when(mockKubernetesManager.getPodInfos(any(), anyString(), anyString()))
        .thenReturn(
            starting,
            starting,
            List.of(pod("yb-master-0", true, false), pod("yb-tserver-0", true, false)));
    task.run();
    verify(mockKubernetesManager, times(3)).getPodInfos(any(), anyString(), anyString());
  }

  // A retry reinstalls the release while the old pods, same names and count, are still being
  // deleted; they must not satisfy the wait.
  @Test
  public void testTerminatingPodsDoNotCount() {
    initRunningPodsWait(1);
    when(mockKubernetesManager.getPodInfos(any(), anyString(), anyString()))
        .thenReturn(List.of(pod("yb-tserver-0", true, true)));
    RuntimeException e = assertThrows(RuntimeException.class, () -> task.run());
    assertTrue(e.getMessage(), e.getMessage().contains("0 of 1 pods"));
    verify(mockKubernetesManager, times(3)).getPodInfos(any(), anyString(), anyString());
  }

  @Test
  public void testPodsNeverRunningFails() {
    initRunningPodsWait(1);
    when(mockKubernetesManager.getPodInfos(any(), anyString(), anyString()))
        .thenReturn(List.of(pod("yb-tserver-0", false, false)));
    RuntimeException e = assertThrows(RuntimeException.class, () -> task.run());
    assertTrue(e.getMessage(), e.getMessage().contains("not running: [yb-tserver-0]"));
  }
}
