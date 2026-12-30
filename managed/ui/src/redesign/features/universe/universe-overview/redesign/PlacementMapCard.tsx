// Copyright YugabyteDB, Inc.

import { FC, useMemo, useState } from 'react';
import { MenuItem, makeStyles } from '@material-ui/core';
import {
  MAP_PROVIDER_COLORS,
  MapBoltIcon,
  MapLegend,
  MapLegendItem,
  MapPin,
  MapProvider,
  MapTooltipContent,
  MarkerType,
  YBMapMarker,
  YBMaps,
  YBSelect
} from '@yugabyte-ui-library/core';
import { Universe } from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import { getCloudLabel } from '../../../../features-v2/universe/edit-universe/edit-provider/providerEditUtils';
import { useProviders } from './hooks';
import {
  CloudPlacement,
  MapRegionPin,
  getClouds,
  getMapRegionPins,
  getPrimaryCluster,
  getReadReplicaCluster,
  isDedicated
} from './utils';

const useStyles = makeStyles({
  root: {
    flex: 1,
    minWidth: 1,
    borderRadius: 8,
    overflow: 'hidden',
    // A legacy global style strips the background and shadow from every Leaflet tooltip.
    '& .leaflet-tooltip.yb-map-tooltip': {
      background: '#fff',
      border: '1px solid #E9EEF2',
      borderRadius: 8,
      boxShadow: '0 4px 8px -2px rgba(24, 39, 75, 0.12)',
      padding: '8px 12px'
    }
  }
});

const PROVIDERS: Record<string, MapProvider> = {
  aws: MapProvider.AWS,
  gcp: MapProvider.GCP,
  azu: MapProvider.AZURE,
  kubernetes: MapProvider.KUBERNETES,
  oci: MapProvider.ORACLE,
  onprem: MapProvider.ON_PREM
};
const PREFERRED_COLOR = '#BB42BC';
const WORLD_BOUNDS: [number, number][] = [
  [-50, -130],
  [60, 130]
];
const MAP_CONTAINER_PROPS = {
  scrollWheelZoom: false,
  // Leaves room for the location filter above the pins and the legend below them.
  boundsOptions: { paddingTopLeft: [40, 60], paddingBottomRight: [40, 90], maxZoom: 3 }
} as any;

// A double click on the filter would also zoom the map underneath. Only dblclick is stopped:
// the select opens on mousedown, which has to keep bubbling to React.
const isolateFromMap = (el: HTMLDivElement | null) =>
  el?.addEventListener('dblclick', (e) => e.stopPropagation());

const plural = (n: number, word: string) => `${n} ${word}${n === 1 ? '' : 's'}`;

const stats = (clouds: CloudPlacement[]) => {
  const sum = (f: 'regions' | 'azs' | 'nodes') => clouds.reduce((n, c) => n + c[f], 0);
  return `${plural(sum('regions'), 'region')}, ${plural(sum('azs'), 'AZ')}, ${plural(sum('nodes'), 'node')}`;
};

const pinType = (pin: { isReadReplica: boolean; isPreferred?: boolean }) => {
  if (pin.isReadReplica) return MarkerType.READ_REPLICA;
  return pin.isPreferred ? MarkerType.REGION_PREFERRED : MarkerType.REGION_SELECTED;
};

