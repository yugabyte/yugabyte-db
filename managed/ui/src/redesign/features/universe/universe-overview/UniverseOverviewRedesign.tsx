// Copyright YugabyteDB, Inc.

import { FC } from 'react';
import { makeStyles } from '@material-ui/core';
import { useGetUniverse } from '@app/v2/api/universe/universe';
import { InfraSummaryCard } from './redesign/InfraSummaryCard';
import { HealthCheckCard } from './redesign/HealthCheckCard';
import { InstanceConfigCard } from './redesign/InstanceConfigCard';
import { KeyMetricsCard } from './redesign/KeyMetricsCard';
import { getPrimaryCluster, isDedicated, isKubernetes } from './redesign/utils';
import { TopSqlCard } from './redesign/TopSqlCard';
import { PlacementMapCard } from './redesign/PlacementMapCard';

const useStyles = makeStyles({
  root: { display: 'flex', flexDirection: 'column', gap: 16, padding: 0, fontFamily: 'Inter, sans-serif' },
  row: { display: 'flex', gap: 16, alignItems: 'stretch' }
});

interface Props {
  universeUUID: string;
  universeLbState: any;
  healthCheck: any;
}

export const UniverseOverviewRedesign: FC<Props> = ({ universeUUID, universeLbState, healthCheck }) => {
  const classes = useStyles();
  const { data: universe } = useGetUniverse(universeUUID);

  if (!universe) return null;
  const primary = getPrimaryCluster(universe);

  return (
    <div className={classes.root}>
      <InfraSummaryCard universe={universe} />
      <div className={classes.row}>
        <HealthCheckCard universeUUID={universeUUID} healthCheck={healthCheck} lbState={universeLbState?.data} />
        <InstanceConfigCard universe={universe} />
      </div>
      <KeyMetricsCard
        universeUUID={universeUUID}
        nodePrefix={universe.info?.node_prefix}
        tserverOnly={isDedicated(primary) && !isKubernetes(primary)}
      />
      <div className={classes.row}>
        <TopSqlCard universeUUID={universeUUID} />
        <PlacementMapCard universe={universe} />
      </div>
    </div>
  );
};
