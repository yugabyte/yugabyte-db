import { DeviceInfo } from '@app/redesign/features/universe/universe-form/utils/dto';

/**
 * Cross-provider capacity rules for multi-provider universes (Figma "Edit - Hardware" spec).
 * Two providers are comparable on a field when |a - b| / max(a, b) <= tolerance.
 */
export type CapacityField = 'cores' | 'ram' | 'volume' | 'iops' | 'throughput';

export const FIELD_TOLERANCE: Record<CapacityField, number> = {
  cores: 0.2,
  ram: 0.2,
  volume: 0.05,
  iops: 0.2,
  throughput: 0.2
};

/** Fields shown together in one banner / inline message. */
export type CapacityGroup = 'instance' | 'volume' | 'iops' | 'throughput';

export const GROUP_FIELDS: Record<CapacityGroup, CapacityField[]> = {
  instance: ['cores', 'ram'],
  volume: ['volume'],
  iops: ['iops'],
  throughput: ['throughput']
};

export const CAPACITY_GROUPS = Object.keys(GROUP_FIELDS) as CapacityGroup[];

export interface ProviderCapacity {
  uuid: string;
  code: string;
  cores?: number | null;
  ram?: number | null;
  /** Total volume per node: numVolumes * volumeSize. */
  volume?: number | null;
  iops?: number | null;
  throughput?: number | null;
  /** Draft value differs from the committed value in this modal session. */
  edited?: Partial<Record<CapacityGroup, boolean>>;
}

export const PROVIDER_ORDER = ['aws', 'azu', 'gcp'];

export const sortProviders = <T extends { code: string }>(providers: T[]): T[] => {
  const rank = (code: string) => {
    const idx = PROVIDER_ORDER.indexOf(code);
    return idx === -1 ? PROVIDER_ORDER.length : idx;
  };
  return [...providers].sort((a, b) => rank(a.code) - rank(b.code));
};

export const totalVolumeGb = (device?: DeviceInfo | null): number | null =>
  device?.numVolumes != null && device?.volumeSize != null
    ? device.numVolumes * device.volumeSize
    : null;

const isNum = (v: number | null | undefined): v is number => v != null && !Number.isNaN(v);

// Missing data is never flagged: an unset field is reported by the form's own required checks.
export const withinTolerance = (
  a: number | null | undefined,
  b: number | null | undefined,
  tolerance: number
): boolean => {
  if (!isNum(a) || !isNum(b)) return true;
  const max = Math.max(a, b);
  if (max === 0) return true;
  return (max - Math.min(a, b)) / max <= tolerance + 1e-9;
};

const pairComparable = (
  a: ProviderCapacity,
  b: ProviderCapacity,
  fields: CapacityField[]
): boolean => fields.every((f) => withinTolerance(a[f], b[f], FIELD_TOLERANCE[f]));

export interface Comparison {
  /** True when every pair of providers is comparable on all the given fields. */
  allComparable: boolean;
  /**
   * Providers comparable with the greatest number of peers. Empty when no two agree
   * (and when everything passes, since there is nothing to single out).
   */
  majority: string[];
}

export const compare = (providers: ProviderCapacity[], fields: CapacityField[]): Comparison => {
  const peerCount = new Map<string, number>(providers.map((p) => [p.uuid, 0]));
  let allComparable = true;
  providers.forEach((a, i) => {
    providers.slice(i + 1).forEach((b) => {
      if (pairComparable(a, b, fields)) {
        peerCount.set(a.uuid, (peerCount.get(a.uuid) ?? 0) + 1);
        peerCount.set(b.uuid, (peerCount.get(b.uuid) ?? 0) + 1);
      } else {
        allComparable = false;
      }
    });
  });
  const max = Math.max(0, ...peerCount.values());
  return {
    allComparable,
    majority:
      max === 0 ? [] : providers.filter((p) => peerCount.get(p.uuid) === max).map((p) => p.uuid)
  };
};

