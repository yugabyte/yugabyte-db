import { useState } from 'react';
import { AxiosError } from 'axios';
import { useQuery } from 'react-query';
import { useTranslation } from 'react-i18next';
import { mui, yba } from '@yugabyte-ui-library/core';

import { useYBToast } from '@app/redesign/features-v2/universe/create-universe/helpers/ToastUtils';
import { TimeRangeField } from '@app/redesign/features/universe/universe-actions/support-bundle/components/TimeRangeField';
import { useCreateSupportBundleV2 } from '@app/redesign/features/universe/universe-actions/support-bundle/hooks/useSupportBundles';
import {
  BUNDLE_TIME_RANGE_PRESETS,
  resolveTimeRange,
  TimeRangePreset,
  TimeRangeValue
} from '@app/redesign/features/universe/universe-actions/support-bundle/model/formState';
import { handleServerError } from '@app/utils/errorHandlingUtils';
import { formatBytes } from '@app/utils/Formatters';
import { estimateYbaSupportBundleSize } from '@app/v2/api/support-bundle/support-bundle';
import InfoIcon from '@app/redesign/assets/approved/info.svg';

import { getEstimatedBundleBytes, toPlatformLogBundleSpec } from './platformLogBundleSpec';
import { trackPlatformLogBundle } from './platformLogBundlesStore';

const { Box, Divider, Typography } = mui;
const { YBModal } = yba;

const DEFAULT_TIME_RANGE: TimeRangeValue = {
  preset: TimeRangePreset.LAST_24_HOURS,
  customStart: null,
  customEnd: null
};

interface CreatePlatformLogBundleModalProps {
  open: boolean;
  onClose: () => void;
  onCreated: () => void;
}

/** Asks YBA to collect its application logs for a time range. PlatformLogBundleToast follows it. */
export const CreatePlatformLogBundleModal = ({
  open,
  onClose,
  onCreated
}: CreatePlatformLogBundleModalProps) => {
  const { t } = useTranslation('translation', { keyPrefix: 'platformLogs.create' });
  const { t: tCommon } = useTranslation('translation', { keyPrefix: 'common' });
  const toast = useYBToast();
  const [timeRange, setTimeRange] = useState(DEFAULT_TIME_RANGE);
  const isRangeComplete = !!resolveTimeRange(timeRange, new Date());

  const estimate = useQuery(
    [
      'platformLogBundleEstimate',
      timeRange.preset,
      timeRange.customStart?.getTime(),
      timeRange.customEnd?.getTime()
    ],
    () => {
      const range = resolveTimeRange(timeRange, new Date());
      return estimateYbaSupportBundleSize(toPlatformLogBundleSpec(range!));
    },
    { enabled: open && isRangeComplete, select: getEstimatedBundleBytes, retry: false }
  );

  const createBundle = useCreateSupportBundleV2(null);

  const handleClose = () => {
    setTimeRange(DEFAULT_TIME_RANGE);
    onClose();
  };

  const onSubmit = () => {
    const range = resolveTimeRange(timeRange, new Date());
    if (!range) {
      return;
    }
    createBundle.mutate(toPlatformLogBundleSpec(range), {
      onSuccess: (task) => {
        if (task.resource_uuid) {
          trackPlatformLogBundle(task.resource_uuid, task.task_uuid);
        }
        handleClose();
        onCreated();
      },
      onError: (error) => {
        if ((error as AxiosError).response?.status === 403) {
          toast.error(t('forbidden'));
          return;
        }
        handleServerError(error as AxiosError, { customErrorLabel: t('failed') });
      }
    });
  };

  return (
    <YBModal
      open={open}
      onClose={handleClose}
      onSubmit={onSubmit}
      title={t('title')}
      submitLabel={t('submit')}
      cancelLabel={tCommon('cancel')}
      submitTestId="CreatePlatformLogBundleModal-Submit"
      cancelTestId="CreatePlatformLogBundleModal-Cancel"
      buttonProps={{
        primary: {
          disabled: !isRangeComplete || createBundle.isLoading,
          dataTestId: 'CreatePlatformLogBundleModal-Submit'
        }
      }}
      size="sm"
      overrideHeight="fit-content"
      titleSeparator
    >
      <Box display="flex" flexDirection="column" gap={2} padding={1}>
        <TimeRangeField
          label={t('timeRange')}
          value={timeRange}
          onChange={setTimeRange}
          presets={BUNDLE_TIME_RANGE_PRESETS}
          dataTestId="CreatePlatformLogBundleModal-TimeRange"
        />
        <Typography
          variant="body1"
          color="text.primary"
          data-testid="CreatePlatformLogBundleModal-Estimate"
        >
          {t('estimatedSize', {
            size:
              isRangeComplete && estimate.isSuccess
                ? `~${formatBytes(estimate.data)}`
                : t('sizeUnknown')
          })}
        </Typography>
        <Divider />
        <Box display="flex" gap={1} color="grey.700">
          <Box flexShrink={0} display="flex">
            <InfoIcon width={16} height={16} />
          </Box>
          <Typography variant="subtitle1" color="inherit">
            {t('includes')}
          </Typography>
        </Box>
      </Box>
    </YBModal>
  );
};
