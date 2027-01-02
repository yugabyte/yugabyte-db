import { ClusterSpec, Universe } from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import {
  getClouds,
  getMapRegionPins,
  getNodeTypes,
  getPodCounts,
  hasOnPrem,
  isDedicated,
  isKubernetes
} from './utils';

const az = (n: number) => ({ uuid: 'az', name: 'az', replication_factor: 1, num_nodes_in_az: n });
const cluster = {
  uuid: 'c1',
  cluster_type: 'PRIMARY',
  num_nodes: 6,
  replication_factor: 3,
  node_spec: { tserver: { instance_type: 'm6g.xlarge' } },
  provider_spec: { provider: 'p-aws' },
  placement_spec: {
    cloud_list: [
      {
        code: 'aws',
        uuid: 'p-aws',
        region_list: [{ uuid: 'r1', code: 'r1', az_list: [az(2), az(2)] }]
      },
      {
        code: 'gcp',
        uuid: 'p-gcp',
        region_list: [
          { uuid: 'r2', code: 'r2', az_list: [az(1)] },
          { uuid: 'r3', code: 'r3', az_list: [az(1)] }
        ]
      }
    ]
  }
} as ClusterSpec;
const universe = (nodes: any[] = [], c = cluster) =>
  ({ spec: { clusters: [c] }, info: { node_details_set: nodes } }) as unknown as Universe;
const node = (dedicated_to: string, cloud: string, instance_type: string) => ({
  placement_uuid: 'c1',
  dedicated_to,
  cloud_info: { cloud, instance_type }
});

describe('overview utils', () => {
  it('summarises each cloud', () => {
    expect(getClouds(cluster)).toEqual([
      { code: 'aws', providerUUID: 'p-aws', regions: 1, azs: 2, nodes: 4 },
      { code: 'gcp', providerUUID: 'p-gcp', regions: 2, azs: 2, nodes: 2 }
    ]);
  });

  it('prefers per-node instance types over the cluster default', () => {
    expect(getNodeTypes(universe([node('EITHER', 'gcp', 'n2-standard-4')]), cluster)).toEqual([
      { code: 'gcp', providerUUID: 'p-gcp', instanceType: 'n2-standard-4' }
    ]);
    expect(getNodeTypes(universe(), cluster)).toHaveLength(6);
  });
});

describe('two providers on the same cloud', () => {
  const placementOf = (uuid: string) => ({
    code: 'aws',
    uuid,
    region_list: [{ uuid: 'r', code: 'r', az_list: [{ ...az(1), uuid: `${uuid}-az` }] }]
  });
  const twoAws = {
    ...cluster,
    placement_spec: { cloud_list: [placementOf('a'), placementOf('b')] }
  } as ClusterSpec;
  const u = universe(
    [{ ...node('TSERVER', 'aws', 'm6g.large'), az_uuid: 'b-az', is_master: true }],
    twoAws
  );
  (u.info!.node_details_set![0].cloud_info as any).region = 'r';

  it('resolves a node to the provider that owns its AZ', () => {
    expect(getNodeTypes(u, twoAws).map((n) => n.providerUUID)).toEqual(['b']);
    expect(getMapRegionPins(u).map((p) => p.hasMaster)).toEqual([false, true]);
  });
});

describe('dedicated universes', () => {
  const dedicated = { ...cluster, dedicated_nodes: true } as ClusterSpec;
  const u = universe(
    [node('MASTER', 'aws', 'm6g.large'), node('TSERVER', 'aws', 'm6g.xlarge')],
    dedicated
  );

  it('splits master and tserver nodes', () => {
    expect(getNodeTypes(u, dedicated).map((n) => n.instanceType)).toEqual(['m6g.xlarge']);
    expect(getNodeTypes(u, dedicated, 'MASTER').map((n) => n.instanceType)).toEqual(['m6g.large']);
  });

  it('has no master nodes to report without node data', () => {
    expect(getNodeTypes(universe([], dedicated), dedicated, 'MASTER')).toEqual([]);
  });
});

describe('kubernetes universes', () => {
  const k8s = {
    ...cluster,
    num_nodes: 6,
    node_spec: {
      k8s_tserver_resource_spec: { cpu_core_count: 4, memory_gib: 16 },
      k8s_master_resource_spec: { cpu_core_count: 2, memory_gib: 4 }
    },
    placement_spec: {
      cloud_list: [
        {
          code: 'kubernetes',
          uuid: 'p-k8s',
          region_list: [{ uuid: 'r', code: 'r', az_list: [az(6)] }]
        }
      ]
    }
  } as ClusterSpec;
  const pods = [
    ...Array.from({ length: 3 }, () => ({ placement_uuid: 'c1', dedicated_to: 'MASTER' })),
    ...Array.from({ length: 6 }, () => ({ placement_uuid: 'c1', is_tserver: true }))
  ];

  it('treats kubernetes as dedicated and counts master and tserver pods', () => {
    expect(isKubernetes(k8s)).toBe(true);
    expect(isDedicated(k8s)).toBe(true);
    expect(getPodCounts(universe(pods as any, k8s), k8s)).toEqual({ MASTER: 3, TSERVER: 6 });
    expect(getPodCounts(universe([], k8s), k8s)).toEqual({
      MASTER: cluster.replication_factor,
      TSERVER: 6
    });
  });

  it('flags on-prem placements', () => {
    const onprem = {
      ...cluster,
      placement_spec: { cloud_list: [{ code: 'onprem', uuid: 'p', region_list: [] }] }
    } as ClusterSpec;
    expect(hasOnPrem(universe([], onprem))).toBe(true);
    expect(hasOnPrem(universe())).toBe(false);
  });
});

describe('getMapRegionPins', () => {
  it('marks master and preferred regions', () => {
    const ranked = JSON.parse(JSON.stringify(cluster)) as ClusterSpec;
    ranked.placement_spec!.cloud_list[0].region_list[0].az_list[0].leader_preference = 1;
    const master = {
      placement_uuid: 'c1',
      is_master: true,
      cloud_info: { cloud: 'gcp', region: 'r2' }
    };
    const pins = getMapRegionPins(universe([master], ranked));
    expect(pins.map((p) => [p.regionName, p.isPreferred, p.hasMaster])).toEqual([
      ['r1', true, false],
      ['r2', false, true],
      ['r3', false, false]
    ]);
  });
});
