import { createContext } from 'react';
import { UniverseRespResponse } from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import { RRDatabaseSettingsProps } from './steps/RRDatabaseSettings/dtos';
import { RRInstanceSettingsProps } from './steps';
import { RRRegionsAndAZSettings } from './steps/RRRegionsAndAZ/dtos';
import type { RRInstanceByProvider } from './rrInstanceByProvider';

export interface AddRRContextProps {
  activeStep: number;
  /** Route param `/universes/:uuid/add-read-replica` — used for API and navigation. */
  universeUuid: string;
  instanceSettings?: RRInstanceSettingsProps;
  /**
   * Per-provider hardware, used instead of `instanceSettings` when the multi-provider UI is on and
   * the primary uses provider_specs, the read replica spans providers, or it uses a provider the
   * primary has no nodes on (see usesPerProviderInstances); on edit, only the clouds it adds.
   */
  instanceByProvider?: RRInstanceByProvider;
  databaseSettings?: RRDatabaseSettingsProps;
  universeData?: UniverseRespResponse;
  regionsAndAZ?: RRRegionsAndAZSettings;
  /** Deep clone of initial regions/AZ (from universe or default); used for per-region Undo on existing rows. */
  regionsAndAZBaseline?: RRRegionsAndAZSettings;
  /**
   * The placement as the wizard opened, never spliced: the "no placement changes" check compares
   * against it, and the Placement step remounts when an edit goes on to the Instance step and back.
   */
  regionsAndAZInitial?: RRRegionsAndAZSettings;
  /** True when initial placement was loaded from the existing read-replica cluster (enables per-AZ Undo). */
  readReplicaPlacementFromUniverse?: boolean;
  /** True when editing an existing read replica: show only the placement page and submit from it. */
  isEditPlacementOnly?: boolean;
  /**
   * Editing: the Placement form as it stands places the read replica in a cloud it doesn't use
   * yet, so the wizard adds the Instance step and Next moves to it instead of applying.
   */
  editAddsProvider?: boolean;
}

export enum AddReadReplicaSteps {
  REGIONS_AND_AZ = 1,
  INSTANCE,
  DATABASE,
  REVIEW
}

export const initialAddRRFormState: AddRRContextProps = {
  activeStep: AddReadReplicaSteps.REGIONS_AND_AZ,
  universeUuid: '',
  databaseSettings: { gFlags: [], customizeRRFlags: false }
};

export const AddRRContext = createContext<AddRRContextProps>(initialAddRRFormState);

export const addRRFormMethods = (context: AddRRContextProps) => ({
  initializeDefaultValues: (data: Partial<AddRRContextProps>) => {
    const preserveHardware =
      context.activeStep >= AddReadReplicaSteps.INSTANCE && context.instanceSettings;
    const preserveDatabase =
      context.activeStep >= AddReadReplicaSteps.DATABASE && context.databaseSettings;

    return {
      ...context,
      ...data,
      universeUuid: data.universeUuid ?? context.universeUuid,
      // Preserve wizard progress and in-flight placement when the universe query refetches.
      regionsAndAZ: context.regionsAndAZ ?? data.regionsAndAZ,
      regionsAndAZBaseline: context.regionsAndAZBaseline ?? data.regionsAndAZBaseline,
      regionsAndAZInitial:
        context.regionsAndAZInitial ?? data.regionsAndAZInitial ?? data.regionsAndAZBaseline,
      readReplicaPlacementFromUniverse:
        context.readReplicaPlacementFromUniverse ?? data.readReplicaPlacementFromUniverse,
      activeStep:
        context.activeStep > AddReadReplicaSteps.REGIONS_AND_AZ
          ? context.activeStep
          : (data.activeStep ?? context.activeStep),
      // `...data` would reset hardware/DB on every refetch; keep user edits after those steps.
      instanceSettings: preserveHardware
        ? context.instanceSettings
        : (data.instanceSettings ?? context.instanceSettings),
      instanceByProvider: context.instanceByProvider,
      databaseSettings: preserveDatabase
        ? context.databaseSettings
        : (data.databaseSettings ?? context.databaseSettings)
    };
  },
  setActiveStep: (step: number) => ({
    ...context,
    activeStep: step
  }),
  moveToNextPage: () => ({
    ...context,
    activeStep: context.activeStep + 1
  }),
  moveToPreviousPage: () => ({
    ...context,
    activeStep: Math.max(context.activeStep - 1, 1)
  }),
  setUniverseData: (universeData: UniverseRespResponse) => ({
    ...context,
    universeData
  }),
  saveInstanceSettings: (data: RRInstanceSettingsProps) => ({
    ...context,
    instanceSettings: data
  }),
  saveInstanceByProvider: (data: RRInstanceByProvider | undefined) => ({
    ...context,
    instanceByProvider: data
  }),
  setEditAddsProvider: (editAddsProvider: boolean) => ({
    ...context,
    editAddsProvider
  }),
  saveDatabaseSettings: (data: RRDatabaseSettingsProps) => ({
    ...context,
    databaseSettings: data
  }),
  saveRegionsAndAZSettings: (data: RRRegionsAndAZSettings) => ({
    ...context,
    regionsAndAZ: data
  }),
  /** Keeps baseline rows aligned with form rows when removing a region (indices stay stable). */
  spliceRegionsAndAZBaseline: (index: number) => {
    const baseline = context.regionsAndAZBaseline;
    if (!baseline?.regions?.length || index < 0 || index >= baseline.regions.length) {
      return context;
    }
    return {
      ...context,
      regionsAndAZBaseline: {
        regions: baseline.regions.filter((_, i) => i !== index)
      }
    };
  }
});

export type AddRRContextMethods = [AddRRContextProps, ReturnType<typeof addRRFormMethods>];

export type StepsRef = {
  onNext: () => Promise<void>;
  onPrev: () => void;
};
