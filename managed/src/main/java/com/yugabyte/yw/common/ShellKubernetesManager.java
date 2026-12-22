// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common;

import com.fasterxml.jackson.core.JsonParser.Feature;
import com.fasterxml.jackson.core.type.TypeReference;
import com.fasterxml.jackson.databind.DeserializationFeature;
import com.fasterxml.jackson.databind.ObjectMapper;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.google.common.annotations.VisibleForTesting;
import com.google.common.collect.ImmutableList;
import com.google.common.collect.ImmutableMap;
import com.google.inject.Inject;
import com.yugabyte.yw.commissioner.tasks.KubernetesTaskBase.KubernetesPlacement;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.common.SupportBundleUtil.KubernetesResourceType;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ClusterType;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import io.fabric8.kubernetes.api.model.Namespace;
import io.fabric8.kubernetes.api.model.NamespaceList;
import io.fabric8.kubernetes.api.model.Node;
import io.fabric8.kubernetes.api.model.NodeList;
import io.fabric8.kubernetes.api.model.PersistentVolumeClaim;
import io.fabric8.kubernetes.api.model.PersistentVolumeClaimCondition;
import io.fabric8.kubernetes.api.model.PersistentVolumeClaimList;
import io.fabric8.kubernetes.api.model.Pod;
import io.fabric8.kubernetes.api.model.PodList;
import io.fabric8.kubernetes.api.model.PodStatus;
import io.fabric8.kubernetes.api.model.Quantity;
import io.fabric8.kubernetes.api.model.Secret;
import io.fabric8.kubernetes.api.model.Service;
import io.fabric8.kubernetes.api.model.ServiceList;
import io.fabric8.kubernetes.api.model.Volume;
import io.fabric8.kubernetes.api.model.apps.StatefulSet;
import io.fabric8.kubernetes.api.model.apps.StatefulSetList;
import io.fabric8.kubernetes.api.model.events.v1.Event;
import io.fabric8.kubernetes.api.model.events.v1.EventList;
import io.fabric8.kubernetes.api.model.storage.StorageClass;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.time.Duration;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collection;
import java.util.HashMap;
import java.util.HashSet;
import java.util.LinkedList;
import java.util.List;
import java.util.Map;
import java.util.Map.Entry;
import java.util.Objects;
import java.util.Optional;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.CancellationException;
import java.util.concurrent.atomic.AtomicReference;
import java.util.stream.Collectors;
import javax.annotation.Nullable;
import javax.inject.Singleton;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.collections4.CollectionUtils;
import org.apache.commons.io.FileUtils;
import org.apache.commons.lang3.RandomStringUtils;
import org.apache.commons.lang3.StringUtils;
import org.yaml.snakeyaml.Yaml;
import play.libs.Json;

@Singleton
@Slf4j
public class ShellKubernetesManager extends KubernetesManager {

  // How often deleteUnusedPVCs re-checks the StatefulSet while waiting for it to be ready.
  @VisibleForTesting long statefulSetReadyPollSecs = 10;

  @Inject
  public ShellKubernetesManager(
      ShellProcessHandler shellProcessHandler, FileHelperService fileHelperService) {
    this.shellProcessHandler = shellProcessHandler;
    this.fileHelperService = fileHelperService;
  }

  private ShellResponse execCommand(Map<String, String> config, List<String> command) {
    return execCommand(config, command, true /*logCmdOutput*/);
  }

  private ShellResponse execCommand(
      Map<String, String> config, List<String> command, boolean logCmdOutput) {
    String description = String.join(" ", command);
    return shellProcessHandler.run(
        command,
        ShellProcessContext.builder()
            .description(description)
            .extraEnvVars(config)
            .logCmdOutput(logCmdOutput)
            .build());
  }

  private <T> T deserialize(String json, Class<T> type) {
    try {
      return new ObjectMapper()
          .configure(Feature.ALLOW_SINGLE_QUOTES, true)
          .configure(DeserializationFeature.FAIL_ON_UNKNOWN_PROPERTIES, false)
          .readValue(json, type);
    } catch (Exception e) {
      throw new RuntimeException("Error deserializing response from kubectl command: ", e);
    }
  }

  @Override
  public void createNamespace(
      Map<String, String> config, String namespace, Map<String, String> labels) {
    Map<String, Object> metadata = new HashMap<>();
    metadata.put("name", namespace);
    putLabels(metadata, labels);
    String namespaceFile =
        writeTempYaml(
            List.of(ImmutableMap.of("apiVersion", "v1", "kind", "Namespace", "metadata", metadata)),
            "namespace");
    List<String> commandList =
        ImmutableList.of("kubectl", "apply", "-f", namespaceFile, "--server-side");
    execCommand(config, commandList).processErrors();
  }

  // TODO(bhavin192): modify the pullSecret on the fly while applying
  // it? Add nodePrefix to the name, add labels which make it easy to
  // find the secret by label selector, and even delete it if
  // required. Something like, -lprovider=gke1 or
  // -luniverse=uni1. Tracked here:
  // https://github.com/yugabyte/yugabyte-db/issues/7012
  @Override
  public void applySecret(
      Map<String, String> config, String namespace, String pullSecret, Map<String, String> labels) {
    // The labels go into the manifest rather than onto the secret afterwards, so that admission
    // policies requiring them see them when the secret is created. Labels already in the
    // provider's pull secret win.
    List<Object> docs = new ArrayList<>();
    try (InputStream in = Files.newInputStream(Path.of(pullSecret))) {
      for (Object doc : new Yaml().loadAll(in)) {
        if (doc instanceof Map<?, ?> resource) {
          @SuppressWarnings("unchecked")
          Map<String, Object> metadata =
              (Map<String, Object>)
                  ((Map<String, Object>) resource)
                      .computeIfAbsent("metadata", k -> new HashMap<>());
          putLabels(metadata, labels);
        }
        if (doc != null) {
          docs.add(doc);
        }
      }
    } catch (IOException e) {
      throw new RuntimeException("Unable to read the pull secret " + pullSecret, e);
    }
    String labeledPullSecret = writeTempYaml(docs, "pull-secret");
    // --server-side flag ensures that there is no race condition when
    // multiple kubectl apply try to apply same secret in same
    // namespace.
    List<String> commandList =
        ImmutableList.of(
            "kubectl", "apply", "-f", labeledPullSecret, "--namespace", namespace, "--server-side");
    try {
      execCommand(config, commandList).processErrors();
    } finally {
      FileUtils.deleteQuietly(new File(labeledPullSecret));
    }
  }

  // Adds the labels to the resource's metadata, keeping any label it already has.
  @SuppressWarnings("unchecked")
  private static void putLabels(
      Map<String, Object> metadata, @Nullable Map<String, String> labels) {
    if (labels == null || labels.isEmpty()) {
      return;
    }
    Map<String, Object> merged = new HashMap<>(labels);
    if (metadata.get("labels") instanceof Map<?, ?> existing) {
      merged.putAll((Map<String, Object>) existing);
    }
    metadata.put("labels", merged);
  }

  @Override
  public List<Pod> getPodInfos(
      Map<String, String> config, String helmReleaseName, String namespace) {
    List<String> commandList =
        ImmutableList.of(
            "kubectl",
            "get",
            "pods",
            "--namespace",
            namespace,
            "-o",
            "json",
            "-l",
            "release=" + helmReleaseName);
    ShellResponse response =
        execCommand(config, commandList, false /*logCmdOutput*/).processErrors();
    return deserialize(response.message, PodList.class).getItems();
  }

  @Override
  public List<Service> getServices(
      Map<String, String> config, String helmReleaseName, String namespace) {
    List<String> commandList =
        ImmutableList.of(
            "kubectl",
            "get",
            "services",
            "--namespace",
            namespace,
            "-o",
            "json",
            "-l",
            "release=" + helmReleaseName);
    ShellResponse response =
        execCommand(config, commandList, false /*logCmdOutput*/).processErrors();
    return deserialize(response.message, ServiceList.class).getItems();
  }

  @Override
  public List<Namespace> getNamespaces(Map<String, String> config) {
    List<String> commandList = ImmutableList.of("kubectl", "get", "namespaces", "-o", "json");
    ShellResponse response = execCommand(config, commandList).processErrors();
    return deserialize(response.message, NamespaceList.class).getItems();
  }

