import type { ReactNode } from 'react';
import { render, screen } from '@testing-library/react';
import userEvent from '@testing-library/user-event';
import i18n from 'i18next';
import { initReactI18next } from 'react-i18next';
import { describe, expect, it, vi } from 'vitest';
import en from '@app/translations/en.json';
import { SameFeaturesNewHomeModal } from './SameFeaturesNewHomeModal';

void i18n.use(initReactI18next).init({
  resources: { en },
  lng: 'en',
  interpolation: { escapeValue: false }
});

// Keeps rendering after `open` turns false, like the real dialog while it animates out.
vi.mock('@yugabyte-ui-library/core', async (importOriginal) => {
  const mod = await importOriginal<typeof import('@yugabyte-ui-library/core')>();
  const YBModalMock = ({
    title,
    children,
    customButtonTemplate
  }: {
    title: string;
    children?: ReactNode;
    customButtonTemplate?: ReactNode;
  }) => (
    <div data-testid="modal">
      <h1>{title}</h1>
      {children}
      {customButtonTemplate}
    </div>
  );
  return { ...mod, YBModal: YBModalMock };
});

const noop = () => undefined;

describe('SameFeaturesNewHomeModal', () => {
  it('shows the Metrics and Queries cards without the audit log for Variant 1', () => {
    render(
      <SameFeaturesNewHomeModal
        open
        onClose={noop}
        showAuditLogSection={false}
        showMetrics
        showQueries
      />
    );
    expect(screen.getByText('Same features, new home')).toBeInTheDocument();
    expect(screen.queryByText('Database audit log')).toBeNull();
    expect(screen.getByText('Slow Queries')).toBeInTheDocument();
    expect(screen.getByText('Live Queries')).toBeInTheDocument();
    expect(screen.getAllByText('Monitoring')).toHaveLength(3);
  });

  it('shows the audit-log card first for Variant 2', () => {
    render(
      <SameFeaturesNewHomeModal open onClose={noop} showAuditLogSection showMetrics showQueries />
    );
    expect(screen.getByText('Database audit logs settings')).toBeInTheDocument();
    expect(screen.getByText('Telemetry Export')).toBeInTheDocument();
    expect(screen.getAllByText('Settings')).toHaveLength(2);
    const text = screen.getByTestId('modal').textContent ?? '';
    expect(text.indexOf('Database audit log')).toBeLessThan(text.indexOf('Slow Queries'));
  });

  it('leaves out the cards for features the customer hides', () => {
    const { unmount } = render(
      <SameFeaturesNewHomeModal
        open
        onClose={noop}
        showAuditLogSection={false}
        showMetrics={false}
        showQueries
      />
    );
    expect(screen.getAllByText('Monitoring')).toHaveLength(2);
    expect(screen.getByText('Slow Queries')).toBeInTheDocument();
    unmount();

    render(
      <SameFeaturesNewHomeModal
        open
        onClose={noop}
        showAuditLogSection={false}
        showMetrics
        showQueries={false}
      />
    );
    expect(screen.getAllByText('Monitoring')).toHaveLength(1);
    expect(screen.queryByText('Slow Queries')).toBeNull();
  });

  it('keeps the audit-log card while closing after the audit-log step is dismissed', () => {
    const { rerender } = render(
      <SameFeaturesNewHomeModal open onClose={noop} showAuditLogSection showMetrics showQueries />
    );
    rerender(
      <SameFeaturesNewHomeModal
        open={false}
        onClose={noop}
        showAuditLogSection={false}
        showMetrics
        showQueries
      />
    );
    expect(screen.getByText('Database audit log')).toBeInTheDocument();
  });

  it('shows the audit-log card when the new-UI flag turns it on before opening', () => {
    const { rerender } = render(
      <SameFeaturesNewHomeModal
        open={false}
        onClose={noop}
        showAuditLogSection={false}
        showMetrics
        showQueries
      />
    );
    rerender(
      <SameFeaturesNewHomeModal open onClose={noop} showAuditLogSection showMetrics showQueries />
    );
    expect(screen.getByText('Database audit log')).toBeInTheDocument();
  });

  it('calls onClose when Close is clicked', async () => {
    const onClose = vi.fn();
    const user = userEvent.setup();
    render(
      <SameFeaturesNewHomeModal
        open
        onClose={onClose}
        showAuditLogSection={false}
        showMetrics
        showQueries
      />
    );
    await user.click(screen.getByTestId('same-features-new-home-modal-close'));
    expect(onClose).toHaveBeenCalledTimes(1);
  });
});
