import React from 'react';
import { fireEvent, render, screen, waitFor } from '@testing-library/react';
import { QueryClient, QueryClientProvider } from 'react-query';
import { ThemeProvider } from '@material-ui/core';
import { Provider } from 'react-redux';
import { createStore } from 'redux';
import { beforeEach, describe, expect, it, vi } from 'vitest';
import { mainTheme } from '@app/redesign/theme/mainTheme';
import { EditUniverseContext, EditUniverseTabs } from '../EditUniverseContext';
import { EditHardwareConfirmModal } from './EditHardwareConfirmModal';
import {
  ClusterSpecClusterType,
  ResizeUpdateOption,
  type Universe
} from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import type { InstanceSettingProps } from '../../create-universe/steps/hardware-settings/dtos';
import type { ReviewHardwareConfirmPayload } from './ReviewHardwareChangesModal';
import {
  FIXTURE_ASYNC_CLUSTER_UUID,
  FIXTURE_PRIMARY_CLUSTER_UUID,
  makeGeoK8sUniverse,
  makeK8sUniverse,
  makeK8sUniverseWithReadReplica,
  makeNonGeoUniverse,
  makeNonGeoUniverseWithDedicatedNodeDetails,
  makeNonGeoUniverseWithReadReplicaPlacementSpec,
  makeProviderRegions,
  makeSingleGeoPartitionUniverse
} from '../__fixtures__/editUniverseFixtures';

const mockState = vi.hoisted(() => ({
  editMutate: vi.fn(),
  resizeMutate: vi.fn(),
  checkMutate: vi.fn(),
  checkFails: false,
  restrictions: undefined as string[] | undefined,
  toastError: vi.fn(),
  settings: {} as InstanceSettingProps,
  strategy: 'rolling' as 'rolling' | 'migrate',
  resizeOptions: [
    'SMART_RESIZE',
    'FULL_MOVE'
  ] as Array<'FULL_MOVE' | 'SMART_RESIZE' | 'SMART_RESIZE_NON_RESTART'>
}));

vi.mock('react-i18next', () => ({
  useTranslation: () => ({
    t: (key: string, opts?: Record<string, string>) =>
      opts?.keyPrefix ? `${opts.keyPrefix}.${key}` : key,
    i18n: { changeLanguage: () => new Promise(() => {}) }
  }),
  Trans: ({ children }: { children?: React.ReactNode }) => children ?? null
}));

vi.mock('@yugabyte-ui-library/core', async (importOriginal) => {
  const actual = await importOriginal<typeof import('@yugabyte-ui-library/core')>();
  return {
    ...actual,
    YBCheckbox: ({ checked, label, onChange }: any) => (
      <label>
        <input
          type="checkbox"
          checked={checked}
          onChange={(event) => onChange?.(event, event.target.checked)}
        />
        {label}
      </label>
    ),
    yba: {
      ...actual.yba,
      YBModal: ({ open, children, onSubmit, submitLabel }: any) =>
        open ? (
          <div>
            {children}
            <button onClick={onSubmit}>{submitLabel}</button>
          </div>
        ) : null
    }
  };
});

vi.mock('../../../../../v2/api/universe/universe', () => ({
  useEditUniverse: () => ({
    mutate: mockState.editMutate,
    isLoading: false
  }),
  useResizeNodes: () => ({
    mutate: mockState.resizeMutate,
    isLoading: false
  }),
  useCheckResizeOptions: () => ({
    mutate: (
      vars: unknown,
      opts?: {
        onSuccess?: (data: {
          options: typeof mockState.resizeOptions;
          resize_restrictions?: string[];
        }) => void;
        onError?: (error: unknown) => void;
      }
    ) => {
      mockState.checkMutate(vars);
      if (mockState.checkFails) {
        opts?.onError?.(new Error('boom'));
        return;
      }
      opts?.onSuccess?.({
        options: mockState.resizeOptions,
        resize_restrictions: mockState.restrictions
      });
    },
    isLoading: false
  })
}));

vi.mock('../../../../features/universe/universe-form/utils/api', () => ({
  QUERY_KEY: { getInstanceTypes: 'getInstanceTypes' },
  api: {
    getInstanceTypes: vi.fn().mockResolvedValue([])
  }
}));

