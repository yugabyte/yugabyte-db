import { useContext } from 'react';
import { getAzRankGetter, getClusterAzs, placementAzs } from '../leaderPreference';
import { ExistingAz } from '../../create-universe/utils/placementAndAvailability';
import { EditPlacementContext, EditPlacementContextMethods } from './EditPlacementContext';
import {
  ClusterSpec,
  ClusterSpecClusterType,
  Universe,
  ClusterPartitionSpec,
  ClusterPlacementSpec
} from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import { Region } from '@app/redesign/helpers/dtos';
import { ResilienceAndRegionsProps, ResilienceFormMode } from '../../create-universe/steps/resilence-regions/dtos';
import { NodeAvailabilityProps } from '../../create-universe/steps/nodes-availability/dtos';
import { InstanceSettingProps } from '../../create-universe/steps/hardware-settings/dtos';
import {
  getAZCount,
  getEffectiveReplicationFactorForResilience,
  getNodeCount,
  getPlacementRegions,
  isCurrentConfigSupportedByGuidedMode,
  toExpertResilienceForDefaults
} from '../../create-universe/CreateUniverseUtils';
import {
  getExistingGeoPartitions
} from '../../geo-partition/add/AddGeoPartitionUtils';
import {
  countRegionsAzsAndNodes,
  getClusterByType,
  getK8sResourceSpecFromNodeSpec,
  getNodeAvailabilityDefaultsFromClusterPlacement,
  isKubernetesCluster,
  mapUniversePayloadToResilienceAndRegionsProps
} from '../EditUniverseUtils';
import { isDefinedNotNull } from '@yugabytedb/perf-advisor-ui';
import {
  effectiveMasterDeviceInfo,
  toClusterStorageSpec
} from '../edit-hardware/EditHardwareStorageUtils';

export const useGetEditPlacementContext = (): EditPlacementContextMethods => {
  const context = useContext(EditPlacementContext);
  if (!context) {
    throw new Error('useGetEditPlacementContext must be used within an EditPlacementProvider');
  }
  return (context as unknown) as EditPlacementContextMethods;
};

export const getResilienceAndRegionsProps = (
  universeData: Universe,
  providerRegions: Region[],
  selectedPartitionUUID?: string
): ResilienceAndRegionsProps => {
  const hasGeoPartitions = getExistingGeoPartitions(universeData!).length > 0;
  const primaryCluster = getClusterByType(universeData, ClusterSpecClusterType.PRIMARY);
  const resilienceFormMode = getUniverseCreationMode(universeData);
  let resilience: ResilienceAndRegionsProps;
  let clusterReplicationFactor = 1;

  if (hasGeoPartitions) {
    const selectedPartition = primaryCluster?.partitions_spec?.find(
      (partition) => partition.uuid === selectedPartitionUUID
    );
    if (!selectedPartition?.placement) {
      throw new Error('Selected partition placement data is missing');
    }
    const effectiveReplicationFactor =
      selectedPartition.replication_factor ?? primaryCluster?.replication_factor ?? 1;
    clusterReplicationFactor = effectiveReplicationFactor;
    const stats = countRegionsAzsAndNodes(selectedPartition.placement);
    resilience = mapUniversePayloadToResilienceAndRegionsProps(
      providerRegions!,
      stats,
      {
        ...selectedPartition,
        replication_factor: effectiveReplicationFactor
      }
    );

  } else {
    clusterReplicationFactor = primaryCluster?.replication_factor ?? 1;
    const stats = countRegionsAzsAndNodes(primaryCluster!.placement_spec!);
    resilience = mapUniversePayloadToResilienceAndRegionsProps(providerRegions!, stats, primaryCluster!);
    
  }

  const guidedSupported =
    resilienceFormMode === ResilienceFormMode.GUIDED
      ? isCurrentConfigSupportedByGuidedMode(
          resilience,
          getNodesAvailabilityDefaultsForEditPlacement(universeData, selectedPartitionUUID)
        ).isSupported
      : false;
  const effectiveFormMode =
    resilienceFormMode === ResilienceFormMode.GUIDED && !guidedSupported
      ? ResilienceFormMode.EXPERT_MODE
      : resilienceFormMode;

  // Expert form uses raw RF and AZ/REGION FT — not guided NODE_LEVEL collapse.
  const result =
    effectiveFormMode === ResilienceFormMode.EXPERT_MODE
      ? {
          ...toExpertResilienceForDefaults(resilience),
          resilienceFactor: clusterReplicationFactor
        }
      : {
          ...resilience,
          resilienceFormMode: effectiveFormMode
        };

  return result;
};

