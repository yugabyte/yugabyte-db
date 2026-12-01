import { FC } from 'react';
import { useTranslation } from 'react-i18next';
import { mui, YBButton } from '@yugabyte-ui-library/core';
import { Close } from '@material-ui/icons';
import { CloudIconBox } from '../../create-universe/helpers/CloudIconBox';
import { RbacValidator } from '@app/redesign/features/rbac/common/RbacApiPermValidator';
import { ApiPermissionMap } from '@app/redesign/features/rbac/ApiAndUserPermMapping';
import { useIsUniverseEditActionDisabled, withUniverseResource } from '../EditUniverseUtils';
import { K8OperatorEditBlockedTooltip } from '../K8OperatorEditBlockedTooltip';
import { getProviderCardName } from './infraProviderOptions';
import AddCircleIcon from '@app/redesign/assets/add-circle-blue.svg';

const { Box, Link, Typography } = mui;

export interface InfraProviderTagData {
  code: string;
  /** False when the provider is attached but has no regions yet. */
  inUse: boolean;
}

interface InfrastructureProviderBannerProps {
  universeUuid?: string;
  providers: InfraProviderTagData[];
  canAddProvider: boolean;
  /** Cloud codes of providers added in this session. Shows the notice until dismissed. */
  addedProviderCodes?: string[];
  onAddProviderClick: () => void;
  onAddRegionsClick: () => void;
  onDismissNotice: () => void;
}

const ProviderTag: FC<InfraProviderTagData> = ({ code, inUse }) => {
  const { t } = useTranslation('translation', { keyPrefix: 'editUniverse.placement' });
  return (
    <Box
      data-testid={`infra-provider-tag-${code}`}
      sx={{
        display: 'flex',
        alignItems: 'center',
        gap: '8px',
        height: '28px',
        px: '8px',
        boxSizing: 'border-box',
        bgcolor: 'common.white',
        border: '1px solid #E9EEF2',
        borderRadius: '6px'
      }}
    >
      <CloudIconBox code={code} size={16} />
      <Box sx={{ width: '1px', height: '8px', bgcolor: '#D7DEE4', flexShrink: 0 }} />
      <Typography sx={{ fontSize: '13px', fontWeight: 400, lineHeight: '16px', color: '#0B1117' }}>
        {getProviderCardName(code)}
      </Typography>
      {!inUse ? (
        <Box sx={{ bgcolor: '#E9EEF2', px: '6px', py: '2px', borderRadius: '4px' }}>
          <Typography sx={{ fontSize: '11.5px', lineHeight: '16px', color: '#4E5F6D' }}>
            {t('notInUse')}
          </Typography>
        </Box>
      ) : null}
    </Box>
  );
};

/** Banner above the cluster placement card listing the providers attached to the universe. */
export const InfrastructureProviderBanner: FC<InfrastructureProviderBannerProps> = ({
  universeUuid,
  providers,
  canAddProvider,
  addedProviderCodes,
  onAddProviderClick,
  onAddRegionsClick,
  onDismissNotice
}) => {
  const { t } = useTranslation('translation', { keyPrefix: 'editUniverse.placement' });
  const isEditActionDisabled = useIsUniverseEditActionDisabled();

  return (
    <Box
      data-testid="infra-provider-banner"
      sx={{
        display: 'flex',
        flexDirection: 'column',
        gap: '16px',
        width: '100%',
        boxSizing: 'border-box',
        px: '24px',
        py: '22px',
        bgcolor: 'common.white',
        border: '1px solid #E9EEF2',
        borderRadius: '8px'
      }}
    >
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
          <Typography
            sx={{
              fontSize: '11.5px',
              fontWeight: 500,
              lineHeight: 1.4,
              color: '#6D7C88',
              textTransform: 'uppercase',
              whiteSpace: 'nowrap'
            }}
          >
            {providers.length > 1 ? t('infrastructureProviders') : t('infrastructureProvider')}
          </Typography>
          <Box sx={{ display: 'flex', alignItems: 'center', gap: '8px', flexWrap: 'wrap' }}>
            {providers.map((provider) => (
              <ProviderTag key={provider.code} {...provider} />
            ))}
          </Box>
        </Box>
        {canAddProvider ? (
          <RbacValidator
            accessRequiredOn={withUniverseResource(
              ApiPermissionMap.EDIT_V2_UNIVERSE_CLUSTER,
              universeUuid
            )}
            isControl
          >
            <K8OperatorEditBlockedTooltip>
              <YBButton
                variant="ghost"
                dataTestId="add-new-provider-button"
                startIcon={<AddCircleIcon />}
                onClick={onAddProviderClick}
                disabled={isEditActionDisabled}
              >
                {t('addNewProvider')}
              </YBButton>
            </K8OperatorEditBlockedTooltip>
          </RbacValidator>
        ) : null}
      </Box>

      {addedProviderCodes?.length ? (
        <Box
          data-testid="infra-provider-added-notice"
          sx={{
            display: 'flex',
            alignItems: 'center',
            justifyContent: 'space-between',
            gap: '8px',
            width: '100%',
            boxSizing: 'border-box',
            px: '17px',
            py: '8px',
            bgcolor: '#F2F6FF',
            border: '1px solid #CBDBFF',
            borderRadius: '8px'
          }}
        >
          <Box sx={{ display: 'flex', alignItems: 'center', gap: '8px', minWidth: 0 }}>
            <Box
              sx={{
                display: 'flex',
                alignItems: 'center',
                p: '6px',
                bgcolor: 'common.white',
                border: '1px solid #E9EEF2',
                gap: '4px',
                borderRadius: '100px',
                flexShrink: 0
              }}
            >
              {addedProviderCodes.map((code) => (
                <CloudIconBox key={code} code={code} size={16} />
              ))}
            </Box>
            <Typography sx={{ fontSize: '13px', lineHeight: '16px', color: '#0B1117' }}>
              <strong>{t('newProviderAdded', { count: addedProviderCodes.length })}</strong>{' '}
              <Link
                component="button"
                type="button"
                onClick={onAddRegionsClick}
                sx={{ color: '#2B59C3', fontSize: '13px', verticalAlign: 'baseline' }}
              >
                {t('addRegions')}
              </Link>{' '}
              {t('addRegionsWithProvider', { count: addedProviderCodes.length })}{' '}
              <strong>{t('advancedPlacementOptions')}</strong>.
            </Typography>
          </Box>
          <Box
            component="button"
            type="button"
            aria-label={t('dismissNotice')}
            onClick={onDismissNotice}
            sx={{
              background: 'none',
              border: 0,
              p: 0,
              cursor: 'pointer',
              display: 'flex',
              color: '#4E5F6D',
              flexShrink: 0
            }}
          >
            <Close />
          </Box>
        </Box>
      ) : null}
    </Box>
  );
};
