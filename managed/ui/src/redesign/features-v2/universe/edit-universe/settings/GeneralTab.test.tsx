import { render, screen, waitFor, within } from '@testing-library/react';
import { QueryClient, QueryClientProvider } from 'react-query';
import { ThemeProvider } from '@material-ui/core';
import { Provider } from 'react-redux';
import { createStore } from 'redux';
import { beforeEach, describe, expect, it, vi } from 'vitest';
import { mainTheme } from '@app/redesign/theme/mainTheme';
import { YBToastProvider } from '../../create-universe/helpers/ToastUtils';
import { EditUniverseContext, EditUniverseTabs } from '../EditUniverseContext';
import { GeneralTab } from './GeneralTab';
import {
  ClusterSpecClusterType,
  type ClusterSpec,
  type Universe
} from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import {
  FIXTURE_ASYNC_CLUSTER_UUID,
  FIXTURE_AWS_PROVIDER_UUID,
  FIXTURE_AZURE_PROVIDER_UUID,
  FIXTURE_GCP_PROVIDER_UUID,
  makeMultiProviderUniverse,
  makeNonGeoUniverse,
  makeProviderList,
  makeProviderRegions,
  makeThreeProviderUniverse
} from '../__fixtures__/editUniverseFixtures';

const runtimeConfigState = vi.hoisted(() => ({ enableMultiProviderUi: true }));

vi.mock('react-i18next', () => ({
  useTranslation: () => ({
    t: (key: string) => key,
    i18n: { changeLanguage: () => new Promise(() => {}) }
  }),
  Trans: ({ children }: { children?: React.ReactNode }) => children ?? null
}));

vi.mock('../../create-universe/helpers/utils', () => ({
  useRuntimeConfigValues: () => ({
    enableMultiProviderUi: runtimeConfigState.enableMultiProviderUi
  })
}));

vi.mock('@app/api/admin', () => ({
  fetchProviderList: () => Promise.resolve({ data: makeProviderList() })
}));

vi.mock('../components', () => ({
  LinuxVersion: ({ providerUuid }: { providerUuid?: string }) => (
    <span data-testid={`linux-version-${providerUuid ?? 'default'}`} />
  )
}));
vi.mock('../components/MapRegionView', () => ({ MapRegionsView: () => null }));

vi.mock('@yugabyte-ui-library/core', async (importOriginal) => ({
  ...(await importOriginal<typeof import('@yugabyte-ui-library/core')>()),
  YBMaps: () => null
}));

const noopStore = createStore(() => ({}));

function renderGeneralTab(universeData: Universe) {
  const queryClient = new QueryClient({
    defaultOptions: { queries: { retry: false }, mutations: { retry: false } }
  });
  return render(
    <ThemeProvider theme={mainTheme}>
      <Provider store={noopStore}>
        <QueryClientProvider client={queryClient}>
          <EditUniverseContext.Provider
            value={{
              activeTab: EditUniverseTabs.GENERAL,
              universeData,
              providerRegions: makeProviderRegions()
            }}
          >
            <YBToastProvider>
              <GeneralTab />
            </YBToastProvider>
          </EditUniverseContext.Provider>
        </QueryClientProvider>
      </Provider>
    </ThemeProvider>
  );
}

const INSTANCE_TYPES: Record<string, string> = {
  [FIXTURE_AWS_PROVIDER_UUID]: 'c5.large',
  [FIXTURE_AZURE_PROVIDER_UUID]: 'Standard_D4s_v3',
  [FIXTURE_GCP_PROVIDER_UUID]: 'n2-standard-4'
};

/** Three-provider universe whose providers each carry their own tserver instance type. */
function makeThreeProviderUniverseWithInstanceTypes(): Universe {
  const universe = makeThreeProviderUniverse();
  const [primary] = universe.spec!.clusters;
  primary.provider_specs = primary.provider_specs!.map((spec) => ({
    ...spec,
    nodes_specs: { tserver_specification: { instance_type: INSTANCE_TYPES[spec.provider] } }
  }));
  return universe;
}

/** Adds an AWS-only read replica in us-west-2. */
function withAwsReadReplica(universe: Universe): Universe {
  const readReplica = {
    uuid: FIXTURE_ASYNC_CLUSTER_UUID,
    cluster_type: ClusterSpecClusterType.ASYNC,
    replication_factor: 1,
    num_nodes: 2,
    provider_spec: { provider: FIXTURE_AWS_PROVIDER_UUID },
    node_spec: { instance_type: 'm5.large' },
    placement_spec: {
      cloud_list: [
        {
          code: 'aws',
          uuid: FIXTURE_AWS_PROVIDER_UUID,
          region_list: [
            {
              uuid: 'aws-rr-region-uuid',
              code: 'us-west-2',
              name: 'us-west-2',
              az_list: [{ uuid: 'aws-rr-az', name: 'us-west-2a', num_nodes_in_az: 2 }]
            }
          ]
        }
      ]
    }
  } as unknown as ClusterSpec;
  universe.spec!.clusters.push(readReplica);
  return universe;
}

