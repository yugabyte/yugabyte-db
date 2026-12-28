import { useMemo } from 'react';
import { useQuery } from 'react-query';
import { ClusterSpec } from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import {
  CREATE_UNIVERSE_PROVIDERS_QUERY_KEY,
  fetchCreateUniverseProviders
} from '../../create-universe/helpers/generalSettingsDefaults';
import { getUniverseProviders } from './providerEditUtils';

/** The cluster's providers, with codes and names resolved from the customer's provider list. */
export const useUniverseProviders = (cluster: ClusterSpec | undefined, enabled = true) => {
  const { data: providerList } = useQuery(
    CREATE_UNIVERSE_PROVIDERS_QUERY_KEY,
    fetchCreateUniverseProviders,
    { enabled }
  );
  return useMemo(() => getUniverseProviders(cluster, providerList), [cluster, providerList]);
};
