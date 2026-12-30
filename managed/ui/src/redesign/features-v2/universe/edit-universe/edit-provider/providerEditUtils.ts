import {
  ClusterPerProviderSpec,
  ClusterPlacementSpec,
  ClusterSpec
} from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import { CloudType } from '@app/redesign/helpers/dtos';
import {
  BASE_CLOUD_OPTIONS,
  ProviderListItem
} from '../../create-universe/helpers/generalSettingsDefaults';
import { MAX_PROVIDER_CONFIGURATIONS } from '../../create-universe/helpers/providerConfigurations';
import {
  countNodesInCloud,
  getClusterProviderUuids,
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

/** Node count per cloud in a placement, for clouds that hold nodes, in placement order. */
export const getNodeCountByProvider = (
  placement?: ClusterPlacementSpec
): { code: string; count: number }[] => {
  const byCode = new Map<string, number>();
  placement?.cloud_list?.forEach((cloud) => {
    if (!cloud.code) return;
    byCode.set(cloud.code, (byCode.get(cloud.code) ?? 0) + countNodesInCloud(cloud));
  });
  return Array.from(byCode, ([code, count]) => ({ code, count })).filter(({ count }) => count > 0);
};

/**
 * The added provider is a placeholder: regions, access key, image bundle and node spec are
 * set later through a separate flow. The backend merges provider_specs by provider UUID, so
 * sending only the new entry leaves existing providers untouched.
 */
export const buildAddProviderSpec = (providerUuid: string): ClusterPerProviderSpec => ({
  provider: providerUuid
});