vi.mock('../hooks/useEditUniverseTaskHandler', () => ({
  useEditUniverseTaskHandler: () => vi.fn()
}));

vi.mock('../../create-universe/helpers/ToastUtils', () => ({
  useYBToast: () => ({
    info: vi.fn(),
    success: vi.fn(),
    error: mockState.toastError,
    warn: vi.fn(),
    inProgress: vi.fn()
  })
}));

vi.mock('./ReviewHardwareChangesModal', async (importOriginal) => {
  const actual = await importOriginal<typeof import('./ReviewHardwareChangesModal')>();
  return {
    ...actual,
    ReviewHardwareChangesModal: ({
      visible,
      optionsCheckFailed,
      onConfirm
    }: {
      visible: boolean;
      optionsCheckFailed?: boolean;
      onConfirm: (payload: ReviewHardwareConfirmPayload) => void;
    }) =>
      visible ? (
        <button
          data-testid="confirm-review"
          data-options-check-failed={String(!!optionsCheckFailed)}
          onClick={() =>
            onConfirm({ delaySeconds: 1, strategy: mockState.strategy })
          }
        >
          confirm
        </button>
      ) : null
  };
});

vi.mock('../../create-universe/steps', async () => {
  const ReactActual = await vi.importActual<typeof import('react')>('react');
  const { CreateUniverseContext } = await vi.importActual<
    typeof import('../../create-universe/CreateUniverseContext')
  >('../../create-universe/CreateUniverseContext');

  return {
    InstanceSettings: ReactActual.forwardRef((props: any, ref) => {
      const [, methods] = ReactActual.useContext(CreateUniverseContext) as any;
      ReactActual.useImperativeHandle(ref, () => ({
        onNext: () => {
          methods.saveInstanceSettings(mockState.settings);
          methods.moveToNextPage();
        },
        onPrev: vi.fn()
      }));
      return ReactActual.createElement(
        'div',
        { 'data-testid': 'mock-instance-settings' },
        ReactActual.createElement('div', { 'data-testid': 'tserver-note' }, props.volumeInfoNote),
        ReactActual.createElement('div', { 'data-testid': 'master-note' }, props.masterVolumeInfoNote)
      );
    })
  };
});

const noopStore = createStore(() => ({
  customer: { currentCustomer: { data: { uuid: 'customer-uuid' } } }
}));

const vmSettings = (overrides: Partial<InstanceSettingProps> = {}) =>
  ({
    arch: 'x86_64',
    imageBundleUUID: null,
    useSpotInstance: false,
    instanceType: 'c5.2xlarge',
    masterInstanceType: 'c5.2xlarge',
    keepMasterTserverSame: false,
    deviceInfo: {
      volumeSize: 100,
      numVolumes: 1,
      diskIops: 3000,
      throughput: 125,
      storageClass: 'standard',
      storageType: 'GP3'
    },
    masterDeviceInfo: {
      volumeSize: 100,
      numVolumes: 1,
      diskIops: 3000,
      throughput: 125,
      storageClass: 'standard',
      storageType: 'GP3'
    },
    ...overrides
  } as InstanceSettingProps);

const k8sSettings = (overrides: Partial<InstanceSettingProps> = {}) =>
  ({
    arch: 'x86_64',
    imageBundleUUID: null,
    useSpotInstance: false,
    instanceType: null,
    masterInstanceType: null,
    keepMasterTserverSame: false,
    deviceInfo: {
      volumeSize: 100,
      numVolumes: 1,
      diskIops: null,
      throughput: null,
      storageClass: 'standard',
      storageType: null
    },
    masterDeviceInfo: {
      volumeSize: 100,
      numVolumes: 1,
      diskIops: null,
      throughput: null,
      storageClass: 'standard',
      storageType: null
    },
    tserverK8SNodeResourceSpec: { cpuCoreCount: 3, memoryGib: 5 },
    masterK8SNodeResourceSpec: { cpuCoreCount: 2, memoryGib: 3 },
    ...overrides
  } as InstanceSettingProps);

