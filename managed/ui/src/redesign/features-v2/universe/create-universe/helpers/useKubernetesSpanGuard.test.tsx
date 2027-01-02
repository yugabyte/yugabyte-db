import { describe, expect, it } from 'vitest';
import { act, render } from '@testing-library/react';
import { useForm } from 'react-hook-form';
import { useKubernetesSpanGuard } from './useKubernetesSpanGuard';
import { CLOUD } from '../fields/FieldNames';

const setup = () => {
  let form!: ReturnType<typeof useForm<any>>;
  let warning = false;
  const Harness = () => {
    form = useForm<any>({ defaultValues: { cloud: 'kubernetes' } });
    warning = useKubernetesSpanGuard(form.watch(CLOUD), form.setValue);
    return null;
  };
  render(<Harness />);
  return { form: () => form, warning: () => warning };
};

describe('useKubernetesSpanGuard', () => {
  it('reverts span-on with Kubernetes selected and warns until another cloud is picked', () => {
    const h = setup();
    expect(h.warning()).toBe(false);

    act(() => h.form().setValue(CLOUD, ['kubernetes']));
    expect(h.form().getValues(CLOUD)).toBe('kubernetes');
    expect(h.warning()).toBe(true);

    act(() => h.form().setValue(CLOUD, 'aws'));
    expect(h.warning()).toBe(false);
  });
});
