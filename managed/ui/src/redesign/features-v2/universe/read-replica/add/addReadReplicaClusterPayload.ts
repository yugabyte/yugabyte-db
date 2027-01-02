import _ from 'lodash';
import {
  ClusterAddReqBody,
  ClusterAddSpecClusterType,
  ClusterEditSpec,
  ClusterGFlags,
  ClusterNodeSpec,
  ClusterPartitionSpec,
  ClusterPerProviderSpec,
  ClusterPlacementSpec,
  ClusterSpec,
  ClusterSpecClusterType,
  PlacementAZ,
  PlacementCloud,
  PlacementRegion
} from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import { Region } from '@app/redesign/features/universe/universe-form/utils/dto';
import {
  buildStorageSpecFromDeviceInfo,
  mapGFlags
} from '@app/redesign/features-v2/universe/create-universe/CreateUniverseUtils';
import { AddRRContextProps } from './AddReadReplicaContext';
import { RRRegionsAndAZSettings } from './steps/RRRegionsAndAZ/dtos';
import { RRInstanceSettingsProps } from './steps/RRInstanceSettings/RRInstanceSettings';
import { getClusterByType, getClusterProviderUuids } from '../../edit-universe/EditUniverseUtils';
import {
  getClusterPlacementClouds,
  getReadOnlyCluster
} from '@app/redesign/utils/universeUtils';
import type { RRRegion } from './useRRProviderRegions';
import { buildReadReplicaProviderSpecs } from './rrInstanceByProvider';
import { getExistingGeoPartitions } from '../../geo-partition/add/AddGeoPartitionUtils';

export function sumReadReplicaNodeCounts(regionsAndAZ: RRRegionsAndAZSettings): number {
  return regionsAndAZ.regions.reduce(
    (acc, r) =>
      acc +
      r.zones.reduce((a, z) => {
        const n = Number(z.nodeCount);
        return a + (Number.isFinite(n) && n >= 1 ? Math.floor(n) : 1);
      }, 0),
    0
  );
}

/** Node count per provider; rows without a provider yet are left out. */
export function sumReadReplicaNodeCountsByProvider(
  regionsAndAZ: RRRegionsAndAZSettings
): Map<string, number> {
  const counts = new Map<string, number>();
  regionsAndAZ.regions.forEach((r) => {
    if (!r.providerUuid) return;
    const n = sumReadReplicaNodeCounts({ regions: [r] });
    counts.set(r.providerUuid, (counts.get(r.providerUuid) ?? 0) + n);
  });
  return counts;
}

/** Read replicas use T-Server flags only; reuse create-universe `mapGFlags` then drop master. */
function mapReadReplicaGFlags(
  customizeRRFlags: boolean,
  gFlags: { Name: string; MASTER?: string | boolean | number; TSERVER?: string | boolean | number }[]
): ClusterGFlags | undefined {
  if (!customizeRRFlags || !gFlags?.length) {
    return undefined;
  }
  const { tserver } = mapGFlags(gFlags);
  if (!Object.keys(tserver).length) {
    return undefined;
  }
  return { tserver, master: {} };
}

/** Sum of per-AZ replication_factor; must match partition/cluster RF for YBA placement validation. */
export function sumPlacementAzReplicationFactors(regionList: PlacementRegion[]): number {
  return regionList.reduce(
    (sum, region) =>
      sum +
      (region.az_list ?? []).reduce((acc, az) => acc + (az.replication_factor ?? 0), 0),
    0
  );
}

type ReadReplicaPlacementCloud = {
  uuid: string;
  code: string;
  region_list: PlacementRegion[];
};

