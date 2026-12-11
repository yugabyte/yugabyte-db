import { describe, expect, it } from 'vitest';
import {
  CloudType,
  DeviceInfo,
  InstanceType,
  StorageType
} from '@app/redesign/features/universe/universe-form/utils/dto';
import { getBaselineDiskLimitWarnings } from './VolumeInfoFieldHelper';

const awsInstance = (baseline?: {
  iops?: number;
  throughputMBps?: number;
}): InstanceType =>
  ({
    providerCode: CloudType.aws,
    instanceTypeCode: 'c5.large',
    instanceTypeDetails: {
      tenancy: 'Shared',
      volumeDetailsList: [{ volumeSizeGB: 250, volumeType: 'EBS', mountPath: '' }],
      baselineDiskLimits: baseline
        ? [{ storageType: null, iops: baseline.iops, throughputMBps: baseline.throughputMBps }]
        : undefined
    }
  }) as InstanceType;

describe('getBaselineDiskLimitWarnings', () => {
  it('warns when total IOPS and throughput exceed AWS GP3 baselines', () => {
    const instance = awsInstance({ iops: 4000, throughputMBps: 81.25 });
    const deviceInfo: DeviceInfo = {
      numVolumes: 1,
      volumeSize: 250,
      storageClass: 'standard',
      storageType: StorageType.GP3,
      mountPoints: null,
      diskIops: 5000,
      throughput: 200
    };
    const warnings = getBaselineDiskLimitWarnings(instance, deviceInfo);
    expect(warnings.iops).toEqual({ requested: 5000, baseline: 4000 });
    expect(warnings.throughput?.requested).toBe(200);
    expect(warnings.throughput?.baseline).toBeCloseTo((81.25 * 1_000_000) / 1_048_576, 5);
  });

  it('returns no warnings when provisioned values stay within baseline', () => {
    const instance = awsInstance({ iops: 4000, throughputMBps: 81.25 });
    const baselineMiBps = (81.25 * 1_000_000) / 1_048_576;
    const deviceInfo: DeviceInfo = {
      numVolumes: 2,
      volumeSize: 250,
      storageClass: 'standard',
      storageType: StorageType.GP3,
      mountPoints: null,
      diskIops: 1500,
      throughput: Math.floor(baselineMiBps / 2)
    };
    expect(getBaselineDiskLimitWarnings(instance, deviceInfo)).toEqual({});
  });

  it('returns no warnings when the instance has no baseline limits', () => {
    const deviceInfo: DeviceInfo = {
      numVolumes: 1,
      volumeSize: 250,
      storageClass: 'standard',
      storageType: StorageType.GP3,
      mountPoints: null,
      diskIops: 80000,
      throughput: 2000
    };
    expect(getBaselineDiskLimitWarnings(awsInstance(), deviceInfo)).toEqual({});
  });
});