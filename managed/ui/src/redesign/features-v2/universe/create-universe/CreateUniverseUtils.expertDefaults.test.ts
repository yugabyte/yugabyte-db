import { describe, expect, it } from 'vitest';
import { ArchitectureType } from '@app/components/configRedesign/providerRedesign/constants';
import type { Region } from '@app/redesign/features/universe/universe-form/utils/dto';
import { CloudType } from '@app/redesign/features/universe/universe-form/utils/dto';
import {
  effectiveUseDedicatedNodes,
  getAZCount,
  getInferredOutageCount,
  getExpertAvailabilityZonesOrEmpty,
  getExpertNodesStepDefaultPlacement,
  getExpertRfOptions,
  getGuidedNodesStepReplicationFactor,
  getNodeCount,
  getNodeSpec,
  getPlacementRegions,
  inferResilience,
  mapCreateUniversePayload,
  reduceExpertNodeCountsToAtMostRf,
  toExpertResilienceForDefaults
} from './CreateUniverseUtils';
import type { createUniverseFormProps } from './CreateUniverseContext';
import type { OtherAdvancedProps } from './steps/advanced-settings/dtos';
import {
  FaultToleranceType,
  ResilienceFormMode,
  ResilienceType
} from './steps/resilence-regions/dtos';
import {
  FAULT_TOLERANCE_TYPE,
  NODE_COUNT,
  REGIONS_FIELD,
  RESILIENCE_FACTOR,
  RESILIENCE_FORM_MODE,
  RESILIENCE_TYPE,
  SINGLE_AVAILABILITY_ZONE
} from './fields/FieldNames';

function makeRegion(code: string, zoneCount: number): Region {
  return {
    uuid: `uuid-${code}`,
    code,
    name: code,
    ybImage: '',
    longitude: 0,
    latitude: 0,
    active: true,
    securityGroupId: null,
    details: null,
    zones: Array.from({ length: zoneCount }, (_, i) => ({
      code: `${code}-z${i}`,
      name: `Z${i}`,
      uuid: `${code}-zu-${i}`,
      active: true,
      subnet: ''
    }))
  };
}

function expertBase(regions: Region[], resilienceFactor = 1) {
  return {
    [RESILIENCE_TYPE]: ResilienceType.REGULAR,
    [RESILIENCE_FORM_MODE]: ResilienceFormMode.EXPERT_MODE,
    [FAULT_TOLERANCE_TYPE]: FaultToleranceType.AZ_LEVEL,
    [RESILIENCE_FACTOR]: resilienceFactor,
    [NODE_COUNT]: 1,
    [REGIONS_FIELD]: regions
  };
}

function expertBaseRegionLevel(regions: Region[], resilienceFactor = 1) {
  return {
    ...expertBase(regions, resilienceFactor),
    [FAULT_TOLERANCE_TYPE]: FaultToleranceType.REGION_LEVEL
  };
}

describe('getExpertRfOptions', () => {
  it('returns base options when flag is off', () => {
    expect(getExpertRfOptions(false)).toEqual([1, 3, 5, 7]);
  });

  it('includes 9 when flag is on', () => {
    expect(getExpertRfOptions(true)).toEqual([1, 3, 5, 7, 9]);
  });

  it('preserves RF 9 in options when current RF is 9 and flag is off', () => {
    expect(getExpertRfOptions(false, 9)).toEqual([1, 3, 5, 7, 9]);
  });
});

