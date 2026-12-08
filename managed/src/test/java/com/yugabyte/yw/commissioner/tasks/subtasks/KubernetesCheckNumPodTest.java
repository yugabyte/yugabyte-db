// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyInt;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.ArgumentMatchers.contains;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.atLeast;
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

  // Skips the sleeps; run() is called outside a TaskExecutor here.
  private static class TestKubernetesCheckNumPod extends KubernetesCheckNumPod {
    TestKubernetesCheckNumPod(
        BaseTaskDependencies baseTaskDependencies,
        KubernetesManagerFactory kubernetesManagerFactory) {
      super(baseTaskDependencies, kubernetesManagerFactory);
    }

    @Override
    protected void waitFor(Duration duration) {}

    @Override
    public int getSleepMultiplier() {
      return 0;
    }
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

  // The release waits poll on wall-clock time: a 0 s timeout makes one attempt, and a short one
  // retries (without sleeping) until the stubs reach their last answer.
  private void init(KubernetesCheckNumPod.CommandType commandType, long timeoutSecs) {
    KubernetesCheckNumPod.Params params = new KubernetesCheckNumPod.Params();
    params.commandType = commandType;
    params.helmReleaseName = "test-release";
    params.namespace = "test-ns";
    params.podNum = 2;
    params.masterNum = 1;
    params.tserverNum = 1;
    params.newNamingStyle = true;
    params.config = Collections.emptyMap();
    task.initialize(params);
    when(mockKubernetesManager.getTimeoutSecs(any())).thenReturn(timeoutSecs);
  }

  private static Pod pod(String name, String phase, boolean running, boolean terminating) {
    return new PodBuilder()
        .withNewMetadata()
        .withName(name)
        .withDeletionTimestamp(terminating ? "2026-12-04T00:00:00Z" : null)
        .endMetadata()
        .withNewStatus()
        .withPhase(phase)
        .addNewContainerStatus()
        .withName("yb-tserver")
        .withState(
            running
                ? new ContainerStateBuilder().withNewRunning().endRunning().build()
                : new ContainerStateBuilder().withNewWaiting().endWaiting().build())
        .endContainerStatus()
        .endStatus()
        .build();
  }

  private static Pod running(String name) {
    return pod(name, "Running", true, false);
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
  public void testRunningPodsRetriesUntilRunning() {
    init(KubernetesCheckNumPod.CommandType.WAIT_FOR_RUNNING_PODS, 2);
    List<Pod> starting =
        List.of(running("yb-master-0"), pod("yb-tserver-0", "Pending", false, false));
    when(mockKubernetesManager.getPodInfos(any(), anyString(), anyString()))
        .thenReturn(starting, starting, List.of(running("yb-master-0"), running("yb-tserver-0")));
    task.run();
    verify(mockKubernetesManager, atLeast(3)).getPodInfos(any(), anyString(), anyString());
  }

  // A transient API error counts as not done yet instead of failing the wait.
  @Test
  public void testRunningPodsRetriesAfterReadError() {
    init(KubernetesCheckNumPod.CommandType.WAIT_FOR_RUNNING_PODS, 2);
    when(mockKubernetesManager.getPodInfos(any(), anyString(), anyString()))
        .thenThrow(new RuntimeException("connection refused"))
        .thenReturn(List.of(running("yb-master-0"), running("yb-tserver-0")));
    task.run();
  }

  // A retry reinstalls the release while the old pods, same names and count, are still being
  // deleted, and a hook Job's pod carries the release label too: neither is a server pod.
  @Test
  public void testTerminatingAndFinishedPodsDoNotCount() {
    init(KubernetesCheckNumPod.CommandType.WAIT_FOR_RUNNING_PODS, 0);
    when(mockKubernetesManager.getPodInfos(any(), anyString(), anyString()))
        .thenReturn(
            List.of(
                pod("yb-master-0", "Running", true, true),
                pod("yb-tserver-0", "Running", true, true),
                pod("setup-credentials-abc", "Succeeded", false, false)));
    RuntimeException e = assertThrows(RuntimeException.class, () -> task.run());
    assertTrue(e.getMessage(), e.getMessage().contains("not reached within 0 s"));
  }

  @Test
  public void testPodsNeverRunningFails() {
    init(KubernetesCheckNumPod.CommandType.WAIT_FOR_RUNNING_PODS, 0);
    when(mockKubernetesManager.getPodInfos(any(), anyString(), anyString()))
        .thenReturn(List.of(running("yb-master-0"), pod("yb-tserver-0", "Pending", false, false)));
    RuntimeException e = assertThrows(RuntimeException.class, () -> task.run());
    assertTrue(e.getMessage(), e.getMessage().contains("not reached within 0 s"));
  }

  @Test
  public void testReadyReleaseChecksEachStatefulSetAndLoadBalancer() {
    init(KubernetesCheckNumPod.CommandType.WAIT_FOR_READY_RELEASE, 0);
    when(mockKubernetesManager.checkStatefulSetStatus(any(), anyString(), anyString(), anyInt()))
        .thenReturn(true);
    when(mockKubernetesManager.getServices(any(), anyString(), anyString()))
        .thenReturn(
            List.of(
                service("yb-tserver-service", "LoadBalancer", true),
                service("yb-tservers", "ClusterIP", false)));
    task.run();
    verify(mockKubernetesManager)
        .checkStatefulSetStatus(
            any(),
            eq("test-ns"),
            eq("app.kubernetes.io/name=yb-master,release=test-release"),
            eq(1));
    verify(mockKubernetesManager)
        .checkStatefulSetStatus(
            any(),
            eq("test-ns"),
            eq("app.kubernetes.io/name=yb-tserver,release=test-release"),
            eq(1));
  }

  @Test
  public void testReadyReleaseFailsWhileStatefulSetNotReady() {
    init(KubernetesCheckNumPod.CommandType.WAIT_FOR_READY_RELEASE, 0);
    when(mockKubernetesManager.checkStatefulSetStatus(
            any(), anyString(), contains("yb-tserver"), anyInt()))
        .thenReturn(false);
    when(mockKubernetesManager.checkStatefulSetStatus(
            any(), anyString(), contains("yb-master"), anyInt()))
        .thenReturn(true);
    RuntimeException e = assertThrows(RuntimeException.class, () -> task.run());
    assertTrue(e.getMessage(), e.getMessage().contains("not reached within 0 s"));
  }

  @Test
  public void testReadyReleaseWaitsForLoadBalancerAddress() {
    init(KubernetesCheckNumPod.CommandType.WAIT_FOR_READY_RELEASE, 2);
    when(mockKubernetesManager.checkStatefulSetStatus(any(), anyString(), anyString(), anyInt()))
        .thenReturn(true);
    List<Service> pending = List.of(service("yb-tserver-service", "LoadBalancer", false));
    when(mockKubernetesManager.getServices(any(), anyString(), anyString()))
        .thenReturn(pending, pending, List.of(service("yb-tserver-service", "LoadBalancer", true)));
    task.run();
    verify(mockKubernetesManager, atLeast(3)).getServices(any(), anyString(), anyString());
  }

  @Test
  public void testLoadBalancerNeverAddressedFails() {
    init(KubernetesCheckNumPod.CommandType.WAIT_FOR_READY_RELEASE, 0);
    when(mockKubernetesManager.checkStatefulSetStatus(any(), anyString(), anyString(), anyInt()))
        .thenReturn(true);
    when(mockKubernetesManager.getServices(any(), anyString(), anyString()))
        .thenReturn(List.of(service("yb-master-ui", "LoadBalancer", false)));
    RuntimeException e = assertThrows(RuntimeException.class, () -> task.run());
    assertTrue(e.getMessage(), e.getMessage().contains("not reached within 0 s"));
  }

  // Helm treats a LoadBalancer with external IPs as ready before it has an ingress.
  @Test
  public void testLoadBalancerWithExternalIpsCountsAsAddressed() {
    init(KubernetesCheckNumPod.CommandType.WAIT_FOR_READY_RELEASE, 0);
    when(mockKubernetesManager.checkStatefulSetStatus(any(), anyString(), anyString(), anyInt()))
        .thenReturn(true);
    Service withExternalIp = service("yb-tserver-service", "LoadBalancer", false);
    withExternalIp.getSpec().setExternalIPs(List.of("192.0.2.10"));
    when(mockKubernetesManager.getServices(any(), anyString(), anyString()))
        .thenReturn(List.of(withExternalIp));
    task.run();
  }

  // A read error is retried, and when the wait runs out the last one is the timeout's cause.
  @Test
  public void testTimeoutKeepsLastReadErrorAsCause() {
    init(KubernetesCheckNumPod.CommandType.WAIT_FOR_READY_RELEASE, 0);
    when(mockKubernetesManager.checkStatefulSetStatus(any(), anyString(), anyString(), anyInt()))
        .thenThrow(new RuntimeException("statefulsets is forbidden"));
    RuntimeException e = assertThrows(RuntimeException.class, () -> task.run());
    assertTrue(e.getMessage(), e.getMessage().contains("not reached within 0 s"));
    assertEquals("statefulsets is forbidden", e.getCause().getMessage());
  }

  // An unsupported operation can't succeed on a retry, so it fails the wait at once.
  @Test
  public void testUnsupportedOperationFailsAtOnce() {
    init(KubernetesCheckNumPod.CommandType.WAIT_FOR_READY_RELEASE, 2);
    when(mockKubernetesManager.checkStatefulSetStatus(any(), anyString(), anyString(), anyInt()))
        .thenThrow(new UnsupportedOperationException("Not implemented"));
    assertThrows(UnsupportedOperationException.class, () -> task.run());
    verify(mockKubernetesManager, times(1))
        .checkStatefulSetStatus(any(), anyString(), anyString(), anyInt());
  }
}
