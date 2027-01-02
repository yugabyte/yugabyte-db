import * as Yup from 'yup';
import { OnPremNodeState } from '../../../../../../helpers/dtos';
import { ProviderNode } from '../../../../../../utils/dtos';
import {
  computeFreeNodesByAzUuid,
  findFirstOnPremNodeViolation,
  validateOnPremFreeNodesPerAz
} from './onPrem';

const createError = (opts: { path: string; message?: string }) =>
  new Yup.ValidationError(opts.message ?? '', undefined, opts.path);

const makeNode = (
  zoneUuid: string,
  state: OnPremNodeState = OnPremNodeState.FREE
): ProviderNode => ({
  details: {
    instanceName: 'n0',
    instanceType: 'c5.large',
    ip: '10.0.0.1',
    nodeName: '',
    region: 'us-west-2',
    sshUser: 'ec2-user',
    zone: 'west2-1'
  },
  detailsJson: '{}',
  inUse: false,
  instanceName: 'n0',
  instanceTypeCode: 'c5.large',
  nodeName: '',
  nodeUuid: `node-${zoneUuid}-${state}`,
  state,
  zoneUuid
});

describe('computeFreeNodesByAzUuid', () => {
  it('counts FREE nodes per zoneUuid', () => {
    const counts = computeFreeNodesByAzUuid([
      makeNode('az-1', OnPremNodeState.FREE),
      makeNode('az-1', OnPremNodeState.FREE),
      makeNode('az-2', OnPremNodeState.FREE),
      makeNode('az-1', OnPremNodeState.USED),
      makeNode('az-2', OnPremNodeState.DECOMMISSIONED)
    ]);

    expect(counts).toEqual({ 'az-1': 2, 'az-2': 1 });
  });

  it('ignores nodes without FREE state', () => {
    expect(
      computeFreeNodesByAzUuid([
        makeNode('az-1', OnPremNodeState.USED),
        { ...makeNode('az-1'), state: undefined }
      ])
    ).toEqual({});
  });
});

describe('findFirstOnPremNodeViolation', () => {
  it('returns null when nodeCount is within free capacity', () => {
    expect(
      findFirstOnPremNodeViolation(
        {
          r0: [{ name: 'Z0', uuid: 'az-1', nodeCount: 2, preffered: 1 }]
        },
        { 'az-1': 2 }
      )
    ).toBeNull();
  });

  it('returns violation when nodeCount exceeds free capacity', () => {
    expect(
      findFirstOnPremNodeViolation(
        {
          r0: [{ name: 'Z0', uuid: 'az-1', nodeCount: 3, preffered: 1 }]
        },
        { 'az-1': 2 }
      )
    ).toEqual({
      az_name: 'Z0',
      requested_count: 3,
      free_count: 2,
      region_code: 'r0',
      zone_index: 0
    });
  });

  it('only checks zones of on-prem providers, whatever the provider order', () => {
    const zones = {
      'aws:us-west-2': [{ name: 'us-west-2a', uuid: 'aws-az', nodeCount: 1, preffered: 1 }],
      'op:r0': [{ name: 'Z0', uuid: 'az-1', nodeCount: 1, preffered: 1 }]
    };
    expect(
      findFirstOnPremNodeViolation(zones, { 'az-1': 3 }, { onPremProviderUuids: ['op'] })
    ).toBeNull();
    expect(
      findFirstOnPremNodeViolation(zones, {}, { onPremProviderUuids: ['op'] })?.az_name
    ).toBe('Z0');
  });

  it('counts the dedicated master placed on the zone', () => {
    const zones = { r0: [{ name: 'Z0', uuid: 'az-1', nodeCount: 1, preffered: 1 }] };
    expect(findFirstOnPremNodeViolation(zones, { 'az-1': 1 }, { masterCount: 1 })).toMatchObject({
      requested_count: 2,
      free_count: 1
    });
    expect(findFirstOnPremNodeViolation(zones, { 'az-1': 2 }, { masterCount: 1 })).toBeNull();
  });

  it('reports the full need when a single AZ must host every master', () => {
    const zones = { r0: [{ name: 'Z0', uuid: 'az-1', nodeCount: 3, preffered: 1 }] };
    expect(findFirstOnPremNodeViolation(zones, { 'az-1': 3 }, { masterCount: 3 })).toMatchObject({
      requested_count: 6,
      free_count: 3
    });
    expect(findFirstOnPremNodeViolation(zones, { 'az-1': 6 }, { masterCount: 3 })).toBeNull();
  });

  it('reports the pooled shortfall when leftover masters do not fit across AZs', () => {
    const zones = {
      r0: [
        { name: 'Z0', uuid: 'az-1', nodeCount: 1, preffered: 1 },
        { name: 'Z1', uuid: 'az-2', nodeCount: 1, preffered: 1 }
      ]
    };
    // 2 AZs, 5 masters: 1 each guaranteed, 3 leftover; slack is 0 + 1, so 2 short.
    expect(
      findFirstOnPremNodeViolation(zones, { 'az-1': 2, 'az-2': 3 }, { masterCount: 5 })
    ).toMatchObject({ az_name: 'Z0', requested_count: 4, free_count: 2 });
  });

  it('skips zones without uuid or with zero nodeCount', () => {
    expect(
      findFirstOnPremNodeViolation(
        {
          r0: [
            { name: '', uuid: '', nodeCount: 5, preffered: 0 },
            { name: 'Z1', uuid: 'az-1', nodeCount: 0, preffered: 0 }
          ]
        },
        { 'az-1': 0 }
      )
    ).toBeNull();
  });
});

