import { find, keys, values } from 'lodash';
import { NodeAvailabilityProps } from '../steps/nodes-availability/dtos';
import {
  FaultToleranceType,
  ResilienceAndRegionsProps,
  ResilienceFormMode,
  ResilienceType
} from '../steps/resilence-regions/dtos';
import { AvailabilityZone, Region } from '../../../../helpers/dtos';
import {
  FAULT_TOLERANCE_TYPE,
  REGIONS_FIELD,
  REPLICATION_FACTOR,
  RESILIENCE_FORM_MODE,
  RESILIENCE_TYPE
} from '../fields/FieldNames';
import { getFaultToleranceNeeded, getEffectiveReplicationFactorForResilience } from './resilienceReplication';
import { PlacementRegion } from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import { AZ_NOT_PREFERRED } from '../helpers/constants';
import { getEffectiveAvailabilityZones, parseScopedRegionKey } from '../helpers/nodesByProvider';

/** Resolves an AZ-map key: `${providerUuid}:${code}` (multi-provider) or a bare region code. */
export const findRegionForAzKey = <R extends { code: string; providerUuid?: string }>(
  regions: R[],
  key: string
): R | undefined => {
  const { providerUuid, regionCode } = parseScopedRegionKey(key);
  const scoped = providerUuid
    ? regions.find((r) => r.providerUuid === providerUuid && r.code === regionCode)
    : undefined;
  return scoped ?? regions.find((r) => r.code === key);
};

export const getNodeCount = (availabilityZones: NodeAvailabilityProps['availabilityZones']) => {
  if (keys(availabilityZones).length === 0) {
    return 0;
  }
  return Object.values(availabilityZones).reduce((total, zones) => {
    return total + zones.reduce((sum, zone) => sum + zone.nodeCount, 0);
  }, 0);
};

export type DedicatedTserverMasterCounts = {
  tserver: number;
  master: number;
  total: number;
};

/**
 * Display counts when dedicated nodes is enabled (user toggle).
 * Masters equal effective RF; tservers are AZ node sums (or 1 for single-node).
 * Returns null when dedicated nodes is off — same gate as DedicatedNodes UI (not K8s effective dedicated).
 */
export const getDedicatedTserverMasterCounts = (
  resilienceAndRegionsSettings: ResilienceAndRegionsProps | undefined,
  nodesAvailabilitySettings: NodeAvailabilityProps | undefined,
  nodesByProvider?: Record<string, NodeAvailabilityProps> | null
): DedicatedTserverMasterCounts | null => {
  if (!nodesAvailabilitySettings?.useDedicatedNodes || !resilienceAndRegionsSettings) {
    return null;
  }

  const availabilityZones = getEffectiveAvailabilityZones(
    nodesAvailabilitySettings,
    nodesByProvider
  );
  const tserver =
    resilienceAndRegionsSettings.resilienceType === ResilienceType.SINGLE_NODE
      ? 1
      : getNodeCount(availabilityZones);
  const master = getEffectiveReplicationFactorForResilience(
    resilienceAndRegionsSettings,
    nodesAvailabilitySettings
  );

  return { tserver, master, total: tserver + master };
};

export const getNodeCountNeeded = (
  totalNodesCount: number,
  totalRegions: number,
  regionIndex: number
) => {
  const base = Math.floor(totalNodesCount / totalRegions);
  const extra = regionIndex < totalNodesCount % totalRegions ? 1 : 0;
  return base + extra;
};

