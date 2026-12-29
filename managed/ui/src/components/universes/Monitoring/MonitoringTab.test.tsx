import { ReactNode } from 'react';
import { render, screen } from '@testing-library/react';
import { beforeEach, describe, expect, it, vi } from 'vitest';
import i18n from 'i18next';
import { initReactI18next } from 'react-i18next';
import { YBThemeProvider, yba } from '@yugabyte-ui-library/core';
import { PaRegistrationMode } from '@app/redesign/features/PerfAdvisor/api';
import en from '@app/translations/en.json';
import { MonitoringTab } from './MonitoringTab';
import { MonitoringEmptyStateInfo } from './MonitoringEmptyState';
import { PerfAdvisorEmptyReason } from './perfAdvisorEmptyReason';

void i18n.use(initReactI18next).init({
  resources: { en },
  lng: 'en',
  interpolation: { escapeValue: false }
});

vi.mock('react-router', async (importOriginal) => ({
  ...(await importOriginal<object>()),
  withRouter: (component: unknown) => component
}));
vi.mock('@app/redesign/features/rbac/common/RbacApiPermValidator', () => ({
  RbacValidator: ({ children }: { children: ReactNode }) => children
}));
vi.mock('../AttachUniverseToPerfAdvisor/RegisterYBAToPerfAdvisor', () => ({
  RegisterYBAToPerfAdvisor: ({ isAdvancedMetrics }: { isAdvancedMetrics?: boolean }) => (
    <div data-testid="pa-view" data-advanced-metrics={String(!!isAdvancedMetrics)} />
  )
}));

const UNIVERSE = '11111111-2222-3333-4444-555555555555';
const metricsPath = (subTab: string) => `/universes/${UNIVERSE}/monitoring/metrics/${subTab}`;

const router = { push: vi.fn(), replace: vi.fn() };

const tabElement = (
  pathname: string,
  props: {
    showAdvancedMetrics?: boolean;
    showClusterLoad?: boolean;
    registrationMode?: PaRegistrationMode;
    isPerfAdvisorPending?: boolean;
    databasesEmptyState?: MonitoringEmptyStateInfo;
    clusterLoadEmptyState?: MonitoringEmptyStateInfo;
  }
) => (
  <YBThemeProvider theme={yba.ybaTheme}>
    <MonitoringTab
      {...({ location: { pathname, search: '' }, router } as any)}
      universeUuid={UNIVERSE}
      timezone="UTC"
      showClassicMetrics
      showQueries
      showAdvancedMetrics={props.showAdvancedMetrics ?? false}
      showClusterLoad={props.showClusterLoad ?? false}
      showDatabases={false}
      registrationMode={props.registrationMode}
      isPerfAdvisorPending={props.isPerfAdvisorPending ?? false}
      databasesEmptyState={props.databasesEmptyState}
      clusterLoadEmptyState={props.clusterLoadEmptyState}
      classicMetrics={<div data-testid="classic-view" />}
      queries={<div />}
    />
  </YBThemeProvider>
);
const renderTab = (...args: Parameters<typeof tabElement>) => render(tabElement(...args));

const emptyState = (
  reason: PerfAdvisorEmptyReason,
  destination?: string
): MonitoringEmptyStateInfo => ({
  reason,
  destination,
  onEnable: vi.fn(),
  enableDisabled: false,
  onRetry: vi.fn()
});