function buildPlacementRegion(
  r: RRRegionsAndAZSettings['regions'][number],
  meta: Region
): PlacementRegion {
  const az_list: PlacementAZ[] = r.zones.map((z) => {
    if (!z.zoneUuid) {
      throw new Error('READ_REPLICA_AZ_REQUIRED');
    }
    const azMeta = meta.zones.find((zz) => zz.uuid === z.zoneUuid);
    if (!azMeta) {
      throw new Error(`Unknown availability zone: ${z.zoneUuid}`);
    }
    const rawNodes = Number(z.nodeCount);
    const num_nodes_in_az = Number.isFinite(rawNodes) && rawNodes >= 1 ? Math.floor(rawNodes) : 1;
    const rawRf = Number(z.dataCopies);
    const rf = Number.isFinite(rawRf) && rawRf >= 1 ? Math.floor(rawRf) : 1;
    return {
      uuid: z.zoneUuid,
      name: azMeta.name,
      subnet: azMeta.subnet,
      replication_factor: Math.max(1, rf),
      num_nodes_in_az
    };
  });
  return {
    uuid: meta.uuid,
    code: String(meta.code),
    name: meta.name,
    az_list
  };
}

/**
 * Groups the placement rows into one cloud per provider, in the order providers first appear.
 * A row's provider comes from the form, else from the region list, else the primary's first
 * provider (single-provider universes never set it).
 */
function buildPlacementClouds(
  regionsAndAZ: RRRegionsAndAZSettings,
  providerRegions: Region[],
  primaryClouds: PlacementCloud[],
  fallbackProviderUuid: string
): ReadReplicaPlacementCloud[] {
  const byUuid = new Map(providerRegions.map((r) => [r.uuid, r as Partial<RRRegion> & Region]));
  const clouds = new Map<string, ReadReplicaPlacementCloud>();
  regionsAndAZ.regions.forEach((r) => {
    if (!r.regionUuid) {
      throw new Error('READ_REPLICA_REGION_REQUIRED');
    }
    const meta = byUuid.get(r.regionUuid);
    if (!meta) {
      throw new Error(`Unknown region: ${r.regionUuid}`);
    }
    const providerUuid = r.providerUuid ?? meta.providerUuid ?? fallbackProviderUuid;
    let cloud = clouds.get(providerUuid);
    if (!cloud) {
      const code =
        meta.providerCode ??
        primaryClouds.find((c) => c.uuid === providerUuid)?.code ??
        (providerUuid === fallbackProviderUuid ? primaryClouds[0]?.code : undefined);
      if (!code) {
        throw new Error('READ_REPLICA_CLOUD_CODE_MISSING');
      }
      cloud = { uuid: providerUuid, code, region_list: [] };
      clouds.set(providerUuid, cloud);
    }
    cloud.region_list.push(buildPlacementRegion(r, meta));
  });
  return [...clouds.values()];
}

/**
 * In inherited-node-spec flows (notably K8s), primary AZ overrides can include
 * per-process AZ overrides under master/tserver. Current backend add-RR mapping
 * can NPE when these nested blocks are present, so strip them before submit.
 */
function sanitizeInheritedAzPerProcessStorage(nodeSpec: ClusterNodeSpec): ClusterNodeSpec {
  const cloned = _.cloneDeep(nodeSpec) as ClusterNodeSpec;

  const azNodeSpec = cloned.az_node_spec as
    | Record<string, Record<string, unknown> | undefined>
    | undefined;
  if (!azNodeSpec) {
    return cloned;
  }

  Object.values(azNodeSpec).forEach((azNode) => {
    if (!azNode) {
      return;
    }
    delete azNode.master;
    delete azNode.tserver;
  });

  return cloned;
}

function withK8sResourceSpecFallback(
  nodeSpec: ClusterNodeSpec,
  instanceSettings: RRInstanceSettingsProps
): ClusterNodeSpec {
  const next = _.cloneDeep(nodeSpec) as ClusterNodeSpec;
  const tserver = instanceSettings.tserverK8SNodeResourceSpec;
  const master =
    instanceSettings.masterK8SNodeResourceSpec ??
    (instanceSettings.keepMasterTserverSame ? tserver : undefined);

  if (!next.k8s_tserver_resource_spec && tserver) {
    next.k8s_tserver_resource_spec = {
      cpu_core_count: tserver.cpuCoreCount,
      memory_gib: tserver.memoryGib
    };
  }
  if (!next.k8s_master_resource_spec && master) {
    next.k8s_master_resource_spec = {
      cpu_core_count: master.cpuCoreCount,
      memory_gib: master.memoryGib
    };
  }
  return next;
}

