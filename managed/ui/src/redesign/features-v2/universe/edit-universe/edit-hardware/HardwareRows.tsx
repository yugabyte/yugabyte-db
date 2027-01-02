import { FC, ReactNode } from 'react';
import { useTranslation } from 'react-i18next';
import { mui, YBButton, YBTag } from '@yugabyte-ui-library/core';
import { ClusterSpec, ClusterStorageSpec } from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import EditIcon from '@app/redesign/assets/edit2.svg';
import { RbacValidator } from '@app/redesign/features/rbac/common/RbacApiPermValidator';
import { ApiPermissionMap } from '@app/redesign/features/rbac/ApiAndUserPermMapping';
import { StyledInfoRow } from '../../create-universe/components/DefaultComponents';
import { LinuxVersion } from '../components';
import {
  useEditUniverseContext,
  useIsUniverseEditActionDisabled,
  withUniverseResource
} from '../EditUniverseUtils';
import { K8OperatorEditBlockedTooltip } from '../K8OperatorEditBlockedTooltip';

type SxProps = mui.SxProps<mui.Theme>;

export const InfoField: FC<{ label: string; children: ReactNode; sameline?: boolean }> = ({
  label,
  children,
  sameline = false
}) => (
  <div>
    <span className="header">{label}</span>
    <span className={sameline ? 'value sameline' : 'value'}>{children}</span>
  </div>
);

export const EditHardwareButton: FC<{ onClick: () => void }> = ({ onClick }) => {
  const { t } = useTranslation('translation', { keyPrefix: 'common' });
  const { universeData } = useEditUniverseContext();
  const isEditActionDisabled = useIsUniverseEditActionDisabled();
  return (
    <RbacValidator
      accessRequiredOn={withUniverseResource(
        ApiPermissionMap.EDIT_V2_UNIVERSE_PLACEMENT,
        universeData?.info?.universe_uuid
      )}
      isControl
    >
      <K8OperatorEditBlockedTooltip>
        <YBButton
          dataTestId="edit-placement-edit-button"
          variant="ghost"
          startIcon={<EditIcon />}
          onClick={onClick}
          disabled={isEditActionDisabled}
        >
          {t('edit')}
        </YBButton>
      </K8OperatorEditBlockedTooltip>
    </RbacValidator>
  );
};

interface CpuArchRowProps {
  arch?: string;
  sameAsPrimaryCluster?: boolean;
  cluster?: ClusterSpec;
  /** Shows this provider's Linux version instead of the cluster's. */
  providerUuid?: string;
}

export const CpuArchRow: FC<CpuArchRowProps> = ({
  arch,
  sameAsPrimaryCluster = false,
  cluster,
  providerUuid
}) => {
  const { t } = useTranslation('translation', { keyPrefix: 'editUniverse.hardware' });
  return (
    <StyledInfoRow sx={{ flexDirection: 'row', gap: '90px', alignItems: 'center' }}>
      <InfoField label={t('cpuArch', { keyPrefix: 'editUniverse.general' })} sameline>
        {arch ?? '-'}
        {sameAsPrimaryCluster && (
          <YBTag variant="dark" size="small" customSx={{ color: '#4E5F6D', background: '#E9EEF2' }}>
            {t('sameAsPrimaryCluster', { keyPrefix: 'editUniverse.general' })}
          </YBTag>
        )}
      </InfoField>
      <div>
        <LinuxVersion cluster={cluster} providerUuid={providerUuid} />
      </div>
    </StyledInfoRow>
  );
};

interface StorageRowProps {
  storageSpec?: ClusterStorageSpec;
  /** Translation key under editUniverse.hardware, e.g. ebsType or ssdType. */
  storageTypeLabel: string;
  showIops?: boolean;
  showThroughput?: boolean;
  isK8s?: boolean;
  sx?: SxProps;
}

export const StorageRow: FC<StorageRowProps> = ({
  storageSpec,
  storageTypeLabel,
  showIops = true,
  showThroughput = true,
  isK8s = false,
  sx
}) => {
  const { t } = useTranslation('translation', { keyPrefix: 'editUniverse.hardware' });
  return (
    <StyledInfoRow sx={sx}>
      <InfoField label={t(isK8s ? 'volumeAndPod' : 'volumeAndNode')}>
        {t('volumeAndNodeValue', {
          volumeSize: storageSpec?.volume_size,
          nodeCount: storageSpec?.num_volumes
        })}
      </InfoField>
      <InfoField label={t(storageTypeLabel)}>{storageSpec?.storage_type ?? '-'}</InfoField>
      {showIops && (
        <InfoField label={t(isK8s ? 'iopsPod' : 'iops')}>{storageSpec?.disk_iops ?? '-'}</InfoField>
      )}
      {showThroughput && (
        <InfoField label={t(isK8s ? 'throughputPod' : 'throughput')}>
          {storageSpec?.throughput
            ? t('throughtputValue', { throughput: storageSpec.throughput })
            : '-'}
        </InfoField>
      )}
    </StyledInfoRow>
  );
};
