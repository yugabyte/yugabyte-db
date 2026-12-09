/*
 * Created on Tue Mar 25 2025
 *
 * Copyright 2021 YugabyteDB, Inc. and Contributors
 * Licensed under the Polyform Free Trial License 1.0.0 (the "License")
 * You may not use this file except in compliance with the License. You may obtain a copy of the License at
 * http://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt
 */

import { useRuntimeConfigValues } from '@app/redesign/features-v2/universe/create-universe/helpers/utils';
import {
  forwardRef,
  useCallback,
  useContext,
  useEffect,
  useImperativeHandle,
  useMemo,
  useRef,
  useState
} from 'react';
import { useMount } from 'react-use';
import { Trans, useTranslation } from 'react-i18next';
import { FormProvider, useForm } from 'react-hook-form';
import { yupResolver } from '@hookform/resolvers/yup';
import {
  AlertVariant,
  mui,
  YBAlert,
  YBButtonGroup,
  YBSmartStatus,
  StatusType,
  IconPosition
} from '@yugabyte-ui-library/core';
import { ResilienceTypeField } from '../../fields';
import { GuidedMode, ExpertMode, RegionSelection } from './index';
import { SwitchToGuidedConfirmModal } from './SwitchToGuidedConfirmModal';
import { ResilienceAndRegionsSchema } from './ValidationSchema';
import {
  computeResilienceTypeFromProvider,
  getAZCount,
  getFaultToleranceNeeded,
  isCurrentConfigSupportedByGuidedMode,
  getGuidedNodesStepReplicationFactor
} from '../../CreateUniverseUtils';
import {
  CreateUniverseContext,
  CreateUniverseContextMethods,
  initialCreateUniverseFormState,
  StepsRef
} from '../../CreateUniverseContext';
import { usePersistStepFormValues } from '../../helpers/persistStepFormValues';
import {
  FaultToleranceType,
  ResilienceAndRegionsProps,
  ResilienceFormMode,
  ResilienceType
} from './dtos';
import {
  FAULT_TOLERANCE_TYPE,
  REGIONS_BY_PROVIDER,
  REGIONS_FIELD,
  RESILIENCE_FACTOR,
  RESILIENCE_FORM_MODE,
  RESILIENCE_TYPE
} from '../../fields/FieldNames';
import {
  GuidedExpertModePopover,
  useGuidedExpertModePopover
} from '@app/redesign/features-v2/onboarding/universe-revamp/popovers/GuidedExpertModePopover';

//icons
import MapIcon from '@app/redesign/assets/map.svg';
import MapIconSelected from '@app/redesign/assets/map_selected.svg';
import MapDisabled from '@app/redesign/assets/map_disabled.svg';
import CommandIcon from '@app/redesign/assets/guided-expert-mode/command.svg';
import CommandIconSelected from '@app/redesign/assets/guided-expert-mode/command-selected.svg';
import Flash from '@app/redesign/assets/flash_transparent.svg';
import {
  getPrimaryProvider,
  getProviderConfigurations,
  isMultiProvider
} from '../../helpers/providerConfigurations';
import {
  buildPlacementsByProvider,
  flattenRegionsByProvider,
  isMultiProviderPlacement,
  regionsByProviderFromPlacements
} from '../../helpers/placementsByProvider';

const { Collapse, styled, Box, Link, Typography } = mui;

const StyledHelpText = styled('div')(({ theme }) => ({
  padding: '16px 24px',
  display: 'flex',
  gap: '8px',
  color: theme.palette.grey[700],
  fontSize: '13px',
  fontWeight: 400,
  borderRadius: '8px',
  border: `1px solid ${theme.palette.grey[200]}`,
  alignItems: 'center',
  '& > a': {
    color: theme.palette.grey[700],
    textDecoration: 'underline',
    cursor: 'pointer'
  }
}));

