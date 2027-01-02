import { describe, expect, it } from 'vitest';
import { sumHourlyCostByProvider } from './rrProviderCosts';
import { buildUniverseSpecForReadReplicaPricing } from './buildUniverseSpecForReadReplicaPricing';

describe('sumHourlyCostByProvider', () => {
  it('adds primary and read replica prices per provider, in the given order', () => {
    const primary = { resources_per_provider: { aws: { price_per_hour: 1.5 } } } as any;
    const rr = {
      resources_per_provider: { aws: { price_per_hour: 0.5 }, azu: { price_per_hour: 2 } }
    } as any;
    expect(sumHourlyCostByProvider(['azu', 'aws', 'gcp'], primary, rr)).toEqual([
      { providerUuid: 'azu', hourly: 2 },
      { providerUuid: 'aws', hourly: 2 },
      { providerUuid: 'gcp', hourly: undefined }
    ]);
  });
});

describe('read replica pricing spec', () => {
  it('prices a multi-provider read replica through provider_specs', () => {
    const storage = { volume_size: 100, num_volumes: 1 };
    const primary = {
      uuid: 'p',
      cluster_type: 'PRIMARY',
      num_nodes: 3,
      provider_specs: [
        {
          provider: 'aws-p',
          nodes_specs: {
            tserver_specification: { instance_type: 'c5.large', storage_spec: storage }
          }
        }
      ],
      placement_spec: {
        cloud_list: [{ uuid: 'aws-p', code: 'aws', region_list: [{ uuid: 'use1' }] }]
      }
    };
    const spec = buildUniverseSpecForReadReplicaPricing(
      {
        universeData: { spec: { clusters: [primary] }, info: { arch: 'x86_64' } },
        regionsAndAZ: {
          regions: [
            {
              regionUuid: 'use1',
              providerUuid: 'aws-p',
              zones: [{ zoneUuid: 'a', nodeCount: 2, dataCopies: 1 }]
            }
          ]
        },
        instanceByProvider: {
          'aws-p': { inheritPrimaryInstance: true, settings: {} }
        }
      } as any,
      [
        {
          uuid: 'use1',
          code: 'us-east-1',
          name: 'use1',
          providerUuid: 'aws-p',
          providerCode: 'aws',
          zones: [{ uuid: 'a', name: 'a' }]
        }
      ] as any,
      'rr-pricing'
    );
    const cluster = spec?.spec.clusters[0];
    expect(cluster?.cluster_type).toBe('PRIMARY');
    expect(cluster?.provider_spec).toBeUndefined();
    expect(cluster?.provider_specs?.[0]).toMatchObject({
      provider: 'aws-p',
      region_list: ['use1'],
      nodes_specs: { tserver_specification: { instance_type: 'c5.large' } }
    });
    expect(cluster?.node_spec).toEqual({ dedicated_nodes: false });
  });
});

describe('read replica edit pricing spec', () => {
  it('prices an edit of a multi-provider read replica through merged provider_specs', () => {
    const storage = { volume_size: 100, num_volumes: 1 };
    const primary = {
      uuid: 'p',
      cluster_type: 'PRIMARY',
      provider_specs: [
        {
          provider: 'aws-p',
          nodes_specs: {
            tserver_specification: { instance_type: 'c5.large', storage_spec: storage }
          }
        }
      ],
      placement_spec: {
        cloud_list: [{ uuid: 'aws-p', code: 'aws', region_list: [{ uuid: 'use1' }] }]
      }
    };
    const rrEntry = {
      provider: 'aws-p',
      nodes_specs: { tserver_specification: { instance_type: 'm5.large', storage_spec: storage } }
    };
    const rr = {
      uuid: 'rr',
      cluster_type: 'ASYNC',
      num_nodes: 1,
      node_spec: { dedicated_nodes: false },
      provider_spec: { region_list: ['use1'] },
      provider_specs: [rrEntry],
      placement_spec: primary.placement_spec
    };
    const spec = buildUniverseSpecForReadReplicaPricing(
      {
        universeData: { spec: { clusters: [primary, rr] }, info: { arch: 'x86_64' } },
        isEditPlacementOnly: true,
        regionsAndAZ: {
          regions: [
            {
              regionUuid: 'use1',
              providerUuid: 'aws-p',
              zones: [{ zoneUuid: 'a', nodeCount: 2, dataCopies: 1 }]
            }
          ]
        },
        instanceSettings: { inheritPrimaryInstance: false }
      } as any,
      [
        {
          uuid: 'use1',
          code: 'us-east-1',
          name: 'use1',
          providerUuid: 'aws-p',
          providerCode: 'aws',
          zones: [{ uuid: 'a', name: 'a' }]
        }
      ] as any,
      'rr-pricing'
    );
    const cluster = spec?.spec.clusters[0];
    expect(cluster?.provider_specs).toEqual([rrEntry]);
    expect(cluster?.provider_spec).toBeUndefined();
    expect(cluster?.num_nodes).toBe(2);
  });
});
