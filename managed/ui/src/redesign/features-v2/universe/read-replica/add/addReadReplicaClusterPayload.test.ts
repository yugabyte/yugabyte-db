import { describe, expect, it } from 'vitest';
import {
  buildReadReplicaClusterSizingAndPlacement,
  sumReadReplicaNodeCountsByProvider
} from './addReadReplicaClusterPayload';
import { getRegionsAndAZFromReadReplicaCluster } from './AddReadReplicaUtils';

const cloud = { uuid: 'prov', code: 'aws' };
const mkContext = (rr?: unknown) =>
  ({
    universeData: {
      spec: {
        clusters: [
          {
            uuid: 'p',
            cluster_type: 'PRIMARY',
            provider_spec: { provider: 'prov' },
            partitions_spec: [{ uuid: 'pp', default_partition: true, placement: { cloud_list: [cloud] } }]
          },
          ...(rr ? [rr] : [])
        ]
      }
    },
    regionsAndAZ: {
      regions: [{ regionUuid: 'r1', zones: [{ zoneUuid: 'z1', nodeCount: 1, dataCopies: 1 }] }]
    },
    instanceSettings: { instanceType: 'm5', deviceInfo: { volumeSize: 10, numVolumes: 1 } }
  } as any);
const regions = [{ uuid: 'r1', code: 'r1', name: 'r1', zones: [{ uuid: 'z1', name: 'z1', subnet: 's' }] }] as any;

describe('buildReadReplicaClusterSizingAndPlacement', () => {
  it('keeps the stored RR default partition uuid on edit', () => {
    const rr = {
      uuid: 'rr',
      cluster_type: 'ASYNC',
      partitions_spec: [
        { uuid: 'rr-def', name: 'rrdef', default_partition: true, tablespace_name: 'ts', placement: { cloud_list: [cloud] } }
      ]
    };
    const res = buildReadReplicaClusterSizingAndPlacement(mkContext(rr), regions);
    expect(res.partitions_spec?.[0]).toMatchObject({ uuid: 'rr-def', name: 'rrdef', tablespace_name: 'ts' });
  });

  it('uses placement_spec when the stored RR has no partitions', () => {
    const rr = { uuid: 'rr', cluster_type: 'ASYNC', placement_spec: { cloud_list: [cloud] } };
    const res = buildReadReplicaClusterSizingAndPlacement(mkContext(rr), regions);
    expect(res.placement_spec).toBeDefined();
    expect(res.partitions_spec).toBeUndefined();
  });
});

