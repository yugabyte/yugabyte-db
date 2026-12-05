import { FC, ReactNode, useState } from 'react';
import { useTranslation } from 'react-i18next';
import { useQuery } from 'react-query';
import { toast } from 'react-toastify';
import { Close } from '@material-ui/icons';
import { mui, yba, YBAutoComplete, YBCheckbox, YBTooltip } from '@yugabyte-ui-library/core';
import { ClusterSpec } from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import { useEditUniverse } from '@app/v2/api/universe/universe';
import { createErrorMessage } from '@app/utils/ObjectUtils';
import { CloudIconBox } from '../../create-universe/helpers/CloudIconBox';
import {
  CREATE_UNIVERSE_PROVIDERS_QUERY_KEY,
  fetchCreateUniverseProviders,
  getReadyProviders,
  ProviderListItem
} from '../../create-universe/helpers/generalSettingsDefaults';
import { MAX_PROVIDER_CONFIGURATIONS } from '../../create-universe/helpers/providerConfigurations';
import { getClusterProviderUuids } from '../EditUniverseUtils';
import { useEditUniverseTaskHandler } from '../hooks/useEditUniverseTaskHandler';
import {
  ADD_INFRA_PROVIDER_DOCS_LINK,
  ADD_PROVIDER_CLOUD_CODES,
  getProviderCardName
} from './infraProviderOptions';
import InfoIcon from '@app/redesign/assets/approved/info-new.svg';
import BulbIcon from '@app/redesign/assets/bulb.svg';
import BookIcon from '@app/redesign/assets/book_open_blue.svg';

const { YBModal } = yba;
const { Box, Typography, Link } = mui;

interface AddInfrastructureProviderModalProps {
  open: boolean;
  onClose: () => void;
  universeUuid: string;
  primaryCluster?: ClusterSpec;
  /** Providers already on the universe. Cards stay disabled; the tag is In use only when regions exist. */
  attachedProviders: { code: string; inUse: boolean }[];
  onProvidersAdded: (codes: string[]) => void;
}

