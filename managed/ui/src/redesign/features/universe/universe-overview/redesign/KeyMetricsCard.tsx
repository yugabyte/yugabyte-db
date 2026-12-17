// Copyright YugabyteDB, Inc.

import { FC, useState } from 'react';
import { useQuery } from 'react-query';
import { makeStyles } from '@material-ui/core';
import { mui, YBButton, YBLineChart, YBSelect } from '@yugabyte-ui-library/core';
import { getQueryMetrics } from '../../../../../actions/graph';
import RefreshIcon from '../../../../assets/monitoring/refresh.svg';
import { DrillLink, OverviewCard } from './OverviewCard';

const { MenuItem } = mui;

const PERIODS = [
  { label: 'Last 1 hour', seconds: 3600 },
  { label: 'Last 6 hours', seconds: 6 * 3600 },
  { label: 'Last 24 hours', seconds: 24 * 3600 },
  { label: 'Last 7 days', seconds: 7 * 24 * 3600 }
];
const METRICS = ['ysql_server_rpc_per_second', 'ysql_sql_latency', 'cpu_usage', 'disk_usage'];

const useStyles = makeStyles({
  header: { display: 'flex', justifyContent: 'flex-end', gap: 8, marginTop: -44, marginBottom: 0 },
  groups: { display: 'flex', gap: 32, paddingRight: 8 },
  group: { flex: 1, minWidth: 1, display: 'flex', flexDirection: 'column', gap: 8 },
  groupTitle: { fontSize: 13, fontWeight: 600, lineHeight: '20px', color: '#15191E' },
  charts: { display: 'flex', gap: 8 },
  chart: { flex: 1, minWidth: 1 },
  disk: {
    flex: 1, minWidth: 1, height: 200, boxSizing: 'border-box', padding: '8px 16px 48px 8px', display: 'flex',
    flexDirection: 'column', gap: 8, border: '1px solid #DFE5ED', borderRadius: 8
  },
  diskTitle: { fontSize: 13, fontWeight: 600, lineHeight: '16px', color: '#0B1117' },
  diskValue: { flex: 1, display: 'flex', alignItems: 'flex-end', gap: 8, fontSize: 22, fontWeight: 600, lineHeight: '24px', color: '#15191E', '& span': { fontSize: 13, fontWeight: 400, color: '#667384', lineHeight: '20px' } },
  bar: { height: 8, borderRadius: 8, background: '#E9EDF2', overflow: 'hidden' },
  barFill: { height: 8, borderRadius: 8, background: '#3988EE' },
  labels: { display: 'flex', justifyContent: 'space-between', fontSize: 11, lineHeight: '16px', color: '#667384' }
});

type Trace = { name: string; x: number[]; y: (string | number)[] };
const MAX_POINTS = 60;
// Averages points into at most MAX_POINTS buckets; the API returns one point per few seconds, which smooths into a squeezed zigzag.
const toSeries = (traces: Trace[] = []) =>
  traces.map((t) => {
    const step = Math.max(1, Math.ceil(t.x.length / MAX_POINTS));
    const data: [number, number][] = [];
    for (let i = 0; i < t.x.length; i += step) {
      const ys = t.y.slice(i, i + step).map(Number).filter((v) => !isNaN(v));
      if (ys.length) data.push([Number(t.x[i]), ys.reduce((a, b) => a + b, 0) / ys.length]);
    }
    return { name: t.name, data };
  });
const fmt = (v: number) => (Math.abs(v) >= 100 ? Math.round(v) : Math.round(v * 100) / 100).toLocaleString();
const fmtAxis = (v: number) => (Math.abs(v) < 1 ? Math.round(v * 10) / 10 : Math.round(v)).toLocaleString();
const last = (t?: Trace) => (t?.y?.length ? Number(t.y[t.y.length - 1]) : undefined);

