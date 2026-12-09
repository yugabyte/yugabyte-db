import { FC, useMemo, useState } from 'react';
import { useQuery } from 'react-query';
import { Trans, useTranslation } from 'react-i18next';
import { mui, yba, YBCloudSelect } from '@yugabyte-ui-library/core';
import { CloudType } from '@app/redesign/helpers/dtos';
import BookOpenIcon from '@app/redesign/assets/book_open_blue.svg';
import CloseIcon from '@app/redesign/assets/close-large.svg';
import IdeaIcon from '@app/redesign/assets/approved/idea.svg';
import {
  CREATE_UNIVERSE_PROVIDERS_QUERY_KEY,
  fetchCreateUniverseProviders,
  getOrderedCloudOptions,
  getReadyProviders,
  ProviderListItem
} from '../../create-universe/helpers/generalSettingsDefaults';
import { MAX_PROVIDER_CONFIGURATIONS } from '../../create-universe/helpers/providerConfigurations';
import { getCloudLabel, UniverseProvider } from './providerEditUtils';
import { ProviderConfigSelect } from './ProviderConfigSelect';

const { Box, Typography, Link, styled } = mui;
const { YBModal } = yba;

export const MULTI_CLOUD_DOCS_LINK =
  'https://docs.yugabyte.com/stable/yugabyte-platform/create-deployments/create-universe-multi-cloud/';

const MODAL_WIDTH = 700;
const MODAL_HEIGHT = 650;
const PROVIDER_CARD_WIDTH = 160;

const BodyText = styled(Typography)({
  fontSize: '13px',
  lineHeight: '16px',
  fontWeight: 400,
  color: '#4E5F6D'
});

const LearnMoreBanner = styled(Box)({
  display: 'flex',
  alignItems: 'center',
  gap: '16px',
  padding: '16px 20px',
  background: '#FFFFFF',
  border: '1px solid #CBCCFB',
  borderRadius: '8px'
});

const NoteBox = styled(Box)({
  display: 'flex',
  alignItems: 'center',
  gap: '10px',
  padding: '12px',
  background: '#FBFCFD',
  border: '1px solid #E9EEF2',
  borderRadius: '8px',
  '& svg path': { fill: '#6D7C88' }
});

/**
 * Styles for the "In use" / "Not in use" tag on the top-right corner of each provider already
 * on the universe. YBCloudSelect has no tag slot, so the tag is drawn with ::after on the card,
 * which the library marks with data-testid = the option value.
 */
export const getProviderCardTagStyles = (
  tags: Record<string, string>
): Record<string, Record<string, string | number>> =>
  Object.fromEntries(
    Object.entries(tags).flatMap(([code, label]) => [
      [`& [data-testid="${code}"]`, { position: 'relative' }],
      [
        `& [data-testid="${code}"]::after`,
        {
          content: JSON.stringify(label),
          position: 'absolute',
          top: '-7px',
          right: '-7px',
          padding: '2px 6px',
          background: '#FFFFFF',
          border: '1px solid #D7DEE4',
          borderRadius: '4px',
          fontSize: '11.5px',
          fontWeight: 400,
          lineHeight: '16px',
          color: '#0B1117',
          whiteSpace: 'nowrap',
          pointerEvents: 'none'
        }
      ]
    ])
  );

interface AddInfrastructureProviderModalProps {
  open: boolean;
  onClose: () => void;
  universeProviders: UniverseProvider[];
  /** Called with one configuration per newly selected provider. */
  onSubmit: (providers: ProviderListItem[]) => void;
  isSubmitting?: boolean;
}

