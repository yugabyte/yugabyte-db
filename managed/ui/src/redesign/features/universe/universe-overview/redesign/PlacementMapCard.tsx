// Copyright YugabyteDB, Inc.

import { FC } from 'react';
import {
  MapLegend,
  MapLegendItem,
  MarkerType,
  YBMapMarker,
  YBMaps,
  useGetMapIcons
} from '@yugabyte-ui-library/core';
import { ClusterSpec, Universe } from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import { cloudLabel } from './CloudIcon';
import { useProviders } from './hooks';
import { getClouds, getPrimaryCluster, getReadReplicaCluster } from './utils';

const MAP_COORDINATES: [number, number][] = [[0, 0], [0, 0]];
const MAP_CONTAINER_PROPS = { scrollWheelZoom: false, zoom: 2, center: [0, 0] as [number, number] };

const plural = (n: number, word: string) => `${n} ${word}${n === 1 ? '' : 's'}`;

interface Pinned {
  key: string;
  position: [number, number];
  label: string;
  type: MarkerType;
}

export const PlacementMapCard: FC<{ universe: Universe }> = ({ universe }) => {
  const providers = useProviders();
  const primary = getPrimaryCluster(universe);
  const readReplica = getReadReplicaCluster(universe);
  const multiCloud = getClouds(primary).length > 1;
  const primaryIcon = useGetMapIcons({ type: MarkerType.REGION_SELECTED });
  const readReplicaIcon = useGetMapIcons({ type: MarkerType.READ_REPLICA });

  const pins: Pinned[] = [primary, readReplica].flatMap((cluster?: ClusterSpec) =>
    (cluster?.placement_spec?.cloud_list ?? []).flatMap((cloud) =>
      cloud.region_list.flatMap((region) => {
        const coords = providers
          .find((p) => p.uuid === cloud.uuid)
          ?.regions?.find((r: any) => r.uuid === region.uuid);
        if (coords?.latitude == null) return [];
        return {
          key: `${cluster!.cluster_type}/${region.uuid}`,
          position: [coords.latitude, coords.longitude] as [number, number],
          label: `${region.name ?? region.code}: ${region.az_list.map((az) => az.name).join(', ')}`,
          type: cluster === readReplica ? MarkerType.READ_REPLICA : MarkerType.REGION_SELECTED
        };
      })
    )
  );

  const stats = (clouds: ReturnType<typeof getClouds>) => {
    const sum = (f: 'regions' | 'azs' | 'nodes') => clouds.reduce((n, c) => n + c[f], 0);
    return `${plural(sum('regions'), 'region')}, ${plural(sum('azs'), 'AZ')}, ${plural(sum('nodes'), 'node')}`;
  };
  const cloudItem = (key: string, icon: JSX.Element | null, c: ReturnType<typeof getClouds>[number], suffix: string) => (
    <MapLegendItem
      key={key}
      icon={<>{icon}</>}
      label={`${cloudLabel(c.code)} ${suffix}`}
      subText={stats([c])}
    />
  );
  const legend = multiCloud
    ? [
        ...getClouds(primary).map((c) => cloudItem(c.code, primaryIcon.normal, c, 'Region')),
        ...getClouds(readReplica).map((c) => cloudItem(`rr-${c.code}`, readReplicaIcon.normal, c, 'Read Replica'))
      ]
    : [
        <MapLegendItem
          key="primary"
          icon={<>{primaryIcon.normal}</>}
          label={readReplica ? 'Primary Cluster' : 'Region'}
          subText={stats(getClouds(primary))}
        />,
        readReplica ? (
          <MapLegendItem key="rr" icon={<>{readReplicaIcon.normal}</>} label="Read Replica" subText={stats(getClouds(readReplica))} />
        ) : (
          <></>
        )
      ];

  return (
    <div style={{ flex: 1, minWidth: 1, borderRadius: 8, overflow: 'hidden' }}>
      <YBMaps
        dataTestId="yb-overview-map"
        mapHeight={345}
        coordinates={MAP_COORDINATES}
        initialBounds={undefined}
        mapContainerProps={MAP_CONTAINER_PROPS}
        showBoundaries={false}
      >
        {
          [
            ...pins.map((p) => (
              <YBMapMarker
                key={p.key}
                position={p.position}
                type={p.type}
                tooltip={<div>{p.label}</div>}
              />
            )),
            <MapLegend key="legend" mapLegendItems={legend} />
          ] as any
        }
      </YBMaps>
    </div>
  );
};
