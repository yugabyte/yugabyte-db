import { CloudType, Region } from '@app/redesign/helpers/dtos';
import type { K8NodeSpec } from '@app/redesign/features/universe/universe-form/utils/dto';
import { filter, isEmpty, keys, some } from 'lodash';
import { useContext } from 'react';
import { useTranslation } from 'react-i18next';
import { TFunction } from 'i18next';
import {
  ClusterGFlags,
  ClusterPartitionSpec,
  ClusterPlacementSpec,
  ClusterSpec,
  ClusterSpecClusterType,
  NodeDetailsDedicatedTo,
  NodeProxyConfig,
  PlacementAZ,
  PlacementRegion,
  Universe
} from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';

import {
  AZURE_CLOUD_CIRCLED,
  GCP_CLOUD_CIRCLED,
  OCI_CLOUD_CIRCLED,
  K8S_CLOUD_CIRCLED,
  ON_PREM_CLOUD_CIRCLED,
  AWS_CLOUD_CIRCLED
} from '@yugabyte-ui-library/core';
import { EditUniverseContext } from './EditUniverseContext';
import {
  FaultToleranceType,
  ResilienceAndRegionsProps,
  ResilienceFormMode,
  ResilienceType
} from '../create-universe/steps/resilence-regions/dtos';
import { GFlag } from '../create-universe/steps/database-settings/dtos';
import { ProxyAdvancedProps } from '../create-universe/steps/advanced-settings/dtos';
import { getInferredOutageCount, inferResilience } from '../create-universe/CreateUniverseUtils';
import { NodeAvailabilityProps } from '../create-universe/steps/nodes-availability/dtos';
import { REPLICATION_FACTOR } from '../create-universe/fields/FieldNames';
import { getAzRankGetter, getClusterAzs } from './leaderPreference';

export const getClusterByType = (universeData: Universe, type: ClusterSpecClusterType) => {
  return universeData.spec?.clusters.find((cluster) => cluster.cluster_type === type);
};

/** Multi-provider uses provider_specs; single-provider uses provider_spec. */
export const getClusterProviderUuids = (cluster?: ClusterSpec): string[] => {
  const fromSpecs = (cluster?.provider_specs ?? [])
    .map((spec) => spec.provider)
    .filter((uuid): uuid is string => !!uuid);
  if (fromSpecs.length > 0) {
    return fromSpecs;
  }
  return cluster?.provider_spec?.provider ? [cluster.provider_spec.provider] : [];
};

/** First provider settings entry (provider_spec, or provider_specs[0] for multi-provider). */
export const getClusterProviderSpec = (cluster?: ClusterSpec) =>
  cluster?.provider_spec ?? cluster?.provider_specs?.[0];

export const getProviderIcon = (providerCode?: string) => {
  if (!providerCode) return null;

  switch (providerCode) {
    case CloudType.aws:
      return AWS_CLOUD_CIRCLED;
    case CloudType.gcp:
      return GCP_CLOUD_CIRCLED;
    case CloudType.azu:
      return AZURE_CLOUD_CIRCLED;
    case CloudType.onprem:
      return ON_PREM_CLOUD_CIRCLED;
    case CloudType.kubernetes:
      return K8S_CLOUD_CIRCLED;
    case CloudType.oci:
      return OCI_CLOUD_CIRCLED;
    default:
      return null;
  }
};

/** "N. Virginia (us-east-1)"; just the code when the region has no separate name. */
export const getRegionLabel = (region: Pick<PlacementRegion, 'code' | 'name'>) =>
  region.name && region.name !== region.code ? `${region.name} (${region.code})` : region.code;

export const isKubernetesCluster = (cluster?: ClusterSpec): boolean =>
  (cluster?.placement_spec?.cloud_list ?? []).some((cloud) => cloud.code === CloudType.kubernetes);

export const isKubernetesUniverse = (universeData: Universe): boolean => {
  const primaryCluster = getClusterByType(universeData, ClusterSpecClusterType.PRIMARY);
  return isKubernetesCluster(primaryCluster);
};