  /**
   * Checks if a namespace exists in the given cluster. When a namespace is specified at the zone
   * level for DB pods, chances are we can do operations only in that particular namespace. This
   * method works even without get/list on namespaces at the cluster level.
   */
  @Override
  public boolean dbNamespaceExists(
      Map<String, String> config, String namespace, Map<String, String> labels) {
    String secretName = "ns-check-" + RandomStringUtils.randomAlphanumeric(20).toLowerCase();
    // Admission policies see dry-run requests too, so the secret carries the labels. kubectl
    // create secret has no flag for labels, hence the manifest.
    Map<String, Object> metadata = new HashMap<>();
    metadata.put("name", secretName);
    putLabels(metadata, labels);
    String secretFile =
        writeTempYaml(
            List.of(
                ImmutableMap.of(
                    "apiVersion",
                    "v1",
                    "kind",
                    "Secret",
                    "metadata",
                    metadata,
                    "stringData",
                    ImmutableMap.of("namespace", "check"))),
            "ns-check");
    List<String> commandList =
        ImmutableList.of(
            "kubectl", "create", "-f", secretFile, "-n", namespace, "--dry-run=server");
    try {
      execCommand(config, commandList)
          .processErrors("Unable to create secret (dry run) for namespace existance check");
    } catch (RuntimeException e) {
      // kubectl create -f reports: Error from server (NotFound): error when creating "<file>":
      // namespaces "<namespace>" not found
      if (e.getMessage().contains("(AlreadyExists)")
          && e.getMessage().contains("secrets \"" + secretName + "\" already exists")) {
        return true;
      }
      if (e.getMessage().contains("(NotFound)")
          && e.getMessage().contains("namespaces \"" + namespace + "\" not found")) {
        return false;
      }
      throw e;
    } finally {
      FileUtils.deleteQuietly(new File(secretFile));
    }
    return true;
  }

  @Override
  public Pod getPodObject(Map<String, String> config, String namespace, String podName) {
    if (namespace == null) {
      namespace = "";
    }
    List<String> commandList =
        ImmutableList.of("kubectl", "get", "pod", "--namespace", namespace, "-o", "json", podName);
    ShellResponse response =
        execCommand(config, commandList, false /*logCmdOutput*/).processErrors();
    return deserialize(response.message, Pod.class);
  }

  @Override
  public PodStatus getPodStatus(Map<String, String> config, String namespace, String podName) {
    return getPodObject(config, namespace, podName).getStatus();
  }

  @Override
  public String getCloudProvider(Map<String, String> config) {
    List<String> commandList =
        ImmutableList.of("kubectl", "get", "nodes", "-o", "jsonpath={.items[0].spec.providerID}");
    ShellResponse response =
        execCommand(config, commandList, false /*logCmdOutput*/).processErrors();
    String nodeName = response.getMessage();
    return nodeName.split(":")[0];
  }

  @Override
  public Set<String> getPreferredServiceIP(
      Map<String, String> config,
      String universePrefix,
      String namespace,
      boolean isMaster,
      boolean k8sNewLabels,
      String universeName) {
    String appLabel = k8sNewLabels ? "app.kubernetes.io/name" : "app";
    String appName = isMaster ? "yb-master" : "yb-tserver";
    String universeIdentifier;
    if (k8sNewLabels) {
      universeIdentifier = String.format("app.kubernetes.io/part-of=%s", universeName);
    } else {
      universeIdentifier = String.format("release=%s", universePrefix);
    }
    // We don't use service-type=endpoint selector for backwards
    // compatibility with old charts which don't have service-type
    // label on endpoint/exposed services.
    String selector =
        String.format(
            "%s,%s=%s,service-type notin (headless, non-endpoint)",
            universeIdentifier, appLabel, appName);
    List<String> commandList =
        ImmutableList.of(
            "kubectl", "get", "svc", "--namespace", namespace, "-l", selector, "-o", "json");
    ShellResponse response = execCommand(config, commandList).processErrors();
    List<Service> services = deserialize(response.message, ServiceList.class).getItems();

    if (services.size() > 0) {
      return services.stream()
          .map(service -> getIp(service))
          .filter(Objects::nonNull)
          .collect(Collectors.toSet());
    } else {
      throw new RuntimeException(
          "There must be atleast one Master or TServer endpoint service, got 0");
    }
  }

  @Override
  public List<Node> getNodeInfos(Map<String, String> config) {
    List<String> commandList = ImmutableList.of("kubectl", "get", "nodes", "-o", "json");
    ShellResponse response =
        execCommand(config, commandList, false /*logCmdOutput*/)
            .processErrors("Unable to get node information");
    return deserialize(response.message, NodeList.class).getItems();
  }

  @Override
  public Secret getSecret(Map<String, String> config, String secretName, String namespace) {
    List<String> commandList = new ArrayList<String>();
    commandList.addAll(ImmutableList.of("kubectl", "get", "secret", secretName, "-o", "json"));
    if (namespace != null) {
      commandList.add("--namespace");
      commandList.add(namespace);
    }
    ShellResponse response =
        execCommand(config, commandList, false /*logCmdOutput*/)
            .processErrors("Unable to get secret");
    return deserialize(response.message, Secret.class);
  }

  @Override
  public void PauseAllPodsInRelease(
      Map<String, String> config, String universePrefix, String namespace, boolean newNamingStyle) {
    // We just scale down the StatefulSet to 0 replicas to pause all.
    String appLabel = newNamingStyle ? "app.kubernetes.io/name" : "app";
    String selector = String.format("release=%s", universePrefix, appLabel);
    List<String> commandList =
        ImmutableList.of(
            "kubectl",
            "--namespace",
            namespace,
            "scale",
            "statefulset",
            "-l",
            selector,
            "--replicas=" + "0");
    execCommand(config, commandList).processErrors();
  }

  @Override
  public void updateNumNodes(
      Map<String, String> config,
      String universePrefix,
      String namespace,
      int numNodes,
      boolean newNamingStyle) {
    String appLabel = newNamingStyle ? "app.kubernetes.io/name" : "app";
    String selector = String.format("release=%s,%s=yb-tserver", universePrefix, appLabel);
    List<String> commandList =
        ImmutableList.of(
            "kubectl",
            "--namespace",
            namespace,
            "scale",
            "statefulset",
            "-l",
            selector,
            "--replicas=" + numNodes);
    execCommand(config, commandList).processErrors();
  }

  @Override
  public void deleteStorage(
      UUID universeUUID,
      Map<String, String> config,
      Collection<String> helmReleaseNames,
      String namespace) {
    String releaseSelector = String.format("release in (%s)", String.join(",", helmReleaseNames));
    // StatefulSets go first: a StatefulSet that is not in the helm release keeps its pods
    // running, and a PVC in use by a pod is not deleted until the pod is gone.
    List<String> stsCommandList =
        ImmutableList.of(
            "kubectl",
            "delete",
            "statefulset",
            "--namespace",
            namespace,
            "-l",
            releaseSelector,
            "--ignore-not-found",
            "--timeout",
            getTimeout(universeUUID));
    execCommand(config, stsCommandList).processErrors("Unable to delete StatefulSets");
    // Delete Master and TServer Volumes
    List<String> pvcCommandList =
        ImmutableList.of(
            "kubectl",
            "delete",
            "pvc",
            "--namespace",
            namespace,
            "-l",
            releaseSelector,
            "--timeout",
            getTimeout(universeUUID));
    execCommand(config, pvcCommandList).processErrors("Unable to delete PVCs");
  }

  @Override
  public void deleteNamespace(Map<String, String> config, String namespace) {
    // Delete Namespace
    List<String> masterCommandList = ImmutableList.of("kubectl", "delete", "namespace", namespace);
    execCommand(config, masterCommandList);
    // TODO: process any errors. Don't raise exception in case of not
    // found error, this can happen when same namespace is deleted by
    // multiple invocations concurrently.
  }

