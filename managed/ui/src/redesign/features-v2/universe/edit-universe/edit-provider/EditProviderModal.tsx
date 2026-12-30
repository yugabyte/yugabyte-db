import { FC, useMemo, useState } from 'react';
import { useQuery } from 'react-query';
import { useTranslation } from 'react-i18next';
import { mui, yba, YBButton } from '@yugabyte-ui-library/core';
import DeleteIcon from '@app/redesign/assets/delete2.svg';
import {
  CREATE_UNIVERSE_PROVIDERS_QUERY_KEY,
  fetchCreateUniverseProviders,
  getReadyProviders,
  ProviderListItem
} from '../../create-universe/helpers/generalSettingsDefaults';
import { getCloudLabel, UniverseProvider } from './providerEditUtils';
import { ProviderConfigSelect } from './ProviderConfigSelect';

const { Box, Typography, styled } = mui;
const { YBModal } = yba;

// Figma "Edit {Cloud} Provider" frame is 500px wide; the library's sm modal is 608px.
const MODAL_WIDTH = 500;

const HelpText = styled(Typography)({
  fontSize: '11.5px',
  lineHeight: '16px',
  fontWeight: 400,
  color: '#4E5F6D'
});

const OrLine = styled(Box)({ flex: 1, height: 0, borderTop: '1px solid #E9EEF2' });

const OrTag = styled(Box)({
  padding: '4px 6px',
  background: '#FFFFFF',
  border: '1px solid #D7DEE4',
  borderRadius: '6px',
  fontSize: '11.5px',
  lineHeight: '16px',
  fontWeight: 400,
  color: '#0B1117'
});

interface EditProviderModalProps {
  provider: UniverseProvider | null;
  onClose: () => void;
  onSwitchConfig: (newProvider: ProviderListItem) => void;
  onRemove: () => void;
  isSubmitting?: boolean;
}

export const EditProviderModal: FC<EditProviderModalProps> = ({
  provider,
  onClose,
  onSwitchConfig,
  onRemove,
  isSubmitting
}) => {
  const { t } = useTranslation('translation', {
    keyPrefix: 'editUniverse.placement.infraProvider'
  });
  const [selectedConfig, setSelectedConfig] = useState<ProviderListItem | null>(null);

  const { data: providerList, isLoading } = useQuery(
    CREATE_UNIVERSE_PROVIDERS_QUERY_KEY,
    fetchCreateUniverseProviders,
    { enabled: !!provider }
  );

  const configOptions = useMemo(() => {
    if (!provider?.code) return [];
    const ready = getReadyProviders(providerList, provider.code);
    // The current config may not be READY (e.g. updating); still show it as the value.
    const current = providerList?.find((item) => item.uuid === provider.uuid);
    return current && !ready.some((item) => item.uuid === current.uuid)
      ? [current, ...ready]
      : ready;
  }, [providerList, provider?.code, provider?.uuid]);

  if (!provider?.code) return null;

  const current = configOptions.find((option) => option.uuid === provider.uuid) ?? null;
  const value = selectedConfig ?? current;
  const isChanged = !!selectedConfig && selectedConfig.uuid !== provider.uuid;
  const cloud = getCloudLabel(provider.code);

  const handleClose = () => {
    setSelectedConfig(null);
    onClose();
  };

  return (
    <YBModal
      open
      title={t('editModal.title', { cloud })}
      titleSeparator
      size="sm"
      overrideWidth={MODAL_WIDTH}
      overrideHeight="auto"
      onClose={handleClose}
      onSubmit={() => isChanged && onSwitchConfig(selectedConfig!)}
      submitLabel={t('save', { keyPrefix: 'common' })}
      cancelLabel={t('cancel', { keyPrefix: 'common' })}
      submitTestId="edit-provider-submit"
      cancelTestId="edit-provider-cancel"
      buttonProps={{
        primary: {
          dataTestId: 'edit-provider-submit',
          disabled: !isChanged || isSubmitting,
          loading: isSubmitting
        }
      }}
      dialogContentProps={{ sx: { padding: '20px !important' } }}
    >
      <Box
        data-testid="edit-provider-modal"
        sx={{ display: 'flex', flexDirection: 'column', alignItems: 'flex-start', gap: '24px' }}
      >
        <Box sx={{ display: 'flex', flexDirection: 'column', gap: '4px' }}>
          <Typography
            sx={{ fontSize: '13px', lineHeight: '16px', fontWeight: 500, color: '#000000' }}
          >
            {t('editModal.changeConfig')}
          </Typography>
          <HelpText>{t('editModal.changeConfigHelp', { cloud })}</HelpText>
        </Box>
        <Box sx={{ width: '100%' }}>
          <ProviderConfigSelect
            code={provider.code}
            label={t('editModal.configLabel', { cloud })}
            options={configOptions}
            value={value}
            onChange={setSelectedConfig}
            loading={isLoading}
          />
        </Box>
        <Box
          data-testid="edit-provider-or"
          sx={{ display: 'flex', alignItems: 'center', gap: '16px', width: '100%' }}
        >
          <OrLine />
          <OrTag>{t('editModal.or')}</OrTag>
          <OrLine />
        </Box>
        <YBButton
          variant="secondary"
          size="small"
          dataTestId="remove-provider-button"
          startIcon={<DeleteIcon width={24} height={24} />}
          disabled={isSubmitting}
          onClick={onRemove}
          sx={{
            height: 'auto',
            minHeight: 0,
            padding: '4px 12px 4px 8px',
            gap: '4px',
            border: '1px solid #2B59C3',
            borderRadius: '8px',
            color: '#2B59C3',
            fontSize: '13px',
            lineHeight: '16px',
            fontWeight: 600,
            '& .MuiButton-startIcon, & [class*="MuiButton-startIcon"]': { margin: 0 }
          }}
        >
          {t('editModal.removeProvider')}
        </YBButton>
      </Box>
    </YBModal>
  );
};
