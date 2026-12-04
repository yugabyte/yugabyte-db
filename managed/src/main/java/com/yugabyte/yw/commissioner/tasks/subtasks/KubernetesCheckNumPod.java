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
import com.yugabyte.yw.common.KubernetesManagerFactory;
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
import java.util.function.Predicate;
import java.util.function.Supplier;
import java.util.stream.Collectors;
import javax.annotation.Nullable;
import org.apache.commons.collections4.CollectionUtils;

public class KubernetesCheckNumPod extends AbstractTaskBase {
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
        waitWithinHelmTimeout(
            "Running pods", () -> describePodsNot("running", KubernetesCheckNumPod::isRunning));
        break;
      case WAIT_FOR_READY_RELEASE:
        waitWithinHelmTimeout(
            "Ready release",
            () -> {
              String pods = describePodsNot("ready", KubernetesCheckNumPod::isReady);
              return pods != null ? pods : describeLoadBalancersPending();
            });
        break;
    }
  }

  /**
   * Polls every SLEEP_TIME seconds, within the helm timeout of the universe (what helm's own wait
   * would have had), until notDone returns null. notDone describes what is still missing.
   */
  private void waitWithinHelmTimeout(String what, Supplier<String> notDone) {
    long timeoutSecs =
        kubernetesManagerFactory.getManager().getTimeoutSecs(taskParams().universeUUID);
    String missing = null;
    for (long i = 0; i <= (timeoutSecs + SLEEP_TIME - 1) / SLEEP_TIME; i++) {
      if (i > 0) {
        waitFor(Duration.ofSeconds(getSleepMultiplier() * SLEEP_TIME));
      }
      missing = notDone.get();
      if (missing == null) {
        return;
      }
    }
    throw new RuntimeException(
        String.format(
            "%s of release %s not reached after %d s: %s",
            what, taskParams().helmReleaseName, timeoutSecs, missing));
  }

  // Null once the release has podNum pods, none being deleted, all matching the state. Pods being
  // deleted, such as those of a release a retry just reinstalled, don't count.
  @Nullable
  private String describePodsNot(String state, Predicate<Pod> inState) {
    List<Pod> pods =
        kubernetesManagerFactory
            .getManager()
            .getPodInfos(getConfig(), taskParams().helmReleaseName, taskParams().namespace)
            .stream()
            .filter(pod -> pod.getMetadata().getDeletionTimestamp() == null)
            .collect(Collectors.toList());
    List<String> notInState =
        pods.stream()
            .filter(inState.negate())
            .map(pod -> pod.getMetadata().getName())
            .collect(Collectors.toList());
    if (pods.size() == taskParams().podNum && notInState.isEmpty()) {
      return null;
    }
    return String.format(
        "%d of %d pods, not %s: %s", pods.size(), taskParams().podNum, state, notInState);
  }

  private static boolean isRunning(Pod pod) {
    PodStatus status = pod.getStatus();
    return status != null
        && "Running".equals(status.getPhase())
        && CollectionUtils.isNotEmpty(status.getContainerStatuses())
        && status.getContainerStatuses().stream()
            .allMatch(c -> c.getState() != null && c.getState().getRunning() != null);
  }

  // What a StatefulSet counts as a ready replica, which is what helm's wait reads.
  private static boolean isReady(Pod pod) {
    return pod.getStatus() != null
        && CollectionUtils.emptyIfNull(pod.getStatus().getConditions()).stream()
            .anyMatch(c -> "Ready".equals(c.getType()) && "True".equals(c.getStatus()));
  }

  @Nullable
  private String describeLoadBalancersPending() {
    List<String> pending =
        kubernetesManagerFactory
            .getManager()
            .getServices(getConfig(), taskParams().helmReleaseName, taskParams().namespace)
            .stream()
            .filter(KubernetesCheckNumPod::isLoadBalancerPending)
            .map(service -> service.getMetadata().getName())
            .collect(Collectors.toList());
    return pending.isEmpty() ? null : "no address on " + pending;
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