describe('multi-provider read replica placement', () => {
  const primaryClouds = [
    { uuid: 'aws-p', code: 'aws', region_list: [{ uuid: 'use1' }] },
    { uuid: 'azu-p', code: 'azu', region_list: [] }
  ];
  const multiRegions = [
    { uuid: 'use1', code: 'us-east-1', name: 'N. Virginia', providerUuid: 'aws-p', providerCode: 'aws', zones: [{ uuid: 'use1a', name: 'us-east-1a', subnet: 's' }] },
    { uuid: 'wus2', code: 'westus2', name: 'Washington', providerUuid: 'azu-p', providerCode: 'azu', zones: [{ uuid: 'wus2-1', name: 'westus2-1', subnet: 's' }] },
    { uuid: 'gce1', code: 'us-east1', name: 'S. Carolina', providerUuid: 'gcp-p', providerCode: 'gcp', zones: [{ uuid: 'gce1b', name: 'us-east1-b', subnet: 's' }] }
  ] as any;
  const zone = (zoneUuid: string) => ({ zoneUuid, nodeCount: 3, dataCopies: 1 });
  const mkMultiContext = (rows: unknown[]) =>
    ({
      universeData: {
        spec: {
          clusters: [
            {
              uuid: 'p',
              cluster_type: 'PRIMARY',
              node_spec: undefined,
              provider_specs: [
                { provider: 'aws-p', image_bundle_uuid: 'ib-aws' },
                { provider: 'azu-p', image_bundle_uuid: 'ib-azu' }
              ],
              placement_spec: { cloud_list: primaryClouds }
            }
          ]
        }
      },
      regionsAndAZ: { regions: rows },
      instanceSettings: { inheritPrimaryInstance: true, imageBundleUUID: 'ib-aws' }
    } as any);

  it('sends one placement cloud per provider, with the default region on its own cloud only', () => {
    const res = buildReadReplicaClusterSizingAndPlacement(
      mkMultiContext([
        { regionUuid: 'use1', providerUuid: 'aws-p', zones: [zone('use1a')] },
        { regionUuid: 'wus2', providerUuid: 'azu-p', zones: [zone('wus2-1')] }
      ]),
      multiRegions
    );
    const clouds = res.placement_spec?.cloud_list ?? [];
    expect(clouds.map((c) => [c.uuid, c.code])).toEqual([
      ['aws-p', 'aws'],
      ['azu-p', 'azu']
    ]);
    expect(clouds[0].default_region).toBe('use1');
    expect(clouds[1].default_region).toBeUndefined();
    expect(clouds[1].region_list?.[0]).toMatchObject({ uuid: 'wus2', code: 'westus2' });
    expect(res.num_nodes).toBe(6);
    expect(res.provider_spec).toEqual({ region_list: ['use1', 'wus2'] });
    expect(res.node_spec).toEqual({ dedicated_nodes: false });
  });

  it('takes the cloud code from the region list when the primary has no placement there', () => {
    const res = buildReadReplicaClusterSizingAndPlacement(
      mkMultiContext([{ regionUuid: 'gce1', providerUuid: 'gcp-p', zones: [zone('gce1b')] }]),
      multiRegions
    );
    expect(res.placement_spec?.cloud_list).toMatchObject([
      { uuid: 'gcp-p', code: 'gcp', default_region: 'gce1' }
    ]);
  });

  it('falls back to the region list provider when the row has none', () => {
    const res = buildReadReplicaClusterSizingAndPlacement(
      mkMultiContext([{ regionUuid: 'wus2', zones: [zone('wus2-1')] }]),
      multiRegions
    );
    expect(res.placement_spec?.cloud_list?.[0]).toMatchObject({ uuid: 'azu-p', code: 'azu' });
  });

  it('keeps the single-provider shape for a single-provider primary', () => {
    const res = buildReadReplicaClusterSizingAndPlacement(mkContext(), regions);
    expect(res.partitions_spec?.[0].placement?.cloud_list).toMatchObject([
      { uuid: 'prov', code: 'aws', default_region: 'r1' }
    ]);
  });

  it('sums nodes per provider', () => {
    const counts = sumReadReplicaNodeCountsByProvider({
      regions: [
        { regionUuid: 'use1', providerUuid: 'aws-p', zones: [zone('use1a'), zone('use1b')] },
        { regionUuid: 'wus2', providerUuid: 'azu-p', zones: [zone('wus2-1')] },
        { regionUuid: null, providerUuid: null, zones: [zone('x')] }
      ]
    });
    expect([...counts.entries()]).toEqual([
      ['aws-p', 6],
      ['azu-p', 3]
    ]);
  });
});

describe('getRegionsAndAZFromReadReplicaCluster', () => {
  it('tags each loaded region with its cloud provider', () => {
    const res = getRegionsAndAZFromReadReplicaCluster(
      {
        placement_spec: {
          cloud_list: [
            { uuid: 'aws-p', code: 'aws', region_list: [{ uuid: 'use1', az_list: [{ uuid: 'a', num_nodes_in_az: 2, replication_factor: 1 }] }] },
            { uuid: 'azu-p', code: 'azu', region_list: [{ uuid: 'wus2', az_list: [{ uuid: 'b', num_nodes_in_az: 1, replication_factor: 1 }] }] }
          ]
        }
      } as any,
      3
    );
    expect(res?.regions.map((r) => [r.regionUuid, r.providerUuid])).toEqual([
      ['use1', 'aws-p'],
      ['wus2', 'azu-p']
    ]);
  });
});
