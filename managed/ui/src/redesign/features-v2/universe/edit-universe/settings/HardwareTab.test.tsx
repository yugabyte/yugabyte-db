import { render, screen, within } from '@testing-library/react';
import { QueryClient, QueryClientProvider } from 'react-query';
import { ThemeProvider } from '@material-ui/core';
import { Provider } from 'react-redux';
import { createStore } from 'redux';
import { beforeEach, describe, expect, it, vi } from 'vitest';
import { mainTheme } from '@app/redesign/theme/mainTheme';
import { EditUniverseContext, EditUniverseTabs } from '../EditUniverseContext';
import { HardwareTab } from './HardwareTab';
import {
  NodeDetailsDedicatedTo,
  type Universe
} from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import {
  makeNonGeoUniverse,
  makeNonGeoUniverseWithDedicatedNodeDetails,
  makeNonGeoUniverseWithReadReplicaPlacementSpec,
  makeGeoK8sUniverse,
  makeK8sUniverse,
  makeProviderRegions,
  makeProviderList,
  makeThreeProviderUniverse,
  FIXTURE_ASYNC_CLUSTER_UUID,
  FIXTURE_AWS_PROVIDER_UUID,
  FIXTURE_AZURE_PROVIDER_UUID
} from '../__fixtures__/editUniverseFixtures';

const runtimeConfigState = vi.hoisted(() => ({
  useK8CustomResources: true,
  enableMultiProviderUi: false
}));

vi.mock('../../create-universe/helpers/generalSettingsDefaults', async (importOriginal) => ({
  ...(await importOriginal<
    typeof import('../../create-universe/helpers/generalSettingsDefaults')
  >()),
  fetchCreateUniverseProviders: () => Promise.resolve(makeProviderList())
}));

vi.mock('../edit-hardware/instanceTypeLabel', async (importOriginal) => ({
  ...(await importOriginal<typeof import('../edit-hardware/instanceTypeLabel')>()),
  useProviderInstanceTypes: (providerUuid?: string) =>
    providerUuid === 'aws-provider-uuid'
      ? [{ instanceTypeCode: 'c5.large', numCores: 2, memSizeGB: 4 }]
      : undefined
}));

vi.mock('react-i18next', () => ({
  useTranslation: () => ({
    t: (key: string, opts?: Record<string, string>) =>
      opts?.keyPrefix ? `${opts.keyPrefix}.${key}` : key,
    i18n: { changeLanguage: () => new Promise(() => {}) }
  }),
  Trans: ({ children }: { children?: React.ReactNode }) => children ?? null
}));

vi.mock('../components/LinuxVersion', () => ({
  LinuxVersion: () => null
}));

vi.mock('../edit-hardware/EditHardwareConfirmModal', () => ({
  EditHardwareConfirmModal: () => null
}));

vi.mock('../../create-universe/helpers/utils', () => ({
  useRuntimeConfigValues: () => ({
    useK8CustomResources: runtimeConfigState.useK8CustomResources,
    enableMultiProviderUi: runtimeConfigState.enableMultiProviderUi,
    osPatchingEnabled: false,
    maxVolumeCount: 16,
    canUseSpotInstance: false,
    isRuntimeConfigLoading: false,
    isProviderRuntimeConfigLoading: false,
    ebsVolumeEnabled: false
  })
}));

const noopStore = createStore(() => ({}));

function renderHardwareTab(universeData: Universe) {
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
            <HardwareTab />
          </EditUniverseContext.Provider>
        </QueryClientProvider>
      </Provider>
    </ThemeProvider>
  );
}

