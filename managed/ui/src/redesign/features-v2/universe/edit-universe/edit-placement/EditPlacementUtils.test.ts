import { describe, expect, it } from 'vitest';
import { TFunction } from 'i18next';
import {
  ClusterPlacementSpec,
  ClusterSpecClusterType,
  Universe
} from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import {
  FaultToleranceType,
  ResilienceAndRegionsProps,
  ResilienceFormMode,
  ResilienceType
} from '../../create-universe/steps/resilence-regions/dtos';
import {
  buildGeoPartitionPlacementEditPayload,
  buildPrimaryPlacementEditPayload,
  getNodesAvailabilityDefaultsForEditPlacement,
  resolveEditPlacementNodesOnSave
} from './EditPlacementUtils';
import { getResilientType } from '../EditUniverseUtils';
import { NodeAvailabilityProps } from '../../create-universe/steps/nodes-availability/dtos';

const PRIMARY = ClusterSpecClusterType.PRIMARY;

const region = {
  uuid: 'region-1',
  code: 'us-west-2',
  name: 'US West',
  zones: [
    { uuid: 'az-1', code: 'us-west-2a', name: 'us-west-2a', subnet: 'subnet-a' },
    { uuid: 'az-2', code: 'us-west-2b', name: 'us-west-2b', subnet: 'subnet-b' }
  ]
};

const resilience = {
  resilienceType: ResilienceType.REGULAR,
  resilienceFormMode: ResilienceFormMode.EXPERT_MODE,
  faultToleranceType: FaultToleranceType.AZ_LEVEL,
  resilienceFactor: 2,
  nodeCount: 2,
  regions: [region]
} as ResilienceAndRegionsProps;

const nodesAndAvailability = {
  availabilityZones: {
    [region.code]: [{ uuid: 'az-1', name: 'us-west-2a', nodeCount: 2, preffered: 1 }]
  },
  useDedicatedNodes: false
};

const baseUniverse = {
  info: {
    universe_uuid: 'u-1'
  },
  spec: {
    clusters: [
      {
        uuid: 'primary-1',
        cluster_type: PRIMARY,
        placement_spec: {
          cloud_list: [
            {
              uuid: 'cloud-1',
              code: 'aws',
              default_region: 'region-1',
              region_list: [
                {
                  uuid: 'region-1',
                  code: 'us-west-2',
                  name: 'US West',
                  az_list: [{ uuid: 'az-1', name: 'us-west-2a', num_nodes_in_az: 1 }]
                }
              ]
            }
          ]
        },
        partitions_spec: [
          {
            uuid: 'partition-1',
            name: 'p1',
            placement: {
              cloud_list: [
                {
                  uuid: 'cloud-1',
                  code: 'aws',
                  default_region: 'region-1',
                  region_list: [
                    {
                      uuid: 'region-1',
                      code: 'us-west-2',
                      name: 'US West',
                      az_list: [{ uuid: 'az-1', name: 'us-west-2a', num_nodes_in_az: 1 }]
                    }
                  ]
                }
              ]
            }
          },
          {
            uuid: 'partition-2',
            name: 'p2',
            placement: {
              cloud_list: [
                {
                  uuid: 'cloud-1',
                  code: 'aws',
                  default_region: 'region-1',
                  region_list: [
                    {
                      uuid: 'region-1',
                      code: 'us-west-2',
                      name: 'US West',
                      az_list: [{ uuid: 'az-2', name: 'us-west-2b', num_nodes_in_az: 5 }]
                    }
                  ]
                }
              ]
            }
          }
        ]
      }
    ]
  }
} as Universe;

