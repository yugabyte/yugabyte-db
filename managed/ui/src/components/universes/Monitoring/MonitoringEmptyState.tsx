import { FC, SVGProps } from 'react';
import { Trans, useTranslation } from 'react-i18next';
import { mui, YBButton } from '@yugabyte-ui-library/core';
import { ApiPermissionMap } from '@app/redesign/features/rbac/ApiAndUserPermMapping';
import { RbacValidator } from '@app/redesign/features/rbac/common/RbacApiPermValidator';
import DatabasesIcon from '@app/redesign/assets/monitoring/databases-nav.svg';
import ClusterLoadIcon from '@app/redesign/assets/monitoring/cluster-load-nav.svg';
import MetricsIcon from '@app/redesign/assets/monitoring/stats.svg';
import BookIcon from '@app/redesign/assets/book_open_blue.svg';

const { Box, Link, Typography } = mui;

const PERF_ADVISOR_DOCS_URL =
  'https://docs.yugabyte.com/preview/yugabyte-platform/alerts-monitoring/performance-advisor/';

const ACCENT = '#2b59c3';

// Set explicitly: legacy stylesheets size paragraphs inside tabs.
const BODY_TEXT = { fontSize: '13px', lineHeight: '16px', fontWeight: 400 };

/** What a gated Monitoring view needs to offer its enable action. */
export interface MonitoringGate {
  onEnable: () => void;
  disabled: boolean;
}

export const MonitoringEmptyStateKind = {
  DATABASES: 'databases',
  CLUSTER_LOAD: 'clusterLoad',
  ADVANCED_METRICS: 'advancedMetrics'
} as const;
export type MonitoringEmptyStateKind =
  (typeof MonitoringEmptyStateKind)[keyof typeof MonitoringEmptyStateKind];

const ICONS: Record<MonitoringEmptyStateKind, FC<SVGProps<SVGSVGElement>>> = {
  [MonitoringEmptyStateKind.DATABASES]: DatabasesIcon,
  [MonitoringEmptyStateKind.CLUSTER_LOAD]: ClusterLoadIcon,
  [MonitoringEmptyStateKind.ADVANCED_METRICS]: MetricsIcon
};

interface MonitoringEmptyStateProps {
  kind: MonitoringEmptyStateKind;
  universeUuid: string;
  gate: MonitoringGate;
}

export const MonitoringEmptyState: FC<MonitoringEmptyStateProps> = ({
  kind,
  universeUuid,
  gate
}) => {
  const { t } = useTranslation('translation', {
    keyPrefix: 'clusterDetail.monitoring.emptyState'
  });
  // Databases needs Performance Monitoring; the others need Advanced Observability.
  const requirement =
    kind === MonitoringEmptyStateKind.DATABASES ? 'perfMonitoring' : 'advancedObservability';
  const Icon = ICONS[kind];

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
          <Typography
            component="p"
            sx={{
              '&&': { ...BODY_TEXT, margin: '12px 0 0', color: '#0b1117' },
              '& strong': { fontSize: 'inherit', fontWeight: 600 }
            }}
          >
            <Trans
              t={t}
              i18nKey={`${requirement}.note`}
              values={{ feature: t(`${kind}.title`) }}
              components={{
                bold: <strong />,
                line: <Box component="span" sx={{ display: 'block', mt: '4px' }} />
              }}
            />
          </Typography>
        </Box>
        <Box sx={{ display: 'flex', gap: '7px' }}>
          <RbacValidator
            isControl
            accessRequiredOn={{
              onResource: universeUuid,
              ...ApiPermissionMap.REGISTER_UNIVERSE_TO_PERF_ADVISOR
            }}
          >
            <YBButton
              variant="primary"
              disabled={gate.disabled}
              onClick={gate.onEnable}
              dataTestId={`MonitoringEmptyState-${kind}-Enable`}
              sx={{
                height: '32px',
                padding: '4px 12px',
                borderRadius: '8px',
                fontSize: '13px',
                lineHeight: '16px',
                fontWeight: 600
              }}
            >
              {t(`${requirement}.enable`)}
            </YBButton>
          </RbacValidator>
        </Box>
        <Link
          href={PERF_ADVISOR_DOCS_URL}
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
          {t(`${requirement}.learnMore`)}
        </Link>
      </Box>
    </Box>
  );
};
