// Copyright YugabyteDB, Inc.

import { FC, useState } from 'react';
import { useQuery } from 'react-query';
import { useSelector } from 'react-redux';
import { makeStyles } from '@material-ui/core';
import { mui, YBButton, YBLineChart, YBSelect } from '@yugabyte-ui-library/core';
import { getQueryMetrics } from '../../../../../actions/graph';
import RefreshIcon from '../../../../assets/monitoring/refresh.svg';
import { useFormatDatetime, YBTimeFormats } from '../../../../helpers/DateUtils';
import {
  MonitoringItem,
  getMonitoringItemPath
} from '../../../../../components/universes/Monitoring/monitoringUrlHelpers';
import { OVERVIEW_METRICS_INTERVAL_MS } from '../../../../../components/metrics/OverviewMetrics/OverviewMetrics';
import { getFeatureState } from '../../../../../utils/LayoutUtils';
import { DrillLink, OverviewCard } from './OverviewCard';

const { MenuItem, FormControlLabel, Switch } = mui;
const AUTO_REFRESH_KEY = '__yb_refresh_metrics__';

const PERIODS = [
  { label: 'Last 1 hour', seconds: 3600 },
  { label: 'Last 6 hours', seconds: 6 * 3600 },
  { label: 'Last 24 hours', seconds: 24 * 3600 },
  { label: 'Last 7 days', seconds: 7 * 24 * 3600 }
];
const WORKLOAD_METRICS = ['total_ysql_ycql_ops_per_sec', 'total_ysql_ycql_ops_latency'];
const VM_METRICS = ['cpu_usage', 'disk_usage'];
// Node-level metrics have no data for pods.
const K8S_METRICS = ['container_cpu_usage', 'container_volume_stats', 'container_volume_max_usage'];

const useStyles = makeStyles({
  header: { display: 'flex', justifyContent: 'flex-end', gap: 8, marginTop: -44, marginBottom: 0 },
  groups: { display: 'flex', gap: 32, paddingRight: 8 },
  group: { flex: 1, minWidth: 1, display: 'flex', flexDirection: 'column', gap: 8 },
  groupTitle: { fontSize: 13, fontWeight: 600, lineHeight: '20px', color: '#15191E' },
  charts: { display: 'flex', gap: 8 },
  chart: { flex: 1, minWidth: 1 },
  disk: {
    flex: 1,
    minWidth: 1,
    boxSizing: 'border-box',
    padding: '8px 16px 48px 8px',
    display: 'flex',
    flexDirection: 'column',
    gap: 8,
    border: '1px solid #DFE5ED',
    borderRadius: 8
  },
  diskTitle: { fontSize: 13, fontWeight: 600, lineHeight: '16px', color: '#0B1117' },
  diskValue: {
    flex: 1,
    display: 'flex',
    alignItems: 'flex-end',
    gap: 8,
    fontSize: 22,
    fontWeight: 600,
    lineHeight: '24px',
    color: '#15191E',
    '& span': { fontSize: 13, fontWeight: 400, color: '#667384', lineHeight: '20px' }
  },
  bar: { height: 8, borderRadius: 8, background: '#E9EDF2', overflow: 'hidden' },
  barFill: { height: 8, borderRadius: 8, background: '#3988EE' },
  labels: {
    display: 'flex',
    justifyContent: 'space-between',
    fontSize: 11,
    lineHeight: '16px',
    color: '#667384'
  }
});

type Trace = { name: string; x: number[]; y: (string | number)[] };
const toSeries = (traces: Trace[] = []) =>
  traces.map((t) => ({
    name: t.name,
    data: t.x
      .map((x, i) => [Number(x), Number(t.y[i])] as [number, number])
      .filter(([, y]) => !isNaN(y))
  }));
const fmt = (v: number) =>
  (Math.abs(v) >= 100 ? Math.round(v) : Math.round(v * 100) / 100).toLocaleString();
const fmtAxis = (v: number) =>
  (Math.abs(v) < 1 ? Math.round(v * 10) / 10 : Math.round(v)).toLocaleString();
// Plotly-style k/M/B tick abbreviations, as on the old overview's latency chart.
const fmtAxisCompact = (v: number) => {
  const a = Math.abs(v);
  const [d, u] = a >= 1e9 ? [1e9, 'B'] : a >= 1e6 ? [1e6, 'M'] : a >= 1e3 ? [1e3, 'k'] : [1, ''];
  return u ? `${Number((v / d).toFixed(1))}${u}` : fmtAxis(v);
};
const last = (t?: Trace) => (t?.y?.length ? Number(t.y[t.y.length - 1]) : undefined);

