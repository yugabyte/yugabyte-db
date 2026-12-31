/*
 * Copyright 2026 YugabyteDB, Inc. and Contributors
 * Licensed under the Polyform Free Trial License 1.0.0 (the "License")
 * You may not use this file except in compliance with the License. You may obtain a copy of the License at
 * http://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt
 */

import { useState } from 'react';
import { useTranslation } from 'react-i18next';
import { makeStyles } from '@material-ui/core';
import { OperationBannerVariant, YBOperationBanner } from '@yugabyte-ui-library/core';

import { UpgradeLinuxVersionModal } from '@app/components/configRedesign/providerRedesign/components/linuxVersionCatalog/UpgradeLinuxVersionModal';
import { YBButton } from '@app/redesign/components';
import { Task } from '../../dtos';
import { OperationBannerWaveIcon } from './operationBannerIcons';

interface LinuxUpgradePrecheckTaskBannerProps {
  task: Task;
  universeData: any;
  onDismiss: () => void;
}

const BANNER_TEST_ID = 'linux-upgrade-precheck-task-banner';

// Same white styling as DbUpgradePrecheckTaskBanner.
const useStyles = makeStyles((theme) => ({
  white: {
    '&&': {
      background: theme.palette.common.white,
      border: `1px solid ${theme.palette.grey[200]}`
    }
  }
}));

export const LinuxUpgradePrecheckTaskBanner = ({
  task,
  universeData,
  onDismiss
}: LinuxUpgradePrecheckTaskBannerProps) => {
  const [isModalOpen, setIsModalOpen] = useState(false);
  const classes = useStyles();
  const { t } = useTranslation('translation', {
    keyPrefix: 'universeActions.dbUpgrade.clusterBanner.linuxPrecheckPassed'
  });

  return (
    <>
      <YBOperationBanner
        variant={OperationBannerVariant.Info}
        dense
        minHeight={46}
        showDivider={false}
        iconCircle={false}
        icon={<OperationBannerWaveIcon />}
        className={classes.white}
        title={t('title')}
        message={t('description')}
        action={
          <YBButton
            variant="secondary"
            size="medium"
            data-testid={`${BANNER_TEST_ID}-upgrade-button`}
            onClick={() => setIsModalOpen(true)}
          >
            {t('action')}
          </YBButton>
        }
        dismissable
        onClose={onDismiss}
      />
      {isModalOpen && universeData && (
        <UpgradeLinuxVersionModal
          visible={isModalOpen}
          onHide={() => setIsModalOpen(false)}
          universeData={universeData}
        />
      )}
    </>
  );
};
