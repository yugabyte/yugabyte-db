// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common;

import static com.yugabyte.yw.common.PlacementInfoUtil.isMultiAZ;

import com.fasterxml.jackson.databind.ObjectMapper;
import com.google.common.collect.HashMultimap;
import com.google.common.collect.ImmutableMap;
import com.google.common.collect.Multimap;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.commissioner.tasks.KubernetesTaskBase.KubernetesPlacement;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.commissioner.tasks.subtasks.ConfigureNodeExporterTls;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.helm.HelmUtils;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.AZOverrides;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ClusterType;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.PerProcessDetails;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntentOverrides;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.CloudInfoInterface;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.PlacementInfo.PlacementAZ;
import com.yugabyte.yw.models.helpers.PlacementInfo.PlacementCloud;
import com.yugabyte.yw.models.helpers.PlacementInfo.PlacementRegion;
import com.yugabyte.yw.models.helpers.provider.KubernetesInfo;
import io.fabric8.kubernetes.api.model.Config;
import io.fabric8.kubernetes.api.model.Context;
import io.fabric8.kubernetes.api.model.Node;
import io.fabric8.kubernetes.api.model.Quantity;
import io.fabric8.kubernetes.client.internal.KubeConfigUtils;
import java.io.File;
import java.io.IOException;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collection;
import java.util.Collections;
import java.util.Comparator;
import java.util.EnumSet;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Map.Entry;
import java.util.Objects;
import java.util.Optional;
import java.util.Set;
import java.util.UUID;
import java.util.function.BiConsumer;
import java.util.function.Consumer;
import java.util.function.Function;
import java.util.stream.Collectors;
import javax.annotation.Nullable;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.collections4.CollectionUtils;
import org.apache.commons.collections4.MapUtils;
import org.apache.commons.lang3.ObjectUtils;
import org.apache.commons.lang3.StringUtils;
import org.yaml.snakeyaml.Yaml;
import play.libs.Json;

@Slf4j
public class KubernetesUtil {

  public static String MIN_VERSION_NON_RESTART_GFLAGS_UPGRADE_SUPPORT_PREVIEW = "2.23.0.0-b539";
  public static String MIN_VERSION_NON_RESTART_GFLAGS_UPGRADE_SUPPORT_STABLE = "2024.2.0.0-b1";
  public static String MIN_VERSION_NAMESPACED_SERVICE_SUPPORT_PREVIEW = "2.23.1.0-b168";
  public static String MIN_VERSION_NAMESPACED_SERVICE_SUPPORT_STABLE = "2024.2.0.0-b1";
  public static String MIN_VERSION_CUSTOM_ISSUER_SUPPORT_PREVIEW = "2.25.1.0-b109";
  public static String MIN_VERSION_CUSTOM_ISSUER_SUPPORT_STABLE = "2024.2.2.0-b1";
  public static String MIN_VERSION_OTEL_SUPPORT_STABLE = "2025.1.0.0-b0";
  public static String MIN_VERSION_OTEL_SUPPORT_PREVIEW = "2.25.1.0-b133";
  public static String MIN_VERSION_YBDB_INBUILT_YBC_SUPPORT_PREVIEW = "2.27.0.0-b999";
  public static String MIN_VERSION_YBDB_INBUILT_YBC_SUPPORT_STABLE = "2025.2.0.0-b1";
  public static String MIN_VERSION_CERT_MANAGER_CERT_ROTATE_PREVIEW = "2.29.0.0-b386";
  public static String MIN_VERSION_CERT_MANAGER_CERT_ROTATE_STABLE = "2026.1.0.0-b1";
  public static String MIN_VERSION_FULL_MOVE_SUPPORT_PREVIEW = "2.29.0.0-b603";
  public static String MIN_VERSION_FULL_MOVE_SUPPORT_STABLE = "2026.1.0.0-b0";

  // The first charts whose old-style Services select on the app label alone (PLAT-22174), which
  // the naming-style migration relies on while both releases share a namespace.
  public static String MIN_VERSION_NAMING_STYLE_MIGRATION_PREVIEW = "2.31.0.0-b387";
  public static String MIN_VERSION_NAMING_STYLE_MIGRATION_STABLE = "2026.2.2.0-b0";
  public static String MIN_VERSION_NON_ROOT_DB_PREVIEW = "2.31.0.0-b0";
  public static String MIN_VERSION_NON_ROOT_DB_STABLE = "2026.1.2.0-b0";
  public static String MIN_VERSION_NODE_EXPORTER_SIDECAR_PREVIEW = "2.33.0.0-b58";
  public static String MIN_VERSION_NODE_EXPORTER_SIDECAR_STABLE = "2026.2.0.0-b15";
  // The first charts to mount the collector's Secret as files, which the Aeon pipeline reads its
  // ingest key from.
  public static String MIN_VERSION_OTEL_SECRET_FILES_PREVIEW = "2.33.0.0-b9999";
  public static String MIN_VERSION_OTEL_SECRET_FILES_STABLE = "2026.2.1.0-b9999";

  public static boolean isNonRestartGflagsUpgradeSupported(String universeSoftwareVersion) {
    return Util.compareYBVersions(
            universeSoftwareVersion,
            MIN_VERSION_NON_RESTART_GFLAGS_UPGRADE_SUPPORT_STABLE,
            MIN_VERSION_NON_RESTART_GFLAGS_UPGRADE_SUPPORT_PREVIEW,
            true)
        >= 0;
  }

  /** Whether the pods of this K8s universe, at its recorded DB version, get the sidecar. */
  public static boolean isNodeExporterSidecarEnabled(
      Universe universe, RuntimeConfGetter confGetter) {
    return Util.isKubernetesBasedUniverse(universe)
        && isNodeExporterSidecarEnabled(
            universe.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion,
            universe,
            confGetter);
  }

  public static boolean isNodeExporterSidecarEnabled(
      @Nullable String universeSoftwareVersion, Universe universe, RuntimeConfGetter confGetter) {
    return universeSoftwareVersion != null
        && confGetter.getConfForScope(universe, UniverseConfKeys.k8sNodeExporterEnabled)
        && Util.compareYBVersions(
                universeSoftwareVersion,
                MIN_VERSION_NODE_EXPORTER_SIDECAR_STABLE,
                MIN_VERSION_NODE_EXPORTER_SIDECAR_PREVIEW,
                true)
            >= 0;
  }

  /** Whether the chart for this DB version mounts the collector's Secret as files. */
  public static boolean isOtelSecretFilesSupported(@Nullable String universeSoftwareVersion) {
    return universeSoftwareVersion != null
        && Util.compareYBVersions(
                universeSoftwareVersion,
                MIN_VERSION_OTEL_SECRET_FILES_STABLE,
                MIN_VERSION_OTEL_SECRET_FILES_PREVIEW,
                true)
            >= 0;
  }

  /** Whether YBA renders the node_exporter sidecar with TLS for a pod running this DB version. */
  public static boolean isNodeExporterSidecarTlsEnabled(
      @Nullable String universeSoftwareVersion, Universe universe, RuntimeConfGetter confGetter) {
    return isNodeExporterSidecarEnabled(universeSoftwareVersion, universe, confGetter)
        && universe.getUniverseDetails().getPrimaryCluster().userIntent.enableNodeToNodeEncrypt
        && ConfigureNodeExporterTls.isNodeExporterTlsAllowed(
            confGetter, Customer.get(universe.getCustomerId()), universe);
  }

  public static boolean isNamespacedServiceSupported(String universeSoftwareVersion) {
    return Util.compareYBVersions(
            universeSoftwareVersion,
            MIN_VERSION_NAMESPACED_SERVICE_SUPPORT_STABLE,
            MIN_VERSION_NAMESPACED_SERVICE_SUPPORT_PREVIEW,
            true)
        >= 0;
  }

  public static boolean isCustomIssuerSupported(String universeSoftwareVersion) {
    return Util.compareYBVersions(
            universeSoftwareVersion,
            MIN_VERSION_CUSTOM_ISSUER_SUPPORT_STABLE,
            MIN_VERSION_CUSTOM_ISSUER_SUPPORT_PREVIEW,
            true)
        >= 0;
  }

  public static boolean isExporterSupported(String universeSoftwareVersion) {
    return Util.compareYBVersions(
            universeSoftwareVersion,
            MIN_VERSION_OTEL_SUPPORT_STABLE,
            MIN_VERSION_OTEL_SUPPORT_PREVIEW,
            true)
        >= 0;
  }

  public static boolean isUseYbdbInbuiltYbcSupported(String universeSoftwareVersion) {
    return Util.compareYBVersions(
            universeSoftwareVersion,
            MIN_VERSION_YBDB_INBUILT_YBC_SUPPORT_STABLE,
            MIN_VERSION_YBDB_INBUILT_YBC_SUPPORT_PREVIEW,
            true)
        >= 0;
  }

  public static boolean isCertManagerCertRotateSupported(String universeSoftwareVersion) {
    return Util.compareYBVersions(
            universeSoftwareVersion,
            MIN_VERSION_CERT_MANAGER_CERT_ROTATE_STABLE,
            MIN_VERSION_CERT_MANAGER_CERT_ROTATE_PREVIEW,
            true)
        >= 0;
  }

  public static boolean isFullMoveSupported(String universeSoftwareVersion) {
    return Util.compareYBVersions(
            universeSoftwareVersion,
            MIN_VERSION_FULL_MOVE_SUPPORT_STABLE,
            MIN_VERSION_FULL_MOVE_SUPPORT_PREVIEW,
            true)
        >= 0;
  }

  public static boolean isNamingStyleMigrationSupported(String universeSoftwareVersion) {
    return Util.compareYBVersions(
            universeSoftwareVersion,
            MIN_VERSION_NAMING_STYLE_MIGRATION_STABLE,
            MIN_VERSION_NAMING_STYLE_MIGRATION_PREVIEW,
            true)
        >= 0;
  }

  public static boolean isNonRootDbByDefault(String universeSoftwareVersion) {
    return Util.compareYBVersions(
            universeSoftwareVersion,
            MIN_VERSION_NON_ROOT_DB_STABLE,
            MIN_VERSION_NON_ROOT_DB_PREVIEW,
            true)
        >= 0;
  }

  /** The UID the DB containers will actually run as, derived from a set of Helm values. */
  @Nullable
  public static Integer getEffectiveDbRunAsUser(Map<String, Object> helmValues) {
    if (MapUtils.isEmpty(helmValues)) {
      return null;
    }
    if (isSecurityContextEnabled(helmValues, "containerSecurityContext")) {
      return getRunAsUser(helmValues, "containerSecurityContext");
    }
    boolean isOcp = getNestedBoolean(helmValues, "ocpCompatibility", "enabled");
    if (isOcp) {
      return null;
    }
    if (isSecurityContextEnabled(helmValues, "podSecurityContext")) {
      return getRunAsUser(helmValues, "podSecurityContext");
    }
    // No securityContext rendered: the containers run as the image's USER, which is root for the
    // standard images. UBI images default to 10001, but YBA always enables podSecurityContext for
    // those, so they are handled above.
    return 0;
  }

  private static boolean isSecurityContextEnabled(Map<String, Object> values, String key) {
    return getNestedBoolean(values, key, "enabled");
  }

  @Nullable
  private static int getRunAsUser(Map<String, Object> values, String key) {
    Object runAsUser = getNested(values, key, "runAsUser");
    if (runAsUser instanceof Number) {
      return ((Number) runAsUser).intValue();
    }
    if (runAsUser instanceof String && StringUtils.isNumeric((String) runAsUser)) {
      return Integer.parseInt((String) runAsUser);
    }
    throw new IllegalStateException(
        String.format(
            "%s is enabled but %s.runAsUser is not a usable value in the helm values: %s (%s)",
            key,
            key,
            runAsUser,
            runAsUser == null ? "absent" : runAsUser.getClass().getSimpleName()));
  }

  private static boolean getNestedBoolean(Map<String, Object> values, String key, String subKey) {
    Object value = getNested(values, key, subKey);
    if (value == null) {
      return false;
    }
    if (value instanceof Boolean) {
      return (Boolean) value;
    }
    throw new IllegalStateException(
        String.format(
            "Expected %s.%s to be a boolean in the helm values, got %s (%s)",
            key, subKey, value, value.getClass().getSimpleName()));
  }

