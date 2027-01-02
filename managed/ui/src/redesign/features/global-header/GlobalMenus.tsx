import { MouseEvent, ReactNode, useState } from 'react';
import { browserHistory } from 'react-router';
import { useTranslation } from 'react-i18next';
import { mui } from '@yugabyte-ui-library/core';

import { isDisabled, isNotHidden } from '@app/utils/LayoutUtils';
import AdminIcon from '@app/redesign/assets/approved/admin.svg';
import ArrowIcon from '@app/redesign/assets/approved/arrow.svg';
import CubeIcon from '@app/redesign/assets/approved/cube.svg';
import DropdownArrowIcon from '@app/redesign/assets/approved/dropdown-arrow.svg';
import LayersIcon from '@app/redesign/assets/approved/multiple-objects-layers.svg';
import PlatformLogsIcon from '@app/redesign/assets/approved/platform-logs.svg';
import ProfileIcon from '@app/redesign/assets/approved/profile.svg';

import { openPlatformLogBundles } from '../platform-logs/platformLogBundlesStore';
import { AdminRoute } from './adminRoutes';

const { styled, Box, ButtonBase, Divider, Menu, MenuItem, Typography } = mui;

const MenuTrigger = styled(ButtonBase, {
  shouldForwardProp: (prop) => prop !== 'isOpen'
})<{ isOpen: boolean }>(({ theme, isOpen }) => ({
  display: 'flex',
  alignItems: 'center',
  gap: theme.spacing(1),
  height: 40,
  borderRadius: 8,
  color: theme.palette.grey[900],
  background: isOpen ? theme.palette.grey[50] : 'transparent',
  '&:hover, &.Mui-focusVisible': {
    background: theme.palette.grey[50]
  }
}));

const StyledMenu = styled(Menu)(({ theme }) => ({
  '& .MuiPaper-root': {
    border: `1px solid ${theme.palette.grey[200]}`,
    borderRadius: 8,
    boxShadow: '0px 1px 4px 0px rgba(153, 153, 153, 0.5)'
  },
  '& .MuiList-root': {
    padding: theme.spacing(1, 0)
  },
  '& .MuiDivider-root': {
    margin: theme.spacing(1, 0),
    borderColor: theme.palette.grey[200]
  }
}));

// Doubled specificity: the legacy Material UI v4 theme styles the same .MuiMenuItem-root class.
const MenuEntry = styled(MenuItem)(({ theme }) => ({
  '&&': {
    display: 'flex',
    alignItems: 'center',
    gap: theme.spacing(0.5),
    height: 'auto',
    minHeight: 'unset',
    padding: theme.spacing(0.5, 2),
    fontSize: 13,
    lineHeight: '16px',
    color: theme.palette.grey[900]
  },
  '& svg': { flexShrink: 0 }
}));

// Without an icon the row is only as tall as its text, so the text carries the row's padding.
const MenuText = styled('span')(({ theme }) => ({
  padding: theme.spacing(0.5, 0)
}));

const useMenuAnchor = () => {
  const [anchor, setAnchor] = useState<HTMLElement | null>(null);
  return {
    anchor,
    open: (event: MouseEvent<HTMLElement>) => setAnchor(event.currentTarget),
    close: () => setAnchor(null)
  };
};

interface GlobalMenusProps {
  /** The customer's feature states, which can hide or disable individual entries. */
  features: Record<string, unknown>;
  onLogout: () => void;
}

