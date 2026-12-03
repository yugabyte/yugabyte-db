// Copyright YugabyteDB, Inc.

import { FC } from 'react';
import { makeStyles } from '@material-ui/core';
import { DrillLink, OverviewCard } from './OverviewCard';

const useStyles = makeStyles({
  placeholder: {
    height: 228, display: 'flex', alignItems: 'center', justifyContent: 'center',
    border: '1px dashed #D7DEE4', borderRadius: 8, fontSize: 13, color: '#4E5F6D'
  }
});

// shortcut: placeholder until the charts are built, swap the block for the metric groups.
export const KeyMetricsCard: FC<{ universeUUID: string }> = ({ universeUUID }) => {
  const classes = useStyles();
  return (
    <OverviewCard title="Key Metrics">
      <div className={classes.placeholder}>Charts coming soon</div>
      <DrillLink to={`/universes/${universeUUID}/metrics`}>View All Metrics</DrillLink>
    </OverviewCard>
  );
};