describe('EditPlacementUtils payload builders', () => {
  it('buildPrimaryPlacementEditPayload uses edited AZ node distribution from nodes availability', () => {
    const payload = buildPrimaryPlacementEditPayload(
      baseUniverse,
      resilience,
      nodesAndAvailability as any
    );

    const azList = payload.placementSpec.cloud_list[0].region_list?.[0].az_list ?? [];
    expect(payload.clusterUUID).toBe('primary-1');
    expect(azList).toHaveLength(1);
    expect(azList[0].num_nodes_in_az).toBe(2);
    expect(azList[0].leader_preference).toBe(1);
  });

  it('buildGeoPartitionPlacementEditPayload updates only selected partition placement', () => {
    const payload = buildGeoPartitionPlacementEditPayload(
      baseUniverse,
      'partition-1',
      resilience,
      nodesAndAvailability as any
    );

    const selectedPartition = payload.partitionsSpec.find((p) => p.uuid === 'partition-1');
    const untouchedPartition = payload.partitionsSpec.find((p) => p.uuid === 'partition-2');

    expect(payload.clusterUUID).toBe('primary-1');
    expect(selectedPartition?.placement?.cloud_list?.[0].region_list?.[0].az_list?.[0].num_nodes_in_az).toBe(2);
    expect(untouchedPartition?.placement?.cloud_list?.[0].region_list?.[0].az_list?.[0].num_nodes_in_az).toBe(
      5
    );
  });

  it('buildGeoPartitionPlacementEditPayload updates selected partition replication factor from resilience', () => {
    const guidedResilience = {
      ...resilience,
      resilienceFormMode: ResilienceFormMode.GUIDED,
      faultToleranceType: FaultToleranceType.NODE_LEVEL,
      resilienceFactor: 1
    } as ResilienceAndRegionsProps;

    const payload = buildGeoPartitionPlacementEditPayload(
      baseUniverse,
      'partition-1',
      guidedResilience,
      {
        availabilityZones: {
          [region.code]: [{ uuid: 'az-1', name: 'us-west-2a', nodeCount: 3, preffered: 0 }]
        },
        useDedicatedNodes: false
      } as any
    );

    const selectedPartition = payload.partitionsSpec.find((p) => p.uuid === 'partition-1');
    const untouchedPartition = payload.partitionsSpec.find((p) => p.uuid === 'partition-2');

    expect(selectedPartition?.replication_factor).toBe(3);
    expect(
      selectedPartition?.placement?.cloud_list?.[0].region_list?.[0].az_list?.[0].replication_factor
    ).toBe(3);
    expect(untouchedPartition?.replication_factor).toBeUndefined();
  });
});

