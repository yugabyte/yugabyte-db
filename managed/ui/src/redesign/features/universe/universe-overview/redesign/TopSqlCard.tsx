// Copyright YugabyteDB, Inc.

import { FC } from 'react';
import { makeStyles } from '@material-ui/core';
import { useSlowQueriesApi } from '../../../../../components/queries/helpers/queriesHelper';
import {
  MonitoringItem,
  getMonitoringItemPath
} from '../../../../../components/universes/Monitoring/monitoringUrlHelpers';
import { Highlighter } from '../../../../../helpers/Highlighter';
import { formatQueryTime } from '../../../../../components/metrics/MetricsPanel/QueryDisplayPanel';
import { DrillLink, OverviewCard } from './OverviewCard';

const useStyles = makeStyles({
  table: { border: '1px solid #DFE5ED', borderRadius: 8, padding: '0 16px', width: '100%' },
  row: {
    display: 'flex',
    gap: 16,
    alignItems: 'center',
    height: 39,
    borderBottom: '1px solid #E5E9EF',
    '&:last-child': { borderBottom: 'none' }
  },
  status: { fontSize: 13, color: '#4E5F6D' },
  head: { height: 38, '& > div': { fontSize: 11, fontWeight: 600, color: '#15191E' } },
  query: { flex: 1, minWidth: 1 },
  num: { width: 100, textAlign: 'right', fontSize: 13, color: '#15191E' },
  db: {
    width: 110,
    fontSize: 13,
    color: '#0B1117',
    overflow: 'hidden',
    textOverflow: 'ellipsis',
    whiteSpace: 'nowrap'
  },
  snippet: {
    height: 26,
    margin: 0,
    padding: '0 8px',
    background: '#F5F7F9',
    border: '1px solid #DFE5ED',
    borderRadius: 3,
    fontSize: 13,
    lineHeight: '24px',
    color: '#0B1117',
    whiteSpace: 'nowrap',
    overflow: 'hidden',
    textOverflow: 'ellipsis'
  }
});

export const TopSqlCard: FC<{ universeUUID: string; limit?: number }> = ({
  universeUUID,
  limit = 5
}) => {
  const classes = useStyles();
  // Same opt-in as the old overview and the Slow Queries tab.
  const enabled = localStorage.getItem('__yb_query_monitoring__') === 'true';
  const { ysqlQueries, errors, isError, loading } = useSlowQueriesApi({ universeUUID, enabled });
  const top = [...ysqlQueries]
    .sort((a: any, b: any) => b.total_time - a.total_time)
    .slice(0, limit);

  if (!enabled) return null;

  const failed = isError || Object.keys(errors).length > 0;
  const status = failed
    ? 'Could not load queries'
    : !top.length && (loading ? 'Loading...' : 'No queries');

  return (
    <OverviewCard title="Top SQL Statements">
      <div className={classes.table}>
        <div className={`${classes.row} ${classes.head}`}>
          <div className={classes.query}>Query</div>
          <div className={classes.num}>Total Exec Time</div>
          <div className={classes.num}>Mean Latency</div>
          <div className={classes.db}>Database</div>
        </div>
        {status && (
          <div className={classes.row}>
            <div className={classes.status}>{status}</div>
          </div>
        )}
        {top.map((q: any) => (
          <div key={`${q.queryid}/${q.datname}`} className={classes.row}>
            <div className={classes.query}>
              <Highlighter type="sql" text={q.query} element="pre" className={classes.snippet} />
            </div>
            <div className={classes.num}>{formatQueryTime(q.total_time)}</div>
            <div className={classes.num}>{formatQueryTime(q.mean_time)}</div>
            <div className={classes.db}>{q.datname}</div>
          </div>
        ))}
      </div>
      <DrillLink
        to={`${getMonitoringItemPath(universeUUID, MonitoringItem.QUERIES)}?tab=slow-queries`}
      >
        View Slow Queries
      </DrillLink>
    </OverviewCard>
  );
};
