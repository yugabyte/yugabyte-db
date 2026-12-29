import { useMutation, useQueryClient } from 'react-query';
import { useTranslation } from 'react-i18next';
import { useYBToast } from '@app/redesign/features-v2/universe/create-universe/helpers/ToastUtils';
import { PaRegistrationMode, PerfAdvisorAPI, QUERY_KEY } from '../../../PerfAdvisor/api';
import { waitForTaskEnd } from '../enable-perf-advisor/waitForTaskEnd';
import { createErrorMessage } from '../../universe-form/utils/helpers';

type EnableMode = PaRegistrationMode.BASIC | PaRegistrationMode.ADVANCED;

interface UsePerfMonitoringLevelParams {
  universeUuid: string;
  universeName: string;
  paUuid: string;
  // Called once the registration task ends, so the caller can reload the registration status.
  onLevelApplied: () => void;
}

/**
 * Registers or re-registers the universe with Perf Advisor. The API only submits a task, so the
 * outcome is reported in a toast once the task ends.
 */
export const usePerfMonitoringLevel = ({
  universeUuid,
  universeName,
  paUuid,
  onLevelApplied
}: UsePerfMonitoringLevelParams) => {
  const { t } = useTranslation('translation', { keyPrefix: 'universeActions.perfMonitoring' });
  const toast = useYBToast();
  const queryClient = useQueryClient();

  const refresh = () => {
    queryClient.invalidateQueries(QUERY_KEY.fetchUniverseRegistrationDetails);
    onLevelApplied();
  };

  const getSuccessMessage = (mode: EnableMode) =>
    mode === PaRegistrationMode.ADVANCED
      ? t('toast.advancedObservabilityEnabled', { universeName })
      : t('toast.perfMonitoringEnabled', { universeName });

  return useMutation(
    (mode: EnableMode) => PerfAdvisorAPI.attachUniverseToPerfAdvisor(paUuid, universeUuid, mode),
    {
      onSuccess: (resp: { taskUUID?: string } | undefined, mode) => {
        if (!resp?.taskUUID) {
          refresh();
          return;
        }
        const toastId = toast.inProgress(t('toast.inProgress', { universeName }));
        void waitForTaskEnd(resp.taskUUID).then((status) => {
          if (status === 'Success') {
            toast.success(getSuccessMessage(mode), toastId);
          } else if (status === undefined) {
            toast.info(t('toast.stillRunning', { universeName }), toastId);
          } else {
            toast.error(t('toast.failed', { universeName }), toastId);
          }
          refresh();
        });
      },
      onError: (error) => {
        toast.error(createErrorMessage(error) ?? t('toast.failed', { universeName }));
      }
    }
  );
};
