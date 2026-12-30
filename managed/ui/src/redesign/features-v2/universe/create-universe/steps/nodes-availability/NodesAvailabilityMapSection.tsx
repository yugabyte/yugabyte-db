import {
  YBMaps,
  YBMapMarker,
  MarkerType,
  MapLegend,
  MapLegendItem,
  mui,
  type useGetMapIcons
} from '@yugabyte-ui-library/core';
import { Region } from '../../../../../helpers/dtos';
import { regionMapProvider } from '../../helpers/mapProvider';
import { ProviderMapLegend } from '../../helpers/ProviderMapLegend';

type MapIcon = ReturnType<typeof useGetMapIcons>;

const { Box } = mui;

export function NodesAvailabilityMapSection({
  regions,
  icon,
  providers = [],
  mapHeight = 216,
  sx
}: {
  regions: Region[];
  icon: MapIcon;
  /** Two or more switch the pins and legend to per-provider colours. */
  providers?: { uuid?: string; code?: string }[];
  /** Default 216 matches create-universe guided layout. */
  mapHeight?: number;
  sx?: mui.SxProps<mui.Theme>;
}) {
  const multiProvider = providers.length >= 2;
  const map = (
    <YBMaps
      mapHeight={mapHeight}
      coordinates={[
        [37.3688, -122.0363],
        [34.052235, -118.243683]
      ]}
      initialBounds={undefined}
      defaultZoom={5}
      dataTestId="yb-maps-nodes-availability"
      mapContainerProps={{
        scrollWheelZoom: false,
        zoom: 2,
        center: [0, 0]
      }}
      showBoundaries={false}
    >
      {
        regions?.map((region: Region) => {
          return (
            <YBMapMarker
              key={`${(region as any).providerUuid ?? ''}-${region.code}`}
              position={[region.latitude, region.longitude]}
              type={MarkerType.REGION_SELECTED}
              provider={
multiProvider ? regionMapProvider(region, providers) : undefined
              }
              tooltip={<>{region.name}</>}
            />
          );
        }) as any
      }
      {regions?.length > 0 && multiProvider ? (
        <ProviderMapLegend providers={providers} />
      ) : regions?.length > 0 ? (
        <MapLegend
          mapLegendItems={[
            <MapLegendItem key="region-legend" icon={<>{icon.normal}</>} label={'Region'} />
          ]}
        />
      ) : (
        <span />
      )}
    </YBMaps>
  );

  return sx ? <Box sx={sx}>{map}</Box> : map;
}