describe('getExpertNodesStepDefaultPlacement', () => {
  it('returns null for guided mode', () => {
    expect(
      getExpertNodesStepDefaultPlacement({
        ...expertBase([makeRegion('a', 3)]),
        [RESILIENCE_FORM_MODE]: ResilienceFormMode.GUIDED
      } as any)
    ).toBeNull();
  });

  it('returns null for SINGLE_NODE', () => {
    expect(
      getExpertNodesStepDefaultPlacement({
        ...expertBase([makeRegion('a', 3)]),
        [RESILIENCE_TYPE]: ResilienceType.SINGLE_NODE
      } as any)
    ).toBeNull();
  });

  it('returns null for NODE_LEVEL fault tolerance', () => {
    expect(
      getExpertNodesStepDefaultPlacement({
        ...expertBase([makeRegion('a', 3)]),
        [FAULT_TOLERANCE_TYPE]: FaultToleranceType.NODE_LEVEL
      } as any)
    ).toBeNull();
  });

  it('applies multi-region defaults for NONE fault tolerance (edit RF=1)', () => {
    const regions = [makeRegion('a', 3), makeRegion('b', 3), makeRegion('c', 3)];
    const out = getExpertNodesStepDefaultPlacement({
      ...expertBase(regions),
      [FAULT_TOLERANCE_TYPE]: FaultToleranceType.NONE
    } as any);
    expect(out).not.toBeNull();
    expect(Object.keys(out!.availabilityZones).sort()).toEqual(['a', 'b', 'c']);
    expect(out!.replicationFactor).toBe(3);
  });

  it('returns null when region count is outside Figma table (e.g. 8) without RF9 flag', () => {
    const regions = Array.from({ length: 8 }, (_, i) => makeRegion(`r${i}`, 4));
    expect(getExpertNodesStepDefaultPlacement(expertBase(regions) as any)).toBeNull();
    expect(getExpertNodesStepDefaultPlacement(expertBase(regions) as any, false)).toBeNull();
  });

  it('8 regions with RF9 flag: RF 9, 8 AZs, total nodes >= 9', () => {
    const regions = Array.from({ length: 8 }, (_, i) => makeRegion(`r${i}`, 2));
    const out = getExpertNodesStepDefaultPlacement(expertBase(regions) as any, true);
    expect(out).not.toBeNull();
    expect(out!.replicationFactor).toBe(9);
    expect(getAZCount(out!.availabilityZones)).toBe(8);
    expect(getNodeCount(out!.availabilityZones)).toBeGreaterThanOrEqual(9);
  });

  it('9 regions with RF9 flag: RF 9, 9 AZs, total nodes >= 9', () => {
    const regions = Array.from({ length: 9 }, (_, i) => makeRegion(`r${i}`, 2));
    const out = getExpertNodesStepDefaultPlacement(expertBase(regions) as any, true);
    expect(out).not.toBeNull();
    expect(out!.replicationFactor).toBe(9);
    expect(getAZCount(out!.availabilityZones)).toBe(9);
    expect(getNodeCount(out!.availabilityZones)).toBeGreaterThanOrEqual(9);
  });

  it('returns null for 10 regions even with RF9 flag', () => {
    const regions = Array.from({ length: 10 }, (_, i) => makeRegion(`r${i}`, 2));
    expect(getExpertNodesStepDefaultPlacement(expertBase(regions) as any, true)).toBeNull();
  });

  it('1 region, >2 AZs: RF 3, up to 3 AZs, total nodes >= 3', () => {
    const out = getExpertNodesStepDefaultPlacement(expertBase([makeRegion('a', 5)]) as any);
    expect(out).not.toBeNull();
    expect(out!.replicationFactor).toBe(3);
    expect(getAZCount(out!.availabilityZones)).toBe(3);
    expect(getNodeCount(out!.availabilityZones)).toBeGreaterThanOrEqual(3);
  });

  it('1 region, 2 AZs: RF 3, single AZ, 3 nodes', () => {
    const out = getExpertNodesStepDefaultPlacement(expertBase([makeRegion('a', 2)]) as any);
    expect(out).not.toBeNull();
    expect(out!.replicationFactor).toBe(3);
    expect(getAZCount(out!.availabilityZones)).toBe(1);
    expect(getNodeCount(out!.availabilityZones)).toBe(3);
  });

  it('2 regions: RF 3, 3 AZs, 2+1 split, total nodes >= 3', () => {
    const out = getExpertNodesStepDefaultPlacement(
      expertBase([makeRegion('r0', 3), makeRegion('r1', 3)]) as any
    );
    expect(out).not.toBeNull();
    expect(out!.replicationFactor).toBe(3);
    expect(getAZCount(out!.availabilityZones)).toBe(3);
    expect(out!.availabilityZones.r0.length).toBe(2);
    expect(out!.availabilityZones.r1.length).toBe(1);
    expect(
      [...out!.availabilityZones.r0, ...out!.availabilityZones.r1].every((z) => z.name === '')
    ).toBe(true);
    expect(getNodeCount(out!.availabilityZones)).toBeGreaterThanOrEqual(3);
  });

  it('3 regions: RF 3, 3 AZs, one per region', () => {
    const out = getExpertNodesStepDefaultPlacement(
      expertBase([makeRegion('r0', 2), makeRegion('r1', 2), makeRegion('r2', 2)]) as any
    );
    expect(out).not.toBeNull();
    expect(out!.replicationFactor).toBe(3);
    expect(getAZCount(out!.availabilityZones)).toBe(3);
    expect(out!.availabilityZones.r0.length).toBe(1);
    expect(out!.availabilityZones.r1.length).toBe(1);
    expect(out!.availabilityZones.r2.length).toBe(1);
  });

  it('4 regions: RF 5, 4 AZs, total nodes >= 5', () => {
    const out = getExpertNodesStepDefaultPlacement(
      expertBase([
        makeRegion('r0', 2),
        makeRegion('r1', 2),
        makeRegion('r2', 2),
        makeRegion('r3', 2)
      ]) as any
    );
    expect(out).not.toBeNull();
    expect(out!.replicationFactor).toBe(5);
    expect(getAZCount(out!.availabilityZones)).toBe(4);
    expect(getNodeCount(out!.availabilityZones)).toBeGreaterThanOrEqual(5);
  });

  it('6 regions: RF 7, 6 AZs, total nodes >= 7', () => {
    const regions = Array.from({ length: 6 }, (_, i) => makeRegion(`r${i}`, 2));
    const out = getExpertNodesStepDefaultPlacement(expertBase(regions) as any);
    expect(out).not.toBeNull();
    expect(out!.replicationFactor).toBe(7);
    expect(getAZCount(out!.availabilityZones)).toBe(6);
    expect(getNodeCount(out!.availabilityZones)).toBeGreaterThanOrEqual(7);
  });

  describe('REGION_LEVEL fault tolerance (parity with AZ_LEVEL Figma defaults)', () => {
    it('1 region, >2 AZs: same as AZ_LEVEL', () => {
      const az = expertBaseRegionLevel([makeRegion('a', 5)]) as any;
      const out = getExpertNodesStepDefaultPlacement(az);
      expect(out).not.toBeNull();
      expect(out!.replicationFactor).toBe(3);
      expect(getAZCount(out!.availabilityZones)).toBe(3);
    });

    it('2 regions: 2+1 split', () => {
      const out = getExpertNodesStepDefaultPlacement(
        expertBaseRegionLevel([makeRegion('r0', 3), makeRegion('r1', 3)]) as any
      );
      expect(out).not.toBeNull();
      expect(out!.replicationFactor).toBe(3);
      expect(out!.availabilityZones.r0.length).toBe(2);
      expect(out!.availabilityZones.r1.length).toBe(1);
    });

    it('3 regions: one AZ per region', () => {
      const out = getExpertNodesStepDefaultPlacement(
        expertBaseRegionLevel([
          makeRegion('r0', 2),
          makeRegion('r1', 2),
          makeRegion('r2', 2)
        ]) as any
      );
      expect(out).not.toBeNull();
      expect(out!.replicationFactor).toBe(3);
      expect(out!.availabilityZones.r0.length).toBe(1);
      expect(out!.availabilityZones.r1.length).toBe(1);
      expect(out!.availabilityZones.r2.length).toBe(1);
    });
  });
});

