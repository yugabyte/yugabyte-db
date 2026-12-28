import React from 'react';
import { fireEvent, render, screen } from '@testing-library/react';
import { describe, expect, it, vi } from 'vitest';
import { YBThemeProvider, coreTheme } from '@yugabyte-ui-library/core';
import { ResizeUpdateOption } from '@app/v2/api/yugabyteDBAnywhereV2APIs.schemas';
import {
  ReviewHardwareChangesModal,
  getChangedStorageKeys,
  getCooldownEndTime,
  type HardwareReviewSection
} from './ReviewHardwareChangesModal';

vi.mock('react-redux', () => ({
  useSelector: (fn: (s: unknown) => unknown) =>
    fn({ customer: { currentUser: { data: { timezone: 'UTC' } } } })
}));

vi.mock('react-i18next', () => ({
  useTranslation: () => ({
    t: (key: string) => key,
    i18n: { changeLanguage: () => new Promise(() => {}) }
  }),
  Trans: ({ i18nKey }: { i18nKey?: string; children?: React.ReactNode }) => (
    <span>{i18nKey ?? null}</span>
  )
}));

vi.mock('@yugabyte-ui-library/core', async (importOriginal) => {
  const actual = await importOriginal<typeof import('@yugabyte-ui-library/core')>();
  return {
    ...actual,
    YBAlert: ({
      text,
      variant
    }: {
      text: React.ReactNode;
      variant?: string;
    }) => (
      <div data-testid="hardware-alert" data-variant={variant}>
        {text}
      </div>
    ),
    YBRadio: ({
      checked,
      disabled,
      onChange,
      dataTestId,
      value,
      label
    }: {
      checked?: boolean;
      disabled?: boolean;
      onChange?: () => void;
      dataTestId: string;
      value: string;
      label?: React.ReactNode;
    }) => (
      <label>
        <input
          type="radio"
          data-testid={dataTestId}
          value={value}
          checked={!!checked}
          disabled={!!disabled}
          onChange={() => onChange?.()}
        />
        {label}
      </label>
    ),
    YBInput: ({
      value,
      onChange,
      dataTestId,
      inputProps
    }: {
      value?: string;
      onChange?: (e: React.ChangeEvent<HTMLInputElement>) => void;
      dataTestId?: string;
      inputProps?: { 'data-testid'?: string };
    }) => (
      <input
        data-testid={dataTestId ?? inputProps?.['data-testid']}
        value={value}
        onChange={onChange}
      />
    ),
    yba: {
      ...actual.yba,
      YBModal: ({
        open,
        children,
        onSubmit,
        submitLabel,
        buttonProps
      }: {
        open: boolean;
        children: React.ReactNode;
        onSubmit?: () => void;
        submitLabel?: string;
        buttonProps?: { primary?: { disabled?: boolean; dataTestId?: string } };
      }) =>
        open ? (
          <div>
            {children}
            <button
              data-testid={buttonProps?.primary?.dataTestId ?? 'submit'}
              disabled={buttonProps?.primary?.disabled}
              onClick={onSubmit}
            >
              {submitLabel}
            </button>
          </div>
        ) : null
    }
  };
});

const sections: HardwareReviewSection[] = [
  {
    current: {
      instanceType: 'c5.xlarge',
      instanceTypeLabel: 'c5.xlarge',
      volumeSize: 100,
      numVolumes: 1
    },
    next: {
      instanceType: 'c5.2xlarge',
      instanceTypeLabel: 'c5.2xlarge',
      volumeSize: 200,
      numVolumes: 1
    }
  }
];

function renderReview(
  props: Partial<React.ComponentProps<typeof ReviewHardwareChangesModal>> = {}
) {
  const onConfirm = vi.fn();
  const onClose = vi.fn();
  render(
    <YBThemeProvider theme={coreTheme}>
      <ReviewHardwareChangesModal
        visible
        sections={sections}
        onClose={onClose}
        onConfirm={onConfirm}
        resizeOptions={[ResizeUpdateOption.SMART_RESIZE, ResizeUpdateOption.FULL_MOVE]}
        replicationFactor={3}
        {...props}
      />
    </YBThemeProvider>
  );
  return { onConfirm, onClose };
}

