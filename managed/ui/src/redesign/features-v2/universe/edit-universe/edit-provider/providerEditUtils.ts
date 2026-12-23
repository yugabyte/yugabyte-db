import {
  ClusterPerProviderSpec,
  ClusterPlacementSpec,
  ClusterSpec,
  ClusterStorageSpec,
  PlacementRegion,
  Universe
} from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import { CloudType } from '@app/redesign/helpers/dtos';
import {
  BASE_CLOUD_OPTIONS,
  ProviderListItem
} from '../../create-universe/helpers/generalSettingsDefaults';
import { MAX_PROVIDER_CONFIGURATIONS } from '../../create-universe/helpers/providerConfigurations';
import {
  countNodesInCloud,
  countNodesInRegion,
  getClusterProviderUuids,
  getDedicatedCountsForPlacementRegion,
  isKubernetesCluster
} from '../EditUniverseUtils';

export interface UniverseProvider {
  uuid: string;
  /** Cloud code; undefined only if the provider is neither in placement nor in the provider list. */
  code?: string;
  /** Provider configuration name, from the customer's provider list. */
  name?: string;
  nodeCount: number;
  inUse: boolean;
}

export const getCloudLabel = (code?: string): string =>
  BASE_CLOUD_OPTIONS.find((option) => option.value === code)?.label ?? code ?? '';

const countNodesByProviderUuid = (placement?: ClusterPlacementSpec): Map<string, number> => {
  const counts = new Map<string, number>();
  placement?.cloud_list?.forEach((cloud) => {
    if (!cloud.uuid) return;
    counts.set(cloud.uuid, (counts.get(cloud.uuid) ?? 0) + countNodesInCloud(cloud));
  });
  return counts;
};

/**
 * Providers on the cluster, in provider_specs order. A provider added through the edit
 * flow has no placement yet, so its code and name come from the provider list.
 * placement_spec.cloud_list[].uuid is the provider UUID.
 */
export const getUniverseProviders = (
  cluster: ClusterSpec | undefined,
  providerList: ProviderListItem[] = []
): UniverseProvider[] => {
  const placement = cluster?.placement_spec;
  const nodeCounts = countNodesByProviderUuid(placement);
  return getClusterProviderUuids(cluster).map((uuid) => {
    const listed = providerList.find((provider) => provider.uuid === uuid);
    const code = placement?.cloud_list?.find((cloud) => cloud.uuid === uuid)?.code ?? listed?.code;
    const nodeCount = nodeCounts.get(uuid) ?? 0;
    return { uuid, code, name: listed?.name, nodeCount, inUse: nodeCount > 0 };
  });
};

export const canAddProvider = (providers: UniverseProvider[]): boolean =>
  providers.length < MAX_PROVIDER_CONFIGURATIONS;

/** Kubernetes cannot be mixed with VM providers. */
export const isAddProviderSupported = (cluster?: ClusterSpec): boolean =>
  !!cluster && !isKubernetesCluster(cluster);

/**
 * Same rule, using codes resolved from the provider list, for when the placement's cloud
 * entries don't carry a code.
 */
export const hasKubernetesProvider = (providers: UniverseProvider[]): boolean =>
  providers.some((provider) => provider.code === CloudType.kubernetes);

/** Whether another provider can be added: the card's button and the menu item both use this. */
export const canAddProviderTo = (providers: UniverseProvider[]): boolean =>
  !hasKubernetesProvider(providers) && canAddProvider(providers);

/**
 * Sums `countRegion` per cloud code, for clouds with a non-zero total, in placement order.
 * Merges by code because a cluster can hold two configurations of one cloud.
 */
export const sumRegionsByCloudCode = (
  placement: ClusterPlacementSpec | undefined,
  countRegion: (region: PlacementRegion) => number
): { code: string; count: number }[] => {
  const byCode = new Map<string, number>();
  placement?.cloud_list?.forEach((cloud) => {
    if (!cloud.code) return;
    const cloudCount = (cloud.region_list ?? []).reduce(
      (sum, region) => sum + countRegion(region),
      0
    );
    byCode.set(cloud.code, (byCode.get(cloud.code) ?? 0) + cloudCount);
  });
  return Array.from(byCode, ([code, count]) => ({ code, count })).filter(({ count }) => count > 0);
};

/** Node count per cloud in a placement, for clouds that hold nodes, in placement order. */
export const getNodeCountByProvider = (
  placement?: ClusterPlacementSpec
): { code: string; count: number }[] => sumRegionsByCloudCode(placement, countNodesInRegion);

/** Dedicated TServer or Master count per cloud, for clouds that hold any, in placement order. */
export const getDedicatedCountByProvider = (
  universeData: Universe,
  cluster: ClusterSpec,
  placement: ClusterPlacementSpec | undefined,
  type: 'tserver' | 'master'
): { code: string; count: number }[] =>
  sumRegionsByCloudCode(
    placement,
    (region) => getDedicatedCountsForPlacementRegion(universeData, region, cluster)[type]
  );

/**
 * The added provider is a placeholder: regions, access key, image bundle and node spec are
 * set later through a separate flow. The backend merges provider_specs by provider UUID, so
 * sending only the new entry leaves existing providers untouched.
 */
export const buildAddProviderSpec = (providerUuid: string): ClusterPerProviderSpec => ({
  provider: providerUuid
});

/**
 * Default tserver instance type for one provider of the cluster. Multi-provider clusters keep it
 * per provider in provider_specs; single-provider clusters keep it in node_spec.
 */
export const getProviderInstanceType = (
  cluster: ClusterSpec | undefined,
  providerUuid: string
): string | undefined => getProviderNodeSpec(cluster, providerUuid, 'tserver').instance_type;

/**
 * One provider's TServer or Master hardware. Falls back to the cluster-wide node_spec, which is
 * where single-provider clusters (and providers without their own entry) keep it.
 */
export const getProviderNodeSpec = (
  cluster: ClusterSpec | undefined,
  providerUuid: string,
  process: 'tserver' | 'master'
): { instance_type?: string; storage_spec?: ClusterStorageSpec } => {
  const nodesSpecs = cluster?.provider_specs?.find(
    (spec) => spec.provider === providerUuid
  )?.nodes_specs;
  const providerSpec =
    process === 'master' ? nodesSpecs?.master_specification : nodesSpecs?.tserver_specification;
  const nodeSpec = cluster?.node_spec;
  const clusterSpec =
    process === 'master'
      ? {
          instance_type: nodeSpec?.master?.instance_type ?? nodeSpec?.instance_type,
          storage_spec: nodeSpec?.master?.storage_spec ?? nodeSpec?.storage_spec
        }
      : { instance_type: nodeSpec?.instance_type, storage_spec: nodeSpec?.storage_spec };
  return {
    instance_type: providerSpec?.instance_type ?? clusterSpec.instance_type,
    storage_spec: providerSpec?.storage_spec ?? clusterSpec.storage_spec
  };
};
