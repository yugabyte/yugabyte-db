import { useState } from 'react';
import { isEmpty } from 'lodash';
import { Dropdown, MenuItem } from 'react-bootstrap';
import { TableHeaderColumn } from 'react-bootstrap-table';
import { Box, Typography } from '@material-ui/core';
import { useQueryClient } from 'react-query';
import { useTranslation } from 'react-i18next';
import { toast } from 'react-toastify';

import { YBButton, YBModal, YBTooltip } from '../../../components';
import { YBTable } from '../../../../components/common/YBTable';
import { YBErrorIndicator, YBLoading } from '../../../../components/common/indicators';
import { YBLabelWithIcon } from '../../../../components/common/descriptors';
import { AddEditAeonIntegrationModal } from './AddEditAeonIntegrationModal';
import { createErrorMessage } from '../../universe/universe-form/utils/helpers';
import {
  getListAeonIntegrationsQueryKey,
  useDeleteAeonIntegration,
  useListAeonIntegrations,
  useRotateAeonIntegrationKey
} from '../../../../v2/api/aeon-integration/aeon-integration';
import {
  getListPerfAdvisorEndpointsQueryKey,
  useListPerfAdvisorEndpoints
} from '../../../../v2/api/perf-advisor-endpoint/perf-advisor-endpoint';
import { AeonIntegration } from '../../../../v2/api/yugabyteDBAnywhereV2APIs.schemas';

//styles
import { useExportTelemetryStyles } from '../../export-telemetry/styles';
import styles from '../../../../components/configRedesign/providerRedesign/ProviderList.module.scss';

//icons
import AuditBackupIcon from '../../../assets/backup.svg?img';
import EllipsisIcon from '../../../assets/ellipsis.svg?img';

/** One flat row per integration: the table keys and sorts on primitives, not on the nested spec. */
interface IntegrationRow {
  uuid: string;
  name: string;
  ybmUrl: string;
  projectId: string;
  keyExpires: string;
  lastError: string;
  universeCount: number;
  integration: AeonIntegration;
}

const TRANSLATION_KEY_PREFIX = 'clusterDetail.aeonIntegration';