  @Nullable
  @SuppressWarnings("unchecked")
  private static Object getNested(Map<String, Object> values, String key, String subKey) {
    Object nested = values.get(key);
    return nested instanceof Map ? ((Map<String, Object>) nested).get(subKey) : null;
  }

  /**
   * Whether a set of Helm values gives the tserver a readiness probe, decided as the chart's
   * template does: tserver.customReadinessProbe when set, else tserver.readinessProbe.enabled, each
   * true the way a Helm "if" sees it. A chart that predates the probe renders none, so this can say
   * true for a probe that never appears, but never false for one that does.
   */
  public static boolean isTserverReadinessProbeEnabled(Map<String, Object> helmValues) {
    return isHelmTrue(getNested(helmValues, "tserver", "customReadinessProbe"))
        || isHelmTrue(getNested(getNestedMap(helmValues, "tserver"), "readinessProbe", "enabled"));
  }

  // Go template truth: false, 0, nil and empty strings, maps and lists are false.
  private static boolean isHelmTrue(@Nullable Object value) {
    if (value == null) {
      return false;
    }
    if (value instanceof Boolean) {
      return (Boolean) value;
    }
    if (value instanceof Number) {
      return ((Number) value).doubleValue() != 0;
    }
    if (value instanceof CharSequence) {
      return ((CharSequence) value).length() > 0;
    }
    if (value instanceof Map) {
      return !((Map<?, ?>) value).isEmpty();
    }
    if (value instanceof Collection) {
      return !((Collection<?>) value).isEmpty();
    }
    return true;
  }

  @SuppressWarnings("unchecked")
  private static Map<String, Object> getNestedMap(Map<String, Object> values, String key) {
    Object nested = values.get(key);
    return nested instanceof Map ? (Map<String, Object>) nested : Map.of();
  }

  // ToDo: Old k8s provider needs to be fixed, so that we can get
  // rid of the old merging logic, & start treating them same as the
  // new providers.
  // https://yugabyte.atlassian.net/browse/PLAT-8492?focusedCommentId=64822

  // Get the zones with the kubeconfig for that zone.
  public static Map<UUID, Map<String, String>> getConfigPerAZ(PlacementInfo pi) {
    Map<UUID, Map<String, String>> azToConfig = new HashMap<>();
    for (PlacementCloud pc : pi.cloudList) {
      Provider provider = Provider.getOrBadRequest(pc.uuid);
      KubernetesInfo k8sInfo = CloudInfoInterface.get(provider);
      if (k8sInfo.isLegacyK8sProvider()) {
        // Merging for the legacy provider.
        Map<UUID, Map<String, String>> legacyProviderAzToConfig =
            getLegacyProviderAzToConfig(pc, provider);
        azToConfig.putAll(legacyProviderAzToConfig);
      } else {
        Map<UUID, Map<String, String>> newProviderAzToConfig =
            getNewProviderAzToConfig(pc, provider);
        azToConfig.putAll(newProviderAzToConfig);
      }
    }

    return azToConfig;
  }

  /**
   * Every zone of the provider with its config merged as getConfigPerAZ merges it for the tasks.
   * Zones with no kubeconfig at any level are left out, since no pods can be deployed to them.
   * Zones keep the provider's region and zone order.
   */
  public static Map<UUID, Map<String, String>> getConfigPerProviderZone(Provider provider) {
    Map<UUID, Map<String, String>> azToConfig = new LinkedHashMap<>();
    boolean providerHasKubeConfig =
        CloudInfoInterface.fetchEnvVars(provider).containsKey("KUBECONFIG");
    for (Region region : Region.getByProvider(provider.getUuid())) {
      boolean regionHasKubeConfig =
          providerHasKubeConfig
              || CloudInfoInterface.fetchEnvVars(region).containsKey("KUBECONFIG");
      for (AvailabilityZone az : AvailabilityZone.getAZsForRegion(region.getUuid())) {
        if (!regionHasKubeConfig
            && !CloudInfoInterface.fetchEnvVars(az).containsKey("KUBECONFIG")) {
          continue;
        }
        PlacementInfo pi = new PlacementInfo();
        PlacementInfoUtil.addPlacementZone(az.getUuid(), pi);
        azToConfig.putAll(getConfigPerAZ(pi));
      }
    }
    return azToConfig;
  }

  /*
   * Legacy k8s providers created before YBA version 2.18.0
   * For these providers we assume, the configs present at the level
   * as that of `KUBECONFIG` will be the complete config set to look at.
   *
   * Legacy providers will be identified via property `legacyK8sProvider` that
   * will be introduced as part of V231 migration for k8s providers.
   */
  public static Map<UUID, Map<String, String>> getLegacyProviderAzToConfig(
      PlacementCloud pc, Provider provider) {
    Map<UUID, Map<String, String>> azToConfig = new HashMap<>();
    Map<String, String> cloudConfig = CloudInfoInterface.fetchEnvVars(provider);
    for (PlacementRegion pr : pc.regionList) {
      Region region = Region.getOrBadRequest(pr.uuid);
      Map<String, String> regionConfig = CloudInfoInterface.fetchEnvVars(region);
      for (PlacementAZ pa : pr.azList) {
        AvailabilityZone az = AvailabilityZone.getOrBadRequest(pa.uuid);
        Map<String, String> zoneConfig = CloudInfoInterface.fetchEnvVars(az);
        if (cloudConfig.containsKey("KUBECONFIG")) {
          azToConfig.put(pa.uuid, cloudConfig);
        } else if (regionConfig.containsKey("KUBECONFIG")) {
          azToConfig.put(pa.uuid, regionConfig);
        } else if (zoneConfig.containsKey("KUBECONFIG")) {
          azToConfig.put(pa.uuid, zoneConfig);
        } else {
          throw new RuntimeException("No config found at any level");
        }
      }
    }

    return azToConfig;
  }

  /*
   * New k8s providers created starting YBA version 2.18.0
   * For these providers we will merge the configs(returning a combined config map)
   * giving preferences to the properties that are present at the lowest level.
   * Preference Order: Zone > Region > Provider Configs.
   *
   * New providers will be identified via property `legacyK8sProvider` that
   * be false for these.
   */
  public static Map<UUID, Map<String, String>> getNewProviderAzToConfig(
      PlacementCloud pc, Provider provider) {
    Map<UUID, Map<String, String>> azToConfig = new HashMap<>();
    for (PlacementRegion pr : pc.regionList) {
      Region region = Region.getOrBadRequest(pr.uuid);
      for (PlacementAZ pa : pr.azList) {
        AvailabilityZone az = AvailabilityZone.getOrBadRequest(pa.uuid);
        Map<String, String> cloudConfig = CloudInfoInterface.fetchEnvVars(provider);
        Map<String, String> regionConfig = CloudInfoInterface.fetchEnvVars(region);
        cloudConfig.putAll(regionConfig);
        Map<String, String> zoneConfig = CloudInfoInterface.fetchEnvVars(az);
        cloudConfig.putAll(zoneConfig);
        if (cloudConfig.containsKey("KUBECONFIG")) {
          azToConfig.put(pa.uuid, cloudConfig);
        } else {
          throw new RuntimeException("No config found at any level");
        }
      }
    }

    return azToConfig;
  }

  /**
   * For a k8s, finds all associated kubeconfig file paths related to each availability zone.
   *
   * @param provider
   * @return a map where the key is the az uuid and value is kubeConfig path.
   */
  public static Map<UUID, String> getKubeConfigPerAZ(Provider provider) {
    Map<UUID, String> azToKubeConfig = new HashMap<>();
    String providerKubeConfig = null;
    String regionKubeConfig = null;
    String azKubeConfig = null;

    if (provider.getCloudCode().equals(Common.CloudType.kubernetes)) {
      providerKubeConfig =
          CloudInfoInterface.fetchEnvVars(provider).getOrDefault("KUBECONFIG", null);
      List<Region> regions = Region.getByProvider(provider.getUuid());
      for (Region region : regions) {
        regionKubeConfig = CloudInfoInterface.fetchEnvVars(region).getOrDefault("KUBECONFIG", null);
        List<AvailabilityZone> zones = AvailabilityZone.getAZsForRegion(region.getUuid());
        for (AvailabilityZone zone : zones) {
          azKubeConfig = CloudInfoInterface.fetchEnvVars(zone).getOrDefault("KUBECONFIG", null);
          // Zone Level Config must have the highest priority.
          String kubeConfig =
              ObjectUtils.firstNonNull(azKubeConfig, regionKubeConfig, providerKubeConfig);
          if (kubeConfig != null) {
            azToKubeConfig.put(zone.getUuid(), kubeConfig);
          } else {
            throw new RuntimeException("No config found at any level");
          }
        }
      }
    }
    return azToKubeConfig;
  }

  // Get config values with fallback
  public static String getK8sPropertyFromConfigOrDefault(
      Map<String, String> config,
      Map<String, String> regionConfig,
      Map<String, String> azConfig,
      String property,
      String defaultValue) {
    String value = azConfig != null ? azConfig.get(property) : null;
    if (value != null) {
      return value;
    }

    value = regionConfig != null ? regionConfig.get(property) : null;
    if (value != null) {
      return value;
    }

    value = config != null ? config.get(property) : null;
    if (value != null) {
      return value;
    }

    return defaultValue;
  }

  private static String getClusterNameFromConfig(Map<String, String> config) {
    String clusterName = "";
    if (MapUtils.isEmpty(config) || !config.containsKey("KUBECONFIG")) {
      return clusterName;
    }
    String kubeConfigPath = config.get("KUBECONFIG");
    if (StringUtils.isNotBlank(kubeConfigPath)) {
      try {
        File kubeConfigFile = new File(kubeConfigPath);
        if (kubeConfigFile.exists()) {
          Config kubeConfig = KubeConfigUtils.parseConfig(kubeConfigFile);
          Context context = KubeConfigUtils.getCurrentContext(kubeConfig).getContext();
          String cluster = context.getCluster();
          if (StringUtils.isNotBlank(cluster)) {
            clusterName = cluster;
          }
        }
      } catch (Exception e) {
        log.warn("Cannot find cluster name in Kubeconfig, ignoring");
      }
    } else {
      log.debug("Ignoring auto-provider case");
    }
    return clusterName;
  }

  // This function decides the value of isMultiAZ based on the value
  // of azName. In case of single AZ providers, the azName is passed
  // as null.
  public static String getKubernetesNamespace(
      String nodePrefix,
      String azName,
      Map<String, String> azConfig,
      boolean newNamingStyle,
      boolean isReadOnlyCluster) {
    boolean isMultiAZ = (azName != null);
    return getKubernetesNamespace(
        isMultiAZ, nodePrefix, azName, azConfig, newNamingStyle, isReadOnlyCluster);
  }

  public static String getKubernetesNamespace(
      boolean isMultiAZ,
      String nodePrefix,
      String azName,
      Map<String, String> azConfig,
      boolean newNamingStyle,
      boolean isReadOnlyCluster) {
    return getKubernetesNamespace(
        isMultiAZ,
        nodePrefix,
        azName,
        azConfig,
        newNamingStyle,
        isReadOnlyCluster,
        false /* addKubeClusterPrefix */);
  }

  /**
   * Whether the old-style and the new-style release of an AZ go into the same namespace: with
   * KUBENAMESPACE, or for the primary cluster on a single-AZ provider (azName null), where the old
   * style's namespace has no suffix either.
   */
  public static boolean namingStylesShareNamespace(
      String nodePrefix, String azName, Map<String, String> azConfig, boolean isReadOnlyCluster) {
    return getKubernetesNamespace(nodePrefix, azName, azConfig, false, isReadOnlyCluster)
        .equals(getKubernetesNamespace(nodePrefix, azName, azConfig, true, isReadOnlyCluster));
  }

