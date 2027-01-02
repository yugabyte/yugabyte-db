import { FC } from 'react';
import { mui } from '@yugabyte-ui-library/core';
import ClusterIcon from '@app/redesign/assets/clusters.svg';

const { Box, styled } = mui;

export const StyledPane = styled(Box)(({ theme }) => ({
  display: 'flex',
  flexDirection: 'column',
  gap: theme.spacing(3),
  padding: theme.spacing(3),
  background: '#fff',
  border: `1px solid ${theme.palette.grey[200]}`,
  borderRadius: '8px'
}));

export const StyledContent = styled(Box)(({ theme }) => ({
  display: 'flex',
  flexDirection: 'column',
  color: theme.palette.grey[600],
  backgroundColor: theme.palette.common.white,
  borderRadius: '8px',
  padding: '24px',
  gap: '16px'
}));

export const StyledHeader = styled(Box)(({ theme }) => ({
  display: 'flex',
  flexDirection: 'row',
  justifyContent: 'space-between',
  alignItems: 'center',
  '& .header-title': {
    fontSize: '15px',
    fontWeight: 600,
    color: theme.palette.grey[900]
  }
}));

/** Instance card title; the multi-provider design puts the cluster icon before it. */
export const InstanceCardTitle: FC<{ title: string; showIcon?: boolean }> = ({
  title,
  showIcon = false
}) => (
  <Box className="header-title" sx={{ display: 'flex', alignItems: 'center', gap: '12px' }}>
    {showIcon && <ClusterIcon width={20} height={20} data-testid="instance-card-icon" />}
    {title}
  </Box>
);
