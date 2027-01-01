import { useMemo } from 'react';
import { useQuery } from 'react-query';
import {
  ClusterSpecClusterType,
  UniverseRespResponse
} from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import { Region } from '@app/redesign/features/universe/universe-form/utils/dto';
import { api, QUERY_KEY } from '@app/redesign/features/universe/universe-form/utils/api';
import { getClusterByType } from '../../edit-universe/EditUniverseUtils';
import { useUniverseProviders } from '../../edit-universe/edit-provider/useUniverseProviders';
import { UniverseProvider } from '../../edit-universe/edit-provider/providerEditUtils';
import { useRuntimeConfigValues } from '../../create-universe/helpers/utils';

/** A region the read replica can be placed in, tagged with the provider it belongs to. */
export type RRRegion = Region & { providerUuid: string; providerCode?: string };

export type RRProviderRegions = {
  /** Providers the read replica may use, in the primary's provider order. */
  providers: UniverseProvider[];
  regions: RRRegion[];
  isLoading: boolean;
  isMultiProvider: boolean;
};

/**
 * Regions of every provider on the universe, for read-replica placement. A provider attached to
 * the universe without primary nodes ("not in use") is included: that is how a read replica lands
 * in a new cloud. With the multi-provider UI off only the first provider is offered, which is the
 * single-provider behaviour.
 */
export const useRRProviderRegions = (
  universeData: UniverseRespResponse | undefined
): RRProviderRegions => {
  const primary = universeData
    ? getClusterByType(universeData, ClusterSpecClusterType.PRIMARY)
    : undefined;
  const { enableMultiProviderUi, isRuntimeConfigLoading } = useRuntimeConfigValues();
  const allProviders = useUniverseProviders(primary, Boolean(primary));
  const providers = useMemo(
    () => (enableMultiProviderUi ? allProviders : allProviders.slice(0, 1)),
    [allProviders, enableMultiProviderUi]
  );
  const providerKey = providers.map((p) => `${p.uuid}:${p.code ?? ''}`).join(',');

  const { data: regions = [], isLoading } = useQuery(
    [QUERY_KEY.getRegionsList, 'readReplica', providerKey],
    () =>
      Promise.all(
        providers.map((provider) =>
          api.getRegionsList(provider.uuid).then((list: Region[]) =>
            list.map(
              (region): RRRegion => ({
                ...region,
                providerUuid: provider.uuid,
                providerCode: provider.code
              })
            )
          )
        )
      ).then((lists) => lists.flat()),
    { enabled: providers.length > 0 && !isRuntimeConfigLoading }
  );

  return {
    providers,
    regions,
    isLoading: isLoading || isRuntimeConfigLoading || (!!primary && providers.length === 0),
    isMultiProvider: providers.length > 1
  };
};
