import { createContext, useContext, useEffect } from 'react';
import { useQuery } from 'react-query';
import { Trans, useTranslation } from 'react-i18next';
import { useFormContext } from 'react-hook-form';
import { AlertVariant, mui, YBAlert, YBButton } from '@yugabyte-ui-library/core';
import { QUERY_KEY, api } from '@app/redesign/features/universe/universe-form/utils/api';
import {
  InstanceType,
  Placement,
  Region
} from '@app/redesign/features/universe/universe-form/utils/dto';
import { useGetZones } from '../fields/instance-type/InstanceTypeFieldHelper';
import { useRuntimeConfigValues } from './utils';
import { ArchitectureType } from './constants';
import { CloudType } from '@app/redesign/features/universe/universe-form/utils/dto';
import { ProviderType } from '../steps/general-settings/dtos';
import { InstanceSettingProps } from '../steps/hardware-settings/dtos';
import {
  Banner,
  CapacityGroup,
  FIELD_TOLERANCE,
  GROUP_FIELDS,
  InlineMessage,
  ProviderCapacity,
  Range,
  CapacityField,
  buildInlineMessage,
  totalVolumeGb
} from './crossProviderValidation';
import AlertIcon from '@app/redesign/assets/alert-solid.svg';

const { Box } = mui;

const PROVIDER_NAMES: Record<string, string> = {
  aws: 'AWS',
  azu: 'Azure',
  gcp: 'GCP',
  kubernetes: 'Kubernetes',
  onprem: 'On-premises'
};
export const providerName = (code: string) => PROVIDER_NAMES[code] ?? code.toUpperCase();

export type InstanceCatalog = Record<string, InstanceType[]>;

/** Headless: fetches (through the same react-query key InstanceTypeField uses) a provider's instance types. */
export const InstanceCatalogLoader = ({
  provider,
  regions,
  cpuArch,
  onLoaded
}: {
  provider: ProviderType;
  regions: Region[];
  cpuArch: ArchitectureType | null;
  onLoaded: (uuid: string, types: InstanceType[]) => void;
}) => {
  const { zones, isLoadingZones } = useGetZones(provider, regions);
  const zoneNames = zones.map((zone: Placement) => zone.name);
  const { osPatchingEnabled } = useRuntimeConfigValues(provider.uuid);
  const { data } = useQuery(
    [
      QUERY_KEY.getInstanceTypes,
      provider.uuid,
      JSON.stringify(zoneNames),
      osPatchingEnabled ? cpuArch : null
    ],
    () => api.getInstanceTypes(provider.uuid, zoneNames, osPatchingEnabled ? cpuArch : null),
    { enabled: zoneNames.length > 0 && !isLoadingZones, refetchOnWindowFocus: false }
  );
  useEffect(() => {
    if (data) onLoaded(provider.uuid, data);
    // eslint-disable-next-line react-hooks/exhaustive-deps -- report when the fetched list changes
  }, [data]);
  return null;
};

type Device = InstanceSettingProps['deviceInfo'] | undefined;
const sameDevice = (a: Device, b: Device) => totalVolumeGb(a) === totalVolumeGb(b);

/**
 * Reduce one provider's settings to comparable numbers. `baseline` is the form's values just before
 * the user first touched this provider (autofill included); groups that differ from it count as
 * edited. Omit it to treat nothing as edited.
 */