describe('leader affinity and default region on edit', () => {
  const twoAzResilience = {
    ...resilience,
    regions: [
      {
        ...region,
        zones: [
          { uuid: 'az-1', name: 'us-west-2a', code: 'us-west-2a', subnet: 's1' },
          { uuid: 'az-2', name: 'us-west-2b', code: 'us-west-2b', subnet: 's2' },
          { uuid: 'az-3', name: 'us-west-2c', code: 'us-west-2c', subnet: 's3' }
        ]
      }
    ]
  } as unknown as ResilienceAndRegionsProps;
  const zones = (p1: number, p2: number) => ({
    availabilityZones: {
      [region.code]: [
        { uuid: 'az-1', name: 'us-west-2a', nodeCount: 1, preffered: p1 },
        { uuid: 'az-2', name: 'us-west-2b', nodeCount: 1, preffered: p2 },
        { uuid: 'az-3', name: 'us-west-2c', nodeCount: 1, preffered: 0 }
      ]
    },
    useDedicatedNodes: false,
    replicationFactor: 3
  });
  const universe = (defaultRegion?: string) =>
    ({
      spec: {
        clusters: [
          {
            uuid: 'primary-1',
            cluster_type: PRIMARY,
            placement_spec: {
              cloud_list: [
                {
                  uuid: 'cloud-1',
                  code: 'aws',
                  default_region: defaultRegion,
                  region_list: [
                    {
                      uuid: 'region-1',
                      code: 'us-west-2',
                      name: 'US West',
                      az_list: [
                        { uuid: 'az-1', name: 'us-west-2a', num_nodes_in_az: 1, leader_affinity: true },
                        { uuid: 'az-2', name: 'us-west-2b', num_nodes_in_az: 1, leader_affinity: false }
                      ]
                    }
                  ]
                }
              ]
            }
          }
        ]
      }
    } as unknown as Universe);

  it('keeps excluded AZs non-affinitized and does not affinitize newly added AZs', () => {
    const payload = buildPrimaryPlacementEditPayload(universe(), twoAzResilience, zones(1, 0) as any);
    const azs = payload.placementSpec.cloud_list[0].region_list?.[0].az_list ?? [];
    expect(azs.map((a) => a.leader_affinity)).toEqual([true, false, false]);
    // Nothing was changed, so stored leader_preference (none) is not rewritten.
    expect(azs.some((az) => 'leader_preference' in az)).toBe(false);
  });

  it('does not prefer a new AZ on a universe with no preferred zones', () => {
    const none = universe();
    const list = none.spec!.clusters![0].placement_spec!.cloud_list[0].region_list![0].az_list!;
    list[0].leader_affinity = false;
    const payload = buildPrimaryPlacementEditPayload(none, twoAzResilience, zones(0, 0) as any);
    const azs = payload.placementSpec.cloud_list[0].region_list?.[0].az_list ?? [];
    expect(azs.map((a) => a.leader_affinity)).toEqual([false, false, false]);
  });

  it('affinitizes a new AZ when every stored AZ is affinitized', () => {
    const all = universe();
    all.spec!.clusters![0].placement_spec!.cloud_list[0].region_list![0].az_list![1].leader_affinity = true;
    const payload = buildPrimaryPlacementEditPayload(all, twoAzResilience, zones(0, 0) as any);
    const azs = payload.placementSpec.cloud_list[0].region_list?.[0].az_list ?? [];
    expect(azs.map((a) => a.leader_affinity)).toEqual([true, true, true]);
  });

  it('keeps the remaining AZ preferred when the excluded AZ is removed and an AZ is added', () => {
    // az-1 is preferred (rank 1) because az-2 is excluded; removing az-2 must not make az-1 lose that.
    const payload = buildPrimaryPlacementEditPayload(universe(), twoAzResilience, {
      ...zones(1, 0),
      replicationFactor: 2,
      availabilityZones: {
        [region.code]: [
          { uuid: 'az-1', name: 'us-west-2a', nodeCount: 1, preffered: 1 },
          { uuid: 'az-3', name: 'us-west-2c', nodeCount: 1, preffered: 0 }
        ]
      }
    } as any);
    const azs = payload.placementSpec.cloud_list[0].region_list?.[0].az_list ?? [];
    expect(azs.map((a) => a.leader_affinity)).toEqual([true, false]);
  });

  describe('new AZ in a geo partition', () => {
    const partitionPlacement = (affinity: boolean, azUuid: string) => ({
      cloud_list: [
        {
          uuid: 'cloud-1',
          code: 'aws',
          region_list: [
            {
              uuid: 'region-1',
              code: 'us-west-2',
              name: 'US West',
              az_list: [
                { uuid: azUuid, name: azUuid, num_nodes_in_az: 1, leader_affinity: affinity }
              ]
            }
          ]
        }
      ]
    });
    // Only partition A's AZ can be excluded: the cluster placement_spec is all affinitized.
    const geoUniverse = (partitionAExcluded: boolean) => {
      const geo = universe();
      const cluster = geo.spec!.clusters![0];
      cluster.placement_spec!.cloud_list[0].region_list![0].az_list!.forEach((az) => {
        az.leader_affinity = true;
      });
      cluster.partitions_spec = [
        { uuid: 'part-a', placement: partitionPlacement(!partitionAExcluded, 'az-x') },
        { uuid: 'part-b', placement: partitionPlacement(true, 'az-1') }
      ] as any;
      return geo;
    };
    const addAzToPartitionB = (geo: Universe, azOnePreferred: number) =>
      buildGeoPartitionPlacementEditPayload(geo, 'part-b', twoAzResilience, {
        ...zones(0, 0),
        replicationFactor: 2,
        availabilityZones: {
          [region.code]: [
            { uuid: 'az-1', name: 'us-west-2a', nodeCount: 1, preffered: azOnePreferred },
            { uuid: 'az-3', name: 'us-west-2c', nodeCount: 1, preffered: 0 }
          ]
        }
      } as any)
        .partitionsSpec.find((p) => p.uuid === 'part-b')!
        .placement!.cloud_list[0].region_list?.[0].az_list?.map((a) => a.leader_affinity);

    it('is excluded when another partition has an excluded AZ', () => {
      // az-1 is seeded as preferred (rank 1) because az-x in partition A is excluded.
      expect(addAzToPartitionB(geoUniverse(true), 1)).toEqual([true, false]);
    });

    it('is affinitized when no partition has an excluded AZ', () => {
      expect(addAzToPartitionB(geoUniverse(false), 0)).toEqual([true, true]);
    });
  });

  it('keeps the ranks of a ranked universe and does not promote the rank-0 AZ', () => {
    const ranked = universe();
    const azList =
      ranked.spec!.clusters![0].placement_spec!.cloud_list[0].region_list![0].az_list!;
    azList[0].leader_preference = 1;
    azList[1].leader_affinity = true;
    azList[1].leader_preference = 0;
    const payload = buildPrimaryPlacementEditPayload(ranked, twoAzResilience, {
      ...zones(1, 0),
      availabilityZones: {
        [region.code]: [
          { uuid: 'az-1', name: 'us-west-2a', nodeCount: 1, preffered: 1 },
          { uuid: 'az-2', name: 'us-west-2b', nodeCount: 2, preffered: 0 }
        ]
      }
    } as any);
    const azs = payload.placementSpec.cloud_list[0].region_list?.[0].az_list ?? [];
    expect(azs[0]).toMatchObject({ leader_affinity: true, leader_preference: 1 });
    expect(azs[1].leader_preference).toBeUndefined();
  });

  it('writes create-style values when the user changes a Preferred value', () => {
    const ranked = universe();
    const azList =
      ranked.spec!.clusters![0].placement_spec!.cloud_list[0].region_list![0].az_list!;
    azList[0].leader_preference = 1;
    azList[1].leader_affinity = true;
    azList[1].leader_preference = 0;
    // User sets the only ranked AZ (az-1) to No.
    const payload = buildPrimaryPlacementEditPayload(ranked, twoAzResilience, {
      ...zones(0, 0),
      availabilityZones: {
        [region.code]: [
          { uuid: 'az-1', name: 'us-west-2a', nodeCount: 1, preffered: 0 },
          { uuid: 'az-2', name: 'us-west-2b', nodeCount: 2, preffered: 0 }
        ]
      }
    } as any);
    const azs = payload.placementSpec.cloud_list[0].region_list?.[0].az_list ?? [];
    expect(azs.map((a) => a.leader_affinity)).toEqual([true, true]);
    expect(azs.some((a) => 'leader_preference' in a)).toBe(false);
  });

  it('preserves stored affinity when the universe has no preference configured', () => {
    const plain = universe();
    plain.spec!.clusters![0].placement_spec!.cloud_list[0].region_list![0].az_list![1].leader_affinity = true;
    const payload = buildPrimaryPlacementEditPayload(plain, twoAzResilience, {
      ...zones(0, 0),
      availabilityZones: {
        [region.code]: [
          { uuid: 'az-1', name: 'us-west-2a', nodeCount: 1, preffered: 0 },
          { uuid: 'az-2', name: 'us-west-2b', nodeCount: 2, preffered: 0 }
        ]
      }
    } as any);
    const azs = payload.placementSpec.cloud_list[0].region_list?.[0].az_list ?? [];
    expect(azs.map((a) => a.leader_affinity)).toEqual([true, true]);
  });

  it('does not add a default region the universe lacks, and keeps an existing one', () => {
    const none = buildPrimaryPlacementEditPayload(universe(), twoAzResilience, zones(1, 0) as any);
    expect(none.placementSpec.cloud_list[0].default_region).toBeUndefined();
    const kept = buildPrimaryPlacementEditPayload(
      universe('region-1'),
      twoAzResilience,
      zones(1, 0) as any
    );
    expect(kept.placementSpec.cloud_list[0].default_region).toBe('region-1');
  });
});