function renderModal(
  universeData: Universe,
  props: Partial<React.ComponentProps<typeof EditHardwareConfirmModal>> = {}
) {
  const queryClient = new QueryClient({
    defaultOptions: { queries: { retry: false }, mutations: { retry: false } }
  });
  return render(
    <ThemeProvider theme={mainTheme}>
      <Provider store={noopStore}>
        <QueryClientProvider client={queryClient}>
          <EditUniverseContext.Provider
            value={{
              activeTab: EditUniverseTabs.HARDWARE,
              universeData,
              providerRegions: makeProviderRegions()
            }}
          >
            <EditHardwareConfirmModal
              visible
              mode="cluster"
              onSubmit={vi.fn()}
              onHide={vi.fn()}
              {...props}
            />
          </EditUniverseContext.Provider>
        </QueryClientProvider>
      </Provider>
    </ThemeProvider>
  );
}

async function submitAndConfirm() {
  fireEvent.click(screen.getByText('submitLabel'));
  await waitFor(() => expect(screen.getByTestId('confirm-review')).toBeInTheDocument());
  fireEvent.click(screen.getByTestId('confirm-review'));
}

const getFirstEditPayload = () => mockState.editMutate.mock.calls[0][0].data.clusters[0];
const getFirstResizePayload = () => mockState.resizeMutate.mock.calls[0][0].data.clusters[0];