export const toProviderCapacity = (
  provider: ProviderType,
  settings: InstanceSettingProps | undefined,
  baseline: InstanceSettingProps | undefined,
  catalog: InstanceCatalog,
  master: boolean
): ProviderCapacity => {
  const pick = (s?: InstanceSettingProps) => {
    const device = master ? s?.masterDeviceInfo : s?.deviceInfo;
    const k8sSpec = master ? s?.masterK8SNodeResourceSpec : s?.tserverK8SNodeResourceSpec;
    const code = master ? s?.masterInstanceType : s?.instanceType;
    const type = catalog[provider.uuid]?.find((i) => i.instanceTypeCode === code);
    return {
      code,
      device,
      cores: k8sSpec?.cpuCoreCount ?? type?.numCores ?? null,
      ram: k8sSpec?.memoryGib ?? type?.memSizeGB ?? null
    };
  };
  const now = pick(settings);
  const before = baseline ? pick(baseline) : undefined;
  const edited = baseline
    ? {
        instance:
          now.code !== before?.code || now.cores !== before?.cores || now.ram !== before?.ram,
        volume: !sameDevice(now.device, before?.device),
        iops: now.device?.diskIops !== before?.device?.diskIops,
        throughput: now.device?.throughput !== before?.device?.throughput
      }
    : {};
  // GCP master IOPS/throughput follow the tserver value and have no control in the master form, so a
  // value the user can't see or change must not fail the check.
  const ioHidden = master && provider.code === CloudType.gcp;
  return {
    uuid: provider.uuid,
    code: provider.code,
    cores: now.cores,
    ram: now.ram,
    volume: totalVolumeGb(now.device),
    iops: ioHidden ? null : (now.device?.diskIops ?? null),
    throughput: ioHidden ? null : (now.device?.throughput ?? null),
    edited
  };
};

const formatRange = (r: Range) => (r.min === r.max ? `${r.min}` : `${r.min}\u2013${r.max}`);

const KEY = 'createUniverseV2.instanceSettings.multiProvider.crossProvider';

// An unknown value (e.g. instance type missing from the loaded catalog) must not render as blank.
const withPlaceholders = (values: Record<string, number | null | undefined>) =>
  Object.fromEntries(Object.entries(values).map(([k, v]) => [k, v ?? '?']));

export const CrossProviderBanner = ({ banner }: { banner: Banner | null }) => {
  const { t } = useTranslation();
  if (!banner) return null;
  return (
    <YBAlert
      open
      variant={AlertVariant.Warning}
      dataTestId="cross-provider-banner"
      icon={
        <Box sx={{ width: 24, height: 24, flexShrink: 0, '& svg': { width: 24, height: 24 } }}>
          <AlertIcon />
        </Box>
      }
      // Top-align the icon with the title and drop the library's default text indent (Figma: 8px gap).
      {...({
        sx: {
          alignItems: 'flex-start',
          gap: '8px',
          '& > :last-child': { p: '4px 0', m: 0, flex: 1 }
        }
      } as object)}
      text={
        <Box>
          <b>{t(`${KEY}.bannerTitle`)}</b>
          {banner.groups.map((group, i) => (
            <span key={group}>
              {' '}
              {t(`${KEY}.${i === 0 ? 'rule' : 'ruleShort'}.${group}`, {
                percent: FIELD_TOLERANCE[GROUP_FIELDS[group][0]] * 100
              })}
            </span>
          ))}
          <Box sx={{ mt: '16px' }}>
            {banner.rows.map((row) => (
              <Box key={row.uuid} sx={{ fontWeight: row.match ? 400 : 600 }}>
                <Box component="span" sx={{ display: 'inline-block', width: '16px' }}>
                  {row.match ? '=' : '\u2260'}
                </Box>
                {providerName(row.code)} {'\u2014'}{' '}
                {banner.groups
                  .map((group) => t(`${KEY}.value.${group}`, withPlaceholders(row.values)))
                  .join(', ')}
              </Box>
            ))}
          </Box>
        </Box>
      }
    />
  );
};

export interface CrossProviderContextValue {
  capacities: ProviderCapacity[];
  providerUuid: string;
  /** Saved values for the active provider, restored by "Undo this change". */
  committed?: InstanceSettingProps;
}

export const CrossProviderContext = createContext<CrossProviderContextValue | null>(null);

type DeviceKey = keyof NonNullable<InstanceSettingProps['deviceInfo']>;

/** What "Undo this change" restores per group; device groups restore only their own sub-fields. */
const UNDO_FIELDS = (
  master: boolean
): Record<CapacityGroup, { fields: Array<keyof InstanceSettingProps>; device: DeviceKey[] }> => ({
  instance: {
    fields: master
      ? ['masterInstanceType', 'masterK8SNodeResourceSpec']
      : ['instanceType', 'tserverK8SNodeResourceSpec'],
    device: []
  },
  volume: { fields: [], device: ['numVolumes', 'volumeSize'] },
  iops: { fields: [], device: ['diskIops'] },
  throughput: { fields: [], device: ['throughput'] }
});

