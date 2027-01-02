import _ from 'lodash';
import {
  ClusterAddReqBody,
  ClusterSpec,
  ClusterSpecClusterType,
  Universe,
  UniverseCreateReqBody,
  UniverseCreateSpecArch,
  UniverseSpec
} from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import { Region } from '@app/redesign/features/universe/universe-form/utils/dto';
import { AddRRContextProps } from './AddReadReplicaContext';
import { getClusterByType } from '../../edit-universe/EditUniverseUtils';
import {
  mapAddReadReplicaClusterPayload,
  mapEditReadReplicaClusterSpec
} from './addReadReplicaClusterPayload';
import { getReadOnlyCluster } from '@app/redesign/utils/universeUtils';

type JsonRecord = Record<string, unknown>;

function isRecord(value: unknown): value is JsonRecord {
  return typeof value === 'object' && value !== null && !Array.isArray(value);
}

function sanitizeStringMap(value: unknown): Record<string, string> | undefined {
  if (!isRecord(value)) {
    return undefined;
  }
  const entries = Object.entries(value).filter(([, v]) => v !== null && v !== undefined);
  return Object.fromEntries(entries.map(([k, v]) => [k, String(v)]));
}

function sanitizeAzGFlags(value: unknown): JsonRecord | undefined {
  if (!isRecord(value)) {
    return undefined;
  }
  const out: JsonRecord = {};
  Object.entries(value).forEach(([azUuid, entry]) => {
    if (!isRecord(entry)) return;
    const master = sanitizeStringMap(entry.master);
    const tserver = sanitizeStringMap(entry.tserver);
    const sanitizedEntry: JsonRecord = {};
    if (master !== undefined) {
      sanitizedEntry.master = master;
    }
    if (tserver !== undefined) {
      sanitizedEntry.tserver = tserver;
    }
    if (Object.keys(sanitizedEntry).length) {
      out[azUuid] = sanitizedEntry;
    }
  });
  return Object.keys(out).length ? out : undefined;
}

function sanitizeClusterGFlags(value: unknown): JsonRecord | undefined {
  if (!isRecord(value)) {
    return undefined;
  }
  const out: JsonRecord = {};
  const master = sanitizeStringMap(value.master);
  const tserver = sanitizeStringMap(value.tserver);
  const azGflags = sanitizeAzGFlags(value.az_gflags);
  if (master !== undefined) {
    out.master = master;
  }
  if (tserver !== undefined) {
    out.tserver = tserver;
  }
  if (azGflags !== undefined) {
    out.az_gflags = azGflags;
  }
  if (Array.isArray(value.gflag_groups) && value.gflag_groups.length) {
    out.gflag_groups = value.gflag_groups;
  }
  return Object.keys(out).length ? out : undefined;
}

function sanitizeClusterForPricing(cluster: ClusterSpec): ClusterSpec {
  const sanitized = _.cloneDeep(cluster) as ClusterSpec & { gflags?: unknown };
  const cleanedGFlags = sanitizeClusterGFlags(sanitized.gflags);
  if (cleanedGFlags) {
    sanitized.gflags = cleanedGFlags as ClusterSpec['gflags'];
  } else {
    delete sanitized.gflags;
  }
  return sanitized;
}

export function sanitizeClusters(clusters: ClusterSpec[] | undefined): ClusterSpec[] {
  return (clusters ?? []).map((cluster) => sanitizeClusterForPricing(cluster));
}

function buildPricingSpecFromClusters(
  universeData: Universe,
  clusters: ClusterSpec[]
): UniverseCreateReqBody {
  return {
    spec: {
      ..._.cloneDeep(universeData!.spec),
      clusters
    } as UniverseSpec,
    arch: universeData!.info!.arch as UniverseCreateSpecArch
  };
}

/**
 * Stable key for read-replica pricing: when this changes, generate a new proposed
 * async cluster UUID so fetch-universe-resources is refetched without unstable query keys.
 */