describe('HardwareTab', () => {
  beforeEach(() => {
    runtimeConfigState.useK8CustomResources = true;
    runtimeConfigState.enableMultiProviderUi = false;
  });

  describe('with the multi-provider config on', () => {
    beforeEach(() => {
      runtimeConfigState.enableMultiProviderUi = true;
    });

    /** Three providers; AWS and Azure carry their own instance type and storage. */
    const makeUniverse = () => {
      const universe = makeThreeProviderUniverse();
      const primary = universe.spec!.clusters[0];
      primary.node_spec = { ...primary.node_spec, instance_type: 'n2-standard-4' };
      primary.provider_specs = primary.provider_specs!.map((spec) =>
        spec.provider === FIXTURE_AWS_PROVIDER_UUID
          ? {
              ...spec,
              nodes_specs: {
                tserver_specification: {
                  instance_type: 'c5.large',
                  storage_spec: { volume_size: 200, num_volumes: 1, storage_type: 'GP3' }
                },
                master_specification: { instance_type: 'm5.large' }
              }
            }
          : spec.provider === FIXTURE_AZURE_PROVIDER_UUID
            ? {
                ...spec,
                nodes_specs: {
                  tserver_specification: {
                    instance_type: 'Standard_D4s_v3',
                    storage_spec: { volume_size: 200, num_volumes: 1, storage_type: 'Premium' }
                  }
                }
              }
            : spec
      ) as any;
      return universe;
    };

    it('shows one box per provider with its own hardware and no Edit button', async () => {
      renderHardwareTab(makeUniverse());
      const aws = await screen.findByTestId('hardware-provider-PRIMARY-tserver-aws');
      expect(aws).toHaveTextContent('c5.large (2 cores, 4GB RAM)');
      expect(aws).toHaveTextContent('ebsType');
      expect(aws).toHaveTextContent('iops');
      const azure = screen.getByTestId('hardware-provider-PRIMARY-tserver-azu');
      expect(azure).toHaveTextContent('Standard_D4s_v3');
      expect(azure).toHaveTextContent('storage');
      expect(azure).not.toHaveTextContent('iops');
      // GCP has no provider entry of its own, so it shows the cluster-wide node spec.
      expect(screen.getByTestId('hardware-provider-PRIMARY-tserver-gcp')).toHaveTextContent(
        'n2-standard-4'
      );
      expect(screen.getByTestId('hardware-total-primary')).toHaveTextContent('9 (3 + 3 + 3)');
      expect(screen.queryByTestId('edit-placement-edit-button')).not.toBeInTheDocument();
    });

    it('splits dedicated masters into TServer and Master cards', async () => {
      const universe = makeUniverse();
      universe.spec!.clusters[0].node_spec = {
        ...universe.spec!.clusters[0].node_spec,
        dedicated_nodes: true
      };
      renderHardwareTab(universe);
      expect(await screen.findByTestId('hardware-card-PRIMARY-master')).toBeInTheDocument();
      expect(screen.getByTestId('hardware-provider-PRIMARY-master-aws')).toHaveTextContent(
        'm5.large'
      );
      expect(screen.getByTestId('hardware-total-tserver')).toBeInTheDocument();
      expect(screen.getByTestId('hardware-total-master')).toBeInTheDocument();
      expect(screen.queryByTestId('hardware-total-primary')).not.toBeInTheDocument();
    });

    it('adds a read replica total and card', async () => {
      const universe = makeUniverse();
      universe.spec!.clusters.push({
        uuid: FIXTURE_ASYNC_CLUSTER_UUID,
        cluster_type: 'ASYNC',
        provider_spec: { provider: FIXTURE_AWS_PROVIDER_UUID },
        node_spec: { instance_type: 'm5.xlarge' },
        placement_spec: {
          cloud_list: [
            {
              code: 'aws',
              uuid: FIXTURE_AWS_PROVIDER_UUID,
              region_list: [
                {
                  uuid: 'rr-region',
                  code: 'us-west-2',
                  az_list: [{ uuid: 'rr-az', name: 'us-west-2a', num_nodes_in_az: 2 }]
                }
              ]
            }
          ]
        }
      } as any);
      renderHardwareTab(universe);
      expect(await screen.findByTestId('hardware-provider-ASYNC-tserver-aws')).toHaveTextContent(
        'm5.xlarge'
      );
      expect(screen.getByTestId('hardware-total-read-replica')).toHaveTextContent('2');
      expect(screen.getByText('primaryClusterInstance')).toBeInTheDocument();
      expect(screen.getByText('editUniverse.general.sameAsPrimaryCluster')).toBeInTheDocument();
      // Only the read replica, on one provider, can be edited.
      expect(screen.getAllByTestId('edit-placement-edit-button')).toHaveLength(1);
      expect(
        within(screen.getByTestId('hardware-card-ASYNC-tserver')).getByTestId(
          'edit-placement-edit-button'
        )
      ).toBeInTheDocument();
    });

    const withReadReplica = (universe: Universe, code: string, providerUuid: string) => {
      universe.spec!.clusters.push({
        uuid: FIXTURE_ASYNC_CLUSTER_UUID,
        cluster_type: 'ASYNC',
        provider_spec: { provider: providerUuid },
        node_spec: { instance_type: 'rr-instance' },
        placement_spec: {
          cloud_list: [
            {
              code,
              uuid: providerUuid,
              region_list: [
                {
                  uuid: 'rr-region',
                  code: 'rr-region',
                  az_list: [{ uuid: 'rr-az', name: 'rr-az', num_nodes_in_az: 6 }]
                }
              ]
            }
          ]
        }
      } as any);
      return universe;
    };

    it('shows TServer, Master and Read Replica cards for dedicated masters with a read replica', async () => {
      const universe = withReadReplica(makeUniverse(), 'aws', FIXTURE_AWS_PROVIDER_UUID);
      universe.spec!.clusters[0].node_spec = {
        ...universe.spec!.clusters[0].node_spec,
        dedicated_nodes: true
      };
      renderHardwareTab(universe);
      expect(await screen.findByTestId('hardware-card-PRIMARY-tserver')).toBeInTheDocument();
      expect(screen.getByTestId('hardware-card-PRIMARY-master')).toBeInTheDocument();
      expect(screen.getByTestId('hardware-card-ASYNC-tserver')).toBeInTheDocument();
      expect(screen.getByTestId('hardware-total-tserver')).toBeInTheDocument();
      expect(screen.getByTestId('hardware-total-master')).toBeInTheDocument();
      expect(screen.getByTestId('hardware-total-read-replica')).toHaveTextContent('6');
      // Masters run on the primary only.
      expect(screen.queryByTestId('hardware-card-ASYNC-master')).not.toBeInTheDocument();
      expect(screen.getByTestId('hardware-provider-ASYNC-tserver-aws')).toHaveTextContent(
        'rr-instance'
      );
    });

    it('hides Edit on a one-provider cluster whose hardware is in provider_specs', async () => {
      const universe = withReadReplica(makeUniverse(), 'aws', FIXTURE_AWS_PROVIDER_UUID);
      const readReplica = universe.spec!.clusters[1];
      readReplica.provider_specs = [
        {
          provider: FIXTURE_AWS_PROVIDER_UUID,
          nodes_specs: { tserver_specification: { instance_type: 'rr-instance' } }
        } as any
      ];
      renderHardwareTab(universe);
      expect(await screen.findByTestId('hardware-card-ASYNC-tserver')).toBeInTheDocument();
      // The Edit Hardware modal only reads and writes node_spec.
      expect(screen.queryByTestId('edit-placement-edit-button')).not.toBeInTheDocument();
    });

    it('uses the multi-provider layout when only the read replica is on another provider', async () => {
      const universe = withReadReplica(makeNonGeoUniverse(), 'azu', FIXTURE_AZURE_PROVIDER_UUID);
      renderHardwareTab(universe);
      expect(await screen.findByTestId('hardware-card-PRIMARY-tserver')).toBeInTheDocument();
      expect(await screen.findByTestId('hardware-provider-ASYNC-tserver-azu')).toHaveTextContent(
        'rr-instance'
      );
      expect(screen.getByTestId('hardware-total-read-replica')).toHaveTextContent('6');
      // Each cluster is on one provider, so both cards keep Edit.
      expect(screen.getAllByTestId('edit-placement-edit-button')).toHaveLength(2);
    });

    it('keeps the single-provider layout, with the card icon', () => {
      renderHardwareTab(makeNonGeoUniverse());
      expect(screen.queryByTestId('hardware-card-PRIMARY-tserver')).not.toBeInTheDocument();
      expect(screen.getByTestId('instance-card-icon')).toBeInTheDocument();
      expect(screen.getAllByTestId('edit-placement-edit-button')).toHaveLength(1);
    });
  });

  it('shows no card icon with the multi-provider config off', () => {
    renderHardwareTab(makeNonGeoUniverse());
    expect(screen.queryByTestId('instance-card-icon')).not.toBeInTheDocument();
  });

  it('renders non-dedicated view with one cluster instance edit control when no dedicated nodes', () => {
    renderHardwareTab(makeNonGeoUniverse());
    expect(screen.getAllByTestId('edit-placement-edit-button')).toHaveLength(1);
  });

  it('renders non-dedicated view with cluster and read replica instance cards', () => {
    renderHardwareTab(makeNonGeoUniverseWithReadReplicaPlacementSpec());
    expect(screen.getAllByTestId('edit-placement-edit-button')).toHaveLength(2);
    expect(screen.getAllByText('editUniverse.general.cpuArch')).toHaveLength(2);
    expect(screen.getByText('editUniverse.general.sameAsPrimaryCluster')).toBeInTheDocument();
  });

  it('renders dedicated master/tserver view with two primary edit controls', () => {
    renderHardwareTab(makeNonGeoUniverseWithDedicatedNodeDetails());
    expect(screen.getAllByTestId('edit-placement-edit-button')).toHaveLength(2);
  });

  it('renders dedicated view with read replica hardware card when ASYNC exists', () => {
    const u = makeNonGeoUniverseWithReadReplicaPlacementSpec();
    const withDedicated: Universe = {
      ...u,
      info: {
        ...u.info!,
        node_details_set: [
          { node_uuid: 'n1', az_uuid: 'az-uuid-1', dedicated_to: NodeDetailsDedicatedTo.TSERVER },
          { node_uuid: 'n2', az_uuid: 'az-uuid-1', dedicated_to: NodeDetailsDedicatedTo.MASTER }
        ]
      }
    } as Universe;
    renderHardwareTab(withDedicated);
    expect(screen.getAllByTestId('edit-placement-edit-button')).toHaveLength(3);
  });

  it('renders non-dedicated view when only read replica has dedicated nodes', () => {
    const u = makeNonGeoUniverseWithReadReplicaPlacementSpec();
    const readReplica = u.spec!.clusters[1];
    const withDedicatedReadReplica: Universe = {
      ...u,
      spec: {
        ...u.spec!,
        clusters: [
          u.spec!.clusters[0],
          {
            ...readReplica,
            dedicated_nodes: true,
            node_spec: { ...readReplica.node_spec, dedicated_nodes: true }
          }
        ]
      },
      info: {
        ...u.info!,
        node_details_set: [
          {
            node_uuid: 'rr1',
            az_uuid: 'az-uuid-1',
            dedicated_to: NodeDetailsDedicatedTo.TSERVER,
            placement_uuid: FIXTURE_ASYNC_CLUSTER_UUID
          }
        ]
      }
    } as Universe;
    renderHardwareTab(withDedicatedReadReplica);
    expect(screen.getAllByTestId('edit-placement-edit-button')).toHaveLength(2);
  });

  it('renders K8s custom-resource universe as dedicated T-Server and Master cards', () => {
    renderHardwareTab(makeK8sUniverse(true));
    expect(screen.getAllByTestId('edit-placement-edit-button')).toHaveLength(2);
    expect(screen.getAllByText('cpuCores')).toHaveLength(2);
    expect(screen.getAllByText('memory')).toHaveLength(2);
  });

  it('renders K8s instance-type universe as a cluster instance card when custom resources are absent', () => {
    runtimeConfigState.useK8CustomResources = false;
    renderHardwareTab(makeK8sUniverse(false));
    expect(screen.getAllByTestId('edit-placement-edit-button')).toHaveLength(1);
    expect(screen.getByText('yb-k8s-small')).toBeInTheDocument();
  });

  it('renders geo-partitioned K8s custom-resource universe without per-partition hardware cards', () => {
    renderHardwareTab(makeGeoK8sUniverse(true));
    expect(screen.getAllByTestId('edit-placement-edit-button')).toHaveLength(2);
  });
});
