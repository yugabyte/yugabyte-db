import type { MouseEvent, ReactNode } from 'react';
import { useTranslation } from 'react-i18next';
import { mui } from '@yugabyte-ui-library/core';
import { Star } from '@material-ui/icons';
import { ClusterSpec, Universe } from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import { ybFormatDate } from '@app/redesign/helpers/DateUtils';
import CopyIcon from '../../../../assets/copy_blue.svg';
import CheckIcon from '@app/redesign/assets/check-green.svg';
import TreeIcon from '@app/redesign/assets/tree-icon.svg';
import { getFlagFromRegion } from '../../create-universe/helpers/RegionToFlagUtils';
import { useYBToast } from '../../create-universe/helpers/ToastUtils';
import { getProviderIcon, getRegionLabel, getResilientType } from '../EditUniverseUtils';
import { LinuxVersion } from '../components';
import {
  getCloudLabel,
  getProviderInstanceType,
  UniverseProvider
} from '../edit-provider/providerEditUtils';
import { ProviderGlyph, ProviderTag } from '../edit-provider/ProviderGlyph';
import { StyledSection, StyledSectionTitle, TreeRow, ViewMoreLink } from './GeneralTabComponents';

const { Box, styled, Typography, Divider } = mui;

const GREY_600 = '#6D7C88';
const GREY_900 = '#0B1117';

const StyledCard = styled(Box)(({ theme }) => ({
  padding: '24px',
  borderRadius: '8px',
  border: `1px solid ${theme.palette.grey[200]}`,
  display: 'flex',
  flexDirection: 'column',
  gap: '24px',
  background: theme.palette.common.white
}));

// Equal thirds with no column gap, like the single-provider General card's columns.
const StyledGeneralGrid = styled(Box)({
  display: 'grid',
  gridTemplateColumns: 'repeat(3, minmax(0, 1fr))',
  rowGap: '40px'
});

const StyledLabel = styled(Typography)({
  fontSize: '11.5px',
  lineHeight: '16px',
  fontWeight: 500,
  textTransform: 'uppercase',
  color: GREY_600
});

const StyledValue = styled(Box)({
  display: 'flex',
  alignItems: 'center',
  gap: '8px',
  minHeight: '24px',
  fontSize: '13px',
  lineHeight: '16px',
  color: GREY_900
});

const StyledProviderLabel = styled(Box)({
  display: 'flex',
  alignItems: 'center',
  gap: '8px',
  fontSize: '11.5px',
  lineHeight: '16px',
  fontWeight: 600,
  color: GREY_600,
  whiteSpace: 'nowrap'
});

const Metadata = ({ label, children }: { label: string; children: ReactNode }) => (
  <Box sx={{ display: 'flex', flexDirection: 'column', gap: '4px', minWidth: 0 }}>
    <StyledLabel>{label}</StyledLabel>
    <StyledValue>{children}</StyledValue>
  </Box>
);

const ProviderLogos = ({ providers }: { providers: UniverseProvider[] }) => (
  <Box
    data-testid="general-tab-providers"
    sx={{ display: 'flex', alignItems: 'center', gap: '4px' }}
  >
    <Box
      sx={{ display: 'flex', alignItems: 'center', '& > *:not(:first-of-type)': { ml: '-6px' } }}
    >
      {providers.map((provider) => (
        <Box key={provider.uuid} component="span" sx={{ display: 'inline-flex' }}>
          {getProviderIcon(provider.code)}
        </Box>
      ))}
    </Box>
    {providers.map((provider) => getCloudLabel(provider.code)).join(', ')}
  </Box>
);

/** Region tags of a cluster, each tagged with the logo of the provider it belongs to. */
const ClusterRegionTags = ({ cluster }: { cluster: ClusterSpec }) => {
  const defaultRegions = new Set(
    (cluster.placement_spec?.cloud_list ?? []).map((cloud) => cloud.default_region)
  );
  return (
    <Box sx={{ display: 'flex', flexWrap: 'wrap', gap: '8px' }}>
      {(cluster.placement_spec?.cloud_list ?? []).flatMap((cloud) =>
        (cloud.region_list ?? []).map((region) => (
          <ProviderTag
            key={`${cloud.uuid}-${region.uuid}`}
            code={cloud.code}
            dataTestId={`general-tab-region-${cluster.cluster_type}-${region.code}`}
          >
            <Box component="span" sx={{ display: 'inline-flex', alignItems: 'center', gap: '4px' }}>
              {getFlagFromRegion(region.code)} {getRegionLabel(region)}
              {defaultRegions.has(region.uuid) && <Star style={{ width: 16, height: 16 }} />}
            </Box>
          </ProviderTag>
        ))
      )}
    </Box>
  );
};