export const assignRegionsAZNodeByReplicationFactor = (
  resilienceAndRegionsSettings: ResilienceAndRegionsProps
): NodeAvailabilityProps['availabilityZones'] => {
  const {
    regions = [],
    resilienceFactor,
    resilienceType,
    faultToleranceType,
    singleAvailabilityZone
  } = resilienceAndRegionsSettings;

  if (resilienceType === ResilienceType.SINGLE_NODE) {
    const singleZone: Region | AvailabilityZone | undefined = singleAvailabilityZone
      ? regions[0]?.zones.find((region) => region.code === singleAvailabilityZone)
      : regions[0];
    if (singleZone && regions[0]) {
      return {
        [regions[0].code]: [
          {
            ...singleZone,
            nodeCount: 1,
            preffered: AZ_NOT_PREFERRED
          }
        ]
      };
    }
    return {};
  }

  // None and node-level resilience: only the first region and a single AZ (same placement shape).
  if (
    faultToleranceType === FaultToleranceType.NONE ||
    faultToleranceType === FaultToleranceType.NODE_LEVEL
  ) {
    const firstRegion = regions[0];
    const singleZone = firstRegion?.zones?.[0];
    if (!firstRegion || !singleZone) {
      return {};
    }
    const nodeCount =
      faultToleranceType === FaultToleranceType.NODE_LEVEL
        ? getFaultToleranceNeeded(resilienceFactor)
        : 1;
    return {
      [firstRegion.code]: [
        {
          ...singleZone,
          nodeCount,
          preffered: AZ_NOT_PREFERRED
        }
      ]
    };
  }

  const updatedRegions: NodeAvailabilityProps['availabilityZones'] = {};

  const faultToleranceNeeded = getFaultToleranceNeeded(resilienceFactor);

  if (faultToleranceType === FaultToleranceType.AZ_LEVEL) {
    // AZ-level defaults: split required AZs across regions (same remainder pattern as
    // getNodeCountNeeded), then spill forward when a region has fewer zones than its target.
    const selectedZonesByRegion: NodeAvailabilityProps['availabilityZones'] = {};
    const regionCount = regions.length;
    const N = faultToleranceNeeded;

    regions.forEach((region) => {
      selectedZonesByRegion[region.code] = [];
    });

    regions.forEach((region, index) => {
      const targetAzs = getNodeCountNeeded(N, regionCount, index);
      const toTake = Math.min(targetAzs, region.zones.length);
      for (let i = 0; i < toTake; i++) {
        selectedZonesByRegion[region.code].push({
          ...region.zones[i],
          nodeCount: 1, // placeholder; distributed below.
          preffered: AZ_NOT_PREFERRED
        });
      }
    });

    let selectedAzCount = values(selectedZonesByRegion).reduce(
      (sum, zones) => sum + zones.length,
      0
    );

    while (selectedAzCount < N) {
      let progressed = false;
      for (const region of regions) {
        if (selectedAzCount >= N) break;
        const already = selectedZonesByRegion[region.code].length;
        if (already >= region.zones.length) continue;
        const zoneIndex = already;
        selectedZonesByRegion[region.code].push({
          ...region.zones[zoneIndex],
          nodeCount: 1,
          preffered: AZ_NOT_PREFERRED
        });
        selectedAzCount += 1;
        progressed = true;
        break;
      }
      if (!progressed) break;
    }

    if (selectedAzCount === 0) {
      return selectedZonesByRegion;
    }

    let nodesRemaining = faultToleranceNeeded;
    values(selectedZonesByRegion).forEach((zones) => {
      zones.forEach((zone) => {
        zone.nodeCount = 1;
        nodesRemaining -= 1;
      });
    });

    // Distribute any remaining nodes one-by-one in stable order.
    while (nodesRemaining > 0) {
      let assignedInPass = false;
      values(selectedZonesByRegion).forEach((zones) => {
        zones.forEach((zone) => {
          if (nodesRemaining <= 0) return;
          zone.nodeCount += 1;
          nodesRemaining -= 1;
          assignedInPass = true;
        });
      });
      if (!assignedInPass) break;
    }

    return selectedZonesByRegion;
  }

  // Region-level: exactly one AZ per region; put that region's full node share on it.
  // (Spreading nodes across every zone in the region created multiple AZs — wrong for REGION_LEVEL.)
  if (faultToleranceType === FaultToleranceType.REGION_LEVEL) {
    regions.forEach((region, index) => {
      const nodeCount = getNodeCountNeeded(faultToleranceNeeded, regions.length, index);
      const zone = region.zones?.[0];
      if (!zone || nodeCount <= 0) {
        updatedRegions[region.code] = [];
        return;
      }
      updatedRegions[region.code] = [
        {
          ...zone,
          nodeCount,
          preffered: AZ_NOT_PREFERRED
        }
      ];
    });
    return updatedRegions;
  }

  values(regions).forEach((region, index) => {
    const nodeCount = getNodeCountNeeded(faultToleranceNeeded, regions.length, index);

    updatedRegions[region.code] = [];

    region.zones.forEach((zone, index) => {
      const nodesNeededForAZ = Math.floor(nodeCount / region.zones.length);

      const remainder = nodeCount % region.zones.length;

      const nodeCountForAz = nodesNeededForAZ + (index < remainder ? 1 : 0);

      if (nodeCountForAz === 0) return;

      updatedRegions[region.code].push({
        ...zone,
        nodeCount: nodeCountForAz,
        preffered: AZ_NOT_PREFERRED
      });
    });
  });

  return updatedRegions;
};