export const getK8sResourceSpecFromNodeSpec = (
  nodeSpec: ClusterSpec['node_spec'] | undefined,
  role: 'tserver' | 'master'
): K8NodeSpec | null => {
  if (!nodeSpec) return null;

  const raw =
    role === 'master' ? nodeSpec.k8s_master_resource_spec : nodeSpec.k8s_tserver_resource_spec;
  if (!raw) return null;

  const cpuCoreCount = Number(raw.cpu_core_count);
  const memoryGib = Number(raw.memory_gib);
  if (!Number.isFinite(cpuCoreCount) || !Number.isFinite(memoryGib)) {
    return null;
  }

  return { cpuCoreCount, memoryGib };
};

export function useEditUniverseContext() {
  const context = useContext(EditUniverseContext);
  if (!context) {
    throw new Error('useEditUniverseContext must be used within an EditUniverseProvider');
  }
  return context;
}

/** Bind a universe UUID so RBAC checks match universe-scoped UPDATE permissions. */
export function withUniverseResource<T extends object>(permission: T, universeUUID?: string) {
  return { ...permission, onResource: universeUUID };
}

/** Nodes across every AZ of one placement region. */
export const countNodesInRegion = (region: PlacementRegion): number =>
  (region.az_list ?? []).reduce((sum, az) => sum + (az.num_nodes_in_az ?? 0), 0);

/** Nodes across every region and AZ of one placement cloud. */
export const countNodesInCloud = (cloud: ClusterPlacementSpec['cloud_list'][number]): number =>
  (cloud.region_list ?? []).reduce((sum, region) => sum + countNodesInRegion(region), 0);

export const countRegionsAzsAndNodes = (placementSpec: ClusterPlacementSpec | undefined) => {
  let totalRegions = 0;
  let totalAzs = 0;
  let totalNodes = 0;
  if (!placementSpec) return { totalRegions: 0, totalAzs: 0, totalNodes: 0 };

  const regions = placementSpec.cloud_list.map((cloud) => cloud.region_list).flat() ?? [];
  totalRegions += regions.length;
  regions.forEach((region) => {
    const azs = region?.az_list ?? [];
    totalAzs += azs.length;
    azs.forEach((az) => {
      const numNodes = az?.num_nodes_in_az ?? 0;
      totalNodes += numNodes;
    });
  });
  return { totalRegions, totalAzs, totalNodes };
};

/** Maps API placement to nodes-availability form `availabilityZones` (by region code). */
export const placementSpecToAvailabilityZones = (
  placement: ClusterPlacementSpec,
  /** All AZs of the cluster (geo partitions included); defaults to this placement's own. */
  clusterAzs?: PlacementAZ[]
): NodeAvailabilityProps['availabilityZones'] =>
  placement.cloud_list.reduce<NodeAvailabilityProps['availabilityZones']>((acc, cloud) => {
    const rankOf = getAzRankGetter(
      clusterAzs ??
        placement.cloud_list.flatMap((c) => c.region_list ?? []).flatMap((r) => r.az_list ?? [])
    );
    cloud.region_list?.forEach((region) => {
      const regionKey = region.code ?? region.uuid ?? '';
      if (!regionKey) return;
      acc[regionKey] = (region.az_list ?? []).map((az, index) => ({
        name: az.name ?? '',
        uuid: az.uuid ?? `${regionKey}-${index}`,
        nodeCount: az.num_nodes_in_az ?? 0,
        preffered: rankOf(az)
      }));
    });
    return acc;
  }, {});

/** Defaults for master-allocation / nodes step from cluster `node_spec` and a placement slice. */
export const getNodeAvailabilityDefaultsFromClusterPlacement = (
  cluster: ClusterSpec,
  placement: ClusterPlacementSpec,
  replicationFactorOverride?: number
): NodeAvailabilityProps => ({
  availabilityZones: placementSpecToAvailabilityZones(placement, getClusterAzs(cluster)),
  useDedicatedNodes: !!cluster.node_spec?.dedicated_nodes,
  [REPLICATION_FACTOR]: replicationFactorOverride ?? cluster.replication_factor ?? 1
});

const noopT: TFunction = ((key: string) => key) as TFunction;

/**
 * Cluster-level T-Server / master counts. Sums the per-region values so the top-level total
 * stays consistent with the per-region rows shown in `ClusterInstanceCard`. For geo partitions
 * that don't host masters, this correctly yields 0 instead of falling back to the cluster RF.
 */
