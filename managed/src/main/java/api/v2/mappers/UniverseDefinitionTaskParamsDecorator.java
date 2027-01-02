// Copyright (c) YugabyteDB, Inc.
package api.v2.mappers;

import static play.mvc.Http.Status.BAD_REQUEST;

import api.v2.models.CloudSpecificInfo;
import api.v2.models.ClusterInfo;
import api.v2.models.ClusterSpec;
import api.v2.models.ClusterSpec.ClusterTypeEnum;
import api.v2.models.CommunicationPortsSpec;
import api.v2.models.EncryptionInTransitSpec;
import api.v2.models.ManagedLoadBalancerInfo;
import api.v2.models.ManagedLoadBalancerScheme;
import api.v2.models.UniverseCreateSpec;
import api.v2.models.UniverseEditSpec;
import api.v2.models.UniverseInfo;
import api.v2.models.UniverseNetworkingSpec;
import api.v2.models.UniverseSpec;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UniverseTaskParams.CommunicationPorts;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.helpers.CommonUtils;
import com.yugabyte.yw.models.helpers.ManagedLoadBalancer;
import com.yugabyte.yw.models.helpers.ManagedLoadBalancerState;
import java.util.ArrayList;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.stream.Collectors;
import org.mapstruct.factory.Mappers;

