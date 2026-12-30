import { act, fireEvent, render, screen, waitFor, within } from '@testing-library/react';
import { QueryClient, QueryClientProvider } from 'react-query';
import { Provider } from 'react-redux';
import { createStore } from 'redux';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import i18n from 'i18next';
import { initReactI18next } from 'react-i18next';
import { YBThemeProvider, yba } from '@yugabyte-ui-library/core';

import { createSupportBundleMock } from '@app/mocks/mock-data/supportBundleMocks';
import { YBToastProvider } from '@app/redesign/features-v2/universe/create-universe/helpers/ToastUtils';
import en from '@app/translations/en.json';
import {
  SupportBundleComponentType,
  SupportBundleStatus
} from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';

import { PlatformLogBundles } from './PlatformLogBundles';
import {
  closePlatformLogBundles,
  openPlatformLogBundles,
  trackPlatformLogBundle
} from './platformLogBundlesStore';

const api = vi.hoisted(() => ({
  createYbaSupportBundle: vi.fn(),
  deleteYbaSupportBundle: vi.fn(),
  estimateYbaSupportBundleSize: vi.fn(),
  getYbaSupportBundle: vi.fn(),
  pageListYbaSupportBundles: vi.fn()
}));
vi.mock('@app/v2/api/support-bundle/support-bundle', () => api);

const history = vi.hoisted(() => ({ push: vi.fn(), listen: vi.fn() }));
vi.mock('react-router', async (importOriginal) => ({
  ...(await importOriginal<object>()),
  browserHistory: history
}));

void i18n.use(initReactI18next).init({
  resources: { en },
  lng: 'en',
  interpolation: { escapeValue: false }
});

const CREATING = 'Creating platform log bundle…';
const READY = 'Platform log bundle ready';
const FAILED = 'Platform log bundle creation failed';
const STATUS_UNAVAILABLE = /Couldn't check on the platform log bundle/;

// Dates are shown in the current user's timezone.
const store = createStore(() => ({ customer: { currentUser: { data: { timezone: 'UTC' } } } }));

const renderApp = () =>
  render(
    <Provider store={store}>
      <QueryClientProvider client={new QueryClient()}>
        <YBThemeProvider theme={yba.ybaTheme}>
          <YBToastProvider>
            <PlatformLogBundles />
          </YBToastProvider>
        </YBThemeProvider>
      </QueryClientProvider>
    </Provider>
  );

const reportStatus = (status: SupportBundleStatus) =>
  api.getYbaSupportBundle.mockResolvedValue(
    createSupportBundleMock('bundle-1', status, {
      components: [SupportBundleComponentType.ApplicationLogs]
    })
  );

const wait = (ms: number) =>
  act(async () => {
    await vi.advanceTimersByTimeAsync(ms);
  });

