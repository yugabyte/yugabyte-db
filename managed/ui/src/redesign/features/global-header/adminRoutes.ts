/** Tab ids under /admin that other parts of the app link to. */
export const AdminTab = {
  PLATFORM_LOGS: 'platform-logs',
  RELEASES: 'releases'
} as const;

export const AdminRoute = {
  ROOT: '/admin',
  PLATFORM_LOGS: `/admin/${AdminTab.PLATFORM_LOGS}`,
  RELEASES: `/admin/${AdminTab.RELEASES}`
} as const;
