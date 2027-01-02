import { PaRegistrationMode } from '@app/redesign/features/PerfAdvisor/api';

/** Why a Perf Advisor view has no data to show, which picks its empty state. */
export const PerfAdvisorEmptyReason = {
  // Not collecting what the view needs; the empty state offers to enable it.
  ENABLE: 'enable',
  // As ENABLE, but a paused universe cannot be registered until it is resumed.
  PAUSED: 'paused',
  // Connected mode sends the data to another destination.
  CONNECTED: 'connected',
  // YBA has no Perf Advisor collector to register with.
  NO_COLLECTOR: 'noCollector',
  // The collector list or the registration status failed to load, so the state is unknown.
  STATUS_ERROR: 'statusError'
} as const;
export type PerfAdvisorEmptyReason =
  (typeof PerfAdvisorEmptyReason)[keyof typeof PerfAdvisorEmptyReason];

export interface PerfAdvisorEmptyReasons {
  databases?: PerfAdvisorEmptyReason;
  clusterLoad?: PerfAdvisorEmptyReason;
  // Where Connected mode sends the data, when the status names it.
  destination?: string;
}

interface LoadState {
  loaded: boolean;
  error: boolean;
}

export interface PerfAdvisorEmptyReasonParams {
  // The universe could show Perf Advisor views at all (feature shown, embedded Perf Advisor UI on).
  viewsEnabled: boolean;
  collectors: LoadState & { count: number };
  status: LoadState & {
    httpStatus?: number;
    data?: {
      success?: boolean;
      mode?: PaRegistrationMode;
      paEndpointName?: string | null;
      aeonIntegrationName?: string | null;
    } | null;
  };
  universePaused: boolean;
}

const HTTP_NOT_FOUND = 404;

/**
 * Says which Perf Advisor views get an empty state, and why. A view left undefined shows its data
 * or is not listed. Returns nothing while the collector list or the status is loading, so the
 * caller keeps what it showed last rather than offering Enable on a universe it can't see yet.
 */
export const getPerfAdvisorEmptyReasons = ({
  viewsEnabled,
  collectors,
  status,
  universePaused
}: PerfAdvisorEmptyReasonParams): PerfAdvisorEmptyReasons => {
  if (!viewsEnabled || !collectors.loaded) {
    return {};
  }
  const both = (reason: PerfAdvisorEmptyReason) => ({ databases: reason, clusterLoad: reason });
  if (collectors.error) {
    return both(PerfAdvisorEmptyReason.STATUS_ERROR);
  }
  if (collectors.count === 0) {
    return both(PerfAdvisorEmptyReason.NO_COLLECTOR);
  }
  if (!status.loaded) {
    return {};
  }
  const enable = universePaused ? PerfAdvisorEmptyReason.PAUSED : PerfAdvisorEmptyReason.ENABLE;
  // The status API answers 404 for a universe that was never registered.
  if (status.error) {
    return both(
      status.httpStatus === HTTP_NOT_FOUND ? enable : PerfAdvisorEmptyReason.STATUS_ERROR
    );
  }
  const data = status.data ?? {};
  if (!data.mode) {
    return both(PerfAdvisorEmptyReason.STATUS_ERROR);
  }
  if (data.mode === PaRegistrationMode.ONLINE) {
    return {
      ...both(PerfAdvisorEmptyReason.CONNECTED),
      destination: data.aeonIntegrationName ?? data.paEndpointName ?? undefined
    };
  }
  return {
    // OFF reports success=false: registered for metrics, but not collecting.
    databases: data.success ? undefined : enable,
    // Cluster Load reads Prometheus, which only advanced mode writes.
    clusterLoad: data.mode === PaRegistrationMode.ADVANCED ? undefined : enable
  };
};
