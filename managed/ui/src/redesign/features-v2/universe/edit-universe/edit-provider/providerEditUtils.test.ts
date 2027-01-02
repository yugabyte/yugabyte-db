import { describe, expect, it, vi } from 'vitest';
import { ClusterSpecClusterType } from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import {
  FIXTURE_AWS_PROVIDER_UUID,
  FIXTURE_AZURE_PROVIDER_UUID,
  FIXTURE_PROVIDER_UUID,
  makeK8sUniverse,
  makeMultiProviderUniverse,
  makeNonGeoUniverse,
  makeProviderList,
  makeThreeProviderUniverse
} from '../__fixtures__/editUniverseFixtures';
import { getClusterByType } from '../EditUniverseUtils';
import {
  buildAddProviderSpec,
  canAddProvider,
  getNodeCountByProvider,
  getUniverseProviders,
  isAddProviderSupported,
  sumRegionsByCloudCode
} from './providerEditUtils';
import {
  ProviderRemovalNotSupportedError,
  removeProviderFromUniverse,
  switchProviderConfig
} from './providerEditApi';

vi.mock('@app/v2/api/universe/universe', () => ({ useEditUniverse: vi.fn() }));

const primaryOf = (universe: ReturnType<typeof makeNonGeoUniverse>) =>
  getClusterByType(universe, ClusterSpecClusterType.PRIMARY);

describe('getUniverseProviders', () => {
  it('reads a legacy single provider from provider_spec, in use when it holds nodes', () => {
    const cluster = primaryOf(makeNonGeoUniverse())!;
    // placement_spec.cloud_list[].uuid is the provider UUID in real data.
    cluster.placement_spec!.cloud_list[0].uuid = FIXTURE_PROVIDER_UUID;
    const providers = getUniverseProviders(cluster);
    expect(providers).toHaveLength(1);
    expect(providers[0]).toMatchObject({ uuid: FIXTURE_PROVIDER_UUID, inUse: true });
    expect(providers[0].nodeCount).toBeGreaterThan(0);
  });

  it('marks a provider with no placement as Not in use and takes its code from the list', () => {
    const providers = getUniverseProviders(
      primaryOf(makeMultiProviderUniverse()),
      makeProviderList() as any
    );
    expect(providers).toEqual([
      {
        uuid: FIXTURE_AWS_PROVIDER_UUID,
        code: 'aws',
        name: 'aws-provider-1',
        nodeCount: 3,
        inUse: true
      },
      {
        uuid: FIXTURE_AZURE_PROVIDER_UUID,
        code: 'azu',
        name: 'azure-provider-1',
        nodeCount: 0,
        inUse: false
      }
    ]);
  });

  it('marks every provider with nodes as In use', () => {
    const providers = getUniverseProviders(primaryOf(makeThreeProviderUniverse()));
    expect(providers.map((p) => [p.code, p.inUse])).toEqual([
      ['aws', true],
      ['azu', true],
      ['gcp', true]
    ]);
  });
});

describe('canAddProvider', () => {
  it('allows up to three providers', () => {
    expect(canAddProvider(getUniverseProviders(primaryOf(makeMultiProviderUniverse())))).toBe(true);
    expect(canAddProvider(getUniverseProviders(primaryOf(makeThreeProviderUniverse())))).toBe(
      false
    );
  });
});

describe('isAddProviderSupported', () => {
  it('excludes Kubernetes clusters', () => {
    expect(isAddProviderSupported(primaryOf(makeNonGeoUniverse()))).toBe(true);
    expect(isAddProviderSupported(primaryOf(makeK8sUniverse(false)))).toBe(false);
    expect(isAddProviderSupported(undefined)).toBe(false);
    const mixed = primaryOf(makeNonGeoUniverse())!;
    mixed.placement_spec!.cloud_list = [
      ...mixed.placement_spec!.cloud_list!,
      { uuid: 'k8s-uuid', code: 'kubernetes', region_list: [] } as any
    ];
    expect(isAddProviderSupported(mixed)).toBe(false);
  });
});

describe('getNodeCountByProvider', () => {
  it('sums nodes per cloud and drops clouds without nodes', () => {
    expect(getNodeCountByProvider(primaryOf(makeThreeProviderUniverse())!.placement_spec)).toEqual([
      { code: 'aws', count: 3 },
      { code: 'azu', count: 3 },
      { code: 'gcp', count: 3 }
    ]);
    const placement = primaryOf(makeThreeProviderUniverse())!.placement_spec!;
    placement.cloud_list[1].region_list![0].az_list![0].num_nodes_in_az = 0;
    expect(getNodeCountByProvider(placement).map((p) => p.code)).toEqual(['aws', 'gcp']);
  });
});

describe('sumRegionsByCloudCode', () => {
  it('merges two configurations of one cloud into one entry', () => {
    const placement = primaryOf(makeThreeProviderUniverse())!.placement_spec!;
    // A second AWS configuration in place of Azure.
    placement.cloud_list[1] = { ...placement.cloud_list[1], code: 'aws', uuid: 'aws-provider-2' };
    expect(sumRegionsByCloudCode(placement, () => 2)).toEqual([
      { code: 'aws', count: 4 },
      { code: 'gcp', count: 2 }
    ]);
  });
});

describe('buildAddProviderSpec', () => {
  it('sends only the provider UUID (placeholder provider)', () => {
    expect(buildAddProviderSpec('new-uuid')).toEqual({ provider: 'new-uuid' });
  });
});

describe('provider removal', () => {
  it('rejects until the backend supports removal', async () => {
    await expect(removeProviderFromUniverse('u', 'c', 'p')).rejects.toBeInstanceOf(
      ProviderRemovalNotSupportedError
    );
  });

  it('switching config sends nothing while removal is unsupported', async () => {
    const addProvider = vi.fn();
    await expect(switchProviderConfig('u', 'c', 'old', 'new', addProvider)).rejects.toBeInstanceOf(
      ProviderRemovalNotSupportedError
    );
    expect(addProvider).not.toHaveBeenCalled();
  });
});
