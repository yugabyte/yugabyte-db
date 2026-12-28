import { useEffect, useMemo, useState } from 'react';
import { Trans, useTranslation } from 'react-i18next';
import {
  AlertVariant,
  mui,
  yba,
  YBAlert,
  YBTag,
  YBTooltip,
  YBRadio,
  YBInput
} from '@yugabyte-ui-library/core';
import { YBLoadingCircleIcon } from '@app/components/common/indicators';
import InfoIcon from '@app/redesign/assets/approved/info-new.svg';
import WarningIcon from '@app/redesign/assets/approved/alert-solid.svg';
import { useFormatDatetime, YBTimeFormats } from '../../../../helpers/DateUtils';
import { ResizeUpdateOption } from '../../../../../v2/api/yugabyteDBAnywhereV2APIs.schemas';

const { Box, Typography, styled } = mui;
const { YBModal } = yba;

export type UpdateStrategy = 'rolling' | 'migrate';

export interface ReviewHardwareConfirmPayload {
  delaySeconds: number;
  strategy: UpdateStrategy;
}

/** Keys for storage-related rows (storage spec and volume layout each share one card). */
export type ChangedHardwareStorageKey =
  | 'volumeLayout'
  | 'storageSpec'
  | 'storageClass'
  | 'mountPoints'
  | 'cpuCoreCount'
  | 'memoryGib';

export interface HardwareReviewSummary {
  instanceType?: string | null;
  instanceTypeLabel?: string | null;
  volumeSize?: number | null;
  numVolumes?: number | null;
  diskIops?: number | null;
  throughput?: number | null;
  storageClass?: string | null;
  storageType?: string | null;
  mountPoints?: string | null;
  cpuCoreCount?: number | null;
  memoryGib?: number | null;
}

export interface HardwareReviewSection {
  /** When set, a section title is shown (dedicated master / t-server). */
  headingKey?: 'tServerInstance' | 'masterServerInstance';
  current: HardwareReviewSummary;
  next: HardwareReviewSummary;
}

const normNum = (v: number | null | undefined) =>
  v === undefined || v === null || Number.isNaN(Number(v)) ? null : Number(v);

const normStr = (v: string | null | undefined) => {
  if (v === undefined || v === null) return null;
  const t = String(v).trim();
  return t.length ? t : null;
};

export const instanceTypeCodeChanged = (
  current: HardwareReviewSummary,
  next: HardwareReviewSummary
) => normStr(current.instanceType) !== normStr(next.instanceType);

const storageSpecChanged = (current: HardwareReviewSummary, next: HardwareReviewSummary) =>
  normStr(current.storageType) !== normStr(next.storageType) ||
  normNum(current.diskIops) !== normNum(next.diskIops) ||
  normNum(current.throughput) !== normNum(next.throughput);

export const getChangedStorageKeys = (
  current: HardwareReviewSummary,
  next: HardwareReviewSummary
): ChangedHardwareStorageKey[] => {
  const keys: ChangedHardwareStorageKey[] = [];
  if (
    normNum(current.numVolumes) !== normNum(next.numVolumes) ||
    normNum(current.volumeSize) !== normNum(next.volumeSize)
  ) {
    keys.push('volumeLayout');
  }
  if (storageSpecChanged(current, next)) {
    keys.push('storageSpec');
  }
  if (normStr(current.storageClass) !== normStr(next.storageClass)) {
    keys.push('storageClass');
  }
  if (normStr(current.mountPoints) !== normStr(next.mountPoints)) {
    keys.push('mountPoints');
  }
  if (normNum(current.cpuCoreCount) !== normNum(next.cpuCoreCount)) {
    keys.push('cpuCoreCount');
  }
  if (normNum(current.memoryGib) !== normNum(next.memoryGib)) {
    keys.push('memoryGib');
  }
  return keys;
};

export const hardwareReviewSectionHasVisibleChanges = (
  current: HardwareReviewSummary,
  next: HardwareReviewSummary
) => instanceTypeCodeChanged(current, next) || getChangedStorageKeys(current, next).length > 0;

