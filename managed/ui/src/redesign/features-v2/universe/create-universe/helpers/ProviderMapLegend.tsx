import { useTranslation } from 'react-i18next';
import { MapLegend, MapLegendItem, MapPin, MarkerType } from '@yugabyte-ui-library/core';
import { BASE_CLOUD_OPTIONS } from './generalSettingsDefaults';
import { toMapProvider } from './mapProvider';

/** One legend entry per selected provider, coloured like its map pins. */
export function ProviderMapLegend({ providers }: { providers: { uuid?: string; code?: string }[] }) {
  const { t } = useTranslation('translation', {
    keyPrefix: 'createUniverseV2.resilienceAndRegions'
  });
  return (
    <MapLegend
      mapLegendItems={providers.map((provider) => {
        const mapProvider = toMapProvider(provider.code);
        const cloudLabel =
          BASE_CLOUD_OPTIONS.find((option) => option.value === provider.code)?.label ??
          provider.code?.toUpperCase() ??
          provider.uuid ??
          '';
        return (
          <MapLegendItem
            key={provider.uuid}
            icon={<MapPin provider={mapProvider} type={MarkerType.REGION_SELECTED} />}
            provider={mapProvider}
            label={t('providerRegionLegend', { provider: cloudLabel })}
          />
        );
      })}
    />
  );
}
