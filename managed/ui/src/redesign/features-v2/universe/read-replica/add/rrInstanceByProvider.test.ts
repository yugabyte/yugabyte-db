import { describe, expect, it } from 'vitest';
import {
  buildReadReplicaProviderSpecs,
  getDefaultInstanceByProvider,
  getPlacedProviderUuids,
  getPrimaryInstanceSettings,
  getProvidersAddedByEdit,
  isProviderInstanceReady,
  usesPerProviderInstances
} from './rrInstanceByProvider';
import {
  buildReadReplicaClusterSizingAndPlacement,
  mapEditReadReplicaClusterSpec
} from './addReadReplicaClusterPayload';

const storage = { volume_size: 100, num_volumes: 1, storage_type: 'GP3' };
const multiPrimary = {
  uuid: 'p',
  cluster_type: 'PRIMARY',
  provider_specs: [
    {
      provider: 'aws-p',
      image_bundle_uuid: 'ib-aws',
      access_key_code: 'key-aws',
      instance_tags: { team: 'db' },
      nodes_specs: {
        tserver_specification: { instance_type: 'c6g.12xlarge', storage_spec: storage },
        master_specification: { instance_type: 'm5.large', storage_spec: storage }
      }
    },
    { provider: 'azu-p', access_key_code: 'key-azu' }
  ],
  placement_spec: {
    cloud_list: [
      { uuid: 'aws-p', code: 'aws', region_list: [{ uuid: 'use1' }] },
      { uuid: 'azu-p', code: 'azu', region_list: [] }
    ]
  }
} as any;
const providers = [
  { uuid: 'aws-p', code: 'aws', nodeCount: 3, inUse: true },
  { uuid: 'azu-p', code: 'azu', nodeCount: 0, inUse: false }
];
const azureSettings = {
  arch: 'x86_64',
  imageBundleUUID: 'ib-azu',
  useSpotInstance: false,
  instanceType: 'Standard_D48ps_v5',
  masterInstanceType: null,
  deviceInfo: {
    volumeSize: 100,
    numVolumes: 1,
    storageType: 'Premium_LRS',
    storageClass: 'standard'
  },
  masterDeviceInfo: null
} as any;

describe('usesPerProviderInstances', () => {
  const single = { provider_spec: { provider: 'aws-p' } } as any;
  it('keeps the single form for a single-provider primary on its own provider', () => {
    expect(usesPerProviderInstances(single, ['aws-p'], providers, true)).toBe(false);
  });
  it('configures per provider for a new cloud, several providers or a multi-provider primary', () => {
    expect(usesPerProviderInstances(single, ['azu-p'], providers, true)).toBe(true);
    expect(usesPerProviderInstances(single, ['aws-p', 'azu-p'], providers, true)).toBe(true);
    expect(usesPerProviderInstances(multiPrimary, ['aws-p'], providers, true)).toBe(true);
  });
  it('keeps the single form with the multi-provider UI off', () => {
    expect(usesPerProviderInstances(multiPrimary, ['aws-p'], providers, false)).toBe(false);
    expect(usesPerProviderInstances(single, ['aws-p', 'azu-p'], providers, false)).toBe(false);
  });
});

describe('getPlacedProviderUuids', () => {
  it('lists providers in placement order, falling back to the region list', () => {
    const regions = [{ uuid: 'wus2', providerUuid: 'azu-p' }] as any;
    const placement = {
      regions: [
        { regionUuid: 'wus2', zones: [] },
        { regionUuid: 'use1', providerUuid: 'aws-p', zones: [] },
        { regionUuid: 'use2', providerUuid: 'aws-p', zones: [] }
      ]
    };
    expect(getPlacedProviderUuids(placement, regions)).toEqual(['azu-p', 'aws-p']);
  });
});