  /**
   * This function returns the namespace for the given AZ. If the AZ config has KUBENAMESPACE
   * defined, then it is used directly. Otherwise, the namespace is constructed with nodePrefix &
   * azName params. In case of newNamingStyle, the nodePrefix is used as it is.
   */
  public static String getKubernetesNamespace(
      boolean isMultiAZ,
      String nodePrefix,
      String azName,
      Map<String, String> azConfig,
      boolean newNamingStyle,
      boolean isReadOnlyCluster,
      boolean addKubeClusterPrefix) {
    String namespace = azConfig != null ? azConfig.get("KUBENAMESPACE") : "";
    if (StringUtils.isBlank(namespace)) {
      int suffixLen = isMultiAZ ? azName.length() + 1 : 0;
      // Avoid using "-readcluster" so user has more room for
      // specifying the name.
      String readClusterSuffix = "-rr";
      if (isReadOnlyCluster) {
        suffixLen += readClusterSuffix.length();
      }
      // We don't have any suffix in case of new naming.
      suffixLen = newNamingStyle ? 0 : suffixLen;
      namespace = Util.sanitizeKubernetesNamespace(nodePrefix, suffixLen);
      if (!newNamingStyle) {
        if (isReadOnlyCluster) {
          namespace = String.format("%s%s", namespace, readClusterSuffix);
        }
        if (isMultiAZ) {
          namespace = String.format("%s-%s", namespace, azName);
        }
      }
    }
    if (addKubeClusterPrefix) {
      String clusterName = getClusterNameFromConfig(azConfig);
      namespace = String.format("%s::%s", clusterName, namespace);
    }
    return namespace;
  }

  public static String getNamespaceFromClusterNamespaceKey(String clusterNamespace) {
    if (clusterNamespace.contains("::")) {
      String[] splitString = clusterNamespace.split("::");
      return splitString[1];
    }
    return clusterNamespace;
  }

  /**
   * This method always assumes that old Helm naming style is being used.
   *
   * @deprecated Use {@link #getKubernetesConfigPerPod()} instead as it works for both new and old
   *     Helm naming styles. Read the docstrig of {@link #getKubernetesConfigPerPod()} to understand
   *     more about this deprecation.
   */
  @Deprecated
  public static Map<String, String> getConfigPerNamespace(
      PlacementInfo pi, String nodePrefix, Provider provider, boolean isReadOnlyCluster) {
    Map<String, String> namespaceToConfig = new HashMap<>();
    Map<UUID, Map<String, String>> azToConfig = getConfigPerAZ(pi);
    boolean isMultiAZ = isMultiAZ(provider);
    for (Map.Entry<UUID, Map<String, String>> entry : azToConfig.entrySet()) {
      String kubeconfig = entry.getValue().get("KUBECONFIG");
      if (kubeconfig == null) {
        throw new NullPointerException("Couldn't find a kubeconfig");
      }

      String azName = AvailabilityZone.get(entry.getKey()).getCode();
      String namespace =
          getKubernetesNamespace(
              isMultiAZ, nodePrefix, azName, entry.getValue(), false, isReadOnlyCluster);
      namespaceToConfig.put(namespace, kubeconfig);
      if (!isMultiAZ) {
        break;
      }
    }

    return namespaceToConfig;
  }

  // Returns the cpu core count give instance type.
  public static double getCoreCountFromInstanceType(InstanceType instanceType, boolean isMaster) {
    if (!isMaster) {
      return instanceType.getNumCores();
    }
    double cpu = 2.0; // default value from chart.
    String instanceTypeCode = instanceType.getInstanceTypeCode();
    if (instanceTypeCode.equals("dev")) {
      cpu = 0.5;
    } else if (instanceTypeCode.equals("cloud")) {
      cpu = 0.3;
    }

    return cpu;
  }

  /**
   * Returns a map of pod private_ip to configuration for all pods in the nodeDetailsSet. The
   * configuration is a map with keys "podName", "namespace", and "KUBECONFIG". This method is
   * useful for both new and old naming styles, as we are not using namespace as key.
   *
   * <p>In new naming style, all the AZ deployments are in the same namespace. These AZs can be in
   * different Kubernetes clusters, and will have same namespace name across all of them. This
   * requires different kubeconfig per cluster/pod to access them.
   */
  public static Map<String, Map<String, String>> getKubernetesConfigPerPod(
      PlacementInfo pi, Set<NodeDetails> nodeDetailsSet) {
    Map<String, Map<String, String>> podToConfig = new HashMap<>();
    Map<UUID, String> azToKubeconfig = new HashMap<>();
    Map<UUID, Map<String, String>> azToConfig = getConfigPerAZ(pi);
    for (Map.Entry<UUID, Map<String, String>> entry : azToConfig.entrySet()) {
      String kubeconfig = entry.getValue().get("KUBECONFIG");
      if (kubeconfig == null) {
        throw new NullPointerException("Couldn't find a kubeconfig for AZ " + entry.getKey());
      }
      azToKubeconfig.put(entry.getKey(), kubeconfig);
    }

    for (NodeDetails nd : nodeDetailsSet) {
      String kubeconfig = azToKubeconfig.get(nd.azUuid);
      if (kubeconfig == null) {
        // Ignore such a node because its corresponding AZ is removed from the PlacementInfo and the
        // node will be removed too.
        continue;
      }
      podToConfig.put(
          nd.cloudInfo.private_ip,
          ImmutableMap.of(
              "podName",
              nd.getK8sPodName(),
              "namespace",
              nd.getK8sNamespace(),
              "KUBECONFIG",
              kubeconfig));
    }
    return podToConfig;
  }

  public static Map<String, Map<String, String>> getKubernetesConfigPerPodName(
      PlacementInfo pi, Set<NodeDetails> nodeDetailsSet) {
    Map<String, Map<String, String>> podToConfig = new HashMap<>();
    Map<UUID, String> azToKubeconfig = new HashMap<>();
    Map<UUID, Map<String, String>> azToConfig = getConfigPerAZ(pi);
    for (Map.Entry<UUID, Map<String, String>> entry : azToConfig.entrySet()) {
      String kubeconfig = entry.getValue().get("KUBECONFIG");
      if (kubeconfig == null) {
        throw new NullPointerException("Couldn't find a kubeconfig for AZ " + entry.getKey());
      }
      azToKubeconfig.put(entry.getKey(), kubeconfig);
    }

    for (NodeDetails nd : nodeDetailsSet) {
      String kubeconfig = azToKubeconfig.get(nd.azUuid);
      if (kubeconfig == null) {
        // Ignore such a node because its corresponding AZ is removed from the PlacementInfo and the
        // node will be removed too.
        continue;
      }
      podToConfig.put(nd.nodeName, ImmutableMap.of("KUBECONFIG", kubeconfig));
    }
    return podToConfig;
  }

  public static Map<String, String> getKubernetesConfigPerPod(Universe universe, NodeDetails node) {
    PlacementInfo placementInfo = Universe.getCluster(universe, node.nodeName).placementInfo;
    Map<String, Map<String, String>> k8sConfigMap =
        KubernetesUtil.getKubernetesConfigPerPodName(placementInfo, Collections.singleton(node));
    return k8sConfigMap.get(node.nodeName);
  }

  /**
   * Returns a set of namespaces for the pods of the universe. Newer kubernetes universes will
   * always have a single namespace for all of a universe's pods.
   *
   * @param universe
   * @return a set of namespaces
   */
  public static Set<String> getUniverseNamespaces(Universe universe) {
    Set<String> namespaces = new HashSet<>();
    Map<String, Map<String, String>> podAddrToConfig = new HashMap<>();
    for (Cluster cluster : universe.getUniverseDetails().clusters) {
      Set<NodeDetails> nodes = universe.getUniverseDetails().getNodesInCluster(cluster.uuid);
      PlacementInfo pi = cluster.placementInfo;
      podAddrToConfig.putAll(KubernetesUtil.getKubernetesConfigPerPod(pi, nodes));
    }
    namespaces =
        podAddrToConfig.values().stream().map(e -> e.get("namespace")).collect(Collectors.toSet());
    return namespaces;
  }

  // Compute the master addresses of the pods in the deployment if multiAZ.
  public static String computeMasterAddresses(
      PlacementInfo pi,
      Map<UUID, Integer> azToNumMasters,
      String nodePrefix,
      String universeName,
      Provider provider,
      int masterRpcPort,
      boolean newNamingStyle) {
    List<String> masters = new ArrayList<>();
    Map<UUID, String> azToDomain = getDomainPerAZ(pi);
    boolean isMultiAZ = isMultiAZ(provider);
    for (Map.Entry<UUID, Integer> entry : azToNumMasters.entrySet()) {
      AvailabilityZone az = AvailabilityZone.getOrBadRequest(entry.getKey());
      Map<String, String> azConfig = CloudInfoInterface.fetchEnvVars(az);
      String namespace =
          getKubernetesNamespace(
              isMultiAZ,
              nodePrefix,
              az.getCode(),
              azConfig,
              newNamingStyle,
              false /*isReadOnlyCluster*/);
      String domain = azToDomain.get(entry.getKey());
      String helmFullName =
          getHelmFullNameWithSuffix(
              isMultiAZ, nodePrefix, universeName, az.getCode(), newNamingStyle, false);
      for (int idx = 0; idx < entry.getValue(); idx++) {
        PlacementAZ placementAZ =
            pi.azStream().filter(aZone -> aZone.uuid.equals(az.getUuid())).findFirst().get();
        String podName =
            placementAZ.masterStsIndex > 0
                ? String.format("%syb-master-%d-%d", helmFullName, placementAZ.masterStsIndex, idx)
                : String.format("%syb-master-%d", helmFullName, idx);
        String masterIP =
            formatPodAddress(
                azConfig.getOrDefault("KUBE_POD_ADDRESS_TEMPLATE", Util.K8S_POD_FQDN_TEMPLATE),
                podName,
                helmFullName + "yb-masters",
                namespace,
                domain);
        masters.add(String.format("%s:%d", masterIP, masterRpcPort));
      }
    }

    return String.join(",", masters);
  }

  public static Map<UUID, String> getDomainPerAZ(PlacementInfo pi) {
    Map<UUID, String> azToDomain = new HashMap<>();
    for (PlacementCloud pc : pi.cloudList) {
      for (PlacementRegion pr : pc.regionList) {
        for (PlacementAZ pa : pr.azList) {
          AvailabilityZone az = AvailabilityZone.getOrBadRequest(pa.uuid);
          Map<String, String> config = CloudInfoInterface.fetchEnvVars(az);
          if (config.containsKey("KUBE_DOMAIN")) {
            azToDomain.put(pa.uuid, config.get("KUBE_DOMAIN"));
          } else {
            azToDomain.put(pa.uuid, "cluster.local");
          }
        }
      }
    }

    return azToDomain;
  }

  // This method decides the value of isMultiAZ based on the value of azName.
  // In case of single AZ providers, the azName is passed as null.
  public static String getHelmReleaseName(
      String nodePrefix,
      String universeName,
      String azName,
      boolean isReadOnlyCluster,
      boolean newNamingStyle) {
    boolean isMultiAZ = (azName != null);
    return getHelmReleaseName(
        isMultiAZ, nodePrefix, universeName, azName, isReadOnlyCluster, newNamingStyle);
  }

  public static String getHelmReleaseName(
      boolean isMultiAZ,
      String nodePrefix,
      String universeName,
      String azName,
      boolean isReadOnlyCluster,
      boolean newNamingStyle) {
    // Remove spaces in unvierse/az names.
    universeName = universeName.replaceAll("\\s", "");
    if (azName != null) azName = azName.replaceAll("\\s", "");
    // Using nodePrefix as universe names can be same from two different platforms using same k8s
    // cluster.
    // If user names are same then nodePrefix will also be same. Can we use user uuid instead?
    String tempName = isReadOnlyCluster ? nodePrefix + "-rr" : nodePrefix;
    tempName = isMultiAZ ? String.format("%s-%s", tempName, azName) : tempName;
    if (!newNamingStyle) {
      // Helm release name can't be more than 53 characters length.
      // sanitizeKubernetesNamespace limits length(tempName)+reserveSuffixLength to 63 characters.
      return Util.sanitizeKubernetesNamespace(tempName, 10);
    }

    // Need hash in relname to distinguish pods from multiple releases in same namespace.
    String hash = Util.base36hash(tempName);

    // helmReleaseName fromat: "yb" + prefix(11 chars of univ) + "-" + suffix(13 chars of AZ + rr) +
    // "-" + hash(4)
    String azRR = (isMultiAZ ? azName : "") + (isReadOnlyCluster ? "rr" : "");
    String uniqueRelName;
    if (azRR.length() == 0) {
      uniqueRelName =
          String.format(
              "%s%s-%s",
              "yb",
              universeName.toLowerCase().substring(0, Math.min(universeName.length(), 25)),
              hash);
      // 25 because 11 chars dedicated chars for univ, 1 -, 13 chars from azRR.
    } else {
      uniqueRelName =
          String.format(
              "%s%s-%s-%s",
              "yb",
              universeName.toLowerCase().substring(0, Math.min(universeName.length(), 11)),
              azRR.toLowerCase().substring(Math.max(0, azRR.length() - 13), azRR.length()),
              hash);
    }

    return uniqueRelName;
  }