describe('validateOnPremFreeNodesPerAz', () => {
  const availabilityZones = {
    r0: [{ name: 'Z0', uuid: 'az-1', nodeCount: 3, preffered: 1 }]
  };

  it('skips validation when not on-prem', () => {
    expect(
      validateOnPremFreeNodesPerAz({
        availabilityZones,
        path: 'lesserNodes',
        createError,
        onPremContext: {
          isOnPrem: false,
          freeNodesByAzUuid: {},
          isOnPremNodesLoaded: true
        }
      })
    ).toEqual([]);
  });

  it('returns loading error when on-prem nodes are not loaded', () => {
    const errors = validateOnPremFreeNodesPerAz({
      availabilityZones,
      path: 'lesserNodes',
      createError,
      onPremContext: {
        isOnPrem: true,
        freeNodesByAzUuid: {},
        isOnPremNodesLoaded: false
      }
    });

    expect(errors).toHaveLength(1);
    expect(errors[0].message).toBe('errMsg.onPremNodesLoading');
  });

  it('returns free-node exceeded error when requested count is too high', () => {
    const errors = validateOnPremFreeNodesPerAz({
      availabilityZones,
      path: 'lesserNodes',
      createError,
      onPremContext: {
        isOnPrem: true,
        freeNodesByAzUuid: { 'az-1': 1 },
        isOnPremNodesLoaded: true
      }
    });

    expect(errors).toHaveLength(2);
    expect(errors[0].message).toBe('errMsg.onPremFreeNodesExceeded');
    expect(errors[1].path).toBe('availabilityZones.r0.0.nodeCount');
  });

  it('passes when requested count fits free capacity', () => {
    expect(
      validateOnPremFreeNodesPerAz({
        availabilityZones: {
          r0: [{ name: 'Z0', uuid: 'az-1', nodeCount: 2, preffered: 1 }]
        },
        path: 'lesserNodes',
        createError,
        onPremContext: {
          isOnPrem: true,
          freeNodesByAzUuid: { 'az-1': 2 },
          isOnPremNodesLoaded: true
        }
      })
    ).toEqual([]);
  });

  it('reports the by-provider field path for a multi-provider zone', () => {
    const errors = validateOnPremFreeNodesPerAz({
      availabilityZones: { 'op:r0': [{ name: 'Z0', uuid: 'az-1', nodeCount: 2, preffered: 1 }] },
      path: 'lesserNodes',
      createError: ({ path, message }: any) => ({ path, message } as any),
      onPremContext: {
        isOnPrem: true,
        freeNodesByAzUuid: { 'az-1': 1 },
        isOnPremNodesLoaded: true,
        onPremProviderUuids: ['op']
      }
    });
    expect(errors.map((e: any) => e.path)).toContain(
      'availabilityZonesByProvider.op.r0.0.nodeCount'
    );
  });

  it('reports a load failure instead of zero free nodes', () => {
    const errors = validateOnPremFreeNodesPerAz({
      availabilityZones: { r0: [{ name: 'Z0', uuid: 'az-1', nodeCount: 1, preffered: 1 }] },
      path: 'lesserNodes',
      createError: ({ path, message }: any) => ({ path, message } as any),
      onPremContext: { isOnPrem: true, isOnPremNodesLoaded: true, isOnPremNodesError: true }
    });
    expect(errors.map((e: any) => e.message)).toEqual(['errMsg.onPremNodesLoadFailed']);
  });

  it('flags an on-prem provider with no AZ placed', () => {
    const errors = validateOnPremFreeNodesPerAz({
      availabilityZones: { 'aws:r0': [{ name: 'Z0', uuid: 'a', nodeCount: 1, preffered: 1 }] },
      path: 'lesserNodes',
      createError: ({ path, message }: any) => ({ path, message } as any),
      onPremContext: {
        isOnPrem: true,
        freeNodesByAzUuid: {},
        isOnPremNodesLoaded: true,
        onPremProviderUuids: ['op']
      }
    });
    expect(errors.map((e: any) => e.message)).toEqual(['errMsg.onPremNoNodes']);
  });

  it('gives each AZ one master and checks the rest against the remaining free nodes', () => {
    // RF 3 masters over two AZs: AZ1 has 2 tservers/3 free, AZ2 has 1 tserver/5 free. The backend
    // puts one master on AZ1 and two on AZ2, so this fits even though 2 masters on AZ1 would not.
    const zones = {
      r0: [
        { name: 'Z1', uuid: 'az-1', nodeCount: 2, preffered: 1 },
        { name: 'Z2', uuid: 'az-2', nodeCount: 1, preffered: 1 }
      ]
    };
    expect(
      findFirstOnPremNodeViolation(zones, { 'az-1': 3, 'az-2': 5 }, { masterCount: 3 })
    ).toBeNull();
    // Leftover master has nowhere to go: 3 + 2 free nodes cannot hold 3 tservers + 3 masters.
    expect(
      findFirstOnPremNodeViolation(zones, { 'az-1': 3, 'az-2': 2 }, { masterCount: 3 })
    ).not.toBeNull();
  });
});
