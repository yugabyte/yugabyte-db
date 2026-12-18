/*
 * Copyright 2019 YugabyteDB, Inc. and Contributors
 *
 * Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
 * may not use this file except in compliance with the License. You
 * may obtain a copy of the License at
 *
 *     https://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt
 */

package com.yugabyte.yw.commissioner.tasks.subtasks;

import com.google.inject.Inject;
import com.yugabyte.yw.commissioner.AbstractTaskBase;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.UserTaskDetails;
import com.yugabyte.yw.common.KubernetesManager;
import com.yugabyte.yw.common.KubernetesManagerFactory;
import com.yugabyte.yw.common.RetryTaskUntilCondition;
import com.yugabyte.yw.forms.AbstractTaskParams;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.helpers.CloudInfoInterface;
import io.fabric8.kubernetes.api.model.Pod;
import io.fabric8.kubernetes.api.model.PodStatus;
import io.fabric8.kubernetes.api.model.Service;
import java.time.Duration;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import java.util.concurrent.CancellationException;
import java.util.concurrent.atomic.AtomicReference;
import java.util.function.Supplier;
import java.util.stream.Collectors;
import org.apache.commons.collections4.CollectionUtils;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;

public class KubernetesCheckNumPod extends AbstractTaskBase {
  private static final Logger LOG = LoggerFactory.getLogger(KubernetesCheckNumPod.class);

  public enum CommandType {
    WAIT_FOR_PODS,
    WAIT_FOR_RUNNING_PODS,
    WAIT_FOR_READY_RELEASE;

    public String getSubTaskGroupName() {
      switch (this) {
        case WAIT_FOR_PODS:
        case WAIT_FOR_RUNNING_PODS:
        case WAIT_FOR_READY_RELEASE:
          return UserTaskDetails.SubTaskGroupType.KubernetesCheckNumPod.name();
      }
      return null;
    }
  }

  private final KubernetesManagerFactory kubernetesManagerFactory;

  @Inject
  protected KubernetesCheckNumPod(
      BaseTaskDependencies baseTaskDependencies,
      KubernetesManagerFactory kubernetesManagerFactory) {
    super(baseTaskDependencies);
    this.kubernetesManagerFactory = kubernetesManagerFactory;
  }

  // Number of iterations to wait for the pod to come up.
  private static final int MAX_ITERS = 10;

  // Time to sleep on each iteration of the pod to come up.
  private static final int SLEEP_TIME = 10;

  public static class Params extends AbstractTaskParams {
    public UUID providerUUID;
    public CommandType commandType;
    public UUID universeUUID;
    public String helmReleaseName;
    public String namespace;
    public int podNum = 0;
    // WAIT_FOR_READY_RELEASE: the replicas of the release's master and tserver StatefulSets.
    public int masterNum = 0;
    public int tserverNum = 0;
    public boolean newNamingStyle = false;
    public Map<String, String> config = null;
  }

  protected KubernetesCheckNumPod.Params taskParams() {
    return (KubernetesCheckNumPod.Params) taskParams;
  }

  @Override
  public void run() {
    // TODO: add checks for the shell process handler return values.
    switch (taskParams().commandType) {
      case WAIT_FOR_PODS:
        int iters = 0;
        boolean status;
        do {
          status = waitForPods();
          iters++;
          if (status) {
            break;
          }
          waitFor(Duration.ofSeconds(getSleepMultiplier() * SLEEP_TIME));
        } while (!status && iters < MAX_ITERS);
        if (!status) {
          throw new RuntimeException("Pods' start taking too long.");
        }
        break;
      case WAIT_FOR_RUNNING_PODS:
        waitWithinHelmTimeout("Pods with running containers", this::waitForRunningPods);
        break;
      case WAIT_FOR_READY_RELEASE:
        waitWithinHelmTimeout("Ready release", this::waitForReadyRelease);
        break;
    }
  }

  /**
   * Polls check every SLEEP_TIME seconds, within the universe's helm timeout (helm's own wait
   * budget), until it returns true. A failed read counts as not done yet, so one API error doesn't
   * fail the wait; the last one becomes the timeout's cause. An unsupported operation can't succeed
   * on a retry, so it fails the wait at once.
   */
  private void waitWithinHelmTimeout(String what, Supplier<Boolean> check) {
    long timeoutSecs =
        kubernetesManagerFactory.getManager().getTimeoutSecs(taskParams().universeUUID);
    AtomicReference<RuntimeException> lastError = new AtomicReference<>();
    boolean done =
        new RetryTaskUntilCondition<>(
                () -> {
                  try {
                    boolean ready = check.get();
                    lastError.set(null);
                    return ready;
                  } catch (CancellationException | UnsupportedOperationException e) {
                    throw e;
                  } catch (RuntimeException e) {
                    LOG.info("Retrying {} after error: {}", what, e.getMessage());
                    lastError.set(e);
                    return false;
                  }
                },
                ready -> ready)
            .retryUntilCond(getSleepMultiplier() * SLEEP_TIME, timeoutSecs);
    if (!done) {
      throw new RuntimeException(
          String.format(
              "%s of release %s not reached within %d s",
              what, taskParams().helmReleaseName, timeoutSecs),
          lastError.get());
    }
  }

