import { useQuery } from 'react-query';
import moment from 'moment';
import i18n from 'i18next';

import { getAlertConfigurations } from '../../actions/universe';
import { fetchReplicationLag } from '../../actions/xClusterReplication';
import { formatLagMetric } from '../../utils/Formatters';
import {
  MetricName,
  MetricTraceName,
  XClusterConfigAction,
  XClusterConfigStatus,
  BROKEN_XCLUSTER_CONFIG_STATUSES,
  XClusterConfigType,
  XClusterTableEligibility,
  XClusterTableStatus,
  TRANSACTIONAL_ATOMICITY_YB_SOFTWARE_VERSION_THRESHOLD,
  XCLUSTER_UNDEFINED_LAG_NUMERIC_REPRESENTATION,
  I18N_KEY_PREFIX_XCLUSTER_TABLE_STATUS,
  UNCONFIGURED_XCLUSTER_TABLE_STATUSES,
  DROPPED_XCLUSTER_TABLE_STATUSES,
  BootstrapCategory,
  XClusterSchemaChangeMode,
  DB_SCOPED_XCLUSTER_VERSION_THRESHOLD_STABLE,
  DB_SCOPED_XCLUSTER_VERSION_THRESHOLD_PREVIEW,
  POTENTIAL_IN_CONFIG_SET_UP_BOOTSTRAP_REQUIRED_TABLES_STATUSES,
  AUTOMATIC_DDL_REPLICATION_VERSION_THRESHOLD_PREVIEW,
  AUTOMATIC_DDL_REPLICATION_VERSION_THRESHOLD_STABLE,
  MATVIEW_XCLUSTER_VERSION_THRESHOLD_PREVIEW,
  MATVIEW_XCLUSTER_VERSION_THRESHOLD_STABLE
} from './constants';
import {
  alertConfigQueryKey,
  api,
  metricQueryKey,
  universeQueryKey
} from '../../redesign/helpers/api';
import { getUniverseStatus } from '../universes/helpers/universeHelpers';
import {
  RuntimeConfigKey,
  SortOrder,
  UnavailableUniverseStates
} from '../../redesign/helpers/constants';
import { assertUnreachableCase } from '../../utils/errorHandlingUtils';
import {
  compareYBSoftwareVersions,
  compareYBSoftwareVersionsWithReleaseTrack,
  getPrimaryCluster
} from '../../utils/universeUtilsTyped';
import { getTableUuid } from '../../utils/tableUtils';

import {
  Metrics,
  MetricTimeRange,
  StandardMetricTimeRangeOption,
  XClusterReplicationTable,
  MainTableReplicationCandidate,
  IndexTableReplicationCandidate,
  XClusterTableType,
  XClusterTable,
  CategorizedNeedBootstrapPerTableResponse
} from './XClusterTypes';
import {
  XClusterConfig,
  XClusterConfigNeedBootstrapPerTableResponse,
  XClusterNeedBootstrapReason,
  XClusterReplicationStatusError,
  XClusterTableDetails
} from './dtos';
import { REPLICATION_STATUS_ERROR_KEY } from './XClusterTableStatusLabel';
import { MetricTrace, TableType, Universe, UniverseNamespace } from '../../redesign/helpers/dtos';
import {
  AlertTemplate,
  AlertThresholdCondition,
  IAlertConfiguration as AlertConfiguration
} from '../../redesign/features/alerts/TemplateComposer/ICustomVariables';
import { DrConfigState } from './disasterRecovery/dtos';
import { RunTimeConfigEntry } from '../../redesign/features/universe/universe-form/utils/dto';

import './ReplicationUtils.scss';

// TODO: Rename, refactor and pull into separate file
export const MaxAcceptableLag = ({
  currentUniverseUUID
}: {
  currentUniverseUUID: string | undefined;
}) => {
  const alertConfigFilter = {
    template: AlertTemplate.REPLICATION_LAG,
    targetUuid: currentUniverseUUID
  };
  const replicationLagAlertConfigQuery = useQuery(alertConfigQueryKey.list(alertConfigFilter), () =>
    getAlertConfigurations(alertConfigFilter)
  );

  if (replicationLagAlertConfigQuery.isLoading || replicationLagAlertConfigQuery.isIdle) {
    return <i className="fa fa-spinner fa-spin yb-spinner"></i>;
  }
  if (replicationLagAlertConfigQuery.isError || replicationLagAlertConfigQuery.data.length === 0) {
    return <span>-</span>;
  }

  const maxAcceptableLag = getStrictestReplicationLagAlertThreshold(
    replicationLagAlertConfigQuery.data
  );
  return <span>{maxAcceptableLag ? formatLagMetric(maxAcceptableLag) : '-'}</span>;
};

