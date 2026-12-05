// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common;

import com.google.common.annotations.VisibleForTesting;
import com.google.common.collect.ImmutableMap;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import io.fabric8.kubernetes.api.model.DeletionPropagation;
import io.fabric8.kubernetes.api.model.HasMetadata;
import io.fabric8.kubernetes.api.model.Namespace;
import io.fabric8.kubernetes.api.model.NamespaceBuilder;
import io.fabric8.kubernetes.api.model.Node;
import io.fabric8.kubernetes.api.model.NodeSpec;
import io.fabric8.kubernetes.api.model.PersistentVolumeClaim;
import io.fabric8.kubernetes.api.model.Pod;
import io.fabric8.kubernetes.api.model.PodStatus;
import io.fabric8.kubernetes.api.model.Quantity;
import io.fabric8.kubernetes.api.model.Secret;
import io.fabric8.kubernetes.api.model.Service;
import io.fabric8.kubernetes.api.model.apps.StatefulSet;
import io.fabric8.kubernetes.api.model.apps.StatefulSetList;
import io.fabric8.kubernetes.api.model.apps.StatefulSetStatus;
import io.fabric8.kubernetes.api.model.events.v1.Event;
import io.fabric8.kubernetes.api.model.storage.StorageClass;
import io.fabric8.kubernetes.client.Config;
import io.fabric8.kubernetes.client.DefaultKubernetesClient;
import io.fabric8.kubernetes.client.KubernetesClient;
import io.fabric8.kubernetes.client.dsl.ExecListener;
import io.fabric8.kubernetes.client.dsl.MixedOperation;
import io.fabric8.kubernetes.client.dsl.RollableScalableResource;
import io.fabric8.kubernetes.client.dsl.base.PatchContext;
import io.fabric8.kubernetes.client.dsl.base.PatchType;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.file.Files;
import java.nio.file.Paths;
import java.nio.file.StandardOpenOption;
import java.time.Duration;
import java.util.Collection;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.TimeUnit;
import java.util.stream.Collectors;
import javax.annotation.Nullable;
import javax.inject.Singleton;
import lombok.extern.slf4j.Slf4j;
import okhttp3.Response;

@Singleton
@Slf4j
public class NativeKubernetesManager extends KubernetesManager {

  @VisibleForTesting
  KubernetesClient getClient(Map<String, String> config) {
    if (config.containsKey("KUBECONFIG") && !config.get("KUBECONFIG").isEmpty()) {
      try {
        String kubeConfigContents =
            new String(Files.readAllBytes(Paths.get(config.get("KUBECONFIG"))));
        Config kubernetesConfig = Config.fromKubeconfig(kubeConfigContents);
        return new DefaultKubernetesClient(kubernetesConfig);
      } catch (IOException e) {
        throw new RuntimeException("Unable to resolve Kubernetes Client: ", e);
      }
    }
    return new DefaultKubernetesClient();
  }

  static class SimpleListener implements ExecListener {

    private CompletableFuture<String> data;
    private ByteArrayOutputStream baos;

    public SimpleListener(CompletableFuture<String> data, ByteArrayOutputStream baos) {
      this.data = data;
      this.baos = baos;
    }

    // @Override
    // public void onOpen(Response response) {
    //   log.info("Reading data... ");
    // }

    @Override
    public void onFailure(Throwable t, Response failureResponse) {
      log.error(t.getMessage());
      data.completeExceptionally(t);
    }

    @Override
    public void onClose(int code, String reason) {
      log.info("Exit with: " + code + " and with reason: " + reason);
      data.complete(baos.toString());
    }
  }

  @Override
  public void createNamespace(
      Map<String, String> config, String namespace, Map<String, String> labels) {
    try (KubernetesClient client = getClient(config)) {
      client
          .namespaces()
          .createOrReplace(
              new NamespaceBuilder()
                  .withNewMetadata()
                  .withName(namespace)
                  .withLabels(labels)
                  .endMetadata()
                  .build());
    }
  }