describe('toExpertResilienceForDefaults / getExpertAvailabilityZonesOrEmpty', () => {
  it('coerces NODE_LEVEL to AZ_LEVEL and forces expert form mode', () => {
    const out = toExpertResilienceForDefaults({
      ...expertBase([makeRegion('a', 3), makeRegion('b', 3)], 5),
      [FAULT_TOLERANCE_TYPE]: FaultToleranceType.NODE_LEVEL,
      [RESILIENCE_FORM_MODE]: ResilienceFormMode.GUIDED
    } as any);
    expect(out[RESILIENCE_FORM_MODE]).toBe(ResilienceFormMode.EXPERT_MODE);
    expect(out[FAULT_TOLERANCE_TYPE]).toBe(FaultToleranceType.AZ_LEVEL);
    expect(out[RESILIENCE_FACTOR]).toBe(5);
  });

  it('never collapses NODE_LEVEL expert empty zones to a single region (no guided assign)', () => {
    const regions = [makeRegion('us-east-2', 3), makeRegion('eu-west-1', 3), makeRegion('us-west-1', 3)];
    const out = getExpertAvailabilityZonesOrEmpty({
      ...expertBase(regions, 5),
      [FAULT_TOLERANCE_TYPE]: FaultToleranceType.NODE_LEVEL
    } as any);
    expect(Object.keys(out.availabilityZones).sort()).toEqual([
      'eu-west-1',
      'us-east-2',
      'us-west-1'
    ]);
    expect(out.replicationFactor).toBe(3);
  });

  it('returns empty zones when expert tables do not apply (e.g. 8 regions without RF9 flag)', () => {
    const regions = Array.from({ length: 8 }, (_, i) => makeRegion(`r${i}`, 4));
    const out = getExpertAvailabilityZonesOrEmpty(expertBase(regions, 7) as any);
    expect(out.availabilityZones).toEqual({});
    expect(out.replicationFactor).toBe(7);
  });

  it('fills 8-region defaults when RF9 flag is on', () => {
    const regions = Array.from({ length: 8 }, (_, i) => makeRegion(`r${i}`, 2));
    const out = getExpertAvailabilityZonesOrEmpty(expertBase(regions, 7) as any, true);
    expect(out.replicationFactor).toBe(9);
    expect(getAZCount(out.availabilityZones)).toBe(8);
  });

  it('getPlacementRegions without zones skips guided assign in expert mode', () => {
    const regions = [makeRegion('r0', 3), makeRegion('r1', 3), makeRegion('r2', 3)];
    const regionList = getPlacementRegions({
      ...expertBase(regions, 5),
      [FAULT_TOLERANCE_TYPE]: FaultToleranceType.NODE_LEVEL
    } as any);
    // Expert with no zones: empty placement (no guided single-region fill).
    expect(regionList).toEqual([]);
  });
});

