// Copyright YugabyteDB, Inc.

import { ClusterSpec, Universe } from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import {
  getAzRankGetter,
  getClusterAzs
} from '../../../../features-v2/universe/edit-universe/leaderPreference';

export interface CloudPlacement {
  code: string;
  providerUUID: string;
  regions: number;
  azs: number;
  nodes: number;
}

export interface NodeType {
  code: string;
  providerUUID: string;
  instanceType: string;
}

export const getPrimaryCluster = (universe: Universe) =>
  universe.spec?.clusters.find((c) => c.cluster_type === 'PRIMARY');

export const getReadReplicaCluster = (universe: Universe) =>
  universe.spec?.clusters.find((c) => c.cluster_type === 'ASYNC');

export const getClouds = (cluster?: ClusterSpec): CloudPlacement[] =>
  (cluster?.placement_spec?.cloud_list ?? []).map((cloud) => {
    const azs = cloud.region_list.flatMap((r) => r.az_list);
    return {
      code: cloud.code,
      providerUUID: cloud.uuid,
      regions: cloud.region_list.length,
      azs: azs.length,
      nodes: azs.reduce((n, az) => n + az.num_nodes_in_az, 0)
    };
  });

export const isKubernetes = (cluster?: ClusterSpec) =>
  getClouds(cluster).some((c) => c.code === 'kubernetes');

// Kubernetes always runs masters in their own pods, so it is laid out like a dedicated universe.
export const isDedicated = (cluster?: ClusterSpec) =>
  !!(cluster?.dedicated_nodes ?? cluster?.node_spec?.dedicated_nodes) || isKubernetes(cluster);

export const getPodSpec = (cluster: ClusterSpec, role: 'TSERVER' | 'MASTER') =>
  role === 'MASTER'
    ? cluster.node_spec?.k8s_master_resource_spec
    : cluster.node_spec?.k8s_tserver_resource_spec;

export const getPodCounts = (universe: Universe, cluster: ClusterSpec) => {
  const nodes = (universe.info?.node_details_set ?? []).filter(
    (n) => n.placement_uuid === cluster.uuid
  );
  const isMaster = (n: (typeof nodes)[0]) =>
    n.dedicated_to === 'MASTER' || (n.is_master && !n.is_tserver);
  return {
    MASTER: nodes.filter(isMaster).length,
    TSERVER: nodes.filter((n) => !isMaster(n)).length || cluster.num_nodes
  };
};

export const hasOnPrem = (universe: Universe) =>
  (universe.spec?.clusters ?? []).some((c) =>
    getClouds(c).some((cloud) => cloud.code === 'onprem')
  );

const tserverType = (cluster: ClusterSpec) =>
  cluster.node_spec?.tserver?.instance_type ?? cluster.node_spec?.instance_type;

// One entry per node. Multi-provider universes can mix instance types, which only the nodes carry.
// Dedicated universes run masters on their own nodes, so `role` picks which set to return.
export const getNodeTypes = (
  universe: Universe,
  cluster: ClusterSpec,
  role: 'TSERVER' | 'MASTER' = 'TSERVER'
): NodeType[] => {
  const clouds = getClouds(cluster);
  const nodes = (universe.info?.node_details_set ?? []).filter(
    (n) =>
      n.placement_uuid === cluster.uuid &&
      n.cloud_info?.instance_type &&
      (role === 'MASTER'
        ? n.dedicated_to === 'MASTER'
        : !isDedicated(cluster) || n.dedicated_to !== 'MASTER')
  );
  if (nodes.length) {
    return nodes.map((n) => {
      const cloud = clouds.find((c) => c.code === n.cloud_info?.cloud) ?? clouds[0];
      return {
        code: cloud?.code,
        providerUUID: cloud?.providerUUID ?? cluster.provider_spec?.provider ?? '',
        instanceType: n.cloud_info!.instance_type!
      };
    });
  }
  // Without node data only the tserver size is known; the master count isn't part of the cluster spec.
  if (role === 'MASTER') return [];
  return clouds.flatMap((c) =>
    Array.from({ length: c.nodes }, () => ({
      code: c.code,
      providerUUID: c.providerUUID,
      instanceType: tserverType(cluster) ?? ''
    }))
  );
};

export const getImageBundleUUID = (cluster: ClusterSpec, providerUUID: string) =>
  cluster.provider_specs?.find((p) => p.provider === providerUUID)?.image_bundle_uuid ??
  cluster.provider_spec?.image_bundle_uuid;

export const resilience = (cluster: ClusterSpec) => {
  const rf = cluster.replication_factor ?? 1;
  const regions = (cluster.placement_spec?.cloud_list ?? []).flatMap((c) => c.region_list);
  const zones = regions.flatMap((r) => r.az_list);
  const unit = regions.length >= rf ? 'Region' : zones.length >= rf ? 'Availability Zone' : 'Node';
  const faults = Math.floor((rf - 1) / 2);
  if (faults === 0) return 'Not resilient to outages';
  return `Resilient to ${faults} ${unit} Outage${faults === 1 ? '' : 's'}`;
};

export interface MapRegionPin {
  key: string;
  providerUUID: string;
  cloudCode: string;
  regionUUID: string;
  regionName: string;
  isReadReplica: boolean;
  isPreferred: boolean;
  hasMaster: boolean;
  zones: { name: string; nodeCount: number; preferredRank?: number }[];
}

export const getMapRegionPins = (universe: Universe): MapRegionPin[] =>
  [getPrimaryCluster(universe), getReadReplicaCluster(universe)].flatMap((cluster) => {
    if (!cluster) return [];
    const isReadReplica = cluster.cluster_type === 'ASYNC';
    // Leader preference applies to the primary cluster only.
    const rankOf = isReadReplica ? () => 0 : getAzRankGetter(getClusterAzs(cluster));
    const masters = (universe.info?.node_details_set ?? []).filter(
      (n) => n.placement_uuid === cluster.uuid && (n.is_master || n.dedicated_to === 'MASTER')
    );
    return (cluster.placement_spec?.cloud_list ?? []).flatMap((cloud) =>
      cloud.region_list.map((region) => {
        const zones = region.az_list.map((az) => ({
          name: az.name,
          nodeCount: az.num_nodes_in_az,
          preferredRank: rankOf(az) || undefined
        }));
        return {
          key: `${cluster.cluster_type}/${cloud.uuid}/${region.uuid}`,
          providerUUID: cloud.uuid,
          cloudCode: cloud.code,
          regionUUID: region.uuid,
          regionName: region.name ?? region.code,
          isReadReplica,
          isPreferred: zones.some((z) => z.preferredRank === 1),
          hasMaster: masters.some(
            (n) => n.cloud_info?.cloud === cloud.code && n.cloud_info?.region === region.code
          ),
          zones
        };
      })
    );
  });
