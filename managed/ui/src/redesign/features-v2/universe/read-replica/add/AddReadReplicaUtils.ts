import {
  ClusterSpec,
  ClusterSpecClusterType,
  UniverseRespResponse
} from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import { TFunction } from 'i18next';
import _, { isEmpty } from 'lodash';
import { AddRRContextProps } from './AddReadReplicaContext';
import type { RRInstanceSettingsProps } from './steps/RRInstanceSettings/RRInstanceSettings';
import {
  getDefaultRRRegionsAndAZ,
  RRPlacementRegionForm,
  RRRegionsAndAZSettings
} from './steps/RRRegionsAndAZ/dtos';
import { getClusterByType, getClusterProviderSpec } from '../../edit-universe/EditUniverseUtils';
import {
  getClusterPlacementClouds,
  getReadOnlyCluster
} from '@app/redesign/utils/universeUtils';
import {
  buildRRInstanceSettingsFromCluster,
  readReplicaHardwareMatchesPrimary
} from '../readReplicaUtils';

export function getRRSteps(
  t: TFunction,
  options?: { editPlacementOnly?: boolean; editAddsProvider?: boolean }
) {
  const placementStep = {
    groupTitle: t('placement'),
    subSteps: [
      {
        title: t('regionsAndAZ')
      }
    ]
  };

  const hardwareStep = {
    groupTitle: t('hardware'),
    subSteps: [
      {
        title: t('instanceSettings')
      }
    ]
  };

  // Editing an existing read replica only changes placement; hide hardware/database/review.
  // Placing it in a new cloud also needs that cloud's hardware.
  if (options?.editPlacementOnly) {
    return options.editAddsProvider ? [placementStep, hardwareStep] : [placementStep];
  }

  return [
    placementStep,
    hardwareStep,
    {
      groupTitle: t('database'),
      subSteps: [
        {
          title: t('databaseSettings')
        }
      ]
    },
    {
      groupTitle: t('review'),
      subSteps: [
        {
          title: t('summaryAndCost')
        }
      ]
    }
  ];
}

export const transformGFlagToFlagsArray = (
  masterGFlags: Record<string, any> = {},
  tserverGFlags: Record<string, any> = {}
) => {
  // convert { flagname:value } to => { Name:flagname, TSERVER: value , MASTER: value }
  const tranformFlagsByFlagType = (gFlags: Record<string, any>, flagType: string) => [
    ...Object.keys(gFlags).map((key: string) => ({
      Name: key,
      [flagType]: gFlags[key]
    }))
  ];

  //merge tserver and master glags value into single object if flag Name is same
  return _.values(
    _.merge(
      _.keyBy(tranformFlagsByFlagType(masterGFlags, 'MASTER'), 'Name'),
      _.keyBy(tranformFlagsByFlagType(tserverGFlags, 'TSERVER'), 'Name')
    )
  );
};

export const transformSpecificGFlagToFlagsArray = (specificGFlags: Record<string, any> = {}) => {
  const masterFlags = specificGFlags?.perProcessFlags?.value?.MASTER;
  const tserverFlags = specificGFlags?.perProcessFlags?.value?.TSERVER;
  return transformGFlagToFlagsArray(masterFlags, tserverFlags);
};

const getPrimaryReplicationFactor = (data: UniverseRespResponse) => {
  const primary = getClusterByType(data, ClusterSpecClusterType.PRIMARY) as
    | { replication_factor?: number; replicationFactor?: number }
    | undefined;
  const rf = primary?.replication_factor ?? primary?.replicationFactor;
  return typeof rf === 'number' && rf > 0 ? rf : 3;
};

/**
 * Maps the existing read-replica (ASYNC) cluster placement into wizard form state.
 */