// TODO: Rename, refactor and pull into separate file
export const CurrentReplicationLag = ({
  xClusterConfigUuid,
  xClusterConfigStatus,
  sourceUniverseUuid
}: {
  xClusterConfigUuid: string;
  xClusterConfigStatus: XClusterConfigStatus;
  sourceUniverseUuid: string | undefined;
}) => {
  const sourceUniverseQuery = useQuery(universeQueryKey.detail(sourceUniverseUuid), () =>
    api.fetchUniverse(sourceUniverseUuid)
  );

  const replicationLagMetricRequestParams = {
    nodePrefix: sourceUniverseQuery.data?.universeDetails.nodePrefix,
    xClusterConfigUuid
  };
  const universeLagQuery = useQuery(
    metricQueryKey.live(replicationLagMetricRequestParams, '1', 'hour'),
    () => fetchReplicationLag(replicationLagMetricRequestParams),
    {
      enabled: !!sourceUniverseQuery.data
    }
  );

  const alertConfigFilter = {
    template: AlertTemplate.REPLICATION_LAG,
    targetUuid: sourceUniverseUuid
  };
  const replicationLagAlertConfigQuery = useQuery(alertConfigQueryKey.list(alertConfigFilter), () =>
    getAlertConfigurations(alertConfigFilter)
  );

  if (
    sourceUniverseQuery.isLoading ||
    sourceUniverseQuery.isIdle ||
    universeLagQuery.isLoading ||
    universeLagQuery.isIdle ||
    replicationLagAlertConfigQuery.isLoading ||
    replicationLagAlertConfigQuery.isIdle
  ) {
    return <i className="fa fa-spinner fa-spin yb-spinner" />;
  }

  if (
    BROKEN_XCLUSTER_CONFIG_STATUSES.includes(xClusterConfigStatus) ||
    sourceUniverseQuery.isError ||
    universeLagQuery.isError ||
    replicationLagAlertConfigQuery.isError
  ) {
    return <span>-</span>;
  }

  const maxAcceptableLag = getStrictestReplicationLagAlertThreshold(
    replicationLagAlertConfigQuery.data
  );
  const maxNodeLag = getLatestMaxNodeLag(universeLagQuery.data);
  const formattedLag = formatLagMetric(maxNodeLag);
  const isReplicationUnhealthy =
    maxNodeLag === undefined || (maxAcceptableLag && maxNodeLag > maxAcceptableLag);

  if (maxNodeLag === undefined) {
    return <span className="replication-lag-value warning">{formattedLag}</span>;
  }

  return (
    <span
      className={`replication-lag-value ${
        isReplicationUnhealthy ? 'above-threshold' : 'below-threshold'
      }`}
    >
      {isReplicationUnhealthy && <i className="fa fa-exclamation-triangle" aria-hidden="true" />}
      {formattedLag}
    </span>
  );
};

// TODO: Rename, refactor and pull into separate file
export const CurrentTableReplicationLag = ({
  tableId,
  streamId,
  queryEnabled,
  nodePrefix,
  sourceUniverseUUID,
  xClusterConfigStatus
}: {
  tableId: string;
  streamId: string;
  queryEnabled: boolean;
  nodePrefix: string | undefined;
  sourceUniverseUUID: string | undefined;
  xClusterConfigStatus: XClusterConfigStatus;
}) => {
  const replicationLagMetricRequestParams = {
    nodePrefix,
    streamId,
    tableId
  };
  const tableLagQuery = useQuery(
    metricQueryKey.live(replicationLagMetricRequestParams, '1', 'hour'),
    () => fetchReplicationLag(replicationLagMetricRequestParams),
    {
      enabled: queryEnabled
    }
  );

  const alertConfigFilter = {
    template: AlertTemplate.REPLICATION_LAG,
    targetUuid: sourceUniverseUUID
  };
  const replicationLagAlertConfigQuery = useQuery(
    alertConfigQueryKey.list(alertConfigFilter),
    () => getAlertConfigurations(alertConfigFilter),
    {
      enabled: queryEnabled
    }
  );

  if (
    tableLagQuery.isLoading ||
    tableLagQuery.isIdle ||
    replicationLagAlertConfigQuery.isLoading ||
    replicationLagAlertConfigQuery.isIdle
  ) {
    return <i className="fa fa-spinner fa-spin yb-spinner" />;
  }

  if (
    BROKEN_XCLUSTER_CONFIG_STATUSES.includes(xClusterConfigStatus) ||
    tableLagQuery.isError ||
    replicationLagAlertConfigQuery.isError
  ) {
    return <span>-</span>;
  }

  const maxAcceptableLag = getStrictestReplicationLagAlertThreshold(
    replicationLagAlertConfigQuery.data
  );
  const maxNodeLag = getLatestMaxNodeLag(tableLagQuery.data);
  const formattedLag = formatLagMetric(maxNodeLag);
  const isReplicationUnhealthy =
    maxNodeLag === undefined || (maxAcceptableLag && maxNodeLag > maxAcceptableLag);

  if (maxNodeLag === undefined) {
    return <span className="replication-lag-value warning">{formattedLag}</span>;
  }

  return (
    <span
      className={`replication-lag-value ${
        isReplicationUnhealthy ? 'above-threshold' : 'below-threshold'
      }`}
    >
      {isReplicationUnhealthy && <i className="fa fa-exclamation-triangle" aria-hidden="true" />}
      {formattedLag}
    </span>
  );
};

export const getLatestMaxNodeLag = (metric: Metrics<'tserver_async_replication_lag_micros'>) => {
  const lagMetric = metric.tserver_async_replication_lag_micros;
  const traceAlias =
    lagMetric.layout.yaxis.alias[
      MetricTraceName[MetricName.TSERVER_ASYNC_REPLICATION_LAG].COMMITTED_LAG
    ];
  const traces = lagMetric.data.filter((trace) => trace.name === traceAlias);
  const latestLags = traces.reduce((latestLags: number[], trace) => {
    const latestLag = parseFloatIfDefined(trace.y[trace.y.length - 1]);
    if (latestLag !== undefined) {
      latestLags.push(latestLag);
    }
    return latestLags;
  }, []);
  return latestLags.length ? Math.max(...latestLags) : undefined;
};

export const getMaxNodeLagMetric = (
  metric: Metrics<'tserver_async_replication_lag_micros'>
): MetricTrace | undefined => {
  const lagMetric = metric.tserver_async_replication_lag_micros;
  const traceAlias =
    lagMetric.layout.yaxis.alias[
      MetricTraceName[MetricName.TSERVER_ASYNC_REPLICATION_LAG].COMMITTED_LAG
    ];
  const traces = lagMetric.data.filter((trace) => trace.name === traceAlias);
  if (!traces.length) {
    return undefined;
  }

  // Take the maximum y at every x across all nodes.
  const maxY = new Array<number>(traces[0].y.length).fill(0);
  traces.forEach((trace) => {
    trace.y.forEach((y: string | number, idx: number) => {
      maxY[idx] = Math.max(maxY[idx], parseFloatIfDefined(y) ?? 0);
    });
  });

  return {
    ...traces[0],
    name: `Max ${traceAlias}`,
    y: maxY
  };
};

