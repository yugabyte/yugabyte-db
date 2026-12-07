import { FC, useState } from 'react';

import { MenuItem, Typography, makeStyles } from '@material-ui/core';
import { find, uniq } from 'lodash';
import { useForm } from 'react-hook-form';
import { useTranslation } from 'react-i18next';
import { useMutation } from 'react-query';
import { useDispatch, useSelector } from 'react-redux';

import { showTaskInDrawer } from '../../../../../actions/tasks';
import { YBButton, YBInputField, YBModal, YBSelectField } from '../../../../../redesign/components';
import { CloudIconBox } from '../../../../../redesign/features-v2/universe/create-universe/helpers/CloudIconBox';
import { BASE_CLOUD_OPTIONS } from '../../../../../redesign/features-v2/universe/create-universe/helpers/generalSettingsDefaults';
import { useIsTaskNewUIEnabled } from '../../../../../redesign/features/tasks/TaskUtils';
import { useYBToast } from '../../../../../redesign/features-v2/universe/create-universe/helpers/ToastUtils';
import { UPGRADE_TYPE } from '../../../../../redesign/features/universe/universe-actions/rollback-upgrade/utils/types';
import {
  ImageBundle,
  ImageBundleType,
  PRECHECK_UPGRADE_TYPE
} from '../../../../../redesign/features/universe/universe-form/utils/dto';
import {
  createErrorMessage,
  transitToUniverse
} from '../../../../../redesign/features/universe/universe-form/utils/helpers';
import MoreDetailsIcon from '@app/redesign/assets/more-details.svg';
import RestrictionTagIcon from '@app/redesign/assets/restriction-tag.svg';
import StepArrowIcon from '@app/redesign/assets/step-arrow-left.svg';
import StepCheckIcon from '@app/redesign/assets/step-check.svg';
import { Universe } from '../../../../../redesign/helpers/dtos';
import { ImageBundleDefaultTag, ImageBundleYBActiveTag } from './LinuxVersionUtils';
import {
  ProviderUpgradeRow,
  buildImageBundleUpgrades,
  getProviderUpgradeRows,
  getUnselectedRows
} from './multiProviderUpgrade';
import { upgradeVM } from './VersionCatalogApi';
import { YBTooltip } from '@yugabyte-ui-library/core';

interface Props {
  visible: boolean;
  onHide: () => void;
  universeData: Universe;
}

const MANUAL_UPGRADE_GUIDE_URL =
  'https://docs.yugabyte.com/stable/yugabyte-platform/manage-deployments/upgrade-nodes/';

const STEP = { LINUX_VERSION: 1, UPGRADE_PACE: 2 } as const;

