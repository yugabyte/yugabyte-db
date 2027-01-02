import { render, screen, waitFor } from '@testing-library/react';
import { QueryClient, QueryClientProvider } from 'react-query';
import { describe, expect, it, vi, beforeEach } from 'vitest';
import { useRRProviderRegions } from './useRRProviderRegions';

const { runtimeConfig, universeProviders, getRegionsList } = vi.hoisted(() => ({
  runtimeConfig: { enableMultiProviderUi: false, isRuntimeConfigLoading: false },
  universeProviders: [
    { uuid: 'aws-p', code: 'aws', nodeCount: 3, inUse: true },
    { uuid: 'azu-p', code: 'azu', nodeCount: 0, inUse: false }
  ],
  getRegionsList: vi.fn()
}));

vi.mock('../../create-universe/helpers/utils', () => ({
  useRuntimeConfigValues: () => runtimeConfig
}));
vi.mock('../../edit-universe/edit-provider/useUniverseProviders', () => ({
  useUniverseProviders: () => universeProviders
}));
vi.mock('@app/redesign/features/universe/universe-form/utils/api', () => ({
  api: { getRegionsList },
  QUERY_KEY: { getRegionsList: 'getRegionsList' }
}));

const primary = { uuid: 'p', cluster_type: 'PRIMARY', provider_specs: [{ provider: 'aws-p' }] };

const Harness = ({ clusters }: { clusters: unknown[] }) => {
  const { providers, regions, isLoading } = useRRProviderRegions({
    spec: { clusters }
  } as any);
  return (
    <div data-testid="out">
      {isLoading
        ? 'loading'
        : JSON.stringify({
            providers: providers.map((p) => p.uuid),
            regions: regions.map((r) => `${r.providerUuid}:${r.uuid}`)
          })}
    </div>
  );
};

const renderHook = (clusters: unknown[]) =>
  render(
    <QueryClientProvider
      client={new QueryClient({ defaultOptions: { queries: { retry: false } } })}
    >
      <Harness clusters={clusters} />
    </QueryClientProvider>
  );

const out = () => JSON.parse(screen.getByTestId('out').textContent!);

describe('useRRProviderRegions', () => {
  beforeEach(() => {
    getRegionsList
      .mockReset()
      .mockImplementation((uuid: string) =>
        Promise.resolve([{ uuid: `${uuid}-region`, code: 'r', name: 'r', zones: [] }])
      );
  });

  it('offers only the first provider with the multi-provider UI off', async () => {
    runtimeConfig.enableMultiProviderUi = false;
    renderHook([primary]);
    await waitFor(() => expect(screen.getByTestId('out').textContent).not.toBe('loading'));
    expect(out()).toEqual({ providers: ['aws-p'], regions: ['aws-p:aws-p-region'] });
    expect(getRegionsList).not.toHaveBeenCalledWith('azu-p');
  });

  it("offers every provider on the universe, with regions tagged by provider, when it's on", async () => {
    runtimeConfig.enableMultiProviderUi = true;
    renderHook([primary]);
    await waitFor(() => expect(screen.getByTestId('out').textContent).not.toBe('loading'));
    expect(out()).toEqual({
      providers: ['aws-p', 'azu-p'],
      regions: ['aws-p:aws-p-region', 'azu-p:azu-p-region']
    });
  });

  it('keeps an existing read replica without provider_specs on its own provider', async () => {
    runtimeConfig.enableMultiProviderUi = true;
    const singleProviderRR = {
      uuid: 'rr',
      cluster_type: 'ASYNC',
      provider_spec: { provider: 'aws-p' },
      placement_spec: { cloud_list: [{ uuid: 'aws-p', code: 'aws', region_list: [] }] }
    };
    renderHook([primary, singleProviderRR]);
    await waitFor(() => expect(screen.getByTestId('out').textContent).not.toBe('loading'));
    expect(out().providers).toEqual(['aws-p']);
  });
});