  @Override
  public void deleteNamespaceIfUnused(
      UUID universeUUID, Map<String, String> config, String namespace) {
    // Helm stores each release as a secret from the start of its install, before any StatefulSet.
    List<String> inUseBy =
        getK8sResource(config, "statefulsets,pvc,secrets", namespace, "name")
            .lines()
            .filter(StringUtils::isNotBlank)
            .filter(
                name -> !name.startsWith("secret/") || name.startsWith("secret/sh.helm.release."))
            .collect(Collectors.toList());
    if (!inUseBy.isEmpty()) {
      log.info("Keeping namespace {}, it is still used by: {}", namespace, inUseBy);
      return;
    }
    List<String> commandList =
        ImmutableList.of(
            "kubectl",
            "delete",
            "namespace",
            namespace,
            "--ignore-not-found",
            "--timeout",
            getTimeout(universeUUID));
    execCommand(config, commandList).processErrors("Unable to delete namespace");
  }

  @Override
  public void deletePod(Map<String, String> config, String namespace, String podName) {
    List<String> masterCommandList =
        ImmutableList.of("kubectl", "--namespace", namespace, "delete", "pod", podName);
    execCommand(config, masterCommandList).processErrors("Unable to delete pod");
  }

  @Override
  public void deleteAllServerTypePods(
      Map<String, String> config,
      String namespace,
      ServerType serverType,
      String releaseName,
      boolean newNamingStyle) {
    String appNameLabel = newNamingStyle ? "app.kubernetes.io/name" : "app";
    String serverTypeSelector = "";
    if (serverType.equals(ServerType.EITHER)) {
      serverTypeSelector = " in (yb-tserver,yb-master)";
    } else if (serverType.equals(ServerType.MASTER)) {
      serverTypeSelector = "=yb-master";
    } else if (serverType.equals(ServerType.TSERVER)) {
      serverTypeSelector = "=yb-tserver";
    }
    String appName = String.format("%s%s", appNameLabel, serverTypeSelector);
    String labelSelector = String.format("%s,%s=%s", appName, "release", releaseName);
    List<String> commandList =
        ImmutableList.of(
            "kubectl", "--namespace", namespace, "delete", "pods", "-l", labelSelector);
    execCommand(config, commandList).processErrors("Unable to delete pods");
  }

  @Override
  public List<Event> getEvents(Map<String, String> config, String namespace) {
    List<String> commandList =
        ImmutableList.of("kubectl", "get", "events", "-n", namespace, "-o", "json");
    ShellResponse response =
        execCommand(config, commandList, false /*logCmdOutput*/)
            .processErrors("Unable to list events");
    return deserialize(response.message, EventList.class).getItems();
  }

  @Override
  public boolean deleteStatefulSet(Map<String, String> config, String namespace, String stsName) {
    List<String> commandList =
        ImmutableList.of(
            "kubectl",
            "--namespace",
            namespace,
            "delete",
            "statefulset",
            stsName,
            "--cascade=orphan",
            "--ignore-not-found=true");
    ShellResponse response =
        execCommand(config, commandList, false).processErrors("Unable to delete StatefulSet");
    return response.isSuccess();
  }

  @Override
  public void deleteStatefulSet(
      Map<String, String> config,
      String namespace,
      String helmReleaseName,
      String appName,
      boolean newNamingStyle) {
    String appLabel = newNamingStyle ? "app.kubernetes.io/name" : "app";
    String labelSelector = String.format("%s=%s,release=%s", appLabel, appName, helmReleaseName);
    List<String> getCommandList =
        ImmutableList.of(
            "kubectl", "--namespace", namespace, "get", "sts", "-l", labelSelector, "-o", "json");
    ShellResponse response =
        execCommand(config, getCommandList, false)
            .processErrors(String.format("Unable to get StatefulSets in namespace {}", namespace));
    List<StatefulSet> stsList =
        deserialize(response.getMessage(), StatefulSetList.class).getItems();
    if (CollectionUtils.isEmpty(stsList)) {
      log.warn(
          "No StatefulSet found for release {} and app type {} in namespace {}, skipping delete",
          helmReleaseName,
          appName,
          namespace);
      return;
    }
    for (StatefulSet sts : stsList) {
      String stsName = sts.getMetadata().getName();
      log.info("Deleting StatefulSet {} in namespace {}", stsName, namespace);
      deleteStatefulSet(config, namespace, stsName);
    }
  }

  @Override
  public List<Quantity> getPVCSizeList(
      Map<String, String> config,
      String namespace,
      String helmReleaseName,
      String appName,
      boolean newNamingStyle) {
    List<PersistentVolumeClaim> pvcList =
        getPVCs(config, namespace, helmReleaseName, appName, newNamingStyle);
    List<Quantity> pvcSizes = new ArrayList<>();
    for (PersistentVolumeClaim pvc : pvcList) {
      pvcSizes.add(pvc.getSpec().getResources().getRequests().get("storage"));
    }
    return pvcSizes;
  }

  @Override
  public void deleteUnusedPVCs(
      Map<String, String> config,
      String namespace,
      String helmReleaseName,
      String appLabelValue,
      boolean newNamingStyle,
      int replicaCount,
      Duration readyTimeout) {

    String appLabel = newNamingStyle ? "app.kubernetes.io/name" : "app";
    String labelSelector =
        String.format("%s=%s,release=%s", appLabel, appLabelValue, helmReleaseName);
    // The chart renders no StatefulSet for a server type with 0 replicas, e.g. an AZ that has
    // tservers but no masters, so there is nothing to wait for there.
    if (replicaCount > 0) {
      waitForStatefulSetReady(config, namespace, labelSelector, replicaCount, readyTimeout);
    }
    List<PersistentVolumeClaim> pvcs =
        getPVCs(config, namespace, helmReleaseName, appLabelValue, newNamingStyle);
    List<String> activePodVolumes =
        getActivePodVolumes(
            config, namespace, helmReleaseName, appLabelValue, newNamingStyle, replicaCount);
    log.info(activePodVolumes.toString());
    for (PersistentVolumeClaim pvc : pvcs) {
      String pvcName = pvc.getMetadata().getName();
      if (!activePodVolumes.contains(pvcName)) {
        log.info("Deleting pvc" + pvcName);
        List<String> commandList =
            ImmutableList.of("kubectl", "--namespace", namespace, "delete", "pvc", pvcName);
        execCommand(config, commandList, true).processErrors("Unable to delete  PVC:" + pvcName);
      }
    }
  }

  private void waitForStatefulSetReady(
      Map<String, String> config,
      String namespace,
      String labelSelector,
      int replicaCount,
      Duration readyTimeout) {
    // A surviving pod can be briefly not ready here, e.g. rescheduled and waiting for its volume
    // to detach from the old node, so wait for the StatefulSet to settle instead of failing.
    AtomicReference<String> lastStatus = new AtomicReference<>();
    boolean ready =
        new RetryTaskUntilCondition<>(
                () -> {
                  try {
                    return getStatefulSetStatus(config, namespace, labelSelector);
                  } catch (CancellationException e) {
                    // processErrors throws this when the task is aborted.
                    throw e;
                  } catch (RuntimeException e) {
                    log.info("Retrying StatefulSet status after error: {}", e.getMessage());
                    lastStatus.set(e.getMessage());
                    return null;
                  }
                },
                status -> {
                  if (status == null) {
                    return false;
                  }
                  lastStatus.set(status.toString());
                  return isStatefulSetReady(status, replicaCount);
                })
            .retryUntilCond(statefulSetReadyPollSecs, readyTimeout.getSeconds());
    if (!ready) {
      throw new RuntimeException(
          String.format(
              "StatefulSet not ready after %d s, not deleting unused PVCs. Namespace: %s, label"
                  + " selector: %s, expected replicas: %d, last status: %s",
              readyTimeout.getSeconds(), namespace, labelSelector, replicaCount, lastStatus.get()));
    }
  }