// Improvement: Consider if we can do this data transform on the server.
export const adaptMetricDataForRecharts = (
  metricTraces: MetricTrace[],
  getUniqueTraceName: (trace: MetricTrace) => string
): { [dataKey: string]: number | null }[] => {
  const combinedDataPoints = new Map<number, { x: number; [dataKey: string]: number | null }>();
  metricTraces.forEach((trace) => {
    const traceName = getUniqueTraceName(trace);
    trace.x.forEach((x, index) => {
      // `null` values will be reflected as a gap in the chart unless we ask
      // Recharts to connect gaps.
      const y = parseFloatIfDefined(trace.y[index]) ?? null;
      const combinedY = combinedDataPoints.get(x);
      if (combinedY !== undefined) {
        combinedY[traceName] = y;
      } else {
        combinedDataPoints.set(x, { x, [traceName]: y });
      }
    });
  });
  return Array.from(combinedDataPoints.values()).sort(
    (dataPointA, dataPointB) => dataPointA.x - dataPointB.x
  );
};

export const getCategorizedNeedBootstrapPerTableResponse = (
  xClusterConfigNeedBootstrapPerTableResponse: XClusterConfigNeedBootstrapPerTableResponse
): CategorizedNeedBootstrapPerTableResponse => {
  const categorizedNeedBootstrapPerTableResponse: CategorizedNeedBootstrapPerTableResponse = {
    bootstrapTableUuids: [],
    noBootstrapRequired: {
      bootstrapCategory: BootstrapCategory.NO_BOOTSTRAP_REQUIRED,
      tableCount: 0,
      tables: {}
    },
    tableHasDataBidirectional: {
      bootstrapCategory: BootstrapCategory.TABLE_HAS_DATA_BIDIRECTIONAL,
      tableCount: 0,
      tables: {}
    },
    targetTableMissingBidirectional: {
      bootstrapCategory: BootstrapCategory.TARGET_TABLE_MISSING_BIDIRECTIONAL,
      tableCount: 0,
      tables: {}
    },
    tableHasData: {
      bootstrapCategory: BootstrapCategory.TABLE_HAS_DATA,
      tableCount: 0,
      tables: {}
    },
    targetTableMissing: {
      bootstrapCategory: BootstrapCategory.TARGET_TABLE_MISSING,
      tableCount: 0,
      tables: {}
    },
    drWithAutomaticDdlMode: {
      bootstrapCategory: BootstrapCategory.DR_WITH_AUTOMATIC_DDL_MODE,
      tableCount: 0,
      tables: {}
    }
  };
  Object.entries(xClusterConfigNeedBootstrapPerTableResponse).forEach(
    ([tableUuid, needBootstrapDetails]) => {
      const { reasons, bootstrapRequired } = needBootstrapDetails;
      const isBidirectionalReplicationParticipant = reasons.includes(
        XClusterNeedBootstrapReason.BIDIRECTIONAL_REPLICATION
      );
      const tableHasData = reasons.includes(XClusterNeedBootstrapReason.TABLE_HAS_DATA);
      const targetTableMissing = reasons.includes(
        XClusterNeedBootstrapReason.TABLE_MISSING_ON_TARGET
      );
      const drWithAutomaticDdlMode = reasons.includes(
        XClusterNeedBootstrapReason.DR_CONFIG_AUTOMATIC_DDL
      );

      if (bootstrapRequired) {
        categorizedNeedBootstrapPerTableResponse.bootstrapTableUuids.push(tableUuid);
      }

      // In the following assignments, we won't be writing over an existing entries because YBA
      // backend returns an entry per tableUuid. i.e. `.tables[tableUuid]` is always undefined.
      if (drWithAutomaticDdlMode) {
        categorizedNeedBootstrapPerTableResponse.drWithAutomaticDdlMode.tables[
          tableUuid
        ] = needBootstrapDetails;
        categorizedNeedBootstrapPerTableResponse.drWithAutomaticDdlMode.tableCount += 1;
      } else if (isBidirectionalReplicationParticipant && tableHasData) {
        categorizedNeedBootstrapPerTableResponse.tableHasDataBidirectional.tables[
          tableUuid
        ] = needBootstrapDetails;
        categorizedNeedBootstrapPerTableResponse.tableHasDataBidirectional.tableCount += 1;
      } else if (isBidirectionalReplicationParticipant && targetTableMissing) {
        categorizedNeedBootstrapPerTableResponse.targetTableMissingBidirectional.tables[
          tableUuid
        ] = needBootstrapDetails;
        categorizedNeedBootstrapPerTableResponse.targetTableMissingBidirectional.tableCount += 1;
      } else if (tableHasData) {
        categorizedNeedBootstrapPerTableResponse.tableHasData.tables[
          tableUuid
        ] = needBootstrapDetails;
        categorizedNeedBootstrapPerTableResponse.tableHasData.tableCount += 1;
      } else if (targetTableMissing) {
        categorizedNeedBootstrapPerTableResponse.targetTableMissing.tables[
          tableUuid
        ] = needBootstrapDetails;
        categorizedNeedBootstrapPerTableResponse.targetTableMissing.tableCount += 1;
      } else {
        categorizedNeedBootstrapPerTableResponse.noBootstrapRequired.tables[
          tableUuid
        ] = needBootstrapDetails;
        categorizedNeedBootstrapPerTableResponse.noBootstrapRequired.tableCount += 1;
      }
    }
  );
  return categorizedNeedBootstrapPerTableResponse;
};

export const getMasterNodeAddress = (nodeDetailsSet: Array<any>) => {
  const master = nodeDetailsSet.find((node: Record<string, any>) => node.isMaster);
  if (master) {
    return master.cloudInfo.private_ip + ':' + master.masterRpcPort;
  }
  return '';
};