  // Whether the release has podNum server pods, all with running containers. Pods being deleted,
  // such as those of a release a retry just reinstalled, and pods that have finished, such as a
  // hook Job's, are not server pods.
  private boolean waitForRunningPods() {
    List<Pod> pods =
        kubernetesManagerFactory
            .getManager()
            .getPodInfos(getConfig(), taskParams().helmReleaseName, taskParams().namespace)
            .stream()
            .filter(pod -> pod.getMetadata().getDeletionTimestamp() == null)
            .filter(pod -> !isFinished(pod))
            .collect(Collectors.toList());
    List<String> notRunning =
        pods.stream()
            .filter(pod -> !isRunning(pod))
            .map(pod -> pod.getMetadata().getName())
            .collect(Collectors.toList());
    if (pods.size() == taskParams().podNum && notRunning.isEmpty()) {
      return true;
    }
    LOG.info(
        "Release {}: {} of {} pods, not running: {}",
        taskParams().helmReleaseName,
        pods.size(),
        taskParams().podNum,
        notRunning);
    return false;
  }

  private static boolean isFinished(Pod pod) {
    String phase = pod.getStatus() == null ? null : pod.getStatus().getPhase();
    return "Succeeded".equals(phase) || "Failed".equals(phase);
  }

  private static boolean isRunning(Pod pod) {
    PodStatus status = pod.getStatus();
    return status != null
        && "Running".equals(status.getPhase())
        && CollectionUtils.isNotEmpty(status.getContainerStatuses())
        && status.getContainerStatuses().stream()
            .allMatch(c -> c.getState() != null && c.getState().getRunning() != null);
  }

  // What helm --wait checks: each StatefulSet has all its replicas ready, and every LoadBalancer
  // service has an address. The chart renders no StatefulSet for a server type with 0 replicas.
  private boolean waitForReadyRelease() {
    KubernetesManager kubernetesManager = kubernetesManagerFactory.getManager();
    if (taskParams().masterNum > 0
        && !kubernetesManager.checkStatefulSetStatus(
            getConfig(),
            taskParams().namespace,
            statefulSetSelector("yb-master"),
            taskParams().masterNum)) {
      LOG.info("Release {}: yb-master StatefulSet not ready", taskParams().helmReleaseName);
      return false;
    }
    if (taskParams().tserverNum > 0
        && !kubernetesManager.checkStatefulSetStatus(
            getConfig(),
            taskParams().namespace,
            statefulSetSelector("yb-tserver"),
            taskParams().tserverNum)) {
      LOG.info("Release {}: yb-tserver StatefulSet not ready", taskParams().helmReleaseName);
      return false;
    }
    List<String> pending =
        kubernetesManager
            .getServices(getConfig(), taskParams().helmReleaseName, taskParams().namespace)
            .stream()
            .filter(KubernetesCheckNumPod::isLoadBalancerPending)
            .map(service -> service.getMetadata().getName())
            .collect(Collectors.toList());
    if (!pending.isEmpty()) {
      LOG.info(
          "Release {}: LoadBalancer services without an address: {}",
          taskParams().helmReleaseName,
          pending);
      return false;
    }
    return true;
  }

  // The same selector KubernetesManager.deleteUnusedPVCs uses for a release's StatefulSet.
  private String statefulSetSelector(String app) {
    return String.format(
        "%s=%s,release=%s",
        taskParams().newNamingStyle ? "app.kubernetes.io/name" : "app",
        app,
        taskParams().helmReleaseName);
  }

  // Same test as helm's: a LoadBalancer service is ready once it has external IPs or an ingress.
  private static boolean isLoadBalancerPending(Service service) {
    if (service.getSpec() == null || !"LoadBalancer".equals(service.getSpec().getType())) {
      return false;
    }
    if (CollectionUtils.isNotEmpty(service.getSpec().getExternalIPs())) {
      return false;
    }
    return service.getStatus() == null
        || service.getStatus().getLoadBalancer() == null
        || CollectionUtils.isEmpty(service.getStatus().getLoadBalancer().getIngress());
  }

  private Map<String, String> getConfig() {
    if (taskParams().config != null) {
      return taskParams().config;
    }
    return CloudInfoInterface.fetchEnvVars(Provider.getOrBadRequest(taskParams().providerUUID));
  }

  // Wait for the correct number of pods to be in the call.
  private boolean waitForPods() {
    List<Pod> pods =
        kubernetesManagerFactory
            .getManager()
            .getPodInfos(getConfig(), taskParams().helmReleaseName, taskParams().namespace);
    if (pods.size() == taskParams().podNum) {
      return true;
    } else {
      return false;
    }
  }
}
