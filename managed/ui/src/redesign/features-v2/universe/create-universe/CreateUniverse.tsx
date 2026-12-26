/*
 * Created on Mon Mar 24 2025
 *
 * Copyright 2021 YugabyteDB, Inc. and Contributors
 * Licensed under the Polyform Free Trial License 1.0.0 (the "License")
 * You may not use this file except in compliance with the License. You may obtain a copy of the License at
 * http://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt
 */

import { useRuntimeConfigValues } from './helpers/utils';
import { useEffect, useMemo, useRef, useState } from 'react';
import { useSelector } from 'react-redux';
import { useMethods } from 'react-use';
import { useQuery } from 'react-query';
import { useTranslation } from 'react-i18next';
import { YBMultiLevelStepper, YBTooltip, mui, yba } from '@yugabyte-ui-library/core';
import { YBLoadingCircleIcon } from '@app/components/common/indicators';
import { CreateUniverseBreadCrumb } from './CreateUniverseBreadCrumb';
import AuthenticatedArea from '@app/pages/AuthenticatedArea';
import SwitchCreateUniverseSteps from './SwitchCreateUniverseSteps';
import { getCreateUniverseSteps } from './CreateUniverseUtils';
import {
  CreateUniverseContext,
  CreateUniverseSteps,
  createUniverseFormMethods,
  createUniverseFormProps,
  initialCreateUniverseFormState,
  StepsRef
} from './CreateUniverseContext';
import { CloudType } from '@app/redesign/helpers/dtos';
import {
  CREATE_UNIVERSE_DB_VERSIONS_QUERY_KEY,
  CREATE_UNIVERSE_PROVIDERS_QUERY_KEY,
  fetchCreateUniverseDbVersions,
  fetchCreateUniverseProviders
} from './helpers/generalSettingsDefaults';
import { resolveCreateUniverseFormMode } from './helpers/createUniverseFormModePreference';
import { RESILIENCE_FORM_MODE } from './fields/FieldNames';
//style imports
import './styles/override.css';

import YBLogo from '../../../assets/yb_logo.svg';
import Close from '../../../assets/close rounded.svg';
import { CircularProgress } from '@material-ui/core';
import {
  getPrimaryProvider,
  isMultiProvider,
  isSpanWithoutMultipleProviders,
  isSpanWithMissingProviderConfig
} from './helpers/providerConfigurations';
import { areAllProvidersInstanceConfigured } from './helpers/instanceByProvider';

const { YBButton } = yba;

const { Grid2: Grid, Typography, Box, styled } = mui;

/** Absorbs a physical double-click when validation fails and activeStep does not change. */
const NAVIGATION_UNLOCK_FALLBACK_MS = 300;

const CreateUniverseRoot = styled('div')(() => ({
  '& .full-height-container': {
    backgroundColor: '#fff !important',
    display: 'flex',
    height: '100vh',
    width: '100%',
    flexDirection: 'column',
    position: 'relative',
    overflow: 'hidden'
  }
}));

const CreateHeader = styled('div')(() => ({
  display: 'flex',
  flexDirection: 'row',
  padding: '8px 24px 8px 20px',
  height: '64px',
  backgroundColor: '#1E154B',
  alignItems: 'center',
  justifyContent: 'space-between',
  minWidth: '1200px'
}));

function buildInitialFormState(settings?: Record<string, unknown> | null): createUniverseFormProps {
  const resilienceFormMode = resolveCreateUniverseFormMode(settings);
  return {
    ...initialCreateUniverseFormState,
    resilienceAndRegionsSettings: {
      ...initialCreateUniverseFormState.resilienceAndRegionsSettings!,
      [RESILIENCE_FORM_MODE]: resilienceFormMode
    }
  };
}

