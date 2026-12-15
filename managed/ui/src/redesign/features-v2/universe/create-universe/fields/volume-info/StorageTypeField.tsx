import { FC } from 'react';
import { useQuery } from 'react-query';
import { useUpdateEffect } from 'react-use';
import { Trans, useTranslation } from 'react-i18next';
import { useFormContext } from 'react-hook-form';
import {
  YBInput,
  YBLabel,
  YBSelect,
  YBHelper,
  YBHelperVariants,
  mui
} from '@yugabyte-ui-library/core';
import { IsOsPatchingEnabled } from '@app/components/configRedesign/providerRedesign/components/linuxVersionCatalog/LinuxVersionUtils';
import {
  BaselineDiskLimitExceeded,
  getBaselineDiskLimitWarnings,
  getThroughputByStorageType,
  getStorageTypeOptions,
  getIopsByStorageType,
  useVolumeControls
} from '@app/redesign/features-v2/universe/create-universe/fields/volume-info/VolumeInfoFieldHelper';
import { QUERY_KEY, api } from '@app/redesign/features/universe/universe-form/utils/api';
import { StorageType, CloudType } from '@app/redesign/features/universe/universe-form/utils/dto';
import { isStorageTypeSelectableCloudType } from '@app/components/configRedesign/providerRedesign/utils';
import { isEphemeralOciStorageInstance } from '@app/redesign/features-v2/universe/create-universe/fields/instance-type/InstanceTypeFieldHelper';
import { InstanceSettingProps } from '@app/redesign/features-v2/universe/create-universe/steps/hardware-settings/dtos';
import { ProviderType } from '@app/redesign/features-v2/universe/create-universe/steps/general-settings/dtos';
import {
  CPU_ARCHITECTURE_FIELD,
  DEVICE_INFO_FIELD,
  INSTANCE_TYPE_FIELD,
  MASTER_DEVICE_INFO_FIELD,
  MASTER_INSTANCE_TYPE_FIELD,
  MASTER_TSERVER_SAME_FIELD
} from '@app/redesign/features-v2/universe/create-universe/fields/FieldNames';
import { parsePositiveIntegerInput } from '@app/redesign/features-v2/universe/create-universe/helpers/instanceNumericInput';

const menuProps = {
  anchorOrigin: {
    vertical: 'bottom',
    horizontal: 'left'
  },
  transformOrigin: {
    vertical: 'top',
    horizontal: 'left'
  }
} as any;

interface StorageTypeFieldProps {
  disabled: boolean;
  isEditMode?: boolean;
  provider?: ProviderType;
}

const { Box, MenuItem, Link, styled } = mui;

const StyledLink = styled(Link)(({ theme }) => ({
  color: theme.palette.warning[900],
  textDecorationColor: theme.palette.warning[900],
  '&:hover': {
    color: theme.palette.warning[900],
    textDecoration: 'underline'
  }
}));

