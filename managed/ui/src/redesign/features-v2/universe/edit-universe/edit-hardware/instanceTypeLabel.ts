import pluralize from 'pluralize';
import { useQuery } from 'react-query';
import { QUERY_KEY, api } from '../../../../features/universe/universe-form/utils/api';
import { InstanceType } from '../../../../features/universe/universe-form/utils/dto';

/** "c4.xlarge (4 cores, 7.5GB RAM)"; just the code when the provider doesn't list its size. */
export const formatInstanceTypeLabel = (
  instanceTypes: InstanceType[] | undefined,
  instanceTypeCode?: string | null
): string => {
  if (!instanceTypeCode) return '-';
  const match = instanceTypes?.find((item) => item.instanceTypeCode === instanceTypeCode);
  if (!match) return instanceTypeCode;
  if (match.numCores && match.memSizeGB) {
    return `${match.instanceTypeCode} (${pluralize('core', match.numCores, true)}, ${match.memSizeGB}GB RAM)`;
  }
  return match.instanceTypeCode;
};

/** A provider's instance types; shares its cache entry with the Edit Hardware review modal. */
export const useProviderInstanceTypes = (providerUuid?: string) =>
  useQuery(
    [QUERY_KEY.getInstanceTypes, providerUuid, 'edit-hardware-review'],
    () => api.getInstanceTypes(providerUuid, []),
    { enabled: !!providerUuid }
  ).data;
