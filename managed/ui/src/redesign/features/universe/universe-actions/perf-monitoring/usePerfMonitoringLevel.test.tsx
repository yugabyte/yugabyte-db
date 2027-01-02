import { FC, useEffect } from 'react';
import { render, waitFor } from '@testing-library/react';
import { QueryClient, QueryClientProvider } from 'react-query';
import { beforeEach, describe, expect, it, vi } from 'vitest';
import { PaRegistrationMode, PerfAdvisorAPI } from '../../../PerfAdvisor/api';
import { usePerfMonitoringLevel } from './usePerfMonitoringLevel';

const toast = { inProgress: vi.fn(() => 'toast'), success: vi.fn(), info: vi.fn(), error: vi.fn() };
vi.mock('@app/redesign/features-v2/universe/create-universe/helpers/ToastUtils', () => ({
  useYBToast: () => toast
}));

let resolveTask: (status: string | undefined) => void = () => {};
vi.mock('../enable-perf-advisor/waitForTaskEnd', () => ({
  waitForTaskEnd: () =>
    new Promise<string | undefined>((resolve) => {
      resolveTask = resolve;
    })
}));

interface HarnessProps {
  universeUuid: string;
  submit: boolean;
  onLevelApplied: (universeUuid: string) => void;
}

const Harness: FC<HarnessProps> = ({ universeUuid, submit, onLevelApplied }) => {
  const applyLevel = usePerfMonitoringLevel({
    universeUuid,
    universeName: universeUuid,
    paUuid: 'pa',
    onLevelApplied
  });
  useEffect(() => {
    if (submit) applyLevel.mutate(PaRegistrationMode.BASIC);
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [submit]);
  return null;
};

describe('usePerfMonitoringLevel', () => {
  beforeEach(() => {
    vi.restoreAllMocks();
    vi.spyOn(PerfAdvisorAPI, 'attachUniverseToPerfAdvisor').mockResolvedValue({
      taskUUID: 'task'
    } as any);
  });

  it('reports the submitted universe when the task ends after the page moved on', async () => {
    const onLevelApplied = vi.fn();
    const client = new QueryClient();
    const tree = (universeUuid: string, submit: boolean) => (
      <QueryClientProvider client={client}>
        <Harness universeUuid={universeUuid} submit={submit} onLevelApplied={onLevelApplied} />
      </QueryClientProvider>
    );

    const { rerender } = render(tree('universe-a', true));
    await waitFor(() => expect(toast.inProgress).toHaveBeenCalled());
    rerender(tree('universe-b', false));

    resolveTask('Success');
    await waitFor(() => expect(onLevelApplied).toHaveBeenCalledWith('universe-a'));
    expect(onLevelApplied).toHaveBeenCalledTimes(1);
  });
});