export const StorageTypeField: FC<StorageTypeFieldProps> = ({
  disabled,
  isEditMode = false,
  provider
}) => {
  const { t } = useTranslation();

  //fetch run time configs
  const { data: providerRuntimeConfigs } = useQuery(QUERY_KEY.fetchProviderRunTimeConfigs, () =>
    api.fetchRunTimeConfigs(true, provider?.uuid)
  );

  // watchers
  const {
    watch,
    setValue,
    formState: { errors, isSubmitted }
  } = useFormContext<InstanceSettingProps>();
  const fieldValue = watch(DEVICE_INFO_FIELD);
  const masterFieldValue = watch(MASTER_DEVICE_INFO_FIELD);
  const instanceType = watch(INSTANCE_TYPE_FIELD);
  const masterInstanceType = watch(MASTER_INSTANCE_TYPE_FIELD);
  const sameAsTserver = watch(MASTER_TSERVER_SAME_FIELD);
  const cpuArch = watch(CPU_ARCHITECTURE_FIELD);
  const { disableStorageType } = useVolumeControls();
  const deviceFieldErrors = errors.deviceInfo as
    | {
        diskIops?: { message?: string };
        throughput?: { message?: string };
      }
    | undefined;

  const setDeviceInfos = (
    nextDevice: NonNullable<typeof fieldValue>,
    nextMaster: NonNullable<typeof masterFieldValue>
  ) => {
    setValue(DEVICE_INFO_FIELD, nextDevice, { shouldValidate: isSubmitted, shouldDirty: true });
    setValue(MASTER_DEVICE_INFO_FIELD, nextMaster, {
      shouldValidate: isSubmitted,
      shouldDirty: true
    });
  };

  //field actions
  const onStorageTypeChanged = (storageType: StorageType) => {
    if (!fieldValue || !masterFieldValue) return;
    const throughput = getThroughputByStorageType(storageType);
    const diskIops = getIopsByStorageType(storageType);
    setDeviceInfos(
      { ...fieldValue, throughput, diskIops, storageType },
      {
        ...masterFieldValue,
        throughput,
        diskIops,
        storageType
      }
    );
  };

  // Create universe only: instance-type change can leave Master/TServer storage
  // types diverged; force Persistent to keep the shared GCP control in sync.
  useUpdateEffect(() => {
    if (isEditMode) return;
    const storageType: StorageType = StorageType.Persistent;
    const throughput = getThroughputByStorageType(storageType);
    const diskIops = getIopsByStorageType(storageType);
    if (
      fieldValue?.storageType === StorageType.Persistent &&
      masterFieldValue?.storageType === StorageType.Scratch
    ) {
      setValue(MASTER_DEVICE_INFO_FIELD, {
        ...masterFieldValue,
        throughput,
        diskIops,
        storageType
      });
    }
    if (
      fieldValue?.storageType === StorageType.Scratch &&
      masterFieldValue?.storageType === StorageType.Persistent
    ) {
      setValue(DEVICE_INFO_FIELD, {
        ...masterFieldValue,
        throughput,
        diskIops,
        storageType
      });
    }
  }, [
    isEditMode,
    fieldValue?.storageType,
    masterFieldValue?.storageType,
    fieldValue?.throughput,
    masterFieldValue?.throughput
  ]);

  const convertToString = (str: string | number) => str?.toString() ?? '';

  const isOsPatchingEnabled = IsOsPatchingEnabled();

  //get instance details
  const { data: instanceTypes } = useQuery(
    [QUERY_KEY.getInstanceTypes, provider?.uuid, isOsPatchingEnabled ? cpuArch : null],
    () => api.getInstanceTypes(provider?.uuid, [], isOsPatchingEnabled ? cpuArch : null),
    { enabled: !!provider?.uuid }
  );

  const instance = instanceTypes?.find((item) => item.instanceTypeCode === instanceType);
  if (!instance) return null;
  const masterInstance = instanceTypes?.find(
    (item) => item.instanceTypeCode === masterInstanceType
  );

  // Storage type, IOPS and throughput are shared, but master and TServer nodes can use
  // different instance types and volume counts, so check each against its own baseline.
  const tserverLimitWarnings = getBaselineDiskLimitWarnings(instance, fieldValue ?? null);
  const masterLimitWarnings: ReturnType<typeof getBaselineDiskLimitWarnings> = masterInstance
    ? getBaselineDiskLimitWarnings(masterInstance, masterFieldValue ?? null)
    : {};

  const storageType = fieldValue?.storageType;

  const onDiskIopsChanged = (value: any) => {
    if (!fieldValue || !masterFieldValue) return;
    if (!fieldValue.storageType) return;
    const diskIops = parsePositiveIntegerInput(String(value));
    setDeviceInfos(
      { ...fieldValue, diskIops },
      {
        ...masterFieldValue,
        diskIops
      }
    );
  };

  const onThroughputChange = (value: any) => {
    if (!fieldValue || !masterFieldValue) return;
    if (!fieldValue.storageType) return;
    const throughput = parsePositiveIntegerInput(String(value));
    setDeviceInfos(
      { ...fieldValue, throughput },
      {
        ...masterFieldValue,
        throughput
      }
    );
  };

  const renderStorageType = () => {
    if (
      provider &&
      isStorageTypeSelectableCloudType(provider?.code) &&
      !isEphemeralOciStorageInstance(instance)
    ) {
      const isPremiumV2Storage = fieldValue?.storageType === StorageType.PremiumV2_LRS;
      const isHyperdisk =
        fieldValue?.storageType === StorageType.Hyperdisk_Balanced ||
        fieldValue?.storageType === StorageType.Hyperdisk_Extreme;

      return (
        <Box display="flex" flexDirection="column">
          <Box sx={{ width: 198 }}>
            <YBSelect
              label={
                provider?.code === CloudType.aws
                  ? t('createUniverseV2.instanceSettings.ebs')
                  : t('createUniverseV2.instanceSettings.ssd')
              }
              fullWidth
              disabled={disableStorageType || disabled}
              value={storageType}
              slotProps={{
                htmlInput: {
                  min: 1,
                  'data-testid': 'StorageTypeField-Common-StorageTypeSelect'
                }
              }}
              onChange={(event) =>
                onStorageTypeChanged(event?.target.value as unknown as StorageType)
              }
              dataTestId="StorageTypeField-Common-StorageTypeSelect"
              menuProps={menuProps}
            >
              {getStorageTypeOptions(provider?.code, providerRuntimeConfigs).map((item) => (
                <MenuItem key={item.value} value={item.value}>
                  {item.label}
                </MenuItem>
              ))}
            </YBSelect>
          </Box>
          {isHyperdisk && (
            <Box mt={1}>
              <YBHelper variant={YBHelperVariants.WARNING}>
                <Trans>
                  {t('createUniverseV2.instanceSettings.hyperdiskStorageHelper')}
                  <StyledLink
                    underline="always"
                    href="https://docs.yugabyte.com/stable/deploy/checklist/#disks"
                    target="_blank"
                  ></StyledLink>
                </Trans>
              </YBHelper>
            </Box>
          )}
          {isPremiumV2Storage && !isHyperdisk && (
            <Box mt={1}>
              <YBHelper variant={YBHelperVariants.WARNING}>
                {t('createUniverseV2.instanceSettings.premiumv2StorageHelper')}
              </YBHelper>
            </Box>
          )}
          {provider?.code === CloudType.gcp && fieldValue?.storageType === StorageType.Scratch && (
            <Box mt={1}>
              <YBHelper variant={YBHelperVariants.WARNING}>
                <Trans>
                  {t('createUniverseV2.instanceSettings.ephemeralStorageWarning')}
                  <StyledLink
                    underline="always"
                    href="https://docs.yugabyte.com/stable/deploy/checklist/#ephemeral-disks"
                    target="_blank"
                  ></StyledLink>
                </Trans>
              </YBHelper>
            </Box>
          )}
        </Box>
      );
    }

    return null;
  };

  const renderDiskIops = () => {
    if (
      fieldValue?.storageType &&
      ![
        StorageType.IO1,
        StorageType.IO2,
        StorageType.GP3,
        StorageType.UltraSSD_LRS,
        StorageType.PremiumV2_LRS,
        StorageType.Hyperdisk_Balanced,
        StorageType.Hyperdisk_Extreme
      ].includes(fieldValue?.storageType)
    )
      return null;

    return (
      <Box display="flex" sx={{ width: 198 }} mt={2}>
        <Box flex={1}>
          <YBInput
            label={t('createUniverseV2.instanceSettings.provisionedIopsPerNode')}
            type="number"
            fullWidth
            error={!!deviceFieldErrors?.diskIops}
            helperText={deviceFieldErrors?.diskIops?.message}
            slotProps={{
              htmlInput: { 'data-testid': `StorageTypeField-DiskIopsInput`, disabled }
            }}
            value={convertToString(fieldValue?.diskIops ?? '')}
            onChange={(event) => onDiskIopsChanged(event.target.value)}
            inputMode="numeric"
            disabled={disabled}
            dataTestId="StorageTypeField-DiskIopsInput"
          />
        </Box>
      </Box>
    );
  };

  const renderThroughput = () => {
    if (
      fieldValue?.storageType &&
      ![
        StorageType.GP3,
        StorageType.UltraSSD_LRS,
        StorageType.PremiumV2_LRS,
        StorageType.Hyperdisk_Balanced
      ].includes(fieldValue?.storageType)
    ) {
      return null;
    }

    return (
      <Box display="flex" flexDirection="column" mt={2}>
        <Box display="flex">
          <Box>
            <YBLabel error={!!deviceFieldErrors?.throughput}>
              {t('createUniverseV2.instanceSettings.provisionedThroughputPerNode')}
            </YBLabel>
          </Box>
        </Box>
        <Box display="flex" width="100%" alignItems="flex-start">
          <Box display="flex" sx={{ width: 198 }}>
            <YBInput
              type="number"
              fullWidth
              error={!!deviceFieldErrors?.throughput}
              helperText={deviceFieldErrors?.throughput?.message}
              slotProps={{
                htmlInput: { 'data-testid': `StorageTypeField-ThroughputInput`, disabled }
              }}
              value={convertToString(fieldValue?.throughput ?? '')}
              onChange={(event) => onThroughputChange(event.target.value)}
              inputMode="numeric"
              disabled={disabled}
              dataTestId="StorageTypeField-ThroughputInput"
            />
          </Box>
          <Box
            component="span"
            sx={(theme) => ({
              marginLeft: theme.spacing(2),
              height: 40,
              display: 'flex',
              alignItems: 'center',
              flexShrink: 0
            })}
          >
            {provider?.code === CloudType.aws
              ? t('createUniverseV2.instanceSettings.throughputUnitAws')
              : t('createUniverseV2.instanceSettings.throughputUnit')}
          </Box>
        </Box>
      </Box>
    );
  };

  const renderBaselineLimitWarnings = (metric: 'iops' | 'throughput', messageKey: string) => {
    const tserverExceeded = tserverLimitWarnings[metric];
    const masterExceeded = masterLimitWarnings[metric];
    const formatMessage = (exceeded: BaselineDiskLimitExceeded) =>
      t(messageKey, {
        requested: exceeded.requested,
        baseline: Math.floor(exceeded.baseline),
        unit:
          provider?.code === CloudType.aws
            ? t('createUniverseV2.instanceSettings.throughputUnitAws')
            : t('createUniverseV2.instanceSettings.throughputUnit')
      });
    const forServer = (server: string, exceeded: BaselineDiskLimitExceeded) =>
      t('createUniverseV2.instanceSettings.baselineExceededForServer', {
        server,
        message: formatMessage(exceeded)
      });

    const messages: string[] = [];
    // With master kept the same as TServer, both checks are identical: showing one warning.
    // Otherwise each server shows its own warning.
    const sharedExceeded = sameAsTserver ? (tserverExceeded ?? masterExceeded) : undefined;
    if (sharedExceeded) {
      messages.push(formatMessage(sharedExceeded));
    } else if (!sameAsTserver) {
      if (tserverExceeded) messages.push(forServer(t('universeForm.tserver'), tserverExceeded));
      if (masterExceeded) messages.push(forServer(t('universeForm.master'), masterExceeded));
    }
    return messages.map((message) => (
      <Box key={message} mt={1} sx={{ maxWidth: 480 }}>
        <YBHelper variant={YBHelperVariants.WARNING}>{message}</YBHelper>
      </Box>
    ));
  };

  return (
    <Box display="flex" width="100%" flexDirection="column">
      <Box>{renderStorageType()}</Box>
      {fieldValue?.storageType && (
        <Box>
          {renderDiskIops()}
          {renderBaselineLimitWarnings(
            'iops',
            'createUniverseV2.instanceSettings.baselineIopsExceeded'
          )}
          {renderThroughput()}
          {renderBaselineLimitWarnings(
            'throughput',
            'createUniverseV2.instanceSettings.baselineThroughputExceeded'
          )}
        </Box>
      )}
    </Box>
  );
};
