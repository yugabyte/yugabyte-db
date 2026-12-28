import { ReactNode } from 'react';
import { render, screen } from '@testing-library/react';
import { beforeEach, describe, expect, it, vi } from 'vitest';
import i18n from 'i18next';
import { initReactI18next } from 'react-i18next';
import { YBThemeProvider, yba } from '@yugabyte-ui-library/core';
import { PaRegistrationMode } from '@app/redesign/features/PerfAdvisor/api';
import en from '@app/translations/en.json';
import { MonitoringTab } from './MonitoringTab';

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
    showClusterLoad?: boolean;
    registrationMode?: PaRegistrationMode;
    isPerfAdvisorPending?: boolean;
    advancedObservabilityGate?: { onEnable: () => void; disabled: boolean };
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

const gate = () => ({ onEnable: vi.fn(), disabled: false });

describe('MonitoringTab metrics', () => {
  beforeEach(() => {
    router.push.mockReset();
    router.replace.mockReset();
  });

  it('offers Classic and Advanced Metrics side by side once Advanced Observability is on', () => {
    renderTab(metricsPath('metricsNew'), {
      showClusterLoad: true,
      registrationMode: PaRegistrationMode.ADVANCED
    });
    expect(screen.getByTestId('MonitoringTab-metrics-classic')).toBeInTheDocument();
    expect(screen.getByTestId('MonitoringTab-metrics-advanced')).toBeInTheDocument();
    expect(screen.getByTestId('pa-view')).toHaveAttribute('data-advanced-metrics', 'true');
    expect(screen.queryByTestId('classic-view')).not.toBeInTheDocument();
    expect(router.replace).not.toHaveBeenCalled();
  });

  it('keeps Classic on its own sub-tab when Advanced Metrics is available', () => {
    renderTab(metricsPath('classic'), {
      showClusterLoad: true,
      registrationMode: PaRegistrationMode.ADVANCED
    });
    expect(screen.getByTestId('classic-view')).toBeInTheDocument();
    expect(screen.queryByTestId('pa-view')).not.toBeInTheDocument();
    expect(router.replace).not.toHaveBeenCalled();
  });

  it('tells the Perf Advisor view that Cluster Load is not the metrics view', () => {
    renderTab(`/universes/${UNIVERSE}/monitoring/clusterLoad`, {
      showClusterLoad: true,
      registrationMode: PaRegistrationMode.ADVANCED
    });
    expect(screen.getByTestId('pa-view')).toHaveAttribute('data-advanced-metrics', 'false');
    expect(router.replace).not.toHaveBeenCalled();
  });

  it('shows the Advanced Metrics empty state until Advanced Observability is on', () => {
    renderTab(metricsPath('metricsNew'), {
      registrationMode: PaRegistrationMode.BASIC,
      advancedObservabilityGate: gate()
    });
    expect(screen.getByTestId('MonitoringTab-metrics-advanced')).toBeInTheDocument();
    expect(screen.getByTestId('MonitoringEmptyState-advancedMetrics')).toBeInTheDocument();
    expect(screen.queryByTestId('pa-view')).not.toBeInTheDocument();
    expect(router.replace).not.toHaveBeenCalled();
  });

  it('shows the Cluster Load empty state until Advanced Observability is on', () => {
    renderTab(`/universes/${UNIVERSE}/monitoring/clusterLoad`, {
      advancedObservabilityGate: gate()
    });
    expect(screen.getByTestId('MonitoringEmptyState-clusterLoad')).toBeInTheDocument();
    expect(router.replace).not.toHaveBeenCalled();
  });

  it('shows only Classic when Advanced Metrics can be neither shown nor enabled', () => {
    renderTab(metricsPath('classic'), { registrationMode: PaRegistrationMode.BASIC });
    expect(screen.getByTestId('classic-view')).toBeInTheDocument();
    expect(screen.queryByTestId('MonitoringTab-metrics-advanced')).not.toBeInTheDocument();
    expect(router.replace).not.toHaveBeenCalled();
  });

  it('sends an Advanced Metrics link to Classic when that view is not available', () => {
    renderTab(metricsPath('metricsNew'), {});
    expect(screen.queryByTestId('pa-view')).not.toBeInTheDocument();
    expect(router.replace).toHaveBeenCalledWith(metricsPath('classic'));
  });

  it('waits on an Advanced Metrics link while Perf Advisor state loads', () => {
    renderTab(metricsPath('metricsNew'), { isPerfAdvisorPending: true });
    expect(screen.queryByTestId('classic-view')).not.toBeInTheDocument();
    expect(screen.queryByTestId('pa-view')).not.toBeInTheDocument();
    expect(screen.getByTestId('MonitoringTab-metrics')).toBeInTheDocument();
    expect(router.replace).not.toHaveBeenCalled();
  });
});