const useStyles = makeStyles(() => ({
  body: { display: 'flex', alignItems: 'stretch', minHeight: '100%' },
  main: { flex: 1, minWidth: 0 },
  stepper: {
    display: 'flex',
    alignItems: 'center',
    gap: '16px',
    height: '64px',
    padding: '16px 24px',
    borderBottom: '1px solid #e5e5e9'
  },
  step: { display: 'flex', alignItems: 'center', gap: '12px' },
  counter: {
    width: '32px',
    height: '32px',
    borderRadius: '50%',
    display: 'flex',
    alignItems: 'center',
    justifyContent: 'center',
    fontWeight: 700,
    fontSize: '15px',
    color: '#fff',
    background: '#2b59c3'
  },
  counterInactive: { background: '#d7dee4', color: '#6d7c88' },
  counterDone: { background: '#13a868' },
  stepLabel: {
    fontWeight: 500,
    fontSize: '11.5px',
    textTransform: 'uppercase',
    color: '#0b1117'
  },
  stepLabelInactive: { color: '#6d7c88' },
  section: { padding: '24px' },
  prerequisite: {
    display: 'flex',
    gap: '24px',
    alignItems: 'flex-start',
    position: 'relative',
    padding: '24px',
    // 16px under the banner + the 22px top inset of Figma's "Linux Version" section header.
    marginBottom: '38px',
    background: '#fff',
    borderRadius: '8px',
    border: '1px solid #e9eef2',
    boxShadow: '0 8px 8px rgba(0, 0, 0, 0.08)'
  },
  prerequisiteTitle: {
    fontWeight: 600,
    fontSize: '15px',
    lineHeight: '20px',
    color: '#5d5fef',
    marginBottom: '8px'
  },
  prerequisiteText: { fontSize: '13px', lineHeight: '16px', color: '#4e5f6d' },
  prerequisiteClose: { position: 'absolute', top: '15px', right: '23px', cursor: 'pointer' },
  heading: {
    fontWeight: 600,
    fontSize: '15px',
    lineHeight: '20px',
    color: '#0b1117',
    marginBottom: '26px'
  },
  question: { fontSize: '13px', lineHeight: '16px', color: '#0b1117', marginBottom: '16px' },
  card: {
    marginBottom: '16px',
    padding: '24px 24px 16px',
    borderRadius: '8px',
    border: '1px solid #d2d9e2',
    background: '#fafafc'
  },
  cardTitle: {
    display: 'flex',
    alignItems: 'center',
    gap: '12px',
    marginBottom: '8px',
    fontWeight: 600,
    fontSize: '13px',
    lineHeight: '16px',
    color: '#0b1117'
  },
  row: { display: 'flex', alignItems: 'center', minHeight: '40px' },
  rowLabel: {
    width: '132px',
    fontSize: '12px',
    lineHeight: '20px',
    color: '#303030',
    flexShrink: 0
  },
  rowValue: {
    display: 'flex',
    alignItems: 'center',
    gap: '8px',
    fontSize: '13px',
    lineHeight: '20px',
    color: '#16191d'
  },
  select: { width: '340px' },
  manualRow: { gap: '12px' },
  manualTag: {
    padding: '4px 6px',
    borderRadius: '6px',
    background: '#ffd383',
    fontSize: '11.5px',
    color: '#0b1117'
  },
  microcopy: {
    display: 'flex',
    alignItems: 'center',
    gap: '4px',
    padding: '0 2px',
    margin: '8px 0 0 132px',
    fontSize: '11.5px',
    color: '#6d7c88'
  },
  warningIcon: { color: '#ffa400', fontSize: '12px' },
  guideLink: { color: '#2b59c3', textDecoration: 'underline', fontSize: '13px' },
  note: {
    display: 'flex',
    alignItems: 'flex-start',
    gap: '8px',
    padding: '8px',
    borderRadius: '8px',
    background: '#ffeec8',
    fontSize: '13px',
    color: '#0b1117'
  },
  noteIcon: {
    color: '#c88900',
    fontSize: '18px',
    width: '24px',
    textAlign: 'center',
    lineHeight: '24px'
  },
  noteText: { padding: '4px 0', lineHeight: '16px' },
  summaryItem: { marginBottom: '16px', '&:last-child': { marginBottom: 0 } },
  summaryCloud: {
    display: 'flex',
    alignItems: 'center',
    gap: '4px',
    padding: '2px 0',
    marginBottom: '4px',
    fontSize: '13px',
    lineHeight: '16px'
  },
  summary: {
    width: '282px',
    flexShrink: 0,
    padding: '16px',
    background: '#f7f9fb',
    borderLeft: '1px solid #e9eef2'
  },
  summaryCard: { background: '#fff', border: '1px solid #e9eef2', borderRadius: '8px' },
  summaryHeader: {
    padding: '20px 16px',
    borderBottom: '1px solid #e9eef2',
    fontWeight: 600,
    fontSize: '13px',
    lineHeight: '16px'
  },
  summaryBody: { padding: '28px 16px', display: 'flex', flexDirection: 'column', gap: '28px' },
  metaLabel: {
    fontWeight: 500,
    fontSize: '11.5px',
    textTransform: 'uppercase',
    lineHeight: '16px',
    color: '#6d7c88',
    marginBottom: '8px'
  },
  metaLabelTight: { marginBottom: '4px' },
  batchTitle: { marginBottom: '6px' },
  metaValue: { fontWeight: 600, fontSize: '13px', lineHeight: '16px', color: '#0b1117' },
  metaPlain: { fontSize: '13px', lineHeight: '16px', color: '#0b1117' },
  metaPlainPadded: { padding: '4px 0' },
  batchGrid: { display: 'flex', gap: '16px' },
  batchCol: { display: 'flex', flexDirection: 'column', gap: '6px' },
  batchLabel: {
    fontWeight: 500,
    fontSize: '11.5px',
    lineHeight: '16px',
    textTransform: 'uppercase',
    color: '#6d7c88'
  },
  paceCard: {
    display: 'flex',
    flexDirection: 'column',
    gap: '16px',
    padding: '16px',
    marginBottom: '28px',
    border: '1px solid #e3e8f1',
    borderRadius: '8px'
  },
  batchSettings: {
    display: 'flex',
    flexDirection: 'column',
    gap: '16px',
    justifyContent: 'center',
    height: '108px',
    padding: '0 16px',
    width: '550px',
    background: '#fafafd',
    border: '1px solid #e3e8f1',
    borderRadius: '8px'
  },
  numberInput: { width: '120px' },
  paceRow: { gap: '8px' },
  paceTitle: { fontWeight: 600, fontSize: '13px', lineHeight: '16px', color: '#15191e' },
  paceLabel: {
    fontSize: '13px',
    lineHeight: '20px',
    color: '#15191e',
    whiteSpace: 'nowrap',
    flexShrink: 0
  },
  restrictions: {
    display: 'flex',
    flexDirection: 'column',
    gap: '12px',
    padding: '16px',
    background: '#f7f9fb',
    border: '1px solid #e9eef2',
    borderRadius: '8px',
    fontSize: '11.5px',
    lineHeight: '18px',
    color: '#4e5f6d'
  },
  restrictionTag: {
    display: 'flex',
    alignItems: 'center',
    gap: '4px',
    alignSelf: 'flex-start',
    padding: '4px 6px',
    background: '#fff',
    border: '1px solid #d7dee4',
    borderRadius: '6px',
    fontSize: '11.5px',
    lineHeight: '16px',
    color: '#0b1117'
  }
}));

