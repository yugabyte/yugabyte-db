import { forwardRef, useContext, useEffect, useImperativeHandle, useMemo } from 'react';
import { useForm, FormProvider } from 'react-hook-form';
import { yupResolver } from '@hookform/resolvers/yup';
import { useQuery } from 'react-query';
import { useTranslation } from 'react-i18next';
import { mui, YBCheckboxField } from '@yugabyte-ui-library/core';
import { RRBreadCrumbs } from '../../ReadReplicaBreadCrumbs';
import {
  StepsRef,
  AddRRContext,
  AddRRContextMethods,
  AddReadReplicaSteps
} from '../../AddReadReplicaContext';
import { InstanceSettingProps } from '@app/redesign/features-v2/universe/create-universe/steps/hardware-settings/dtos';
import {
  StyledPanel,
  StyledHeader,
  StyledContent
} from '@app/redesign/features-v2/universe/create-universe/components/DefaultComponents';
import { TotalNodesBadge } from '@app/redesign/features-v2/universe/create-universe/components/TotalNodesBadge';
import { InstanceBox } from '@app/redesign/features-v2/universe/create-universe/steps';
import {
  InstanceTypeField,
  VolumeInfoField,
  K8NodeSpecField,
  K8VolumeInfoField,
  EBSVolumeField,
  EBSKmsConfigField,
  LinuxVersionField
} from '@app/redesign/features-v2/universe/create-universe/fields';
import { ENABLE_EBS_CONFIG_FIELD } from '@app/redesign/features-v2/universe/create-universe/fields/FieldNames';
import { RRInstanceSettingsValidationSchema } from './ValidationSchema';
import { useRuntimeConfigValues } from '@app/redesign/features-v2/universe/create-universe/helpers/utils';
import {
  getClusterByType,
  getClusterProviderUuids
} from '@app/redesign/features-v2/universe/edit-universe/EditUniverseUtils';
import { getClusterPlacementClouds } from '@app/redesign/utils/universeUtils';
import { useRRProviderRegions } from '../../useRRProviderRegions';
import {
  getPlacedProviderUuids,
  getProvidersAddedByEdit,
  usesPerProviderInstances
} from '../../rrInstanceByProvider';
import { useSubmitReadReplica } from '../../useSubmitReadReplica';
import { RRMultiProviderInstanceSettings } from './RRMultiProviderInstanceSettings';
import { ClusterSpecClusterType } from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import { CloudType } from '@app/redesign/features/universe/universe-form/utils/dto';
import { ProviderType } from '@app/redesign/features-v2/universe/create-universe/steps/general-settings/dtos';
import { Region } from '@app/redesign/features/universe/universe-form/utils/dto';
import { buildRRInstanceSettingsFromCluster } from '../../../readReplicaUtils';
import { sumReadReplicaNodeCounts } from '../../addReadReplicaClusterPayload';
import { api, QUERY_KEY } from '@app/redesign/features/universe/universe-form/utils/api';
import { isImgBundleSupportedByProvider } from '@app/components/configRedesign/providerRedesign/components/linuxVersionCatalog/LinuxVersionUtils';

const { Box, styled, CircularProgress } = mui;

const StyledPanelWrapper = styled('div')(({ theme }) => ({
  display: 'flex',
  width: '734px',
  flexDirection: 'column',
  backgroundColor: '#FBFCFD',
  border: `1px solid ${theme.palette.grey[300]}`,
  borderRadius: '8px',
  padding: '24px'
}));

export const SAME_AS_PRIMARY_INST_FIELD = 'inheritPrimaryInstance';

export type RRInstanceSettingsProps = Partial<InstanceSettingProps> & {
  inheritPrimaryInstance: boolean;
};

/**
 * Picks the per-provider step when usesPerProviderInstances says so (multi-provider UI on, and
 * the primary uses provider_specs, the read replica spans providers, or it uses a provider the
 * primary has no nodes on), or when an edit adds clouds; otherwise the single form below.
 * Switching to the single form drops per-provider settings so the request doesn't send stale
 * provider_specs.
 */
