import { useRef } from 'react';
import { useQuery } from 'react-query';
import { api } from '@app/redesign/helpers/api';
import { Region } from '@app/redesign/helpers/dtos';

/**
 * Regions of every provider on the universe's primary cluster.
 *
 * Adding or removing a provider changes the query key. Once regions have loaded, this keeps
 * returning the last loaded set until the current set arrives, so the caller never has to drop
 * back to a full-page spinner (which would unmount the tabs and their pending-change state).
 * react-query's keepPreviousData covers only the loading case: it drops the old data once the
 * new key's fetch fails, so the last loaded set is kept here as well.
 *
 * isStale is true whenever providerRegions isn't the current provider set's: while it loads,
 * and after its fetch fails.
 */
export const useProviderRegions = (
  universeUUID: string,
  providerUUIDs: string[],
  enabled: boolean
) => {
  const { data, isError, isPreviousData } = useQuery(
    [universeUUID, 'providerRegions', providerUUIDs.join(',')],
    () =>
      Promise.all(providerUUIDs.map((uuid) => api.fetchProviderRegions(uuid))).then((results) =>
        results.flat()
      ),
    { enabled: enabled && providerUUIDs.length > 0, keepPreviousData: true }
  );

  const lastLoaded = useRef<{ universeUUID: string; regions: Region[] }>();
  if (data && !isPreviousData) {
    lastLoaded.current = { universeUUID, regions: data };
  }
  const kept =
    lastLoaded.current?.universeUUID === universeUUID ? lastLoaded.current.regions : undefined;

  return {
    providerRegions: data ?? kept,
    isStale: isPreviousData || (!data && !!kept),
    isError
  };
};