  // Returns a string which is exactly the same as yugabyte chart's
  // helper template yugabyte.fullname. This is prefixed to all the
  // resource names when newNamingstyle is being used. We set
  // fullnameOverride in the Helm overrides.
  // https://git.io/yugabyte.fullname
  public static String getHelmFullNameWithSuffix(
      boolean isMultiAZ,
      String nodePrefix,
      String universeName,
      String azName,
      boolean newNamingStyle,
      boolean isReadOnlyCluster) {
    if (!newNamingStyle) {
      return "";
    }
    return getHelmReleaseName(
            isMultiAZ, nodePrefix, universeName, azName, isReadOnlyCluster, newNamingStyle)
        + "-";
  }

  public static String getDataVolumeName(String helmReleaseName, boolean newNamingStyle) {
    if (!newNamingStyle) {
      return "datadir0";
    }
    return getHelmFullName(helmReleaseName) + "-datadir0";
  }

  /** The chart's yugabyte.fullname for a release YBA installs with fullnameOverride set. */
  public static String getHelmFullName(String helmReleaseName) {
    // trunc then trimSuffix, matching the helm pipeline order: truncation can expose a trailing
    // "-".
    return StringUtils.removeEnd(StringUtils.substring(helmReleaseName, 0, 43), "-");
  }

  /**
   * Replaces the placeholders from the template with given values and return the resultant string.
   *
   * <p>Currently supported placeholders are: {pod_name}, {service_name}, {namespace}, and
   * {cluster_domain}
   */
  public static String formatPodAddress(
      String template, String podName, String serviceName, String namespace, String clusterDomain) {
    template = template.replace("{pod_name}", podName);
    template = template.replace("{service_name}", serviceName);
    template = template.replace("{namespace}", namespace);
    template = template.replace("{cluster_domain}", clusterDomain);
    if (!Util.isValidDNSAddress(template)) {
      throw new RuntimeException(
          "Pod address template generated an invalid DNS, allowed placeholders are: {pod_name},"
              + " {service_name}, {namespace}, and {cluster_domain}");
    }
    return template;
  }

  /**
   * The address of a pod's server, as POD_INFO records it. The edit blacklists pods that don't
   * exist yet under addresses built here, so they must match what POD_INFO records later.
   */
  public static String getPodAddress(
      AvailabilityZone az,
      String hostname,
      String helmFullNameWithSuffix,
      ServerType serverType,
      String namespace,
      String clusterDomain) {
    String template =
        getK8sPropertyFromConfigOrDefault(
            null,
            CloudInfoInterface.fetchEnvVars(az.getRegion()),
            CloudInfoInterface.fetchEnvVars(az),
            "KUBE_POD_ADDRESS_TEMPLATE",
            Util.K8S_POD_FQDN_TEMPLATE);
    String service = serverType == ServerType.MASTER ? "yb-masters" : "yb-tservers";
    return formatPodAddress(
        template, hostname, helmFullNameWithSuffix + service, namespace, clusterDomain);
  }

  /**
   * Returns true if MCS is enabled on the current k8s universe, which is determined by whether the
   * kubePodAddressTemplate field is set in the availabilityZone details.
   *
   * @param universe
   * @return true if MCS is enabled.
   */
  public static boolean isMCSEnabled(Universe universe) {
    return isMCSEnabled(universe.getUniverseDetails());
  }

  private static boolean isMCSEnabled(UniverseDefinitionTaskParams universeDetails) {
    if (!Util.isKubernetesBased(universeDetails.getPrimaryCluster())) {
      return false;
    }
    Provider provider = Util.getSingleProvider(universeDetails.getPrimaryCluster());
    List<Region> regions = Region.getByProvider(provider.getUuid());
    for (Region region : regions) {
      List<AvailabilityZone> zones = AvailabilityZone.getAZsForRegion(region.getUuid());
      for (AvailabilityZone zone : zones) {
        if (zone.getDetails().getCloudInfo().getKubernetes() != null
            && StringUtils.isNotBlank(
                zone.getDetails().getCloudInfo().getKubernetes().getKubePodAddressTemplate())) {
          return true;
        }
      }
    }
    return false;
  }

  /**
   * Gives a map of [provider|region|az]-[UUID] to KubernetesInfo objects for all the Kubernetes
   * providers. These are only for the active regions and AZs.
   *
   * <p>Example: for an AZ the key would be az-4abff05a-9b26-4d25-8a54-562669d587b0.
   */
  public static Map<String, KubernetesInfo> getAllKubernetesInfos() {
    Map<String, KubernetesInfo> k8sInfos = new HashMap<String, KubernetesInfo>();
    // Go through all the customers, providers, regions, and the
    // zones.
    for (Customer customer : Customer.getAll()) {
      for (Provider provider :
          Provider.getAll(customer.getUuid(), null, Common.CloudType.kubernetes)) {
        k8sInfos.put("provider-" + provider.getUuid().toString(), CloudInfoInterface.get(provider));
        for (Region region : provider.getAllRegions()) {
          if (!region.isActive()) {
            continue;
          }
          k8sInfos.put("region-" + region.getUuid().toString(), CloudInfoInterface.get(region));
          for (AvailabilityZone az : region.getAllZones()) {
            if (!az.isActive()) {
              continue;
            }
            k8sInfos.put("az-" + az.getUuid().toString(), CloudInfoInterface.get(az));
          }
        }
      }
    }
    return k8sInfos;
  }

  /** Returns true if actual PVC size in k8s cluster is not the same as given newDiskSizeGi. */
  public static boolean needsExpandPVC(
      String namespace,
      String helmReleaseName,
      String appName,
      boolean newNamingStyle,
      String newDiskSizeGi,
      Map<String, String> config,
      KubernetesManagerFactory kubernetesManagerFactory) {
    KubernetesManager k8s = kubernetesManagerFactory.getManager();
    List<Quantity> pvcSizeList =
        k8s.getPVCSizeList(config, namespace, helmReleaseName, appName, newNamingStyle);
    // Go through each PVCsize and check that its different from newDiskSize, if yes return true.
    Quantity newDiskSizeQty = new Quantity(newDiskSizeGi);
    for (Quantity pvcSize : pvcSizeList) {
      if (!pvcSize.equals(newDiskSizeQty)) {
        return true; // Exit the loop as soon as a difference is found
      }
    }
    return false;
  }

  // topology/failure-domain labels from the Kubernetes nodes.
  public static Multimap<String, String> computeKubernetesRegionToZoneInfo(
      Map<String, String> config, KubernetesManagerFactory kubernetesManagerFactory) {
    List<Node> nodes = kubernetesManagerFactory.getManager().getNodeInfos(config);
    Multimap<String, String> regionToAZ = HashMultimap.create();
    nodes.forEach(
        node -> {
          Map<String, String> labels = node.getMetadata().getLabels();
          if (labels == null) {
            return;
          }
          String region = labels.get("topology.kubernetes.io/region");
          if (region == null) {
            region = labels.get("failure-domain.beta.kubernetes.io/region");
          }
          String zone = labels.get("topology.kubernetes.io/zone");
          if (zone == null) {
            zone = labels.get("failure-domain.beta.kubernetes.io/zone");
          }
          if (region == null || zone == null) {
            log.debug(
                "Value of the zone or region label is empty for "
                    + node.getMetadata().getName()
                    + ", skipping.");
            return;
          }
          regionToAZ.put(region, zone);
        });
    return regionToAZ;
  }

  public static String getPodName(
      int partition,
      String azCode,
      UniverseTaskBase.ServerType serverType,
      String nodePrefix,
      boolean isMultiAz,
      boolean newNamingStyle,
      String universeName,
      boolean isReadOnlyCluster,
      int stsIndex) {
    String sType = serverType == UniverseTaskBase.ServerType.MASTER ? "yb-master" : "yb-tserver";
    String sTypeWithStsIndex = stsIndex > 0 ? String.format("%s-%d", sType, stsIndex) : sType;
    String helmFullName =
        getHelmFullNameWithSuffix(
            isMultiAz, nodePrefix, universeName, azCode, newNamingStyle, isReadOnlyCluster);
    return String.format("%s%s-%d", helmFullName, sTypeWithStsIndex, partition);
  }

  // TODO(bhavin192): should we just override the getNodeName from
  // UniverseDefinitionTaskBase?
  /*
  Returns the NodeDetails of the pod that we need to wait for. getPodHostname reverses the node
  name, so a change to its format must change getPodHostname too.
  */
  public static NodeDetails getKubernetesNodeName(
      int partition,
      String azCode,
      UniverseTaskBase.ServerType serverType,
      boolean isMultiAz,
      boolean isReadCluster,
      int stsIndex) {
    String sType = serverType == UniverseTaskBase.ServerType.MASTER ? "yb-master" : "yb-tserver";
    String sTypeWithStsIndex = stsIndex > 0 ? String.format("%s-%d", sType, stsIndex) : sType;
    String nodeName =
        isMultiAz
            ? String.format("%s-%d_%s", sTypeWithStsIndex, partition, azCode)
            : String.format("%s-%d", sTypeWithStsIndex, partition);
    nodeName = isReadCluster ? String.format("%s%s", nodeName, Universe.READONLY) : nodeName;
    NodeDetails node = new NodeDetails();
    node.nodeName = nodeName;
    return node;
  }

  /**
   * The hostname of the pod a {@link #getKubernetesNodeName} node name names: the helm full name
   * followed by the node name without its AZ and read replica suffixes.
   */
  public static String getPodHostname(String nodeName, String helmFullNameWithSuffix) {
    return helmFullNameWithSuffix
        + StringUtils.substringBefore(StringUtils.removeEnd(nodeName, Universe.READONLY), "_");
  }

  public static boolean shouldConfigureNamespacedService(
      UniverseDefinitionTaskParams universeDetails, Map<String, String> universeConfig) {
    return shouldConfigureNamespacedService(
        universeDetails.useNewHelmNamingStyle, universeDetails, universeConfig);
  }

  /**
   * @param newNamingStyle the naming style of the release, which differs from the universe's for
   *     the new releases of a naming-style migration
   */
  public static boolean shouldConfigureNamespacedService(
      boolean newNamingStyle,
      UniverseDefinitionTaskParams universeDetails,
      Map<String, String> universeConfig) {
    if (!newNamingStyle
        || universeConfig.getOrDefault(Universe.LABEL_K8S_RESOURCES, "false").equals("false")
        || !isNamespacedServiceSupported(
            universeDetails.getPrimaryCluster().userIntent.ybSoftwareVersion)) {
      return false;
    }
    return true;
  }

  /**
   * Generate final overrides after applying provider, universe, AZ overrides. Return overrides in
   * the form of &lt;AZ_uuid, overrides>
   *
   * @param cluster The universe cluster
   * @param universeOverridesString The userIntent universe overrides
   * @param azsOverridesMap The userIntent AZ level overrides
   * @return Final overrides in the form of &lt;AZ_uuid, overrides>
   * @throws IOException
   */
  // @SuppressWarnings("unchecked")
  public static Map<UUID, Map<String, Object>> getFinalOverrides(
      Cluster cluster, String universeOverridesString, Map<String, String> azsOverridesMap)
      throws IOException {

    Map<UUID, Map<String, Object>> result = new HashMap<>();
    PlacementInfo placementInfo = cluster.getOverallPlacement();
    if (CollectionUtils.isEmpty(placementInfo.cloudList)) {
      return result;
    }
    Map<String, String> cloudConfig =
        CloudInfoInterface.fetchEnvVars(Util.getSingleProvider(cluster));
    for (PlacementRegion pr : placementInfo.cloudList.get(0).regionList) {
      Region region = Region.getOrBadRequest(pr.uuid);
      for (PlacementAZ pa : pr.azList) {
        AvailabilityZone az = AvailabilityZone.getOrBadRequest(pa.uuid);
        result.put(
            az.getUuid(),
            getFinalOverridesForAZ(
                cloudConfig, region, az, universeOverridesString, azsOverridesMap));
      }
    }
    return result;
  }