describe('GUIDED→EXPERT FT degree to RF', () => {
  it('converts guided FT degree to raw RF via getGuidedNodesStepReplicationFactor', () => {
    expect(getGuidedNodesStepReplicationFactor(FaultToleranceType.AZ_LEVEL, 1)).toBe(3);
    expect(getGuidedNodesStepReplicationFactor(FaultToleranceType.NODE_LEVEL, 2)).toBe(5);
    expect(getGuidedNodesStepReplicationFactor(FaultToleranceType.NONE, 1)).toBe(1);
  });
});

describe('getInferredOutageCount', () => {
  it('returns 0 when total nodes are below RF', () => {
    const availabilityZones = {
      r0: [
        { name: '', uuid: '', nodeCount: 1, preffered: 1 },
        { name: '', uuid: '', nodeCount: 1, preffered: 2 }
      ],
      r1: [{ name: '', uuid: '', nodeCount: 1, preffered: 3 }]
    };

    expect(getInferredOutageCount(FaultToleranceType.NODE_LEVEL, 5, availabilityZones as any)).toBe(
      0
    );
  });

  it('uses RF cap for valid NODE_LEVEL placement at RF node count', () => {
    const availabilityZones = {
      r0: [
        { name: '', uuid: '', nodeCount: 2, preffered: 1 },
        { name: '', uuid: '', nodeCount: 2, preffered: 2 }
      ],
      r1: [{ name: '', uuid: '', nodeCount: 1, preffered: 3 }]
    };

    expect(getInferredOutageCount(FaultToleranceType.NODE_LEVEL, 5, availabilityZones as any)).toBe(
      2
    );
  });

  it('uses RF cap for valid NODE_LEVEL placement above RF', () => {
    const availabilityZones = {
      r0: [
        { name: '', uuid: '', nodeCount: 3, preffered: 1 },
        { name: '', uuid: '', nodeCount: 2, preffered: 2 }
      ],
      r1: [{ name: '', uuid: '', nodeCount: 2, preffered: 3 }]
    };

    expect(getInferredOutageCount(FaultToleranceType.NODE_LEVEL, 5, availabilityZones as any)).toBe(
      2
    );
  });

  it('keeps RF-based outage count for non-node-level resilience', () => {
    const availabilityZones = {
      r0: [
        { name: '', uuid: '', nodeCount: 3, preffered: 1 },
        { name: '', uuid: '', nodeCount: 2, preffered: 2 }
      ]
    };

    expect(getInferredOutageCount(FaultToleranceType.AZ_LEVEL, 5, availabilityZones as any)).toBe(
      2
    );
  });

  it('returns 0 for RF=1 sanity case', () => {
    const availabilityZones = {
      r0: [{ name: '', uuid: '', nodeCount: 1, preffered: 1 }]
    };
    expect(getInferredOutageCount(FaultToleranceType.NODE_LEVEL, 1, availabilityZones as any)).toBe(
      0
    );
  });
});

