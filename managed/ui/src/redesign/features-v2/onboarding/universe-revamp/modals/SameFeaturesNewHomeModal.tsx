import { FC, useCallback, useState } from 'react';
import { useTranslation } from 'react-i18next';
import { YBButton, YBModal, mui } from '@yugabyte-ui-library/core';

import BulletIcon from '@app/redesign/assets/what-changed/bullet.svg';
import NavArrowIcon from '@app/redesign/assets/what-changed/nav-arrow.svg';
import { requestOpenDetailSettingsPopover } from '../popovers/DetailSettingsPopover';
import {
  ArrowWrap,
  BulletWrap,
  FooterActions,
  NoteCard,
  PathMappingLabel,
  PathMappingRow
} from './HelperComponent';

const { Box, Typography } = mui;

interface SameFeaturesNewHomeModalProps {
  open: boolean;
  onClose: () => void;
  showAuditLogSection: boolean;
  showMetrics: boolean;
  showQueries: boolean;
}

interface PathMapping {
  thenKey: string;
  nowPrefixKey: string;
  nowPathKey: string;
}

interface MovedSection {
  titleKey: string;
  rows: PathMapping[];
}

const AUDIT_LOG_SECTION: MovedSection = {
  titleKey: 'databaseAuditLog',
  rows: [
    {
      thenKey: 'databaseAuditLogs',
      nowPrefixKey: 'settings',
      nowPathKey: 'nowLogs'
    },
    {
      thenKey: 'databaseAuditLogExport',
      nowPrefixKey: 'settings',
      nowPathKey: 'nowTelemetryExport'
    }
  ]
};

const METRICS_SECTION: MovedSection = {
  titleKey: 'metrics',
  rows: [{ thenKey: 'metrics', nowPrefixKey: 'monitoring', nowPathKey: 'nowMetrics' }]
};

const QUERIES_SECTION: MovedSection = {
  titleKey: 'queries',
  rows: [
    { thenKey: 'slowQueries', nowPrefixKey: 'monitoring', nowPathKey: 'nowQueries' },
    { thenKey: 'liveQueries', nowPrefixKey: 'monitoring', nowPathKey: 'nowQueries' }
  ]
};

export const SameFeaturesNewHomeModal: FC<SameFeaturesNewHomeModalProps> = ({
  open,
  onClose,
  showAuditLogSection,
  showMetrics,
  showQueries
}) => {
  const { t } = useTranslation('translation', {
    keyPrefix: 'onBoarding.sameFeaturesNewHomeModal'
  });
  // Closing dismisses the audit-log step, which flips showAuditLogSection while the modal
  // animates out; keep the variant it opened with.
  const [withAuditLog, setWithAuditLog] = useState(showAuditLogSection);
  if (open && withAuditLog !== showAuditLogSection) {
    setWithAuditLog(showAuditLogSection);
  }

  const handleClose = useCallback(() => {
    onClose();
    // Defer so the close click does not immediately click-away the Settings tip.
    window.setTimeout(() => requestOpenDetailSettingsPopover(), 0);
  }, [onClose]);

  const sections = [
    ...(withAuditLog ? [AUDIT_LOG_SECTION] : []),
    ...(showMetrics ? [METRICS_SECTION] : []),
    ...(showQueries ? [QUERIES_SECTION] : [])
  ];

  return (
    <YBModal
      open={open}
      onClose={handleClose}
      title={t('title')}
      titleSeparator
      size="md"
      overrideWidth={600}
      overrideHeight="auto"
      hideCloseBtn={false}
      // Above OnBoardingBanner (2100) and HighlightedStatsPanel (2040).
      sx={{ zIndex: 2300 }}
      // yba YBModal only mounts actions when submit/cancel labels are set;
      // customButtonTemplate then replaces the default submit control.
      submitLabel={t('close')}
      dialogContentProps={{
        dividers: false,
        sx: {
          padding: '16px 16px 24px !important',
          backgroundColor: '#FFFFFF',
          display: 'flex',
          flexDirection: 'column',
          gap: '16px'
        }
      }}
      customButtonTemplate={
        <FooterActions>
          <YBButton
            variant="secondary"
            size="large"
            onClick={handleClose}
            dataTestId="same-features-new-home-modal-close"
          >
            {t('close')}
          </YBButton>
        </FooterActions>
      }
    >
      <Typography
        sx={{
          fontSize: '13px',
          fontWeight: 400,
          lineHeight: '18px',
          color: 'grey.900'
        }}
      >
        {t('description')}
      </Typography>

      {sections.map((section) => (
        <NoteCard key={section.titleKey}>
          <Typography
            sx={{
              fontSize: '13px',
              fontWeight: 600,
              lineHeight: '16px',
              letterSpacing: '0.065px',
              color: 'grey.900'
            }}
          >
            {t(section.titleKey)}
          </Typography>
          {section.rows.map((row) => (
            <PathMappingRow key={row.thenKey}>
              <PathMappingLabel>
                <BulletWrap>
                  <BulletIcon />
                </BulletWrap>
                <Typography
                  sx={{
                    fontSize: '13px',
                    fontWeight: 400,
                    lineHeight: '18px',
                    color: 'grey.900',
                    whiteSpace: 'nowrap'
                  }}
                >
                  {t(row.thenKey)}
                </Typography>
              </PathMappingLabel>
              <ArrowWrap sx={{ width: '18px' }}>
                <NavArrowIcon />
              </ArrowWrap>
              <Typography
                sx={{
                  fontSize: '13px',
                  fontWeight: 400,
                  lineHeight: '18px',
                  color: 'grey.900',
                  whiteSpace: 'nowrap'
                }}
              >
                <Box component="span" sx={{ fontWeight: 600 }}>
                  {t(row.nowPrefixKey)}
                </Box>
                <Box component="span" sx={{ color: 'grey.700' }}>
                  {'  '}
                </Box>
                {'/  '}
                <Box component="span" sx={{ color: '#735AF5', fontWeight: 600 }}>
                  {t(row.nowPathKey)}
                </Box>
              </Typography>
            </PathMappingRow>
          ))}
        </NoteCard>
      ))}
    </YBModal>
  );
};