describe('ReviewHardwareChangesModal', () => {
  it('hides full move behind "Show other option" and defaults to rolling', () => {
    const { onConfirm } = renderReview();

    expect(screen.getByTestId('hardware-rolling-restart')).toBeChecked();
    expect(screen.getByTestId('hardware-delay-seconds-input')).toBeInTheDocument();
    expect(screen.queryByTestId('hardware-migrate-nodes')).not.toBeInTheDocument();
    expect(screen.getByTestId('edit-hardware-confirm-and-apply')).toHaveTextContent(
      'rollingRestartCta'
    );

    fireEvent.click(screen.getByTestId('edit-hardware-confirm-and-apply'));
    expect(onConfirm).toHaveBeenCalledWith(
      expect.objectContaining({ strategy: 'rolling', delaySeconds: 240 })
    );
  });

  it('reveals full move with a warning tag, and hiding it falls back to rolling', () => {
    renderReview();

    fireEvent.click(screen.getByTestId('hardware-toggle-other-option'));
    expect(screen.getByText('hideOtherOption')).toBeInTheDocument();
    expect(screen.getByTestId('hardware-migrate-nodes')).not.toBeDisabled();
    expect(screen.getByText('takesSeveralHours')).toBeInTheDocument();

    fireEvent.click(screen.getByTestId('hardware-migrate-nodes'));
    expect(screen.getByTestId('edit-hardware-confirm-and-apply')).toHaveTextContent(
      'migrateNodesCta'
    );

    fireEvent.click(screen.getByTestId('hardware-toggle-other-option'));
    expect(screen.queryByTestId('hardware-migrate-nodes')).not.toBeInTheDocument();
    expect(screen.getByTestId('hardware-rolling-restart')).toBeChecked();
  });

  it('preselects full move and shows a disabled resize row when only FULL_MOVE is available', () => {
    const { onConfirm } = renderReview({
      resizeOptions: [ResizeUpdateOption.FULL_MOVE]
    });

    expect(screen.getByTestId('hardware-migrate-nodes')).toBeChecked();
    expect(screen.getByTestId('hardware-resize-nodes-disabled')).toBeDisabled();
    expect(screen.queryByTestId('hardware-rolling-restart')).not.toBeInTheDocument();
    expect(screen.queryByTestId('hardware-toggle-other-option')).not.toBeInTheDocument();
    expect(screen.queryByText('availableAt')).not.toBeInTheDocument();

    fireEvent.click(screen.getByTestId('edit-hardware-confirm-and-apply'));
    expect(onConfirm).toHaveBeenCalledWith(expect.objectContaining({ strategy: 'migrate' }));
  });

  it('shows when the resize cool-down ends', () => {
    renderReview({
      resizeOptions: [ResizeUpdateOption.FULL_MOVE],
      resizeRestrictions: [
        'Resize cooldown in AWS (5 hours) is still active, retry in 10 minute(s)'
      ]
    });

    expect(screen.getByText('availableAt')).toBeInTheDocument();
  });

  it('parses the cool-down end from the server restriction text', () => {
    const now = new Date('2026-01-01T00:00:00Z');
    expect(
      getCooldownEndTime(
        ['Resize cooldown in aws (6 hours) is still active, retry in 10 minute(s)'],
        now
      )
    ).toEqual(new Date('2026-01-01T00:10:00Z'));
    expect(getCooldownEndTime(['Placement has changed'], now)).toBeUndefined();
    expect(getCooldownEndTime(undefined, now)).toBeUndefined();
  });

  it('uses pod wording and no delay input for K8s', () => {
    renderReview({ isK8s: true, replicationFactor: 3 });

    expect(screen.getByText('rollingRestartPod')).toBeInTheDocument();
    expect(screen.queryByTestId('hardware-delay-seconds-input')).not.toBeInTheDocument();
    expect(screen.getByTestId('edit-hardware-confirm-and-apply')).toHaveTextContent(
      'rollingRestartCtaPod'
    );

    fireEvent.click(screen.getByTestId('hardware-toggle-other-option'));
    expect(screen.getByText('migrateNodesPod')).toBeInTheDocument();
    expect(screen.getByText('migrateNodesDescriptionPod')).toBeInTheDocument();
  });

  it('offers no update method and disables confirm when the options check failed', () => {
    renderReview({ optionsCheckFailed: true, resizeOptions: [] });

    expect(screen.getByText('optionsCheckFailed')).toBeInTheDocument();
    expect(screen.queryByTestId('hardware-rolling-restart')).not.toBeInTheDocument();
    expect(screen.queryByTestId('hardware-migrate-nodes')).not.toBeInTheDocument();
    expect(screen.queryByTestId('hardware-resize-nodes-disabled')).not.toBeInTheDocument();
    const confirm = screen.getByTestId('edit-hardware-confirm-and-apply');
    expect(confirm).toBeDisabled();
    expect(confirm).toHaveTextContent('applyChanges');
  });

  it('uses a neutral confirm label while the options are loading', () => {
    renderReview({ isLoadingOptions: true, resizeOptions: undefined });

    expect(screen.getByTestId('edit-hardware-confirm-and-apply')).toHaveTextContent(
      'applyChanges'
    );
  });

  it('shows only rolling, without the toggle, when only SMART_RESIZE is available', () => {
    renderReview({
      resizeOptions: [ResizeUpdateOption.SMART_RESIZE]
    });

    expect(screen.queryByTestId('hardware-migrate-nodes')).not.toBeInTheDocument();
    expect(screen.queryByTestId('hardware-toggle-other-option')).not.toBeInTheDocument();
    expect(screen.getByTestId('hardware-rolling-restart')).not.toBeDisabled();
    expect(screen.getByTestId('hardware-delay-seconds-input')).toBeInTheDocument();
  });

  it('shows a static resize card for SMART_RESIZE_NON_RESTART only', () => {
    const { onConfirm } = renderReview({
      resizeOptions: [ResizeUpdateOption.SMART_RESIZE_NON_RESTART]
    });

    expect(screen.getByTestId('hardware-non-restart-resize')).toBeInTheDocument();
    expect(screen.queryByTestId('hardware-rolling-restart')).not.toBeInTheDocument();
    expect(screen.queryByTestId('hardware-delay-seconds-input')).not.toBeInTheDocument();
    expect(screen.getByTestId('edit-hardware-confirm-and-apply')).toHaveTextContent('resizeNodes');

    fireEvent.click(screen.getByTestId('edit-hardware-confirm-and-apply'));
    expect(onConfirm).toHaveBeenCalledWith(expect.objectContaining({ strategy: 'rolling' }));
  });

  it('shows the resize card and keeps the toggle when FULL_MOVE and NON_RESTART are both available', () => {
    renderReview({
      resizeOptions: [ResizeUpdateOption.FULL_MOVE, ResizeUpdateOption.SMART_RESIZE_NON_RESTART]
    });

    expect(screen.getByTestId('hardware-non-restart-resize')).toBeInTheDocument();
    expect(screen.queryByTestId('hardware-rolling-restart')).not.toBeInTheDocument();
    expect(screen.getByTestId('edit-hardware-confirm-and-apply')).toHaveTextContent('resizeNodes');

    fireEvent.click(screen.getByTestId('hardware-toggle-other-option'));
    expect(screen.getByTestId('hardware-migrate-nodes')).toBeInTheDocument();
  });

  it('shows RF1 warning instead of online description when RF is 1', () => {
    renderReview({ replicationFactor: 1 });

    expect(screen.getByTestId('hardware-alert')).toHaveAttribute('data-variant', 'error');
    expect(screen.getByText('rollingRestartRf1Warning')).toBeInTheDocument();
    expect(screen.getByText('restartNodes')).toBeInTheDocument();
    expect(screen.getByTestId('edit-hardware-confirm-and-apply')).toHaveTextContent(
      'restartNodesCta'
    );
    expect(screen.queryByText('rollingRestartDescription')).not.toBeInTheDocument();
    expect(screen.getByTestId('hardware-delay-seconds-input')).toBeInTheDocument();
  });

  it('shows online description for RF >= 3', () => {
    renderReview({ replicationFactor: 3 });

    expect(screen.queryByTestId('hardware-alert')).not.toBeInTheDocument();
    expect(screen.getByText('rollingRestartDescription')).toBeInTheDocument();
  });

  it('shows a loading indicator and hides update options while options are loading', () => {
    renderReview({
      resizeOptions: undefined,
      isLoadingOptions: true
    });

    expect(screen.getByTestId('edit-hardware-confirm-and-apply')).toBeDisabled();
    expect(screen.getByTestId('hardware-resize-options-loading')).toBeInTheDocument();
    expect(screen.queryByTestId('hardware-rolling-restart')).not.toBeInTheDocument();
    expect(screen.queryByTestId('hardware-migrate-nodes')).not.toBeInTheDocument();
    expect(screen.queryByText('updateMethod')).not.toBeInTheDocument();
  });

  it('disables confirm when no options are available', () => {
    renderReview({
      resizeOptions: [],
      isLoadingOptions: false
    });

    expect(screen.getByTestId('edit-hardware-confirm-and-apply')).toBeDisabled();
  });

  it('passes migrate strategy when user selects migrate', () => {
    const { onConfirm } = renderReview();

    fireEvent.click(screen.getByTestId('hardware-toggle-other-option'));
    fireEvent.click(screen.getByTestId('hardware-migrate-nodes'));
    fireEvent.click(screen.getByTestId('edit-hardware-confirm-and-apply'));

    expect(onConfirm).toHaveBeenCalledWith(expect.objectContaining({ strategy: 'migrate' }));
  });
});

