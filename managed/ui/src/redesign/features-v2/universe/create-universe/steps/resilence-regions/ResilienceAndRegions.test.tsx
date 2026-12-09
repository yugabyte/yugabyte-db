/*
 * Unit tests: Resilience and Regions step.
 * Covers validation for Region/AZ/Node fault tolerance, multiple resilience factors,
 * error display, and valid (no-error) paths.
 * Paths align with Figma: error states (create-universe guided mode), defaults, and
 * UI validation flow (region/AZ/node counts, fault tolerance types).
 * Scenarios align with test_cases.json TC001–TC026 (resilience and region pages only).
 *
 * Validation and error-clearing: Tests align with validation on Next
 * (setShowErrorsAfterSubmit(true) + handleSubmit), ValidationSchema (region count,
 * AZ count, node-level single region, NONE), and error clearing when form becomes
 * valid (useEffect in ResilienceAndRegions.tsx); valid-state tests cover "no error when valid".
 */

import { createRef } from 'react';
import { fireEvent, render, screen, waitFor } from '@testing-library/react';
import { QueryClient, QueryClientProvider } from 'react-query';
import { ResilienceAndRegions } from './ResilienceAndRegions';
import { ResilienceAndRegionsSchema } from './ValidationSchema';
import {
  CreateUniverseContext,
  initialCreateUniverseFormState,
  createUniverseFormMethods,
  createUniverseFormProps
} from '../../CreateUniverseContext';
import { FaultToleranceType, ResilienceFormMode, ResilienceType } from './dtos';
import {
  REGIONS_FIELD,
  RESILIENCE_FACTOR,
  FAULT_TOLERANCE_TYPE,
  RESILIENCE_FORM_MODE,
  RESILIENCE_TYPE,
  REPLICATION_FACTOR
} from '../../fields/FieldNames';

vi.mock('react-i18next', () => ({
  useTranslation: () => ({
    t: (key: string) => key,
    i18n: { changeLanguage: () => new Promise(() => {}) }
  }),
  Trans: ({ children }: { children?: React.ReactNode }) => children ?? null
}));

// The multi-provider flag is a runtime config; the multi-provider tests below need it on.
vi.mock('../../helpers/utils', async (importOriginal) => ({
  ...(await importOriginal<typeof import('../../helpers/utils')>()),
  useRuntimeConfigValues: () => ({ enableMultiProviderUi: true, enablePrimaryRf9: false })
}));

vi.mock('@app/redesign/assets/map.svg', () => ({ default: () => null }));
vi.mock('@app/redesign/assets/map_selected.svg', () => ({ default: () => null }));
vi.mock('@app/redesign/assets/flash_transparent.svg', () => ({ default: () => null }));

// Onboarding tip auto-opens and needs YB theme (palette.purple); out of scope for these unit tests.
vi.mock(
  '@app/redesign/features-v2/onboarding/universe-revamp/popovers/GuidedExpertModePopover',
  () => ({
    GuidedExpertModePopover: () => null,
    useGuidedExpertModePopover: () => ({
      open: false,
      anchorRef: { current: null },
      handleOpen: () => undefined,
      handleClose: () => undefined,
      handleClickAway: () => undefined
    })
  })
);

const mockMoveToNextPage = vi.fn();
const mockSaveResilienceAndRegionsSettings = vi.fn();
const mockSaveNodesAvailabilitySettings = vi.fn();
const mockMoveToPreviousPage = vi.fn();
const mockSetResilienceType = vi.fn();

// --- Shared test helpers (modular, reusable) ---

type ZoneLike = { code?: string };
type RegionLike = {
  code?: string;
  name?: string;
  latitude?: number;
  longitude?: number;
  zones?: ZoneLike[];
};

/** Build a single region with optional zone count (for AZ_LEVEL). */
function makeRegion(code: string, zoneCount = 0): RegionLike {
  const zones = Array.from({ length: zoneCount }, (_, i) => ({ code: `${code}-z${i}` }));
  return {
    code,
    name: `Region ${code}`,
    latitude: 0,
    longitude: 0,
    zones
  };
}

