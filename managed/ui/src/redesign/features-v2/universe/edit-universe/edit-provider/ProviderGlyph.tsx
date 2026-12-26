import {
  cloneElement,
  FC,
  Fragment,
  isValidElement,
  ReactElement,
  ReactNode,
  SVGProps
} from 'react';
import { mui } from '@yugabyte-ui-library/core';
import { BASE_CLOUD_OPTIONS } from '../../create-universe/helpers/generalSettingsDefaults';

const { Box, styled } = mui;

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

const StyledProviderTag = styled(Box)({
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

/**
 * Bordered tag: provider logo, divider, then a label such as a cloud or region name. `trailing`
 * goes after the label, inside the tag.
 */
export const ProviderTag: FC<{
  code?: string;
  dataTestId?: string;
  trailing?: ReactNode;
  children: ReactNode;
}> = ({ code, dataTestId, trailing, children }) => (
  <StyledProviderTag data-testid={dataTestId}>
    <ProviderGlyph code={code} />
    <ProviderDivider />
    <span>{children}</span>
    {trailing}
  </StyledProviderTag>
);

/** "3 ( aws 2 + azure 1 )", or "aws 9" when the cluster uses one provider. */
export const ProviderBreakdown: FC<{
  total: number;
  counts: { code: string; count: number }[];
  dataTestId?: string;
}> = ({ total, counts, dataTestId }) => (
  <Box
    component="span"
    data-testid={dataTestId}
    sx={{ display: 'inline-flex', alignItems: 'center', gap: '4px' }}
  >
    {counts.length === 0 ? (
      total
    ) : counts.length === 1 ? (
      <>
        <ProviderGlyph code={counts[0].code} />
        {total}
      </>
    ) : (
      <>
        {total} (
        {counts.map(({ code, count }, index) => (
          <Fragment key={code}>
            {index > 0 && ' + '}
            <ProviderGlyph code={code} />
            {count}
          </Fragment>
        ))}
        )
      </>
    )}
  </Box>
);