export function CreateUniverse() {
  const { t } = useTranslation('translation', { keyPrefix: 'createUniverseV2.steps' });
  const userSettings = useSelector(
    (state: any) => state.customer.currentUser?.data?.settings as Record<string, unknown> | null
  );
  // Seed once from profile available at mount; never late-overwrite if settings arrive later.
  const [initialFormState] = useState(() => buildInitialFormState(userSettings));
  const restoreContextData = useMethods(createUniverseFormMethods, initialFormState);
  const [
    { activeStep, resilienceType, generalSettings, instanceByProvider, nodesAvailabilitySettings }
  ] = restoreContextData;
  const isK8s =
    generalSettings?.cloud === CloudType.kubernetes ||
    getPrimaryProvider(generalSettings)?.code === CloudType.kubernetes;
  const { enableMultiProviderUi } = useRuntimeConfigValues();
  const multiHardwareIncomplete =
    activeStep === CreateUniverseSteps.INSTANCE &&
    enableMultiProviderUi &&
    isMultiProvider(generalSettings) &&
    !areAllProvidersInstanceConfigured(
      generalSettings?.providerConfigurations ?? [],
      instanceByProvider,
      !!nodesAvailabilitySettings?.useDedicatedNodes
    );
  const onGeneralWithSpan =
    activeStep === CreateUniverseSteps.GENERAL_SETTINGS && enableMultiProviderUi;
  const spanMissingConfig = onGeneralWithSpan && isSpanWithMissingProviderConfig(generalSettings);
  const spanNeedsMoreProviders =
    spanMissingConfig || (onGeneralWithSpan && isSpanWithoutMultipleProviders(generalSettings));
  const steps = useMemo(
    () => getCreateUniverseSteps(t, resilienceType, isK8s, false),
    [t, resilienceType, isK8s]
  );
  const totalSteps = steps.reduce((count, group) => count + group.subSteps.length, 0);
  const currentStepRef = useRef<StepsRef>(null);
  // Sync lock prevents double-click from advancing activeStep twice before React re-renders.
  const isNavigatingRef = useRef(false);
  const navigationUnlockTimeoutRef = useRef<ReturnType<typeof setTimeout> | null>(null);
  const [isNavigating, setIsNavigating] = useState(false);

  const clearNavigationLock = () => {
    if (navigationUnlockTimeoutRef.current !== null) {
      clearTimeout(navigationUnlockTimeoutRef.current);
      navigationUnlockTimeoutRef.current = null;
    }
    isNavigatingRef.current = false;
    setIsNavigating(false);
  };

  // Successful Next/Back clears the lock when the step actually changes.
  useEffect(() => {
    clearNavigationLock();
  }, [activeStep]);

  // Prefetch providers + DB versions in parallel so step 1 reuses the same cache.
  const { isLoading } = useQuery(CREATE_UNIVERSE_PROVIDERS_QUERY_KEY, fetchCreateUniverseProviders);
  useQuery(CREATE_UNIVERSE_DB_VERSIONS_QUERY_KEY, fetchCreateUniverseDbVersions);

  const getButtonLabel = (actStep: number) => {
    if (actStep === totalSteps) return t('create', { keyPrefix: 'common' });
    return t(actStep === totalSteps - 1 ? 'reviewAndCreate' : 'next', { keyPrefix: 'common' });
  };

  const runStepNavigation = async (action: () => void | Promise<boolean | void>) => {
    if (isNavigatingRef.current) return;
    isNavigatingRef.current = true;
    setIsNavigating(true);
    try {
      await action();
    } finally {
      // Keep the lock until activeStep changes (success) or this fallback fires (validation failed).
      navigationUnlockTimeoutRef.current = setTimeout(
        clearNavigationLock,
        NAVIGATION_UNLOCK_FALLBACK_MS
      );
    }
  };

  if (isLoading) return <YBLoadingCircleIcon />;

  return (
    <CreateUniverseRoot className="create-universe-root">
      <AuthenticatedArea simpleMode>
        <CreateUniverseContext.Provider
          value={[...restoreContextData, {}] as unknown as createUniverseFormProps}
        >
          {/* Header component */}
          <CreateHeader>
            <Box sx={{ display: 'flex', flexDirection: 'row', gap: '16px', width: '100%' }}>
              <YBLogo />
              <Typography
                variant="h4"
                sx={{ color: '#FFFFFF', fontSize: '18px', fontWeight: 600, lineHeight: '24px' }}
              >
                {t('title', { keyPrefix: 'createUniverseV2' })}
              </Typography>
            </Box>
            <Close
              style={{ cursor: 'pointer' }}
              onClick={() => {
                window.location.href = '/';
              }}
            />
          </CreateHeader>
          {/* Body */}
          <Box sx={{ flex: 1, minHeight: 0, display: 'flex', overflow: 'hidden' }}>
            <Grid
              container
              spacing={{ xs: 3, md: 3, lg: 3, xl: 6 }}
              sx={{ flex: 1, minHeight: 0, width: '100%', flexWrap: 'nowrap' }}
            >
              <Grid
                sx={{
                  borderRight: '1px solid #E9EEF2',
                  overflowY: 'auto',
                  flexShrink: 0,
                  backgroundColor: '#FBFCFD'
                }}
                size="auto"
              >
                <YBMultiLevelStepper dataTestId="stepper" activeStep={activeStep} steps={steps} />
              </Grid>
              <Grid
                container
                direction={'column'}
                size="grow"
                spacing={0}
                sx={{ flex: 1, minHeight: 0, minWidth: 0 }}
              >
                <Grid size="auto">
                  <CreateUniverseBreadCrumb />
                </Grid>
                <Grid size="grow" sx={{ minHeight: 0, overflowY: 'auto' }}>
                  <Box
                    sx={{
                      display: 'flex',
                      flexDirection: 'column',
                      maxWidth: '1024px',
                      minWidth: '856px',
                      width: '100%',
                      gap: 3,
                      pr: '24px',
                      pb: 3
                    }}
                  >
                    <SwitchCreateUniverseSteps ref={currentStepRef} />
                    {/* Footer */}
                    <Grid
                      container
                      display="flex"
                      alignItems="center"
                      justifyContent="space-between"
                      direction="row"
                    >
                      <YBButton
                        variant="secondary"
                        size="large"
                        dataTestId="create-universe-cancel-button"
                        onClick={() => {
                          window.location.href = '/';
                        }}
                      >
                        {t('cancel', { keyPrefix: 'common' })}
                      </YBButton>
                      <Grid container alignItems="center" justifyContent="flex-end" spacing={2}>
                        <YBButton
                          onClick={() => {
                            void runStepNavigation(() => currentStepRef.current?.onPrev());
                          }}
                          disabled={activeStep === 1 || isNavigating}
                          variant="secondary"
                          size="large"
                          dataTestId="create-universe-back-button"
                        >
                          {t('back', { keyPrefix: 'common' })}
                        </YBButton>
                        <YBTooltip
                          title={
                            spanNeedsMoreProviders
                              ? t(
                                  spanMissingConfig
                                    ? 'errMsg.providerConfigurationRequired'
                                    : 'errMsg.spanNeedsMultipleProviders',
                                  {
                                    keyPrefix: 'createUniverseV2.generalSettings'
                                  }
                                )
                              : ''
                          }
                        >
                          {/* span lets the tooltip receive hover events from a disabled button */}
                          <span>
                            <YBButton
                              onClick={() => {
                                void runStepNavigation(() => currentStepRef.current?.onNext());
                              }}
                              disabled={
                                isNavigating || multiHardwareIncomplete || spanNeedsMoreProviders
                              }
                              endIcon={isNavigating ? <CircularProgress size={12} /> : undefined}
                              variant="ybaPrimary"
                              size="large"
                              dataTestId="create-universe-next-button"
                            >
                              {getButtonLabel(activeStep)}
                            </YBButton>
                          </span>
                        </YBTooltip>
                      </Grid>
                    </Grid>
                  </Box>
                </Grid>
              </Grid>
            </Grid>
          </Box>
        </CreateUniverseContext.Provider>
      </AuthenticatedArea>
    </CreateUniverseRoot>
  );
}
