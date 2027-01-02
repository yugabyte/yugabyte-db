import {
  forwardRef,
  useCallback,
  useContext,
  useEffect,
  useImperativeHandle,
  useMemo,
  useRef,
  useState,
  type ReactNode
} from 'react';
import { useForm, FormProvider, useFieldArray, useWatch } from 'react-hook-form';
import { yupResolver } from '@hookform/resolvers/yup';
import { useTranslation, Trans } from 'react-i18next';
import { isEqual, omit } from 'lodash';
import { IconButton } from '@material-ui/core';
import CloseRounded from '@app/redesign/assets/close-large.svg';
import {
  mui,
  YBMaps,
  YBMapMarker,
  MarkerType,
  MapLegend,
  MapLegendItem,
  useGetMapIcons,
  YBButton
} from '@yugabyte-ui-library/core';
import {
  ClusterSpecClusterType,
  UniverseRespResponse
} from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import { CloudType, Region } from '@app/redesign/features/universe/universe-form/utils/dto';
import { getClusterByType } from '../../../../edit-universe/EditUniverseUtils';
import { getClusterPlacementClouds } from '@app/redesign/utils/universeUtils';
import { ProviderGlyph } from '../../../../edit-universe/edit-provider/ProviderGlyph';
import { UniverseProvider } from '../../../../edit-universe/edit-provider/providerEditUtils';
import { useRRProviderRegions } from '../../useRRProviderRegions';
import { getPlacedProviderUuids, getProvidersAddedByEdit } from '../../rrInstanceByProvider';
import { RRBreadCrumbs } from '../../ReadReplicaBreadCrumbs';
import {
  StepsRef,
  AddRRContext,
  AddRRContextMethods,
  AddReadReplicaSteps
} from '../../AddReadReplicaContext';
import InfoIcon from '@app/redesign/assets/book_open_blue.svg';
import AddIcon from '@app/redesign/assets/add2.svg';
import {
  getDefaultRRRegionsAndAZ,
  getEmptyRRPlacementRegion,
  RRRegionsAndAZFormValues
} from './dtos';
import { RRRegionsAndAZValidationSchema } from './ValidationSchema';
import { RRRegionCard } from './RRRegionCard';
import { NodeInstanceDetails } from '@app/redesign/features-v2/universe/geo-partition/add/NodeInstanceDetails';
import {
  sumReadReplicaNodeCounts,
  sumReadReplicaNodeCountsByProvider
} from '../../addReadReplicaClusterPayload';
import { useSubmitReadReplica } from '../../useSubmitReadReplica';
import { useYBToast } from '@app/redesign/features-v2/universe/create-universe/helpers/ToastUtils';

const { Box, styled, Typography } = mui;

const StyledOuterPanel = styled('div')(({ theme }) => ({
  width: '100%',
  maxWidth: '720px',
  minWidth: 0,
  boxSizing: 'border-box',
  borderRadius: '8px',
  border: `1px solid ${theme.palette.grey[200]}`,
  overflow: 'hidden',
  backgroundColor: theme.palette.common.white
}));

const StyledPanelHeader = styled('div')(({ theme }) => ({
  display: 'flex',
  alignItems: 'center',
  padding: theme.spacing(3),
  backgroundColor: theme.palette.common.white
}));

const StyledBanner = styled(Box)(({ theme }) => ({
  padding: `${theme.spacing(2)} ${theme.spacing(3)}`,
  display: 'flex',
  alignItems: 'center',
  gap: theme.spacing(2),
  borderRadius: '8px',
  border: `1px solid #CBCCFB`,
  backgroundColor: theme.palette.common.white,
  color: theme.palette.grey[700],
  position: 'relative',
  '& a': {
    color: theme.palette.primary[600],
    textDecoration: 'underline'
  }
}));

type MapPin = { key: string; lat: number; lng: number; name: string };

