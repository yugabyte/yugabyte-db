import { describe, expect, it } from 'vitest';
import { PaRegistrationMode } from '@app/redesign/features/PerfAdvisor/api';
import {
  getPerfAdvisorEmptyReasons,
  PerfAdvisorEmptyReason,
  PerfAdvisorEmptyReasonParams
} from './perfAdvisorEmptyReason';

const loaded = { loaded: true, error: false };

const params = (
  overrides: Partial<PerfAdvisorEmptyReasonParams> = {}
): PerfAdvisorEmptyReasonParams => ({
  viewsEnabled: true,
  collectors: { ...loaded, count: 1 },
  status: { ...loaded, httpStatus: 200, data: { success: true, mode: PaRegistrationMode.BASIC } },
  universePaused: false,
  ...overrides
});

const withStatus = (data: PerfAdvisorEmptyReasonParams['status']['data']) =>
  params({ status: { ...loaded, httpStatus: 200, data } });

describe('getPerfAdvisorEmptyReasons', () => {
  it('shows data in both views for an Advanced universe', () => {
    expect(
      getPerfAdvisorEmptyReasons(withStatus({ success: true, mode: PaRegistrationMode.ADVANCED }))
    ).toEqual({ databases: undefined, clusterLoad: undefined });
  });

  it('offers Advanced Observability on Cluster Load for a Basic universe', () => {
    expect(getPerfAdvisorEmptyReasons(params())).toEqual({
      databases: undefined,
      clusterLoad: PerfAdvisorEmptyReason.ENABLE
    });
  });

  it('offers to enable both views for an Off universe', () => {
    expect(
      getPerfAdvisorEmptyReasons(withStatus({ success: false, mode: PaRegistrationMode.OFF }))
    ).toEqual({
      databases: PerfAdvisorEmptyReason.ENABLE,
      clusterLoad: PerfAdvisorEmptyReason.ENABLE
    });
  });

  it('offers to enable both views for a universe that was never registered', () => {
    expect(
      getPerfAdvisorEmptyReasons(
        params({ status: { loaded: true, error: true, httpStatus: 404, data: null } })
      )
    ).toEqual({
      databases: PerfAdvisorEmptyReason.ENABLE,
      clusterLoad: PerfAdvisorEmptyReason.ENABLE
    });
  });

  it('names the destination of a Connected universe', () => {
    expect(
      getPerfAdvisorEmptyReasons(
        withStatus({
          success: true,
          mode: PaRegistrationMode.ONLINE,
          aeonIntegrationName: 'dest-1'
        })
      )
    ).toEqual({
      databases: PerfAdvisorEmptyReason.CONNECTED,
      clusterLoad: PerfAdvisorEmptyReason.CONNECTED,
      destination: 'dest-1'
    });
  });

  it('asks to resume a paused universe before enabling', () => {
    expect(
      getPerfAdvisorEmptyReasons(
        params({
          universePaused: true,
          status: { loaded: true, error: true, httpStatus: 404, data: null }
        })
      )
    ).toEqual({
      databases: PerfAdvisorEmptyReason.PAUSED,
      clusterLoad: PerfAdvisorEmptyReason.PAUSED
    });
  });

  it('says Perf Advisor is not set up when YBA has no collector', () => {
    expect(getPerfAdvisorEmptyReasons(params({ collectors: { ...loaded, count: 0 } }))).toEqual({
      databases: PerfAdvisorEmptyReason.NO_COLLECTOR,
      clusterLoad: PerfAdvisorEmptyReason.NO_COLLECTOR
    });
  });

  it.each([500, undefined])('never offers Enable when the status fails with %s', (httpStatus) => {
    expect(
      getPerfAdvisorEmptyReasons(
        params({ status: { loaded: true, error: true, httpStatus, data: null } })
      )
    ).toEqual({
      databases: PerfAdvisorEmptyReason.STATUS_ERROR,
      clusterLoad: PerfAdvisorEmptyReason.STATUS_ERROR
    });
  });

  it('reports a status error when the collector list fails to load', () => {
    expect(
      getPerfAdvisorEmptyReasons(params({ collectors: { loaded: true, error: true, count: 0 } }))
    ).toEqual({
      databases: PerfAdvisorEmptyReason.STATUS_ERROR,
      clusterLoad: PerfAdvisorEmptyReason.STATUS_ERROR
    });
  });

  it('decides nothing while the status loads', () => {
    expect(
      getPerfAdvisorEmptyReasons(params({ status: { loaded: false, error: false, data: {} } }))
    ).toEqual({});
  });

  it('decides nothing when the universe cannot show Perf Advisor views', () => {
    expect(getPerfAdvisorEmptyReasons(params({ viewsEnabled: false }))).toEqual({});
  });
});
