import { render, screen } from '@testing-library/react';
import userEvent from '@testing-library/user-event';
import { QueryClient, QueryClientProvider } from 'react-query';
import { ThemeProvider } from '@material-ui/core';
import { YBThemeProvider, yba } from '@yugabyte-ui-library/core';
import { Provider } from 'react-redux';
import { createStore } from 'redux';
import { describe, expect, it, vi, beforeEach } from 'vitest';
import { mainTheme } from '@app/redesign/theme/mainTheme';
import { YBToastProvider } from '../../create-universe/helpers/ToastUtils';
import { EditUniverseContext, EditUniverseTabs } from '../EditUniverseContext';
import { PlacementTab } from './PlacementTab';
import {
  ClusterSpecClusterType,
  NodeDetailsDedicatedTo,
  type ClusterSpec,
  type Universe
} from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import {
  makeGeoUniverse,
  makeNonGeoUniverse,
  makeNonGeoUniverseWithDedicatedNodeDetails,
  makeNonGeoUniverseWithReadReplicaPartitions,
  makeNonGeoUniverseWithReadReplicaPlacementSpec,
  makeK8sUniverse,
  makeMultiProviderUniverse,
  makeProviderList,
  makeProviderRegions,
  makeSingleGeoPartitionUniverse,
  makeThreeProviderUniverse,
  FIXTURE_ASYNC_CLUSTER_UUID,
  FIXTURE_AWS_PROVIDER_UUID,
  FIXTURE_AZURE_PROVIDER_UUID,
  FIXTURE_GCP_PROVIDER_UUID
} from '../__fixtures__/editUniverseFixtures';

vi.mock('react-i18next', () => ({
  useTranslation: () => ({
    t: (key: string) => key,
    i18n: { changeLanguage: () => new Promise(() => {}) }
  }),
  Trans: ({ children }: { children?: React.ReactNode }) => children ?? null
}));

vi.mock('react-toastify', () => ({
  toast: { error: vi.fn(), success: vi.fn(), info: vi.fn() }
}));

const hoisted = vi.hoisted(() => ({
  mutateEditUniverse: vi.fn(),
  enableMultiProviderUi: false
}));

vi.mock('../../create-universe/helpers/utils', () => ({
  useRuntimeConfigValues: () => ({ enableMultiProviderUi: hoisted.enableMultiProviderUi })
}));

vi.mock('../../create-universe/helpers/generalSettingsDefaults', async (importOriginal) => ({
  ...(await importOriginal<
    typeof import('../../create-universe/helpers/generalSettingsDefaults')
  >()),
  fetchCreateUniverseProviders: () => Promise.resolve(makeProviderList())
}));

vi.mock('@app/v2/api/universe/universe', async (importOriginal) => {
  const actual = await importOriginal<typeof import('@app/v2/api/universe/universe')>();
  return {
    ...actual,
    useEditUniverse: () => ({
      mutate: hoisted.mutateEditUniverse,
      isLoading: false
    }),
    useDeleteCluster: () => ({
      mutateAsync: vi.fn().mockResolvedValue({ task_uuid: 'task-1' }),
      isLoading: false
    })
  };
});

vi.mock('../hooks/useEditUniverseTaskHandler', () => ({
  useEditUniverseTaskHandler: () => vi.fn()
}));

vi.mock('../hooks/useApplyMasterAllocation', () => ({
  useApplyMasterAllocation: () => ({
    applyMasterAllocation: vi.fn(),
    isSubmitting: false
  })
}));

vi.mock('../edit-placement/EditPlacement', () => ({
  EditPlacement: ({ visible, onSubmit }: any) =>
    visible ? (
      <button
        data-testid="edit-placement-submit-stub"
        onClick={() =>
          onSubmit({
            resilience: {
              resilienceType: 'Regular',
              resilienceFormMode: 'Expert Mode',
              faultToleranceType: 'AZ_LEVEL',
              resilienceFactor: 1,
              nodeCount: 1,
              regions: [
                {
                  uuid: 'region-uuid-1',
                  code: 'us-west-2',
                  name: 'US West',
                  zones: [
                    {
                      uuid: 'az-uuid-1',
                      code: 'us-west-2a',
                      name: 'az-a',
                      subnet: 's1'
                    }
                  ]
                }
              ]
            },
            nodesAndAvailability: {
              availabilityZones: {
                'us-west-2': [
                  {
                    uuid: 'az-uuid-1',
                    name: 'az-a',
                    nodeCount: 2,
                    preffered: 1
                  }
                ]
              },
              useDedicatedNodes: false
            }
          })
        }
      >
        submit
      </button>
    ) : null
}));

