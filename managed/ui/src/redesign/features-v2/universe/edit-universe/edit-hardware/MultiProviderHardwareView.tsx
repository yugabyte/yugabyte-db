import { FC, ReactNode } from 'react';
import { useTranslation } from 'react-i18next';
import { useToggle } from 'react-use';
import { mui } from '@yugabyte-ui-library/core';
import { ClusterSpec, ClusterSpecClusterType } from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import { CloudType } from '@app/redesign/helpers/dtos';
import { StyledInfoRow } from '../../create-universe/components/DefaultComponents';
import {
  countRegionsAzsAndNodes,
  getClusterByType,
  getDedicatedTserverMasterDisplayCounts,
  useEditUniverseContext
} from '../EditUniverseUtils';
import {
  getCloudLabel,
  getDedicatedCountByProvider,
  getNodeCountByProvider,
  getProviderNodeSpec,
  UniverseProvider
} from '../edit-provider/providerEditUtils';
import { ProviderBreakdown, ProviderGlyph } from '../edit-provider/ProviderGlyph';
import { useUniverseProviders } from '../edit-provider/useUniverseProviders';
import { InstanceCardTitle, StyledContent, StyledHeader, StyledPane } from './Component';
import { formatInstanceTypeLabel, useProviderInstanceTypes } from './instanceTypeLabel';
import { CpuArchRow, EditHardwareButton, InfoField, StorageRow } from './HardwareRows';
import { EditHardwareConfirmModal } from './EditHardwareConfirmModal';

const { Box, Divider, Typography, styled } = mui;

type ProcessType = 'tserver' | 'master';

const StyledProviderBox = styled(Box)(({ theme }) => ({
  display: 'flex',
  flexDirection: 'column',
  gap: '16px',
  padding: '24px',
  background: '#FBFCFD',
  border: `1px solid ${theme.palette.grey[200]}`,
  borderRadius: '8px'
}));

const StyledProviderTitle = styled(Box)(({ theme }) => ({
  display: 'flex',
  alignItems: 'center',
  gap: '16px',
  fontSize: '13px',
  lineHeight: '16px',
  fontWeight: 600,
  color: theme.palette.grey[900],
  marginBottom: '8px'
}));

const ProviderStorage: FC<{
  code?: string;
  providerUuid: string;
  cluster: ClusterSpec;
  process: ProcessType;
}> = ({ code, providerUuid, cluster, process }) => {
  const storage = getProviderNodeSpec(cluster, providerUuid, process).storage_spec;
  const isAws = code === CloudType.aws;
  // AWS always shows IOPS and throughput, as Figma and InstanceCard do, with "-" when the disk
  // type has none; other clouds show them only when set.
  const showIops = isAws || !!storage?.disk_iops;
  const showThroughput = isAws || !!storage?.throughput;
  const columns = 2 + Number(showIops) + Number(showThroughput);
  return (
    <StorageRow
      storageSpec={storage}
      storageTypeLabel={isAws ? 'ebsType' : code === CloudType.azu ? 'storage' : 'ssdType'}
      showIops={showIops}
      showThroughput={showThroughput}
      sx={{ display: 'grid', gridTemplateColumns: `repeat(${columns}, minmax(0, 1fr))` }}
    />
  );
};

interface ProviderHardwareProps {
  cluster: ClusterSpec;
  provider: UniverseProvider;
  process: ProcessType;
  arch?: string;
  sameAsPrimaryCluster?: boolean;
}