export const convertToLocalTime = (time: string, timezone: string | undefined) => {
  return (timezone ? (moment.utc(time) as any).tz(timezone) : moment.utc(time).local()).format(
    'YYYY-MM-DD H:mm:ss'
  );
};

/**
 * Returns an object containing the start and end moment for a given time range option.
 */
export const getMetricTimeRange = (
  metricTimeRangeOption: StandardMetricTimeRangeOption
): MetricTimeRange => ({
  startMoment: moment().subtract(metricTimeRangeOption.value, metricTimeRangeOption.type),
  endMoment: moment()
});

/**
 * Wraps parseFloat and lets undefined and number type values pass through.
 */
export const parseFloatIfDefined = (input: string | number | undefined) => {
  if (typeof input === 'number' || input === undefined) {
    return input;
  }
  return parseFloat(input);
};

export const getEnabledConfigActions = (
  replication: XClusterConfig,
  sourceUniverse: Universe | undefined,
  targetUniverse: Universe | undefined,
  drConfigState?: DrConfigState
): XClusterConfigAction[] => {
  if (drConfigState === DrConfigState.FAILED) {
    // When DR config is in error state, we only allow the DR config delete operation.
    return [];
  }

  if (
    UnavailableUniverseStates.includes(getUniverseStatus(sourceUniverse).state) ||
    UnavailableUniverseStates.includes(getUniverseStatus(targetUniverse).state)
  ) {
    // xCluster 'Delete' action will fail on the backend. But if the user selects the
    // 'force delete' option, then they will be able to remove the config even if a
    // participating universe is unavailable.
    return [XClusterConfigAction.DELETE];
  }

  const getEnabledConfigActionsBasedOnStatus = (
    status: XClusterConfigStatus
  ): XClusterConfigAction[] => {
    switch (status) {
      case XClusterConfigStatus.INITIALIZED:
      case XClusterConfigStatus.UPDATING:
      case XClusterConfigStatus.DRAINED_DATA:
        return [XClusterConfigAction.DELETE, XClusterConfigAction.RESTART];
      case XClusterConfigStatus.RUNNING:
        return [
          replication.paused ? XClusterConfigAction.RESUME : XClusterConfigAction.PAUSE,
          XClusterConfigAction.MANAGE_TABLE,
          XClusterConfigAction.DB_SYNC,
          XClusterConfigAction.DELETE,
          XClusterConfigAction.EDIT,
          XClusterConfigAction.RESTART
        ];
      case XClusterConfigStatus.FAILED:
        return [XClusterConfigAction.DELETE, XClusterConfigAction.RESTART];
      case XClusterConfigStatus.DELETED_UNIVERSE:
      case XClusterConfigStatus.DELETION_FAILED:
        return [XClusterConfigAction.DELETE];
      default:
        return assertUnreachableCase(status);
    }
  };

  return getEnabledConfigActionsBasedOnStatus(replication.status);
};

/**
 * Returns the UUIDs for all xCluster configs associated with the provided universe.
 */
export const getXClusterConfigUuids = (universe: Universe | undefined) => ({
  sourceXClusterConfigUuids: universe?.universeDetails?.xclusterInfo?.sourceXClusterConfigs ?? [],
  targetXClusterConfigUuids: universe?.universeDetails?.xclusterInfo?.targetXClusterConfigs ?? []
});

/*
 * Returns the UUIDs for all xCluster DR configs associated with the provided universe.
 */
export const getDrConfigUuids = (universe: Universe | undefined) => ({
  sourceDrConfigUuids: universe?.drConfigUuidsAsSource ?? [],
  targetDrConfigUuids: universe?.drConfigUuidsAsTarget ?? []
});

/**
 * Returns counts of tables in each problem status group, plus the number of distinct problem tables.
 */
