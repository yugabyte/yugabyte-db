import type { Region } from '@app/redesign/helpers/dtos';
import type { ClusterPlacementSpec } from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import {
  ClusterSpecClusterType,
  NodeDetailsDedicatedTo,
  Universe
} from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';

export const FIXTURE_PROVIDER_UUID = 'provider-uuid-1';
export const FIXTURE_CLOUD_UUID = 'cloud-uuid-1';
export const FIXTURE_REGION_UUID = 'region-uuid-1';
export const FIXTURE_REGION_CODE = 'us-west-2';
export const FIXTURE_AZ_1_UUID = 'az-uuid-1';
export const FIXTURE_AZ_2_UUID = 'az-uuid-2';
export const FIXTURE_PRIMARY_CLUSTER_UUID = 'primary-cluster-uuid';
export const FIXTURE_ASYNC_CLUSTER_UUID = 'async-cluster-uuid';

const PRIMARY = ClusterSpecClusterType.PRIMARY;
const ASYNC = ClusterSpecClusterType.ASYNC;

export function makeProviderRegions(): Region[] {
  return [
    {
      uuid: FIXTURE_REGION_UUID,
      code: FIXTURE_REGION_CODE,
      name: 'US West',
      ybImage: '',
      longitude: 0,
      latitude: 0,
      active: true,
      securityGroupId: null,
      details: null,
      zones: [
        {
          uuid: FIXTURE_AZ_1_UUID,
          code: 'us-west-2a',
          name: 'az-a',
          active: true,
          subnet: 's1'
        },
        {
          uuid: FIXTURE_AZ_2_UUID,
          code: 'us-west-2b',
          name: 'az-b',
          active: true,
          subnet: 's2'
        }
      ]
    }
  ];
}

export function makePrimaryPlacementSpec(): ClusterPlacementSpec {
  return {
    cloud_list: [
      {
        code: 'aws',
        uuid: FIXTURE_CLOUD_UUID,
        default_region: FIXTURE_REGION_UUID,
        region_list: [
          {
            uuid: FIXTURE_REGION_UUID,
            code: FIXTURE_REGION_CODE,
            name: 'US West',
            az_list: [
              {
                uuid: FIXTURE_AZ_1_UUID,
                name: 'us-west-2a',
                num_nodes_in_az: 1,
                replication_factor: 1
              },
              {
                uuid: FIXTURE_AZ_2_UUID,
                name: 'us-west-2b',
                num_nodes_in_az: 1,
                replication_factor: 1
              }
            ]
          }
        ]
      }
    ]
  };
}

export function makeK8sPlacementSpec(): ClusterPlacementSpec {
  return {
    ...makePrimaryPlacementSpec(),
    cloud_list: [
      {
        ...makePrimaryPlacementSpec().cloud_list[0],
        code: 'kubernetes',
        region_list: makePrimaryPlacementSpec().cloud_list[0].region_list
      }
    ]
  };
}

function baseNodeSpec() {
  return {
    instance_type: 'c5.xlarge',
    dedicated_nodes: false,
    storage_spec: {
      volume_size: 100,
      num_volumes: 1,
      storage_type: 'GP3',
      disk_iops: 3000,
      throughput: 125
    }
  };
}

function primaryCluster(overrides: Record<string, unknown> = {}) {
  return {
    uuid: FIXTURE_PRIMARY_CLUSTER_UUID,
    cluster_type: PRIMARY,
    replication_factor: 3,
    num_nodes: 2,
    provider_spec: { provider: FIXTURE_PROVIDER_UUID },
    placement_spec: makePrimaryPlacementSpec(),
    node_spec: baseNodeSpec(),
    ...overrides
  };
}

function k8sNodeSpec(useCustomResources: boolean) {
  const storageSpec = {
    volume_size: 100,
    num_volumes: 1,
    storage_class: 'standard'
  };
  if (!useCustomResources) {
    return {
      instance_type: 'yb-k8s-small',
      dedicated_nodes: false,
      storage_spec: storageSpec
    };
  }
  return {
    dedicated_nodes: true,
    storage_spec: storageSpec,
    k8s_tserver_resource_spec: {
      cpu_core_count: 2,
      memory_gib: 4
    },
    k8s_master_resource_spec: {
      cpu_core_count: 1,
      memory_gib: 2
    }
  };
}

function k8sPrimaryCluster(useCustomResources: boolean, overrides: Record<string, unknown> = {}) {
  return primaryCluster({
    placement_spec: makeK8sPlacementSpec(),
    node_spec: k8sNodeSpec(useCustomResources),
    ...overrides
  });
}