  private List<String> getActivePodVolumes(
      Map<String, String> config,
      String namespace,
      String helmReleaseName,
      String appLabelValue,
      boolean newNamingStyle,
      int replicaCount) {
    String appLabel = newNamingStyle ? "app.kubernetes.io/name" : "app";
    String labelSelector =
        String.format("%s=%s,release=%s", appLabel, appLabelValue, helmReleaseName);
    List<String> commandList =
        ImmutableList.of(
            "kubectl", "--namespace", namespace, "get", "pods", "-l", labelSelector, "-o=json");
    ShellResponse response =
        execCommand(config, commandList, true).processErrors("Unable to get Pod Volumes");

    List<Pod> podList = deserialize(response.getMessage(), PodList.class).getItems();
    // A pod missing from this list would make its live PVC look unused and get it deleted.
    if (podList.size() < replicaCount) {
      throw new RuntimeException(
          String.format(
              "Found %d of %d pods for %s in namespace %s, not deleting unused PVCs",
              podList.size(), replicaCount, labelSelector, namespace));
    }
    List<String> pvcNames = new ArrayList<>();
    for (Pod pod : podList) {
      for (Volume volume : pod.getSpec().getVolumes()) {
        if (volume.getPersistentVolumeClaim() != null) {
          pvcNames.add(volume.getPersistentVolumeClaim().getClaimName());
        }
      }
    }
    return pvcNames;
  }

  @Override
  public List<PersistentVolumeClaim> getPVCs(
      Map<String, String> config,
      String namespace,
      String helmReleaseName,
      String appLabelValue,
      boolean newNamingStyle) {
    String appLabel = newNamingStyle ? "app.kubernetes.io/name" : "app";
    String labelSelector =
        String.format("%s=%s,release=%s", appLabel, appLabelValue, helmReleaseName);
    List<String> commandList =
        ImmutableList.of(
            "kubectl", "--namespace", namespace, "get", "pvc", "-l", labelSelector, "-o", "json");
    ShellResponse response =
        execCommand(config, commandList, false).processErrors("Unable to get PVCs");
    return deserialize(response.getMessage(), PersistentVolumeClaimList.class).getItems();
  }

  @Override
  public boolean checkStatefulSetStatus(
      Map<String, String> config, String namespace, String labelSelector, int replicaCount) {
    return isStatefulSetReady(getStatefulSetStatus(config, namespace, labelSelector), replicaCount);
  }

  // Ready means the StatefulSet has exactly replicaCount pods and all of them are ready. Missing
  // status fields parse as -1: Kubernetes omits readyReplicas when it is 0, and older clusters do
  // not report availableReplicas, so either ready count is accepted.
  private static boolean isStatefulSetReady(Map<String, Integer> status, int replicaCount) {
    return status.get("replicas") == replicaCount
        && (replicaCount == 0
            || status.get("readyReplicas") == replicaCount
            || status.get("availableReplicas") == replicaCount);
  }

  // Returns the StatefulSet's replicas, readyReplicas and availableReplicas.
  private Map<String, Integer> getStatefulSetStatus(
      Map<String, String> config, String namespace, String labelSelector) {
    List<String> commandList =
        ImmutableList.of(
            "kubectl",
            "--namespace",
            namespace,
            "get",
            "statefulsets",
            "-l",
            labelSelector,
            "-o=jsonpath={range .items[*]}{.metadata.name}{' '}{end}");
    ShellResponse response =
        execCommand(config, commandList, false).processErrors("Unable to get StatefulSet status");

    String trimmedOutput = response.getMessage().trim();
    // Note: "".split(" ") returns {""} (length 1), so guard against an empty result explicitly
    // instead of relying solely on the array length below.
    if (trimmedOutput.isEmpty()) {
      throw new RuntimeException(
          "Error: No StatefulSets found for the provided label selector: " + labelSelector);
    }
    String[] statefulSetNames = trimmedOutput.split(" ");
    if (statefulSetNames.length != 1) {
      throw new RuntimeException(
          "Error: Multiple or no StatefulSets found for the provided label selector.");
    }
    commandList =
        ImmutableList.of(
            "kubectl",
            "--namespace",
            namespace,
            "get",
            "statefulset",
            statefulSetNames[0],
            "-o=jsonpath=replicas={.status.replicas}|readyReplicas={.status.readyReplicas}|availableReplicas={.status.availableReplicas}");
    response =
        execCommand(config, commandList, false)
            .processErrors("Unable to get StatefulSet status for " + statefulSetNames[0]);

    Map<String, Integer> status = parseKubectlOutput(response.getMessage());
    log.info("StatefulSet {} in namespace {}: {}", statefulSetNames[0], namespace, status);
    return status;
  }

  private static Map<String, Integer> parseKubectlOutput(String response) {
    // Create a map to store the parsed key-value pairs as integers
    Map<String, Integer> resultMap = new HashMap<>();

    resultMap.put("replicas", -1);
    resultMap.put("readyReplicas", -1);
    resultMap.put("availableReplicas", -1);

    String[] fields = response.split("\\|");

    for (String field : fields) {
      // Split each field by '=' to separate key and value
      String[] keyValue = field.split("=", 2);

      // Check if we have both key and value
      if (keyValue.length == 2 && !keyValue[1].isEmpty()) {
        try {
          // Parse the value as an integer and store it in the map
          resultMap.put(keyValue[0], Integer.parseInt(keyValue[1]));
        } catch (NumberFormatException e) {
          // If parsing fails, keep the default value of -1
          resultMap.put(keyValue[0], -1);
        }
      }
    }
    return resultMap;
  }

  @Override
  public List<Pod> getPods(
      Map<String, String> config,
      String namespace,
      String helmReleaseName,
      String appName,
      boolean newNamingStyle) {
    String appLabel = newNamingStyle ? "app.kubernetes.io/name" : "app";
    String labelSelector = String.format("%s=%s,release=%s", appLabel, appName, helmReleaseName);
    List<String> commandList =
        ImmutableList.of(
            "kubectl", "--namespace", namespace, "get", "pod", "-l", labelSelector, "-o", "json");
    ShellResponse response =
        execCommand(config, commandList, false).processErrors("Unable to get Pods");
    return deserialize(response.getMessage(), PodList.class).getItems();
  }

  @Override
  public boolean expandPVC(
      UUID universeUUID,
      Map<String, String> config,
      String namespace,
      String helmReleaseName,
      String appName,
      String newDiskSize,
      boolean newNamingStyle) {
    String appLabel = newNamingStyle ? "app.kubernetes.io/name" : "app";
    String labelSelector = String.format("%s=%s,release=%s", appLabel, appName, helmReleaseName);
    List<String> commandList =
        ImmutableList.of(
            "kubectl", "--namespace", namespace, "get", "pvc", "-l", labelSelector, "-o", "name");
    ShellResponse response =
        execCommand(config, commandList, false).processErrors("Unable to get PVCs");
    List<PersistentVolumeClaim> pvcs =
        getPVCs(config, namespace, helmReleaseName, appName, newNamingStyle);
    Set<String> pvcNames =
        pvcs.stream().map(pvc -> pvc.getMetadata().getName()).collect(Collectors.toSet());
    log.info("Expanding PVCs: {}", pvcNames);
    ObjectNode patchObj = Json.newObject();
    patchObj
        .putObject("spec")
        .putObject("resources")
        .putObject("requests")
        .put("storage", newDiskSize);
    String patchStr = patchObj.toString();
    boolean patchSuccess = true;
    for (String pvcName : pvcNames) {
      commandList =
          ImmutableList.of(
              "kubectl", "--namespace", namespace, "patch", "pvc", pvcName, "-p", patchStr);
      response = execCommand(config, commandList, false).processErrors("Unable to patch PVC");
      patchSuccess &=
          response.isSuccess() && waitForPVCExpand(universeUUID, config, namespace, pvcName);
    }
    if (!patchSuccess) {
      String msg = String.format("Failed expanding PVCs %s to size %s", pvcNames, newDiskSize);
      throw new RuntimeException(msg);
    }
    // this return value is ignored, so can be removed
    return patchSuccess;
  }

  @Override
  public void copyFileToPod(
      Map<String, String> config,
      String namespace,
      String podName,
      String containerName,
      String srcFilePath,
      String destFilePath) {
    List<String> commandList =
        ImmutableList.of(
            "kubectl",
            "cp",
            srcFilePath,
            String.format("%s/%s:%s", namespace, podName, destFilePath),
            String.format("--container=%s", containerName));
    execCommand(config, commandList, true)
        .processErrors(
            String.format("Unable to copy file from: %s to %s", srcFilePath, destFilePath));
  }