export const AddInfrastructureProviderModal: FC<AddInfrastructureProviderModalProps> = ({
  open,
  onClose,
  universeUuid,
  primaryCluster,
  attachedProviders,
  onProvidersAdded
}) => {
  const { t } = useTranslation('translation', {
    keyPrefix: 'editUniverse.placement.addProviderModal'
  });
  const { t: tPlacement } = useTranslation('translation', {
    keyPrefix: 'editUniverse.placement'
  });
  // Maps each ticked cloud code to the provider configuration UUID picked for it.
  const [selected, setSelected] = useState<Record<string, string>>({});
  const [showInfoBanner, setShowInfoBanner] = useState(true);

  const providersQuery = useQuery(
    CREATE_UNIVERSE_PROVIDERS_QUERY_KEY,
    fetchCreateUniverseProviders
  );
  const editUniverse = useEditUniverse();
  const handleEditUniverseSuccess = useEditUniverseTaskHandler(universeUuid);

  const isLoadingConfigs = providersQuery.isLoading;
  const isConfigsError = providersQuery.isError;
  const readyConfigsFor = (code: string): ProviderListItem[] =>
    getReadyProviders(providersQuery.data, code);

  const selectedCodes = ADD_PROVIDER_CLOUD_CODES.filter((code) => code in selected);
  // Same cap as create universe: attached plus newly selected providers.
  const remainingSlots = Math.max(
    MAX_PROVIDER_CONFIGURATIONS - getClusterProviderUuids(primaryCluster).length,
    0
  );
  const isLimitReached = selectedCodes.length >= remainingSlots;
  const canSave =
    selectedCodes.length > 0 &&
    selectedCodes.length <= remainingSlots &&
    selectedCodes.every((code) => !!selected[code]);
  const limitReachedTooltip: ReactNode = (
    <>
      <strong>
        {t('errMsg.providerLimitReachedTitle', { keyPrefix: 'createUniverseV2.generalSettings' })}
      </strong>
      <br />
      {t('errMsg.providerLimitReachedBody', { keyPrefix: 'createUniverseV2.generalSettings' })}
    </>
  );

  const resetAndClose = () => {
    setSelected({});
    setShowInfoBanner(true);
    onClose();
  };

  const toggleCard = (code: string) => {
    setSelected((prev) => {
      if (code in prev) {
        const next = { ...prev };
        delete next[code];
        return next;
      }
      return { ...prev, [code]: readyConfigsFor(code)[0]?.uuid ?? '' };
    });
  };

  const handleSave = () => {
    if (!primaryCluster?.uuid || !canSave) {
      toast.error(t('selectAtLeastOne'));
      return;
    }
    // Send the full provider set (attached plus new), not only the new providers.
    const providerUuids = Array.from(
      new Set([
        ...getClusterProviderUuids(primaryCluster),
        ...selectedCodes.map((c) => selected[c])
      ])
    );

    editUniverse.mutate(
      {
        uniUUID: universeUuid,
        data: {
          expected_universe_version: -1,
          clusters: [
            {
              uuid: primaryCluster.uuid,
              provider_specs: providerUuids.map((provider) => ({ provider }))
            }
          ]
        }
      },
      {
        onSuccess: (response) => {
          handleEditUniverseSuccess(response.task_uuid);
          onProvidersAdded(selectedCodes);
          resetAndClose();
        },
        onError: (error: unknown) => {
          toast.error(createErrorMessage(error));
        }
      }
    );
  };

  const renderCard = (code: string) => {
    const name = getProviderCardName(code);
    const attached = attachedProviders.find((provider) => provider.code === code);
    const inUse = Boolean(attached?.inUse);
    const noConfig = !isLoadingConfigs && !isConfigsError && readyConfigsFor(code).length === 0;
    const isSelected = code in selected;
    const atLimit = !attached && !isSelected && isLimitReached;
    const disabled = Boolean(attached) || noConfig || isLoadingConfigs || isConfigsError || atLimit;

    const card = (
      <Box
        key={code}
        data-testid={`add-provider-card-${code}`}
        role="checkbox"
        aria-label={name}
        aria-checked={isSelected || Boolean(attached)}
        aria-disabled={disabled}
        tabIndex={disabled ? -1 : 0}
        onClick={(e: React.MouseEvent) => {
          // The checkbox's own label/input toggles; handling it here too would toggle twice.
          if (!disabled && !(e.target as HTMLElement).closest('label')) toggleCard(code);
        }}
        onKeyDown={(e: React.KeyboardEvent) => {
          if (!disabled && (e.key === ' ' || e.key === 'Enter')) {
            e.preventDefault();
            toggleCard(code);
          }
        }}
        sx={{
          position: 'relative',
          width: '160px',
          height: '56px',
          boxSizing: 'border-box',
          display: 'flex',
          alignItems: 'center',
          justifyContent: 'space-between',
          px: '16px',
          py: '12px',
          borderRadius: '8px',
          border: isSelected ? '2px solid #CBDBFF' : '1px solid #D7DEE4',
          backgroundColor: attached ? '#F0F4F7' : isSelected ? '#F2F6FF' : '#FFFFFF',
          cursor: disabled ? 'not-allowed' : 'pointer',
          opacity: noConfig || atLimit ? 0.5 : 1,
          '&:focus-visible': { outline: '2px solid #2B59C3', outlineOffset: '2px' }
        }}
      >
        <Box
          sx={{
            display: 'flex',
            alignItems: 'center',
            gap: '8px',
            minWidth: 0,
            flex: 1,
            overflow: 'hidden',
            // Only a provider that already has regions is faded. "Not in use" stays readable.
            opacity: inUse ? 0.6 : 1,
            filter: inUse ? 'grayscale(1)' : undefined
          }}
        >
          <Box sx={{ flexShrink: 0, display: 'flex' }}>
            <CloudIconBox code={code} size={32} />
          </Box>
          <Typography
            sx={{
              fontSize: '13px',
              fontWeight: 600,
              lineHeight: '16px',
              color: inUse ? '#97A5B0' : '#0B1117',
              whiteSpace: 'nowrap',
              overflow: 'hidden',
              textOverflow: 'ellipsis',
              minWidth: 0
            }}
          >
            {name}
          </Typography>
        </Box>
        <YBCheckbox
          dataTestId={`add-provider-checkbox-${code}`}
          label=""
          checked={isSelected || Boolean(attached)}
          disabled={disabled}
          onChange={() => toggleCard(code)}
          tabIndex={-1}
          // Empty label still takes the default 16px gap, which covers "On Prem" in a 160px card.
          labelGap={0}
          sx={{ p: '4px' }}
        />
        {attached ? (
          <Box
            sx={{
              position: 'absolute',
              top: '-7px',
              right: '-7px',
              backgroundColor: '#FFFFFF',
              border: '1px solid #D7DEE4',
              borderRadius: '4px',
              px: '6px',
              py: '2px'
            }}
          >
            <Typography sx={{ fontSize: '11.5px', lineHeight: '16px', color: '#0B1117' }}>
              {inUse ? t('inUse') : t('notInUse')}
            </Typography>
          </Box>
        ) : null}
      </Box>
    );

    const tooltip = noConfig
      ? t('noReadyConfig', { provider: name })
      : atLimit
        ? limitReachedTooltip
        : null;
    return tooltip ? (
      <YBTooltip key={code} title={tooltip}>
        <span style={{ display: 'inline-block' }}>{card}</span>
      </YBTooltip>
    ) : (
      card
    );
  };

  const renderConfigSelector = (code: string) => {
    const name = getProviderCardName(code);
    const options = readyConfigsFor(code);
    return (
      <Box key={code} sx={{ display: 'flex', flexDirection: 'column', gap: '2px' }}>
        <Box sx={{ display: 'flex', alignItems: 'center', gap: '6px', py: '2px' }}>
          <CloudIconBox code={code} size={16} />
          <Typography
            sx={{
              fontSize: '13px',
              fontWeight: 500,
              lineHeight: '16px',
              color: '#6D7C88',
              textTransform: 'capitalize'
            }}
          >
            {t('providerConfigurationForCloud', {
              cloud: code.toUpperCase(),
              keyPrefix: 'createUniverseV2.generalSettings'
            })}
          </Typography>
          <YBTooltip
            title={t('providerTooltip', { keyPrefix: 'createUniverseV2.generalSettings' })}
            placement="top-start"
          >
            <span style={{ display: 'inline-flex', marginLeft: '-4px' }}>
              <InfoIcon />
            </span>
          </YBTooltip>
        </Box>
        <YBAutoComplete
          value={
            (options.find((option) => option.uuid === selected[code]) ?? null) as unknown as Record<
              string,
              string
            >
          }
          options={options as unknown as Record<string, string>[]}
          getOptionLabel={(option: Record<string, string> | string) =>
            typeof option === 'string' ? option : option.name
          }
          isOptionEqualToValue={(option, selectedValue) => option.uuid === selectedValue.uuid}
          filterSelectedOptions={false}
          onChange={(_event, option) =>
            setSelected((prev) => ({
              ...prev,
              [code]: (option as unknown as ProviderListItem | null)?.uuid ?? ''
            }))
          }
          ybInputProps={{
            placeholder: t('providerConfigurationPlaceholder', {
              keyPrefix: 'createUniverseV2.generalSettings'
            }),
            dataTestId: `add-provider-config-input-${code}`
          }}
          dataTestId={`add-provider-config-${code}`}
          size="large"
          noOptionsText={t('noReadyConfig', { provider: name })}
        />
      </Box>
    );
  };

  return (
    <YBModal
      open={open}
      onClose={resetAndClose}
      onSubmit={handleSave}
      title={t('title')}
      titleSeparator
      size="md"
      overrideWidth="700px"
      overrideHeight="650px"
      submitLabel={t('save', { keyPrefix: 'common' })}
      cancelLabel={t('cancel', { keyPrefix: 'common' })}
      buttonProps={{
        primary: {
          dataTestId: 'add-provider-save',
          disabled: !canSave || editUniverse.isLoading
        }
      }}
      dialogContentProps={{
        // The note stays pinned to the bottom of the fixed-height modal, as in the design.
        sx: {
          padding: '20px !important',
          display: 'flex',
          flexDirection: 'column',
          justifyContent: 'space-between',
          gap: '24px'
        }
      }}
    >
      <>
        <Box sx={{ display: 'flex', flexDirection: 'column', gap: '24px' }}>
          {showInfoBanner ? (
            <Box
              data-testid="add-provider-info-banner"
              sx={{
                backgroundColor: '#FFFFFF',
                border: '1px solid #CBCCFB',
                borderRadius: '8px',
                px: '20px',
                py: '16px',
                display: 'flex',
                alignItems: 'center',
                gap: '16px'
              }}
            >
              <Box
                sx={{
                  width: '24px',
                  height: '24px',
                  display: 'flex',
                  alignItems: 'center',
                  justifyContent: 'center',
                  flexShrink: 0
                }}
              >
                <BookIcon />
              </Box>
              <Typography
                sx={{
                  flex: 1,
                  // body1 is weight 600; this banner is Inter Regular 13/16.
                  fontWeight: 400,
                  fontSize: '13px',
                  lineHeight: '16px',
                  letterSpacing: 0,
                  color: '#4E5F6D'
                }}
              >
                {t('infoBanner')}{' '}
                <Link
                  href={ADD_INFRA_PROVIDER_DOCS_LINK}
                  target="_blank"
                  rel="noopener noreferrer"
                  sx={{
                    color: '#2B59C3',
                    fontWeight: 400,
                    fontSize: '13px',
                    lineHeight: '16px',
                    letterSpacing: 0,
                    textDecoration: 'underline'
                  }}
                >
                  {t('learnMore')}
                </Link>
              </Typography>
              <Box
                component="button"
                type="button"
                aria-label={t('dismiss')}
                onClick={() => setShowInfoBanner(false)}
                sx={{
                  background: 'none',
                  border: 0,
                  p: 0,
                  cursor: 'pointer',
                  display: 'flex',
                  color: '#4E5F6D'
                }}
              >
                <Close />
              </Box>
            </Box>
          ) : null}

          <Box sx={{ display: 'flex', flexDirection: 'column', gap: '8px' }}>
            <Typography
              sx={{ fontSize: '13px', fontWeight: 600, lineHeight: '16px', color: '#0B1117' }}
            >
              {t('selectProviders')}
            </Typography>
            <Box sx={{ display: 'flex', flexWrap: 'wrap', gap: '16px' }}>
              {ADD_PROVIDER_CLOUD_CODES.map(renderCard)}
            </Box>
            {isConfigsError ? (
              <Typography
                data-testid="add-provider-configs-error"
                role="alert"
                sx={{ fontSize: '13px', lineHeight: '16px', color: '#DA1515' }}
              >
                {t('loadConfigsError')}{' '}
                <Link
                  component="button"
                  type="button"
                  onClick={() => void providersQuery.refetch()}
                  sx={{ color: '#2B59C3', textDecoration: 'underline', verticalAlign: 'baseline' }}
                >
                  {t('retry')}
                </Link>
              </Typography>
            ) : null}
          </Box>

          {selectedCodes.length > 0 ? (
            <Box sx={{ display: 'flex', flexDirection: 'column', gap: '16px' }}>
              {selectedCodes.map(renderConfigSelector)}
            </Box>
          ) : null}
        </Box>

        <Box
          sx={{
            backgroundColor: '#FBFCFD',
            border: '1px solid #E9EEF2',
            borderRadius: '8px',
            p: '12px',
            display: 'flex',
            alignItems: 'center',
            gap: '10px'
          }}
        >
          <BulbIcon width={24} height={24} style={{ flexShrink: 0 }} />
          <Typography
            sx={{
              flex: 1,
              // body1 is weight 600; the note body is Regular 13/19, the two labels Semi Bold.
              fontWeight: 400,
              fontSize: '13px',
              lineHeight: '19px',
              letterSpacing: 0,
              color: '#4E5F6D'
            }}
          >
            <Box component="span" sx={{ fontWeight: 600, lineHeight: '16px' }}>
              {t('noteLabel')}
            </Box>{' '}
            {t('noteBody')}{' '}
            <Box component="span" sx={{ fontWeight: 600 }}>
              {tPlacement('advancedPlacementOptions')}
            </Box>
            .
          </Typography>
        </Box>
      </>
    </YBModal>
  );
};
