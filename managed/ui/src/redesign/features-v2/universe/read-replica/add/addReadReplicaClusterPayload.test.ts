import { describe, expect, it } from 'vitest';
import {
  buildReadReplicaClusterSizingAndPlacement,
  mapAddReadReplicaClusterPayload
} from './addReadReplicaClusterPayload';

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

describe('mapAddReadReplicaClusterPayload gflags', () => {
  const gflagsFor = (customizeRRFlags: boolean, gFlags: unknown[]) =>
    mapAddReadReplicaClusterPayload(
      { ...mkContext(), databaseSettings: { customizeRRFlags, gFlags } } as any,
      regions
    ).gflags;

  it('omits gflags when not customized, so the primary gflags are copied', () => {
    expect(gflagsFor(false, [{ Name: 'f', TSERVER: 'v' }])).toBeUndefined();
  });

  it('sends empty gflags when customized to none', () => {
    expect(gflagsFor(true, [])).toEqual({ master: {}, tserver: {} });
  });

  it('sends the tserver gflags when customized', () => {
    expect(gflagsFor(true, [{ Name: 'f', TSERVER: 'v', MASTER: 'm' }])).toEqual({
      master: {},
      tserver: { f: 'v' }
    });
  });
});