export const getDedicatedTserverMasterDisplayCounts = (
  universeData: Universe,
  cluster: ClusterSpec,
  placement: ClusterPlacementSpec
): { tserver: number; master: number } => {
  const placementRegions = placement.cloud_list.flatMap((cloud) => cloud.region_list ?? []);
  return placementRegions.reduce(
    (acc, region) => {
      const counts = getDedicatedCountsForPlacementRegion(universeData, region, cluster);
      return {
        tserver: acc.tserver + counts.tserver,
        master: acc.master + counts.master
      };
    },
    { tserver: 0, master: 0 }
  );
};

/** Per-region counts; when `dedicated_nodes`, T-Server total uses placement AZ sums if node_details lack T-Servers. */
export const getDedicatedCountsForPlacementRegion = (
  universeData: Universe,
  placementRegion: PlacementRegion,
  cluster: ClusterSpec
): { tserver: number; master: number } => {
  const fromDetails = countMasterAndTServerNodesByPlacementRegion(
    universeData,
    placementRegion,
    false,
    noopT,
    cluster.uuid!
  ) as Partial<Record<NodeDetailsDedicatedTo, number>>;
  const tFromDetails = fromDetails[NodeDetailsDedicatedTo.TSERVER] ?? 0;
  const mFromDetails = fromDetails[NodeDetailsDedicatedTo.MASTER] ?? 0;
  if (!cluster.node_spec?.dedicated_nodes) {
    return { tserver: tFromDetails, master: mFromDetails };
  }
  const tFromPlacement = countNodesInRegion(placementRegion);
  const tserver = tFromDetails > 0 ? tFromDetails : tFromPlacement;
  return { tserver, master: mFromDetails };
};

/** Master nodes in a single AZ from universe node details. */
export const countNodesInAzByType = (
  universeData: Universe,
  azUuid: string | undefined,
  nodeType: NodeDetailsDedicatedTo
) => {
  if (!azUuid) return 0;
  return filter(universeData?.info?.node_details_set, { az_uuid: azUuid, dedicated_to: nodeType })
    .length;
};

export const getResilientType = (
  placementSpec: ClusterPlacementSpec,
  replicationFactor: number | undefined,
  t: TFunction
) => {
  const availabilityZones = placementSpecToAvailabilityZones(placementSpec);
  const placementRegions = placementSpec.cloud_list.flatMap((cloud) => cloud.region_list ?? []);
  const resilienceRegions = Array.from({ length: placementRegions.length }, () => ({}) as Region);
  const effectiveReplicationFactor = replicationFactor ?? 1;
  const inferredResilience = inferResilience(
    {
      regions: resilienceRegions,
      resilienceType: ResilienceType.REGULAR,
      resilienceFormMode: ResilienceFormMode.GUIDED,
      faultToleranceType: FaultToleranceType.NONE,
      resilienceFactor: 1,
      nodeCount: 0,
      singleAvailabilityZone: ''
    },
    {
      availabilityZones,
      useDedicatedNodes: false,
      replicationFactor: effectiveReplicationFactor
    }
  );

  if (!inferredResilience || inferredResilience === FaultToleranceType.NONE) {
    return t('notResilient', {
      keyPrefix: 'editUniverse.general'
    });
  }

  const outageCount = getInferredOutageCount(
    inferredResilience,
    effectiveReplicationFactor,
    availabilityZones
  );

  if (outageCount <= 0) {
    return t('notResilient', {
      keyPrefix: 'editUniverse.general'
    });
  }

  const isK8s = placementSpec.cloud_list?.[0]?.code === CloudType.kubernetes;
  const key =
    inferredResilience === FaultToleranceType.REGION_LEVEL
      ? 'regionResilient'
      : inferredResilience === FaultToleranceType.AZ_LEVEL
        ? 'azResilient'
        : isK8s
          ? 'podResilient'
          : 'nodeResilient';

  return t(key, {
    count: outageCount,
    keyPrefix: 'editUniverse.general'
  });
};

