import { useMemo } from 'react';
import { useQuery } from 'react-query';
import { useSelector } from 'react-redux';
import { api, QUERY_KEY } from '@app/redesign/features/universe/universe-form/utils/api';
import { RunTimeConfigEntry } from '@app/redesign/features/universe/universe-form/utils/dto';
import { getDevUserTags } from '@app/redesign/features/universe/universe-form/utils/helpers';
import { RuntimeConfigKey } from '@app/redesign/helpers/constants';

export const useRuntimeConfigValues = (providerUUID?: string) => {
  const currentCustomer = useSelector((state: any) => state.customer.currentCustomer);
  const customerUUID = currentCustomer?.data?.uuid;

  const { data: runtimeConfigs, isLoading: isRuntimeConfigLoading } = useQuery(
    [QUERY_KEY.fetchCustomerRunTimeConfigs, customerUUID],
    () => api.fetchRunTimeConfigs(true, customerUUID),
    { enabled: !!customerUUID }
  );

  const { data: providerRuntimeConfigs, isLoading: isProviderRuntimeConfigLoading } = useQuery(
    [QUERY_KEY.fetchProviderRunTimeConfigs, providerUUID],
    () => api.fetchRunTimeConfigs(true, providerUUID),
    { enabled: !!providerUUID }
  );

  const getConfigValue = (key: string): string | undefined =>
    runtimeConfigs?.configEntries?.find((c: RunTimeConfigEntry) => c.key === key)?.value;

  const osPatchingEnabled = getConfigValue('yb.provider.vm_os_patching') === 'true';

  const useK8CustomResources = getConfigValue('yb.use_k8s_custom_resources') === 'true';

  const canUseSpotInstance = getConfigValue('yb.use_spot_instances') === 'true';

  const parsedMaxVolumeCount = Number(getConfigValue('yb.max_volume_count') ?? 0);

  const maxVolumeCount =
    Number.isFinite(parsedMaxVolumeCount) && parsedMaxVolumeCount > 0 ? parsedMaxVolumeCount : 32;

  const ebsVolumeEnabled = getConfigValue('yb.universe.allow_cloud_volume_encryption') === 'true';

  const enableAzOverridesK8s = getConfigValue(RuntimeConfigKey.ENABLE_AZ_OVERRIDES_K8S) === 'true';

  // The backend rejects provider_specs unless yb.multicloud.enabled is set, so the UI flag alone
  // would offer universes that can't be created.
  const enableMultiProviderUi =
    getConfigValue(RuntimeConfigKey.ENABLE_MULTI_PROVIDER_UI) === 'true' &&
    getConfigValue(RuntimeConfigKey.MULTICLOUD_ENABLED) === 'true';

  const enablePrimaryRf9 = getConfigValue(RuntimeConfigKey.ENABLE_PRIMARY_RF_9) === 'true';

  // Memoized so effects depending on it run only when the config changes.
  const devUserTags = useMemo(
    () =>
      getDevUserTags(
        getConfigValue(RuntimeConfigKey.IS_TAGS_ENFORCED),
        getConfigValue(RuntimeConfigKey.DEFAULT_DEV_TAGS)
      ),
    [runtimeConfigs]
  );

  return {
    runtimeConfigs,
    providerRuntimeConfigs,
    isRuntimeConfigLoading,
    isProviderRuntimeConfigLoading,
    osPatchingEnabled,
    useK8CustomResources,
    maxVolumeCount,
    canUseSpotInstance,
    ebsVolumeEnabled,
    enableAzOverridesK8s,
    enablePrimaryRf9,
    enableMultiProviderUi,
    devUserTags
  };
};