export type ExpertNodesStepDefaultPlacement = {
  replicationFactor: number;
  availabilityZones: NodeAvailabilityProps['availabilityZones'];
};

const EXPERT_SINGLE_REGION_DEFAULT_RF = 3;
const EXPERT_RF_OPTIONS_BASE = [1, 3, 5, 7] as const;
const EXPERT_DEFAULT_RFS_BASE = [3, 5, 7] as const;
const EXPERT_RF_9 = 9;

/** Expert RF segmented-control options. Keeps RF 9 visible when current RF is 9 even if the flag is off. */
export function getExpertRfOptions(enablePrimaryRf9: boolean, currentRf?: number): number[] {
  const options: number[] = enablePrimaryRf9
    ? [...EXPERT_RF_OPTIONS_BASE, EXPERT_RF_9]
    : [...EXPERT_RF_OPTIONS_BASE];
  if (currentRf === EXPERT_RF_9 && !options.includes(EXPERT_RF_9)) {
    options.push(EXPERT_RF_9);
  }
  return options;
}

/** Multi-region default RF ladder used by expert empty-zone placement. */
export function getExpertDefaultRfs(enablePrimaryRf9: boolean): readonly number[] {
  return enablePrimaryRf9 ? [...EXPERT_DEFAULT_RFS_BASE, EXPERT_RF_9] : EXPERT_DEFAULT_RFS_BASE;
}

export function maxExpertRfOption(enablePrimaryRf9: boolean, currentRf?: number): number {
  const options = getExpertRfOptions(enablePrimaryRf9, currentRf);
  return options[options.length - 1] ?? 7;
}

function expertMultiRegionRfAndAzCount(
  regionCount: number,
  enablePrimaryRf9: boolean,
  multiProvider = false
): { rf: number; azCount: number } | null {
  const rf = getExpertDefaultRfs(enablePrimaryRf9).find((v) => v >= regionCount);
  if (rf === undefined) return null;
  // Multi-provider rejects node-level placement, so span RF AZs (where regions have zones)
  // instead of one AZ per region.
  const azCount = regionCount === 2 || multiProvider ? rf : regionCount;
  return { rf, azCount };
}

function pickZonesRoundRobin(
  regions: ResilienceAndRegionsProps[typeof REGIONS_FIELD],
  azCount: number
): NodeAvailabilityProps['availabilityZones'] {
  const result: NodeAvailabilityProps['availabilityZones'] = {};
  const usedSlots = new Map<string, number>();

  regions.forEach((r) => {
    result[r.code] = [];
    usedSlots.set(r.code, 0);
  });

  let added = 0;
  let rIdx = 0;
  const maxIter = Math.max(azCount * regions.length * 20, 100);
  let iter = 0;

  while (added < azCount && iter < maxIter) {
    iter += 1;
    const region = regions[rIdx % regions.length];
    rIdx += 1;
    const used = usedSlots.get(region.code) ?? 0;
    // Expert mode defaults should not pre-select AZ names; create empty AZ slots
    // and let users choose specific AZs.
    if (used >= region.zones.length) continue;
    usedSlots.set(region.code, used + 1);
    result[region.code].push({
      name: '',
      uuid: '',
      nodeCount: 1,
      preffered: AZ_NOT_PREFERRED
    });
    added += 1;
  }

  return result;
}