describe('GeneralTab', () => {
  beforeEach(() => {
    runtimeConfigState.enableMultiProviderUi = true;
  });

  describe('keeps the current layout', () => {
    it('when the multi-provider runtime config is off', () => {
      runtimeConfigState.enableMultiProviderUi = false;
      renderGeneralTab(makeThreeProviderUniverseWithInstanceTypes());

      expect(screen.queryByTestId('general-tab-multi-provider')).not.toBeInTheDocument();
      expect(screen.getByText('clusterId')).toBeInTheDocument();
    });

    it('for a single-provider universe', () => {
      renderGeneralTab(makeNonGeoUniverse());

      expect(screen.queryByTestId('general-tab-multi-provider')).not.toBeInTheDocument();
      expect(screen.getByText('c5.xlarge')).toBeInTheDocument();
    });
  });

  describe('multi-provider universe without a read replica', () => {
    it('lists every provider by cloud name', () => {
      renderGeneralTab(makeThreeProviderUniverseWithInstanceTypes());

      expect(screen.getByTestId('general-tab-providers')).toHaveTextContent('AWS, Azure, GCP');
      expect(screen.getByText('universeName')).toBeInTheDocument();
      expect(screen.getByText('three-provider-universe')).toBeInTheDocument();
    });

    it('shows one region list, each region tagged with its provider', () => {
      renderGeneralTab(makeThreeProviderUniverseWithInstanceTypes());

      expect(screen.getByText('regions')).toBeInTheDocument();
      expect(screen.queryByText('primaryCluster')).not.toBeInTheDocument();
      expect(
        within(screen.getByTestId('general-tab-region-PRIMARY-eastus')).getByTestId(
          'provider-glyph-azu'
        )
      ).toBeInTheDocument();
    });

    it('shows a hardware block per provider with its own instance type', () => {
      renderGeneralTab(makeThreeProviderUniverseWithInstanceTypes());

      expect(screen.getByTestId('general-tab-hardware-PRIMARY-aws')).toHaveTextContent('c5.large');
      expect(screen.getByTestId('general-tab-hardware-PRIMARY-azu')).toHaveTextContent(
        'Standard_D4s_v3'
      );
      expect(screen.getByTestId('general-tab-hardware-PRIMARY-gcp')).toHaveTextContent(
        'n2-standard-4'
      );
      expect(
        screen.getByTestId(`linux-version-${FIXTURE_AZURE_PROVIDER_UUID}`)
      ).toBeInTheDocument();
    });

    it('leaves a provider without nodes out of the hardware', async () => {
      renderGeneralTab(makeMultiProviderUniverse());

      // Azure has no placement yet, so its cloud code comes from the provider list.
      await waitFor(() =>
        expect(screen.getByTestId('general-tab-providers')).toHaveTextContent('AWS, Azure')
      );
      expect(screen.getByTestId('general-tab-hardware-PRIMARY-aws')).toBeInTheDocument();
      expect(screen.queryByTestId('general-tab-hardware-PRIMARY-azu')).not.toBeInTheDocument();
    });
  });

  it('shows in-transit encryption when only node-to-node is on', () => {
    const universe = makeThreeProviderUniverseWithInstanceTypes();
    universe.spec!.encryption_in_transit_spec = {
      enable_client_to_node_encrypt: false,
      enable_node_to_node_encrypt: true
    } as any;
    renderGeneralTab(universe);
    expect(screen.getByText('inTransit')).toBeInTheDocument();
  });

  describe('multi-provider universe with a read replica', () => {
    it('groups regions and hardware by cluster', () => {
      renderGeneralTab(withAwsReadReplica(makeThreeProviderUniverseWithInstanceTypes()));

      expect(screen.queryByText('regions')).not.toBeInTheDocument();
      expect(screen.getAllByText('primaryCluster')).toHaveLength(2);
      expect(screen.getAllByText('readReplica')).toHaveLength(2);
      expect(screen.getByTestId('general-tab-region-ASYNC-us-west-2')).toBeInTheDocument();
    });

    it('shows the read replica hardware from its own node spec', () => {
      renderGeneralTab(withAwsReadReplica(makeThreeProviderUniverseWithInstanceTypes()));

      expect(screen.getByTestId('general-tab-hardware-ASYNC-aws')).toHaveTextContent('m5.large');
      expect(screen.getByTestId('general-tab-hardware-PRIMARY-aws')).toHaveTextContent('c5.large');
      expect(screen.queryByTestId('general-tab-hardware-ASYNC-azu')).not.toBeInTheDocument();
    });

    it('counts read replica nodes in the total', () => {
      renderGeneralTab(withAwsReadReplica(makeThreeProviderUniverseWithInstanceTypes()));

      // 9 primary nodes across three providers plus 2 read replica nodes.
      expect(screen.getByText('11')).toBeInTheDocument();
    });
  });
});
