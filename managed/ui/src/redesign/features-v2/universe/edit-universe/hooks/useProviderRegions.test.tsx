import { render, screen, waitFor } from '@testing-library/react';
import { QueryClient, QueryClientProvider } from 'react-query';
import { describe, expect, it, vi } from 'vitest';
import { useProviderRegions } from './useProviderRegions';

const fetchProviderRegions = vi.hoisted(() => vi.fn());
vi.mock('@app/redesign/helpers/api', () => ({ api: { fetchProviderRegions } }));

const Harness = ({ providerUUIDs }: { providerUUIDs: string[] }) => {
  const { providerRegions, isStale, isError } = useProviderRegions('u1', providerUUIDs, true);
  return (
    <div data-testid="out">
      {JSON.stringify({
        codes: providerRegions?.map((region) => region.code) ?? null,
        isStale,
        isError
      })}
    </div>
  );
};

const out = () => JSON.parse(screen.getByTestId('out').textContent!);

const setup = () => {
  const client = new QueryClient({ defaultOptions: { queries: { retry: false } } });
  const view = render(
    <QueryClientProvider client={client}>
      <Harness providerUUIDs={['aws']} />
    </QueryClientProvider>
  );
  const changeProviders = (providerUUIDs: string[]) =>
    view.rerender(
      <QueryClientProvider client={client}>
        <Harness providerUUIDs={providerUUIDs} />
      </QueryClientProvider>
    );
  return { changeProviders };
};

describe('useProviderRegions', () => {
  it('keeps the last loaded regions, marked stale, while a new provider set loads', async () => {
    fetchProviderRegions
      .mockReset()
      .mockImplementation((uuid: string) =>
        uuid === 'aws' ? Promise.resolve([{ code: 'us-east-1' }]) : new Promise(() => {})
      );
    const { changeProviders } = setup();
    await waitFor(() =>
      expect(out()).toEqual({ codes: ['us-east-1'], isStale: false, isError: false })
    );

    changeProviders(['aws', 'gcp']);
    await waitFor(() => expect(fetchProviderRegions).toHaveBeenCalledWith('gcp'));
    expect(out()).toEqual({ codes: ['us-east-1'], isStale: true, isError: false });
  });

  it('keeps the last loaded regions, still marked stale, when the new set fails to load', async () => {
    fetchProviderRegions
      .mockReset()
      .mockImplementation((uuid: string) =>
        uuid === 'aws'
          ? Promise.resolve([{ code: 'us-east-1' }])
          : Promise.reject(new Error('boom'))
      );
    const { changeProviders } = setup();
    await waitFor(() => expect(out().codes).toEqual(['us-east-1']));

    changeProviders(['aws', 'gcp']);
    await waitFor(() => expect(out().isError).toBe(true));
    expect(out()).toEqual({ codes: ['us-east-1'], isStale: true, isError: true });

    // A further provider change after the failure keeps showing the last loaded set too.
    changeProviders(['aws', 'azu']);
    expect(out().codes).toEqual(['us-east-1']);
    expect(out().isStale).toBe(true);
  });
});