function distributeNodesUntilTotalAtLeastRf(
  availabilityZones: NodeAvailabilityProps['availabilityZones'],
  rf: number
): void {
  const entries: { code: string; zi: number }[] = [];
  Object.entries(availabilityZones).forEach(([code, zones]) => {
    zones.forEach((_, zi) => entries.push({ code, zi }));
  });
  if (entries.length === 0) return;

  let total = entries.reduce(
    (s, e) => s + availabilityZones[e.code][e.zi].nodeCount,
    0
  );
  let i = 0;
  const maxBoost = rf * entries.length + 20;
  let boost = 0;
  while (total < rf && boost < maxBoost) {
    const e = entries[i % entries.length];
    availabilityZones[e.code][e.zi].nodeCount += 1;
    total += 1;
    i += 1;
    boost += 1;
  }
}

/**
 * Decrements per-AZ node counts (never below 1) until total nodes are at most `rf`.
 * Mutates `availabilityZones`. Picks decrements from zones with the highest preferred rank
 * among zones with more than one node; tie-breaks by larger nodeCount, region code, then index.
 */
export function reduceExpertNodeCountsToAtMostRf(
  availabilityZones: NodeAvailabilityProps['availabilityZones'],
  rf: number
): void {
  let total = getNodeCount(availabilityZones);
  const maxIter = Math.max(total * 50, 100);
  let iter = 0;

  while (total > rf && iter < maxIter) {
    iter += 1;
    let best: {
      regionCode: string;
      zi: number;
      preferred: number;
      nodeCount: number;
    } | null = null;

    for (const regionCode of Object.keys(availabilityZones)) {
      const zones = availabilityZones[regionCode];
      if (!zones?.length) continue;
      for (let zi = 0; zi < zones.length; zi += 1) {
        const zone = zones[zi];
        const nc = zone.nodeCount;
        if (typeof nc !== 'number' || nc <= 1) {
          continue;
        }
        const preferred =
          typeof zone.preffered === 'number' ? zone.preffered : AZ_NOT_PREFERRED;

        if (!best) {
          best = { regionCode, zi, preferred, nodeCount: nc };
          continue;
        }
        if (preferred > best.preferred) {
          best = { regionCode, zi, preferred, nodeCount: nc };
          continue;
        }
        if (preferred < best.preferred) {
          continue;
        }
        if (nc > best.nodeCount) {
          best = { regionCode, zi, preferred, nodeCount: nc };
          continue;
        }
        if (nc < best.nodeCount) {
          continue;
        }
        if (regionCode > best.regionCode) {
          best = { regionCode, zi, preferred, nodeCount: nc };
          continue;
        }
        if (regionCode < best.regionCode) {
          continue;
        }
        if (zi > best.zi) {
          best = { regionCode, zi, preferred, nodeCount: nc };
        }
      }
    }

    if (!best) {
      break;
    }

    availabilityZones[best.regionCode][best.zi].nodeCount -= 1;
    total -= 1;
  }
}

/**
 * Expert-mode defaults when landing on Nodes & availability with no prior zone selection.
 * Applies for AZ/region-level and NONE (edit RF=1 maps to NONE).
 * Callers with NODE_LEVEL should use {@link toExpertResilienceForDefaults} first.
 * Returns null when defaults do not apply.
 */
