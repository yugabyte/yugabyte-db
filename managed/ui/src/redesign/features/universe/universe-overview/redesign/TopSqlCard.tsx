// Copyright YugabyteDB, Inc.

import { FC } from 'react';
import { makeStyles } from '@material-ui/core';
import { useSlowQueriesApi } from '../../../../../components/queries/helpers/queriesHelper';
import {
  MonitoringItem,
  getMonitoringItemPath
} from '../../../../../components/universes/Monitoring/monitoringUrlHelpers';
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
  },
  kw: { color: '#D92525' }
});

const SQL_KEYWORDS =
  /\b(create table if not exists|insert into|delete from|select|update|values|where|from|set|on conflict|on)\b/gi;

export const TopSqlCard: FC<{ universeUUID: string; limit?: number }> = ({
  universeUUID,
  limit = 5
}) => {
  const classes = useStyles();
  const { ysqlQueries } = useSlowQueriesApi({ universeUUID, enabled: true });
  const top = [...ysqlQueries]
    .sort((a: any, b: any) => b.total_time - a.total_time)
    .slice(0, limit);

  return (
    <OverviewCard title="Top SQL Statements">
      <div className={classes.table}>
        <div className={`${classes.row} ${classes.head}`}>
          <div className={classes.query}>Query</div>
          <div className={classes.num}>Total Exec Time</div>
          <div className={classes.num}>Mean Latency</div>
          <div className={classes.db}>Database</div>
        </div>
        {top.map((q: any) => (
          <div key={q.queryid} className={classes.row}>
            <div className={classes.query}>
              <div className={classes.snippet}>
                {q.query.split(SQL_KEYWORDS).map((part: string, i: number) =>
                  i % 2 ? (
                    <span key={i} className={classes.kw}>
                      {part}
                    </span>
                  ) : (
                    part
                  )
                )}
              </div>
            </div>
            <div className={classes.num}>{(q.total_time / 1000).toFixed(2)} s</div>
            <div className={classes.num}>{q.mean_time.toFixed(1)} ms</div>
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
