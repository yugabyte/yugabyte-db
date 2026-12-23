import * as Yup from 'yup';
import { OnPremNodeState } from '../../../../../../helpers/dtos';
import { ProviderNode } from '../../../../../../utils/dtos';
import { NodeAvailabilityProps } from '../dtos';
import { ValidationArgs } from './common';

export type OnPremValidationContext = {
  isOnPrem: boolean;
  freeNodesByAzUuid?: Record<string, number>;
  isOnPremNodesLoaded: boolean;
  /** Multi-provider: only zones of these providers are checked against the pool. */
  onPremProviderUuids?: string[];
  /** Dedicated masters to place (one per AZ, wrapping); each needs a free node on top of the tservers. */
  masterCount?: number;
};

export type OnPremCheckOptions = Pick<OnPremValidationContext, 'onPremProviderUuids' | 'masterCount'>;

export type OnPremNodeViolation = {
  az_name: string;
  requested_count: number;
  free_count: number;
  region_code: string;
  zone_index: number;
};

export function computeFreeNodesByAzUuid(nodes: ProviderNode[]): Record<string, number> {
  const counts: Record<string, number> = {};
  for (const node of nodes) {
    if (node.state !== OnPremNodeState.FREE || !node.zoneUuid) {
      continue;
    }
    counts[node.zoneUuid] = (counts[node.zoneUuid] ?? 0) + 1;
  }
  return counts;
}

export function findFirstOnPremNodeViolation(
  availabilityZones: NodeAvailabilityProps['availabilityZones'],
  freeNodesByAzUuid: Record<string, number>,
  { onPremProviderUuids, masterCount = 0 }: OnPremCheckOptions = {}
): OnPremNodeViolation | null {
  // Keys are `${providerUuid}:${regionCode}` in multi-provider mode; masters are placed one per
  // AZ across all providers, so count AZs before filtering.
  const allZones = Object.values(availabilityZones)
    .flat()
    .filter((z) => typeof z.nodeCount === 'number' && z.nodeCount >= 1);
  const azCount = allZones.length;
  for (const [regionCode, zones] of Object.entries(availabilityZones)) {
    const providerUuid = regionCode.includes(':') ? regionCode.split(':')[0] : undefined;
    const skip = onPremProviderUuids && (!providerUuid || !onPremProviderUuids.includes(providerUuid));
    for (let index = 0; index < zones.length; index += 1) {
      const zone = zones[index];
      if (!zone.uuid || typeof zone.nodeCount !== 'number' || zone.nodeCount < 1) {
        continue;
      }
      if (skip) continue;
      const azPosition = allZones.indexOf(zone);
      const masters =
        azCount > 0
          ? Math.floor(masterCount / azCount) + (azPosition < masterCount % azCount ? 1 : 0)
          : 0;
      const needed = zone.nodeCount + masters;
      const freeCount = freeNodesByAzUuid[zone.uuid] ?? 0;
      if (needed > freeCount) {
        return {
          az_name: zone.name || zone.uuid,
          requested_count: needed,
          free_count: freeCount,
          region_code: regionCode,
          zone_index: index
        };
      }
    }
  }
  return null;
}

export function validateOnPremFreeNodesPerAz({
  availabilityZones,
  path,
  createError,
  onPremContext
}: ValidationArgs & { onPremContext?: OnPremValidationContext }): Yup.ValidationError[] {
  const fieldErrors: Yup.ValidationError[] = [];
  if (!onPremContext?.isOnPrem) {
    return fieldErrors;
  }

  if (!onPremContext.isOnPremNodesLoaded) {
    fieldErrors.push(
      createError({
        path,
        message: 'errMsg.onPremNodesLoading'
      })
    );
    return fieldErrors;
  }

  // Multi-provider: the AZ-count rules are global, so another provider can fill the slots
  // while an on-prem provider with no free nodes ends up with no AZ at all.
  const hasEmptyOnPremProvider = (onPremContext.onPremProviderUuids ?? []).some(
    (uuid) =>
      !Object.entries(availabilityZones).some(
        ([key, zones]) =>
          key.startsWith(`${uuid}:`) && zones.some((zone) => (zone.nodeCount ?? 0) >= 1)
      )
  );
  if (hasEmptyOnPremProvider) {
    fieldErrors.push(createError({ path, message: 'errMsg.onPremNoNodes' }));
    return fieldErrors;
  }

  const freeNodesByAzUuid = onPremContext.freeNodesByAzUuid ?? {};
  const violation = findFirstOnPremNodeViolation(availabilityZones, freeNodesByAzUuid, onPremContext);
  if (violation) {
    fieldErrors.push(
      createError({
        path,
        message: 'errMsg.onPremFreeNodesExceeded'
      })
    );
    fieldErrors.push(
      createError({
        path: `availabilityZones.${violation.region_code}.${violation.zone_index}.nodeCount`,
        message: 'errMsg.onPremFreeNodesExceeded'
      })
    );
  }

  return fieldErrors;
}
