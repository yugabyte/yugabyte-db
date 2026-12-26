import {
  ProviderCapacity,
  allowedRange,
  buildBanner,
  buildInlineMessage,
  compare,
  withinTolerance
} from './crossProviderValidation';

const p = (code: string, extra: Partial<ProviderCapacity> = {}): ProviderCapacity => ({
  uuid: code,
  code,
  cores: 4,
  ram: 8,
  volume: 200,
  ...extra
});

describe('crossProviderValidation', () => {
  it('uses a symmetric tolerance and ignores missing values', () => {
    expect(withinTolerance(100, 80, 0.2)).toBe(true);
    expect(withinTolerance(100, 79, 0.2)).toBe(false);
    expect(withinTolerance(200, 190, 0.05)).toBe(true);
    expect(withinTolerance(200, 189, 0.05)).toBe(false);
    expect(withinTolerance(null, 5, 0.05)).toBe(true);
  });

  it('finds the majority set', () => {
    const odd = [p('aws', { cores: 8 }), p('azu'), p('gcp')];
    expect(compare(odd, ['cores']).majority).toEqual(['azu', 'gcp']);
    const none = [p('aws', { volume: 300 }), p('azu', { volume: 200 }), p('gcp', { volume: 100 })];
    expect(compare(none, ['volume'])).toEqual({ allComparable: false, majority: [] });
    expect(compare([p('aws'), p('azu'), p('gcp')], ['volume']).allComparable).toBe(true);
  });

  it('computes the range that keeps a provider comparable with its peers', () => {
    expect(allowedRange([p('azu'), p('gcp')], 'cores')).toEqual({ min: 4, max: 5 });
    expect(allowedRange([p('azu'), p('gcp')], 'volume')).toEqual({ min: 190, max: 210 });
  });

  it('builds one banner with match / mismatch rows in AWS, Azure, GCP order', () => {
    const banner = buildBanner([p('gcp'), p('aws', { cores: 8, ram: 32 }), p('azu')]);
    expect(banner?.groups).toEqual(['instance']);
    expect(banner?.rows.map((r) => [r.code, r.match])).toEqual([
      ['aws', false],
      ['azu', true],
      ['gcp', true]
    ]);
  });

  it('puts every failing group in the same banner, with all values per row', () => {
    const banner = buildBanner([p('aws', { cores: 8, ram: 32, volume: 300 }), p('azu'), p('gcp')]);
    expect(banner?.groups).toEqual(['instance', 'volume']);
    expect(banner?.rows[0].values).toEqual({ cores: 8, ram: 32, volume: 300 });
    expect(banner?.rows.map((r) => r.match)).toEqual([false, true, true]);
  });

  it('marks every provider as a mismatch when no two agree across the failing fields', () => {
    const banner = buildBanner([
      p('aws', { cores: 8, ram: 32, volume: 300 }),
      p('azu', { volume: 200 }),
      p('gcp', { volume: 100 })
    ]);
    expect(banner?.groups).toEqual(['instance', 'volume']);
    expect(banner?.rows.every((r) => !r.match)).toBe(true);
  });

  it('shows no banner when providers are comparable', () => {
    expect(buildBanner([p('aws'), p('azu', { cores: 5 }), p('gcp')])).toBeNull();
  });

  describe('inline messages', () => {
    const edited = { instance: true };
    it('edited odd one out gets the full message with the majority as peers', () => {
      const providers = [p('aws', { cores: 8, edited }), p('azu'), p('gcp')];
      const msg = buildInlineMessage(providers, 'aws', 'instance');
      expect(msg?.kind).toBe('odd');
      expect(msg?.peers.map((x) => x.code)).toEqual(['azu', 'gcp']);
    });
    it('hints an unedited provider that is out of band with an edited peer', () => {
      const providers = [p('aws', { cores: 8 }), p('azu', { edited }), p('gcp')];
      const msg = buildInlineMessage(providers, 'aws', 'instance');
      expect(msg?.kind).toBe('hint');
      expect(msg?.peers.map((x) => x.code)).toEqual(['azu']);
    });
    it('shows nothing for an unedited provider when no edited peer is out of band with it', () => {
      const providers = [p('aws', { cores: 8 }), p('azu'), p('gcp', { edited })];
      expect(buildInlineMessage(providers, 'gcp', 'instance')).toBeNull();
      expect(buildInlineMessage(providers, 'azu', 'instance')).toBeNull();
    });
    it('shows nothing for a provider in the majority or when all agree', () => {
      const providers = [p('aws', { cores: 8, edited }), p('azu'), p('gcp')];
      expect(buildInlineMessage(providers, 'azu', 'instance')).toBeNull();
      expect(buildInlineMessage([p('aws'), p('azu'), p('gcp')], 'aws', 'instance')).toBeNull();
    });
    it('says providers are not comparable when no two agree', () => {
      const providers = [
        p('aws', { volume: 300 }),
        p('azu', { edited: { volume: true } }),
        p('gcp', { volume: 100 })
      ];
      expect(buildInlineMessage(providers, 'azu', 'volume')?.kind).toBe('noAgreement');
      // Unedited providers get it too: nobody is singled out.
      expect(buildInlineMessage(providers, 'aws', 'volume')?.kind).toBe('noAgreement');
    });
  });
});
