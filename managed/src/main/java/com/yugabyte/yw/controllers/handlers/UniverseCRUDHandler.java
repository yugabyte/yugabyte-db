/*
 * Copyright 2021 YugabyteDB, Inc. and Contributors
 *
 * Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
 * may not use this file except in compliance with the License. You
 * may obtain a copy of the License at
 *
 * http://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt
 */

package com.yugabyte.yw.controllers.handlers;

import static com.yugabyte.yw.common.Util.CONNECTION_POOLING_PREVIEW_VERSION;
import static com.yugabyte.yw.common.Util.CONNECTION_POOLING_STABLE_VERSION;
import static com.yugabyte.yw.common.Util.isKubernetesBasedUniverse;
import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.CONFLICT;
import static play.mvc.Http.Status.INTERNAL_SERVER_ERROR;

import com.fasterxml.jackson.core.JsonProcessingException;
import com.google.common.annotations.VisibleForTesting;
import com.google.common.collect.ImmutableMap;
import com.google.common.collect.SetMultimap;
import com.google.inject.Inject;
import com.typesafe.config.Config;
import com.yugabyte.yw.cloud.CloudAPI;
import com.yugabyte.yw.cloud.PublicCloudConstants.Architecture;
import com.yugabyte.yw.cloud.PublicCloudConstants.OsType;
import com.yugabyte.yw.cloud.oci.OCICloudUtil;
import com.yugabyte.yw.commissioner.Commissioner;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.commissioner.tasks.AddOnClusterDelete;
import com.yugabyte.yw.commissioner.tasks.DestroyUniverse;
import com.yugabyte.yw.commissioner.tasks.ReadOnlyClusterDelete;
import com.yugabyte.yw.commissioner.tasks.ReadOnlyKubernetesClusterDelete;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.commissioner.tasks.UpdateOOMServiceState;
import com.yugabyte.yw.commissioner.tasks.XClusterConfigTaskBase;
import com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesCommandExecutor;
import com.yugabyte.yw.common.AppConfigHelper;
import com.yugabyte.yw.common.CustomerTaskManager;
import com.yugabyte.yw.common.ImageBundleUtil;
import com.yugabyte.yw.common.KubernetesManagerFactory;
import com.yugabyte.yw.common.KubernetesUtil;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.RedactingService;
import com.yugabyte.yw.common.RedactingService.RedactionTarget;
import com.yugabyte.yw.common.ReleaseContainer;
import com.yugabyte.yw.common.ReleaseManager;
import com.yugabyte.yw.common.TableSpaceStructures;
import com.yugabyte.yw.common.TableSpaceUtil;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.backuprestore.ybc.YbcManager;
import com.yugabyte.yw.common.certmgmt.CertConfigType;
import com.yugabyte.yw.common.certmgmt.CertificateHelper;
import com.yugabyte.yw.common.certmgmt.EncryptionInTransitUtil;
import com.yugabyte.yw.common.certmgmt.RpcClientCert;
import com.yugabyte.yw.common.certmgmt.providers.VaultPKI;
import com.yugabyte.yw.common.config.CustomerConfKeys;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.ProviderConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.RuntimeConfigFactory;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.config.impl.SettableRuntimeConfigFactory;
import com.yugabyte.yw.common.gflags.GFlagGroup.GroupName;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.common.gflags.GFlagsValidation;
import com.yugabyte.yw.common.gflags.SpecificGFlags;
import com.yugabyte.yw.common.inject.StaticInjectorHolder;
import com.yugabyte.yw.common.kms.EncryptionAtRestManager;
import com.yugabyte.yw.common.kms.util.EncryptionAtRestUtil.EncryptionKey;
import com.yugabyte.yw.common.operator.KubernetesResourceDetails;
import com.yugabyte.yw.common.operator.utils.OperatorUtils;
import com.yugabyte.yw.common.password.PasswordPolicyService;
import com.yugabyte.yw.common.services.YBClientService;
import com.yugabyte.yw.common.utils.ManagedLoadBalancerUtil;
import com.yugabyte.yw.common.utils.Pair;
import com.yugabyte.yw.forms.AdditionalServicesStateData;
import com.yugabyte.yw.forms.CertsRotateParams;
import com.yugabyte.yw.forms.DiskIncreaseFormData;
import com.yugabyte.yw.forms.HierarchicalNodesSpec;
import com.yugabyte.yw.forms.ImportUniverseTaskParams;
import com.yugabyte.yw.forms.ResizeNodeParams;
import com.yugabyte.yw.forms.TlsConfigUpdateParams;
import com.yugabyte.yw.forms.TlsToggleParams;
import com.yugabyte.yw.forms.UniverseConfigureTaskParams;
import com.yugabyte.yw.forms.UniverseConfigureTaskParams.ClusterOperationType;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ClusterType;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UniverseResp;
import com.yugabyte.yw.forms.UniverseTaskParams;
import com.yugabyte.yw.forms.UpgradeParams;
import com.yugabyte.yw.forms.UpgradeTaskParams;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.CertificateInfo;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.CustomerTask.TargetType;
import com.yugabyte.yw.models.ImageBundle;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.ProviderDetails;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.CloudInfoInterface;
import com.yugabyte.yw.models.helpers.CloudSpecificInfo;
import com.yugabyte.yw.models.helpers.CommonUtils;
import com.yugabyte.yw.models.helpers.CrossCloudFederationTarget;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.TaskType;
import com.yugabyte.yw.models.helpers.exporters.audit.AuditLogConfig;
import io.ebean.DB;
import java.io.IOException;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collection;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Optional;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.function.Function;
import java.util.function.Predicate;
import java.util.stream.Collectors;
import javax.annotation.Nullable;
import javax.inject.Singleton;
import javax.validation.constraints.NotNull;
import lombok.Data;
import org.apache.commons.collections4.CollectionUtils;
import org.apache.commons.lang3.StringUtils;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.client.YBClientApi;
import play.libs.Json;
import play.mvc.Http;
import play.mvc.Http.Status;

@Singleton
public class UniverseCRUDHandler {

  private static final String FIPS_STABLE_RELEASE = "2025.2.0.0-b18";
  private static final String FIPS_PREVIEW_RELEASE = "2.29.0.0-b31";

  private static final Logger LOG = LoggerFactory.getLogger(UniverseCRUDHandler.class);

  @Inject private Commissioner commissioner;

  @Inject private EncryptionAtRestManager keyManager;

  @Inject private Config appConfig;

  @Inject private RuntimeConfigFactory runtimeConfigFactory;

  @Inject private SettableRuntimeConfigFactory settableRuntimeConfigFactory;

  @Inject private RuntimeConfGetter confGetter;

  @Inject private KubernetesManagerFactory kubernetesManagerFactory;
  @Inject private PasswordPolicyService passwordPolicyService;

  @Inject private UpgradeUniverseHandler upgradeUniverseHandler;

  @Inject private YbcManager ybcManager;

  @Inject private ReleaseManager releaseManager;

  @Inject private CertificateHelper certificateHelper;

  @Inject private GFlagsValidation gFlagsValidation;

  @Inject private YBClientService ybService;

  @Inject private CloudAPI.Factory cloudAPIFactory;

  public enum OpType {
    CONFIGURE,
    CREATE,
    UPDATE
  }

  /**
   * Function to Trim keys and values of the passed map.
   *
   * @param data key value pairs.
   * @return key value pairs with trim keys and values.
   */
  @VisibleForTesting
  public static Map<String, String> trimFlags(Map<String, String> data) {
    Map<String, String> trimData = new HashMap<>();
    for (Map.Entry<String, String> intent : data.entrySet()) {
      String key = intent.getKey();
      String value = intent.getValue();
      trimData.put(key.trim(), value.trim());
    }
    return trimData;
  }

  public static Set<UniverseDefinitionTaskParams.UpdateOptions> getUpdateOptions(
      UniverseDefinitionTaskParams taskParams,
      UniverseConfigureTaskParams.ClusterOperationType clusterOperation) {
    Cluster cluster =
        taskParams.getCurrentClusterType().equals(UniverseDefinitionTaskParams.ClusterType.PRIMARY)
            ? taskParams.getPrimaryCluster()
            : taskParams.getReadOnlyClusters().get(0);
    return getUpdateOptions(
            taskParams,
            clusterOperation,
            cluster,
            PlacementInfoUtil.getUniverseForParams(taskParams))
        .getUpdateOptions();
  }

  @Data
  public static class UpdateOptionsState {
    private boolean hasResizeChanges;
    private Set<String> resizeRestrictions = new HashSet<>();
    private Set<UniverseDefinitionTaskParams.UpdateOptions> updateOptions = new HashSet<>();
  }

  public static UpdateOptionsState getUpdateOptions(
      UniverseDefinitionTaskParams taskParams,
      UniverseConfigureTaskParams.ClusterOperationType clusterOperation,
      Cluster cluster,
      @Nullable Universe universe) {
    UpdateOptionsState result = new UpdateOptionsState();
    boolean isK8s = Util.isKubernetesBasedUniverse(taskParams);
    if (clusterOperation == UniverseConfigureTaskParams.ClusterOperationType.CREATE
        || universe == null) {
      result.updateOptions =
          Collections.singleton(UniverseDefinitionTaskParams.UpdateOptions.UPDATE);
      return result;
    }
    Cluster currentCluster = universe.getCluster(cluster.uuid);
    Set<NodeDetails> nodesInCluster = taskParams.getNodesInCluster(cluster.uuid);
    boolean hasChangedNodes = false;
    boolean hasRemainingNodes = false;
    RuntimeConfGetter runtimeConfGetter =
        StaticInjectorHolder.injector().instanceOf(RuntimeConfGetter.class);

    // Checking only provider ids.
    // Some of the provider settings are checked separately.
    // The rest are not supposed to be changed by edit flow.
    // Rejecting changes to the ones that cannot be edited is tracked
    // in https://yugabyte.atlassian.net/browse/PLAT-24294
    boolean providersChanged = !haveSameProviderIds(cluster, currentCluster);

    // The resize checks resolve existing nodes against the new intent, which has no spec for a
    // removed provider. A provider change rules out smart resize anyway, and the provider list
    // restriction already says why.
    String smartResizeRestriction =
        providersChanged
            ? null
            : ResizeNodeParams.getResizeIsPossibleError(
                cluster.uuid,
                currentCluster.userIntent,
                cluster.userIntent,
                universe,
                runtimeConfGetter);

    boolean smartResizePossible = !providersChanged && smartResizeRestriction == null;

    boolean samePlacement =
        PlacementInfoUtil.isSamePlacement(currentCluster.placementInfo, cluster.placementInfo);

    Set<String> nonNodeChanges = new HashSet<>();
    addIf(nonNodeChanges, !cluster.areTagsSame(currentCluster), "There are changes in tags");
    addIf(
        nonNodeChanges,
        !Objects.equals(
            PlacementInfoUtil.getDefaultRegion(universe.getUniverseDetails()),
            PlacementInfoUtil.getDefaultRegion(taskParams)),
        "The default region is changed");
    addIf(
        nonNodeChanges,
        PlacementInfoUtil.didAffinitizedLeadersChange(
            currentCluster.placementInfo, cluster.placementInfo),
        "The affinitized leaders set is changed");
    addIf(
        nonNodeChanges,
        PlacementInfoUtil.areReplicasChanged(currentCluster.placementInfo, cluster.placementInfo),
        "The replicas distribution is changed");
    addIf(
        nonNodeChanges,
        isRegionListUpdate(cluster, currentCluster),
        "The list of regions is changed");
    addIf(
        nonNodeChanges,
        cluster.userIntent.replicationFactor != currentCluster.userIntent.replicationFactor,
        "The replication factor is changed");
    addIf(
        nonNodeChanges,
        !providersChanged && isKubernetesVolumeUpdate(cluster, currentCluster),
        "Kubernetes volume is changed");
    addIf(
        nonNodeChanges,
        isKubernetesNodeSpecUpdate(cluster, currentCluster),
        "Kubernetes node specification is changed");
    addIf(nonNodeChanges, providersChanged, "The list of providers is changed");

    // With a new provider, nodesInCluster holds nodes that currentCluster has no spec for, and
    // isSameInstanceTypes would NPE on them.
    addIf(
        nonNodeChanges,
        isK8s
            && !providersChanged
            && !isSameInstanceTypes(cluster.userIntent, currentCluster.userIntent, nodesInCluster),
        "Kubernetes instance types are changed");
    // Only the flat enableExposingService is compared, not the per-provider exposingServiceState.
    // Nothing directly rejects k8s universes with provider specifications, but they are not fully
    // supported yet; the support will be added in https://yugabyte.atlassian.net/browse/PLAT-21849
    addIf(
        nonNodeChanges,
        cluster.userIntent.enableExposingService != currentCluster.userIntent.enableExposingService,
        "Kubernetes load balancer exposing state is changed");
    addIf(
        nonNodeChanges,
        ManagedLoadBalancerUtil.isChanged(currentCluster, cluster),
        "Managed load balancer state is changed");

    Set<String> nodeSettingsChanges = getNodeSettingsChanges(taskParams, universe, cluster);

    for (NodeDetails node : nodesInCluster) {
      if (node.state == NodeState.ToBeAdded || node.state == NodeState.ToBeRemoved) {
        hasChangedNodes = true;
      } else {
        hasRemainingNodes = true;
      }
    }
    if (!hasRemainingNodes) {
      result.updateOptions.add(UniverseDefinitionTaskParams.UpdateOptions.FULL_MOVE);
      if (!samePlacement) {
        smartResizePossible = false;
      }
    } else {
      if (hasChangedNodes || !samePlacement || !nonNodeChanges.isEmpty()) {
        result.updateOptions.add(UniverseDefinitionTaskParams.UpdateOptions.UPDATE);
      } else if (GFlagsUtil.checkGFlagsByIntentChange(
          currentCluster.userIntent, cluster.userIntent)) {
        result.updateOptions.add(UniverseDefinitionTaskParams.UpdateOptions.GFLAGS_UPGRADE);
      }
    }
    // Note, that kubernetes spec update is not included here (although it looks like it should be)
    // because it resulted in UPDATE option from the beginning.
    result.hasResizeChanges =
        ResizeNodeParams.hasResizeChanges(
            currentCluster.userIntent,
            cluster.userIntent,
            getNodesOfKeptProviders(
                universe.getNodesInCluster(cluster.uuid), cluster, currentCluster));
    if (smartResizePossible
        && nonNodeChanges.isEmpty()
        && samePlacement
        && nodeSettingsChanges.isEmpty()) {
      if (isSameInstanceTypes(
          cluster.userIntent,
          currentCluster.userIntent,
          taskParams.getNodesInCluster(cluster.uuid))) {
        result.updateOptions.add(
            UniverseDefinitionTaskParams.UpdateOptions.SMART_RESIZE_NON_RESTART);
      } else if (!isK8s) {
        result.updateOptions.add(UniverseDefinitionTaskParams.UpdateOptions.SMART_RESIZE);
      }
    } else {
      if (result.hasResizeChanges && smartResizeRestriction != null) {
        // hasResizeChanges compares DeviceInfo strictly, while getResizeIsPossibleError ignores
        // some device differences (e.g. null current device info) and reports NOTHING_CHANGED.
        // Those differences still rule out an in-place resize, so name them instead.
        result.resizeRestrictions.add(
            ResizeNodeParams.NOTHING_CHANGED.equals(smartResizeRestriction)
                ? ResizeNodeParams.UNSUPPORTED_DEVICE_CHANGES
                : smartResizeRestriction);
      }
      if (!samePlacement) {
        result.resizeRestrictions.add("Placement has changed");
      }
      result.resizeRestrictions.addAll(nodeSettingsChanges);
      result.resizeRestrictions.addAll(nonNodeChanges);
    }
    return result;
  }

  /**
   * Settings that can only be applied to a cluster by replacing its nodes: the cluster-wide ones,
   * plus the per-provider ones for every provider in both the old and new cluster states.
   */
  public static boolean areNodeSettingsChanged(
      UniverseDefinitionTaskParams taskParams, Universe universe, Cluster cluster) {
    return !getNodeSettingsChanges(taskParams, universe, cluster).isEmpty();
  }

  private static Set<String> getNodeSettingsChanges(
      UniverseDefinitionTaskParams taskParams, Universe universe, Cluster cluster) {
    Cluster currentCluster = universe.getCluster(cluster.uuid);
    Set<String> reasons = new HashSet<>();
    addClusterNodeSettingsChanges(reasons, taskParams, universe, cluster, currentCluster);
    Set<UUID> providerUUIDs = new HashSet<>(cluster.userIntent.getAllProviderUUIDs());
    providerUUIDs.retainAll(currentCluster.userIntent.getAllProviderUUIDs());
    for (UUID providerUUID : providerUUIDs) {
      addProviderNodeSettingsChanges(
          reasons, cluster, currentCluster, Provider.getOrBadRequest(providerUUID));
    }
    return reasons;
  }

  private static void addIf(Set<String> reasons, boolean condition, String reason) {
    if (condition) {
      reasons.add(reason);
    }
  }

  // Existing nodes of providers the edit keeps: the new intent has no spec for the others.
  private static List<NodeDetails> getNodesOfKeptProviders(
      Collection<NodeDetails> nodes, Cluster cluster, Cluster currentCluster) {
    Set<UUID> newProviders = cluster.userIntent.getAllProviderUUIDs();
    return nodes.stream()
        .filter(n -> newProviders.contains(currentCluster.getProviderUUIDForNode(n)))
        .toList();
  }

  /**
   * Checks whether there are some changes in settings, that could be only applied by fully
   * replacing node. This doesn't contain fields like instance type, because there is an alternative
   * to FULL_MOVE for those fields.
   */
  public static boolean areNodeSettingsChanged(
      UniverseDefinitionTaskParams taskParams,
      Universe universe,
      Cluster cluster,
      Cluster currentCluster,
      Provider provider) {
    Set<String> reasons = new HashSet<>();
    addClusterNodeSettingsChanges(reasons, taskParams, universe, cluster, currentCluster);
    addProviderNodeSettingsChanges(reasons, cluster, currentCluster, provider);
    return !reasons.isEmpty();
  }

  private static void addClusterNodeSettingsChanges(
      Set<String> reasons,
      UniverseDefinitionTaskParams taskParams,
      Universe universe,
      Cluster cluster,
      Cluster currentCluster) {
    if (areCommunicationPortsChanged(taskParams, universe)) {
      LOG.debug(
          "communicationPorts has changed from {} to {}",
          universe.getUniverseDetails().communicationPorts,
          taskParams.communicationPorts);
      reasons.add("Communication ports are changed");
    }
    if (currentCluster.userIntent.assignPublicIP != cluster.userIntent.assignPublicIP) {
      LOG.debug(
          "assignPublicIP has changed from {} to {}",
          currentCluster.userIntent.assignPublicIP,
          cluster.userIntent.assignPublicIP);
      reasons.add("Whether to assign public IP is changed");
    }
  }

  private static void addProviderNodeSettingsChanges(
      Set<String> reasons, Cluster cluster, Cluster currentCluster, Provider provider) {
    addIf(
        reasons,
        isAwsArnChanged(cluster, currentCluster, provider),
        "The aws instance profile is changed");
    UUID currentBundle =
        currentCluster.userIntent.getImageBundleUUIDForProvider(provider.getUuid());
    UUID newBundle = cluster.userIntent.getImageBundleUUIDForProvider(provider.getUuid());
    if (!Objects.equals(currentBundle, newBundle)) {
      LOG.debug("imageBundleUUID has changed from {} to {}", currentBundle, newBundle);
      reasons.add("The image bundle is changed");
    }
  }

  /**
   * Verify that the set of provider ids remains the same. The changes in provider settings itself
   * should be checked separately, since different properties can lead to different updates (tags
   * update -> simple update operation imagebundle update -> full move, instance change -> smart
   * resize)
   *
   * @param cluster new version of cluster
   * @param currentCluster current version of cluster
   * @return true if providers ids are same
   */
  @VisibleForTesting
  static boolean haveSameProviderIds(@NotNull Cluster cluster, @NotNull Cluster currentCluster) {
    return Objects.equals(
        currentCluster.userIntent.getAllProviderUUIDs(), cluster.userIntent.getAllProviderUUIDs());
  }

  private static boolean isRegionListUpdate(Cluster cluster, Cluster currentCluster) {
    List<UUID> newList =
        cluster.userIntent.regionList == null
            ? new ArrayList<>()
            : new ArrayList<>(cluster.userIntent.regionList);
    List<UUID> currentList =
        currentCluster.userIntent.regionList == null
            ? new ArrayList<>()
            : new ArrayList<>(currentCluster.userIntent.regionList);
    return !Objects.equals(newList, currentList);
  }