export const getTableCountsOfConcern = (tableDetails: XClusterTableDetails[]) =>
  tableDetails.reduce(
    (
      tableCountsOfConcern: {
        unableToFetchStatus: number;
        failedReplicationSetup: number;
        unknownError: number;
        restartRequired: number;
        autoFlagMismatched: number;
        dbSchemaMismatched: number;
        // Errors outside the groups above, e.g. system error or source unreachable.
        otherError: number;
        // Count of tables which have at least one issue that we are concerned about.
        uniqueTableCount: number;
      },
      xClusterTableDetails
    ) => {
      switch (xClusterTableDetails.status) {
        case XClusterTableStatus.BOOTSTRAPPING:
        case XClusterTableStatus.RUNNING:
        case XClusterTableStatus.UPDATING:
        case XClusterTableStatus.VALIDATED:
        case XClusterTableStatus.WARNING:
        case XClusterTableStatus.TABLE_INFO_MISSING:
        case XClusterTableStatus.DROPPED:
          return tableCountsOfConcern;
        case XClusterTableStatus.DROPPED_FROM_SOURCE:
        case XClusterTableStatus.DROPPED_FROM_TARGET:
        case XClusterTableStatus.EXTRA_TABLE_ON_SOURCE:
        case XClusterTableStatus.EXTRA_TABLE_ON_TARGET:
          tableCountsOfConcern.dbSchemaMismatched += 1;
          tableCountsOfConcern.uniqueTableCount += 1;
          return tableCountsOfConcern;
        case XClusterTableStatus.UNABLE_TO_FETCH:
          tableCountsOfConcern.unableToFetchStatus += 1;
          tableCountsOfConcern.uniqueTableCount += 1;
          return tableCountsOfConcern;
        case XClusterTableStatus.FAILED:
          tableCountsOfConcern.failedReplicationSetup += 1;
          tableCountsOfConcern.uniqueTableCount += 1;
          return tableCountsOfConcern;
        case XClusterTableStatus.ERROR: {
          if (xClusterTableDetails.replicationStatusErrors.length === 0) {
            tableCountsOfConcern.unknownError += 1;
            tableCountsOfConcern.uniqueTableCount += 1;
            return tableCountsOfConcern;
          }

          let isTableOfConcern = false;
          if (
            xClusterTableDetails.replicationStatusErrors.includes(
              XClusterReplicationStatusError.MISSING_OP
            )
          ) {
            tableCountsOfConcern.restartRequired += 1;
            isTableOfConcern = true;
          }

          if (
            xClusterTableDetails.replicationStatusErrors.includes(
              XClusterReplicationStatusError.AUTO_FLAG_CONFIG_MISMATCH
            )
          ) {
            tableCountsOfConcern.autoFlagMismatched += 1;
            isTableOfConcern = true;
          }

          if (
            xClusterTableDetails.replicationStatusErrors.some((replicationStatusError) =>
              ([
                XClusterReplicationStatusError.MISSING_TABLE,
                XClusterReplicationStatusError.SCHEMA_MISMATCH
              ] as XClusterReplicationStatusError[]).includes(replicationStatusError)
            )
          ) {
            tableCountsOfConcern.dbSchemaMismatched += 1;
            isTableOfConcern = true;
          }

          // Uninitialized is excluded because in automatic DDL mode every new source table is
          // briefly uninitialized until the target applies the DDL.
          if (
            xClusterTableDetails.replicationStatusErrors.some(
              (replicationStatusError) =>
                !([
                  XClusterReplicationStatusError.MISSING_OP,
                  XClusterReplicationStatusError.AUTO_FLAG_CONFIG_MISMATCH,
                  XClusterReplicationStatusError.MISSING_TABLE,
                  XClusterReplicationStatusError.SCHEMA_MISMATCH,
                  XClusterReplicationStatusError.ERROR_UNINITIALIZED
                ] as XClusterReplicationStatusError[]).includes(replicationStatusError)
            )
          ) {
            tableCountsOfConcern.otherError += 1;
            isTableOfConcern = true;
          }

          if (isTableOfConcern) {
            tableCountsOfConcern.uniqueTableCount += 1;
          }
          return tableCountsOfConcern;
        }
        default:
          return assertUnreachableCase(xClusterTableDetails.status);
      }
    },
    {
      unableToFetchStatus: 0,
      restartRequired: 0,
      unknownError: 0,
      failedReplicationSetup: 0,
      autoFlagMismatched: 0,
      dbSchemaMismatched: 0,
      otherError: 0,
      uniqueTableCount: 0
    }
  );
export type TableCountsOfConcern = ReturnType<typeof getTableCountsOfConcern>;

export const hasLinkedXClusterConfig = (universes: Universe[]) =>
  universes.some((universe) => {
    const { sourceXClusterConfigUuids, targetXClusterConfigUuids } = getXClusterConfigUuids(
      universe
    );
    return sourceXClusterConfigUuids.length > 0 || targetXClusterConfigUuids.length > 0;
  });

/**
 * Returns the UUIDs for all xCluster configs with the provided source and target universe.
 */
export const getSharedXClusterConfigs = (sourceUniverse: Universe, targetUniverse: Universe) => {
  const sourceXClusterConfigs = sourceUniverse.universeDetails?.xclusterInfo?.sourceXClusterConfigs;
  const targetXClusterConfigs = targetUniverse.universeDetails?.xclusterInfo?.targetXClusterConfigs;

  const targetUniverseConfigUUIDs = new Set(targetXClusterConfigs);
  return sourceXClusterConfigs
    ? sourceXClusterConfigs.filter((configUUID) => targetUniverseConfigUUIDs.has(configUUID))
    : [];
};

/**
 * Adapt UUID to the format required for xCluster work.
 * - UUIDs are generally given in XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX format
 * - UUIDs used in xCluster endpoints often have the '-' stripped away
 */
export const formatUuidForXCluster = (tableUuid: string) => tableUuid.replaceAll('-', '');

/**
 * Adapt UUID from format required for xCluster work to the common format with dashes.
 * - UUIDs are generally given in XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX format
 * - UUIDs used in xCluster endpoints often have the '-' stripped away
 */
export const formatUuidFromXCluster = (tableUuid: string) =>
  tableUuid.replace(
    /^([0-9a-f]{8})([0-9a-f]{4})([0-9a-f]{4})([0-9a-f]{4})([0-9a-f]{12})$/,
    '$1-$2-$3-$4-$5'
  );

export const getStrictestReplicationLagAlertConfig = (
  alertConfigs: AlertConfiguration[] | undefined
): AlertConfiguration | undefined =>
  alertConfigs?.reduce(
    (
      strictestReplicationLagAlertConfig: AlertConfiguration | undefined,
      currentReplicationLagAlertConfig
    ) => {
      const isUpperLimitThreshold =
        currentReplicationLagAlertConfig.thresholds.SEVERE?.condition ===
        AlertThresholdCondition.GREATER_THAN;
      const isReplicationLagAlert =
        currentReplicationLagAlertConfig.template === AlertTemplate.REPLICATION_LAG;
      const strictestThreshold = strictestReplicationLagAlertConfig?.thresholds.SEVERE?.threshold;
      const currentThreshold = currentReplicationLagAlertConfig.thresholds.SEVERE?.threshold;

      return strictestThreshold &&
        (!currentThreshold ||
          !isUpperLimitThreshold ||
          !isReplicationLagAlert ||
          strictestThreshold <= currentThreshold)
        ? strictestReplicationLagAlertConfig
        : isUpperLimitThreshold && isReplicationLagAlert
        ? currentReplicationLagAlertConfig
        : undefined;
    },
    undefined
  );

/**
 * Returns undefined when `alertConfigs` is undefined or empty array.
 */
export const getStrictestReplicationLagAlertThreshold = (
  alertConfigs: AlertConfiguration[] | undefined
): number | undefined =>
  getStrictestReplicationLagAlertConfig(alertConfigs)?.thresholds?.SEVERE?.threshold;