export interface Range {
  min: number;
  max: number;
}

/** Values that stay comparable with every peer on `field`; null if the peers leave no room. */
export const allowedRange = (peers: ProviderCapacity[], field: CapacityField): Range | null => {
  const values = peers.map((p) => p[field]).filter(isNum);
  if (!values.length) return null;
  const tol = FIELD_TOLERANCE[field];
  const min = Math.ceil(Math.max(...values.map((v) => v * (1 - tol))) - 1e-9);
  const max = Math.floor(Math.min(...values.map((v) => v / (1 - tol))) + 1e-9);
  return min <= max ? { min, max } : null;
};

export interface BannerRow {
  uuid: string;
  code: string;
  /** "=" row when true, "≠" when false. */
  match: boolean;
  values: Partial<Record<CapacityField, number | null>>;
}

export interface Banner {
  /** Failing groups; their rules and values share one banner. */
  groups: CapacityGroup[];
  rows: BannerRow[];
}

/**
 * A single banner covering every failing group. Rows are marked across all failing groups
 * together, so a provider only shows "=" when it agrees with the majority on every failing field.
 */
export const buildBanner = (providers: ProviderCapacity[]): Banner | null => {
  const ordered = sortProviders(providers);
  const failing = CAPACITY_GROUPS.filter((g) => !compare(ordered, GROUP_FIELDS[g]).allComparable);
  if (!failing.length) return null;
  const { majority } = compare(
    ordered,
    failing.flatMap((g) => GROUP_FIELDS[g])
  );
  return {
    groups: failing,
    rows: ordered.map((p) => ({
      uuid: p.uuid,
      code: p.code,
      match: majority.includes(p.uuid),
      values: Object.fromEntries(
        failing.flatMap((g) => GROUP_FIELDS[g]).map((f) => [f, p[f] ?? null])
      )
    }))
  };
};

export type InlineKind =
  /** P was edited and is outside the majority: say what to pick, or undo. */
  | 'odd'
  /** P was not edited but is out of band with an edited peer: say what to pick to stay comparable. */
  | 'hint'
  /** No two providers agree. */
  | 'noAgreement';

export interface InlineMessage {
  kind: InlineKind;
  /** Providers P should match (or is out of band with). */
  peers: ProviderCapacity[];
  ranges: Partial<Record<CapacityField, Range | null>>;
}

/** Inline message for `uuid` on `group`, or null when nothing should be shown. */
export const buildInlineMessage = (
  providers: ProviderCapacity[],
  uuid: string,
  group: CapacityGroup
): InlineMessage | null => {
  const fields = GROUP_FIELDS[group];
  const { allComparable, majority } = compare(providers, fields);
  if (allComparable) return null;
  const me = providers.find((p) => p.uuid === uuid);
  if (!me) return null;
  // Nobody to single out, so every provider gets the same message, edited or not.
  if (!majority.length) return { kind: 'noAgreement', peers: [], ranges: {} };
  if (majority.includes(uuid)) return null;

  if (me.edited?.[group]) {
    const majorityPeers = sortProviders(providers.filter((p) => majority.includes(p.uuid)));
    const ranges = Object.fromEntries(fields.map((f) => [f, allowedRange(majorityPeers, f)]));
    return { kind: 'odd', peers: majorityPeers, ranges };
  }

  // Unedited: only blame the edited peers it is now out of band with.
  const editedPeers = sortProviders(
    providers.filter((p) => p.uuid !== uuid && p.edited?.[group] && !pairComparable(me, p, fields))
  );
  if (!editedPeers.length) return null;
  const ranges = Object.fromEntries(fields.map((f) => [f, allowedRange(editedPeers, f)]));
  return { kind: 'hint', peers: editedPeers, ranges };
};

/** True when every group passes: the provider set can be saved. */
export const isCrossProviderValid = (providers: ProviderCapacity[]): boolean =>
  buildBanner(providers) === null;