interface HardwareRowProps {
  cluster: ClusterSpec;
  provider: UniverseProvider;
  arch?: string;
  instanceTypeWidth: string;
}

const HardwareMetadataRow = ({ cluster, provider, arch, instanceTypeWidth }: HardwareRowProps) => {
  const { t } = useTranslation('translation', { keyPrefix: 'editUniverse.general' });
  return (
    <Box
      data-testid={`general-tab-hardware-${cluster.cluster_type}-${provider.code}`}
      sx={{
        display: 'flex',
        alignItems: 'center',
        justifyContent: 'space-between',
        gap: '16px',
        flex: 1,
        minWidth: 0
      }}
    >
      <Box sx={{ width: '198px', flexShrink: 0 }}>
        <Metadata label={t('cpuArch')}>{arch ?? '-'}</Metadata>
      </Box>
      <LinuxVersion cluster={cluster} providerUuid={provider.uuid} />
      <Box sx={{ width: instanceTypeWidth, flexShrink: 0 }}>
        <Metadata label={t('instanceType')}>
          {getProviderInstanceType(cluster, provider.uuid) ?? '-'}
        </Metadata>
      </Box>
    </Box>
  );
};

export interface GeneralTabMultiProviderProps {
  universeData: Universe;
  primaryCluster: ClusterSpec;
  readReplicaCluster?: ClusterSpec;
  primaryProviders: UniverseProvider[];
  readReplicaProviders: UniverseProvider[];
  allProviders: UniverseProvider[];
  totalNodesLabel: string;
  encryptionInTransit: boolean;
  encryptionAtRest: boolean;
  isK8s: boolean;
  placementRoute: string;
  hardwareRoute: string;
  onNavigate: (route: string) => (event: MouseEvent<HTMLAnchorElement>) => void;
}

// A provider added through the edit flow has no nodes yet, so it has no hardware to show.
const providersWithNodes = (providers: UniverseProvider[]) =>
  providers.filter((provider) => provider.inUse);

