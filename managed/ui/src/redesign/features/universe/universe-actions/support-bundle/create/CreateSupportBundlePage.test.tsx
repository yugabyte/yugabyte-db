import { fireEvent, render, screen, waitFor, within } from '@testing-library/react';
import { ThemeProvider } from '@material-ui/core';
import { QueryClient, QueryClientProvider } from 'react-query';
import { beforeEach, describe, expect, it, vi } from 'vitest';
import i18n from 'i18next';
import { initReactI18next } from 'react-i18next';
import { YBThemeProvider, yba } from '@yugabyte-ui-library/core';

import { YBToastProvider } from '@app/redesign/features-v2/universe/create-universe/helpers/ToastUtils';
import { Universe } from '@app/redesign/features/universe/universe-form/utils/dto';
import { mainTheme } from '@app/redesign/theme/mainTheme';
import en from '@app/translations/en.json';

import { CreateSupportBundlePage } from './CreateSupportBundlePage';

void i18n.use(initReactI18next).init({
  resources: { en },
  lng: 'en',
  interpolation: { escapeValue: false }
});

const api = vi.hoisted(() => ({
  estimateSupportBundleSize: vi.fn(),
  createSupportBundle: vi.fn(),
  pageListSupportBundles: vi.fn(),
  deleteSupportBundle: vi.fn()
}));
vi.mock('@app/v2/api/support-bundle/support-bundle', () => api);
vi.mock('@app/redesign/helpers/DateUtils', async (importOriginal) => ({
  ...(await importOriginal<object>()),
  YBTimeFormats: { YB_LONG_DATETIME: 'long' },
  ybFormatDate: () => 'Jul 26, 2026'
}));

const VM_CONTEXT = { isK8sUniverse: false, isPerfAdvisorRegistered: false };

const universe = {
  universeUUID: 'universe-1',
  name: 'puppy-food',
  universeDetails: {
    nodeDetailsSet: [
      { nodeName: 'n1', cloudInfo: { region: 'us-east-1' } },
      { nodeName: 'n2', cloudInfo: { region: 'us-west-1' } }
    ]
  }
} as unknown as Universe;

const renderPage = () => {
  const queryClient = new QueryClient({ defaultOptions: { queries: { retry: false } } });
  const onCreated = vi.fn();
  render(
    <YBThemeProvider theme={yba.ybaTheme}>
      {/* The custom queries modal is still a Material UI v4 component. */}
      <ThemeProvider theme={mainTheme}>
        <QueryClientProvider client={queryClient}>
          <YBToastProvider>
            <CreateSupportBundlePage
              universe={universe}
              context={VM_CONTEXT}
              onClose={vi.fn()}
              onCreated={onCreated}
            />
          </YBToastProvider>
        </QueryClientProvider>
      </ThemeProvider>
    </YBThemeProvider>
  );
  return { onCreated };
};

const openSelect = (testId: string) =>
  fireEvent.mouseDown(within(screen.getByTestId(testId)).getByRole('combobox'));

const lastEstimateSpec = () => api.estimateSupportBundleSize.mock.calls.at(-1)?.[1];

