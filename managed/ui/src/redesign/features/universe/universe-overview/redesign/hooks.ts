// Copyright YugabyteDB, Inc.

import { useQueries, useQuery } from 'react-query';
import { api, instanceTypeQueryKey } from '../../../../helpers/api';
import { NodeType } from './utils';

export const useProviders = () => {
  const { data } = useQuery(['overviewProviders'], () => api.fetchProviderList()); // ['providers'] is shared with callers caching the raw axios response
  return (data ?? []) as any[];
};

// Looks up numCores/memSizeGB for each node's instance type; react-query dedupes per provider.
export const useInstanceSpecs = (nodeTypes: NodeType[]) => {
  const providerUUIDs = Array.from(new Set(nodeTypes.map((n) => n.providerUUID)));
  const results = useQueries(
    providerUUIDs.map((uuid) => ({
      queryKey: instanceTypeQueryKey.provider(uuid),
      queryFn: () => api.fetchInstanceTypes(uuid)
    }))
  );
  const specOf = (n: NodeType) =>
    results[providerUUIDs.indexOf(n.providerUUID)]?.data?.find(
      (t) => t.instanceTypeCode === n.instanceType
    );
  const loaded = results.every((r) => r.data);
  return { specOf, loaded };
};