export const KeyMetricsCard: FC<{
  universeUUID: string;
  nodePrefix?: string;
  isKubernetes: boolean;
  hasMasterNodes: boolean;
}> = ({ universeUUID, nodePrefix, isKubernetes, hasMasterNodes }) => {
  const classes = useStyles();
  const [period, setPeriod] = useState(0);
  const formatDatetime = useFormatDatetime();
  const pollingInterval = useSelector((state: any) =>
    Number(
      getFeatureState(
        state.customer.currentCustomer.data.features,
        'universes.details.overview.metricsInterval',
        String(OVERVIEW_METRICS_INTERVAL_MS)
      )
    )
  );
  // Same opt-in as the old overview's metrics.
  const [autoRefresh, setAutoRefresh] = useState(() => {
    const stored = localStorage.getItem(AUTO_REFRESH_KEY);
    return !!stored && stored !== 'false';
  });

  const { data, refetch, isFetching } = useQuery(
    ['overviewKeyMetrics', nodePrefix, period, isKubernetes, hasMasterNodes],
    async () => {
      const end = Math.floor(Date.now() / 1000);
      const query = (metrics: string[], serverType?: string) =>
        getQueryMetrics({
          start: end - PERIODS[period].seconds,
          end,
          nodePrefix,
          metrics,
          ...(serverType && { serverType })
        });
      const metrics = [...WORKLOAD_METRICS, ...(isKubernetes ? K8S_METRICS : VM_METRICS)];
      if (!hasMasterNodes) return query(metrics);
      const [tserver, master] = await Promise.all([
        query(metrics, 'TSERVER'),
        query(VM_METRICS, 'MASTER')
      ]);
      return {
        ...tserver,
        master_cpu_usage: master.cpu_usage,
        master_disk_usage: master.disk_usage
      };
    },
    {
      enabled: !!nodePrefix,
      refetchInterval: autoRefresh && pollingInterval
    }
  );

  const traces = (m: string): Trace[] => (Array.isArray(data?.[m]?.data) ? data[m].data : []);
  const diskOf = (metric: string, maxMetric?: string) => {
    const disk = traces(metric);
    const find = (name: string) => last(disk.find((t) => t.name?.toLowerCase() === name));
    const usedS = find('used');
    const free = find('free');
    const size =
      (maxMetric ? last(traces(maxMetric)[0]) : find('size')) ??
      (usedS !== undefined && free !== undefined ? usedS + free : undefined);
    return {
      used: usedS ?? (size !== undefined && free !== undefined ? size - free : undefined),
      size,
      free: free ?? (size !== undefined && usedS !== undefined ? size - usedS : undefined)
    };
  };
  const tserverDisk = isKubernetes
    ? diskOf('container_volume_stats', 'container_volume_max_usage')
    : diskOf('disk_usage');
  const masterDisk = hasMasterNodes ? diskOf('master_disk_usage') : undefined;
  const sum = (f: 'used' | 'size' | 'free') => {
    const value = tserverDisk[f];
    if (!masterDisk || value === undefined) return value;
    const master = masterDisk[f];
    return master === undefined ? undefined : value + master;
  };
  const [used, size, free] = [sum('used'), sum('size'), sum('free')];
  const cpuTraces = [
    ...traces(isKubernetes ? 'container_cpu_usage' : 'cpu_usage'),
    ...traces('master_cpu_usage').map((t) => ({ ...t, name: `Master ${t.name}` }))
  ];
  const usedPct = used !== undefined && size ? Math.round((used / size) * 100) : undefined;

  const lineChart = (
    series: Trace[],
    title: string,
    yAxisMinMaxOnly = true,
    yAxisMax?: number,
    yFmt = fmtAxisCompact
  ) => (
    <div className={classes.chart}>
      <YBLineChart
        title={title}
        series={toSeries(series)}
        yAxisMinMaxOnly={yAxisMinMaxOnly}
        yAxisMax={yAxisMax}
        hideXAxisLabels
        yAxisFormatter={yFmt}
        tooltipValueFormatter={fmt}
        tooltipDateFormatter={(v) => formatDatetime(v, YBTimeFormats.YB_LONG_DATETIME)}
        height={200}
      />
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
          sx={{
            width: 180,
            '& [class*="MuiInputBase-root"]': { height: '32px' },
            '& [class*="MuiInputBase-input"]': { fontSize: '13px' }
          }}
        >
          {PERIODS.map((p, i) => (
            <MenuItem key={p.label} value={i}>
              {p.label}
            </MenuItem>
          ))}
        </YBSelect>
        <FormControlLabel
          label="Auto-refresh"
          control={
            <Switch
              size="small"
              checked={autoRefresh}
              onChange={(_, checked) => {
                localStorage.setItem(AUTO_REFRESH_KEY, String(checked));
                setAutoRefresh(checked);
              }}
            />
          }
        />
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
            {lineChart(traces('total_ysql_ycql_ops_per_sec'), 'Operations/Sec')}
            {lineChart(
              // The metric is in microseconds.
              traces('total_ysql_ycql_ops_latency').map((t) => ({
                ...t,
                y: t.y.map((v) => Number(v) / 1000)
              })),
              'Average Latency (ms)'
            )}
          </div>
        </div>
        <div className={classes.group}>
          <div className={classes.groupTitle}>Resources</div>
          <div className={classes.charts}>
            {lineChart(cpuTraces, 'CPU Usage (%)', false, 100)}
            <div className={classes.disk}>
              <div className={classes.diskTitle}>Disk Usage</div>
              <div className={classes.diskValue}>
                {used !== undefined ? Math.round(used) : '-'}
                <span>GB of {size !== undefined ? `${Math.round(size)} GB` : '-'}</span>
              </div>
              <div className={classes.bar}>
                <div className={classes.barFill} style={{ width: `${usedPct ?? 0}%` }} />
              </div>
              <div className={classes.labels}>
                <span>{usedPct === undefined ? 'No Data' : `${usedPct}% used`}</span>
                <span>{free !== undefined ? `${Math.round(free)} GB free` : ''}</span>
              </div>
            </div>
          </div>
        </div>
      </div>
      <DrillLink to={getMonitoringItemPath(universeUUID, MonitoringItem.METRICS)}>
        View All Metrics
      </DrillLink>
    </OverviewCard>
  );
};