describe('inferResilience', () => {
  it('returns null when there are no selected AZs', () => {
    const resilience = expertBase([makeRegion('r0', 3)], 3);
    const out = inferResilience(resilience as any, {
      availabilityZones: {},
      replicationFactor: 3,
      useDedicatedNodes: false
    });
    expect(out).toBeNull();
  });

  it('returns null when regions exceed RF', () => {
    const resilience = expertBase(
      [makeRegion('r0', 1), makeRegion('r1', 1), makeRegion('r2', 1)],
      2
    );
    const out = inferResilience(resilience as any, {
      availabilityZones: {
        r0: [{ name: '', uuid: '', nodeCount: 1, preffered: 1 }],
        r1: [{ name: '', uuid: '', nodeCount: 1, preffered: 2 }],
        r2: [{ name: '', uuid: '', nodeCount: 1, preffered: 3 }]
      },
      replicationFactor: 2,
      useDedicatedNodes: false
    });
    expect(out).toBeNull();
  });

  it('returns REGION_LEVEL when regions equal RF', () => {
    const resilience = expertBase(
      [makeRegion('r0', 2), makeRegion('r1', 2), makeRegion('r2', 2)],
      3
    );
    const out = inferResilience(resilience as any, {
      availabilityZones: {
        r0: [{ name: '', uuid: '', nodeCount: 1, preffered: 1 }],
        r1: [{ name: '', uuid: '', nodeCount: 1, preffered: 2 }],
        r2: [{ name: '', uuid: '', nodeCount: 1, preffered: 3 }]
      },
      replicationFactor: 3,
      useDedicatedNodes: false
    });
    expect(out).toBe(FaultToleranceType.REGION_LEVEL);
  });

  it('returns AZ_LEVEL when regions < RF and AZ count equals RF', () => {
    const resilience = expertBase([makeRegion('r0', 3), makeRegion('r1', 3)], 3);
    const out = inferResilience(resilience as any, {
      availabilityZones: {
        r0: [
          { name: '', uuid: '', nodeCount: 1, preffered: 1 },
          { name: '', uuid: '', nodeCount: 1, preffered: 2 }
        ],
        r1: [{ name: '', uuid: '', nodeCount: 1, preffered: 3 }]
      },
      replicationFactor: 3,
      useDedicatedNodes: false
    });
    expect(out).toBe(FaultToleranceType.AZ_LEVEL);
  });

  it('returns NODE_LEVEL when regions < RF and AZ count < RF', () => {
    const resilience = expertBase([makeRegion('r0', 3), makeRegion('r1', 3)], 5);
    const out = inferResilience(resilience as any, {
      availabilityZones: {
        r0: [
          { name: '', uuid: '', nodeCount: 1, preffered: 1 },
          { name: '', uuid: '', nodeCount: 1, preffered: 2 }
        ],
        r1: [{ name: '', uuid: '', nodeCount: 1, preffered: 3 }]
      },
      replicationFactor: 5,
      useDedicatedNodes: false
    });
    expect(out).toBe(FaultToleranceType.NODE_LEVEL);
  });

  it('returns null when AZ count exceeds RF', () => {
    const resilience = expertBase([makeRegion('r0', 3), makeRegion('r1', 3)], 3);
    const out = inferResilience(resilience as any, {
      availabilityZones: {
        r0: [
          { name: '', uuid: '', nodeCount: 1, preffered: 1 },
          { name: '', uuid: '', nodeCount: 1, preffered: 2 }
        ],
        r1: [
          { name: '', uuid: '', nodeCount: 1, preffered: 3 },
          { name: '', uuid: '', nodeCount: 1, preffered: 4 }
        ]
      },
      replicationFactor: 3,
      useDedicatedNodes: false
    });
    expect(out).toBeNull();
  });
});

const minimalOtherAdvanced = (): OtherAdvancedProps => ({
  masterHttpPort: 7000,
  masterRpcPort: 7100,
  tserverHttpPort: 9000,
  tserverRpcPort: 9100,
  yqlServerHttpPort: 9042,
  yqlServerRpcPort: 9042,
  ysqlServerHttpPort: 5433,
  ysqlServerRpcPort: 5433,
  internalYsqlServerRpcPort: 6433,
  redisServerHttpPort: 11000,
  redisServerRpcPort: 6379,
  nodeExporterPort: 9300,
  ybControllerrRpcPort: 7200,
  instanceTags: [],
  awsArnString: '',
  useSystemd: true,
  accessKeyCodeByProvider: {}
});

describe('effectiveUseDedicatedNodes', () => {
  const base = (): createUniverseFormProps => ({
    activeStep: 1,
    placementsByProvider: {},
    nodesByProvider: {},
    instanceByProvider: {},
    nodesAvailabilitySettings: {
      availabilityZones: {},
      useDedicatedNodes: false
    }
  });

  it('is true for Kubernetes even when useDedicatedNodes is false', () => {
    expect(
      effectiveUseDedicatedNodes({
        ...base(),
        generalSettings: { cloud: CloudType.kubernetes } as any
      })
    ).toBe(true);
  });

  it('is false for non-K8s when useDedicatedNodes is false', () => {
    expect(
      effectiveUseDedicatedNodes({
        ...base(),
        generalSettings: { cloud: CloudType.aws } as any
      })
    ).toBe(false);
  });

  it('is true for non-K8s when useDedicatedNodes is true', () => {
    expect(
      effectiveUseDedicatedNodes({
        ...base(),
        generalSettings: { cloud: CloudType.aws } as any,
        nodesAvailabilitySettings: { availabilityZones: {}, useDedicatedNodes: true }
      })
    ).toBe(true);
  });
});

