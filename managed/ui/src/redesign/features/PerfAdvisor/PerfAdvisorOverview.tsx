import { useState } from 'react';
import { Tab } from 'react-bootstrap';
import { useQuery } from 'react-query';
import { useTranslation } from 'react-i18next';
import { Box } from '@material-ui/core';
import { YBErrorIndicator, YBLoading } from '../../../components/common/indicators';
import { YBTabsPanel } from '../../../components/panels';
import { PerfAdvisorUniverseConfig } from './PerfAdvisorUniverseConfig';
import { PerfAdvisorRegistration } from './PerfAdvisorRegistration';
import { PerfAdvisorUniverseList } from './PerfAdvisorUniverseList';
import { EndpointList } from './Endpoint/EndpointList';
import { AeonIntegrationList } from './AeonIntegration/AeonIntegrationList';
import { QUERY_KEY, PerfAdvisorAPI } from './api';

interface PerfAdvisorOverviewProps {
  activeTab: string | undefined;
  isEmbeddedPAEnabled: boolean;
  isPaOnlineModeEnabled: boolean;
}

export const ROUTE_PREFIX = 'troubleshoot';

export const ConfigTabKey = {
  COLLECTOR: 'collector',
  UNIVERSES: 'universes',
  ENDPOINTS: 'endpoints',
  AEON: 'aeon'
} as const;
export type ConfigTabKey = (typeof ConfigTabKey)[keyof typeof ConfigTabKey];

export const PerfAdvisorOverview = ({
  activeTab,
  isEmbeddedPAEnabled,
  isPaOnlineModeEnabled
}: PerfAdvisorOverviewProps) => {
  const { t } = useTranslation();

  const [paData, setPaData] = useState<any>([]);
  const tabToDisplay = activeTab ?? ConfigTabKey.COLLECTOR;

  const perfAdvisorUniverseList = useQuery(
    QUERY_KEY.fetchPerfAdvisorList,
    () => PerfAdvisorAPI.fetchPerfAdvisorList(),
    {
      onSuccess: (data) => {
        setPaData(data);
      }
    }
  );

  const onRefetchConfig = () => {
    perfAdvisorUniverseList.refetch();
  };

  if (perfAdvisorUniverseList.isError) {
    return (
      <YBErrorIndicator customErrorMessage={t('clusterDetail.troubleshoot.tpConfigErrorMessage')} />
    );
  }
  if (
    perfAdvisorUniverseList.isLoading ||
    (perfAdvisorUniverseList.isIdle && perfAdvisorUniverseList.data === undefined)
  ) {
    return <YBLoading />;
  }

  return (
    <Box>
      <YBTabsPanel
        defaultTab={tabToDisplay}
        activeTab={tabToDisplay}
        id="troubleshoot-config-tab-panel"
        routePrefix="/config/perfAdvisor/"
      >
        <Tab
          eventKey={ConfigTabKey.COLLECTOR}
          title={t('clusterDetail.troubleshoot.collectorTabTitle')}
          key={ConfigTabKey.COLLECTOR}
          unmountOnExit={true}
        >
          {paData?.length > 0 ? (
            <PerfAdvisorUniverseConfig
              metricsUrl={paData[0].metricsUrl}
              metricsUsername={paData[0].metricsUsername}
              metricsPassword={paData[0].metricsPassword}
              ybaUrl={paData[0].ybaUrl}
              paUrl={paData[0].paUrl}
              paUuid={paData[0].uuid}
              apiToken={paData[0].apiToken}
              tpApiToken={paData[0].tpApiToken}
              metricsScrapePeriodSecs={paData[0].metricsScrapePeriodSecs}
              customerUUID={paData[0].customerUUID}
              inUseStatus={paData[0].inUseStatus === 'IN_USE'}
              embedded={!!paData[0].embedded}
              onRefetchConfig={onRefetchConfig}
            />
          ) : (
            <PerfAdvisorRegistration onRefetchConfig={onRefetchConfig} />
          )}
        </Tab>
        {isPaOnlineModeEnabled && (
          <Tab
            eventKey={ConfigTabKey.ENDPOINTS}
            title={t('clusterDetail.perfAdvisorEndpoint.tabTitle')}
            key={ConfigTabKey.ENDPOINTS}
            unmountOnExit={true}
          >
            {/* Not gated on a collector existing: an endpoint is a customer-level record, and
                configuring one before the collector is up is a reasonable order to work in. */}
            <EndpointList />
          </Tab>
        )}
        {isPaOnlineModeEnabled && (
          <Tab
            eventKey={ConfigTabKey.AEON}
            title={t('clusterDetail.aeonIntegration.tabTitle')}
            key={ConfigTabKey.AEON}
            unmountOnExit={true}
          >
            <AeonIntegrationList />
          </Tab>
        )}
        {paData?.length > 0 && (
          <Tab
            eventKey={ConfigTabKey.UNIVERSES}
            title={t('clusterDetail.troubleshoot.universesTabTitle')}
            key={ConfigTabKey.UNIVERSES}
            unmountOnExit={true}
          >
            <PerfAdvisorUniverseList
              paUuid={paData[0].uuid}
              isEmbeddedPAEnabled={isEmbeddedPAEnabled}
            />
          </Tab>
        )}
      </YBTabsPanel>
    </Box>
  );
};