/**
 * VM image upgrade for universes that span more than one provider (gated by the caller):
 * one target version per provider, sent as `imageBundles` (the legacy single `imageBundleUUID`
 * is rejected for these universes). Providers left without a target are skipped by the backend.
 */
export const UpgradeMultiProviderLinuxVersionModal: FC<Props> = ({
  visible,
  onHide,
  universeData
}) => {
  const classes = useStyles();
  const dispatch = useDispatch();
  const { t } = useTranslation('translation', { keyPrefix: 'linuxVersion.upgradeModal' });
  const isNewTaskUIEnabled = useIsTaskNewUIEnabled();
  const toast = useYBToast();
  const allProviders = useSelector((data: any) => data.cloud.providers)?.data ?? [];

  const [step, setStep] = useState<number>(STEP.LINUX_VERSION);
  const [prerequisiteDismissed, setPrerequisiteDismissed] = useState(false);
  // Set by the first Next with providers left unselected; the second Next continues without them.
  const [skipWarningShown, setSkipWarningShown] = useState(false);

  const { control, handleSubmit, watch } = useForm<Record<string, string | number>>({
    defaultValues: { sleepAfterInSeconds: 180, maxNodesPerBatch: 1 }
  });
  const formValues = watch();
  const selections = formValues as Record<string, string | undefined>;
  const waitSeconds = Number(formValues.sleepAfterInSeconds) || 0;

  const clusters = universeData.universeDetails.clusters;
  const rows: ProviderUpgradeRow[] = getProviderUpgradeRows<any>(
    clusters,
    allProviders,
    universeData.universeDetails.nodeDetailsSet
  );
  const upgradableRows = rows.filter((row) => row.upgradable);
  const unselected = getUnselectedRows(rows, selections);
  const selectedCount = upgradableRows.length - unselected.length;
  const selectedBundleOf = (row: ProviderUpgradeRow): ImageBundle | undefined =>
    find((row.provider as any).imageBundles, { uuid: selections[row.provider.uuid] });
  // Bundle UUIDs always differ across providers, so compare by name.
  const selectedNames = upgradableRows.map((row) => selectedBundleOf(row)?.name?.toLowerCase());
  const hasDifferentVersions = uniq(selectedNames.filter(Boolean)).length > 1;
  // Figma titles cards by cloud ("AWS"); the provider name is added only to tell two of a cloud apart.
  const cloudLabel = (row: ProviderUpgradeRow) => {
    const label = BASE_CLOUD_OPTIONS.find((o) => o.value === row.provider.code)?.label;
    const duplicated = rows.filter((r) => r.provider.code === row.provider.code).length > 1;
    const base = label ?? row.provider.code.toUpperCase();
    return duplicated ? `${base} (${(row.provider as any).name})` : base;
  };
  const unselectedLabels = unselected.map(cloudLabel);
  const unselectedNames =
    unselectedLabels.length > 1
      ? `${unselectedLabels.slice(0, -1).join(', ')} ${t('and')} ${unselectedLabels.slice(-1)}`
      : unselectedLabels.join('');
  const showSkipWarning = skipWarningShown && unselected.length > 0;

  const doUpgradeVM = useMutation(
    ({ runOnlyPrechecks }: { runOnlyPrechecks: boolean }) =>
      upgradeVM(universeData.universeUUID, {
        taskType: PRECHECK_UPGRADE_TYPE.VMIMAGE,
        upgradeOption: UPGRADE_TYPE.ROLLING,
        imageBundles: buildImageBundleUpgrades(rows, selections),
        nodePrefix: universeData.universeDetails.nodePrefix,
        sleepAfterMasterRestartMillis: waitSeconds * 1000,
        sleepAfterTServerRestartMillis: waitSeconds * 1000,
        clusters,
        // Pins the batch size the pace step and summary show; the backend default can roll more.
        rollMaxBatchSize: { primaryBatchSize: 1, readReplicaBatchSize: 1 },
        runOnlyPrechecks
      }),
    {
      onSuccess: (resp, { runOnlyPrechecks }) => {
        const taskUUID = resp.data.taskUUID;
        toast.success(
          runOnlyPrechecks
            ? t('precheckInitiatedMsg', { keyPrefix: 'universeActions' })
            : t('upgradeInitiatedMsg')
        );
        if (isNewTaskUIEnabled && taskUUID) {
          dispatch(showTaskInDrawer(taskUUID));
        } else {
          transitToUniverse(universeData.universeUUID);
        }
        onHide();
      },
      onError: (resp: any) => {
        toast.error(createErrorMessage(resp));
        onHide();
      }
    }
  );

  const submit = (runOnlyPrechecks: boolean) =>
    handleSubmit(() => doUpgradeVM.mutate({ runOnlyPrechecks }));

  const onNext = () => {
    if (unselected.length > 0 && !skipWarningShown) {
      setSkipWarningShown(true);
      return;
    }
    setStep(STEP.UPGRADE_PACE);
  };

  const renderBundleName = (bundle: ImageBundle) => (
    <>
      {bundle.name}
      {bundle.metadata?.type === ImageBundleType.YBA_ACTIVE && <ImageBundleYBActiveTag />}
      {bundle.useAsDefault && <ImageBundleDefaultTag />}
    </>
  );

  const renderStep = (index: number, label: string) => {
    const done = step > index;
    const active = step === index;
    return (
      <div className={classes.step}>
        <div
          className={[
            classes.counter,
            !active && !done ? classes.counterInactive : '',
            done ? classes.counterDone : ''
          ].join(' ')}
        >
          {done ? <StepCheckIcon /> : index}
        </div>
        <span className={[classes.stepLabel, !active ? classes.stepLabelInactive : ''].join(' ')}>
          {label}
        </span>
      </div>
    );
  };

  const renderCard = (row: ProviderUpgradeRow) => {
    const provider = row.provider as any;
    const current: ImageBundle | undefined = find(provider.imageBundles, {
      uuid: row.currentBundleUuid
    });
    return (
      <div key={provider.uuid} className={classes.card} data-testid={`provider-${provider.uuid}`}>
        <div className={classes.cardTitle}>
          <CloudIconBox code={provider.code} size={20} />
          {cloudLabel(row)}
        </div>
        <div className={classes.row}>
          <span className={classes.rowLabel}>{t('currentVersion')}</span>
          <span className={classes.rowValue}>
            {current?.name ?? '-'}
            {current?.metadata?.type === ImageBundleType.YBA_DEPRECATED && (
              <ImageBundleDefaultTag
                text={t('retired')}
                icon={<></>}
                tooltip={t('retiredTooltip')}
              />
            )}
          </span>
        </div>
        <div className={classes.row}>
          <span className={classes.rowLabel}>{t('targetVersion')}</span>
          {row.upgradable ? (
            <div className={classes.select}>
              <YBSelectField
                control={control}
                name={provider.uuid}
                renderValue={(value) => {
                  const bundle: ImageBundle | undefined = find(provider.imageBundles, {
                    uuid: value
                  });
                  return bundle ? (
                    <span className={classes.rowValue}>{renderBundleName(bundle)}</span>
                  ) : (
                    <span style={{ color: '#97a5b0' }}>{t('selectTargetVersion')}</span>
                  );
                }}
                fullWidth
              >
                {(provider.imageBundles ?? [])
                  .filter(
                    (img: ImageBundle) =>
                      img.details.arch === current?.details.arch && img.uuid !== current?.uuid
                  )
                  .map((img: ImageBundle) => (
                    <MenuItem key={img.uuid} value={img.uuid} className={classes.rowValue}>
                      {renderBundleName(img)}
                    </MenuItem>
                  ))}
              </YBSelectField>
            </div>
          ) : (
            <span className={`${classes.rowValue} ${classes.manualRow}`}>
              <span className={classes.manualTag}>{t('manualUpgradeRequired')}</span>
              <a
                className={classes.guideLink}
                href={MANUAL_UPGRADE_GUIDE_URL}
                target="_blank"
                rel="noopener noreferrer"
              >
                {t('viewPatchingGuide')}
              </a>
            </span>
          )}
        </div>
        {showSkipWarning && row.upgradable && !selections[provider.uuid] && (
          <div className={classes.microcopy}>
            <i className={`fa fa-exclamation-triangle ${classes.warningIcon}`} />
            {t('noTargetMicrocopy', { cloud: cloudLabel(row) })}
          </div>
        )}
      </div>
    );
  };

  const renderLinuxVersionStep = () => (
    <div className={classes.section}>
      {!prerequisiteDismissed && (
        <div className={classes.prerequisite}>
          <span style={{ fontSize: '32px' }}>{t('beforeYouUpgradeIcon')}</span>
          <div>
            <div className={classes.prerequisiteTitle}>{t('beforeYouUpgradeTitle')}</div>
            <div className={classes.prerequisiteText}>{t('beforeYouUpgradeText')}</div>
          </div>
          <i
            className={`fa fa-close ${classes.prerequisiteClose}`}
            role="button"
            aria-label={t('close', { keyPrefix: 'common' })}
            onClick={() => setPrerequisiteDismissed(true)}
          />
        </div>
      )}
      <div className={classes.heading}>{t('linuxVersionHeading')}</div>
      <div className={classes.question}>{t('linuxVersionQuestion')}</div>
      {rows.map(renderCard)}
      {(showSkipWarning || hasDifferentVersions) && (
        <div className={classes.note} data-testid="UpgradeLinuxVersionModal-SameVersionNote">
          <i className={`fa fa-exclamation-triangle ${classes.noteIcon}`} />
          <span className={classes.noteText}>
            <b>{t('noteLabel')}</b> {t('sameVersionRecommendation')}
          </span>
        </div>
      )}
    </div>
  );

  const renderUpgradePaceStep = () => (
    <div className={classes.section}>
      <div className={classes.heading}>{t('upgradePace')}</div>
      <div className={classes.paceCard}>
        <Typography variant="body2" className={classes.paceTitle}>
          {t('rollingUpgrade')}
        </Typography>
        <div className={classes.batchSettings}>
          <div className={`${classes.row} ${classes.paceRow}`}>
            <span className={classes.paceLabel}>{t('maxNodesPerBatch')}</span>
            <div className={classes.numberInput}>
              {/* 1 is the only option: the payload pins rollMaxBatchSize to 1 because the backend would otherwise pick a batch size when batch rolling is enabled. */}
              <YBSelectField control={control} name="maxNodesPerBatch" fullWidth>
                <MenuItem value={1}>1</MenuItem>
              </YBSelectField>
            </div>
            <YBTooltip title={t('maxNodePerBatchTooltip')}>
              <MoreDetailsIcon />
            </YBTooltip>
          </div>
          <div className={`${classes.row} ${classes.paceRow}`}>
            <span className={classes.paceLabel}>{t('waitBetweenBatches')}</span>
            <div className={classes.numberInput}>
              <YBInputField control={control} name="sleepAfterInSeconds" type="number" />
            </div>
            <span style={{ fontSize: '13px' }}>{t('seconds')}</span>
            <YBTooltip title={t('waitBetweenBatchesTooltip')}>
              <MoreDetailsIcon />
            </YBTooltip>
          </div>
        </div>
      </div>
      <div className={classes.restrictions}>
        <span className={classes.restrictionTag}>
          <RestrictionTagIcon />
          {t('temporaryRestrictions')}
        </span>
        <ul style={{ margin: 0, paddingLeft: '18px' }}>
          <li>{t('restrictionOperationsBlocked')}</li>
          <li>{t('restrictionSlowerPerformance')}</li>
        </ul>
      </div>
    </div>
  );

  return (
    <YBModal
      open={visible}
      onClose={onHide}
      title={t('title')}
      dialogContentProps={{ dividers: true, style: { padding: 0, overflow: 'visible' } }}
      // The dialog grows with its content and the page scrolls, not an inner area.
      size="fit"
      scroll="body"
      overrideWidth={'1000px'}
      footerAccessory={
        <div style={{ display: 'flex', alignItems: 'center', gap: '8px', width: '100%' }}>
          <YBButton
            type="button"
            variant="secondary"
            style={{ marginRight: 'auto' }}
            data-testid="UpgradeLinuxVersionModal-CancelButton"
            onClick={onHide}
          >
            {t('cancel', { keyPrefix: 'common' })}
          </YBButton>
          {step === STEP.LINUX_VERSION ? (
            <>
              <YBButton
                type="button"
                variant="secondary"
                disabled={selectedCount === 0}
                onClick={submit(true)}
                data-testid="UpgradeLinuxVersionModal-PrecheckButton"
              >
                {t('runPrecheckOnlyButton')}
              </YBButton>
              <YBButton
                variant="primary"
                disabled={selectedCount === 0}
                onClick={onNext}
                data-testid="UpgradeLinuxVersionModal-NextButton"
              >
                {showSkipWarning ? t('continueWithout', { providers: unselectedNames }) : t('next')}
              </YBButton>
            </>
          ) : (
            <>
              <YBButton
                type="button"
                variant="secondary"
                onClick={() => setStep(STEP.LINUX_VERSION)}
                data-testid="UpgradeLinuxVersionModal-BackButton"
              >
                {t('back')}
              </YBButton>
              <YBButton
                variant="primary"
                onClick={submit(false)}
                data-testid="UpgradeLinuxVersionModal-UpgradeButton"
              >
                {t('submitLabel')}
              </YBButton>
            </>
          )}
        </div>
      }
    >
      <div className={classes.body}>
        <div className={classes.main}>
          <div className={classes.stepper}>
            {renderStep(STEP.LINUX_VERSION, t('stepLinuxVersion'))}
            <StepArrowIcon style={{ transform: 'rotate(180deg)' }} />
            {renderStep(STEP.UPGRADE_PACE, t('stepUpgradePace'))}
          </div>
          {step === STEP.LINUX_VERSION ? renderLinuxVersionStep() : renderUpgradePaceStep()}
        </div>
        <div className={classes.summary}>
          <div className={classes.summaryCard}>
            <div className={classes.summaryHeader}>{t('summary')}</div>
            <div className={classes.summaryBody}>
              <div>
                <div className={classes.metaLabel}>{t('targetVersion')}</div>
                {selectedCount === 0 ? (
                  <div className={classes.metaValue}>-</div>
                ) : (
                  upgradableRows
                    .filter((row) => selections[row.provider.uuid])
                    .map((row) => (
                      <div key={row.provider.uuid} className={classes.summaryItem}>
                        <div className={classes.summaryCloud}>
                          <CloudIconBox code={row.provider.code} size={16} />
                          {cloudLabel(row)}
                        </div>
                        <div className={classes.metaValue}>{selectedBundleOf(row)?.name}</div>
                      </div>
                    ))
                )}
              </div>
              {step === STEP.UPGRADE_PACE && (
                <>
                  <div>
                    <div className={`${classes.metaLabel} ${classes.metaLabelTight}`}>
                      {t('upgradePace')}
                    </div>
                    <div className={`${classes.metaPlain} ${classes.metaPlainPadded}`}>
                      {t('rollingUpgrade')}
                    </div>
                  </div>
                  <div>
                    <div className={`${classes.metaLabel} ${classes.batchTitle}`}>{t('batch')}</div>
                    <div className={classes.batchGrid}>
                      <div className={classes.batchCol}>
                        <span className={classes.batchLabel}>{t('maxBatchSize')}</span>
                        <span className={classes.batchLabel}>{t('waitTime')}</span>
                      </div>
                      <div className={classes.batchCol}>
                        <span className={classes.metaPlain}>
                          {t('maxBatchSizeValue', { count: 1 })}
                        </span>
                        <span className={classes.metaPlain}>
                          {t('waitTimeValue', { seconds: waitSeconds })}
                        </span>
                      </div>
                    </div>
                  </div>
                </>
              )}
            </div>
          </div>
        </div>
      </div>
    </YBModal>
  );
};
