import { FC, useState } from 'react';
import { useTranslation } from 'react-i18next';
import { ClusterSpec } from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import { createErrorMessage } from '@app/utils/ObjectUtils';
import { ProviderListItem } from '../../create-universe/helpers/generalSettingsDefaults';
import { useYBToast } from '../../create-universe/helpers/ToastUtils';
import { getClusterProviderUuids } from '../EditUniverseUtils';
import { useEditUniverseTaskHandler } from '../hooks/useEditUniverseTaskHandler';
import { AddInfrastructureProviderModal } from './AddInfrastructureProviderModal';
import { EditProviderModal } from './EditProviderModal';
import { InfrastructureProvidersCard } from './InfrastructureProvidersCard';
import {
  ProviderRemovalNotSupportedError,
  removeProviderFromUniverse,
  switchProviderConfig,
  useAddProvider
} from './providerEditApi';
import { UniverseProvider } from './providerEditUtils';
import { useUniverseProviders } from './useUniverseProviders';
import { useWaitForProviderChange } from './useWaitForProviderChange';

interface InfrastructureProvidersSectionProps {
  universeUuid: string;
  primaryCluster: ClusterSpec;
  /** Owned by PlacementTab so the Advanced Placement Options menu can open it too. */
  isAddModalOpen: boolean;
  onAddModalOpenChange: (open: boolean) => void;
  onAddRegionsClick: () => void;
}

export const InfrastructureProvidersSection: FC<InfrastructureProvidersSectionProps> = ({
  universeUuid,
  primaryCluster,
  isAddModalOpen,
  onAddModalOpenChange,
  onAddRegionsClick
}) => {
  const { t } = useTranslation('translation', {
    keyPrefix: 'editUniverse.placement.infraProvider'
  });
  const toast = useYBToast();
  const [editingProvider, setEditingProvider] = useState<UniverseProvider | null>(null);
  const [addedProviderCodes, setAddedProviderCodes] = useState<string[]>([]);

  const providers = useUniverseProviders(primaryCluster);
  const clusterUuid = primaryCluster.uuid!;

  const { addProvider, isLoading: isAdding } = useAddProvider(universeUuid);
  const handleTaskSubmitted = useEditUniverseTaskHandler(universeUuid);
  const { waitFor, isWaiting } = useWaitForProviderChange(
    universeUuid,
    getClusterProviderUuids(primaryCluster)
  );

  const showPending = () => toast.info(t('providerAddPending'));

  const handleProviderError = (error: unknown) => {
    if (error instanceof ProviderRemovalNotSupportedError) {
      toast.info(t('removeNotReady'));
    } else {
      toast.error(createErrorMessage(error));
    }
  };

  const handleAdd = async (newProviders: ProviderListItem[]) => {
    if (!newProviders.length) return;
    const providerUuids = newProviders.map((provider) => provider.uuid);
    try {
      const response = await addProvider(clusterUuid, providerUuids);
      handleTaskSubmitted(response.task_uuid);
      onAddModalOpenChange(false);
      waitFor(
        providerUuids,
        true,
        () => {
          toast.success(t('providerAdded'));
          setAddedProviderCodes(newProviders.map((provider) => provider.code));
        },
        showPending
      );
    } catch (error) {
      handleProviderError(error);
    }
  };

  const handleRemove = async (provider: UniverseProvider) => {
    try {
      const response = await removeProviderFromUniverse(universeUuid, clusterUuid, provider.uuid);
      handleTaskSubmitted(response.task_uuid);
      setEditingProvider(null);
      waitFor(provider.uuid, false, () => toast.success(t('providerRemoved')), showPending);
    } catch (error) {
      handleProviderError(error);
    }
  };

  const handleSwitch = async (provider: UniverseProvider, newConfig: ProviderListItem) => {
    try {
      const response = await switchProviderConfig(
        universeUuid,
        clusterUuid,
        provider.uuid,
        newConfig.uuid,
        addProvider
      );
      handleTaskSubmitted(response.task_uuid);
      setEditingProvider(null);
      waitFor(newConfig.uuid, true, undefined, showPending);
    } catch (error) {
      handleProviderError(error);
    }
  };

  return (
    <>
      <InfrastructureProvidersCard
        universeUuid={universeUuid}
        providers={providers}
        onAddClick={() => onAddModalOpenChange(true)}
        onEditClick={setEditingProvider}
        addedProviderCodes={addedProviderCodes}
        onDismissAddedBanner={() => setAddedProviderCodes([])}
        onAddRegionsClick={onAddRegionsClick}
      />
      {/* Mounted only while open, so each opening starts with no selection. */}
      {isAddModalOpen && (
        <AddInfrastructureProviderModal
          open
          onClose={() => onAddModalOpenChange(false)}
          universeProviders={providers}
          onSubmit={handleAdd}
          isSubmitting={isAdding || isWaiting}
        />
      )}
      {editingProvider && (
        <EditProviderModal
          key={editingProvider.uuid}
          provider={editingProvider}
          onClose={() => setEditingProvider(null)}
          onRemove={() => handleRemove(editingProvider)}
          onSwitchConfig={(newConfig) => handleSwitch(editingProvider, newConfig)}
          isSubmitting={isAdding || isWaiting}
        />
      )}
    </>
  );
};
