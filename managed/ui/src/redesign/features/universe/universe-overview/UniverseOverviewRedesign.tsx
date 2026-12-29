// Copyright YugabyteDB, Inc.

import { FC, useEffect } from 'react';
import { useDispatch, useSelector } from 'react-redux';
import { makeStyles } from '@material-ui/core';
import { useGetUniverse } from '@app/v2/api/universe/universe';
import {
  fetchUniverseLbState,
  fetchUniverseLbStateResponse,
  getHealthCheck,
  getHealthCheckResponse
} from '../../../../actions/universe';
import { isDisabled } from '../../../../utils/LayoutUtils';
import { TargetType, Task, TaskState } from '../../tasks/dtos';
import { InfraSummaryCard } from './redesign/InfraSummaryCard';
import { HealthCheckCard } from './redesign/HealthCheckCard';
import { InstanceConfigCard } from './redesign/InstanceConfigCard';
import { KeyMetricsCard } from './redesign/KeyMetricsCard';
import { getPrimaryCluster, isDedicated, isKubernetes } from './redesign/utils';
import { TopSqlCard } from './redesign/TopSqlCard';
import { PlacementMapCard } from './redesign/PlacementMapCard';

const useStyles = makeStyles({
  root: {
    display: 'flex',
    flexDirection: 'column',
    gap: 16,
    padding: 0,
    fontFamily: 'Inter, sans-serif'
  },
  row: { display: 'flex', gap: 16, alignItems: 'stretch' }
});

interface Props {
  universeUUID: string;
  universeLbState: any;
  healthCheck: any;
}

export const UniverseOverviewRedesign: FC<Props> = ({
  universeUUID,
  universeLbState,
  healthCheck
}) => {
  const classes = useStyles();
  const dispatch = useDispatch<any>();
  const isHealthDisabled = useSelector((state: any) =>
    isDisabled(state.customer.currentCustomer.data.features, 'universes.details.health')
  );
  const { data: universe, refetch } = useGetUniverse(universeUUID);
  const createTaskStatus = useSelector((state: any) =>
    (state.tasks.customerTaskList as Task[] | undefined)?.find(
      (task) =>
        task.targetUUID === universeUUID &&
        task.target === TargetType.UNIVERSE &&
        task.type === 'Create'
    )
  )?.status;

  // What was fetched while the universe was being created is stale once the create succeeds.
  useEffect(() => {
    if (createTaskStatus === TaskState.SUCCESS) {
      void refetch();
      dispatch(fetchUniverseLbState(universeUUID)).then((response: any) =>
        dispatch(fetchUniverseLbStateResponse(response.payload))
      );
      if (!isHealthDisabled) {
        dispatch(getHealthCheck(universeUUID)).then((response: any) =>
          dispatch(getHealthCheckResponse(response.payload))
        );
      }
    }
  }, [createTaskStatus, refetch, dispatch, universeUUID, isHealthDisabled]);

  if (!universe) return null;
  const primary = getPrimaryCluster(universe);

  return (
    <div className={classes.root}>
      <InfraSummaryCard universe={universe} />
      <div className={classes.row}>
        <HealthCheckCard
          universeUUID={universeUUID}
          healthCheck={healthCheck}
          lbState={universeLbState?.data}
        />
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
