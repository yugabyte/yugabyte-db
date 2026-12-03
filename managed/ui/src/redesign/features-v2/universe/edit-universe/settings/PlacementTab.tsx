import { lazy, Suspense, useEffect, useMemo, useState } from 'react';
import { toast } from 'react-toastify';
import { mui } from '@yugabyte-ui-library/core';
import { useToggle } from 'react-use';
import { useTranslation } from 'react-i18next';
import { CloudType, ClusterType } from '@app/redesign/helpers/dtos';
import {
  getClusterByType,
  getClusterProviderUuids,
  getPlacementSpecForCluster,
  isKubernetesCluster,
  useEditUniverseContext,
  useIsUniverseEditActionDisabled
} from '../EditUniverseUtils';
import { useEditUniverseTaskHandler } from '../hooks/useEditUniverseTaskHandler';
import { useApplyMasterAllocation } from '../hooks/useApplyMasterAllocation';
import { useEditUniverse } from '@app/v2/api/universe/universe';
import { createErrorMessage } from '@app/utils/ObjectUtils';
import { MasterServerNodeAllocationModal } from '../master-server/MasterServerNodeAllocationModal';
import {
  ClusterInstanceCard,
  ClusterInstanceCardEditMenuItem
} from '../edit-placement/ClusterInstanceCard';
import { DeleteReadReplicaModal } from '../edit-placement/DeleteReadReplicaModal';
import EditIcon from '@app/redesign/assets/edit2.svg';
import DeleteOutlineIcon from '@app/redesign/assets/delete2.svg';
import { getAddReadReplicaRoute } from '../../read-replica/readReplicaUtils';
import { GeoPartitionPlacementView } from '../edit-placement/GeoPartitionPlacementView';
import { EditPlacementContextProps } from '../edit-placement/EditPlacementContext';
import {
  buildGeoPartitionPlacementEditPayload,
  buildPrimaryPlacementEditPayload
} from '../edit-placement/EditPlacementUtils';
import { getNodeCount } from '../../create-universe/CreateUniverseUtils';
import { PlacementActionsMenu } from '../edit-placement/PlacementActionsMenu';
import { InfrastructureProviderBanner } from '../edit-placement/InfrastructureProviderBanner';
import { AddInfrastructureProviderModal } from '../edit-placement/AddInfrastructureProviderModal';
import {
  CREATE_UNIVERSE_PROVIDERS_QUERY_KEY,
  fetchCreateUniverseProviders
} from '../../create-universe/helpers/generalSettingsDefaults';
import { ENABLE_MULTI_PROVIDER_EDIT } from '../../create-universe/helpers/providerConfigurations';
import { useIsFetching, useQuery, useQueryClient } from 'react-query';
import { getGetUniverseQueryKey } from '@app/v2/api/universe/universe';
import { YBLoadingCircleIcon } from '@app/components/common/indicators';
import { ClusterPlacementSpec } from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import { ResilienceFormMode } from '../../create-universe/steps/resilence-regions/dtos';

const EditPlacement = lazy(() =>
  import('../edit-placement/EditPlacement').then((module) => ({
    default: module.EditPlacement
  }))
);

const { Box, Typography, Portal } = mui;

const ADDED_PROVIDER_POLL_INTERVAL_MS = 5000;
// Stop polling if the edit task never stores the provider (for example, it failed).
const ADDED_PROVIDER_POLL_TIMEOUT_MS = 15 * 60 * 1000;