  // Merges provider (zone > region > provider, not merged), universe and AZ overrides, in the
  // order KubernetesCommandExecutor.generateHelmOverride merges them.
  private static Map<String, Object> getFinalOverridesForAZ(
      Map<String, String> cloudConfig,
      Region region,
      AvailabilityZone az,
      String universeOverridesString,
      Map<String, String> azsOverridesMap)
      throws IOException {
    ObjectMapper mapper = new ObjectMapper();
    Map<String, Object> overrides = new HashMap<>();
    String providerOverridesYAML =
        KubernetesUtil.getK8sPropertyFromConfigOrDefault(
            cloudConfig,
            CloudInfoInterface.fetchEnvVars(region),
            CloudInfoInterface.fetchEnvVars(az),
            "OVERRIDES",
            null);
    if (providerOverridesYAML != null) {
      Map<String, Object> providerOverrides = new Yaml().load(providerOverridesYAML);
      if (providerOverrides != null) {
        HelmUtils.mergeYaml(overrides, providerOverrides);
      }
    }
    // Parsed for each AZ: mergeYaml merges later overrides into the nested maps it took from
    // earlier ones, so a copy shared across AZs would carry one AZ's overrides into the next.
    Map<String, Object> universeOverrides = HelmUtils.convertYamlToMap(universeOverridesString);
    if (MapUtils.isNotEmpty(universeOverrides)) {
      HelmUtils.mergeYaml(
          overrides, mapper.readValue(mapper.writeValueAsString(universeOverrides), Map.class));
    }
    if (azsOverridesMap != null) {
      Map<String, Object> azOverrides =
          HelmUtils.convertYamlToMap(azsOverridesMap.get(az.getName()));
      if (MapUtils.isNotEmpty(azOverrides)) {
        HelmUtils.mergeYaml(
            overrides, mapper.readValue(mapper.writeValueAsString(azOverrides), Map.class));
      }
    }
    return overrides;
  }

  /** The labels YBA puts on a universe's resources when the universe has LABEL_K8S_RESOURCES. */
  public static Map<String, String> getUniverseResourceLabels(String universeName, String azCode) {
    String sanitizedUniverseName = Util.sanitizeKubernetesNamespace(universeName, 0);
    Map<String, String> labels = new HashMap<>();
    labels.put("yugabyte.io/universe-name", sanitizedUniverseName);
    labels.put("app.kubernetes.io/part-of", sanitizedUniverseName);
    labels.put("yugabyte.io/zone", azCode);
    return labels;
  }

  /**
   * Returns the commonLabels the yugabyte chart puts on a universe's resources in the given AZ:
   * YBA's own labels, then the commonLabels of the provider, universe and AZ overrides. Resources
   * that YBA creates with kubectl, outside the chart, get the same labels so that admission
   * policies requiring them treat those resources like the chart's.
   *
   * @param primaryIntent the primary cluster's user intent; helm always takes overrides from it,
   *     read replicas included
   */
  public static Map<String, String> getHelmCommonLabels(
      UserIntent primaryIntent, Map<String, String> universeConfig, UUID azUUID) {
    AvailabilityZone az = AvailabilityZone.getOrBadRequest(azUUID);
    Map<String, Object> overrides = new HashMap<>();
    if (universeConfig != null
        && "true".equals(universeConfig.getOrDefault(Universe.LABEL_K8S_RESOURCES, "false"))) {
      overrides.put(
          "commonLabels",
          new HashMap<String, Object>(
              getUniverseResourceLabels(primaryIntent.universeName, az.getCode())));
    }
    try {
      HelmUtils.mergeYaml(
          overrides,
          getFinalOverridesForAZ(
              CloudInfoInterface.fetchEnvVars(az.getProvider()),
              az.getRegion(),
              az,
              primaryIntent.universeOverrides,
              primaryIntent.azOverrides));
    } catch (IOException e) {
      throw new RuntimeException("Failed to parse the helm overrides of AZ " + az.getCode(), e);
    }
    return getCommonLabels(overrides);
  }

  /**
   * Returns the labels for an object that several AZs share, such as a namespace, its pull secret
   * or a PDB: each AZ's helm commonLabels, merged in AZ code order so that the first AZ's value
   * wins a conflict. Every subtask that applies the object then gives it the same labels, whichever
   * of the AZs it runs for and whichever finishes last.
   */
  public static Map<String, String> getHelmCommonLabels(
      UserIntent primaryIntent, Map<String, String> universeConfig, Collection<UUID> azUUIDs) {
    Map<String, String> labels = new HashMap<>();
    azUUIDs.stream()
        .distinct()
        .map(AvailabilityZone::getOrBadRequest)
        .sorted(
            Comparator.comparing(AvailabilityZone::getCode)
                .thenComparing(AvailabilityZone::getUuid))
        .forEach(
            az ->
                getHelmCommonLabels(primaryIntent, universeConfig, az.getUuid())
                    .forEach(labels::putIfAbsent));
    return labels;
  }

  /** The commonLabels of the given helm overrides, with their values as strings. */
  public static Map<String, String> getCommonLabels(@Nullable Map<String, Object> overrides) {
    Map<String, String> labels = new LinkedHashMap<>();
    if (overrides != null && overrides.get("commonLabels") instanceof Map<?, ?> commonLabels) {
      commonLabels.forEach(
          (k, v) -> labels.put(String.valueOf(k), v == null ? "" : String.valueOf(v)));
    }
    return labels;
  }

  private static Set<String> getNamespacesInCluster(
      UniverseDefinitionTaskParams universeParams, ClusterType clusterType) {
    Set<String> namespaces = new HashSet<>();
    for (Cluster cluster : universeParams.clusters) {

      if (!Util.isKubernetesBased(cluster)) {
        continue;
      }
      if ((clusterType != null) && (clusterType != cluster.clusterType)) {
        continue;
      }
      PlacementInfo pi = cluster.placementInfo;
      boolean isReadOnlyCluster = cluster.clusterType == ClusterType.ASYNC;
      KubernetesPlacement placement = new KubernetesPlacement(pi, isReadOnlyCluster);
      Provider provider = Util.getSingleProvider(cluster);
      boolean isMultiAZ = PlacementInfoUtil.isMultiAZ(provider);
      for (Entry<UUID, Map<String, String>> entry : placement.configs.entrySet()) {
        AvailabilityZone az = AvailabilityZone.getOrBadRequest(entry.getKey());
        String namespace =
            KubernetesUtil.getKubernetesNamespace(
                isMultiAZ,
                universeParams.nodePrefix,
                az.getCode(),
                entry.getValue(),
                universeParams.useNewHelmNamingStyle,
                isReadOnlyCluster,
                true /* addKubeClusterPrefix */);
        namespaces.add(namespace);
      }
    }
    return namespaces;
  }

  /**
   * Generate Namespace and corresponding final AZ overrides map for each AZ within the namespace.
   *
   * @param universeParams
   * @param clusterType Optional
   * @return Generated namespaced overrides map in form of &lt;Namespace, &lt;AZ_uuid, overrides>>
   * @throws IOException
   */
  public static Map<String, Map<UUID, Map<String, Object>>> generateNamespaceAZOverridesMap(
      UniverseDefinitionTaskParams universeParams, @Nullable ClusterType clusterType)
      throws IOException {
    Map<String, Set<UUID>> namespaceAZs = new HashMap<>();
    Map<UUID, Map<String, Object>> azUUIDFinalOverrides = new HashMap<>();
    String universeOverridesStr = universeParams.getPrimaryCluster().userIntent.universeOverrides;
    Map<String, String> azsOverridesStr = universeParams.getPrimaryCluster().userIntent.azOverrides;
    if (azsOverridesStr == null) {
      azsOverridesStr = new HashMap<>();
    }
    for (Cluster cluster : universeParams.clusters) {
      if (!Util.isKubernetesBased(cluster)) {
        continue;
      }
      if ((clusterType != null) && (clusterType != cluster.clusterType)) {
        continue;
      }
      Map<UUID, Map<String, Object>> finalOverrides =
          getFinalOverrides(cluster, universeOverridesStr, azsOverridesStr);
      // Safe to add all to map directly since read only clusters don't have independent overrides
      azUUIDFinalOverrides.putAll(finalOverrides);
      PlacementInfo pi = cluster.getOverallPlacement();
      boolean isReadOnlyCluster = cluster.clusterType == ClusterType.ASYNC;
      KubernetesPlacement placement = new KubernetesPlacement(pi, isReadOnlyCluster);
      Provider provider = Util.getSingleProvider(cluster);
      boolean isMultiAZ = PlacementInfoUtil.isMultiAZ(provider);
      for (Entry<UUID, Map<String, String>> entry : placement.configs.entrySet()) {
        AvailabilityZone az = AvailabilityZone.getOrBadRequest(entry.getKey());
        String namespace =
            KubernetesUtil.getKubernetesNamespace(
                isMultiAZ,
                universeParams.nodePrefix,
                az.getCode(),
                entry.getValue(),
                universeParams.useNewHelmNamingStyle,
                isReadOnlyCluster,
                true /* addKubeClusterPrefix */);
        if (namespaceAZs.containsKey(namespace)) {
          namespaceAZs.get(namespace).add(az.getUuid());
        } else {
          namespaceAZs.put(namespace, new HashSet<>(Arrays.asList(az.getUuid())));
        }
      }
    }
    // Generate Namespace -> <az, overrides> map
    Map<String, Map<UUID, Map<String, Object>>> namespaceAZOverrides =
        namespaceAZs.entrySet().stream()
            .collect(
                Collectors.toMap(
                    Map.Entry::getKey,
                    nsAzEntry ->
                        nsAzEntry.getValue().stream()
                            .collect(
                                Collectors.toMap(
                                    Function.identity(),
                                    uuid ->
                                        azUUIDFinalOverrides.getOrDefault(
                                            uuid, new HashMap<String, Object>())))));
    return namespaceAZOverrides;
  }

  // Convert collection of service in overrides to Map<Service name, Service>
  // Returns null if serviceEndpoints key present without values( i.e. empty service list)
  private static Map<String, Map<String, Object>> getServicesFromOverrides(
      Map<String, Object> overrides) {
    ObjectMapper mapper = new ObjectMapper();
    if (overrides.containsKey("serviceEndpoints")) {
      List<Object> services = (ArrayList) overrides.get("serviceEndpoints");
      if (CollectionUtils.isEmpty(services)) {
        return null;
      }
      return services.stream()
          .map(service -> (Map<String, Object>) mapper.convertValue(service, Map.class))
          .collect(Collectors.toMap(service -> (String) service.get("name"), Function.identity()));
    }
    return new HashMap<>();
  }

  /**
   * Generate Map of Namespace and Per-AZ Namespace scoped services. Returns empty map for AZs where
   * serviceEndpoints is not defined. Returns null for AZs where serviceEndpoints is defined as
   * empty array. For helm default overrides( i.e. no overrides specified ): <br>
   * 1. Returns null for default scope "AZ" <br>
   * 2. Returns empty map for default scope "Namespaced"
   *
   * @param universeParams
   * @return Generated namespaced NS scope services in the form &lt;Namespace, &lt;AZ_uuid,
   *     &lt;Service_name, Service_overrides>>>
   * @throws IOException
   */
  public static Map<String, Map<UUID, Map<String, Map<String, Object>>>>
      getNamespaceNSScopedServices(
          UniverseDefinitionTaskParams universeParams, @Nullable ClusterType clusterType)
          throws IOException {
    Map<String, Map<UUID, Map<String, Object>>> namespaceAZOverrides =
        generateNamespaceAZOverridesMap(universeParams, clusterType);
    Map<String, Map<UUID, Map<String, Map<String, Object>>>> nsNamespacedServices = new HashMap<>();
    String defaultScopeUserIntent =
        universeParams.getPrimaryCluster().userIntent.defaultServiceScopeAZ ? "AZ" : "Namespaced";
    for (Entry<String, Map<UUID, Map<String, Object>>> nsEntry : namespaceAZOverrides.entrySet()) {
      String namespace = nsEntry.getKey();
      Map<UUID, Map<String, Map<String, Object>>> azNamespacedServicesMap = new HashMap<>();
      nsEntry.getValue().entrySet().stream()
          .forEach(
              azOverridesEntry -> {
                Map<String, Object> override = azOverridesEntry.getValue();
                Map<String, Map<String, Object>> services = getServicesFromOverrides(override);
                if (services == null
                    || (MapUtils.isEmpty(services) && defaultScopeUserIntent.equals("AZ"))) {
                  azNamespacedServicesMap.put(azOverridesEntry.getKey(), null /* empty Services */);
                } else if (MapUtils.isEmpty(services)
                    && defaultScopeUserIntent.equals("Namespaced")) {
                  azNamespacedServicesMap.put(
                      azOverridesEntry.getKey(), new HashMap<String, Map<String, Object>>());
                } else {
                  Map<String, Map<String, Object>> namespacedServices =
                      services.entrySet().stream()
                          .filter(
                              serviceEntry -> {
                                String scope =
                                    ((String)
                                        serviceEntry
                                            .getValue()
                                            .getOrDefault("scope", defaultScopeUserIntent));
                                // Fail if scope other than AZ or Namespaced
                                if (!(scope.equals("Namespaced") || scope.equals("AZ"))) {
                                  throw new RuntimeException(
                                      String.format(
                                          "Unknown scope for service %s in namespace %s",
                                          serviceEntry.getKey(), namespace));
                                }
                                return scope.equals("Namespaced");
                              })
                          .collect(Collectors.toMap(Map.Entry::getKey, Map.Entry::getValue));
                  // Set null if using default helm overrides and userIntent service scope is "AZ"
                  if (MapUtils.isEmpty(namespacedServices)) {
                    namespacedServices = null;
                  }
                  azNamespacedServicesMap.put(azOverridesEntry.getKey(), namespacedServices);
                }
              });
      nsNamespacedServices.put(namespace, azNamespacedServicesMap);
    }
    log.debug("Namespaced services: {}", nsNamespacedServices);
    return nsNamespacedServices;
  }

