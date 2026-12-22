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
vi.mock('../AttachUniverseToPerfAdvisor/RegisterYBAToPerfAdvisor', () => ({
  RegisterYBAToPerfAdvisor: () => <div data-testid="pa-view" />
}));

const UNIVERSE = '11111111-2222-3333-4444-555555555555';
const metricsPath = (subTab: string) => `/universes/${UNIVERSE}/monitoring/metrics/${subTab}`;

const router = { push: vi.fn(), replace: vi.fn() };

const renderTab = (
  pathname: string,
  props: {
    replaceClassicMetrics?: boolean;
    showAdvancedMetrics?: boolean;
    registrationMode?: PaRegistrationMode;
    isPerfAdvisorPending?: boolean;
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
        replaceClassicMetrics={props.replaceClassicMetrics}
        showClusterLoad={false}
        showDatabases={false}
        registrationMode={props.registrationMode}
        isPerfAdvisorPending={props.isPerfAdvisorPending ?? false}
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
      replaceClassicMetrics: true,
      showAdvancedMetrics: true,
      registrationMode: PaRegistrationMode.OFF
    });
    expect(screen.getByTestId('pa-view')).toBeInTheDocument();
    expect(screen.queryByTestId('MonitoringTab-metrics-classic')).not.toBeInTheDocument();
    expect(screen.queryByTestId('MonitoringTab-metrics-advanced')).not.toBeInTheDocument();
    expect(screen.queryByText('Advanced Metrics')).not.toBeInTheDocument();
    expect(router.replace).not.toHaveBeenCalled();
  });

  it('sends a Classic link to the Perf Advisor view when it replaces Classic', () => {
    renderTab(metricsPath('classic'), {
      replaceClassicMetrics: true,
      showAdvancedMetrics: true,
      registrationMode: PaRegistrationMode.BASIC
    });
    expect(screen.queryByTestId('classic-view')).not.toBeInTheDocument();
    expect(router.replace).toHaveBeenCalledWith(metricsPath('metricsNew'));
  });

  it('says the universe is not registered yet instead of showing the Perf Advisor view', () => {
    renderTab(metricsPath('metricsNew'), {
      replaceClassicMetrics: true,
      showAdvancedMetrics: true
    });
    expect(screen.getByTestId('MonitoringTab-metrics-unregistered')).toBeInTheDocument();
    expect(screen.queryByTestId('pa-view')).not.toBeInTheDocument();
  });

  it('waits for the registration before saying the universe is not registered', () => {
    renderTab(metricsPath('metricsNew'), {
      replaceClassicMetrics: true,
      showAdvancedMetrics: true,
      isPerfAdvisorPending: true
    });
    expect(screen.queryByTestId('MonitoringTab-metrics-unregistered')).not.toBeInTheDocument();
    expect(screen.queryByTestId('pa-view')).not.toBeInTheDocument();
  });

  it('shows Classic alone when Perf Advisor does not replace it', () => {
    renderTab(metricsPath('classic'), { replaceClassicMetrics: false });
    expect(screen.getByTestId('classic-view')).toBeInTheDocument();
    expect(screen.queryByTestId('MonitoringTab-metrics-advanced')).not.toBeInTheDocument();
    expect(router.replace).not.toHaveBeenCalled();
  });

  it('offers both views in advanced mode when Perf Advisor does not replace Classic', () => {
    renderTab(metricsPath('classic'), {
      replaceClassicMetrics: false,
      showAdvancedMetrics: true,
      registrationMode: PaRegistrationMode.ADVANCED
    });
    expect(screen.getByTestId('classic-view')).toBeInTheDocument();
    expect(screen.getByTestId('MonitoringTab-metrics-advanced')).toBeInTheDocument();
  });

  it('shows neither view until the runtime flags load', () => {
    renderTab(metricsPath('classic'), { isPerfAdvisorPending: true });
    expect(screen.queryByTestId('classic-view')).not.toBeInTheDocument();
    expect(screen.queryByTestId('pa-view')).not.toBeInTheDocument();
    expect(screen.getByTestId('MonitoringTab-metrics')).toBeInTheDocument();
    expect(router.replace).not.toHaveBeenCalled();
  });
});
