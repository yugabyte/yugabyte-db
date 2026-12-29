import { FC, SVGProps } from 'react';
import { Trans, useTranslation } from 'react-i18next';
import { mui, YBButton } from '@yugabyte-ui-library/core';
import { ApiPermissionMap } from '@app/redesign/features/rbac/ApiAndUserPermMapping';
import { RbacValidator } from '@app/redesign/features/rbac/common/RbacApiPermValidator';
import DatabasesIcon from '@app/redesign/assets/monitoring/databases-nav.svg';
import ClusterLoadIcon from '@app/redesign/assets/monitoring/cluster-load-nav.svg';
import BookIcon from '@app/redesign/assets/book_open_blue.svg';
import { PerfAdvisorEmptyReason } from './perfAdvisorEmptyReason';

const { Box, Link, Typography } = mui;

const DOCS_URL = 'https://docs.yugabyte.com/stable/yugabyte-platform';

const ACCENT = '#2b59c3';

// Set explicitly: legacy stylesheets size paragraphs inside tabs.
const BODY_TEXT = { fontSize: '13px', lineHeight: '16px', fontWeight: 400 };

/** Why a Monitoring view is empty, and the actions its empty state can offer. */
export interface MonitoringEmptyStateInfo {
  reason: PerfAdvisorEmptyReason;
  // Where Connected mode sends the data.
  destination?: string;
  onEnable: () => void;
  enableDisabled: boolean;
  onRetry: () => void;
}

export const MonitoringEmptyStateKind = {
  DATABASES: 'databases',
  CLUSTER_LOAD: 'clusterLoad'
} as const;
export type MonitoringEmptyStateKind =
  (typeof MonitoringEmptyStateKind)[keyof typeof MonitoringEmptyStateKind];

const ICONS: Record<MonitoringEmptyStateKind, FC<SVGProps<SVGSVGElement>>> = {
  [MonitoringEmptyStateKind.DATABASES]: DatabasesIcon,
  [MonitoringEmptyStateKind.CLUSTER_LOAD]: ClusterLoadIcon
};

const DOCS: Record<MonitoringEmptyStateKind, string> = {
  [MonitoringEmptyStateKind.DATABASES]: `${DOCS_URL}/troubleshoot/universe-issues/#perf-advisor-collector`,
  [MonitoringEmptyStateKind.CLUSTER_LOAD]: `${DOCS_URL}/alerts-monitoring/cluster-load/`
};

const BUTTON_SX = {
  height: '32px',
  padding: '4px 12px',
  borderRadius: '8px',
  fontSize: '13px',
  lineHeight: '16px',
  fontWeight: 600
};

interface MonitoringEmptyStateProps {
  kind: MonitoringEmptyStateKind;
  universeUuid: string;
  info: MonitoringEmptyStateInfo;
}

export const MonitoringEmptyState: FC<MonitoringEmptyStateProps> = ({
  kind,
  universeUuid,
  info
}) => {
  const { t } = useTranslation('translation', {
    keyPrefix: 'clusterDetail.monitoring.emptyState'
  });
  // Databases needs Performance Monitoring; Cluster Load needs Advanced Observability.
  const requirement =
    kind === MonitoringEmptyStateKind.DATABASES ? 'perfMonitoring' : 'advancedObservability';
  const Icon = ICONS[kind];
  const { reason } = info;
  const canEnable =
    reason === PerfAdvisorEmptyReason.ENABLE || reason === PerfAdvisorEmptyReason.PAUSED;
  const values = {
    feature: t(`${kind}.title`),
    requirement: t(`${requirement}.name`),
    destination: info.destination
  };
  const notes = canEnable
    ? [`${requirement}.note`, ...(reason === PerfAdvisorEmptyReason.PAUSED ? ['paused'] : [])]
    : reason === PerfAdvisorEmptyReason.CONNECTED && !info.destination
      ? ['connectedUnnamed']
      : [reason];

  return (
    <Box
      component="section"
      data-testid={`MonitoringEmptyState-${kind}`}
      sx={{
        display: 'flex',
        justifyContent: 'center',
        padding: '24px 16px 32px',
        background: '#f2f6ff',
        border: '1px dashed #cbdbff',
        borderRadius: '8px'
      }}
    >
      <Box
        sx={{
          display: 'flex',
          flexDirection: 'column',
          alignItems: 'center',
          gap: '16px',
          width: '100%',
          maxWidth: 700,
          textAlign: 'center',
          '& > svg': { display: 'block' }
        }}
      >
        <Icon width={48} height={48} />
        <Typography
          component="h2"
          sx={{
            // Doubled class: legacy tab stylesheets size every h2 with a more specific selector.
            '&&': {
              margin: 0,
              fontSize: '15px',
              lineHeight: '20px',
              fontWeight: 600,
              color: '#0b1117'
            }
          }}
        >
          {t(`${kind}.title`)}
        </Typography>
        <Box>
          <Typography component="p" sx={{ '&&': { ...BODY_TEXT, margin: 0, color: '#4e5f6d' } }}>
            {t(`${kind}.description`)}
          </Typography>
          {notes.map((note) => (
            <Typography
              key={note}
              component="p"
              data-testid={`MonitoringEmptyState-${kind}-${note.split('.')[0]}`}
              sx={{
                '&&': { ...BODY_TEXT, margin: '12px 0 0', color: '#0b1117' },
                '& strong': { fontSize: 'inherit', fontWeight: 600 }
              }}
            >
              <Trans
                t={t}
                i18nKey={note}
                values={values}
                components={{
                  bold: <strong />,
                  line: <Box component="span" sx={{ display: 'block', mt: '4px' }} />
                }}
              />
            </Typography>
          ))}
        </Box>
        {canEnable && (
          <RbacValidator
            isControl
            accessRequiredOn={{
              onResource: universeUuid,
              ...ApiPermissionMap.REGISTER_UNIVERSE_TO_PERF_ADVISOR
            }}
          >
            <YBButton
              variant="primary"
              disabled={info.enableDisabled || reason === PerfAdvisorEmptyReason.PAUSED}
              onClick={info.onEnable}
              dataTestId={`MonitoringEmptyState-${kind}-Enable`}
              sx={BUTTON_SX}
            >
              {t(`${requirement}.enable`)}
            </YBButton>
          </RbacValidator>
        )}
        {reason === PerfAdvisorEmptyReason.STATUS_ERROR && (
          <YBButton
            variant="secondary"
            onClick={info.onRetry}
            dataTestId={`MonitoringEmptyState-${kind}-Retry`}
            sx={BUTTON_SX}
          >
            {t('retry')}
          </YBButton>
        )}
        <Link
          href={DOCS[kind]}
          target="_blank"
          rel="noopener noreferrer"
          underline="always"
          sx={{
            display: 'inline-flex',
            alignItems: 'center',
            gap: '4px',
            fontSize: '11.5px',
            lineHeight: '16px',
            fontWeight: 400,
            color: ACCENT,
            '&:focus-visible': { outline: `2px solid ${ACCENT}`, outlineOffset: '2px' }
          }}
        >
          <Box
            component="span"
            sx={{
              display: 'inline-flex',
              width: 16,
              height: 16,
              alignItems: 'center',
              justifyContent: 'center'
            }}
          >
            <BookIcon width={16} height={16} />
          </Box>
          {t('learnMore')}
        </Link>
      </Box>
    </Box>
  );
};