  /**
   * Generate a map of &lt;AZ_uuid, Set&lt;Service_name>> to delete. The AZ_uuid's config will be
   * used to delete the corresponding services in the map entry.
   *
   * @param taskParams The new universe params( null for read-replica cluster delete )
   * @param universeParams The existing universe params
   * @param universeConfig
   * @param readReplicaDelete If handling read-replica cluster delete case
   * @return Map &lt;AZ_uuid, Set&lt;Service_name>> to reference for delete of Namespaced services.
   * @throws IOException
   */
  public static Map<UUID, Set<String>> getExtraNSScopeServicesToRemove(
      @Nullable UniverseDefinitionTaskParams taskParams,
      UniverseDefinitionTaskParams universeParams,
      Map<String, String> universeConfig,
      ClusterType clusterType,
      boolean deleteCluster)
      throws IOException {
    Map<UUID, Set<String>> removableServices = new HashMap<>();
    // Return if should not configure
    if (!shouldConfigureNamespacedService(universeParams, universeConfig)) {
      return removableServices;
    }
    // This is only the case for Read-replica cluster delete
    if (taskParams == null) {
      taskParams = universeParams;
    }
    Set<String> primaryClusterNamespaces = getNamespacesInCluster(taskParams, ClusterType.PRIMARY);

    Map<String, Map<UUID, Map<String, Map<String, Object>>>> existingNSScopedServices =
        getNamespaceNSScopedServices(universeParams, clusterType /* clusterType */);
    Map<String, Map<UUID, Map<String, Map<String, Object>>>> newNSScopedServices =
        getNamespaceNSScopedServices(taskParams, clusterType /* clusterType */);

    for (Entry<String, Map<UUID, Map<String, Map<String, Object>>>> azsNSServicesEntry :
        existingNSScopedServices.entrySet()) {
      String namespace = azsNSServicesEntry.getKey();
      Entry<UUID, Map<String, Map<String, Object>>> universeParamsFirstEntry =
          azsNSServicesEntry.getValue().entrySet().iterator().next();
      Map<String, Map<String, Object>> existingServices = universeParamsFirstEntry.getValue();
      UUID firstAzUUID = universeParamsFirstEntry.getKey();
      // Skip namespaces already contained by Primary cluster
      if (clusterType == ClusterType.ASYNC && primaryClusterNamespaces.contains(namespace)) {
        log.trace("{} already processed in primary cluster!", namespace);
        continue;
      }
      if (deleteCluster) {
        // For cluster delete case, remove all services
        removableServices.put(firstAzUUID, null /* service names */);
      } else if (!newNSScopedServices.containsKey(namespace)) {
        // If op is other than deleting cluster itself, find specific Services to remove
        // Clear all if namespace being deleted
        removableServices.put(firstAzUUID, null /* service names */);
      } else {
        Entry<UUID, Map<String, Map<String, Object>>> taskParamsFirstEntry =
            newNSScopedServices.get(namespace).entrySet().iterator().next();
        Map<String, Map<String, Object>> newServices = taskParamsFirstEntry.getValue();
        if (newServices == null) {
          // Clear all if service endpoint is empty array
          removableServices.put(firstAzUUID, null /* service names */);
        } else if (MapUtils.isNotEmpty(newServices) && MapUtils.isNotEmpty(existingServices)) {
          // Not handling case when new/old services not defined(use default helm service list)
          // in overrides.
          Set<String> newServiceNames = newServices.keySet();
          // If current services list is non-empty and previous services list was non-empty
          // find the difference.
          Set<String> servicesToRemove =
              existingServices.keySet().stream()
                  .filter(s -> !newServiceNames.contains(s))
                  .collect(Collectors.toSet());
          if (CollectionUtils.isNotEmpty(servicesToRemove)) {
            removableServices.put(firstAzUUID, servicesToRemove);
          }
        }
      }
    }
    return removableServices;
  }

  /**
   * Generate a map of &lt;AZ_uuid, AZ_uuid> to replace ownership of existing Namespaced services.
   * The Map key AZ_uuid's config is used to replace the Namespaced service owner to Map value
   * AZ_uuid's release name. The method does not care for existence of NS services. Applying new
   * service owners is not an issue as long as Releases are in the same namespace.
   *
   * @param taskParams The new universe params
   * @param universeParams The existing universe params
   * @param universeConfig
   * @param clusterType
   * @return Map &lt;AZ_uuid, AZ_uuid> to reference for Service ownership changes
   * @throws IOException
   */
  public static Map<UUID, UUID> getNSScopeServicesChangeOwnership(
      @Nullable UniverseDefinitionTaskParams taskParams,
      UniverseDefinitionTaskParams universeParams,
      Map<String, String> universeConfig,
      ClusterType clusterType)
      throws IOException {
    Map<UUID, UUID> servicesNewOwnership = new HashMap<>();
    // Return if should not configure
    if (!shouldConfigureNamespacedService(universeParams, universeConfig)) {
      return servicesNewOwnership;
    }
    if (taskParams == null) {
      taskParams = universeParams;
    }
    Map<String, Map<UUID, Map<String, Map<String, Object>>>> existingNSScopedServices =
        getNamespaceNSScopedServices(universeParams, clusterType /* clusterType */);
    Map<String, Map<UUID, Map<String, Map<String, Object>>>> newNSScopedServices =
        getNamespaceNSScopedServices(taskParams, clusterType /* clusterType */);
    Set<String> primaryClusterNamespaces = getNamespacesInCluster(taskParams, ClusterType.PRIMARY);
    for (Entry<String, Map<UUID, Map<String, Map<String, Object>>>> azsNSServicesEntry :
        existingNSScopedServices.entrySet()) {
      String namespace = azsNSServicesEntry.getKey();
      // Primary cluster ownership is prioritised
      if (clusterType == ClusterType.ASYNC && primaryClusterNamespaces.contains(namespace)) {
        log.trace("{} already processed in primary cluster!", namespace);
        continue;
      }
      Entry<UUID, Map<String, Map<String, Object>>> firstEntry =
          azsNSServicesEntry.getValue().entrySet().iterator().next();
      UUID firstAzUUID = firstEntry.getKey();
      if (newNSScopedServices.containsKey(namespace)) {
        UUID newOwnerAzUUID = newNSScopedServices.get(namespace).keySet().iterator().next();
        servicesNewOwnership.put(firstAzUUID, newOwnerAzUUID);
      }
    }
    return servicesNewOwnership;
  }

  /**
   * Generate set of new Namespaced service owners per Namespace
   *
   * @param universeParams
   * @param universeConfig
   * @param clusterType
   * @return Set of AZ_uuid's which will own Namespaced services created per namespace
   * @throws IOException
   */
  public static Set<UUID> getNSScopedServiceOwners(
      UniverseDefinitionTaskParams universeParams,
      Map<String, String> universeConfig,
      ClusterType clusterType)
      throws IOException {
    // Return if should not configure
    if (!shouldConfigureNamespacedService(universeParams, universeConfig)) {
      log.debug("Universe configuration does not support Namespace scoped services");
      return new HashSet<>();
    }
    Set<String> primaryClusterNamespaces =
        getNamespacesInCluster(universeParams, ClusterType.PRIMARY);
    Map<String, Map<UUID, Map<String, Map<String, Object>>>> nsNamespacedServices =
        getNamespaceNSScopedServices(universeParams, clusterType);
    // Return first azUUID for all the namespaces to become 'Namespaced' scope service owners
    // Skip namespaces which belong to primary cluster if processing ASYNC cluster
    return nsNamespacedServices.entrySet().stream()
        .filter(
            nsServiceEntry -> {
              String namespace = nsServiceEntry.getKey();
              if (clusterType == ClusterType.ASYNC
                  && primaryClusterNamespaces.contains(namespace)) {
                return false;
              }
              return true;
            })
        .map(nsServiceEntry -> nsServiceEntry.getValue().keySet().iterator().next())
        .collect(Collectors.toSet());
  }

  // Validate Namespaced service endpoints are same across all AZ's in a given Namespace
  private static void validateNamespacedServiceEndpoints(
      UniverseDefinitionTaskParams universeParams) throws IOException {
    ObjectMapper mapper = new ObjectMapper();
    Map<String, Map<UUID, Map<String, Map<String, Object>>>> nsNamespacedServices =
        getNamespaceNSScopedServices(universeParams, null /* clusterType */);
    for (Entry<String, Map<UUID, Map<String, Map<String, Object>>>> nsEntry :
        nsNamespacedServices.entrySet()) {
      String namespace = nsEntry.getKey();
      Map<UUID, Map<String, Map<String, Object>>> azNsServiceOverrides = nsEntry.getValue();
      // Generate as Map<Service_name, Service_overrides> for all AZs and count distinct Maps
      long distinctServices =
          azNsServiceOverrides.values().stream()
              .map(
                  servicesMap -> {
                    // null for empty serviceEndpoints override
                    if (servicesMap == null) {
                      return null;
                    } else {
                      Map<String, String> serviceAsStringMap =
                          servicesMap.entrySet().stream()
                              .collect(
                                  Collectors.toMap(
                                      Map.Entry::getKey,
                                      serviceEntry -> {
                                        try {
                                          return mapper.writeValueAsString(serviceEntry.getValue());
                                        } catch (IOException e) {
                                          throw new RuntimeException(e);
                                        }
                                      }));
                      return serviceAsStringMap;
                    }
                  })
              .distinct()
              .count();
      // If distinctServices > 1, we have different namespaced service overrides for AZs
      if (distinctServices > 1) {
        throw new RuntimeException(
            String.format(
                "Namespace %s has conflicting namespace scope service overrides", namespace));
      }
    }
  }

  // Validate service names are not repeated in a service endpoint list
  private static void validateConflictingService(UniverseDefinitionTaskParams universeParams)
      throws IOException {
    Map<String, Map<UUID, Map<String, Object>>> namespaceAZOverrides =
        generateNamespaceAZOverridesMap(universeParams, null /* clusterType */);
    ObjectMapper mapper = new ObjectMapper();
    for (Map<UUID, Map<String, Object>> azsOverrides : namespaceAZOverrides.values()) {
      for (Map<String, Object> azOverride : azsOverrides.values()) {
        Set<String> services = new HashSet<>();
        if (azOverride.containsKey("serviceEndpoints")) {
          List<Object> serviceEndpoints = (ArrayList) azOverride.get("serviceEndpoints");
          if (CollectionUtils.isNotEmpty(serviceEndpoints)) {
            for (Object serviceEndpoint : serviceEndpoints) {
              Map<String, Object> sE = mapper.convertValue(serviceEndpoint, Map.class);
              String serviceName = (String) sE.get("name");
              if (services.contains(serviceName)) {
                throw new RuntimeException(
                    String.format("Overrides contain same service name '%s' twice!", serviceName));
              }
              services.add(serviceName);
            }
          }
        }
      }
    }
  }

