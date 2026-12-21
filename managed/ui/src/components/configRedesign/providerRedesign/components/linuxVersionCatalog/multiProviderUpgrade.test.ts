import { describe, expect, it } from 'vitest';

import {
  buildImageBundleUpgrades,
  getProviderUpgradeRows,
  getUnselectedRows,
  hasUpgradableProvider,
  isMultiProviderUniverse
} from './multiProviderUpgrade';

const providers = [
  { uuid: 'aws-1', code: 'aws', imageBundles: [{ uuid: 'b-aws-old' }] },
  { uuid: 'gcp-1', code: 'gcp', imageBundles: [{ uuid: 'b-gcp-old' }] },
  { uuid: 'onp-1', code: 'onprem', imageBundles: [{ uuid: 'b-onp-old' }] }
];

const multi = [
  {
    uuid: 'c1',
    userIntent: {
      providerSpecifications: [
        { providerUUID: 'aws-1', imageBundleUUID: 'b-aws-old' },
        { providerUUID: 'gcp-1', imageBundleUUID: 'b-gcp-old' },
        { providerUUID: 'onp-1', imageBundleUUID: 'b-onp-old' }
      ]
    }
  },
  {
    uuid: 'c2',
    userIntent: {
      providerSpecifications: [{ providerUUID: 'aws-1', imageBundleUUID: 'b-aws-old' }]
    }
  }
];

describe('multi-provider linux upgrade helpers', () => {
  it('detects multi-provider universes', () => {
    expect(isMultiProviderUniverse(multi)).toBe(true);
    expect(isMultiProviderUniverse([{ uuid: 'c1', userIntent: { provider: 'aws-1' } }])).toBe(
      false
    );
  });

  it('builds one row per provider and flags non-cloud providers', () => {
    const rows = getProviderUpgradeRows(multi, providers);
    expect(rows.map((r) => [r.provider.uuid, r.clusterUuids, r.upgradable])).toEqual([
      ['aws-1', ['c1', 'c2'], true],
      ['gcp-1', ['c1'], true],
      ['onp-1', ['c1'], false]
    ]);
  });

  it('does not offer OCI, whose Marketplace images are not supported here', () => {
    const rows = getProviderUpgradeRows(
      [
        {
          uuid: 'c1',
          userIntent: {
            providerSpecifications: [
              { providerUUID: 'oci-1', imageBundleUUID: 'b-oci-old' },
              { providerUUID: 'aws-1', imageBundleUUID: 'b-aws-old' }
            ]
          }
        }
      ],
      [...providers, { uuid: 'oci-1', code: 'oci', imageBundles: [{ uuid: 'b-oci-old' }] }]
    );
    expect(rows.map((r) => [r.provider.uuid, r.upgradable])).toEqual([
      ['oci-1', false],
      ['aws-1', true]
    ]);
  });

  it('is not multi-provider for a single-entry providerSpecifications', () => {
    expect(
      isMultiProviderUniverse([
        { uuid: 'c1', userIntent: { providerSpecifications: [{ providerUUID: 'aws-1' }] } },
        { uuid: 'c2', userIntent: { provider: 'aws-1' } }
      ])
    ).toBe(false);
  });

  it('offers the action when any provider is upgradable, not just the first', () => {
    const onpremFirst = [
      {
        uuid: 'c1',
        userIntent: {
          providerSpecifications: [
            { providerUUID: 'onp-1', imageBundleUUID: 'b-onp-old' },
            { providerUUID: 'aws-1', imageBundleUUID: 'b-aws-old' }
          ]
        }
      }
    ];
    expect(hasUpgradableProvider(onpremFirst, providers)).toBe(true);
    expect(
      hasUpgradableProvider(
        onpremFirst,
        providers.filter((p) => p.code !== 'aws')
      )
    ).toBe(false);
  });

  it('is not upgradable when the current bundle cannot be resolved', () => {
    const rows = getProviderUpgradeRows(multi, [
      { uuid: 'aws-1', code: 'aws', imageBundles: [] },
      providers[1]
    ]);
    expect(rows.map((r) => [r.provider.uuid, r.upgradable])).toEqual([
      ['aws-1', false],
      ['gcp-1', true]
    ]);
  });

  it('leaves out a provider that has no nodes in the universe', () => {
    const withZones = [
      { ...providers[0], regions: [{ zones: [{ uuid: 'az-aws' }] }] },
      { ...providers[1], regions: [{ zones: [{ uuid: 'az-gcp' }] }] },
      providers[2]
    ];
    const rows = getProviderUpgradeRows(multi, withZones, [{ azUuid: 'az-aws' }]);
    expect(rows.map((r) => r.provider.uuid)).toEqual(['aws-1']);
  });

  it('lists only upgradable providers without a selection', () => {
    const rows = getProviderUpgradeRows(multi, providers);
    expect(getUnselectedRows(rows, { 'aws-1': 'b1' }).map((r) => r.provider.uuid)).toEqual([
      'gcp-1'
    ]);
  });

  it('expands a provider selection to every cluster using it and skips others', () => {
    const rows = getProviderUpgradeRows(multi, providers);
    expect(buildImageBundleUpgrades(rows, { 'aws-1': 'b-aws-new' })).toEqual([
      { clusterUuid: 'c1', imageBundleUuid: 'b-aws-new', providerUuid: 'aws-1' },
      { clusterUuid: 'c2', imageBundleUuid: 'b-aws-new', providerUuid: 'aws-1' }
    ]);
  });
});
