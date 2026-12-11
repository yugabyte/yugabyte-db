import { FC } from 'react';
import { useTranslation } from 'react-i18next';
import { mui, YBAutoComplete, YBTooltip } from '@yugabyte-ui-library/core';
import { ProviderListItem } from '../../create-universe/helpers/generalSettingsDefaults';
import InfoIcon from '@app/redesign/assets/approved/info-new.svg';
import { ProviderGlyph } from './ProviderGlyph';

const { Box, Typography } = mui;

interface ProviderConfigSelectProps {
  code: string;
  label: string;
  options: ProviderListItem[];
  value: ProviderListItem | null;
  onChange: (provider: ProviderListItem | null) => void;
  loading?: boolean;
}

/** Controlled version of the create flow's ProviderConfigurationField for one cloud. */
export const ProviderConfigSelect: FC<ProviderConfigSelectProps> = ({
  code,
  label,
  options,
  value,
  onChange,
  loading
}) => {
  const { t } = useTranslation('translation', { keyPrefix: 'createUniverseV2.generalSettings' });
  return (
    <Box sx={{ display: 'flex', flexDirection: 'column', gap: '2px' }}>
      <Box sx={{ display: 'flex', alignItems: 'center', gap: '6px', py: '2px' }}>
        <ProviderGlyph code={code} />
        <Box sx={{ display: 'flex', alignItems: 'center', gap: '2px' }}>
          <Typography
            component="label"
            sx={{ fontSize: '13px', lineHeight: '16px', fontWeight: 500, color: '#6D7C88' }}
          >
            {label}
          </Typography>
          <YBTooltip title={t('providerTooltip')} placement="top-start">
            <span style={{ display: 'inline-flex' }}>
              <InfoIcon width={18} height={18} />
            </span>
          </YBTooltip>
        </Box>
      </Box>
      <YBAutoComplete
        loading={loading}
        value={(value as unknown as Record<string, string>) ?? null}
        options={options as unknown as Record<string, string>[]}
        getOptionLabel={(option: Record<string, string> | string) =>
          typeof option === 'string' ? option : option.name
        }
        isOptionEqualToValue={(option, selected) => option.uuid === selected.uuid}
        filterSelectedOptions={false}
        onChange={(_e, option) => onChange((option as unknown as ProviderListItem) ?? null)}
        ybInputProps={{ dataTestId: 'provider-config-select-input' }}
        dataTestId="provider-config-select"
        size="large"
      />
    </Box>
  );
};