describe('reduceExpertNodeCountsToAtMostRf', () => {
  it('reduces totals to rf, decrementing highest-preferred AZs with spare nodes first', () => {
    const zones = {
      r0: [
        { name: 'a', uuid: '1', nodeCount: 3, preffered: 1 },
        { name: 'b', uuid: '2', nodeCount: 2, preffered: 2 },
        { name: 'c', uuid: '3', nodeCount: 2, preffered: 3 }
      ]
    };
    reduceExpertNodeCountsToAtMostRf(zones, 5);
    expect(getNodeCount(zones)).toBe(5);
    expect(zones.r0.map((z) => z.nodeCount)).toEqual([3, 1, 1]);
  });

  it('no-ops when total already at or below rf', () => {
    const zones = {
      r0: [
        { name: 'a', uuid: '1', nodeCount: 1, preffered: 1 },
        { name: 'b', uuid: '2', nodeCount: 1, preffered: 2 }
      ]
    };
    reduceExpertNodeCountsToAtMostRf(zones, 5);
    expect(getNodeCount(zones)).toBe(2);
  });

  it('stops when every AZ is at minimum node count but total still exceeds rf', () => {
    const zones = {
      r0: [
        { name: 'a', uuid: '1', nodeCount: 1, preffered: 1 },
        { name: 'b', uuid: '2', nodeCount: 1, preffered: 2 },
        { name: 'c', uuid: '3', nodeCount: 1, preffered: 3 }
      ]
    };
    reduceExpertNodeCountsToAtMostRf(zones, 2);
    expect(getNodeCount(zones)).toBe(3);
  });
});

describe('getNodeSpec / mapCreateUniversePayload (K8s as dedicated)', () => {
  const k8sForm = (): createUniverseFormProps => {
    const region = makeRegion('r0', 1);
    return {
      activeStep: 9,
      generalSettings: {
        cloud: CloudType.kubernetes,
        universeName: 'u1',
        databaseVersion: '2.20.0.0-b0',
        providerConfigurations: [
          {
            uuid: 'prov-k8s',
            code: CloudType.kubernetes,
            name: 'k8s',
            active: true,
            customerUUID: 'cust',
            imageBundles: [],
            isOnPremManuallyProvisioned: false
          } as any
        ]
      },
      placementsByProvider: {},
      nodesByProvider: {},
      instanceByProvider: {},
      resilienceAndRegionsSettings: {
        ...expertBase([region], 1),
        [RESILIENCE_TYPE]: ResilienceType.SINGLE_NODE,
        [SINGLE_AVAILABILITY_ZONE]: region.zones[0].code
      } as any,
      nodesAvailabilitySettings: {
        availabilityZones: {},
        useDedicatedNodes: false
      },
      instanceSettings: {
        arch: ArchitectureType.X86_64,
        imageBundleUUID: 'bundle-1',
        useSpotInstance: false,
        instanceType: null,
        masterInstanceType: null,
        deviceInfo: null,
        masterDeviceInfo: null,
        tserverK8SNodeResourceSpec: { cpuCoreCount: 4, memoryGib: 8 },
        masterK8SNodeResourceSpec: null,
        keepMasterTserverSame: true,
        enableEbsVolumeEncryption: false,
        ebsKmsConfigUUID: null
      },
      databaseSettings: {
        ysql: { enable: true, enable_auth: false, password: '' },
        ycql: { enable: true, enable_auth: false, password: '' },
        gFlags: [],
        enableConnectionPooling: false,
        enablePGCompatibitilty: false
      },
      securitySettings: {
        enableIPV6: false,
        kmsConfig: ''
      },
      proxySettings: {
        enableProxyServer: false,
        secureWebProxy: false,
        secureWebProxyServer: '',
        webProxy: false,
        webProxyServer: '',
        byPassProxyList: false,
        byPassProxyListValues: []
      },
      otherAdvancedSettings: minimalOtherAdvanced()
    };
  };

  it('getNodeSpec does not require instance type when K8s and useDedicatedNodes is false', () => {
    const spec = getNodeSpec(k8sForm());
    expect(spec.k8s_tserver_resource_spec?.cpu_core_count).toBe(4);
    expect(spec.k8s_tserver_resource_spec?.memory_gib).toBe(8);
    expect(spec.k8s_master_resource_spec?.cpu_core_count).toBe(4);
  });

  it('getNodeSpec includes master.storage_spec for K8s from deviceInfo when keepMasterTserverSame', () => {
    const form = k8sForm();
    form.instanceSettings!.deviceInfo = {
      numVolumes: 1,
      volumeSize: 50,
      storageClass: 'standard',
      storageType: null,
      mountPoints: null,
      diskIops: null,
      throughput: null
    };
    const spec = getNodeSpec(form);
    expect(spec.storage_spec).toEqual({
      num_volumes: 1,
      volume_size: 50,
      storage_class: 'standard'
    });
    expect(spec.master?.storage_spec).toEqual({
      num_volumes: 1,
      volume_size: 50,
      storage_class: 'standard'
    });
  });

  it('getNodeSpec uses masterDeviceInfo for K8s master.storage_spec when different from tserver', () => {
    const form = k8sForm();
    form.instanceSettings!.keepMasterTserverSame = false;
    form.instanceSettings!.deviceInfo = {
      numVolumes: 1,
      volumeSize: 100,
      storageClass: 'ssd',
      storageType: null,
      mountPoints: null,
      diskIops: null,
      throughput: null
    };
    form.instanceSettings!.masterDeviceInfo = {
      numVolumes: 1,
      volumeSize: 50,
      storageClass: 'standard',
      storageType: null,
      mountPoints: null,
      diskIops: null,
      throughput: null
    };
    form.instanceSettings!.masterK8SNodeResourceSpec = { cpuCoreCount: 2, memoryGib: 4 };
    const spec = getNodeSpec(form);
    expect(spec.storage_spec).toEqual({
      num_volumes: 1,
      volume_size: 100,
      storage_class: 'ssd'
    });
    expect(spec.master?.storage_spec).toEqual({
      num_volumes: 1,
      volume_size: 50,
      storage_class: 'standard'
    });
  });

  it('mapCreateUniversePayload sets dedicated_nodes true for K8s when toggle is false', () => {
    const payload = mapCreateUniversePayload(k8sForm() as createUniverseFormProps);
    expect(payload.spec?.clusters?.[0]?.node_spec?.dedicated_nodes).toBe(true);
  });
});

