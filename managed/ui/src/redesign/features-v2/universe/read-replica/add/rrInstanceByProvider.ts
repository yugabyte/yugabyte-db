import _ from 'lodash';
import {
  ClusterPerProviderSpec,
  ClusterSpec,
  ClusterStorageSpec,
  ProviderRootNodesSpec
} from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import { Region } from '@app/redesign/features/universe/universe-form/utils/dto';
import type { DeviceInfo } from '@app/redesign/features/universe/universe-form/utils/dto';
import { StorageType } from '@app/redesign/helpers/dtos';
import { InstanceSettingProps } from '../../create-universe/steps/hardware-settings/dtos';
import {
  defaultInstanceSettings,
  isTserverInstanceConfigured
} from '../../create-universe/helpers/instanceByProvider';
import {
  getNodeSpecFromInstanceSettings,
  toProviderNodesSpecs
} from '../../create-universe/utils/createUniverseNodeSpec';
import { UniverseProvider } from '../../edit-universe/edit-provider/providerEditUtils';
import { getClusterProviderUuids } from '../../edit-universe/EditUniverseUtils';
import { RRRegionsAndAZSettings } from './steps/RRRegionsAndAZ/dtos';
import type { RRRegion } from './useRRProviderRegions';

/** Instance settings of one provider of the read replica. */
export type RRProviderInstance = {
  /** Copy the primary's settings for this provider instead of `settings`. */
  inheritPrimaryInstance: boolean;
  settings: InstanceSettingProps;
};

export type RRInstanceByProvider = Record<string, RRProviderInstance>;

/** Providers the placement uses, in the order they first appear. */
export function getPlacedProviderUuids(
  regionsAndAZ: RRRegionsAndAZSettings | undefined,
  regions: Region[]
): string[] {
  const byUuid = new Map(regions.map((r) => [r.uuid, r as Partial<RRRegion>]));
  const uuids: string[] = [];
  (regionsAndAZ?.regions ?? []).forEach((row) => {
    const uuid =
      row.providerUuid ?? (row.regionUuid ? byUuid.get(row.regionUuid)?.providerUuid : null);
    if (uuid && !uuids.includes(uuid)) uuids.push(uuid);
  });
  return uuids;
}

/**
 * Providers an edit adds: placed now, but not among the read replica's current providers. Only
 * these need hardware on edit; the others keep what the read replica has.
 */
export function getProvidersAddedByEdit(
  placedProviderUuids: string[],
  existingReadReplica: ClusterSpec | undefined
): string[] {
  if (!existingReadReplica) return [];
  const current = new Set(getClusterProviderUuids(existingReadReplica));
  return placedProviderUuids.filter((uuid) => !current.has(uuid));
}

/**
 * Whether the Instance step configures each provider separately. Only a single-provider primary
 * with its read replica on that same provider keeps the single form: that request needs no
 * provider_specs, so it works with or without multi-provider support in the API.
 */
export function usesPerProviderInstances(
  primary: ClusterSpec | undefined,
  placedProviderUuids: string[],
  providers: UniverseProvider[]
): boolean {
  if ((primary?.provider_specs?.length ?? 0) > 0) return true;
  if (placedProviderUuids.length > 1) return true;
  return placedProviderUuids.some(
    (uuid) => !providers.find((provider) => provider.uuid === uuid)?.inUse
  );
}

function deviceInfoFromStorageSpec(storage: ClusterStorageSpec | undefined): DeviceInfo | null {
  if (!storage) return null;
  return {
    volumeSize: storage.volume_size,
    numVolumes: storage.num_volumes,
    diskIops: storage.disk_iops ?? null,
    throughput: storage.throughput ?? null,
    storageClass: storage.storage_class ?? 'standard',
    storageType: (storage.storage_type as StorageType) ?? null
  } as DeviceInfo;
}

/**
 * A cluster's entry for a provider, built from its single-provider fields when it has none.
 * Named for the primary, its main use; editing also reads the read replica's own entries.
 */
export function getPrimaryProviderSpec(
  primary: ClusterSpec | undefined,
  providerUuid: string,
  providerCode: string | undefined
): ClusterPerProviderSpec | undefined {
  const fromSpecs = primary?.provider_specs?.find((spec) => spec.provider === providerUuid);
  if (fromSpecs) return fromSpecs;
  if (primary?.provider_spec?.provider !== providerUuid || !primary.node_spec) return undefined;
  return {
    provider: providerUuid,
    image_bundle_uuid: primary.provider_spec.image_bundle_uuid,
    access_key_code: primary.provider_spec.access_key_code,
    aws_instance_profile: primary.provider_spec.aws_instance_profile,
    nodes_specs: toProviderNodesSpecs(primary.node_spec, providerCode, false),
    ...(primary.instance_tags ? { instance_tags: primary.instance_tags } : {})
  };
}