/** Non–geo-partitioned universe: primary only, no `partitions_spec`. */
export function makeNonGeoUniverse(): Universe {
  return {
    info: {
      universe_uuid: 'universe-non-geo',
      arch: 'x86_64',
      node_details_set: []
    },
    spec: {
      name: 'test-universe',
      clusters: [primaryCluster()]
    }
  } as unknown as Universe;
}

/** Same as non-geo but `info.node_details_set` marks dedicated T-Server / Master nodes (drives HardwareTab). */
export function makeNonGeoUniverseWithDedicatedNodeDetails(): Universe {
  const u = makeNonGeoUniverse();
  return {
    ...u,
    info: {
      ...u.info,
      node_details_set: [
        {
          node_uuid: 'n1',
          az_uuid: FIXTURE_AZ_1_UUID,
          dedicated_to: NodeDetailsDedicatedTo.TSERVER
        },
        {
          node_uuid: 'n2',
          az_uuid: FIXTURE_AZ_1_UUID,
          dedicated_to: NodeDetailsDedicatedTo.MASTER
        },
        {
          node_uuid: 'n3',
          az_uuid: FIXTURE_AZ_2_UUID,
          dedicated_to: NodeDetailsDedicatedTo.TSERVER
        }
      ]
    }
  } as unknown as Universe;
}

function rrPlacementSlice() {
  return {
    cloud_list: [
      {
        code: 'aws',
        uuid: FIXTURE_CLOUD_UUID,
        default_region: FIXTURE_REGION_UUID,
        region_list: [
          {
            uuid: FIXTURE_REGION_UUID,
            code: FIXTURE_REGION_CODE,
            name: 'US West',
            az_list: [
              {
                uuid: FIXTURE_AZ_1_UUID,
                name: 'us-west-2a',
                num_nodes_in_az: 1,
                replication_factor: 1
              }
            ]
          }
        ]
      }
    ]
  };
}

/** Read replica with cluster-level `placement_spec` only (no `partitions_spec`). */
export function makeReadReplicaClusterPlacementSpecOnly() {
  return {
    uuid: FIXTURE_ASYNC_CLUSTER_UUID,
    cluster_type: ASYNC,
    replication_factor: 1,
    num_nodes: 1,
    provider_spec: { provider: FIXTURE_PROVIDER_UUID },
    placement_spec: rrPlacementSlice(),
    node_spec: {
      instance_type: 't3.medium',
      dedicated_nodes: false,
      storage_spec: {
        volume_size: 50,
        num_volumes: 1,
        storage_type: 'GP3',
        disk_iops: 3000,
        throughput: 125
      }
    }
  };
}

/** Read replica with two geo-style partitions (each with placement). */
export function makeReadReplicaClusterWithPartitionsSpec() {
  return {
    uuid: FIXTURE_ASYNC_CLUSTER_UUID,
    cluster_type: ASYNC,
    replication_factor: 1,
    num_nodes: 2,
    provider_spec: { provider: FIXTURE_PROVIDER_UUID },
    placement_spec: rrPlacementSlice(),
    partitions_spec: [
      {
        uuid: 'rr-part-1',
        name: 'rr-p1',
        placement: rrPlacementSlice() as ClusterPlacementSpec
      },
      {
        uuid: 'rr-part-2',
        name: 'rr-p2',
        placement: {
          ...rrPlacementSlice(),
          cloud_list: [
            {
              ...rrPlacementSlice().cloud_list[0],
              region_list: [
                {
                  uuid: FIXTURE_REGION_UUID,
                  code: FIXTURE_REGION_CODE,
                  name: 'US West',
                  az_list: [
                    {
                      uuid: FIXTURE_AZ_2_UUID,
                      name: 'us-west-2b',
                      num_nodes_in_az: 1,
                      replication_factor: 1
                    }
                  ]
                }
              ]
            }
          ]
        } as ClusterPlacementSpec
      }
    ]
  };
}

export function makeNonGeoUniverseWithReadReplicaPlacementSpec(): Universe {
  return {
    ...makeNonGeoUniverse(),
    spec: {
      ...makeNonGeoUniverse().spec,
      clusters: [primaryCluster(), makeReadReplicaClusterPlacementSpecOnly()]
    }
  } as unknown as Universe;
}

export function makeNonGeoUniverseWithReadReplicaPartitions(): Universe {
  return {
    ...makeNonGeoUniverse(),
    spec: {
      ...makeNonGeoUniverse().spec,
      clusters: [primaryCluster(), makeReadReplicaClusterWithPartitionsSpec()]
    }
  } as unknown as Universe;
}

