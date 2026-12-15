import { useState } from 'react';
import { render, screen, waitFor, within } from '@testing-library/react';
import userEvent from '@testing-library/user-event';
import { QueryClient, QueryClientProvider } from 'react-query';
import { ThemeProvider } from '@material-ui/core';
import { YBThemeProvider, yba } from '@yugabyte-ui-library/core';
import { Provider } from 'react-redux';
import { createStore } from 'redux';
import { beforeEach, describe, expect, it, vi } from 'vitest';
import { mainTheme } from '@app/redesign/theme/mainTheme';
import { ClusterSpecClusterType, Universe } from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import { EditUniverseContext, EditUniverseTabs } from '../EditUniverseContext';
import { getClusterByType } from '../EditUniverseUtils';
import {
  FIXTURE_AWS_PROVIDER_UUID,
  FIXTURE_AZURE_PROVIDER_UUID,
  FIXTURE_GCP_PROVIDER_UUID,
  makeMultiProviderUniverse,
  makeProviderList,
  makeProviderRegions,
  makeThreeProviderUniverse
} from '../__fixtures__/editUniverseFixtures';
import { InfrastructureProvidersSection } from './InfrastructureProvidersSection';

vi.mock('react-i18next', () => ({
  useTranslation: () => ({
    t: (key: string) => key,
    i18n: { changeLanguage: () => new Promise(() => {}) }
  }),
  Trans: ({ i18nKey }: { i18nKey?: string }) => i18nKey ?? null
}));

const hoisted = vi.hoisted(() => ({
  mutateAsync: vi.fn(),
  toast: { info: vi.fn(), success: vi.fn(), error: vi.fn(), warn: vi.fn(), inProgress: vi.fn() }
}));

vi.mock('@app/v2/api/universe/universe', async (importOriginal) => ({
  ...(await importOriginal<typeof import('@app/v2/api/universe/universe')>()),
  useEditUniverse: () => ({ mutateAsync: hoisted.mutateAsync, isLoading: false })
}));

vi.mock('../../create-universe/helpers/ToastUtils', () => ({
  useYBToast: () => hoisted.toast
}));

vi.mock('../hooks/useEditUniverseTaskHandler', () => ({
  useEditUniverseTaskHandler: () => vi.fn()
}));

vi.mock('../../create-universe/helpers/generalSettingsDefaults', async (importOriginal) => ({
  ...(await importOriginal<
    typeof import('../../create-universe/helpers/generalSettingsDefaults')
  >()),
  fetchCreateUniverseProviders: () => Promise.resolve(makeProviderList())
}));

const Harness = ({ universe }: { universe: Universe }) => {
  const [open, setOpen] = useState(false);
  return (
    <InfrastructureProvidersSection
      universeUuid={universe.info!.universe_uuid!}
      primaryCluster={getClusterByType(universe, ClusterSpecClusterType.PRIMARY)!}
      isAddModalOpen={open}
      onAddModalOpenChange={setOpen}
      onAddRegionsClick={vi.fn()}
    />
  );
};

function renderSection(universe: Universe) {
  const queryClient = new QueryClient({ defaultOptions: { queries: { retry: false } } });
  return render(
    <ThemeProvider theme={mainTheme}>
      <YBThemeProvider theme={yba.ybaTheme}>
        <Provider store={createStore(() => ({}))}>
          <QueryClientProvider client={queryClient}>
            <EditUniverseContext.Provider
              value={{
                activeTab: EditUniverseTabs.PLACEMENT,
                universeData: universe,
                providerRegions: makeProviderRegions()
              }}
            >
              <Harness universe={universe} />
            </EditUniverseContext.Provider>
          </QueryClientProvider>
        </Provider>
      </YBThemeProvider>
    </ThemeProvider>
  );
}

// YBCloudSelect cards use the cloud code as test id.
const cloudCard = (modal: HTMLElement, code: string) => within(modal).getByTestId(code);

// The In use / Not in use tags are CSS ::after content, so read them from the injected styles.
const renderedCss = () =>
  Array.from(document.querySelectorAll('style'))
    .map((style) => style.textContent ?? '')
    .join('\n');

/** The multi-provider fixture with only AWS, so two more providers fit under the limit of 3. */
const makeSingleProviderUniverse = (): Universe => {
  const universe = makeMultiProviderUniverse();
  universe.spec!.clusters![0].provider_specs = [{ provider: FIXTURE_AWS_PROVIDER_UUID }];
  return universe;
};