export const KeyMetricsCard: FC<{ universeUUID: string; nodePrefix?: string }> = ({
  universeUUID,
  nodePrefix
}) => {
  const classes = useStyles();
  const [period, setPeriod] = useState(0);

  const { data, refetch, isFetching } = useQuery(
    ['overviewKeyMetrics', nodePrefix, period],
    () => {
      const end = Math.floor(Date.now() / 1000);
      return getQueryMetrics({
        start: end - PERIODS[period].seconds,
        end,
        nodePrefix,
        metrics: METRICS
      });
    },
    { enabled: !!nodePrefix, refetchInterval: 60_000 }
  );

  const traces = (m: string): Trace[] => (Array.isArray(data?.[m]?.data) ? data[m].data : []);
  const disk = traces('disk_usage');
  const usedS = last(disk.find((t) => t.name?.toLowerCase() === 'used'));
  const free = last(disk.find((t) => t.name?.toLowerCase() === 'free'));
  const size = last(disk.find((t) => t.name?.toLowerCase() === 'size')) ?? (usedS !== undefined && free !== undefined ? usedS + free : undefined);
  const used = usedS ?? (size !== undefined && free !== undefined ? size - free : undefined);
  const usedPct = used !== undefined && size ? Math.round((used / size) * 100) : 0;

  const lineChart = (metric: string, title: string, yAxisMinMaxOnly = true, yAxisMax?: number) => (
    <div className={classes.chart}>
      <YBLineChart title={title} series={toSeries(traces(metric))} yAxisMinMaxOnly={yAxisMinMaxOnly} yAxisMax={yAxisMax} hideXAxisLabels yAxisFormatter={fmtAxis} tooltipValueFormatter={fmt} height={200} />
    </div>
  );

  return (
    <OverviewCard title="Key Metrics">
      <div className={classes.header}>
        <YBSelect
          dataTestId="KeyMetricsCard-Period"
          value={period}
          onChange={(e) => setPeriod(Number(e.target.value))}
          renderValue={(v) => PERIODS[Number(v)].label}
          sx={{ width: 180, '& [class*="MuiInputBase-root"]': { height: '32px' }, '& [class*="MuiInputBase-input"]': { fontSize: '13px' } }}
        >
          {PERIODS.map((p, i) => (
            <MenuItem key={p.label} value={i}>
              {p.label}
            </MenuItem>
          ))}
        </YBSelect>
        <YBButton
          variant="secondary"
          size="medium"
          dataTestId="KeyMetricsCard-Refresh"
          startIcon={<RefreshIcon width={24} height={24} />}
          disabled={isFetching}
          onClick={() => refetch()}
        />
      </div>
      <div className={classes.groups}>
        <div className={classes.group}>
          <div className={classes.groupTitle}>Workload</div>
          <div className={classes.charts}>
            {lineChart('ysql_server_rpc_per_second', 'Operations/Sec')}
            {lineChart('ysql_sql_latency', 'Average Latency (ms)')}
          </div>
        </div>
        <div className={classes.group}>
          <div className={classes.groupTitle}>Resources</div>
          <div className={classes.charts}>
            {lineChart('cpu_usage', 'CPU Usage (%)', false, 100)}
            <div className={classes.disk}>
              <div className={classes.diskTitle}>Disk Usage</div>
              <div className={classes.diskValue}>
                {used !== undefined ? Math.round(used) : '-'}
                <span>GB of {size !== undefined ? `${Math.round(size)} GB` : '-'}</span>
              </div>
              <div className={classes.bar}>
                <div className={classes.barFill} style={{ width: `${usedPct}%` }} />
              </div>
              <div className={classes.labels}>
                <span>{usedPct}% used</span>
                <span>{free !== undefined ? `${Math.round(free)} GB free` : ''}</span>
              </div>
            </div>
          </div>
        </div>
      </div>
      <DrillLink to={`/universes/${universeUUID}/metrics`}>View All Metrics</DrillLink>
    </OverviewCard>
  );
};
