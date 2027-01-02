import { toProviderCapacity } from './CrossProviderCapacity';
import { ProviderType } from '../steps/general-settings/dtos';
import { InstanceSettingProps } from '../steps/hardware-settings/dtos';

vi.mock('react-i18next', () => ({
  useTranslation: () => ({ t: (key: string) => key }),
  Trans: () => null
}));

const provider = (code: string) => ({ uuid: code, code }) as ProviderType;
const device = (diskIops: number | null, volumeSize = 100) => ({
  numVolumes: 1,
  volumeSize,
  diskIops,
  throughput: diskIops
});
const settings = (masterIops: number | null, volumeSize = 100) =>
  ({
    deviceInfo: device(3000, volumeSize),
    masterDeviceInfo: device(masterIops, volumeSize)
  }) as unknown as InstanceSettingProps;

describe('toProviderCapacity', () => {
  it('ignores GCP master IOPS/throughput, which the master form cannot change', () => {
    const gcp = toProviderCapacity(provider('gcp'), settings(6000), undefined, {}, true);
    expect(gcp.iops).toBeNull();
    expect(gcp.throughput).toBeNull();
    const aws = toProviderCapacity(provider('aws'), settings(6000), undefined, {}, true);
    expect(aws.iops).toBe(6000);
    const gcpTserver = toProviderCapacity(provider('gcp'), settings(6000), undefined, {}, false);
    expect(gcpTserver.iops).toBe(3000);
  });

  it('marks only the groups that differ from the baseline as edited', () => {
    const baseline = settings(3000);
    const capacity = toProviderCapacity(provider('aws'), settings(3000, 200), baseline, {}, false);
    expect(capacity.edited).toMatchObject({ volume: true, iops: false, instance: false });
  });
});
