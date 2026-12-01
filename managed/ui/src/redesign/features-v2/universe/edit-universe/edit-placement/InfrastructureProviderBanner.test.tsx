import { render, screen } from '@testing-library/react';
import { ThemeProvider } from '@material-ui/core';
import { Provider } from 'react-redux';
import { createStore } from 'redux';
import { describe, expect, it, vi } from 'vitest';
import { mainTheme } from '@app/redesign/theme/mainTheme';
import { InfrastructureProviderBanner } from './InfrastructureProviderBanner';

vi.mock('react-i18next', () => ({
  useTranslation: () => ({
    t: (key: string, opts?: { count?: number }) =>
      opts?.count === undefined ? key : `${key}:${opts.count}`
  })
}));

const store = createStore(() => ({}));

function renderBanner(addedProviderCodes?: string[]) {
  return render(
    <ThemeProvider theme={mainTheme}>
      <Provider store={store}>
        <InfrastructureProviderBanner
          providers={[{ code: 'aws', inUse: true }]}
          canAddProvider={false}
          addedProviderCodes={addedProviderCodes}
          onAddProviderClick={vi.fn()}
          onAddRegionsClick={vi.fn()}
          onDismissNotice={vi.fn()}
        />
      </Provider>
    </ThemeProvider>
  );
}

describe('InfrastructureProviderBanner added notice', () => {
  it('is hidden without added providers', () => {
    renderBanner([]);
    expect(screen.queryByTestId('infra-provider-added-notice')).not.toBeInTheDocument();
  });

  it('covers every provider added in one save', () => {
    const iconCount = (codes: string[]) => {
      const { unmount } = renderBanner(codes);
      const count = screen
        .getByTestId('infra-provider-added-notice')
        .querySelectorAll('svg').length;
      unmount();
      return count;
    };
    expect(iconCount(['aws', 'azu'])).toBeGreaterThan(iconCount(['aws']));

    renderBanner(['aws', 'azu']);
    const notice = screen.getByTestId('infra-provider-added-notice');
    expect(notice).toHaveTextContent('newProviderAdded:2');
    expect(notice).toHaveTextContent('addRegionsWithProvider:2');
  });
});
