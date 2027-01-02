import type { UniverseResourcesPerProvider } from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';

function hourlyPrice(
  resources: UniverseResourcesPerProvider | undefined,
  providerUuid: string
): number | undefined {
  const raw = resources?.resources_per_provider?.[providerUuid]?.price_per_hour;
  const value = typeof raw === 'number' ? raw : Number(raw);
  return raw === null || raw === undefined || !Number.isFinite(value) ? undefined : value;
}

/**
 * Hourly cost per provider across the primary and the read replica, in the order given. A
 * provider with no price in either response gets undefined, so the row shows a dash, not $0.
 */
export function sumHourlyCostByProvider(
  providerUuids: string[],
  primary: UniverseResourcesPerProvider | undefined,
  readReplica: UniverseResourcesPerProvider | undefined
): { providerUuid: string; hourly: number | undefined }[] {
  return providerUuids.map((providerUuid) => {
    const prices = [hourlyPrice(primary, providerUuid), hourlyPrice(readReplica, providerUuid)];
    const known = prices.filter((p): p is number => p !== undefined);
    return {
      providerUuid,
      hourly: known.length ? known.reduce((a, b) => a + b, 0) : undefined
    };
  });
}