export const RRInstanceSettings = forwardRef<StepsRef>((_, forwardRef) => {
  const [rrContext, { saveInstanceByProvider }] = useContext(
    AddRRContext
  ) as unknown as AddRRContextMethods;
  const { universeData, regionsAndAZ, instanceByProvider, isEditPlacementOnly } = rrContext;
  const { providers, regions, isLoading, enableMultiProviderUi } =
    useRRProviderRegions(universeData);
  const { submit } = useSubmitReadReplica();
  const primaryCluster = universeData
    ? getClusterByType(universeData, ClusterSpecClusterType.PRIMARY)
    : undefined;
  const existingReadReplica = universeData
    ? getClusterByType(universeData, ClusterSpecClusterType.ASYNC)
    : undefined;
  const placedProviderUuids = useMemo(
    () => getPlacedProviderUuids(regionsAndAZ, regions),
    [regionsAndAZ, regions]
  );
  // Editing reaches this step only when the placement adds clouds; only those need hardware.
  const addedByEdit = useMemo(
    () =>
      isEditPlacementOnly ? getProvidersAddedByEdit(placedProviderUuids, existingReadReplica) : [],
    [isEditPlacementOnly, placedProviderUuids, existingReadReplica]
  );
  const perProvider =
    !isLoading &&
    (addedByEdit.length > 0 ||
      usesPerProviderInstances(
        primaryCluster,
        placedProviderUuids,
        providers,
        enableMultiProviderUi
      ));

  useEffect(() => {
    if (!isLoading && !perProvider && instanceByProvider) {
      saveInstanceByProvider(undefined);
    }
  }, [isLoading, perProvider, instanceByProvider, saveInstanceByProvider]);

  if (isLoading) {
    return (
      <Box display="flex" alignItems="center" justifyContent="center" width="100%" py={4}>
        <CircularProgress />
      </Box>
    );
  }
  return perProvider ? (
    <RRMultiProviderInstanceSettings
      ref={forwardRef}
      placedProviderUuids={addedByEdit.length ? addedByEdit : placedProviderUuids}
      providers={providers}
      regions={regions}
      edit={
        addedByEdit.length && existingReadReplica
          ? {
              existingReadReplica,
              onApply: (instances) =>
                submit({ ...rrContext, instanceByProvider: instances }, regions)
            }
          : undefined
      }
    />
  ) : (
    <RRSingleProviderInstanceSettings ref={forwardRef} />
  );
});

RRInstanceSettings.displayName = 'RRInstanceSettings';