  @Override
  public String executeCommandInPodContainer(
      Map<String, String> config,
      String namespace,
      String podName,
      String containerName,
      List<String> commandArgs) {
    List<String> commandList =
        new LinkedList<String>(
            Arrays.asList(
                "kubectl",
                "exec",
                podName,
                "--namespace",
                namespace,
                "--container",
                containerName,
                "--"));
    commandList.addAll(commandArgs);
    ShellResponse response =
        execCommand(config, commandList)
            .processErrors(
                String.format("Unable to run the command: %s", String.join(" ", commandArgs)));
    return response.getMessage();
  }

  // Ref: https://kubernetes.io/blog/2022/05/05/volume-expansion-ga/
  // The PVC status condition is cleared once PVC resize is done.
  private boolean waitForPVCExpand(
      UUID universeUUID, Map<String, String> config, String namespace, String pvcName) {
    RetryTaskUntilCondition<List<PersistentVolumeClaimCondition>> waitForExpand =
        new RetryTaskUntilCondition<>(
            // task
            () -> {
              List<String> commandList =
                  ImmutableList.of(
                      "kubectl", "--namespace", namespace, "get", "pvc", pvcName, "-o", "json");
              ShellResponse response =
                  execCommand(config, commandList, false).processErrors("Unable to get PVC");
              List<PersistentVolumeClaimCondition> pvcConditions =
                  deserialize(response.message, PersistentVolumeClaim.class)
                      .getStatus()
                      .getConditions();
              return pvcConditions;
            },
            // until condition
            pvcConditions -> {
              if (!pvcConditions.isEmpty()) {
                log.info(
                    "Waiting for condition to clear from PVC {}/{}: {}",
                    namespace,
                    pvcName,
                    pvcConditions.get(0));
              }
              return pvcConditions.isEmpty();
            });
    return waitForExpand.retryUntilCond(
        2 /* delayBetweenRetrySecs */, getTimeoutSecs(universeUUID) /* timeoutSecs */);
  }

  @Override
  public String getStorageClassName(
      Map<String, String> config,
      String namespace,
      String helmReleaseName,
      boolean forMaster,
      boolean newNamingStyle) {
    String appLabel = newNamingStyle ? "app.kubernetes.io/name" : "app";
    String appName = forMaster ? "yb-master" : "yb-tserver";
    String labelSelector = String.format("%s=%s,release=%s", appLabel, appName, helmReleaseName);
    List<String> commandList =
        ImmutableList.of(
            "kubectl",
            "--namespace",
            namespace,
            "get",
            "pvc",
            "-l",
            labelSelector,
            "-o",
            "jsonpath='{.items[0].spec.storageClassName}'");
    ShellResponse response =
        execCommand(config, commandList, false)
            .processErrors("Unable to read StorageClass name for yb-tserver PVC");
    return deserialize(response.getMessage(), String.class);
  }

  @Override
  public boolean storageClassAllowsExpansion(Map<String, String> config, String storageClassName) {
    List<String> commandList =
        ImmutableList.of(
            "kubectl", "get", "sc", storageClassName, "-o", "jsonpath='{.allowVolumeExpansion}'");
    ShellResponse response = execCommand(config, commandList, false);
    if (response.isSuccess()) {
      String allowsExpansion = deserialize(response.getMessage(), String.class);
      return allowsExpansion.equalsIgnoreCase("true");
    }
    // Could not look into StorageClass.allowVolumeExpansion. This could be due to lack of
    // permission to read cluster scoped resources. So assume that StorageClass would
    // allow expansion and skip the validation.
    log.info("Sufficient permissions not available to validate StorageClass {}", storageClassName);
    return true;
  }

  public void checkAndAddFlagToCommand(List<String> commandList, String flagKey, String flagValue) {
    if (StringUtils.isNotBlank(flagValue)) {
      commandList.add(flagKey);
      commandList.add(flagValue);
    }
  }

  /**
   * Returns the current-context on a kubernetes cluster given its kubeconfig
   *
   * @param config the environment variables to set (KUBECONFIG, OVERRIDES, STORAGE_CLASS, etc.).
   * @return the current-context.
   */
  @Override
  public String getCurrentContext(Map<String, String> config) {
    List<String> commandList = ImmutableList.of("kubectl", "config", "current-context");
    ShellResponse response =
        execCommand(config, commandList).processErrors("Unable to get current-context");
    return StringUtils.defaultString(response.message);
  }

  /**
   * Executes the command passed, and stores the command output in the file given. Rewrites the file
   * if it already exists.
   *
   * @param config the environment variables to set (KUBECONFIG, OVERRIDES, STORAGE_CLASS, etc.).
   * @param commandList the list of strings forming a shell command when joined.
   * @param localFilePath the local file path to store the output of command executed.
   * @return true if command executed and output saved successfully, else false.
   */
  @Override
  public String execCommandProcessErrors(Map<String, String> config, List<String> commandList) {
    ShellResponse response =
        execCommand(config, commandList, false /*logCmdOutput*/)
            .processErrors(
                String.format(
                    "Something went wrong trying to execute command: '%s'. \n",
                    String.join(" ", commandList)));
    return response.message;
  }

  /**
   * Generic implementation to get any kubectl resource output to a file. Example command: {@code
   * kubectl get pods -n <namespace> -o yaml}.
   *
   * @param config the environment variables to set (KUBECONFIG).
   * @param k8sResource the resource to get.
   * @param namespace the namespace in the cluster to run the command.
   * @param outputFormat the format of the kubectl command output like "yaml", "json".
   * @param localFilePath the local file path to store the output of command executed.
   * @return true if command executed and output saved successfully, else false.
   */
  @Override
  public String getK8sResource(
      Map<String, String> config, String k8sResource, String namespace, String outputFormat) {
    List<String> commandList = new ArrayList<String>(Arrays.asList("kubectl", "get", k8sResource));

    checkAndAddFlagToCommand(commandList, "-n", namespace);
    checkAndAddFlagToCommand(commandList, "-o", outputFormat);
    return execCommandProcessErrors(config, commandList);
  }

  /**
   * Gets the kubectl events output to a file. Retrieves custom columns sorted by the creation
   * timestamp.
   *
   * @param config the environment variables to set (KUBECONFIG, OVERRIDES, STORAGE_CLASS, etc.).
   * @param namespace the namespace in the cluster to run the command.
   * @param localFilePath the local file path to store the output of command executed.
   * @return true if command executed and output saved successfully, else false.
   */
  @Override
  public String getEvents(Map<String, String> config, String namespace, String localFilePath) {
    List<String> commandList = new ArrayList<String>(Arrays.asList("kubectl", "get", "events"));
    String outputFormat =
        "custom-columns=Namespace:.involvedObject.namespace,Object:.involvedObject.name,"
            + "First:firstTimestamp,Last:lastTimestamp,Reason:reason,Message:message";
    String sortByFormat = ".metadata.creationTimestamp";

    checkAndAddFlagToCommand(commandList, "-n", namespace);
    commandList.add("-o");
    commandList.add(outputFormat);
    commandList.add("--sort-by=" + sortByFormat);

    return execCommandProcessErrors(config, commandList);
  }

  /**
   * Gets the output of running {@code kubectl version} to a file.
   *
   * @param outputFormat the format of the kubectl command output like "yaml", "json".
   * @param localFilePath the local file path to store the output of command executed.
   * @return true if command executed and output saved successfully, else false.
   */
  @Override
  public String getK8sVersion(Map<String, String> config, String outputFormat) {
    List<String> commandList = new ArrayList<String>(Arrays.asList("kubectl", "version"));

    checkAndAddFlagToCommand(commandList, "-o", outputFormat);
    return execCommandProcessErrors(config, commandList);
  }

  /**
   * Veirfies whether a given namespace actually exists in the cluster or not.
   *
   * @param namespace the namespace to check.
   * @return true if the namespace exists, else false.
   */
  public boolean verifyNamespace(String namespace) {
    List<String> commandList = new ArrayList<>(Arrays.asList("kubectl", "get", "ns", namespace));
    ShellResponse response = execCommand(null, commandList);
    return response.isSuccess();
  }