  /**
   * Validate service endpoints in the final overrides
   *
   * @param universeParams
   * @param universeConfig
   * @throws IOException
   */
  public static void validateServiceEndpoints(
      UniverseDefinitionTaskParams universeParams, Map<String, String> universeConfig)
      throws IOException {
    UniverseDefinitionTaskParams params = universeParams;
    // Populate primary cluster from universe if not available
    // This is for case: Edit Read-Replica
    if (universeParams.getPrimaryCluster() == null) {
      Optional<Universe> optUniverse = Universe.maybeGet(universeParams.getUniverseUUID());
      if (!optUniverse.isPresent()) {
        // Universe not found here is an unexpected scenario, return
        return;
      }
      // Add primary cluster to index 0 in params deep copy
      params = Json.fromJson(Json.toJson(universeParams), UniverseDefinitionTaskParams.class);
      params.clusters.add(0, optUniverse.get().getUniverseDetails().getPrimaryCluster());
    }

    if (!shouldConfigureNamespacedService(params, universeConfig)) {
      Map<String, Map<UUID, Map<String, Map<String, Object>>>> nsScopedServices =
          getNamespaceNSScopedServices(params, null /* clusterType */);
      if (nsScopedServices == null) {
        return;
      }
      boolean nsServicePresent =
          nsScopedServices.values().stream()
              .flatMap(azsMap -> azsMap.values().stream())
              .anyMatch(Objects::nonNull);
      if (nsServicePresent) {
        throw new RuntimeException(
            "Universe configuration does not support Namespace scoped services");
      }
      return;
    }
    // Validate service name does not appear twice in final overrides per AZ.
    validateConflictingService(params);
    // Validate Namespaced scope service
    validateNamespacedServiceEndpoints(params);
  }

  /**
   * Validate service endpoints from final overrides for KubernetesOverridesUpgrade
   *
   * @param newUniverseOverrides New universe overrides
   * @param newAZOverrides New AZ overrides
   * @param universeParams
   * @param universeConfig
   * @throws IOException
   */
  public static void validateUpgradeServiceEndpoints(
      String newUniverseOverrides,
      Map<String, String> newAZOverrides,
      UniverseDefinitionTaskParams universeParams,
      Map<String, String> universeConfig)
      throws IOException {
    UniverseDefinitionTaskParams taskParams =
        Json.fromJson(Json.toJson(universeParams), UniverseDefinitionTaskParams.class);
    taskParams.getPrimaryCluster().userIntent.universeOverrides = newUniverseOverrides;
    taskParams.getPrimaryCluster().userIntent.azOverrides = newAZOverrides;
    // Validate new overrides for service endpoint independently
    validateServiceEndpoints(taskParams, universeConfig);

    // Return if not supported
    if (!shouldConfigureNamespacedService(taskParams, universeConfig)) {
      return;
    }

    String defaultScope =
        universeParams.getPrimaryCluster().userIntent.defaultServiceScopeAZ ? "AZ" : "Namespaced";

    Map<String, Map<UUID, Map<String, Object>>> existingNsAzOverrides =
        generateNamespaceAZOverridesMap(universeParams, null /* clusterType */);
    Map<String, Map<UUID, Map<String, Object>>> newNsAzOverrides =
        generateNamespaceAZOverridesMap(taskParams, null /* clusterType */);
    for (Entry<String, Map<UUID, Map<String, Object>>> newAzOverrides :
        newNsAzOverrides.entrySet()) {
      // Filter service endpoint type overrides and get all services in a list
      // Map<Service-name, Service-overrides> in task params
      Map<String, Map<String, Object>> newAzServices =
          getServicesFromOverrides(newAzOverrides.getValue().values().iterator().next());
      // Map<Service-name, Service-overrides> in Universe details
      Map<String, Map<String, Object>> universeAzServices =
          getServicesFromOverrides(
              existingNsAzOverrides.get(newAzOverrides.getKey()).values().iterator().next());
      if (MapUtils.isNotEmpty(newAzServices) && MapUtils.isNotEmpty(universeAzServices)) {
        // Verify new service overrides against existing service overrides
        newAzServices
            .entrySet()
            .forEach(
                serviceEntry -> {
                  Map<String, Object> newService = serviceEntry.getValue();
                  String newScope = (String) newService.getOrDefault("scope", defaultScope);
                  Map<String, Object> existingService =
                      universeAzServices.getOrDefault(serviceEntry.getKey(), null);
                  if (existingService != null) {
                    String existingScope =
                        (String) existingService.getOrDefault("scope", defaultScope);
                    if (!StringUtils.equals(existingScope, newScope)) {
                      throw new RuntimeException(
                          String.format(
                              "Scope for service %s should not change", serviceEntry.getKey()));
                    }
                  }
                });
      }
    }
  }

  public static double getCoreCountForUniverseForServer(
      UserIntent userIntent,
      Map<UUID, Map<String, Object>> finalUniverseOverridesAZMap,
      NodeDetails nodeDetails) {

    String serverType = nodeDetails.isTserver ? "tserver" : "master";
    UserIntent.K8SNodeResourceSpec resourceSpec =
        nodeDetails.isTserver
            ? userIntent.tserverK8SNodeResourceSpec
            : userIntent.masterK8SNodeResourceSpec;
    // Using the default spec when there is none, since that is what the pods are deployed with.
    Double UserIntentcpuCoreCount =
        (resourceSpec == null ? new UserIntent.K8SNodeResourceSpec() : resourceSpec).cpuCoreCount;
    try {
      Object azOverrides = finalUniverseOverridesAZMap.get(nodeDetails.azUuid);
      // Traverse the overrides map to find the specific CPU core count for the server type
      // The expected path in the overrides map is:
      // resource -> serverType -> requests -> cpu
      for (String key : new String[] {"resource", serverType, "requests", "cpu"}) {
        if (!(azOverrides instanceof Map)) {
          return UserIntentcpuCoreCount;
        }
        azOverrides = ((Map<String, Object>) azOverrides).get(key);
      }
      return (azOverrides == null || azOverrides.toString().isEmpty())
          ? UserIntentcpuCoreCount
          : Quantity.getAmountInBytes(new Quantity(azOverrides.toString())).doubleValue();
    } catch (Exception e) {
      // The overrides can hold secrets, so they are not logged.
      log.warn(
          "Failed to get core count for node {} with user intent {}",
          nodeDetails.nodeName,
          userIntent,
          e);
      return UserIntentcpuCoreCount;
    }
  }

  /**
   * The memory, in bytes, the server's container requests or is limited to: the AZ's {@code
   * resource.<server>.requests.memory} or {@code limits.memory} override if there is one, otherwise
   * the pod spec's {@code memoryGib}, which YBA sets as both the request and the limit.
   */
  public static double getMemoryBytesForUniverseForServer(
      UserIntent userIntent,
      Map<UUID, Map<String, Object>> finalUniverseOverridesAZMap,
      NodeDetails nodeDetails,
      boolean limit) {
    String serverType = nodeDetails.isTserver ? "tserver" : "master";
    UserIntent.K8SNodeResourceSpec resourceSpec =
        nodeDetails.isTserver
            ? userIntent.tserverK8SNodeResourceSpec
            : userIntent.masterK8SNodeResourceSpec;
    // Using the default spec when there is none, since that is what the pods are deployed with.
    double specBytes =
        (resourceSpec == null ? new UserIntent.K8SNodeResourceSpec() : resourceSpec).memoryGib
            * 1024
            * 1024
            * 1024;
    try {
      Object azOverrides = finalUniverseOverridesAZMap.get(nodeDetails.azUuid);
      for (String key :
          new String[] {"resource", serverType, limit ? "limits" : "requests", "memory"}) {
        if (!(azOverrides instanceof Map)) {
          return specBytes;
        }
        azOverrides = ((Map<String, Object>) azOverrides).get(key);
      }
      return (azOverrides == null || azOverrides.toString().isEmpty())
          ? specBytes
          : Quantity.getAmountInBytes(new Quantity(azOverrides.toString())).doubleValue();
    } catch (Exception e) {
      // The overrides can hold secrets, so they are not logged.
      log.warn(
          "Failed to get memory {} for node {} with user intent {}",
          limit ? "limit" : "request",
          nodeDetails.nodeName,
          userIntent,
          e);
      return specBytes;
    }
  }

  /*--- Volume related helpers ---*/

  /**
   * This overrides the base userIntent deviceInfo with K8s unvierse overrides
   *
   * @param userIntent
   * @param placementInfo
   * @param universeOverridesStr
   * @param azOverrides
   */
  public static void applyVolumeChanges(
      UserIntent userIntent,
      PlacementInfo placementInfo,
      String universeOverridesStr,
      Map<String, String> azOverrides) {
    applyUniverseOverridesToBaseDeviceInfo(userIntent, universeOverridesStr);
    userIntent.setUserIntentOverrides(
        generateVolumeOverridesForUserIntent(
            userIntent.getUserIntentOverrides(),
            placementInfo.getAllAZUUIDs(),
            universeOverridesStr,
            azOverrides,
            null /* skipAZs */));
    if (userIntent.getUserIntentOverrides() != null) {
      userIntent.getUserIntentOverrides().removeNonRequiredAZs(placementInfo.getAllAZUUIDs());
    }
  }

  /**
   * Merges universe-level kubernetes overrides (helm-style) into the base TSERVER and MASTER
   * deviceInfo on the userIntent. This is the universe-overrides-into-base-deviceInfo half of
   * {@link #applyVolumeChanges}, exposed independently so callers can mix it with custom AZ-level
   * override resolution (e.g. the operator).
   */
  public static void applyUniverseOverridesToBaseDeviceInfo(
      UserIntent userIntent, String universeOverridesStr) {
    if (StringUtils.isBlank(universeOverridesStr)) {
      return;
    }
    Consumer<ServerType> overridesApplier =
        (serverType) -> {
          DeviceInfo deviceInfo =
              serverType == ServerType.TSERVER
                  ? userIntent.deviceInfo
                  : userIntent.masterDeviceInfo;
          if (deviceInfo == null) {
            return;
          }
          DeviceInfo universeDeviceInfo = fetchDeviceInfo(universeOverridesStr, serverType);
          if (universeDeviceInfo != null) {
            deviceInfo.mergeDeviceInfo(universeDeviceInfo);
          }
        };
    overridesApplier.accept(ServerType.TSERVER);
    overridesApplier.accept(ServerType.MASTER);
  }

  /**
   * This overrides the userIntent AZ overrides with (1) provider AZ storage class, (2) provider
   * overrides, (3) K8s AZ overrides in order 1 < 2 < 3
   *
   * @param userIntent
   * @param placementInfo
   * @param universeOverridesStr
   * @param azOverrides
   * @param skipAZs
   * @return
   */
  public static UserIntentOverrides generateVolumeOverridesForUserIntent(
      UserIntentOverrides userIntentOverrides,
      Set<UUID> azUUIDs,
      @Nullable String universeOverridesStr,
      @Nullable Map<String, String> azOverrides,
      @Nullable Set<UUID> skipAZs) {
    return generateVolumeOverridesForUserIntent(
        userIntentOverrides,
        azUUIDs,
        universeOverridesStr,
        azOverrides,
        skipAZs,
        EnumSet.of(ServerType.MASTER, ServerType.TSERVER));
  }