const RRSingleProviderInstanceSettings = forwardRef<StepsRef>((_, forwardRef) => {
  const [
    { instanceSettings, universeData, regionsAndAZ },
    { moveToNextPage, moveToPreviousPage, saveInstanceSettings, setActiveStep }
  ] = useContext(AddRRContext) as unknown as AddRRContextMethods;

  const primaryCluster = getClusterByType(universeData!, ClusterSpecClusterType.PRIMARY);
  const useDedicatedNodes = Boolean(primaryCluster?.node_spec?.dedicated_nodes);
  const totalNodes = regionsAndAZ ? sumReadReplicaNodeCounts(regionsAndAZ) : 0;
  const goToPlacementRegions = () => setActiveStep(AddReadReplicaSteps.REGIONS_AND_AZ);

  // Reached for a single-provider primary with its read replica on that provider, or with the
  // multi-provider UI off; either way it edits the primary's first provider.
  const providerUuid = getClusterProviderUuids(primaryCluster)[0] ?? '';
  const providerCode = (getClusterPlacementClouds(primaryCluster).find(
    (cloud) => cloud.uuid === providerUuid
  )?.code ?? '') as CloudType;

  const { data: providers, isLoading: isProvidersLoading } = useQuery(
    QUERY_KEY.getProvidersList,
    api.getProvidersList,
    {
      enabled: !!providerUuid
    }
  );

  const provider = useMemo((): ProviderType | undefined => {
    const matched = providers?.find((p) => p.uuid === providerUuid);
    if (!matched) {
      return {
        uuid: providerUuid,
        code: providerCode
      } as ProviderType;
    }
    return {
      ...matched,
      uuid: matched.uuid,
      code: matched.code as CloudType
    } as ProviderType;
  }, [providers, providerUuid, providerCode]);

  const {
    maxVolumeCount,
    isRuntimeConfigLoading,
    isProviderRuntimeConfigLoading,
    ebsVolumeEnabled,
    useK8CustomResources,
    osPatchingEnabled
  } = useRuntimeConfigValues(provider?.uuid);

  const { t } = useTranslation('translation', { keyPrefix: 'readReplica.addRR' });

  const methods = useForm<RRInstanceSettingsProps>({
    defaultValues: instanceSettings,
    mode: 'onSubmit',
    reValidateMode: 'onChange',
    context: { osPatchingEnabled },
    resolver: yupResolver(
      RRInstanceSettingsValidationSchema(t, useK8CustomResources, provider?.code, maxVolumeCount)
    )
  });

  const { control, watch, reset, getValues } = methods;

  const regionsForHardwareFields = useMemo((): Region[] | undefined => {
    const formRegions = regionsAndAZ?.regions;
    if (!formRegions?.length) return undefined;
    const uuids = [
      ...new Set(
        formRegions.map((r) => r.regionUuid).filter((uuid): uuid is string => Boolean(uuid))
      )
    ];
    if (!uuids.length) return undefined;
    return uuids.map((uuid) => ({ uuid }) as Region);
  }, [regionsAndAZ]);

  const isK8s = provider?.code === CloudType.kubernetes;
  const sameAsPrimary = watch(SAME_AS_PRIMARY_INST_FIELD);
  const ebsEnabled = watch(ENABLE_EBS_CONFIG_FIELD);

  const showOsPatchingFields =
    osPatchingEnabled &&
    !!provider &&
    !isProvidersLoading &&
    (isImgBundleSupportedByProvider(provider) || provider.code === CloudType.onprem);

  // Reset form to initial values from primary cluster when sameAsPrimary is true
  useEffect(() => {
    if (sameAsPrimary && primaryCluster && universeData) {
      const initialInstanceSettings: RRInstanceSettingsProps = buildRRInstanceSettingsFromCluster(
        primaryCluster,
        universeData!.info!.arch,
        true
      );
      const currentInstanceType = getValues('instanceType');
      // k8 custom resources may not have instance_type on primary
      const resolvedInstanceType =
        provider?.code === CloudType.kubernetes && !initialInstanceSettings.instanceType
          ? (currentInstanceType ?? null)
          : initialInstanceSettings.instanceType;
      reset({ ...initialInstanceSettings, instanceType: resolvedInstanceType });
    }
  }, [sameAsPrimary, primaryCluster, universeData, reset, getValues, provider?.code]);

  useImperativeHandle(
    forwardRef,
    () => ({
      onNext: () => {
        return methods.handleSubmit((data) => {
          moveToNextPage();
          saveInstanceSettings(data);
        })();
      },
      onPrev: () => {
        return methods.handleSubmit((data) => {
          moveToPreviousPage();
          saveInstanceSettings(data);
        })();
      }
    }),
    []
  );

  return (
    <FormProvider {...methods}>
      <Box sx={{ display: 'flex', flexDirection: 'column', gap: '24px' }}>
        <RRBreadCrumbs groupTitle={t('hardware')} subTitle={t('instanceOptional')} />
        <StyledPanel>
          <Box>
            <StyledHeader>{t('rrInstance')}</StyledHeader>
            <Box sx={{ px: '24px', pb: '16px' }}>
              <TotalNodesBadge
                label={
                  useDedicatedNodes
                    ? t(isK8s ? 'totalTServerPods' : 'totalTServerNodes')
                    : t(isK8s ? 'totalPods' : 'totalNodes')
                }
                count={totalNodes}
                onEdit={goToPlacementRegions}
                dataTestId="rr-instance-settings-total-nodes"
              />
            </Box>
          </Box>
          <StyledContent>
            <Box>
              <Box mb={2}>
                <YBCheckboxField
                  label={t('primaryRRInstanceSame')}
                  control={control}
                  name={SAME_AS_PRIMARY_INST_FIELD}
                  size="large"
                  dataTestId="keep-rr-primary-same-field"
                />
              </Box>
              <StyledPanelWrapper>
                {isRuntimeConfigLoading || isProviderRuntimeConfigLoading || isProvidersLoading ? (
                  <Box display="flex" alignItems="center" justifyContent="center" width="100%">
                    <CircularProgress />
                  </Box>
                ) : (
                  <InstanceBox>
                    {showOsPatchingFields && provider.code !== CloudType.onprem && (
                      <LinuxVersionField disabled={!!sameAsPrimary} provider={provider} />
                    )}
                    {provider &&
                      (isK8s && useK8CustomResources ? (
                        <>
                          <K8NodeSpecField
                            isMaster={false}
                            disabled={!!sameAsPrimary}
                            provider={provider}
                          />
                          <K8VolumeInfoField
                            isMaster={false}
                            maxVolumeCount={maxVolumeCount}
                            disableVolumeSize={false}
                            disabled={!!sameAsPrimary}
                            provider={provider}
                          />
                        </>
                      ) : (
                        <>
                          <InstanceTypeField
                            isMaster={false}
                            disabled={!!sameAsPrimary}
                            provider={provider}
                            regions={regionsForHardwareFields}
                          />
                          <VolumeInfoField
                            isMaster={false}
                            maxVolumeCount={maxVolumeCount}
                            disabled={!!sameAsPrimary}
                            provider={provider}
                            regions={regionsForHardwareFields}
                          />
                        </>
                      ))}
                    {ebsVolumeEnabled && provider?.code === CloudType.aws && (
                      <EBSVolumeField disabled={!!sameAsPrimary} />
                    )}
                    {ebsVolumeEnabled && provider?.code === CloudType.aws && ebsEnabled && (
                      <EBSKmsConfigField disabled={!!sameAsPrimary} />
                    )}
                  </InstanceBox>
                )}
              </StyledPanelWrapper>
            </Box>
          </StyledContent>
        </StyledPanel>
      </Box>
    </FormProvider>
  );
});

RRSingleProviderInstanceSettings.displayName = 'RRSingleProviderInstanceSettings';