export const getPlacementSpecForCluster = (
  cluster: ClusterSpec | ClusterPartitionSpec
): ClusterPlacementSpec | undefined => {
  if ('partitions_spec' in cluster && cluster.partitions_spec) {
    return cluster.partitions_spec.find((partition) => partition.default_partition)?.placement;
  }

  if ('placement_spec' in cluster && cluster.placement_spec) {
    return cluster.placement_spec;
  }
  if ('placement' in cluster && cluster.placement) {
    return cluster.placement;
  }
  return undefined;
};

const matchProviderRegionForPlacement = (
  providerRegions: Region[],
  placementRegion: PlacementRegion
): Region | undefined => {
  const byUuid = providerRegions.find((r) => r.uuid === placementRegion.uuid);
  if (byUuid) return byUuid;
  const byCode = providerRegions.filter((r) => r.code === placementRegion.code);
  if (byCode.length === 1) return byCode[0];
  return undefined;
};

/** Guided edit defaults: inverts getGuidedNodesStepReplicationFactor for non-NONE FT. */
const guidedResilienceFactorFromReplication = (
  replicationFactor: number | undefined,
  faultToleranceType: FaultToleranceType
): number => {
  const rf = replicationFactor ?? 1;
  if (faultToleranceType === FaultToleranceType.NONE) {
    return rf;
  }
  return Math.max(0, Math.floor((rf - 1) / 2));
};

export const mapUniversePayloadToResilienceAndRegionsProps = (
  providerRegions: Region[],
  stats: ReturnType<typeof countRegionsAzsAndNodes>,
  cluster: ClusterSpec | ClusterPartitionSpec
): ResilienceAndRegionsProps => {
  const placement = getPlacementSpecForCluster(cluster);
  const regionsFromPlacement =
    placement?.cloud_list?.flatMap((cloud) =>
      (cloud.region_list ?? [])
        .map((placementRegion) => matchProviderRegionForPlacement(providerRegions, placementRegion))
        .filter((r): r is Region => r !== undefined)
    ) ?? [];

  const replicationFactor = cluster.replication_factor ?? 1;
  const faultToleranceType =
    replicationFactor <= 1
      ? FaultToleranceType.NONE
      : stats.totalRegions === replicationFactor
        ? FaultToleranceType.REGION_LEVEL
        : stats.totalRegions < replicationFactor && stats.totalAzs === replicationFactor
          ? FaultToleranceType.AZ_LEVEL
          : stats.totalRegions < replicationFactor && stats.totalAzs < replicationFactor
            ? FaultToleranceType.NODE_LEVEL
            : FaultToleranceType.NONE;

  const regionAndResilience: ResilienceAndRegionsProps = {
    singleAvailabilityZone: '',
    faultToleranceType,
    resilienceType: ResilienceType.REGULAR,
    resilienceFactor: guidedResilienceFactorFromReplication(replicationFactor, faultToleranceType),
    resilienceFormMode: ResilienceFormMode.GUIDED,
    nodeCount: stats.totalNodes,
    regions: regionsFromPlacement
  };

  return regionAndResilience;
};

export const convertGFlagApiRespToFormValues = (gflags: ClusterGFlags | undefined): GFlag[] => {
  const gFlagArray: GFlag[] = [];
  keys(gflags?.master).forEach((Gflag) => {
    gFlagArray.push({
      Name: Gflag,
      MASTER: gflags?.master?.[Gflag],
      TSERVER: gflags?.tserver?.[Gflag]
    });
  });
  return gFlagArray;
};

export const convertProxySettingsToFormValues = (
  proxyConfig: NodeProxyConfig
): ProxyAdvancedProps => {
  const secureWebProxy = proxyConfig.https_proxy?.split(':');
  const webProxy = proxyConfig.http_proxy?.split(':');

  return {
    secureWebProxy: !!proxyConfig.https_proxy,
    webProxy: !!proxyConfig.http_proxy,
    byPassProxyList: (proxyConfig.no_proxy_list?.length ?? 0) > 0,
    byPassProxyListValues: proxyConfig.no_proxy_list ?? [],
    enableProxyServer: proxyConfig.http_proxy || proxyConfig.https_proxy ? true : false,
    secureWebProxyPort: secureWebProxy?.[2] ? parseInt(secureWebProxy[2]) : undefined,
    secureWebProxyServer:
      secureWebProxy?.[0] && secureWebProxy?.[1]
        ? `${secureWebProxy?.[0]}:${secureWebProxy?.[1]}`
        : '',
    webProxyPort: webProxy?.[2] ? parseInt(webProxy[2]) : undefined,
    webProxyServer: webProxy?.[0] && webProxy?.[1] ? `${webProxy?.[0]}:${webProxy?.[1]}` : ''
  };
};

