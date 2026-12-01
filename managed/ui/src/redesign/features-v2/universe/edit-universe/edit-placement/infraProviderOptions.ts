import { CloudType } from '@app/redesign/helpers/dtos';

/**
 * Providers offered in the Add Infrastructure Provider modal, in Figma order.
 * Kubernetes is left out because the backend rejects multicloud for it.
 */
export const ADD_PROVIDER_CLOUD_CODES: string[] = [
  CloudType.azu,
  CloudType.gcp,
  CloudType.onprem,
  CloudType.oci,
  CloudType.aws
];

const PROVIDER_CARD_NAMES: Record<string, string> = {
  [CloudType.aws]: 'AWS',
  [CloudType.azu]: 'Azure',
  [CloudType.gcp]: 'GCP',
  [CloudType.oci]: 'OCI',
  [CloudType.onprem]: 'On Prem',
  [CloudType.kubernetes]: 'Kubernetes'
};

export const getProviderCardName = (code: string): string => PROVIDER_CARD_NAMES[code] ?? code;

// TODO: replace with the published docs page for adding infrastructure providers.
export const ADD_INFRA_PROVIDER_DOCS_LINK =
  'https://docs.yugabyte.com/PLACEHOLDER-add-infrastructure-provider';
