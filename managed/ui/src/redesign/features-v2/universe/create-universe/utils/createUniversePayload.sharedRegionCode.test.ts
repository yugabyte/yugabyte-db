import { describe, expect, it } from 'vitest';
import { constructPlacements } from './createUniversePayload';
import { createUniverseFormProps } from '../CreateUniverseContext';
import { FaultToleranceType, ResilienceFormMode, ResilienceType } from '../steps/resilence-regions/dtos';

// AWS and on-prem both expose a region coded `us-west-2`.
const region = (providerUuid: string, uuid: string, zones: string[]) => ({
  code: 'us-west-2',
  name: 'us-west-2',
  uuid,
  providerUuid,
  zones: zones.map((z) => ({ uuid: `${uuid}-${z}`, name: z, code: z, subnet: 's' }))
});
const zone = (r: ReturnType<typeof region>, i: number) => ({
  name: r.zones[i].name,
  uuid: r.zones[i].uuid,
  nodeCount: 1,
  preffered: -1
});

describe('constructPlacements with providers sharing a region code', () => {
  it('keeps each provider’s zones in its own region and cloud', () => {
    const aws = region('aws', 'r-aws', ['a', 'b']);
    const onprem = region('op', 'r-op', ['c']);
    const form = {
      generalSettings: {
        providerConfigurations: [
          { uuid: 'aws', code: 'aws' },
          { uuid: 'op', code: 'onprem' }
        ]
      },
      resilienceAndRegionsSettings: {
        resilienceType: ResilienceType.REGULAR,
        resilienceFormMode: ResilienceFormMode.GUIDED,
        faultToleranceType: FaultToleranceType.AZ_LEVEL,
        resilienceFactor: 1,
        regions: []
      },
      placementsByProvider: { aws: { regions: [aws] }, op: { regions: [onprem] } },
      nodesAvailabilitySettings: { availabilityZones: {}, useDedicatedNodes: false },
      nodesByProvider: {
        aws: { availabilityZones: { 'us-west-2': [zone(aws, 0), zone(aws, 1)] } },
        op: { availabilityZones: { 'us-west-2': [zone(onprem, 0)] } }
      }
    } as unknown as createUniverseFormProps;

    const { cloud_list } = constructPlacements(form);
    const azs = (uuid: string) =>
      cloud_list.find((c) => c.uuid === uuid)!.region_list!.flatMap((r) => r.az_list!.map((a) => a.name));
    expect(azs('aws')).toEqual(['a', 'b']);
    expect(azs('op')).toEqual(['c']);
  });
});