export const tableSort = <RowType,>(
  a: RowType,
  b: RowType,
  sortField: keyof RowType,
  sortOrder: SortOrder,
  tieBreakerField: keyof RowType
) => {
  let ord = 0;

  ord = a[sortField] < b[sortField] ? -1 : 1;
  // Break ties with the provided tiebreaker field in ascending order.
  if (a[sortField] === b[sortField]) {
    return a[tieBreakerField] < b[tieBreakerField] ? -1 : 1;
  }

  return sortOrder === SortOrder.ASCENDING ? ord : ord * -1;
};

/**
 * Return the table type (YSQL or YCQL) of an xCluster config.
 */
export const getXClusterConfigTableType = (
  xClusterConfig: XClusterConfig
): XClusterTableType | null => {
  // We allow undefined sourceUniverseTables because we are still able to return a value as long as
  // the xCluster config has updated its internal table type field.

  switch (xClusterConfig.tableType) {
    case 'YSQL':
      return TableType.PGSQL_TABLE_TYPE;
    case 'YCQL':
      return TableType.YQL_TABLE_TYPE;
    case 'UNKNOWN':
      return (
        (xClusterConfig.tableDetails?.find((tableDetail) => tableDetail.sourceTableInfo?.tableType)
          ?.sourceTableInfo?.tableType as XClusterTableType) ?? null
      );
  }
};

/**
 * Returns whether the provided table can be added/removed from the xCluster config.
 */
export const isTableToggleable = (
  table: MainTableReplicationCandidate | IndexTableReplicationCandidate,
  xClusterConfigAction: XClusterConfigAction
) =>
  table.eligibilityDetails.status === XClusterTableEligibility.ELIGIBLE_UNUSED ||
  (xClusterConfigAction === XClusterConfigAction.MANAGE_TABLE &&
    table.eligibilityDetails.status === XClusterTableEligibility.ELIGIBLE_IN_CURRENT_CONFIG);

export const shouldAutoIncludeIndexTables = (xClusterConfig: XClusterConfig | undefined) =>
  xClusterConfig ? getIsTransactionalAtomicityEnabled(xClusterConfig.type) : true;

/**
 * If targetUniverse is undefined, then we just consider whether the source universe supports
 * txn atomicity. If both source and target universes are defined, then we will consider both.
 */
export const getIsTransactionalAtomicitySupported = (
  sourceUniverse: Universe,
  targetUniverse?: Universe
) => {
  const sourceYbSoftwareVersion = getPrimaryCluster(sourceUniverse.universeDetails.clusters)
    ?.userIntent.ybSoftwareVersion;
  const targetYbSoftwareVersion = targetUniverse
    ? getPrimaryCluster(targetUniverse.universeDetails.clusters)?.userIntent.ybSoftwareVersion
    : '';

  return (
    !!sourceYbSoftwareVersion &&
    compareYBSoftwareVersions({
      versionA: TRANSACTIONAL_ATOMICITY_YB_SOFTWARE_VERSION_THRESHOLD,
      versionB: sourceYbSoftwareVersion,
      options: {
        suppressFormatError: true
      }
    }) < 0 &&
    (!targetUniverse ||
      (targetUniverse &&
        !!targetYbSoftwareVersion &&
        compareYBSoftwareVersions({
          versionA: TRANSACTIONAL_ATOMICITY_YB_SOFTWARE_VERSION_THRESHOLD,
          versionB: targetYbSoftwareVersion,
          options: {
            suppressFormatError: true
          }
        }) < 0))
  );
};

export const getIsTransactionalAtomicityEnabled = (xClusterConfigType: XClusterConfigType) =>
  xClusterConfigType === XClusterConfigType.TXN ||
  xClusterConfigType === XClusterConfigType.DB_SCOPED;

/**
 * Returns a string identifier for a given namespace using fields provided from the
 * `GET /customers/{customerUuid}/universes/{universeUuid}/namespaces` endpoint.
 */
export const getNamespaceIdentifier = (namespaceName: string, tableType: string) =>
  `${namespaceName}-${tableType}`;

/**
 * Returns a map keyed by `<namespaceName>-<namespaceTableType>`.
 */
export const getNamespaceIdentifierToNamespaceUuidMap = (
  namespaces: UniverseNamespace[]
): { [namespaceName: string]: string } =>
  // It is important to add tableType to the key because it is possible
  // to have a YSQL namespace and a YCQL namespace with the same name.
  Object.fromEntries(
    namespaces.map((namespace) => [
      getNamespaceIdentifier(namespace.name, namespace.tableType),
      namespace.namespaceUUID
    ])
  );

/**
 * Get the set of table UUIDs for which we will not check for bootstrap required.
 *
 * These are tables which are already in the replication config with one exception:
 * - Tables dropped on the target.
 * These tables may need to be bootstrapped if selected when submitting the edit table request.
 */
export const getNoSetupBootstrapRequiredTableUuids = (tableDetails: XClusterTableDetails[]) =>
  tableDetails.reduce((inConfigTableUuids: string[], tableDetails) => {
    if (
      !UNCONFIGURED_XCLUSTER_TABLE_STATUSES.includes(tableDetails.status) &&
      !POTENTIAL_IN_CONFIG_SET_UP_BOOTSTRAP_REQUIRED_TABLES_STATUSES.includes(
        tableDetails.status
      ) &&
      tableDetails.sourceTableInfo
    ) {
      inConfigTableUuids.push(getTableUuid(tableDetails.sourceTableInfo));
    }
    return inConfigTableUuids;
  }, []);

/**
 * Filters out the extra table details and returns the table UUIDs for only tables in
 * the replication config.
 */
export const getInConfigTableUuid = (tableDetails: XClusterTableDetails[]) =>
  tableDetails.reduce((inConfigTableUuids: string[], tableDetails) => {
    if (
      !UNCONFIGURED_XCLUSTER_TABLE_STATUSES.includes(tableDetails.status) &&
      tableDetails.sourceTableInfo
    ) {
      inConfigTableUuids.push(getTableUuid(tableDetails.sourceTableInfo));
    }
    return inConfigTableUuids;
  }, []);

