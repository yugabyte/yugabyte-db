import { useCallback, useEffect, useRef, useState } from 'react';
import { useQueryClient } from 'react-query';
import { getGetUniverseQueryKey } from '@app/v2/api/universe/universe';

export const PROVIDER_POLL_INTERVAL_MS = 5000;
export const PROVIDER_POLL_TIMEOUT_MS = 3 * 60 * 1000;

interface PendingChange {
  providerUuids: string[];
  /** true: wait until every provider appears; false: until they are all gone. */
  present: boolean;
}

/**
 * useEditUniverseTaskHandler invalidates the universe before the edit task runs, and the
 * only refetch on task completion lives behind the new task-details UI flag. So after an
 * add or remove, poll the universe until provider_specs reflects the change.
 */
export const useWaitForProviderChange = (
  universeUUID: string | undefined,
  currentProviderUuids: string[]
) => {
  const queryClient = useQueryClient();
  const [pending, setPending] = useState<PendingChange | null>(null);
  const onDoneRef = useRef<(() => void) | undefined>();
  const onTimeoutRef = useRef<(() => void) | undefined>();

  /** onTimeout runs if the change hasn't shown up after PROVIDER_POLL_TIMEOUT_MS. */
  const waitFor = useCallback(
    (
      providerUuids: string | string[],
      present: boolean,
      onDone?: () => void,
      onTimeout?: () => void
    ) => {
      onDoneRef.current = onDone;
      onTimeoutRef.current = onTimeout;
      setPending({ providerUuids: ([] as string[]).concat(providerUuids), present });
    },
    []
  );

  const isApplied =
    !!pending &&
    pending.providerUuids.every((uuid) => currentProviderUuids.includes(uuid) === pending.present);

  useEffect(() => {
    if (!isApplied) return;
    setPending(null);
    onDoneRef.current?.();
    onDoneRef.current = undefined;
    onTimeoutRef.current = undefined;
  }, [isApplied]);

  useEffect(() => {
    if (!pending || !universeUUID) return undefined;
    const interval = setInterval(() => {
      void queryClient.refetchQueries(getGetUniverseQueryKey(universeUUID));
    }, PROVIDER_POLL_INTERVAL_MS);
    const timeout = setTimeout(() => {
      setPending(null);
      onDoneRef.current = undefined;
      onTimeoutRef.current?.();
      onTimeoutRef.current = undefined;
    }, PROVIDER_POLL_TIMEOUT_MS);
    return () => {
      clearInterval(interval);
      clearTimeout(timeout);
    };
  }, [pending, universeUUID, queryClient]);

  return { waitFor, isWaiting: !!pending };
};
