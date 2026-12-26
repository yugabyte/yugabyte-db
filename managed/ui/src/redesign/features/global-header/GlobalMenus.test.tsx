import { fireEvent, render, screen } from '@testing-library/react';
import { QueryClient, QueryClientProvider } from 'react-query';
import { beforeEach, describe, expect, it, vi } from 'vitest';
import i18n from 'i18next';
import { initReactI18next } from 'react-i18next';
import { YBThemeProvider, yba } from '@yugabyte-ui-library/core';

import { YBToastProvider } from '@app/redesign/features-v2/universe/create-universe/helpers/ToastUtils';
import en from '@app/translations/en.json';

import { PlatformLogBundles } from '../platform-logs/PlatformLogBundles';
import { closePlatformLogBundles } from '../platform-logs/platformLogBundlesStore';
import { GlobalMenus } from './GlobalMenus';

const history = vi.hoisted(() => ({ push: vi.fn(), listen: () => () => {} }));
vi.mock('react-router', () => ({ browserHistory: history }));
vi.mock('@app/v2/api/support-bundle/support-bundle', () => ({
  pageListYbaSupportBundles: vi.fn().mockResolvedValue({ entities: [], total_count: 0 })
}));

void i18n.use(initReactI18next).init({
  resources: { en },
  lng: 'en',
  interpolation: { escapeValue: false }
});

const renderMenus = (features: Record<string, unknown> = {}) => {
  const onLogout = vi.fn();
  render(
    <QueryClientProvider client={new QueryClient()}>
      <YBThemeProvider theme={yba.ybaTheme}>
        <YBToastProvider>
          <GlobalMenus features={features} onLogout={onLogout} />
          <PlatformLogBundles />
        </YBToastProvider>
      </YBThemeProvider>
    </QueryClientProvider>
  );
  return { onLogout };
};

describe('GlobalMenus', () => {
  beforeEach(() => {
    vi.clearAllMocks();
    closePlatformLogBundles();
  });

  it('opens the pages that moved under Admin from the Admin menu', () => {
    renderMenus();

    fireEvent.click(screen.getByTestId('GlobalMenus-Admin'));
    fireEvent.click(screen.getByText('View platform logs'));
    expect(history.push).toHaveBeenLastCalledWith('/admin/platform-logs');

    fireEvent.click(screen.getByTestId('GlobalMenus-Admin'));
    fireEvent.click(screen.getByText('YugabyteDB Releases'));
    expect(history.push).toHaveBeenLastCalledWith('/admin/releases');

    fireEvent.click(screen.getByTestId('GlobalMenus-Admin'));
    fireEvent.click(screen.getByText('Go to Admin'));
    expect(history.push).toHaveBeenLastCalledWith('/admin');
  });

  it('opens Platform Log Bundles from the Admin menu', async () => {
    renderMenus();

    fireEvent.click(screen.getByTestId('GlobalMenus-Admin'));
    fireEvent.click(screen.getByText('Platform log bundles'));

    expect(await screen.findByText('No platform log bundles yet')).toBeInTheDocument();
  });

  it('leaves out the shortcuts a customer has hidden', () => {
    renderMenus({ main: { logs: 'hidden' } });

    fireEvent.click(screen.getByTestId('GlobalMenus-Admin'));

    expect(screen.queryByText('View platform logs')).not.toBeInTheDocument();
    expect(screen.queryByText('Platform log bundles')).not.toBeInTheDocument();
    expect(screen.getByText('YugabyteDB Releases')).toBeInTheDocument();
  });

  it('has no Admin menu when administration is hidden', () => {
    renderMenus({ menu: { administration: 'hidden' } });

    expect(screen.queryByTestId('GlobalMenus-Admin')).not.toBeInTheDocument();
    expect(screen.getByTestId('GlobalMenus-Profile')).toBeInTheDocument();
  });

  it('logs out from the user menu', () => {
    const { onLogout } = renderMenus();

    fireEvent.click(screen.getByTestId('GlobalMenus-Profile'));
    fireEvent.click(screen.getByText('Logout'));

    expect(onLogout).toHaveBeenCalled();
    expect(history.push).toHaveBeenLastCalledWith('/login');
  });
});
