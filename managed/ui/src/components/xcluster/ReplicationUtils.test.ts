import { describe, expect, it } from 'vitest';

import { getIsAutomaticDdlModeForNewDrConfig } from './ReplicationUtils';
import { RuntimeConfigKey } from '../../redesign/helpers/constants';

import { RunTimeConfigEntry } from '../../redesign/features/universe/universe-form/utils/dto';
import { Universe } from '../../redesign/helpers/dtos';

const VERSION_WITH_AUTOMATIC_DDL = '2025.2.1.0-b10';
const VERSION_WITHOUT_AUTOMATIC_DDL = '2024.2.3.0-b1';

const universeWithVersion = (ybSoftwareVersion: string) =>
  ({
    universeDetails: { clusters: [{ clusterType: 'PRIMARY', userIntent: { ybSoftwareVersion } }] }
  }) as unknown as Universe;

// Runtime config values come from the API as strings.
const runtimeConfigEntries = (
  dbScopedCreationEnabled: string,
  automaticDdlCreationEnabled: string
): RunTimeConfigEntry[] => [
  {
    inherited: true,
    key: RuntimeConfigKey.XCLUSTER_DB_SCOPED_CREATION_FEATURE_FLAG,
    value: dbScopedCreationEnabled
  },
  {
    inherited: true,
    key: RuntimeConfigKey.XCLUSTER_DB_SCOPED_AUTOMATIC_DDL_CREATION_FEATURE_FLAG,
    value: automaticDdlCreationEnabled
  }
];

describe('getIsAutomaticDdlModeForNewDrConfig', () => {
  const sourceUniverse = universeWithVersion(VERSION_WITH_AUTOMATIC_DDL);
  const targetUniverse = universeWithVersion(VERSION_WITH_AUTOMATIC_DDL);

  it('is true when both runtime flags are on and both universes support automatic DDL', () => {
    expect(
      getIsAutomaticDdlModeForNewDrConfig(
        runtimeConfigEntries('true', 'true'),
        sourceUniverse,
        targetUniverse
      )
    ).toBe(true);
  });

  it('is false when a runtime flag is off', () => {
    expect(
      getIsAutomaticDdlModeForNewDrConfig(
        runtimeConfigEntries('true', 'false'),
        sourceUniverse,
        targetUniverse
      )
    ).toBe(false);
    expect(
      getIsAutomaticDdlModeForNewDrConfig(
        runtimeConfigEntries('false', 'true'),
        sourceUniverse,
        targetUniverse
      )
    ).toBe(false);
  });

  it('is false when a runtime flag is not returned', () => {
    expect(getIsAutomaticDdlModeForNewDrConfig([], sourceUniverse, targetUniverse)).toBe(false);
  });

  it('is false when a universe runs a version without automatic DDL replication', () => {
    const oldUniverse = universeWithVersion(VERSION_WITHOUT_AUTOMATIC_DDL);
    const entries = runtimeConfigEntries('true', 'true');

    expect(getIsAutomaticDdlModeForNewDrConfig(entries, sourceUniverse, oldUniverse)).toBe(false);
    expect(getIsAutomaticDdlModeForNewDrConfig(entries, oldUniverse, targetUniverse)).toBe(false);
  });

  it('is false while a universe is not known yet', () => {
    const entries = runtimeConfigEntries('true', 'true');

    expect(getIsAutomaticDdlModeForNewDrConfig(entries, sourceUniverse, undefined)).toBe(false);
    expect(getIsAutomaticDdlModeForNewDrConfig(entries, undefined, targetUniverse)).toBe(false);
  });
});
