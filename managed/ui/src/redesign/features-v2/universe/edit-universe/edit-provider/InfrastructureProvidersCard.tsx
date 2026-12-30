import { FC } from 'react';
import { Trans, useTranslation } from 'react-i18next';
import { mui, YBButton } from '@yugabyte-ui-library/core';
import { RbacValidator } from '@app/redesign/features/rbac/common/RbacApiPermValidator';
import { ApiPermissionMap } from '@app/redesign/features/rbac/ApiAndUserPermMapping';
import AddCircleIcon from '@app/redesign/assets/add-circle-blue.svg';
import InfoIcon from '@app/redesign/assets/info.svg';
import CloseIcon from '@app/redesign/assets/close2.svg';
import {
  getProviderIcon,
  useEditUniverseContext,
  useIsUniverseEditActionDisabled,
  withUniverseResource
} from '../EditUniverseUtils';
import { K8OperatorEditBlockedTooltip } from '../K8OperatorEditBlockedTooltip';
import { MAX_PROVIDER_CONFIGURATIONS } from '../../create-universe/helpers/providerConfigurations';
import {
  canAddProviderTo,
  getCloudLabel,
  hasKubernetesProvider,
  UniverseProvider
} from './providerEditUtils';
import { ProviderDivider, ProviderGlyph } from './ProviderGlyph';

const { Box, Typography, Link, styled } = mui;

const StyledCard = styled(Box)({
  background: '#FFFFFF',
  border: '1px solid #E9EEF2',
  borderRadius: '8px',
  padding: '22px 24px',
  display: 'flex',
  flexDirection: 'column',
  gap: '16px',
  marginTop: '16px'
});

const StyledTitle = styled(Typography)({
  fontSize: '11.5px',
  fontWeight: 500,
  lineHeight: 1.4,
  textTransform: 'uppercase',
  color: '#6D7C88',
  whiteSpace: 'nowrap'
});

const StyledChip = styled(Box)({
  display: 'inline-flex',
  alignItems: 'center',
  gap: '8px',
  height: '28px',
  padding: '0 8px',
  boxSizing: 'border-box',
  background: '#FFFFFF',
  border: '1px solid #E9EEF2',
  borderRadius: '6px',
  fontSize: '13px',
  lineHeight: '16px',
  color: '#0B1117',
  whiteSpace: 'nowrap'
});

const StyledNotInUseTag = styled('span')({
  padding: '2px 6px',
  borderRadius: '4px',
  background: '#E9EEF2',
  fontSize: '11.5px',
  lineHeight: '16px',
  color: '#4E5F6D'
});

const StyledBanner = styled(Box)({
  display: 'flex',
  alignItems: 'center',
  justifyContent: 'space-between',
  gap: '8px',
  padding: '8px 17px',
  background: '#F2F6FF',
  border: '1px solid #CBDBFF',
  borderRadius: '8px',
  fontSize: '13px',
  lineHeight: '16px',
  color: '#0B1117'
});

interface InfrastructureProvidersCardProps {
  universeUuid?: string;
  providers: UniverseProvider[];
  onAddClick: () => void;
  onEditClick: (provider: UniverseProvider) => void;
  /** Cloud codes of just-added providers; shows the "New provider added" banner. */
  addedProviderCodes?: string[];
  onDismissAddedBanner: () => void;
  onAddRegionsClick: () => void;
}