describe('MonitoringTab metrics', () => {
  beforeEach(() => {
    router.push.mockReset();
    router.replace.mockReset();
  });

  it('shows only the Perf Advisor view when it replaces Classic', () => {
    renderTab(metricsPath('metricsNew'), {
      showAdvancedMetrics: true,
      registrationMode: PaRegistrationMode.OFF
    });
    expect(screen.getByTestId('pa-view')).toBeInTheDocument();
    expect(screen.queryByTestId('classic-view')).not.toBeInTheDocument();
    expect(screen.queryByText('Advanced Metrics')).not.toBeInTheDocument();
    expect(router.replace).not.toHaveBeenCalled();
  });

  it('tells the Perf Advisor view whether it is the metrics view', () => {
    const metrics = renderTab(metricsPath('metricsNew'), {
      showAdvancedMetrics: true,
      registrationMode: PaRegistrationMode.ONLINE
    });
    expect(screen.getByTestId('pa-view')).toHaveAttribute('data-advanced-metrics', 'true');
    metrics.unmount();

    renderTab(`/universes/${UNIVERSE}/monitoring/clusterLoad`, {
      showAdvancedMetrics: true,
      showClusterLoad: true,
      registrationMode: PaRegistrationMode.ONLINE
    });
    expect(screen.getByTestId('pa-view')).toHaveAttribute('data-advanced-metrics', 'false');
    expect(router.replace).not.toHaveBeenCalled();
  });

  it('sends a Classic link to the Perf Advisor view when it replaces Classic', () => {
    renderTab(metricsPath('classic'), {
      showAdvancedMetrics: true,
      registrationMode: PaRegistrationMode.BASIC
    });
    expect(screen.queryByTestId('classic-view')).not.toBeInTheDocument();
    expect(router.replace).toHaveBeenCalledWith(metricsPath('metricsNew'));
  });

  it('shows only Classic when the Perf Advisor view is not available', () => {
    renderTab(metricsPath('classic'), { registrationMode: PaRegistrationMode.ADVANCED });
    expect(screen.getByTestId('classic-view')).toBeInTheDocument();
    expect(screen.queryByTestId('pa-view')).not.toBeInTheDocument();
    expect(router.replace).not.toHaveBeenCalled();
  });

  it('sends a Perf Advisor metrics link to Classic when that view is not available', () => {
    renderTab(metricsPath('metricsNew'), {});
    expect(screen.queryByTestId('pa-view')).not.toBeInTheDocument();
    expect(router.replace).toHaveBeenCalledWith(metricsPath('classic'));
  });

  it.each(['classic', 'metricsNew'])(
    'shows neither view on %s while Perf Advisor state loads',
    (subTab) => {
      renderTab(metricsPath(subTab), { isPerfAdvisorPending: true });
      expect(screen.queryByTestId('classic-view')).not.toBeInTheDocument();
      expect(screen.queryByTestId('pa-view')).not.toBeInTheDocument();
      expect(screen.getByTestId('MonitoringTab-metrics')).toBeInTheDocument();
      expect(router.replace).not.toHaveBeenCalled();
    }
  );

  it('shows the Cluster Load empty state until Advanced Observability is on', () => {
    renderTab(`/universes/${UNIVERSE}/monitoring/clusterLoad`, {
      registrationMode: PaRegistrationMode.BASIC,
      clusterLoadEmptyState: emptyState(PerfAdvisorEmptyReason.ENABLE)
    });
    expect(screen.getByTestId('MonitoringEmptyState-clusterLoad')).toBeInTheDocument();
    expect(screen.getByTestId('MonitoringEmptyState-clusterLoad-Enable')).toBeInTheDocument();
    expect(screen.queryByTestId('pa-view')).not.toBeInTheDocument();
    expect(router.replace).not.toHaveBeenCalled();
  });

  it('shows the Databases empty state until Performance Monitoring is on', () => {
    renderTab(`/universes/${UNIVERSE}/monitoring/databases`, {
      databasesEmptyState: emptyState(PerfAdvisorEmptyReason.ENABLE)
    });
    expect(screen.getByTestId('MonitoringEmptyState-databases-perfMonitoring')).toBeInTheDocument();
    expect(screen.getByTestId('MonitoringEmptyState-databases-Enable')).toBeInTheDocument();
    expect(router.replace).not.toHaveBeenCalled();
  });

  it('disables Enable on a paused universe and says why', () => {
    renderTab(`/universes/${UNIVERSE}/monitoring/databases`, {
      databasesEmptyState: emptyState(PerfAdvisorEmptyReason.PAUSED)
    });
    expect(screen.getByTestId('MonitoringEmptyState-databases-paused')).toBeInTheDocument();
    expect(screen.getByTestId('MonitoringEmptyState-databases-Enable')).toBeDisabled();
  });

  it('names the destination of a Connected universe and offers no Enable', () => {
    renderTab(`/universes/${UNIVERSE}/monitoring/databases`, {
      databasesEmptyState: emptyState(PerfAdvisorEmptyReason.CONNECTED, 'dest-1')
    });
    expect(screen.getByTestId('MonitoringEmptyState-databases-connected')).toHaveTextContent(
      'dest-1'
    );
    expect(screen.queryByTestId('MonitoringEmptyState-databases-Enable')).not.toBeInTheDocument();
  });

  it('says Perf Advisor is not set up when YBA has no collector', () => {
    renderTab(`/universes/${UNIVERSE}/monitoring/clusterLoad`, {
      clusterLoadEmptyState: emptyState(PerfAdvisorEmptyReason.NO_COLLECTOR)
    });
    expect(screen.getByTestId('MonitoringEmptyState-clusterLoad-noCollector')).toBeInTheDocument();
    expect(screen.queryByTestId('MonitoringEmptyState-clusterLoad-Enable')).not.toBeInTheDocument();
  });

  it('offers Retry, never Enable, when the status failed to load', () => {
    const info = emptyState(PerfAdvisorEmptyReason.STATUS_ERROR);
    renderTab(`/universes/${UNIVERSE}/monitoring/databases`, { databasesEmptyState: info });
    expect(screen.queryByTestId('MonitoringEmptyState-databases-Enable')).not.toBeInTheDocument();
    screen.getByTestId('MonitoringEmptyState-databases-Retry').click();
    expect(info.onRetry).toHaveBeenCalled();
  });

  it('keeps the last loaded empty state while the status reloads', () => {
    const path = `/universes/${UNIVERSE}/monitoring/databases`;
    const view = renderTab(path, {
      databasesEmptyState: emptyState(PerfAdvisorEmptyReason.CONNECTED, 'dest-1')
    });
    // While reloading the status data is empty, which would otherwise read as not registered.
    view.rerender(
      tabElement(path, {
        isPerfAdvisorPending: true,
        databasesEmptyState: emptyState(PerfAdvisorEmptyReason.ENABLE)
      })
    );
    expect(screen.getByTestId('MonitoringEmptyState-databases-connected')).toBeInTheDocument();
    expect(screen.queryByTestId('MonitoringEmptyState-databases-Enable')).not.toBeInTheDocument();
  });

  it('never gates Metrics behind Advanced Observability', () => {
    renderTab(metricsPath('metricsNew'), {
      showAdvancedMetrics: true,
      registrationMode: PaRegistrationMode.BASIC,
      clusterLoadEmptyState: emptyState(PerfAdvisorEmptyReason.ENABLE)
    });
    expect(screen.getByTestId('pa-view')).toHaveAttribute('data-advanced-metrics', 'true');
    expect(screen.queryByTestId(/^MonitoringEmptyState-/)).not.toBeInTheDocument();
  });
});