function partitionPlacement(azUuid: string, numNodes: number): ClusterPlacementSpec {
  return {
    cloud_list: [
      {
        code: 'aws',
        uuid: FIXTURE_CLOUD_UUID,
        default_region: FIXTURE_REGION_UUID,
        region_list: [
          {
            uuid: FIXTURE_REGION_UUID,
            code: FIXTURE_REGION_CODE,
            name: 'US West',
            az_list: [
              {
                uuid: azUuid,
                name: 'us-west-2a',
                num_nodes_in_az: numNodes,
                replication_factor: 1
              }
            ]
          }
        ]
      }
    ]
  };
}

/** Geo-partitioned primary: two partitions on PRIMARY cluster. */
export function makeGeoUniverse(): Universe {
  return {
    info: {
      universe_uuid: 'universe-geo',
      arch: 'x86_64',
      node_details_set: []
    },
    spec: {
      name: 'geo-universe',
      clusters: [
        primaryCluster({
          partitions_spec: [
            {
              uuid: 'geo-part-1',
              name: 'partition-us',
              placement: partitionPlacement(FIXTURE_AZ_1_UUID, 1)
            },
            {
              uuid: 'geo-part-2',
              name: 'partition-eu',
              placement: partitionPlacement(FIXTURE_AZ_2_UUID, 2)
            }
          ]
        })
      ]
    }
  } as unknown as Universe;
}

/** Geo-partitioned primary with a single partition; UX should render this like a regular cluster. */
export function makeSingleGeoPartitionUniverse(): Universe {
  return {
    info: {
      universe_uuid: 'universe-single-geo',
      arch: 'x86_64',
      node_details_set: []
    },
    spec: {
      name: 'single-geo-universe',
      clusters: [
        primaryCluster({
          partitions_spec: [
            {
              uuid: 'geo-part-1',
              name: 'partition-us',
              replication_factor: 1,
              placement: partitionPlacement(FIXTURE_AZ_1_UUID, 1)
            }
          ]
        })
      ]
    }
  } as unknown as Universe;
}

export function makeGeoUniverseWithDedicatedNodeDetails(): Universe {
  const u = makeGeoUniverse();
  return {
    ...u,
    info: {
      ...u.info,
      node_details_set: [
        { node_uuid: 'g1', az_uuid: FIXTURE_AZ_1_UUID, dedicated_to: NodeDetailsDedicatedTo.TSERVER },
        { node_uuid: 'g2', az_uuid: FIXTURE_AZ_2_UUID, dedicated_to: NodeDetailsDedicatedTo.MASTER }
      ]
    }
  } as unknown as Universe;
}

export function makeGeoUniverseWithReadReplicaPartitions(): Universe {
  const u = makeGeoUniverse();
  return {
    ...u,
    spec: {
      ...u.spec!,
      clusters: [...(u.spec!.clusters as unknown[]), makeReadReplicaClusterWithPartitionsSpec()]
    }
  } as unknown as Universe;
}

/** Geo primary + RR that only has `placement_spec` (GeoPartitionPlacementView currently omits RR cards). */
export function makeGeoUniverseWithReadReplicaPlacementSpecOnly(): Universe {
  const u = makeGeoUniverse();
  return {
    ...u,
    spec: {
      ...u.spec!,
      clusters: [...(u.spec!.clusters as unknown[]), makeReadReplicaClusterPlacementSpecOnly()]
    }
  } as unknown as Universe;
}

export function makeK8sUniverse(useCustomResources: boolean): Universe {
  return {
    info: {
      universe_uuid: useCustomResources ? 'universe-k8s-custom' : 'universe-k8s-instance',
      arch: 'x86_64',
      node_details_set: []
    },
    spec: {
      name: 'k8s-universe',
      clusters: [k8sPrimaryCluster(useCustomResources)]
    }
  } as unknown as Universe;
}

export function makeK8sReadReplicaCluster(useCustomResources: boolean) {
  return {
    uuid: FIXTURE_ASYNC_CLUSTER_UUID,
    cluster_type: ASYNC,
    replication_factor: 1,
    num_nodes: 1,
    provider_spec: { provider: FIXTURE_PROVIDER_UUID },
    placement_spec: makeK8sPlacementSpec(),
    node_spec: {
      ...k8sNodeSpec(useCustomResources),
      ...(useCustomResources
        ? {
            k8s_tserver_resource_spec: {
              cpu_core_count: 1.5,
              memory_gib: 3
            }
          }
        : { instance_type: 'yb-k8s-rr-small' })
    }
  };
}

export function makeK8sUniverseWithReadReplica(useCustomResources = true): Universe {
  return {
    ...makeK8sUniverse(useCustomResources),
    spec: {
      ...makeK8sUniverse(useCustomResources).spec,
      clusters: [k8sPrimaryCluster(useCustomResources), makeK8sReadReplicaCluster(useCustomResources)]
    }
  } as unknown as Universe;
}

