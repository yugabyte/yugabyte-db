// Copyright YugabyteDB, Inc.

import { FC } from 'react';
import { makeStyles } from '@material-ui/core';
import { ClusterSpec, Universe } from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import { CloudIcon } from './CloudIcon';
import { DrillLink, OverviewCard } from './OverviewCard';
import { useProviders } from './hooks';
import {
  getImageBundleUUID,
  getNodeTypes,
  getPodSpec,
  getPrimaryCluster,
  getReadReplicaCluster,
  isDedicated,
  isKubernetes
} from './utils';

const useStyles = makeStyles({
  group: { display: 'flex', flexDirection: 'column', gap: 4 },
  groupTitle: { fontSize: 11.5, fontWeight: 600, lineHeight: '16px', color: '#4E5F6D' },
  table: {
    border: '1px solid #E9EEF2',
    borderRadius: 8,
    padding: '0 16px',
    width: '100%',
    borderCollapse: 'separate',
    borderSpacing: 0,
    '& th': {
      fontSize: 11.5,
      fontWeight: 600,
      color: '#0B1117',
      textAlign: 'left',
      height: 34,
      borderBottom: '1px solid #E9EEF2'
    },
    '& td': { fontSize: 13, color: '#0B1117', height: 32 },
    '& tr:not(:last-child) td': { borderBottom: '1px solid #E9EEF2' }
  },
  type: { display: 'flex', alignItems: 'center', gap: 6 }
});

interface Row {
  key: string;
  code?: string; // cloud icon, only shown for multi-cloud universes
  instance: string;
  master: string;
  linux?: string;
}

const podLabel = (spec?: { cpu_core_count?: number; memory_gib?: number }) =>
  spec?.cpu_core_count != null && spec.memory_gib != null
    ? `${spec.cpu_core_count} vCPU / ${spec.memory_gib} GB pod`
    : '-';

export const InstanceConfigCard: FC<{ universe: Universe; hasSettingsTab: boolean }> = ({
  universe,
  hasSettingsTab
}) => {
  const classes = useStyles();
  const universeUUID = universe.info?.universe_uuid;
  const providers = useProviders();
  const primary = getPrimaryCluster(universe)!;
  const clusters = [primary, getReadReplicaCluster(universe)].filter(Boolean) as ClusterSpec[];
  const k8s = isKubernetes(primary);
  // Column set follows the primary cluster so a read replica table lines up underneath it.
  const dedicated = isDedicated(primary);

  // One row per distinct (provider, instance type) so mixed-provider universes list each hardware profile.
  const rowsOf = (cluster: ClusterSpec): Row[] => {
    if (k8s) {
      const isPrimary = cluster === primary;
      return [
        {
          key: cluster.uuid ?? 'k8s',
          instance: podLabel(getPodSpec(cluster, 'TSERVER')),
          master: isPrimary ? podLabel(getPodSpec(cluster, 'MASTER')) : ''
        }
      ];
    }
    const seen = new Map<string, ReturnType<typeof getNodeTypes>[0]>();
    getNodeTypes(universe, cluster).forEach((n) =>
      seen.set(`${n.providerUUID}/${n.instanceType}`, n)
    );
    const masters =
      cluster === primary && dedicated ? getNodeTypes(universe, cluster, 'MASTER') : [];
    return Array.from(seen.values()).map((n) => {
      const bundles = providers.find((p) => p.uuid === n.providerUUID)?.imageBundles ?? [];
      const bundle = bundles.find(
        (b: any) => b.uuid === getImageBundleUUID(cluster, n.providerUUID)
      );
      const master = Array.from(
        new Set(masters.filter((m) => m.providerUUID === n.providerUUID).map((m) => m.instanceType))
      ).join(', ');
      return {
        key: `${n.providerUUID}/${n.instanceType}`,
        code: n.code,
        instance: n.instanceType,
        master: cluster === primary ? master || '-' : '',
        linux: bundle?.name ?? '-'
      };
    });
  };

  const rows = clusters.map(rowsOf);
  const multiCloud =
    new Set(
      rows
        .flat()
        .map((r) => r.code)
        .filter(Boolean)
    ).size > 1;
  const instanceHeader = k8s
    ? 'Tserver Instance Type'
    : dedicated
      ? 'TServer Instance'
      : 'Instance Type';

  const renderTable = (clusterRows: Row[], header: boolean) => (
    <table className={classes.table}>
      {header && (
        <thead>
          <tr>
            <th>{instanceHeader}</th>
            {dedicated && <th>{k8s ? 'Master Server Instance Type' : 'Master Server Instance'}</th>}
            {!k8s && <th>Linux Version</th>}
          </tr>
        </thead>
      )}
      <tbody>
        {clusterRows.map((r) => (
          <tr key={r.key}>
            <td>
              <span className={classes.type}>
                {multiCloud && r.code && <CloudIcon code={r.code} />}
                {r.instance}
              </span>
            </td>
            {dedicated && <td>{r.master}</td>}
            {!k8s && <td>{r.linux}</td>}
          </tr>
        ))}
      </tbody>
    </table>
  );

  return (
    <OverviewCard title="Instance Configuration">
      {clusters.map((c, i) => (
        <div key={c.uuid ?? i} className={classes.group}>
          {clusters.length > 1 && (
            <div className={classes.groupTitle}>
              {c === primary ? 'Primary Cluster' : 'Read Replica'}
            </div>
          )}
          {renderTable(rows[i], c === primary)}
        </div>
      ))}
      {hasSettingsTab && (
        <DrillLink to={`/universes/${universeUUID}/settings/hardware`}>
          View Instance Details
        </DrillLink>
      )}
    </OverviewCard>
  );
};
