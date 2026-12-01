import { describe, expect, it, vi } from 'vitest';

import {
  shouldUseMultiProviderUpgrade,
  buildImageBundleUpgrades,
  getProviderUpgradeRows,
  getUnselectedRows,
  isMultiProviderUniverse
} from './multiProviderUpgrade';

const providers = [
  { uuid: 'aws-1', code: 'aws' },
  { uuid: 'gcp-1', code: 'gcp' },
  { uuid: 'onp-1', code: 'onprem' }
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

describe('shouldUseMultiProviderUpgrade', () => {
  const single = [{ uuid: 'c1', userIntent: { provider: 'aws-1' } }];

  it('is true for a multi-provider universe while the flag is on', () => {
    expect(shouldUseMultiProviderUpgrade(multi)).toBe(true);
    expect(shouldUseMultiProviderUpgrade(single)).toBe(false);
  });

  it('is false for a multi-provider universe when the flag is off', async () => {
    vi.resetModules();
    vi.doMock(
      '../../../../../redesign/features-v2/universe/create-universe/helpers/providerConfigurations',
      () => ({ ENABLE_MULTI_PROVIDER_CREATE: false })
    );
    const mod = await import('./multiProviderUpgrade');
    expect(mod.shouldUseMultiProviderUpgrade(multi)).toBe(false);
    vi.doUnmock(
      '../../../../../redesign/features-v2/universe/create-universe/helpers/providerConfigurations'
    );
  });
});