export function getExpertNodesStepDefaultPlacement(
  resilience: ResilienceAndRegionsProps,
  enablePrimaryRf9 = false,
  multiProvider = false
): ExpertNodesStepDefaultPlacement | null {
  if (resilience[RESILIENCE_FORM_MODE] !== ResilienceFormMode.EXPERT_MODE) {
    return null;
  }
  if (resilience[RESILIENCE_TYPE] !== ResilienceType.REGULAR) {
    return null;
  }
  const ft = resilience[FAULT_TOLERANCE_TYPE];
  if (
    ft !== FaultToleranceType.AZ_LEVEL &&
    ft !== FaultToleranceType.REGION_LEVEL &&
    ft !== FaultToleranceType.NONE
  ) {
    return null;
  }

  const regions = resilience[REGIONS_FIELD] ?? [];
  if (regions.length === 0) {
    return null;
  }

  if (regions.length === 1) {
    const region = regions[0];
    const zl = region.zones?.length ?? 0;
    if (zl === 0) {
      return null;
    }

    if (zl > 2) {
      const azToUse = Math.min(EXPERT_SINGLE_REGION_DEFAULT_RF, zl);
      const availabilityZones: NodeAvailabilityProps['availabilityZones'] = {
        [region.code]: region.zones.slice(0, azToUse).map((_, index) => ({
          name: '',
          uuid: '',
          nodeCount: 1,
          preffered: AZ_NOT_PREFERRED
        }))
      };
      distributeNodesUntilTotalAtLeastRf(availabilityZones, EXPERT_SINGLE_REGION_DEFAULT_RF);
      return { replicationFactor: EXPERT_SINGLE_REGION_DEFAULT_RF, availabilityZones };
    }

    return {
      replicationFactor: EXPERT_SINGLE_REGION_DEFAULT_RF,
      availabilityZones: {
        [region.code]: [
          {
            name: '',
            uuid: '',
            nodeCount: EXPERT_SINGLE_REGION_DEFAULT_RF,
            preffered: AZ_NOT_PREFERRED
          }
        ]
      }
    };
  }

  const spec = expertMultiRegionRfAndAzCount(regions.length, enablePrimaryRf9, multiProvider);
  if (!spec) {
    return null;
  }

  const availabilityZones = pickZonesRoundRobin(regions, spec.azCount);
  distributeNodesUntilTotalAtLeastRf(availabilityZones, spec.rf);

  return { replicationFactor: spec.rf, availabilityZones };
}

/**
 * Coerce resilience into expert-safe shape for default placement.
 * Expert UI never uses NODE_LEVEL; guided NODE_LEVEL would collapse to region[0].
 */
export function toExpertResilienceForDefaults(
  resilience: ResilienceAndRegionsProps
): ResilienceAndRegionsProps {
  return {
    ...resilience,
    [RESILIENCE_FORM_MODE]: ResilienceFormMode.EXPERT_MODE,
    [FAULT_TOLERANCE_TYPE]:
      resilience[FAULT_TOLERANCE_TYPE] === FaultToleranceType.NODE_LEVEL
        ? FaultToleranceType.AZ_LEVEL
        : resilience[FAULT_TOLERANCE_TYPE]
  };
}

/**
 * Expert empty-zone defaults only — never falls back to guided assign.
 * When expert tables do not apply, returns empty zones with the given RF.
 */
export function getExpertAvailabilityZonesOrEmpty(
  resilience: ResilienceAndRegionsProps,
  enablePrimaryRf9 = false,
  multiProvider = false
): ExpertNodesStepDefaultPlacement {
  const expertResilience = toExpertResilienceForDefaults(resilience);
  const placement = getExpertNodesStepDefaultPlacement(
    expertResilience,
    enablePrimaryRf9,
    multiProvider
  );
  if (placement) {
    return placement;
  }
  return {
    availabilityZones: {},
    replicationFactor: resilience.resilienceFactor ?? 1
  };
}

export type AzReplicationSlot = {
  nodeCount: number;
  regionUuid: string;
};

/**
 * Distributes cluster replication factor across AZ slots without exceeding each zone's node count.
 * Mirrors YBA PlacementInfoUtil.setPerAZRF (always sums to targetRf).
 */
