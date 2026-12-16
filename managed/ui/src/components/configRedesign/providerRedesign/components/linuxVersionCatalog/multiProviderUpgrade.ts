import { ProviderCode } from '../../constants';

interface ProviderSpecLike {
  providerUUID: string;
  imageBundleUUID?: string | null;
}

interface ClusterLike {
  uuid: string;
  userIntent: {
    provider?: string;
    imageBundleUUID?: string | null;
    providerSpecifications?: ProviderSpecLike[] | null;
  };
}

interface ProviderLike {
  uuid: string;
  code: string;
  imageBundles?: { uuid: string }[];
  regions?: { zones?: { uuid: string }[] }[];
}

interface NodeLike {
  azUuid?: string;
}

export interface ProviderUpgradeRow<P extends ProviderLike = ProviderLike> {
  provider: P;
  currentBundleUuid?: string | null;
  clusterUuids: string[];
  // YBA can only replace VM images on cloud providers (VMImageUpgradeParams.verifyParams).
  upgradable: boolean;
}

export interface ImageBundleUpgradeInfo {
  clusterUuid: string;
  imageBundleUuid: string;
  providerUuid: string;
}

// A single-entry providerSpecifications can be returned for a single-provider universe, so count
// distinct providers instead of checking for the field.
export const isMultiProviderUniverse = (clusters: ClusterLike[] | undefined): boolean =>
  new Set(
    clusters?.flatMap((cluster) =>
      cluster.userIntent.providerSpecifications?.length
        ? cluster.userIntent.providerSpecifications.map((spec) => spec.providerUUID)
        : [cluster.userIntent.provider]
    )
  ).size > 1;

// OCI is excluded: its Marketplace-based images need the full-move path that the single-provider
// modal implements (getOciImageBundleUpgradeMode), which this modal does not port yet.
const CLOUD_CODES: string[] = [ProviderCode.AWS, ProviderCode.GCP, ProviderCode.AZU];

const providerHasNode = (provider: ProviderLike, nodes: NodeLike[]) =>
  provider.regions?.some((region) =>
    region.zones?.some((zone) => nodes.some((node) => node.azUuid === zone.uuid))
  );

/**
 * One row per provider used by the universe, in first-seen order across clusters. A provider that
 * is configured on the universe but has no nodes is left out when `nodes` is given.
 */
export const getProviderUpgradeRows = <P extends ProviderLike>(
  clusters: ClusterLike[],
  providers: P[],
  nodes?: NodeLike[]
): ProviderUpgradeRow<P>[] => {
  const rows = new Map<string, ProviderUpgradeRow<P>>();
  clusters.forEach((cluster) => {
    const specs: ProviderSpecLike[] = cluster.userIntent.providerSpecifications?.length
      ? cluster.userIntent.providerSpecifications
      : [
          {
            providerUUID: cluster.userIntent.provider ?? '',
            imageBundleUUID: cluster.userIntent.imageBundleUUID
          }
        ];
    specs.forEach((spec) => {
      const provider = providers.find((p) => p.uuid === spec.providerUUID);
      if (!provider || (nodes && !providerHasNode(provider, nodes))) {
        return;
      }
      const row = rows.get(provider.uuid);
      if (row) {
        row.clusterUuids.push(cluster.uuid);
      } else {
        rows.set(provider.uuid, {
          provider,
          currentBundleUuid: spec.imageBundleUUID,
          clusterUuids: [cluster.uuid],
          // Without a resolvable current bundle there is nothing to pick a compatible target against.
          upgradable:
            CLOUD_CODES.includes(provider.code) &&
            !!provider.imageBundles?.some((bundle) => bundle.uuid === spec.imageBundleUUID)
        });
      }
    });
  });
  return [...rows.values()];
};

/** Whether the modal has at least one provider it can upgrade. */
export const hasUpgradableProvider = <P extends ProviderLike>(
  clusters: ClusterLike[],
  providers: P[],
  nodes?: NodeLike[]
): boolean => getProviderUpgradeRows(clusters, providers, nodes).some((row) => row.upgradable);

/** Providers the user left without a target version. */
export const getUnselectedRows = <P extends ProviderLike>(
  rows: ProviderUpgradeRow<P>[],
  selections: Record<string, string | undefined>
) => rows.filter((row) => row.upgradable && !selections[row.provider.uuid]);

/** The payload `imageBundles` entries: the provider's choice applies to every cluster using it. */
export const buildImageBundleUpgrades = (
  rows: ProviderUpgradeRow[],
  selections: Record<string, string | undefined>
): ImageBundleUpgradeInfo[] =>
  rows.flatMap((row) => {
    const imageBundleUuid = selections[row.provider.uuid];
    return row.upgradable && imageBundleUuid
      ? row.clusterUuids.map((clusterUuid) => ({
          clusterUuid,
          imageBundleUuid,
          providerUuid: row.provider.uuid
        }))
      : [];
  });