export const InfrastructureProvidersCard: FC<InfrastructureProvidersCardProps> = ({
  universeUuid,
  providers,
  onAddClick,
  onEditClick,
  addedProviderCodes = [],
  onDismissAddedBanner,
  onAddRegionsClick
}) => {
  const { t } = useTranslation('translation', {
    keyPrefix: 'editUniverse.placement.infraProvider'
  });
  const isEditActionDisabled = useIsUniverseEditActionDisabled();
  const { isProviderRegionsStale } = useEditUniverseContext();
  const editPermission = withUniverseResource(
    ApiPermissionMap.EDIT_V2_UNIVERSE_CLUSTER,
    universeUuid
  );

  return (
    <StyledCard data-testid="infrastructure-providers-card">
      <Box
        sx={{
          display: 'flex',
          alignItems: 'center',
          justifyContent: 'space-between',
          gap: '16px',
          minHeight: '28px'
        }}
      >
        <Box sx={{ display: 'flex', alignItems: 'center', gap: '16px', flexWrap: 'wrap' }}>
          <StyledTitle>{t('title')}</StyledTitle>
          <Box sx={{ display: 'flex', alignItems: 'center', gap: '8px', flexWrap: 'wrap' }}>
            {providers.map((provider) => (
              <StyledChip key={provider.uuid} data-testid={`provider-chip-${provider.code}`}>
                <ProviderGlyph code={provider.code} />
                <ProviderDivider />
                <span>{getCloudLabel(provider.code)}</span>
                {!provider.inUse && (
                  <>
                    <StyledNotInUseTag>{t('notInUse')}</StyledNotInUseTag>
                    <ProviderDivider />
                    <RbacValidator accessRequiredOn={editPermission} isControl>
                      <K8OperatorEditBlockedTooltip>
                        <Link
                          component="button"
                          type="button"
                          data-testid={`edit-provider-${provider.code}`}
                          disabled={isEditActionDisabled}
                          onClick={() => onEditClick(provider)}
                          underline="always"
                          sx={{ fontSize: '13px', lineHeight: '16px', color: '#2B59C3' }}
                        >
                          {t('edit')}
                        </Link>
                      </K8OperatorEditBlockedTooltip>
                    </RbacValidator>
                  </>
                )}
              </StyledChip>
            ))}
          </Box>
        </Box>
        {canAddProviderTo(providers) ? (
          <RbacValidator accessRequiredOn={editPermission} isControl>
            <K8OperatorEditBlockedTooltip>
              <YBButton
                variant="ghost"
                dataTestId="add-new-provider-button"
                startIcon={<AddCircleIcon />}
                disabled={isEditActionDisabled}
                onClick={onAddClick}
              >
                {t('addNewProvider')}
              </YBButton>
            </K8OperatorEditBlockedTooltip>
          </RbacValidator>
        ) : hasKubernetesProvider(providers) ? null : (
          <Box
            data-testid="max-providers-reached"
            sx={{ display: 'flex', alignItems: 'center', gap: '6px', color: 'grey.700' }}
          >
            <InfoIcon width={16} height={16} />
            <Typography variant="body2">
              {t('maxReached', { max: MAX_PROVIDER_CONFIGURATIONS })}
            </Typography>
          </Box>
        )}
      </Box>
      {addedProviderCodes.length > 0 && (
        <StyledBanner data-testid="provider-added-banner">
          <Box sx={{ display: 'flex', alignItems: 'center', gap: '8px' }}>
            <Box component="span" sx={{ display: 'inline-flex', flexShrink: 0 }}>
              {addedProviderCodes.map((code, index) => (
                <Box
                  key={code}
                  component="span"
                  data-testid={`provider-added-logo-${code}`}
                  sx={{ display: 'inline-flex', ml: index === 0 ? 0 : '-4px' }}
                >
                  {getProviderIcon(code)}
                </Box>
              ))}
            </Box>
            <span>
              <Trans
                t={t}
                i18nKey={addedProviderCodes.length > 1 ? 'addedBannerMany' : 'addedBanner'}
                components={{
                  b: <strong style={{ fontWeight: 600 }} />,
                  a: (
                    <Link
                      component="button"
                      type="button"
                      underline="none"
                      data-testid="provider-added-add-regions"
                      // The new providers' regions are still loading; Edit Placement needs them.
                      disabled={isProviderRegionsStale}
                      onClick={onAddRegionsClick}
                      sx={{
                        fontSize: '13px',
                        lineHeight: '16px',
                        color: '#2B59C3',
                        verticalAlign: 'baseline'
                      }}
                    />
                  )
                }}
              />
            </span>
          </Box>
          <Box
            component="button"
            type="button"
            aria-label="close"
            data-testid="provider-added-banner-close"
            onClick={onDismissAddedBanner}
            sx={{
              display: 'inline-flex',
              p: 0,
              border: 0,
              background: 'none',
              cursor: 'pointer',
              flexShrink: 0
            }}
          >
            <CloseIcon width={24} height={24} />
          </Box>
        </StyledBanner>
      )}
    </StyledCard>
  );
};