describe('InfrastructureProvidersSection', () => {
  beforeEach(() => {
    hoisted.mutateAsync.mockReset().mockResolvedValue({ task_uuid: 'task-1' });
    Object.values(hoisted.toast).forEach((fn) => fn.mockReset());
  });

  it('shows Not in use and Edit only for providers without nodes', async () => {
    renderSection(makeMultiProviderUniverse());
    const azure = await screen.findByTestId('provider-chip-azu');
    expect(within(azure).getByText('notInUse')).toBeInTheDocument();
    expect(within(azure).getByTestId('edit-provider-azu')).toBeInTheDocument();
    const aws = screen.getByTestId('provider-chip-aws');
    expect(within(aws).queryByText('notInUse')).not.toBeInTheDocument();
    expect(within(aws).queryByTestId('edit-provider-aws')).not.toBeInTheDocument();
    expect(screen.getByTestId('add-new-provider-button')).toBeInTheDocument();
  });

  it('replaces the Add button with the max message at three providers', () => {
    renderSection(makeThreeProviderUniverse());
    expect(screen.queryByTestId('add-new-provider-button')).not.toBeInTheDocument();
    expect(screen.getByTestId('max-providers-reached')).toBeInTheDocument();
  });

  it('adds a provider by sending only its UUID in provider_specs', async () => {
    const user = userEvent.setup();
    renderSection(makeMultiProviderUniverse());
    await user.click(await screen.findByTestId('add-new-provider-button'));
    const modal = await screen.findByTestId('add-infrastructure-provider-modal');
    expect(within(modal).getByTestId('add-provider-select-label')).toHaveTextContent(
      'addModal.selectProviders'
    );
    const save = screen.getByTestId('add-provider-submit');
    expect(save).toBeDisabled();

    // Providers already on the universe are disabled and tagged; Kubernetes isn't offered.
    const css = renderedCss();
    expect(css).toMatch(/\[data-testid="aws"\]::after\{[^}]*content:"inUse"/);
    expect(css).toMatch(/\[data-testid="azu"\]::after\{[^}]*content:"notInUse"/);
    expect(css).not.toMatch(/\[data-testid="gcp"\]::after/);
    expect(within(modal).queryByTestId('kubernetes')).not.toBeInTheDocument();
    await user.click(cloudCard(modal, 'aws'));
    expect(save).toBeDisabled();

    await user.click(cloudCard(modal, 'gcp'));
    await waitFor(() => expect(save).toBeEnabled());
    await user.click(save);

    await waitFor(() => expect(hoisted.mutateAsync).toHaveBeenCalledTimes(1));
    expect(hoisted.mutateAsync).toHaveBeenCalledWith({
      uniUUID: 'universe-multi-provider',
      data: {
        expected_universe_version: -1,
        clusters: [
          {
            uuid: 'primary-cluster-uuid',
            provider_specs: [{ provider: FIXTURE_GCP_PROVIDER_UUID }]
          }
        ]
      }
    });
  });

  it('adds several providers in one save', async () => {
    const user = userEvent.setup();
    renderSection(makeSingleProviderUniverse());
    await user.click(await screen.findByTestId('add-new-provider-button'));
    const modal = await screen.findByTestId('add-infrastructure-provider-modal');
    const save = screen.getByTestId('add-provider-submit');

    await user.click(cloudCard(modal, 'azu'));
    await user.click(cloudCard(modal, 'gcp'));
    // One configuration field per selected provider, each defaulting to its first ready config.
    expect(await within(modal).findByDisplayValue('azure-provider-1')).toBeInTheDocument();
    expect(within(modal).getByDisplayValue('gcp-provider-1')).toBeInTheDocument();
    await waitFor(() => expect(save).toBeEnabled());
    await user.click(save);

    await waitFor(() => expect(hoisted.mutateAsync).toHaveBeenCalledTimes(1));
    expect(hoisted.mutateAsync).toHaveBeenCalledWith({
      uniUUID: 'universe-multi-provider',
      data: {
        expected_universe_version: -1,
        clusters: [
          {
            uuid: 'primary-cluster-uuid',
            provider_specs: [
              { provider: FIXTURE_AZURE_PROVIDER_UUID },
              { provider: FIXTURE_GCP_PROVIDER_UUID }
            ]
          }
        ]
      }
    });
  });

  it('counts the provider limit by provider, not by cloud', async () => {
    // Two Azure configurations: two of the three slots are used, so only one more can be added.
    const universe = makeMultiProviderUniverse();
    const primary = getClusterByType(universe, ClusterSpecClusterType.PRIMARY)!;
    primary.provider_specs = [
      { provider: FIXTURE_AZURE_PROVIDER_UUID },
      { provider: 'azure-provider-uuid-2' }
    ] as any;
    primary.placement_spec = { cloud_list: [] } as any;
    const user = userEvent.setup();
    renderSection(universe);
    await user.click(await screen.findByTestId('add-new-provider-button'));
    const modal = await screen.findByTestId('add-infrastructure-provider-modal');
    await user.click(cloudCard(modal, 'aws'));
    await user.click(cloudCard(modal, 'gcp'));
    await waitFor(() => expect(screen.getByTestId('add-provider-submit')).toBeEnabled());
    await user.click(screen.getByTestId('add-provider-submit'));

    await waitFor(() => expect(hoisted.mutateAsync).toHaveBeenCalledTimes(1));
    expect(hoisted.mutateAsync.mock.calls[0][0].data.clusters[0].provider_specs).toEqual([
      { provider: FIXTURE_AWS_PROVIDER_UUID }
    ]);
  });

  it('reopening Add after a successful add starts with no selection', async () => {
    const user = userEvent.setup();
    renderSection(makeSingleProviderUniverse());
    await user.click(await screen.findByTestId('add-new-provider-button'));
    const modal = await screen.findByTestId('add-infrastructure-provider-modal');
    await user.click(cloudCard(modal, 'gcp'));
    await waitFor(() => expect(screen.getByTestId('add-provider-submit')).toBeEnabled());
    await user.click(screen.getByTestId('add-provider-submit'));
    await waitFor(() =>
      expect(screen.queryByTestId('add-infrastructure-provider-modal')).not.toBeInTheDocument()
    );

    await user.click(screen.getByTestId('add-new-provider-button'));
    const reopened = await screen.findByTestId('add-infrastructure-provider-modal');
    expect(within(reopened).queryByDisplayValue('gcp-provider-1')).not.toBeInTheDocument();
    expect(screen.getByTestId('add-provider-submit')).toBeDisabled();
  });

  it('unchecking a provider drops its configuration field', async () => {
    const user = userEvent.setup();
    renderSection(makeSingleProviderUniverse());
    await user.click(await screen.findByTestId('add-new-provider-button'));
    const modal = await screen.findByTestId('add-infrastructure-provider-modal');

    await user.click(cloudCard(modal, 'azu'));
    await user.click(cloudCard(modal, 'gcp'));
    expect(await within(modal).findByDisplayValue('gcp-provider-1')).toBeInTheDocument();
    await user.click(cloudCard(modal, 'gcp'));
    expect(within(modal).queryByDisplayValue('gcp-provider-1')).not.toBeInTheDocument();
    expect(within(modal).getByDisplayValue('azure-provider-1')).toBeInTheDocument();
  });

  it('Remove Provider shows the API-not-ready toast and sends nothing', async () => {
    const user = userEvent.setup();
    renderSection(makeMultiProviderUniverse());
    await user.click(await screen.findByTestId('edit-provider-azu'));
    await user.click(await screen.findByTestId('remove-provider-button'));
    await waitFor(() => expect(hoisted.toast.info).toHaveBeenCalledWith('removeNotReady'));
    expect(hoisted.mutateAsync).not.toHaveBeenCalled();
    expect(screen.getByTestId('edit-provider-modal')).toBeInTheDocument();
  });

  it('switching provider config shows the API-not-ready toast and sends nothing', async () => {
    const user = userEvent.setup();
    renderSection(makeMultiProviderUniverse());
    await user.click(await screen.findByTestId('edit-provider-azu'));
    const save = screen.getByTestId('edit-provider-submit');
    expect(save).toBeDisabled();

    const input = within(await screen.findByTestId('edit-provider-modal')).getByRole('combobox');
    await waitFor(() => expect(input).toHaveValue('azure-provider-1'));
    await user.click(input);
    await user.click(await screen.findByRole('option', { name: 'azure-provider-2' }));
    await waitFor(() => expect(save).toBeEnabled());
    await user.click(save);

    await waitFor(() => expect(hoisted.toast.info).toHaveBeenCalledWith('removeNotReady'));
    expect(hoisted.mutateAsync).not.toHaveBeenCalled();
  });
});
