import { FC } from 'react';
import { useTranslation } from 'react-i18next';
import {
  ClusterNodeSpec,
  ClusterSpec,
  ClusterSpecClusterType,
  ClusterStorageSpec
} from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import type { K8NodeSpec } from '@app/redesign/features/universe/universe-form/utils/dto';
import { CloudType } from '@app/redesign/helpers/dtos';
import { InstanceCardTitle, StyledContent, StyledHeader } from './Component';
import { useRuntimeConfigValues } from '../../create-universe/helpers/utils';
import { mui } from '@yugabyte-ui-library/core';
import { StyledInfoRow } from '../../create-universe/components/DefaultComponents';
import { getClusterByType, useEditUniverseContext } from '../EditUniverseUtils';
import { CpuArchRow, EditHardwareButton, StorageRow } from './HardwareRows';

interface InstanceCardProps {
  title: string;
  arch?: string;
  cluster?: ClusterSpec;
  sameAsPrimaryCluster?: boolean;
  nodeSpec?: ClusterNodeSpec;
  storageSpec?: ClusterStorageSpec;
  isK8s?: boolean;
  k8sResourceSpec?: K8NodeSpec | null;
  onEditClicked?: () => void;
}

const { Divider } = mui;

export const InstanceCard: FC<InstanceCardProps> = ({
  title,
  arch,
  cluster,
  sameAsPrimaryCluster = false,
  nodeSpec,
  storageSpec,
  isK8s = false,
  k8sResourceSpec,
  onEditClicked
}) => {
  const { t } = useTranslation('translation', { keyPrefix: 'editUniverse.hardware' });
  const { universeData } = useEditUniverseContext();
  const { enableMultiProviderUi } = useRuntimeConfigValues();
  const primaryCluster = universeData
    ? getClusterByType(universeData, ClusterSpecClusterType.PRIMARY)
    : undefined;
  const providerCode =
    cluster?.placement_spec?.cloud_list?.[0]?.code ??
    primaryCluster?.placement_spec?.cloud_list?.[0]?.code;
  const isAws = providerCode === CloudType.aws;
  return (
    <StyledContent>
      <StyledHeader>
        <InstanceCardTitle title={title} showIcon={enableMultiProviderUi} />
        <EditHardwareButton onClick={() => onEditClicked?.()} />
      </StyledHeader>
      {arch && (
        <>
          <CpuArchRow arch={arch} sameAsPrimaryCluster={sameAsPrimaryCluster} cluster={cluster} />
          <Divider />
        </>
      )}

      {isK8s && k8sResourceSpec ? (
        <>
          <StyledInfoRow sx={{ flexDirection: 'row', justifyContent: 'space-between' }}>
            <div>
              <span className="header">{t('cpuCores')}</span>
              <span className="value">{k8sResourceSpec.cpuCoreCount ?? '-'}</span>
            </div>
            <div>
              <span className="header">{t('memory')}</span>
              <span className="value">
                {k8sResourceSpec.memoryGib
                  ? t('memoryValue', { memory: k8sResourceSpec.memoryGib })
                  : '-'}
              </span>
            </div>
            <div>
              <span className="header">{t('storageClass')}</span>
              <span className="value">{storageSpec?.storage_class ?? '-'}</span>
            </div>
          </StyledInfoRow>
          <StyledInfoRow sx={{ flexDirection: 'row', justifyContent: 'space-between' }}>
            <div>
              <span className="header">{t('volumeSize')}</span>
              <span className="value">
                {storageSpec?.volume_size
                  ? t('volumeSizeValue', { volumeSize: storageSpec.volume_size })
                  : '-'}
              </span>
            </div>
            <div>
              <span className="header">{t('numVolumes')}</span>
              <span className="value">{storageSpec?.num_volumes ?? '-'}</span>
            </div>
          </StyledInfoRow>
        </>
      ) : (
        <>
          <StyledInfoRow>
            <div>
              <span className="header">{t('instanceType')}</span>
              <span className="value">{nodeSpec?.instance_type ?? '-'}</span>
            </div>
          </StyledInfoRow>
          <StorageRow
            storageSpec={storageSpec}
            storageTypeLabel={isAws ? 'ebsType' : 'ssdType'}
            isK8s={isK8s}
            sx={{ flexDirection: 'row', justifyContent: 'space-between' }}
          />
        </>
      )}
    </StyledContent>
  );
};