describe('EditHardwareConfirmModal payloads', () => {
  beforeEach(() => {
    mockState.editMutate.mockReset();
    mockState.resizeMutate.mockReset();
    mockState.checkMutate.mockReset();
    mockState.checkFails = false;
    mockState.restrictions = undefined;
    mockState.toastError.mockReset();
    mockState.settings = vmSettings();
    mockState.strategy = 'rolling';
    mockState.resizeOptions = [ResizeUpdateOption.SMART_RESIZE, ResizeUpdateOption.FULL_MOVE];
  });

  it('uses resize-nodes for VM non-dedicated instance/storage edits without placement fields', async () => {
    renderModal(makeNonGeoUniverse());
    await submitAndConfirm();

    const payload = getFirstResizePayload();
    expect(payload.uuid).toBe(FIXTURE_PRIMARY_CLUSTER_UUID);
    expect(payload.node_spec.instance_type).toBe('c5.2xlarge');
    expect(payload).not.toHaveProperty('placement_spec');
    expect(payload).not.toHaveProperty('partitions_spec');
    expect(mockState.editMutate).not.toHaveBeenCalled();
  });

  it('uses edit-universe for VM non-dedicated volume-count edits', async () => {
    mockState.settings = vmSettings({
      deviceInfo: { ...vmSettings().deviceInfo!, numVolumes: 2 }
    });
    mockState.resizeOptions = [ResizeUpdateOption.FULL_MOVE];
    mockState.strategy = 'migrate';

    renderModal(makeNonGeoUniverse());
    await submitAndConfirm();

    const payload = getFirstEditPayload();
    expect(payload.node_spec.storage_spec.num_volumes).toBe(2);
    expect(payload).not.toHaveProperty('placement_spec');
    expect(payload).not.toHaveProperty('partitions_spec');
    expect(mockState.resizeMutate).not.toHaveBeenCalled();
  });

  it('uses edit-universe for VM non-dedicated storage-type (EBS) edits', async () => {
    mockState.settings = vmSettings({
      instanceType: 'c5.xlarge',
      deviceInfo: {
        ...vmSettings().deviceInfo!,
        storageType: 'IO1',
        diskIops: 3000,
        throughput: 125
      }
    });
    mockState.resizeOptions = [ResizeUpdateOption.FULL_MOVE];
    mockState.strategy = 'migrate';

    renderModal(makeNonGeoUniverse());
    await submitAndConfirm();

    const payload = getFirstEditPayload();
    expect(payload.node_spec.storage_spec.storage_type).toBe('IO1');
    expect(payload.node_spec.storage_spec.volume_size).toBe(100);
    expect(payload.node_spec.storage_spec.num_volumes).toBe(1);
    expect(mockState.resizeMutate).not.toHaveBeenCalled();
  });

  it('omits cleared IOPS/throughput from edit-universe when storage type no longer supports them', async () => {
    // Universe currently GP3 with IOPS/throughput; form cleared them on switch to GP2.
    mockState.settings = vmSettings({
      instanceType: 'c5.xlarge',
      deviceInfo: {
        ...vmSettings().deviceInfo!,
        storageType: 'GP2',
        diskIops: null,
        throughput: null
      }
    });
    mockState.resizeOptions = [ResizeUpdateOption.FULL_MOVE];
    mockState.strategy = 'migrate';

    renderModal(makeNonGeoUniverse());
    await submitAndConfirm();

    const storageSpec = getFirstEditPayload().node_spec.storage_spec;
    expect(storageSpec.storage_type).toBe('GP2');
    expect(storageSpec).not.toHaveProperty('disk_iops');
    expect(storageSpec).not.toHaveProperty('throughput');
    expect(mockState.resizeMutate).not.toHaveBeenCalled();
  });

  it('omits IOPS/throughput from dedicated master when keepMasterTserverSame and tserver switched to GP2', async () => {
    // masterDeviceInfo still holds stale GP3 metrics; keep-same must use cleared tserver deviceInfo.
    mockState.settings = vmSettings({
      instanceType: 'c5.xlarge',
      keepMasterTserverSame: true,
      deviceInfo: {
        ...vmSettings().deviceInfo!,
        storageType: 'GP2',
        diskIops: null,
        throughput: null
      },
      masterDeviceInfo: {
        ...vmSettings().masterDeviceInfo!,
        storageType: 'GP3',
        diskIops: 3000,
        throughput: 125
      }
    });
    mockState.resizeOptions = [ResizeUpdateOption.FULL_MOVE];
    mockState.strategy = 'migrate';

    renderModal(makeNonGeoUniverseWithDedicatedNodeDetails(), { mode: 'master' });
    await submitAndConfirm();

    const nodeSpec = getFirstEditPayload().node_spec;
    expect(nodeSpec.master.storage_spec.storage_type).toBe('GP2');
    expect(nodeSpec.master.storage_spec).not.toHaveProperty('disk_iops');
    expect(nodeSpec.master.storage_spec).not.toHaveProperty('throughput');
  });

  it('omits stale throughput on IO1 even when form left the old GP3 number', async () => {
    mockState.settings = vmSettings({
      instanceType: 'c5.xlarge',
      deviceInfo: {
        ...vmSettings().deviceInfo!,
        storageType: 'IO1',
        diskIops: 1000,
        throughput: 125
      }
    });
    mockState.resizeOptions = [ResizeUpdateOption.FULL_MOVE];
    mockState.strategy = 'migrate';

    renderModal(makeNonGeoUniverse());
    await submitAndConfirm();

    const storageSpec = getFirstEditPayload().node_spec.storage_spec;
    expect(storageSpec.storage_type).toBe('IO1');
    expect(storageSpec.disk_iops).toBe(1000);
    expect(storageSpec).not.toHaveProperty('throughput');
  });

  it('routes migrate strategy to edit-universe when both options are available', async () => {
    mockState.strategy = 'migrate';
    renderModal(makeNonGeoUniverse());
    await submitAndConfirm();

    expect(mockState.editMutate).toHaveBeenCalled();
    expect(mockState.resizeMutate).not.toHaveBeenCalled();
  });

  it('rejects rolling strategy when only FULL_MOVE is available', async () => {
    mockState.resizeOptions = [ResizeUpdateOption.FULL_MOVE];
    mockState.strategy = 'rolling';
    renderModal(makeNonGeoUniverse());
    await submitAndConfirm();

    expect(mockState.resizeMutate).not.toHaveBeenCalled();
    expect(mockState.editMutate).not.toHaveBeenCalled();
    expect(mockState.toastError).toHaveBeenCalled();
  });

  it('uses resize-nodes for SMART_RESIZE_NON_RESTART rolling strategy', async () => {
    mockState.resizeOptions = [
      ResizeUpdateOption.SMART_RESIZE_NON_RESTART,
      ResizeUpdateOption.FULL_MOVE
    ];
    mockState.strategy = 'rolling';
    renderModal(makeNonGeoUniverse());
    await submitAndConfirm();

    expect(mockState.resizeMutate).toHaveBeenCalled();
    expect(mockState.editMutate).not.toHaveBeenCalled();
  });

  it('falls back to edit-universe when check-resize returns empty options', async () => {
    mockState.resizeOptions = [];
    mockState.strategy = 'migrate';
    renderModal(makeNonGeoUniverse());
    await submitAndConfirm();

    expect(mockState.editMutate).toHaveBeenCalled();
    expect(mockState.resizeMutate).not.toHaveBeenCalled();
  });

  it('calls checkResizeOptions with cluster_uuid and edit node_spec for VM edits', async () => {
    renderModal(makeNonGeoUniverse());
    fireEvent.click(screen.getByText('submitLabel'));
    await waitFor(() => expect(mockState.checkMutate).toHaveBeenCalled());

    const args = mockState.checkMutate.mock.calls.at(-1)![0];
    expect(args.uniUUID).toBeTruthy();
    expect(args.data.cluster_uuid).toBe(FIXTURE_PRIMARY_CLUSTER_UUID);
    expect(args.data.node_spec.instance_type).toBe('c5.2xlarge');
    expect(args.data.node_spec.storage_spec).toBeTruthy();
  });

  const COOLDOWN_RESTRICTION =
    'Resize cooldown in aws (6 hours) is still active, retry in 30 minute(s)';

  const withProviderCode = (code: string): Universe => {
    const u = makeNonGeoUniverse() as any;
    u.spec.clusters[0].placement_spec.cloud_list[0].code = code;
    return u as Universe;
  };

  it('probes the volume cool-down on open with a +1 GB change', async () => {
    renderModal(makeNonGeoUniverse());
    await waitFor(() => expect(mockState.checkMutate).toHaveBeenCalled());
    const current = makeNonGeoUniverse().spec?.clusters?.[0]?.node_spec?.storage_spec?.volume_size;
    const probe = mockState.checkMutate.mock.calls[0][0];
    expect(probe.data.node_spec.storage_spec.volume_size).toBe((current ?? 0) + 1);
  });

  it.each(['gcp'])('probes the cool-down for %s too', async (code) => {
    renderModal(withProviderCode(code));
    await waitFor(() => expect(mockState.checkMutate).toHaveBeenCalled());
  });

  it.each(['azu', 'onprem'])('does not probe the cool-down for %s', async (code) => {
    renderModal(withProviderCode(code));
    await new Promise((resolve) => setTimeout(resolve, 0));
    expect(mockState.checkMutate).not.toHaveBeenCalled();
  });

  it('does not probe the cool-down when the review step is skipped', async () => {
    renderModal(makeNonGeoUniverseWithDedicatedNodeDetails(), {
      mode: 'master',
      skipHardwareReviewStep: true
    });
    await new Promise((resolve) => setTimeout(resolve, 0));
    expect(mockState.checkMutate).not.toHaveBeenCalled();
  });

  it('shows the cool-down warning under the T-Server volume row', async () => {
    mockState.restrictions = [COOLDOWN_RESTRICTION];
    renderModal(makeNonGeoUniverse());
    await waitFor(() =>
      expect(screen.getByTestId('tserver-note')).toHaveTextContent('volumeCooldownWarning')
    );
    expect(screen.getByTestId('master-note')).toBeEmptyDOMElement();
  });

  it('probes and warns on the Master volume in dedicated master mode', async () => {
    mockState.restrictions = [COOLDOWN_RESTRICTION];
    renderModal(makeNonGeoUniverseWithDedicatedNodeDetails(), { mode: 'master' });
    await waitFor(() =>
      expect(screen.getByTestId('master-note')).toHaveTextContent('volumeCooldownWarning')
    );
    expect(screen.getByTestId('tserver-note')).toBeEmptyDOMElement();
    const probe = mockState.checkMutate.mock.calls[0][0];
    expect(probe.data.node_spec.master.storage_spec.volume_size).toBe(101);
    // The T-Server disk is unchanged, so the server skips its nodes' cool-down.
    expect(probe.data.node_spec.tserver.storage_spec.volume_size).toBe(100);
  });

  it('offers no update method when check-resize-options fails', async () => {
    mockState.checkFails = true;
    mockState.strategy = 'migrate';
    renderModal(makeNonGeoUniverse());
    fireEvent.click(screen.getByText('submitLabel'));
    await waitFor(() => expect(screen.getByTestId('confirm-review')).toBeInTheDocument());
    expect(screen.getByTestId('confirm-review')).toHaveAttribute(
      'data-options-check-failed',
      'true'
    );
    fireEvent.click(screen.getByTestId('confirm-review'));
    expect(mockState.editMutate).not.toHaveBeenCalled();
    expect(mockState.resizeMutate).not.toHaveBeenCalled();
  });

  it('keeps geo-partitioned VM hardware edits cluster-level only', async () => {
    renderModal(makeSingleGeoPartitionUniverse());
    await submitAndConfirm();

    const payload = getFirstResizePayload();
    expect(payload.uuid).toBe(FIXTURE_PRIMARY_CLUSTER_UUID);
    expect(payload).not.toHaveProperty('placement_spec');
    expect(payload).not.toHaveProperty('partitions_spec');
  });

  it('emits only tserver changes for dedicated VM tserver mode', async () => {
    renderModal(makeNonGeoUniverseWithDedicatedNodeDetails(), { mode: 'tserver' });
    await submitAndConfirm();

    const payload = getFirstResizePayload();
    expect(payload.node_spec.tserver.instance_type).toBe('c5.2xlarge');
    expect(payload.node_spec).not.toHaveProperty('master');
    expect(mockState.checkMutate).toHaveBeenCalled();
    expect(mockState.checkMutate.mock.calls.at(-1)![0].data.node_spec.tserver).toBeTruthy();
  });

  it('emits only master changes for dedicated VM master mode', async () => {
    mockState.settings = vmSettings({
      instanceType: 'c5.xlarge',
      masterInstanceType: 'c5.4xlarge'
    });

    renderModal(makeNonGeoUniverseWithDedicatedNodeDetails(), { mode: 'master' });
    await submitAndConfirm();

    const payload = getFirstResizePayload();
    expect(payload.node_spec.master.instance_type).toBe('c5.4xlarge');
    expect(payload.node_spec).not.toHaveProperty('tserver');
  });

  it('targets the ASYNC cluster and edit-universe for VM read replica hardware edits', async () => {
    mockState.resizeOptions = [ResizeUpdateOption.FULL_MOVE];
    mockState.strategy = 'migrate';
    renderModal(makeNonGeoUniverseWithReadReplicaPlacementSpec(), {
      mode: 'readReplica',
      clusterType: ClusterSpecClusterType.ASYNC
    });
    await submitAndConfirm();

    const payload = getFirstEditPayload();
    expect(payload.uuid).toBe(FIXTURE_ASYNC_CLUSTER_UUID);
    expect(payload.num_nodes).toBe(1);
    expect(payload.node_spec.instance_type).toBe('c5.2xlarge');
    expect(mockState.resizeMutate).not.toHaveBeenCalled();
  });

  it('routes K8s CPU/mem changes through edit-universe as smart resize (not full move)', async () => {
    mockState.settings = k8sSettings();
    mockState.strategy = 'rolling';

    renderModal(makeK8sUniverse(true));
    await submitAndConfirm();

    const payload = getFirstEditPayload();
    expect(payload.node_spec.k8s_tserver_resource_spec).toEqual({
      cpu_core_count: 3,
      memory_gib: 5
    });
    expect(payload.node_spec.k8s_master_resource_spec).toEqual({
      cpu_core_count: 2,
      memory_gib: 3
    });
    expect(payload.node_spec.storage_spec.storage_class).toBe('standard');
    expect(mockState.resizeMutate).not.toHaveBeenCalled();
    expect(mockState.checkMutate).not.toHaveBeenCalled();
  });

  it('rejects migrate for K8s CPU/mem changes (not full move)', async () => {
    mockState.settings = k8sSettings();
    mockState.strategy = 'migrate';

    renderModal(makeK8sUniverse(true));
    await submitAndConfirm();

    expect(mockState.resizeMutate).not.toHaveBeenCalled();
    expect(mockState.editMutate).not.toHaveBeenCalled();
    expect(mockState.toastError).toHaveBeenCalled();
    expect(mockState.checkMutate).not.toHaveBeenCalled();
  });

  it('uses resize-nodes for K8s volume-size increase only (rolling)', async () => {
    mockState.settings = k8sSettings({
      tserverK8SNodeResourceSpec: { cpuCoreCount: 2, memoryGib: 4 },
      masterK8SNodeResourceSpec: { cpuCoreCount: 1, memoryGib: 2 },
      deviceInfo: {
        volumeSize: 200,
        numVolumes: 1,
        diskIops: null,
        throughput: null,
        storageClass: 'standard',
        storageType: null
      },
      masterDeviceInfo: {
        volumeSize: 100,
        numVolumes: 1,
        diskIops: null,
        throughput: null,
        storageClass: 'standard',
        storageType: null
      }
    });
    mockState.strategy = 'rolling';

    renderModal(makeK8sUniverse(true));
    await submitAndConfirm();

    expect(mockState.checkMutate).not.toHaveBeenCalled();
    expect(mockState.editMutate).not.toHaveBeenCalled();
    const payload = getFirstResizePayload();
    expect(payload.node_spec.storage_spec.volume_size).toBe(200);
  });

  it('rejects migrate for K8s volume-size increase only (not full move)', async () => {
    mockState.settings = k8sSettings({
      tserverK8SNodeResourceSpec: { cpuCoreCount: 2, memoryGib: 4 },
      masterK8SNodeResourceSpec: { cpuCoreCount: 1, memoryGib: 2 },
      deviceInfo: {
        volumeSize: 200,
        numVolumes: 1,
        diskIops: null,
        throughput: null,
        storageClass: 'standard',
        storageType: null
      },
      masterDeviceInfo: {
        volumeSize: 100,
        numVolumes: 1,
        diskIops: null,
        throughput: null,
        storageClass: 'standard',
        storageType: null
      }
    });
    mockState.strategy = 'migrate';

    renderModal(makeK8sUniverse(true));
    await submitAndConfirm();

    expect(mockState.checkMutate).not.toHaveBeenCalled();
    expect(mockState.resizeMutate).not.toHaveBeenCalled();
    expect(mockState.editMutate).not.toHaveBeenCalled();
    expect(mockState.toastError).toHaveBeenCalled();
  });

  it('rejects rolling for K8s numVolumes change (full move only)', async () => {
    mockState.settings = k8sSettings({
      tserverK8SNodeResourceSpec: { cpuCoreCount: 2, memoryGib: 4 },
      masterK8SNodeResourceSpec: { cpuCoreCount: 1, memoryGib: 2 },
      deviceInfo: {
        volumeSize: 100,
        numVolumes: 2,
        diskIops: null,
        throughput: null,
        storageClass: 'standard',
        storageType: null
      }
    });
    mockState.strategy = 'rolling';

    renderModal(makeK8sUniverse(true));
    await submitAndConfirm();

    expect(mockState.resizeMutate).not.toHaveBeenCalled();
    expect(mockState.editMutate).not.toHaveBeenCalled();
    expect(mockState.toastError).toHaveBeenCalled();
  });

  it('uses edit-universe migrate for K8s storage class change (full move)', async () => {
    mockState.settings = k8sSettings({
      tserverK8SNodeResourceSpec: { cpuCoreCount: 2, memoryGib: 4 },
      masterK8SNodeResourceSpec: { cpuCoreCount: 1, memoryGib: 2 },
      deviceInfo: {
        volumeSize: 100,
        numVolumes: 1,
        diskIops: null,
        throughput: null,
        storageClass: 'fast',
        storageType: null
      },
      masterDeviceInfo: {
        volumeSize: 100,
        numVolumes: 1,
        diskIops: null,
        throughput: null,
        storageClass: 'standard',
        storageType: null
      }
    });
    mockState.strategy = 'migrate';

    renderModal(makeK8sUniverse(true));
    await submitAndConfirm();

    expect(mockState.resizeMutate).not.toHaveBeenCalled();
    expect(getFirstEditPayload().node_spec.storage_spec.storage_class).toBe('fast');
  });

  it('routes K8s master-only edits with the master change and unchanged tserver fallback', async () => {
    mockState.settings = k8sSettings({
      tserverK8SNodeResourceSpec: { cpuCoreCount: 2, memoryGib: 4 },
      masterK8SNodeResourceSpec: { cpuCoreCount: 2.5, memoryGib: 3 }
    });
    mockState.strategy = 'rolling';

    renderModal(makeK8sUniverse(true), { mode: 'master' });
    await submitAndConfirm();

    const payload = getFirstEditPayload();
    expect(payload.node_spec.k8s_master_resource_spec).toEqual({
      cpu_core_count: 2.5,
      memory_gib: 3
    });
    expect(payload.node_spec.k8s_tserver_resource_spec).toEqual({
      cpu_core_count: 2,
      memory_gib: 4
    });
  });

  it('includes both K8s resource specs for dedicated K8s tserver-only edits', async () => {
    mockState.settings = k8sSettings({
      tserverK8SNodeResourceSpec: { cpuCoreCount: 3, memoryGib: 5 },
      masterK8SNodeResourceSpec: { cpuCoreCount: 2, memoryGib: 3 }
    });
    mockState.strategy = 'rolling';

    renderModal(makeK8sUniverse(true), { mode: 'tserver' });
    await submitAndConfirm();

    const payload = getFirstEditPayload();
    expect(payload.node_spec.k8s_tserver_resource_spec).toEqual({
      cpu_core_count: 3,
      memory_gib: 5
    });
    expect(payload.node_spec.k8s_master_resource_spec).toEqual({
      cpu_core_count: 2,
      memory_gib: 3
    });
  });

  it('emits master resize payload when keepMasterTserverSame is checked with no field delta', async () => {
    const matchingDeviceInfo = {
      ...vmSettings().deviceInfo!,
      volumeSize: 100,
      numVolumes: 1,
      diskIops: 3000,
      throughput: 125
    };
    mockState.settings = vmSettings({
      instanceType: 'c5.xlarge',
      masterInstanceType: 'c5.xlarge',
      keepMasterTserverSame: true,
      deviceInfo: matchingDeviceInfo,
      masterDeviceInfo: matchingDeviceInfo
    });

    renderModal(makeNonGeoUniverseWithDedicatedNodeDetails(), { mode: 'master' });
    await submitAndConfirm();

    const payload = getFirstResizePayload();
    expect(payload.node_spec.master).toEqual({
      instance_type: 'c5.xlarge',
      storage_spec: {
        volume_size: 100,
        disk_iops: 3000,
        throughput: 125
      }
    });
    expect(payload.node_spec).not.toHaveProperty('tserver');
  });

  it('routes K8s master-only provisioned throughput edits through edit-universe', async () => {
    mockState.settings = k8sSettings({
      masterDeviceInfo: {
        ...k8sSettings().masterDeviceInfo!,
        volumeSize: 200,
        numVolumes: 2
      }
    });
    mockState.strategy = 'migrate';

    renderModal(makeK8sUniverse(true), { mode: 'master' });
    await submitAndConfirm();

    const payload = getFirstEditPayload();
    expect(payload.node_spec.master?.storage_spec).toEqual({
      volume_size: 200,
      num_volumes: 2,
      storage_class: 'standard'
    });
    expect(mockState.resizeMutate).not.toHaveBeenCalled();
  });

  it('keeps geo-partitioned K8s hardware edits cluster-level only', async () => {
    mockState.settings = k8sSettings();
    mockState.strategy = 'rolling';

    renderModal(makeGeoK8sUniverse(true), { mode: 'tserver' });
    await submitAndConfirm();

    const payload = getFirstEditPayload();
    expect(payload.uuid).toBe(FIXTURE_PRIMARY_CLUSTER_UUID);
    expect(payload.node_spec.k8s_tserver_resource_spec).toEqual({
      cpu_core_count: 3,
      memory_gib: 5
    });
    expect(payload.node_spec.k8s_master_resource_spec).toEqual({
      cpu_core_count: 2,
      memory_gib: 3
    });
    expect(payload).not.toHaveProperty('placement_spec');
    expect(payload).not.toHaveProperty('partitions_spec');
  });

  it('targets the ASYNC cluster and edit-universe for K8s read replica hardware edits', async () => {
    mockState.settings = k8sSettings({
      tserverK8SNodeResourceSpec: { cpuCoreCount: 2, memoryGib: 4 }
    });
    mockState.strategy = 'rolling';

    renderModal(makeK8sUniverseWithReadReplica(true), {
      mode: 'readReplica',
      clusterType: ClusterSpecClusterType.ASYNC
    });
    await submitAndConfirm();

    const payload = getFirstEditPayload();
    expect(payload.uuid).toBe(FIXTURE_ASYNC_CLUSTER_UUID);
    expect(payload.node_spec.k8s_tserver_resource_spec).toEqual({
      cpu_core_count: 2,
      memory_gib: 4
    });
    expect(payload.node_spec).not.toHaveProperty('k8s_master_resource_spec');
  });
});