export function makeGeoK8sUniverse(useCustomResources = true): Universe {
  return {
    info: {
      universe_uuid: 'universe-geo-k8s',
      arch: 'x86_64',
      node_details_set: []
    },
    spec: {
      name: 'geo-k8s-universe',
      clusters: [
        k8sPrimaryCluster(useCustomResources, {
          partitions_spec: [
            {
              uuid: 'geo-k8s-part-1',
              name: 'partition-us',
              replication_factor: 1,
              default_partition: true,
              placement: {
                ...partitionPlacement(FIXTURE_AZ_1_UUID, 1),
                cloud_list: [
                  {
                    ...partitionPlacement(FIXTURE_AZ_1_UUID, 1).cloud_list[0],
                    code: 'kubernetes'
                  }
                ]
              } as ClusterPlacementSpec
            }
          ]
        })
      ]
    }
  } as unknown as Universe;
}

export const FIXTURE_AWS_PROVIDER_UUID = 'aws-provider-uuid';
export const FIXTURE_AZURE_PROVIDER_UUID = 'azure-provider-uuid';
export const FIXTURE_GCP_PROVIDER_UUID = 'gcp-provider-uuid';

function cloudPlacement(code: string, providerUuid: string, regionCode: string, nodes: number) {
  return {
    code,
    uuid: providerUuid,
    region_list: [
      {
        uuid: `${code}-region-uuid`,
        code: regionCode,
        name: regionCode,
        az_list: [
          { uuid: `${code}-az-uuid`, name: `${regionCode}a`, num_nodes_in_az: nodes, replication_factor: 1 }
        ]
      }
    ]
  };
}

/**
 * Multi-provider primary (provider_specs). AWS holds nodes; Azure was just added through the
 * edit flow, so it has no placement and is "Not in use".
 */
export function makeMultiProviderUniverse(): Universe {
  return {
    info: { universe_uuid: 'universe-multi-provider', arch: 'x86_64', node_details_set: [] },
    spec: {
      name: 'multi-provider-universe',
      clusters: [
        primaryCluster({
          provider_spec: undefined,
          provider_specs: [
            { provider: FIXTURE_AWS_PROVIDER_UUID },
            { provider: FIXTURE_AZURE_PROVIDER_UUID }
          ],
          num_nodes: 3,
          placement_spec: {
            cloud_list: [cloudPlacement('aws', FIXTURE_AWS_PROVIDER_UUID, 'us-east-1', 3)]
          }
        })
      ]
    }
  } as unknown as Universe;
}

/** Three providers, all holding nodes: the maximum. */
export function makeThreeProviderUniverse(): Universe {
  return {
    info: { universe_uuid: 'universe-three-providers', arch: 'x86_64', node_details_set: [] },
    spec: {
      name: 'three-provider-universe',
      clusters: [
        primaryCluster({
          provider_spec: undefined,
          provider_specs: [
            { provider: FIXTURE_AWS_PROVIDER_UUID },
            { provider: FIXTURE_AZURE_PROVIDER_UUID },
            { provider: FIXTURE_GCP_PROVIDER_UUID }
          ],
          num_nodes: 9,
          placement_spec: {
            cloud_list: [
              cloudPlacement('aws', FIXTURE_AWS_PROVIDER_UUID, 'us-east-1', 3),
              cloudPlacement('azu', FIXTURE_AZURE_PROVIDER_UUID, 'eastus', 3),
              cloudPlacement('gcp', FIXTURE_GCP_PROVIDER_UUID, 'us-east4', 3)
            ]
          }
        })
      ]
    }
  } as unknown as Universe;
}

/** Customer provider list (READY) matching the multi-provider fixtures, plus spare configs. */
export function makeProviderList() {
  const ready = 'READY';
  return [
    { uuid: FIXTURE_AWS_PROVIDER_UUID, code: 'aws', name: 'aws-provider-1', usabilityState: ready },
    { uuid: FIXTURE_AZURE_PROVIDER_UUID, code: 'azu', name: 'azure-provider-1', usabilityState: ready },
    { uuid: 'azure-provider-uuid-2', code: 'azu', name: 'azure-provider-2', usabilityState: ready },
    { uuid: FIXTURE_GCP_PROVIDER_UUID, code: 'gcp', name: 'gcp-provider-1', usabilityState: ready },
    { uuid: 'k8s-provider-uuid', code: 'kubernetes', name: 'k8s-provider-1', usabilityState: ready }
  ];
}