describe('default per-provider instances', () => {
  it('inherits on a provider with primary nodes and starts blank on a new one', () => {
    const defaults = getDefaultInstanceByProvider(
      multiPrimary,
      ['aws-p', 'azu-p'],
      providers,
      'x86_64' as any
    );
    expect(defaults['aws-p'].inheritPrimaryInstance).toBe(true);
    expect(defaults['aws-p'].settings).toMatchObject({
      instanceType: 'c6g.12xlarge',
      imageBundleUUID: 'ib-aws',
      deviceInfo: { volumeSize: 100, numVolumes: 1 }
    });
    expect(defaults['azu-p'].inheritPrimaryInstance).toBe(false);
    expect(isProviderInstanceReady(defaults['azu-p'], 'azu')).toBe(false);
  });

  it('has no primary settings to copy for a provider without node settings', () => {
    expect(getPrimaryInstanceSettings(multiPrimary, 'azu-p', 'azu', undefined)).toBeNull();
  });

  it('carries the primary volume encryption', () => {
    const encrypted = {
      ...multiPrimary,
      provider_specs: [
        {
          provider: 'aws-p',
          nodes_specs: {
            tserver_specification: {
              instance_type: 'c5.large',
              storage_spec: {
                ...storage,
                cloud_volume_encryption: { enable_volume_encryption: true, kms_config_uuid: 'kms' }
              }
            }
          }
        }
      ]
    };
    expect(getPrimaryInstanceSettings(encrypted, 'aws-p', 'aws', undefined)).toMatchObject({
      enableEbsVolumeEncryption: true,
      ebsKmsConfigUUID: 'kms'
    });
  });

  it('never converts single-provider fields into an entry', () => {
    const single = {
      provider_spec: { provider: 'aws-p' },
      node_spec: { instance_type: 'm5.large', storage_spec: storage }
    } as any;
    expect(getPrimaryInstanceSettings(single, 'aws-p', 'aws', undefined)).toBeNull();
  });
});

describe('buildReadReplicaProviderSpecs', () => {
  it('copies the primary entry without masters, or uses the form settings', () => {
    const specs = buildReadReplicaProviderSpecs(
      multiPrimary,
      {
        'aws-p': { inheritPrimaryInstance: true, settings: azureSettings },
        'azu-p': { inheritPrimaryInstance: false, settings: azureSettings }
      },
      new Map([
        ['aws-p', ['use1']],
        ['azu-p', ['wus2']]
      ]),
      new Map([
        ['aws-p', 'aws'],
        ['azu-p', 'azu']
      ])
    );
    expect(specs[0]).toMatchObject({
      provider: 'aws-p',
      region_list: ['use1'],
      image_bundle_uuid: 'ib-aws',
      access_key_code: 'key-aws',
      instance_tags: { team: 'db' }
    });
    expect(specs[0].nodes_specs?.master_specification).toBeUndefined();
    expect(specs[1]).toMatchObject({
      provider: 'azu-p',
      region_list: ['wus2'],
      image_bundle_uuid: 'ib-azu',
      access_key_code: 'key-azu',
      nodes_specs: { tserver_specification: { instance_type: 'Standard_D48ps_v5' } }
    });
  });

  it('rejects an unconfigured new provider', () => {
    expect(() =>
      buildReadReplicaProviderSpecs(
        multiPrimary,
        {
          'azu-p': {
            inheritPrimaryInstance: false,
            settings: { ...azureSettings, instanceType: null }
          }
        },
        new Map([['azu-p', ['wus2']]]),
        new Map([['azu-p', 'azu']])
      )
    ).toThrow('READ_REPLICA_INSTANCE_REQUIRED');
  });
});

describe('read replica request with per-provider instances', () => {
  it('sends provider_specs, with only regions and dedicated_nodes at the cluster level', () => {
    const res = buildReadReplicaClusterSizingAndPlacement(
      {
        universeData: { spec: { clusters: [multiPrimary] } },
        regionsAndAZ: {
          regions: [
            {
              regionUuid: 'use1',
              providerUuid: 'aws-p',
              zones: [{ zoneUuid: 'a', nodeCount: 3, dataCopies: 1 }]
            },
            {
              regionUuid: 'wus2',
              providerUuid: 'azu-p',
              zones: [{ zoneUuid: 'b', nodeCount: 3, dataCopies: 1 }]
            }
          ]
        },
        instanceByProvider: {
          'aws-p': { inheritPrimaryInstance: true, settings: azureSettings },
          'azu-p': { inheritPrimaryInstance: false, settings: azureSettings }
        }
      } as any,
      [
        {
          uuid: 'use1',
          code: 'us-east-1',
          name: 'a',
          providerUuid: 'aws-p',
          providerCode: 'aws',
          zones: [{ uuid: 'a', name: 'a' }]
        },
        {
          uuid: 'wus2',
          code: 'westus2',
          name: 'b',
          providerUuid: 'azu-p',
          providerCode: 'azu',
          zones: [{ uuid: 'b', name: 'b' }]
        }
      ] as any
    );
    expect(res.node_spec).toEqual({ dedicated_nodes: false });
    expect(res.provider_spec).toEqual({ region_list: ['use1', 'wus2'] });
    expect(res.provider_specs?.map((s) => [s.provider, s.region_list])).toEqual([
      ['aws-p', ['use1']],
      ['azu-p', ['wus2']]
    ]);
  });
});