  /**
   * Retrieves the platform namespace using the FQDN. Splits the FQDN output on "." to get the
   * namespace at index 2.
   *
   * <pre>
   * Example FQDN = {@code "yb-yugaware-0.yb-yugaware.yb-platform.svc.cluster.local"}
   * Example namespace = {@code "yb-platform"}
   * </pre>
   *
   * @return the platform namespace.
   */
  @Override
  public String getPlatformNamespace() {
    String platformNamespace = getPlatformFQDNPart(2);
    if (!verifyNamespace(platformNamespace)) {
      return null;
    }
    return platformNamespace;
  }

  /**
   * Retrieves the platform pod name using the FQDN. Splits the FQDN output on "." to get the pod
   * name at index 0.
   *
   * <pre>
   * Example FQDN = {@code "yb-yugaware-0.yb-yugaware.yb-platform.svc.cluster.local"}
   * Example pod name = {@code "yb-yugaware-0"}
   * </pre>
   *
   * @return the platform pod name.
   */
  @Override
  public String getPlatformPodName() {
    return getPlatformFQDNPart(0);
  }

  /**
   * Finds the FQDN of platform pod using {@code hostname -f}. Returns the value at the given index
   * by splitting the FQDN on "."
   */
  private String getPlatformFQDNPart(int idx) {
    List<String> commandList = new ArrayList<>(Arrays.asList("hostname", "-f"));
    ShellResponse response = execCommand(null, commandList);
    String hostNameFqdn = response.message;
    String[] fqdnParts = hostNameFqdn.split("\\.");
    if (fqdnParts.length < idx + 1) {
      log.debug(String.format("Output of 'hostname -f' is '%s'.", hostNameFqdn));
      return null;
    }
    return fqdnParts[idx];
  }

  /**
   * Executes the command {@code helm get values <release_name> -n <namespace> -o yaml} and stores
   * the output in a file.
   *
   * @param config the environment variables to set (KUBECONFIG, OVERRIDES, STORAGE_CLASS, etc.).
   * @param namespace the namespace in the cluster to run the command.
   * @param helmReleaseName the release name.
   * @param outputFormat the format of the kubectl command output like "yaml", "json".
   * @param localFilePath the local file path to store the output of command executed.
   * @return true if command executed and output saved successfully, else false.
   */
  @Override
  public String getHelmValues(
      Map<String, String> config, String namespace, String helmReleaseName, String outputFormat) {
    List<String> commandList =
        new ArrayList<>(Arrays.asList("helm", "get", "values", helmReleaseName));

    checkAndAddFlagToCommand(commandList, "-n", namespace);
    checkAndAddFlagToCommand(commandList, "-o", outputFormat);
    return execCommandProcessErrors(config, commandList);
  }

  /**
   * Gets all the role data for the given service account name. Executes {@code kubectl get
   * rolebinding,clusterrolebinding --all-namespaces} and filters the output for the given service
   * account name.
   *
   * @param serviceAccountName the name of the service account.
   * @return List of all the role data. Contains {@code roleRef.kind}, {@code roleRef.name}, and
   *     {@code metadata.namespace}.
   */
  @Override
  public List<RoleData> getAllRoleDataForServiceAccountName(
      Map<String, String> config, String serviceAccountName) {
    List<RoleData> roleDataList = new ArrayList<RoleData>();
    String jsonPathFormat =
        "{range .items[?(@.subjects[0].name==\""
            + serviceAccountName
            + "\")]}"
            + "[\"{.roleRef.kind}\",\"{.roleRef.name}\",\"{.metadata.namespace}\"]{\"\\n\"}{end}";
    List<String> commandList =
        new ArrayList<String>(
            Arrays.asList(
                "kubectl",
                "get",
                "rolebinding,clusterrolebinding",
                "--all-namespaces",
                "-o",
                "jsonpath=" + jsonPathFormat));

    ObjectMapper mapper = new ObjectMapper();
    ShellResponse response = execCommand(config, commandList);
    for (String rawRoleData : response.message.split("\n")) {
      try {
        List<String> parsedRoleData =
            mapper.readValue(rawRoleData, new TypeReference<List<String>>() {});
        if (parsedRoleData.size() >= 3) {
          RoleData roleData =
              new RoleData(parsedRoleData.get(0), parsedRoleData.get(1), parsedRoleData.get(2));
          roleDataList.add(roleData);
        }
      } catch (IOException e) {
        log.error("Error occurred in getting cluster roles", e);
      }
    }
    return roleDataList;
  }

  /**
   * Gets the permissions for a particular roleData and stores the output to a file.
   *
   * @param roleData contains {@code roleRef.kind}, {@code roleRef.name}, and {@code
   *     metadata.namespace}.
   * @param outputFormat the format of the kubectl command output like "yaml", "json"
   * @param localFilePath the local file path to store the output of command executed
   * @return true if command executed and output saved successfully, else false
   */
  @Override
  public String getServiceAccountPermissions(
      Map<String, String> config, RoleData roleData, String outputFormat) {
    List<String> commandList =
        new ArrayList<String>(Arrays.asList("kubectl", "get", roleData.kind, roleData.name));

    checkAndAddFlagToCommand(commandList, "-n", roleData.namespace);
    checkAndAddFlagToCommand(commandList, "-o", outputFormat);
    return execCommandProcessErrors(config, commandList);
  }

  /**
   * Returns the output of {@code kubectl get storageclass <storageClassName> -o <outputformat>} to
   * a given file.
   *
   * @param config the environment variables to set (KUBECONFIG, OVERRIDES, STORAGE_CLASS, etc.).
   * @param storageClassName the name of the storage class
   * @param namespace the namespace in the cluster to run the command.
   * @param outputFormat the format of the kubectl command output like "yaml", "json".
   * @param localFilePath the local file path to store the output of command executed.
   * @return
   */
  @Override
  public String getStorageClass(
      Map<String, String> config, String storageClassName, String outputFormat) {
    List<String> commandList =
        new ArrayList<String>(
            Arrays.asList(
                "kubectl",
                "get",
                KubernetesResourceType.STORAGECLASS.toString().toLowerCase(),
                storageClassName));

    checkAndAddFlagToCommand(commandList, "-o", outputFormat);

    return execCommandProcessErrors(config, commandList);
  }

  @Override
  public StorageClass getStorageClass(Map<String, String> config, String storageClassName) {
    return deserialize(getStorageClass(config, storageClassName, "json"), StorageClass.class);
  }

  /**
   * Best effort to get the user associated with the kubeconfig provided by config. We leverage the
   * command `kubectl config get-users` and assume the first user found is the user we care about.
   *
   * @param config the environment variables to set (KUBECONFIG, OVERRIDES, STORAGE_CLASS, etc.).
   * @return the first user in the kubeconfig.
   */
  @Override
  public String getKubeconfigUser(Map<String, String> config) {
    List<String> commandList =
        new ArrayList<String>(Arrays.asList("kubectl", "config", "get-users"));
    ShellResponse response = execCommand(config, commandList);
    response.processErrors();

    // Best effort to return the first user we find.
    for (String rawKubeconfigUser : response.message.split("\n")) {
      // Skip the header.
      if (rawKubeconfigUser.equalsIgnoreCase("name")) {
        continue;
      }
      return rawKubeconfigUser;
    }
    // No users found
    return "";
  }

  /**
   * Best effort to get the cluster associated with the kubeconfig provided by config. We leverage
   * the command `kubectl config get-clusters` and assume the first cluster found is the user we
   * care about.
   *
   * @param config the environment variables to set (KUBECONFIG, OVERRIDES, STORAGE_CLASS, etc.).
   * @return the first cluster in the kubeconfig.
   */
  @Override
  public String getKubeconfigCluster(Map<String, String> config) {
    List<String> commandList =
        new ArrayList<String>(Arrays.asList("kubectl", "config", "get-clusters"));
    ShellResponse response = execCommand(config, commandList);
    response.processErrors();

    // Best effort to return the first cluster we find.
    for (String rawKubeconfigCluster : response.message.split("\n")) {
      // Skip the header.
      if (rawKubeconfigCluster.equalsIgnoreCase("name")) {
        continue;
      }
      return rawKubeconfigCluster;
    }
    // No clusters found
    return "";
  }

