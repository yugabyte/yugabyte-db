import type { ReactNode } from 'react';
import { mui } from '@yugabyte-ui-library/core';
import TreeIcon from '@app/redesign/assets/tree-icon.svg';

const { Box, styled, Typography } = mui;

export const StyledSection = styled(Box)({
  display: 'flex',
  flexDirection: 'column',
  gap: '24px',
  width: '100%'
});

export const StyledSectionTitle = styled(Typography)(({ theme }) => ({
  lineHeight: '20px',
  fontSize: '15px',
  fontWeight: 600,
  fontStyle: 'normal',
  color: theme.palette.common.black
}));

/** "View more" link under a section; callers indent it with `sx` to line up with tree rows. */
export const ViewMoreLink = styled('a')(({ theme }) => ({
  color: theme.palette.primary[600],
  fontSize: '13px',
  fontWeight: 400,
  lineHeight: '16px',
  textDecoration: 'underline',
  textDecorationStyle: 'solid',
  textUnderlinePosition: 'from-font',
  cursor: 'pointer',
  alignSelf: 'flex-start'
}));

const StyledTreeTitle = styled(Typography)(({ theme }) => ({
  fontSize: '13px',
  fontWeight: 600,
  lineHeight: '16px',
  color: theme.palette.grey[600]
}));

/** Tree icon beside a column of content, with an optional cluster title on top. */
export const TreeRow = ({ title, children }: { title?: string; children: ReactNode }) => (
  <Box sx={{ display: 'flex', gap: '16px', alignItems: 'flex-start', width: '100%' }}>
    <TreeIcon style={{ width: 24, height: 24, flexShrink: 0 }} />
    <Box sx={{ display: 'flex', flexDirection: 'column', gap: '16px', minWidth: 0, flex: 1 }}>
      {title && <StyledTreeTitle>{title}</StyledTreeTitle>}
      {children}
    </Box>
  </Box>
);
