import { render, screen, within } from '@testing-library/react';
import userEvent from '@testing-library/user-event';
import { ThemeProvider } from '@material-ui/core';
import { YBThemeProvider, yba } from '@yugabyte-ui-library/core';
import { describe, expect, it, vi } from 'vitest';
import { mainTheme } from '@app/redesign/theme/mainTheme';
import { EditUniverseContext, EditUniverseTabs } from '../EditUniverseContext';
import {
  makeMultiProviderUniverse,
  makeProviderRegions
} from '../__fixtures__/editUniverseFixtures';
import { InfrastructureProvidersCard } from './InfrastructureProvidersCard';

vi.mock('react-i18next', () => ({
  useTranslation: () => ({ t: (key: string) => key }),
  Trans: ({ i18nKey }: { i18nKey?: string }) => i18nKey ?? null
}));

const PROVIDERS = [
  { uuid: 'aws-uuid', code: 'aws', name: 'aws-1', nodeCount: 3, inUse: true },
  { uuid: 'azu-uuid', code: 'azu', name: 'azure-1', nodeCount: 0, inUse: false }
];

function renderCard(onDismiss = vi.fn(), providers = PROVIDERS) {
  return render(
    <ThemeProvider theme={mainTheme}>
      <YBThemeProvider theme={yba.ybaTheme}>
        <EditUniverseContext.Provider
          value={{
            activeTab: EditUniverseTabs.PLACEMENT,
            universeData: makeMultiProviderUniverse(),
            providerRegions: makeProviderRegions()
          }}
        >
          <InfrastructureProvidersCard
            universeUuid="u"
            providers={providers}
            onAddClick={vi.fn()}
            onEditClick={vi.fn()}
            addedProviderCodes={['azu']}
            onDismissAddedBanner={onDismiss}
            onAddRegionsClick={vi.fn()}
          />
        </EditUniverseContext.Provider>
      </YBThemeProvider>
    </ThemeProvider>
  );
}

describe('InfrastructureProvidersCard', () => {
  it('scales chip logos to 16px instead of cropping the 32px library icons', () => {
    renderCard();
    for (const code of ['aws', 'azu']) {
      const svg = within(screen.getByTestId(`provider-chip-${code}`))
        .getByTestId(`provider-glyph-${code}`)
        .querySelector('svg')!;
      expect(svg).toHaveAttribute('width', '16');
      expect(svg).toHaveAttribute('height', '16');
      expect(svg).toHaveAttribute('viewBox', '0 0 32 32');
    }
  });

  it('shows the added provider as a circled 28px logo and dismisses the banner', async () => {
    const onDismiss = vi.fn();
    renderCard(onDismiss);
    const banner = screen.getByTestId('provider-added-banner');
    const logo = banner.querySelector('svg')!;
    expect(logo).toHaveAttribute('width', '28');
    expect(logo).toHaveAttribute('height', '28');
    await userEvent.click(within(banner).getByTestId('provider-added-banner-close'));
    expect(onDismiss).toHaveBeenCalled();
  });

  it('hides Add New Provider when the universe has a Kubernetes provider', () => {
    renderCard(vi.fn(), [
      { uuid: 'k8s-uuid', code: 'kubernetes', name: 'k8s-1', nodeCount: 3, inUse: true }
    ]);
    expect(screen.queryByTestId('add-new-provider-button')).not.toBeInTheDocument();
    expect(screen.queryByTestId('max-providers-reached')).not.toBeInTheDocument();
  });
});