const SetupModeCard = styled(Box)(({ theme }) => ({
  display: 'flex',
  alignItems: 'center',
  justifyContent: 'space-between',
  gap: '16px',
  width: '100%',
  height: '88px',
  padding: '24px 16px',
  borderRadius: '8px',
  border: `1px solid ${theme.palette.grey[300]}`,
  backgroundColor: '#F7F9FB',
  boxSizing: 'border-box'
}));

const SetupModeCopy = styled(Box)(() => ({
  display: 'flex',
  flexDirection: 'column',
  gap: '8px',
  minWidth: 0,
  flex: 1
}));

const SetupModeTitle = styled(Typography)(({ theme }) => ({
  fontSize: 15,
  fontWeight: 600,
  lineHeight: '16px',
  color: theme.palette.grey[900]
}));

const SetupModeDescription = styled(Typography)(({ theme }) => ({
  fontSize: 13,
  fontWeight: 400,
  lineHeight: '16px',
  color: theme.palette.grey[900],
  display: 'flex',
  flexWrap: 'wrap',
  alignItems: 'flex-start',
  gap: '4px'
}));

const SetupModeLearnMore = styled(Link)(({ theme }) => ({
  fontSize: 13,
  fontWeight: 400,
  lineHeight: '16px',
  color: theme.palette.grey[900],
  textDecoration: 'underline',
  cursor: 'pointer',
  whiteSpace: 'nowrap',
  border: 'none',
  background: 'none',
  padding: 0,
  fontFamily: 'inherit',
  '&:hover': {
    color: theme.palette.grey[900],
    textDecoration: 'underline'
  }
}));

export const ResilienceAndRegions = forwardRef<
  StepsRef,
  { isGeoPartition?: boolean; hideHelpText?: boolean; disableGuidedMode?: boolean }