function buildCustomReadReplicaNodeSpec(instanceSettings: RRInstanceSettingsProps): ClusterNodeSpec {
  const {
    instanceType,
    deviceInfo,
    enableEbsVolumeEncryption,
    ebsKmsConfigUUID,
    tserverK8SNodeResourceSpec: tserverK8s
  } = instanceSettings;
  const storageSpec = deviceInfo
    ? buildStorageSpecFromDeviceInfo(deviceInfo, enableEbsVolumeEncryption, ebsKmsConfigUUID)
    : undefined;

  if (tserverK8s) {
    return {
      ...(instanceType ? { instance_type: instanceType } : {}),
      ...(storageSpec ? { storage_spec: storageSpec } : {}),
      k8s_tserver_resource_spec: {
        cpu_core_count: tserverK8s.cpuCoreCount,
        memory_gib: tserverK8s.memoryGib
      }
    };
  }

  if (!deviceInfo || !instanceType) {
    throw new Error('READ_REPLICA_INSTANCE_REQUIRED');
  }
  return {
    instance_type: instanceType,
    storage_spec: storageSpec!
  };
}

function buildReadReplicaNodeSpec(
  primary: ClusterSpec | undefined,
  instanceSettings: RRInstanceSettingsProps
): ClusterNodeSpec {
  const dedicatedFromPrimary = Boolean(primary?.node_spec?.dedicated_nodes);
  if (instanceSettings.inheritPrimaryInstance && primary?.node_spec) {
    const sanitized = sanitizeInheritedAzPerProcessStorage(primary.node_spec as ClusterNodeSpec);
    const withK8s = withK8sResourceSpecFallback(sanitized, instanceSettings);
    return { ...withK8s, dedicated_nodes: dedicatedFromPrimary };
  }
  if (instanceSettings.inheritPrimaryInstance && primary?.provider_specs?.length) {
    // A multi-provider primary keeps node settings per provider; add-cluster clones them.
    return { dedicated_nodes: dedicatedFromPrimary };
  }
  return {
    ...buildCustomReadReplicaNodeSpec(instanceSettings),
    dedicated_nodes: dedicatedFromPrimary
  };
}

type ReadReplicaSizingAndPlacement = {
  num_nodes: number;
  node_spec: ClusterNodeSpec;
  provider_spec: NonNullable<ClusterEditSpec['provider_spec']>;
  provider_specs?: ClusterPerProviderSpec[];
  placement_spec?: ClusterPlacementSpec;
  partitions_spec?: ClusterPartitionSpec[];
};

function getReadReplicaReplicationFactor(cluster: ClusterSpec | null | undefined): number {
  const defaultPart =
    cluster?.partitions_spec?.find((p) => p.default_partition) ?? cluster?.partitions_spec?.[0];
  const partitionRf = Number(defaultPart?.replication_factor);
  if (Number.isFinite(partitionRf) && partitionRf >= 1) {
    return Math.floor(partitionRf);
  }
  const clusterRf = Number(cluster?.replication_factor);
  if (Number.isFinite(clusterRf) && clusterRf >= 1) {
    return Math.floor(clusterRf);
  }
  return 1;
}

