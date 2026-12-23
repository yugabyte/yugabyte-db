import { describe, expect, it } from 'vitest';
import { act, render, waitFor } from '@testing-library/react';
import { useForm } from 'react-hook-form';
import { QueryClient, QueryClientProvider } from 'react-query';
import { ReactNode } from 'react';
import { useGeneralSettingsDefaults } from './useGeneralSettingsDefaults';
import {
  CREATE_UNIVERSE_DB_VERSIONS_QUERY_KEY,
  CREATE_UNIVERSE_PROVIDERS_QUERY_KEY
} from './generalSettingsDefaults';
import { CLOUD } from '../fields/FieldNames';

const providers = [
  { uuid: 'a', code: 'aws', name: 'aws-1', regions: [] },
  { uuid: 'g', code: 'gcp', name: 'gcp-1', regions: [] }
];

const setup = () => {
  const client = new QueryClient({ defaultOptions: { queries: { staleTime: Infinity } } });
  client.setQueryData(CREATE_UNIVERSE_PROVIDERS_QUERY_KEY, providers);
  client.setQueryData(CREATE_UNIVERSE_DB_VERSIONS_QUERY_KEY, []);
  const wrapper = ({ children }: { children: ReactNode }) => (
    <QueryClientProvider client={client}>{children}</QueryClientProvider>
  );
  let form!: ReturnType<typeof useForm<any>>;
  const Harness = () => {
    form = useForm<any>({
      defaultValues: { universeName: 'ab', cloud: ['gcp'], providerConfigurations: [] }
    });
    useGeneralSettingsDefaults(form as any);
    return null;
  };
  render(<Harness />, { wrapper });
  return () => form;
};

describe('useGeneralSettingsDefaults span mode', () => {
  it('keeps the last span provider instead of falling back to the default cloud', async () => {
    const getForm = setup();
    await waitFor(() => expect(getForm().getValues(CLOUD)).toEqual(['gcp']));
    act(() => getForm().setValue(CLOUD, []));
    await waitFor(() => expect(getForm().getValues(CLOUD)).toEqual(['gcp']));
  });
});
