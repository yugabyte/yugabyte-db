import { cloneElement, FC, isValidElement, ReactElement, SVGProps } from 'react';
import { mui } from '@yugabyte-ui-library/core';
import { BASE_CLOUD_OPTIONS } from '../../create-universe/helpers/generalSettingsDefaults';

const { Box } = mui;

/** Natural size of the library's cloud card icons. */
const CARD_ICON_SIZE = 32;

/**
 * Plain cloud logo (the one on the provider cards) at `size` px. The library's card icons are
 * fixed 32x32 SVGs without a viewBox, so CSS sizing crops them; passing a viewBox scales them.
 */
export const ProviderGlyph: FC<{ code?: string; size?: number }> = ({ code, size = 16 }) => {
  const icon = BASE_CLOUD_OPTIONS.find((option) => option.value === code)?.icon;
  if (!isValidElement(icon)) return null;
  return (
    <Box
      component="span"
      data-testid={`provider-glyph-${code}`}
      sx={{ display: 'inline-flex', flexShrink: 0, width: size, height: size }}
    >
      {cloneElement(icon as ReactElement<SVGProps<SVGSVGElement>>, {
        width: size,
        height: size,
        viewBox: `0 0 ${CARD_ICON_SIZE} ${CARD_ICON_SIZE}`
      })}
    </Box>
  );
};

/** 8px vertical rule between a provider logo and its label. */
export const ProviderDivider: FC = () => (
  <Box component="span" sx={{ width: '1px', height: '8px', flexShrink: 0, bgcolor: '#97A5B0' }} />
);