export function buildReadReplicaClusterSizingAndPlacement(
  context: AddRRContextProps,
  providerRegions: Region[]
): ReadReplicaSizingAndPlacement {
  const { universeData, regionsAndAZ, instanceSettings, instanceByProvider } = context;
  if (!universeData?.spec) {
    throw new Error('READ_REPLICA_UNIVERSE_MISSING');
  }
  if (!instanceSettings && !instanceByProvider) {
    throw new Error('READ_REPLICA_INSTANCE_SETTINGS_MISSING');
  }
  if (!regionsAndAZ?.regions?.length) {
    throw new Error('READ_REPLICA_PLACEMENT_MISSING');
  }

  const primary = getClusterByType(universeData, ClusterSpecClusterType.PRIMARY) as
    | ClusterSpec
    | undefined;
  const providerUuid = getClusterProviderUuids(primary)[0];
  if (!providerUuid) {
    throw new Error('READ_REPLICA_PROVIDER_MISSING');
  }
  const primaryClouds = getClusterPlacementClouds(primary);
  if (!primaryClouds.length || !primaryClouds.some((c) => c.code)) {
    throw new Error('READ_REPLICA_CLOUD_CODE_MISSING');
  }

  const clouds = buildPlacementClouds(regionsAndAZ, providerRegions, primaryClouds, providerUuid);
  const regionList = clouds.flatMap((c) => c.region_list);
  if (!regionList.length) {
    throw new Error('READ_REPLICA_PLACEMENT_MISSING');
  }

  const placementRegionUuids = regionList.map((r) => r.uuid).filter(Boolean) as string[];
  const existingAsync = getReadOnlyCluster(universeData.spec?.clusters ?? []);
  const existingClouds = getClusterPlacementClouds(existingAsync);

  const num_nodes = sumReadReplicaNodeCounts(regionsAndAZ);
  if (num_nodes < 1) {
    throw new Error('READ_REPLICA_NODE_COUNT_INVALID');
  }

  const hasInvalidAzReplicationFactor = regionList.some((region) =>
    (region.az_list ?? []).some(
      (az) => (az.replication_factor ?? 0) > (az.num_nodes_in_az ?? 0)
    )
  );
  if (hasInvalidAzReplicationFactor) {
    throw new Error('READ_REPLICA_REPLICATION_FACTOR_EXCEEDS_NODES');
  }

  // A multi-provider primary keeps its image bundles per provider, and add-cluster copies them.
  const isMultiProviderPrimary = (primary?.provider_specs?.length ?? 0) > 0;
  const dedicatedFromPrimary = Boolean(primary?.node_spec?.dedicated_nodes);
  // With provider_specs the API takes only the regions from provider_spec and only
  // dedicated_nodes from node_spec; everything else goes in each provider's entry.
  const isEdit = Boolean(context.isEditPlacementOnly && existingAsync);
  const provider_specs = instanceByProvider
    ? buildReadReplicaProviderSpecs(
        primary,
        instanceByProvider,
        new Map(clouds.map((c) => [c.uuid, c.region_list.map((r) => r.uuid!).filter(Boolean)])),
        new Map(clouds.map((c) => [c.uuid, c.code])),
        isEdit ? (existingAsync as ClusterSpec) : undefined
      )
    : undefined;
  // A placement-only edit of a read replica that keeps hardware per provider changes no hardware,
  // and the API refuses single-provider hardware fields on such a cluster.
  const keepsPerProviderHardware =
    !!provider_specs || (isEdit && (existingAsync?.provider_specs?.length ?? 0) > 0);
  const provider_spec = {
    region_list: placementRegionUuids,
    ...(!keepsPerProviderHardware && instanceSettings?.imageBundleUUID && !isMultiProviderPrimary
      ? { image_bundle_uuid: instanceSettings.imageBundleUUID }
      : {})
  };

  const node_spec: ClusterNodeSpec = keepsPerProviderHardware
    ? { dedicated_nodes: dedicatedFromPrimary }
    : buildReadReplicaNodeSpec(primary, instanceSettings!);

  // Keep the stored default region when it is still placed; otherwise the first region is the
  // default, set only on its own cloud.
  const keptDefault = existingClouds.find(
    (c) => c.default_region && placementRegionUuids.includes(c.default_region)
  )?.default_region;
  const defaultRegion = keptDefault ?? regionList[0].uuid;
  const cloudList = clouds.map((cloud) => {
    const existingCloud = existingClouds.find((c) => c.uuid === cloud.uuid);
    const ownsDefault = cloud.region_list.some((r) => r.uuid === defaultRegion);
    return {
      uuid: cloud.uuid,
      code: cloud.code,
      ...(ownsDefault ? { default_region: defaultRegion } : {}),
      ...(typeof existingCloud?.masters_in_default_region === 'boolean'
        ? { masters_in_default_region: existingCloud.masters_in_default_region }
        : {}),
      region_list: cloud.region_list
    } as PlacementCloud;
  });

  // When an RR already exists, follow its own shape; the universe-wide check is always true
  // because every new-UI universe stores a default partition.
  const isGeoPartitioned = existingAsync
    ? !!existingAsync.partitions_spec?.length
    : getExistingGeoPartitions(universeData).length > 0;

  if (isGeoPartitioned) {
    const placementReplicaTotal = Math.max(1, sumPlacementAzReplicationFactors(regionList));
    const partitionPlacement: ClusterPlacementSpec = { cloud_list: cloudList };
    // The server matches partitions by uuid and rejects an edit that omits the stored default one.
    const existingDefault = existingAsync?.partitions_spec?.find((p) => p.default_partition);
    const partitions_spec: ClusterPartitionSpec[] = [
      {
        ...(existingDefault?.uuid ? { uuid: existingDefault.uuid } : {}),
        name: existingDefault?.name ?? '',
        default_partition: true,
        replication_factor: placementReplicaTotal,
        placement: partitionPlacement,
        tablespace_name: existingDefault?.tablespace_name ?? ''
      }
    ];
    return {
      num_nodes,
      node_spec,
      provider_spec,
      ...(provider_specs ? { provider_specs } : {}),
      partitions_spec
    };
  }

  const placement_spec: ClusterPlacementSpec = { cloud_list: cloudList };
  return {
    num_nodes,
    node_spec,
    provider_spec,
    ...(provider_specs ? { provider_specs } : {}),
    placement_spec
  };
}