  /**
   * Check if the given resource exists in the cluster by running {@code kubectl get <resourceType>
   * <resourceName>}.
   *
   * @param config the environment variables to set (KUBECONFIG).
   * @param resourceType full form of the resource type, where the name is usually plural and
   *     lowercase form of Kind followed by the group. Example: issuers.cert-manager.io
   * @param resourceName name of the resource.
   * @param namespace can be null for cluster level resources.
   * @return true if the command runs successfully, false if it errors with NotFound.
   */
  @Override
  public boolean resourceExists(
      Map<String, String> config, String resourceType, String resourceName, String namespace) {
    List<String> commandList =
        new ArrayList<String>(ImmutableList.of("kubectl", "get", resourceType, resourceName));
    checkAndAddFlagToCommand(commandList, "-n", namespace);
    try {
      execCommand(config, commandList)
          .processErrors(String.format("Unable to get %s/%s", resourceType, resourceName));
    } catch (RuntimeException e) {
      if (e.getMessage().contains("Error from server (NotFound): " + resourceType)) {
        return false;
      }
      throw e;
    }
    return true;
  }

  @Override
  public Map<ServerType, String> getServerTypeGflagsChecksumMap(
      String namespace,
      String helmReleaseName,
      Map<String, String> config,
      boolean newNamingStyle) {
    Map<ServerType, String> serverTypeGflagsChecksumMap = new HashMap<>();
    List<String> commandList =
        ImmutableList.of(
            "kubectl",
            "get",
            "sts",
            "--namespace",
            namespace,
            "-o",
            "json",
            "-l",
            "release=" + helmReleaseName);
    ShellResponse response =
        execCommand(config, commandList, false /* logCmdOutput */).processErrors();
    List<StatefulSet> stsList = deserialize(response.message, StatefulSetList.class).getItems();
    if (CollectionUtils.isNotEmpty(stsList)) {
      stsList.stream()
          .forEach(
              sts -> {
                ServerType serverType =
                    serverTypeLabelConverter.apply(sts.getMetadata(), newNamingStyle);
                Map<String, String> annotations =
                    sts.getSpec().getTemplate().getMetadata().getAnnotations();
                if (annotations == null) {
                  annotations = new HashMap<>();
                }
                serverTypeGflagsChecksumMap.put(
                    serverType, annotations.getOrDefault("checksum/gflags", ""));
                if (serverType == ServerType.TSERVER) {
                  serverTypeGflagsChecksumMap.put(
                      ServerType.CONTROLLER, annotations.getOrDefault("checksum/ybcGflags", ""));
                }
              });
    }
    return serverTypeGflagsChecksumMap;
  }

  @Override
  public String getCertChecksum(
      String namespace, String helmReleaseName, Map<String, String> config) {
    List<String> commandList =
        ImmutableList.of(
            "kubectl",
            "get",
            "sts",
            "--namespace",
            namespace,
            "-o",
            "json",
            "-l",
            "release=" + helmReleaseName);
    ShellResponse response =
        execCommand(config, commandList, false /* logCmdOutput */).processErrors();
    List<StatefulSet> stsList = deserialize(response.message, StatefulSetList.class).getItems();
    if (CollectionUtils.isNotEmpty(stsList)) {
      // For certificate checksum, we can use any of the statefulsets since they should have the
      // same cert
      StatefulSet sts = stsList.get(0);
      Map<String, String> annotations = sts.getSpec().getTemplate().getMetadata().getAnnotations();
      if (annotations != null) {
        return annotations.getOrDefault("checksum/rootCA", "");
      }
    }
    return "";
  }

  @Override
  public List<Service> getNamespacedServices(
      Map<String, String> config, String namespace, String universeName) {
    String appLabel = "app.kubernetes.io/part-of";
    String serviceTypeLabelSelector = "service-type=endpoint";
    String sanitizedUniverseName = Util.sanitizeKubernetesNamespace(universeName, 0);
    String labelSelector =
        String.format("%s=%s,%s", appLabel, sanitizedUniverseName, serviceTypeLabelSelector);
    List<String> masterCommandList =
        ImmutableList.of(
            "kubectl", "--namespace", namespace, "get", "svc", "-l", labelSelector, "-o", "json");
    ShellResponse response =
        execCommand(config, masterCommandList)
            .processErrors("Unable to retrieve namespaced service");
    List<Service> namespacedServices =
        deserialize(response.getMessage(), ServiceList.class).getItems();
    if (CollectionUtils.isNotEmpty(namespacedServices)) {
      return namespacedServices.stream()
          .filter(
              gS ->
                  gS.getMetadata()
                      .getAnnotations()
                      .getOrDefault("helm.sh/resource-policy", "delete")
                      .equals("keep"))
          .toList();
    }
    return null;
  }

  @Override
  public void deleteNamespacedService(
      Map<String, String> config, String namespace, String universeName) {
    deleteNamespacedService(config, namespace, universeName, null /* serviceName */);
  }

  @Override
  public void deleteNamespacedService(
      Map<String, String> config,
      String namespace,
      String universeName,
      @Nullable Set<String> serviceNames) {
    String appLabel = "app.kubernetes.io/part-of";
    String serviceTypeLabelSelector = "service-type=endpoint";
    String serviceScope = "scope=Namespaced";
    String sanitizedUniverseName = Util.sanitizeKubernetesNamespace(universeName, 0);
    String labelSelector =
        String.format(
            "%s=%s,%s,%s", appLabel, sanitizedUniverseName, serviceTypeLabelSelector, serviceScope);
    // Add service name for specific service to be deleted
    if (CollectionUtils.isNotEmpty(serviceNames)) {
      String commaSeparatedServiceNames = StringUtils.join(serviceNames, ",");
      String serviceNamelabel = String.format("serviceName in (%s)", commaSeparatedServiceNames);
      labelSelector = String.format("%s,%s", labelSelector, serviceNamelabel);
    }
    List<String> masterCommandList =
        ImmutableList.of("kubectl", "--namespace", namespace, "delete", "svc", "-l", labelSelector);
    execCommand(config, masterCommandList).processErrors("Unable to delete namespaced service");
  }

  @Override
  public void updateNamespacedServiceOwnership(
      Map<String, String> config, String namespace, String universeName, String ownerReleaseName) {
    String appLabel = "app.kubernetes.io/part-of";
    String serviceTypeLabelSelector = "service-type=endpoint";
    String serviceScope = "scope=Namespaced";
    String sanitizedUniverseName = Util.sanitizeKubernetesNamespace(universeName, 0);
    String labelSelector =
        String.format(
            "%s=%s,%s,%s", appLabel, sanitizedUniverseName, serviceTypeLabelSelector, serviceScope);
    String ownerReleaseAnnotation =
        String.format("%s=%s", "meta.helm.sh/release-name", ownerReleaseName);
    List<String> masterCommandList =
        ImmutableList.of(
            "kubectl",
            "--namespace",
            namespace,
            "annotate",
            "svc",
            "-l",
            labelSelector,
            ownerReleaseAnnotation,
            "--overwrite");
    execCommand(config, masterCommandList)
        .processErrors("Unable to update namespaced service ownership");
  }

  public void deletePodDisruptionBudget(Universe universe) {
    for (UniverseDefinitionTaskParams.Cluster cluster : universe.getUniverseDetails().clusters) {
      if (cluster.clusterType.equals(ClusterType.PRIMARY)) {
        deletePodDisruptionBudgetPolicy(universe, cluster, ServerType.MASTER);
        deletePodDisruptionBudgetPolicy(universe, cluster, ServerType.TSERVER);
      } else {
        deletePodDisruptionBudgetPolicy(universe, cluster, ServerType.TSERVER);
      }
    }
  }

