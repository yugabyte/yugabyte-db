// Copyright YugabyteDB, Inc.

import { FC } from 'react';
import { useSelector } from 'react-redux';
import { makeStyles } from '@material-ui/core';
import moment from 'moment';
import { getPromiseState } from '../../../../../utils/PromiseUtils';
import HealthyIcon from '../../../../assets/overview/health-healthy.svg';
import UnhealthyIcon from '../../../../assets/overview/health-unhealthy.svg';
import NotCompletedIcon from '../../../../assets/overview/health-not-completed.svg';
import CheckIcon from '../../../../assets/overview/check-success.svg';
import ErrorIcon from '../../../../assets/overview/check-error.svg';
import NoneIcon from '../../../../assets/overview/check-none.svg';
import { DrillLink, OverviewCard } from './OverviewCard';

const useStyles = makeStyles({
  body: { flex: 1, display: 'flex', alignItems: 'stretch', padding: '8px 0' },
  item: {
    flex: 1,
    display: 'flex',
    flexDirection: 'column',
    alignItems: 'center',
    gap: 8,
    height: 136,
    padding: '0 16px'
  },
  divider: { width: 1, background: '#E9EEF2' },
  title: {
    fontSize: 13,
    fontWeight: 600,
    lineHeight: '16px',
    color: '#0B1117',
    textAlign: 'center'
  },
  result: { display: 'flex', alignItems: 'center', justifyContent: 'center', gap: 12 },
  status: {
    display: 'flex',
    alignItems: 'center',
    gap: 4,
    fontSize: 13,
    fontWeight: 600,
    lineHeight: '16px',
    '& svg': { width: 18, height: 18 }
  },
  healthy: { color: '#097345' },
  error: { color: '#DA1515' },
  neutral: { color: '#4E5F6D' },
  time: { fontSize: 11.5, lineHeight: '16px', color: '#4E5F6D' }
});

type Tone = 'healthy' | 'error' | 'neutral';

interface Props {
  universeUUID: string;
  healthCheck: any;
  lbState: { isEnabled?: boolean; isIdle?: boolean } | undefined;
  hideDbCheck?: boolean;
  hasHealthTab: boolean;
  updateInProgress: boolean;
  universePaused: boolean;
}

export const HealthCheckCard: FC<Props> = ({
  universeUUID,
  healthCheck,
  lbState,
  hideDbCheck,
  hasHealthTab,
  updateInProgress,
  universePaused
}) => {
  const classes = useStyles();
  // Not loaded yet, or the request failed.
  const fetched = !!healthCheck && getPromiseState(healthCheck).isSuccess();
  const report =
    fetched && healthCheck.data?.length ? healthCheck.data[healthCheck.data.length - 1] : null;
  // A report with no node entries checked nothing.
  const last = report?.data?.length ? report : null;
  // Fetched instead of the health check when the health feature is disabled.
  const alerts = useSelector((state: any) => state.customer.alerts);
  const alertCount = alerts?.alertsList?.length ?? 0;
  const errors = last?.data?.filter((c: any) => c.has_error).length ?? 0;

  // Same three-state DB check as the design: not completed / unhealthy / healthy.
  const db: { Heart: FC<any>; Icon: FC<any>; text: string; tone: Tone } = !last
    ? {
        Heart: NotCompletedIcon,
        Icon: NoneIcon,
        text: fetched ? 'No completed check' : 'Status unavailable',
        tone: 'neutral'
      }
    : errors
      ? {
          Heart: UnhealthyIcon,
          Icon: ErrorIcon,
          text: `${errors} ${errors === 1 ? 'Error' : 'Errors'}`,
          tone: 'error'
        }
      : { Heart: HealthyIcon, Icon: CheckIcon, text: 'All checks passed', tone: 'healthy' };

  const alert: { Heart: FC<any>; Icon: FC<any>; text: string; tone: Tone } = !alerts?.updated
    ? { Heart: NotCompletedIcon, Icon: NoneIcon, text: 'Status unavailable', tone: 'neutral' }
    : alertCount
      ? {
          Heart: UnhealthyIcon,
          Icon: ErrorIcon,
          text: `${alertCount} ${alertCount === 1 ? 'Alert' : 'Alerts'}`,
          tone: 'error'
        }
      : { Heart: HealthyIcon, Icon: CheckIcon, text: 'No active alerts', tone: 'healthy' };

  // The LB state is never cleared, so a paused universe may still hold an earlier one.
  const lb: { Heart: FC<any>; Icon: FC<any>; text: string; tone: Tone } =
    universePaused || updateInProgress || lbState?.isEnabled === undefined
      ? {
          Heart: NotCompletedIcon,
          Icon: NoneIcon,
          text: updateInProgress ? 'Universe task in progress' : 'Status unavailable',
          tone: 'neutral'
        }
      : !lbState.isEnabled
        ? { Heart: UnhealthyIcon, Icon: ErrorIcon, text: 'Load balancer disabled', tone: 'error' }
        : lbState.isIdle
          ? { Heart: HealthyIcon, Icon: CheckIcon, text: 'Balanced', tone: 'healthy' }
          : {
              Heart: NotCompletedIcon,
              Icon: NoneIcon,
              text: 'Load balance in progress',
              tone: 'neutral'
            };

  return (
    <OverviewCard title="Health Check" bodyless>
      <div className={classes.body}>
        {hideDbCheck ? (
          <div className={classes.item}>
            <alert.Heart width={40} height={40} />
            <div className={classes.title}>Alerts</div>
            <div className={classes.result}>
              <span className={`${classes.status} ${classes[alert.tone]}`}>
                <alert.Icon />
                {alert.text}
              </span>
            </div>
            <DrillLink to="/alerts">View Alerts</DrillLink>
          </div>
        ) : (
          <div className={classes.item}>
            <db.Heart width={40} height={40} />
            <div className={classes.title}>DB Node Health Check</div>
            <div className={classes.result}>
              <span className={`${classes.status} ${classes[db.tone]}`}>
                <db.Icon />
                {db.text}
              </span>
              {last && (
                <span className={classes.time}>{moment.utc(last.timestamp).local().fromNow()}</span>
              )}
            </div>
            {hasHealthTab && (
              <DrillLink to={`/universes/${universeUUID}/health`}>Last Report</DrillLink>
            )}
          </div>
        )}
        <div className={classes.divider} />
        <div className={classes.item}>
          <lb.Heart width={40} height={40} />
          <div className={classes.title}>Cluster Load Balancer</div>
          <div className={classes.result}>
            <span className={`${classes.status} ${classes[lb.tone]}`}>
              <lb.Icon />
              {lb.text}
            </span>
          </div>
        </div>
      </div>
    </OverviewCard>
  );
};