describe('Platform Log Bundles', () => {
  const openWindow = vi.fn();

  beforeEach(() => {
    vi.clearAllMocks();
    vi.useFakeTimers({ shouldAdvanceTime: true });
    vi.stubGlobal('open', openWindow);
    closePlatformLogBundles();
    sessionStorage.clear();
    history.listen.mockReturnValue(() => {});
    localStorage.setItem('customerId', 'customer-1');
    api.pageListYbaSupportBundles.mockResolvedValue({ entities: [], total_count: 0 });
    api.estimateYbaSupportBundleSize.mockResolvedValue({
      data: { YBA: { ApplicationLogs: 180_000_000 } }
    });
    api.createYbaSupportBundle.mockResolvedValue({
      task_uuid: 'task-1',
      resource_uuid: 'bundle-1'
    });
  });

  afterEach(() => {
    vi.useRealTimers();
    vi.unstubAllGlobals();
  });

  it('creates a bundle, announces it when ready, and downloads it only from the share dialog', async () => {
    reportStatus(SupportBundleStatus.Running);
    renderApp();
    act(openPlatformLogBundles);
    fireEvent.click(await screen.findByTestId('SupportBundlesEmptyState-Create'));
    expect(await screen.findByText(/Estimated size: ~/)).toBeInTheDocument();
    fireEvent.click(screen.getByTestId('CreatePlatformLogBundleModal-Submit'));

    expect(await screen.findByText(CREATING)).toBeInTheDocument();
    expect(api.createYbaSupportBundle.mock.calls[0][0].components).toEqual(['YBAComponent']);

    reportStatus(SupportBundleStatus.Success);
    await wait(10_000);
    expect(await screen.findByText(READY)).toBeInTheDocument();
    expect(openWindow).not.toHaveBeenCalled();

    fireEvent.click(screen.getByTestId('PlatformLogBundleToast-Share'));
    fireEvent.click(await screen.findByTestId('ShareBundleModal-Submit'));

    expect(openWindow).toHaveBeenCalledTimes(1);
    expect(openWindow.mock.calls[0][0]).toContain(
      '/customers/customer-1/support-bundles/yba/bundle-1/download'
    );
    expect(screen.queryByText(READY)).not.toBeInTheDocument();
  });

  it('links a failed bundle to its task', async () => {
    trackPlatformLogBundle('bundle-1', 'task-1');
    reportStatus(SupportBundleStatus.Failed);
    renderApp();

    expect(await screen.findByText(FAILED)).toBeInTheDocument();
    fireEvent.click(screen.getByTestId('PlatformLogBundleToast-ViewDetails'));

    expect(history.push).toHaveBeenCalledWith('/tasks/task-1');
    expect(screen.queryByText(FAILED)).not.toBeInTheDocument();
  });

  it('still announces the result after the progress toast is dismissed', async () => {
    trackPlatformLogBundle('bundle-1', 'task-1');
    reportStatus(SupportBundleStatus.Running);
    renderApp();
    await screen.findByText(CREATING);
    fireEvent.click(screen.getByTestId('PlatformLogBundleToast-Dismiss'));
    await waitFor(() => expect(screen.queryByText(CREATING)).not.toBeInTheDocument());

    reportStatus(SupportBundleStatus.Success);
    await wait(10_000);

    expect(await screen.findByText(READY)).toBeInTheDocument();
  });

  it('recovers when YBA is unreachable for a while', async () => {
    trackPlatformLogBundle('bundle-1', 'task-1');
    api.getYbaSupportBundle.mockRejectedValue(new Error('Network Error'));
    renderApp();

    await wait(120_000);
    expect(screen.getByText(CREATING)).toBeInTheDocument();
    expect(screen.queryByText(STATUS_UNAVAILABLE)).not.toBeInTheDocument();

    reportStatus(SupportBundleStatus.Success);
    await wait(10_000);
    expect(await screen.findByText(READY)).toBeInTheDocument();
  });

  it('gives up with an error when YBA stays unreachable', async () => {
    trackPlatformLogBundle('bundle-1', 'task-1');
    api.getYbaSupportBundle.mockRejectedValue(new Error('Network Error'));
    renderApp();

    // The error dismisses itself, so stop right after the last check.
    await wait(170_000);

    expect(await screen.findByText(STATUS_UNAVAILABLE)).toBeInTheDocument();
    expect(screen.queryByText(CREATING)).not.toBeInTheDocument();
  });

  it('reports a bundle as failed when a YBA restart removed it', async () => {
    trackPlatformLogBundle('bundle-1', 'task-1');
    api.getYbaSupportBundle.mockRejectedValue({ response: { status: 404 } });
    renderApp();

    expect(await screen.findByText(FAILED)).toBeInTheDocument();
    fireEvent.click(screen.getByTestId('PlatformLogBundleToast-ViewDetails'));
    expect(history.push).toHaveBeenCalledWith('/tasks/task-1');
  });

  it('drops a ready bundle that someone else deleted', async () => {
    trackPlatformLogBundle('bundle-1', 'task-1');
    reportStatus(SupportBundleStatus.Success);
    renderApp();
    await screen.findByText(READY);

    api.getYbaSupportBundle.mockRejectedValue({ response: { status: 404 } });
    // Coming back to the tab checks the bundle again.
    fireEvent.focus(window);

    await waitFor(() => expect(screen.queryByText(READY)).not.toBeInTheDocument());
    expect(screen.queryByText(FAILED)).not.toBeInTheDocument();
  });

  it("doesn't report a bundle the user deleted", async () => {
    const failed = createSupportBundleMock('bundle-1', SupportBundleStatus.Failed);
    api.pageListYbaSupportBundles.mockResolvedValue({ entities: [failed], total_count: 1 });
    api.deleteYbaSupportBundle.mockResolvedValue(undefined);
    reportStatus(SupportBundleStatus.Running);
    trackPlatformLogBundle('bundle-1', 'task-1');
    renderApp();
    act(openPlatformLogBundles);
    fireEvent.click(await screen.findByTestId('SupportBundleRow-Delete-bundle-1'));
    api.getYbaSupportBundle.mockRejectedValue({ response: { status: 404 } });
    fireEvent.click(await screen.findByTestId('DeleteSupportBundleModal-Submit'));
    await waitFor(() => expect(api.deleteYbaSupportBundle).toHaveBeenCalled());

    await wait(10_000);
    act(closePlatformLogBundles);

    expect(screen.queryByTestId('PlatformLogBundleToast')).not.toBeInTheDocument();
  });

  it('shows a toast for each bundle', async () => {
    trackPlatformLogBundle('bundle-1', 'task-1');
    trackPlatformLogBundle('bundle-2', 'task-2');
    api.getYbaSupportBundle.mockImplementation((bundleUuid: string) =>
      Promise.resolve(
        createSupportBundleMock(
          bundleUuid,
          bundleUuid === 'bundle-1' ? SupportBundleStatus.Failed : SupportBundleStatus.Running
        )
      )
    );
    renderApp();

    const failedToast = (await screen.findByText(FAILED)).closest('[role]') as HTMLElement;
    expect(screen.getByText(CREATING)).toBeInTheDocument();

    fireEvent.click(within(failedToast).getByTestId('PlatformLogBundleToast-Dismiss'));

    expect(screen.queryByText(FAILED)).not.toBeInTheDocument();
    expect(screen.getByText(CREATING)).toBeInTheDocument();
  });

  it.each([
    [SupportBundleStatus.Running, CREATING],
    [SupportBundleStatus.Success, READY],
    [SupportBundleStatus.Failed, FAILED]
  ])('keeps the toast of a %s bundle while the list opens and closes', async (status, title) => {
    trackPlatformLogBundle('bundle-1', 'task-1');
    reportStatus(status);
    renderApp();
    await screen.findByText(title);

    act(openPlatformLogBundles);
    await wait(10_000);
    expect(screen.getByText(title)).toBeInTheDocument();
    act(closePlatformLogBundles);

    expect(screen.getByText(title)).toBeInTheDocument();
  });

  it('drops the toast of a bundle shared from the list', async () => {
    const ready = createSupportBundleMock('bundle-1', SupportBundleStatus.Success);
    api.pageListYbaSupportBundles.mockResolvedValue({ entities: [ready], total_count: 1 });
    trackPlatformLogBundle('bundle-1', 'task-1');
    reportStatus(SupportBundleStatus.Success);
    renderApp();
    await screen.findByText(READY);

    act(openPlatformLogBundles);
    fireEvent.click(await screen.findByTestId('SupportBundleRow-Share-bundle-1'));

    expect(screen.queryByText(READY)).not.toBeInTheDocument();
  });

  it("doesn't list redaction, which platform logs don't get", async () => {
    api.pageListYbaSupportBundles.mockResolvedValue({
      entities: [createSupportBundleMock('bundle-1', SupportBundleStatus.Success)],
      total_count: 1
    });
    renderApp();
    act(openPlatformLogBundles);

    expect(await screen.findByTestId('SupportBundleRow-bundle-1')).toBeInTheDocument();
    expect(screen.queryByText('Redaction')).not.toBeInTheDocument();
  });

  it('closes the list when the user goes to another page', async () => {
    renderApp();
    act(openPlatformLogBundles);
    await screen.findByText('No platform log bundles yet');

    act(() => history.listen.mock.calls[0][0]({ pathname: '/universes' }));

    await waitFor(() =>
      expect(screen.queryByText('No platform log bundles yet')).not.toBeInTheDocument()
    );
  });
});
