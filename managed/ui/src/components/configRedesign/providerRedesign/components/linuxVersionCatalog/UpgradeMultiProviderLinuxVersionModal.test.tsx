import { render, screen, waitFor, within } from '@testing-library/react';
import userEvent from '@testing-library/user-event';
import { QueryClient, QueryClientProvider } from 'react-query';
import { Provider } from 'react-redux';
import { createStore } from 'redux';
import { ThemeProvider } from '@material-ui/core';
import { beforeEach, describe, expect, it, vi } from 'vitest';

import { YBToastProvider } from '../../../../../redesign/features-v2/universe/create-universe/helpers/ToastUtils';
import { mainTheme } from '../../../../../redesign/theme/mainTheme';
import { UpgradeMultiProviderLinuxVersionModal } from './UpgradeMultiProviderLinuxVersionModal';
import { upgradeVM } from './VersionCatalogApi';

vi.mock('./VersionCatalogApi', () => ({
  upgradeVM: vi.fn(() => Promise.resolve({ data: { taskUUID: 'task-1' } }))
}));
vi.mock('../../../../../redesign/features/tasks/TaskUtils', () => ({
  useIsTaskNewUIEnabled: () => true,
  useInterceptBackupTaskLinks: () => (node: any) => node
}));

const bundle = (uuid: string, name: string) => ({
  uuid,
  name,
  details: { arch: 'x86_64' },
  metadata: { type: 'CUSTOM' }
});

const providers = [
  {
    uuid: 'aws-1',
    code: 'aws',
    name: 'my-aws',
    imageBundles: [bundle('aws-old', 'Alma 8'), bundle('aws-new', 'Alma 9')]
  },
  {
    uuid: 'gcp-1',
    code: 'gcp',
    name: 'my-gcp',
    imageBundles: [
      bundle('gcp-old', 'Alma 8'),
      bundle('gcp-new', 'Alma 9'),
      bundle('gcp-newer', 'Alma 10')
    ]
  },
  { uuid: 'onp-1', code: 'onprem', name: 'my-onprem', imageBundles: [bundle('onp-old', 'RHEL 8')] }
];

const universeData: any = {
  universeUUID: 'uni-1',
  universeDetails: {
    nodePrefix: 'yb-test',
    clusters: [
      {
        uuid: 'c1',
        userIntent: {
          providerSpecifications: [
            { providerUUID: 'aws-1', imageBundleUUID: 'aws-old' },
            { providerUUID: 'gcp-1', imageBundleUUID: 'gcp-old' },
            { providerUUID: 'onp-1', imageBundleUUID: 'onp-old' }
          ]
        }
      }
    ]
  }
};

const renderModal = () =>
  render(
    <Provider store={createStore(() => ({ cloud: { providers: { data: providers } } }))}>
      <QueryClientProvider client={new QueryClient()}>
        <ThemeProvider theme={mainTheme}>
          <YBToastProvider>
            <UpgradeMultiProviderLinuxVersionModal
              visible
              onHide={vi.fn()}
              universeData={universeData}
            />
          </YBToastProvider>
        </ThemeProvider>
      </QueryClientProvider>
    </Provider>
  );

const pick = async (providerUuid: string, optionName: string) => {
  const card = screen.getByTestId(`provider-${providerUuid}`);
  userEvent.click(within(card).getByRole('button'));
  userEvent.click(await screen.findByRole('option', { name: optionName }));
  await waitFor(() => expect(screen.queryByRole('listbox')).not.toBeInTheDocument());
};

describe('UpgradeMultiProviderLinuxVersionModal', () => {
  beforeEach(() => vi.mocked(upgradeVM).mockClear());

  it('shows a card per provider and keeps the actions disabled until a version is picked', () => {
    renderModal();
    ['aws-1', 'gcp-1', 'onp-1'].forEach((uuid) =>
      expect(screen.getByTestId(`provider-${uuid}`)).toBeInTheDocument()
    );
    expect(
      within(screen.getByTestId('provider-onp-1')).getByText('manualUpgradeRequired')
    ).toBeInTheDocument();
    expect(screen.getByTestId('UpgradeLinuxVersionModal-NextButton')).toBeDisabled();
    expect(
      screen.queryByTestId('UpgradeLinuxVersionModal-SameVersionNote')
    ).not.toBeInTheDocument();
    expect(screen.getByTestId('UpgradeLinuxVersionModal-PrecheckButton')).toBeDisabled();
  });

  it('shows the same-version note only when the picked versions differ', async () => {
    renderModal();
    await pick('aws-1', 'Alma 9');
    await pick('gcp-1', 'Alma 9');
    expect(
      screen.queryByTestId('UpgradeLinuxVersionModal-SameVersionNote')
    ).not.toBeInTheDocument();
    await pick('gcp-1', 'Alma 10');
    expect(screen.getByTestId('UpgradeLinuxVersionModal-SameVersionNote')).toBeInTheDocument();
  });

  it('warns on the first Next with an unselected provider, then sends only the selected one', async () => {
    renderModal();
    await pick('aws-1', 'Alma 9');

    userEvent.click(screen.getByTestId('UpgradeLinuxVersionModal-NextButton'));
    expect(await screen.findByText('noTargetMicrocopy')).toBeInTheDocument();
    expect(screen.getByTestId('UpgradeLinuxVersionModal-SameVersionNote')).toBeInTheDocument();
    expect(screen.getByTestId('UpgradeLinuxVersionModal-NextButton')).toHaveTextContent(
      'continueWithout'
    );

    userEvent.click(screen.getByTestId('UpgradeLinuxVersionModal-NextButton'));
    userEvent.click(await screen.findByTestId('UpgradeLinuxVersionModal-UpgradeButton'));

    await waitFor(() => expect(upgradeVM).toHaveBeenCalledTimes(1));
    expect(vi.mocked(upgradeVM).mock.calls[0][1]).toMatchObject({
      imageBundles: [{ clusterUuid: 'c1', imageBundleUuid: 'aws-new', providerUuid: 'aws-1' }],
      runOnlyPrechecks: false,
      sleepAfterTServerRestartMillis: 180000,
      rollMaxBatchSize: { primaryBatchSize: 1, readReplicaBatchSize: 1 }
    });
  });
});