export function getReadReplicaPricingFingerprint(
  context: AddRRContextProps,
  providerRegions: Region[]
): string {
  const clusterUuids = (context.universeData?.spec?.clusters ?? [])
    .map((c) => c.uuid)
    .filter((id): id is string => Boolean(id))
    .sort()
    .join(',');
  try {
    const existingReadReplica = getReadOnlyCluster(context.universeData?.spec?.clusters ?? []);
    if (existingReadReplica?.uuid) {
      const edit = mapEditReadReplicaClusterSpec(existingReadReplica.uuid, context, providerRegions);
      return `${context.universeUuid ?? ''}\u0001${clusterUuids}\u0001edit\u0001${JSON.stringify(edit)}`;
    }
    const add = mapAddReadReplicaClusterPayload(context, providerRegions);
    return `${context.universeUuid ?? ''}\u0001${clusterUuids}\u0001add\u0001${JSON.stringify(add)}`;
  } catch {
    return `${context.universeUuid ?? ''}\u0001${clusterUuids}\u0001pending`;
  }
}

/**
 * Builds a create-time universe spec for POST /fetch-universe-resources so pricing
 * reflects only the read-replica cluster (primary cluster is not included).
 *
 * Stock fetch-universe-resources always configures ClusterType.PRIMARY first, so the
 * RR cluster is sent as PRIMARY for that API only — sizing/placement remain the RR's.
 */
function clusterSpecFromAddPayload(
  add: ClusterAddReqBody,
  proposedAsyncClusterUuid: string,
  primaryProviderSpec: ClusterSpec['provider_spec'] | undefined
): ClusterSpec | undefined {
  // With provider_specs, send the cluster as create-universe sends a multi-provider one: the
  // per-provider entries carry the provider, regions and hardware.
  const providerFields = add.provider_specs?.length
    ? { provider_specs: add.provider_specs }
    : primaryProviderSpec?.provider
      ? {
          provider_spec: {
            ..._.cloneDeep(primaryProviderSpec),
            region_list: add.provider_spec.region_list
          }
        }
      : undefined;
  if (!providerFields) {
    return undefined;
  }

  const placementFromPartitions =
    add.partitions_spec?.find((p) => p.default_partition) ?? add.partitions_spec?.[0];
  const placement_spec = placementFromPartitions?.placement ?? add.placement_spec;

  return sanitizeClusterForPricing({
    uuid: proposedAsyncClusterUuid,
    cluster_type: ClusterSpecClusterType.PRIMARY,
    num_nodes: add.num_nodes,
    replication_factor: add.num_nodes,
    node_spec: {
      ...add.node_spec,
      // RR has no masters; dedicated would inflate fetch-universe-resources node counts.
      dedicated_nodes: false
    },
    ...providerFields,
    ...(placement_spec ? { placement_spec } : {}),
    ...(add.partitions_spec ? { partitions_spec: add.partitions_spec } : {}),
    gflags: add.gflags,
    ...(add.instance_tags ? { instance_tags: add.instance_tags } : {})
  });
}

/** Price RR as a standalone PRIMARY cluster for fetch-universe-resources. */
function asStandalonePrimaryForPricing(
  rrCluster: ClusterSpec,
  pricingUuid: string
): ClusterSpec {
  return sanitizeClusterForPricing({
    ...rrCluster,
    uuid: pricingUuid || rrCluster.uuid,
    cluster_type: ClusterSpecClusterType.PRIMARY,
    node_spec: {
      ...(rrCluster.node_spec ?? {}),
      dedicated_nodes: false
    }
  });
}

/** Current universe primary cluster only — for primary-row pricing. */
export function buildUniverseSpecCurrentStatePricing(
  universeData: Universe | undefined
): UniverseCreateReqBody | undefined {
  if (!universeData?.spec || !universeData.info?.arch) {
    return undefined;
  }
  const primaryOnly = sanitizeClusters(universeData.spec.clusters).filter(
    (cluster) => cluster.cluster_type === ClusterSpecClusterType.PRIMARY
  );
  if (!primaryOnly.length) {
    return undefined;
  }
  return buildPricingSpecFromClusters(universeData, primaryOnly);
}