/** Build N regions; optionally each with zonesPerRegion zones (for AZ_LEVEL). */
function makeRegions(count: number, zonesPerRegion: number = 0): RegionLike[] {
  return Array.from({ length: count }, (_, i) => makeRegion(`r${i}`, zonesPerRegion));
}

/** Regions with total AZ count = totalZones (one region with that many zones). */
function makeRegionsWithTotalZones(totalZones: number): RegionLike[] {
  if (totalZones <= 0) return [];
  return [makeRegion('r0', totalZones)];
}

function getContextValue(overrides?: {
  faultToleranceType?: FaultToleranceType;
  resilienceFactor?: number;
  regions?: RegionLike[];
  resilienceFormMode?: ResilienceFormMode;
  resilienceType?: ResilienceType;
  generalSettings?: Record<string, unknown>;
  nodesAvailabilitySettings?: (typeof initialCreateUniverseFormState)['nodesAvailabilitySettings'];
}) {
  const state = {
    ...initialCreateUniverseFormState,
    generalSettings: (overrides?.generalSettings ?? { cloud: 'aws' }) as any,
    resilienceAndRegionsSettings: {
      ...initialCreateUniverseFormState.resilienceAndRegionsSettings!,
      [FAULT_TOLERANCE_TYPE]: overrides?.faultToleranceType ?? FaultToleranceType.REGION_LEVEL,
      [RESILIENCE_FACTOR]: overrides?.resilienceFactor ?? 1,
      [RESILIENCE_FORM_MODE]: overrides?.resilienceFormMode ?? ResilienceFormMode.GUIDED,
      [RESILIENCE_TYPE]:
        overrides?.resilienceType ??
        initialCreateUniverseFormState.resilienceAndRegionsSettings![RESILIENCE_TYPE],
      [REGIONS_FIELD]: overrides?.regions ?? []
    },
    nodesAvailabilitySettings:
      overrides?.nodesAvailabilitySettings ??
      initialCreateUniverseFormState.nodesAvailabilitySettings
  };
  const methods = createUniverseFormMethods(state as createUniverseFormProps);
  return [
    state,
    {
      ...methods,
      moveToNextPage: () => mockMoveToNextPage(),
      saveResilienceAndRegionsSettings: (data: any) => mockSaveResilienceAndRegionsSettings(data),
      saveNodesAvailabilitySettings: (data: any) => mockSaveNodesAvailabilitySettings(data),
      moveToPreviousPage: () => mockMoveToPreviousPage(),
      setResilienceType: (t: ResilienceType) => mockSetResilienceType(t)
    }
  ] as any;
}

const queryClient = new QueryClient({
  defaultOptions: { queries: { retry: false } }
});

/** Render Resilience step and trigger Next; use for all tests. */
function renderResilienceAndTriggerNext(contextValue: ReturnType<typeof getContextValue>) {
  const ref = createRef<any>();
  render(
    <QueryClientProvider client={queryClient}>
      <CreateUniverseContext.Provider value={contextValue}>
        <ResilienceAndRegions ref={ref} />
      </CreateUniverseContext.Provider>
    </QueryClientProvider>
  );
  expect(ref.current).toBeTruthy();
  ref.current.onNext();
  return { ref };
}

/** Render Resilience step without triggering Next; for same-session error-clearing tests. */
function renderResilience(contextValue: ReturnType<typeof getContextValue>) {
  const ref = createRef<any>();
  render(
    <QueryClientProvider client={queryClient}>
      <CreateUniverseContext.Provider value={contextValue}>
        <ResilienceAndRegions ref={ref} />
      </CreateUniverseContext.Provider>
    </QueryClientProvider>
  );
  expect(ref.current).toBeTruthy();
  return { ref };
}

// --- Tests ---