export const AddInfrastructureProviderModal: FC<AddInfrastructureProviderModalProps> = ({
  open,
  onClose,
  universeProviders,
  onSubmit,
  isSubmitting
}) => {
  const { t } = useTranslation('translation', {
    keyPrefix: 'editUniverse.placement.infraProvider'
  });
  // Newly checked providers in the order they were checked, and the configuration for each.
  const [selectedCodes, setSelectedCodes] = useState<string[]>([]);
  const [selectedConfigs, setSelectedConfigs] = useState<Record<string, ProviderListItem | null>>(
    {}
  );
  const [showLearnMore, setShowLearnMore] = useState(true);

  const { data: providerList, isLoading } = useQuery(
    CREATE_UNIVERSE_PROVIDERS_QUERY_KEY,
    fetchCreateUniverseProviders,
    { enabled: open }
  );

  // A cluster can hold two configurations of one cloud; cards are per cloud, so dedupe.
  const existingCodes = useMemo(
    () =>
      Array.from(
        new Set(
          universeProviders
            .map((provider) => provider.code)
            .filter((code): code is string => !!code)
        )
      ),
    [universeProviders]
  );

  const cloudOptions = useMemo(() => {
    const { configuredCodes, clouds } = getOrderedCloudOptions(providerList);
    // Kubernetes can't be part of a multi-provider universe, so it isn't offered at all.
    const options = clouds
      .filter((option) => option.value !== CloudType.kubernetes)
      .map((option) => {
        // Providers already on the universe show an In use / Not in use tag instead of a tooltip.
        if (existingCodes.includes(option.value)) {
          return { ...option, disabled: true };
        }
        if (!(configuredCodes as Set<string>).has(option.value)) {
          return {
            ...option,
            disabled: true,
            disabledTooltip: t('notConfigured', { cloud: option.label })
          };
        }
        return option;
      });
    // Providers already on the universe go last, as in the design.
    return [
      ...options.filter((o) => !existingCodes.includes(o.value)),
      ...options.filter((o) => existingCodes.includes(o.value))
    ];
  }, [providerList, existingCodes, t]);

  const tagStyles = useMemo(
    () =>
      getProviderCardTagStyles(
        Object.fromEntries(
          existingCodes.map((code) => [
            code,
            t(
              universeProviders.some((provider) => provider.code === code && provider.inUse)
                ? 'inUse'
                : 'notInUse'
            )
          ])
        )
      ),
    [universeProviders, t]
  );

  const selectedProviders = selectedCodes
    .map((code) => selectedConfigs[code])
    .filter((config): config is ProviderListItem => !!config);
  const canSubmit =
    selectedCodes.length > 0 && selectedProviders.length === selectedCodes.length && !isSubmitting;

  const handleClose = () => {
    setSelectedCodes([]);
    setSelectedConfigs({});
    setShowLearnMore(true);
    onClose();
  };

  // The limit counts providers (by UUID), not clouds: two configs of one cloud use two slots.
  const remainingSlots = Math.max(0, MAX_PROVIDER_CONFIGURATIONS - universeProviders.length);

  const handleCloudChange = (values: string[]) => {
    const added = values.filter((code) => !existingCodes.includes(code)).slice(0, remainingSlots);
    setSelectedCodes(added);
    setSelectedConfigs((previous) =>
      Object.fromEntries(
        added.map((code) => [
          code,
          previous[code] ?? getReadyProviders(providerList, code)[0] ?? null
        ])
      )
    );
  };

  if (!open) return null;

  return (
    <YBModal
      open={open}
      title={t('addModal.title')}
      titleSeparator
      // size="md" lifts the default 600px max-width cap so MODAL_WIDTH applies.
      size="md"
      overrideWidth={MODAL_WIDTH}
      overrideHeight={MODAL_HEIGHT}
      onClose={handleClose}
      onSubmit={() => canSubmit && onSubmit(selectedProviders)}
      submitLabel={t('save', { keyPrefix: 'common' })}
      cancelLabel={t('cancel', { keyPrefix: 'common' })}
      submitTestId="add-provider-submit"
      cancelTestId="add-provider-cancel"
      buttonProps={{
        primary: {
          dataTestId: 'add-provider-submit',
          disabled: !canSubmit,
          loading: isSubmitting
        }
      }}
      dialogContentProps={{
        sx: { padding: '20px !important', display: 'flex', flexDirection: 'column' }
      }}
    >
      <Box
        data-testid="add-infrastructure-provider-modal"
        sx={{
          flex: 1,
          display: 'flex',
          flexDirection: 'column',
          justifyContent: 'space-between',
          gap: '24px'
        }}
      >
        <Box sx={{ display: 'flex', flexDirection: 'column', gap: '24px' }}>
          {showLearnMore && (
            <LearnMoreBanner data-testid="add-provider-learn-more">
              <Box
                sx={{
                  display: 'flex',
                  alignItems: 'center',
                  justifyContent: 'center',
                  width: 24,
                  height: 24,
                  flexShrink: 0
                }}
              >
                <BookOpenIcon />
              </Box>
              <BodyText sx={{ flex: 1 }}>
                <Trans
                  t={t}
                  i18nKey="addModal.learnMoreBanner"
                  components={{
                    a: (
                      <Link
                        href={MULTI_CLOUD_DOCS_LINK}
                        target="_blank"
                        rel="noopener noreferrer"
                        underline="always"
                        sx={{ color: '#2B59C3' }}
                      />
                    )
                  }}
                />
              </BodyText>
              <Box
                component="button"
                type="button"
                aria-label="close"
                data-testid="add-provider-learn-more-close"
                onClick={() => setShowLearnMore(false)}
                sx={{
                  display: 'inline-flex',
                  p: 0,
                  border: 0,
                  background: 'none',
                  cursor: 'pointer',
                  flexShrink: 0
                }}
              >
                <CloseIcon width={24} height={24} />
              </Box>
            </LearnMoreBanner>
          )}
          <Box sx={{ display: 'flex', flexDirection: 'column', gap: '8px' }}>
            {/* YBCloudSelect accepts a `label` prop but doesn't render it (only YBCloudSelectField
                does), so the heading is rendered here. */}
            <Typography
              data-testid="add-provider-select-label"
              sx={{ fontSize: '13px', lineHeight: '16px', fontWeight: 600, color: '#0B1117' }}
            >
              {t('addModal.selectProviders')}
            </Typography>
            {/* At 160px the library card leaves ~52px for the label, so "On Prem" wraps. Figma's
                card has no gap after the label (space-between spaces the checkbox), so drop the
                library's 8px label margin and keep labels on one line. */}
            <Box
              data-testid="add-provider-cards"
              sx={{
                '& [data-testid] > div:first-of-type': { marginRight: 0 },
                '& [data-testid] p': { whiteSpace: 'nowrap', fontWeight: 600 },
                ...tagStyles
              }}
            >
              <YBCloudSelect<string>
                overrideOptionWidth={PROVIDER_CARD_WIDTH}
                multiple
                options={cloudOptions as any}
                value={[...existingCodes, ...selectedCodes]}
                onChange={handleCloudChange}
                limit={existingCodes.length + remainingSlots}
                limitReachedTooltip={t('maxReached', { max: MAX_PROVIDER_CONFIGURATIONS })}
              />
            </Box>
          </Box>
          {selectedCodes.map((code) => (
            <ProviderConfigSelect
              key={code}
              code={code}
              label={t('addModal.configLabel', { cloud: getCloudLabel(code) })}
              options={getReadyProviders(providerList, code)}
              value={selectedConfigs[code] ?? null}
              onChange={(config) =>
                setSelectedConfigs((previous) => ({ ...previous, [code]: config }))
              }
              loading={isLoading}
            />
          ))}
        </Box>
        {selectedCodes.length > 0 && (
          <NoteBox data-testid="add-provider-note">
            <IdeaIcon width={23} height={24} style={{ flexShrink: 0 }} />
            <BodyText>
              <Trans
                t={t}
                i18nKey="addModal.note"
                components={{ b: <strong style={{ fontWeight: 600 }} /> }}
              />
            </BodyText>
          </NoteBox>
        )}
      </Box>
    </YBModal>
  );
};