  /**
   * Same as the 5-arg overload, but only computes overrides for the given {@code serverTypes}.
   * Useful when the caller wants to keep overrides for some server types untouched (e.g. the
   * operator path where one server type's overrides come from spec.perAZ and the other should fall
   * back to provider/universe level overrides).
   */
  public static UserIntentOverrides generateVolumeOverridesForUserIntent(
      UserIntentOverrides userIntentOverrides,
      Set<UUID> azUUIDs,
      @Nullable String universeOverridesStr,
      @Nullable Map<String, String> azOverrides,
      @Nullable Set<UUID> skipAZs,
      Set<ServerType> serverTypes) {
    UserIntentOverrides userIntentOverridesClone =
        userIntentOverrides == null ? new UserIntentOverrides() : userIntentOverrides.clone();

    BiConsumer<UUID, ServerType> overridesApplier =
        (azUUID, serverType) -> {
          if (CollectionUtils.isNotEmpty(skipAZs) && skipAZs.contains(azUUID)) {
            return;
          }
          // return for case when server-type per-process deviceInfo override is already set
          if (userIntentOverridesClone.getAzOverrides() != null
              && userIntentOverridesClone.getAzOverrides().get(azUUID) != null
              && userIntentOverridesClone.getAzOverrides().get(azUUID).getPerProcess() != null
              && userIntentOverridesClone
                  .getAzOverrides()
                  .get(azUUID)
                  .getPerProcess()
                  .containsKey(serverType)
              && userIntentOverridesClone
                      .getAzOverrides()
                      .get(azUUID)
                      .getPerProcess()
                      .get(serverType)
                      .getDeviceInfo()
                  != null) {
            return;
          }
          AvailabilityZone zone = AvailabilityZone.getOrBadRequest(azUUID);
          DeviceInfo deviceInfo = new DeviceInfo();
          // Populate from Provider SC
          Map<String, String> azConfig = CloudInfoInterface.fetchEnvVars(zone);
          if (StringUtils.isNotBlank(azConfig.get("STORAGE_CLASS"))) {
            deviceInfo.storageClass = azConfig.get("STORAGE_CLASS");
          }
          // Populate from Provider overrides
          if (StringUtils.isNotBlank(azConfig.get("OVERRIDES"))) {
            DeviceInfo providerAZDeviceInfo =
                fetchDeviceInfo(azConfig.get("OVERRIDES"), serverType);
            if (providerAZDeviceInfo != null) {
              deviceInfo.mergeDeviceInfo(providerAZDeviceInfo);
            }
          }
          // Universe overrides
          DeviceInfo universeDeviceInfo = fetchDeviceInfo(universeOverridesStr, serverType);
          // Unset fields present in universe overrides as they take precedence and will be
          // populated in default userIntent.
          if (universeDeviceInfo != null) {
            deviceInfo.unsetFields(universeDeviceInfo);
          }
          // Populate from K8s AZOverrides
          String azOverride =
              azOverrides == null ? null : azOverrides.getOrDefault(zone.getCode(), "");
          DeviceInfo azDeviceInfo = fetchDeviceInfo(azOverride, serverType);
          if (azDeviceInfo != null) {
            deviceInfo.mergeDeviceInfo(azDeviceInfo);
          }
          if (!deviceInfo.allNull()) {
            Map<UUID, AZOverrides> userIntentAZOverridesMap =
                userIntentOverridesClone.getAzOverrides();
            if (userIntentAZOverridesMap == null) {
              userIntentAZOverridesMap = new HashMap<>();
            }
            AZOverrides userIntentAZOverrides =
                userIntentAZOverridesMap.getOrDefault(zone.getUuid(), new AZOverrides());
            Map<ServerType, PerProcessDetails> perProcessMap =
                userIntentAZOverrides.getPerProcess();
            if (perProcessMap == null) {
              perProcessMap = new HashMap<>();
              userIntentAZOverrides.setPerProcess(perProcessMap);
            }
            PerProcessDetails perProcess =
                perProcessMap.getOrDefault(serverType, new PerProcessDetails());
            perProcess.setDeviceInfo(deviceInfo);
            perProcessMap.put(serverType, perProcess);
            userIntentAZOverridesMap.put(zone.getUuid(), userIntentAZOverrides);
            userIntentOverridesClone.setAzOverrides(userIntentAZOverridesMap);
          }
        };
    if (serverTypes.contains(ServerType.MASTER)) {
      azUUIDs.stream().forEach(azUUID -> overridesApplier.accept(azUUID, ServerType.MASTER));
    }
    if (serverTypes.contains(ServerType.TSERVER)) {
      azUUIDs.stream().forEach(azUUID -> overridesApplier.accept(azUUID, ServerType.TSERVER));
    }
    return userIntentOverridesClone.allNull() ? null : userIntentOverridesClone;
  }

  private static DeviceInfo fetchDeviceInfo(String overrides, ServerType serverType) {
    if (StringUtils.isBlank(overrides)) {
      return null;
    }
    Map<String, Object> overridesMap = HelmUtils.convertYamlToMap(overrides);
    return extractStorageProperty(
        overridesMap, serverType == ServerType.TSERVER ? "tserver" : "master");
  }

  @SuppressWarnings("unchecked")
  private static DeviceInfo extractStorageProperty(
      Map<String, Object> overridesMap, String serverType) {
    if (overridesMap == null || overridesMap.isEmpty()) {
      return null;
    }

    Object storageObj = overridesMap.get("storage");
    if (storageObj == null || !(storageObj instanceof Map)) {
      return null;
    }

    Map<String, Object> storageMap = (Map<String, Object>) storageObj;
    Object componentObj = storageMap.get(serverType);
    if (componentObj == null || !(componentObj instanceof Map)) {
      return null;
    }
    DeviceInfo deviceInfo = new DeviceInfo();

    Map<String, Object> componentMap = (Map<String, Object>) componentObj;
    // storageClass
    Object storageClassObj = componentMap.get("storageClass");
    if (storageClassObj != null) {
      deviceInfo.storageClass = storageClassObj.toString();
    }
    // count
    Object countObj = componentMap.get("count");
    if (countObj != null) {
      deviceInfo.numVolumes = Integer.parseInt(countObj.toString());
    }
    // size
    Object sizeObj = componentMap.get("size");
    if (sizeObj != null) {
      String sizeStr = sizeObj.toString();
      // Remove "Gi" suffix if present
      if (sizeStr.endsWith("Gi")) {
        sizeStr = sizeStr.substring(0, sizeStr.length() - 2);
      }
      try {
        deviceInfo.volumeSize = Integer.parseInt(sizeStr.trim());
      } catch (NumberFormatException e) {
        log.warn("Could not parse volume size: {}", sizeStr);
      }
    }
    return deviceInfo;
  }

  public static boolean needsFullMove(Cluster currCluster, Cluster newCluster) {
    Set<UUID> curClusterAZUUIDs = currCluster.placementInfo.getAllAZUUIDs();
    Iterator<PlacementAZ> azIter = newCluster.placementInfo.azStream().iterator();
    while (azIter.hasNext()) {
      PlacementAZ az = azIter.next();
      if (!curClusterAZUUIDs.contains(az.uuid)) {
        continue;
      }
      DeviceInfo oldDeviceInfo, newDeviceInfo;
      oldDeviceInfo = currCluster.userIntent.evaluateDeviceInfoForAz(az.uuid, ServerType.TSERVER);
      newDeviceInfo = newCluster.userIntent.evaluateDeviceInfoForAz(az.uuid, ServerType.TSERVER);
      if (!(newDeviceInfo == null
          || oldDeviceInfo.equals(newDeviceInfo)
          || oldDeviceInfo.onlyVolumeSizeChanged(newDeviceInfo))) {
        return true;
      }
      oldDeviceInfo = currCluster.userIntent.evaluateDeviceInfoForAz(az.uuid, ServerType.MASTER);
      newDeviceInfo = newCluster.userIntent.evaluateDeviceInfoForAz(az.uuid, ServerType.MASTER);
      if (!(newDeviceInfo == null
          || oldDeviceInfo.equals(newDeviceInfo)
          || oldDeviceInfo.onlyVolumeSizeChanged(newDeviceInfo))) {
        return true;
      }
    }
    return false;
  }

  public static boolean isUbiImage(String imageRegistry) {
    return imageRegistry.contains("ubi");
  }

  public static Map<String, Object> getSecurityContextForUbiImage() {
    Map<String, Object> podSecurityContext = new HashMap<>();
    podSecurityContext.put("enabled", true);
    return podSecurityContext;
  }

  /**
   * Sets the tserver k8s resource spec of every cluster, and the master spec of the primary, from
   * the cluster's instance type, replacing existing specs. Clusters without instance type are left
   * untouched.
   */
  public static void initializeK8sNodeResourceSpecsFromInstanceType(
      UniverseDefinitionTaskParams taskParams, RuntimeConfGetter runtimeConfGetter) {
    initializeK8sNodeResourceSpecsFromInstanceType(
        taskParams, true /* overwrite */, runtimeConfGetter);
  }

  /**
   * Like {@link #initializeK8sNodeResourceSpecsFromInstanceType(UniverseDefinitionTaskParams,
   * RuntimeConfGetter)}, but sets only specs that are unset, so explicitly requested specs are not
   * replaced.
   */
  public static void fillMissingK8sNodeResourceSpecsFromInstanceType(
      UniverseDefinitionTaskParams taskParams, RuntimeConfGetter runtimeConfGetter) {
    initializeK8sNodeResourceSpecsFromInstanceType(
        taskParams, false /* overwrite */, runtimeConfGetter);
  }

  private static void initializeK8sNodeResourceSpecsFromInstanceType(
      UniverseDefinitionTaskParams taskParams,
      boolean overwrite,
      RuntimeConfGetter runtimeConfGetter) {
    if (taskParams == null
        || taskParams.clusters == null
        || !Util.isKubernetesBasedUniverse(taskParams)) {
      return;
    }
    for (Cluster cluster : taskParams.clusters) {
      initializeK8sNodeResourceSpecsFromInstanceType(
          cluster.clusterType, cluster.userIntent, overwrite, runtimeConfGetter);
    }
  }

  public static void initializeK8sNodeResourceSpecsFromInstanceType(
      ClusterType clusterType, UserIntent userIntent, RuntimeConfGetter runtimeConfGetter) {
    initializeK8sNodeResourceSpecsFromInstanceType(
        clusterType, userIntent, true /* overwrite */, runtimeConfGetter);
  }

  public static void fillMissingK8sNodeResourceSpecsFromInstanceType(
      ClusterType clusterType, UserIntent userIntent, RuntimeConfGetter runtimeConfGetter) {
    initializeK8sNodeResourceSpecsFromInstanceType(
        clusterType, userIntent, false /* overwrite */, runtimeConfGetter);
  }

  public static void initializeK8sNodeResourceSpecsFromInstanceType(
      ClusterType clusterType,
      UserIntent userIntent,
      boolean overwrite,
      RuntimeConfGetter runtimeConfGetter) {
    if (userIntent == null || !Util.isKubernetesBased(userIntent)) {
      return;
    }
    if (!runtimeConfGetter.getGlobalConf(GlobalConfKeys.usek8sCustomResources)) {
      return;
    }
    UUID providerUUID = Util.getSingleProviderUUID(userIntent);
    ProviderInitializer pi = Util.providerInitializerForExistingIntent(userIntent, providerUUID);
    Set<ServerType> serverTypes = new HashSet<>();
    serverTypes.add(ServerType.TSERVER);
    if (clusterType == ClusterType.PRIMARY) {
      serverTypes.add(ServerType.MASTER);
    }
    for (ServerType serverType : serverTypes) {
      if (!overwrite) {
        UserIntent.K8SNodeResourceSpec existing =
            serverType == ServerType.MASTER
                ? userIntent.getMasterK8SNodeResourceSpec(providerUUID)
                : userIntent.getTserverK8SNodeResourceSpec(providerUUID);
        if (existing != null) {
          continue;
        }
      }
      // The PLAT-9690 added initialization from the instanceType only,
      // masterInstanceType is ignored.
      UserIntent.K8SNodeResourceSpec k8SNodeResourceSpec = initK8sResourceSpec(userIntent);
      if (k8SNodeResourceSpec != null) {
        pi.setNodeResourceSpec(k8SNodeResourceSpec, serverType);
      }
    }
  }

  // Currently it clears only the root level specs.
  // Any AZ/Region level specs survive, but are ignored by EditKubernetesUniverse tasks anyway.
  public static void clearK8sNodeResourceSpec(UserIntent userIntent, ServerType serverType) {
    Util.providerInitializerForExistingIntent(userIntent, Util.getSingleProviderUUID(userIntent))
        .setNodeResourceSpec(null, serverType);
  }

  public static UserIntent.K8SNodeResourceSpec initK8sResourceSpec(UserIntent userIntent) {
    UUID providerUUID = Util.getSingleProviderUUID(userIntent);

    String instanceTypeCode = userIntent.getBaseInstanceType(providerUUID);
    if (instanceTypeCode == null) {
      return null;
    }
    UserIntent.K8SNodeResourceSpec spec = new UserIntent.K8SNodeResourceSpec();
    InstanceType instanceType = InstanceType.getOrBadRequest(providerUUID, instanceTypeCode);
    spec.memoryGib = instanceType.getMemSizeGB();
    spec.cpuCoreCount = instanceType.getNumCores();
    return spec;
  }
}