export const getSchemaChangeMode = (xClusterConfig: XClusterConfig) => {
  switch (xClusterConfig.type) {
    case XClusterConfigType.BASIC:
    case XClusterConfigType.TXN:
      return XClusterSchemaChangeMode.TABLE_LEVEL;
    case XClusterConfigType.DB_SCOPED:
      return xClusterConfig.automaticDdlMode
        ? XClusterSchemaChangeMode.AUTOMATIC_DDL_REPLICATION
        : XClusterSchemaChangeMode.DB_SCOPED;
  }
};

export const checkIsDbScopedXClusterSupported = (ybSoftwareVersion: string) =>
  compareYBSoftwareVersionsWithReleaseTrack({
    version: ybSoftwareVersion,
    stableVersion: DB_SCOPED_XCLUSTER_VERSION_THRESHOLD_STABLE,
    previewVersion: DB_SCOPED_XCLUSTER_VERSION_THRESHOLD_PREVIEW,
    options: { suppressFormatError: true }
  }) > 0;

export const checkIsAutomaticDdlReplicationSupported = (ybSoftwareVersion: string) =>
  compareYBSoftwareVersionsWithReleaseTrack({
    version: ybSoftwareVersion,
    stableVersion: AUTOMATIC_DDL_REPLICATION_VERSION_THRESHOLD_STABLE,
    previewVersion: AUTOMATIC_DDL_REPLICATION_VERSION_THRESHOLD_PREVIEW,
    options: { suppressFormatError: true }
  }) > 0;

/**
 * Whether a universe runs a YBDB version that can replicate materialized views through xCluster.
 *
 * The comparison is inclusive of the threshold to match the backend
 * (`XClusterUtil.supportsMatviewXCluster` uses `>= 0`).
 */
export const checkIsMatviewReplicationSupported = (ybSoftwareVersion: string) =>
  compareYBSoftwareVersionsWithReleaseTrack({
    version: ybSoftwareVersion,
    stableVersion: MATVIEW_XCLUSTER_VERSION_THRESHOLD_STABLE,
    previewVersion: MATVIEW_XCLUSTER_VERSION_THRESHOLD_PREVIEW,
    options: { suppressFormatError: true }
  }) >= 0;

/**
 * Whether materialized views can be part of a replication config, mirroring
 * `XClusterUtil.isMatviewReplicationSupported`: only configs in automatic DDL mode replicate
 * materialized views, and only when both universes run a YBDB version that supports it.
 *
 * Returns false while either universe's software version is still unknown.
 */
export const getIsMatviewReplicationSupported = (
  isAutomaticDdlMode: boolean,
  sourceUniverse: Universe | undefined,
  targetUniverse: Universe | undefined
): boolean => {
  if (!isAutomaticDdlMode || !sourceUniverse || !targetUniverse) {
    return false;
  }
  const sourceYbSoftwareVersion = getPrimaryCluster(sourceUniverse.universeDetails.clusters)
    ?.userIntent.ybSoftwareVersion;
  const targetYbSoftwareVersion = getPrimaryCluster(targetUniverse.universeDetails.clusters)
    ?.userIntent.ybSoftwareVersion;
  return (
    !!sourceYbSoftwareVersion &&
    checkIsMatviewReplicationSupported(sourceYbSoftwareVersion) &&
    !!targetYbSoftwareVersion &&
    checkIsMatviewReplicationSupported(targetYbSoftwareVersion)
  );
};

/**
 * Whether a new DR config between the given universes will be created in automatic DDL mode,
 * mirroring the backend's decision in `DrConfigHelper#createDrConfigTask`: the runtime config of
 * the DR primary enables both db scoped replication and automatic DDL mode, and both universes run
 * a YBDB version that supports automatic DDL replication.
 *
 * Returns false while either universe is still unknown.
 */
export const getIsAutomaticDdlModeForNewDrConfig = (
  sourceRuntimeConfigEntries: RunTimeConfigEntry[],
  sourceUniverse: Universe | undefined,
  targetUniverse: Universe | undefined
): boolean => {
  if (!sourceUniverse || !targetUniverse) {
    return false;
  }
  // Runtime config values are strings.
  const isEnabled = (runtimeConfigKey: string) =>
    sourceRuntimeConfigEntries.find((config) => config.key === runtimeConfigKey)?.value === 'true';
  const getYbSoftwareVersion = (universe: Universe) =>
    getPrimaryCluster(universe.universeDetails.clusters)?.userIntent.ybSoftwareVersion ?? '';
  return (
    isEnabled(RuntimeConfigKey.XCLUSTER_DB_SCOPED_CREATION_FEATURE_FLAG) &&
    isEnabled(RuntimeConfigKey.XCLUSTER_DB_SCOPED_AUTOMATIC_DDL_CREATION_FEATURE_FLAG) &&
    checkIsAutomaticDdlReplicationSupported(getYbSoftwareVersion(sourceUniverse)) &&
    checkIsAutomaticDdlReplicationSupported(getYbSoftwareVersion(targetUniverse))
  );
};

export const getLatestSchemaChangeModeSupported = (
  sourceUniverseVersion: string,
  targetUniverseVersion: string
): XClusterSchemaChangeMode => {
  if (
    checkIsAutomaticDdlReplicationSupported(sourceUniverseVersion) &&
    checkIsAutomaticDdlReplicationSupported(targetUniverseVersion)
  ) {
    return XClusterSchemaChangeMode.AUTOMATIC_DDL_REPLICATION;
  }
  if (
    checkIsDbScopedXClusterSupported(sourceUniverseVersion) &&
    checkIsDbScopedXClusterSupported(targetUniverseVersion)
  ) {
    return XClusterSchemaChangeMode.DB_SCOPED;
  }
  return XClusterSchemaChangeMode.TABLE_LEVEL;
};