describe('CreateSupportBundlePage', () => {
  beforeEach(() => {
    vi.clearAllMocks();
    // Not implemented by jsdom.
    Element.prototype.scrollIntoView = vi.fn();
    api.estimateSupportBundleSize.mockResolvedValue({
      data: { YBA: { ApplicationLogs: 1_300_000_000 }, n1: { UniverseLogs: 5_800_000_000 } }
    });
  });

  it('estimates the recommended bundle as soon as the page opens', async () => {
    renderPage();

    expect(await screen.findByText('\u2248 7.1 GB')).toBeInTheDocument();
  });

  it('adds metrics and their time range when Performance Metrics is checked', async () => {
    renderPage();
    await screen.findByText('\u2248 7.1 GB');

    fireEvent.click(
      within(screen.getByTestId('CreateSupportBundlePage-Category-performanceMetrics')).getByRole(
        'checkbox'
      )
    );

    expect(screen.getByTestId('CreateSupportBundlePage-MetricsTimeRange')).toBeInTheDocument();
    await waitFor(() => expect(lastEstimateSpec().components).toContain('PrometheusMetrics'), {
      timeout: 2000
    });
  });

  it('leaves out a recommended category the user unchecks', async () => {
    renderPage();
    await screen.findByText('\u2248 7.1 GB');

    fireEvent.click(
      within(screen.getByTestId('CreateSupportBundlePage-Category-clusterLogs')).getByRole(
        'checkbox'
      )
    );

    await waitFor(() => expect(lastEstimateSpec().components).not.toContain('UniverseLogs'), {
      timeout: 2000
    });
    expect(lastEstimateSpec().components).toContain('ApplicationLogs');
    expect(lastEstimateSpec().components).toContain('GFlags');
  });

  it('only partly unchecks a recommended category that has required components', async () => {
    renderPage();
    await screen.findByText('\u2248 7.1 GB');
    const platformLogs = screen.getByTestId('CreateSupportBundlePage-Category-platformLogs');
    const checkbox = within(platformLogs).getByRole('checkbox');
    expect(
      within(platformLogs).getByText('YBA entity & configuration metadata (Required)')
    ).toBeInTheDocument();

    fireEvent.mouseEnter(within(platformLogs).getByText('Platform Logs'));
    expect(
      await screen.findByText(
        'YBA entity & configuration metadata is required in every support bundle and cannot be excluded.'
      )
    ).toBeInTheDocument();

    fireEvent.click(checkbox);

    expect(checkbox).toHaveAttribute('data-indeterminate', 'true');
    await waitFor(
      () => {
        const { components } = lastEstimateSpec();
        expect(components).not.toContain('ApplicationLogs');
        expect(components).toContain('YbaMetadata');
      },
      { timeout: 2000 }
    );

    fireEvent.click(checkbox);

    expect(checkbox).toBeChecked();
    await waitFor(() => expect(lastEstimateSpec().components).toContain('ApplicationLogs'), {
      timeout: 2000
    });
  });

  it('warns about bundles over 20 GB and opens the node picker to narrow them', async () => {
    api.estimateSupportBundleSize.mockResolvedValue({
      data: { n1: { UniverseLogs: 25_000_000_000 } }
    });
    renderPage();

    fireEvent.click(await screen.findByTestId('SupportBundleSummaryPanel-ScopeNodes'));

    expect(await screen.findByRole('listbox')).toBeInTheDocument();
    expect(screen.getByText('us-east-1')).toBeInTheDocument();
  });

  it('sends only the nodes the user keeps', async () => {
    renderPage();
    await screen.findByText('\u2248 7.1 GB');

    openSelect('CreateSupportBundlePage-Nodes');
    fireEvent.click(await screen.findByTestId('CreateSupportBundlePage-Nodes-n2'));

    await waitFor(() => expect(lastEstimateSpec().node_names).toEqual(['n1']), { timeout: 2000 });
  });

  it('refuses to estimate or create a bundle with no nodes selected', async () => {
    renderPage();
    await screen.findByText('\u2248 7.1 GB');
    const estimateCount = api.estimateSupportBundleSize.mock.calls.length;

    openSelect('CreateSupportBundlePage-Nodes');
    fireEvent.click(await screen.findByTestId('CreateSupportBundlePage-Nodes-__allNodes__'));

    expect(await screen.findByTestId('SupportBundleSummaryPanel-EstimateStatus')).toHaveTextContent(
      'pick at least one node'
    );
    expect(screen.getByTestId('SupportBundleSummaryPanel-Create')).toBeDisabled();
    await new Promise((resolve) => setTimeout(resolve, 700));
    expect(api.estimateSupportBundleSize).toHaveBeenCalledTimes(estimateCount);
  });

  it('holds off estimating and creating until a custom range is complete', async () => {
    renderPage();
    await screen.findByText('\u2248 7.1 GB');
    const estimateCount = api.estimateSupportBundleSize.mock.calls.length;

    openSelect('CreateSupportBundlePage-TimeRange');
    fireEvent.click(await screen.findByRole('option', { name: 'Custom range' }));

    expect(screen.getByTestId('SupportBundleSummaryPanel-Create')).toBeDisabled();
    await new Promise((resolve) => setTimeout(resolve, 700));
    expect(api.estimateSupportBundleSize).toHaveBeenCalledTimes(estimateCount);
  });

  it('re-estimates on Refresh estimate', async () => {
    renderPage();
    await screen.findByText('\u2248 7.1 GB');
    const estimateCount = api.estimateSupportBundleSize.mock.calls.length;

    fireEvent.click(screen.getByTestId('SupportBundleSummaryPanel-Refresh'));

    await waitFor(
      () => expect(api.estimateSupportBundleSize).toHaveBeenCalledTimes(estimateCount + 1),
      { timeout: 2000 }
    );
  });

  it('stays open when the bundle cannot be created', async () => {
    api.createSupportBundle.mockRejectedValue(new Error('Bad request'));
    const { onCreated } = renderPage();
    await screen.findByText('\u2248 7.1 GB');

    fireEvent.click(screen.getByTestId('SupportBundleSummaryPanel-Create'));

    await waitFor(() => expect(api.createSupportBundle).toHaveBeenCalled());
    await waitFor(() =>
      expect(screen.getByTestId('SupportBundleSummaryPanel-Create')).toBeEnabled()
    );
    expect(onCreated).not.toHaveBeenCalled();
  });

  it('explains a missing permission when creation is forbidden', async () => {
    api.createSupportBundle.mockRejectedValue({ response: { status: 403 } });
    const { onCreated } = renderPage();
    await screen.findByText('\u2248 7.1 GB');

    fireEvent.click(screen.getByTestId('SupportBundleSummaryPanel-Create'));

    expect(
      await screen.findByText(/You don't have permission to create a support bundle/)
    ).toBeInTheDocument();
    expect(onCreated).not.toHaveBeenCalled();
  });

  describe('customize', () => {
    const selectCustomize = async () => {
      renderPage();
      await screen.findByText('\u2248 7.1 GB');
      fireEvent.click(screen.getByTestId('CreateSupportBundlePage-Customize-Select'));
    };
    const categoryCheckbox = (categoryId: string) =>
      within(screen.getByTestId(`CustomizeCategory-${categoryId}`)).getAllByRole('checkbox')[0];
    const componentCheckbox = (component: string) =>
      within(screen.getByTestId(`CustomizeComponent-${component}`)).getByRole('checkbox');

    it('adds PromQL custom queries from the Prometheus settings', async () => {
      await selectCustomize();
      fireEvent.click(categoryCheckbox('performanceMetrics'));
      openSelect('PrometheusSettings-CollectionMethod');
      fireEvent.click(await screen.findByRole('option', { name: 'PromQL' }));

      fireEvent.click(screen.getByRole('button', { name: 'Add Custom Queries' }));
      const modal = await screen.findByRole('dialog');
      fireEvent.click(within(modal).getByRole('button', { name: 'Add Custom Query' }));
      const [folderName, query] = within(modal).getAllByRole('textbox');
      fireEvent.change(folderName, { target: { value: 'cpu' } });
      fireEvent.change(query, { target: { value: 'up' } });
      fireEvent.click(within(modal).getByRole('button', { name: 'Confirm' }));

      expect(await screen.findByText('1 custom query')).toBeInTheDocument();
      expect(screen.getByRole('button', { name: 'Edit custom queries' })).toBeInTheDocument();
      await waitFor(() => expect(lastEstimateSpec().prom_queries).toEqual({ cpu: 'up' }), {
        timeout: 2000
      });
    });

    it('leaves out the categories and components the user unchecks', async () => {
      await selectCustomize();

      fireEvent.click(categoryCheckbox('internalMetadata'));
      fireEvent.click(screen.getByTestId('CustomizeCategory-clusterLogs-Expand'));
      fireEvent.click(componentCheckbox('TabletReport'));

      await waitFor(
        () => {
          const { components } = lastEstimateSpec();
          expect(components).not.toContain('ConsensusMeta');
          expect(components).not.toContain('TabletReport');
          expect(components).toContain('UniverseLogs');
        },
        { timeout: 2000 }
      );
    });

    it('always collects YBA metadata and GFlags, whatever the user unchecks', async () => {
      await selectCustomize();
      fireEvent.click(screen.getByTestId('CustomizeCategory-platformLogs-Expand'));

      // Unchecking a collapsed group opens it, so the component that stays is on screen.
      expect(screen.queryByTestId('CustomizeComponent-GFlags')).not.toBeInTheDocument();
      fireEvent.click(categoryCheckbox('clusterLogs'));
      expect(componentCheckbox('GFlags')).toBeChecked();
      expect(componentCheckbox('UniverseLogs')).not.toBeChecked();
      fireEvent.click(categoryCheckbox('clusterLogs'));

      const platformLogs = screen.getByTestId('CustomizeCategory-platformLogs');
      const clusterLogs = screen.getByTestId('CustomizeCategory-clusterLogs');
      expect(within(platformLogs).getByText('Always included')).toBeInTheDocument();
      expect(within(clusterLogs).getByText('Always included')).toBeInTheDocument();
      ['YbaMetadata', 'GFlags'].forEach((component) => {
        expect(componentCheckbox(component)).toBeChecked();
        expect(componentCheckbox(component)).toBeDisabled();
      });

      // Unchecking a group only goes as far as partly checked: the always-included stay.
      fireEvent.click(categoryCheckbox('platformLogs'));
      fireEvent.click(categoryCheckbox('clusterLogs'));

      expect(componentCheckbox('ApplicationLogs')).not.toBeChecked();
      expect(componentCheckbox('YbaMetadata')).toBeChecked();
      expect(categoryCheckbox('platformLogs')).toHaveAttribute('data-indeterminate', 'true');
      await waitFor(
        () => {
          const { components } = lastEstimateSpec();
          expect(components).not.toContain('ApplicationLogs');
          expect(components).not.toContain('UniverseLogs');
          expect(components).toEqual(expect.arrayContaining(['YbaMetadata', 'GFlags']));
        },
        { timeout: 2000 }
      );

      fireEvent.click(categoryCheckbox('platformLogs'));

      expect(componentCheckbox('ApplicationLogs')).toBeChecked();
      expect(categoryCheckbox('platformLogs')).toBeChecked();
    });

    it('keeps customize selections while the recommended bundle is selected', async () => {
      await selectCustomize();
      fireEvent.click(screen.getByTestId('CustomizeCategory-platformLogs-Expand'));
      fireEvent.click(componentCheckbox('ApplicationLogs'));

      fireEvent.click(screen.getByTestId('CreateSupportBundlePage-Recommended-Select'));
      await waitFor(() => expect(lastEstimateSpec().components).toContain('ApplicationLogs'), {
        timeout: 2000
      });

      fireEvent.click(screen.getByTestId('CreateSupportBundlePage-Customize-Select'));
      await waitFor(() => expect(lastEstimateSpec().components).not.toContain('ApplicationLogs'), {
        timeout: 2000
      });
    });

    it('sends each Custom Collection entry as its own flag', async () => {
      const flagsByEntry = {
        CustomBashScripts: 'custom_bash_scripts_enabled',
        CustomYsqlQueries: 'custom_ysql_queries_enabled',
        CustomYcqlQueries: 'custom_ycql_queries_enabled',
        CustomYbAdminCommands: 'ybadmin_commands_enabled'
      };
      const flags = Object.values(flagsByEntry);
      const flagsWith = (enabled?: string) =>
        Object.fromEntries(flags.map((flag) => [flag, flag === enabled]));

      await selectCustomize();
      await waitFor(() => expect(lastEstimateSpec()).toMatchObject(flagsWith()), {
        timeout: 2000
      });

      fireEvent.click(screen.getByTestId('CustomizeCategory-customCollection-Expand'));
      for (const [entry, flag] of Object.entries(flagsByEntry)) {
        const checkbox = within(screen.getByTestId(`CustomizeComponent-${entry}`)).getByRole(
          'checkbox'
        );
        fireEvent.click(checkbox);
        await waitFor(() => expect(lastEstimateSpec()).toMatchObject(flagsWith(flag)), {
          timeout: 2000
        });
        expect(lastEstimateSpec().components).not.toContain(entry);
        fireEvent.click(checkbox);
      }
    });

    it("sizes a Custom Collection entry from its scripts' estimates", async () => {
      api.estimateSupportBundleSize.mockResolvedValue({
        data: {
          YBA: { ApplicationLogs: 1_300_000_000 },
          n1: {
            UniverseLogs: 5_800_000_000,
            ysql_yugabyte_queries: 2_000_000,
            ysql_system_platform_queries: 1_000_000
          }
        }
      });
      await selectCustomize();
      fireEvent.click(screen.getByTestId('CustomizeCategory-customCollection-Expand'));
      fireEvent.click(
        within(screen.getByTestId('CustomizeComponent-CustomYsqlQueries')).getByRole('checkbox')
      );

      // Once on the category header and once on the YSQL row.
      const category = screen.getByTestId('CustomizeCategory-customCollection');
      await waitFor(() => expect(within(category).getAllByText('3 MB')).toHaveLength(2), {
        timeout: 2000
      });
    });

    it("doesn't carry Customize-only settings into the recommended bundle", async () => {
      await selectCustomize();
      fireEvent.click(screen.getByTestId('CustomizeCategory-nodeDiagnostics-Expand'));
      fireEvent.change(
        within(screen.getByTestId('CustomizeCoreFiles-MaxCount')).getByRole('spinbutton'),
        { target: { value: '5' } }
      );
      await waitFor(() => expect(lastEstimateSpec().max_num_recent_cores).toBe(5), {
        timeout: 2000
      });

      fireEvent.click(screen.getByTestId('CreateSupportBundlePage-Recommended-Select'));

      await waitFor(() => expect(lastEstimateSpec().max_num_recent_cores).toBe(1), {
        timeout: 2000
      });
    });
  });
});
