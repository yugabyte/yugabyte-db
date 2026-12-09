import { Universe } from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import { createContext } from 'react';
import { Region } from '@app/redesign/helpers/dtos';

export enum EditUniverseTabs {
  GENERAL = 'general',
  PLACEMENT = 'placement',
  HARDWARE = 'hardware',
  SECURITY = 'security',
  DATABASE = 'database',
  ADVANCED = 'advanced',
  LOGS = 'logs',
  TELEMETRY_EXPORT = 'telemetry-export'
}

export type EditUniverseContextProps = {
  activeTab: EditUniverseTabs;
  universeData: Universe | null;
  providerRegions: Region[];
  /** True when K8s operator owns this universe and API mutations are blocked. */
  isK8OperatorEditBlocked?: boolean;
  /**
   * True when providerRegions is the last loaded provider set's rather than the current set's:
   * while the current set loads after a provider change, or after its fetch fails. Regions of
   * a just-added provider aren't there yet.
   */
  isProviderRegionsStale?: boolean;
};

export const InitialEditUniverseContextState: EditUniverseContextProps = {
  activeTab: EditUniverseTabs.GENERAL,
  universeData: null,
  providerRegions: [],
  isK8OperatorEditBlocked: false
};

export const EditUniverseContext = createContext<EditUniverseContextProps>(
  InitialEditUniverseContextState
);
