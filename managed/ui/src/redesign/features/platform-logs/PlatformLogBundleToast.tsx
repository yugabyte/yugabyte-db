import { useRef, useState } from 'react';
import { AxiosError } from 'axios';
import { useQuery } from 'react-query';
import { browserHistory } from 'react-router';
import { useTranslation } from 'react-i18next';
import { keyframes } from '@mui/material/styles';
import { mui, yba } from '@yugabyte-ui-library/core';

import { useYBToast } from '@app/redesign/features-v2/universe/create-universe/helpers/ToastUtils';
import { RbacValidator } from '@app/redesign/features/rbac/common/RbacApiPermValidator';
import { RUNNING_BUNDLE_POLL_INTERVAL_MS } from '@app/redesign/features/universe/universe-actions/support-bundle/hooks/useSupportBundles';
import {
  getDaysUntilExpiry,
  isSupportBundleRunning
} from '@app/redesign/features/universe/universe-actions/support-bundle/model/bundleDisplay';
import { SupportBundleToast } from '@app/redesign/features/universe/universe-actions/support-bundle/ready/SupportBundleToast';
import { getSupportBundleAccess } from '@app/redesign/features/universe/universe-actions/support-bundle/supportBundleAccess';
import { formatBytes } from '@app/utils/Formatters';
import { getYbaSupportBundle } from '@app/v2/api/support-bundle/support-bundle';
import { SupportBundle, SupportBundleStatus } from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import CheckIcon from '@app/redesign/assets/approved/check.svg';
import LoadingIcon from '@app/redesign/assets/approved/loading-dark.svg';
import WarningIcon from '@app/redesign/assets/approved/warning-circle-solid.svg';

import {
  dismissPlatformLogBundleProgress,
  forgetPlatformLogBundle,
  openPlatformLogBundles,
  TrackedPlatformLogBundle,
  usePlatformLogBundles
} from './platformLogBundlesStore';

const { styled } = mui;
const { YBButton } = yba;

const spin = keyframes`
  to { transform: rotate(360deg); }
`;
const Spinner = styled(LoadingIcon)({ animation: `${spin} 1.2s linear infinite` });

/** About three minutes of polling, which outlasts a dropped connection or a YBA restart. */
const MAX_FAILED_STATUS_CHECKS = 18;
const DATA_TEST_ID = 'PlatformLogBundleToast';

const isNotFound = (error: unknown) => (error as AxiosError)?.response?.status === 404;

interface PlatformLogBundleToastProps {
  tracked: TrackedPlatformLogBundle;
  onShareBundle: (bundle: SupportBundle) => void;
}