vi.mock('../../create-universe/helpers/RegionToFlagUtils', () => ({
  getFlagFromRegion: () => <span data-testid="flag-stub" />
}));

vi.mock('@app/redesign/assets/edit2.svg', () => ({ default: () => null }));
vi.mock('@app/redesign/assets/delete2.svg', () => ({ default: () => null }));

const noopStore = createStore(() => ({}));

const DEDICATED_CLOUDS = [
  { code: 'aws', provider: FIXTURE_AWS_PROVIDER_UUID },
  { code: 'azu', provider: FIXTURE_AZURE_PROVIDER_UUID },
  { code: 'gcp', provider: FIXTURE_GCP_PROVIDER_UUID }
];

/** Three-provider primary with dedicated masters: one master node in each provider's AZ. */
function makeDedicatedThreeProviderUniverse(): Universe {
  const universe = makeThreeProviderUniverse();
  const primary = universe.spec!.clusters[0];
  primary.node_spec = { ...primary.node_spec, dedicated_nodes: true };
  universe.info!.node_details_set = DEDICATED_CLOUDS.map(({ code }) => ({
    node_uuid: `${code}-master`,
    az_uuid: `${code}-az-uuid`,
    placement_uuid: primary.uuid,
    dedicated_to: NodeDetailsDedicatedTo.MASTER
  })) as any;
  return universe;
}

/** Adds a read replica with 2 nodes in AWS and 2 in Azure. */
function withMultiProviderReadReplica(universe: Universe): Universe {
  universe.spec!.clusters.push({
    uuid: FIXTURE_ASYNC_CLUSTER_UUID,
    cluster_type: ClusterSpecClusterType.ASYNC,
    replication_factor: 2,
    num_nodes: 4,
    node_spec: { dedicated_nodes: true },
    placement_spec: {
      cloud_list: DEDICATED_CLOUDS.slice(0, 2).map(({ code, provider }) => ({
        code,
        uuid: provider,
        region_list: [
          {
            uuid: `${code}-rr-region-uuid`,
            code: `${code}-rr-region`,
            az_list: [
              {
                uuid: `${code}-rr-az-uuid`,
                name: `${code}-rr-az`,
                num_nodes_in_az: 2,
                replication_factor: 2
              }
            ]
          }
        ]
      }))
    }
  } as unknown as ClusterSpec);
  return universe;
}

function renderPlacementTab(universeData: Universe, isProviderRegionsStale = false) {
  const queryClient = new QueryClient({
    defaultOptions: { queries: { retry: false }, mutations: { retry: false } }
  });
  return render(
    <ThemeProvider theme={mainTheme}>
      <YBThemeProvider theme={yba.ybaTheme}>
        <Provider store={noopStore}>
          <QueryClientProvider client={queryClient}>
            <YBToastProvider>
              <EditUniverseContext.Provider
                value={{
                  activeTab: EditUniverseTabs.PLACEMENT,
                  universeData,
                  providerRegions: makeProviderRegions(),
                  isProviderRegionsStale
                }}
              >
                <PlacementTab />
              </EditUniverseContext.Provider>
            </YBToastProvider>
          </QueryClientProvider>
        </Provider>
      </YBThemeProvider>
    </ThemeProvider>
  );
}

