import { describe, expect, it } from 'vitest';
import { validateExpertRules } from './expert';

const createError = ({ path, message }: { path: string; message?: string }) =>
  ({ path, message } as any);
const zone = (name: string, nodeCount: number) => ({ name, uuid: name, nodeCount, preffered: -1 });
const run = (multiProvider: boolean) =>
  validateExpertRules({
    // RF 3 over 2 AZs (aws 3 nodes + on-prem 1 node) in one region each: node-level only.
    availabilityZones: { 'a:r': [zone('z1', 3)], 'b:r': [zone('z2', 1)] },
    path: 'lesserNodes',
    createError,
    resilienceAndRegionsProps: { regions: [{ code: 'r' }, { code: 'r2' }] } as any,
    replicationFactor: 3,
    multiProvider,
    metrics: { nodeCounts: 4, azCounts: 2, faultToleranceNeeded: 1 }
  }).map((e) => e.message);

describe('validateExpertRules multi-provider', () => {
  it('rejects a node-level-only placement', () => {
    expect(run(true)).toContain('errMsg.multiProviderNodeLevel');
  });
  it('allows it for a single provider', () => {
    expect(run(false)).not.toContain('errMsg.multiProviderNodeLevel');
  });
});