>(({ isGeoPartition = false, hideHelpText = false, disableGuidedMode = false }, forwardRef) => {
  const [
    { generalSettings, resilienceAndRegionsSettings, nodesAvailabilitySettings, placementsByProvider },
    {
      moveToPreviousPage,
      saveResilienceAndRegionsSettings,
      saveNodesAvailabilitySettings,
      saveNodesByProvider,
      savePlacementsByProvider,
      moveToNextPage,
      setResilienceType
    }
  ] = useContext(CreateUniverseContext) as unknown as CreateUniverseContextMethods;

  const { t } = useTranslation('translation', {
    keyPrefix: 'createUniverseV2.resilienceAndRegions'
  });

  const {
    open: isGuidedExpertModePopoverOpen,
    anchorRef: guidedExpertModeAnchorRef,
    handleOpen: handleGuidedExpertModePopoverOpen,
    handleClose: handleGuidedExpertModePopoverClose,
    handleClickAway: handleGuidedExpertModePopoverClickAway
  } = useGuidedExpertModePopover();

  const providers = getProviderConfigurations(generalSettings);
  const { enableMultiProviderUi } = useRuntimeConfigValues();
  const multiProvider = enableMultiProviderUi && isMultiProvider(generalSettings);

  const savedResilience =
    resilienceAndRegionsSettings ?? initialCreateUniverseFormState.resilienceAndRegionsSettings!;
  const savedFt = savedResilience[FAULT_TOLERANCE_TYPE];
  const formDefaultValues: ResilienceAndRegionsProps = {
    ...savedResilience,
    // Multi-provider only supports a regular cluster (no single-node path).
    [RESILIENCE_TYPE]: multiProvider
      ? ResilienceType.REGULAR
      : savedResilience[RESILIENCE_TYPE],
    [FAULT_TOLERANCE_TYPE]:
      multiProvider &&
      (savedFt === FaultToleranceType.NODE_LEVEL || savedFt === FaultToleranceType.NONE)
        ? FaultToleranceType.AZ_LEVEL
        : savedFt,
    ...(multiProvider
      ? {
          [REGIONS_FIELD]: [],
          [REGIONS_BY_PROVIDER]: regionsByProviderFromPlacements(placementsByProvider, providers)
        }
      : { [REGIONS_BY_PROVIDER]: undefined })
  };

  const methods = useForm<ResilienceAndRegionsProps>({
    defaultValues: formDefaultValues,
    resolver: yupResolver(ResilienceAndRegionsSchema(t, { disallowNodeAndNone: multiProvider }))
  });

  const persistResilience = useCallback(
    (data: ResilienceAndRegionsProps) => {
      const { [REGIONS_BY_PROVIDER]: regionsByProvider, ...rest } = data;
      if (isMultiProviderPlacement(enableMultiProviderUi, generalSettings, data[RESILIENCE_FORM_MODE])) {
        savePlacementsByProvider?.(buildPlacementsByProvider(regionsByProvider ?? {}, providers));
        saveResilienceAndRegionsSettings({
          ...rest,
          [REGIONS_FIELD]: []
        });
        return;
      }
      savePlacementsByProvider?.({});
      saveResilienceAndRegionsSettings(rest);
    },
    [
      enableMultiProviderUi,
      generalSettings,
      providers,
      savePlacementsByProvider,
      saveResilienceAndRegionsSettings
    ]
  );

  usePersistStepFormValues(methods.watch, methods.getValues, persistResilience);

  const { watch, trigger, clearErrors } = methods;

  const formMode = watch(RESILIENCE_FORM_MODE);
  const regionsByProviderWatch = watch(REGIONS_BY_PROVIDER);
  const singularRegions = watch(REGIONS_FIELD);
  // Memoize: flattenRegionsByProvider returns a new array each call; using that in
  // effect deps re-fires trigger() after every validation → infinite loop / freeze.
  const regions = useMemo(
    () =>
      isMultiProviderPlacement(enableMultiProviderUi, generalSettings, formMode)
        ? flattenRegionsByProvider(regionsByProviderWatch)
        : singularRegions ?? [],
    [enableMultiProviderUi, generalSettings, formMode, regionsByProviderWatch, singularRegions]
  );
  const regionSelectionKey = useMemo(
    () =>
      (regions ?? [])
        .map((r) => `${r.providerUuid ?? ''}:${r.uuid ?? r.code}`)
        .sort()
        .join('|'),
    [regions]
  );
  const resilienceFactor = watch(RESILIENCE_FACTOR);
  const faultToleranceType = watch(FAULT_TOLERANCE_TYPE);
  const faultToleranceForRegion = getFaultToleranceNeeded(resilienceFactor);
  const faultToleranceforAz = getFaultToleranceNeeded(resilienceFactor);
  const resilienceType = watch(RESILIENCE_TYPE);

  const availabilityZoneCount = regions.reduce((acc, region) => {
    return acc + region.zones?.length;
  }, 0);

  const { errors, isSubmitted } = methods.formState;
  const [showErrorsAfterSubmit, setShowErrorsAfterSubmit] = useState(false);
  const [showSwitchToGuidedModal, setShowSwitchToGuidedModal] = useState(false);
  const [modeButtonGroupKey, setModeButtonGroupKey] = useState(0);

  const resetNodesPlacement = useCallback(() => {
    saveNodesAvailabilitySettings(initialCreateUniverseFormState.nodesAvailabilitySettings!);
    saveNodesByProvider?.({});
  }, [saveNodesAvailabilitySettings, saveNodesByProvider]);

  const resetModeButtonGroupSelection = () => {
    setModeButtonGroupKey((key) => key + 1);
  };

  const switchToGuided = () => {
    methods.setValue(RESILIENCE_FORM_MODE, ResilienceFormMode.GUIDED, {
      shouldValidate: true
    });
  };

  const applyGuidedConversion = (result: {
    resilienceFactor: number;
    faultToleranceType: FaultToleranceType;
  }) => {
    // Switch mode first (may convert a stale synced RF via the formMode effect), then apply
    // the authoritative guided FT values from isCurrentConfigSupportedByGuidedMode.
    switchToGuided();
    methods.setValue(FAULT_TOLERANCE_TYPE, result.faultToleranceType, { shouldValidate: true });
    methods.setValue(RESILIENCE_FACTOR, result.resilienceFactor, { shouldValidate: true });
  };

  const resetToGuidedDefaults = () => {
    methods.setValue(REGIONS_FIELD, [], { shouldValidate: true });
    const provider = getPrimaryProvider(generalSettings);
    if (provider) {
      const defaults = computeResilienceTypeFromProvider(provider);
      methods.setValue(FAULT_TOLERANCE_TYPE, defaults[FAULT_TOLERANCE_TYPE], {
        shouldValidate: true
      });
      methods.setValue(RESILIENCE_FACTOR, defaults[RESILIENCE_FACTOR], { shouldValidate: true });
    } else {
      methods.setValue(
        FAULT_TOLERANCE_TYPE,
        initialCreateUniverseFormState.resilienceAndRegionsSettings![FAULT_TOLERANCE_TYPE],
        { shouldValidate: true }
      );
      methods.setValue(
        RESILIENCE_FACTOR,
        initialCreateUniverseFormState.resilienceAndRegionsSettings![RESILIENCE_FACTOR],
        { shouldValidate: true }
      );
    }
    switchToGuided();
  };

  const handleGuidedModeClick = () => {
    if (formMode !== ResilienceFormMode.EXPERT_MODE || disableGuidedMode) {
      switchToGuided();
      return;
    }

    // Nodes & Availability not configured yet — no placement to reset; switch freely.
    if (getAZCount(nodesAvailabilitySettings?.availabilityZones ?? {}) === 0) {
      switchToGuided();
      return;
    }

    const guidedSupport = isCurrentConfigSupportedByGuidedMode(
      methods.getValues(),
      nodesAvailabilitySettings
    );

    if (!guidedSupport.isSupported) {
      setShowSwitchToGuidedModal(true);
      resetModeButtonGroupSelection();
      return;
    }

    applyGuidedConversion(guidedSupport);
  };

  const prevResilienceTypeRef = useRef<ResilienceType | null>(null);

  useEffect(() => {
    setResilienceType(resilienceType);

    if (prevResilienceTypeRef.current === null) {
      prevResilienceTypeRef.current = resilienceType;
      return;
    }
    if (prevResilienceTypeRef.current === resilienceType) {
      return;
    }
    prevResilienceTypeRef.current = resilienceType;

    // Reset nodes only when resilience type actually changes (not on remount).
    resetNodesPlacement();
  }, [resilienceType, resetNodesPlacement]);

  const prevFormModeRef = useRef<ResilienceFormMode | null>(null);

  useEffect(() => {
    if (prevFormModeRef.current === null) {
      prevFormModeRef.current = formMode;
      return;
    }
    if (prevFormModeRef.current === formMode) {
      return;
    }
    prevFormModeRef.current = formMode;

    resetNodesPlacement();

    if (formMode === ResilienceFormMode.EXPERT_MODE) {
      const ft = methods.getValues(FAULT_TOLERANCE_TYPE);
      const factor = methods.getValues(RESILIENCE_FACTOR);
      const nextFt =
        ft === FaultToleranceType.NODE_LEVEL || ft === FaultToleranceType.NONE
          ? FaultToleranceType.AZ_LEVEL
          : ft;
      // Guided stores FT degree; expert stores raw RF (mirror RF→FT when entering guided).
      const nextRf = getGuidedNodesStepReplicationFactor(ft, factor);
      methods.setValue(FAULT_TOLERANCE_TYPE, nextFt, { shouldValidate: true });
      methods.setValue(RESILIENCE_FACTOR, nextRf, { shouldValidate: true });
      persistResilience({
        ...methods.getValues(),
        [FAULT_TOLERANCE_TYPE]: nextFt,
        [RESILIENCE_FACTOR]: nextRf
      });
    }
  }, [formMode, methods, resetNodesPlacement, persistResilience]);

  // RF / FT / region selection drive node placement. Clear stale nodesAndAvailability so the Nodes
  // step rebuilds from the new resilience settings (same as resilience-type / form-mode resets).
  const prevPlacementDriversRef = useRef<{
    resilienceFactor: number;
    regionSignature: string;
    faultToleranceType: string;
  } | null>(null);

  useEffect(() => {
    const next = {
      resilienceFactor,
      regionSignature: regionSelectionKey,
      faultToleranceType
    };
    if (prevPlacementDriversRef.current === null) {
      prevPlacementDriversRef.current = next;
      return;
    }
    const prev = prevPlacementDriversRef.current;
    if (
      prev.resilienceFactor === next.resilienceFactor &&
      prev.regionSignature === next.regionSignature &&
      prev.faultToleranceType === next.faultToleranceType
    ) {
      return;
    }
    prevPlacementDriversRef.current = next;
    resetNodesPlacement();
  }, [resilienceFactor, regionSelectionKey, faultToleranceType, resetNodesPlacement]);

  // When guided/expert mode, fault tolerance type, RF, or resilience type changes, hide submit
  // errors until the user clicks Next again (do not carry forward stale validation UI).
  const resilienceGoalRef = useRef<{
    formMode: ResilienceFormMode;
    faultToleranceType: string;
    resilienceFactor: number;
    resilienceType: ResilienceType;
  } | null>(null);

  useEffect(() => {
    const next = {
      formMode,
      faultToleranceType,
      resilienceFactor,
      resilienceType
    };
    if (resilienceGoalRef.current === null) {
      resilienceGoalRef.current = next;
      return;
    }
    const prev = resilienceGoalRef.current;
    const goalChanged =
      prev.formMode !== next.formMode ||
      prev.faultToleranceType !== next.faultToleranceType ||
      prev.resilienceFactor !== next.resilienceFactor ||
      prev.resilienceType !== next.resilienceType;
    if (goalChanged) {
      setShowErrorsAfterSubmit(false);
      clearErrors();
      resilienceGoalRef.current = next;
    }
  }, [formMode, faultToleranceType, resilienceFactor, resilienceType, clearErrors]);

  // Re-validate when regions change after submit; when form becomes valid, hide errors without another Next.
  // Depend on regionSelectionKey (content), not regions (reference) — see memo note above.
  useEffect(() => {
    if (isSubmitted) {
      trigger().then((isValid) => {
        if (isValid) setShowErrorsAfterSubmit(false);
      });
    }
  }, [regionSelectionKey, isSubmitted, trigger]);

  useImperativeHandle(
    forwardRef,
    () => ({
      onNext: () => {
        setShowErrorsAfterSubmit(true);
        return methods.handleSubmit(() => {
          moveToNextPage();
        })();
      },
      onPrev: () => {
        moveToPreviousPage();
      },
      setValue: methods.setValue as (name: string, value: unknown) => void
    }),
    [methods]
  );

  useMount(() => {
    if (regions.length !== 0) return;

    const provider = getPrimaryProvider(generalSettings);
    if (!isGeoPartition && provider) {
      const computedFaultToleranceType = computeResilienceTypeFromProvider(provider);
      methods.setValue(FAULT_TOLERANCE_TYPE, computedFaultToleranceType[FAULT_TOLERANCE_TYPE]);
      methods.setValue(RESILIENCE_FACTOR, computedFaultToleranceType[RESILIENCE_FACTOR]);
    }
  });

  useEffect(() => {
    // Expert mode may sync raw RF (3/5/7) into resilienceFactor. When landing in guided,
    // convert that RF to a guided outage degree (1–3) instead of clamping to 3.
    if (formMode === ResilienceFormMode.GUIDED && resilienceFactor > 3) {
      methods.setValue(
        RESILIENCE_FACTOR,
        Math.min(3, Math.max(0, Math.floor((resilienceFactor - 1) / 2))),
        { shouldValidate: true }
      );
    }

    // in free form mode, replication factor should always be odd
    if (formMode === ResilienceFormMode.EXPERT_MODE && resilienceFactor % 2 === 0) {
      methods.setValue(RESILIENCE_FACTOR, resilienceFactor + 1, { shouldValidate: true });
    }
  }, [formMode]);

  const prevFaultToleranceTypeRef = useRef(faultToleranceType);

  useEffect(() => {
    if (multiProvider && resilienceType !== ResilienceType.REGULAR) {
      methods.setValue(RESILIENCE_TYPE, ResilienceType.REGULAR, { shouldValidate: true });
    }
  }, [multiProvider, resilienceType, methods]);

  useEffect(() => {
    if (
      multiProvider &&
      (faultToleranceType === FaultToleranceType.NODE_LEVEL ||
        faultToleranceType === FaultToleranceType.NONE)
    ) {
      prevFaultToleranceTypeRef.current = FaultToleranceType.AZ_LEVEL;
      methods.setValue(FAULT_TOLERANCE_TYPE, FaultToleranceType.AZ_LEVEL, { shouldValidate: true });
      return;
    }
    if (prevFaultToleranceTypeRef.current !== faultToleranceType) {
      prevFaultToleranceTypeRef.current = faultToleranceType;
      methods.setValue(RESILIENCE_FACTOR, 1, { shouldValidate: true });
    } else if (faultToleranceType === FaultToleranceType.NONE && resilienceFactor > 1) {
      methods.setValue(RESILIENCE_FACTOR, 1, { shouldValidate: true });
    }
    // NONE / NODE_LEVEL UI is single-region; keep stored regions in sync with the autocomplete.
    if (
      faultToleranceType === FaultToleranceType.NONE ||
      faultToleranceType === FaultToleranceType.NODE_LEVEL
    ) {
      const current = methods.getValues(REGIONS_FIELD) ?? [];
      if (current.length > 1) {
        methods.setValue(REGIONS_FIELD, [current[0]], { shouldValidate: true });
      }
    }
  }, [faultToleranceType, resilienceFactor, multiProvider, methods]);

  return (
    <FormProvider {...methods}>
      {!isGeoPartition && !multiProvider && (
        <ResilienceTypeField<ResilienceAndRegionsProps> name="resilienceType" />
      )}
      {resilienceType === ResilienceType.SINGLE_NODE && (
        <Collapse in={resilienceType === ResilienceType.SINGLE_NODE}>
          <Box
            sx={{
              display: 'flex',
              flexDirection: 'row',
              gap: '8px',
              alignItems: 'center',
              color: '#4E5F6D',
              marginTop: '-8px'
            }}
          >
            <YBSmartStatus
              type={StatusType.WARNING}
              label={t('singleNode.caution')}
              iconPosition={IconPosition.NONE}
            />
            {t('singleNode.cautionMsg')}
          </Box>
        </Collapse>
      )}
      {resilienceType === ResilienceType.REGULAR && (
        <>
          <SetupModeCard data-testid="setup-mode-card">
            <SetupModeCopy>
              <SetupModeTitle>
                {multiProvider ? t('configurationMode.title') : t('setupMode.title')}
              </SetupModeTitle>
              <SetupModeDescription>
                <span>
                  {multiProvider
                    ? t('configurationMode.description')
                    : t('setupMode.description')}
                </span>
                {!multiProvider && (
                  <SetupModeLearnMore
                    component="button"
                    type="button"
                    onClick={(event) => {
                      event.preventDefault();
                      event.stopPropagation();
                      handleGuidedExpertModePopoverOpen();
                    }}
                  >
                    {t('setupMode.learnMore')}
                  </SetupModeLearnMore>
                )}
              </SetupModeDescription>
            </SetupModeCopy>
            <span ref={guidedExpertModeAnchorRef} style={{ display: 'inline-flex', flexShrink: 0 }}>
              <YBButtonGroup
                key={modeButtonGroupKey}
                size="large"
                dataTestId="yb-button-group-multiselect-normal"
                value={formMode}
                buttons={[
                  {
                    value: ResilienceFormMode.GUIDED,
                    label: t('formType.guidedMode'),
                    icon: disableGuidedMode ? (
                      <MapDisabled />
                    ) : formMode === ResilienceFormMode.GUIDED ? (
                      <MapIconSelected />
                    ) : (
                      <MapIcon />
                    ),
                    onClick: handleGuidedModeClick,
                    buttonProps: {
                      dataTestId: 'guided-mode-button',
                      disabled: disableGuidedMode
                    },
                    tooltip: disableGuidedMode ? t('guidedModeNotSupported') : undefined
                  },
                  {
                    value: ResilienceFormMode.EXPERT_MODE,
                    label: t('formType.expertMode'),
                    icon:
                      formMode === ResilienceFormMode.EXPERT_MODE ? (
                        <CommandIconSelected />
                      ) : (
                        <CommandIcon />
                      ),
                    onClick: () => {
                      methods.setValue(RESILIENCE_FORM_MODE, ResilienceFormMode.EXPERT_MODE, {
                        shouldValidate: true
                      });
                    },
                    buttonProps: {
                      dataTestId: 'expert-mode-button'
                    }
                  }
                ]}
              />
            </span>
            <GuidedExpertModePopover
              open={isGuidedExpertModePopoverOpen}
              anchorRef={guidedExpertModeAnchorRef}
              onClose={handleGuidedExpertModePopoverClose}
              onClickAway={handleGuidedExpertModePopoverClickAway}
            />
          </SetupModeCard>
          {formMode === ResilienceFormMode.GUIDED ? <GuidedMode /> : <ExpertMode />}
        </>
      )}
      <RegionSelection showErrorsAfterSubmit={showErrorsAfterSubmit} />
      {!hideHelpText && (
        <StyledHelpText>
          <Flash />
          <Trans
            t={t}
            i18nKey="helpText"
            components={{
              a: (
                <a
                  href="https://docs.yugabyte.com/stable/yugabyte-platform/create-deployments/read-replicas/"
                  target="_blank"
                  rel="noopener noreferrer"
                />
              ),
              b: (
                <a
                  href="https://docs.yugabyte.com/stable/explore/multi-region-deployments/row-level-geo-partitioning/"
                  target="_blank"
                  rel="noopener noreferrer"
                />
              )
            }}
          />
        </StyledHelpText>
      )}
      {showErrorsAfterSubmit && errors?.faultToleranceType?.message && (
        <div>
          <YBAlert
            open
            variant={AlertVariant.Error}
            text={
              <Trans
                t={t}
                i18nKey={errors?.faultToleranceType?.message}
                components={{ b: <b /> }}
                values={{
                  selected_regions: regions.length,
                  required_regions: faultToleranceForRegion,
                  availability_zone: availabilityZoneCount,
                  required_zones: faultToleranceforAz
                }}
              >
                {errors.faultToleranceType.message}
              </Trans>
            }
          />
        </div>
      )}
      <SwitchToGuidedConfirmModal
        open={showSwitchToGuidedModal}
        onClose={() => {
          setShowSwitchToGuidedModal(false);
          resetModeButtonGroupSelection();
        }}
        onSubmit={() => {
          setShowSwitchToGuidedModal(false);
          resetToGuidedDefaults();
        }}
      />
    </FormProvider>
  );
});

ResilienceAndRegions.displayName = 'ResilienceAndRegions';