export const canUseRollingResize = (options: ResizeUpdateOption[] | undefined) =>
  !!options?.includes(ResizeUpdateOption.SMART_RESIZE) ||
  !!options?.includes(ResizeUpdateOption.SMART_RESIZE_NON_RESTART);

export const canUseFullMove = (options: ResizeUpdateOption[] | undefined) =>
  !!options?.includes(ResizeUpdateOption.FULL_MOVE);

export const isNonRestartSmartResize = (options: ResizeUpdateOption[] | undefined) =>
  !!options?.includes(ResizeUpdateOption.SMART_RESIZE_NON_RESTART) &&
  !options?.includes(ResizeUpdateOption.SMART_RESIZE);

// The server reports a disk-resize cool-down only as text ("... retry in 10 minute(s)"), so the
// end time is derived from it. shortcut: string match, replace once the API returns a timestamp.
export const getCooldownEndTime = (
  restrictions: string[] | undefined,
  now: Date = new Date()
): Date | undefined => {
  const minutes = restrictions
    ?.map((r) => /cooldown.*retry in (\d+) minute/i.exec(r)?.[1])
    .find(Boolean);
  return minutes ? new Date(now.getTime() + Number(minutes) * 60_000) : undefined;
};

export const pickDefaultStrategy = (options: ResizeUpdateOption[] | undefined): UpdateStrategy =>
  canUseRollingResize(options) ? 'rolling' : 'migrate';

interface ReviewHardwareChangesModalProps {
  visible: boolean;
  isSubmitting?: boolean;
  sections: HardwareReviewSection[];
  initialDelaySeconds?: number;
  resizeOptions?: ResizeUpdateOption[];
  /** `resize_restrictions` from check-resize-options; used to show when a cool-down ends. */
  resizeRestrictions?: string[];
  isLoadingOptions?: boolean;
  /** check-resize-options failed: no update method is known, so none is offered. */
  optionsCheckFailed?: boolean;
  replicationFactor?: number;
  isK8s?: boolean;
  isAws?: boolean;
  onClose: () => void;
  onConfirm: (payload: ReviewHardwareConfirmPayload) => void;
}

const SectionContainer = styled(Box)(({ theme }) => ({
  border: `1px solid ${theme.palette.grey[200]}`,
  borderRadius: '8px',
  padding: '0 20px',
  display: 'flex',
  gap: '20px'
}));

const SummaryColumn = styled(Box)(() => ({
  flex: 1,
  minWidth: 0,
  display: 'flex',
  flexDirection: 'column',
  gap: '16px',
  padding: '20px 0'
}));

const SummaryCard = styled(Box)(({ theme }) => ({
  background: '#FBFCFD',
  border: `1px solid ${theme.palette.grey[200]}`,
  borderRadius: '8px',
  padding: '16px 16px 16px 24px'
}));

const OptionsContainer = styled(Box)(({ theme }) => ({
  background: '#FBFCFD',
  border: `1px solid ${theme.palette.grey[200]}`,
  borderRadius: '8px',
  padding: '16px',
  display: 'flex',
  flexDirection: 'column',
  gap: '16px'
}));

const OptionCard = styled(Box)(({ theme }) => ({
  background: theme.palette.common.white,
  border: `1px solid ${theme.palette.grey[200]}`,
  borderRadius: '12px',
  padding: '16px',
  display: 'flex',
  flexDirection: 'column',
  gap: '8px'
}));

const OptionLabel = styled(Typography)(() => ({
  fontSize: '13px',
  lineHeight: '16px',
  fontWeight: 400,
  color: '#14181C',
  paddingLeft: '8px' // Figma: 16px between radio and label (YBRadio adds 8px)
}));

const optionDescriptionSx = {
  marginLeft: '40px',
  color: '#4C5A6D',
  fontSize: '11.5px',
  lineHeight: '16px'
};

const warningTagSx = {
  lineHeight: '16px',
  height: '24px',
  padding: '4px 6px',
  borderRadius: '6px',
  color: '#9D6C00',
  backgroundColor: '#FFEEC8',
  fontSize: '11.5px',
  fontWeight: 400
};

