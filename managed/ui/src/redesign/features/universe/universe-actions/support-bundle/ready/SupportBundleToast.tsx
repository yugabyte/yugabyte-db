import { ReactNode, useState } from 'react';
import { createPortal } from 'react-dom';
import { mui } from '@yugabyte-ui-library/core';

import CloseLargeIcon from '@app/redesign/assets/approved/close-large.svg';

const { styled, Box, Typography, IconButton } = mui;

const Card = styled(Box)(({ theme }) => ({
  display: 'flex',
  alignItems: 'flex-start',
  gap: theme.spacing(2),
  width: 487,
  padding: theme.spacing(2, 2, 2.5),
  border: `1px solid ${theme.palette.grey[300]}`,
  borderRadius: 12,
  background: theme.palette.common.white,
  boxShadow: '0px 3px 15px rgba(102, 102, 102, 0.15)',
  flexShrink: 0,
  pointerEvents: 'auto'
}));

const STACK_ID = 'support-bundle-toasts';

/**
 * Universe and platform log toasts come from unrelated parts of the page, so they share one
 * element that stacks them instead of each placing itself in the corner.
 */
const getToastStack = () => {
  const existing = document.getElementById(STACK_ID);
  if (existing) {
    return existing;
  }
  const stack = document.createElement('div');
  stack.id = STACK_ID;
  Object.assign(stack.style, {
    position: 'fixed',
    right: '0',
    bottom: '0',
    // Above the page's fixed bars (1030) and below every dialog's backdrop (1300 and up).
    zIndex: '1035',
    display: 'flex',
    flexDirection: 'column',
    gap: '16px',
    maxHeight: '100vh',
    overflowY: 'auto',
    padding: '24px',
    pointerEvents: 'none'
  });
  document.body.appendChild(stack);
  return stack;
};

const TONES = {
  success: { background: 'success.100', color: 'success.500' },
  progress: { background: 'primary.100', color: 'primary.600' },
  error: { background: 'error.100', color: 'error.500' }
} as const;

interface SupportBundleToastProps {
  open: boolean;
  tone: keyof typeof TONES;
  icon: ReactNode;
  title: string;
  body: string;
  actions: ReactNode;
  closeLabel: string;
  onClose: () => void;
  dataTestId: string;
}

/** Stays at the bottom right, stacked with any others, until the user acts on it or closes it. */
export const SupportBundleToast = ({
  open,
  tone,
  icon,
  title,
  body,
  actions,
  closeLabel,
  onClose,
  dataTestId
}: SupportBundleToastProps) => {
  const [stack] = useState(getToastStack);
  if (!open) {
    return null;
  }
  return createPortal(
    <Card data-testid={dataTestId} role={tone === 'error' ? 'alert' : 'status'}>
      <Box
        display="flex"
        alignItems="center"
        justifyContent="center"
        flexShrink={0}
        width={32}
        height={32}
        borderRadius="50%"
        bgcolor={TONES[tone].background}
        color={TONES[tone].color}
      >
        {icon}
      </Box>
      <Box flex={1} display="flex" flexDirection="column" gap={1.5}>
        <Box display="flex" flexDirection="column" gap={1} paddingY={1}>
          <Typography variant="h5" color="text.primary">
            {title}
          </Typography>
          <Typography variant="body2" color="grey.700" whiteSpace="pre-line">
            {body}
          </Typography>
        </Box>
        <Box display="flex" gap={1}>
          {actions}
        </Box>
      </Box>
      <IconButton aria-label={closeLabel} onClick={onClose} data-testid={`${dataTestId}-Close`}>
        <CloseLargeIcon />
      </IconButton>
    </Card>,
    stack
  );
};
