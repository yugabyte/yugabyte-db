import {
  getSupportBundlePermissions,
  getYbaSupportBundlePermissions
} from '@app/redesign/features/rbac/ApiAndUserPermMapping';

/** What each bundle action needs; a null universe means YBA platform log bundles. */
export const getSupportBundleAccess = (universeUuid: string | null) => {
  const permissions = universeUuid
    ? getSupportBundlePermissions(true)
    : getYbaSupportBundlePermissions();
  const onResource = universeUuid ? { UNIVERSE: universeUuid } : 'CUSTOMER_ID';
  return {
    create: { ...permissions.create, onResource },
    delete: { ...permissions.delete, onResource },
    download: { ...permissions.download, onResource }
  };
};