/** One provider's hardware inside an instance card. Masters have no CPU or Linux row. */
const ProviderHardware: FC<ProviderHardwareProps> = ({
  cluster,
  provider,
  process,
  arch,
  sameAsPrimaryCluster = false
}) => {
  const { t } = useTranslation('translation', { keyPrefix: 'editUniverse.hardware' });
  const instanceTypes = useProviderInstanceTypes(provider.uuid);
  const { instance_type } = getProviderNodeSpec(cluster, provider.uuid, process);
  return (
    <StyledProviderBox
      data-testid={`hardware-provider-${cluster.cluster_type}-${process}-${provider.code}`}
    >
      <StyledProviderTitle>
        <ProviderGlyph code={provider.code} size={20} />
        {getCloudLabel(provider.code)}
      </StyledProviderTitle>
      {process === 'tserver' && (
        <>
          <CpuArchRow
            arch={arch}
            sameAsPrimaryCluster={sameAsPrimaryCluster}
            cluster={cluster}
            providerUuid={provider.uuid}
          />
          <Divider />
        </>
      )}
      <StyledInfoRow>
        <InfoField label={t('instanceType')} sameline>
          {formatInstanceTypeLabel(instanceTypes, instance_type)}
        </InfoField>
      </StyledInfoRow>
      <ProviderStorage
        code={provider.code}
        providerUuid={provider.uuid}
        cluster={cluster}
        process={process}
      />
    </StyledProviderBox>
  );
};

interface ProviderInstanceCardProps {
  title: string;
  cluster: ClusterSpec;
  providers: UniverseProvider[];
  process: ProcessType;
  arch?: string;
  sameAsPrimaryCluster?: boolean;
  onEditClicked: () => void;
}

/**
 * Instance card with one box per provider that holds nodes. Edit shows only when the cluster has
 * no provider_specs: the Edit Hardware modal reads and writes only the cluster-wide node_spec.
 */
const ProviderInstanceCard: FC<ProviderInstanceCardProps> = ({
  title,
  cluster,
  providers,
  onEditClicked,
  ...rest
}) => (
  <StyledContent data-testid={`hardware-card-${cluster.cluster_type}-${rest.process}`}>
    <StyledHeader>
      <InstanceCardTitle title={title} showIcon />
      {!cluster.provider_specs?.length && <EditHardwareButton onClick={onEditClicked} />}
    </StyledHeader>
    {providers
      .filter((provider) => provider.inUse)
      .map((provider) => (
        <ProviderHardware key={provider.uuid} cluster={cluster} provider={provider} {...rest} />
      ))}
  </StyledContent>
);

const Total: FC<{ label: string; children: ReactNode; dataTestId: string }> = ({
  label,
  children,
  dataTestId
}) => (
  <Box
    data-testid={dataTestId}
    sx={{ display: 'flex', flexDirection: 'row', gap: 2, alignItems: 'center' }}
  >
    <Typography variant="button" color="textSecondary">
      {label}
    </Typography>
    <Typography variant="body2" component="div" color="#0B1117">
      {children}
    </Typography>
  </Box>
);