/** Defaults for edit-placement nodes step (honors dedicated nodes and geo partition/default partition placement). */
export const getNodesAvailabilityDefaultsForEditPlacement = (
  universeData: Universe,
  selectedPartitionUUID?: string
): NodeAvailabilityProps => {
  const primaryCluster = getClusterByType(universeData, ClusterSpecClusterType.PRIMARY);
  if (!primaryCluster) {
    throw new Error('Primary cluster is missing');
  }

  const partitionUuidForGeo =
    selectedPartitionUUID ??
    primaryCluster.partitions_spec?.find((p) => p.default_partition)?.uuid ??
    primaryCluster.partitions_spec?.[0]?.uuid;

  const selectedPartition = partitionUuidForGeo
    ? primaryCluster.partitions_spec?.find((p) => p.uuid === partitionUuidForGeo)
    : undefined;

  const placementForDefaults = selectedPartition?.placement ?? primaryCluster.placement_spec;
  if (!placementForDefaults) {
    throw new Error('Primary cluster placement data is missing');
  }

  const defaults = getNodeAvailabilityDefaultsFromClusterPlacement(
    primaryCluster,
    placementForDefaults,
    selectedPartition?.replication_factor
  );

  return defaults;
};

/** Re-seed universe placement when ResilienceAndRegions clears nodes to {}. */
export function resolveEditPlacementNodesOnSave(
  incoming: NodeAvailabilityProps | undefined,
  universeDefaults: NodeAvailabilityProps
): NodeAvailabilityProps {
  if (!incoming || getAZCount(incoming.availabilityZones ?? {}) === 0) {
    return universeDefaults;
  }
  return incoming;
}

const buildPlacementSpecFromRegionList = (
  existingPlacementSpec: ClusterPlacementSpec,
  regionList: ReturnType<typeof getPlacementRegions>
): ClusterPlacementSpec => {
  const cloud = existingPlacementSpec?.cloud_list?.[0];
  if (!cloud) {
    throw new Error('Cloud placement is missing in cluster placement spec');
  }

  return {
    cloud_list: [
      {
        ...cloud,
        // Only keep a default region the universe already has; never invent one.
        default_region: regionList.some((r) => r.uuid === cloud.default_region)
          ? cloud.default_region
          : undefined,
        region_list: regionList
      }
    ]
  };
};

export const getExistingAzs = (
  placementSpec: ClusterPlacementSpec,
  cluster: ClusterSpec
): Map<string, ExistingAz> => {
  const rankOf = getAzRankGetter(getClusterAzs(cluster));
  const azs = placementSpec.cloud_list
    .flatMap((cloud) => cloud.region_list ?? [])
    .flatMap((region) => region.az_list ?? []);
  return new Map(
    azs.map((az) => [
      az.uuid,
      {
        leader_affinity: az.leader_affinity !== false,
        leader_preference: az.leader_preference ?? 0,
        rank: rankOf(az)
      }
    ])
  );
};

/** True if an AZ of the cluster outside `placementSpec` (e.g. another geo partition) is excluded from leader affinity. */
const hasExcludedAzOutside = (
  cluster: ClusterSpec,
  placementSpec: ClusterPlacementSpec
): boolean => {
  const edited = new Set(placementAzs(placementSpec).map((az) => az.uuid));
  return getClusterAzs(cluster).some((az) => !edited.has(az.uuid) && az.leader_affinity === false);
};

export const buildPrimaryPlacementEditPayload = (
  universeData: Universe,
  resilience: ResilienceAndRegionsProps,
  nodesAndAvailability?: NodeAvailabilityProps
) => {
  const primaryCluster = getClusterByType(universeData, ClusterSpecClusterType.PRIMARY);
  if (!primaryCluster?.placement_spec || !primaryCluster.uuid) {
    throw new Error('Primary cluster placement data is missing');
  }

  const regionList = getPlacementRegions(
    resilience,
    nodesAndAvailability?.availabilityZones,
    nodesAndAvailability,
    getExistingAzs(primaryCluster.placement_spec, primaryCluster),
    hasExcludedAzOutside(primaryCluster, primaryCluster.placement_spec)
  );

  return {
    clusterUUID: primaryCluster.uuid,
    placementSpec: buildPlacementSpecFromRegionList(primaryCluster.placement_spec, regionList)
  };
};