/**
 * Maps Add Read Replica wizard state to POST /universes/:uuid/clusters payload.
 */
export function mapAddReadReplicaClusterPayload(
  context: AddRRContextProps,
  providerRegions: Region[]
): ClusterAddReqBody {
  const { databaseSettings } = context;
  const sizingAndPlacement = buildReadReplicaClusterSizingAndPlacement(context, providerRegions);

  const gflags = mapReadReplicaGFlags(
    !!databaseSettings?.customizeRRFlags,
    databaseSettings?.gFlags ?? []
  );

  const payload: ClusterAddReqBody = {
    cluster_type: ClusterAddSpecClusterType.READ_REPLICA,
    ...sizingAndPlacement,
    ...(gflags ? { gflags } : {})
  };

  return payload;
}

export function mapEditReadReplicaClusterSpec(
  rrClusterUuid: string,
  context: AddRRContextProps,
  providerRegions: Region[],
  options?: { enforceNumNodesFloor?: boolean }
): ClusterEditSpec {
  const sizingAndPlacement = buildReadReplicaClusterSizingAndPlacement(context, providerRegions);
  const enforceNumNodesFloor = options?.enforceNumNodesFloor ?? false;
  if (!enforceNumNodesFloor) {
    return {
      uuid: rrClusterUuid,
      ...sizingAndPlacement
    };
  }
  const existingReadReplica =
    (context.universeData?.spec?.clusters ?? []).find((cluster) => cluster.uuid === rrClusterUuid) ??
    getReadOnlyCluster(context.universeData?.spec?.clusters ?? []);
  const existingReadReplicaRf = getReadReplicaReplicationFactor(existingReadReplica);
  const num_nodes = Math.max(sizingAndPlacement.num_nodes, existingReadReplicaRf);

  return {
    uuid: rrClusterUuid,
    ...sizingAndPlacement,
    num_nodes
  };
}