export const PlacementMapCard: FC<{ universe: Universe }> = ({ universe }) => {
  const classes = useStyles();
  const providers = useProviders();
  const [mastersOnly, setMastersOnly] = useState(false);
  const primaryClouds = getClouds(getPrimaryCluster(universe));
  const readReplica = getReadReplicaCluster(universe);
  const replicaClouds = getClouds(readReplica);
  const multiProvider = new Set([...primaryClouds, ...replicaClouds].map((c) => c.code)).size > 1;
  const providerOf = (code: string) => (multiProvider ? PROVIDERS[code] : undefined);

  const pins = getMapRegionPins(universe).flatMap((pin) => {
    const region = providers
      .find((p) => p.uuid === pin.providerUUID)
      ?.regions?.find((r: any) => r.uuid === pin.regionUUID);
    if (region?.latitude == null) return [];
    return { ...pin, position: [region.latitude, region.longitude] as [number, number] };
  });

  const lats = pins.map((p) => p.position[0]);
  const lngs = pins.map((p) => p.position[1]);
  const boundsKey = JSON.stringify(
    pins.length
      ? [
          [Math.min(...lats), Math.min(...lngs)],
          [Math.max(...lats), Math.max(...lngs)]
        ]
      : WORLD_BOUNDS
  );
  // YBMaps flies back to these whenever the array identity changes, undoing the user's pan and zoom.
  const bounds = useMemo(() => JSON.parse(boundsKey) as [number, number][], [boundsKey]);

  const item = (isReadReplica: boolean, clouds: CloudPlacement[], label: string, code?: string) => {
    const provider = code ? providerOf(code) : undefined;
    return (
      <MapLegendItem
        key={`${label}/${clouds.map((c) => c.providerUUID)}`}
        icon={<MapPin provider={provider} type={pinType({ isReadReplica })} />}
        provider={provider}
        label={label}
        subText={stats(clouds)}
      />
    );
  };
  const clusterItems = (isReadReplica: boolean, clouds: CloudPlacement[], singleLabel: string) =>
    multiProvider
      ? clouds.map((c) => item(isReadReplica, [c], `${getCloudLabel(c.code)} Region`, c.code))
      : [item(isReadReplica, clouds, singleLabel)];

  const primaryItems = clusterItems(
    false,
    primaryClouds,
    readReplica ? 'Primary Cluster' : 'Region'
  );
  const columns = readReplica
    ? [
        { title: multiProvider ? 'Primary Cluster' : undefined, items: primaryItems },
        {
          title: multiProvider ? 'Read Replica' : undefined,
          items: clusterItems(true, replicaClouds, 'Read Replica')
        }
      ]
    : primaryItems.map((legendItem) => ({ title: undefined, items: [legendItem] }));

  const preferred = pins.filter((p) => p.isPreferred);
  if (preferred.length) {
    const provider = providerOf(preferred[0].cloudCode);
    columns[0].items = [
      ...columns[0].items,
      <MapLegendItem
        key="preferred"
        icon={
          <MapBoltIcon color={provider ? MAP_PROVIDER_COLORS[provider].primary : PREFERRED_COLOR} />
        }
        label="Preferred Rank 1"
      />
    ];
  }

  const marker = (pin: MapRegionPin & { position: [number, number] }) => (
    <YBMapMarker
      // The marker keeps its first icon, so a change of look needs a new marker.
      key={`${pin.key}/${multiProvider}/${pin.isPreferred}`}
      position={pin.position}
      type={pinType(pin)}
      provider={providerOf(pin.cloudCode)}
      tooltip={
        <MapTooltipContent
          regionName={pin.regionName}
          provider={providerOf(pin.cloudCode)}
          type={pinType(pin)}
          zones={pin.zones}
        />
      }
    />
  );

  return (
    <div className={classes.root}>
      <YBMaps
        // Initial bounds apply on mount only, and the pins arrive after the providers load.
        key={boundsKey}
        dataTestId="yb-overview-map"
        mapHeight={345}
        coordinates={bounds}
        initialBounds={undefined}
        mapContainerProps={{ ...MAP_CONTAINER_PROPS, bounds }}
      >
        {isDedicated(getPrimaryCluster(universe)) && (
          <div ref={isolateFromMap} className="leaflet-top leaflet-left">
            <div className="leaflet-control">
              <YBSelect
                dataTestId="PlacementMapCard-Location"
                value={mastersOnly ? 'masters' : 'all'}
                onChange={(e) => setMastersOnly(e.target.value === 'masters')}
                // A portalled menu would be hidden while the map is full screen.
                menuProps={{ disablePortal: true }}
                sx={{
                  width: 192,
                  background: '#fff',
                  '& [class*="MuiInputBase-root"]': { height: '32px' },
                  '& [class*="MuiInputBase-input"]': { fontSize: '13px' }
                }}
              >
                <MenuItem value="all">All Location</MenuItem>
                <MenuItem value="masters">Master Server Location</MenuItem>
              </YBSelect>
            </div>
          </div>
        )}
        {pins.filter((p) => !mastersOnly || p.hasMaster).map(marker)}
        <MapLegend columns={columns} />
      </YBMaps>
    </div>
  );
};