/** Payload shape used to detect no-op placement edits (matches submit path). */
export function buildPlacementEditComparePayload(
  universeData: Universe,
  resilience: ResilienceAndRegionsProps,
  nodesAndAvailability: NodeAvailabilityProps | undefined,
  selectedPartitionUUID?: string
) {
  if (selectedPartitionUUID) {
    return buildGeoPartitionPlacementEditPayload(
      universeData,
      selectedPartitionUUID,
      resilience,
      nodesAndAvailability
    );
  }
  return {
    ...buildPrimaryPlacementEditPayload(universeData, resilience, nodesAndAvailability),
    num_nodes: nodesAndAvailability
      ? getNodeCount(nodesAndAvailability.availabilityZones)
      : undefined
  };
}

export const buildGeoPartitionPlacementEditPayload = (
  universeData: Universe,
  selectedPartitionUUID: string,
  resilience: ResilienceAndRegionsProps,
  nodesAndAvailability?: NodeAvailabilityProps
) => {
  const primaryCluster = getClusterByType(universeData, ClusterSpecClusterType.PRIMARY);
  if (!primaryCluster?.uuid || !primaryCluster.partitions_spec?.length) {
    throw new Error('Primary cluster partitions are missing');
  }

  const selectedPartition = primaryCluster.partitions_spec.find(
    (partition) => partition.uuid === selectedPartitionUUID
  );
  if (!selectedPartition?.placement) {
    throw new Error('Selected partition placement data is missing');
  }

  const regionList = getPlacementRegions(
    resilience,
    nodesAndAvailability?.availabilityZones,
    nodesAndAvailability,
    getExistingAzs(selectedPartition.placement, primaryCluster),
    hasExcludedAzOutside(primaryCluster, selectedPartition.placement)
  );
  const updatedPlacement = buildPlacementSpecFromRegionList(selectedPartition.placement, regionList);
  const effectiveReplicationFactor = getEffectiveReplicationFactorForResilience(
    resilience,
    nodesAndAvailability
  );

  const partitionsSpec: ClusterPartitionSpec[] = primaryCluster.partitions_spec.map((partition) =>
    partition.uuid === selectedPartitionUUID
      ? {
          ...partition,
          replication_factor: effectiveReplicationFactor,
          placement: updatedPlacement
        }
      : partition
  );

  return {
    clusterUUID: primaryCluster.uuid,
    partitionsSpec
  };
};

export type MasterAllocationEditMutationCluster = {
  uuid: string;
  num_nodes: number;
  node_spec: NonNullable<ClusterSpec['node_spec']> & { dedicated_nodes?: boolean };
  placement_spec?: ClusterPlacementSpec;
  partitions_spec?: ClusterPartitionSpec[];
};

const toK8sResourceSpec = (resourceSpec: InstanceSettingProps['tserverK8SNodeResourceSpec']) =>
  resourceSpec
    ? {
        cpu_core_count: resourceSpec.cpuCoreCount,
        memory_gib: resourceSpec.memoryGib
      }
    : undefined;