const disabledTagSx = {
  marginBottom: '5px', // YBRadio's row is 5px taller than its 24px radio; recentre on the radio
  lineHeight: '16px',
  padding: '4px 6px',
  borderRadius: '6px',
  color: '#4E5F6D',
  backgroundColor: '#E9EEF2',
  fontSize: '11.5px',
  fontWeight: 400
};

const Label = styled(Typography)(({ theme }) => ({
  color: theme.palette.grey[900],
  fontSize: '13px',
  fontWeight: 500,
  lineHeight: '18px',
  marginBottom: '8px',
  textTransform: 'capitalize'
}));

const Divider = styled(Box)(({ theme }) => ({
  width: '1px',
  background: theme.palette.grey[200]
}));

const storageValueTagSx = {
  color: '#4E5F6D',
  backgroundColor: '#E8E9FE',
  fontWeight: 500
};

const getVolumeDisplay = (summary: HardwareReviewSummary) => {
  const count = summary.numVolumes ?? '-';
  const size = summary.volumeSize ? `${summary.volumeSize} GB` : '-';
  return (
    <Box display="flex" alignItems="center" gap={1}>
      <YBTag size="medium" customSx={storageValueTagSx}>
        {count}
      </YBTag>
      <Typography variant="body2">X</Typography>
      <YBTag size="medium" customSx={storageValueTagSx}>
        {size}
      </YBTag>
    </Box>
  );
};

/** Which storage-spec sub-rows differ (and should be shown) between current and next. */
export const getChangedStorageSpecFields = (
  current: HardwareReviewSummary,
  next: HardwareReviewSummary
): Array<'storageType' | 'diskIops' | 'throughput'> => {
  const fields: Array<'storageType' | 'diskIops' | 'throughput'> = [];
  if (normStr(current.storageType) !== normStr(next.storageType)) fields.push('storageType');
  if (normNum(current.diskIops) !== normNum(next.diskIops)) fields.push('diskIops');
  if (normNum(current.throughput) !== normNum(next.throughput)) fields.push('throughput');
  return fields;
};

const renderStorageSpec = (
  summary: HardwareReviewSummary,
  visibleFields: Array<'storageType' | 'diskIops' | 'throughput'>,
  tHw: (k: string, o?: Record<string, unknown>) => string,
  isK8s: boolean,
  isAws: boolean
) => (
  <Box sx={{ display: 'flex', flexDirection: 'column', gap: 2 }}>
    {visibleFields.includes('storageType') ? (
      <Box>
        <Label>{tHw(isAws ? 'ebsType' : 'storageType')}</Label>
        <YBTag size="medium" customSx={storageValueTagSx}>
          {summary.storageType ?? '-'}
        </YBTag>
      </Box>
    ) : null}
    {visibleFields.includes('diskIops') ? (
      <Box>
        <Label>{tHw(isK8s ? 'iopsPod' : 'iops')}</Label>
        <YBTag size="medium" customSx={storageValueTagSx}>
          {summary.diskIops ?? '-'}
        </YBTag>
      </Box>
    ) : null}
    {visibleFields.includes('throughput') ? (
      <Box>
        <Label>{tHw(isK8s ? 'throughputPod' : 'throughput')}</Label>
        <YBTag size="medium" customSx={storageValueTagSx}>
          {summary.throughput === undefined || summary.throughput === null
            ? '-'
            : tHw('throughtputValue', { throughput: summary.throughput })}
        </YBTag>
      </Box>
    ) : null}
  </Box>
);