describe('getNodesAvailabilityDefaultsForEditPlacement', () => {
  it('uses primary placement and dedicated flag for non geo-partition universes', () => {
    const universe = {
      info: {
        universe_uuid: 'u-2'
      },
      spec: {
        clusters: [
          {
            uuid: 'primary-2',
            cluster_type: PRIMARY,
            replication_factor: 5,
            node_spec: {
              dedicated_nodes: true
            },
            placement_spec: {
              cloud_list: [
                {
                  uuid: 'cloud-2',
                  code: 'aws',
                  default_region: 'region-a',
                  region_list: [
                    {
                      uuid: 'region-a',
                      code: 'us-east-1',
                      name: 'US East',
                      az_list: [{ uuid: 'az-a1', name: 'us-east-1a', num_nodes_in_az: 3 }]
                    }
                  ]
                }
              ]
            }
          }
        ]
      }
    } as Universe;

    const defaults = getNodesAvailabilityDefaultsForEditPlacement(universe);
    expect(defaults.useDedicatedNodes).toBe(true);
    expect(defaults.replicationFactor).toBe(5);
    expect(defaults.availabilityZones['us-east-1'][0].nodeCount).toBe(3);
  });

  it('uses default partition placement/rf when selected partition is not provided', () => {
    const universe = {
      info: {
        universe_uuid: 'u-3'
      },
      spec: {
        clusters: [
          {
            uuid: 'primary-3',
            cluster_type: PRIMARY,
            replication_factor: 3,
            node_spec: {
              dedicated_nodes: true
            },
            placement_spec: {
              cloud_list: [
                {
                  uuid: 'cloud-3',
                  code: 'aws',
                  default_region: 'region-b',
                  region_list: [
                    {
                      uuid: 'region-b',
                      code: 'us-west-1',
                      name: 'US West',
                      az_list: [{ uuid: 'az-b1', name: 'us-west-1a', num_nodes_in_az: 1 }]
                    }
                  ]
                }
              ]
            },
            partitions_spec: [
              {
                uuid: 'partition-a',
                name: 'p-a',
                replication_factor: 5,
                placement: {
                  cloud_list: [
                    {
                      uuid: 'cloud-3',
                      code: 'aws',
                      default_region: 'region-b',
                      region_list: [
                        {
                          uuid: 'region-b',
                          code: 'us-west-1',
                          name: 'US West',
                          az_list: [
                            { uuid: 'az-b2', name: 'us-west-1b', num_nodes_in_az: 2 }
                          ]
                        }
                      ]
                    }
                  ]
                }
              },
              {
                uuid: 'partition-default',
                name: 'p-default',
                default_partition: true,
                replication_factor: 7,
                placement: {
                  cloud_list: [
                    {
                      uuid: 'cloud-3',
                      code: 'aws',
                      default_region: 'region-b',
                      region_list: [
                        {
                          uuid: 'region-b',
                          code: 'us-west-1',
                          name: 'US West',
                          az_list: [
                            { uuid: 'az-b3', name: 'us-west-1c', num_nodes_in_az: 4 }
                          ]
                        }
                      ]
                    }
                  ]
                }
              }
            ]
          }
        ]
      }
    } as Universe;

    const defaults = getNodesAvailabilityDefaultsForEditPlacement(universe);
    expect(defaults.useDedicatedNodes).toBe(true);
    expect(defaults.replicationFactor).toBe(7);
    expect(defaults.availabilityZones['us-west-1'][0]).toMatchObject({
      uuid: 'az-b3',
      nodeCount: 4
    });
  });

  it('uses selected partition placement/rf when selected partition is provided', () => {
    const universe = {
      info: {
        universe_uuid: 'u-4'
      },
      spec: {
        clusters: [
          {
            uuid: 'primary-4',
            cluster_type: PRIMARY,
            replication_factor: 3,
            node_spec: {
              dedicated_nodes: false
            },
            placement_spec: {
              cloud_list: [
                {
                  uuid: 'cloud-4',
                  code: 'aws',
                  default_region: 'region-c',
                  region_list: [
                    {
                      uuid: 'region-c',
                      code: 'eu-central-1',
                      name: 'EU Central',
                      az_list: [{ uuid: 'az-c1', name: 'eu-central-1a', num_nodes_in_az: 1 }]
                    }
                  ]
                }
              ]
            },
            partitions_spec: [
              {
                uuid: 'partition-a',
                name: 'p-a',
                replication_factor: 6,
                placement: {
                  cloud_list: [
                    {
                      uuid: 'cloud-4',
                      code: 'aws',
                      default_region: 'region-c',
                      region_list: [
                        {
                          uuid: 'region-c',
                          code: 'eu-central-1',
                          name: 'EU Central',
                          az_list: [
                            { uuid: 'az-c2', name: 'eu-central-1b', num_nodes_in_az: 5 }
                          ]
                        }
                      ]
                    }
                  ]
                }
              },
              {
                uuid: 'partition-default',
                name: 'p-default',
                default_partition: true,
                replication_factor: 7,
                placement: {
                  cloud_list: [
                    {
                      uuid: 'cloud-4',
                      code: 'aws',
                      default_region: 'region-c',
                      region_list: [
                        {
                          uuid: 'region-c',
                          code: 'eu-central-1',
                          name: 'EU Central',
                          az_list: [
                            { uuid: 'az-c3', name: 'eu-central-1c', num_nodes_in_az: 3 }
                          ]
                        }
                      ]
                    }
                  ]
                }
              }
            ]
          }
        ]
      }
    } as Universe;

    const defaults = getNodesAvailabilityDefaultsForEditPlacement(universe, 'partition-a');
    expect(defaults.useDedicatedNodes).toBe(false);
    expect(defaults.replicationFactor).toBe(6);
    expect(defaults.availabilityZones['eu-central-1'][0]).toMatchObject({
      uuid: 'az-c2',
      nodeCount: 5
    });
  });
});