  private static boolean isKubernetesVolumeUpdate(Cluster cluster, Cluster currentCluster) {
    if (!currentCluster.userIntent.getAllCloudTypes().contains(Common.CloudType.kubernetes)) {
      return false;
    }
    Set<UUID> currentAZs = currentCluster.placementInfo.getAllAZUUIDs();
    for (UUID azUUID : cluster.placementInfo.getAllAZUUIDs()) {
      // Skip for new AZs being added
      if (!currentAZs.contains(azUUID)) {
        continue;
      }
      for (ServerType serverType : new ServerType[] {ServerType.TSERVER, ServerType.MASTER}) {
        DeviceInfo newDeviceInfo = cluster.userIntent.evaluateDeviceInfoForAz(azUUID, serverType);
        DeviceInfo currentDeviceInfo =
            currentCluster.userIntent.evaluateDeviceInfoForAz(azUUID, serverType);
        if (currentDeviceInfo != null
            && newDeviceInfo != null
            && currentDeviceInfo.volumeSize < newDeviceInfo.volumeSize) {
          LOG.info("Volume size changed for {}!", serverType.name().toLowerCase());
          return true;
        }
      }
    }
    return false;
  }

  /**
   * Runs {@code isChanged} on the cluster's single k8s provider. Returns false for non-k8s clusters
   * and when the provider itself changes, which is reported and rejected separately.
   *
   * <p>A k8s cluster has a single provider. Nothing validates this explicitly, but the k8s tasks
   * rely on it through {@link Util#getSingleProviderUUID}.
   */
  private static boolean isKubernetesPropertyUpdate(
      Cluster cluster, Cluster currentCluster, Predicate<UUID> isChanged) {
    if (!Util.isKubernetesBased(currentCluster)) {
      return false;
    }
    UUID providerUUID = Util.getSingleProviderUUID(currentCluster);
    if (!cluster.userIntent.getAllProviderUUIDs().contains(providerUUID)) {
      return false;
    }
    return isChanged.test(providerUUID);
  }

  public static boolean isKubernetesNodeSpecUpdate(Cluster cluster, Cluster currentCluster) {
    return isKubernetesPropertyUpdate(
        cluster,
        currentCluster,
        providerUUID -> {
          if (!Objects.equals(
              currentCluster.userIntent.getTserverK8SNodeResourceSpec(providerUUID),
              cluster.userIntent.getTserverK8SNodeResourceSpec(providerUUID))) {
            return true;
          }
          // Masters run only in the primary cluster.
          return currentCluster.clusterType == ClusterType.PRIMARY
              && !Objects.equals(
                  currentCluster.userIntent.getMasterK8SNodeResourceSpec(providerUUID),
                  cluster.userIntent.getMasterK8SNodeResourceSpec(providerUUID));
        });
  }

  private static boolean isSameInstanceTypes(
      UserIntent newIntent, UserIntent currentIntent, Collection<NodeDetails> nodes) {
    if (nodes.isEmpty()) {
      Set<UUID> commonProviders = new HashSet<>(newIntent.getAllProviderUUIDs());
      commonProviders.retainAll(currentIntent.getAllProviderUUIDs());
      for (UUID providerUUID : commonProviders) {
        if (!Objects.equals(
            newIntent.getBaseInstanceType(providerUUID),
            currentIntent.getBaseInstanceType(providerUUID))) {
          return false;
        }
      }
      return true;
    }
    for (NodeDetails nodeDetails : nodes) {
      if (!Objects.equals(
          newIntent.getInstanceTypeForNode(nodeDetails),
          currentIntent.getInstanceTypeForNode(nodeDetails))) {
        return false;
      }
    }
    return true;
  }

  public static boolean isAwsArnChanged(
      Cluster cluster, Cluster currentCluster, Provider provider) {
    if (provider.getCloudCode() != Common.CloudType.aws) {
      return false;
    }
    if (!currentCluster.userIntent.getAllProviderUUIDs().contains(provider.getUuid())
        || !cluster.userIntent.getAllProviderUUIDs().contains(provider.getUuid())) {
      return false;
    }

    String curArnString =
        currentCluster.userIntent.getAwsInstanceProfileForProvider(provider.getUuid());
    String newArnString = cluster.userIntent.getAwsInstanceProfileForProvider(provider.getUuid());

    boolean result =
        (!StringUtils.isEmpty(curArnString) || !StringUtils.isEmpty(newArnString))
            && !Objects.equals(curArnString, newArnString);

    if (result) {
      LOG.debug("awsArnString info has changed from {} to {}", curArnString, newArnString);
    }
    return result;
  }

  public static boolean areCommunicationPortsChanged(
      UniverseDefinitionTaskParams taskParams, Universe universe) {
    return taskParams.communicationPorts != null
        && !Objects.equals(
            taskParams.communicationPorts, universe.getUniverseDetails().communicationPorts);
  }

  private boolean proxyConfigChanged(
      UserIntent newIntent, UserIntent currentIntent, NodeDetails node) {
    if (!Objects.equals(
        newIntent.getProxyConfig(node.getAzUuid()),
        currentIntent.getProxyConfig(node.getAzUuid()))) {
      return true;
    }
    return false;
  }

  private Cluster getClusterFromTaskParams(UniverseConfigureTaskParams taskParams) {
    Cluster cluster;
    if (taskParams.currentClusterType.equals(UniverseDefinitionTaskParams.ClusterType.PRIMARY)) {
      cluster = taskParams.getPrimaryCluster();
    } else if (taskParams.currentClusterType.equals(
        UniverseDefinitionTaskParams.ClusterType.ASYNC)) {
      cluster = taskParams.getReadOnlyClusters().get(0);
    } else if (taskParams.currentClusterType.equals(
        UniverseDefinitionTaskParams.ClusterType.ADDON)) {
      cluster = taskParams.getAddOnClusters().get(0);
    } else {
      throw new PlatformServiceException(BAD_REQUEST, "Invalid cluster type");
    }

    return cluster;
  }