export function getPrimaryMapPins(
  universeData: UniverseRespResponse | undefined,
  providerRegions: Region[]
): MapPin[] {
  if (!universeData) return [];
  const primary = getClusterByType(universeData, ClusterSpecClusterType.PRIMARY);
  const regionList = getClusterPlacementClouds(primary).flatMap((cloud) => cloud.region_list ?? []);
  if (!regionList?.length) return [];
  const byUuid = new Map(providerRegions.map((r) => [r.uuid, r]));
  const out: MapPin[] = [];
  regionList.forEach((pr) => {
    if (!pr.uuid) return;
    const meta = byUuid.get(pr.uuid);
    if (!meta || meta.latitude === null || meta.longitude === null) return;
    out.push({
      key: `primary-${pr.uuid}`,
      lat: meta.latitude,
      lng: meta.longitude,
      name: meta.name ?? pr.name ?? ''
    });
  });
  return out;
}

/** Map legend marker followed by the logos of the providers it covers. */
export const LegendIcon = ({
  marker,
  codes
}: {
  marker: ReactNode;
  codes: (string | undefined)[];
}) => (
  <Box component="span" sx={{ display: 'inline-flex', alignItems: 'center', gap: 0.5 }}>
    {marker}
    {[...new Set(codes.filter((c): c is string => !!c))].map((code) => (
      <ProviderGlyph key={code} code={code} size={14} />
    ))}
  </Box>
);

function RRPlacementMap({
  universeData,
  providerRegions,
  providers = [],
  isMultiProvider = false
}: {
  universeData?: UniverseRespResponse;
  providerRegions: Region[];
  providers?: UniverseProvider[];
  isMultiProvider?: boolean;
}) {
  const { t } = useTranslation('translation', { keyPrefix: 'readReplica.addRR' });
  const watchRegions = useWatch({ name: 'regions' }) as
    | RRRegionsAndAZFormValues['regions']
    | undefined;
  const primaryIcon = useGetMapIcons({ type: MarkerType.REGION_SELECTED });
  const rrIcon = useGetMapIcons({ type: MarkerType.READ_REPLICA });
  const readReplicaCluster = universeData
    ? getClusterByType(universeData, ClusterSpecClusterType.ASYNC)
    : undefined;
  const primaryPins = useMemo(
    () => getPrimaryMapPins(universeData, providerRegions),
    [universeData, providerRegions]
  );

  const draftRrPins = useMemo(() => {
    const list: MapPin[] = [];
    (watchRegions ?? []).forEach((row, idx) => {
      if (!row?.regionUuid) return;
      const r = providerRegions.find((x) => x.uuid === row.regionUuid);
      if (!r || r.latitude === null || r.longitude === null) return;
      list.push({
        key: `rr-draft-${idx}-${row.regionUuid}`,
        lat: r.latitude,
        lng: r.longitude,
        name: r.name
      });
    });
    return list;
  }, [watchRegions, providerRegions]);

  const coordinates = useMemo(() => {
    const all = [...primaryPins, ...draftRrPins];
    if (!all.length) {
      return [
        [0, 0],
        [0, 0]
      ] as [number, number][];
    }
    if (all.length === 1) {
      return [
        [all[0].lat, all[0].lng],
        [all[0].lat, all[0].lng]
      ] as [number, number][];
    }
    return all.map((p) => [p.lat, p.lng] as [number, number]);
  }, [primaryPins, draftRrPins]);

  return (
    <Box sx={{ width: '100%', minWidth: 0, display: 'flex', flexDirection: 'column', gap: '16px' }}>
      <YBMaps
        mapHeight={362}
        dataTestId="yb-maps-rr-regions-az"
        coordinates={coordinates}
        initialBounds={undefined}
        mapContainerProps={{
          scrollWheelZoom: false,
          zoom: 2,
          center: [0, 0]
        }}
        showBoundaries={false}
      >
        {
          primaryPins.map((p) => (
            <YBMapMarker
              key={p.key}
              position={[p.lat, p.lng]}
              type={MarkerType.REGION_SELECTED}
              tooltip={<>{p.name}</>}
            />
          )) as unknown as any
        }
        {
          draftRrPins.map((p) => (
            <YBMapMarker
              key={p.key}
              position={[p.lat, p.lng]}
              type={MarkerType.READ_REPLICA}
              tooltip={<>{p.name}</>}
            />
          )) as unknown as any
        }
        <MapLegend
          mapLegendItems={
            [
              <MapLegendItem
                key="primary-legend"
                icon={
                  <LegendIcon
                    marker={primaryIcon.normal}
                    codes={
                      isMultiProvider ? providers.filter((p) => p.inUse).map((p) => p.code) : []
                    }
                  />
                }
                label={t('legendPrimaryCluster')}
              />,
              <MapLegendItem
                key="rr-legend"
                icon={
                  <LegendIcon
                    marker={rrIcon.normal}
                    codes={
                      isMultiProvider
                        ? (watchRegions ?? []).map(
                            (row) => providers.find((p) => p.uuid === row?.providerUuid)?.code
                          )
                        : []
                    }
                  />
                }
                label={t('legendReadReplica')}
              />
            ] as any
          }
        />
      </YBMaps>
      {readReplicaCluster && <NodeInstanceDetails cluster={readReplicaCluster} />}
    </Box>
  );
}

