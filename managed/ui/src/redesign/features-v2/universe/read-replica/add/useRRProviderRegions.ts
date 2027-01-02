import { useMemo } from 'react';
import { useQuery } from 'react-query';
import {
  ClusterSpecClusterType,
  UniverseRespResponse
} from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import { Region } from '@app/redesign/features/universe/universe-form/utils/dto';
import { api, QUERY_KEY } from '@app/redesign/features/universe/universe-form/utils/api';
import { getClusterByType, getClusterProviderUuids } from '../../edit-universe/EditUniverseUtils';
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
  /** yb.ui.feature_flags.enable_multi_provider_ui; gates every multi-provider path. */
  enableMultiProviderUi: boolean;
};

/**
 * Regions of every provider on the universe, for read-replica placement. A provider attached to
 * the universe without primary nodes ("not in use") is included: that is how a read replica lands
 * in a new cloud. With the multi-provider UI off only the first provider is offered, which is the
 * single-provider behaviour.
 *
 * An existing read replica without provider_specs keeps to its own provider: the v2 edit mapper
 * can't add provider_specs to a cluster whose stored intent has none (getProviderSpecification
 * throws), so offering another cloud would fail on submit.
 */
export const useRRProviderRegions = (
  universeData: UniverseRespResponse | undefined
): RRProviderRegions => {
  const primary = universeData
    ? getClusterByType(universeData, ClusterSpecClusterType.PRIMARY)
    : undefined;
  const { enableMultiProviderUi, isRuntimeConfigLoading } = useRuntimeConfigValues();
  const readReplica = universeData
    ? getClusterByType(universeData, ClusterSpecClusterType.ASYNC)
    : undefined;
  const allProviders = useUniverseProviders(primary, Boolean(primary));
  const providers = useMemo(() => {
    if (!enableMultiProviderUi) return allProviders.slice(0, 1);
    if (readReplica && !readReplica.provider_specs?.length) {
      const own = getClusterProviderUuids(readReplica);
      const ownProviders = allProviders.filter((p) => own.includes(p.uuid));
      return ownProviders.length ? ownProviders : allProviders.slice(0, 1);
    }
    return allProviders;
  }, [allProviders, enableMultiProviderUi, readReplica]);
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
    isMultiProvider: providers.length > 1,
    enableMultiProviderUi
  };
};