export function distributeReplicationFactorAcrossAzs(
  slots: AzReplicationSlot[],
  targetRf: number
): number[] {
  if (slots.length === 0) {
    if (targetRf === 0) {
      return [];
    }
    throw new Error('Unable to place replicas across zones');
  }

  const replicationFactors = slots.map(() => 0);
  let placedReplicas = 0;

  const sortedIndices = slots
    .map((_, index) => index)
    .sort((a, b) => {
      const nodeDiff = slots[b].nodeCount - slots[a].nodeCount;
      return nodeDiff !== 0 ? nodeDiff : a - b;
    });

  const regionsWithReplicas = new Set<string>();
  for (const index of sortedIndices) {
    if (placedReplicas >= targetRf) {
      break;
    }
    const regionUuid = slots[index].regionUuid;
    if (!regionsWithReplicas.has(regionUuid)) {
      replicationFactors[index]++;
      placedReplicas++;
      regionsWithReplicas.add(regionUuid);
    }
  }

  for (const index of sortedIndices) {
    if (placedReplicas >= targetRf) {
      break;
    }
    if (replicationFactors[index] === 0) {
      replicationFactors[index]++;
      placedReplicas++;
    }
  }

  const activeIndices = sortedIndices.filter(
    (index) => replicationFactors[index] < slots[index].nodeCount
  );

  let roundRobinIdx = 0;
  const maxIter = targetRf * slots.length + 20;
  let iter = 0;
  while (placedReplicas < targetRf && activeIndices.length > 0 && iter < maxIter) {
    iter += 1;
    const slotIndex = activeIndices[roundRobinIdx % activeIndices.length];
    replicationFactors[slotIndex]++;
    placedReplicas++;

    if (replicationFactors[slotIndex] === slots[slotIndex].nodeCount) {
      const position = activeIndices.indexOf(slotIndex);
      if (position >= 0) {
        activeIndices.splice(position, 1);
      }
      if (activeIndices.length === 0) {
        break;
      }
      roundRobinIdx %= activeIndices.length;
    } else {
      roundRobinIdx += 1;
    }
  }

  if (placedReplicas < targetRf) {
    throw new Error('Unable to place replicas across zones');
  }

  return replicationFactors;
}

export type ExistingAz = {
  /** Stored values, sent back untouched when the user changes no Preferred value. */
  leader_affinity: boolean;
  leader_preference: number;
  /** Rank the edit form was seeded with. */
  rank: number;
};

