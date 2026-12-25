import { Box, MenuItem, Typography } from '@material-ui/core';
import { useMutation, useQueryClient } from 'react-query';
import { useEffect, useState } from 'react';
import { useDispatch } from 'react-redux';
import { Trans, useTranslation } from 'react-i18next';
import { toast } from 'react-toastify';
import { AlertVariant, YBAlert, YBModal, YBRadioGroup, YBSelect } from '../../../../components';
import {
  PaOnlineDestination,
  PaRegistrationMode,
  PerfAdvisorAPI,
  QUERY_KEY
} from '../../../PerfAdvisor/api';
import { useListPerfAdvisorEndpoints } from '../../../../../v2/api/perf-advisor-endpoint/perf-advisor-endpoint';
import { useListAeonIntegrations } from '../../../../../v2/api/aeon-integration/aeon-integration';
import { Universe } from '../../universe-form/utils/dto';
import { PerfAdvisorModalIntention } from '../../../../../redesign/helpers/constants';
import { fetchUniverseInfo, fetchUniverseInfoResponse } from '../../../../../actions/universe';
import { showTaskInDrawer } from '../../../../../actions/tasks';
import { fetchTaskProgress } from '../../../../../actions/xClusterReplication';
import { createErrorMessage, transitToUniverse } from '../../universe-form/utils/helpers';
import { useIsTaskNewUIEnabled } from '../../../tasks/TaskUtils';

type PerfAdvisorModalIntentionType =
  (typeof PerfAdvisorModalIntention)[keyof typeof PerfAdvisorModalIntention];

interface EnablePerfAdvisorModalProps {
  universeData: Universe;
  perfAdvisorStatus: {
    data: {
      success?: boolean;
      advancedObservability?: boolean;
      mode?: PaRegistrationMode;
      paEndpointUuid?: string;
      aeonIntegrationUuid?: string;
    };
  };
  open: boolean;
  paUuid: string;
  onClose: () => void;
  paModalIntention?: PerfAdvisorModalIntentionType;
  isEmbeddedPAEnabled: boolean;
  isPaOnlineModeEnabled?: boolean;
}

const TASK_POLL_INTERVAL_MS = 1000;
const TASK_POLL_LIMIT = 300;
// TaskInfo.State values a task stays in once it has ended.
const TASK_END_STATES = ['Success', 'Failure', 'Aborted'];

const waitForTaskEnd = async (taskUUID: string) => {
  for (let attempt = 0; attempt < TASK_POLL_LIMIT; attempt++) {
    try {
      const { status } = (await fetchTaskProgress(taskUUID)).data;
      if (TASK_END_STATES.includes(status)) {
        return;
      }
    } catch {
      // Polled again below.
    }
    await new Promise((resolve) => setTimeout(resolve, TASK_POLL_INTERVAL_MS));
  }
};

