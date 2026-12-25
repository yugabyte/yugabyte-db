import { useState } from 'react';
import { Link } from 'react-router';
import { useMutation, useQuery, useQueryClient } from 'react-query';
import { RemoteObjSpec, SortOrder, TableHeaderColumn } from 'react-bootstrap-table';
import { Box, Button, Typography } from '@material-ui/core';
import { YBErrorIndicator, YBLoading } from '../../../components/common/indicators';
import { YBTable } from '../../../components/common/YBTable/YBTable';
import { PaRegistrationMode, QUERY_KEY, PerfAdvisorAPI } from './api';
import { toast } from 'react-toastify';
import {
  getMonitoringItemPath,
  getPerfAdvisorDefaultItem
} from '../../../components/universes/Monitoring/monitoringUrlHelpers';

interface PerfAdvisorUniverseListProps {
  paUuid: string;
  isEmbeddedPAEnabled: boolean;
}

// OFF universes are registered automatically for PA metrics, and the backend leaves them out.
type ListedRegistrationMode = Exclude<PaRegistrationMode, PaRegistrationMode.OFF>;

interface PaUniverseInfo {
  universeUuid: string;
  universeName: string | null;
  advancedObservability: boolean;
  mode: ListedRegistrationMode;
  paEndpointUuid: string | null;
  paEndpointName: string | null;
  aeonIntegrationUuid: string | null;
  aeonIntegrationName: string | null;
}

const MODE_LABEL: Record<ListedRegistrationMode, string> = {
  [PaRegistrationMode.BASIC]: 'Basic',
  [PaRegistrationMode.ADVANCED]: 'Advanced observability',
  [PaRegistrationMode.ONLINE]: 'Connected'
};

interface PagedResponse {
  entities: PaUniverseInfo[];
  hasNext: boolean;
  hasPrev: boolean;
  totalCount: number;
}

const DEFAULT_LIMIT = 10;
const DEFAULT_SORT_COLUMN = 'universeName';
const DEFAULT_SORT_DIRECTION = 'ASC';

export const PerfAdvisorUniverseList = ({
  paUuid,
  isEmbeddedPAEnabled
}: PerfAdvisorUniverseListProps) => {
  const [page, setPage] = useState(1);
  const [sizePerPage, setSizePerPage] = useState(DEFAULT_LIMIT);
  const [sortColumn] = useState(DEFAULT_SORT_COLUMN);
  const [sortDirection, setSortDirection] = useState(DEFAULT_SORT_DIRECTION);
  const queryClient = useQueryClient();

  const offset = (page - 1) * sizePerPage;

  const { data, isLoading, isError } = useQuery<PagedResponse>(
    [QUERY_KEY.pageRegisteredUniverses, paUuid, offset, sizePerPage, sortColumn, sortDirection],
    () =>
      PerfAdvisorAPI.pageRegisteredUniverses(
        paUuid,
        offset,
        sizePerPage,
        sortColumn,
        sortDirection
      ),
    { keepPreviousData: true }
  );

  const unregisterMutation = useMutation(
    (universeUuid: string) => PerfAdvisorAPI.deleteUniverseRegistration(universeUuid),
    {
      onSuccess: (resp: any) => {
        const msg = resp?.taskUUID
          ? 'Universe unregistration initiated'
          : 'Universe unregistered successfully';
        toast.success(msg);
        queryClient.invalidateQueries(QUERY_KEY.pageRegisteredUniverses);
      },
      onError: () => {
        toast.error('Failed to unregister universe');
      }
    }
  );

  if (isError) {
    return <YBErrorIndicator customErrorMessage="Failed to load registered universes" />;
  }
  if (isLoading && !data) {
    return <YBLoading />;
  }

  const universes = data?.entities ?? [];
  const totalCount = data?.totalCount ?? 0;

  const formatMode = (_cell: any, row: PaUniverseInfo) => {
    const label = MODE_LABEL[row.mode] ?? row.mode;
    const destination = row.aeonIntegrationName ?? row.paEndpointName;
    return row.mode === PaRegistrationMode.ONLINE && destination
      ? `${label} (${destination})`
      : label;
  };

  const formatActions = (_cell: any, row: PaUniverseInfo) => {
    return (
      <Button
        variant="outlined"
        size="small"
        color="secondary"
        onClick={(e) => {
          e.stopPropagation();
          unregisterMutation.mutate(row.universeUuid);
        }}
        disabled={unregisterMutation.isLoading}
      >
        {'Unregister'}
      </Button>
    );
  };

  const formatUniverseName = (_cell: any, row: PaUniverseInfo) => {
    const displayName = row.universeName ?? `${row.universeUuid} (deleted)`;
    if (!row.universeName) {
      return displayName;
    }
    // Connected-mode universes have no local data behind the Perf Advisor views, so they link to
    // the universe itself.
    const path =
      isEmbeddedPAEnabled && row.mode !== PaRegistrationMode.ONLINE
        ? getMonitoringItemPath(row.universeUuid, getPerfAdvisorDefaultItem(row.mode))
        : `/universes/${row.universeUuid}`;
    return <Link to={path}>{displayName}</Link>;
  };

  return (
    <Box mt={2}>
      {totalCount === 0 && !isLoading ? (
        <Typography variant="body1">No universes registered with this PA collector.</Typography>
      ) : (
        <YBTable
          data={universes}
          pagination={true}
          remote={(remoteObj: RemoteObjSpec) => {
            return { ...remoteObj, pagination: true };
          }}
          fetchInfo={{ dataTotalSize: totalCount }}
          options={{
            sizePerPage,
            onSizePerPageList: setSizePerPage,
            page,
            onPageChange: (newPage: number) => setPage(newPage),
            defaultSortOrder: DEFAULT_SORT_DIRECTION.toLowerCase() as SortOrder,
            defaultSortName: DEFAULT_SORT_COLUMN,
            onSortChange: (_: any, order: SortOrder) => setSortDirection(order.toUpperCase())
          }}
        >
          <TableHeaderColumn dataField="universeUuid" isKey={true} width="20%">
            Universe UUID
          </TableHeaderColumn>
          <TableHeaderColumn
            dataField="universeName"
            dataFormat={formatUniverseName}
            dataSort
            width="40%"
          >
            {'Universe Name'}
          </TableHeaderColumn>
          <TableHeaderColumn dataField="mode" dataFormat={formatMode} width="25%">
            {'Mode'}
          </TableHeaderColumn>
          <TableHeaderColumn dataField="actions" dataFormat={formatActions} width="15%">
            {'Actions'}
          </TableHeaderColumn>
        </YBTable>
      )}
    </Box>
  );
};