/** Hardware tab for a universe whose clusters span more than one provider. */
export const MultiProviderHardwareView: FC<{ dedicated: boolean }> = ({ dedicated }) => {
  const { t } = useTranslation('translation', { keyPrefix: 'editUniverse.hardware' });
  const { universeData } = useEditUniverseContext();
  const primaryCluster = getClusterByType(universeData!, ClusterSpecClusterType.PRIMARY)!;
  const readReplicaCluster = getClusterByType(universeData!, ClusterSpecClusterType.ASYNC);
  const primaryProviders = useUniverseProviders(primaryCluster);
  const readReplicaProviders = useUniverseProviders(readReplicaCluster, !!readReplicaCluster);
  const arch = universeData?.info?.arch;
  const [isClusterEditOpen, setClusterEditOpen] = useToggle(false);
  const [isTServerEditOpen, setTServerEditOpen] = useToggle(false);
  const [isMasterEditOpen, setMasterEditOpen] = useToggle(false);
  const [isReadReplicaEditOpen, setReadReplicaEditOpen] = useToggle(false);

  const nodeTotal = (cluster: ClusterSpec) => (
    <ProviderBreakdown
      total={countRegionsAzsAndNodes(cluster.placement_spec!).totalNodes}
      counts={getNodeCountByProvider(cluster.placement_spec)}
    />
  );
  const dedicatedTotals = getDedicatedTserverMasterDisplayCounts(
    universeData!,
    primaryCluster,
    primaryCluster.placement_spec!
  );
  const dedicatedTotal = (type: ProcessType) => (
    <ProviderBreakdown
      total={dedicatedTotals[type]}
      counts={getDedicatedCountByProvider(
        universeData!,
        primaryCluster,
        primaryCluster.placement_spec,
        type
      )}
    />
  );

  return (
    <Box sx={{ display: 'flex', flexDirection: 'column', gap: 3 }}>
      <StyledPane>
        <Box sx={{ display: 'flex', flexDirection: 'row', flexWrap: 'wrap', gap: '64px' }}>
          {dedicated ? (
            <>
              <Total label={t('totalTServerNodes')} dataTestId="hardware-total-tserver">
                {dedicatedTotal('tserver')}
              </Total>
              <Total label={t('totalMasterServerNodes')} dataTestId="hardware-total-master">
                {dedicatedTotal('master')}
              </Total>
            </>
          ) : (
            <Total
              label={t(readReplicaCluster ? 'totalPrimaryClusterNodes' : 'totalClusterNodes')}
              dataTestId="hardware-total-primary"
            >
              {nodeTotal(primaryCluster)}
            </Total>
          )}
          {readReplicaCluster && (
            <Total label={t('totalReadReplicaNodes')} dataTestId="hardware-total-read-replica">
              {nodeTotal(readReplicaCluster)}
            </Total>
          )}
        </Box>
      </StyledPane>
      {dedicated ? (
        <>
          <ProviderInstanceCard
            title={t('tServerInstance')}
            cluster={primaryCluster}
            providers={primaryProviders}
            process="tserver"
            arch={arch}
            onEditClicked={() => setTServerEditOpen(true)}
          />
          <ProviderInstanceCard
            title={t('masterServerInstance')}
            cluster={primaryCluster}
            providers={primaryProviders}
            process="master"
            onEditClicked={() => setMasterEditOpen(true)}
          />
        </>
      ) : (
        <ProviderInstanceCard
          title={t(readReplicaCluster ? 'primaryClusterInstance' : 'clusterInstance')}
          cluster={primaryCluster}
          providers={primaryProviders}
          process="tserver"
          arch={arch}
          onEditClicked={() => setClusterEditOpen(true)}
        />
      )}
      {readReplicaCluster && (
        <ProviderInstanceCard
          title={t('rrInstance', { keyPrefix: 'readReplica.addRR' })}
          cluster={readReplicaCluster}
          providers={readReplicaProviders}
          process="tserver"
          arch={arch}
          sameAsPrimaryCluster
          onEditClicked={() => setReadReplicaEditOpen(true)}
        />
      )}
      {dedicated ? (
        <>
          <EditHardwareConfirmModal
            visible={isTServerEditOpen}
            mode="tserver"
            onSubmit={() => setTServerEditOpen(false)}
            onHide={() => setTServerEditOpen(false)}
          />
          <EditHardwareConfirmModal
            visible={isMasterEditOpen}
            mode="master"
            onSubmit={() => setMasterEditOpen(false)}
            onHide={() => setMasterEditOpen(false)}
          />
        </>
      ) : (
        <EditHardwareConfirmModal
          visible={isClusterEditOpen}
          mode="cluster"
          onSubmit={() => setClusterEditOpen(false)}
          onHide={() => setClusterEditOpen(false)}
        />
      )}
      {readReplicaCluster && (
        <EditHardwareConfirmModal
          visible={isReadReplicaEditOpen}
          mode="readReplica"
          clusterType={ClusterSpecClusterType.ASYNC}
          onSubmit={() => setReadReplicaEditOpen(false)}
          onHide={() => setReadReplicaEditOpen(false)}
        />
      )}
    </Box>
  );
};