/** Edit-universe cluster fragment for master allocation (placement + dedicated_nodes + num_nodes). */
export const buildMasterAllocationEditPayload = (
  universeData: Universe,
  providerRegions: Region[],
  nodesAndAvailability: NodeAvailabilityProps,
  selectedPartitionUUID?: string,
  instanceSettings?: InstanceSettingProps | null
): MasterAllocationEditMutationCluster => {
  const primaryCluster = getClusterByType(universeData, ClusterSpecClusterType.PRIMARY);
  if (!primaryCluster?.uuid) {
    throw new Error('Primary cluster is missing');
  }

  const num_nodes = getNodeCount(nodesAndAvailability.availabilityZones);
  const node_spec = {
    ...(primaryCluster.node_spec ?? {}),
    dedicated_nodes: nodesAndAvailability.useDedicatedNodes
  } as MasterAllocationEditMutationCluster['node_spec'];
  const isK8s = isKubernetesCluster(primaryCluster);

  if (instanceSettings) {
    const tserverInstanceType = instanceSettings.instanceType ?? node_spec.instance_type;
    const tserverStorageSpec = toClusterStorageSpec(instanceSettings.deviceInfo, node_spec.storage_spec);

    node_spec.instance_type = tserverInstanceType;
    node_spec.storage_spec = tserverStorageSpec;

    if (isK8s) {
      const currentTserverK8s = getK8sResourceSpecFromNodeSpec(primaryCluster.node_spec, 'tserver');
      const currentMasterK8s =
        getK8sResourceSpecFromNodeSpec(primaryCluster.node_spec, 'master') ?? currentTserverK8s;
      const nextTserverK8s = instanceSettings.tserverK8SNodeResourceSpec ?? currentTserverK8s;
      const nextMasterK8s = instanceSettings.keepMasterTserverSame
        ? nextTserverK8s
        : instanceSettings.masterK8SNodeResourceSpec ?? currentMasterK8s ?? nextTserverK8s;

      const tserverK8s = toK8sResourceSpec(nextTserverK8s);
      const masterK8s = toK8sResourceSpec(
        nextMasterK8s
      );
      if (tserverK8s) {
        node_spec.k8s_tserver_resource_spec = tserverK8s;
      }
      if (masterK8s) {
        node_spec.k8s_master_resource_spec = masterK8s;
      }
    }

    if (nodesAndAvailability.useDedicatedNodes) {
      node_spec.tserver = {
        ...(node_spec.tserver ?? {}),
        instance_type: tserverInstanceType,
        storage_spec: tserverStorageSpec
      };

      const masterInstanceType = instanceSettings.keepMasterTserverSame
        ? tserverInstanceType
        : (instanceSettings.masterInstanceType ?? tserverInstanceType);
      const masterStorageSpec = toClusterStorageSpec(
        effectiveMasterDeviceInfo(instanceSettings),
        node_spec.master?.storage_spec ?? tserverStorageSpec
      );

      node_spec.master = {
        ...(node_spec.master ?? {}),
        instance_type: masterInstanceType,
        storage_spec: masterStorageSpec
      };
    }
  }

  const partitionUuidForGeo =
    selectedPartitionUUID ??
    primaryCluster.partitions_spec?.find((p) => p.default_partition)?.uuid ??
    primaryCluster.partitions_spec?.[0]?.uuid;

  if (primaryCluster.partitions_spec?.length && partitionUuidForGeo) {
    const selectedPartition = primaryCluster.partitions_spec.find(
      (p) => p.uuid === partitionUuidForGeo
    );
    if (!selectedPartition?.placement) {
      throw new Error('Selected partition placement data is missing');
    }
    const stats = countRegionsAzsAndNodes(selectedPartition.placement);
    const resilience = mapUniversePayloadToResilienceAndRegionsProps(
      providerRegions,
      stats,
      selectedPartition
    );
    const { clusterUUID, partitionsSpec } = buildGeoPartitionPlacementEditPayload(
      universeData,
      partitionUuidForGeo,
      resilience,
      nodesAndAvailability
    );
    return {
      uuid: clusterUUID,
      num_nodes,
      node_spec,
      partitions_spec: partitionsSpec
    };
  }

  if (!primaryCluster.placement_spec) {
    throw new Error('Primary cluster placement data is missing');
  }
  const stats = countRegionsAzsAndNodes(primaryCluster.placement_spec);
  const resilience = mapUniversePayloadToResilienceAndRegionsProps(
    providerRegions,
    stats,
    primaryCluster
  );
  const { clusterUUID, placementSpec } = buildPrimaryPlacementEditPayload(
    universeData,
    resilience,
    nodesAndAvailability
  );

  return {
    uuid: clusterUUID,
    num_nodes,
    node_spec,
    placement_spec: placementSpec
  };
};

export const getUniverseCreationMode = (universeData: Universe): ResilienceFormMode => {
  return isDefinedNotNull(universeData.spec?.universe_settings?.expert_mode) ? 
  universeData.spec?.universe_settings?.expert_mode ? 
  ResilienceFormMode.EXPERT_MODE : ResilienceFormMode.GUIDED : 
  ResilienceFormMode.EXPERT_MODE; 
};

export { isCurrentConfigSupportedByGuidedMode };
