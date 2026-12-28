import { useMutation } from 'react-query';
import { useTranslation } from 'react-i18next';
import { useYBToast } from '@app/redesign/features-v2/universe/create-universe/helpers/ToastUtils';
import { fetchTaskUntilItCompletes } from '../../../../../actions/xClusterReplication';
import { PaRegistrationMode, PerfAdvisorAPI } from '../../../PerfAdvisor/api';
import { PerfMonitoringLevel } from './perfMonitoringLevel';
import { createErrorMessage } from '../../universe-form/utils/helpers';

interface UsePerfMonitoringLevelParams {
  universeUuid: string;
  universeName: string;
  paUuid: string;
  // Called once the registration task finishes, so the caller can reload the registration status.
  onLevelApplied: () => void;
}

/**
 * Registers or re-registers the universe with Perf Advisor. The API only submits a task, so the
 * outcome is reported in a toast once the task finishes.
 */
export const usePerfMonitoringLevel = ({
  universeUuid,
  universeName,
  paUuid,
  onLevelApplied
}: UsePerfMonitoringLevelParams) => {
  const { t } = useTranslation('translation', { keyPrefix: 'universeActions.perfMonitoring' });
  const toast = useYBToast();

  const getSuccessMessage = (level: PerfMonitoringLevel) =>
    level === PerfMonitoringLevel.ADVANCED
      ? t('toast.advancedObservabilityEnabled', { universeName })
      : t('toast.perfMonitoringEnabled', { universeName });

  return useMutation(
    (level: PerfMonitoringLevel) =>
      PerfAdvisorAPI.attachUniverseToPerfAdvisor(
        paUuid,
        universeUuid,
        level === PerfMonitoringLevel.ADVANCED
          ? PaRegistrationMode.ADVANCED
          : PaRegistrationMode.BASIC
      ),
    {
      onSuccess: (resp: { taskUUID?: string } | undefined, level) => {
        if (!resp?.taskUUID) {
          onLevelApplied();
          return;
        }
        const toastId = toast.inProgress(t('toast.inProgress', { universeName }));
        fetchTaskUntilItCompletes(resp.taskUUID, (error: boolean) => {
          if (error) {
            toast.error(t('toast.failed', { universeName }), toastId);
          } else {
            toast.success(getSuccessMessage(level), toastId);
          }
          onLevelApplied();
        });
      },
      onError: (error) => {
        toast.error(createErrorMessage(error) ?? t('toast.failed', { universeName }));
      }
    }
  );
};
