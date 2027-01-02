// Copyright YugabyteDB, Inc.

import { FC, useEffect, useRef } from 'react';
import { useDispatch, useSelector } from 'react-redux';
import { makeStyles } from '@material-ui/core';
import { useGetUniverse } from '@app/v2/api/universe/universe';
import {
  fetchUniverseLbState,
  fetchUniverseLbStateResponse,
  getHealthCheck,
  getHealthCheckResponse
} from '../../../../actions/universe';
import { YBErrorIndicator, YBLoading } from '../../../../components/common/indicators';
import { isDisabled } from '../../../../utils/LayoutUtils';
import { TargetType, Task, TaskState } from '../../tasks/dtos';
import { InfraSummaryCard } from './redesign/InfraSummaryCard';
import { HealthCheckCard } from './redesign/HealthCheckCard';
import { InstanceConfigCard } from './redesign/InstanceConfigCard';
import { KeyMetricsCard } from './redesign/KeyMetricsCard';
import { getPrimaryCluster, isDedicated, isKubernetes } from './redesign/utils';
import { TopSqlCard } from './redesign/TopSqlCard';
import { PlacementMapCard } from './redesign/PlacementMapCard';

const ACTIVE_TASK_STATES: string[] = [
  TaskState.CREATED,
  TaskState.INITIALIZING,
  TaskState.RUNNING,
  TaskState.ABORT
];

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
  hasSettingsTab: boolean;
  hasHealthTab: boolean;
}

export const UniverseOverviewRedesign: FC<Props> = ({
  universeUUID,
  universeLbState,
  healthCheck,
  hasSettingsTab,
  hasHealthTab
}) => {
  const classes = useStyles();
  const dispatch = useDispatch<any>();
  const isHealthDisabled = useSelector((state: any) =>
    isDisabled(state.customer.currentCustomer.data.features, 'universes.details.health')
  );
  const { data: universe, isLoading, refetch } = useGetUniverse(universeUUID);
  const tasks = useSelector((state: any) =>
    (state.tasks.customerTaskList as Task[] | undefined)?.filter(
      (task) => task.targetUUID === universeUUID
    )
  );
  const updateInProgress = useSelector(
    (state: any) => !!state.universe.currentUniverse?.data?.universeDetails?.updateInProgress
  );
  // Read replica tasks target a Cluster, so any target counts as running.
  const isTaskRunning = !!tasks?.some((task) => ACTIVE_TASK_STATES.includes(task.status));
  const createTaskStatus = tasks?.find(
    (task) => task.target === TargetType.UNIVERSE && task.type === 'Create'
  )?.status;
  const previous = useRef({ isTaskRunning, createTaskStatus });

  // Acts on changes only: the tab remounts on every visit, with old tasks still in the list.
  useEffect(() => {
    const before = previous.current;
    previous.current = { isTaskRunning, createTaskStatus };
    if (before.isTaskRunning && !isTaskRunning) {
      void refetch().then(({ data }) => {
        // The LB state API rejects paused universes.
        if (data?.info?.universe_paused) return;
        dispatch(fetchUniverseLbState(universeUUID)).then((response: any) =>
          dispatch(fetchUniverseLbStateResponse(response.payload))
        );
      });
    }
    const justCreated =
      !!before.createTaskStatus &&
      before.createTaskStatus !== TaskState.SUCCESS &&
      createTaskStatus === TaskState.SUCCESS;
    if (justCreated && !isHealthDisabled) {
      dispatch(getHealthCheck(universeUUID)).then((response: any) =>
        dispatch(getHealthCheckResponse(response.payload))
      );
    }
  }, [isTaskRunning, createTaskStatus, refetch, dispatch, universeUUID, isHealthDisabled]);

  if (isLoading) return <YBLoading />;
  if (!universe) {
    return <YBErrorIndicator customErrorMessage="Could not load the universe overview." />;
  }
  const primary = getPrimaryCluster(universe);

  return (
    <div className={classes.root}>
      <InfraSummaryCard universe={universe} hasSettingsTab={hasSettingsTab} />
      <div className={classes.row}>
        <HealthCheckCard
          universeUUID={universeUUID}
          healthCheck={healthCheck}
          lbState={universeLbState?.data}
          hideDbCheck={isHealthDisabled}
          hasHealthTab={hasHealthTab}
          updateInProgress={updateInProgress}
          universePaused={!!universe.info?.universe_paused}
        />
        <InstanceConfigCard universe={universe} hasSettingsTab={hasSettingsTab} />
      </div>
      <KeyMetricsCard
        universeUUID={universeUUID}
        nodePrefix={universe.info?.node_prefix}
        isKubernetes={isKubernetes(primary)}
        hasMasterNodes={isDedicated(primary) && !isKubernetes(primary)}
      />
      <div className={classes.row}>
        <TopSqlCard universeUUID={universeUUID} />
        <PlacementMapCard universe={universe} />
      </div>
    </div>
  );
};
