import { describe, expect, it } from 'vitest';
import { TFunction } from 'i18next';
import { ResilienceAndRegionsSchema } from './ValidationSchema';

const t = ((key: string) => key) as TFunction;
const region = { code: 'r', uuid: 'r1', name: 'r', zones: [{ uuid: 'z', name: 'z' }] };
const validate = (regionsByProvider: Record<string, unknown[]>) =>
  ResilienceAndRegionsSchema(t, { disallowNodeAndNone: true })
    .validate(
      {
        resilienceFormMode: 'EXPERT_MODE',
        resilienceType: 'REGULAR',
        regions: [],
        regionsByProvider
      } as any,
      // The react-hook-form resolver validates with abortEarly:false; a field-less yup 0.30
      // object() silently dropped its own test errors in that mode.
      { abortEarly: false }
    )
    .then(
      () => [] as string[],
      (e: Error & { errors: string[] }) => e.errors
    );

describe('each provider needs a region', () => {
  it('flags a provider with no region', async () => {
    expect(await validate({ a: [region], b: [] })).toContain('errMsg.providerRegionRequired');
  });
  it('flags every provider empty', async () => {
    expect(await validate({ a: [], b: [] })).toContain('errMsg.providerRegionRequired');
  });
  it('accepts a region per provider', async () => {
    expect(await validate({ a: [region], b: [region] })).not.toContain(
      'errMsg.providerRegionRequired'
    );
  });
});
