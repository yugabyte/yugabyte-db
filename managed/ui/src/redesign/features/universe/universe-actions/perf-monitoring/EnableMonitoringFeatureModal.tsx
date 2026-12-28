import { FC, ReactNode } from 'react';
import { Trans, useTranslation } from 'react-i18next';
import { AlertVariant, mui, YBAlert, YBModal } from '@yugabyte-ui-library/core';
import MetricsIcon from '@app/redesign/assets/monitoring/stats.svg';
import ClusterLoadIcon from '@app/redesign/assets/monitoring/cluster-load-nav.svg';
import DatabasesIcon from '@app/redesign/assets/monitoring/databases-nav.svg';
import { PerfMonitoringLevel } from './perfMonitoringLevel';
import { usePerfMonitoringLevel } from './usePerfMonitoringLevel';

const { Box, Typography } = mui;

/** Which Monitoring views the modal turns on. */
export const MonitoringFeature = {
  PERF_MONITORING: 'perfMonitoring',
  ADVANCED_OBSERVABILITY: 'advancedObservability'
} as const;
export type MonitoringFeature = (typeof MonitoringFeature)[keyof typeof MonitoringFeature];

const CAPABILITIES: Record<MonitoringFeature, { key: string; icon: ReactNode }[]> = {
  [MonitoringFeature.PERF_MONITORING]: [{ key: 'databases', icon: <DatabasesIcon /> }],
  [MonitoringFeature.ADVANCED_OBSERVABILITY]: [
    { key: 'clusterLoad', icon: <ClusterLoadIcon /> },
    { key: 'advancedMetrics', icon: <MetricsIcon /> }
  ]
};

interface EnableMonitoringFeatureModalProps {
  open: boolean;
  feature: MonitoringFeature;
  universeUuid: string;
  universeName: string;
  paUuid: string;
  onClose: () => void;
  onLevelApplied: () => void;
}

/** Confirms turning on the Monitoring views behind an empty state. */
export const EnableMonitoringFeatureModal: FC<EnableMonitoringFeatureModalProps> = ({
  open,
  feature,
  universeUuid,
  universeName,
  paUuid,
  onClose,
  onLevelApplied
}) => {
  const { t } = useTranslation('translation', { keyPrefix: 'universeActions.perfMonitoring' });
  const { t: tRoot } = useTranslation();
  const isAdvanced = feature === MonitoringFeature.ADVANCED_OBSERVABILITY;
  const applyLevel = usePerfMonitoringLevel({
    universeUuid,
    universeName,
    paUuid,
    onLevelApplied
  });

  const onSubmit = () =>
    applyLevel.mutate(isAdvanced ? PerfMonitoringLevel.ADVANCED : PerfMonitoringLevel.BASIC, {
      onSuccess: onClose
    });

  return (
    <YBModal
      open={open}
      title={t(`enable.${feature}.title`)}
      submitLabel={t(`enable.${feature}.submit`)}
      cancelLabel={tRoot('common.cancel')}
      onClose={onClose}
      onSubmit={onSubmit}
      titleSeparator
      overrideWidth={600}
      overrideHeight="auto"
      dialogContentProps={{ sx: { padding: '24px !important' } }}
      submitTestId={`EnableMonitoringFeatureModal-${feature}-Submit`}
      cancelTestId={`EnableMonitoringFeatureModal-${feature}-Cancel`}
      buttonProps={{
        primary: {
          variant: 'ybaPrimary',
          dataTestId: `EnableMonitoringFeatureModal-${feature}-Submit`,
          disabled: applyLevel.isLoading
        }
      }}
    >
      <Box
        sx={{ display: 'flex', flexDirection: 'column', gap: '16px' }}
        data-testid={`EnableMonitoringFeatureModal-${feature}`}
      >
        <Box
          sx={(theme) => ({
            display: 'flex',
            flexDirection: 'column',
            gap: '16px',
            padding: '16px',
            border: `1px solid ${theme.palette.grey[200]}`,
            borderRadius: '8px'
          })}
        >
          <Typography variant="body2">
            <Trans
              t={t}
              i18nKey={`enable.${feature}.intro`}
              values={{ universeName }}
              components={{ strong: <strong /> }}
            />
          </Typography>
          <Box
            component="ul"
            sx={{ display: 'flex', flexDirection: 'column', gap: '12px', margin: 0, padding: 0 }}
          >
            {CAPABILITIES[feature].map(({ key, icon }) => (
              <Box
                component="li"
                key={key}
                sx={{
                  display: 'flex',
                  gap: '12px',
                  listStyle: 'none',
                  '& > svg': { flexShrink: 0, width: 20, height: 20 }
                }}
              >
                {icon}
                <Box sx={{ display: 'flex', flexDirection: 'column', gap: '2px' }}>
                  <Typography variant="body1">{t(`capability.${key}.title`)}</Typography>
                  <Typography variant="body2" color="textSecondary">
                    {t(`capability.${key}.description`)}
                  </Typography>
                </Box>
              </Box>
            ))}
          </Box>
        </Box>
        {isAdvanced && (
          <Typography variant="body2" data-testid="EnableMonitoringFeatureModal-License">
            {t('enable.advancedObservability.license')}
          </Typography>
        )}
        <YBAlert
          open
          variant={AlertVariant.Info}
          text={t('diskSpace', { feature: t(`feature.${feature}`) })}
          dataTestId={`EnableMonitoringFeatureModal-${feature}-DiskSpace`}
        />
        <Typography variant="body2" color="textSecondary">
          <Trans t={t} i18nKey="changeLaterHint" components={{ strong: <strong /> }} />
        </Typography>
      </Box>
    </YBModal>
  );
};