export const EnablePerfAdvisorModal = ({
  universeData,
  perfAdvisorStatus,
  paUuid,
  isEmbeddedPAEnabled,
  isPaOnlineModeEnabled = false,
  open,
  onClose,
  paModalIntention = PerfAdvisorModalIntention.ENABLE_OR_DISABLE_PA_COLLECTOR
}: EnablePerfAdvisorModalProps) => {
  const { t } = useTranslation();
  const queryClient = useQueryClient();
  const dispatch = useDispatch();
  const isNewTaskUIEnabled = useIsTaskNewUIEnabled();
  const isUniverseRegisteredToPA = perfAdvisorStatus?.data?.success;
  const isEdit =
    isUniverseRegisteredToPA && paModalIntention === PerfAdvisorModalIntention.EDIT_PA_COLLECTOR;
  // Registrations made before the mode existed report only advancedObservability.
  const currentMode =
    perfAdvisorStatus?.data?.mode ??
    (perfAdvisorStatus?.data?.advancedObservability
      ? PaRegistrationMode.ADVANCED
      : PaRegistrationMode.BASIC);
  // The destination as "<kind>:<uuid>", so one select can offer both kinds.
  const currentDestinationKey = perfAdvisorStatus?.data?.aeonIntegrationUuid
    ? `aeon:${perfAdvisorStatus.data.aeonIntegrationUuid}`
    : perfAdvisorStatus?.data?.paEndpointUuid
      ? `endpoint:${perfAdvisorStatus.data.paEndpointUuid}`
      : '';
  const choosesMode = !isUniverseRegisteredToPA || isEdit;

  const [mode, setMode] = useState<PaRegistrationMode>(PaRegistrationMode.BASIC);
  const [destinationKey, setDestinationKey] = useState<string>('');

  // The modal stays mounted between openings, so start each one from the universe's current
  // registration: an edit shows what is in effect now, an enable starts from Basic.
  useEffect(() => {
    if (open) {
      setMode(isEdit ? currentMode : PaRegistrationMode.BASIC);
      setDestinationKey(isEdit ? currentDestinationKey : '');
    }
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [open]);

  // Connected mode needs a destination to pick: an Aeon integration, or a Perf Advisor endpoint for
  // BYOC. There is nothing to offer until one is configured under Integrations -> Perf Advisor.
  const destinationQuery = {
    query: { enabled: isPaOnlineModeEnabled && open && choosesMode }
  };
  const { data: integrations = [] } = useListAeonIntegrations(undefined, destinationQuery);
  const { data: endpoints = [] } = useListPerfAdvisorEndpoints(undefined, destinationQuery);
  const destinations: (PaOnlineDestination & { label: string })[] = [
    ...integrations.map((integration) => ({
      kind: 'aeon' as const,
      uuid: integration.info?.uuid ?? '',
      label: t('universeActions.paUniverseStatus.destinationAeon', {
        name: integration.spec?.name
      })
    })),
    ...endpoints.map((endpoint) => ({
      kind: 'endpoint' as const,
      uuid: endpoint.info?.uuid ?? '',
      label: t('universeActions.paUniverseStatus.destinationEndpoint', {
        name: endpoint.spec?.name
      })
    }))
  ];
  const selectedDestination = destinations.find(
    (destination) => `${destination.kind}:${destination.uuid}` === destinationKey
  );
  const canSelectOnline =
    (isPaOnlineModeEnabled && destinations.length > 0) ||
    (isEdit && currentMode === PaRegistrationMode.ONLINE);

  const refreshUniverse = () => {
    dispatch(fetchUniverseInfo(universeData.universeUUID) as any).then((response: any) => {
      dispatch(fetchUniverseInfoResponse(response.payload));
    });
    queryClient.invalidateQueries(QUERY_KEY.fetchUniverseRegistrationDetails);
  };

  const handleTaskSuccess = (resp: any) => {
    // Re-read the universe once the task ends: read while it runs, the actions menu keeps the old
    // registration, greyed out, until a reload.
    if (!resp?.taskUUID) {
      refreshUniverse();
      return;
    }
    void waitForTaskEnd(resp.taskUUID).then(refreshUniverse);
    if (isNewTaskUIEnabled) {
      dispatch(showTaskInDrawer(resp.taskUUID));
    } else {
      transitToUniverse(universeData.universeUUID);
    }
  };

  const registerUniverse = useMutation(
    (payload: { mode: PaRegistrationMode; destination?: PaOnlineDestination }) =>
      PerfAdvisorAPI.attachUniverseToPerfAdvisor(
        paUuid,
        universeData.universeUUID,
        payload.mode,
        payload.destination
      ),
    {
      onSuccess: (resp: any) => {
        handleTaskSuccess(resp);
      },
      onError: (e: any) => {
        // Registering in connected mode fails here when the universe has not been registered on the
        // destination Perf Advisor yet - that message explains exactly what is missing.
        toast.error(
          createErrorMessage(e) ?? t('universeActions.paUniverseStatus.enablePaUniverseFailure')
        );
      }
    }
  );

  const disablePerfAdvisorToUniverse = useMutation(
    () => PerfAdvisorAPI.deleteUniverseRegistration(universeData.universeUUID),
    {
      onSuccess: (resp: any) => {
        handleTaskSuccess(resp);
      },
      onError: (e: any) => {
        toast.error(
          createErrorMessage(e) ?? t('universeActions.paUniverseStatus.disablePaUniverseFailure')
        );
      }
    }
  );

  const onSubmit = async () => {
    if (isUniverseRegisteredToPA && !isEdit) {
      await disablePerfAdvisorToUniverse.mutateAsync();
    } else {
      await registerUniverse.mutateAsync({
        mode,
        destination: mode === PaRegistrationMode.ONLINE ? selectedDestination : undefined
      });
    }
    onClose();
  };

  const title = isEdit
    ? t('universeActions.paUniverseStatus.editTitle')
    : isUniverseRegisteredToPA
      ? t('universeActions.paUniverseStatus.disableTitle')
      : t('universeActions.paUniverseStatus.enableTitle');

  const modeOptions = [
    {
      value: PaRegistrationMode.BASIC,
      label: t('universeActions.paUniverseStatus.modeBasic'),
      'data-testid': 'EnablePerfAdvisorModal-ModeBasic'
    },
    ...(isEmbeddedPAEnabled || (isEdit && currentMode === PaRegistrationMode.ADVANCED)
      ? [
          {
            value: PaRegistrationMode.ADVANCED,
            label: t('universeActions.paUniverseStatus.modeAdvanced'),
            'data-testid': 'EnablePerfAdvisorModal-ModeAdvanced'
          }
        ]
      : []),
    ...(canSelectOnline
      ? [
          {
            value: PaRegistrationMode.ONLINE,
            label: t('universeActions.paUniverseStatus.modeOnline'),
            'data-testid': 'EnablePerfAdvisorModal-ModeOnline'
          }
        ]
      : [])
  ];

  // Only when Advanced is being turned on, not when an edit leaves it as it is.
  const showLicenseNotice =
    choosesMode &&
    mode === PaRegistrationMode.ADVANCED &&
    !(isEdit && currentMode === PaRegistrationMode.ADVANCED);

  const licenseNotice = (
    <Box mt={2}>
      <YBAlert
        open
        variant={AlertVariant.Warning}
        dataTestId="EnablePerfAdvisorModal-LicenseNotice"
        text={
          <Trans
            i18nKey="universeActions.paUniverseStatus.advancedObservabilityLicenseNotice"
            components={{ strong: <strong /> }}
          />
        }
      />
    </Box>
  );

  const bodyContent = (
    <>
      <span>
        {isEdit ? (
          <Trans
            i18nKey="universeActions.paUniverseStatus.editSubText"
            values={{ universeName: universeData.name }}
            components={{ strong: <strong /> }}
          />
        ) : (
          <Trans
            i18nKey={'universeActions.paUniverseStatus.subText'}
            values={{
              universeName: universeData.name,
              action: isUniverseRegisteredToPA ? 'disable' : 'enable'
            }}
          />
        )}
      </span>
      {choosesMode && modeOptions.length > 1 && (
        <Box mt={2}>
          <YBRadioGroup
            label={t('universeActions.paUniverseStatus.modeLabel')}
            options={modeOptions}
            value={mode}
            onChange={(_, value) => setMode(value as PaRegistrationMode)}
          />
        </Box>
      )}
      {showLicenseNotice && licenseNotice}
      {choosesMode && mode === PaRegistrationMode.ONLINE && (
        <Box mt={2} display="flex" flexDirection="column" gridGap={8}>
          <Typography variant="body2">
            {t('universeActions.paUniverseStatus.onlineDestinationLabel')}
          </Typography>
          <YBSelect
            value={destinationKey}
            onChange={(event) => setDestinationKey(event.target.value as string)}
            fullWidth
            data-testid="EnablePerfAdvisorModal-Destination"
          >
            {destinations.map((destination) => (
              <MenuItem
                key={`${destination.kind}:${destination.uuid}`}
                value={`${destination.kind}:${destination.uuid}`}
              >
                {destination.label}
              </MenuItem>
            ))}
          </YBSelect>
          {/* YBA registers the universe with YBM itself; a Perf Advisor endpoint has to know it. */}
          {selectedDestination?.kind === 'endpoint' && (
            <Typography variant="body2" color="textSecondary">
              {t('universeActions.paUniverseStatus.onlinePrerequisite')}
            </Typography>
          )}
        </Box>
      )}
    </>
  );

  // Connected mode without a destination is rejected by the API, so don't let it be submitted. An
  // edit that changes nothing would only re-run the registration.
  const isUnchanged =
    isEdit &&
    mode === currentMode &&
    (mode !== PaRegistrationMode.ONLINE || destinationKey === currentDestinationKey);
  const isSubmitDisabled =
    (choosesMode && mode === PaRegistrationMode.ONLINE && !selectedDestination) || isUnchanged;

  return (
    <YBModal
      open={open}
      title={title}
      isSubmitting={registerUniverse.isLoading || disablePerfAdvisorToUniverse.isLoading}
      submitLabel={t('common.applyChanges')}
      cancelLabel={t('common.cancel')}
      buttonProps={{ primary: { disabled: isSubmitDisabled } }}
      onClose={onClose}
      onSubmit={onSubmit}
      overrideWidth="fit-content"
      overrideHeight="fit-content"
      submitTestId="EnablePerfAdvisorModal-Submit"
      cancelTestId="EnablePerfAdvisorModal-Cancel"
    >
      <Box
        display="flex"
        width="100%"
        // Capped whatever the mode: the dialog is fit-content, so a cap that came and went with
        // the notice resized it whenever the mode changed.
        maxWidth={600}
        flexDirection="column"
        pt={2}
        pb={2}
        data-testid="EnablePerfAdvisorModal-Container"
      >
        {bodyContent}
      </Box>
    </YBModal>
  );
};