export const getPlacementRegions = (
  resilienceAndRegionsSettings: ResilienceAndRegionsProps,
  availabilityZones?: NodeAvailabilityProps['availabilityZones'],
  nodesAvailability?: Pick<NodeAvailabilityProps, typeof REPLICATION_FACTOR>,
  /**
   * Edit flows pass the universe's AZs. If the user changed no Preferred value (and added no
   * ranked AZ), every AZ is sent with its stored leader_affinity / leader_preference so the
   * edit doesn't alter leader placement. Otherwise the layout is written the way create does:
   * leader_affinity true, leader_preference = the Preferred rank (omitted when 0).
   * Omitted in create flows, which keep their existing behavior.
   */
  existingAzs?: Map<string, ExistingAz>,
  /** Edit flows: an AZ outside the edited placement (another geo partition) is excluded. The backend decides on the merged placement. */
  excludedAzOutsideEdit = false
) => {
  const { resilienceType, resilienceFormMode } = resilienceAndRegionsSettings;

  const azs =
    availabilityZones ??
    (resilienceFormMode === ResilienceFormMode.EXPERT_MODE
      ? {}
      : assignRegionsAZNodeByReplicationFactor(resilienceAndRegionsSettings));

  // For single node, resilience factor should be 1 for the single AZ
  if (resilienceType === ResilienceType.SINGLE_NODE) {
    const region = resilienceAndRegionsSettings.regions[0];

    if (!region) {
      throw new Error(
        `Region with code ${resilienceAndRegionsSettings.singleAvailabilityZone} not found in resilience and regions settings`
      );
    }
    const az = find(region.zones, { code: resilienceAndRegionsSettings.singleAvailabilityZone });
    if (!az) {
      throw new Error(
        `AZ with code ${resilienceAndRegionsSettings.singleAvailabilityZone} not found in resilience and regions settings`
      );
    }
    return [
      {
        uuid: region.uuid,
        name: region.name,
        code: region.code,
        az_list: [
          {
            uuid: az.uuid,
            name: az!.name,
            num_nodes_in_az: 1,
            subnet: az!.subnet,
            leader_affinity: true,
            replication_factor: 1
          }
        ]
      }
    ];
  }

  const replicationFactorTotal = getEffectiveReplicationFactorForResilience(
    resilienceAndRegionsSettings,
    nodesAvailability
  );

  // Filter out AZs with 0 nodes first, then calculate replication factor distribution
  // This ensures we only distribute replicas across AZs that actually have nodes
  const azsWithNodes: NodeAvailabilityProps['availabilityZones'] = {};
  keys(azs).forEach((regionuuid) => {
    azsWithNodes[regionuuid] = azs[regionuuid].filter((az) => az.nodeCount > 0);
  });

  const flatSlots: AzReplicationSlot[] = [];
  keys(azsWithNodes).forEach((regionCode) => {
    const region = findRegionForAzKey(resilienceAndRegionsSettings.regions, regionCode);
    if (!region) {
      throw new Error(`Region with code ${regionCode} not found in resilience and regions settings`);
    }
    azsWithNodes[regionCode].forEach((az) => {
      flatSlots.push({ nodeCount: az.nodeCount, regionUuid: region.uuid });
    });
  });

  if (flatSlots.length === 0) {
    return [];
  }

  const replicationFactors = distributeReplicationFactorAcrossAzs(
    flatSlots,
    replicationFactorTotal
  );

  const keepStoredLeaderFields =
    !!existingAzs &&
    !values(azsWithNodes)
      .flat()
      .some((az) => {
        const existing = existingAzs.get(az.uuid);
        return existing ? existing.rank !== az.preffered : az.preffered > AZ_NOT_PREFERRED;
      });

  // An AZ with no stored values must not change the preferred set. Once the stored placement
  // excludes any AZ, the affinitized ones are the preferred set, so the new AZ is excluded too;
  // this includes an excluded AZ removed in this edit, whose removal must not promote the rest.
  const newAzAffinity =
    !excludedAzOutsideEdit && ![...(existingAzs?.values() ?? [])].some((az) => !az.leader_affinity);

  let flatIndex = 0;
  const regionList: PlacementRegion[] = keys(azsWithNodes).map((regionuuid) => {
    const region = findRegionForAzKey(resilienceAndRegionsSettings.regions, regionuuid);
    if (!region) {
      throw new Error(
        `Region with code ${regionuuid} not found in resilience and regions settings`
      );
    }
    return {
      uuid: region.uuid,
      name: region.name,
      code: region.code,
      az_list: azsWithNodes[regionuuid].map((az) => {
        const azFromRegion = find(region.zones, { uuid: az.uuid });
        const azReplicationFactor = replicationFactors[flatIndex];
        flatIndex += 1;

        const stored = existingAzs?.get(az.uuid);
        const leaderPreference = keepStoredLeaderFields
          ? stored?.leader_preference
          : az.preffered;
        return {
          uuid: az.uuid,
          name: azFromRegion!.name,
          num_nodes_in_az: az.nodeCount,
          subnet: azFromRegion!.subnet,
          leader_affinity: keepStoredLeaderFields ? stored?.leader_affinity ?? newAzAffinity : true,
          replication_factor: azReplicationFactor,
          // Edit flows leave rank 0 unsent; create keeps sending it.
          ...(leaderPreference !== undefined && (!existingAzs || leaderPreference > AZ_NOT_PREFERRED)
            ? { leader_preference: leaderPreference }
            : {})
        };
      })
    };
  });
  return regionList;
};

export const getAZCount = (availabilityZones: NodeAvailabilityProps['availabilityZones']) => {
  return values(availabilityZones).reduce((acc, zones) => acc + zones.length, 0);
};
