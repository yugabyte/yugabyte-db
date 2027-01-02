import { createRef, forwardRef, useImperativeHandle } from 'react';
import { render, screen, waitFor, act } from '@testing-library/react';
import { QueryClient, QueryClientProvider } from 'react-query';
import { ThemeProvider } from '@material-ui/core';
import { YBThemeProvider, yba } from '@yugabyte-ui-library/core';
import { describe, expect, it, vi } from 'vitest';
import { mainTheme } from '@app/redesign/theme/mainTheme';
import { AddRRContext, StepsRef } from '../../AddReadReplicaContext';
import { RRMultiProviderInstanceSettings } from './RRMultiProviderInstanceSettings';

vi.mock('react-i18next', () => ({
  useTranslation: () => ({ t: (key: string) => key }),
  Trans: ({ i18nKey }: { i18nKey?: string }) => i18nKey ?? null
}));
vi.mock('@app/redesign/features/universe/universe-form/utils/api', async (importOriginal) => {
  const actual = await importOriginal<any>();
  return {
    ...actual,
    api: {
      ...actual.api,
      getProvidersList: () =>
        Promise.resolve([
          { uuid: 'aws-p', code: 'aws', name: 'aws-1' },
          { uuid: 'azu-p', code: 'azu', name: 'azure-1' }
        ])
    }
  };
});
vi.mock('../../ReadReplicaBreadCrumbs', () => ({ RRBreadCrumbs: () => null }));
// The create-universe pieces are covered by their own tests; stub them to drive this step.
vi.mock('../../../../create-universe/steps/hardware-settings/InstanceSettings', () => ({
  InstanceSettingsForm: forwardRef((props: any, ref) => {
    useImperativeHandle(ref, () => ({
      onNext: () => props.onValidated({ ...props.formDefaults, instanceType: 'submitted' }),
      onPrev: () => {},
      getValues: () => ({ ...props.formDefaults, instanceType: 'typed' })
    }));
    return (
      <div
        data-testid="instance-form"
        data-provider={props.providerOverride?.uuid}
        data-lock-arch={String(!!props.lockArch)}
        data-hide-spot={String(!!props.hideSpotInstance)}
      />
    );
  })
}));
vi.mock('../../../../create-universe/steps/hardware-settings/ConfigureInstancesModal', () => ({
  ConfigureInstancesModal: () => null
}));
vi.mock('../../../../create-universe/steps/hardware-settings/ProviderInstanceSummaryCard', () => ({
  ProviderInstanceSummaryCard: ({ provider, settings }: any) => (
    <div data-testid={`summary-${provider.uuid}`}>{settings.instanceType}</div>
  )
}));

const storage = { volume_size: 100, num_volumes: 1 };
const primary = {
  uuid: 'p',
  cluster_type: 'PRIMARY',
  node_spec: { dedicated_nodes: false },
  provider_specs: [
    {
      provider: 'aws-p',
      nodes_specs: { tserver_specification: { instance_type: 'c5.large', storage_spec: storage } }
    },
    { provider: 'azu-p' }
  ],
  placement_spec: {
    cloud_list: [
      { uuid: 'aws-p', code: 'aws', region_list: [{ uuid: 'use1' }] },
      { uuid: 'azu-p', code: 'azu', region_list: [] }
    ]
  }
};
const readReplica = {
  uuid: 'rr',
  cluster_type: 'ASYNC',
  node_spec: { dedicated_nodes: false },
  provider_specs: [
    {
      provider: 'aws-p',
      nodes_specs: { tserver_specification: { instance_type: 'm5.large', storage_spec: storage } }
    }
  ],
  placement_spec: {
    cloud_list: [{ uuid: 'aws-p', code: 'aws', region_list: [{ uuid: 'use1' }] }]
  }
};
const providers = [
  { uuid: 'aws-p', code: 'aws', name: 'aws-1', nodeCount: 3, inUse: true },
  { uuid: 'azu-p', code: 'azu', name: 'azure-1', nodeCount: 0, inUse: false }
];
const regions = [
  { uuid: 'use1', code: 'us-east-1', name: 'a', providerUuid: 'aws-p', zones: [] },
  { uuid: 'wus2', code: 'westus2', name: 'b', providerUuid: 'azu-p', zones: [] }
] as any;

function renderEditStep() {
  const methods = {
    moveToNextPage: vi.fn(),
    moveToPreviousPage: vi.fn(),
    saveInstanceByProvider: vi.fn(),
    setActiveStep: vi.fn()
  };
  const state = {
    activeStep: 2,
    universeUuid: 'u',
    isEditPlacementOnly: true,
    universeData: { spec: { clusters: [primary, readReplica] }, info: { arch: 'x86_64' } },
    regionsAndAZ: {
      regions: [
        { regionUuid: 'use1', providerUuid: 'aws-p', zones: [{ zoneUuid: 'a', nodeCount: 1 }] },
        { regionUuid: 'wus2', providerUuid: 'azu-p', zones: [{ zoneUuid: 'b', nodeCount: 2 }] }
      ]
    }
  };
  const onApply = vi.fn();
  const ref = createRef<StepsRef>();
  render(
    <ThemeProvider theme={mainTheme}>
      <YBThemeProvider theme={yba.ybaTheme}>
        <QueryClientProvider client={new QueryClient()}>
          <AddRRContext.Provider value={[state, methods] as any}>
            <RRMultiProviderInstanceSettings
              ref={ref}
              placedProviderUuids={['azu-p']}
              providers={providers}
              regions={regions}
              edit={{ existingReadReplica: readReplica as any, onApply }}
            />
          </AddRRContext.Provider>
        </QueryClientProvider>
      </YBThemeProvider>
    </ThemeProvider>
  );
  return { ref, methods, onApply };
}

describe('RRMultiProviderInstanceSettings, editing into a new cloud', () => {
  it('configures only the new cloud inline, and applies the edit on Next', async () => {
    const { ref, methods, onApply } = renderEditStep();
    const form = await screen.findByTestId('instance-form');
    expect(form).toHaveAttribute('data-provider', 'azu-p');
    expect(form).toHaveAttribute('data-lock-arch', 'true');
    expect(form).toHaveAttribute('data-hide-spot', 'true');
    // The primary has no Azure settings to copy.
    expect(screen.getByTestId('rr-same-as-primary-azu-p').querySelector('input')).toBeDisabled();

    await act(async () => {
      await ref.current!.onNext();
    });
    expect(onApply).toHaveBeenCalledWith({
      'azu-p': {
        inheritPrimaryInstance: false,
        settings: expect.objectContaining({ instanceType: 'submitted' })
      }
    });
    expect(methods.moveToNextPage).not.toHaveBeenCalled();
  });

  it("shows the read replica's current hardware beside the form", async () => {
    renderEditStep();
    expect(await screen.findByTestId('summary-aws-p')).toHaveTextContent('m5.large');
  });

  it('keeps what was typed when going Back', async () => {
    const { ref, methods } = renderEditStep();
    await screen.findByTestId('instance-form');
    act(() => ref.current!.onPrev());
    await waitFor(() =>
      expect(methods.saveInstanceByProvider).toHaveBeenLastCalledWith({
        'azu-p': {
          inheritPrimaryInstance: false,
          settings: expect.objectContaining({ instanceType: 'typed' })
        }
      })
    );
    expect(methods.moveToPreviousPage).toHaveBeenCalled();
  });
});