export const PlacementTab = () => {
  const {
    universeData,
    providerRegions,
    isProviderRegionsStale = false
  } = useEditUniverseContext();
  const { t } = useTranslation('translation', { keyPrefix: 'editUniverse.placement' });
  const primaryCluster = getClusterByType(universeData!, ClusterType.PRIMARY);
  const readReplicaCluster = getClusterByType(universeData!, ClusterType.ASYNC);
  const universeUUID = universeData?.info?.universe_uuid;
  const universeUuid = universeData?.info?.universe_uuid ?? '';
  const spec = universeData?.spec as Record<string, unknown> | undefined;
  const rawName = String(spec?.name ?? spec?.universeName ?? spec?.universe_name ?? '').trim();
  const universeDisplayName = rawName || universeUuid;
  const primaryGeoPartitions = primaryCluster?.partitions_spec ?? [];
  const singlePrimaryGeoPartition =
    primaryGeoPartitions.length === 1 ? primaryGeoPartitions[0] : undefined;
  const isMultiPrimaryGeoPartition = primaryGeoPartitions.length > 1;
  const isEditActionDisabled = useIsUniverseEditActionDisabled();

  const [showDeleteReadReplicaModal, setShowDeleteReadReplicaModal] = useState(false);
  const [showAddProviderModal, setShowAddProviderModal] = useToggle(false);
  // Cloud codes of providers added in this session; drives the "New provider added" notice.
  const [addedProviderCodes, setAddedProviderCodes] = useState<string[]>([]);

  const isK8s = isKubernetesCluster(primaryCluster);
  const { data: providerConfigs } = useQuery(
    CREATE_UNIVERSE_PROVIDERS_QUERY_KEY,
    fetchCreateUniverseProviders,
    { enabled: ENABLE_MULTI_PROVIDER_EDIT }
  );
  // Shown on single- and multi-cloud universes. Hidden with the flag until the backend edit
  // path stops throwing "Provider specifications is null" for universes without provider specs.
  const canAddProvider = ENABLE_MULTI_PROVIDER_EDIT && !isK8s;
  // Providers attached to the primary cluster. A provider with no regions is attached but not in use.
  const placementClouds =
    (singlePrimaryGeoPartition?.placement ?? primaryCluster?.placement_spec)?.cloud_list ?? [];
  const providerCodeByUuid = new Map((providerConfigs ?? []).map((p) => [p.uuid, p.code]));
  const attachedCodes = [
    ...getClusterProviderUuids(primaryCluster).map((uuid) => providerCodeByUuid.get(uuid)),
    ...placementClouds.map((cloud) => cloud.code)
  ].filter((code): code is string => !!code);
  const codesWithRegions = new Set(
    placementClouds
      .filter((cloud) => (cloud.region_list?.length ?? 0) > 0)
      .map((cloud) => cloud.code)
  );
  const infraProviders = Array.from(new Set(attachedCodes)).map((code) => ({
    code,
    inUse: codesWithRegions.has(code)
  }));
  // The edit task stores the new providers after the save returns, so the universe lists them only
  // once the task finishes. Poll the universe until then rather than relying on another
  // component's refetch. The notice also waits for the new provider set's regions to load
  // (isProviderRegionsStale covers the render where the key has changed but the fetch has not
  // started), so "Add regions" opens with the new regions. Leaving this tab drops the notice.
  const queryClient = useQueryClient();
  const isAwaitingAddedProviders =
    addedProviderCodes.length > 0 &&
    !addedProviderCodes.every((code) => attachedCodes.includes(code));
  useEffect(() => {
    if (!isAwaitingAddedProviders || !universeUuid) return undefined;
    const startedAt = Date.now();
    const timer = setInterval(() => {
      if (Date.now() - startedAt > ADDED_PROVIDER_POLL_TIMEOUT_MS) {
        clearInterval(timer);
        return;
      }
      void queryClient.invalidateQueries(getGetUniverseQueryKey(universeUuid));
    }, ADDED_PROVIDER_POLL_INTERVAL_MS);
    return () => clearInterval(timer);
  }, [isAwaitingAddedProviders, universeUuid, queryClient]);
  const isRefreshingRegions = useIsFetching([universeUuid, 'providerRegions']) > 0;
  const showAddedNotice =
    addedProviderCodes.length > 0 &&
    !isAwaitingAddedProviders &&
    !isProviderRegionsStale &&
    !isRefreshingRegions;

  const readReplicaPlacementEntries = useMemo(() => {
    const rr = readReplicaCluster;
    if (!rr?.uuid) {
      return [] as { key: string; placement: ClusterPlacementSpec }[];
    }
    if (rr.partitions_spec?.length) {
      return rr.partitions_spec
        .filter((partition): partition is typeof partition & { placement: ClusterPlacementSpec } =>
          Boolean(partition.placement)
        )
        .map((partition) => ({
          key: partition.uuid ?? partition.name,
          placement: partition.placement
        }));
    }
    if (rr.placement_spec) {
      return [{ key: rr.uuid, placement: rr.placement_spec }];
    }
    return [];
  }, [readReplicaCluster]);

  const readReplicaEditMenuItems: ClusterInstanceCardEditMenuItem[] | undefined = useMemo(() => {
    if (!readReplicaCluster?.uuid) return undefined;
    return [
      {
        id: 'edit-placement',
        label: t('menuEditPlacement'),
        dataTestId: 'read-replica-edit-placement',
        onClick: () => {
          window.location.href = getAddReadReplicaRoute(universeUuid);
        },
        startIcon: <EditIcon />,
        disabled: isEditActionDisabled
      },
      {
        id: 'delete-read-replica',
        label: t('menuDeleteReadReplica'),
        dataTestId: 'read-replica-delete',
        showDividerBefore: true,
        destructive: true,
        onClick: () => setShowDeleteReadReplicaModal(true),
        startIcon: <DeleteOutlineIcon />,
        disabled: isEditActionDisabled
      }
    ];
  }, [isEditActionDisabled, readReplicaCluster?.uuid, t, universeUuid]);

  const [showEditResilienceAndRegionsModal, setShowEditResilienceAndRegionsModal] =
    useToggle(false);

  const [skipResilienceAndRegionsStep, setSkipResilienceAndRegionsStep] = useToggle(false);
  const [showMasterServerNodeAllocationModal, setShowMasterServerNodeAllocationModal] =
    useToggle(false);

  const editUniverse = useEditUniverse();
  const handleEditUniverseSuccess = useEditUniverseTaskHandler(universeUUID);

  const { applyMasterAllocation, isSubmitting: isMasterAllocSubmitting } = useApplyMasterAllocation(
    {
      universeData,
      providerRegions,
      selectedPartitionUUID: singlePrimaryGeoPartition?.uuid,
      onAfterApplied: () => setShowMasterServerNodeAllocationModal(false)
    }
  );

  const editPlacement = (context: EditPlacementContextProps, onSuccess?: () => void) => {
    if (!context.resilience) {
      toast.error('Unable to apply placement changes');
      return;
    }

    let clusterPayload: {
      uuid: string;
      num_nodes?: number;
      placement_spec?: ReturnType<typeof buildPrimaryPlacementEditPayload>['placementSpec'];
      partitions_spec?: ReturnType<typeof buildGeoPartitionPlacementEditPayload>['partitionsSpec'];
    };
    try {
      if (singlePrimaryGeoPartition?.uuid) {
        const { clusterUUID, partitionsSpec } = buildGeoPartitionPlacementEditPayload(
          universeData!,
          singlePrimaryGeoPartition.uuid,
          context.resilience,
          context.nodesAndAvailability
        );
        clusterPayload = {
          uuid: clusterUUID,
          partitions_spec: partitionsSpec
        };
      } else {
        const { clusterUUID, placementSpec } = buildPrimaryPlacementEditPayload(
          universeData!,
          context.resilience,
          context.nodesAndAvailability
        );
        const num_nodes = context.nodesAndAvailability
          ? getNodeCount(context.nodesAndAvailability.availabilityZones)
          : undefined;
        clusterPayload = {
          uuid: clusterUUID,
          ...(num_nodes !== undefined ? { num_nodes } : {}),
          placement_spec: placementSpec
        };
      }
    } catch (e) {
      toast.error(createErrorMessage(e));
      return;
    }

    editUniverse.mutate(
      {
        uniUUID: universeData!.info!.universe_uuid!,
        data: {
          expected_universe_version: -1,
          clusters: [clusterPayload],
          universe_settings: {
            expert_mode: skipResilienceAndRegionsStep
              ? universeData?.spec?.universe_settings?.expert_mode
              : context.resilience.resilienceFormMode === ResilienceFormMode.EXPERT_MODE
          }
        }
      },
      {
        onSuccess: (response) => {
          handleEditUniverseSuccess(response.task_uuid);
          onSuccess?.();
          setShowEditResilienceAndRegionsModal(false);
          setSkipResilienceAndRegionsStep(false);
        },
        onError(error) {
          toast.error(createErrorMessage(error));
        }
      }
    );
  };

  if (isMultiPrimaryGeoPartition) {
    return <GeoPartitionPlacementView />;
  }

  return (
    <Box sx={{ display: 'flex', flexDirection: 'column', width: '100%' }}>
      <Box sx={{ justifyContent: 'flex-end', display: 'flex' }}>
        <PlacementActionsMenu
          universeUuid={universeUUID}
          onEditMasterAllocationClick={
            isK8s ? undefined : () => setShowMasterServerNodeAllocationModal(true)
          }
          useDedicatedNodes={!!primaryCluster?.node_spec?.dedicated_nodes}
          showAddGeoPartition={false}
          readReplicaAlreadyPresent={readReplicaPlacementEntries.length > 0}
        />
      </Box>
      {/* 16px below the actions menu; the card's own 16px top margin plus 8px makes the 24px gap. */}
      {ENABLE_MULTI_PROVIDER_EDIT && (
        <Box sx={{ mt: 2, mb: 1 }}>
          <InfrastructureProviderBanner
            universeUuid={universeUUID}
            providers={infraProviders}
            canAddProvider={canAddProvider}
            addedProviderCodes={showAddedNotice ? addedProviderCodes : undefined}
            onAddProviderClick={() => setShowAddProviderModal(true)}
            onAddRegionsClick={() => setShowEditResilienceAndRegionsModal(true)}
            onDismissNotice={() => setAddedProviderCodes([])}
          />
        </Box>
      )}
      {canAddProvider ? (
        <AddInfrastructureProviderModal
          open={showAddProviderModal}
          onClose={() => setShowAddProviderModal(false)}
          universeUuid={universeUuid}
          primaryCluster={primaryCluster}
          attachedProviders={infraProviders}
          onProvidersAdded={(codes) =>
            setAddedProviderCodes((prev) => Array.from(new Set([...prev, ...codes])))
          }
        />
      ) : null}
      <ClusterInstanceCard
        cluster={primaryCluster!}
        title={
          <Typography sx={{ fontWeight: 600 }} variant="h5">
            {t('primaryCluster')}
          </Typography>
        }
        parition={singlePrimaryGeoPartition}
        placement={singlePrimaryGeoPartition?.placement ?? primaryCluster!.placement_spec!}
        editMasterServerNodeAllocationClicked={
          isK8s
            ? undefined
            : () => {
                setShowMasterServerNodeAllocationModal(true);
              }
        }
        editPlacementClicked={() => {
          setSkipResilienceAndRegionsStep(true);
          setShowEditResilienceAndRegionsModal(true);
        }}
        editResilienceAndRegionsClicked={() => {
          setShowEditResilienceAndRegionsModal(true);
        }}
      />
      {readReplicaPlacementEntries.length > 0 && readReplicaCluster ? (
        <Box sx={{ mt: 3, display: 'flex', flexDirection: 'column', gap: 2 }}>
          {readReplicaPlacementEntries.map(({ key, placement }) => (
            <ClusterInstanceCard
              key={key}
              title={t('readReplica')}
              cluster={readReplicaCluster}
              placement={placement}
              editMenuItems={readReplicaEditMenuItems}
            />
          ))}
        </Box>
      ) : null}
      {readReplicaCluster?.uuid ? (
        <DeleteReadReplicaModal
          open={showDeleteReadReplicaModal}
          onClose={() => setShowDeleteReadReplicaModal(false)}
          universeUuid={universeUuid}
          clusterUuid={readReplicaCluster.uuid}
          universeDisplayName={universeDisplayName}
        />
      ) : null}
      <Portal container={document.body}>
        <Suspense fallback={<YBLoadingCircleIcon />}>
          <EditPlacement
            visible={showEditResilienceAndRegionsModal}
            onHide={() => {
              setShowEditResilienceAndRegionsModal(false);
              setSkipResilienceAndRegionsStep(false);
            }}
            skipResilienceAndRegionsStep={skipResilienceAndRegionsStep}
            selectedPartitionUUID={singlePrimaryGeoPartition?.uuid}
            isSubmittingPlacementUpdate={editUniverse.isLoading}
            onSubmit={(ctx) => {
              editPlacement(ctx);
            }}
          />
        </Suspense>
      </Portal>
      <MasterServerNodeAllocationModal
        visible={showMasterServerNodeAllocationModal}
        onClose={() => setShowMasterServerNodeAllocationModal(false)}
        onApply={applyMasterAllocation}
        isSubmitting={isMasterAllocSubmitting}
        selectedPartitionUUID={singlePrimaryGeoPartition?.uuid}
      />
    </Box>
  );
};