public abstract class UniverseDefinitionTaskParamsDecorator
    implements UniverseDefinitionTaskParamsMapper {
  private final UniverseDefinitionTaskParamsMapper delegate;
  private final ClusterMapper clusterMapper = Mappers.getMapper(ClusterMapper.class);

  public UniverseDefinitionTaskParamsDecorator(UniverseDefinitionTaskParamsMapper delegate) {
    this.delegate = delegate;
  }

  // copy some of the details from v1 UniverseDefinitionTaskParams into UniverseSpec
  private void updateUniverseSpec(
      UniverseDefinitionTaskParams v1UniverseTaskParams, UniverseSpec universeSpec) {
    // fetch name of universe from primary cluster and set it at top-level in v2
    UserIntent primaryUserIntent = v1UniverseTaskParams.getPrimaryCluster().userIntent;
    universeSpec.setName(primaryUserIntent.universeName);
    // fetch yb software version from primary cluster and set it at top-level in v2
    universeSpec.setYbSoftwareVersion(primaryUserIntent.ybSoftwareVersion);
    // time sync
    universeSpec.setUseTimeSync(primaryUserIntent.useTimeSync);
    // fetch networking spec from primary cluster and set it at top-level networking spec in v2
    UniverseNetworkingSpec v2UnivNetworkingSpec = universeSpec.getNetworkingSpec();
    v2UnivNetworkingSpec
        .assignPublicIp(primaryUserIntent.assignPublicIP)
        .assignStaticPublicIp(primaryUserIntent.assignStaticPublicIP)
        .enableIpv6(primaryUserIntent.enableIPV6);
    setInheritedGFlags(v1UniverseTaskParams, universeSpec);
  }

  // v2 has no inheritFromPrimary, and the replica's own copy of the primary's gflags can be missing
  // or stale. Without the primary's gflags here, a client that sends back what it read would clear
  // them on the replica.
  private static void setInheritedGFlags(
      UniverseDefinitionTaskParams v1UniverseTaskParams, UniverseSpec universeSpec) {
    UserIntent primaryUserIntent = v1UniverseTaskParams.getPrimaryCluster().userIntent;
    Set<UUID> inheritingClusters =
        v1UniverseTaskParams.clusters.stream()
            .filter(GFlagsUtil::areGflagsInheritedFromPrimary)
            .map(cluster -> cluster.uuid)
            .collect(Collectors.toSet());
    for (ClusterSpec clusterSpec : universeSpec.getClusters()) {
      if (inheritingClusters.contains(clusterSpec.getUuid())) {
        clusterSpec.setGflags(
            UserIntentMapper.INSTANCE.specificGFlagsToClusterGFlags(primaryUserIntent));
      }
    }
  }

  @Override
  public UniverseCreateSpec toV2UniverseCreateSpec(
      UniverseDefinitionTaskParams v1UniverseTaskParams) {
    UniverseCreateSpec universeSpec = delegate.toV2UniverseCreateSpec(v1UniverseTaskParams);
    // update unmapped properties of spec within created universeSpec
    updateUniverseSpec(v1UniverseTaskParams, universeSpec.getSpec());
    return universeSpec;
  }

  @Override
  public UniverseSpec toV2UniverseSpec(UniverseDefinitionTaskParams v1UniverseTaskParams) {
    UniverseSpec universeSpec = delegate.toV2UniverseSpec(v1UniverseTaskParams);
    updateUniverseSpec(v1UniverseTaskParams, universeSpec);
    return universeSpec;
  }

  @Override
  public UniverseDefinitionTaskParams toV1UniverseDefinitionTaskParams(UniverseSpec universeSpec) {
    UniverseDefinitionTaskParams params = delegate.toV1UniverseDefinitionTaskParams(universeSpec);

    // turn off version checking always
    params.expectedUniverseVersion = -1;
    // set creatingUser
    params.creatingUser = CommonUtils.getUserFromContext();
    // set rootCA of encryptionInTransit into top-level of v1 universe

    if (universeSpec != null && universeSpec.getEncryptionInTransitSpec() != null) {
      EncryptionInTransitSpec source = universeSpec.getEncryptionInTransitSpec();
      params.rootCA = source.getRootCa();
      params.setClientRootCA(source.getClientRootCa());
      if (source.getRootAndClientRootCaSame() != null) {
        params.rootAndClientRootCASame = source.getRootAndClientRootCaSame();
      } else if (source.getRootCa() != null
          && !source.getRootCa().equals(source.getClientRootCa())) {
        params.rootAndClientRootCASame = false;
      }
    }

    // The generated mapper will only create v1 Cluster from corresponding v2Cluster. Copy
    // v1 cluster properties from top-level of UniverseSpec.
    if (params.clusters != null) {
      for (int i = 0; i < params.clusters.size(); i++) {
        Cluster cluster = params.clusters.get(i);
        if (cluster.userIntent != null) {
          // set universeName into all clusters
          if (universeSpec != null) {
            cluster.userIntent.universeName = universeSpec.getName();
          }
          if (!cluster.userIntent.isMulticloudSupport()) {
            // set the provider type for each cluster
            Provider clusterProvider =
                Provider.getOrBadRequest(UUID.fromString(cluster.userIntent.provider));
            cluster.userIntent.providerType = clusterProvider.getCloudCode();
          }
          // set yb software version into all clusters
          if (universeSpec != null && universeSpec.getYbSoftwareVersion() != null) {
            cluster.userIntent.ybSoftwareVersion = universeSpec.getYbSoftwareVersion();
          }
          // use time sync into all clusters
          if (universeSpec != null && universeSpec.getUseTimeSync() != null) {
            cluster.userIntent.useTimeSync = universeSpec.getUseTimeSync();
          }
          // use systemd by default in v2
          cluster.userIntent.useSystemd = true;
          // set encryptionInTransit into all clusters
          if (universeSpec != null && universeSpec.getEncryptionInTransitSpec() != null) {
            EncryptionInTransitSpec source = universeSpec.getEncryptionInTransitSpec();
            cluster.userIntent.enableNodeToNodeEncrypt = source.getEnableNodeToNodeEncrypt();
            cluster.userIntent.enableClientToNodeEncrypt = source.getEnableClientToNodeEncrypt();
            cluster.userIntent.useNodeToNodeClientCerts =
                Boolean.TRUE.equals(source.getUseNodeToNodeClientCerts());
          }
          // set networking into all clusters
          if (universeSpec != null && universeSpec.getNetworkingSpec() != null) {
            applyNetworkingUserIntentToCluster(
                universeSpec.getNetworkingSpec(), cluster.userIntent);
          }
          // set ysql into all clusters
          if (universeSpec != null && universeSpec.getYsql() != null) {
            cluster.userIntent.enableYSQL = universeSpec.getYsql().getEnable();
            cluster.userIntent.enableYSQLAuth = universeSpec.getYsql().getEnableAuth();
            cluster.userIntent.ysqlPassword = universeSpec.getYsql().getPassword();
            cluster.userIntent.enableConnectionPooling =
                universeSpec.getYsql().getEnableConnectionPooling();
          }
          // set ycql into all clusters
          if (universeSpec != null && universeSpec.getYcql() != null) {
            cluster.userIntent.enableYCQL = universeSpec.getYcql().getEnable();
            cluster.userIntent.enableYCQLAuth = universeSpec.getYcql().getEnableAuth();
            cluster.userIntent.ycqlPassword = universeSpec.getYcql().getPassword();
          }
        }
      }
    }
    return params;
  }

  private UniverseSpec inheritFromPrimaryBeforeMapping(UniverseCreateSpec universeCreateSpec) {
    if (universeCreateSpec == null) {
      throw new PlatformServiceException(BAD_REQUEST, "Cannot inherit for null spec");
    }
    UniverseSpec universeSpec = universeCreateSpec.getSpec();
    if (universeSpec == null || universeSpec.getClusters() == null) {
      return universeSpec;
    }
    ClusterSpec primaryClusterSpec =
        universeSpec.getClusters().stream()
            .filter(c -> ClusterTypeEnum.PRIMARY.equals(c.getClusterType()))
            .findAny()
            .orElseThrow(
                () ->
                    new PlatformServiceException(
                        BAD_REQUEST, "Primary cluster should be provided"));
    List<ClusterSpec> clusters = new ArrayList<>();
    clusters.add(primaryClusterSpec);
    for (ClusterSpec otherCluster : universeSpec.getClusters()) {
      if (!otherCluster.getClusterType().equals(ClusterTypeEnum.PRIMARY)) {
        ClusterSpec mergedClusterSpec = new ClusterSpec();
        clusterMapper.deepCopyInheritableClusterSpec(primaryClusterSpec, mergedClusterSpec);
        clusterMapper.deepCopyClusterSpec(otherCluster, mergedClusterSpec);
        clusters.add(mergedClusterSpec);
      }
    }
    universeSpec.clusters(clusters);
    return universeSpec;
  }

  @Override
  public UniverseDefinitionTaskParams toV1UniverseDefinitionTaskParamsFromCreateSpec(
      UniverseCreateSpec universeCreateSpec) {
    // Copy unset RR/async properties from primary (excludes placement, partitions, nodeSpec).
    UniverseSpec universeSpec = inheritFromPrimaryBeforeMapping(universeCreateSpec);
    UniverseDefinitionTaskParams params = toV1UniverseDefinitionTaskParams(universeSpec);
    // set Arch
    params.arch = toV1Arch(universeCreateSpec.getArch());
    // set ysqlPassword, ycqlPassword into all cluster's userIntent
    if (params.clusters != null) {
      for (Cluster cluster : params.clusters) {
        if (cluster.userIntent != null) {
          if (universeCreateSpec.getSpec().getYsql() != null) {
            cluster.userIntent.ysqlPassword = universeCreateSpec.getSpec().getYsql().getPassword();
            // why are the enable ones not set here?
            // cluster.userIntent.enableConnectionPooling =
            // universeCreateSpec.getSpec().getYsql().getEnableConnectionPooling();
          }
          if (universeCreateSpec.getSpec().getYcql() != null) {
            cluster.userIntent.ycqlPassword = universeCreateSpec.getSpec().getYcql().getPassword();
          }
        }
      }
    }
    return params;
  }

  @Override
  public UniverseDefinitionTaskParams toV1UniverseDefinitionTaskParamsFromEditSpec(
      UniverseEditSpec universeEditSpec,
      UniverseDefinitionTaskParams v1UniverseDefinitionTaskParams) {
    UniverseDefinitionTaskParams.UniverseSettings previousSettings =
        v1UniverseDefinitionTaskParams.universeSettings;
    UniverseDefinitionTaskParams params =
        delegate.toV1UniverseDefinitionTaskParamsFromEditSpec(
            universeEditSpec, v1UniverseDefinitionTaskParams);

    // expert_mode used to deserialize as false when omitted (schema default) and replace the
    // stored setting. Null, or universe_settings omitted entirely, or passing {}
    // means the edit did not set it and current settings will be kept.
    Boolean expertMode =
        universeEditSpec != null && universeEditSpec.getUniverseSettings() != null
            ? universeEditSpec.getUniverseSettings().getExpertMode()
            : null;
    if (expertMode == null) {
      params.universeSettings = previousSettings;
    } else {
      if (params.universeSettings == null) {
        params.universeSettings = new UniverseDefinitionTaskParams.UniverseSettings();
      }
      params.universeSettings.setExpertMode(expertMode);
    }

    if (universeEditSpec != null && universeEditSpec.getNetworkingSpec() != null) {
      UniverseNetworkingSpec networkingSpec = universeEditSpec.getNetworkingSpec();
      if (networkingSpec.getCommunicationPorts() != null) {
        params.communicationPorts =
            mergeCommunicationPorts(
                params.communicationPorts, networkingSpec.getCommunicationPorts());
      }
      applyNetworkingUserIntentToClusters(networkingSpec, params.clusters);
    }
    return params;
  }

  private static void applyNetworkingUserIntentToClusters(
      UniverseNetworkingSpec source, List<Cluster> clusters) {
    if (source == null || clusters == null) {
      return;
    }
    for (Cluster cluster : clusters) {
      applyNetworkingUserIntentToCluster(source, cluster.userIntent);
    }
  }

  private static void applyNetworkingUserIntentToCluster(
      UniverseNetworkingSpec source, UserIntent userIntent) {
    if (source == null || userIntent == null) {
      return;
    }
    // Omitted flags stay null. Copying the create-time default (assignPublicIP=true) onto an edit
    // changes the setting and forces a full move.
    if (source.getAssignPublicIp() != null) {
      userIntent.assignPublicIP = source.getAssignPublicIp();
    }
    if (source.getAssignStaticPublicIp() != null) {
      userIntent.assignStaticPublicIP = source.getAssignStaticPublicIp();
    }
    if (source.getEnableIpv6() != null) {
      userIntent.enableIPV6 = source.getEnableIpv6();
    }
  }

  private static CommunicationPorts mergeCommunicationPorts(
      CommunicationPorts existing, CommunicationPortsSpec patch) {
    CommunicationPorts result = existing != null ? existing : new CommunicationPorts();
    if (patch.getMasterHttpPort() != null) {
      result.masterHttpPort = patch.getMasterHttpPort();
    }
    if (patch.getMasterRpcPort() != null) {
      result.masterRpcPort = patch.getMasterRpcPort();
    }
    if (patch.getTserverHttpPort() != null) {
      result.tserverHttpPort = patch.getTserverHttpPort();
    }
    if (patch.getTserverRpcPort() != null) {
      result.tserverRpcPort = patch.getTserverRpcPort();
    }
    if (patch.getYbControllerHttpPort() != null) {
      result.ybControllerHttpPort = patch.getYbControllerHttpPort();
    }
    if (patch.getYbControllerRpcPort() != null) {
      result.ybControllerrRpcPort = patch.getYbControllerRpcPort();
    }
    if (patch.getRedisServerHttpPort() != null) {
      result.redisServerHttpPort = patch.getRedisServerHttpPort();
    }
    if (patch.getRedisServerRpcPort() != null) {
      result.redisServerRpcPort = patch.getRedisServerRpcPort();
    }
    if (patch.getYqlServerHttpPort() != null) {
      result.yqlServerHttpPort = patch.getYqlServerHttpPort();
    }
    if (patch.getYqlServerRpcPort() != null) {
      result.yqlServerRpcPort = patch.getYqlServerRpcPort();
    }
    if (patch.getYsqlServerHttpPort() != null) {
      result.ysqlServerHttpPort = patch.getYsqlServerHttpPort();
    }
    if (patch.getYsqlServerRpcPort() != null) {
      result.ysqlServerRpcPort = patch.getYsqlServerRpcPort();
    }
    if (patch.getInternalYsqlServerRpcPort() != null) {
      result.internalYsqlServerRpcPort = patch.getInternalYsqlServerRpcPort();
    }
    if (patch.getNodeExporterPort() != null) {
      result.nodeExporterPort = patch.getNodeExporterPort();
    }
    if (patch.getOtelCollectorMetricsPort() != null) {
      result.otelCollectorMetricsPort = patch.getOtelCollectorMetricsPort();
    }
    return result;
  }

  // The load balancers are saved at universe level, not per cluster.
  @Override
  public UniverseInfo toV2UniverseInfo(UniverseDefinitionTaskParams v1UniverseTaskParams) {
    UniverseInfo universeInfo = delegate.toV2UniverseInfo(v1UniverseTaskParams);
    ManagedLoadBalancerState state = v1UniverseTaskParams.getManagedLoadBalancerState();
    if (state == null || universeInfo.getClusters() == null) {
      return universeInfo;
    }
    for (ClusterInfo clusterInfo : universeInfo.getClusters()) {
      List<ManagedLoadBalancer> lbs =
          state.getLoadBalancers().stream()
              .filter(lb -> lb.getClusterUuid().equals(clusterInfo.getUuid()))
              .collect(Collectors.toList());
      if (lbs.isEmpty()) {
        continue;
      }
      // Not from the placement: a region leaves it before its load balancer is deleted.
      Map<UUID, String> regionCodes =
          Region.findByUuids(
                  lbs.stream().map(ManagedLoadBalancer::getRegionUuid).collect(Collectors.toSet()))
              .stream()
              .collect(Collectors.toMap(Region::getUuid, Region::getCode));
      clusterInfo.setLoadBalancers(
          lbs.stream()
              .map(
                  lb ->
                      new ManagedLoadBalancerInfo()
                          .scheme(ManagedLoadBalancerScheme.fromValue(lb.getScheme().name()))
                          .regionCode(regionCodes.get(lb.getRegionUuid()))
                          .azUuids(lb.getAzUuids())
                          .name(lb.getName())
                          .address(lb.getAddress()))
              .collect(Collectors.toList()));
    }
    return universeInfo;
  }

  // Need this due to a MapStruct limitation https://github.com/mapstruct/mapstruct/issues/3165
  // Arrays cannot be mapped to collection. So doing it manually here for lunIndexes
  @Override
  public CloudSpecificInfo toV2CloudSpecificInfo(
      com.yugabyte.yw.models.helpers.CloudSpecificInfo source) {
    CloudSpecificInfo target = delegate.toV2CloudSpecificInfo(source);
    if (source.lun_indexes != null) {
      List<Integer> lunIdx = new ArrayList<>();
      for (Integer lux : source.lun_indexes) {
        lunIdx.add(lux);
      }
      target.setLunIndexes(lunIdx);
    }
    return target;
  }
}