const updateTableStatusWithReplicationLag = (
  tableStatus: XClusterTableStatus,
  maxAcceptableLag: number | undefined,
  replicationLag: number | undefined
) =>
  tableStatus === XClusterTableStatus.RUNNING &&
  maxAcceptableLag &&
  replicationLag &&
  replicationLag > maxAcceptableLag
    ? XClusterTableStatus.WARNING
    : tableStatus;

/**
 * Returns translated status labels for search and sorting.
 * For error tables with replication errors, returns all translated error labels.
 */
const getReplicationStatusErrorLabel = (error: string): string => {
  const errorKey = REPLICATION_STATUS_ERROR_KEY[error];
  return errorKey
    ? i18n.t(`${I18N_KEY_PREFIX_XCLUSTER_TABLE_STATUS}.replicationStatusError.${errorKey}.label`)
    : error;
};

export const getTableStatusSearchValues = (
  tableStatus: XClusterTableStatus,
  replicationStatusErrors: XClusterReplicationStatusError[]
): string[] => {
  if (tableStatus === XClusterTableStatus.ERROR) {
    return replicationStatusErrors.length > 0
      ? replicationStatusErrors.map(getReplicationStatusErrorLabel)
      : [i18n.t(`${I18N_KEY_PREFIX_XCLUSTER_TABLE_STATUS}.${tableStatus}.label`)];
  }
  return [i18n.t(`${I18N_KEY_PREFIX_XCLUSTER_TABLE_STATUS}.${tableStatus}.label`)];
};

/**
 * Returns the primary status label used for column sort.
 * This is the first searchable status value (e.g. the first error pill label).
 */
export const getTableStatusSortLabel = (statusSearchValues: string[]): string =>
  statusSearchValues[0];

/**
 * Returns array of XClusterReplicationTable or array of XClusterTable by augmenting YBTable with XClusterTableDetails.
 * - XClusterReplicationTable: may contain dropped tables
 * - XClusterTable: doest not contain dropped tables
 */
export const augmentTablesWithXClusterDetails = <TIncludeDroppedTables extends boolean>(
  xClusterConfigTables: XClusterTableDetails[],
  maxAcceptableLag: number | undefined,
  metricTraces: MetricTrace[] | undefined,
  isTableInfoIncludedInConfig: boolean,

  options?: {
    includeUnconfiguredTables: boolean;
    includeDroppedTables: TIncludeDroppedTables;
  }
): TIncludeDroppedTables extends true ? XClusterReplicationTable[] : XClusterTable[] => {
  const tableIdToReplicationLag = new Map<string, number | undefined>(
    // Casting `trace.tableId` as string because we currently don't have specific types for each possible metric trace.
    // Metric trace with table level replication lag will have a string tableId provided.
    metricTraces?.map((trace) => [
      trace.tableId as string,
      parseFloatIfDefined(trace.y[trace.y.length - 1])
    ])
  );

  // Augment tables in the current xCluster config with additional table details for the YBA UI.
  const tables = xClusterConfigTables.reduce((tables: XClusterReplicationTable[], tableDetails) => {
    const { tableId, sourceTableInfo, targetTableInfo, ...xClusterTableDetails } = tableDetails;
    const replicationLag =
      tableIdToReplicationLag.get(tableId) ?? XCLUSTER_UNDEFINED_LAG_NUMERIC_REPRESENTATION;
    const tableStatus = updateTableStatusWithReplicationLag(
      xClusterTableDetails.status,
      maxAcceptableLag,
      replicationLag
    );

    if (
      UNCONFIGURED_XCLUSTER_TABLE_STATUSES.includes(tableStatus) &&
      !options?.includeUnconfiguredTables
    ) {
      return tables;
    }

    if (DROPPED_XCLUSTER_TABLE_STATUSES.includes(tableStatus) && !options?.includeDroppedTables) {
      return tables;
    }

    if (sourceTableInfo) {
      const statusSearchValues = getTableStatusSearchValues(
        tableStatus,
        tableDetails.replicationStatusErrors
      );
      tables.push({
        ...sourceTableInfo,
        ...xClusterTableDetails,
        status: tableStatus,
        statusSearchValues,
        statusLabel: getTableStatusSortLabel(statusSearchValues),
        replicationLag
      });
    } else if (targetTableInfo) {
      const statusSearchValues = getTableStatusSearchValues(
        tableStatus,
        tableDetails.replicationStatusErrors
      );
      tables.push({
        ...targetTableInfo,
        ...xClusterTableDetails,
        status: tableStatus,
        statusSearchValues,
        statusLabel: getTableStatusSortLabel(statusSearchValues),
        replicationLag
      });
    } else {
      // Table info missing from both source and target.
      // YBA backend does not provide a status for this case. Thus, on the client side we will
      // use `XClusterTableStatus.DROPPED` or `XClusterTableStatus.TABLE_INFO_MISSING` to indicate no table detail information is available.
      const statusLabel = i18n.t(
        `${I18N_KEY_PREFIX_XCLUSTER_TABLE_STATUS}.${
          isTableInfoIncludedInConfig
            ? XClusterTableStatus.DROPPED
            : XClusterTableStatus.TABLE_INFO_MISSING
        }.label`
      );
      const statusSearchValues = [statusLabel];
      tables.push({
        ...xClusterTableDetails,
        tableUUID: tableId,
        status: isTableInfoIncludedInConfig
          ? XClusterTableStatus.DROPPED
          : XClusterTableStatus.TABLE_INFO_MISSING,
        statusSearchValues,
        statusLabel: getTableStatusSortLabel(statusSearchValues),
        replicationLag
      });
    }

    return tables;
  }, []);

  return tables as TIncludeDroppedTables extends true
    ? XClusterReplicationTable[]
    : XClusterTable[];
};
