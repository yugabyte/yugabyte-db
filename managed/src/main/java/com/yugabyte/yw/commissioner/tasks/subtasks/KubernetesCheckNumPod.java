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
import java.util.ArrayList;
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
        waitWithinHelmTimeout("Pods with running containers", this::podsNotRunning);
        break;
      case WAIT_FOR_READY_RELEASE:
        waitWithinHelmTimeout("Ready release", this::releaseNotReady);
        break;
    }
  }

  /**
   * Polls every SLEEP_TIME seconds, within the universe's helm timeout (helm's own wait budget),
   * until notDone returns nothing left to wait for. A failed read counts as not done yet, so one
   * API error doesn't fail the wait.
   */
  private void waitWithinHelmTimeout(String what, Supplier<List<String>> notDone) {
    long timeoutSecs =
        kubernetesManagerFactory.getManager().getTimeoutSecs(taskParams().universeUUID);
    AtomicReference<List<String>> lastMissing = new AtomicReference<>(List.of());
    boolean done =
        new RetryTaskUntilCondition<>(
                () -> {
                  try {
                    return notDone.get();
                  } catch (CancellationException e) {
                    throw e;
                  } catch (RuntimeException e) {
                    LOG.info("Retrying {} after error: {}", what, e.getMessage());
                    return List.of(String.valueOf(e.getMessage()));
                  }
                },
                missing -> {
                  lastMissing.set(missing);
                  return missing.isEmpty();
                })
            .retryUntilCond(getSleepMultiplier() * SLEEP_TIME, timeoutSecs);
    if (!done) {
      throw new RuntimeException(
          String.format(
              "%s of release %s not reached within %d s: %s",
              what, taskParams().helmReleaseName, timeoutSecs, lastMissing.get()));
    }
  }

  // The release has podNum server pods, all with running containers. Pods being deleted, such as
  // those of a release a retry just reinstalled, and pods that have finished, such as a hook Job's,
  // are not server pods.
  private List<String> podsNotRunning() {
    List<Pod> pods =
        kubernetesManagerFactory
            .getManager()
            .getPodInfos(getConfig(), taskParams().helmReleaseName, taskParams().namespace)
            .stream()
            .filter(pod -> pod.getMetadata().getDeletionTimestamp() == null)
            .filter(pod -> !isFinished(pod))
            .collect(Collectors.toList());
    List<String> missing = new ArrayList<>();
    if (pods.size() != taskParams().podNum) {
      missing.add(String.format("%d of %d pods", pods.size(), taskParams().podNum));
    }
    pods.stream()
        .filter(pod -> !isRunning(pod))
        .forEach(pod -> missing.add(pod.getMetadata().getName() + " not running"));
    return missing;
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
  // service has an address.
  private List<String> releaseNotReady() {
    KubernetesManager kubernetesManager = kubernetesManagerFactory.getManager();
    List<String> missing = new ArrayList<>();
    Map<String, Integer> replicas =
        Map.of("yb-master", taskParams().masterNum, "yb-tserver", taskParams().tserverNum);
    replicas.forEach(
        (app, count) -> {
          // The chart renders no StatefulSet for a server type with 0 replicas.
          if (count > 0
              && !kubernetesManager.checkStatefulSetStatus(
                  getConfig(), taskParams().namespace, statefulSetSelector(app), count)) {
            missing.add(app + " StatefulSet not ready");
          }
        });
    kubernetesManager
        .getServices(getConfig(), taskParams().helmReleaseName, taskParams().namespace)
        .stream()
        .filter(KubernetesCheckNumPod::isLoadBalancerPending)
        .forEach(service -> missing.add(service.getMetadata().getName() + " has no address"));
    return missing;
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