  @Override
  public void applySecret(
      Map<String, String> config, String namespace, String pullSecret, Map<String, String> labels) {
    Map<String, String> commonLabels = Objects.requireNonNullElse(labels, Map.of());
    try (KubernetesClient client = getClient(config);
        InputStream pullSecretStream =
            Files.newInputStream(Paths.get(pullSecret), StandardOpenOption.READ); ) {
      List<HasMetadata> resources = client.load(pullSecretStream).items();
      // Labels already in the provider's pull secret win.
      for (HasMetadata resource : resources) {
        Map<String, String> resourceLabels = new HashMap<>(commonLabels);
        if (resource.getMetadata().getLabels() != null) {
          resourceLabels.putAll(resource.getMetadata().getLabels());
        }
        resource.getMetadata().setLabels(resourceLabels);
      }
      client.resourceList(resources).inNamespace(namespace).createOrReplace();
    } catch (IOException e) {
      throw new RuntimeException("Unable to get the pullSecret ", e);
    }
  }

  @Override
  public List<Pod> getPodInfos(
      Map<String, String> config, String helmReleaseName, String namespace) {
    try (KubernetesClient client = getClient(config)) {
      return client
          .pods()
          .inNamespace(namespace)
          .withLabel("release", helmReleaseName)
          .list()
          .getItems();
    }
  }

  @Override
  public List<Service> getServices(
      Map<String, String> config, String helmReleaseName, String namespace) {
    try (KubernetesClient client = getClient(config)) {
      return client
          .services()
          .inNamespace(namespace)
          .withLabel("release", helmReleaseName)
          .list()
          .getItems();
    }
  }

  @Override
  public List<Namespace> getNamespaces(Map<String, String> config) {
    try (KubernetesClient client = getClient(config)) {
      return client.namespaces().list().getItems();
    }
  }

  @Override
  public boolean dbNamespaceExists(
      Map<String, String> config, String namespace, Map<String, String> labels) {
    throw new UnsupportedOperationException("Unimplemented method 'dbNamespaceExists'");
  }

  @Override
  public PodStatus getPodStatus(Map<String, String> config, String namespace, String podName) {
    try (KubernetesClient client = getClient(config)) {
      return client.pods().inNamespace(namespace).withName(podName).get().getStatus();
    }
  }

  @Override
  public Pod getPodObject(Map<String, String> config, String namespace, String podName) {
    try (KubernetesClient client = getClient(config)) {
      return client.pods().inNamespace(namespace).withName(podName).get();
    }
  }