export const RRRegionsAndAZ = forwardRef<StepsRef>((_, ref) => {
  const [rrContext, rrMethods] = useContext(AddRRContext) as unknown as AddRRContextMethods;
  const {
    regionsAndAZ,
    regionsAndAZBaseline,
    readReplicaPlacementFromUniverse,
    universeData,
    activeStep,
    isEditPlacementOnly
  } = rrContext;
  const {
    moveToNextPage,
    moveToPreviousPage,
    saveRegionsAndAZSettings,
    spliceRegionsAndAZBaseline,
    setEditAddsProvider
  } = rrMethods;

  const { submit } = useSubmitReadReplica();

  const { t } = useTranslation('translation', { keyPrefix: 'readReplica.addRR' });
  const { t: tc } = useTranslation('translation', { keyPrefix: 'common' });

  const [bannerVisible, setBannerVisible] = useState(true);
  const toast = useYBToast();
  // Baseline is spliced on region remove; compare against the open-time snapshot, which the
  // context keeps unspliced because this step remounts after a visit to the Instance step.
  const initialPlacementRef = useRef(rrContext.regionsAndAZInitial ?? regionsAndAZBaseline);

  const primaryCluster = universeData
    ? getClusterByType(universeData, ClusterSpecClusterType.PRIMARY)
    : undefined;
  const useDedicatedNodes = Boolean(primaryCluster?.node_spec?.dedicated_nodes);
  const isK8s = getClusterPlacementClouds(primaryCluster).some(
    (cloud) => cloud.code === CloudType.kubernetes
  );

  const {
    regions: regionsList,
    providers,
    isLoading: isRegionsLoading,
    isMultiProvider
  } = useRRProviderRegions(universeData);
  const providerCodes = useMemo(
    () => providers.map((p) => p.code).filter((c): c is string => !!c),
    [providers]
  );

  const defaultValues = useMemo<RRRegionsAndAZFormValues>(
    () => regionsAndAZ ?? getDefaultRRRegionsAndAZ(),
    [regionsAndAZ]
  );

  const resolver = useMemo(() => yupResolver(RRRegionsAndAZValidationSchema(t)), [t]);

  const methods = useForm<RRRegionsAndAZFormValues>({
    defaultValues,
    resolver,
    mode: 'onChange'
  });

  const { control, handleSubmit, reset } = methods;

  const watchedRegions = useWatch({ control, name: 'regions' });
  const existingReadReplica = universeData
    ? getClusterByType(universeData, ClusterSpecClusterType.ASYNC)
    : undefined;
  const addsProviderFor = useCallback(
    (regions: RRRegionsAndAZFormValues['regions'] | undefined) =>
      Boolean(isEditPlacementOnly) &&
      getProvidersAddedByEdit(
        getPlacedProviderUuids({ regions: regions ?? [] }, regionsList),
        existingReadReplica
      ).length > 0,
    [isEditPlacementOnly, regionsList, existingReadReplica]
  );
  // The stepper and the Next button label follow the form as it stands, as Next does.
  const liveAddsProvider = addsProviderFor(watchedRegions);
  useEffect(() => {
    if (Boolean(rrContext.editAddsProvider) !== liveAddsProvider) {
      setEditAddsProvider(liveAddsProvider);
    }
  }, [liveAddsProvider, rrContext.editAddsProvider, setEditAddsProvider]);
  const totalPlacementNodes = useMemo(
    () => sumReadReplicaNodeCounts({ regions: watchedRegions ?? [] }),
    [watchedRegions]
  );
  const nodesByProvider = useMemo(() => {
    if (!isMultiProvider) return [];
    const counts = sumReadReplicaNodeCountsByProvider({ regions: watchedRegions ?? [] });
    return providers
      .map((provider) => ({ provider, count: counts.get(provider.uuid) ?? 0 }))
      .filter(({ count }) => count > 0);
  }, [isMultiProvider, providers, watchedRegions]);

  const {
    fields: regionFields,
    append: appendRegion,
    remove: removeRegion
  } = useFieldArray({
    control,
    name: 'regions'
  });

  useEffect(() => {
    if (regionsAndAZ && activeStep === AddReadReplicaSteps.REGIONS_AND_AZ) {
      reset(regionsAndAZ);
    }
  }, [regionsAndAZ, reset, activeStep]);

  useImperativeHandle(
    ref,
    () => ({
      onNext: () => {
        return handleSubmit((data) => {
          if (
            isEditPlacementOnly &&
            isEqual(
              data.regions.map((r) => omit(r, 'isNew')),
              initialPlacementRef.current?.regions.map((r) => omit(r, 'isNew'))
            )
          ) {
            toast.warn(t('toast.noPlacementChanges'));
            return;
          }
          saveRegionsAndAZSettings(data);
          if (isEditPlacementOnly) {
            // A new cloud needs hardware, so the edit goes on to the Instance step.
            if (addsProviderFor(data.regions)) {
              moveToNextPage();
              return;
            }
            // Placement-only edit: submit from this page using fresh form data (context update is
            // async). Per-provider settings from a visit to the Instance step no longer apply.
            return submit(
              { ...rrContext, regionsAndAZ: data, instanceByProvider: undefined },
              regionsList
            );
          }
          moveToNextPage();
        })();
      },
      onPrev: () => {
        moveToPreviousPage();
      }
    }),
    [
      handleSubmit,
      saveRegionsAndAZSettings,
      moveToNextPage,
      moveToPreviousPage,
      isEditPlacementOnly,
      submit,
      rrContext,
      regionsList,
      addsProviderFor,
      toast,
      t
    ]
  );

  return (
    <FormProvider {...methods}>
      <Box sx={{ display: 'flex', flexDirection: 'column', gap: '24px' }}>
        <RRBreadCrumbs groupTitle={t('placement')} subTitle={t('regionsAndAZ')} />
        {bannerVisible && (
          <StyledBanner>
            <InfoIcon style={{ flexShrink: 0 }} />
            <Box sx={{ flex: 1, pr: 4 }}>
              <Trans t={t} i18nKey="regionAZHelpText" components={{ a: <a href="#" /> }} />
            </Box>
            <IconButton
              size="small"
              aria-label={tc('close')}
              onClick={() => setBannerVisible(false)}
            >
              <CloseRounded />
            </IconButton>
          </StyledBanner>
        )}
        <Box
          sx={{
            display: 'flex',
            flexDirection: 'column',
            gap: '24px',
            width: '100%',
            minWidth: 0
          }}
        >
          <StyledOuterPanel>
            <StyledPanelHeader>
              <Typography
                sx={{
                  fontSize: '15px',
                  fontWeight: 600,
                  lineHeight: '20px',
                  color: 'grey.900'
                }}
              >
                {t('regionsSectionTitle')}
              </Typography>
            </StyledPanelHeader>
            <Box
              sx={{
                display: 'flex',
                flexDirection: 'column',
                gap: '16px',
                pt: 0,
                px: 3,
                pb: 3
              }}
            >
              {isRegionsLoading && (
                <Typography variant="body2" color="textSecondary">
                  {t('loadingRegions')}
                </Typography>
              )}
              {!isRegionsLoading &&
                regionFields.map((field, index) => (
                  <RRRegionCard
                    key={field.id}
                    regionIndex={index}
                    regionsList={regionsList}
                    isMultiProvider={isMultiProvider}
                    providerCodes={providerCodes}
                    baselineRegion={regionsAndAZBaseline?.regions?.[index]}
                    allowAzUndo={Boolean(readReplicaPlacementFromUniverse)}
                    useDedicatedNodes={useDedicatedNodes}
                    isK8s={isK8s}
                    showRemoveRegion={regionFields.length > 1}
                    onRemoveRegion={
                      regionFields.length > 1
                        ? () => {
                            spliceRegionsAndAZBaseline(index);
                            removeRegion(index);
                          }
                        : undefined
                    }
                  />
                ))}
              {!isRegionsLoading && regionFields.length > 0 ? (
                <Box
                  sx={{
                    display: 'inline-flex',
                    alignItems: 'center',
                    gap: 1,
                    px: 2,
                    py: 1.25,
                    borderRadius: '8px',
                    border: (theme) => `1px solid ${theme.palette.grey[300]}`,
                    bgcolor: 'grey.50',
                    alignSelf: 'flex-start'
                  }}
                  data-testid="rr-total-nodes-placement"
                >
                  <Typography
                    sx={{
                      fontSize: '13px',
                      fontWeight: 600,
                      lineHeight: '20px',
                      color: 'grey.600',
                      letterSpacing: '0.026px'
                    }}
                  >
                    {useDedicatedNodes
                      ? t(isK8s ? 'totalPodsPlacementTserver' : 'totalNodesPlacementTserver')
                      : t(isK8s ? 'totalPodsPlacement' : 'totalNodesPlacement')}
                  </Typography>
                  <Typography
                    sx={{
                      fontSize: '13px',
                      fontWeight: 600,
                      lineHeight: '20px',
                      color: 'grey.600',
                      letterSpacing: '0.2px'
                    }}
                  >
                    {totalPlacementNodes}
                  </Typography>
                  {nodesByProvider.length > 0 && (
                    <Box
                      sx={{
                        display: 'inline-flex',
                        alignItems: 'center',
                        gap: 1,
                        pl: 1.5,
                        ml: 0.5,
                        borderLeft: (theme) => `1px solid ${theme.palette.grey[300]}`
                      }}
                      data-testid="rr-total-nodes-by-provider"
                    >
                      {nodesByProvider.map(({ provider, count }, idx) => (
                        <Box
                          key={provider.uuid}
                          component="span"
                          sx={{ display: 'inline-flex', alignItems: 'center', gap: 1 }}
                        >
                          {idx > 0 && (
                            <Typography
                              component="span"
                              sx={{ fontSize: '11.5px', color: 'grey.600' }}
                            >
                              +
                            </Typography>
                          )}
                          <ProviderGlyph code={provider.code} />
                          <Typography
                            component="span"
                            sx={{ fontSize: '13px', fontWeight: 600, color: 'grey.600' }}
                          >
                            {count}
                          </Typography>
                        </Box>
                      ))}
                    </Box>
                  )}
                </Box>
              ) : null}
              <Box>
                <YBButton
                  variant="secondary"
                  size="large"
                  startIcon={<AddIcon />}
                  disabled={!regionsList.length || regionFields.length >= regionsList.length}
                  onClick={() =>
                    appendRegion(
                      getEmptyRRPlacementRegion(isEditPlacementOnly ? { isNew: true } : undefined)
                    )
                  }
                  dataTestId="rr-add-region"
                >
                  {t('addRegion')}
                </YBButton>
              </Box>
            </Box>
          </StyledOuterPanel>
          <RRPlacementMap
            universeData={universeData}
            providerRegions={regionsList}
            providers={providers}
            isMultiProvider={isMultiProvider}
          />
        </Box>
      </Box>
    </FormProvider>
  );
});

RRRegionsAndAZ.displayName = 'RRRegionsAndAZ';
