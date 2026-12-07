import { render, screen } from '@testing-library/react';
import userEvent from '@testing-library/user-event';
import i18n from 'i18next';
import { initReactI18next } from 'react-i18next';
import { QueryClient, QueryClientProvider } from 'react-query';
import { describe, expect, it, vi } from 'vitest';
import en from '@app/translations/en.json';
import { RuntimeConfigKey } from '@app/redesign/helpers/constants';
import { ENABLE_NEW_EXPERIENCE_DOCS_URL } from '../modals/HelperComponent';
import { OnBoardingBanner } from './OnBoardingBanner';

void i18n.use(initReactI18next).init({
  resources: { en },
  lng: 'en',
  interpolation: { escapeValue: false }
});

// New experience on, but not for all users: SuperAdmins see the opt-in banner with the
// "Try it first on your account" toggle and its info tooltip.
vi.mock('@app/redesign/helpers/api', async (importOriginal) => {
  const mod = await importOriginal<typeof import('@app/redesign/helpers/api')>();
  return {
    ...mod,
    api: {
      ...mod.api,
      fetchRuntimeConfigs: () =>
        Promise.resolve({
          configEntries: [
            { key: RuntimeConfigKey.ENABLE_V2_EDIT_UNIVERSE_UI, value: 'true' },
            { key: RuntimeConfigKey.ENABLE_NEW_UNIVERSE_EXPERIENCE_FOR_ALL_USERS, value: 'false' }
          ]
        })
    }
  };
});

vi.mock('react-redux', async (importOriginal) => ({
  ...(await importOriginal<typeof import('react-redux')>()),
  useSelector: (selector: (state: unknown) => unknown) =>
    selector({ customer: { currentUser: { data: { uuid: 'user-uuid', role: 'SuperAdmin' } } } })
}));

const renderBanner = () =>
  render(
    <QueryClientProvider
      client={new QueryClient({ defaultOptions: { queries: { retry: false } } })}
    >
      <OnBoardingBanner />
    </QueryClientProvider>
  );

describe('OnBoardingBanner', () => {
  it('links "Find out more" in the "Try it first" tooltip to the enable-the-new-experience docs', async () => {
    const user = userEvent.setup();
    renderBanner();

    const toggleLabel = await screen.findByText('Try it first on your account');
    const infoIcon = toggleLabel.nextElementSibling as HTMLElement;
    await user.hover(infoIcon);

    const link = await screen.findByRole('link', { name: 'Find out more' });
    expect(link).toHaveAttribute('href', ENABLE_NEW_EXPERIENCE_DOCS_URL);
    expect(link).toHaveAttribute(
      'href',
      'https://docs.yugabyte.com/stable/yugabyte-platform/yba-overview/#enable-the-new-experience'
    );
  });
});