describe('ResilienceAndRegions', () => {
  beforeEach(() => {
    vi.clearAllMocks();
  });

  describe('Region Level', () => {
    it('shows region count error when Guided + Region Level and 0 regions and Next is triggered', async () => {
      renderResilienceAndTriggerNext(getContextValue());
      await waitFor(() => {
        expect(screen.getByText('errMsg.regionErrTooFew')).toBeInTheDocument();
      });
    });

    it('shows field-level regions error when Guided + Region Level and 0 regions and Next is triggered', async () => {
      renderResilienceAndTriggerNext(getContextValue());
      await waitFor(() => {
        expect(screen.getByText('errMsg.regions')).toBeInTheDocument();
      });
    });

    it('shows region error for Region Level RF 2 with 0 regions', async () => {
      renderResilienceAndTriggerNext(
        getContextValue({
          faultToleranceType: FaultToleranceType.REGION_LEVEL,
          resilienceFactor: 2,
          regions: []
        })
      );
      await waitFor(() => {
        expect(screen.getByText('errMsg.regionErrTooFew')).toBeInTheDocument();
      });
    });

    it('shows no region error for Region Level RF 2 with 5 regions', async () => {
      renderResilienceAndTriggerNext(
        getContextValue({
          faultToleranceType: FaultToleranceType.REGION_LEVEL,
          resilienceFactor: 2,
          regions: makeRegions(5)
        })
      );
      await waitFor(() => {
        expect(screen.queryByText('errMsg.regionErrExceeds')).not.toBeInTheDocument();
        expect(screen.queryByText('errMsg.regionErrTooFew')).not.toBeInTheDocument();
      });
    });

    it('shows region count error for Region Level RF 2 with more than 5 regions (TC011)', async () => {
      renderResilienceAndTriggerNext(
        getContextValue({
          faultToleranceType: FaultToleranceType.REGION_LEVEL,
          resilienceFactor: 2,
          regions: makeRegions(6)
        })
      );
      await waitFor(() => {
        expect(screen.getByText('errMsg.regionErrExceeds')).toBeInTheDocument();
      });
    });

    it('shows region error for Region Level RF 3 with 0 regions', async () => {
      renderResilienceAndTriggerNext(
        getContextValue({
          faultToleranceType: FaultToleranceType.REGION_LEVEL,
          resilienceFactor: 3,
          regions: []
        })
      );
      await waitFor(() => {
        expect(screen.getByText('errMsg.regionErrTooFew')).toBeInTheDocument();
      });
    });

    it('shows no region error for Region Level RF 3 with 7 regions', async () => {
      renderResilienceAndTriggerNext(
        getContextValue({
          faultToleranceType: FaultToleranceType.REGION_LEVEL,
          resilienceFactor: 3,
          regions: makeRegions(7)
        })
      );
      await waitFor(() => {
        expect(screen.queryByText('errMsg.regionErrExceeds')).not.toBeInTheDocument();
        expect(screen.queryByText('errMsg.regionErrTooFew')).not.toBeInTheDocument();
      });
    });

    it('shows field-level regionFieldRegionsFew when Region Level RF 2 with 1 region (need 5)', async () => {
      renderResilienceAndTriggerNext(
        getContextValue({
          faultToleranceType: FaultToleranceType.REGION_LEVEL,
          resilienceFactor: 2,
          regions: makeRegions(1)
        })
      );
      await waitFor(() => {
        expect(screen.getByText('errMsg.regionFieldRegionsFew')).toBeInTheDocument();
      });
    });
  });

  describe('Availability (AZ_LEVEL)', () => {
    it('shows AZ error for AZ_LEVEL RF 1 with 0 regions', async () => {
      renderResilienceAndTriggerNext(
        getContextValue({
          faultToleranceType: FaultToleranceType.AZ_LEVEL,
          resilienceFactor: 1,
          regions: []
        })
      );
      await waitFor(() => {
        expect(screen.getByText('errMsg.azErrFew')).toBeInTheDocument();
      });
    });

    it('shows AZ error for AZ_LEVEL RF 1 with 2 AZs total', async () => {
      renderResilienceAndTriggerNext(
        getContextValue({
          faultToleranceType: FaultToleranceType.AZ_LEVEL,
          resilienceFactor: 1,
          regions: makeRegionsWithTotalZones(2)
        })
      );
      await waitFor(() => {
        expect(screen.getByText('errMsg.azErrFew')).toBeInTheDocument();
      });
    });

    it('shows no fault-tolerance error for AZ_LEVEL RF 2 with 5 AZs', async () => {
      renderResilienceAndTriggerNext(
        getContextValue({
          faultToleranceType: FaultToleranceType.AZ_LEVEL,
          resilienceFactor: 2,
          regions: makeRegionsWithTotalZones(5)
        })
      );
      await waitFor(() => {
        expect(screen.queryByText('errMsg.azErrFew')).not.toBeInTheDocument();
        expect(screen.queryByText('errMsg.azErrMany')).not.toBeInTheDocument();
      });
    });

    it('shows AZ many error when AZ_LEVEL RF 2 with more regions than required and too few AZs', async () => {
      renderResilienceAndTriggerNext(
        getContextValue({
          faultToleranceType: FaultToleranceType.AZ_LEVEL,
          resilienceFactor: 2,
          regions: makeRegions(6, 0)
        })
      );
      await waitFor(() => {
        expect(screen.getByText('errMsg.azErrMany')).toBeInTheDocument();
      });
    });

    it('shows field-level regionFieldAzFew when AZ_LEVEL RF 2 with 1 zone total (need 5)', async () => {
      renderResilienceAndTriggerNext(
        getContextValue({
          faultToleranceType: FaultToleranceType.AZ_LEVEL,
          resilienceFactor: 2,
          regions: makeRegionsWithTotalZones(1)
        })
      );
      await waitFor(() => {
        expect(screen.getByText('errMsg.regionFieldAzFew')).toBeInTheDocument();
      });
    });
  });

  describe('Nodes (NODE_LEVEL)', () => {
    // UI auto-trims NODE_LEVEL to one region (ResilienceAndRegions effect), so multi-region
    // nodeErr is covered at the schema layer rather than via mount + Next.
    it('schema rejects NODE_LEVEL with more than one region (errMsg.nodeErr)', async () => {
      const schema = ResilienceAndRegionsSchema(((key: string) => key) as any);
      await expect(
        schema.validate({
          ...initialCreateUniverseFormState.resilienceAndRegionsSettings!,
          [FAULT_TOLERANCE_TYPE]: FaultToleranceType.NODE_LEVEL,
          [RESILIENCE_FACTOR]: 1,
          [RESILIENCE_FORM_MODE]: ResilienceFormMode.GUIDED,
          [REGIONS_FIELD]: makeRegions(2)
        })
      ).rejects.toMatchObject({
        inner: expect.arrayContaining([expect.objectContaining({ message: 'errMsg.nodeErr' })])
      });
    });

    it('schema rejects NODE_LEVEL and NONE when disallowNodeAndNone', async () => {
      const schema = ResilienceAndRegionsSchema(((key: string) => key) as any, {
        disallowNodeAndNone: true
      });
      const base = {
        ...initialCreateUniverseFormState.resilienceAndRegionsSettings!,
        [RESILIENCE_FACTOR]: 1,
        [RESILIENCE_FORM_MODE]: ResilienceFormMode.GUIDED,
        [REGIONS_FIELD]: makeRegions(3, 1)
      };
      await expect(
        schema.validate({ ...base, [FAULT_TOLERANCE_TYPE]: FaultToleranceType.NODE_LEVEL })
      ).rejects.toMatchObject({ message: 'errMsg.multiProviderFtDisabled' });
      await expect(
        schema.validate({ ...base, [FAULT_TOLERANCE_TYPE]: FaultToleranceType.NONE })
      ).rejects.toMatchObject({ message: 'errMsg.multiProviderFtDisabled' });
    });

    it('shows no node error for NODE_LEVEL with 1 region', async () => {
      renderResilienceAndTriggerNext(
        getContextValue({
          faultToleranceType: FaultToleranceType.NODE_LEVEL,
          regions: makeRegions(1)
        })
      );
      await waitFor(() => {
        expect(screen.queryByText('errMsg.nodeErr')).not.toBeInTheDocument();
      });
    });
  });

  describe('NONE', () => {
    it('shows no fault-tolerance alert for NONE with 0 regions', async () => {
      renderResilienceAndTriggerNext(
        getContextValue({
          faultToleranceType: FaultToleranceType.NONE,
          regions: []
        })
      );
      await waitFor(() => {
        expect(screen.queryByText('errMsg.regionErrExceeds')).not.toBeInTheDocument();
        expect(screen.queryByText('errMsg.regionErrTooFew')).not.toBeInTheDocument();
        expect(screen.queryByText('errMsg.azErrFew')).not.toBeInTheDocument();
        expect(screen.queryByText('errMsg.nodeErr')).not.toBeInTheDocument();
      });
    });
  });

  describe('Error validation and clearing', () => {
    it('valid Region Level RF 1 with 3 regions does not show region error after Next', async () => {
      renderResilienceAndTriggerNext(
        getContextValue({
          faultToleranceType: FaultToleranceType.REGION_LEVEL,
          resilienceFactor: 1,
          regions: makeRegions(3)
        })
      );
      await waitFor(() => {
        expect(screen.queryByText('errMsg.regionErrExceeds')).not.toBeInTheDocument();
        expect(screen.queryByText('errMsg.regionErrTooFew')).not.toBeInTheDocument();
      });
    });

    it('valid state calls moveToNextPage on Next (persist is via watch, not onNext)', async () => {
      renderResilienceAndTriggerNext(
        getContextValue({
          faultToleranceType: FaultToleranceType.REGION_LEVEL,
          resilienceFactor: 1,
          regions: makeRegions(3)
        })
      );
      await waitFor(() => {
        expect(mockMoveToNextPage).toHaveBeenCalled();
        expect(screen.queryByText('errMsg.regionErrTooFew')).not.toBeInTheDocument();
      });
    });

    it('persists region changes via saveResilienceAndRegionsSettings (watch)', async () => {
      const { ref } = renderResilience(
        getContextValue({
          faultToleranceType: FaultToleranceType.REGION_LEVEL,
          resilienceFactor: 1,
          regions: []
        })
      );
      mockSaveResilienceAndRegionsSettings.mockClear();
      const regions = makeRegions(3);
      ref.current.setValue!(REGIONS_FIELD, regions);
      await waitFor(() => {
        expect(mockSaveResilienceAndRegionsSettings).toHaveBeenCalled();
        const lastCall =
          mockSaveResilienceAndRegionsSettings.mock.calls[
            mockSaveResilienceAndRegionsSettings.mock.calls.length - 1
          ][0];
        expect(lastCall[REGIONS_FIELD]).toHaveLength(3);
      });
    });

    it('flushes saveResilienceAndRegionsSettings on unmount', async () => {
      const { unmount } = render(
        <QueryClientProvider client={queryClient}>
          <CreateUniverseContext.Provider
            value={getContextValue({
              faultToleranceType: FaultToleranceType.REGION_LEVEL,
              resilienceFactor: 1,
              regions: makeRegions(3)
            })}
          >
            <ResilienceAndRegions ref={createRef<any>()} />
          </CreateUniverseContext.Provider>
        </QueryClientProvider>
      );
      mockSaveResilienceAndRegionsSettings.mockClear();
      unmount();
      expect(mockSaveResilienceAndRegionsSettings).toHaveBeenCalled();
      const lastCall =
        mockSaveResilienceAndRegionsSettings.mock.calls[
          mockSaveResilienceAndRegionsSettings.mock.calls.length - 1
        ][0];
      expect(lastCall[REGIONS_FIELD]).toHaveLength(3);
    });

    it('onPrev navigates back without requiring Next', () => {
      const { ref } = renderResilience(
        getContextValue({
          faultToleranceType: FaultToleranceType.REGION_LEVEL,
          resilienceFactor: 1,
          regions: makeRegions(3)
        })
      );
      ref.current.onPrev();
      expect(mockMoveToPreviousPage).toHaveBeenCalled();
    });

    it('does not reset nodesAvailabilitySettings on remount when resilience type is unchanged', () => {
      const contextValue = getContextValue({
        faultToleranceType: FaultToleranceType.REGION_LEVEL,
        resilienceFactor: 1,
        regions: makeRegions(3)
      });
      const { unmount } = render(
        <QueryClientProvider client={queryClient}>
          <CreateUniverseContext.Provider value={contextValue}>
            <ResilienceAndRegions ref={createRef<any>()} />
          </CreateUniverseContext.Provider>
        </QueryClientProvider>
      );
      mockSaveNodesAvailabilitySettings.mockClear();
      unmount();

      render(
        <QueryClientProvider client={queryClient}>
          <CreateUniverseContext.Provider value={contextValue}>
            <ResilienceAndRegions ref={createRef<any>()} />
          </CreateUniverseContext.Provider>
        </QueryClientProvider>
      );

      expect(mockSaveNodesAvailabilitySettings).not.toHaveBeenCalled();
    });

    it('resets nodesAvailabilitySettings when replication factor changes', async () => {
      const { ref } = renderResilience(
        getContextValue({
          faultToleranceType: FaultToleranceType.REGION_LEVEL,
          resilienceFactor: 1,
          regions: makeRegions(3)
        })
      );
      mockSaveNodesAvailabilitySettings.mockClear();
      ref.current.setValue!(RESILIENCE_FACTOR, 3);
      await waitFor(() => {
        expect(mockSaveNodesAvailabilitySettings).toHaveBeenCalledWith(
          initialCreateUniverseFormState.nodesAvailabilitySettings
        );
      });
    });

    it('resets resilienceFactor to 1 when faultToleranceType changes', async () => {
      const { ref } = renderResilience(
        getContextValue({
          faultToleranceType: FaultToleranceType.REGION_LEVEL,
          resilienceFactor: 3,
          regions: makeRegions(3)
        })
      );
      mockSaveResilienceAndRegionsSettings.mockClear();
      ref.current.setValue!(FAULT_TOLERANCE_TYPE, FaultToleranceType.AZ_LEVEL);
      await waitFor(() => {
        const lastCall =
          mockSaveResilienceAndRegionsSettings.mock.calls[
            mockSaveResilienceAndRegionsSettings.mock.calls.length - 1
          ]?.[0];
        expect(lastCall?.[RESILIENCE_FACTOR]).toBe(1);
        expect(lastCall?.[FAULT_TOLERANCE_TYPE]).toBe(FaultToleranceType.AZ_LEVEL);
      });
    });

    it('resets nodesAvailabilitySettings when regions change', async () => {
      const { ref } = renderResilience(
        getContextValue({
          faultToleranceType: FaultToleranceType.REGION_LEVEL,
          resilienceFactor: 1,
          regions: makeRegions(3)
        })
      );
      mockSaveNodesAvailabilitySettings.mockClear();
      ref.current.setValue!(REGIONS_FIELD, makeRegions(2));
      await waitFor(() => {
        expect(mockSaveNodesAvailabilitySettings).toHaveBeenCalledWith(
          initialCreateUniverseFormState.nodesAvailabilitySettings
        );
      });
    });

    it('same-session error clearing: error appears on Next with invalid config, then disappears after setting valid regions', async () => {
      const { ref } = renderResilience(
        getContextValue({
          faultToleranceType: FaultToleranceType.REGION_LEVEL,
          resilienceFactor: 1,
          regions: []
        })
      );
      ref.current.onNext();
      await waitFor(() => {
        expect(screen.getByText('errMsg.regionErrTooFew')).toBeInTheDocument();
      });
      ref.current.setValue!(REGIONS_FIELD, makeRegions(3));
      await waitFor(() => {
        expect(screen.queryByText('errMsg.regionErrExceeds')).not.toBeInTheDocument();
        expect(screen.queryByText('errMsg.regionErrTooFew')).not.toBeInTheDocument();
      });
    });

    it('changing fault tolerance goal hides submit errors until Next again', async () => {
      const { ref } = renderResilience(
        getContextValue({
          faultToleranceType: FaultToleranceType.REGION_LEVEL,
          resilienceFactor: 1,
          regions: makeRegions(4)
        })
      );
      ref.current.onNext();
      await waitFor(() => {
        expect(screen.getByText('errMsg.regionErrExceeds')).toBeInTheDocument();
        expect(screen.getByText('errMsg.regionFieldRegionsFew')).toBeInTheDocument();
      });
      ref.current.setValue!(FAULT_TOLERANCE_TYPE, FaultToleranceType.AZ_LEVEL);
      await waitFor(() => {
        expect(screen.queryByText('errMsg.regionErrExceeds')).not.toBeInTheDocument();
        expect(screen.queryByText('errMsg.regionFieldRegionsFew')).not.toBeInTheDocument();
      });
      ref.current.onNext();
      await waitFor(() => {
        // 4 regions with RF1 AZ-level: too many regions surfaces before AZ count (schema order).
        expect(screen.getByText('errMsg.azErrMany')).toBeInTheDocument();
      });
    });
  });

  describe('nodes clear on mode / placement drivers', () => {
    const seededNodes = {
      availabilityZones: {
        r0: [{ uuid: 'az-0', name: 'Z0', nodeCount: 1, preffered: 1 }],
        r1: [{ uuid: 'az-1', name: 'Z1', nodeCount: 1, preffered: 2 }],
        r2: [{ uuid: 'az-2', name: 'Z2', nodeCount: 1, preffered: 3 }]
      },
      useDedicatedNodes: false,
      [REPLICATION_FACTOR]: 3
    };

    const expectNodesCleared = async () => {
      await waitFor(() => {
        expect(mockSaveNodesAvailabilitySettings).toHaveBeenCalledWith(
          initialCreateUniverseFormState.nodesAvailabilitySettings
        );
      });
    };

    it('C1: guided → expert clears nodes and converts FT degree to RF', async () => {
      renderResilience(
        getContextValue({
          faultToleranceType: FaultToleranceType.AZ_LEVEL,
          resilienceFactor: 1,
          regions: makeRegions(1, 3),
          nodesAvailabilitySettings: seededNodes
        })
      );
      mockSaveNodesAvailabilitySettings.mockClear();
      mockSaveResilienceAndRegionsSettings.mockClear();
      fireEvent.click(screen.getByText('formType.expertMode'));
      await expectNodesCleared();
      await waitFor(() => {
        const last = mockSaveResilienceAndRegionsSettings.mock.calls.at(-1)?.[0];
        expect(last?.[RESILIENCE_FORM_MODE]).toBe(ResilienceFormMode.EXPERT_MODE);
        expect(last?.[RESILIENCE_FACTOR]).toBe(3);
        expect(last?.[FAULT_TOLERANCE_TYPE]).toBe(FaultToleranceType.AZ_LEVEL);
      });
    });

    it('C2: expert → guided (supported) clears nodes and applies guided FT', async () => {
      renderResilience(
        getContextValue({
          faultToleranceType: FaultToleranceType.AZ_LEVEL,
          resilienceFactor: 3,
          regions: makeRegions(3, 1),
          resilienceFormMode: ResilienceFormMode.EXPERT_MODE,
          nodesAvailabilitySettings: seededNodes
        })
      );
      mockSaveNodesAvailabilitySettings.mockClear();
      mockSaveResilienceAndRegionsSettings.mockClear();
      fireEvent.click(screen.getByText('formType.guidedMode'));
      await expectNodesCleared();
      await waitFor(() => {
        const last = mockSaveResilienceAndRegionsSettings.mock.calls.at(-1)?.[0];
        expect(last?.[RESILIENCE_FORM_MODE]).toBe(ResilienceFormMode.GUIDED);
      });
    });

    it('C3: expert → guided (unsupported) shows modal without clearing until confirm', async () => {
      const unevenNodes = {
        availabilityZones: {
          r0: [{ uuid: 'az-0', name: 'Z0', nodeCount: 2, preffered: 1 }],
          r1: [{ uuid: 'az-1', name: 'Z1', nodeCount: 1, preffered: 2 }]
        },
        useDedicatedNodes: false,
        [REPLICATION_FACTOR]: 3
      };
      renderResilience(
        getContextValue({
          faultToleranceType: FaultToleranceType.AZ_LEVEL,
          resilienceFactor: 3,
          regions: makeRegions(2, 1),
          resilienceFormMode: ResilienceFormMode.EXPERT_MODE,
          nodesAvailabilitySettings: unevenNodes
        })
      );
      mockSaveNodesAvailabilitySettings.mockClear();
      fireEvent.click(screen.getByText('formType.guidedMode'));
      await waitFor(() => {
        expect(screen.getByText('title')).toBeInTheDocument();
      });
      expect(mockSaveNodesAvailabilitySettings).not.toHaveBeenCalled();
      fireEvent.click(screen.getByTestId('switch-to-guided-confirm'));
      await expectNodesCleared();
    });

    it.each([
      [
        'rf',
        (ref: { setValue: (n: string, v: unknown) => void }) => ref.setValue(RESILIENCE_FACTOR, 2)
      ],
      [
        'regions',
        (ref: { setValue: (n: string, v: unknown) => void }) =>
          ref.setValue(REGIONS_FIELD, makeRegions(2))
      ],
      [
        'resilienceType',
        (ref: { setValue: (n: string, v: unknown) => void }) =>
          ref.setValue(RESILIENCE_TYPE, ResilienceType.SINGLE_NODE)
      ]
    ] as const)('clears nodes on %s change', async (_kind, mutate) => {
      const { ref } = renderResilience(
        getContextValue({
          faultToleranceType: FaultToleranceType.REGION_LEVEL,
          resilienceFactor: 1,
          regions: makeRegions(3),
          nodesAvailabilitySettings: seededNodes
        })
      );
      mockSaveNodesAvailabilitySettings.mockClear();
      mutate(ref.current!);
      await expectNodesCleared();
    });
  });

  describe('Multi-provider resilience type', () => {
    const multiProviderGeneralSettings = {
      cloud: ['aws', 'gcp'],
      spanAcrossProviders: true,
      providerConfigurations: [
        { uuid: 'prov-aws', code: 'aws', regions: [] },
        { uuid: 'prov-gcp', code: 'gcp', regions: [] }
      ]
    };

    it('hides Regular/Single-Node cards and coerces to Regular', async () => {
      renderResilience(
        getContextValue({
          generalSettings: multiProviderGeneralSettings,
          resilienceType: ResilienceType.SINGLE_NODE,
          faultToleranceType: FaultToleranceType.AZ_LEVEL,
          regions: []
        })
      );

      expect(screen.queryByText('regular')).not.toBeInTheDocument();
      expect(screen.queryByText('singleNode')).not.toBeInTheDocument();
      expect(screen.queryByText('singleNode.caution')).not.toBeInTheDocument();
      // Regular cluster UI (Guided/Expert) remains.
      expect(screen.getByTestId('setup-mode-card')).toBeInTheDocument();

      await waitFor(() => {
        expect(mockSetResilienceType).toHaveBeenCalledWith(ResilienceType.REGULAR);
      });
    });
  });
});