const renderStorageFieldValue = (
  key: ChangedHardwareStorageKey,
  summary: HardwareReviewSummary,
  tHw: (k: string, o?: Record<string, unknown>) => string
) => {
  switch (key) {
    case 'volumeLayout':
      return getVolumeDisplay(summary);
    case 'storageClass':
      return (
        <YBTag size="medium" customSx={storageValueTagSx}>
          {summary.storageClass ?? '-'}
        </YBTag>
      );
    case 'mountPoints':
      return (
        <Typography variant="body2" sx={{ wordBreak: 'break-word' }}>
          {summary.mountPoints ?? '-'}
        </Typography>
      );
    case 'cpuCoreCount':
      return (
        <YBTag size="medium" customSx={storageValueTagSx}>
          {summary.cpuCoreCount ?? '-'}
        </YBTag>
      );
    case 'memoryGib':
      return (
        <YBTag size="medium" customSx={storageValueTagSx}>
          {summary.memoryGib === undefined || summary.memoryGib === null
            ? '-'
            : tHw('memoryValue', { memory: summary.memoryGib })}
        </YBTag>
      );
    default:
      return null;
  }
};

const storageFieldLabel = (
  key: ChangedHardwareStorageKey,
  tReview: (k: string) => string,
  tHw: (k: string, o?: Record<string, unknown>) => string,
  isK8s: boolean
) => {
  switch (key) {
    case 'volumeLayout':
      return tReview(isK8s ? 'volumeAndPod' : 'volumeAndNode');
    case 'storageClass':
      return tReview('storageClass');
    case 'mountPoints':
      return tReview('mountPoints');
    case 'cpuCoreCount':
      return tHw('cpuCores');
    case 'memoryGib':
      return tHw('memory');
    default:
      return '';
  }
};

const renderStorageCardContent = (
  key: ChangedHardwareStorageKey,
  summary: HardwareReviewSummary,
  current: HardwareReviewSummary,
  next: HardwareReviewSummary,
  tReview: (k: string) => string,
  tHw: (k: string, o?: Record<string, unknown>) => string,
  isK8s: boolean,
  isAws: boolean
) =>
  key === 'storageSpec' ? (
    renderStorageSpec(summary, getChangedStorageSpecFields(current, next), tHw, isK8s, isAws)
  ) : (
    <>
      <Label>{storageFieldLabel(key, tReview, tHw, isK8s)}</Label>
      {renderStorageFieldValue(key, summary, tHw)}
    </>
  );