/** The Admin shortcuts and the user menu at the right of the top bar. */
export const GlobalMenus = ({ features, onLogout }: GlobalMenusProps) => {
  const { t } = useTranslation('translation', { keyPrefix: 'globalHeader' });
  const adminMenu = useMenuAnchor();
  const profileMenu = useMenuAnchor();

  const goTo = (route: string, close: () => void) => () => {
    close();
    browserHistory.push(route);
  };

  const shortcuts: {
    feature: string;
    onSelect: () => void;
    icon: ReactNode;
    label: string;
    id: string;
  }[] = [
    {
      feature: 'main.logs',
      onSelect: () => browserHistory.push(AdminRoute.PLATFORM_LOGS),
      icon: <PlatformLogsIcon />,
      label: t('viewPlatformLogs'),
      id: 'PlatformLogs'
    },
    {
      feature: 'main.logs',
      onSelect: openPlatformLogBundles,
      icon: <CubeIcon />,
      label: t('platformLogBundles'),
      id: 'PlatformLogBundles'
    },
    {
      feature: 'main.releases',
      onSelect: () => browserHistory.push(AdminRoute.RELEASES),
      icon: <LayersIcon />,
      label: t('releases'),
      id: 'Releases'
    }
  ].filter((shortcut) => isNotHidden(features, shortcut.feature));

  const showAdminMenu = isNotHidden(features, 'menu.administration');
  const showProfile = isNotHidden(features, 'main.profile');

  return (
    <Box display="flex" alignItems="center" gap={1.5} height={60} paddingRight={1.5}>
      {showAdminMenu && (
        <>
          <MenuTrigger
            isOpen={!!adminMenu.anchor}
            onClick={adminMenu.open}
            sx={{ paddingLeft: 1, paddingRight: 0.75 }}
            aria-haspopup="menu"
            data-testid="GlobalMenus-Admin"
          >
            <AdminIcon width={20} height={20} />
            <Typography variant="body2" color="inherit">
              {t('admin')}
            </Typography>
            <DropdownArrowIcon />
          </MenuTrigger>
          <StyledMenu
            anchorEl={adminMenu.anchor}
            open={!!adminMenu.anchor}
            onClose={adminMenu.close}
            anchorOrigin={{ vertical: 'bottom', horizontal: 'right' }}
            transformOrigin={{ vertical: 'top', horizontal: 'right' }}
            slotProps={{ paper: { sx: { width: 230 } } }}
          >
            {shortcuts.length > 0 && (
              <Typography
                component="li"
                role="presentation"
                variant="subtitle2"
                color="grey.600"
                textTransform="uppercase"
                padding={(theme) => theme.spacing(1, 2)}
              >
                {t('adminShortcuts')}
              </Typography>
            )}
            {shortcuts.map((shortcut) => (
              <MenuEntry
                key={shortcut.id}
                disabled={isDisabled(features, shortcut.feature)}
                onClick={() => {
                  adminMenu.close();
                  shortcut.onSelect();
                }}
                data-testid={`GlobalMenus-Admin-${shortcut.id}`}
              >
                {shortcut.icon}
                {shortcut.label}
              </MenuEntry>
            ))}
            {shortcuts.length > 0 && <Divider component="li" />}
            <MenuEntry
              onClick={goTo(AdminRoute.ROOT, adminMenu.close)}
              data-testid="GlobalMenus-Admin-GoToAdmin"
            >
              <ArrowIcon />
              {t('goToAdmin')}
            </MenuEntry>
          </StyledMenu>
          <Divider orientation="vertical" sx={{ height: 24, borderColor: 'grey.300' }} />
        </>
      )}
      <MenuTrigger
        isOpen={!!profileMenu.anchor}
        onClick={profileMenu.open}
        sx={{ width: 40, justifyContent: 'center', color: 'grey.600' }}
        aria-haspopup="menu"
        aria-label={t('userMenu')}
        data-testid="GlobalMenus-Profile"
      >
        <ProfileIcon />
      </MenuTrigger>
      <StyledMenu
        anchorEl={profileMenu.anchor}
        open={!!profileMenu.anchor}
        onClose={profileMenu.close}
        anchorOrigin={{ vertical: 'bottom', horizontal: 'right' }}
        transformOrigin={{ vertical: 'top', horizontal: 'right' }}
        slotProps={{ paper: { sx: { minWidth: 116 } } }}
      >
        {showProfile && (
          <MenuEntry
            disabled={isDisabled(features, 'main.profile')}
            onClick={goTo('/profile', profileMenu.close)}
            data-testid="GlobalMenus-Profile-UserProfile"
          >
            <MenuText>{t('userProfile')}</MenuText>
          </MenuEntry>
        )}
        {showProfile && <Divider component="li" />}
        <MenuEntry
          id="logoutLink"
          onClick={() => {
            profileMenu.close();
            onLogout();
            browserHistory.push('/login');
          }}
          data-testid="GlobalMenus-Profile-Logout"
        >
          <MenuText>{t('logout')}</MenuText>
        </MenuEntry>
      </StyledMenu>
    </Box>
  );
};