  private void deletePodDisruptionBudgetPolicy(
      Universe universe, UniverseDefinitionTaskParams.Cluster cluster, ServerType serverType) {
    String pdbPolicyName =
        String.format(
            "%s-%s-%s-pdb",
            universe.getName(),
            cluster.clusterType.equals(ClusterType.PRIMARY) ? "primary" : "replica",
            serverType.name().toLowerCase());
    PlacementInfo pi = cluster.getOverallPlacement();
    boolean isReadOnlyCluster = cluster.clusterType == ClusterType.ASYNC;
    KubernetesPlacement placement = new KubernetesPlacement(pi, isReadOnlyCluster);
    Provider provider = Util.getSingleProvider(cluster);
    boolean isMultiAZ = PlacementInfoUtil.isMultiAZ(provider);
    for (Entry<UUID, Map<String, String>> entry : placement.configs.entrySet()) {
      Map<String, String> config = entry.getValue();
      AvailabilityZone az = AvailabilityZone.getOrBadRequest(entry.getKey());
      String namespace =
          KubernetesUtil.getKubernetesNamespace(
              isMultiAZ,
              universe.getUniverseDetails().nodePrefix,
              az.getCode(),
              config,
              universe.getUniverseDetails().useNewHelmNamingStyle,
              isReadOnlyCluster,
              false /* addKubeClusterPrefix */);
      List<String> commandList =
          ImmutableList.of(
              "kubectl",
              "delete",
              "pdb",
              pdbPolicyName,
              "--namespace",
              namespace,
              "--ignore-not-found");
      execCommand(config, commandList).processErrors("Unable to delete PodDisruptionBudget policy");
    }
  }

  public void createPodDisruptionBudget(Universe universe) {
    for (UniverseDefinitionTaskParams.Cluster cluster : universe.getUniverseDetails().clusters) {
      if (cluster.clusterType.equals(ClusterType.PRIMARY)) {
        createPodDisruptionBudgetPolicy(universe, cluster, ServerType.MASTER);
        createPodDisruptionBudgetPolicy(universe, cluster, ServerType.TSERVER);
      } else {
        createPodDisruptionBudgetPolicy(universe, cluster, ServerType.TSERVER);
      }
    }
  }

  private void createPodDisruptionBudgetPolicy(
      Universe universe, UniverseDefinitionTaskParams.Cluster cluster, ServerType serverType) {
    if (cluster.userIntent.replicationFactor == 1) {
      log.info(
          "Skipping PodDisruptionBudget policy creation for cluster {} as replication factor is 1",
          cluster.uuid);
      return;
    }
    UniverseDefinitionTaskParams.UserIntent primaryIntent =
        universe.getUniverseDetails().getPrimaryCluster().userIntent;
    PlacementInfo pi = cluster.placementInfo;
    boolean isReadOnlyCluster = cluster.clusterType == ClusterType.ASYNC;
    KubernetesPlacement placement = new KubernetesPlacement(pi, isReadOnlyCluster);
    Provider provider = Util.getSingleProvider(cluster);
    boolean isMultiAZ = PlacementInfoUtil.isMultiAZ(provider);
    // Create a PDB policy for each AZ at the namespace level, filtering the pod selector
    // to match pods across the entire namespace. This results in the PDB policy being applied
    // to all pods within a single namespace across all AZs. Similar policies will be created
    // for different namespaces within the same cluster or namespaces with the same name
    // across different clusters.
    Map<UUID, String> clusterNamespacePerAZ = new HashMap<>();
    Map<String, List<UUID>> azsPerClusterNamespace = new HashMap<>();
    for (Entry<UUID, Map<String, String>> entry : placement.configs.entrySet()) {
      AvailabilityZone az = AvailabilityZone.getOrBadRequest(entry.getKey());
      String clusterNamespace =
          KubernetesUtil.getKubernetesNamespace(
              isMultiAZ,
              universe.getUniverseDetails().nodePrefix,
              az.getCode(),
              entry.getValue(),
              universe.getUniverseDetails().useNewHelmNamingStyle,
              isReadOnlyCluster,
              true /* addKubeClusterPrefix */);
      clusterNamespacePerAZ.put(entry.getKey(), clusterNamespace);
      azsPerClusterNamespace
          .computeIfAbsent(clusterNamespace, ns -> new ArrayList<>())
          .add(entry.getKey());
    }
    Map<String, Map<String, String>> labelsPerClusterNamespace = new HashMap<>();
    for (Entry<UUID, Map<String, String>> entry : placement.configs.entrySet()) {
      Map<String, String> config = entry.getValue();
      String clusterNamespace = clusterNamespacePerAZ.get(entry.getKey());
      String namespace = KubernetesUtil.getNamespaceFromClusterNamespaceKey(clusterNamespace);
      // The AZs in one Kubernetes cluster that share a namespace share the PDB, which gets the helm
      // commonLabels of all of them.
      Map<String, String> labels =
          labelsPerClusterNamespace.computeIfAbsent(
              clusterNamespace,
              ns ->
                  KubernetesUtil.getHelmCommonLabels(
                      primaryIntent, universe.getConfig(), azsPerClusterNamespace.get(ns)));
      String pdbPolicyYaml = generatePDBPolicyYaml(universe, cluster, serverType, labels);
      List<String> commandList =
          ImmutableList.of("kubectl", "apply", "-f", pdbPolicyYaml, "--namespace", namespace);
      execCommand(config, commandList).processErrors("Unable to create PodDisruptionBudget policy");
    }
  }

  private String generatePDBPolicyYaml(
      Universe universe,
      UniverseDefinitionTaskParams.Cluster cluster,
      ServerType serverType,
      Map<String, String> labels) {
    Map<String, Object> policy = new HashMap<String, Object>();
    policy.put("apiVersion", "policy/v1");
    policy.put("kind", "PodDisruptionBudget");
    String policyName =
        String.format(
            "%s-%s-%s-pdb",
            universe.getName(),
            cluster.clusterType.equals(ClusterType.PRIMARY) ? "primary" : "replica",
            serverType.name().toLowerCase());
    Map<String, Object> metadata = new HashMap<>();
    metadata.put("name", policyName);
    putLabels(metadata, labels);
    policy.put("metadata", metadata);
    policy.put("spec", createPDBSpec(cluster, universe, serverType));
    return writeTempYaml(List.of(policy), policyName);
  }

  private Map<String, Object> createPDBSpec(
      UniverseDefinitionTaskParams.Cluster cluster, Universe universe, ServerType serverType) {
    Map<String, Object> spec = new HashMap<>();
    spec.put("maxUnavailable", cluster.userIntent.replicationFactor / 2);
    spec.put("selector", createPDBSelector(universe, cluster, serverType));
    return spec;
  }

  private Map<String, Object> createPDBSelector(
      Universe universe, UniverseDefinitionTaskParams.Cluster cluster, ServerType serverType) {
    Map<String, Object> selector = new HashMap<>();
    selector.put(
        "matchLabels",
        ImmutableMap.of("app.kubernetes.io/name", "yb-" + serverType.name().toLowerCase()));
    Optional<Object> matchExpressions = createPDBMatchExpressions(universe, cluster);
    matchExpressions.ifPresent(o -> selector.put("matchExpressions", List.of(o)));
    return selector;
  }

  private Optional<Object> createPDBMatchExpressions(
      Universe universe, UniverseDefinitionTaskParams.Cluster cluster) {
    Provider provider = Util.getSingleProvider(cluster);
    Set<String> helmReleaseNames = new HashSet<>();
    boolean isMultiAZ = PlacementInfoUtil.isMultiAZ(provider);
    for (NodeDetails node : universe.getNodesInCluster(cluster.uuid)) {
      String azCode = isMultiAZ ? AvailabilityZone.getOrBadRequest(node.azUuid).getCode() : null;
      String helmRelease =
          KubernetesUtil.getHelmReleaseName(
              isMultiAZ,
              universe.getUniverseDetails().nodePrefix,
              universe.getName(),
              azCode,
              cluster.clusterType == ClusterType.ASYNC,
              universe.getUniverseDetails().useNewHelmNamingStyle);
      helmReleaseNames.add(helmRelease);
    }
    if (helmReleaseNames.size() > 0) {
      Map<String, Object> matchExpressions = new HashMap<>();
      matchExpressions.put("key", "release");
      matchExpressions.put("operator", "In");
      matchExpressions.put("values", new ArrayList<>(helmReleaseNames));
      return Optional.of(matchExpressions);
    } else {
      return Optional.empty();
    }
  }

  public void checkOpentelemetryOperatorRunning() {
    List<String> commandList =
        ImmutableList.of("kubectl", "api-resources", "--api-group=opentelemetry.io");
    ShellResponse response = execCommand(null, commandList);
    if (!response.getMessage().toLowerCase().contains("opentelemetrycollectors")) {
      throw new RuntimeException("Opentelemetry Operator is not installed in the cluster");
    }
  }
}
