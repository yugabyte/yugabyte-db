import {
  forwardRef,
  ReactNode,
  useContext,
  useEffect,
  useImperativeHandle,
  useMemo,
  useRef,
  useState
} from 'react';
import { useQuery } from 'react-query';
import { useTranslation } from 'react-i18next';
import { mui, yba, YBCheckbox, YBHelloBanner, YBTooltip } from '@yugabyte-ui-library/core';
import { ClusterSpec, ClusterSpecClusterType } from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import { CloudType, Region } from '@app/redesign/features/universe/universe-form/utils/dto';
import { api, QUERY_KEY } from '@app/redesign/features/universe/universe-form/utils/api';
import {
  StyledContent,
  StyledEmptyState,
  StyledHeader,
  StyledPanel
} from '../../../../create-universe/components/DefaultComponents';
import {
  CreateUniverseContext,
  StepsRef as CreateUniverseStepsRef
} from '../../../../create-universe/CreateUniverseContext';
import { InstanceSettingsForm } from '../../../../create-universe/steps/hardware-settings/InstanceSettings';
import { ConfigureInstancesModal } from '../../../../create-universe/steps/hardware-settings/ConfigureInstancesModal';
import { ProviderInstanceSummaryCard } from '../../../../create-universe/steps/hardware-settings/ProviderInstanceSummaryCard';
import { InstanceSettingProps } from '../../../../create-universe/steps/hardware-settings/dtos';
import { ProviderType } from '../../../../create-universe/steps/general-settings/dtos';
import { defaultInstanceSettings } from '../../../../create-universe/helpers/instanceByProvider';
import {
  getClusterByType,
  getClusterProviderUuids
} from '../../../../edit-universe/EditUniverseUtils';
import { UniverseProvider } from '../../../../edit-universe/edit-provider/providerEditUtils';
import { ProviderGlyph } from '../../../../edit-universe/edit-provider/ProviderGlyph';
import { RRBreadCrumbs } from '../../ReadReplicaBreadCrumbs';
import {
  AddRRContext,
  AddRRContextMethods,
  AddReadReplicaSteps,
  StepsRef
} from '../../AddReadReplicaContext';
import {
  sumReadReplicaNodeCounts,
  sumReadReplicaNodeCountsByProvider
} from '../../addReadReplicaClusterPayload';
import {
  getDefaultInstanceByProvider,
  getPrimaryInstanceSettings,
  isProviderInstanceReady,
  RRInstanceByProvider
} from '../../rrInstanceByProvider';
import type { RRRegion } from '../../useRRProviderRegions';
import AddIcon from '@app/redesign/assets/add2.svg';
import EditIcon from '@app/redesign/assets/edit-primary.svg';
import CheckIcon from '@app/redesign/assets/check-green.svg';

const { Box, Typography, Link } = mui;
const { YBButton } = yba;

type Props = {
  /** Providers the placement uses, in placement order. */
  placedProviderUuids: string[];
  providers: UniverseProvider[];
  regions: RRRegion[];
  /**
   * Editing a read replica into new clouds: placedProviderUuids holds only the new clouds, the
   * read replica's current hardware is shown beside the form, and finishing the step applies the
   * edit through onApply (with the settings, as the context saves them asynchronously).
   */
  edit?: {
    existingReadReplica: ClusterSpec;
    onApply: (instances: RRInstanceByProvider) => void;
  };
};

/**
 * The create-universe instance form reads its wizard context; a read replica has no masters
 * and overrides the provider and regions, so a fixed stand-in is enough.
 */
const InstanceFormContext = ({ children }: { children: ReactNode }) => (
  <CreateUniverseContext.Provider
    value={
      [
        {
          activeStep: 1,
          generalSettings: { providerConfigurations: [] },
          nodesAvailabilitySettings: { useDedicatedNodes: false },
          resilienceAndRegionsSettings: { regions: [] },
          placementsByProvider: {},
          instanceSettings: defaultInstanceSettings()
        },
        {
          saveInstanceSettings: () => {},
          moveToNextPage: () => {},
          moveToPreviousPage: () => {},
          setActiveStep: () => {}
        }
      ] as any
    }
  >
    {children}
  </CreateUniverseContext.Provider>
);