describe('mapCreateUniversePayload multi-provider', () => {
  const device = (volumeSize: number) => ({
    numVolumes: 1,
    volumeSize,
    storageClass: null,
    storageType: 'GP3' as const,
    mountPoints: null,
    diskIops: 3000,
    throughput: 125
  });

  const instanceFor = (bundle: string, instanceType: string, volumeSize: number) => ({
    arch: ArchitectureType.X86_64,
    imageBundleUUID: bundle,
    useSpotInstance: false,
    instanceType,
    masterInstanceType: null,
    deviceInfo: device(volumeSize),
    masterDeviceInfo: null,
    keepMasterTserverSame: true,
    enableEbsVolumeEncryption: false,
    ebsKmsConfigUUID: null
  });

  function multiForm(): createUniverseFormProps {
    const awsRegion = { ...makeRegion('us-west-2', 1), providerUuid: 'prov-aws' };
    const gcpRegion = { ...makeRegion('us-central1', 1), providerUuid: 'prov-gcp' };
    return {
      activeStep: 9,
      generalSettings: {
        cloud: [CloudType.aws, CloudType.gcp],
        universeName: 'multi-u1',
        databaseVersion: '2.20.0.0-b0',
        providerConfigurations: [
          {
            uuid: 'prov-aws',
            code: CloudType.aws,
            name: 'aws',
            active: true,
            customerUUID: 'cust',
            imageBundles: [],
            isOnPremManuallyProvisioned: false
          } as any,
          {
            uuid: 'prov-gcp',
            code: CloudType.gcp,
            name: 'gcp',
            active: true,
            customerUUID: 'cust',
            imageBundles: [],
            isOnPremManuallyProvisioned: false
          } as any
        ]
      },
      placementsByProvider: {
        'prov-aws': expertBase([awsRegion], 3) as any,
        'prov-gcp': expertBase([gcpRegion], 3) as any
      },
      nodesByProvider: {
        'prov-aws': {
          availabilityZones: {
            'us-west-2': [
              { name: 'Z0', uuid: 'us-west-2-zu-0', nodeCount: 1, preffered: 1 }
            ]
          },
          useDedicatedNodes: false
        },
        'prov-gcp': {
          availabilityZones: {
            'us-central1': [
              { name: 'Z0', uuid: 'us-central1-zu-0', nodeCount: 2, preffered: 2 }
            ]
          },
          useDedicatedNodes: false
        }
      },
      instanceByProvider: {
        'prov-aws': instanceFor('bundle-aws', 'c5.large', 100),
        'prov-gcp': instanceFor('bundle-gcp', 'n1-standard-4', 200)
      },
      resilienceAndRegionsSettings: {
        ...expertBase([awsRegion, gcpRegion], 3),
        [REGIONS_FIELD]: []
      } as any,
      nodesAvailabilitySettings: {
        availabilityZones: {},
        useDedicatedNodes: false,
        replicationFactor: 3
      },
      instanceSettings: instanceFor('', 'c5.large', 100),
      databaseSettings: {
        ysql: { enable: true, enable_auth: false, password: '' },
        ycql: { enable: true, enable_auth: false, password: '' },
        gFlags: [],
        enableConnectionPooling: false,
        enablePGCompatibitilty: false
      },
      securitySettings: {
        enableIPV6: false,
        kmsConfig: ''
      } as any,
      proxySettings: {
        enableProxyServer: false,
        secureWebProxy: false,
        secureWebProxyServer: '',
        webProxy: false,
        webProxyServer: '',
        byPassProxyList: false,
        byPassProxyListValues: []
      } as any,
      otherAdvancedSettings: {
        ...minimalOtherAdvanced(),
        accessKeyCodeByProvider: {
          'prov-aws': 'aws-key',
          'prov-gcp': 'gcp-key'
        },
        instanceTags: [{ name: 'env', value: 'test' }]
      }
    };
  }

  it('emits provider_specs + one cloud per provider, omits provider_spec/node_spec', () => {
    const payload = mapCreateUniversePayload(multiForm());
    const cluster = payload.spec?.clusters?.[0];
    expect(cluster?.provider_spec).toBeUndefined();
    expect(cluster?.node_spec).toBeUndefined();
    expect(cluster?.provider_specs).toHaveLength(2);
    expect(cluster?.num_nodes).toBe(3);
    expect(cluster?.placement_spec?.cloud_list).toHaveLength(2);
    expect(cluster?.placement_spec?.cloud_list?.map((c) => c.uuid)).toEqual([
      'prov-aws',
      'prov-gcp'
    ]);
    expect(cluster?.placement_spec?.cloud_list?.every((c) => c.default_region == null)).toBe(true);
    expect(
      cluster?.partitions_spec?.[0]?.placement?.cloud_list?.every((c) => c.default_region == null)
    ).toBe(true);

    const awsSpec = cluster?.provider_specs?.find((p) => p.provider === 'prov-aws');
    const gcpSpec = cluster?.provider_specs?.find((p) => p.provider === 'prov-gcp');
    expect(awsSpec?.image_bundle_uuid).toBe('bundle-aws');
    expect(gcpSpec?.image_bundle_uuid).toBe('bundle-gcp');
    expect(awsSpec?.access_key_code).toBe('aws-key');
    expect(gcpSpec?.access_key_code).toBe('gcp-key');
    expect(awsSpec?.nodes_specs?.tserver_specification?.instance_type).toBe('c5.large');
    expect(gcpSpec?.nodes_specs?.tserver_specification?.instance_type).toBe('n1-standard-4');
    expect(awsSpec?.instance_tags).toEqual({ env: 'test' });
    expect(cluster?.instance_tags).toEqual({ env: 'test' });
    expect(awsSpec?.networking_spec).toEqual(cluster?.networking_spec);
  });
});

describe('multi-provider expert defaults are not node-level', () => {
  const regionsOf = (n: number) =>
    Array.from({ length: n }, (_, i) => ({
      ...makeRegion(`r${i}`, 2),
      providerUuid: i % 2 ? 'b' : 'a'
    }));

  it.each([
    [4, 5],
    [6, 7]
  ])('%i regions place %i AZs, so inference is not NODE_LEVEL', (regionCount, rf) => {
    const regions = regionsOf(regionCount);
    const out = getExpertNodesStepDefaultPlacement(
      expertBase(regions) as any,
      false,
      true
    )!;
    expect(out.replicationFactor).toBe(rf);
    const azs = Object.values(out.availabilityZones).flat().length;
    expect(azs).toBe(rf);
    expect(
      inferResilience(expertBase(regions) as any, {
        availabilityZones: out.availabilityZones,
        replicationFactor: rf
      } as any)
    ).not.toBe(FaultToleranceType.NODE_LEVEL);
  });
});