export const ReviewHardwareChangesModal = ({
  visible,
  isSubmitting = false,
  sections,
  initialDelaySeconds = 240,
  resizeOptions,
  resizeRestrictions,
  isLoadingOptions = false,
  optionsCheckFailed = false,
  replicationFactor,
  isK8s = false,
  isAws = false,
  onClose,
  onConfirm
}: ReviewHardwareChangesModalProps) => {
  const { t } = useTranslation('translation', {
    keyPrefix: 'editUniverse.hardware.reviewChangesModal'
  });
  const { t: tHw } = useTranslation('translation', {
    keyPrefix: 'editUniverse.hardware'
  });

  const canRolling = canUseRollingResize(resizeOptions);
  const canMigrate = canUseFullMove(resizeOptions);
  const nonRestart = isNonRestartSmartResize(resizeOptions);
  const isRf1 = (replicationFactor ?? 1) <= 1;
  // Hide strategy UI until check-resize-capabilities finishes so we don't flash
  // disabled radios / wrong alerts before options are known.
  const onlyFullMove = !isLoadingOptions && canMigrate && !canRolling;

  const [strategy, setStrategy] = useState<UpdateStrategy>(() =>
    pickDefaultStrategy(resizeOptions)
  );
  const [delaySecondsInput, setDelaySecondsInput] = useState(String(initialDelaySeconds));
  // Full move is a guarded option: hidden until the user asks, unless it is the only choice.
  const [showOtherOption, setShowOtherOption] = useState(false);

  useEffect(() => {
    if (!visible) return;
    setStrategy(pickDefaultStrategy(resizeOptions));
    setDelaySecondsInput(String(initialDelaySeconds));
    setShowOtherOption(false);
  }, [visible, initialDelaySeconds, resizeOptions]);

  useEffect(() => {
    if (strategy === 'rolling' && !canRolling && canMigrate) {
      setStrategy('migrate');
    } else if (strategy === 'migrate' && !canMigrate && canRolling) {
      setStrategy('rolling');
    }
  }, [strategy, canRolling, canMigrate]);

  const parsedDelaySeconds = useMemo(() => Number(delaySecondsInput), [delaySecondsInput]);
  // K8s rolling edits go through edit-universe, which takes no delay between pods.
  const needsDelay = strategy === 'rolling' && !isK8s;
  const isDelayValid =
    !needsDelay || (Number.isFinite(parsedDelaySeconds) && parsedDelaySeconds > 0);
  const hasValidStrategy =
    (strategy === 'rolling' && canRolling) || (strategy === 'migrate' && canMigrate);
  const isConfirmDisabled = isSubmitting || isLoadingOptions || !hasValidStrategy || !isDelayValid;

  const submitLabelKey =
    strategy === 'migrate'
      ? 'migrateNodesCta'
      : nonRestart
        ? 'resizeNodes'
        : isRf1
          ? 'restartNodesCta'
          : 'rollingRestartCta';
  // K8s universes talk about pods, everything else about nodes.
  const tm = (key: string, options?: Record<string, unknown>) =>
    t(isK8s ? `${key}Pod` : key, options);
  const formatDatetime = useFormatDatetime();
  const cooldownEnd = useMemo(() => getCooldownEndTime(resizeRestrictions), [resizeRestrictions]);

  const sectionBlocks = useMemo(() => {
    return sections.map((section, sectionIdx) => {
      const showInstance = instanceTypeCodeChanged(section.current, section.next);
      const changedStorageKeys = getChangedStorageKeys(section.current, section.next);
      const hasAny = showInstance || changedStorageKeys.length > 0;
      return { section, sectionIdx, showInstance, changedStorageKeys, hasAny };
    });
  }, [sections]);

  if (!visible) return null;

  return (
    <YBModal
      open={visible}
      onClose={onClose}
      title={t('title')}
      size="md"
      overrideHeight={'fit-content'}
      dialogContentProps={{ sx: { padding: '24px 24px 32px !important' } }}
      cancelLabel={t('cancel', { keyPrefix: 'common' })}
      onSubmit={() =>
        onConfirm({
          delaySeconds: needsDelay ? parsedDelaySeconds : initialDelaySeconds,
          strategy
        })
      }
      submitLabel={
        isLoadingOptions || !hasValidStrategy
          ? t('applyChanges', { keyPrefix: 'common' })
          : tm(submitLabelKey)
      }
      buttonProps={{
        primary: {
          dataTestId: 'edit-hardware-confirm-and-apply',
          disabled: isConfirmDisabled
        }
      }}
      titleSeparator
    >
      <Box display="flex" flexDirection="column" gap={3}>
        <Typography variant="body2">{t('summary')}</Typography>
        {sectionBlocks.length === 0 || !sectionBlocks.some((b) => b.hasAny) ? (
          <Typography variant="body2" color="textSecondary">
            {t('noChangedFieldsSummary')}
          </Typography>
        ) : (
          <Box display="flex" flexDirection="column" gap={2}>
            {sectionBlocks.map(
              ({ section, sectionIdx, showInstance, changedStorageKeys, hasAny }) => {
                if (!hasAny) return null;
                return (
                  <Box key={sectionIdx} display="flex" flexDirection="column" gap={1}>
                    {section.headingKey ? (
                      <Typography variant="subtitle2" fontWeight={600} color="textSecondary">
                        {tHw(section.headingKey)}
                      </Typography>
                    ) : null}
                    <SectionContainer>
                      <SummaryColumn>
                        <Typography variant="body2" fontWeight={600} lineHeight="16px">
                          {t('current')}
                        </Typography>
                        {showInstance ? (
                          <SummaryCard>
                            <Label>{t('instanceType')}</Label>
                            <YBTag
                              size="medium"
                              customSx={{
                                color: '#4E5F6D',
                                backgroundColor: '#E8E9FE',
                                fontWeight: 500
                              }}
                            >
                              {section.current.instanceTypeLabel ??
                                section.current.instanceType ??
                                '-'}
                            </YBTag>
                          </SummaryCard>
                        ) : null}
                        {changedStorageKeys.map((key) => (
                          <SummaryCard key={`c-${sectionIdx}-${key}`}>
                            {renderStorageCardContent(
                              key,
                              section.current,
                              section.current,
                              section.next,
                              t,
                              tHw,
                              isK8s,
                              isAws
                            )}
                          </SummaryCard>
                        ))}
                      </SummaryColumn>
                      <Divider />
                      <SummaryColumn>
                        <Typography variant="body2" fontWeight={600} lineHeight="16px">
                          {t('new')}
                        </Typography>
                        {showInstance ? (
                          <SummaryCard>
                            <Label>{t('instanceType')}</Label>
                            <YBTag
                              size="medium"
                              customSx={{
                                color: '#4E5F6D',
                                backgroundColor: '#E8E9FE',
                                fontWeight: 500
                              }}
                            >
                              {section.next.instanceTypeLabel ?? section.next.instanceType ?? '-'}
                            </YBTag>
                          </SummaryCard>
                        ) : null}
                        {changedStorageKeys.map((key) => (
                          <SummaryCard key={`n-${sectionIdx}-${key}`}>
                            {renderStorageCardContent(
                              key,
                              section.next,
                              section.current,
                              section.next,
                              t,
                              tHw,
                              isK8s,
                              isAws
                            )}
                          </SummaryCard>
                        ))}
                      </SummaryColumn>
                    </SectionContainer>
                  </Box>
                );
              }
            )}
          </Box>
        )}
        {isLoadingOptions ? (
          <Box
            display="flex"
            justifyContent="center"
            alignItems="center"
            py={3}
            data-testid="hardware-resize-options-loading"
          >
            <YBLoadingCircleIcon size="small" />
          </Box>
        ) : null}
        {!isLoadingOptions && optionsCheckFailed ? (
          <YBAlert open variant={AlertVariant.Error} text={t('optionsCheckFailed')} />
        ) : null}
        {!isLoadingOptions && !optionsCheckFailed ? (
          <OptionsContainer>
            <Typography variant="body2" fontWeight={600} lineHeight="16px" color="#14181C">
              {t('updateMethod')}
            </Typography>
            <Box display="flex" flexDirection="column" gap={2}>
              {nonRestart ? (
                <OptionCard data-testid="hardware-non-restart-resize">
                  <YBRadio
                    dataTestId="hardware-resize-nodes"
                    checked={strategy === 'rolling'}
                    onChange={() => setStrategy('rolling')}
                    value="resize"
                    size="small"
                    label={<OptionLabel>{tm('resizeNodes')}</OptionLabel>}
                  />
                  <Typography variant="subtitle1" sx={optionDescriptionSx}>
                    {tm('nonRestartDescription')}
                  </Typography>
                </OptionCard>
              ) : null}
              {canRolling && !nonRestart ? (
                <OptionCard>
                  <Box display="flex" alignItems="center" gap={1}>
                    <YBRadio
                      dataTestId="hardware-rolling-restart"
                      checked={strategy === 'rolling'}
                      onChange={() => setStrategy('rolling')}
                      value="rolling"
                      size="small"
                      label={
                        <OptionLabel>{tm(isRf1 ? 'restartNodes' : 'rollingRestart')}</OptionLabel>
                      }
                    />
                    {!isRf1 ? (
                      <YBTag size="small" variant="light">
                        {t('fasterAndRecommended')}
                      </YBTag>
                    ) : null}
                  </Box>
                  {strategy === 'rolling' ? (
                    isRf1 ? (
                      <Box pl={5}>
                        <YBAlert
                          open
                          variant={AlertVariant.Error}
                          text={
                            <Trans
                              t={t}
                              i18nKey="rollingRestartRf1Warning"
                              components={{ strong: <strong /> }}
                            />
                          }
                        />
                      </Box>
                    ) : (
                      <Typography variant="subtitle1" sx={optionDescriptionSx}>
                        {t('rollingRestartDescription')}
                      </Typography>
                    )
                  ) : null}
                  {needsDelay ? (
                    <Box display="flex" alignItems="center" gap={1} pl={5}>
                      <Typography variant="body2">{t('delayBetweenNodes')}</Typography>
                      <YBInput
                        size="small"
                        dataTestId="hardware-delay-seconds-input"
                        value={delaySecondsInput}
                        onChange={(event) => setDelaySecondsInput(event.target.value)}
                        sx={{ width: '96px', height: '32px' }}
                        error={!isDelayValid}
                        inputProps={{ 'data-testid': 'hardware-delay-seconds-input' }}
                      />
                      <Typography variant="body2">{t('seconds')}</Typography>
                    </Box>
                  ) : null}
                </OptionCard>
              ) : null}
              {canRolling && canMigrate ? (
                <Box>
                  <Typography
                    component="button"
                    type="button"
                    data-testid="hardware-toggle-other-option"
                    variant="body2"
                    color="primary"
                    onClick={() => {
                      // Hiding the option must not leave full move selected and invisible.
                      if (showOtherOption && strategy === 'migrate') setStrategy('rolling');
                      setShowOtherOption(!showOtherOption);
                    }}
                    sx={{
                      background: 'none',
                      border: 0,
                      padding: 0,
                      cursor: 'pointer',
                      fontWeight: 500
                    }}
                  >
                    {t(showOtherOption ? 'hideOtherOption' : 'showOtherOption')}
                  </Typography>
                </Box>
              ) : null}
              {canMigrate && (onlyFullMove || showOtherOption) ? (
                <OptionCard>
                  <Box display="flex" alignItems="flex-start" gap={1}>
                    <YBRadio
                      dataTestId="hardware-migrate-nodes"
                      checked={strategy === 'migrate'}
                      onChange={() => setStrategy('migrate')}
                      value="migrate"
                      size="small"
                      label={<OptionLabel>{tm('migrateNodes')}</OptionLabel>}
                    />
                    <YBTooltip title={tm('migrateNodesInfo')}>
                      <Box display="flex" mt="3px">
                        <InfoIcon width={18} height={18} />
                      </Box>
                    </YBTooltip>
                    <YBTag size="small" customSx={warningTagSx}>
                      <Box
                        component="span"
                        display="inline-flex"
                        alignItems="center"
                        gap="2px"
                        sx={{
                          // Shared asset is currentColor/white; Figma uses orange with an amber "!".
                          '& svg path:first-of-type': { fill: '#FFA400' },
                          '& svg path:last-of-type': { fill: '#FFEEC8' }
                        }}
                      >
                        {t('takesSeveralHours')}
                        <WarningIcon width={14} height={14} />
                      </Box>
                    </YBTag>
                  </Box>
                  <Typography variant="subtitle1" sx={optionDescriptionSx}>
                    {tm('migrateNodesDescription')}
                  </Typography>
                </OptionCard>
              ) : null}
              {onlyFullMove ? (
                <YBTooltip
                  title={
                    cooldownEnd
                      ? t('resizeDisabledCooldown', {
                          time: formatDatetime(cooldownEnd, YBTimeFormats.YB_TIME_12H)
                        })
                      : (resizeRestrictions?.[0] ?? tm('resizeDisabledGeneric'))
                  }
                >
                  <OptionCard sx={{ flexDirection: 'row', alignItems: 'center', gap: 2 }}>
                    <YBRadio
                      dataTestId="hardware-resize-nodes-disabled"
                      checked={false}
                      onChange={() => {}}
                      value="resize"
                      size="small"
                      disabled
                      label={
                        <OptionLabel sx={{ color: '#97A5B0' }}>{tm('resizeNodes')}</OptionLabel>
                      }
                    />
                    {cooldownEnd ? (
                      <YBTag size="small" customSx={disabledTagSx}>
                        {t('availableAt', {
                          time: formatDatetime(cooldownEnd, YBTimeFormats.YB_TIME_12H)
                        })}
                      </YBTag>
                    ) : null}
                  </OptionCard>
                </YBTooltip>
              ) : null}
            </Box>
          </OptionsContainer>
        ) : null}
      </Box>
    </YBModal>
  );
};