  public void configure(Customer customer, UniverseConfigureTaskParams taskParams) {
    if (taskParams.currentClusterType == null) {
      throw new PlatformServiceException(BAD_REQUEST, "currentClusterType must be set");
    }
    if (taskParams.clusterOperation == null) {
      throw new PlatformServiceException(BAD_REQUEST, "clusterOperation must be set");
    }
    // A universe UUID that doesn't exist yet configures a new universe.
    if (taskParams.getUniverseUUID() != null
        && Universe.maybeGet(taskParams.getUniverseUUID()).isPresent()) {
      Universe.getOrBadRequest(taskParams.getUniverseUUID(), customer);
    }
    Cluster cluster = getClusterFromTaskParams(taskParams);
    if (taskParams.clusterOperation == ClusterOperationType.CREATE
        && taskParams.currentClusterType == ClusterType.PRIMARY
        && !cluster.userIntent.useSystemd) {
      // Fail only for new primary cluster creation.
      throw new PlatformServiceException(
          BAD_REQUEST, "Only systemd is supported. Set useSystemd=true for the primary cluster");
    }
    UniverseDefinitionTaskParams.UserIntent userIntent = cluster.userIntent;
    if ((userIntent.masterDeviceInfo != null || userIntent.masterInstanceType != null)
        && !userIntent.dedicatedNodes) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "masterDeviceInfo and masterInstanceType can only be set when dedicated nodes for "
              + "master and tserver are selected.");
    }
    if (userIntent.dedicatedNodes) {
      checkAndInitMasterSettingsForDedicated(taskParams, userIntent);
    }
    if (userIntent.deviceInfo != null) {
      userIntent.deviceInfo.validate();
    }
    if (userIntent.masterDeviceInfo != null && userIntent.dedicatedNodes) {
      userIntent.masterDeviceInfo.validate();
    }
    if (cluster.placementInfo != null && cluster.placementInfo.hasRankOrdering()) {
      PlacementInfoUtil.validatePriority(cluster.placementInfo);
    }
    // Old geo-partitioning.
    checkGeoPartitioningParameters(customer, taskParams, OpType.CONFIGURE);

    userIntent.masterGFlags = trimFlags(userIntent.masterGFlags);
    userIntent.tserverGFlags = trimFlags(userIntent.tserverGFlags);
    for (UUID providerUUID : userIntent.getAllProviderUUIDs()) {
      if (userIntent.getBaseDeviceInfo(providerUUID) != null) {
        userIntent.getBaseDeviceInfo(providerUUID).validate();
      }
      if (userIntent.dedicatedNodes
          && userIntent.getBaseDeviceInfo(providerUUID, ServerType.MASTER) != null) {
        userIntent.getBaseDeviceInfo(providerUUID, ServerType.MASTER).validate();
      }
      String accessKeyCode = userIntent.getAccessKeyCodeForProvider(providerUUID);
      Provider provider = Provider.getOrBadRequest(providerUUID);
      if (StringUtils.isEmpty(accessKeyCode)
          && !(provider.getCloudCode() == Common.CloudType.onprem
              && provider.getDetails().skipProvisioning)) {
        accessKeyCode = appConfig.getString("yb.security.default.access.key");
        userIntent.setProviderAccessKey(providerUUID, accessKeyCode);
      }
    }

    if (appConfig.getBoolean(CommonUtils.FIPS_ENABLED)) {
      // Always create FIPS enabled universe on FIPS enabled YBA
      taskParams.fipsEnabled = true;
    }
    try {
      Universe universe = PlacementInfoUtil.getUniverseForParams(taskParams);
      PlacementInfoUtil.updateUniverseDefinition(
          taskParams, universe, customer.getId(), cluster.uuid);
      if (taskParams.clusterOperation == ClusterOperationType.EDIT) {
        Cluster universePrimaryCluster = universe.getUniverseDetails().getPrimaryCluster();
        // userIntentOverrides for kubernetes operator universes are managed by
        // operator; skip the default handling here.
        if (isKubernetesBasedUniverse(universe) && !taskParams.isKubernetesOperatorControlled) {
          cluster.userIntent.setUserIntentOverrides( // TODO
              KubernetesUtil.generateVolumeOverridesForUserIntent(
                  cluster.userIntent.getUserIntentOverrides(),
                  cluster.placementInfo.getAllAZUUIDs(),
                  universePrimaryCluster.userIntent.universeOverrides,
                  universePrimaryCluster.userIntent.azOverrides,
                  PlacementInfoUtil.findRetainedAZs(
                      cluster.placementInfo,
                      taskParams.currentClusterType == ClusterType.PRIMARY
                          ? universePrimaryCluster.placementInfo
                          : universe
                              .getUniverseDetails()
                              .getReadOnlyClusters()
                              .get(0)
                              .placementInfo)));
        }
      }
      try {
        taskParams.updateOptions =
            getUpdateOptions(taskParams, taskParams.clusterOperation, cluster, universe)
                .getUpdateOptions();
      } catch (Exception e) {
        LOG.error("Failed to calculate update options", e);
      }
      UniverseResp.fillClusterRegions(taskParams.clusters);
    } catch (IllegalStateException | IllegalArgumentException | UnsupportedOperationException e) {
      LOG.error("Failed to update universe definition", e);
      throw new PlatformServiceException(BAD_REQUEST, e.getMessage());
    }
  }

  private void checkAndInitMasterSettingsForDedicated(
      UniverseDefinitionTaskParams taskParams, UserIntent userIntent) {
    if (userIntent.isMulticloudSupport()) {
      for (UniverseDefinitionTaskParams.ProviderSpecification providerSpecification :
          userIntent.providerSpecifications) {
        if (providerSpecification == null
            || providerSpecification.getNodesSpecs() == null
            || providerSpecification.getNodesSpecs().getTserverSpecification() == null) {
          // Validation will fail later.
          continue;
        }
        HierarchicalNodesSpec.NodeSpec tserverSpec =
            providerSpecification.getNodesSpecs().getNodesSpec().getTserverSpecification();
        HierarchicalNodesSpec.NodeSpec masterSpec =
            providerSpecification.getNodesSpecs().getNodesSpec().getOrCreateMasterSpec();
        if (masterSpec.getDeviceInfo() == null) {
          masterSpec.setDeviceInfo(
              getDefaultMasterDeviceInfoForDedicated(taskParams, tserverSpec.getDeviceInfo()));
        }
        if (masterSpec.getInstanceType() == null) {
          masterSpec.setInstanceType(tserverSpec.getInstanceType());
        }
      }
    } else {
      if (userIntent.masterDeviceInfo == null && userIntent.deviceInfo != null) {
        userIntent.masterDeviceInfo =
            getDefaultMasterDeviceInfoForDedicated(taskParams, userIntent.deviceInfo);
      }
      if (userIntent.masterInstanceType == null) {
        userIntent.masterInstanceType = userIntent.instanceType;
      }
    }
  }

  private DeviceInfo getDefaultMasterDeviceInfoForDedicated(
      UniverseDefinitionTaskParams taskParams, @NotNull DeviceInfo tserverDeviceInfo) {
    return Util.isKubernetesBasedUniverse(taskParams)
        ? OperatorUtils.defaultMasterDeviceInfo()
        : (tserverDeviceInfo == null ? null : tserverDeviceInfo.clone());
  }

  // On the default-region (v1) path a default region marks the cluster as old geo-partitioned,
  // which cannot coexist with partitions. The v2 partitions path drops the default region instead.
  // Checks the partition placements too, since only the cluster placement is read elsewhere.
  private static void checkNoDefaultRegionWithPartitions(
      UniverseDefinitionTaskParams taskParams, ClusterType clusterType) {
    for (Cluster cluster : taskParams.clusters) {
      if (cluster.clusterType != clusterType || CollectionUtils.isEmpty(cluster.getPartitions())) {
        continue;
      }
      if (hasDefaultRegion(cluster.placementInfo)
          || cluster.getPartitions().stream().anyMatch(p -> hasDefaultRegion(p.getPlacement()))) {
        throw new PlatformServiceException(
            BAD_REQUEST,
            "Default region cannot be set for a "
                + (clusterType == ClusterType.PRIMARY ? "primary" : "read replica")
                + " cluster with partitions");
      }
    }
  }

  private static boolean hasDefaultRegion(@Nullable PlacementInfo placementInfo) {
    return placementInfo != null
        && placementInfo.cloudList != null
        && placementInfo.cloudList.stream().anyMatch(c -> c.defaultRegion != null);
  }

  public void checkGeoPartitioningParameters(
      Customer customer, UniverseDefinitionTaskParams taskParams, OpType op) {
    // configure() handles one cluster at a time; create and update submit every cluster in the
    // params, even when they arrive as UniverseConfigureTaskParams (PUT .../clusters/primary).
    if (op == OpType.CONFIGURE) {
      checkNoDefaultRegionWithPartitions(taskParams, taskParams.getCurrentClusterType());
    } else {
      for (ClusterType clusterType : Arrays.asList(ClusterType.PRIMARY, ClusterType.ASYNC)) {
        checkNoDefaultRegionWithPartitions(taskParams, clusterType);
      }
    }

    UUID defaultRegionUUID = PlacementInfoUtil.getDefaultRegion(taskParams);
    if (defaultRegionUUID != null) {
      UserIntent intent = taskParams.getPrimaryCluster().userIntent;
      Region defaultRegion =
          Region.getOrBadRequest(
              customer.getUuid(),
              Util.getSingleProviderUUID(taskParams.getPrimaryCluster()),
              defaultRegionUUID);
      if (!CollectionUtils.isEmpty(intent.regionList)) {
        if (!intent.regionList.contains(defaultRegionUUID)) {
          throw new PlatformServiceException(
              BAD_REQUEST, "Default region " + defaultRegion + " not in user region list.");
        }
      } else if (!taskParams.getPrimaryCluster().getAllRegionUUIDs().contains(defaultRegionUUID)) {
        throw new PlatformServiceException(
            BAD_REQUEST, "Default region " + defaultRegion + " not in the cluster placement.");
      }

      if (op == OpType.CREATE || op == OpType.UPDATE) {
        int nodesInDefRegion =
            (int)
                taskParams.nodeDetailsSet.stream()
                    .filter(n -> n.isActive() && defaultRegion.getCode().equals(n.cloudInfo.region))
                    .count();
        if (nodesInDefRegion < intent.replicationFactor) {
          if (taskParams.mastersInDefaultRegion) {
            throw new PlatformServiceException(
                BAD_REQUEST,
                String.format(
                    "Could not pick %d masters, only %d nodes available in default region %s.",
                    intent.replicationFactor, nodesInDefRegion, defaultRegion.getName()));
          } else {
            throw new PlatformServiceException(
                BAD_REQUEST,
                String.format(
                    "Could not pick %d nodes in default region %s to place enough data replicas.",
                    intent.replicationFactor, defaultRegion.getName()));
          }
        }
      }
    }
  }

  // Creates RootCA certificate if not provided and creates client certificate
  public void checkForCertificates(Customer customer, UniverseDefinitionTaskParams taskParams) {
    Cluster primaryCluster = taskParams.getPrimaryCluster();
    CertificateInfo cert;

    if (primaryCluster.userIntent.enableNodeToNodeEncrypt) {
      if (taskParams.rootCA != null) {
        cert = CertificateInfo.get(taskParams.rootCA);

        if (cert.getCertType() == CertConfigType.CustomServerCert) {
          throw new PlatformServiceException(
              BAD_REQUEST,
              "CustomServerCert are only supported for Client to Server Communication.");
        }

        if (cert.getCertType() == CertConfigType.CustomCertHostPath) {
          if (taskParams.getPrimaryCluster().userIntent.getAllCloudTypes().stream()
              .filter(ct -> ct != Common.CloudType.onprem)
              .findFirst()
              .isPresent()) {
            throw new PlatformServiceException(
                BAD_REQUEST,
                "CustomCertHostPath certificates are only supported for onprem providers.");
          }
        }

        if (cert.getCertType() == CertConfigType.HashicorpVault) {
          try {
            VaultPKI certProvider = VaultPKI.getVaultPKIInstance(cert);
            certProvider.dumpCACertBundle(AppConfigHelper.getStoragePath(), customer.getUuid());
          } catch (Exception e) {
            throw new PlatformServiceException(
                INTERNAL_SERVER_ERROR,
                String.format(
                    "Error while dumping certs from Vault for certificate: %s", taskParams.rootCA));
          }
        }
      } else {
        // create self-signed rootCA in case it is not provided by the user.
        taskParams.rootCA =
            certificateHelper.createRootCA(
                runtimeConfigFactory.staticApplicationConf(),
                taskParams.nodePrefix,
                customer.getUuid());
      }
      checkValidRootCA(taskParams.rootCA);
    }

    if (primaryCluster.userIntent.enableClientToNodeEncrypt) {
      if (taskParams.getClientRootCA() == null) {
        if (taskParams.rootCA != null && taskParams.rootAndClientRootCASame) {
          // Setting ClientRootCA to RootCA in case rootAndClientRootCA is true
          taskParams.setClientRootCA(taskParams.rootCA);
        } else {
          // create self-signed clientRootCA in case it is not provided by the user
          // and root and clientRoot CA needs to be different
          taskParams.setClientRootCA(
              certificateHelper.createClientRootCA(
                  runtimeConfigFactory.staticApplicationConf(),
                  taskParams.nodePrefix,
                  customer.getUuid()));
        }
      }

      cert = CertificateInfo.get(taskParams.getClientRootCA());
      if (cert.getCertType() == CertConfigType.CustomCertHostPath) {
        if (taskParams.getPrimaryCluster().userIntent.getAllCloudTypes().stream()
            .filter(ct -> ct != Common.CloudType.onprem)
            .findFirst()
            .isPresent()) {
          throw new PlatformServiceException(
              BAD_REQUEST,
              "CustomCertHostPath certificates are only supported for onprem providers.");
        }
      }

      if (cert.getCertType() == CertConfigType.HashicorpVault) {
        try {
          VaultPKI certProvider = VaultPKI.getVaultPKIInstance(cert);
          certProvider.dumpCACertBundle(AppConfigHelper.getStoragePath(), customer.getUuid());
        } catch (Exception e) {
          throw new PlatformServiceException(
              INTERNAL_SERVER_ERROR,
              String.format(
                  "Error while dumping certs from Vault for certificate: %s",
                  taskParams.getClientRootCA()));
        }
      }

      checkValidRootCA(taskParams.getClientRootCA());

      // Setting rootCA to ClientRootCA in case node to node encryption is disabled.
      // This is necessary to set to ensure backward compatibility as existing parts of
      // codebase (kubernetes) uses rootCA for Client to Node Encryption
      if (taskParams.rootCA == null && taskParams.rootAndClientRootCASame) {
        taskParams.rootCA = taskParams.getClientRootCA();
      }

      // Generate client certs if rootAndClientRootCASame is true and rootCA is self-signed.
      // This is there only for legacy support, no need if rootCA and clientRootCA are different.
      if (taskParams.rootAndClientRootCASame) {
        CertificateInfo rootCert = CertificateInfo.get(taskParams.rootCA);
        if (rootCert.getCertType() == CertConfigType.SelfSigned
            || rootCert.getCertType() == CertConfigType.HashicorpVault) {
          CertificateHelper.createClientCertificate(
              runtimeConfigFactory.staticApplicationConf(), customer.getUuid(), taskParams.rootCA);
        }
      }
    }
  }

  public void setUpXClusterSettings(UniverseDefinitionTaskParams taskParams) {
    taskParams.xClusterInfo.sourceRootCertDirPath =
        XClusterConfigTaskBase.getProducerCertsDir(taskParams.getPrimaryCluster().userIntent);
  }

  public UUID importUniverse(Customer customer, ImportUniverseTaskParams taskParams) {
    taskParams.universeUuid = getClusterUuid(taskParams);
    taskParams.customerUuid = customer.getUuid();
    UUID taskUuid = commissioner.submit(TaskType.ImportUniverse, taskParams);
    CustomerTask.create(
        customer,
        taskParams.universeUuid,
        taskUuid,
        CustomerTask.TargetType.Universe,
        CustomerTask.TaskType.ImportUniverse,
        taskParams.universeName);
    return taskUuid;
  }

  public UniverseResp migrateUniverse(Customer customer, UpgradeTaskParams taskParams) {
    Universe universe = Universe.getOrBadRequest(taskParams.getUniverseUUID());
    UUID taskUuid = commissioner.submit(TaskType.MigrateUniverse, taskParams);
    CustomerTask.create(
        customer,
        universe.getUniverseUUID(),
        taskUuid,
        CustomerTask.TargetType.Universe,
        CustomerTask.TaskType.Update,
        universe.getName());
    return UniverseResp.create(universe, taskUuid, confGetter);
  }

  @VisibleForTesting
  void validateAndInitKubernetesCluster(Cluster c, UniverseDefinitionTaskParams taskParams) {
    if (!taskParams.rootAndClientRootCASame) {
      throw new PlatformServiceException(
          BAD_REQUEST, "root and clientRootCA cannot be different for Kubernetes env.");
    }
    Provider provider = Util.getSingleProvider(c);

    // Multiple layers of check as cloud info can be null in unit tests
    if (provider.getDetails().getCloudInfo() != null
        && provider.getDetails().getCloudInfo().kubernetes != null
        && provider.getDetails().getCloudInfo().kubernetes.isKubernetesOperatorControlled
        && !taskParams.isKubernetesOperatorControlled) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "cannot use operator controlled provider to create a universe without the operator");
    }

    // Check if for a new create, no value is set, we explicitly set it to UNEXPOSED.
    if (c.userIntent.enableExposingService
        == UniverseDefinitionTaskParams.ExposingServiceState.NONE) {
      c.userIntent.enableExposingService =
          UniverseDefinitionTaskParams.ExposingServiceState.UNEXPOSED;
    }

    // Note: volume/userIntentOverrides handling for Kubernetes is intentionally NOT done here.
    // It happens later in createUniverse once the placement has been finalized (and is guarded so
    // that operator-controlled universes, whose overrides are computed by the reconciler, are not
    // clobbered). Calling applyVolumeChanges here would run against a not-yet-finalized placement
    // and, for operator universes, overwrite the reconciler-computed per-AZ overrides.

    // Setting dedicatedNodes to true for k8s universes.
    c.userIntent.dedicatedNodes = true;

    if (c.clusterType == ClusterType.PRIMARY
        && c.userIntent.isUseYbdbInbuiltYbc()
        && !KubernetesUtil.isUseYbdbInbuiltYbcSupported(c.userIntent.ybSoftwareVersion)) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "YBDB inbuilt YBC cannot be used with software version: "
              + c.userIntent.ybSoftwareVersion);
    }
  }

  private void initImageBundles(
      Cluster cluster,
      Provider provider,
      UniverseDefinitionTaskParams taskParams,
      Util.TaskParamsUpdater updater) {
    // Configure the defaultimageBundle in case not specified.
    if (cluster.userIntent.getImageBundleUUIDForProvider(provider.getUuid()) == null
        && provider.getCloudCode().imageBundleSupported()) {
      if (provider.getImageBundles().size() > 0) {
        List<ImageBundle> bundles = ImageBundle.getDefaultForProvider(provider.getUuid());
        if (bundles.size() > 0) {
          ImageBundle bundle =
              ImageBundleUtil.getDefaultBundleForUniverse(taskParams.arch, bundles);
          if (bundle != null) {
            cluster.userIntent.setProviderImageBundleUUID(provider.getUuid(), bundle.getUuid());
          }
        }
      }
    }
    UUID imageBundleUUID = cluster.userIntent.getImageBundleUUIDForProvider(provider.getUuid());
    if (imageBundleUUID != null) {
      ImageBundle imageBundle = ImageBundle.getOrBadRequest(imageBundleUUID);
      if (!provider.getUuid().equals(imageBundle.getProvider().getUuid())) {
        throw new PlatformServiceException(
            BAD_REQUEST,
            String.format(
                "Image bundle %s for provider %s belongs to a different provider: %s",
                imageBundleUUID, provider.getName(), imageBundle.getProvider().getName()));
      }
      updater.setArch(provider, imageBundle.getDetails().getArch());
    }
  }

  public UniverseResp createUniverse(Customer customer, UniverseDefinitionTaskParams taskParams) {
    LOG.info("Create for {}.", customer.getUuid());

    if (appConfig.getBoolean(CommonUtils.FIPS_ENABLED)) {
      // Not every caller runs configure() first, which is where this is otherwise enforced.
      taskParams.fipsEnabled = true;
    }

    // Get the user submitted form data.
    if (taskParams.getPrimaryCluster() != null
        && !Util.isValidUniverseNameFormat(
            taskParams.getPrimaryCluster().userIntent.universeName)) {
      throw new PlatformServiceException(BAD_REQUEST, Util.UNIVERSE_NAME_ERROR_MESG);
    }

    boolean cloudEnabled =
        runtimeConfigFactory.forCustomer(customer).getBoolean("yb.cloud.enabled");
    boolean isAuthEnforced = confGetter.getConfForScope(customer, CustomerConfKeys.isAuthEnforced);
    // Verify that there are no nodes in unknown cluster
    for (NodeDetails nodeDetails : taskParams.nodeDetailsSet) {
      if (taskParams.getClusterByUuid(nodeDetails.placementUuid) == null) {
        throw new PlatformServiceException(
            BAD_REQUEST,
            "Unknown cluster "
                + nodeDetails.placementUuid
                + " for node with idx "
                + nodeDetails.nodeIdx);
      }
    }
    for (Cluster c : taskParams.clusters) {
      String version = c.userIntent.ybSoftwareVersion;
      if (StringUtils.isNotBlank(version)) {
        ReleaseContainer release = releaseManager.getReleaseByVersion(version);
        if (release != null) {
          release.raiseIfDisabledOrDeleted();
        }
      }
    }
    List<GroupName> gflagGroups = new ArrayList<>();
    if (taskParams.getPrimaryCluster().userIntent.specificGFlags != null) {
      gflagGroups = taskParams.getPrimaryCluster().userIntent.specificGFlags.getGflagGroups();
    }
    boolean isK8s = false;
    Util.TaskParamsUpdater updater = new Util.TaskParamsUpdater(taskParams);
    // A sent otel port wins. 0 or the default port means unset, so the provider config fills it.
    int sentOtelPort = taskParams.communicationPorts.otelCollectorMetricsPort;
    boolean otelPortSent =
        sentOtelPort != 0 && sentOtelPort != NodeDetails.DEFAULT_OTEL_COLLECTOR_METRICS_PORT;

    for (Cluster c : taskParams.clusters) {
      if (!c.userIntent.isMulticloudSupport()) {
        // Set the provider code.
        c.userIntent.providerType =
            Common.CloudType.valueOf(Util.getSingleProvider(c.userIntent).getCode());
      }
      // Record the intended cross-cloud federated IAM state on the cluster's UserIntent (like
      // providerType/rootCA), so CreateUniverse and later edit/add-node/replace key off this one
      // flag.
      Set<UUID> providerUUIDs = c.userIntent.getAllProviderUUIDs();
      boolean federationConfigured = false;
      for (UUID providerUUID : providerUUIDs) {
        Provider federationProvider = Provider.getOrBadRequest(providerUUID);
        if (!CloudInfoInterface.getCrossCloudFederationTargets(federationProvider).isEmpty()) {
          federationConfigured = true;
          break;
        }
      }
      if (federationConfigured && providerUUIDs.size() > 1) {
        throw new PlatformServiceException(
            BAD_REQUEST, CrossCloudFederationTarget.MULTICLOUD_UNSUPPORTED_ERROR);
      }
      c.userIntent.setFederationConfigured(federationConfigured);
      if (c.userIntent.dedicatedNodes) {
        checkAndInitMasterSettingsForDedicated(taskParams, c.userIntent);
      }

      isK8s = c.userIntent.getAllCloudTypes().contains(Common.CloudType.kubernetes);
      checkYbdbInbuiltYbcIsK8sOnly(c, c.userIntent);
      AuditLogConfig.checkLogRetentionSupported(c.userIntent.auditLogConfig, null, isK8s);
      c.validate(
          !cloudEnabled,
          isAuthEnforced,
          taskParams.fipsEnabled,
          taskParams.getPrimaryCluster().userIntent.useNodeToNodeClientCerts,
          taskParams.nodeDetailsSet);
      GFlagsUtil.checkNoRedactedGFlagsOnCreate(
          c.userIntent,
          taskParams.getPrimaryCluster().userIntent.ybSoftwareVersion,
          gFlagsValidation);
      ManagedLoadBalancerUtil.validateNewCluster(
          c, taskParams.clusters, confGetter, cloudAPIFactory);
      // Enforce user tags.
      validateUserTags(customer, c.userIntent);

      validateRegionsAndZones(c.userIntent.getAllProviderUUIDs(), c);

      for (UUID providerUUID : c.userIntent.getAllProviderUUIDs()) {
        Provider provider = Provider.getOrBadRequest(providerUUID);
        initImageBundles(c, provider, taskParams, updater);

        if (!isK8s) {
          // Set the node exporter config based on the provider
          ProviderDetails providerDetails = provider.getDetails();
          boolean installNodeExporter = providerDetails.installNodeExporter;
          String nodeExporterUser = providerDetails.nodeExporterUser;
          updater.setInstallNodeExporter(provider, installNodeExporter);
          if (provider.getCloudCode() == Common.CloudType.onprem) {
            int nodeExporterPort = providerDetails.nodeExporterPort;
            updater.setNodeExporterPort(provider, nodeExporterPort);
          }
          if (installNodeExporter) {
            updater.setNodeExporterUser(provider, nodeExporterUser);
          }
        } else {
          validateAndInitKubernetesCluster(c, taskParams);
        }

        if (provider.getCloudCode().isVM() && c.userIntent.enableYSQL) {
          taskParams.setTxnTableWaitCountFlag = true;
        }

        if (c.clusterType == ClusterType.PRIMARY) {
          updater.setOtelCollectorEnabled(
              provider,
              confGetter.getConfForScope(provider, ProviderConfKeys.otelCollectorEnabled));
          int otelPort =
              otelPortSent
                  ? sentOtelPort
                  : confGetter.getConfForScope(provider, ProviderConfKeys.otelCollectorMetricsPort);
          updater.setOtelPort(provider, otelPort);
        }
      }

      if (c.placementInfo != null && c.placementInfo.hasRankOrdering()) {
        PlacementInfoUtil.validatePriority(c.placementInfo);
      }
      PlacementInfoUtil.updatePlacementInfo(taskParams.getNodesInCluster(c.uuid), c);
      PlacementInfoUtil.finalSanityCheckConfigure(c, taskParams.getNodesInCluster(c.uuid));
      PlacementInfoUtil.validateNoZoneDuplicates(c.getOverallPlacement());

      if (c.userIntent.specificGFlags != null) {
        if (c.clusterType == ClusterType.ASYNC) {
          // Apply group uniformly to all clusters
          c.userIntent.specificGFlags.setGflagGroups(gflagGroups);
        }
        c.userIntent.masterGFlags =
            GFlagsUtil.getBaseGFlags(UniverseTaskBase.ServerType.MASTER, c, taskParams.clusters);
        c.userIntent.tserverGFlags =
            GFlagsUtil.getBaseGFlags(UniverseTaskBase.ServerType.TSERVER, c, taskParams.clusters);
      } else {
        if (c.clusterType == ClusterType.ASYNC) {
          c.userIntent.specificGFlags = SpecificGFlags.constructInherited();
        } else {
          c.userIntent.specificGFlags =
              SpecificGFlags.construct(c.userIntent.masterGFlags, c.userIntent.tserverGFlags);
        }
      }

      // Update device info in userIntent for Kubernetes.
      // For operator-controlled universes, userIntentOverrides (and the universe-overrides
      // merge into base deviceInfo) are managed entirely by operator.
      if (isK8s && !taskParams.isKubernetesOperatorControlled) {
        KubernetesUtil.applyVolumeChanges(
            c.userIntent,
            c.placementInfo,
            taskParams.getPrimaryCluster().userIntent.universeOverrides,
            taskParams.getPrimaryCluster().userIntent.azOverrides);
      }
    }
    // Checked after the provider config sets the other ports, such as the node exporter port.
    UniverseTaskParams.CommunicationPorts.validatePorts(taskParams.communicationPorts);

    if (taskParams.getPrimaryCluster() != null) {
      UniverseDefinitionTaskParams.UserIntent userIntent =
          taskParams.getPrimaryCluster().userIntent;

      initYbcEnabled(taskParams, updater);

      try {
        userIntent.defaultYsqlPassword = false;
        userIntent.defaultYcqlPassword = false;
        if (userIntent.enableYSQLAuth
            && (!cloudEnabled || StringUtils.isNotBlank(userIntent.ysqlPassword))) {
          passwordPolicyService.checkPasswordPolicy(null, userIntent.ysqlPassword);
        } else if (userIntent.enableYSQLAuth) {
          userIntent.defaultYsqlPassword = true;
        }
        if (userIntent.enableYCQLAuth
            && (!cloudEnabled || StringUtils.isNotBlank(userIntent.ycqlPassword))) {
          passwordPolicyService.checkPasswordPolicy(null, userIntent.ycqlPassword);
        } else if (userIntent.enableYCQLAuth) {
          userIntent.defaultYcqlPassword = true;
        }
      } catch (Exception e) {
        throw new PlatformServiceException(BAD_REQUEST, e.getMessage());
      }
      for (Cluster readOnlyCluster : taskParams.getReadOnlyClusters()) {
        validateConsistency(taskParams.getPrimaryCluster(), readOnlyCluster);
      }

      // Check runtime flag for connection pooling.
      if (userIntent.enableConnectionPooling) {
        boolean allowConnectionPooling =
            confGetter.getGlobalConf(GlobalConfKeys.allowConnectionPooling);
        if (!allowConnectionPooling) {
          throw new PlatformServiceException(
              BAD_REQUEST,
              "Connection pooling is not allowed. Please set runtime flag"
                  + " 'yb.universe.allow_connection_pooling' to true.");
        }

        if (Util.compareYBVersions(
                taskParams.getPrimaryCluster().userIntent.ybSoftwareVersion,
                CONNECTION_POOLING_STABLE_VERSION,
                CONNECTION_POOLING_PREVIEW_VERSION,
                true)
            < 0) {
          throw new PlatformServiceException(
              BAD_REQUEST,
              String.format(
                  "Connection pooling needs minimum stable version '%s' and preview version '%s'.",
                  CONNECTION_POOLING_STABLE_VERSION, CONNECTION_POOLING_PREVIEW_VERSION));
        }

        if (taskParams.communicationPorts.ysqlServerRpcPort
            == taskParams.communicationPorts.internalYsqlServerRpcPort) {
          throw new PlatformServiceException(
              BAD_REQUEST, "YSQL RPC port cannot be the same as internal YSQL RPC port");
        }

        if (isK8s) {
          if (taskParams.communicationPorts.ysqlServerRpcPort
              != KubernetesCommandExecutor.DEFAULT_YSQL_SERVER_RPC_PORT) {
            throw new PlatformServiceException(
                BAD_REQUEST, "Custom YSQL RPC port is not yet supported for Kubernetes universes.");
          }
          if (taskParams.communicationPorts.internalYsqlServerRpcPort
              != KubernetesCommandExecutor.DEFAULT_INTERNAL_YSQL_SERVER_RPC_PORT) {
            throw new PlatformServiceException(
                BAD_REQUEST,
                "Custom Internal YSQL RPC port is not yet supported for Kubernetes universes.");
          }
        }
      }
      UpdateOOMServiceState.EarlyoomEnablementState enablementState =
          UpdateOOMServiceState.getEarlyoomEnablementState(confGetter, taskParams, customer);

      AdditionalServicesStateData clientServicesState = taskParams.additionalServicesStateData;
      if (clientServicesState != null) {
        // Only an explicit earlyoomEnabled=false (or null) from the client is a user opt-out.
        clientServicesState.setEarlyoomDisabledByUser(
            clientServicesState.isEarlyoomEnabledSet() && !clientServicesState.isEarlyoomEnabled());
      } else if (enablementState.isInstallationPossible()) {
        AdditionalServicesStateData servicesStateData = new AdditionalServicesStateData();
        servicesStateData.setEarlyoomConfig(enablementState.getConfig());
        servicesStateData.setEarlyoomEnabled(enablementState.isEnableByDefault());
        taskParams.additionalServicesStateData = servicesStateData;
      }

      if (taskParams.fipsEnabled
          && Util.compareYBVersions(
                  userIntent.ybSoftwareVersion, FIPS_STABLE_RELEASE, FIPS_PREVIEW_RELEASE, true)
              < 0) {
        throw new PlatformServiceException(
            BAD_REQUEST, "DB release " + userIntent.ybSoftwareVersion + " does not support FIPS");
      }

      UserIntent.MultiTenancyConfig mtConfig = userIntent.getMultiTenancy();
      if (mtConfig != null && mtConfig.isEnableQos()) {
        if (!confGetter
            .getCustomerConf(customer)
            .getBoolean(UniverseConfKeys.allowMultiTenancy.getKey())) {
          throw new PlatformServiceException(
              BAD_REQUEST,
              "Multi-tenancy is not allowed. Please set runtime flag"
                  + " 'yb.universe.allow_multi_tenancy' to true.");
        }
        if (Util.compareYBVersions(
                userIntent.ybSoftwareVersion,
                Util.MULTITENANCY_SUPPORTED_DB_VERSION_STABLE,
                Util.MULTITENANCY_SUPPORTED_DB_VERSION_PREVIEW,
                true)
            < 0) {
          throw new PlatformServiceException(
              BAD_REQUEST,
              "Current software version is below minimum supported DB version for"
                  + " multi-tenancy.");
        }
        boolean skipYcqlPrecheck =
            confGetter
                .getCustomerConf(customer)
                .getBoolean(UniverseConfKeys.multitenancySkipYcqlPrecheck.getKey());
        validateMultiTenancyApiConfig(
            userIntent.enableYSQL, userIntent.enableYCQL, skipYcqlPrecheck);
        for (Cluster cluster : taskParams.clusters) {
          for (UUID providerUUID : cluster.userIntent.getAllProviderUUIDs()) {
            Provider clusterProvider = Provider.getOrBadRequest(providerUUID);
            if (clusterProvider.getCloudCode() == Common.CloudType.kubernetes) {
              throw new PlatformServiceException(
                  BAD_REQUEST, "Multi-tenancy QoS is not supported for Kubernetes universes.");
            }
            if (clusterProvider.getCloudCode() == Common.CloudType.onprem) {
              if (!clusterProvider.getDetails().getCloudInfo().getOnprem().isEnableMultiTenancy()) {
                throw new PlatformServiceException(
                    BAD_REQUEST,
                    "Multi-tenancy must be enabled on the on-premises provider '"
                        + clusterProvider.getName()
                        + "' before it can be enabled on the universe. "
                        + "Ensure cgroup provisioning is completed first.");
              }
            } else if (!confGetter.getConfForScope(
                clusterProvider, ProviderConfKeys.enableCgroupConfiguration)) {
              throw new PlatformServiceException(
                  BAD_REQUEST,
                  "Cgroup configuration runtime flag 'yb.node_agent.enable_cgroup_configuration'"
                      + " for provider '"
                      + clusterProvider.getName()
                      + "' before it can be enabled on the universe.");
            }
          }
        }
        if (mtConfig.getQosMaxDbCpuPercent() != null
            && (mtConfig.getQosMaxDbCpuPercent() <= 0.0
                || mtConfig.getQosMaxDbCpuPercent() > 100.0)) {
          throw new PlatformServiceException(
              BAD_REQUEST, "QoS max db cpu percent should be between 0 and 100( inclusive ).");
        }
      }
    }

    checkGeoPartitioningParameters(customer, taskParams, OpType.CREATE);
    RpcClientCert.validate(taskParams);
    validateTmpDirGflagConsistency(taskParams);
    validateOciInstanceTags(taskParams);

    // Only tasks write this state. Universe.create() below would save a copy sent by the client.
    taskParams.setManagedLoadBalancerState(null);

    // Create a new universe. This makes sure that a universe of this name does not already exist
    // for this customer id.
    Universe universe;
    TaskType taskType = TaskType.CreateUniverse;
    DB.beginTransaction();
    try {
      // If the subsequent universe task fails on validation step, we will show error in UI.
      taskParams.updateSucceeded = false;
      universe = Universe.create(taskParams, customer.getId());
      LOG.info("Created universe {} : {}.", universe.getUniverseUUID(), universe.getName());
      if (taskParams.runtimeFlags != null) {
        // iterate through the flags and set via runtime config
        for (Map.Entry<String, String> entry : taskParams.runtimeFlags.entrySet()) {
          if (entry.getValue() != null) {
            settableRuntimeConfigFactory
                .forUniverse(universe)
                .setValue(entry.getKey(), entry.getValue());
          }
        }
      }

      Cluster primaryCluster = taskParams.getPrimaryCluster();

      if (primaryCluster != null) {
        UniverseDefinitionTaskParams.UserIntent primaryIntent = primaryCluster.userIntent;
        primaryIntent.masterGFlags = trimFlags(primaryIntent.masterGFlags);
        primaryIntent.tserverGFlags = trimFlags(primaryIntent.tserverGFlags);

        // Check if universe has multi-regions configured at creation time.
        int numRegions =
            (int)
                primaryCluster
                    .getOverallPlacement()
                    .azInfoStream()
                    .map(azInfo -> azInfo.region.uuid)
                    .distinct()
                    .count();
        boolean isMultiRegion = numRegions > 1;
        universe.updateConfig(
            ImmutableMap.of(Universe.IS_MULTIREGION, Boolean.toString(isMultiRegion)));

        if (isK8s) {
          taskType = TaskType.CreateKubernetesUniverse;
          universe.updateConfig(
              ImmutableMap.of(Universe.HELM2_LEGACY, Universe.HelmLegacy.V3.toString()));
          // This flag will be used for testing purposes as well. Don't remove.
          if (confGetter.getGlobalConf(GlobalConfKeys.useNewHelmNaming)) {
            if (Util.compareYbVersions(primaryIntent.ybSoftwareVersion, "2.15.4.0") >= 0) {
              taskParams.useNewHelmNamingStyle = true;
            } else {
              if (taskParams.useNewHelmNamingStyle) {
                throw new PlatformServiceException(
                    BAD_REQUEST, "New naming style is not supported for versions < 2.15.4.0");
              }
            }
          }
          if (!taskParams.useNewHelmNamingStyle) {
            for (Cluster c : taskParams.clusters) {
              Provider provider = Util.getSingleProvider(c);
              try {
                checkK8sProviderAvailability(provider, customer);
              } catch (IllegalArgumentException e) {
                throw new PlatformServiceException(BAD_REQUEST, e.getMessage());
              }
            }
          }
          // Mark universe with volume migrated
          universe.updateConfig(ImmutableMap.of(Universe.VOLUME_MIGRATED, Boolean.toString(true)));
          // Label the Kubernetes resources with universe name, zone
          // name. Done only for newly created universes.
          universe.updateConfig(
              ImmutableMap.of(Universe.LABEL_K8S_RESOURCES, Boolean.toString(true)));
          checkHelmChartExists(primaryCluster.userIntent.ybSoftwareVersion);
          Provider primaryClusterProvider = Util.getSingleProvider(primaryCluster);
          String serviceScope =
              confGetter.getConfForScope(
                  primaryClusterProvider, ProviderConfKeys.k8sUniverseDefaultServiceScope);
          if (KubernetesUtil.shouldConfigureNamespacedService(taskParams, universe.getConfig())) {
            if (serviceScope.equals("Namespaced")) {
              // Default service scope should be 'Namespaced'
              primaryIntent.defaultServiceScopeAZ = false;
            }
          }
          if (KubernetesUtil.isNonRestartGflagsUpgradeSupported(
              primaryCluster.userIntent.ybSoftwareVersion)) {
            universe.updateConfig(
                ImmutableMap.of(
                    Universe.K8S_SET_MASTER_EXISTING_UNIVERSE_GFLAG, Boolean.toString(true)));
          }
          // Validate service endpoints
          try {
            KubernetesUtil.validateServiceEndpoints(taskParams, universe.getConfig());
          } catch (IOException e) {
            throw new RuntimeException("Failed to parse Kubernetes overrides!", e.getCause());
          }
        } else {
          if (primaryCluster.userIntent.enableIPV6) {
            throw new PlatformServiceException(
                BAD_REQUEST, "IPV6 not supported for platform deployed VMs.");
          }
        }

        setUpXClusterSettings(taskParams);

        checkForCertificates(customer, taskParams);

        if (primaryCluster.userIntent.enableNodeToNodeEncrypt
            || primaryCluster.userIntent.enableClientToNodeEncrypt) {
          // Set the flag to mark the universe as using TLS enabled and therefore not
          // allowing insecure connections.
          taskParams.allowInsecure = false;
        }

        // TODO: (Daniel) - Move this out to an async task
        if (primaryCluster.userIntent.enableVolumeEncryption
            && primaryCluster.userIntent.getAllCloudTypes().contains(Common.CloudType.aws)) {
          EncryptionKey cmkArnBytes =
              keyManager.generateUniverseKey(
                  taskParams.encryptionAtRestConfig.kmsConfigUUID,
                  universe.getUniverseUUID(),
                  taskParams.encryptionAtRestConfig);
          if (cmkArnBytes == null
              || cmkArnBytes.getKeyBytes() == null
              || cmkArnBytes.getKeyBytes().length == 0) {
            primaryCluster.userIntent.enableVolumeEncryption = false;
          } else {
            // TODO: (Daniel) - Update this to be inside of encryptionAtRestConfig
            taskParams.setCmkArn(new String(cmkArnBytes.getKeyBytes()));
          }
        }

        boolean isNodeUIHttpsEnabled =
            confGetter.getConfForScope(universe, UniverseConfKeys.nodeUIHttpsEnabled);
        if (Universe.shouldEnableHttpsUI(
            primaryIntent.enableNodeToNodeEncrypt,
            primaryIntent.ybSoftwareVersion,
            isNodeUIHttpsEnabled)) {
          universe.updateConfig(ImmutableMap.of(Universe.HTTPS_ENABLED_UI, "true"));
        }

        maybeSetNewInstallGflags(customer, universe, primaryCluster);
      }

      // other configs enabled by default
      universe.updateConfig(
          ImmutableMap.of(
              Universe.TAKE_BACKUPS, "true",
              Universe.KEY_CERT_HOT_RELOADABLE, "true"));

      // If cloud enabled and deployment AZs have two subnets, mark the cluster as a
      // non legacy cluster for proper operations.
      if (cloudEnabled) {
        Provider sampleProvider =
            Provider.getOrBadRequest(
                primaryCluster.userIntent.getAllProviderUUIDs().iterator().next());
        AvailabilityZone zone = sampleProvider.getRegions().get(0).getZones().get(0);
        if (zone.getSecondarySubnet() != null) {
          universe.updateConfig(ImmutableMap.of(Universe.DUAL_NET_LEGACY, "false"));
        }
      }

      universe.updateConfig(
          ImmutableMap.of(
              Universe.USE_CUSTOM_IMAGE,
              Boolean.toString(taskParams.nodeDetailsSet.stream().allMatch(n -> n.ybPrebuiltAmi))));

      universe.save();

      DB.commitTransaction();

    } catch (Exception e) {
      LOG.info("Universe wasn't created because of the error: {}", e.getMessage());
      throw e;
    } finally {
      DB.endTransaction();
    }

    // Submit the task to create the universe.

    UUID taskUUID;
    try {
      taskUUID = commissioner.submit(taskType, taskParams);
    } catch (RuntimeException e) {
      // No need to keep this Universe
      Universe.delete(universe.getUniverseUUID());
      throw e;
    }
    LOG.info(
        "Submitted create universe for {}:{}, task uuid = {}.",
        universe.getUniverseUUID(),
        universe.getName(),
        taskUUID);

    // Add this task uuid to the user universe.
    CustomerTask.create(
        customer,
        universe.getUniverseUUID(),
        taskUUID,
        CustomerTask.TargetType.Universe,
        CustomerTask.TaskType.Create,
        universe.getName());
    LOG.info(
        "Saved task uuid "
            + taskUUID
            + " in customer tasks table for universe "
            + universe.getUniverseUUID()
            + ":"
            + universe.getName());

    return UniverseResp.create(universe, taskUUID, confGetter);
  }

  private void initYbcEnabled(
      UniverseDefinitionTaskParams taskParams, Util.TaskParamsUpdater updater) {
    Cluster cluster = taskParams.getPrimaryCluster();
    UserIntent userIntent = cluster.userIntent;

    for (UUID providerUUID : cluster.userIntent.getAllProviderUUIDs()) {
      Provider p = Provider.getOrBadRequest(providerUUID);

      if (confGetter.getConfForScope(p, ProviderConfKeys.ybcEnabledForProvider)) {
        if (p.getCloudCode().equals(Common.CloudType.kubernetes)) {
          if (Util.compareYbVersions(
                  userIntent.ybSoftwareVersion, Util.K8S_YBC_COMPATIBLE_DB_VERSION, true)
              >= 0) {
            updater.setYbcEnabled(p, true);
          } else {
            updater.setYbcEnabled(p, false);
            LOG.error(
                "Ybc installation is skipped on k8s universe with DB version lower than "
                    + Util.K8S_YBC_COMPATIBLE_DB_VERSION);
          }
        } else if (Util.compareYbVersions(
                userIntent.ybSoftwareVersion,
                confGetter.getGlobalConf(GlobalConfKeys.ybcCompatibleDbVersion),
                true)
            < 0) {
          updater.setYbcEnabled(p, false);
          LOG.error(
              "Ybc installation is skipped on VM universe with DB version lower than "
                  + confGetter.getGlobalConf(GlobalConfKeys.ybcCompatibleDbVersion));
        } else {
          updater.setYbcEnabled(p, true);
        }
      } else {
        updater.setYbcEnabled(p, false);
      }
    }
    if (taskParams.isEnableYbc()) {
      taskParams.setYbcSoftwareVersion(ybcManager.getStableYbcVersion());
    } else {
      taskParams.setYbcSoftwareVersion(null);
    }

    if (taskParams.isEnableYbc()) {
      if (userIntent.getAllCloudTypes().contains(Common.CloudType.kubernetes)) {
        ReleaseManager.ReleaseMetadata releaseMetadata =
            releaseManager.getYbcReleaseByVersion(
                taskParams.getYbcSoftwareVersion(),
                OsType.LINUX.toString().toLowerCase(),
                Architecture.x86_64.name().toLowerCase());
        if (releaseMetadata == null) {
          throw new PlatformServiceException(
              BAD_REQUEST,
              String.format(
                  "Ybc package metadata for version: %s cannot be empty with ybc enabled",
                  taskParams.getYbcSoftwareVersion()));
        }

        String ybcPackage = releaseMetadata.filePath;
        if (StringUtils.isBlank(ybcPackage)) {
          throw new PlatformServiceException(
              BAD_REQUEST,
              String.format(
                  "Ybc package for version: %s cannot be empty with ybc enabled",
                  taskParams.getYbcSoftwareVersion()));
        }
      } else {
        for (NodeDetails nodeDetails : taskParams.nodeDetailsSet) {
          ReleaseContainer release =
              releaseManager.getReleaseByVersion(userIntent.ybSoftwareVersion);
          AvailabilityZone az = AvailabilityZone.getOrBadRequest(nodeDetails.azUuid);
          String ybServerPackage;
          if (taskParams.arch != null) {
            ybServerPackage = release.getFilePath(taskParams.arch);
          } else {
            ybServerPackage = release.getFilePath(az.getRegion());
          }
          Pair<String, String> ybcPackageDetails =
              Util.getYbcPackageDetailsFromYbServerPackage(ybServerPackage);
          ReleaseManager.ReleaseMetadata ybcReleaseMetadata =
              releaseManager.getYbcReleaseByVersion(
                  taskParams.getYbcSoftwareVersion(),
                  ybcPackageDetails.getFirst(),
                  ybcPackageDetails.getSecond());
          if (ybcReleaseMetadata == null) {
            throw new PlatformServiceException(
                BAD_REQUEST,
                String.format(
                    "Ybc package metadata for version: %s cannot be empty with ybc enabled",
                    taskParams.getYbcSoftwareVersion()));
          }

          String ybcPackage;
          if (taskParams.arch != null) {
            ybcPackage = ybcReleaseMetadata.getFilePath(taskParams.arch);
          } else {
            ybcPackage = ybcReleaseMetadata.getFilePath(az.getRegion());
          }
          if (StringUtils.isBlank(ybcPackage)) {
            throw new PlatformServiceException(
                BAD_REQUEST,
                String.format(
                    "Ybc package for version: %s cannot be empty with ybc enabled",
                    taskParams.getYbcSoftwareVersion()));
          }
        }
      }
    }
  }

  /**
   * Update Universe with given params. Updates only one cluster at a time (PRIMARY or Read Replica)
   *
   * @return task UUID of customer task that will actually do the update in the background
   */
  public UUID update(Customer customer, Universe u, UniverseDefinitionTaskParams taskParams) {
    checkCanEdit(customer, u);
    checkTaskParamsForUpdate(u, customer, taskParams, true);
    // The checks above reject a change to any node's gflags. This also drops changes that don't
    // reach a node, such as to the legacy gflags maps of a cluster with specificGFlags.
    GFlagsUtil.keepStoredGFlags(taskParams.clusters, u);
    if (u.isYbcEnabled()) {
      taskParams.installYbc = true;
      taskParams.setEnableYbc(true);
      taskParams.setYbcSoftwareVersion(ybcManager.getStableYbcVersion());
      taskParams.setYbcInstalled(true);
      for (Cluster cluster : taskParams.clusters) {
        cluster.userIntent.ybcFlags =
            u.getUniverseDetails().getClusterByUuid(cluster.uuid) == null
                ? u.getUniverseDetails().getPrimaryCluster().userIntent.ybcFlags
                : u.getUniverseDetails().getClusterByUuid(cluster.uuid).userIntent.ybcFlags;
      }
    }

    // Set helm naming style into params
    taskParams.useNewHelmNamingStyle = u.getUniverseDetails().useNewHelmNamingStyle;

    // Clients such as the CLI omit it; new nodes need it to get the OTEL collector.
    taskParams.otelCollectorEnabled = u.getUniverseDetails().otelCollectorEnabled;

    // Only the cross-cloud federation API changes it on an existing cluster, and clients such as
    // the CLI omit it. The edit would then clear it, and with it federation on the nodes later
    // edits add, so keep each existing cluster's stored value.
    for (Cluster cluster : taskParams.clusters) {
      Cluster stored = u.getUniverseDetails().getClusterByUuid(cluster.uuid);
      if (stored != null) {
        cluster.userIntent.setFederationConfigured(stored.userIntent.isFederationConfigured());
      }
    }

    // Set existing LBs into taskParams
    taskParams.setExistingLBs(u.getUniverseDetails().clusters);

    if (taskParams.getPrimaryCluster() == null) {
      // Update of a read only cluster.
      return updateCluster(customer, u, taskParams);
    } else {
      return updatePrimaryCluster(customer, u, taskParams);
    }
  }

  private static void validateFipsGFlagsForUpdate(
      Universe u, UniverseDefinitionTaskParams taskParams) {
    if (!u.getUniverseDetails().fipsEnabled) {
      return;
    }
    for (Cluster cluster : taskParams.clusters) {
      Cluster current = u.getUniverseDetails().getClusterByUuid(cluster.uuid);
      // Only gflags this edit changes, so a universe already storing a non-true value stays
      // editable; configure sets the flag to true on its nodes regardless.
      if (current != null
          && Objects.equals(cluster.userIntent.specificGFlags, current.userIntent.specificGFlags)
          && Objects.equals(cluster.userIntent.masterGFlags, current.userIntent.masterGFlags)
          && Objects.equals(cluster.userIntent.tserverGFlags, current.userIntent.tserverGFlags)) {
        continue;
      }
      GFlagsUtil.validateFipsCompliancy(cluster.userIntent, true);
    }
  }

  /**
   * Inbuilt YBC ships in the Kubernetes DB image. The toggle API that turns it off refuses VM
   * universes, so on a VM clearing it takes a full-move edit (see V482).
   *
   * @param typeIntent the intent to read the provider type from. On edit it is the stored one, as
   *     the request can omit providerType. An unknown or missing type is let through, as V482
   *     leaves those alone.
   */
  @VisibleForTesting
  static void checkYbdbInbuiltYbcIsK8sOnly(Cluster cluster, UserIntent typeIntent) {
    List<Common.CloudType> types = typeIntent.getAllCloudTypes();
    if (cluster.clusterType == ClusterType.PRIMARY
        && cluster.userIntent.isUseYbdbInbuiltYbc()
        && !types.isEmpty()
        && types.stream()
            .noneMatch(t -> t == Common.CloudType.kubernetes || t == Common.CloudType.unknown)) {
      throw new PlatformServiceException(
          BAD_REQUEST, "useYbdbInbuiltYbc is supported only for Kubernetes universes.");
    }
  }

  private static void validateRegionsAndZones(Collection<UUID> providerUUIDs, Cluster cluster) {
    if (cluster.placementInfo == null) {
      return; // Otherwise tests are failing
    }
    Map<UUID, Region> regionMap =
        providerUUIDs.stream()
            .flatMap(pUUID -> Region.getByProvider(pUUID, false).stream())
            .collect(Collectors.toMap(r -> r.getUuid(), r -> r));

    for (PlacementInfo.PlacementCloud placementCloud : cluster.placementInfo.cloudList) {
      for (PlacementInfo.PlacementRegion placementRegion : placementCloud.regionList) {
        Region region = regionMap.get(placementRegion.uuid);
        LOG.debug("Checking " + placementRegion.code + " -> " + region.isActive());
        if (!region.isActive()) {
          throw new PlatformServiceException(
              BAD_REQUEST, "Region " + placementRegion.code + " is deleted");
        }

        Map<UUID, AvailabilityZone> zones =
            region.getZones().stream().collect(Collectors.toMap(z -> z.getUuid(), z -> z));
        for (PlacementInfo.PlacementAZ placementAZ : placementRegion.azList) {
          AvailabilityZone zone = zones.get(placementAZ.uuid);
          if (!zone.isActive()) {
            throw new PlatformServiceException(
                BAD_REQUEST, "Availability zone " + zone.getCode() + " is deleted");
          }
        }
      }
    }
  }

  public UUID updatePrimaryCluster(
      Customer customer, Universe u, UniverseDefinitionTaskParams taskParams) {

    checkGeoPartitioningParameters(customer, taskParams, OpType.UPDATE);

    // Update Primary cluster
    Cluster primaryCluster = taskParams.getPrimaryCluster();
    if (!primaryCluster.isGeoPartitioned()
        && primaryCluster.getPartitions() != null
        && primaryCluster.getPartitions().size() > 1) {
      LOG.info("Marking universe {} as geo partitioned", taskParams.getUniverseUUID());
      primaryCluster.setGeoPartitioned(true);
    }
    for (Cluster readOnlyCluster : u.getUniverseDetails().getReadOnlyClusters()) {
      validateConsistency(primaryCluster, readOnlyCluster);
    }

    PlacementInfoUtil.updatePlacementInfo(
        taskParams.getNodesInCluster(primaryCluster.uuid), primaryCluster);
    PlacementInfoUtil.finalSanityCheckConfigure(
        primaryCluster, taskParams.getNodesInCluster(primaryCluster.uuid));
    PlacementInfoUtil.validateNoZoneDuplicates(primaryCluster.getOverallPlacement());
    TaskType taskType = TaskType.EditUniverse;
    if (primaryCluster.userIntent.getAllCloudTypes().contains(Common.CloudType.kubernetes)) {
      taskType = TaskType.EditKubernetesUniverse;
      notHelm2LegacyOrBadRequest(u);
      checkHelmChartExists(primaryCluster.userIntent.ybSoftwareVersion);
      PlacementInfoUtil.applyK8sStsIndexIncrement(
          primaryCluster, taskParams.getNodesInCluster(primaryCluster.uuid));
      // Operator-controlled universes manage userIntentOverrides themselves.
      if (!taskParams.isKubernetesOperatorControlled) {
        primaryCluster.userIntent.setUserIntentOverrides(
            KubernetesUtil.generateVolumeOverridesForUserIntent(
                primaryCluster.userIntent.getUserIntentOverrides(),
                primaryCluster.placementInfo.getAllAZUUIDs(),
                primaryCluster.userIntent.universeOverrides,
                primaryCluster.userIntent.azOverrides,
                PlacementInfoUtil.findRetainedAZs(
                    primaryCluster.placementInfo,
                    u.getUniverseDetails().getPrimaryCluster().placementInfo)));
        validateK8sStorageClassChange(primaryCluster, u.getUniverseDetails().getPrimaryCluster());
      }
    } else {
      mergeNodeExporterInfo(u, taskParams);
    }
    return submitEditUniverse(customer, u, taskParams, taskType, CustomerTask.TargetType.Universe);
  }

  private UUID updateCluster(
      Customer customer, Universe u, UniverseDefinitionTaskParams taskParams) {
    checkNoDefaultRegionWithPartitions(taskParams, ClusterType.ASYNC);
    Cluster cluster = getOnlyReadReplicaOrBadRequest(taskParams.getReadOnlyClusters());
    validateConsistency(u.getUniverseDetails().getPrimaryCluster(), cluster);
    PlacementInfoUtil.updatePlacementInfo(taskParams.getNodesInCluster(cluster.uuid), cluster);
    PlacementInfoUtil.finalSanityCheckConfigure(
        cluster, taskParams.getNodesInCluster(cluster.uuid));
    PlacementInfoUtil.validateNoZoneDuplicates(cluster.getOverallPlacement());
    TaskType taskType = TaskType.EditUniverse;
    if (cluster.userIntent.getAllCloudTypes().contains(Common.CloudType.kubernetes)) {
      taskType = TaskType.EditKubernetesUniverse;
      notHelm2LegacyOrBadRequest(u);
      checkHelmChartExists(cluster.userIntent.ybSoftwareVersion);
      PlacementInfoUtil.applyK8sStsIndexIncrement(
          cluster, taskParams.getNodesInCluster(cluster.uuid));
      // Operator-controlled universes manage userIntentOverrides themselves.
      if (!taskParams.isKubernetesOperatorControlled) {
        cluster.userIntent.setUserIntentOverrides(
            KubernetesUtil.generateVolumeOverridesForUserIntent(
                cluster.userIntent.getUserIntentOverrides(),
                cluster.placementInfo.getAllAZUUIDs(),
                u.getUniverseDetails().getPrimaryCluster().userIntent.universeOverrides,
                u.getUniverseDetails().getPrimaryCluster().userIntent.azOverrides,
                PlacementInfoUtil.findRetainedAZs(
                    cluster.placementInfo,
                    u.getUniverseDetails().getReadOnlyClusters().get(0).placementInfo)));
        validateK8sStorageClassChange(cluster, u.getUniverseDetails().getReadOnlyClusters().get(0));
      }
    }
    return submitEditUniverse(customer, u, taskParams, taskType, CustomerTask.TargetType.Cluster);
  }

  /**
   * Rejects a cluster-level storage class change that some AZ would ignore. A provider zone's
   * storage class (or a K8s AZ override) is stored as a per-AZ override, which outranks the
   * cluster-level class, so the edit would record the new class while that AZ's PVCs keep the old
   * one. An edit never regenerates a retained AZ's override from the provider, so the only remedy
   * is to change the per-AZ override in the same request.
   */
  public static void validateK8sStorageClassChange(Cluster newCluster, Cluster currCluster) {
    UUID providerUUID = UUID.fromString(newCluster.userIntent.provider);
    for (ServerType serverType : List.of(ServerType.TSERVER, ServerType.MASTER)) {
      DeviceInfo newBase = newCluster.userIntent.getBaseDeviceInfo(providerUUID, serverType);
      DeviceInfo currBase = currCluster.userIntent.getBaseDeviceInfo(providerUUID, serverType);
      if (newBase == null
          || currBase == null
          || storageClassEquals(newBase.storageClass, currBase.storageClass)) {
        continue;
      }
      List<String> ignoringAZs = new ArrayList<>();
      for (UUID azUUID : newCluster.placementInfo.getAllAZUUIDs()) {
        DeviceInfo newAz = newCluster.userIntent.evaluateDeviceInfoForAz(azUUID, serverType);
        if (newAz != null && !storageClassEquals(newAz.storageClass, newBase.storageClass)) {
          ignoringAZs.add(
              AvailabilityZone.maybeGet(azUUID).map(az -> az.getCode()).orElse(azUUID.toString()));
        }
      }
      if (!ignoringAZs.isEmpty()) {
        throw new PlatformServiceException(
            BAD_REQUEST,
            String.format(
                "Cannot change %s storage class from '%s' to '%s': zones %s have their own"
                    + " storage class, which takes precedence. Set the new storage class on those"
                    + " zones' per-AZ overrides (userIntentOverrides, or az_node_spec in the v2"
                    + " API) in the same edit.",
                serverType,
                StringUtils.trimToEmpty(currBase.storageClass),
                StringUtils.trimToEmpty(newBase.storageClass),
                ignoringAZs));
      }
    }
  }

  private static boolean storageClassEquals(String a, String b) {
    return StringUtils.trimToEmpty(a).equals(StringUtils.trimToEmpty(b));
  }

  /** Merge node exporter related information from current universe details to the task params */
  public void mergeNodeExporterInfo(Universe u, UniverseDefinitionTaskParams taskParams) {
    // Set the node exporter config based on the provider
    UniverseDefinitionTaskParams universeDetails = u.getUniverseDetails();
    boolean installNodeExporter = universeDetails.extraDependencies.installNodeExporter;
    String nodeExporterUser = universeDetails.nodeExporterUser;
    taskParams.extraDependencies.installNodeExporter = installNodeExporter;
    if (installNodeExporter) {
      taskParams.nodeExporterUser = nodeExporterUser;
    }
  }

  private UUID submitEditUniverse(
      Customer customer,
      Universe u,
      UniverseDefinitionTaskParams taskParams,
      TaskType taskType,
      CustomerTask.TargetType targetType) {
    taskParams.rootCA = checkValidRootCA(u.getUniverseDetails().rootCA);
    LOG.info(
        "Found universe {} : name={} at version={}.",
        u.getUniverseUUID(),
        u.getName(),
        u.getVersion());
    UUID taskUUID = commissioner.submit(taskType, taskParams);
    LOG.info(
        "Submitted {} for {} : {}, task uuid = {}.",
        taskType,
        u.getUniverseUUID(),
        u.getName(),
        taskUUID);
    // Add this task uuid to the user universe.
    CustomerTask.create(
        customer,
        u.getUniverseUUID(),
        taskUUID,
        targetType,
        CustomerTask.TaskType.Update,
        u.getName(),
        CustomerTaskManager.getCustomTaskName(CustomerTask.TaskType.Update, taskParams, null));
    LOG.info(
        "Saved task uuid {} in customer tasks table for universe {} : {}.",
        taskUUID,
        u.getUniverseUUID(),
        u.getName());
    return taskUUID;
  }

  public void notHelm2LegacyOrBadRequest(Universe u) {
    Map<String, String> universeConfig = u.getConfig();
    if (!universeConfig.containsKey(Universe.HELM2_LEGACY)) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Cannot perform an edit operation on universe "
              + u.getUniverseUUID()
              + " as it is not helm 3 compatible. "
              + "Manually migrate the deployment to helm3 "
              + "and then mark the universe as helm 3 compatible.");
    }
  }

  public UUID checkValidRootCA(UUID rootCA) {
    if (!CertificateInfo.isCertificateValid(rootCA)) {
      String errMsg =
          String.format(
              "The certificate %s needs info. Update the cert and retry.",
              CertificateInfo.get(rootCA).getLabel());
      LOG.error(errMsg);
      throw new PlatformServiceException(BAD_REQUEST, errMsg);
    }
    return rootCA;
  }

  public void checkCanEdit(Customer customer, Universe u) {
    LOG.info(
        "Update universe {} [ {} ] customer {}.",
        u.getName(),
        u.getUniverseUUID(),
        customer.getUuid());
    if (!u.getUniverseDetails().isUniverseEditable()) {
      String errMsg = "Universe UUID " + u.getUniverseUUID() + " cannot be edited.";
      LOG.error(errMsg);
      throw new PlatformServiceException(BAD_REQUEST, errMsg);
    }

    if (u.nodesInTransit()) {
      // TODO 503 - Service Unavailable
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Cannot perform an edit operation on universe "
              + u.getUniverseUUID()
              + " as it has nodes in one of "
              + NodeDetails.IN_TRANSIT_STATES
              + " states.");
    }
  }

  public List<UniverseResp> list(Customer customer) {
    return UniverseResp.create(customer, customer.getUniverses(), confGetter);
  }

  public List<UniverseResp> findByName(Customer customer, String name) {
    return Universe.maybeGetUniverseByName(customer.getId(), name)
        .map(value -> Collections.singletonList(UniverseResp.create(value, null, confGetter)))
        .orElseGet(Collections::emptyList);
  }

  public UniverseResp findByUUID(Customer customer, UUID universeUUID) {
    return Universe.maybeGet(universeUUID)
        .map(value -> UniverseResp.create(value, null, confGetter))
        .orElse(null);
  }

  public UUID destroy(
      Customer customer,
      Universe universe,
      boolean isForceDelete,
      boolean isDeleteBackups,
      boolean isDeleteAssociatedCerts) {
    return destroy(
        customer, universe, isForceDelete, isDeleteBackups, isDeleteAssociatedCerts, null);
  }

  // destroy with KubernetesResourceDetails is to allow the operator to
  public UUID destroy(
      Customer customer,
      Universe universe,
      boolean isForceDelete,
      boolean isDeleteBackups,
      boolean isDeleteAssociatedCerts,
      KubernetesResourceDetails resourceDetails) {
    LOG.info(
        "Destroy universe, customer uuid: {}, universe: {} [ {} ] ",
        customer.getUuid(),
        universe.getName(),
        universe.getUniverseUUID());

    // Create the Commissioner task to destroy the universe.
    DestroyUniverse.Params taskParams = new DestroyUniverse.Params();
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    // There is no staleness of a delete request. Perform it even if the universe has changed.
    taskParams.expectedUniverseVersion = -1;
    taskParams.customerUUID = customer.getUuid();
    taskParams.isForceDelete = isForceDelete;
    taskParams.isDeleteBackups = isDeleteBackups;
    taskParams.isDeleteAssociatedCerts = isDeleteAssociatedCerts;
    // Submit the task to destroy the universe.
    TaskType taskType = TaskType.DestroyUniverse;
    UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
    Cluster primaryCluster = universeDetails.getPrimaryCluster();
    if (primaryCluster.userIntent.getAllCloudTypes().contains(Common.CloudType.kubernetes)) {
      taskType = TaskType.DestroyKubernetesUniverse;
      if (resourceDetails != null) {
        taskParams.setKubernetesResourceDetails(resourceDetails);
      }
    }

    Optional<UUID> oIdenticalIncompleteTask =
        CustomerTask.maybeGetIdenticalIncompleteTaskUUID(
            customer.getUuid(),
            universe.getUniverseUUID(),
            CustomerTask.TaskType.Delete,
            TargetType.Universe);
    if (oIdenticalIncompleteTask.isPresent()) {
      UUID inProgressUuid = oIdenticalIncompleteTask.get();
      LOG.info(
          "Destroy universe task already exists for {} with task uuid = {}",
          universe.getUniverseUUID(),
          inProgressUuid);
      return inProgressUuid;
    }

    UUID taskUUID = commissioner.submit(taskType, taskParams);
    LOG.info(
        "Submitted destroy universe for "
            + universe.getUniverseUUID()
            + ", task uuid = "
            + taskUUID);

    // Add this task uuid to the user universe.
    CustomerTask.create(
        customer,
        universe.getUniverseUUID(),
        taskUUID,
        CustomerTask.TargetType.Universe,
        CustomerTask.TaskType.Delete,
        universe.getName());

    LOG.info(
        "Start destroyUniverse "
            + universe.getUniverseUUID()
            + " for customer ["
            + customer.getName()
            + "]");
    return taskUUID;
  }

  public UUID createCluster(
      Customer customer, Universe universe, UniverseDefinitionTaskParams taskParams) {
    LOG.info("Create cluster for {} in {}.", customer.getUuid(), universe.getUniverseUUID());
    // Get the user submitted form data.

    if (taskParams.clusters == null || taskParams.clusters.size() != 1) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Invalid 'clusters' field/size: "
              + taskParams.clusters
              + " for "
              + universe.getUniverseUUID());
    }

    // The new cluster follows the universe, whatever the request says.
    taskParams.fipsEnabled = universe.getUniverseDetails().fipsEnabled;

    for (Cluster cluster : taskParams.clusters) {
      validateUserTags(customer, cluster.userIntent);
    }
    validateOciInstanceTags(taskParams);
    checkNoDefaultRegionWithPartitions(taskParams, ClusterType.ASYNC);

    if (universe.isYbcEnabled()) {
      taskParams.installYbc = true;
      taskParams.setEnableYbc(true);
      taskParams.setYbcSoftwareVersion(ybcManager.getStableYbcVersion());
      taskParams.setYbcInstalled(true);
      for (Cluster cluster : taskParams.clusters) {
        cluster.userIntent.ybcFlags =
            universe.getUniverseDetails().getClusterByUuid(cluster.uuid) == null
                ? universe.getUniverseDetails().getPrimaryCluster().userIntent.ybcFlags
                : universe.getUniverseDetails().getClusterByUuid(cluster.uuid).userIntent.ybcFlags;
      }
    }

    // Set helm naming style into params
    taskParams.useNewHelmNamingStyle = universe.getUniverseDetails().useNewHelmNamingStyle;
    // Clients such as the CLI omit it; new nodes need it to get the OTEL collector.
    taskParams.otelCollectorEnabled = universe.getUniverseDetails().otelCollectorEnabled;

    List<Cluster> newReadOnlyClusters = taskParams.getReadOnlyClusters();
    List<Cluster> newAddOnClusters = taskParams.getAddOnClusters();
    List<Cluster> existingReadOnlyClusters = universe.getUniverseDetails().getReadOnlyClusters();
    LOG.info(
        "newReadOnly={}, existingReadOnly={}, newAddOn={}",
        newReadOnlyClusters.size(),
        existingReadOnlyClusters.size(),
        newAddOnClusters.size());

    if (newReadOnlyClusters.size() > 0 && newAddOnClusters.size() > 0) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Cannot create both read-only and add-on clusters at the same time.");
    }

    if (newReadOnlyClusters.size() > 0) {
      return createReadReplicaCluster(
          customer, universe, taskParams, existingReadOnlyClusters, newReadOnlyClusters);
    } else if (newAddOnClusters.size() > 0) {
      return createAddOnCluster(customer, universe, taskParams, newAddOnClusters);
    } else {
      throw new PlatformServiceException(BAD_REQUEST, "Unknown cluster type specified");
    }
  }

  // This path is reachable but unsupported and unvalidated.
  // Will be removed later.
  public UUID createAddOnCluster(
      Customer customer,
      Universe universe,
      UniverseDefinitionTaskParams taskParams,
      List<Cluster> newAddOnClusters) {

    if (newAddOnClusters.size() > 1) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Cannot create more than one add-on cluster at a time.");
    }

    Cluster addOnCluster = newAddOnClusters.get(0);
    if (addOnCluster.uuid == null) {
      String errMsg = "UUID of add-on cluster should be non-null.";
      LOG.error(errMsg);
      throw new PlatformServiceException(BAD_REQUEST, errMsg);
    }

    if (addOnCluster.clusterType != ClusterType.ADDON) {
      String errMsg =
          "AddOn cluster type should be "
              + ClusterType.ADDON
              + " but is "
              + addOnCluster.clusterType;
      LOG.error(errMsg);
      throw new PlatformServiceException(BAD_REQUEST, errMsg);
    }
    Cluster primaryCluster = universe.getUniverseDetails().getPrimaryCluster();
    taskParams.clusters.add(0, primaryCluster);

    // Set the provider code.
    Provider provider = Util.getSingleProvider(addOnCluster);
    boolean cloudEnabled =
        runtimeConfigFactory.forCustomer(customer).getBoolean("yb.cloud.enabled");
    boolean isAuthEnforced = confGetter.getConfForScope(customer, CustomerConfKeys.isAuthEnforced);
    addOnCluster.userIntent.providerType = Common.CloudType.valueOf(provider.getCode());
    addOnCluster.validate(
        !cloudEnabled,
        isAuthEnforced,
        taskParams.fipsEnabled,
        primaryCluster.userIntent.useNodeToNodeClientCerts,
        taskParams.nodeDetailsSet);
    addOnCluster.userIntent.enableNodeToNodeEncrypt =
        primaryCluster.userIntent.enableNodeToNodeEncrypt;
    addOnCluster.userIntent.enableClientToNodeEncrypt =
        primaryCluster.userIntent.enableClientToNodeEncrypt;

    TaskType taskType = TaskType.AddOnClusterCreate;
    if (provider.getCloudCode().equals(Common.CloudType.kubernetes)) {
      // TODO: Do we need to support this?
      throw new PlatformServiceException(
          BAD_REQUEST, "Kubernetes provider is not supported for add-on clusters.");
    }

    // TODO: do we need this?
    PlacementInfoUtil.updatePlacementInfo(
        taskParams.getNodesInCluster(addOnCluster.uuid), addOnCluster);

    // Submit the task to create the cluster.
    UUID taskUUID = commissioner.submit(taskType, taskParams);
    LOG.info(
        "Submitted create cluster for {}:{}, task uuid = {}.",
        universe.getUniverseUUID(),
        universe.getName(),
        taskUUID);

    // Add this task uuid to the user universe.
    CustomerTask.create(
        customer,
        universe.getUniverseUUID(),
        taskUUID,
        CustomerTask.TargetType.Cluster,
        CustomerTask.TaskType.Create,
        universe.getName());
    LOG.info(
        "Saved task uuid {} in customer tasks table for universe {}:{}",
        taskUUID,
        universe.getUniverseUUID(),
        universe.getName());
    return taskUUID;
  }

  public UUID createReadReplicaCluster(
      Customer customer,
      Universe universe,
      UniverseDefinitionTaskParams taskParams,
      List<Cluster> existingReadOnlyClusters,
      List<Cluster> newReadOnlyClusters) {

    if (existingReadOnlyClusters.size() > 0 && newReadOnlyClusters.size() > 0) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Can only have one read-only cluster per universe for now.");
    }

    Cluster readOnlyCluster = getOnlyReadReplicaOrBadRequest(newReadOnlyClusters);
    if (readOnlyCluster.uuid == null) {
      String errMsg = "UUID of read-only cluster should be non-null.";
      LOG.error(errMsg);
      throw new PlatformServiceException(BAD_REQUEST, errMsg);
    }

    if (readOnlyCluster.clusterType != UniverseDefinitionTaskParams.ClusterType.ASYNC) {
      String errMsg =
          "Read-only cluster type should be "
              + UniverseDefinitionTaskParams.ClusterType.ASYNC
              + " but is "
              + readOnlyCluster.clusterType;
      LOG.error(errMsg);
      throw new PlatformServiceException(BAD_REQUEST, errMsg);
    }
    Cluster primaryCluster = universe.getUniverseDetails().getPrimaryCluster();
    List<Cluster> clustersAfterCreate = new ArrayList<>(universe.getUniverseDetails().clusters);
    clustersAfterCreate.add(readOnlyCluster);
    ManagedLoadBalancerUtil.validateNewCluster(
        readOnlyCluster, clustersAfterCreate, confGetter, cloudAPIFactory);
    List<GroupName> primaryGflagGroups = new ArrayList<>();
    if (primaryCluster.userIntent.specificGFlags != null) {
      primaryGflagGroups = primaryCluster.userIntent.specificGFlags.getGflagGroups();
    }
    // Add the primary cluster at the beginning of the cluster list.
    // TODO fix all other places where cluster at index 0 is assumed to be the primary cluster.
    taskParams.clusters.add(0, primaryCluster);
    validateConsistency(primaryCluster, readOnlyCluster);
    // The new nodes join a universe already running the primary's version, so any other version,
    // including a disabled release, can't be installed on them.
    checkEquals(
        c -> c.userIntent.ybSoftwareVersion, primaryCluster, readOnlyCluster, "Software version");

    if (readOnlyCluster.userIntent.provider != null) {
      // Oldstyle universe.
      // Set the provider code.
      Provider provider =
          Provider.getOrBadRequest(UUID.fromString(readOnlyCluster.userIntent.provider));
      readOnlyCluster.userIntent.providerType = Common.CloudType.valueOf(provider.getCode());
    }
    boolean cloudEnabled =
        runtimeConfigFactory.forCustomer(customer).getBoolean("yb.cloud.enabled");
    boolean isAuthEnforced = confGetter.getConfForScope(customer, CustomerConfKeys.isAuthEnforced);
    readOnlyCluster.validate(
        !cloudEnabled,
        isAuthEnforced,
        taskParams.fipsEnabled,
        primaryCluster.userIntent.useNodeToNodeClientCerts,
        taskParams.nodeDetailsSet);
    if (readOnlyCluster.userIntent.specificGFlags != null) {
      SpecificGFlags primaryGFlags = primaryCluster.userIntent.specificGFlags;
      if (primaryGFlags != null) {
        if (readOnlyCluster.userIntent.specificGFlags.isInheritFromPrimary()) {
          readOnlyCluster.userIntent.specificGFlags.setPerProcessFlags(
              primaryGFlags.getPerProcessFlags());
          readOnlyCluster.userIntent.specificGFlags.setPerAZ(primaryGFlags.getPerAZ());
        }
        readOnlyCluster.userIntent.specificGFlags.setGflagGroups(primaryGFlags.getGflagGroups());
      }
      readOnlyCluster.userIntent.specificGFlags.setGflagGroups(primaryGflagGroups);
      readOnlyCluster.userIntent.masterGFlags =
          GFlagsUtil.getBaseGFlags(
              UniverseTaskBase.ServerType.MASTER, readOnlyCluster, clustersAfterCreate);
      readOnlyCluster.userIntent.tserverGFlags =
          GFlagsUtil.getBaseGFlags(
              UniverseTaskBase.ServerType.TSERVER, readOnlyCluster, clustersAfterCreate);
    } else {
      // nothing needed here since we don't have specific gflags
      readOnlyCluster.userIntent.specificGFlags = SpecificGFlags.constructInherited();
      readOnlyCluster.userIntent.specificGFlags.setGflagGroups(primaryGflagGroups);
      readOnlyCluster.userIntent.masterGFlags = primaryCluster.userIntent.masterGFlags;
      readOnlyCluster.userIntent.tserverGFlags = primaryCluster.userIntent.tserverGFlags;
    }

    // Update device info in userIntent for Kubernetes.
    // For operator-controlled universes, userIntentOverrides (and the universe-overrides
    // merge into base deviceInfo) are managed entirely by operator.
    if (Util.isKubernetesBased(readOnlyCluster) && !taskParams.isKubernetesOperatorControlled) {
      KubernetesUtil.applyVolumeChanges(
          readOnlyCluster.userIntent,
          readOnlyCluster.placementInfo,
          primaryCluster.userIntent.universeOverrides,
          primaryCluster.userIntent.azOverrides);
    }

    TaskType taskType = TaskType.ReadOnlyClusterCreate;
    if (readOnlyCluster.userIntent.getAllCloudTypes().contains(Common.CloudType.kubernetes)) {
      try {
        if (!universe.getUniverseDetails().useNewHelmNamingStyle) {
          checkK8sProviderAvailability(Util.getSingleProvider(readOnlyCluster), customer);
        }
        // Override cert details passed in request payload.
        taskParams.rootCA = universe.getUniverseDetails().rootCA;
        taskParams.setClientRootCA(universe.getUniverseDetails().getClientRootCA());
        taskParams.rootAndClientRootCASame = universe.getUniverseDetails().rootAndClientRootCASame;
        taskType = TaskType.ReadOnlyKubernetesClusterCreate;
      } catch (IllegalArgumentException e) {
        throw new PlatformServiceException(BAD_REQUEST, e.getMessage());
      }
    }

    PlacementInfoUtil.updatePlacementInfo(
        taskParams.getNodesInCluster(readOnlyCluster.uuid), readOnlyCluster);
    PlacementInfoUtil.finalSanityCheckConfigure(
        readOnlyCluster, taskParams.getNodesInCluster(readOnlyCluster.uuid));
    PlacementInfoUtil.validateNoZoneDuplicates(readOnlyCluster.getOverallPlacement());

    // Submit the task to create the cluster.
    UUID taskUUID = commissioner.submit(taskType, taskParams);
    LOG.info(
        "Submitted create cluster for {}:{}, task uuid = {}.",
        universe.getUniverseUUID(),
        universe.getName(),
        taskUUID);

    // Add this task uuid to the user universe.
    CustomerTask.create(
        customer,
        universe.getUniverseUUID(),
        taskUUID,
        CustomerTask.TargetType.Cluster,
        CustomerTask.TaskType.Create,
        universe.getName());
    LOG.info(
        "Saved task uuid {} in customer tasks table for universe {}:{}",
        taskUUID,
        universe.getUniverseUUID(),
        universe.getName());
    return taskUUID;
  }

  public static void validateConsistency(Cluster primaryCluster, Cluster cluster) {
    checkEquals(c -> c.userIntent.enableYSQL, primaryCluster, cluster, "Ysql setting");
    checkEquals(c -> c.userIntent.enableYSQLAuth, primaryCluster, cluster, "Ysql auth setting");
    checkEquals(
        c -> c.userIntent.enableConnectionPooling,
        primaryCluster,
        cluster,
        "Connection Pooling setting");
    checkEquals(c -> c.userIntent.enableYCQL, primaryCluster, cluster, "Ycql setting");
    checkEquals(c -> c.userIntent.enableYCQLAuth, primaryCluster, cluster, "Ycql auth setting");
    checkEquals(c -> c.userIntent.enableYEDIS, primaryCluster, cluster, "Yedis setting");
    checkEquals(
        c -> c.userIntent.enableClientToNodeEncrypt,
        primaryCluster,
        cluster,
        "Client to node encrypt setting");
    checkEquals(
        c -> c.userIntent.enableNodeToNodeEncrypt,
        primaryCluster,
        cluster,
        "Node to node encrypt setting");
    checkEquals(
        c -> c.userIntent.assignPublicIP, primaryCluster, cluster, "Assign public IP setting");
  }

  static void validateMultiTenancyApiConfig(
      boolean enableYSQL, boolean enableYCQL, boolean skipYcqlPrecheck) {
    if (!enableYSQL) {
      throw new PlatformServiceException(
          BAD_REQUEST, "YSQL API should be enabled to enable multi-tenancy");
    }
    if (!skipYcqlPrecheck && enableYCQL) {
      throw new PlatformServiceException(
          BAD_REQUEST, "YCQL API should be disabled to enable multi-tenancy");
    }
  }

  private static void checkEquals(
      Function<Cluster, Object> extractor,
      Cluster primaryCluster,
      Cluster readonlyCluster,
      String errorPrefix) {
    if (!Objects.equals(extractor.apply(primaryCluster), extractor.apply(readonlyCluster))) {
      String error =
          errorPrefix
              + " should be the same for primary and readonly replica "
              + extractor.apply(primaryCluster)
              + " vs "
              + extractor.apply(readonlyCluster);
      LOG.error(error);
      throw new PlatformServiceException(BAD_REQUEST, error);
    }
  }

  public UUID clusterDelete(
      Customer customer, Universe universe, UUID clusterUUID, Boolean isForceDelete) {
    return clusterDelete(customer, universe, clusterUUID, isForceDelete, null);
  }

  public UUID clusterDelete(
      Customer customer,
      Universe universe,
      UUID clusterUUID,
      Boolean isForceDelete,
      KubernetesResourceDetails resourceDetails) {
    List<Cluster> existingNonPrimaryClusters =
        universe.getUniverseDetails().getNonPrimaryClusters();

    Cluster cluster =
        existingNonPrimaryClusters.stream()
            .filter(c -> c.uuid.equals(clusterUUID))
            .findFirst()
            .orElse(null);
    if (cluster == null) {
      String errMsg = "Uuid " + clusterUUID + " to delete cluster not found.";
      LOG.error(errMsg);
      throw new PlatformServiceException(BAD_REQUEST, errMsg);
    }

    // Create the Commissioner task to destroy the universe.
    UUID taskUUID;
    if (cluster.userIntent.getAllCloudTypes().contains(Common.CloudType.kubernetes)) {
      ReadOnlyKubernetesClusterDelete.Params taskParams =
          new ReadOnlyKubernetesClusterDelete.Params();
      taskParams.setUniverseUUID(universe.getUniverseUUID());
      taskParams.clusterUUID = clusterUUID;
      taskParams.isForceDelete = isForceDelete;
      taskParams.expectedUniverseVersion = universe.getVersion();
      if (resourceDetails != null) {
        taskParams.setKubernetesResourceDetails(resourceDetails);
      }
      taskUUID = commissioner.submit(TaskType.ReadOnlyKubernetesClusterDelete, taskParams);
    } else {
      switch (cluster.clusterType) {
        case ASYNC:
          ReadOnlyClusterDelete.Params taskParams = new ReadOnlyClusterDelete.Params();
          taskParams.setUniverseUUID(universe.getUniverseUUID());
          taskParams.clusterUUID = clusterUUID;
          taskParams.isForceDelete = isForceDelete;
          taskParams.expectedUniverseVersion = universe.getVersion();
          // Submit the task to delete the cluster.
          taskUUID = commissioner.submit(TaskType.ReadOnlyClusterDelete, taskParams);
          break;
        case ADDON:
          AddOnClusterDelete.Params addonParams = new AddOnClusterDelete.Params();
          addonParams.setUniverseUUID(universe.getUniverseUUID());
          addonParams.clusterUUID = clusterUUID;
          addonParams.isForceDelete = isForceDelete;
          addonParams.expectedUniverseVersion = universe.getVersion();
          // Submit the task to delete the cluster.
          taskUUID = commissioner.submit(TaskType.AddOnClusterDelete, addonParams);
          break;
        default:
          throw new PlatformServiceException(BAD_REQUEST, "Invalid cluster type");
      }
    }

    LOG.info(
        "Submitted delete cluster for {} in {}, task uuid = {}.",
        clusterUUID,
        universe.getName(),
        taskUUID);

    // Add this task uuid to the user universe.
    CustomerTask.create(
        customer,
        universe.getUniverseUUID(),
        taskUUID,
        CustomerTask.TargetType.Cluster,
        CustomerTask.TaskType.Delete,
        universe.getName());
    LOG.info(
        "Saved task uuid {} in customer tasks table for universe {}:{}",
        taskUUID,
        universe.getUniverseUUID(),
        universe.getName());
    return taskUUID;
  }

  private Cluster getOnlyReadReplicaOrBadRequest(List<Cluster> readReplicaClusters) {
    if (readReplicaClusters.size() != 1) {
      String errMsg =
          "Only one read-only cluster expected, but we got " + readReplicaClusters.size();
      LOG.error(errMsg);
      throw new PlatformServiceException(BAD_REQUEST, errMsg);
    }
    return readReplicaClusters.get(0);
  }

  /**
   * Throw an exception if the given provider has an AZ with KUBENAMESPACE in the config and the
   * provdier has a cluster associated with it. Providers with namespace setting don't support
   * multiple clusters.
   *
   * @param providerToCheck Provider object
   */
  private static void checkK8sProviderAvailability(Provider providerToCheck, Customer customer) {
    boolean isNamespaceSet = false;
    for (Region r : Region.getByProvider(providerToCheck.getUuid())) {
      for (AvailabilityZone az : AvailabilityZone.getAZsForRegion(r.getUuid())) {
        Map<String, String> zoneConfig = CloudInfoInterface.fetchEnvVars(az);
        if (zoneConfig.containsKey("KUBENAMESPACE")) {
          isNamespaceSet = true;
        }
      }
    }

    if (isNamespaceSet) {
      for (UUID universeUUID : Universe.getAllUUIDs(customer)) {
        Universe u = Universe.getOrBadRequest(universeUUID);
        List<Cluster> clusters = u.getUniverseDetails().getNonPrimaryClusters();
        clusters.add(u.getUniverseDetails().getPrimaryCluster());
        for (Cluster c : clusters) {
          UUID providerUUID = Util.getSingleProviderUUID(c);
          if (providerUUID.equals(providerToCheck.getUuid())) {
            String msg =
                "Universe "
                    + u.getName()
                    + " ("
                    + u.getUniverseUUID()
                    + ") already exists with provider "
                    + providerToCheck.getName()
                    + " ("
                    + providerToCheck.getUuid()
                    + "). Only one universe can be created with providers having KUBENAMESPACE set "
                    + "in the AZ config.";
            LOG.error(msg);
            throw new IllegalArgumentException(msg);
          }
        }
      }
    }
  }

  public UUID upgrade(Customer customer, Universe universe, UpgradeParams taskParams) {
    if (taskParams.taskType == null) {
      throw new PlatformServiceException(BAD_REQUEST, "task type is required");
    }

    if (taskParams.upgradeOption == UpgradeParams.UpgradeOption.ROLLING_UPGRADE
        && universe.nodesInTransit()) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Cannot perform rolling upgrade of universe "
              + universe.getUniverseUUID()
              + " as it has nodes in one of "
              + NodeDetails.IN_TRANSIT_STATES
              + " states.");
    }

    // TODO: we need to refactor this to read from cluster
    // instead of top level task param, for now just copy the master flag and tserver flag
    // from primary cluster.
    UniverseDefinitionTaskParams.UserIntent primaryIntent =
        taskParams.getPrimaryCluster().userIntent;
    primaryIntent.masterGFlags = trimFlags(primaryIntent.masterGFlags);
    primaryIntent.tserverGFlags = trimFlags(primaryIntent.tserverGFlags);
    taskParams.masterGFlags = primaryIntent.masterGFlags;
    taskParams.tserverGFlags = primaryIntent.tserverGFlags;

    CustomerTask.TaskType customerTaskType;
    // Validate if any required params are missed based on the taskType
    switch (taskParams.taskType) {
      case VMImage:
        if (!runtimeConfigFactory.forCustomer(customer).getBoolean("yb.cloud.enabled")) {
          throw new PlatformServiceException(
              Http.Status.METHOD_NOT_ALLOWED, "VM image upgrade is disabled");
        }
        // Deprecated code path.
        Common.CloudType provider = primaryIntent.providerType;
        if (!(provider == Common.CloudType.gcp || provider == Common.CloudType.aws)) {
          throw new PlatformServiceException(
              BAD_REQUEST,
              "VM image upgrade is only supported for AWS / GCP, got: " + provider.toString());
        }

        if (UniverseDefinitionTaskParams.hasEphemeralStorage(universe.getUniverseDetails())) {
          throw new PlatformServiceException(
              BAD_REQUEST, "Cannot upgrade a universe with ephemeral storage");
        }

        if (taskParams.machineImages.isEmpty()) {
          throw new PlatformServiceException(
              BAD_REQUEST, "machineImages param is required for taskType: " + taskParams.taskType);
        }

        customerTaskType = CustomerTask.TaskType.UpgradeVMImage;
        break;
      case ResizeNode:
        // Deprecated code path.
        Common.CloudType providerType =
            universe.getUniverseDetails().getPrimaryCluster().userIntent.providerType;
        if (!(providerType.equals(Common.CloudType.gcp)
            || providerType.equals(Common.CloudType.aws))) {
          throw new PlatformServiceException(
              BAD_REQUEST,
              "Smart resizing is only supported for AWS / GCP, It is: " + providerType.toString());
        }

        customerTaskType = CustomerTask.TaskType.ResizeNode;
        break;
      case Software:
        customerTaskType = CustomerTask.TaskType.UpgradeSoftware;
        if (taskParams.ybSoftwareVersion == null || taskParams.ybSoftwareVersion.isEmpty()) {
          throw new PlatformServiceException(
              BAD_REQUEST,
              "ybSoftwareVersion param is required for taskType: " + taskParams.taskType);
        }
        UniverseDefinitionTaskParams.UserIntent uIntent =
            universe.getUniverseDetails().getPrimaryCluster().userIntent;
        taskParams.ybPrevSoftwareVersion = uIntent.ybSoftwareVersion;
        break;
      case GFlags:
        customerTaskType = CustomerTask.TaskType.UpgradeGflags;
        // TODO(BUG): This looks like a bug. This should check for empty instead of null.
        // Fixing this cause unit test to break. Leaving the TODO for now.
        if (taskParams.masterGFlags == null && taskParams.tserverGFlags == null) {
          throw new PlatformServiceException(
              BAD_REQUEST, "gflags param is required for taskType: " + taskParams.taskType);
        }
        UniverseDefinitionTaskParams.UserIntent univIntent =
            universe.getUniverseDetails().getPrimaryCluster().userIntent;
        if (taskParams.masterGFlags != null
            && taskParams.masterGFlags.equals(univIntent.masterGFlags)
            && taskParams.tserverGFlags != null
            && taskParams.tserverGFlags.equals(univIntent.tserverGFlags)) {
          throw new PlatformServiceException(
              BAD_REQUEST, "Neither master nor tserver gflags changed.");
        }
        break;
      case Restart:
        customerTaskType = CustomerTask.TaskType.Restart;
        if (taskParams.upgradeOption != UpgradeParams.UpgradeOption.ROLLING_UPGRADE) {
          throw new PlatformServiceException(
              BAD_REQUEST, "Rolling restart has to be a ROLLING UPGRADE.");
        }
        break;
      case Systemd:
        customerTaskType = CustomerTask.TaskType.SystemdUpgrade;
        if (taskParams.upgradeOption != UpgradeParams.UpgradeOption.ROLLING_UPGRADE) {
          throw new PlatformServiceException(
              BAD_REQUEST, "Rolling restart has to be a ROLLING UPGRADE.");
        }
        break;
      case Certs:
        customerTaskType = CustomerTask.TaskType.UpdateCert;
        if (taskParams.certUUID == null) {
          throw new PlatformServiceException(
              BAD_REQUEST, "certUUID is required for taskType: " + taskParams.taskType);
        }
        // Deprecated code path.
        if (!taskParams
            .getPrimaryCluster()
            .userIntent
            .providerType
            .equals(Common.CloudType.onprem)) {
          throw new PlatformServiceException(
              BAD_REQUEST, "Certs can only be rotated for onprem." + taskParams.taskType);
        }
        CertificateInfo cert = CertificateInfo.get(taskParams.certUUID);
        if (cert.getCertType() != CertConfigType.CustomCertHostPath) {
          throw new PlatformServiceException(
              BAD_REQUEST, "Need a custom cert. Cannot use self-signed." + taskParams.taskType);
        }
        cert = CertificateInfo.get(universe.getUniverseDetails().rootCA);
        if (cert.getCertType() != CertConfigType.CustomCertHostPath) {
          throw new PlatformServiceException(
              BAD_REQUEST, "Only custom certs can be rotated." + taskParams.taskType);
        }
        break;
      default:
        throw new PlatformServiceException(BAD_REQUEST, "Unexpected value: " + taskParams.taskType);
    }

    LOG.info("Got task type {}", customerTaskType.toString());
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    taskParams.expectedUniverseVersion = universe.getVersion();

    LOG.info(
        "Found universe {} : name={} at version={}.",
        universe.getUniverseUUID(),
        universe.getName(),
        universe.getVersion());

    Map<String, String> universeConfig = universe.getConfig();
    TaskType taskType = TaskType.UpgradeUniverse;
    if (taskParams
        .getPrimaryCluster()
        .userIntent
        .providerType
        .equals(Common.CloudType.kubernetes)) {
      taskType = TaskType.UpgradeKubernetesUniverse;
      if (!universeConfig.containsKey(Universe.HELM2_LEGACY)) {
        throw new PlatformServiceException(
            BAD_REQUEST,
            "Cannot perform upgrade operation on universe. "
                + universe.getUniverseUUID()
                + " as it is not helm 3 compatible. "
                + "Manually migrate the deployment to helm3 "
                + "and then mark the universe as helm 3 compatible.");
      }

      if (customerTaskType == CustomerTask.TaskType.UpgradeGflags) {
        // UpgradeGflags does not change universe version. Check for current version of helm chart.
        checkHelmChartExists(
            universe.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion);
      } else {
        checkHelmChartExists(taskParams.ybSoftwareVersion);
      }
    }

    taskParams.rootCA = checkValidRootCA(universe.getUniverseDetails().rootCA);

    UUID taskUUID = commissioner.submit(taskType, taskParams);
    LOG.info(
        "Submitted upgrade universe for {} : {}, task uuid = {}.",
        universe.getUniverseUUID(),
        universe.getName(),
        taskUUID);

    // Add this task uuid to the user universe.
    CustomerTask.create(
        customer,
        universe.getUniverseUUID(),
        taskUUID,
        CustomerTask.TargetType.Universe,
        customerTaskType,
        universe.getName());
    LOG.info(
        "Saved task uuid {} in customer tasks table for universe {} : {}.",
        taskUUID,
        universe.getUniverseUUID(),
        universe.getName());
    return taskUUID;
  }

  public UUID updateDiskSize(
      Customer customer, Universe universe, DiskIncreaseFormData taskParams) {
    LOG.info("Disk Size Increase {} for {}.", customer.getUuid(), universe.getUniverseUUID());
    GFlagsUtil.keepStoredGFlags(taskParams.clusters, universe);
    if (taskParams.size == 0) {
      throw new PlatformServiceException(BAD_REQUEST, "Size cannot be 0.");
    }
    UniverseDefinitionTaskParams.UserIntent primaryIntent =
        taskParams.getPrimaryCluster().userIntent;
    UUID providerUUID = primaryIntent.maybeGetSingleProviderUUID().get();
    if (taskParams.size <= primaryIntent.getBaseDeviceInfo(providerUUID).volumeSize) {
      throw new PlatformServiceException(BAD_REQUEST, "Size can only be increased.");
    }
    if (UniverseDefinitionTaskParams.hasEphemeralStorage(universe.getUniverseDetails())) {
      throw new PlatformServiceException(BAD_REQUEST, "Cannot modify instance volumes.");
    }
    Util.providerInitializerForExistingIntent(primaryIntent, providerUUID)
        .updateDeviceInfo(deviceInfo -> deviceInfo.volumeSize = taskParams.size);
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    taskParams.expectedUniverseVersion = universe.getVersion();
    LOG.info(
        "Found universe {} : name={} at version={}.",
        universe.getUniverseUUID(),
        universe.getName(),
        universe.getVersion());

    TaskType taskType = TaskType.UpdateDiskSize;
    if (Util.isKubernetesBased(taskParams.getPrimaryCluster())) {
      taskType = TaskType.UpdateKubernetesDiskSize;
    }

    UUID taskUUID = commissioner.submit(taskType, taskParams);
    LOG.info(
        "Submitted update disk universe for {} : {}, task uuid = {}.",
        universe.getUniverseUUID(),
        universe.getName(),
        taskUUID);

    CustomerTask.TaskType customerTaskType = CustomerTask.TaskType.UpdateDiskSize;

    // Add this task uuid to the user universe.
    CustomerTask.create(
        customer,
        universe.getUniverseUUID(),
        taskUUID,
        CustomerTask.TargetType.Universe,
        customerTaskType,
        universe.getName());
    LOG.info(
        "Saved task uuid {} in customer tasks table for universe {} : {}.",
        taskUUID,
        universe.getUniverseUUID(),
        universe.getName());
    return taskUUID;
  }

  public UUID tlsConfigUpdate(
      Customer customer, Universe universe, TlsConfigUpdateParams taskParams) {

    LOG.info(
        "tlsConfigUpdate: {}",
        RedactingService.filterSecretFields(
            Json.toJson(CommonUtils.maskObject(taskParams)), RedactionTarget.LOGS));

    UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
    UserIntent userIntent = universeDetails.getPrimaryCluster().userIntent;

    boolean nodeToNodeChange =
        taskParams.enableNodeToNodeEncrypt != null
            && taskParams.enableNodeToNodeEncrypt != userIntent.enableNodeToNodeEncrypt;
    boolean clientToNodeChange =
        taskParams.enableClientToNodeEncrypt != null
            && taskParams.enableClientToNodeEncrypt != userIntent.enableClientToNodeEncrypt;
    boolean tlsToggle = (nodeToNodeChange || clientToNodeChange);

    boolean rootCaChange =
        taskParams.rootCA != null && !taskParams.rootCA.equals(universeDetails.rootCA);
    boolean rootAndClientRootCASameToggled =
        (taskParams.rootAndClientRootCASame != universeDetails.rootAndClientRootCASame);
    boolean clientRootCaChange =
        !taskParams.rootAndClientRootCASame
            && taskParams.getClientRootCA() != null
            && !taskParams.getClientRootCA().equals(universeDetails.getClientRootCA());
    boolean certsRotate =
        rootCaChange
            || clientRootCaChange
            || rootAndClientRootCASameToggled
            || taskParams.createNewRootCA
            || taskParams.createNewClientRootCA
            || taskParams.selfSignedServerCertRotate
            || taskParams.selfSignedClientCertRotate;

    if (tlsToggle && certsRotate) {
      if (((rootCaChange || taskParams.createNewRootCA) && universeDetails.rootCA != null)
          || ((clientRootCaChange || taskParams.createNewClientRootCA)
              && universeDetails.getClientRootCA() != null)) {
        throw new PlatformServiceException(
            Status.BAD_REQUEST,
            "Cannot enable/disable TLS along with cert rotation. Perform them individually.");
      } else {
        certsRotate = false;
      }
    }

    if (!tlsToggle && !certsRotate) {
      throw new PlatformServiceException(
          Status.BAD_REQUEST, "No changes in Tls parameters, cannot perform upgrade.");
    }

    if (certsRotate
        && ((rootCaChange && taskParams.selfSignedServerCertRotate)
            || (clientRootCaChange && taskParams.selfSignedClientCertRotate))) {
      throw new PlatformServiceException(
          Status.BAD_REQUEST,
          "Cannot update rootCA/clientRootCA when "
              + "selfSignedServerCertRotate/selfSignedClientCertRotate is set to true");
    }

    if (certsRotate
        && ((taskParams.createNewRootCA && taskParams.selfSignedServerCertRotate)
            || (taskParams.createNewClientRootCA && taskParams.selfSignedClientCertRotate))) {
      throw new PlatformServiceException(
          Status.BAD_REQUEST,
          "Cannot create new rootCA/clientRootCA when "
              + "selfSignedServerCertRotate/selfSignedClientCertRotate is set to true");
    }

    if (tlsToggle) {
      boolean isRootCA =
          EncryptionInTransitUtil.isRootCARequired(
              taskParams.enableNodeToNodeEncrypt,
              taskParams.enableClientToNodeEncrypt,
              taskParams.rootAndClientRootCASame);
      boolean isClientRootCA =
          EncryptionInTransitUtil.isClientRootCARequired(
              taskParams.enableNodeToNodeEncrypt,
              taskParams.enableClientToNodeEncrypt,
              taskParams.rootAndClientRootCASame);

      // taskParams has the same subset of overridable fields as TlsToggleParams.
      // taskParams is already merged with universe details.
      TlsToggleParams tlsToggleParams;
      try {
        tlsToggleParams =
            Json.mapper().treeToValue(Json.mapper().valueToTree(taskParams), TlsToggleParams.class);
      } catch (JsonProcessingException e) {
        throw new PlatformServiceException(BAD_REQUEST, e.getMessage());
      }

      tlsToggleParams.allowInsecure =
          !(taskParams.enableNodeToNodeEncrypt || taskParams.enableClientToNodeEncrypt);
      tlsToggleParams.rootCA =
          isRootCA ? (!taskParams.createNewRootCA ? taskParams.rootCA : null) : null;
      tlsToggleParams.setClientRootCA(
          isClientRootCA
              ? (!taskParams.createNewClientRootCA ? taskParams.getClientRootCA() : null)
              : null);
      return upgradeUniverseHandler.toggleTls(tlsToggleParams, customer, universe);
    }

    boolean isRootCA =
        EncryptionInTransitUtil.isRootCARequired(
            userIntent.enableNodeToNodeEncrypt,
            userIntent.enableClientToNodeEncrypt,
            taskParams.rootAndClientRootCASame);
    boolean isClientRootCA =
        EncryptionInTransitUtil.isClientRootCARequired(
            userIntent.enableNodeToNodeEncrypt,
            userIntent.enableClientToNodeEncrypt,
            taskParams.rootAndClientRootCASame);

    if (isRootCA && taskParams.createNewRootCA) {
      taskParams.rootCA =
          certificateHelper.createRootCA(
              runtimeConfigFactory.staticApplicationConf(),
              universeDetails.nodePrefix,
              customer.getUuid());
    }

    if (isClientRootCA && taskParams.createNewClientRootCA) {
      taskParams.setClientRootCA(
          certificateHelper.createClientRootCA(
              runtimeConfigFactory.staticApplicationConf(),
              universeDetails.nodePrefix,
              customer.getUuid()));
    }
    // taskParams has the same subset of overridable fields as CertsRotateParams.
    // taskParams is already merged with universe details.
    CertsRotateParams certsRotateParams;
    try {
      certsRotateParams =
          Json.mapper().treeToValue(Json.mapper().valueToTree(taskParams), CertsRotateParams.class);
    } catch (JsonProcessingException e) {
      throw new PlatformServiceException(BAD_REQUEST, e.getMessage());
    }
    LOG.info(
        "CertsRotateParams : {}",
        RedactingService.filterSecretFields(
            Json.toJson(CommonUtils.maskObject(certsRotateParams)), RedactionTarget.LOGS));
    return upgradeUniverseHandler.rotateCerts(certsRotateParams, customer, universe);
  }

  public void checkHelmChartExists(String ybSoftwareVersion) {
    try {
      kubernetesManagerFactory.getManager().getHelmPackagePath(ybSoftwareVersion);
    } catch (RuntimeException e) {
      throw new PlatformServiceException(BAD_REQUEST, e.getMessage());
    }
  }

  // This compares and validates an input node with the existing node that is not in ToBeAddedState.
  private void checkNodesForUpdate(
      Cluster cluster, NodeDetails existingNode, NodeDetails inputNode) {
    if (inputNode.cloudInfo == null) {
      String errMsg = String.format("Node name %s must have cloudInfo", inputNode.nodeName);
      LOG.error(errMsg);
      throw new PlatformServiceException(BAD_REQUEST, errMsg);
    }
    if (existingNode.cloudInfo != null
        && !Objects.equals(inputNode.cloudInfo.private_ip, existingNode.cloudInfo.private_ip)) {
      String errMsg =
          String.format(
              "Illegal attempt to change private ip to %s for node %s",
              inputNode.cloudInfo.private_ip, inputNode.nodeName);
      LOG.error(errMsg);
      throw new PlatformServiceException(BAD_REQUEST, errMsg);
    }
    // TODO compare other node fields here.
  }

  /**
   * Rejects an edit that drops the provider spec of a provider that still has nodes in the cluster,
   * even if the same edit moves the placement off it: the edit task that removes those nodes still
   * reads their provider spec. The provider has to be drained by an earlier edit.
   *
   * @param universe the stored universe, not one the edit was applied to
   */
  public static void checkNoNodesInRemovedProviders(Universe universe, List<Cluster> newClusters) {
    UniverseDefinitionTaskParams details = universe.getUniverseDetails();
    for (Cluster newCluster : newClusters) {
      Cluster currentCluster = details.getClusterByUuid(newCluster.uuid);
      if (currentCluster == null || !newCluster.userIntent.isMulticloudSupport()) {
        continue;
      }
      Set<UUID> keptProviders = newCluster.userIntent.getAllProviderUUIDs();
      details.getNodesInCluster(currentCluster.uuid).stream()
          .map(n -> n.azUuid)
          .filter(Objects::nonNull)
          .distinct()
          .map(currentCluster::getProviderUUIDByAZ)
          .filter(providerUUID -> !keptProviders.contains(providerUUID))
          .findFirst()
          .ifPresent(
              providerUUID -> {
                throw new PlatformServiceException(
                    CONFLICT,
                    "Cannot remove the provider spec of provider "
                        + providerUUID
                        + ": cluster "
                        + currentCluster.uuid
                        + " still has nodes in it. Move the placement off the provider first");
              });
    }
  }

  /**
   * Checks the provider specs an edit starts to use. A provider that gets its first nodes in the
   * cluster needs the same settings as on create, root level included, since code outside node
   * placement reads only the root. A newly added provider without nodes needs a well-formed spec.
   *
   * <p>The specs of providers that already run nodes were never checked on edit, so rejecting one
   * now would block scaling out or replacing a node. For those, only new nodes that can't be
   * provisioned are rejected, such as the first dedicated masters without a master spec.
   */
  private static void validateEditedProviderSpecs(
      Cluster currentCluster,
      Collection<NodeDetails> currentNodes,
      Cluster newCluster,
      Collection<NodeDetails> newClusterNodes) {
    UserIntent userIntent = newCluster.userIntent;
    if (!userIntent.isMulticloudSupport()) {
      return;
    }
    Set<UUID> providersWithNodes =
        currentNodes.stream()
            .filter(n -> n.state != NodeState.ToBeAdded && n.azUuid != null)
            .map(n -> n.azUuid)
            .distinct()
            .map(currentCluster::getProviderUUIDByAZ)
            .collect(Collectors.toSet());
    List<NodeDetails> newNodes =
        newClusterNodes.stream()
            .filter(n -> n.state == NodeState.ToBeAdded && n.azUuid != null)
            .collect(Collectors.toList());
    Map<UUID, List<NodeDetails>> firstNodesByProvider =
        newNodes.stream()
            .collect(Collectors.groupingBy(n -> newCluster.getProviderUUIDByAZ(n.azUuid)));
    firstNodesByProvider.keySet().removeAll(providersWithNodes);

    Set<UUID> currentProviders = currentCluster.userIntent.getAllProviderUUIDs();
    for (UniverseDefinitionTaskParams.ProviderSpecification spec :
        userIntent.providerSpecifications) {
      if (spec == null) {
        throw new PlatformServiceException(BAD_REQUEST, "Found null specification");
      }
      boolean getsFirstNodes = firstNodesByProvider.containsKey(spec.getProviderUUID());
      if (getsFirstNodes || !currentProviders.contains(spec.getProviderUUID())) {
        spec.validate(userIntent.dedicatedNodes, !getsFirstNodes /* isPartialUpdate */);
      }
    }
    firstNodesByProvider.values().forEach(newCluster::validateProviderDeviceInfo);

    // Kubernetes pods can be sized without an instance type.
    if (Util.isKubernetesBased(newCluster)) {
      return;
    }
    for (NodeDetails node : newNodes) {
      Common.CloudType cloudType =
          userIntent.getProviderType(newCluster.getProviderUUIDByAZ(node.azUuid));
      if (userIntent.getInstanceTypeForNode(node) == null
          || (cloudType.isRequiresDeviceInfo()
              && userIntent.evaluateDeviceInfoForNode(node) == null)) {
        throw new PlatformServiceException(
            BAD_REQUEST,
            String.format(
                "Specify instance type and device info for %s nodes in zone %s",
                node.dedicatedTo == ServerType.MASTER ? "master" : "tserver", node.azUuid));
      }
    }
  }

  // This validates the input nodes in a cluster by comparing with the existing nodes in the
  // universe.
  private void checkNodesInClusterForUpdate(
      Cluster cluster, Set<NodeDetails> existingNodes, Set<NodeDetails> inputNodes) {
    AtomicInteger inputNodesInToBeRemoved = new AtomicInteger();
    Set<String> forbiddenIps =
        Arrays.stream(appConfig.getString("yb.security.forbidden_ips").split("[, ]"))
            .filter(StringUtils::isNotBlank)
            .collect(Collectors.toSet());

    // Collect all the nodes which are not in ToBeAdded state and validate.
    Map<String, NodeDetails> inputNodesMap =
        inputNodes.stream()
            .filter(
                node -> {
                  if (node.state != NodeState.ToBeAdded) {
                    if (node.state == NodeState.ToBeRemoved) {
                      inputNodesInToBeRemoved.incrementAndGet();
                    }
                    return true;
                  }
                  // Nodes in ToBeAdded must not have names.
                  if (StringUtils.isNotBlank(node.nodeName)) {
                    String errMsg = String.format("Node name %s cannot be present", node.nodeName);
                    LOG.error(errMsg);
                    throw new PlatformServiceException(BAD_REQUEST, errMsg);
                  }
                  if (node.cloudInfo != null
                      && node.cloudInfo.private_ip != null
                      && forbiddenIps.contains(node.cloudInfo.private_ip)) {
                    String errMsg =
                        String.format("Forbidden ip %s for node", node.cloudInfo.private_ip);
                    LOG.error(errMsg);
                    throw new PlatformServiceException(BAD_REQUEST, errMsg);
                  }
                  return false;
                })
            .collect(
                Collectors.toMap(
                    NodeDetails::getNodeName,
                    Function.identity(),
                    (existing, replacement) -> {
                      String errMsg = "Duplicate node name " + existing;
                      LOG.error(errMsg);
                      throw new PlatformServiceException(BAD_REQUEST, errMsg);
                    }));

    // Ensure all the input nodes for a cluster in the input are not set to ToBeRemoved.
    // If some nodes are in other state, the count will always be smaller.
    if (inputNodes.size() > 0 && inputNodesInToBeRemoved.get() == inputNodes.size()) {
      String errMsg = "All nodes cannot be removed for cluster " + cluster.uuid;
      LOG.error(errMsg);
      throw new PlatformServiceException(BAD_REQUEST, errMsg);
    }

    // Ensure all the nodes in the cluster are present in the input.
    existingNodes.stream()
        .filter(existingNode -> existingNode.state != NodeState.ToBeAdded)
        .forEach(
            existingNode -> {
              NodeDetails inputNode = inputNodesMap.remove(existingNode.getNodeName());
              if (inputNode == null) {
                String errMsg = String.format("Node %s is missing", existingNode.getNodeName());
                LOG.error(errMsg);
                throw new PlatformServiceException(BAD_REQUEST, errMsg);
              }
              checkNodesForUpdate(cluster, existingNode, inputNode);
            });

    // Ensure unknown nodes are in the input.
    if (!inputNodesMap.isEmpty()) {
      String errMsg = "Unknown nodes " + StringUtils.join(inputNodesMap.keySet(), ",");
      throw new PlatformServiceException(BAD_REQUEST, errMsg);
    }
  }

  /**
   * Verifies that each node's persisted {@link CloudSpecificInfo#instance_type} matches the
   * effective instance type from {@link UserIntent#getInstanceTypeForNode(NodeDetails)} (including
   * AZ overrides). Drift causes {@link PlacementInfoUtil#shouldReplaceNode} to treat nodes as
   * needing replacement and can turn a simple expand into a full move.
   */
  @VisibleForTesting
  public static void checkInstanceTypeConsistency(Universe universe) {
    UniverseDefinitionTaskParams details = universe.getUniverseDetails();
    if (details == null
        || details.getPrimaryCluster() == null
        || details.getPrimaryCluster().userIntent == null) {
      return;
    }
    List<Cluster> clusters = details.clusters;
    if (clusters == null || clusters.isEmpty()) {
      return;
    }
    List<String> mismatchMessages = new ArrayList<>();
    for (Cluster cluster : clusters) {
      if (cluster.userIntent == null) {
        continue;
      }
      if (cluster.userIntent.getAllCloudTypes().contains(Common.CloudType.kubernetes)) {
        continue;
      }
      UserIntent userIntent = cluster.userIntent;
      for (NodeDetails node : details.getNodesInCluster(cluster.uuid)) {
        if (node.state == NodeState.ToBeAdded || node.state == NodeState.ToBeRemoved) {
          continue;
        }
        if (node.cloudInfo == null || StringUtils.isBlank(node.cloudInfo.instance_type)) {
          continue;
        }
        String expected = userIntent.getInstanceTypeForNode(node);
        String actual = node.cloudInfo.instance_type;
        if (!Objects.equals(actual, expected)) {
          mismatchMessages.add(
              String.format(
                  "%s [azUuid=%s, dedicatedTo=%s]: actual=%s, expected=%s",
                  node.nodeName, node.getAzUuid(), node.dedicatedTo, actual, expected));
        }
      }
    }
    if (!mismatchMessages.isEmpty()) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          String.format(
              "Instance type metadata is inconsistent for node(s): %s. "
                  + "This blocks edits because it would trigger a full move. "
                  + "Reconcile the universe metadata (e.g. node cloudInfo.instance_type vs "
                  + "userIntent and overrides) before retrying.",
              StringUtils.join(mismatchMessages, "; ")));
    }
  }

  // TODO More validations may be needed later like checking the fields of all NodeDetails objects
  //  because the existing nodes in the universe are replaced by these nodes in the task params.
  //  UI sends all the nodes irrespective of the cluster. Only the cluster getting updated,
  //  is sent in the request.
  public void checkTaskParamsForUpdate(
      Universe universe,
      Customer customer,
      UniverseDefinitionTaskParams taskParams,
      boolean checkUpdateOptions) {
    validateFipsGFlagsForUpdate(universe, taskParams);
    checkInstanceTypeConsistency(universe);

    UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
    boolean isK8s = Util.isKubernetesBasedUniverse(universe);

    Set<UUID> taskParamClustersUuids =
        taskParams.clusters.stream()
            .map(c -> c.uuid)
            .collect(Collectors.toCollection(HashSet::new));

    universeDetails.clusters.stream()
        .forEach(
            c -> {
              taskParamClustersUuids.remove(c.uuid);
              checkNodesInClusterForUpdate(
                  c,
                  universeDetails.getNodesInCluster(c.uuid),
                  taskParams.getNodesInCluster(c.uuid));
            });

    if (!taskParamClustersUuids.isEmpty()) {
      // Unknown clusters are found. There can be fewer clusters in the input but all those clusters
      // must already be in the universe.
      String errMsg = "Unknown cluster " + StringUtils.join(taskParamClustersUuids, ",");
      LOG.error(errMsg);
      throw new PlatformServiceException(BAD_REQUEST, errMsg);
    }
    checkNoNodesInRemovedProviders(universe, taskParams.clusters);
    for (Cluster cluster : taskParams.clusters) {
      validateEditedProviderSpecs(
          universeDetails.getClusterByUuid(cluster.uuid),
          universeDetails.getNodesInCluster(cluster.uuid),
          cluster,
          taskParams.getNodesInCluster(cluster.uuid));
      if (!cluster.userIntent.dedicatedNodes) {
        // The check above already rejected master specs of providers that are new to the cluster or
        // get their first nodes. The ones it skips are cleared, since stored universes may still
        // have them. So are the flat fields: configure() rejects them, but not all callers run it.
        cluster.userIntent.masterInstanceType = null;
        cluster.userIntent.masterDeviceInfo = null;
        cluster.userIntent.clearProviderMasterSpecifications();
      }
    }

    if (!Objects.equals(taskParams.nodePrefix, universe.getUniverseDetails().nodePrefix)) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          String.format(
              "Cannot change node prefix (from %s to %s)",
              universe.getUniverseDetails().nodePrefix, taskParams.nodePrefix));
    }

    // Ahead of the update options check, which reports a TLS-only change as having no changes.
    checkEncryptionInTransitUnchanged(universe, taskParams);
    // The edit keeps the stored CAs, which change through the TLS toggle and cert rotation tasks.
    // The edit task saves the request's clientRootCA and rootAndClientRootCASame and gives new
    // nodes its client CA, and clients such as the CLI leave them out (an omitted
    // rootAndClientRootCASame reads as true).
    taskParams.rootCA = universeDetails.rootCA;
    taskParams.setClientRootCA(universeDetails.getRawClientRootCA());
    taskParams.rootAndClientRootCASame = universeDetails.rootAndClientRootCASame;

    for (Cluster cluster : taskParams.clusters) {
      cluster.userIntent.setManagedLoadBalancer(
          ManagedLoadBalancerUtil.getEditedSetting(
              universe.getCluster(cluster.uuid).userIntent.getManagedLoadBalancer(),
              cluster.userIntent.getManagedLoadBalancer()));
    }
    if (checkUpdateOptions) {
      Set<UniverseDefinitionTaskParams.UpdateOptions> updateOptions =
          getUpdateOptions(taskParams, UniverseConfigureTaskParams.ClusterOperationType.EDIT);
      if (!updateOptions.contains(UniverseDefinitionTaskParams.UpdateOptions.UPDATE)
          && !updateOptions.contains(UniverseDefinitionTaskParams.UpdateOptions.FULL_MOVE)) {
        throw new PlatformServiceException(
            BAD_REQUEST, "No changes that could be applied by EditUniverse");
      }
    }

    validateOciInstanceTags(taskParams);

    if (areCommunicationPortsChanged(taskParams, universe)) {
      if (isK8s) {
        throw new PlatformServiceException(
            BAD_REQUEST, "Cannot change communication ports for k8s universe");
      }
      // Only on a change, so a universe that already stores clashing ports can still be edited.
      UniverseTaskParams.CommunicationPorts.validatePorts(taskParams.communicationPorts);
    }
    boolean rfChangeEnabled = confGetter.getGlobalConf(GlobalConfKeys.enableRFChange);

    for (Cluster newCluster : taskParams.clusters) {
      // enforce user tags for cloud instances.
      validateUserTags(customer, newCluster.userIntent);
      GFlagsUtil.validateGFlagValues(newCluster.userIntent);

      Cluster curCluster = universe.getCluster(newCluster.uuid);
      checkYbdbInbuiltYbcIsK8sOnly(newCluster, curCluster.userIntent);

      if (isK8s
          && !Objects.equals(
              Util.getSingleProviderUUID(curCluster), Util.getSingleProviderUUID(newCluster))) {
        String msg =
            String.format(
                "Provider can't change during editing of the universe. "
                    + "Expected provider %s but found %s for cluster type: %s",
                Util.getSingleProviderUUID(curCluster),
                Util.getSingleProviderUUID(newCluster),
                newCluster.clusterType);
        LOG.error(msg);
        throw new PlatformServiceException(BAD_REQUEST, msg);
      }

      if (newCluster.placementInfo != null && newCluster.placementInfo.hasRankOrdering()) {
        PlacementInfoUtil.validatePriority(newCluster.placementInfo);
      }
      if (curCluster.userIntent.replicationFactor != newCluster.userIntent.replicationFactor
          && !rfChangeEnabled
          && curCluster.clusterType == ClusterType.PRIMARY) {
        throw new PlatformServiceException(BAD_REQUEST, "RF change is not available");
      }
      // Fixed at creation. Clients that predate the field send false, so keep the current value.
      newCluster.userIntent.useNodeToNodeClientCerts =
          curCluster.userIntent.useNodeToNodeClientCerts;
      UserIntent newIntent = newCluster.userIntent;
      UserIntent curIntent = curCluster.userIntent;
      Set<UUID> currentProviderUUIDs = new HashSet<>(curIntent.getAllProviderUUIDs());
      for (UUID providerUUID : newIntent.getAllProviderUUIDs()) {
        UUID newBundleUuid = newIntent.getImageBundleUUIDForProvider(providerUUID);
        // A provider added in this edit has no current bundle.
        UUID curBundleUuid =
            currentProviderUUIDs.contains(providerUUID)
                ? curIntent.getImageBundleUUIDForProvider(providerUUID)
                : null;
        if (!Objects.equals(newBundleUuid, curBundleUuid)) {
          Provider provider = Provider.getOrBadRequest(providerUUID);
          ImageBundle newBundle = ImageBundle.getOrBadRequest(provider.getUuid(), newBundleUuid);
          ImageBundleUtil.checkArchMatchesUniverse(universe, newBundle);
        }
      }
      boolean newPartitioned = !CollectionUtils.isEmpty(newCluster.getPartitions());
      boolean currentPartitioned = !CollectionUtils.isEmpty(curCluster.getPartitions());

      if (!newPartitioned && currentPartitioned) {
        throw new PlatformServiceException(BAD_REQUEST, "Cannot change geo partitions state");
      }
      if (newPartitioned) {
        if (newCluster.clusterType == ClusterType.ASYNC && newCluster.getPartitions().size() > 1) {
          throw new PlatformServiceException(
              BAD_REQUEST, "Multiple partitions for readonly cluster is not supported");
        }
        if (!currentPartitioned) {
          PlacementInfoUtil.validatePartitions(newCluster, null);
          // The default partition takes over the whole cluster's data, so its RF is the cluster
          // RF and changing it needs the same gate as a plain RF change.
          newCluster.getPartitions().stream()
              .filter(UniverseDefinitionTaskParams.PartitionInfo::isDefaultPartition)
              .findFirst()
              .ifPresent(
                  p -> {
                    if (p.getReplicationFactor() != curCluster.userIntent.replicationFactor
                        && !rfChangeEnabled
                        && curCluster.clusterType == ClusterType.PRIMARY) {
                      throw new PlatformServiceException(BAD_REQUEST, "RF change is not available");
                    }
                  });
        } else {
          PlacementInfoUtil.validatePartitions(newCluster, curCluster);
        }
      }
      // Validating the case when both old and new have partitions.
      if (newPartitioned && currentPartitioned) {
        Map<UUID, UniverseDefinitionTaskParams.PartitionInfo> currentMap =
            curCluster.getPartitions().stream().collect(Collectors.toMap(g -> g.getUuid(), g -> g));
        Map<UUID, UniverseDefinitionTaskParams.PartitionInfo> newMap =
            newCluster.getPartitions().stream().collect(Collectors.toMap(g -> g.getUuid(), g -> g));

        for (UniverseDefinitionTaskParams.PartitionInfo cur : currentMap.values()) {
          UniverseDefinitionTaskParams.PartitionInfo newPartition = newMap.get(cur.getUuid());
          if (newPartition == null) {
            if (cur.isDefaultPartition()) {
              throw new PlatformServiceException(
                  BAD_REQUEST, "Cannot delete default partition " + cur.getName());
            }
          } else if (curCluster.isGeoPartitioned()) {
            boolean autoTablespaceUpdate =
                confGetter.getGlobalConf(GlobalConfKeys.automaticTablespaceUpdate);
            if (!autoTablespaceUpdate
                && !cur.getTablespaceName().equals(newPartition.getTablespaceName())) {
              throw new PlatformServiceException(
                  BAD_REQUEST, "Cannot automatically modify partition name");
            }
            boolean tablespaceMoveWithTemporary =
                confGetter.getGlobalConf(GlobalConfKeys.tablespaceMoveWithTemporary);
            TableSpaceStructures.TableSpaceInfo newTbs =
                TableSpaceUtil.partitionToTablespace(newPartition);
            TableSpaceStructures.TableSpaceInfo oldTbs = TableSpaceUtil.partitionToTablespace(cur);
            if (!newTbs.equals(oldTbs)
                && cur.getTablespaceName().equals(newPartition.getTablespaceName())
                && !tablespaceMoveWithTemporary) {
              throw new PlatformServiceException(
                  BAD_REQUEST, "Cannot modify partition without renaming tablespace");
            }
          }
        }
      }
      Set<NodeDetails> nodeDetailsSet = taskParams.getNodesInCluster(newCluster.uuid);
      for (NodeDetails nodeDetails : nodeDetailsSet) {
        if (nodeDetails.state != NodeState.ToBeAdded
            && nodeDetails.state != NodeState.ToBeRemoved) {
          String newInstanceType = newIntent.getInstanceTypeForNode(nodeDetails);
          String curInstanceType = curIntent.getInstanceTypeForNode(nodeDetails);
          // Verifying that instance type was not changed for existing nodes.
          if (!Objects.equals(newInstanceType, curInstanceType) && !isK8s) {
            throw new PlatformServiceException(
                BAD_REQUEST,
                String.format(
                    "Cannot change instance type for existing node "
                        + "%s through EditUniverse: from %s to %s",
                    nodeDetails.nodeName, curInstanceType, newInstanceType));
          }
          DeviceInfo newDeviceInfo = newIntent.evaluateDeviceInfoForNode(nodeDetails);
          DeviceInfo curDeviceInfo = curIntent.evaluateDeviceInfoForNode(nodeDetails);

          // Verifying that device info is unchanged for existing nodes
          Map<String, Function<DeviceInfo, Object>> mappings =
              Map.of(
                  "num of volumes", d -> d.numVolumes,
                  "throughput", d -> d.throughput,
                  "diskIops", d -> d.diskIops,
                  "storage type", d -> d.storageType);
          if (!isK8s) {
            mappings = new HashMap<>(mappings);
            mappings.put("volume size", d -> d.volumeSize); // We can edit volume size for k8s.
          }
          verifyDeviceUnchanged(newDeviceInfo, curDeviceInfo, mappings, nodeDetails.nodeName);
          if (!Objects.equals(curIntent.useSystemd, newIntent.useSystemd)) {
            throw new PlatformServiceException(
                BAD_REQUEST,
                String.format(
                    "Cannot change systemd setting for existing node %s"
                        + " through EditUniverse: from %s to %s",
                    nodeDetails.nodeName, curIntent.useSystemd, newIntent.useSystemd));
          }
          if (proxyConfigChanged(newIntent, curIntent, nodeDetails)) {
            throw new PlatformServiceException(
                BAD_REQUEST,
                String.format(
                    "Cannot change proxy config for existing node %s" + " through EditUniverse",
                    nodeDetails.nodeName));
          }
          if (!Objects.equals(curIntent.isUseYbdbInbuiltYbc(), newIntent.isUseYbdbInbuiltYbc())) {
            throw new PlatformServiceException(
                BAD_REQUEST,
                String.format(
                    "Cannot change YBC's deployment setting for existing node %s"
                        + " through EditUniverse: from %s to %s",
                    nodeDetails.nodeName,
                    curIntent.isUseYbdbInbuiltYbc(),
                    newIntent.isUseYbdbInbuiltYbc()));
          }
          if (!Objects.equals(curIntent.getMultiTenancy(), newIntent.getMultiTenancy())) {
            throw new PlatformServiceException(
                BAD_REQUEST,
                String.format(
                    "Cannot change multi-tenancy config for existing node %s"
                        + " through EditUniverse: from %s to %s",
                    nodeDetails.nodeName,
                    curIntent.getMultiTenancy(),
                    newIntent.getMultiTenancy()));
          }
        }
        // New nodes too: a full move or a new AZ would otherwise apply the request's gflags
        // to the new nodes and store them, which only the gflags upgrade API may do.
        if (nodeDetails.state != NodeState.ToBeRemoved) {
          String nodeState = nodeDetails.state == NodeState.ToBeAdded ? "new" : "existing";
          Map<String, String> curMasterGFlags =
              GFlagsUtil.getGFlagsForNode(
                  nodeDetails,
                  UniverseTaskBase.ServerType.MASTER,
                  curCluster,
                  universeDetails.clusters);
          Map<String, String> curTserverGFlags =
              GFlagsUtil.getGFlagsForNode(
                  nodeDetails,
                  UniverseTaskBase.ServerType.TSERVER,
                  curCluster,
                  universeDetails.clusters);
          List<Cluster> newClusters = new ArrayList<>();
          newClusters.add(newCluster); // There is only one cluster in update taskParams.
          universe.getUniverseDetails().clusters.stream()
              .filter(c -> !c.uuid.equals(newCluster.uuid))
              .forEach(newClusters::add);
          Map<String, String> newMasterGFlags =
              GFlagsUtil.getGFlagsForNode(
                  nodeDetails, UniverseTaskBase.ServerType.MASTER, newCluster, newClusters);
          Map<String, String> newTserverGFlags =
              GFlagsUtil.getGFlagsForNode(
                  nodeDetails, UniverseTaskBase.ServerType.TSERVER, newCluster, newClusters);
          if (!Objects.equals(curMasterGFlags, newMasterGFlags)) {
            throw new PlatformServiceException(
                BAD_REQUEST,
                String.format(
                    "Cannot change master gflags for %s node %s through EditUniverse, use"
                        + " the gflags upgrade API: from %s to %s",
                    nodeState,
                    nodeDetails.nodeName,
                    redactGFlags(curMasterGFlags, curIntent),
                    redactGFlags(newMasterGFlags, curIntent)));
          }
          if (!Objects.equals(curTserverGFlags, newTserverGFlags)) {
            throw new PlatformServiceException(
                BAD_REQUEST,
                String.format(
                    "Cannot change tserver gflags for %s node %s through EditUniverse, use"
                        + " the gflags upgrade API: from %s to %s",
                    nodeState,
                    nodeDetails.nodeName,
                    redactGFlags(curTserverGFlags, curIntent),
                    redactGFlags(newTserverGFlags, curIntent)));
          }
        }
      }
      Set<NodeDetails> toBeAdded =
          nodeDetailsSet.stream()
              .filter(nD -> nD.state.equals(NodeState.ToBeAdded))
              .collect(Collectors.toSet());
      if (CollectionUtils.isNotEmpty(toBeAdded)) {
        newCluster.validateProxyConfig(newIntent, toBeAdded);
      }
    }
  }

  /**
   * TLS changes go through the TLS toggle task, which updates every cluster and the certificates
   * together. An edit applies them only to the nodes it adds or rolls; on Kubernetes it also
   * deletes the TLS Secrets that the master pods it doesn't roll still mount.
   */
  private static void checkEncryptionInTransitUnchanged(
      Universe universe, UniverseDefinitionTaskParams taskParams) {
    Set<String> changes = new LinkedHashSet<>();
    for (Cluster newCluster : taskParams.clusters) {
      UserIntent curIntent = universe.getCluster(newCluster.uuid).userIntent;
      UserIntent newIntent = newCluster.userIntent;
      addIfChanged(
          changes,
          "enableNodeToNodeEncrypt",
          curIntent.enableNodeToNodeEncrypt,
          newIntent.enableNodeToNodeEncrypt);
      addIfChanged(
          changes,
          "enableClientToNodeEncrypt",
          curIntent.enableClientToNodeEncrypt,
          newIntent.enableClientToNodeEncrypt);
    }
    if (!changes.isEmpty()) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          String.format(
              "Cannot change encryption in transit through EditUniverse (%s). Use the TLS toggle"
                  + " (upgrade/tls) API instead.",
              String.join(", ", changes)));
    }
  }

  private static void addIfChanged(
      Set<String> changes, String field, Object current, Object requested) {
    if (!Objects.equals(current, requested)) {
      changes.add(String.format("%s from %s to %s", field, current, requested));
    }
  }

  private Map<String, String> redactGFlags(Map<String, String> gflags, UserIntent userIntent) {
    return RedactingService.redactGFlags(gflags, userIntent.ybSoftwareVersion, gFlagsValidation);
  }

  private void verifyDeviceUnchanged(
      DeviceInfo newDeviceInfo,
      DeviceInfo curDeviceInfo,
      Map<String, Function<DeviceInfo, Object>> mappings,
      String nodeName) {
    mappings.forEach(
        (key, func) -> {
          Object curVal = func.apply(curDeviceInfo);
          Object newVal = func.apply(newDeviceInfo);
          if (!Objects.equals(curVal, newVal)) {
            throw new PlatformServiceException(
                BAD_REQUEST,
                String.format(
                    "Cannot change %s for existing node %s through EditUniverse: from %s to %s",
                    key, nodeName, curVal, newVal));
          }
        });
  }

  @VisibleForTesting
  void maybeSetNewInstallGflags(Customer customer, Universe universe, Cluster primaryCluster) {

    Map<String, String> newInstallMasterGflags = new HashMap<>();
    Map<String, String> newInstallTserverGflags = new HashMap<>();

    if (primaryCluster != null
        && !primaryCluster.userIntent.getAllCloudTypes().contains(Common.CloudType.kubernetes)
        && !primaryCluster.userIntent.dedicatedNodes
        && !runtimeConfigFactory.forCustomer(customer).getBoolean("yb.cloud.enabled")
        && Util.compareYBVersions(
                primaryCluster.userIntent.ybSoftwareVersion, "2024.2.0.0", "2.25.0.0", true)
            >= 0) {
      newInstallMasterGflags.putAll(
          Map.of(
              "enforce_tablet_replica_limits",
              "true",
              "split_respects_tablet_replica_limits",
              "true"));
      if (primaryCluster.userIntent.enableYSQL) {
        Map<String, String> memGflags = Map.of("use_memory_defaults_optimized_for_ysql", "true");
        newInstallTserverGflags.putAll(memGflags);
        newInstallMasterGflags.putAll(memGflags);
      }
    }

    // Add new flags for versions >= 2.29.0.0 or 2025.2.0.0
    if (primaryCluster != null
        && Util.compareYBVersions(
                primaryCluster.userIntent.ybSoftwareVersion, "2025.2.0.0", "2.29.0.0", true)
            >= 0
        && primaryCluster.userIntent.enableYSQL) {
      Map<String, String> newFlags =
          Map.of(
              "yb_enable_read_committed_isolation", "true",
              "ysql_pg_conf_csv", "yb_enable_cbo=on");
      newInstallTserverGflags.putAll(newFlags);
      newInstallMasterGflags.putAll(newFlags);
    }

    SpecificGFlags.PerProcessFlags newInstallGFlags = new SpecificGFlags.PerProcessFlags();
    if (!newInstallTserverGflags.isEmpty()) {
      newInstallGFlags.value.put(ServerType.TSERVER, newInstallTserverGflags);
    }
    if (!newInstallMasterGflags.isEmpty()) {
      newInstallGFlags.value.put(ServerType.MASTER, newInstallMasterGflags);
    }
    LOG.info(
        "Setting new install gflags to {} on universe {}",
        newInstallGFlags.value,
        universe.getName());
    universe.setNewInstallGFlags(newInstallGFlags);
    if (primaryCluster != null && Util.isKubernetesBased(primaryCluster)) {
      universe.updateConfig(Map.of(Universe.K8S_APPLY_NEW_INSTALL_GFLAGS, Boolean.toString(true)));
    }
  }

  // This method enforces the user tags provided in runtime config.
  // This ensures that universe creation fails when enforced tags are not provided.
  private void validateUserTags(
      Customer customer, UniverseDefinitionTaskParams.UserIntent userIntent) {
    boolean enforceUserTags =
        confGetter.getConfForScope(customer, CustomerConfKeys.enforceUserTags);
    if (!enforceUserTags) {
      return;
    }
    for (UUID providerUUID : userIntent.getAllProviderUUIDs()) {
      Provider provider = Provider.getOrBadRequest(providerUUID);
      if (!provider.getCloudCode().enforceInstanceTags()) {
        continue;
      }
      Map<String, String> instanceTags = userIntent.getInstanceTagsForProvider(providerUUID);
      SetMultimap<String, String> tagToValues =
          confGetter.getConfForScope(customer, CustomerConfKeys.enforcedUserTagsMap);
      for (String userTag : tagToValues.keySet()) {
        if (!instanceTags.containsKey(userTag))
          throw new PlatformServiceException(
              BAD_REQUEST,
              String.format(
                  "%s user tags required.", StringUtils.join(tagToValues.keySet(), ", ")));
        Set<String> acceptedValuesSet = tagToValues.get(userTag);

        // "*" in the accepted values set should allow any value
        if (!acceptedValuesSet.contains("*")
            && !acceptedValuesSet.contains(instanceTags.get(userTag)))
          throw new PlatformServiceException(
              BAD_REQUEST,
              String.format(
                  "Invalid value for %s (accepted values: %s)",
                  userTag, StringUtils.join(acceptedValuesSet, ", ")));
      }
    }
  }

  private void validateTmpDirGflagConsistency(UniverseDefinitionTaskParams taskParams) {
    for (Cluster cluster : taskParams.clusters) {
      if (!cluster.userIntent.getAllCloudTypes().contains(Common.CloudType.onprem)) {
        continue;
      }
      for (UUID providerUuid : cluster.userIntent.getAllProviderUUIDs()) {
        Provider provider = Provider.getOrBadRequest(providerUuid);
        if (!provider.getCloudCode().equals(Common.CloudType.onprem)) {
          continue;
        }
        if (confGetter.getConfForScope(
            provider, ProviderConfKeys.skipTmpDirGflagConsistencyCheck)) {
          continue;
        }
        String tmpDirErrMsg =
            GFlagsUtil.checkTmpDirGflagConsistency(
                confGetter, provider, cluster, taskParams.clusters);
        if (tmpDirErrMsg != null) {
          throw new PlatformServiceException(BAD_REQUEST, tmpDirErrMsg);
        }
      }
    }
  }

  private void validateOciInstanceTags(UniverseDefinitionTaskParams taskParams) {
    OCICloudUtil.validateInstanceTags(taskParams.clusters);
  }

  private UUID getClusterUuid(ImportUniverseTaskParams taskParams) {
    String masterAddrs = String.join(",", taskParams.masterAddrs);
    String certificate = null;
    if (taskParams.certUuid != null) {
      certificate = CertificateInfo.get(taskParams.certUuid).getCertificate();
    }
    try (YBClientApi client = ybService.getClient(masterAddrs, certificate)) {
      return UUID.fromString(client.getMasterClusterConfig().getConfig().getClusterUuid());
    } catch (Exception e) {
      throw new RuntimeException(e);
    }
  }
}
