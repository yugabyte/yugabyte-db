// Copyright YugabyteDB, Inc.

import { FC } from 'react';
import { useSelector } from 'react-redux';
import { useTranslation } from 'react-i18next';
import { makeStyles, Tooltip } from '@material-ui/core';
import { Universe } from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import { CloudIcon } from './CloudIcon';
import { getCloudLabel } from '../../../../features-v2/universe/edit-universe/edit-provider/providerEditUtils';
import { DrillLink, OverviewCard } from './OverviewCard';
import { Metadata, TagList } from './Metadata';
import { useInstanceSpecs } from './hooks';
import { Multiplier, YBCost } from '../../../../components/YBCost/YBCost';
import {
  getPlacementSpecForCluster,
  getResilientType
} from '../../../../features-v2/universe/edit-universe/EditUniverseUtils';
import { isEnabled } from '../../../../../utils/LayoutUtils';
import {
  getClouds,
  getNodeTypes,
  getPodCounts,
  getPodSpec,
  getPodType,
  getPrimaryCluster,
  getReadReplicaCluster,
  hasOnPrem,
  isDedicated,
  isKubernetes,
  plural
} from './utils';

const useStyles = makeStyles({
  inner: { display: 'flex', flexDirection: 'column', gap: 16, padding: '24px 16px 16px 24px' },
  summary: {
    display: 'grid',
    justifyContent: 'space-between',
    columnGap: 16,
    rowGap: 24,
    paddingRight: 8
  },
  badges: { display: 'flex', gap: 4 },
  badge: {
    border: '1px solid #E9EEF2',
    borderRadius: 100,
    padding: 6,
    display: 'flex',
    background: '#fff',
    '& svg': { width: 16, height: 16 }
  },
  info: { color: '#6D7C88', fontSize: 11.5, marginLeft: 4 }
});

// Seven or more groups no longer fit one row in the designs, which wrap after five.
const MAX_COLUMNS = 5;
const WRAP_AT = 7;

export const InfraSummaryCard: FC<{ universe: Universe; hasSettingsTab: boolean }> = ({
  universe,
  hasSettingsTab
}) => {
  const classes = useStyles();
  const { t } = useTranslation();
  const isCostShownInUi = useSelector((state: any) =>
    state.customer.runtimeConfigs?.data?.configEntries?.some(
      (c: any) => c.key === 'yb.ui.show_cost' && c.value === 'true'
    )
  );
  const canSeeCosts = useSelector((state: any) =>
    isEnabled(state.customer.currentCustomer.data.features, 'universes.details.overview.costs')
  );
  const { spec, info } = universe;
  const universeUUID = info?.universe_uuid;
  const resources = info?.resources;
  const primary = getPrimaryCluster(universe)!;
  const readReplica = getReadReplicaCluster(universe);
  const clusters = [primary, readReplica].filter(Boolean) as (typeof primary)[];
  const dedicated = isDedicated(primary);
  const k8s = isKubernetes(primary);
  // The default partition's placement is the one that goes with the cluster's RF.
  const placement = getPlacementSpecForCluster(primary);

  const tserverTypes = clusters.map((c) => getNodeTypes(universe, c));
  const masterTypes = dedicated && !k8s ? getNodeTypes(universe, primary, 'MASTER') : [];
  const podTypes = k8s
    ? clusters.flatMap((c) => [getPodType(c, 'TSERVER'), getPodType(c, 'MASTER')])
    : [];
  const { specOf } = useInstanceSpecs(
    [...tserverTypes.flat(), ...masterTypes, ...podTypes],
    info?.arch
  );

  const nodeTags = (n: number, types: typeof masterTypes) => {
    const tags = [plural(n, 'node')];
    const specs = types.map(specOf);
    // A partial total would look real, so show none if any type is unknown.
    if (specs.length && specs.every(Boolean)) {
      tags.push(`${specs.reduce((s, t) => s + t!.numCores, 0)} vCPU`);
      tags.push(`${specs.reduce((s, t) => s + t!.memSizeGB, 0)} GB RAM`);
    }
    return tags;
  };
  // Pods are sized by a per-pod spec rather than an instance type, and the designs omit RAM for them.
  const podTags = (cluster: typeof primary, role: 'TSERVER' | 'MASTER') => {
    const n = getPodCounts(universe, cluster)[role];
    const cpu =
      getPodSpec(cluster, role)?.cpuCoreCount ?? specOf(getPodType(cluster, role))?.numCores;
    return [plural(n, 'pod'), ...(cpu != null ? [`${n * cpu} vCPU`] : [])];
  };
  const tserverTags = (cluster: typeof primary, i: number) =>
    k8s ? podTags(cluster, 'TSERVER') : nodeTags(cluster.num_nodes, tserverTypes[i]);

  const codes = Array.from(
    new Set(clusters.flatMap((c) => getClouds(c).map((cloud) => cloud.code)))
  );
  const labels = codes.map(getCloudLabel).sort();
  const showCost = isCostShownInUi && canSeeCosts && !k8s && !!resources?.pricing_known;

  const groups = [
    <Metadata key="providers" label="Infrastructure Providers">
      <span className={classes.badges}>
        {codes.map((c) => (
          <span key={c} className={classes.badge}>
            <CloudIcon code={c} />
          </span>
        ))}
      </span>
      {labels.join(', ') || '-'}
    </Metadata>,
    <Metadata key="resilience" label="Resilience">
      {placement ? getResilientType(placement, primary.replication_factor, t) : '-'}
    </Metadata>,
    <TagList
      key="primary"
      label={dedicated ? 'TServers' : 'Primary Cluster'}
      tags={tserverTags(primary, 0)}
    />,
    dedicated && (k8s || masterTypes.length > 0) && (
      <TagList
        key="masters"
        label="Master Servers"
        tags={k8s ? podTags(primary, 'MASTER') : nodeTags(masterTypes.length, masterTypes)}
      />
    ),
    readReplica && <TagList key="rr" label="Read Replica" tags={tserverTags(readReplica, 1)} />,
    <Metadata key="encryption" label="Encryption">
      {[
        spec?.encryption_in_transit_spec?.enable_node_to_node_encrypt ||
        spec?.encryption_in_transit_spec?.enable_client_to_node_encrypt
          ? 'In transit'
          : null,
        info?.encryption_at_rest_info?.encryption_at_rest_status ? 'At rest' : null
      ]
        .filter(Boolean)
        .join(' / ') || 'None'}
    </Metadata>,
    showCost && (
      <Metadata
        key="cost"
        label={
          <>
            Estimated Cost
            {hasOnPrem(universe) && (
              <Tooltip title="Exclude on-prem nodes.">
                <i className={`fa fa-info-circle ${classes.info}`} />
              </Tooltip>
            )}
          </>
        }
      >
        <YBCost value={resources?.price_per_hour ?? 0} multiplier={Multiplier.DAY} isPricingKnown />
        /day{', '}
        <YBCost
          value={resources?.price_per_hour ?? 0}
          multiplier={Multiplier.MONTH}
          isPricingKnown
        />
        /mo
      </Metadata>
    )
  ].filter(Boolean);

  return (
    <OverviewCard bodyless>
      <div className={classes.inner}>
        <div
          className={classes.summary}
          style={{
            gridTemplateColumns: `repeat(${groups.length >= WRAP_AT ? MAX_COLUMNS : groups.length}, max-content)`
          }}
        >
          {groups}
        </div>
        {hasSettingsTab && (
          <DrillLink to={`/universes/${universeUUID}/settings`}>View Settings</DrillLink>
        )}
      </div>
    </OverviewCard>
  );
};
