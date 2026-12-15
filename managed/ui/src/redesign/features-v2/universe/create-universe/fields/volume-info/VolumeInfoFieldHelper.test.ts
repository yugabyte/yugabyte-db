import { describe, expect, it } from 'vitest';
import {
  CloudType,
  DeviceInfo,
  InstanceType,
  StorageType
} from '@app/redesign/features/universe/universe-form/utils/dto';
import { getBaselineDiskLimitWarnings } from './VolumeInfoFieldHelper';

const instanceFor = (
  providerCode: CloudType,
  baseline?: { iops?: number; throughputMBps?: number }
): InstanceType =>
  ({
    providerCode,
    instanceTypeCode: 'test-instance',
    instanceTypeDetails: {
      tenancy: 'Shared',
      volumeDetailsList: [{ volumeSizeGB: 250, volumeType: 'EBS', mountPath: '' }],
      baselineDiskLimits: baseline
        ? [{ storageType: null, iops: baseline.iops, throughputMBps: baseline.throughputMBps }]
        : undefined
    }
  }) as InstanceType;

const awsInstance = (baseline?: { iops?: number; throughputMBps?: number }) =>
  instanceFor(CloudType.aws, baseline);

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
    // One data volume plus the root volume.
    expect(warnings.iops).toEqual({ requested: 10000, baseline: 4000 });
    expect(warnings.throughput?.requested).toBe(400);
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
      diskIops: 1000,
      throughput: Math.floor(baselineMiBps / 3)
    };
    expect(getBaselineDiskLimitWarnings(instance, deviceInfo)).toEqual({});
  });

  it('counts the AWS root volume toward the totals', () => {
    const instance = awsInstance({ iops: 4000, throughputMBps: 81.25 });
    const deviceInfo: DeviceInfo = {
      numVolumes: 1,
      volumeSize: 250,
      storageClass: 'standard',
      storageType: StorageType.GP3,
      mountPoints: null,
      diskIops: 3000,
      throughput: 50
    };
    const warnings = getBaselineDiskLimitWarnings(instance, deviceInfo);
    // 3000 IOPS and 50 MiB/s are each within baseline for one volume, but not for two.
    expect(warnings.iops).toEqual({ requested: 6000, baseline: 4000 });
    expect(warnings.throughput?.requested).toBe(100);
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

  it.each([
    [CloudType.azu, StorageType.PremiumV2_LRS],
    [CloudType.azu, StorageType.UltraSSD_LRS],
    [CloudType.gcp, StorageType.Hyperdisk_Balanced]
  ])('compares %s %s throughput in MB/s without MiB conversion', (providerCode, storageType) => {
    const instance = instanceFor(providerCode, { throughputMBps: 125 });
    const deviceInfo = (throughput: number): DeviceInfo => ({
      numVolumes: 1,
      volumeSize: 250,
      storageClass: 'standard',
      storageType,
      mountPoints: null,
      diskIops: null,
      throughput
    });
    // 122 MB/s is above the MiB-converted baseline (~119.2) but within 125 MB/s.
    expect(getBaselineDiskLimitWarnings(instance, deviceInfo(122)).throughput).toBeUndefined();
    expect(getBaselineDiskLimitWarnings(instance, deviceInfo(130)).throughput).toEqual({
      requested: 130,
      baseline: 125
    });
  });
});
