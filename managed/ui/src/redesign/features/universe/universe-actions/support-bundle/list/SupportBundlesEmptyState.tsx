import { useTranslation } from 'react-i18next';
import { mui, yba } from '@yugabyte-ui-library/core';

import { RbacValidator } from '@app/redesign/features/rbac/common/RbacApiPermValidator';
import ReportIcon from '@app/redesign/assets/approved/report.svg';

import { getSupportBundleAccess } from '../supportBundleAccess';

const { Box, Typography } = mui;
const { YBButton } = yba;

interface SupportBundlesEmptyStateProps {
  /** Null for YBA platform log bundles. */
  universeUuid: string | null;
  onCreateBundle?: () => void;
}

export const SupportBundlesEmptyState = ({
  universeUuid,
  onCreateBundle
}: SupportBundlesEmptyStateProps) => {
  const { t } = useTranslation('translation', {
    keyPrefix: 'universeActions.supportBundleV2.list'
  });
  const context = universeUuid ? undefined : 'platform';
  return (
    <Box
      display="flex"
      flexDirection="column"
      alignItems="center"
      gap={2}
      padding="60px 120px"
      textAlign="center"
      data-testid="SupportBundlesEmptyState"
    >
      <Box color="grey.900" display="flex">
        <ReportIcon width={48} height={48} />
      </Box>
      <Typography variant="h5" color="text.primary">
        {t('emptyTitle', { context })}
      </Typography>
      <Typography variant="body2" color="grey.700">
        {t('emptyBody', { context })}
      </Typography>
      <RbacValidator
        isControl
        accessRequiredOn={getSupportBundleAccess(universeUuid).create}
        popOverOverrides={{ zIndex: 100000 }}
      >
        <YBButton
          variant="ybaPrimary"
          size="large"
          disabled={!onCreateBundle}
          onClick={onCreateBundle}
          dataTestId="SupportBundlesEmptyState-Create"
        >
          {t('emptyCreate', { context })}
        </YBButton>
      </RbacValidator>
    </Box>
  );
};