describe('PlacementTab', () => {
  beforeEach(() => {
    hoisted.mutateEditUniverse.mockClear();
    hoisted.enableMultiProviderUi = false;
  });

  it('with the multi-provider config off, shows no provider card, menu item or provider icons', async () => {
    const user = userEvent.setup();
    renderPlacementTab(makeThreeProviderUniverse());
    expect(screen.queryByTestId('infrastructure-providers-card')).not.toBeInTheDocument();
    expect(screen.queryByTestId('total-nodes-by-provider')).not.toBeInTheDocument();
    await user.click(screen.getByTestId('edit-placement-actions-button'));
    const menu = await screen.findByRole('menu');
    expect(menu.querySelector('[data-test-id="add-infrastructure-provider"]')).toBeNull();
  });

  it('with the multi-provider config on, shows the provider card and the menu item opens the add modal', async () => {
    hoisted.enableMultiProviderUi = true;
    const user = userEvent.setup();
    renderPlacementTab(makeMultiProviderUniverse());
    expect(await screen.findByTestId('infrastructure-providers-card')).toBeInTheDocument();
    await user.click(screen.getByTestId('edit-placement-actions-button'));
    const menu = await screen.findByRole('menu');
    await user.click(menu.querySelector('[data-test-id="add-infrastructure-provider"]')!);
    expect(await screen.findByTestId('add-infrastructure-provider-modal')).toBeInTheDocument();
  });

  it('with the multi-provider config on, hides the menu item once the provider limit is reached', async () => {
    hoisted.enableMultiProviderUi = true;
    const user = userEvent.setup();
    renderPlacementTab(makeThreeProviderUniverse());
    expect(await screen.findByTestId('infrastructure-providers-card')).toBeInTheDocument();
    await user.click(screen.getByTestId('edit-placement-actions-button'));
    const menu = await screen.findByRole('menu');
    expect(menu.querySelector('[data-test-id="add-infrastructure-provider"]')).toBeNull();
  });

  it('with the multi-provider config on, breaks Total Nodes down by provider', () => {
    hoisted.enableMultiProviderUi = true;
    renderPlacementTab(makeThreeProviderUniverse());
    const breakdown = screen.getByTestId('total-nodes-by-provider');
    expect(breakdown).toHaveTextContent('9 (3 + 3 + 3)');
    expect(screen.getAllByTestId('provider-glyph-azu').length).toBeGreaterThan(1);
  });

  it('with the multi-provider config on, hides the provider card for Kubernetes', () => {
    hoisted.enableMultiProviderUi = true;
    renderPlacementTab(makeK8sUniverse(false));
    expect(screen.queryByTestId('infrastructure-providers-card')).not.toBeInTheDocument();
  });

  it('with the multi-provider config on, labels a single-provider cluster like Figma', async () => {
    hoisted.enableMultiProviderUi = true;
    renderPlacementTab(makeNonGeoUniverse());
    expect(await screen.findByTestId('infrastructure-providers-card')).toBeInTheDocument();
    expect(screen.getByText('clusterPlacement')).toBeInTheDocument();
    // One provider: its logo sits next to Total Nodes, not on each region row.
    const total = screen.getByTestId('total-nodes-by-provider');
    const providersCard = screen.getByTestId('infrastructure-providers-card');
    expect(total).not.toHaveTextContent('(');
    expect(total.querySelector('[data-testid="provider-glyph-aws"]')).not.toBeNull();
    for (const glyph of screen.getAllByTestId('provider-glyph-aws')) {
      expect(total.contains(glyph) || providersCard.contains(glyph)).toBe(true);
    }
  });

  it('with the multi-provider config on, titles the primary card Primary Cluster when a read replica exists', () => {
    hoisted.enableMultiProviderUi = true;
    renderPlacementTab(makeNonGeoUniverseWithReadReplicaPlacementSpec());
    expect(screen.getByText('primaryCluster')).toBeInTheDocument();
    expect(screen.queryByText('clusterPlacement')).not.toBeInTheDocument();
    expect(screen.getByText('copiesOfData')).toBeInTheDocument();
  });

  it('with the multi-provider config on, splits dedicated TServer and Master totals', () => {
    hoisted.enableMultiProviderUi = true;
    const universe = makeNonGeoUniverseWithDedicatedNodeDetails();
    // Region totals count only nodes placed in this cluster.
    universe.info!.node_details_set = universe.info!.node_details_set!.map((node) => ({
      ...node,
      placement_uuid: universe.spec!.clusters[0].uuid
    }));
    universe.spec!.clusters[0].node_spec = {
      ...universe.spec!.clusters[0].node_spec,
      dedicated_nodes: true
    };
    renderPlacementTab(universe);
    expect(screen.getByTestId('total-tserver-nodes')).toHaveTextContent('2');
    expect(screen.getByTestId('total-master-nodes')).toHaveTextContent('1');
    expect(screen.getAllByText('masterCount').length).toBeGreaterThan(0);
  });

  it('with the multi-provider config on, shows the provider card for a single primary partition', async () => {
    hoisted.enableMultiProviderUi = true;
    renderPlacementTab(makeSingleGeoPartitionUniverse());
    expect(await screen.findByTestId('infrastructure-providers-card')).toBeInTheDocument();
  });

  it('with the multi-provider config on, splits dedicated TServer and Master totals by provider', () => {
    hoisted.enableMultiProviderUi = true;
    renderPlacementTab(makeDedicatedThreeProviderUniverse());
    // TServers fall back to the placement's 3 nodes per provider; each provider has 1 master.
    expect(screen.getByTestId('total-tserver-nodes')).toHaveTextContent('9 (3 + 3 + 3)');
    expect(screen.getByTestId('total-master-nodes')).toHaveTextContent('3 (1 + 1 + 1)');
    expect(screen.getAllByTestId('provider-glyph-gcp').length).toBeGreaterThan(1);
  });

  it('with the multi-provider config on, shows a multi-provider read replica by provider without the master split', () => {
    hoisted.enableMultiProviderUi = true;
    renderPlacementTab(withMultiProviderReadReplica(makeDedicatedThreeProviderUniverse()));
    expect(screen.getByText('primaryCluster')).toBeInTheDocument();
    expect(screen.queryByText('clusterPlacement')).not.toBeInTheDocument();
    // The primary is dedicated, so the only plain provider total is the read replica's.
    expect(screen.getByTestId('total-nodes-by-provider')).toHaveTextContent('4 (2 + 2)');
    expect(screen.getAllByTestId('total-tserver-nodes')).toHaveLength(1);
    expect(screen.getAllByText('copiesOfData').length).toBeGreaterThan(0);
  });

  it('renders non-geo primary placement without Add Geo Partition control', () => {
    renderPlacementTab(makeNonGeoUniverse());
    expect(screen.queryByTestId('addGeoPartition')).not.toBeInTheDocument();
    expect(screen.getAllByTestId('edit-placement-actions').length).toBeGreaterThanOrEqual(1);
  });

  it('renders geo placement view with Add Geo Partition', () => {
    renderPlacementTab(makeGeoUniverse());
    expect(screen.getByTestId('addGeoPartition')).toBeInTheDocument();
  });

  it('renders single primary geo partition as a regular primary placement card', () => {
    renderPlacementTab(makeSingleGeoPartitionUniverse());
    expect(screen.queryByTestId('addGeoPartition')).not.toBeInTheDocument();
    expect(screen.getAllByTestId('edit-placement-edit-button')).toHaveLength(1);
  });

  it('disables Edit Placement actions while provider regions are still the previous set', async () => {
    const user = userEvent.setup();
    renderPlacementTab(makeSingleGeoPartitionUniverse(), true);
    await user.click(screen.getByTestId('edit-placement-edit-button'));
    const menu = await screen.findByRole('menu');
    expect(menu.querySelector('[data-test-id="edit-placement-auto-balance"]')).toHaveAttribute(
      'aria-disabled',
      'true'
    );
  });

  it('submits single primary geo partition placement edits through partitions_spec', async () => {
    const user = userEvent.setup();
    renderPlacementTab(makeSingleGeoPartitionUniverse());

    await user.click(screen.getByTestId('edit-placement-edit-button'));
    const menu = await screen.findByRole('menu');
    await user.click(menu.querySelector('[data-test-id="edit-placement-auto-balance"]')!);
    await user.click(await screen.findByTestId('edit-placement-submit-stub'));

    expect(hoisted.mutateEditUniverse).toHaveBeenCalledWith(
      expect.objectContaining({
        data: expect.objectContaining({
          clusters: [
            expect.objectContaining({
              uuid: 'primary-cluster-uuid',
              partitions_spec: expect.any(Array)
            })
          ]
        })
      }),
      expect.any(Object)
    );
    const mutationArg = hoisted.mutateEditUniverse.mock.calls[0][0];
    expect(mutationArg.data.clusters[0].placement_spec).toBeUndefined();
    expect(mutationArg.data.clusters[0].partitions_spec[0].uuid).toBe('geo-part-1');
  });

  it('non-geo with read replica (placement_spec only): primary and one RR card', () => {
    renderPlacementTab(makeNonGeoUniverseWithReadReplicaPlacementSpec());
    const editButtons = screen.getAllByTestId('edit-placement-edit-button');
    expect(editButtons).toHaveLength(2);
  });

  it('async cluster with partitions_spec does not trigger geo placement view when primary has no partitions', () => {
    renderPlacementTab(makeNonGeoUniverseWithReadReplicaPartitions());
    expect(screen.queryByTestId('addGeoPartition')).not.toBeInTheDocument();
    expect(screen.getAllByTestId('edit-placement-edit-button')).toHaveLength(3);
  });

  it('non-geo without read replica does not mount delete read replica modal content', () => {
    renderPlacementTab(makeNonGeoUniverse());
    expect(screen.queryByTestId('delete-read-replica-modal')).not.toBeInTheDocument();
  });

  it('read replica card edit menu exposes delete read replica action', async () => {
    const user = userEvent.setup();
    renderPlacementTab(makeNonGeoUniverseWithReadReplicaPlacementSpec());
    const editButtons = screen.getAllByTestId('edit-placement-edit-button');
    await user.click(editButtons[1]);
    const menu = await screen.findByRole('menu');
    expect(menu.querySelector('[data-test-id="read-replica-delete"]')).toBeTruthy();
    expect(menu.querySelector('[data-test-id="read-replica-edit-placement"]')).toBeTruthy();
  });
});
