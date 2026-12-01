import { render, screen, waitFor, within } from '@testing-library/react';
import userEvent from '@testing-library/user-event';
import { QueryClient, QueryClientProvider } from 'react-query';
import { YBThemeProvider, coreTheme } from '@yugabyte-ui-library/core';
import { beforeEach, describe, expect, it, vi } from 'vitest';
import { AddInfrastructureProviderModal } from './AddInfrastructureProviderModal';
import {
  ClusterSpecClusterType,
  type ClusterSpec
} from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';

vi.mock('react-i18next', () => ({
  useTranslation: () => ({
    t: (key: string, options?: { provider?: string }) =>
      options?.provider ? `${key}:${options.provider}` : key,
    i18n: { changeLanguage: () => new Promise(() => {}) }
  }),
  Trans: ({ children }: { children?: React.ReactNode }) => children ?? null
}));

vi.mock('react-toastify', () => ({
  toast: { error: vi.fn(), success: vi.fn(), info: vi.fn() }
}));

const hoisted = vi.hoisted(() => ({
  mutate: vi.fn(),
  providers: [] as Array<Record<string, string>>
}));

vi.mock('../../create-universe/helpers/generalSettingsDefaults', async (importOriginal) => ({
  ...(await importOriginal<
    typeof import('../../create-universe/helpers/generalSettingsDefaults')
  >()),
  fetchCreateUniverseProviders: () => Promise.resolve(hoisted.providers)
}));

vi.mock('@app/v2/api/universe/universe', () => ({
  useEditUniverse: () => ({ mutate: hoisted.mutate, isLoading: false })
}));

vi.mock('../hooks/useEditUniverseTaskHandler', () => ({
  useEditUniverseTaskHandler: () => vi.fn()
}));

const PRIMARY_CLUSTER_UUID = 'primary-cluster-uuid';
const AWS_PROVIDER_UUID = 'aws-provider-uuid';
const AZURE_PROVIDER_UUID = 'azure-provider-uuid';

const primaryCluster = {
  uuid: PRIMARY_CLUSTER_UUID,
  cluster_type: ClusterSpecClusterType.PRIMARY,
  provider_specs: [{ provider: AWS_PROVIDER_UUID }]
} as unknown as ClusterSpec;

function renderModal(onClose = vi.fn(), onProvidersAdded = vi.fn()) {
  const queryClient = new QueryClient({
    defaultOptions: { queries: { retry: false } }
  });
  render(
    <YBThemeProvider theme={coreTheme}>
      <QueryClientProvider client={queryClient}>
        <AddInfrastructureProviderModal
          open
          onClose={onClose}
          universeUuid="universe-uuid"
          primaryCluster={primaryCluster}
          attachedCodes={['aws']}
          onProvidersAdded={onProvidersAdded}
        />
      </QueryClientProvider>
    </YBThemeProvider>
  );
  return { onClose, onProvidersAdded };
}

const card = (code: string) => screen.getByTestId(`add-provider-card-${code}`);

describe('AddInfrastructureProviderModal', () => {
  beforeEach(() => {
    hoisted.mutate.mockReset();
    hoisted.providers = [
      { uuid: AWS_PROVIDER_UUID, code: 'aws', name: 'aws-config', usabilityState: 'READY' },
      {
        uuid: AZURE_PROVIDER_UUID,
        code: 'azu',
        name: 'azure-provider-1',
        usabilityState: 'READY'
      }
    ];
  });

  it('shows providers already in use as disabled with an In use tag', async () => {
    renderModal();
    expect(await screen.findByText('Azure')).toBeInTheDocument();
    expect(card('aws')).toHaveAttribute('aria-disabled', 'true');
    expect(within(card('aws')).getByText('attached')).toBeInTheDocument();
    expect(card('azu')).toHaveAttribute('aria-disabled', 'false');
  });

  it('disables providers without a ready configuration', async () => {
    renderModal();
    await screen.findByText('Azure');
    expect(card('onprem')).toHaveAttribute('aria-disabled', 'true');
    expect(card('oci')).toHaveAttribute('aria-disabled', 'true');
  });

  it('keeps Save disabled until a provider is picked, then defaults its configuration', async () => {
    const user = userEvent.setup();
    renderModal();
    const save = screen.getByRole('button', { name: 'save' });
    expect(save).toBeDisabled();

    await user.click(await screen.findByText('Azure'));

    expect(screen.getByDisplayValue('azure-provider-1')).toBeInTheDocument();
    expect(save).toBeEnabled();
  });

  it('toggles a provider once when its checkbox is clicked', async () => {
    const user = userEvent.setup();
    renderModal();
    await screen.findByText('Azure');
    await waitFor(() => expect(card('azu')).toHaveAttribute('aria-disabled', 'false'));
    const checkbox = screen.getByTestId('add-provider-checkbox-azu');

    await user.click(checkbox);
    expect(await screen.findByDisplayValue('azure-provider-1')).toBeInTheDocument();

    await user.click(checkbox);
    expect(screen.queryByDisplayValue('azure-provider-1')).not.toBeInTheDocument();
  });

  it('sends attached and new providers together and reports the added cloud', async () => {
    const user = userEvent.setup();
    hoisted.mutate.mockImplementation((_args, options) =>
      options.onSuccess({ task_uuid: 'task-1' })
    );
    const { onClose, onProvidersAdded } = renderModal();

    await user.click(await screen.findByText('Azure'));
    await user.click(screen.getByRole('button', { name: 'save' }));

    expect(hoisted.mutate).toHaveBeenCalledWith(
      {
        uniUUID: 'universe-uuid',
        data: {
          expected_universe_version: -1,
          clusters: [
            {
              uuid: PRIMARY_CLUSTER_UUID,
              provider_specs: [{ provider: AWS_PROVIDER_UUID }, { provider: AZURE_PROVIDER_UUID }]
            }
          ]
        }
      },
      expect.any(Object)
    );
    expect(onProvidersAdded).toHaveBeenCalledWith(['azu']);
    expect(onClose).toHaveBeenCalled();
  });

  it('hides the info banner when dismissed', async () => {
    const user = userEvent.setup();
    renderModal();
    expect(screen.getByTestId('add-provider-info-banner')).toBeInTheDocument();
    await user.click(screen.getByRole('button', { name: 'dismiss' }));
    expect(screen.queryByTestId('add-provider-info-banner')).not.toBeInTheDocument();
  });
});
