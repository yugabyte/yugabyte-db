import { ReactNode } from 'react';
import { render, screen } from '@testing-library/react';
import { beforeEach, describe, expect, it, vi } from 'vitest';
import i18n from 'i18next';
import { initReactI18next } from 'react-i18next';
import { YBThemeProvider, yba } from '@yugabyte-ui-library/core';
import { PaRegistrationMode } from '@app/redesign/features/PerfAdvisor/api';
import en from '@app/translations/en.json';
import { MonitoringTab } from './MonitoringTab';
import { MonitoringGate } from './MonitoringEmptyState';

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

const renderTab = (
  pathname: string,
  props: {
    showAdvancedMetrics?: boolean;
    showClusterLoad?: boolean;
    registrationMode?: PaRegistrationMode;
    isPerfAdvisorPending?: boolean;
    advancedObservabilityGate?: MonitoringGate;
  }
) =>
  render(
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
        advancedObservabilityGate={props.advancedObservabilityGate}
        classicMetrics={<div data-testid="classic-view" />}
        queries={<div />}
      />
    </YBThemeProvider>
  );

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
      advancedObservabilityGate: { onEnable: vi.fn(), disabled: false }
    });
    expect(screen.getByTestId('MonitoringEmptyState-clusterLoad')).toBeInTheDocument();
    expect(screen.queryByTestId('pa-view')).not.toBeInTheDocument();
    expect(router.replace).not.toHaveBeenCalled();
  });

  it('never gates Advanced Metrics behind Advanced Observability', () => {
    renderTab(metricsPath('metricsNew'), {
      showAdvancedMetrics: true,
      registrationMode: PaRegistrationMode.BASIC,
      advancedObservabilityGate: { onEnable: vi.fn(), disabled: false }
    });
    expect(screen.getByTestId('pa-view')).toHaveAttribute('data-advanced-metrics', 'true');
    expect(screen.queryByTestId(/^MonitoringEmptyState-/)).not.toBeInTheDocument();
  });
});
