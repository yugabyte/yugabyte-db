import * as Yup from 'yup';
import { OnPremNodeState } from '../../../../../../helpers/dtos';
import { ProviderNode } from '../../../../../../utils/dtos';
import { NodeAvailabilityProps, Zone } from '../dtos';
import { AVAILABILITY_ZONES_BY_PROVIDER } from '../../../fields/FieldNames';
import { ValidationArgs } from './common';
import { parseScopedRegionKey } from '../../../helpers/nodesByProvider';

export type OnPremValidationContext = {
  isOnPrem: boolean;
  freeNodesByAzUuid?: Record<string, number>;
  isOnPremNodesLoaded: boolean;
  /** A node-list request failed; free-node counts are unknown, not zero. */
  isOnPremNodesError?: boolean;
  /** Multi-provider: only zones of these providers are checked against the pool. */
  onPremProviderUuids?: string[];
  /** Dedicated masters to place; each needs a free node on top of the tservers. */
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

/**
 * Dedicated masters need free nodes on top of the tservers. YBA (`getIdealMasterAlloc`) gives every
 * AZ one master once there are at least as many masters as AZs, then places the rest wherever free
 * nodes remain, so: each AZ needs its tservers plus that one guaranteed master, and the leftover
 * masters must fit in the free nodes still unused across the checked AZs.
 * shortcut: with fewer masters than AZs the backend's region-first choice is not mirrored (only the
 * total is checked), and the leftover check is skipped when AZs of other providers share the
 * universe, since the backend may place masters there. Mirror getIdealMasterAlloc if that matters.
 */
export function findFirstOnPremNodeViolation(
  availabilityZones: NodeAvailabilityProps['availabilityZones'],
  freeNodesByAzUuid: Record<string, number>,
  { onPremProviderUuids, masterCount = 0 }: OnPremCheckOptions = {}
): OnPremNodeViolation | null {
  const placed = (z: Zone) => !!z.uuid && typeof z.nodeCount === 'number' && z.nodeCount >= 1;
  const azCount = Object.values(availabilityZones).flat().filter(placed).length;
  const guaranteedPerAz = masterCount >= azCount ? 1 : 0;

  const checked: { zone: Zone; regionCode: string; index: number; free: number }[] = [];
  for (const [key, zones] of Object.entries(availabilityZones)) {
    const { providerUuid } = parseScopedRegionKey(key);
    if (onPremProviderUuids && (!providerUuid || !onPremProviderUuids.includes(providerUuid))) {
      continue;
    }
    zones.forEach((zone, index) => {
      if (placed(zone)) {
        checked.push({ zone, regionCode: key, index, free: freeNodesByAzUuid[zone.uuid] ?? 0 });
      }
    });
  }

  const violation = (c: (typeof checked)[number], requested: number): OnPremNodeViolation => ({
    az_name: c.zone.name || c.zone.uuid,
    requested_count: requested,
    free_count: c.free,
    region_code: c.regionCode,
    zone_index: c.index
  });

  const leftoverMasters = masterCount - guaranteedPerAz * azCount;
  // With a single AZ the leftover masters can only land there, so they are part of its need.
  const singleAzExtra = azCount === 1 && checked.length === 1 ? Math.max(leftoverMasters, 0) : 0;

  for (const c of checked) {
    const needed = c.zone.nodeCount + guaranteedPerAz + singleAzExtra;
    if (needed > c.free) return violation(c, needed);
  }

  if (leftoverMasters > 0 && checked.length === azCount) {
    const slack = checked.map((c) => c.free - c.zone.nodeCount - guaranteedPerAz);
    const totalSlack = slack.reduce((a, b) => a + b, 0);
    if (totalSlack < leftoverMasters) {
      // Report the AZ with the least room, as needing the whole shortfall on top of what it has.
      const tightest = checked.reduce((m, c, i) => (slack[i] < slack[m.i] ? { c, i } : m), {
        c: checked[0],
        i: 0
      }).c;
      return violation(tightest, tightest.free + (leftoverMasters - totalSlack));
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

  if (onPremContext.isOnPremNodesError) {
    fieldErrors.push(createError({ path, message: 'errMsg.onPremNodesLoadFailed' }));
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
  // while an on-prem provider has no AZ placed at all.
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
    // Multi-provider keys are `${providerUuid}:${code}`; Zone.tsx reads the by-provider path.
    const { providerUuid, regionCode } = parseScopedRegionKey(violation.region_code);
    const zonePath = providerUuid
      ? `${AVAILABILITY_ZONES_BY_PROVIDER}.${providerUuid}.${regionCode}`
      : `availabilityZones.${regionCode}`;
    fieldErrors.push(
      createError({
        path: `${zonePath}.${violation.zone_index}.nodeCount`,
        message: 'errMsg.onPremFreeNodesExceeded'
      })
    );
  }

  return fieldErrors;
}