export const RRMultiProviderInstanceSettings = forwardRef<StepsRef, Props>(
  ({ placedProviderUuids, providers, regions, edit }, forwardRef) => {
    const [
      { universeData, regionsAndAZ, instanceByProvider },
      { moveToNextPage, moveToPreviousPage, saveInstanceByProvider, setActiveStep }
    ] = useContext(AddRRContext) as unknown as AddRRContextMethods;
    const { t } = useTranslation('translation', { keyPrefix: 'readReplica.addRR' });
    const { t: tMulti } = useTranslation('translation', {
      keyPrefix: 'createUniverseV2.instanceSettings.multiProvider'
    });
    const { t: tCommon } = useTranslation('translation', { keyPrefix: 'common' });

    const primary = universeData
      ? getClusterByType(universeData, ClusterSpecClusterType.PRIMARY)
      : undefined;
    const arch = universeData?.info?.arch as InstanceSettingProps['arch'] | undefined;

    const { data: providerList, isLoading: isProvidersLoading } = useQuery(
      QUERY_KEY.getProvidersList,
      api.getProvidersList
    );
    const placedProviders = useMemo(
      (): ProviderType[] =>
        placedProviderUuids.map((uuid) => {
          const listed = providerList?.find((p) => p.uuid === uuid);
          const code = (listed?.code ?? providers.find((p) => p.uuid === uuid)?.code) as CloudType;
          return { ...(listed ?? {}), uuid, code } as ProviderType;
        }),
      [placedProviderUuids, providerList, providers]
    );

    // Instance types are looked up in the zones the read replica uses on each provider.
    const regionsByProvider = useMemo(() => {
      const placed = new Set(
        (regionsAndAZ?.regions ?? []).map((row) => row.regionUuid).filter(Boolean)
      );
      const result: Record<string, Region[]> = {};
      regions.forEach((region) => {
        if (!placed.has(region.uuid)) return;
        (result[region.providerUuid] ??= []).push(region);
      });
      return result;
    }, [regions, regionsAndAZ]);

    const primarySettings = useMemo(
      () =>
        Object.fromEntries(
          placedProviders.map((p) => [
            p.uuid,
            getPrimaryInstanceSettings(primary, p.uuid, p.code, arch)
          ])
        ),
      [placedProviders, primary, arch]
    );

    const instances = useMemo(
      () =>
        getDefaultInstanceByProvider(
          primary,
          placedProviderUuids,
          providers,
          arch,
          instanceByProvider
        ),
      [primary, placedProviderUuids, providers, arch, instanceByProvider]
    );
    // Keep only placed providers, and seed defaults for new ones.
    useEffect(() => {
      const current = instanceByProvider ?? {};
      const same =
        Object.keys(current).length === placedProviderUuids.length &&
        placedProviderUuids.every((uuid) => current[uuid] === instances[uuid]);
      if (!same) saveInstanceByProvider(instances);
    }, [instances, instanceByProvider, placedProviderUuids, saveInstanceByProvider]);

    const codeOf = (uuid: string) => placedProviders.find((p) => p.uuid === uuid)?.code;
    const allReady = placedProviderUuids.every((uuid) =>
      isProviderInstanceReady(instances[uuid], codeOf(uuid))
    );

    const [bannerOpen, setBannerOpen] = useState(true);
    const [modal, setModal] = useState<{ open: boolean; startProviderUuid?: string }>({
      open: false
    });
    // The design opens on the empty state even when every provider defaults to "same as primary":
    // the user confirms each provider in the modal. Coming back to the step keeps the cards.
    const [configured, setConfigured] = useState(
      () =>
        allReady &&
        placedProviderUuids.length > 1 &&
        placedProviderUuids.every((uuid) => !!instanceByProvider?.[uuid])
    );
    const inlineFormRef = useRef<CreateUniverseStepsRef>(null);
    const isSingle = placedProviders.length === 1;
    const single = isSingle ? placedProviders[0] : undefined;
    const singleIsNew =
      !!single && (!!edit || !providers.find((provider) => provider.uuid === single.uuid)?.inUse);

    const saveInstance = (
      uuid: string,
      inheritPrimaryInstance: boolean,
      settings: InstanceSettingProps
    ) => {
      const next = { ...instances, [uuid]: { inheritPrimaryInstance, settings } };
      saveInstanceByProvider(next);
      return next;
    };
    // The inline form is embedded, so it doesn't persist itself; keep what was typed when the
    // user leaves without Next (Back, or the badge's Edit link).
    const keepInlineValues = () => {
      if (!single || instances[single.uuid]?.inheritPrimaryInstance) return;
      const values = inlineFormRef.current?.getValues?.() as InstanceSettingProps | undefined;
      if (values) saveInstance(single.uuid, false, values);
    };
    const finish = (next: RRInstanceByProvider) => (edit ? edit.onApply(next) : moveToNextPage());

    useImperativeHandle(
      forwardRef,
      () => ({
        onNext: async () => {
          if (single) {
            if (instances[single.uuid]?.inheritPrimaryInstance) {
              finish(instances);
              return;
            }
            // The form's onValidated saves the settings and moves on.
            await inlineFormRef.current?.onNext();
            return;
          }
          if (configured && allReady) finish(instances);
        },
        onPrev: () => {
          keepInlineValues();
          moveToPreviousPage();
        }
      }),
      [single, instances, configured, allReady, finish, keepInlineValues, moveToPreviousPage]
    );

    const totalNodes = regionsAndAZ ? sumReadReplicaNodeCounts(regionsAndAZ) : 0;
    // Same wording as the single-provider step and the Placement step.
    const useDedicatedNodes = Boolean(primary?.node_spec?.dedicated_nodes);
    const isK8s = placedProviders.some((p) => p.code === CloudType.kubernetes);
    const nodesLabelKey = useDedicatedNodes
      ? isK8s
        ? 'totalTServerPods'
        : 'totalTServerNodes'
      : isK8s
        ? 'totalPods'
        : 'totalNodes';
    const countsByProvider = regionsAndAZ
      ? sumReadReplicaNodeCountsByProvider(regionsAndAZ)
      : new Map<string, number>();

    const nodesBadge = (
      <Box
        data-testid="rr-multi-instance-total-nodes"
        sx={{
          display: 'inline-flex',
          alignItems: 'center',
          gap: '16px',
          border: '1px solid #D7DEE4',
          borderRadius: '8px',
          px: '16px',
          py: '10px',
          width: 'fit-content',
          backgroundColor: '#fff'
        }}
      >
        <Typography sx={{ fontSize: '13px', fontWeight: 500, color: '#0B1117', whiteSpace: 'pre' }}>
          {`${t(nodesLabelKey)}  ${isSingle ? '' : totalNodes}`}
        </Typography>
        {!isSingle && (
          <Box sx={{ width: '1px', height: '16px', backgroundColor: '#D7DEE4' }} aria-hidden />
        )}
        {placedProviders.map((provider, index) => (
          <Box
            key={provider.uuid}
            sx={{ display: 'inline-flex', alignItems: 'center', gap: '8px' }}
          >
            {index > 0 && (
              <Typography sx={{ fontSize: '11.5px', fontWeight: 500, color: '#6D7C88' }}>
                +
              </Typography>
            )}
            <ProviderGlyph code={provider.code} />
            <Typography sx={{ fontSize: '13px', fontWeight: 500, color: '#0B1117' }}>
              {countsByProvider.get(provider.uuid) ?? 0}
            </Typography>
          </Box>
        ))}
        <Box sx={{ width: '1px', height: '16px', backgroundColor: '#D7DEE4' }} aria-hidden />
        <Link
          component="button"
          type="button"
          underline="always"
          onClick={() => {
            keepInlineValues();
            setActiveStep(AddReadReplicaSteps.REGIONS_AND_AZ);
          }}
          sx={{ fontSize: '11.5px', fontWeight: 600, color: '#2B59C3', cursor: 'pointer' }}
        >
          {tCommon('edit')}
        </Link>
      </Box>
    );

    const sameAsPrimaryCheckbox = (provider: ProviderType) => {
      const canInherit = !!primarySettings[provider.uuid];
      const checked = !!instances[provider.uuid]?.inheritPrimaryInstance;
      return (
        <YBTooltip title={canInherit ? '' : t('multiProvider.sameAsPrimaryUnavailable')}>
          <span style={{ width: 'fit-content' }}>
            <YBCheckbox
              label={t('multiProvider.sameAsPrimary')}
              checked={checked}
              disabled={!canInherit}
              onChange={(_, value) =>
                saveInstance(
                  provider.uuid,
                  value,
                  (value && primarySettings[provider.uuid]) || instances[provider.uuid].settings
                )
              }
              size="large"
              dataTestId={`rr-same-as-primary-${provider.uuid}`}
            />
          </span>
        </YBTooltip>
      );
    };

    const renderSingle = (provider: ProviderType) => {
      const inherits = !!instances[provider.uuid]?.inheritPrimaryInstance;
      return (
        <>
          {singleIsNew && (
            <YBHelloBanner
              title={t('multiProvider.newProviderBannerTitle')}
              subTitle={t('multiProvider.newProviderBannerBody', {
                provider: provider.name ?? (provider.code ?? '').toUpperCase()
              })}
              showBanner={bannerOpen}
              setShowBanner={setBannerOpen}
            />
          )}
          {sameAsPrimaryCheckbox(provider)}
          {isProvidersLoading ? null : (
            <InstanceFormContext>
              <InstanceSettingsForm
                key={`${provider.uuid}-${inherits}`}
                ref={inlineFormRef}
                embedded
                lockArch
                hideSpotInstance
                disableTserverFields={inherits}
                providerOverride={provider}
                regionsOverride={regionsByProvider[provider.uuid] ?? []}
                formDefaults={instances[provider.uuid]?.settings ?? defaultInstanceSettings()}
                onValidated={(data) => finish(saveInstance(provider.uuid, inherits, data))}
              />
            </InstanceFormContext>
          )}
        </>
      );
    };

    const renderMulti = () => (
      <>
        {!configured && (
          <YBHelloBanner
            title={tMulti('capacityBannerTitle')}
            subTitle={tMulti('capacityBannerBody')}
            showBanner={bannerOpen}
            setShowBanner={setBannerOpen}
          />
        )}
        {configured && allReady ? (
          <>
            <Box sx={{ display: 'flex', alignItems: 'center', gap: '8px' }}>
              <Box component="span" sx={{ display: 'inline-flex', width: 24, height: 24 }}>
                <CheckIcon />
              </Box>
              <Typography sx={{ fontSize: '13px', fontWeight: 500, color: '#097345' }}>
                {tMulti('aligned')}
              </Typography>
            </Box>
            {placedProviders.map((provider) => (
              <Box
                key={provider.uuid}
                onClick={() => setModal({ open: true, startProviderUuid: provider.uuid })}
                sx={{ cursor: 'pointer' }}
              >
                <ProviderInstanceSummaryCard
                  provider={provider}
                  settings={instances[provider.uuid]?.settings ?? defaultInstanceSettings()}
                />
              </Box>
            ))}
          </>
        ) : (
          <StyledEmptyState data-testid="rr-instance-empty" sx={{ gap: '16px' }}>
            <Typography sx={{ fontSize: '13px', color: '#4E5F6D', textAlign: 'center' }}>
              {t('multiProvider.configureEmpty')}
            </Typography>
            <YBButton
              variant="secondary"
              size="medium"
              startIcon={<AddIcon />}
              disabled={isProvidersLoading}
              onClick={() => setModal({ open: true })}
              dataTestId="rr-configure-instance"
            >
              {tMulti('configureInstance')}
            </YBButton>
          </StyledEmptyState>
        )}
        <InstanceFormContext>
          <ConfigureInstancesModal
            open={modal.open}
            title={t('multiProvider.modalTitle')}
            lockArch
            hideSpotInstance
            providers={placedProviders}
            regionsByProvider={regionsByProvider}
            initialByProvider={Object.fromEntries(
              placedProviders.map((p) => [p.uuid, instances[p.uuid]?.settings])
            )}
            viewMode="tserverOnly"
            startProviderUuid={modal.startProviderUuid}
            onClose={() => setModal((prev) => ({ ...prev, open: false }))}
            sameAsPrimary={{
              label: t('multiProvider.sameAsPrimary'),
              disabledTooltip: t('multiProvider.sameAsPrimaryUnavailable'),
              initial: Object.fromEntries(
                placedProviders.map((p) => [p.uuid, !!instances[p.uuid]?.inheritPrimaryInstance])
              ),
              primarySettings
            }}
            onCommit={(draft, inherit = {}) => {
              const next: RRInstanceByProvider = Object.fromEntries(
                placedProviders.map((p) => [
                  p.uuid,
                  {
                    inheritPrimaryInstance: !!inherit[p.uuid],
                    settings: draft[p.uuid] ?? instances[p.uuid].settings
                  }
                ])
              );
              saveInstanceByProvider(next);
              setConfigured(true);
            }}
          />
        </InstanceFormContext>
      </>
    );

    const existingInstances = useMemo(() => {
      if (!edit) return [];
      return getClusterProviderUuids(edit.existingReadReplica).flatMap((uuid) => {
        const listed = providerList?.find((p) => p.uuid === uuid);
        const code = (listed?.code ?? providers.find((p) => p.uuid === uuid)?.code) as CloudType;
        const settings = getPrimaryInstanceSettings(edit.existingReadReplica, uuid, code, arch);
        return settings
          ? [{ provider: { ...(listed ?? {}), uuid, code } as ProviderType, settings }]
          : [];
      });
    }, [edit, providerList, providers, arch]);
    const [existingOpen, setExistingOpen] = useState(true);

    const existingPanel = edit && existingInstances.length > 0 && (
      <StyledPanel
        data-testid="rr-existing-instance"
        sx={{ width: '344px', flexShrink: 0, height: 'fit-content' }}
      >
        <Box
          component="button"
          type="button"
          aria-expanded={existingOpen}
          onClick={() => setExistingOpen((v) => !v)}
          sx={{
            display: 'flex',
            alignItems: 'center',
            justifyContent: 'space-between',
            width: '100%',
            height: '64px',
            px: '16px',
            background: 'none',
            border: 'none',
            cursor: 'pointer',
            fontFamily: 'inherit'
          }}
        >
          <StyledHeader sx={{ p: 0 }}>{t('multiProvider.existingInstance')}</StyledHeader>
          <Box
            component="span"
            aria-hidden
            sx={{ transform: existingOpen ? 'none' : 'rotate(180deg)', fontSize: '10px' }}
          >
            {'\u25B2'}
          </Box>
        </Box>
        {existingOpen && (
          <Box sx={{ display: 'flex', flexDirection: 'column', gap: '16px', p: '0 16px 16px' }}>
            {existingInstances.map(({ provider, settings }) => (
              <ProviderInstanceSummaryCard
                key={provider.uuid}
                provider={provider}
                settings={settings}
              />
            ))}
          </Box>
        )}
      </StyledPanel>
    );

    return (
      <Box sx={{ display: 'flex', flexDirection: 'column', gap: '24px' }}>
        <RRBreadCrumbs groupTitle={t('hardware')} subTitle={t('instanceSettings')} />
        <Box sx={{ display: 'flex', gap: '16px', alignItems: 'flex-start' }}>
          <StyledPanel sx={{ flex: 1, minWidth: 0 }}>
            <Box
              sx={{
                display: 'flex',
                alignItems: 'center',
                justifyContent: 'space-between',
                height: '64px',
                px: '24px'
              }}
            >
              <StyledHeader sx={{ p: 0 }}>
                {singleIsNew ? t('multiProvider.newInstance') : t('rrInstance')}
              </StyledHeader>
              {!isSingle && configured && allReady && (
                <YBButton
                  variant="ghost"
                  size="medium"
                  startIcon={<EditIcon />}
                  onClick={() => setModal({ open: true })}
                  dataTestId="rr-edit-instances"
                >
                  {tCommon('edit')}
                </YBButton>
              )}
            </Box>
            <StyledContent sx={{ gap: '24px' }}>
              {nodesBadge}
              {single ? renderSingle(single) : renderMulti()}
            </StyledContent>
          </StyledPanel>
          {existingPanel}
        </Box>
      </Box>
    );
  }
);

RRMultiProviderInstanceSettings.displayName = 'RRMultiProviderInstanceSettings';