  @Override
  public String getCloudProvider(Map<String, String> config) {
    try (KubernetesClient client = getClient(config)) {
      Node node = client.nodes().list().getItems().get(0);
      NodeSpec spec = node.getSpec();
      String provider = spec.getProviderID().split(":")[0];
      return provider;
    }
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
    String universeIdentifier, universeLabel;
    if (k8sNewLabels) {
      universeLabel = "app.kubernetes.io/part-of";
      universeIdentifier = universeName;
    } else {
      universeLabel = "release";
      universeIdentifier = universePrefix;
    }
    try (KubernetesClient client = getClient(config)) {
      // We don't use service-type=endpoint selector for backwards
      // compatibility with old charts which don't have service-type
      // label on endpoint/exposed services.
      List<Service> services =
          client
              .services()
              .inNamespace(namespace)
              .withLabel(appLabel, appName)
              .withLabel(universeLabel, universeIdentifier)
              .withLabelNotIn("service-type", "headless", "non-endpoint")
              .list()
              .getItems();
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
  }

  @Override
  public List<Node> getNodeInfos(Map<String, String> config) {
    try (KubernetesClient client = getClient(config)) {
      return client.nodes().list().getItems();
    }
  }

  @Override
  public Secret getSecret(
      Map<String, String> config, String secretName, @Nullable String namespace) {
    try (KubernetesClient client = getClient(config)) {
      if (namespace == null) {
        return client.secrets().withName(secretName).get();
      }
      return client.secrets().inNamespace(namespace).withName(secretName).get();
    }
  }

  @Override
  public void PauseAllPodsInRelease(
      Map<String, String> config, String universePrefix, String namespace, boolean newNamingStyle) {
    throw new UnsupportedOperationException("Unimplemented method 'resourceExists'");
  }

  @Override
  public void updateNumNodes(
      Map<String, String> config,
      String universePrefix,
      String namespace,
      int numNodes,
      boolean newNamingStyle) {
    String appLabel = newNamingStyle ? "app.kubernetes.io/name" : "app";
    try (KubernetesClient client = getClient(config)) {
      // https://github.com/fabric8io/kubernetes-client/issues/3948
      MixedOperation<StatefulSet, StatefulSetList, RollableScalableResource<StatefulSet>>
          statefulSets = client.apps().statefulSets();
      statefulSets
          .inNamespace(namespace)
          .withLabel("release", universePrefix)
          .withLabel(appLabel, "yb-tserver")
          .list()
          .getItems()
          .forEach(
              s ->
                  statefulSets
                      .inNamespace(namespace)
                      .withName(s.getMetadata().getName())
                      .scale(numNodes));
    }
  }

  @Override
  public void deleteStorage(
      UUID universeUUID,
      Map<String, String> config,
      Collection<String> helmReleaseNames,
      String namespace) {
    String[] releaseNames = helmReleaseNames.toArray(new String[0]);
    try (KubernetesClient client = getClient(config)) {
      client
          .apps()
          .statefulSets()
          .inNamespace(namespace)
          .withLabelIn("release", releaseNames)
          .delete();
      client
          .persistentVolumeClaims()
          .inNamespace(namespace)
          .withLabelIn("release", releaseNames)
          .delete();
    }
  }

  @Override
  public void deleteUnusedPVCs(
      Map<String, String> config,
      String namespace,
      String helmReleaseName,
      String appName,
      boolean newNamingStyle,
      int replicaCount,
      Duration readyTimeout) {
    throw new UnsupportedOperationException("Unimplemented method 'deleteAllServerTypePods'");
  }

  @Override
  public void deleteNamespace(Map<String, String> config, String namespace) {
    try (KubernetesClient client = getClient(config)) {
      client.namespaces().withName(namespace).delete();
    }
  }

  @Override
  public void deletePod(Map<String, String> config, String namespace, String podName) {
    try (KubernetesClient client = getClient(config)) {
      client.pods().inNamespace(namespace).withName(podName).delete();
    }
  }

  @Override
  public List<Event> getEvents(Map<String, String> config, String namespace) {
    try (KubernetesClient client = getClient(config)) {
      return client.events().v1().events().inNamespace(namespace).list().getItems();
    }
  }

  @Override
  public boolean deleteStatefulSet(Map<String, String> config, String namespace, String stsName) {
    try (KubernetesClient client = getClient(config)) {
      // We just check if the list of StatusDetails is empty or not.
      return client
          .apps()
          .statefulSets()
          .inNamespace(namespace)
          .withName(stsName)
          .withPropagationPolicy(DeletionPropagation.ORPHAN)
          .delete()
          .isEmpty();
    }
  }

  @Override
  public void deleteStatefulSet(
      Map<String, String> config,
      String namespace,
      String helmReleaseName,
      String appName,
      boolean newNamingStyle) {
    throw new UnsupportedOperationException("Unimplemented method 'deleteStatefulSet'");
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
    Map<String, String> labels = ImmutableMap.of(appLabel, appName, "release", helmReleaseName);
    try (KubernetesClient client = getClient(config)) {
      List<PersistentVolumeClaim> pvcs =
          client
              .persistentVolumeClaims()
              .inNamespace(namespace)
              .withLabels(labels)
              .list()
              .getItems();
      for (PersistentVolumeClaim pvc : pvcs) {
        log.info("Updating PVC size for {} to {}", pvc.getMetadata().getName(), newDiskSize);
        pvc.getSpec().getResources().getRequests().put("storage", new Quantity(newDiskSize));
        // The .withName is so we can chain the .patch, an update to the client
        // seems to have changed it so that this is required.
        client
            .persistentVolumeClaims()
            .withName(pvc.getMetadata().getName())
            .patch(PatchContext.of(PatchType.STRATEGIC_MERGE), pvc);
      }
      return true;
    }
  }

  @Override
  public void copyFileToPod(
      Map<String, String> config,
      String namespace,
      String podName,
      String containerName,
      String srcFilePath,
      String destFilePath) {
    try (KubernetesClient client = getClient(config)) {
      client
          .pods()
          .inNamespace(namespace)
          .withName(podName)
          .inContainer(containerName)
          .file(destFilePath)
          .upload(Paths.get(srcFilePath));
    }
  }

  @Override
  public String executeCommandInPodContainer(
      Map<String, String> config,
      String namespace,
      String podName,
      String containerName,
      List<String> commandArgs) {
    try (KubernetesClient client = getClient(config)) {
      ByteArrayOutputStream baos = new ByteArrayOutputStream();
      CompletableFuture<String> data = new CompletableFuture<>();
      client
          .pods()
          .inNamespace(namespace)
          .withName(podName)
          .inContainer(containerName)
          .writingOutput(baos)
          .writingError(baos)
          .usingListener(new SimpleListener(data, baos))
          .exec(commandArgs.stream().toArray(String[]::new));
      try {
        // Wait for command to complete and get results
        return data.get(300, TimeUnit.SECONDS);
      } catch (Exception e) {
        log.error("Error while executing command: " + e.getMessage());
        throw new RuntimeException("Error while executing command: " + e.getMessage());
      }
    }
  }

  @Override
  public String getStorageClassName(
      Map<String, String> config,
      String namespace,
      String universePrefix,
      boolean forMaster,
      boolean newNamingStyle) {
    // TODO: Implement when switching to native client implementation
    return null;
  }

  @Override
  public boolean storageClassAllowsExpansion(Map<String, String> config, String storageClassName) {
    // TODO: Implement when switching to native client implementation
    return true;
  }

  @Override
  public void diff(Map<String, String> config, String inputYamlFilePath) {
    // TODO(anijhawan): Implement this when we get a chance.
  }

  @Override
  public String getCurrentContext(Map<String, String> azConfig) {
    // TODO Auto-generated method stub
    return null;
  }

  @Override
  public String execCommandProcessErrors(Map<String, String> config, List<String> commandList) {
    // TODO Auto-generated method stub
    return null;
  }

  @Override
  public String getK8sResource(
      Map<String, String> config, String k8sResource, String namespace, String outputFormat) {
    // TODO Auto-generated method stub
    return null;
  }

  @Override
  public String getEvents(Map<String, String> config, String namespace, String string) {
    // TODO Auto-generated method stub
    return null;
  }

  @Override
  public String getK8sVersion(Map<String, String> config, String outputFormat) {
    // TODO Auto-generated method stub
    return null;
  }

  @Override
  public String getPlatformNamespace() {
    // TODO Auto-generated method stub
    return null;
  }

  @Override
  public String getPlatformPodName() {
    // TODO Auto-generated method stub
    return null;
  }

  @Override
  public String getHelmValues(
      Map<String, String> config, String namespace, String helmReleaseName, String outputFormat) {
    // TODO Auto-generated method stub
    return null;
  }

  @Override
  public List<RoleData> getAllRoleDataForServiceAccountName(
      Map<String, String> config, String serviceAccountName) {
    // TODO Auto-generated method stub
    return null;
  }

  @Override
  public String getServiceAccountPermissions(
      Map<String, String> config, RoleData roleData, String outputFormat) {
    // TODO Auto-generated method stub
    return null;
  }

  @Override
  public String getStorageClass(
      Map<String, String> config, String storageClassName, String outputFormat) {
    // TODO Auto-generated method stub
    return null;
  }

  @Override
  public StorageClass getStorageClass(Map<String, String> config, String storageClassName) {
    throw new UnsupportedOperationException("Unimplemented method 'getStorageClass'");
  }

  @Override
  public String getKubeconfigUser(Map<String, String> config) {
    // TODO Auto-generated method stub
    return null;
  }

  @Override
  public String getKubeconfigCluster(Map<String, String> config) {
    // TODO Auto-generated method stub
    return null;
  }

  @Override
  public List<PersistentVolumeClaim> getPVCs(
      Map<String, String> config,
      String namespace,
      String helmReleaseName,
      String appName,
      boolean newNamingStyle) {
    // TODO Auto-generated method stub
    throw new UnsupportedOperationException("Unimplemented method 'getPVCNames'");
  }

  @Override
  public List<Quantity> getPVCSizeList(
      Map<String, String> config,
      String namespace,
      String helmReleaseName,
      String appName,
      boolean newNamingStyle) {
    throw new UnsupportedOperationException("Unimplemented method 'getPVCNames'");
  }

  @Override
  public List<Pod> getPods(
      Map<String, String> config,
      String namespace,
      String helmReleaseName,
      String appName,
      boolean newNamingStyle) {
    // TODO Auto-generated method stub
    throw new UnsupportedOperationException("Unimplemented method 'getPods'");
  }

  public void deleteAllServerTypePods(
      Map<String, String> config,
      String namespace,
      ServerType serverType,
      String releaseName,
      boolean newNamingStyle) {
    // TODO Auto-generated method stub
    throw new UnsupportedOperationException("Unimplemented method 'deleteAllServerTypePods'");
  }

  @Override
  public boolean resourceExists(
      Map<String, String> config, String resourceType, String resourceName, String namespace) {
    // TODO Auto-generated method stub
    throw new UnsupportedOperationException("Unimplemented method 'resourceExists'");
  }

  @Override
  public Map<ServerType, String> getServerTypeGflagsChecksumMap(
      String namespace,
      String helmReleaseName,
      Map<String, String> config,
      boolean newNamingStyle) {
    // TODO Auto-generated method stub
    throw new UnsupportedOperationException("Unimplemented method 'getServerTypeGflagsChecksum'");
  }

  @Override
  public String getCertChecksum(
      String namespace, String helmReleaseName, Map<String, String> config) {
    // TODO Auto-generated method stub
    throw new UnsupportedOperationException("Unimplemented method 'getCertChecksum'");
  }

  @Override
  public void deleteNamespacedService(
      Map<String, String> config, String namespace, String universeName) {
    // TODO Auto-generated method stub
    throw new UnsupportedOperationException("Unimplemented method 'deleteNamespacedService'");
  }

  @Override
  public void deleteNamespacedService(
      Map<String, String> config,
      String namespace,
      String universeName,
      @Nullable Set<String> serviceNames) {
    // TODO Auto-generated method stub
    throw new UnsupportedOperationException("Unimplemented method 'deleteNamespacedService'");
  }

  @Override
  public void updateNamespacedServiceOwnership(
      Map<String, String> config, String namespace, String universeName, String ownerReleaseName) {
    // TODO Auto-generated method stub
    throw new UnsupportedOperationException(
        "Unimplemented method 'updateNamespacedServiceOwnership'");
  }

  @Override
  public List<Service> getNamespacedServices(
      Map<String, String> config, String namespace, String universeName) {
    // TODO Auto-generated method stub
    throw new UnsupportedOperationException("Unimplemented method 'getNamespacedServices'");
  }

  @Override
  public boolean checkStatefulSetStatus(
      Map<String, String> config, String namespace, String labelSelector, int replicaCount) {
    try (KubernetesClient client = getClient(config)) {
      List<StatefulSet> statefulSets =
          client
              .apps()
              .statefulSets()
              .inNamespace(namespace)
              .withLabelSelector(labelSelector)
              .list()
              .getItems();
      if (statefulSets.size() != 1) {
        throw new RuntimeException(
            String.format(
                "Expected one StatefulSet for label selector %s, found %d",
                labelSelector, statefulSets.size()));
      }
      StatefulSetStatus statefulSetStatus = statefulSets.get(0).getStatus();
      Map<String, Integer> status = new HashMap<>();
      status.put("replicas", -1);
      status.put("readyReplicas", -1);
      status.put("availableReplicas", -1);
      if (statefulSetStatus != null) {
        if (statefulSetStatus.getReplicas() != null) {
          status.put("replicas", statefulSetStatus.getReplicas());
        }
        if (statefulSetStatus.getReadyReplicas() != null) {
          status.put("readyReplicas", statefulSetStatus.getReadyReplicas());
        }
        if (statefulSetStatus.getAvailableReplicas() != null) {
          status.put("availableReplicas", statefulSetStatus.getAvailableReplicas());
        }
      }
      return isStatefulSetReady(status, replicaCount);
    }
  }
}