export function buildUniverseSpecForReadReplicaPricing(
  context: AddRRContextProps,
  providerRegions: Region[],
  proposedAsyncClusterUuid: string
): UniverseCreateReqBody | undefined {
  const { universeData } = context;
  if (!universeData?.spec || !universeData.info?.arch) {
    return undefined;
  }

  const existingReadReplica = getReadOnlyCluster(universeData.spec?.clusters ?? []);

  const primary = getClusterByType(universeData as Universe, ClusterSpecClusterType.PRIMARY);
  const primaryProviderSpec = primary?.provider_spec;

  if (existingReadReplica?.uuid) {
    let editSpec: ReturnType<typeof mapEditReadReplicaClusterSpec>;
    try {
      editSpec = mapEditReadReplicaClusterSpec(existingReadReplica.uuid, context, providerRegions);
    } catch {
      return undefined;
    }
    const existingAsync = sanitizeClusters(universeData.spec.clusters).find(
      (cluster) => cluster.uuid === existingReadReplica.uuid
    );
    if (!existingAsync) {
      return undefined;
    }
    // A read replica with provider_specs is priced from them, as the add path does; the edit's
    // entries replace the stored ones per provider, the way the edit API merges them.
    const storedSpecs = existingAsync.provider_specs ?? [];
    const editedSpecs = editSpec.provider_specs ?? [];
    const mergedProviderSpecs = [
      ...storedSpecs.map(
        (stored) => editedSpecs.find((edited) => edited.provider === stored.provider) ?? stored
      ),
      ...editedSpecs.filter(
        (edited) => !storedSpecs.some((stored) => stored.provider === edited.provider)
      )
    ];
    const mergedProviderSpec = {
      ...(existingAsync.provider_spec ?? {}),
      ...(editSpec.provider_spec ?? {})
    };
    if (!mergedProviderSpecs.length && !mergedProviderSpec.provider) {
      return undefined;
    }
    // With provider_specs the stored provider_spec is left out, as create-universe omits it.
    const baseAsync = (
      mergedProviderSpecs.length ? _.omit(existingAsync, 'provider_spec') : existingAsync
    ) as ClusterSpec;
    const providerFields = mergedProviderSpecs.length
      ? { provider_specs: mergedProviderSpecs }
      : { provider_spec: mergedProviderSpec as ClusterSpec['provider_spec'] };
    const placementFromEditPartitions =
      editSpec.partitions_spec?.find((p) => p.default_partition) ?? editSpec.partitions_spec?.[0];
    const mirroredPlacement =
      placementFromEditPartitions?.placement ?? editSpec.placement_spec;

    const updatedAsync = sanitizeClusterForPricing({
      ...baseAsync,
      ...(editSpec.num_nodes !== undefined ? { num_nodes: editSpec.num_nodes } : {}),
      ...(editSpec.node_spec ? { node_spec: editSpec.node_spec } : {}),
      ...(editSpec.partitions_spec ? { partitions_spec: editSpec.partitions_spec } : {}),
      ...(mirroredPlacement ? { placement_spec: mirroredPlacement } : {}),
      ...providerFields
    });

    return buildPricingSpecFromClusters(universeData, [
      asStandalonePrimaryForPricing(
        updatedAsync,
        proposedAsyncClusterUuid || existingReadReplica.uuid
      )
    ]);
  }

  let add: ClusterAddReqBody;
  try {
    add = mapAddReadReplicaClusterPayload(context, providerRegions);
  } catch {
    return undefined;
  }

  const pricingUuid =
    proposedAsyncClusterUuid || '00000000-0000-4000-8000-000000000001';

  const newAsyncCluster = clusterSpecFromAddPayload(
    add,
    pricingUuid,
    primaryProviderSpec
  );
  if (!newAsyncCluster) {
    return undefined;
  }

  return buildPricingSpecFromClusters(universeData, [newAsyncCluster]);
}