describe('getResilientType', () => {
  const t = ((key: string, options?: Record<string, unknown>) => {
    if (key === 'notResilient') return 'Not Resilient to outages';
    return `${key}:${options?.count as number}`;
  }) as unknown as TFunction;

  const makePlacementSpec = (regionAzNodeLayout: number[][]): ClusterPlacementSpec =>
    ({
    cloud_list: [
      {
        uuid: 'cloud-1',
        code: 'aws',
        default_region: 'region-1',
        region_list: regionAzNodeLayout.map((azNodeCounts, regionIndex) => ({
          uuid: `region-${regionIndex + 1}`,
          code: `r${regionIndex + 1}`,
          name: `Region ${regionIndex + 1}`,
          az_list: azNodeCounts.map((nodeCount, azIndex) => ({
            uuid: `r${regionIndex + 1}-az-${azIndex + 1}`,
            code: `r${regionIndex + 1}az${azIndex + 1}`,
            name: `r${regionIndex + 1}az${azIndex + 1}`,
            num_nodes_in_az: nodeCount
          }))
        }))
      }
    ]
  } as unknown as ClusterPlacementSpec);

  it('infers region-level resilience when regions equal RF', () => {
    const placementSpec = makePlacementSpec([[1], [1], [1]]);
    expect(getResilientType(placementSpec, 3, t)).toBe('regionResilient:1');
  });

  it('infers az-level resilience when regions are fewer than RF and AZ count equals RF', () => {
    const placementSpec = makePlacementSpec([[1, 1], [1]]);
    expect(getResilientType(placementSpec, 3, t)).toBe('azResilient:1');
  });

  it('infers node-level resilience when regions and AZs are fewer than RF', () => {
    const placementSpec = makePlacementSpec([[2, 3]]);
    expect(getResilientType(placementSpec, 3, t)).toBe('nodeResilient:1');
  });

  it('returns not resilient when RF is 1', () => {
    const placementSpec = makePlacementSpec([[1]]);
    expect(getResilientType(placementSpec, 1, t)).toBe('Not Resilient to outages');
  });

  it('returns not resilient for uninferable placement layout', () => {
    const placementSpec = makePlacementSpec([[1, 1, 1]]);
    expect(getResilientType(placementSpec, 2, t)).toBe('Not Resilient to outages');
  });
});

describe('resolveEditPlacementNodesOnSave', () => {
  const defaults: NodeAvailabilityProps = {
    availabilityZones: {
      r0: [{ uuid: 'az-1', name: 'Z0', nodeCount: 2, preffered: 1 }]
    },
    useDedicatedNodes: true,
    replicationFactor: 3
  };
  const emptyZones = (): NodeAvailabilityProps => ({
    availabilityZones: {},
    useDedicatedNodes: false
  });

  it.each([[undefined], [emptyZones()], [{ ...emptyZones(), useDedicatedNodes: true }]])(
    're-seeds when zones empty %#',
    (incoming) => {
      expect(resolveEditPlacementNodesOnSave(incoming, defaults)).toBe(defaults);
    }
  );

  it('passes through non-empty', () => {
    const placement: NodeAvailabilityProps = {
      availabilityZones: {
        r0: [{ uuid: 'x', name: 'Edited', nodeCount: 1, preffered: 1 }]
      },
      useDedicatedNodes: false
    };
    expect(resolveEditPlacementNodesOnSave(placement, defaults)).toBe(placement);
  });
});
