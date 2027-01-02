import { FC } from 'react';
import { render, screen } from '@testing-library/react';
import { FormProvider, useForm, useWatch } from 'react-hook-form';
import { ThemeProvider } from '@material-ui/core';
import { YBThemeProvider, yba } from '@yugabyte-ui-library/core';
import { describe, expect, it, vi } from 'vitest';
import { mainTheme } from '@app/redesign/theme/mainTheme';
import { ArchitectureType } from '@app/redesign/features-v2/universe/create-universe/helpers/constants';
import { CPUArchField } from './CPUArchField';

vi.mock('react-i18next', () => ({
  useTranslation: () => ({ t: (key: string) => key })
}));

const ArchValue: FC = () => <span data-testid="arch">{useWatch({ name: 'arch' })}</span>;

const Harness: FC<{ locked: boolean }> = ({ locked }) => {
  const methods = useForm({ defaultValues: { arch: ArchitectureType.ARM64 } as any });
  return (
    <FormProvider {...methods}>
      <CPUArchField disabled={locked} locked={locked} supportedArchs={[ArchitectureType.X86_64]} />
      <ArchValue />
    </FormProvider>
  );
};

const renderField = (locked: boolean) =>
  render(
    <ThemeProvider theme={mainTheme}>
      <YBThemeProvider theme={yba.ybaTheme}>
        <Harness locked={locked} />
      </YBThemeProvider>
    </ThemeProvider>
  );

describe('CPUArchField', () => {
  it('keeps a locked architecture and reports that the provider has no image for it', () => {
    renderField(true);
    expect(screen.getByTestId('arch')).toHaveTextContent(ArchitectureType.ARM64);
    expect(screen.getByTestId('cpu-architecture-locked-error')).toHaveTextContent(
      'cpuArchLockedUnsupported'
    );
  });
});