describe('getChangedStorageKeys', () => {
  const base = {
    storageType: 'GP3',
    diskIops: 3000,
    throughput: 125,
    volumeSize: 100,
    numVolumes: 1
  };

  it('puts volume layout above the combined storage spec card', () => {
    expect(
      getChangedStorageKeys(base, { ...base, storageType: 'IO1', volumeSize: 200 })
    ).toEqual(['volumeLayout', 'storageSpec']);
    expect(getChangedStorageKeys(base, { ...base, diskIops: 4000 })).toEqual(['storageSpec']);
    expect(getChangedStorageKeys(base, { ...base, throughput: 250 })).toEqual(['storageSpec']);
  });

  it('omits storage spec when type, iops, and throughput are unchanged', () => {
    expect(getChangedStorageKeys(base, { ...base, volumeSize: 200 })).toEqual(['volumeLayout']);
  });
});

describe('ReviewHardwareChangesModal storage spec', () => {
  const storageSections: HardwareReviewSection[] = [
    {
      current: {
        storageType: 'GP3',
        diskIops: 3000,
        throughput: 125,
        volumeSize: 100,
        numVolumes: 1
      },
      next: {
        storageType: 'IO1',
        diskIops: 4000,
        throughput: 250,
        volumeSize: 200,
        numVolumes: 1
      }
    }
  ];

  it('combines storage type, iops, and throughput below volume / node', () => {
    renderReview({ sections: storageSections, isAws: true });

    expect(screen.getAllByText('ebsType').length).toBeGreaterThan(0);
    expect(screen.getAllByText('iops').length).toBeGreaterThan(0);
    expect(screen.getAllByText('throughput').length).toBeGreaterThan(0);
    expect(screen.queryByText('storageType')).not.toBeInTheDocument();

    const volumeLabel = screen.getAllByText('volumeAndNode')[0];
    const ebsLabel = screen.getAllByText('ebsType')[0];
    const iopsLabel = screen.getAllByText('iops')[0];
    const throughputLabel = screen.getAllByText('throughput')[0];

    expect(
      volumeLabel.compareDocumentPosition(ebsLabel) & Node.DOCUMENT_POSITION_FOLLOWING
    ).toBeTruthy();
    expect(
      ebsLabel.compareDocumentPosition(iopsLabel) & Node.DOCUMENT_POSITION_FOLLOWING
    ).toBeTruthy();
    expect(
      iopsLabel.compareDocumentPosition(throughputLabel) & Node.DOCUMENT_POSITION_FOLLOWING
    ).toBeTruthy();
  });

  it('uses storage type label for non-AWS providers', () => {
    renderReview({ sections: storageSections, isAws: false });

    expect(screen.getAllByText('storageType').length).toBeGreaterThan(0);
    expect(screen.queryByText('ebsType')).not.toBeInTheDocument();
  });

  it('hides storage-spec sub-fields that are unchanged on both sides (e.g. throughput "-/-")', () => {
    renderReview({
      isAws: true,
      sections: [
        {
          current: {
            storageType: 'IO1',
            diskIops: 1000,
            throughput: null,
            volumeSize: 100,
            numVolumes: 1
          },
          next: {
            storageType: 'IO2',
            diskIops: 2000,
            throughput: null,
            volumeSize: 100,
            numVolumes: 1
          }
        }
      ]
    });

    expect(screen.getAllByText('ebsType').length).toBeGreaterThan(0);
    expect(screen.getAllByText('iops').length).toBeGreaterThan(0);
    expect(screen.queryByText('throughput')).not.toBeInTheDocument();
    expect(screen.queryByText('throughputPod')).not.toBeInTheDocument();
  });
});