export function getRegionsAndAZFromReadReplicaCluster(
  cluster: ClusterSpec,
  primaryRf: number
): RRRegionsAndAZSettings | null {
  const placementRegions = getClusterPlacementClouds(cluster).flatMap((cloud) =>
    (cloud.region_list ?? []).map((region) => ({ region, providerUuid: cloud.uuid ?? null }))
  );
  if (!placementRegions.length) {
    return null;
  }
  const rf = Math.max(1, primaryRf || 1);
  const regions: RRPlacementRegionForm[] = placementRegions.map(({ region: pr, providerUuid }) => ({
    regionUuid: pr.uuid ?? null,
    providerUuid,
    isNew: false,
    zones: (pr.az_list ?? []).map((az) => ({
      zoneUuid: az.uuid ?? null,
      nodeCount: Math.max(1, az.num_nodes_in_az ?? 1),
      dataCopies: Math.max(1, az.replication_factor ?? rf)
    }))
  }));
  if (
    !regions.length ||
    regions.some((r) => !r.regionUuid || !r.zones.length || r.zones.some((z) => !z.zoneUuid))
  ) {
    return null;
  }
  return { regions };
}

export const getInitialValues = (data: UniverseRespResponse): Partial<AddRRContextProps> => {
  const primaryClusterSpec = getClusterByType(data, ClusterSpecClusterType.PRIMARY) as
    | ClusterSpec
    | undefined;
  const primaryRf = getPrimaryReplicationFactor(data);
  const asyncCluster = getReadOnlyCluster(data.spec?.clusters ?? []);
  const inheritPrimaryInstance =
    !asyncCluster || readReplicaHardwareMatchesPrimary(primaryClusterSpec, asyncCluster);

  const hardwareCluster =
    (inheritPrimaryInstance ? primaryClusterSpec : asyncCluster) ?? primaryClusterSpec;

  const arch = data?.info?.arch;
  const instanceSettings: RRInstanceSettingsProps =
    hardwareCluster && arch
      ? buildRRInstanceSettingsFromCluster(hardwareCluster, arch, inheritPrimaryInstance)
      : {
          inheritPrimaryInstance: true,
          arch,
          imageBundleUUID: getClusterProviderSpec(primaryClusterSpec)?.image_bundle_uuid ?? null,
          instanceType: primaryClusterSpec?.node_spec?.instance_type ?? null,
          useSpotInstance: primaryClusterSpec?.use_spot_instance ?? false,
          deviceInfo: null,
          enableEbsVolumeEncryption: false,
          ebsKmsConfigUUID: null
        };

  const fromReplica =
    asyncCluster && getRegionsAndAZFromReadReplicaCluster(asyncCluster, primaryRf);
  const regionsAndAZ = fromReplica ?? getDefaultRRRegionsAndAZ();

  const primaryWithOptionalSpecificGFlags = primaryClusterSpec as ClusterSpec & {
    specificGFlags?: Record<string, unknown>;
  };

  const gFlags = primaryWithOptionalSpecificGFlags?.specificGFlags
  ? transformSpecificGFlagToFlagsArray(primaryWithOptionalSpecificGFlags.specificGFlags)
  : transformGFlagToFlagsArray(
      primaryClusterSpec?.gflags?.master,
      primaryClusterSpec?.gflags?.tserver
    );

  return {
    databaseSettings: {
      gFlags,
      customizeRRFlags: !isEmpty(gFlags)
    },
    regionsAndAZ,
    regionsAndAZBaseline: _.cloneDeep(regionsAndAZ),
    regionsAndAZInitial: _.cloneDeep(regionsAndAZ),
    readReplicaPlacementFromUniverse: Boolean(fromReplica),
    isEditPlacementOnly: Boolean(asyncCluster),
    ...(Boolean(arch) && {
      instanceSettings,
      instanceSettingsInitial: _.cloneDeep(instanceSettings)
    })
  };
};

export const getDBVersion = (data: UniverseRespResponse) => {
  return _.get(data, 'spec.yb_software_version', '');
};
