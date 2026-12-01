import { ENABLE_MULTI_PROVIDER_CREATE } from '../../../../../redesign/features-v2/universe/create-universe/helpers/providerConfigurations';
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

export const isMultiProviderUniverse = (clusters: ClusterLike[] | undefined): boolean =>
  !!clusters?.some((cluster) => (cluster.userIntent.providerSpecifications?.length ?? 0) > 0);

/** The wizard modal replaces the existing one only behind the multi-provider flag. */
export const shouldUseMultiProviderUpgrade = (clusters: ClusterLike[] | undefined): boolean =>
  ENABLE_MULTI_PROVIDER_CREATE && isMultiProviderUniverse(clusters);

const CLOUD_CODES: string[] = [
  ProviderCode.AWS,
  ProviderCode.GCP,
  ProviderCode.AZU,
  ProviderCode.OCI
];

/** One row per provider used by the universe, in first-seen order across clusters. */
export const getProviderUpgradeRows = <P extends ProviderLike>(
  clusters: ClusterLike[],
  providers: P[]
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
      if (!provider) {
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
          upgradable: CLOUD_CODES.includes(provider.code)
        });
      }
    });
  });
  return [...rows.values()];
};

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