/** Whether a cluster uses dedicated master/t-server nodes (spec flag or live node details). */
export const hasDedicatedNodesForCluster = (
  universeData: Universe,
  cluster?: ClusterSpec
): boolean => {
  if (!cluster) return false;
  if (cluster.node_spec?.dedicated_nodes) return true;
  return some(universeData?.info?.node_details_set, (node) => {
    if (!node.dedicated_to) return false;
    if (node.placement_uuid) return node.placement_uuid === cluster.uuid;
    // Legacy universes may omit placement_uuid on primary-cluster nodes.
    return cluster.cluster_type === ClusterSpecClusterType.PRIMARY;
  });
};

export const countMasterAndTServerNodesByPlacementRegion = (
  universeData: Universe,
  placementRegion: PlacementRegion,
  render = true,
  t: TFunction,
  clusterUuid: string
) => {
  const dedicatedNodesCount: Partial<Record<NodeDetailsDedicatedTo, number>> = {
    [NodeDetailsDedicatedTo.MASTER]: 0,
    [NodeDetailsDedicatedTo.TSERVER]: 0
  };

  placementRegion?.az_list?.forEach((az) => {
    const nodeDetailsaz = filter(universeData?.info?.node_details_set, {
      az_uuid: az.uuid,
      placement_uuid: clusterUuid
    });
    if (!isEmpty(nodeDetailsaz)) {
      nodeDetailsaz.forEach((node) => {
        node.dedicated_to === NodeDetailsDedicatedTo.MASTER
          ? (dedicatedNodesCount[NodeDetailsDedicatedTo.MASTER]! += 1)
          : (dedicatedNodesCount[NodeDetailsDedicatedTo.TSERVER]! += 1);
      });
    }
  });

  if (!render) return dedicatedNodesCount;

  return t('totalNodesTServerMaster', {
    total_nodes:
      dedicatedNodesCount[NodeDetailsDedicatedTo.TSERVER]! +
      dedicatedNodesCount[NodeDetailsDedicatedTo.MASTER]!,
    tservers: dedicatedNodesCount[NodeDetailsDedicatedTo.TSERVER] ?? 0,
    masters: dedicatedNodesCount[NodeDetailsDedicatedTo.MASTER] ?? 0,
    keyPrefix: 'editUniverse.placement'
  });
};

export const getPlacementSpecFromCluster = (
  cluster: ClusterSpec | ClusterPartitionSpec
): ClusterPlacementSpec | null => {
  if ('partitions_spec' in cluster && cluster.partitions_spec) {
    return (
      cluster.partitions_spec.find((partition) => partition.default_partition)?.placement ?? null
    );
  }
  if ('placement_spec' in cluster && cluster.placement_spec) {
    return cluster.placement_spec;
  }
  if ('placement' in cluster && cluster.placement) {
    return cluster.placement;
  }
  return null;
};

export const countMasterAndTServerNodes = (
  universeData: Universe,
  cluster?: ClusterSpec | ClusterPartitionSpec
) => {
  const dedicatedNodesCount: Partial<Record<NodeDetailsDedicatedTo, number>> = {
    [NodeDetailsDedicatedTo.MASTER]: 0,
    [NodeDetailsDedicatedTo.TSERVER]: 0
  };

  if (!cluster) return dedicatedNodesCount;

  const placementSpec = getPlacementSpecFromCluster(cluster);
  if (!placementSpec) return dedicatedNodesCount;

  const azLists = placementSpec?.cloud_list.flatMap((cloud) =>
    cloud!.region_list!.flatMap((region) => region.az_list)
  );

  azLists?.forEach((az) => {
    const nodeDetailsaz = filter(universeData?.info?.node_details_set, {
      az_uuid: az?.uuid,
      placement_uuid: cluster.uuid
    });
    if (!isEmpty(nodeDetailsaz)) {
      nodeDetailsaz.forEach((node) => {
        node.dedicated_to === NodeDetailsDedicatedTo.MASTER
          ? (dedicatedNodesCount[NodeDetailsDedicatedTo.MASTER]! += 1)
          : (dedicatedNodesCount[NodeDetailsDedicatedTo.TSERVER]! += 1);
      });
    }
  });
  return dedicatedNodesCount;
};