describe('editing a read replica into a new cloud', () => {
  const rrRegions = [
    {
      uuid: 'use1',
      code: 'us-east-1',
      name: 'a',
      providerUuid: 'aws-p',
      providerCode: 'aws',
      zones: [{ uuid: 'a', name: 'a' }]
    },
    {
      uuid: 'wus2',
      code: 'westus2',
      name: 'b',
      providerUuid: 'azu-p',
      providerCode: 'azu',
      zones: [{ uuid: 'b', name: 'b' }]
    }
  ] as any;
  const singleProviderRR = {
    uuid: 'rr',
    cluster_type: 'ASYNC',
    num_nodes: 1,
    node_spec: { instance_type: 'm5.large', storage_spec: storage },
    provider_spec: { provider: 'aws-p', region_list: ['use1'], image_bundle_uuid: 'ib-rr' },
    placement_spec: {
      cloud_list: [{ uuid: 'aws-p', code: 'aws', region_list: [{ uuid: 'use1' }] }]
    }
  } as any;
  const placement = {
    regions: [
      {
        regionUuid: 'use1',
        providerUuid: 'aws-p',
        zones: [{ zoneUuid: 'a', nodeCount: 1, dataCopies: 1 }]
      },
      {
        regionUuid: 'wus2',
        providerUuid: 'azu-p',
        zones: [{ zoneUuid: 'b', nodeCount: 1, dataCopies: 1 }]
      }
    ]
  };

  it('lists only the clouds the edit adds', () => {
    expect(getProvidersAddedByEdit(['aws-p', 'azu-p'], singleProviderRR)).toEqual(['azu-p']);
    expect(getProvidersAddedByEdit(['aws-p'], singleProviderRR)).toEqual([]);
  });

  it('keeps the current hardware for existing clouds and adds the new cloud', () => {
    // The stored entry is copied as is, per-AZ overrides and cgroup_size included.
    const awsEntry = {
      provider: 'aws-p',
      image_bundle_uuid: 'ib-rr',
      nodes_specs: {
        tserver_specification: { instance_type: 'm5.large', storage_spec: storage, cgroup_size: 4 },
        region_nodes_specs: [
          {
            region_code: 'us-east-1',
            az_nodes_specs: [{ az_code: 'us-east-1a', instance_type: 'm5.xlarge' }]
          }
        ]
      }
    };
    const rrWithSpecs = {
      ...singleProviderRR,
      node_spec: { dedicated_nodes: false },
      provider_spec: { region_list: ['use1'] },
      provider_specs: [awsEntry]
    };
    const edit = mapEditReadReplicaClusterSpec(
      'rr',
      {
        universeData: { spec: { clusters: [multiPrimary, rrWithSpecs] } },
        isEditPlacementOnly: true,
        regionsAndAZ: placement,
        instanceSettings: { instanceType: 'm5.large' },
        instanceByProvider: { 'azu-p': { inheritPrimaryInstance: false, settings: azureSettings } }
      } as any,
      rrRegions
    );
    expect(edit.node_spec).toEqual({ dedicated_nodes: false });
    expect(edit.provider_spec).toEqual({ region_list: ['use1', 'wus2'] });
    expect(edit.provider_specs?.[0]).toEqual({ ...awsEntry, region_list: ['use1'] });
    expect(edit.provider_specs).toMatchObject([
      { provider: 'aws-p' },
      {
        provider: 'azu-p',
        region_list: ['wus2'],
        nodes_specs: { tserver_specification: { instance_type: 'Standard_D48ps_v5' } }
      }
    ]);
  });

  it('sends no single-provider hardware when moving a multi-provider read replica', () => {
    const multiRR = {
      ...singleProviderRR,
      node_spec: { dedicated_nodes: false },
      provider_spec: { region_list: ['use1', 'wus2'] },
      provider_specs: [{ provider: 'aws-p' }, { provider: 'azu-p' }]
    };
    const edit = mapEditReadReplicaClusterSpec(
      'rr',
      {
        universeData: { spec: { clusters: [multiPrimary, multiRR] } },
        isEditPlacementOnly: true,
        regionsAndAZ: placement,
        instanceSettings: { instanceType: 'm5.large', imageBundleUUID: 'ib-rr' }
      } as any,
      rrRegions
    );
    expect(edit.node_spec).toEqual({ dedicated_nodes: false });
    expect(edit.provider_spec).toEqual({ region_list: ['use1', 'wus2'] });
    expect(edit.provider_specs).toBeUndefined();
  });
});