export const AeonIntegrationList = () => {
  const classes = useExportTelemetryStyles();
  const { t } = useTranslation('translation', { keyPrefix: TRANSLATION_KEY_PREFIX });
  // Unprefixed, for the shared button labels.
  const { t: tCommon } = useTranslation();
  const queryClient = useQueryClient();

  const [editedIntegration, setEditedIntegration] = useState<AeonIntegration | null>(null);
  const [showEditDialog, setShowEditDialog] = useState(false);
  const [deletedIntegration, setDeletedIntegration] = useState<AeonIntegration | null>(null);

  const { data: integrations = [], isLoading, isError } = useListAeonIntegrations();
  // For how many universes send through each integration's endpoint.
  const { data: endpoints = [], isLoading: isEndpointListLoading } = useListPerfAdvisorEndpoints();

  const invalidate = () => {
    queryClient.invalidateQueries(getListAeonIntegrationsQueryKey());
    queryClient.invalidateQueries(getListPerfAdvisorEndpointsQueryKey());
  };

  const deleteIntegration = useDeleteAeonIntegration({
    mutation: {
      onSuccess: () => {
        invalidate();
        toast.success(t('deleted'));
        setDeletedIntegration(null);
      },
      onError: (e: any) => {
        toast.error(createErrorMessage(e) ?? t('deleteFailed'));
      }
    }
  });

  const rotateKey = useRotateAeonIntegrationKey({
    mutation: {
      onSuccess: (rotated: AeonIntegration) => {
        invalidate();
        // A key that could not reach every collector is kept alongside the old one, and the
        // integration says why rather than the request failing.
        const lastError = rotated?.info?.last_error;
        if (lastError) {
          toast.warn(t('rotatedWithError', { error: lastError }));
        } else {
          toast.success(t('rotated'));
        }
      },
      onError: (e: any) => {
        toast.error(createErrorMessage(e) ?? t('rotateFailed'));
      }
    }
  });

  if (isError) {
    return <YBErrorIndicator customErrorMessage={t('fetchFailed')} />;
  }
  if (isLoading || isEndpointListLoading) {
    return <YBLoading />;
  }

  const universeCountByEndpoint = new Map(
    endpoints.map((endpoint) => [endpoint.info?.uuid, endpoint.info?.universe_uuids?.length ?? 0])
  );

  const rows: IntegrationRow[] = integrations.map((integration) => {
    const currentKey = integration.info?.ingest_keys?.find((key) => key.current);
    return {
      uuid: integration.info?.uuid ?? '',
      name: integration.spec?.name ?? '',
      ybmUrl: integration.spec?.ybm_url ?? '',
      projectId: integration.info?.ybm_project_id ?? '',
      keyExpires: currentKey?.expiry_time ? new Date(currentKey.expiry_time).toLocaleString() : '',
      lastError: integration.info?.last_error ?? '',
      universeCount: universeCountByEndpoint.get(integration.info?.perf_advisor_endpoint_uuid) ?? 0,
      integration
    };
  });

  const openEditDialog = (integration: AeonIntegration | null) => {
    setEditedIntegration(integration);
    setShowEditDialog(true);
  };

  const formatStatus = (_: unknown, row: IntegrationRow) =>
    row.lastError ? (
      <YBTooltip title={row.lastError}>
        <Typography variant="body2" color="error">
          {t('statusError')}
        </Typography>
      </YBTooltip>
    ) : (
      <Typography variant="body2">{t('statusOk')}</Typography>
    );

  const formatActions = (_: unknown, row: IntegrationRow) => (
    <Dropdown id="table-actions-dropdown" pullRight onClick={(e) => e.stopPropagation()}>
      <Dropdown.Toggle noCaret>
        <img src={EllipsisIcon} alt="more" className="ellipsis-icon" />
      </Dropdown.Toggle>
      <Dropdown.Menu>
        <MenuItem
          eventKey="1"
          onSelect={() => openEditDialog(row.integration)}
          data-testid="AeonIntegrationList-Edit"
        >
          <YBLabelWithIcon icon="fa fa-pencil">{t('editIntegration')}</YBLabelWithIcon>
        </MenuItem>
        <MenuItem
          eventKey="2"
          onSelect={() => rotateKey.mutate({ aiUUID: row.uuid })}
          disabled={rotateKey.isLoading}
          data-testid="AeonIntegrationList-RotateKey"
        >
          <YBLabelWithIcon icon="fa fa-refresh">{t('rotateKey')}</YBLabelWithIcon>
        </MenuItem>
        <MenuItem
          eventKey="3"
          onSelect={() => setDeletedIntegration(row.integration)}
          data-testid="AeonIntegrationList-Delete"
          // YBA refuses while a universe still sends through it.
          disabled={row.universeCount > 0}
        >
          <YBLabelWithIcon icon="fa fa-trash">{t('deleteIntegration')}</YBLabelWithIcon>
        </MenuItem>
      </Dropdown.Menu>
    </Dropdown>
  );

  const deletedRow = rows.find((row) => row.integration === deletedIntegration);

  return (
    <Box display="flex" flexDirection="column" width="100%" p={0.25} mt={2}>
      <Box mb={4}>
        <Typography className={classes.mainTitle}>{t('heading')}</Typography>
        <Typography variant="body2">{t('listSubText')}</Typography>
      </Box>

      {!isEmpty(rows) ? (
        <Box className={classes.exportListContainer}>
          <Box display={'flex'} flexDirection={'row'} justifyContent={'flex-end'}>
            <YBButton
              variant="primary"
              size="large"
              onClick={() => openEditDialog(null)}
              data-testid="AeonIntegrationList-Add"
            >
              <i className="fa fa-plus" />
              {t('addButton')}
            </YBButton>
          </Box>
          <Box mt={4} width="100%" height="100%">
            <YBTable
              data={rows}
              options={{ onRowClick: (row: IntegrationRow) => openEditDialog(row.integration) }}
              hover
              pagination
            >
              <TableHeaderColumn width="0" dataField="uuid" isKey hidden />
              <TableHeaderColumn width="200" dataField="name" dataSort>
                <span>{t('name')}</span>
              </TableHeaderColumn>
              <TableHeaderColumn width="240" dataField="ybmUrl" dataSort>
                <span>{t('ybmUrl')}</span>
              </TableHeaderColumn>
              <TableHeaderColumn width="280" dataField="projectId">
                <span>{t('project')}</span>
              </TableHeaderColumn>
              <TableHeaderColumn width="180" dataField="keyExpires">
                <span>{t('keyExpires')}</span>
              </TableHeaderColumn>
              <TableHeaderColumn width="100" dataFormat={formatStatus}>
                <span>{t('status')}</span>
              </TableHeaderColumn>
              <TableHeaderColumn width="100" dataField="universeCount" dataSort>
                <span>{t('universesUsing')}</span>
              </TableHeaderColumn>
              <TableHeaderColumn
                columnClassName={styles.exportActionsColumn}
                dataFormat={formatActions}
                width="70"
              ></TableHeaderColumn>
            </YBTable>
          </Box>
        </Box>
      ) : (
        <Box className={classes.emptyContainer}>
          <Box display={'flex'} flexDirection={'column'} alignItems={'center'}>
            <img src={AuditBackupIcon} alt="--" height={48} width={48} />
            <Box mt={3} mb={2}>
              <YBButton
                variant="primary"
                size="large"
                onClick={() => openEditDialog(null)}
                data-testid="AeonIntegrationList-Create"
              >
                {t('addButton')}
              </YBButton>
            </Box>
            <Typography variant="body2">{t('emptyList')}</Typography>
          </Box>
        </Box>
      )}

      {showEditDialog && (
        <AddEditAeonIntegrationModal
          open={showEditDialog}
          integration={editedIntegration}
          onClose={() => {
            setShowEditDialog(false);
            setEditedIntegration(null);
          }}
        />
      )}

      {deletedIntegration && (
        <YBModal
          open={true}
          title={t('deleteTitle')}
          onClose={() => setDeletedIntegration(null)}
          onSubmit={() => deleteIntegration.mutate({ aiUUID: deletedIntegration.info!.uuid! })}
          cancelLabel={tCommon('common.cancel')}
          submitLabel={tCommon('common.delete')}
          isSubmitting={deleteIntegration.isLoading}
          size="sm"
          titleSeparator
          overrideHeight="fit-content"
          submitTestId="AeonIntegrationList-DeleteConfirm"
          cancelTestId="AeonIntegrationList-DeleteCancel"
        >
          <Box pt={2} pb={2}>
            <Typography variant="body2">
              {deletedRow && deletedRow.universeCount > 0
                ? t('deleteBlocked', {
                    name: deletedIntegration.spec?.name,
                    count: deletedRow.universeCount
                  })
                : t('deleteConfirm', { name: deletedIntegration.spec?.name })}
            </Typography>
          </Box>
        </YBModal>
      )}
    </Box>
  );
};
