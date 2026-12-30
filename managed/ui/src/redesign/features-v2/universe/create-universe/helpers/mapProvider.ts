import { MapProvider } from '@yugabyte-ui-library/core';
import { CloudType } from '../../../../features/universe/universe-form/utils/dto';

const MAP_PROVIDER_BY_CLOUD: Partial<Record<string, MapProvider>> = {
  [CloudType.aws]: MapProvider.AWS,
  [CloudType.gcp]: MapProvider.GCP,
  [CloudType.azu]: MapProvider.AZURE,
  [CloudType.oci]: MapProvider.ORACLE,
  [CloudType.kubernetes]: MapProvider.KUBERNETES,
  [CloudType.onprem]: MapProvider.ON_PREM
};

export const toMapProvider = (code?: string): MapProvider | undefined =>
  code ? MAP_PROVIDER_BY_CLOUD[code] : undefined;

export const regionMapProvider = (
  region: object,
  providers: { uuid?: string; code?: string }[]
): MapProvider | undefined =>
  toMapProvider(
    providers.find((p) => p.uuid === (region as { providerUuid?: string }).providerUuid)?.code
  );