/** The primary's T-Server settings on a provider, or null if it has none to copy. */
export function getPrimaryInstanceSettings(
  primary: ClusterSpec | undefined,
  providerUuid: string,
  providerCode: string | undefined,
  arch: InstanceSettingProps['arch'] | undefined
): InstanceSettingProps | null {
  const spec = getPrimaryProviderSpec(primary, providerUuid, providerCode);
  const tserver = spec?.nodes_specs?.tserver_specification;
  if (!tserver?.instance_type && !tserver?.k8s_node_resource_spec) return null;
  const k8s = tserver.k8s_node_resource_spec;
  const settings: InstanceSettingProps = {
    ...defaultInstanceSettings(),
    ...(arch ? { arch } : {}),
    imageBundleUUID: spec?.image_bundle_uuid ?? null,
    useSpotInstance: primary?.use_spot_instance ?? false,
    instanceType: tserver.instance_type ?? null,
    deviceInfo: deviceInfoFromStorageSpec(tserver.storage_spec),
    ...(k8s?.cpu_core_count != null && k8s.memory_gib != null
      ? {
          tserverK8SNodeResourceSpec: {
            cpuCoreCount: k8s.cpu_core_count,
            memoryGib: k8s.memory_gib
          }
        }
      : {})
  };
  return isTserverInstanceConfigured(settings, providerCode) ? settings : null;
}

/**
 * Starting settings for each placed provider. "Same as primary" is on where the primary has
 * settings to copy and nodes on that provider; a provider with no primary nodes starts blank.
 * Entries already in `current` are kept.
 */
export function getDefaultInstanceByProvider(
  primary: ClusterSpec | undefined,
  placedProviderUuids: string[],
  providers: UniverseProvider[],
  arch: InstanceSettingProps['arch'] | undefined,
  current: RRInstanceByProvider = {}
): RRInstanceByProvider {
  return Object.fromEntries(
    placedProviderUuids.map((uuid) => {
      if (current[uuid]) return [uuid, current[uuid]];
      const provider = providers.find((p) => p.uuid === uuid);
      const primarySettings = getPrimaryInstanceSettings(primary, uuid, provider?.code, arch);
      const inherit = !!primarySettings && !!provider?.inUse;
      return [
        uuid,
        {
          inheritPrimaryInstance: inherit,
          settings:
            inherit && primarySettings
              ? primarySettings
              : { ...defaultInstanceSettings(), ...(arch ? { arch } : {}) }
        }
      ];
    })
  );
}

export function isProviderInstanceReady(
  instance: RRProviderInstance | undefined,
  providerCode: string | undefined
): boolean {
  if (!instance) return false;
  return (
    instance.inheritPrimaryInstance || isTserverInstanceConfigured(instance.settings, providerCode)
  );
}

function stripMasterSpecs(
  nodesSpecs: ProviderRootNodesSpec | undefined
): ProviderRootNodesSpec | undefined {
  if (!nodesSpecs) return nodesSpecs;
  const next = _.cloneDeep(nodesSpecs);
  delete next.master_specification;
  next.region_nodes_specs?.forEach((region) => {
    delete region.master_specification;
    region.az_nodes_specs?.forEach((az) => {
      delete az.master_specification;
    });
  });
  return next;
}

/**
 * provider_specs for the read replica: one entry per placed provider. On edit, pass the current
 * read replica: providers missing from instanceByProvider copy its entry for them. "Same as primary" copies
 * the primary's entry; otherwise the form's settings replace its node settings and image bundle.
 * Access key, instance profile and tags always come from the primary's entry, as the wizard has
 * no fields for them. A read replica has no masters, so master settings are dropped.
 */
export function buildReadReplicaProviderSpecs(
  primary: ClusterSpec | undefined,
  instanceByProvider: RRInstanceByProvider,
  regionUuidsByProvider: Map<string, string[]>,
  providerCodes: Map<string, string>,
  existingReadReplica?: ClusterSpec
): ClusterPerProviderSpec[] {
  return [...regionUuidsByProvider.entries()].map(([providerUuid, regionUuids]) => {
    const code = providerCodes.get(providerUuid);
    const instance = instanceByProvider[providerUuid];
    if (!instance) {
      // Editing: a provider the read replica already uses keeps its current settings.
      const current = existingReadReplica
        ? getPrimaryProviderSpec(existingReadReplica, providerUuid, code)
        : undefined;
      if (!current) {
        throw new Error('READ_REPLICA_INSTANCE_SETTINGS_MISSING');
      }
      return {
        ..._.cloneDeep(current),
        region_list: regionUuids,
        nodes_specs: stripMasterSpecs(current.nodes_specs)
      };
    }
    const fromPrimary = getPrimaryProviderSpec(primary, providerUuid, code);
    if (instance.inheritPrimaryInstance) {
      if (!fromPrimary) {
        throw new Error('READ_REPLICA_PRIMARY_PROVIDER_SPEC_MISSING');
      }
      return {
        ..._.cloneDeep(fromPrimary),
        region_list: regionUuids,
        nodes_specs: stripMasterSpecs(fromPrimary.nodes_specs)
      };
    }
    if (!isTserverInstanceConfigured(instance.settings, code)) {
      throw new Error('READ_REPLICA_INSTANCE_REQUIRED');
    }
    const nodeSpec = getNodeSpecFromInstanceSettings(instance.settings, code, false);
    return {
      provider: providerUuid,
      region_list: regionUuids,
      ...(fromPrimary?.access_key_code ? { access_key_code: fromPrimary.access_key_code } : {}),
      ...(fromPrimary?.aws_instance_profile
        ? { aws_instance_profile: fromPrimary.aws_instance_profile }
        : {}),
      ...(instance.settings.imageBundleUUID
        ? { image_bundle_uuid: instance.settings.imageBundleUUID }
        : {}),
      ...(fromPrimary?.instance_tags ? { instance_tags: fromPrimary.instance_tags } : {}),
      nodes_specs: toProviderNodesSpecs(nodeSpec, code, false)
    };
  });
}