/** Follows one bundle from collection to its result. */
const PlatformLogBundleToast = ({ tracked, onShareBundle }: PlatformLogBundleToastProps) => {
  const { t } = useTranslation('translation', { keyPrefix: 'platformLogs.toast' });
  const toast = useYBToast();
  const { bundleUuid, taskUuid } = tracked;
  const [isMissing, setIsMissing] = useState(false);
  const failedStatusChecks = useRef(0);
  const forget = () => forgetPlatformLogBundle(bundleUuid);
  const dismissProgress = () => dismissPlatformLogBundleProgress(bundleUuid);

  const { data: bundle } = useQuery(
    ['platformLogBundle', bundleUuid],
    () => getYbaSupportBundle(bundleUuid),
    {
      enabled: !isMissing,
      refetchInterval: (data) =>
        !data || isSupportBundleRunning(data) ? RUNNING_BUNDLE_POLL_INTERVAL_MS : false,
      // The next poll is the retry.
      retry: false,
      onSuccess: () => {
        failedStatusChecks.current = 0;
      },
      onError: (error) => {
        if (isNotFound(error)) {
          if (bundle && !isSupportBundleRunning(bundle)) {
            // Deleted elsewhere after its result was shown.
            forget();
          } else {
            setIsMissing(true);
          }
          return;
        }
        failedStatusChecks.current += 1;
        if (failedStatusChecks.current >= MAX_FAILED_STATUS_CHECKS) {
          forget();
          // The shared id keeps an outage from raising one error per bundle.
          toast.error(t('statusUnavailable'), `${DATA_TEST_ID}-StatusUnavailable`);
        }
      }
    }
  );

  const isFinished = !!bundle && !isSupportBundleRunning(bundle);

  const dismissButton = (onDismiss: () => void) => (
    <YBButton variant="secondary" onClick={onDismiss} dataTestId={`${DATA_TEST_ID}-Dismiss`}>
      {t('dismiss')}
    </YBButton>
  );

  // YBA fails the bundles it was collecting when it restarts, and deletes failed bundles on startup,
  // so one that is gone before its result was seen most likely failed.
  if (isMissing || (isFinished && bundle.info?.status !== SupportBundleStatus.Success)) {
    return (
      <SupportBundleToast
        open
        tone="error"
        icon={<WarningIcon />}
        title={t('failed.title')}
        body={t('failed.body')}
        actions={
          <>
            {taskUuid && (
              <YBButton
                variant="primary"
                onClick={() => {
                  forget();
                  browserHistory.push(`/tasks/${taskUuid}`);
                }}
                dataTestId={`${DATA_TEST_ID}-ViewDetails`}
              >
                {t('failed.viewDetails')}
              </YBButton>
            )}
            {dismissButton(forget)}
          </>
        }
        closeLabel={t('dismiss')}
        onClose={forget}
        dataTestId={DATA_TEST_ID}
      />
    );
  }

  if (!isFinished) {
    return (
      <SupportBundleToast
        open={!tracked.isProgressDismissed}
        tone="progress"
        icon={<Spinner />}
        title={t('creating.title')}
        body={t('creating.body')}
        actions={
          <>
            <YBButton
              variant="primary"
              onClick={openPlatformLogBundles}
              dataTestId={`${DATA_TEST_ID}-ViewBundles`}
            >
              {t('creating.viewBundles')}
            </YBButton>
            {dismissButton(dismissProgress)}
          </>
        }
        closeLabel={t('dismiss')}
        onClose={dismissProgress}
        dataTestId={DATA_TEST_ID}
      />
    );
  }

  return (
    <SupportBundleToast
      open
      tone="success"
      icon={<CheckIcon />}
      title={t('ready.title')}
      body={t('ready.body', {
        size: formatBytes(bundle.info?.size_in_bytes ?? 0),
        count: getDaysUntilExpiry(bundle.info?.expiration_date, new Date()) ?? 0
      })}
      actions={
        <>
          <RbacValidator
            isControl
            accessRequiredOn={getSupportBundleAccess(null).download}
            popOverOverrides={{ zIndex: 100000 }}
          >
            <YBButton
              variant="primary"
              onClick={() => {
                onShareBundle(bundle);
                forget();
              }}
              dataTestId={`${DATA_TEST_ID}-Share`}
            >
              {t('ready.share')}
            </YBButton>
          </RbacValidator>
          {dismissButton(forget)}
        </>
      }
      closeLabel={t('dismiss')}
      onClose={forget}
      dataTestId={DATA_TEST_ID}
    />
  );
};

interface PlatformLogBundleToastsProps {
  onShareBundle: (bundle: SupportBundle) => void;
}

/** One toast for each bundle this tab created, until the user acts on its result or dismisses it. */
export const PlatformLogBundleToasts = ({ onShareBundle }: PlatformLogBundleToastsProps) => {
  const { tracked } = usePlatformLogBundles();
  return (
    <>
      {tracked.map((bundle) => (
        <PlatformLogBundleToast
          key={bundle.bundleUuid}
          tracked={bundle}
          onShareBundle={onShareBundle}
        />
      ))}
    </>
  );
};