/** General settings card for a universe that spans more than one provider. */
export const GeneralTabMultiProvider = ({
  universeData,
  primaryCluster,
  readReplicaCluster,
  primaryProviders,
  readReplicaProviders,
  allProviders,
  totalNodesLabel,
  encryptionInTransit,
  encryptionAtRest,
  isK8s,
  placementRoute,
  hardwareRoute,
  onNavigate
}: GeneralTabMultiProviderProps) => {
  const { t } = useTranslation('translation', { keyPrefix: 'editUniverse.general' });
  const toast = useYBToast();
  const universeUuid = universeData.info?.universe_uuid ?? '';
  const arch = universeData.info?.arch;

  const encryptionText =
    [encryptionInTransit && t('inTransit'), encryptionAtRest && t('atRest')]
      .filter(Boolean)
      .join(' / ') || '-';

  const clusters = [
    { cluster: primaryCluster, title: t('primaryCluster'), providers: primaryProviders },
    ...(readReplicaCluster
      ? [{ cluster: readReplicaCluster, title: t('readReplica'), providers: readReplicaProviders }]
      : [])
  ];

  return (
    <StyledCard data-testid="general-tab-multi-provider">
      <StyledSection>
        <StyledSectionTitle>{t('title')}</StyledSectionTitle>
        <StyledGeneralGrid>
          <Metadata label={t('universeName')}>{universeData.spec?.name}</Metadata>
          <Metadata label={t('universeId')}>
            <Typography
              noWrap
              sx={{
                fontSize: '13px',
                lineHeight: '16px',
                fontWeight: 400,
                color: GREY_900,
                maxWidth: '190px'
              }}
            >
              {universeUuid}
            </Typography>
            <CopyIcon
              width={24}
              height={24}
              style={{ cursor: 'pointer', flexShrink: 0 }}
              onClick={() => {
                navigator.clipboard.writeText(universeUuid);
                toast.success('Copied');
              }}
            />
          </Metadata>
          <div />
          <Metadata label={t('infrastructureProviders')}>
            <ProviderLogos providers={allProviders} />
          </Metadata>
          <Metadata label={t('resilience')}>
            {getResilientType(primaryCluster.placement_spec!, primaryCluster.replication_factor, t)}
          </Metadata>
          <Metadata label={t(isK8s ? 'totalPods' : 'totalNodes')}>{totalNodesLabel}</Metadata>
          <Metadata label={t('databaseVersion')}>{universeData.spec?.yb_software_version}</Metadata>
          <Metadata label={t('encryption')}>
            {encryptionText}
            {(encryptionInTransit || encryptionAtRest) && <CheckIcon />}
          </Metadata>
          <Metadata label={t('dateCreated')}>
            {universeData.info?.creation_date ? ybFormatDate(universeData.info.creation_date) : '-'}
          </Metadata>
        </StyledGeneralGrid>
      </StyledSection>

      <Divider />

      <StyledSection>
        <StyledSectionTitle>{t('regionsAndPlacement')}</StyledSectionTitle>
        {readReplicaCluster ? (
          <Box sx={{ display: 'flex', flexDirection: 'column', gap: '40px' }}>
            {clusters.map(({ cluster, title }) => (
              <Box key={cluster.uuid} sx={{ display: 'flex', gap: '16px' }}>
                <TreeIcon style={{ width: 24, height: 24, flexShrink: 0 }} />
                <Box sx={{ display: 'flex', flexDirection: 'column', gap: '4px' }}>
                  <StyledLabel>{title}</StyledLabel>
                  <ClusterRegionTags cluster={cluster} />
                </Box>
              </Box>
            ))}
          </Box>
        ) : (
          <Box sx={{ display: 'flex', flexDirection: 'column', gap: '4px' }}>
            <StyledLabel>{t('regions')}</StyledLabel>
            <ClusterRegionTags cluster={primaryCluster} />
          </Box>
        )}
        <ViewMoreLink
          href={placementRoute}
          data-testid="general-tab-view-more-placement"
          onClick={onNavigate(placementRoute)}
          sx={readReplicaCluster ? { ml: '40px' } : undefined}
        >
          {t('viewMorePlacement')}
        </ViewMoreLink>
      </StyledSection>

      <Divider />

      <StyledSection>
        <StyledSectionTitle>{t('hardware')}</StyledSectionTitle>
        {readReplicaCluster ? (
          <Box sx={{ display: 'flex', flexDirection: 'column', gap: '40px' }}>
            {clusters.map(({ cluster, title, providers }) => (
              <TreeRow key={cluster.uuid} title={title}>
                <Box sx={{ display: 'flex', flexDirection: 'column', gap: '24px' }}>
                  {providersWithNodes(providers).map((provider) => (
                    <Box
                      key={provider.uuid}
                      sx={{ display: 'flex', alignItems: 'center', gap: '24px' }}
                    >
                      <StyledProviderLabel sx={{ width: '150px', flexShrink: 0 }}>
                        <ProviderGlyph code={provider.code} />
                        {t('providerInstance', { provider: getCloudLabel(provider.code) })}
                      </StyledProviderLabel>
                      <HardwareMetadataRow
                        cluster={cluster}
                        provider={provider}
                        arch={arch}
                        instanceTypeWidth="160px"
                      />
                    </Box>
                  ))}
                </Box>
              </TreeRow>
            ))}
          </Box>
        ) : (
          providersWithNodes(primaryProviders).map((provider) => (
            <TreeRow key={provider.uuid}>
              <StyledProviderLabel sx={{ fontSize: '13px' }}>
                <ProviderGlyph code={provider.code} />
                {t('providerInstance', { provider: getCloudLabel(provider.code) })}
              </StyledProviderLabel>
              <HardwareMetadataRow
                cluster={primaryCluster}
                provider={provider}
                arch={arch}
                instanceTypeWidth="221px"
              />
            </TreeRow>
          ))
        )}
        <ViewMoreLink
          href={hardwareRoute}
          data-testid="general-tab-view-more-hardware"
          onClick={onNavigate(hardwareRoute)}
          sx={{ ml: '40px' }}
        >
          {t('viewMoreHardware')}
        </ViewMoreLink>
      </StyledSection>
    </StyledCard>
  );
};
