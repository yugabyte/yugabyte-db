import { useEditUniverse } from '@app/v2/api/universe/universe';
import { buildAddProviderSpec } from './providerEditUtils';

export class ProviderRemovalNotSupportedError extends Error {
  constructor() {
    super('Removing a provider is not supported by the API yet');
    this.name = 'ProviderRemovalNotSupportedError';
  }
}

export const useAddProvider = (universeUUID?: string) => {
  const editUniverse = useEditUniverse();
  /** Adds one or more providers to the cluster in a single edit task. */
  const addProvider = (clusterUUID: string, providerUUIDs: string | string[]) =>
    editUniverse.mutateAsync({
      uniUUID: universeUUID!,
      data: {
        expected_universe_version: -1,
        clusters: [
          {
            uuid: clusterUUID,
            provider_specs: ([] as string[]).concat(providerUUIDs).map(buildAddProviderSpec)
          }
        ]
      }
    });
  return { addProvider, isLoading: editUniverse.isLoading };
};

/**
 * The only code that knows how a provider is removed. The v2 edit API merges provider_specs
 * and never drops one, so this rejects until the backend adds removal; callers show a toast.
 */
export const removeProviderFromUniverse = async (
  _universeUUID: string,
  _clusterUUID: string,
  _providerUUID: string
): Promise<{ task_uuid?: string }> => {
  throw new ProviderRemovalNotSupportedError();
};

/**
 * Remove runs first so nothing is sent while removal is unsupported, and so a cluster never
 * holds both configs of one cloud. Only Not-in-use providers can be switched, so the cluster
 * has no nodes on the old config while it is briefly gone.
 */
export const switchProviderConfig = async (
  universeUUID: string,
  clusterUUID: string,
  oldProviderUUID: string,
  newProviderUUID: string,
  addProvider: (clusterUUID: string, providerUUID: string) => Promise<{ task_uuid?: string }>
) => {
  await removeProviderFromUniverse(universeUUID, clusterUUID, oldProviderUUID);
  return addProvider(clusterUUID, newProviderUUID);
};