const InlineLine = ({
  group,
  message,
  master
}: {
  group: CapacityGroup;
  message: InlineMessage;
  master: boolean;
}) => {
  const { t } = useTranslation();
  const ctx = useContext(CrossProviderContext);
  const { setValue, getValues } = useFormContext<InstanceSettingProps>();
  const peers = message.peers.map((p) => providerName(p.code)).join(t(`${KEY}.inline.and`));
  const range = GROUP_FIELDS[group]
    .map((f: CapacityField) => {
      const r = message.ranges[f];
      return r ? t(`${KEY}.range.${f}`, { range: formatRange(r) }) : null;
    })
    .filter(Boolean)
    .join(', ');
  // Without a computable range, fall back to the plain statement.
  const tr = (k: string) => `${KEY}.inline.${group}.${k}`;
  const showUndo = message.kind === 'odd' && !!ctx?.committed;

  const undo = () => {
    const saved = ctx!.committed!;
    const { fields, device } = UNDO_FIELDS(master)[group];
    fields.forEach((field) =>
      setValue(field, saved[field] as never, { shouldValidate: true, shouldDirty: true })
    );
    if (!device.length) return;
    const deviceField = master ? 'masterDeviceInfo' : 'deviceInfo';
    const savedDevice = saved[deviceField];
    if (!savedDevice) return;
    // Keep the other device fields the user changed (volume vs IOPS vs throughput are separate groups).
    const restored = Object.fromEntries(device.map((key) => [key, savedDevice[key]]));
    setValue(deviceField, { ...getValues(deviceField), ...restored } as never, {
      shouldValidate: true,
      shouldDirty: true
    });
  };

  return (
    <Box
      sx={{
        display: 'flex',
        gap: '4px',
        px: '2px',
        mt: '8px',
        color: '#6D7C88',
        fontSize: '11.5px',
        lineHeight: '16px'
      }}
    >
      <Box sx={{ width: 14, height: 14, flexShrink: 0, '& svg': { width: 14, height: 14 } }}>
        <AlertIcon />
      </Box>
      <Box data-testid={`cross-provider-inline-${group}`}>
        {message.kind === 'noAgreement' ? (
          t(tr('noAgreement'))
        ) : (
          <>
            {message.kind === 'odd' && <div>{t(tr('odd'), { peers })}</div>}
            {message.kind === 'hint' &&
              (range ? (
                <Trans i18nKey={tr('hint')} values={{ range, peers }} components={{ b: <b /> }} />
              ) : (
                // Peers leave no common range: say only that this provider is out of band with them.
                <div>{t(tr('odd'), { peers })}</div>
              ))}
            {range && message.kind === 'odd' && (
              <div>
                <Trans
                  i18nKey={tr('oddAction')}
                  values={{ range, peers }}
                  components={{ b: <b /> }}
                />{' '}
                {showUndo && (
                  <YBButton
                    variant="ghost"
                    size="small"
                    dataTestId={`cross-provider-undo-${group}`}
                    onClick={undo}
                    sx={{
                      fontWeight: 600,
                      fontSize: '11.5px',
                      color: '#2B59C3',
                      minWidth: 0,
                      p: 0
                    }}
                  >
                    {t(`${KEY}.inline.undo`)}
                  </YBButton>
                )}
              </div>
            )}
          </>
        )}
      </Box>
    </Box>
  );
};

/** Renders inside the instance form; nothing when there is no cross-provider context or no issue. */
export const InlineCapacityMessage = ({
  groups,
  isMaster = false
}: {
  groups: CapacityGroup[];
  isMaster?: boolean;
}) => {
  const ctx = useContext(CrossProviderContext);
  if (!ctx) return null;
  return (
    <>
      {groups.map((group) => {
        const message = buildInlineMessage(ctx.capacities, ctx.providerUuid, group);
        return message ? (
          <InlineLine key={group} group={group} message={message} master={isMaster} />
        ) : null;
      })}
    </>
  );
};