/** Count dedicated nodes when node_details omit placement_uuid (legacy primary clusters). */
function countLegacyDedicatedNodes(
  universeData: Universe,
  cluster: ClusterSpec
): { tserver: number; master: number } {
  let tserver = 0;
  let master = 0;
  universeData.info?.node_details_set?.forEach((node) => {
    if (!node.dedicated_to) return;
    const matchesCluster = node.placement_uuid
      ? node.placement_uuid === cluster.uuid
      : cluster.cluster_type === ClusterSpecClusterType.PRIMARY;
    if (!matchesCluster) return;
    if (node.dedicated_to === NodeDetailsDedicatedTo.MASTER) {
      master += 1;
    } else {
      tserver += 1;
    }
  });
  return { tserver, master };
}

/**
 * Total display node count when dedicated masters are enabled (tservers + masters).
 * Returns undefined for colocated-master clusters — callers should use pricing/spec `num_nodes`.
 */
export function getDedicatedClusterDisplayNodeTotal(
  universeData: Universe | undefined,
  cluster: ClusterSpec | undefined,
  apiNumNodes?: number
): number | undefined {
  if (!universeData || !cluster || !hasDedicatedNodesForCluster(universeData, cluster)) {
    return undefined;
  }

  let tserver = 0;
  let master = 0;

  const legacy = countLegacyDedicatedNodes(universeData, cluster);
  if (legacy.tserver > 0 || legacy.master > 0) {
    tserver = legacy.tserver;
    master = legacy.master;
  } else if (cluster.partitions_spec?.length) {
    cluster.partitions_spec.forEach((partition) => {
      if (!partition.placement) return;
      const counts = getDedicatedTserverMasterDisplayCounts(
        universeData,
        cluster,
        partition.placement
      );
      tserver += counts.tserver;
      master += counts.master;
    });
  } else {
    const placement = getPlacementSpecFromCluster(cluster);
    if (placement) {
      ({ tserver, master } = getDedicatedTserverMasterDisplayCounts(
        universeData,
        cluster,
        placement
      ));
    } else {
      const fromDetails = countMasterAndTServerNodes(universeData, cluster);
      tserver = fromDetails[NodeDetailsDedicatedTo.TSERVER] ?? 0;
      master = fromDetails[NodeDetailsDedicatedTo.MASTER] ?? 0;
    }
  }

  if (tserver <= 0) {
    tserver = apiNumNodes ?? cluster.num_nodes ?? 0;
  }
  if (master <= 0) {
    master = cluster.replication_factor ?? 0;
  }

  const total = tserver + master;
  return total > 0 ? total : undefined;
}

export function useIsUniverseReady() {
  const { universeData } = useEditUniverseContext();
  return !universeData?.info?.update_in_progress && !universeData?.info?.universe_paused;
}

/** Disable mutate CTAs when the universe is busy/paused or owned by the K8s operator. */
export function useIsUniverseEditActionDisabled() {
  const isUniverseReady = useIsUniverseReady();
  const { isK8OperatorEditBlocked = false } = useEditUniverseContext();
  return !isUniverseReady || isK8OperatorEditBlocked;
}

/**
 * Placement edits also need the current provider set's regions: while providerRegions is the
 * last loaded set (loading or failed after a provider change), Edit Placement would open
 * without the new provider's regions.
 */
export function useIsPlacementEditDisabled() {
  const isEditActionDisabled = useIsUniverseEditActionDisabled();
  const { isProviderRegionsStale = false } = useEditUniverseContext();
  return isEditActionDisabled || isProviderRegionsStale;
}

export function useK8OperatorEditBlockedTooltip(): string {
  const { isK8OperatorEditBlocked = false } = useEditUniverseContext();
  const { t } = useTranslation();
  return isK8OperatorEditBlocked
    ? t('blockedByKubernetesOperator', { keyPrefix: 'universeActions' })
    : '';
}
