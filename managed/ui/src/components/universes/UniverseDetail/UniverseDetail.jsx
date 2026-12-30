// Copyright (c) YugabyteDB, Inc.

import { Component } from 'react';
import { Link, withRouter, browserHistory } from 'react-router';
import { Grid, DropdownButton, MenuItem, Tab, Alert } from 'react-bootstrap';
import Measure from 'react-measure';
import { mouseTrap } from 'react-mousetrap';
import i18n from 'i18next';
import { YBTag, YBTooltip } from '@yugabyte-ui-library/core';
import { CustomerMetricsPanel } from '../../metrics';
import { RollingUpgradeFormContainer } from '../../../components/common/forms';
import {
  NodeDetailsContainer,
  DeleteUniverseContainer,
  UniverseAppsModal,
  UniverseConnectModal,
  UniverseOverviewContainerNew,
  EncryptionKeyModalContainer,
  ToggleUniverseStateContainer,
  ToggleBackupStateContainer
} from '../../universes';
import { YBLabelWithIcon } from '../../common/descriptors';
import { YBTabsWithLinksPanel } from '../../panels';
import { ListTablesContainer, ReplicationContainer } from '../../tables';
import { QueriesViewer } from '../../queries';
import { isEmptyObject, isNonEmptyArray } from '../../../utils/ObjectUtils';
import {
  getIsKubernetesUniverse,
  isPausableUniverse,
  getPrimaryCluster,
  hasLiveNodes,
  isAsymmetricCluster
} from '../../../utils/UniverseUtils';
import { getReadOnlyClusters } from '../../../utils/universeUtilsTyped';
import { getPromiseState } from '../../../utils/PromiseUtils';

import { YBLoading, YBErrorIndicator } from '../../common/indicators';
import { UniverseHealthCheckList } from './compounds/UniverseHealthCheckList';
import { UniverseTaskList } from './compounds/UniverseTaskList';
import { YBMenuItem } from './compounds/YBMenuItem';
import { MenuItemsContainer } from './compounds/MenuItemsContainer';
import {
  isNonAvailable,
  isDisabled,
  isNotHidden,
  getFeatureState
} from '../../../utils/LayoutUtils';
import { SecurityMenu } from '../SecurityModal/SecurityMenu';
import { UniverseLevelBackup } from '../../backupv2/Universe/UniverseLevelBackup';
import { UniverseSupportBundleModal } from '../UniverseSupportBundle/UniverseSupportBundleModal';
import {
  isSupportBundleRedesignEnabled,
  SupportBundleReadyWatcher
} from '../../../redesign/features/universe/universe-actions/support-bundle';
import { XClusterReplication } from '../../xcluster/XClusterReplication';
import { EnablePerfAdvisorModal } from '../../../redesign/features/universe/universe-actions/enable-perf-advisor/EnablePerfAdvisorModal';
import {
  EnableMonitoringFeatureModal,
  MonitoringFeature
} from '../../../redesign/features/universe/universe-actions/perf-monitoring/EnableMonitoringFeatureModal';
import { PaRegistrationMode } from '../../../redesign/features/PerfAdvisor/api';
import { getPerfAdvisorEmptyReasons } from '../Monitoring/perfAdvisorEmptyReason';
import { EncryptionAtRest } from '../../../redesign/features/universe/universe-actions/encryption-at-rest/EncryptionAtRest';
import { EncryptionInTransit } from '../../../redesign/features/universe/universe-actions/encryption-in-transit/EncryptionInTransit';
import { EnableYSQLModal } from '../../../redesign/features/universe/universe-actions/edit-ysql-ycql/EnableYSQLModal';
import { EnableYCQLModal } from '../../../redesign/features/universe/universe-actions/edit-ysql-ycql/EnableYCQLModal';
import { EditPGCompatibilityModal } from '../../../redesign/features/universe/universe-actions/edit-pg-compatibility/EditPGCompatibilityModal';
import { EditConnectionPoolModal } from '../../../redesign/features/universe/universe-actions/edit-connection-pool/EditConnectionPoolModal';
import { EditMultiTenancyModal } from '../../../redesign/features/universe/universe-actions/edit-multi-tenancy/EditMultiTenancyModal';
import { CrossCloudFederationModal } from '../../../redesign/features/universe/universe-actions/cross-cloud-federation/CrossCloudFederationModal';
import { isCrossCloudFederatedIamEnabled } from '../../backupv2/common/BackupUtils';
import { EditGflagsModal } from '../../../redesign/features/universe/universe-actions/edit-gflags/EditGflags';
import { EditUniverse } from '@app/redesign/features-v2/universe/edit-universe';
import { EditUniverseTabs } from '@app/redesign/features-v2/universe/edit-universe/EditUniverseContext';
import { getEditUniverseSettingsRoute } from '@app/redesign/features-v2/universe/edit-universe/editUniverseTabUtils';
import { UpgradeLinuxVersionModal } from '../../configRedesign/providerRedesign/components/linuxVersionCatalog/UpgradeLinuxVersionModal';
import { DBUpgradeModal as LegacyDbUpgradeModal } from '../../../redesign/features/universe/universe-actions/rollback-upgrade/DBUpgradeModal';
import { DbUpgradeModal } from '@app/redesign/features/universe/universe-actions/software-upgrade/DbUpgradeModal';
import { DBRollbackModal } from '../../../redesign/features/universe/universe-actions/rollback-upgrade/DBRollbackModal';
import { ReplicationSlotTable } from '../../../redesign/features/universe/universe-tabs/replication-slots/ReplicationSlotTable';
import { AuditLog } from '../../../redesign/features/universe/universe-tabs/db-audit-logs/AuditLog';
import { UniverseState, getUniverseStatus, SoftwareUpgradeState } from '../helpers/universeHelpers';
import { TaskDetailBanner } from '../../../redesign/features/tasks/components/TaskDetailBanner';
import { RbacValidator } from '../../../redesign/features/rbac/common/RbacApiPermValidator';
import { ApiPermissionMap } from '../../../redesign/features/rbac/ApiAndUserPermMapping';
import { MonitoringTab } from '../Monitoring/MonitoringTab';
import { getLegacyMonitoringRedirect, isMonitoringPath } from '../Monitoring/monitoringUrlHelpers';
import {
  VM_PATCHING_RUNTIME_CONFIG,
  isImgBundleSupportedByProvider
} from '../../configRedesign/providerRedesign/components/linuxVersionCatalog/LinuxVersionUtils';
import {
  hasUpgradableProvider,
  isMultiProviderUniverse
} from '../../configRedesign/providerRedesign/components/linuxVersionCatalog/multiProviderUpgrade';
import { DrConfigList } from '../../xcluster/disasterRecovery/DrConfigList';
import { InstallNodeAgentModal } from '../../../redesign/features/universe/universe-actions/install-node-agent/InstallNodeAgentModal';
import { UpdateNodeAgentModal } from '../../../redesign/features/universe/universe-actions/update-node-agent/UpdateNodeAgentModal';
import { ReprovisionNodesWithYnpModal } from '../../../redesign/features/universe/universe-actions/reprovision-nodes-with-ynp/ReprovisionNodesWithYnpModal';
import { YBMenuItemLabel } from '../../../redesign/components/YBDropdownMenu/YBMenuItemLabel';
import {
  EDIT_ROLLBACK_TASK_TYPES,
  PerfAdvisorModalIntention,
  RuntimeConfigKey,
  UNIVERSE_TASKS
} from '../../../redesign/helpers/constants';
import { isActionFrozen } from '../../../redesign/helpers/utils';
import { isK8OperatorApiBlocked } from '../../../redesign/helpers/k8OperatorResourceUtils';
import {
  subscribeOnboardingNewExperienceChange,
  isOnboardingNewExperienceEnabled,
  isUniverseRevampExperienceEnabled
} from '@app/redesign/features-v2/onboarding/universe-revamp/helper-methods';
import { SettingsTabTitleWithPopover } from '@app/redesign/features-v2/onboarding/universe-revamp/popovers/DetailSettingsPopover';
import { SameFeaturesNewHomeModal } from '@app/redesign/features-v2/onboarding/universe-revamp/modals/SameFeaturesNewHomeModal';
import {
  TourStep,
  dismissTourStep,
  isTourProgressReady,
  isTourStepDismissed
} from '@app/redesign/features-v2/onboarding/universe-revamp/tour-progress';
import {
  getCurrentVersion,
  isVersionPGSupported,
  isVersionConnectionPoolSupported
} from '../../../redesign/features/universe/universe-form/utils/helpers';
import { DbUpgradeRollBackModal } from '@app/redesign/features/universe/universe-actions/software-upgrade/DbUpgradeRollBackModal';
import { getAddReadReplicaRoute } from '@app/redesign/features-v2/universe/read-replica/readReplicaUtils';

//icons
import ClockRewind from '../../../redesign/assets/clock-rewind.svg?img';
import ClockRewindDisabled from '../../../redesign/assets/clock-rewind-disabled.svg?img';
import PGIcon from '../../../redesign/assets/pg-compatibility.svg?img';
import PGDisabled from '../../../redesign/assets/pg-disabled.svg?img';
import ConnectionPoolIcon from '../../../redesign/assets/connection-pooling.svg?img';
import ConnectionPoolDisabled from '../../../redesign/assets/connection-pool-disabled.svg?img';
import PausedIcon from '../../../redesign/assets/approved/paused.svg';

import './UniverseDetail.scss';

const INSTANCE_WITH_EPHEMERAL_STORAGE_ONLY = [
  'g5',
  'g6',
  'g6e',
  'gr6',
  'i3',
  'i3en',
  'i4g',
  'i4i',
  'im4gn',
  'is4gen',
  'p5',
  'p5e',
  'trn1',
  'trn1n',
  'x1',
  'x1e'
];

export const isEphemeralAwsStorageInstance = (instanceType) => {
  return (
    INSTANCE_WITH_EPHEMERAL_STORAGE_ONLY.includes(instanceType?.split?.('.')[0]) ||
    instanceType?.split?.('.')[0].includes('d')
  );
};

const ActionMenu = {
  MORE: 'more',
  SECURITY: 'security'
};

const ASYMMETRIC_CLUSTER_EDIT_REASON =
  'Editing asymmetric clusters is not supported from the UI. Please use the YBA API to edit instead.';
const ASYMMETRIC_GFLAGS_EDIT_REASON =
  'Editing gflags for asymmetric clusters is not supported from the UI. Please use the YBA API to edit instead.';

const withDisabledActionTooltip = (title, children) =>
  title ? (
    <YBTooltip title={title} placement="left">
      <span>{children}</span>
    </YBTooltip>
  ) : (
    children
  );

const runtimeConfigEnabled = (runtimeConfigs, key) =>
  runtimeConfigs?.data?.configEntries?.find((entry) => entry.key === key)?.value === 'true';

const isEmbeddedPerfAdvisorUiEnabled = (runtimeConfigs) =>
  runtimeConfigEnabled(runtimeConfigs, RuntimeConfigKey.ENABLE_PA_COLLECTOR) &&
  runtimeConfigEnabled(runtimeConfigs, RuntimeConfigKey.ENABLE_NEW_PERF_ADVISOR_UI);

// Basic and advanced both store data locally. Connected forwards everything elsewhere, so it has no
// local data behind Monitoring's Perf Advisor views.
const isPerformanceTabEnabled = (runtimeConfigs, paStatus) =>
  isEmbeddedPerfAdvisorUiEnabled(runtimeConfigs) &&
  !!paStatus?.data?.success &&
  paStatus?.data?.mode !== PaRegistrationMode.ONLINE;

class UniverseDetail extends Component {
  constructor(props) {
    super(props);

    this.showUpgradeMarker = this.showUpgradeMarker.bind(this);
    this.onEditUniverseButtonClick = this.onEditUniverseButtonClick.bind(this);
    this.state = {
      dimensions: {},
      showAlert: false,
      actionsDropdownOpen: false,
      refetchedUniverseDetails: false,
      showSameFeaturesModal: true,
      isOnboardingExperienceEnabled: isOnboardingNewExperienceEnabled()
    };
  }

  redirectLegacyMonitoringUrl = () => {
    const { location, router } = this.props;
    const target = getLegacyMonitoringRedirect(location?.pathname, location?.query);
    if (target) {
      router.replace(target);
    }
  };

  hasReadReplica = (universeInfo) => {
    const clusters = universeInfo.universeDetails.clusters;
    return clusters.some((cluster) => cluster.clusterType === 'ASYNC');
  };

  handleOnboardingExperienceChange = (enabled) => {
    this.setState({ isOnboardingExperienceEnabled: enabled });
  };

  componentWillUnmount() {
    this.isUnmounted = true;
    this.unsubscribeOnboardingExperience?.();
    this.props.resetUniverseInfo();
    this.props.resetTablesList();
  }

  isNewUIEnabled = () => {
    const { featureFlags } = this.props;
    return featureFlags.test.enableNewUI || featureFlags.released.enableNewUI;
  };

  isRRFlagsEnabled = () => {
    const { featureFlags } = this.props;
    return featureFlags.test.enableRRGflags || featureFlags.released.enableRRGflags;
  };
  isNewTaskUIEnabled = () => {
    const { featureFlags } = this.props;
    return featureFlags.test.newTaskDetailsUI || featureFlags.released.newTaskDetailsUI;
  };

  componentDidMount() {
    this.redirectLegacyMonitoringUrl();
    this.props.fetchPerfAdvisorList();
    this.unsubscribeOnboardingExperience = subscribeOnboardingNewExperienceChange(
      this.handleOnboardingExperienceChange
    );
    const {
      customer: { currentCustomer }
    } = this.props;
    if (isNonAvailable(currentCustomer.data.features, 'universes.details')) {
      if (isNonAvailable(currentCustomer.data.features, 'universes')) {
        browserHistory.push('/');
      } else {
        browserHistory.push('/universes/');
      }
    }

    this.props.bindShortcut(['ctrl+e'], this.onEditUniverseButtonClick);

    if (this.props.location.pathname !== '/universes/create') {
      let uuid = this.props.uuid;
      if (typeof this.props.universeSelectionId !== 'undefined') {
        uuid = this.props.universeUUID;
      }
      this.props.getUniverseInfo(uuid).then((response) => {
        const primaryCluster = getPrimaryCluster(response.payload.data?.universeDetails?.clusters);
        const isUniverseTaskInProgress = response.payload.data?.universeDetails?.updateInProgress;
        const universePaused = response.payload.data?.universeDetails?.universePaused;
        const providerUUID = primaryCluster?.userIntent?.provider;
        this.props.fetchSupportedReleases(providerUUID);
        this.props.fetchProviderRunTimeConfigs(providerUUID);
        !isUniverseTaskInProgress && !universePaused && this.props.getUniverseLbState(uuid);
      });

      if (isDisabled(currentCustomer.data.features, 'universes.details.health')) {
        // Get alerts instead of Health
        this.props.getAlertsList();
      } else {
        this.props.getHealthCheck(uuid);
      }
    }
    // Runtime config should by default be called at customer scope
    // If a specific universe is selected then fall back to universe scope
    const runTimeConfigUUID = this.props.uuid ?? this.props.customer?.currentCustomer?.data?.uuid;
    this.props.fetchRunTimeConfigs(runTimeConfigUUID);
  }

  componentDidUpdate(prevProps) {
    const {
      universe: { currentUniverse },
      customer: { ybaToPaServiceDetails },
      universeTables
    } = this.props;
    if (
      prevProps.location?.pathname !== this.props.location?.pathname ||
      prevProps.location?.search !== this.props.location?.search
    ) {
      this.redirectLegacyMonitoringUrl();
    }
    // Always refresh universe info on Overview tab or when universe uuid in the route changes.
    if (prevProps.params.uuid !== this.props.params.uuid) {
      // Clear stale universe so we never paint the previous universe under a new route.
      this.props.resetUniverseInfo();
      this.props.getUniverseInfo(this.props.params.uuid);
      this.props.getUniverseLbState(this.props.params.uuid);
    } else if (
      prevProps.params.tab !== this.props.params.tab &&
      this.props.params.tab === 'overview'
    ) {
      this.props.getUniverseInfo(this.props.params.uuid);
      const isUpdateInProgress = currentUniverse?.data?.universeDetails?.updateInProgress;
      const universePaused = currentUniverse?.data?.universeDetails?.universePaused;
      !isUpdateInProgress &&
        !universePaused &&
        this.props.getUniverseLbState(this.props.params.uuid);
    }
    if (
      getPromiseState(currentUniverse).isSuccess() &&
      !getPromiseState(prevProps.universe.currentUniverse).isSuccess()
    ) {
      if (hasLiveNodes(currentUniverse.data) && !universeTables.length) {
        this.props.fetchUniverseTables(currentUniverse.data.universeUUID);
      }
      if (
        this.isNewTaskUIEnabled() &&
        !this.state.refetchedUniverseDetails &&
        currentUniverse?.data?.universeDetails?.updateInProgress &&
        currentUniverse?.data?.universeDetails?.updatingTaskUUID === undefined
      ) {
        this.props.getUniverseInfo(currentUniverse.data.universeUUID);
        this.setState({
          refetchedUniverseDetails: true
        });
      }
      if (
        this.state.refetchedUniverseDetails &&
        currentUniverse?.data?.universeDetails?.updatingTaskUUID ===
          prevProps.universe.currentUniverse.data?.universeDetails?.updatingTaskUUID
      ) {
        this.setState({
          refetchedUniverseDetails: false
        });
      }
      if (isNonEmptyArray(ybaToPaServiceDetails?.data)) {
        this.props.getUniversePaRegistrationStatus(currentUniverse.data.universeUUID);
      }
    }

    // Refresh PA registration status whenever a PA register/unregister task on this universe
    // completes, otherwise the actions menu keeps the pre-task label until a full reload.
    const prevDetails = prevProps.universe.currentUniverse.data?.universeDetails;
    const currDetails = currentUniverse?.data?.universeDetails;
    const justCompleted =
      prevDetails?.updateInProgress === true && currDetails?.updateInProgress === false;
    const paTaskTypes = ['RegisterUniverseWithPACollector', 'UnregisterUniverseFromPACollector'];
    if (
      justCompleted &&
      paTaskTypes.includes(prevDetails?.updatingTask) &&
      isNonEmptyArray(ybaToPaServiceDetails?.data)
    ) {
      this.props.getUniversePaRegistrationStatus(currentUniverse.data.universeUUID);
    }

    // The Perf Advisor list can arrive after the universe; fetch the status then too.
    if (
      !isNonEmptyArray(prevProps.customer.ybaToPaServiceDetails?.data) &&
      isNonEmptyArray(ybaToPaServiceDetails?.data) &&
      getPromiseState(currentUniverse).isSuccess() &&
      getPromiseState(this.props.universe.universePaRegistrationStatus).isInit()
    ) {
      this.props.getUniversePaRegistrationStatus(currentUniverse.data.universeUUID);
    }
  }

  onResize(dimensions) {
    this.setState({ dimensions });
  }

  onEditUniverseButtonClick = () => {
    const location = Object.assign({}, browserHistory.getCurrentLocation());
    Object.assign(location, { pathname: `/universes/${this.props.uuid}/edit/primary` });
    browserHistory.push(location);
  };

  isCurrentUniverseDeleteTask = (uuid) => {
    return this.props.tasks.customerTaskList.filter(
      (task) => task.targetUUID === uuid && task.type === 'Delete' && task.target === 'Universe'
    );
  };

  getUniverseInfo = () => {
    const universeUUID = this.props.universe.currentUniverse.data.universeUUID;
    const currentUniverseTasks = this.isCurrentUniverseDeleteTask(universeUUID);
    if (currentUniverseTasks.length > 0) {
      browserHistory.push('/');
    } else {
      this.props.getUniverseInfo(universeUUID);
    }
  };

  onPerfMonitoringLevelApplied = (universeUUID) => {
    // The task can end after the user left this page or opened another universe; reloading then
    // would write this universe into the shared currentUniverse and registration-status state.
    if (
      this.isUnmounted ||
      this.props.universe?.currentUniverse?.data?.universeUUID !== universeUUID
    ) {
      return;
    }
    this.props.getUniversePaRegistrationStatus(universeUUID);
    this.props.getUniverseInfo(universeUUID);
  };

  isUniverseDeleting = () => {
    const updateInProgress =
      this.props.universe?.currentUniverse?.data?.universeDetails?.updateInProgress;
    const universeUUID = this.props.universe.currentUniverse.data.universeUUID;
    const currentUniverseTasks = this.isCurrentUniverseDeleteTask(universeUUID);
    if (currentUniverseTasks?.length > 0 && updateInProgress) {
      return true;
    }
    return false;
  };

  showUpgradeMarker = () => {
    const {
      updateAvailable,
      universe: { rollingUpgrade },
      modal: { showModal, visibleModal }
    } = this.props;

    return (
      !getPromiseState(rollingUpgrade).isLoading() &&
      updateAvailable !== 0 &&
      !(showModal && visibleModal === 'softwareUpgradesModal')
    );
  };

  stripQueryParams = () => {
    browserHistory.replace(browserHistory.getCurrentLocation().pathname);
  };

  handleSubmitManageKey = (res) => {
    if (res.payload.isAxiosError) {
      this.setState({
        showAlert: true,
        alertType: 'danger',
        alertMessage: res.payload.message
      });
    } else {
      this.setState({
        showAlert: true,
        alertType: 'success',
        alertMessage:
          JSON.parse(res.payload.config.data).key_op === 'ENABLE'
            ? 'Encryption key has been set!'
            : 'Encryption-at-Rest has been disabled!'
      });
    }
    setTimeout(() => this.setState({ showAlert: false }), 3000);

    this.props.closeModal();
  };

  closeAlert = () => {
    this.setState({ showAlert: false });
  };

  render() {
    const {
      uuid,
      updateAvailable,
      modal,
      modal: { showModal, visibleModal },
      universe,
      tasks,
      universe: {
        currentUniverse,
        supportedReleases,
        universeLbState,
        universePaRegistrationStatus
      },
      showSoftwareUpgradesModal,
      showLinuxSoftwareUpgradeModal,
      showSoftwareUpgradesNewModal,
      showRollbackModal,
      showVMImageUpgradeModal,
      showTLSConfigurationModal,
      showRollingRestartModal,
      showInstallNodeAgentModal,
      showUpdateNodeAgentModal,
      showReprovisionNodesWithYnpModal,
      showUpgradeSystemdModal,
      showThirdpartyUpgradeModal,
      showRunSampleAppsModal,
      showSupportBundleModal,
      showGFlagsModal,
      showGFlagsNewModal,
      showHelmOverridesModal,
      showManageKeyModal,
      showDeleteUniverseModal,
      showForceDeleteUniverseModal,
      showEnablePerfAdvisorModal,
      showEditPerfAdvisorModal,
      showEnablePerfMonitoringFeatureModal,
      showEnableAdvancedObservabilityFeatureModal,
      showToggleUniverseStateModal,
      showToggleBackupModal,
      showEnableYSQLModal,
      showEnableYCQLModal,
      showPGCompatibilityModal,
      showConnectionPoolModal,
      showCrossCloudFederationModal,
      showMultiTenancyModal,
      updateBackupState,
      closeModal,
      customer,
      customer: {
        currentCustomer,
        currentUser,
        runtimeConfigs,
        providerRuntimeConfigs,
        ybaToPaServiceDetails
      },
      params: { tab },
      featureFlags,
      providers,
      graph,
      location
    } = this.props;
    const { showAlert, alertType, alertMessage } = this.state;
    const universePaused = universe?.currentUniverse?.data?.universeDetails?.universePaused;
    const updateInProgress = universe?.currentUniverse?.data?.universeDetails?.updateInProgress;
    //universe state to show Rollback optin in uniiverse actions
    const isRollBackAllowed =
      universe?.currentUniverse?.data?.universeDetails?.isSoftwareRollbackAllowed;
    const backupRestoreInProgress =
      updateInProgress &&
      ['BackupTable', 'MultiTableBackup', 'CreateBackup', 'RestoreBackup'].includes(
        universe?.currentUniverse?.data?.universeDetails?.updatingTask
      );
    //universe state to determine upgrade state of universe
    const upgradeState = universe?.currentUniverse?.data?.universeDetails?.softwareUpgradeState;

    const universeClusters = universe?.currentUniverse?.data?.universeDetails?.clusters;
    const primaryCluster = getPrimaryCluster(universeClusters);
    const useSystemd = primaryCluster?.userIntent?.useSystemd;
    const isYSQLEnabledInUniverse = primaryCluster?.userIntent?.enableYSQL;
    const isYCQLEnabledInUniverse = primaryCluster?.userIntent?.enableYCQL;
    const isEncryptionAtTransitEnabled = !!(
      primaryCluster?.userIntent?.enableNodeToNodeEncrypt ||
      primaryCluster?.userIntent.enableClientToNodeEncrypt
    );
    const isReadOnlyUniverse =
      getPromiseState(currentUniverse).isSuccess() &&
      currentUniverse.data.universeDetails.capability === 'READ_ONLY';
    const universeStatus =
      getPromiseState(currentUniverse).isSuccess() && getUniverseStatus(currentUniverse?.data);
    const isUniverseStatusPending = universeStatus.state === UniverseState.PENDING;

    const providerUUID = primaryCluster?.userIntent?.provider;
    const provider = providers.data.find((provider) => provider.uuid === providerUUID);
    // A multi-provider universe has no single provider: offer the action when any of its providers
    // is one the modal can upgrade.
    const isLinuxUpgradeSupportedByProvider = isMultiProviderUniverse(universeClusters)
      ? hasUpgradableProvider(
          universeClusters,
          providers.data,
          universe?.currentUniverse?.data?.universeDetails?.nodeDetailsSet
        )
      : isImgBundleSupportedByProvider(provider);
    const isProviderNodeAgentEnabled = provider?.details?.enableNodeAgent;
    // Shown even when the provider has federation off: the modal then explains that the provider
    // must be configured first, and a configured universe can still be disabled.
    const isCrossCloudFederationAvailable =
      isCrossCloudFederatedIamEnabled(runtimeConfigs?.data) &&
      ['aws', 'gcp', 'onprem'].includes(provider?.code);
    const isNodeAgentMissing = universe?.currentUniverse?.data?.universeDetails?.nodeAgentMissing;

    const onPremWithoutSudoAccess =
      provider?.code === 'onprem' && provider?.details?.skipProvisioning;

    const isNodeAgentClientEnabled =
      providerRuntimeConfigs?.data?.configEntries?.find(
        (config) => config.key === RuntimeConfigKey.ENABLE_NODE_AGENT
      )?.value === 'true';
    const isDrEnabled =
      runtimeConfigs?.data?.configEntries?.find(
        (config) => config.key === RuntimeConfigKey.DISASTER_RECOVERY_FEATURE_FLAG
      )?.value === 'true';
    const isAuthEnforced =
      runtimeConfigs?.data?.configEntries?.find(
        (config) => config.key === RuntimeConfigKey.IS_UNIVERSE_AUTH_ENFORCED
      )?.value === 'true';
    const isGFlagMultilineConfEnabled =
      runtimeConfigs?.data?.configEntries?.find(
        (config) => config.key === RuntimeConfigKey.IS_GFLAG_MULTILINE_ENABLED
      )?.value === 'true';
    const isGFlagAllowDuringPrefinalize =
      runtimeConfigs?.data?.configEntries?.find(
        (config) => config.key === RuntimeConfigKey.GFLAGS_ALLOW_DURING_PREFINALIZE
      )?.value === 'true';

    const isConfigureYSQLEnabled =
      runtimeConfigs?.data?.configEntries?.find((c) => c.key === 'yb.configure_db_api.ysql')
        ?.value === 'true';

    const isConfigureYCQLEnabled =
      runtimeConfigs?.data?.configEntries?.find((c) => c.key === 'yb.configure_db_api.ycql')
        ?.value === 'true';

    const isRollBackFeatureEnabled =
      runtimeConfigs?.data?.configEntries?.find(
        (c) => c.key === 'yb.upgrade.enable_rollback_support'
      )?.value === 'true';

    const isCanaryUpgradeEnabled =
      runtimeConfigs?.data?.configEntries?.find(
        (c) => c.key === RuntimeConfigKey.ENABLE_CANARY_UPGRADE
      )?.value === 'true';

    const isOsPatchingEnabled =
      runtimeConfigs?.data?.configEntries?.find((c) => c.key === VM_PATCHING_RUNTIME_CONFIG)
        ?.value === 'true';

    // This is the current Perf Advisor UI which is mostly not used and will be removed from 2026.2
    const isLegacyPAEnabled =
      runtimeConfigs?.data?.configEntries?.find(
        (config) => config.key === RuntimeConfigKey.PERFORMANCE_ADVISOR_UI_FEATURE_FLAG
      )?.value === 'true';

    // If this flag is enabled, we show 2 things, one is under
    /*
    - Integrations -> Perf Advisor (to attach a customer to Perf Advisor service)
    - Under Universe Actions -> Show options to enable/disable Performance Monitoring for the universe (Perf Advisor Service)
    */
    const isPACollectorEnabled = runtimeConfigEnabled(
      runtimeConfigs,
      RuntimeConfigKey.ENABLE_PA_COLLECTOR
    );

    const isEmbeddedPAEnabled = isEmbeddedPerfAdvisorUiEnabled(runtimeConfigs);

    // Connected mode is gated by its own flag, separate from enable_new_perf_advisor_ui.
    const isPaOnlineModeEnabled =
      isPACollectorEnabled &&
      runtimeConfigEnabled(runtimeConfigs, RuntimeConfigKey.ENABLE_PA_ONLINE_MODE);

    const isPATabEnabled = isPerformanceTabEnabled(runtimeConfigs, universePaRegistrationStatus);

    const isFeatureShown = (feature) => !isNonAvailable(currentCustomer.data.features, feature);
    const showClassicMetrics = isFeatureShown('universes.details.metrics');
    const showQueries = isFeatureShown('universes.details.queries');
    const showPerfAdvisor =
      isFeatureShown('universes.details.performance') &&
      !!isPATabEnabled &&
      ybaToPaServiceDetails?.data?.length > 0;

    // Cluster Load reads Prometheus, which only advanced mode writes.
    const showClusterLoad =
      showPerfAdvisor && universePaRegistrationStatus?.data?.mode === PaRegistrationMode.ADVANCED;
    // With yb.pa.advanced_metrics.enabled on, Perf Advisor's metrics view replaces Classic for a
    // universe registered with Perf Advisor. Any other universe keeps Classic.
    const showAdvancedMetrics =
      showClassicMetrics &&
      isEmbeddedPAEnabled &&
      runtimeConfigEnabled(runtimeConfigs, RuntimeConfigKey.PA_ADVANCED_METRICS) &&
      ybaToPaServiceDetails?.data?.length > 0 &&
      !!universePaRegistrationStatus?.data?.mode;
    const isLoaded = (state) => {
      const promiseState = state && getPromiseState(state);
      return !!promiseState && !promiseState.isInit() && !promiseState.isLoading();
    };
    const isError = (state) => !!state && getPromiseState(state).isError();

    // Until these load, a Perf Advisor link waits rather than falling back to another view.
    const isPerfAdvisorPending =
      !isLoaded(runtimeConfigs) ||
      (isEmbeddedPAEnabled &&
        (!isLoaded(ybaToPaServiceDetails) ||
          (ybaToPaServiceDetails?.data?.length > 0 && !isLoaded(universePaRegistrationStatus))));
    const isOnMonitoringPath = isMonitoringPath(location?.pathname);
    const showMonitoringTab =
      showClassicMetrics ||
      showQueries ||
      showPerfAdvisor ||
      showAdvancedMetrics ||
      isOnMonitoringPath;

    const isAuditLogEnabled =
      runtimeConfigs?.data?.configEntries?.find(
        (config) => config.key === RuntimeConfigKey.ENABLE_AUDIT_LOG
      )?.value === 'true';

    const isConnectionPoolEnabled =
      runtimeConfigs?.data?.configEntries?.find(
        (config) => config.key === RuntimeConfigKey.ENABLE_CONNECTION_POOLING
      )?.value === 'true';

    const isMultiTenancyRuntimeEnabled =
      runtimeConfigs?.data?.configEntries?.find(
        (config) => config.key === RuntimeConfigKey.ALLOW_MULTI_TENANCY_TEST_UI
      )?.value === 'true';

    const enableAzOverridesK8s =
      runtimeConfigs?.data?.configEntries?.find(
        (config) => config.key === RuntimeConfigKey.ENABLE_AZ_OVERRIDES_K8S
      )?.value === 'true';

    const isNonRestartGFlagUpgradeOptionEnabled =
      runtimeConfigs?.data?.configEntries?.find(
        (config) => config.key === RuntimeConfigKey.ENABLE_NON_RESTART_GFLAG_UPGRADE_OPTION
      )?.value === 'true';

    const isV2EditUniverseUIEnabled = isUniverseRevampExperienceEnabled(
      runtimeConfigs?.data,
      currentUser?.data?.role
    );
    // The audit-log section is for a user's first visit with the new UI on.
    const showAuditLogSection =
      isV2EditUniverseUIEnabled === true && !isTourStepDismissed(TourStep.BeforeProceed);

    if (
      getPromiseState(currentUniverse).isLoading() ||
      getPromiseState(currentUniverse).isInit() ||
      getPromiseState(supportedReleases).isLoading() ||
      getPromiseState(supportedReleases).isInit()
    ) {
      return <YBLoading />;
    } else if (isEmptyObject(currentUniverse.data)) {
      return <span />;
    }

    const routeUuid = this.props.params?.uuid ?? this.props.uuid;
    if (
      getPromiseState(currentUniverse).isSuccess() &&
      currentUniverse.data?.universeUUID &&
      routeUuid &&
      currentUniverse.data.universeUUID !== routeUuid
    ) {
      return <YBLoading />;
    }

    if (getPromiseState(currentUniverse).isError()) {
      return <YBErrorIndicator type="universe" uuid={uuid} />;
    }

    const width = this.state.dimensions.width;
    const universeInfo = currentUniverse.data;
    const nodePrefixes = [currentUniverse.data.universeDetails.nodePrefix];
    const hasAsymmetricPrimaryCluster = !!isAsymmetricCluster(
      getPrimaryCluster(currentUniverse.data?.universeDetails.clusters)
    );
    const hasAsymmetricAsyncCluster = !!getReadOnlyClusters(
      currentUniverse.data?.universeDetails.clusters
    )?.some((cluster) => isAsymmetricCluster(cluster));
    const allowedTasks = currentUniverse.data.allowedTasks;
    const isKubernetesUniverse = getIsKubernetesUniverse(currentUniverse.data);
    const isK8ActionsDisabled = isK8OperatorApiBlocked(
      currentUniverse.data?.universeDetails?.isKubernetesOperatorControlled,
      runtimeConfigs?.data?.configEntries
    );
    const k8OperatorTooltipTitle = isK8ActionsDisabled
      ? i18n.t('universeActions.blockedByKubernetesOperator')
      : '';
    const isAsymmetricPrimaryEditBlocked =
      hasAsymmetricPrimaryCluster && !(isKubernetesUniverse && enableAzOverridesK8s);
    const editUniverseTooltipTitle = isK8ActionsDisabled
      ? k8OperatorTooltipTitle
      : isAsymmetricPrimaryEditBlocked
        ? ASYMMETRIC_CLUSTER_EDIT_REASON
        : '';
    const editGFlagsTooltipTitle = isK8ActionsDisabled
      ? k8OperatorTooltipTitle
      : isAsymmetricPrimaryEditBlocked
        ? ASYMMETRIC_GFLAGS_EDIT_REASON
        : '';
    const isUpgradeSoftwareDisabled =
      isUniverseStatusPending ||
      [SoftwareUpgradeState.PRE_FINALIZE].includes(upgradeState) ||
      isActionFrozen(allowedTasks, UNIVERSE_TASKS.UPGRADE_SOFTWARE) ||
      isK8ActionsDisabled;
    const isUpgradeDBDisabled =
      isUniverseStatusPending ||
      [SoftwareUpgradeState.PRE_FINALIZE].includes(upgradeState) ||
      isActionFrozen(allowedTasks, UNIVERSE_TASKS.UPGRADE_DB_VERSION) ||
      isK8ActionsDisabled;
    const isRollBackUpgradeDisabled =
      isUniverseStatusPending ||
      isActionFrozen(allowedTasks, UNIVERSE_TASKS.ROLLBACK_UPGRADE) ||
      isK8ActionsDisabled;

    const isUpgradeLinuxDisabled =
      isUniverseStatusPending ||
      isActionFrozen(allowedTasks, UNIVERSE_TASKS.UPGRADE_LINUX_VERSION) ||
      isK8ActionsDisabled;
    const isUpgradeVMImageDisabled =
      isUniverseStatusPending ||
      isActionFrozen(allowedTasks, UNIVERSE_TASKS.UPGRADE_VM_IMAGE) ||
      isK8ActionsDisabled;
    const isUpgradeToSystemdDisabled =
      isUniverseStatusPending ||
      isActionFrozen(allowedTasks, UNIVERSE_TASKS.UPGRADE_TO_SYSTEMD) ||
      isK8ActionsDisabled;
    const isThirdPartySoftwareDisabled =
      isUniverseStatusPending ||
      isActionFrozen(allowedTasks, UNIVERSE_TASKS.UPGRADE_THIRD_PARTY_SOFTWARE) ||
      isK8ActionsDisabled;
    const isEditUniverseDisabled =
      isUniverseStatusPending ||
      isAsymmetricPrimaryEditBlocked ||
      isActionFrozen(allowedTasks, UNIVERSE_TASKS.EDIT_UNIVERSE) ||
      isK8ActionsDisabled;
    const isEditGFlagsDisabled =
      isUniverseStatusPending ||
      ([SoftwareUpgradeState.PRE_FINALIZE].includes(upgradeState) &&
        !isGFlagAllowDuringPrefinalize) ||
      ((hasAsymmetricPrimaryCluster || hasAsymmetricAsyncCluster) &&
        !(isKubernetesUniverse && enableAzOverridesK8s)) ||
      isActionFrozen(allowedTasks, UNIVERSE_TASKS.EDIT_FLAGS) ||
      isK8ActionsDisabled;
    const isEditK8Overrides = isUniverseStatusPending || isK8ActionsDisabled;
    const isEditSecurityDisabled = isUniverseStatusPending || isK8ActionsDisabled;
    const isYSQLConfigDisabled =
      isUniverseStatusPending ||
      isActionFrozen(allowedTasks, UNIVERSE_TASKS.EDIT_YSQL_CONFIG) ||
      isK8ActionsDisabled;
    const isYCQLConfigDisabled =
      isUniverseStatusPending ||
      isActionFrozen(allowedTasks, UNIVERSE_TASKS.EDIT_YCQL_CONFIG) ||
      isK8ActionsDisabled;
    const isRollingRestartDisabled =
      isUniverseStatusPending ||
      isActionFrozen(allowedTasks, UNIVERSE_TASKS.INITIATE_ROLLING_RESTART) ||
      isK8ActionsDisabled;
    isUniverseStatusPending || isActionFrozen(allowedTasks, UNIVERSE_TASKS.INSTALL);
    const isInstallNodeAgentDisabled =
      isUniverseStatusPending || isActionFrozen(allowedTasks, UNIVERSE_TASKS.INSTALL_NODE_AGENT);
    const isUpdateNodeAgentCertDisabled =
      isUniverseStatusPending || isActionFrozen(allowedTasks, UNIVERSE_TASKS.UPDATE_NODE_AGENT);
    const isReprovisionNodesWithYnpDisabled =
      isUniverseStatusPending ||
      isActionFrozen(allowedTasks, UNIVERSE_TASKS.REPROVISION_NODES_WITH_YNP);
    const isReadReplicaAsymmetricBlocked =
      hasAsymmetricAsyncCluster && !(isKubernetesUniverse && enableAzOverridesK8s);
    const readReplicaTooltipTitle = isK8ActionsDisabled
      ? k8OperatorTooltipTitle
      : isReadReplicaAsymmetricBlocked
        ? ASYMMETRIC_CLUSTER_EDIT_REASON
        : '';
    const hasReadReplica = this.hasReadReplica(universeInfo);
    const isReadReplicaDisabled =
      isUniverseStatusPending ||
      isReadReplicaAsymmetricBlocked ||
      isActionFrozen(
        allowedTasks,
        hasReadReplica ? UNIVERSE_TASKS.EDIT_RR : UNIVERSE_TASKS.ADD_RR
      ) ||
      isK8ActionsDisabled;
    const isSampleAppsDisabled = isUniverseStatusPending && !backupRestoreInProgress;
    const isSupportBundleDisabled =
      this.isUniverseDeleting() || isActionFrozen(allowedTasks, UNIVERSE_TASKS.SUPPORT_BUNDLES);
    // Disable Backup only flips a universe flag (update_backup_state). It is not a task, so
    // allowedTasks cannot express it; mirror the failed-rollback lock here instead.
    const isLockedByFailedRollback =
      !!allowedTasks?.restricted &&
      EDIT_ROLLBACK_TASK_TYPES.includes(universeInfo.universeDetails?.updatingTask);
    const isBackupsDisabled =
      isUniverseStatusPending || isLockedByFailedRollback || isK8ActionsDisabled;
    const isUniverseRegisteredToPa =
      universePaRegistrationStatus?.data?.success && isNonEmptyArray(ybaToPaServiceDetails?.data);
    // Enable Performance Monitoring registers the universe and Disable unregisters it. Edit
    // re-registers it in another mode, or with another destination.
    const isPerfMonitoringDisabled =
      isUniverseStatusPending ||
      isActionFrozen(
        allowedTasks,
        isUniverseRegisteredToPa
          ? UNIVERSE_TASKS.UNREGISTER_UNIVERSE_FROM_PERF_ADVISOR
          : UNIVERSE_TASKS.REGISTER_UNIVERSE_TO_PERF_ADVISOR
      );
    const isEditPerfMonitoringDisabled =
      isUniverseStatusPending ||
      isActionFrozen(allowedTasks, UNIVERSE_TASKS.REGISTER_UNIVERSE_TO_PERF_ADVISOR);
    // Databases and Cluster Load stay listed whenever the universe could show them, with an empty
    // state that says why they have no data.
    const universeUuid = currentUniverse.data.universeUUID;
    const paEmptyReasons = getPerfAdvisorEmptyReasons({
      viewsEnabled: isFeatureShown('universes.details.performance') && isEmbeddedPAEnabled,
      collectors: {
        loaded: isLoaded(ybaToPaServiceDetails),
        error: isError(ybaToPaServiceDetails),
        count: ybaToPaServiceDetails?.data?.length ?? 0
      },
      status: {
        loaded: isLoaded(universePaRegistrationStatus),
        error: isError(universePaRegistrationStatus),
        httpStatus: universePaRegistrationStatus?.httpStatus,
        data: universePaRegistrationStatus?.data
      },
      universePaused: !!universePaused
    });
    const getEmptyStateInfo = (reason, onEnable, enableDisabled) =>
      reason && {
        reason,
        destination: paEmptyReasons.destination,
        onEnable,
        enableDisabled,
        onRetry: () =>
          isLoaded(ybaToPaServiceDetails) && !isError(ybaToPaServiceDetails)
            ? this.props.getUniversePaRegistrationStatus(universeUuid)
            : this.props.fetchPerfAdvisorList()
      };
    const databasesEmptyState = getEmptyStateInfo(
      paEmptyReasons.databases,
      showEnablePerfMonitoringFeatureModal,
      isPerfMonitoringDisabled
    );
    const clusterLoadEmptyState = getEmptyStateInfo(
      paEmptyReasons.clusterLoad,
      showEnableAdvancedObservabilityFeatureModal,
      isEditPerfMonitoringDisabled
    );
    const isPauseUniverseDisabled =
      (universePaused && isUniverseStatusPending) ||
      this.isUniverseDeleting() ||
      isActionFrozen(allowedTasks, UNIVERSE_TASKS.PAUSE_UNIVERSE) ||
      isK8ActionsDisabled;
    const isDeleteUniverseDisabled =
      isActionFrozen(allowedTasks, UNIVERSE_TASKS.DELETE_UNIVERSE) || isK8ActionsDisabled;

    const isPGCompatibilitySupported = isVersionPGSupported(
      getCurrentVersion(currentUniverse.data.universeDetails)
    );

    const isVersionConPoolSupported = isVersionConnectionPoolSupported(
      getCurrentVersion(currentUniverse.data.universeDetails)
    );

    const editTLSAvailability = getFeatureState(
      currentCustomer.data.features,
      'universes.details.overview.manageEncryption'
    );
    const manageKeyAvailability = getFeatureState(
      currentCustomer.data.features,
      'universes.details.overview.manageEncryption'
    );
    const defaultTab = isNotHidden(currentCustomer.data.features, 'universes.details.overview')
      ? 'overview'
      : 'overview';
    // Old Metrics, Queries and Performance URLs show Monitoring until they are redirected there.
    const isMonitoringTabPath =
      isOnMonitoringPath || !!getLegacyMonitoringRedirect(location?.pathname, location?.query);
    const isSettingsPath = location?.pathname?.includes('/settings');
    const activeTab = isMonitoringTabPath
      ? 'monitoring'
      : isSettingsPath || tab === 'settings'
        ? 'settings'
        : tab || defaultTab;
    const tabElements = [
      //common tabs for every universe
      ...[
        isNotHidden(currentCustomer.data.features, 'universes.details.overview') && (
          <Tab.Pane
            eventKey={'overview'}
            tabtitle="Overview"
            key="overview-tab"
            mountOnEnter={true}
            unmountOnExit={true}
            disabled={isDisabled(currentCustomer.data.features, 'universes.details.overview')}
          >
            <UniverseOverviewContainerNew
              width={width}
              universe={universe}
              updateAvailable={updateAvailable}
              showSoftwareUpgradesModal={showSoftwareUpgradesModal}
              universeLbState={universeLbState}
            />
          </Tab.Pane>
        ),

        isNotHidden(currentCustomer.data.features, 'universes.details.tables') && (
          <Tab.Pane
            eventKey={'tables'}
            className={'universe-tables-list'}
            tabtitle="Tables"
            key="tables-tab"
            mountOnEnter={true}
            unmountOnExit={true}
            disabled={isDisabled(currentCustomer.data.features, 'universes.details.tables')}
          >
            <ListTablesContainer fetchUniverseTables={this.props.fetchUniverseTables} />
          </Tab.Pane>
        ),

        isNotHidden(currentCustomer.data.features, 'universes.details.nodes') && (
          <Tab.Pane
            eventKey={'nodes'}
            tabtitle={isKubernetesUniverse ? 'Pods' : 'Nodes'}
            key="nodes-tab"
            mountOnEnter={true}
            unmountOnExit={true}
            disabled={isDisabled(currentCustomer.data.features, 'universes.details.nodes')}
          >
            <NodeDetailsContainer />
          </Tab.Pane>
        ),

        showMonitoringTab && (
          <Tab.Pane
            eventKey={'monitoring'}
            tabtitle={
              <>
                {'Monitoring'}
                <YBTag
                  variant="light"
                  size="small"
                  color="gradient"
                  customSx={{ marginLeft: '8px' }}
                >
                  {'New'}
                </YBTag>
              </>
            }
            key="monitoring-tab"
            mountOnEnter={true}
            unmountOnExit={true}
            onExit={this.stripQueryParams}
          >
            <MonitoringTab
              universeUuid={currentUniverse.data.universeUUID}
              timezone={currentUser.data.timezone}
              showClassicMetrics={showClassicMetrics}
              showQueries={showQueries}
              showAdvancedMetrics={showAdvancedMetrics}
              showClusterLoad={showClusterLoad}
              showDatabases={showPerfAdvisor}
              registrationMode={universePaRegistrationStatus?.data?.mode}
              isPerfAdvisorPending={isPerfAdvisorPending}
              databasesEmptyState={databasesEmptyState}
              clusterLoadEmptyState={clusterLoadEmptyState}
              classicMetrics={
                <div className="universe-detail-content-container">
                  <CustomerMetricsPanel
                    customer={customer}
                    origin={'universe'}
                    width={width}
                    nodePrefixes={nodePrefixes}
                    isKubernetesUniverse={isKubernetesUniverse}
                    visibleModal={visibleModal}
                    featureFlags={featureFlags}
                    graph={graph}
                    provider={provider}
                  />
                </div>
              }
              queries={<QueriesViewer isLegacyPAEnabled={isLegacyPAEnabled} />}
            />
          </Tab.Pane>
        ),

        isNotHidden(currentCustomer.data.features, 'universes.details.recovery') && isDrEnabled && (
          <Tab.Pane
            eventKey={'recovery'}
            tabtitle="xCluster Disaster Recovery"
            key="recovery-tab"
            mountOnEnter={true}
            unmountOnExit={true}
          >
            <DrConfigList currentUniverseUuid={currentUniverse.data.universeUUID} />
          </Tab.Pane>
        ),
        isNotHidden(currentCustomer.data.features, 'universes.details.replication') && (
          <Tab.Pane
            eventKey={'replication'}
            tabtitle="xCluster Replication"
            key="replication-tab"
            mountOnEnter={true}
            unmountOnExit={true}
            disabled={isDisabled(currentCustomer.data.features, 'universes.details.replication')}
          >
            {featureFlags.released.enableXCluster || featureFlags.test.enableXCluster ? (
              <XClusterReplication currentUniverseUUID={currentUniverse.data.universeUUID} />
            ) : (
              <ReplicationContainer />
            )}
          </Tab.Pane>
        ),
        isNotHidden(currentCustomer.data.features, 'universes.details.tasks') && (
          <Tab.Pane
            eventKey={'tasks'}
            tabtitle="Tasks"
            key="tasks-tab"
            mountOnEnter={true}
            unmountOnExit={true}
            disabled={isDisabled(currentCustomer.data.features, 'universes.details.tasks')}
          >
            <UniverseTaskList
              universeUuid={currentUniverse.data.universeUUID}
              abortTask={this.props.abortTask}
              hideTaskAbortModal={this.props.hideTaskAbortModal}
              showTaskAbortModal={this.props.showTaskAbortModal}
              refreshUniverseData={this.getUniverseInfo}
              visibleModal={visibleModal}
            />
          </Tab.Pane>
        )
      ],
      //tabs relevant for non-imported universes only
      ...(isReadOnlyUniverse
        ? []
        : [
            isAuditLogEnabled && isYSQLEnabledInUniverse && !isV2EditUniverseUIEnabled && (
              <Tab.Pane
                eventKey={'db-audit-log'}
                tabtitle="Logs"
                key="db-audit-log-tab"
                mountOnEnter={true}
                unmountOnExit={true}
              >
                <AuditLog universeData={currentUniverse.data} universePaused={universePaused} />
              </Tab.Pane>
            ),
            isNotHidden(currentCustomer.data.features, 'universes.details.backups') && (
              <Tab.Pane
                eventKey={'backups'}
                tabtitle={<>Backups</>}
                key="backups-tab"
                mountOnEnter={true}
                unmountOnExit={true}
                disabled={isDisabled(currentCustomer.data.features, 'universes.details.backups')}
              >
                <UniverseLevelBackup />
              </Tab.Pane>
            ),
            (featureFlags.released.showReplicationSlots ||
              featureFlags.test.showReplicationSlots) && (
              <Tab.Pane
                eventKey={'replication-slots'}
                tabtitle="CDC"
                key="ReplicationSlots-tab"
                mountOnEnter={true}
                unmountOnExit={true}
              >
                <ReplicationSlotTable
                  universeUUID={currentUniverse.data.universeUUID}
                  nodePrefix={currentUniverse.data.universeDetails.nodePrefix}
                />
              </Tab.Pane>
            ),
            isNotHidden(currentCustomer.data.features, 'universes.details.health') && (
              <Tab.Pane
                eventKey={'health'}
                tabtitle="Health"
                key="health-tab"
                mountOnEnter={true}
                unmountOnExit={true}
                disabled={isDisabled(currentCustomer.data.features, 'universes.details.heath')}
              >
                <UniverseHealthCheckList
                  universe={universe}
                  currentCustomer={currentCustomer}
                  currentUser={currentUser}
                  closeModal={closeModal}
                  visibleModal={visibleModal}
                  isNodeAgentEnabled={isProviderNodeAgentEnabled && isNodeAgentClientEnabled}
                />
              </Tab.Pane>
            ),
            isV2EditUniverseUIEnabled && (
              <Tab.Pane
                eventKey="settings"
                key="settings-tab"
                tabtitle={<SettingsTabTitleWithPopover />}
                mountOnEnter={true}
                unmountOnExit={true}
              >
                <EditUniverse universeUUID={currentUniverse.data.universeUUID} />
              </Tab.Pane>
            )
          ])
    ].filter((element) => element);

    const currentBreadCrumb = (
      <div className="detail-label-small">
        <Link to="/universes">
          <YBLabelWithIcon>Universes</YBLabelWithIcon>
        </Link>
        <Link to={`/universes/${currentUniverse.data.universeUUID}`}>
          <YBLabelWithIcon icon="fa fa-angle-right fa-fw">
            {currentUniverse.data.name}
          </YBLabelWithIcon>
        </Link>
      </div>
    );

    const {
      data: {
        universeDetails: { nodeDetailsSet }
      }
    } = currentUniverse;

    /**
     * Handle the backup state toggle.
     * i.e open the confirmation model if backup is to be disabled.
     * else, Enable the backups.
     */
    const handleBackupToggle = () => {
      const takeBackups =
        currentUniverse.data.universeConfig &&
        currentUniverse.data.universeConfig?.takeBackups === 'true';
      takeBackups
        ? showToggleBackupModal()
        : updateBackupState(currentUniverse.data.universeUUID, !takeBackups);
    };

    const enableThirdpartyUpgrade =
      featureFlags.test['enableThirdpartyUpgrade'] ||
      featureFlags.released['enableThirdpartyUpgrade'];

    const isMKREnabled = featureFlags.test['enableMKR'] || featureFlags.released['enableMKR'];
    const isCACertRotationEnabled =
      !isKubernetesUniverse &&
      (featureFlags.test['enableCACertRotation'] || featureFlags.released['enableCACertRotation']);
    const actionMenuButtons = isNotHidden(
      currentCustomer.data.features,
      'universes.details.pageActions'
    ) && (
      <div className="page-action-buttons">
        {/* UNIVERSE EDIT */}
        <div className="universe-detail-btn-group">
          <UniverseConnectModal />

          <DropdownButton
            title="Actions"
            id="bg-nested-dropdown"
            pullRight
            open={this.state.actionsDropdownOpen}
            onToggle={(isOpen) => this.setState({ actionsDropdownOpen: isOpen })}
          >
            <MenuItemsContainer
              parentDropdownOpen={this.state.actionsDropdownOpen}
              fitSubmenuToContent
              mainMenu={(setActiveSubmenu) => (
                <>
                  {!universePaused && !isRollBackFeatureEnabled && (
                    <RbacValidator
                      isControl
                      accessRequiredOn={{
                        onResource: uuid,
                        ...ApiPermissionMap.MODIFY_UNIVERSE
                      }}
                    >
                      {withDisabledActionTooltip(
                        k8OperatorTooltipTitle,
                        <YBMenuItem
                          disabled={isUpgradeSoftwareDisabled}
                          onClick={showSoftwareUpgradesModal}
                          availability={getFeatureState(
                            currentCustomer.data.features,
                            'universes.details.overview.upgradeSoftware'
                          )}
                        >
                          <YBLabelWithIcon icon="fa fa-arrow-up fa-fw">
                            Upgrade Software
                          </YBLabelWithIcon>
                          {this.showUpgradeMarker() && (
                            <span className="badge badge-pill badge-red pull-right">
                              {updateAvailable}
                            </span>
                          )}
                        </YBMenuItem>
                      )}
                    </RbacValidator>
                  )}
                  {!universePaused && isRollBackFeatureEnabled && (
                    <RbacValidator
                      isControl
                      accessRequiredOn={{
                        onResource: uuid,
                        ...ApiPermissionMap.MODIFY_UNIVERSE
                      }}
                    >
                      {withDisabledActionTooltip(
                        k8OperatorTooltipTitle,
                        <YBMenuItem
                          disabled={isUpgradeDBDisabled}
                          onClick={showSoftwareUpgradesNewModal}
                          availability={getFeatureState(
                            currentCustomer.data.features,
                            'universes.details.overview.upgradeSoftware'
                          )}
                        >
                          <YBLabelWithIcon icon="fa fa-arrow-up fa-fw">
                            Upgrade Database Version
                          </YBLabelWithIcon>
                        </YBMenuItem>
                      )}
                    </RbacValidator>
                  )}
                  {!universePaused && isRollBackAllowed && isRollBackFeatureEnabled && (
                    <RbacValidator
                      isControl
                      accessRequiredOn={{
                        onResource: uuid,
                        ...ApiPermissionMap.MODIFY_UNIVERSE
                      }}
                    >
                      {withDisabledActionTooltip(
                        k8OperatorTooltipTitle,
                        <YBMenuItem
                          disabled={isRollBackUpgradeDisabled}
                          onClick={showRollbackModal}
                          availability={getFeatureState(
                            currentCustomer.data.features,
                            'universes.details.overview.upgradeSoftware'
                          )}
                        >
                          <YBLabelWithIcon>
                            <img
                              src={isUniverseStatusPending ? ClockRewindDisabled : ClockRewind}
                              height="16px"
                              width="16px"
                            />
                            &nbsp; Roll Back Upgrade
                          </YBLabelWithIcon>
                        </YBMenuItem>
                      )}
                    </RbacValidator>
                  )}
                  {!universePaused &&
                    isOsPatchingEnabled &&
                    isLinuxUpgradeSupportedByProvider && (
                      <RbacValidator
                        isControl
                        accessRequiredOn={{
                          onResource: uuid,
                          ...ApiPermissionMap.MODIFY_UNIVERSE
                        }}
                      >
                        {withDisabledActionTooltip(
                          k8OperatorTooltipTitle,
                          <YBMenuItem
                            disabled={isUpgradeLinuxDisabled}
                            onClick={showLinuxSoftwareUpgradeModal}
                            availability={getFeatureState(
                              currentCustomer.data.features,
                              'universes.details.overview.upgradeSoftware'
                            )}
                          >
                            <YBLabelWithIcon icon="fa fa-arrow-up fa-fw">
                              Upgrade Linux Version
                            </YBLabelWithIcon>
                          </YBMenuItem>
                        )}
                      </RbacValidator>
                    )}
                  {!universePaused &&
                    runtimeConfigs &&
                    !isOsPatchingEnabled &&
                    getPromiseState(runtimeConfigs).isSuccess() &&
                    runtimeConfigs.data.configEntries.find((c) => c.key === 'yb.upgrade.vmImage')
                      .value === 'true' && (
                      <RbacValidator
                        isControl
                        accessRequiredOn={{
                          onResource: uuid,
                          ...ApiPermissionMap.MODIFY_UNIVERSE
                        }}
                      >
                        {withDisabledActionTooltip(
                          k8OperatorTooltipTitle,
                          <YBMenuItem
                            disabled={isUpgradeVMImageDisabled}
                            onClick={showVMImageUpgradeModal}
                          >
                            <YBLabelWithIcon icon="fa fa-arrow-up fa-fw">
                              Upgrade VM Image
                            </YBLabelWithIcon>
                          </YBMenuItem>
                        )}
                      </RbacValidator>
                    )}
                  {!universePaused && !useSystemd && !isKubernetesUniverse && (
                    <RbacValidator
                      isControl
                      accessRequiredOn={{
                        onResource: uuid,
                        ...ApiPermissionMap.MODIFY_UNIVERSE
                      }}
                    >
                      {withDisabledActionTooltip(
                        k8OperatorTooltipTitle,
                        <YBMenuItem
                          disabled={isUpgradeToSystemdDisabled}
                          onClick={showUpgradeSystemdModal}
                          availability={getFeatureState(
                            currentCustomer.data.features,
                            'universes.details.overview.systemdUpgrade'
                          )}
                        >
                          <YBLabelWithIcon icon="fa fa-wrench fa-fw">
                            Upgrade To Systemd
                          </YBLabelWithIcon>
                        </YBMenuItem>
                      )}
                    </RbacValidator>
                  )}
                  {!universePaused && enableThirdpartyUpgrade && (
                    <RbacValidator
                      isControl
                      accessRequiredOn={{
                        onResource: uuid,
                        ...ApiPermissionMap.MODIFY_UNIVERSE
                      }}
                    >
                      {withDisabledActionTooltip(
                        k8OperatorTooltipTitle,
                        <YBMenuItem
                          disabled={isThirdPartySoftwareDisabled}
                          onClick={showThirdpartyUpgradeModal}
                          availability={getFeatureState(
                            currentCustomer.data.features,
                            'universes.details.overview.thirdpartyUpgrade'
                          )}
                        >
                          <YBLabelWithIcon icon="fa fa-wrench fa-fw">
                            Upgrade 3rd-party Software
                          </YBLabelWithIcon>
                        </YBMenuItem>
                      )}
                    </RbacValidator>
                  )}
                  {!isReadOnlyUniverse &&
                    !universePaused &&
                    !isV2EditUniverseUIEnabled &&
                    isNotHidden(
                      currentCustomer.data.features,
                      'universes.details.overview.editUniverse'
                    ) && (
                      <RbacValidator
                        isControl
                        accessRequiredOn={{
                          onResource: uuid,
                          ...ApiPermissionMap.GET_UNIVERSES_BY_ID
                        }}
                      >
                        {withDisabledActionTooltip(
                          editUniverseTooltipTitle,
                          <YBMenuItem
                            to={`/universes/${uuid}/edit/primary`}
                            availability={getFeatureState(
                              currentCustomer.data.features,
                              'universes.details.overview.editUniverse'
                            )}
                            disabled={isEditUniverseDisabled}
                          >
                            <YBLabelWithIcon icon="fa fa-pencil">Edit Universe</YBLabelWithIcon>
                          </YBMenuItem>
                        )}
                      </RbacValidator>
                    )}
                  {!isReadOnlyUniverse &&
                    !universePaused &&
                    isV2EditUniverseUIEnabled &&
                    isNotHidden(
                      currentCustomer.data.features,
                      'universes.details.overview.editUniverse'
                    ) && (
                      <>
                        <MenuItem divider />
                        <RbacValidator
                          isControl
                          accessRequiredOn={{
                            onResource: uuid,
                            ...ApiPermissionMap.GET_UNIVERSES_BY_ID
                          }}
                        >
                          {withDisabledActionTooltip(
                            editUniverseTooltipTitle,
                            <YBMenuItem
                              to={getEditUniverseSettingsRoute(uuid, EditUniverseTabs.PLACEMENT)}
                              availability={getFeatureState(
                                currentCustomer.data.features,
                                'universes.details.overview.editUniverse'
                              )}
                              disabled={isEditUniverseDisabled}
                              className="no-border-bottom"
                              onClick={() => this.setState({ actionsDropdownOpen: false })}
                            >
                              <YBLabelWithIcon
                                icon="fa fa-pencil"
                                className="menu-item-subtext-container"
                              >
                                Edit Universe Placement
                                <span className="menu-item-subtext">
                                  Regions, Availability Zones, and Nodes
                                </span>
                              </YBLabelWithIcon>
                            </YBMenuItem>
                          )}
                        </RbacValidator>
                        <RbacValidator
                          isControl
                          accessRequiredOn={{
                            onResource: uuid,
                            ...ApiPermissionMap.GET_UNIVERSES_BY_ID
                          }}
                        >
                          {withDisabledActionTooltip(
                            editUniverseTooltipTitle,
                            <YBMenuItem
                              to={getEditUniverseSettingsRoute(uuid, EditUniverseTabs.HARDWARE)}
                              availability={getFeatureState(
                                currentCustomer.data.features,
                                'universes.details.overview.editUniverse'
                              )}
                              disabled={isEditUniverseDisabled}
                              className="no-border-bottom"
                              onClick={() => this.setState({ actionsDropdownOpen: false })}
                            >
                              <YBLabelWithIcon
                                icon="fa fa-pencil"
                                className="menu-item-subtext-container"
                              >
                                Edit Hardware
                                <span className="menu-item-subtext">Instances and storage</span>
                              </YBLabelWithIcon>
                            </YBMenuItem>
                          )}
                        </RbacValidator>
                        <MenuItem divider />
                      </>
                    )}
                  {!universePaused && !this.isRRFlagsEnabled() && (
                    <RbacValidator
                      isControl
                      accessRequiredOn={{
                        onResource: uuid,
                        ...ApiPermissionMap.UPGRADE_UNIVERSE_GFLAGS
                      }}
                      overrideStyle={{ display: 'block' }}
                    >
                      {withDisabledActionTooltip(
                        editGFlagsTooltipTitle,
                        <YBMenuItem
                          disabled={isEditGFlagsDisabled}
                          onClick={showGFlagsModal}
                          availability={getFeatureState(
                            currentCustomer.data.features,
                            'universes.details.overview.editGFlags'
                          )}
                        >
                          <YBLabelWithIcon icon="fa fa-flag fa-fw">Edit Flags</YBLabelWithIcon>
                        </YBMenuItem>
                      )}
                    </RbacValidator>
                  )}
                  {!universePaused && this.isRRFlagsEnabled() && (
                    <RbacValidator
                      isControl
                      accessRequiredOn={{
                        onResource: uuid,
                        ...ApiPermissionMap.UPGRADE_UNIVERSE_GFLAGS
                      }}
                      overrideStyle={{ display: 'block' }}
                    >
                      {withDisabledActionTooltip(
                        editGFlagsTooltipTitle,
                        <YBMenuItem
                          disabled={isEditGFlagsDisabled}
                          onClick={showGFlagsNewModal}
                          availability={getFeatureState(
                            currentCustomer.data.features,
                            'universes.details.overview.editGFlags'
                          )}
                        >
                          <YBLabelWithIcon icon="fa fa-flag fa-fw">Edit Flags</YBLabelWithIcon>
                        </YBMenuItem>
                      )}
                    </RbacValidator>
                  )}
                  {!universePaused && isKubernetesUniverse && (
                    <RbacValidator
                      isControl
                      accessRequiredOn={{
                        onResource: uuid,
                        ...ApiPermissionMap.MODIFY_UNIVERSE
                      }}
                    >
                      {withDisabledActionTooltip(
                        k8OperatorTooltipTitle,
                        <YBMenuItem
                          disabled={isEditK8Overrides}
                          onClick={
                            showHelmOverridesModal ||
                            isActionFrozen(allowedTasks, UNIVERSE_TASKS.EDIT_KUBERNETES_OVERRIDES)
                          }
                        >
                          <YBLabelWithIcon icon="fa fa-pencil-square">
                            Edit Kubernetes Overrides
                          </YBLabelWithIcon>
                        </YBMenuItem>
                      )}
                    </RbacValidator>
                  )}
                  {!universePaused && (
                    <RbacValidator
                      isControl
                      accessRequiredOn={{
                        onResource: uuid,
                        ...ApiPermissionMap.MODIFY_UNIVERSE
                      }}
                    >
                      {withDisabledActionTooltip(
                        k8OperatorTooltipTitle,
                        <YBMenuItem
                          disabled={isRollingRestartDisabled}
                          onClick={showRollingRestartModal}
                          availability={getFeatureState(
                            currentCustomer.data.features,
                            'universes.details.overview.restartUniverse'
                          )}
                        >
                          <YBLabelWithIcon icon="fa fa-refresh fa-fw">
                            Initiate Rolling Restart
                          </YBLabelWithIcon>
                        </YBMenuItem>
                      )}
                    </RbacValidator>
                  )}

                  {!isReadOnlyUniverse &&
                    !universePaused &&
                    !(isV2EditUniverseUIEnabled && hasReadReplica) && (
                    <RbacValidator
                      isControl
                      accessRequiredOn={{
                        onResource: uuid,
                        ...(hasReadReplica
                          ? ApiPermissionMap.GET_UNIVERSES_BY_ID
                          : ApiPermissionMap.CREATE_READ_REPLICA)
                      }}
                    >
                      {withDisabledActionTooltip(
                        readReplicaTooltipTitle,
                        <YBMenuItem
                          disabled={isReadReplicaDisabled}
                          to={
                            isV2EditUniverseUIEnabled
                              ? getAddReadReplicaRoute(uuid)
                              : this.isNewUIEnabled()
                                ? `/universes/${uuid}/${hasReadReplica ? 'edit' : 'create'}/async`
                                : `/universes/${uuid}/edit/async`
                          }
                          availability={getFeatureState(
                            currentCustomer.data.features,
                            'universes.details.overview.readReplica'
                          )}
                        >
                          <YBLabelWithIcon icon="fa fa-copy fa-fw">
                            {hasReadReplica ? 'Edit' : 'Add'} Read Replica
                          </YBLabelWithIcon>
                        </YBMenuItem>
                      )}
                    </RbacValidator>
                  )}
                  {!universePaused && (
                    <RbacValidator
                      isControl
                      accessRequiredOn={{
                        onResource: uuid,
                        ...ApiPermissionMap.GET_UNIVERSES_BY_ID
                      }}
                    >
                      <UniverseAppsModal
                        currentUniverse={currentUniverse.data}
                        modal={modal}
                        closeModal={closeModal}
                        button={
                          <YBMenuItem
                            disabled={isSampleAppsDisabled}
                            onClick={showRunSampleAppsModal}
                          >
                            <YBLabelWithIcon icon="fa fa-terminal">Run Sample Apps</YBLabelWithIcon>
                          </YBMenuItem>
                        }
                      />
                    </RbacValidator>
                  )}
                  <YBMenuItem onClick={() => setActiveSubmenu(ActionMenu.MORE)}>
                    <YBLabelWithIcon icon="fa fa-gear">More</YBLabelWithIcon>
                    <span className="pull-right">
                      <i className="fa fa-chevron-right submenu-icon" />
                    </span>
                  </YBMenuItem>
                  {(featureFlags.test['supportBundle'] || featureFlags.released['supportBundle']) &&
                    !universePaused && (
                      <>
                        <MenuItem divider />
                        <RbacValidator
                          isControl
                          accessRequiredOn={{
                            onResource: uuid,
                            ...ApiPermissionMap.GET_SUPPORT_BUNDLE
                          }}
                        >
                          <YBMenuItem
                            onClick={showSupportBundleModal}
                            disabled={isSupportBundleDisabled}
                          >
                            <YBLabelWithIcon icon="fa fa-file-archive-o">
                              Support Bundles
                            </YBLabelWithIcon>
                          </YBMenuItem>
                        </RbacValidator>
                      </>
                    )}

                  <MenuItem divider />

                  {isPausableUniverse(currentUniverse?.data) &&
                    (featureFlags.test['pausedUniverse'] ||
                      featureFlags.released['pausedUniverse']) && (
                      <RbacValidator
                        isControl
                        accessRequiredOn={{
                          onResource: uuid,
                          ...ApiPermissionMap.RESUME_UNIVERSE
                        }}
                      >
                        {withDisabledActionTooltip(
                          k8OperatorTooltipTitle,
                          <YBMenuItem
                            onClick={showToggleUniverseStateModal}
                            availability={getFeatureState(
                              currentCustomer.data.features,
                              'universes.details.overview.pausedUniverse'
                            )}
                            disabled={isPauseUniverseDisabled}
                          >
                            <YBLabelWithIcon
                              icon={universePaused ? 'fa fa-play-circle-o' : 'fa fa-pause-circle-o'}
                            >
                              {universePaused ? 'Resume Universe' : 'Pause Universe'}
                            </YBLabelWithIcon>
                          </YBMenuItem>
                        )}
                      </RbacValidator>
                    )}
                  <RbacValidator
                    isControl
                    accessRequiredOn={{
                      onResource: uuid,
                      ...ApiPermissionMap.DELETE_UNIVERSE
                    }}
                  >
                    {withDisabledActionTooltip(
                      k8OperatorTooltipTitle,
                      <YBMenuItem
                        onClick={showDeleteUniverseModal}
                        availability={getFeatureState(
                          currentCustomer.data.features,
                          'universes.details.overview.deleteUniverse'
                        )}
                        disabled={isDeleteUniverseDisabled}
                      >
                        <YBLabelWithIcon icon="fa fa-trash-o fa-fw">
                          Delete Universe
                        </YBLabelWithIcon>
                      </YBMenuItem>
                    )}
                  </RbacValidator>
                </>
              )}
              subMenus={{
                [ActionMenu.MORE]: (setActiveSubmenu) => (
                  <>
                    <MenuItem eventKey="back" onSelect={() => setActiveSubmenu(null)}>
                      <YBMenuItemLabel
                        label="Back"
                        preLabelElement={<i className="fa fa-chevron-left fa-fw" />}
                      />
                    </MenuItem>
                    {!universePaused && isConfigureYSQLEnabled && (
                      <RbacValidator
                        accessRequiredOn={{
                          onResource: uuid,
                          ...ApiPermissionMap.UNIVERSE_CONFIGURE_YSQL
                        }}
                        isControl
                      >
                        {withDisabledActionTooltip(
                          k8OperatorTooltipTitle,
                          <YBMenuItem
                            disabled={isYSQLConfigDisabled}
                            onClick={showEnableYSQLModal}
                            availability={getFeatureState(
                              currentCustomer.data.features,
                              'universes.details.overview.editUniverse'
                            )}
                          >
                            <YBLabelWithIcon icon="fa fa-database fa-fw">
                              Edit YSQL Configuration
                            </YBLabelWithIcon>
                          </YBMenuItem>
                        )}
                      </RbacValidator>
                    )}
                    {!universePaused && isConfigureYCQLEnabled && (
                      <RbacValidator
                        accessRequiredOn={{
                          onResource: uuid,
                          ...ApiPermissionMap.UNIVERSE_CONFIGURE_YCQL
                        }}
                        isControl
                      >
                        {withDisabledActionTooltip(
                          k8OperatorTooltipTitle,
                          <YBMenuItem
                            disabled={isYCQLConfigDisabled}
                            onClick={showEnableYCQLModal}
                            availability={getFeatureState(
                              currentCustomer.data.features,
                              'universes.details.overview.editUniverse'
                            )}
                          >
                            <YBLabelWithIcon icon="fa fa-database fa-fw">
                              Edit YCQL Configuration
                            </YBLabelWithIcon>
                          </YBMenuItem>
                        )}
                      </RbacValidator>
                    )}
                    {!universePaused && isPGCompatibilitySupported && (
                      <RbacValidator
                        accessRequiredOn={{
                          onResource: uuid,
                          ...ApiPermissionMap.UPGRADE_UNIVERSE_GFLAGS
                        }}
                        isControl
                      >
                        {withDisabledActionTooltip(
                          editGFlagsTooltipTitle,
                          <YBMenuItem
                            disabled={isEditGFlagsDisabled}
                            onClick={showPGCompatibilityModal}
                            availability={getFeatureState(
                              currentCustomer.data.features,
                              'universes.details.overview.editGFlags'
                            )}
                          >
                            <YBLabelWithIcon>
                              <img
                                src={isUniverseStatusPending ? PGDisabled : PGIcon}
                                height="16px"
                                width="16px"
                              />
                              &nbsp; Edit Postgres Compatibility
                            </YBLabelWithIcon>
                          </YBMenuItem>
                        )}
                      </RbacValidator>
                    )}
                    {!universePaused &&
                      isConnectionPoolEnabled &&
                      isConfigureYSQLEnabled &&
                      isYSQLEnabledInUniverse &&
                      isVersionConPoolSupported && (
                        <RbacValidator
                          accessRequiredOn={{
                            onResource: uuid,
                            ...ApiPermissionMap.UNIVERSE_CONFIGURE_YSQL
                          }}
                          isControl
                        >
                          {withDisabledActionTooltip(
                            k8OperatorTooltipTitle,
                            <YBMenuItem
                              disabled={isYSQLConfigDisabled}
                              onClick={showConnectionPoolModal}
                              availability={getFeatureState(
                                currentCustomer.data.features,
                                'universes.details.overview.editUniverse'
                              )}
                            >
                              <YBLabelWithIcon>
                                <img
                                  src={
                                    isUniverseStatusPending
                                      ? ConnectionPoolDisabled
                                      : ConnectionPoolIcon
                                  }
                                  height="16px"
                                  width="16px"
                                />
                                &nbsp; Edit Connection Pooling
                              </YBLabelWithIcon>
                            </YBMenuItem>
                          )}
                        </RbacValidator>
                      )}
                    {!universePaused &&
                      isMultiTenancyRuntimeEnabled &&
                      isConfigureYSQLEnabled &&
                      isYSQLEnabledInUniverse &&
                      !isYCQLEnabledInUniverse &&
                      !isKubernetesUniverse && (
                        <RbacValidator
                          accessRequiredOn={{
                            onResource: uuid,
                            ...ApiPermissionMap.UNIVERSE_CONFIGURE_YSQL
                          }}
                          isControl
                        >
                          {withDisabledActionTooltip(
                            k8OperatorTooltipTitle,
                            <YBMenuItem
                              disabled={isYSQLConfigDisabled}
                              onClick={showMultiTenancyModal}
                              availability={getFeatureState(
                                currentCustomer.data.features,
                                'universes.details.overview.editUniverse'
                              )}
                            >
                              <YBLabelWithIcon icon="fa fa-sliders fa-fw">
                                Edit multi-tenancy (QoS)
                              </YBLabelWithIcon>
                            </YBMenuItem>
                          )}
                        </RbacValidator>
                      )}
                    {!universePaused && isCrossCloudFederationAvailable && (
                      <RbacValidator
                        accessRequiredOn={{
                          onResource: uuid,
                          ...ApiPermissionMap.MANAGE_CROSS_CLOUD_FEDERATION
                        }}
                        isControl
                      >
                        {withDisabledActionTooltip(
                          k8OperatorTooltipTitle,
                          <YBMenuItem
                            disabled={isUniverseStatusPending || isK8ActionsDisabled}
                            onClick={showCrossCloudFederationModal}
                          >
                            <YBLabelWithIcon icon="fa fa-cloud fa-fw">
                              {i18n.t('universeActions.crossCloudFederation.menuLabel')}
                            </YBLabelWithIcon>
                          </YBMenuItem>
                        )}
                      </RbacValidator>
                    )}
                    {!universePaused && (
                      <RbacValidator
                        isControl
                        accessRequiredOn={{
                          onResource: uuid,
                          ...ApiPermissionMap.GET_UNIVERSES_BY_ID
                        }}
                      >
                        {withDisabledActionTooltip(
                          k8OperatorTooltipTitle,
                          <YBMenuItem
                            disabled={isEditSecurityDisabled}
                            onClick={() => setActiveSubmenu(ActionMenu.SECURITY)}
                            availability={getFeatureState(
                              currentCustomer.data.features,
                              'universes.details.overview.manageEncryption'
                            )}
                          >
                            <YBLabelWithIcon icon="fa fa-key fa-fw">Edit Security</YBLabelWithIcon>
                            <span className="pull-right">
                              <i className="fa fa-chevron-right submenu-icon" />
                            </span>
                          </YBMenuItem>
                        )}
                      </RbacValidator>
                    )}
                    {!isReadOnlyUniverse && !universePaused && !isKubernetesUniverse && (
                      <RbacValidator
                        isControl
                        accessRequiredOn={{
                          onResource: uuid,
                          ...ApiPermissionMap.INSTALL_NODE_AGENT
                        }}
                      >
                        <YBMenuItem
                          disabled={isInstallNodeAgentDisabled}
                          onClick={showInstallNodeAgentModal}
                        >
                          <YBLabelWithIcon icon="fa fa-plus">
                            {isNodeAgentMissing ? 'Install Node Agent' : 'Reinstall Node Agent'}
                          </YBLabelWithIcon>
                        </YBMenuItem>
                      </RbacValidator>
                    )}
                    {!isReadOnlyUniverse &&
                      !universePaused &&
                      !isKubernetesUniverse &&
                      !isNodeAgentMissing && (
                        <RbacValidator
                          isControl
                          accessRequiredOn={{
                            onResource: uuid,
                            ...ApiPermissionMap.UPGRADE_NODE_AGENT
                          }}
                        >
                          <YBMenuItem
                            disabled={isUpdateNodeAgentCertDisabled}
                            onClick={showUpdateNodeAgentModal}
                          >
                            <YBLabelWithIcon icon="fa fa-refresh">
                              Update Node Agent Certificate
                            </YBLabelWithIcon>
                          </YBMenuItem>
                        </RbacValidator>
                      )}
                    {!isReadOnlyUniverse &&
                      !universePaused &&
                      !isKubernetesUniverse &&
                      !onPremWithoutSudoAccess && (
                        <RbacValidator
                          isControl
                          accessRequiredOn={{
                            onResource: uuid,
                            ...ApiPermissionMap.UPGRADE_UNIVERSE_PROVISION_NODES
                          }}
                        >
                          <YBMenuItem
                            disabled={isReprovisionNodesWithYnpDisabled}
                            onClick={showReprovisionNodesWithYnpModal}
                          >
                            <YBLabelWithIcon icon="fa fa-refresh">
                              Reprovision Universe Nodes
                            </YBLabelWithIcon>
                          </YBMenuItem>
                        </RbacValidator>
                      )}
                    {!universePaused && (
                      <RbacValidator
                        isControl
                        accessRequiredOn={{
                          onResource: uuid,
                          ...ApiPermissionMap.MODIFY_UNIVERSE
                        }}
                      >
                        {withDisabledActionTooltip(
                          k8OperatorTooltipTitle,
                          <YBMenuItem
                            disabled={isBackupsDisabled}
                            onClick={handleBackupToggle}
                            availability={getFeatureState(
                              currentCustomer.data.features,
                              'universes.backup'
                            )}
                          >
                            <YBLabelWithIcon
                              icon={
                                currentUniverse.data.universeConfig.takeBackups === 'true'
                                  ? 'fa fa-pause'
                                  : 'fa fa-play'
                              }
                            >
                              {currentUniverse.data.universeConfig &&
                              currentUniverse.data.universeConfig.takeBackups === 'true'
                                ? 'Disable Backup'
                                : 'Enable Backup'}
                            </YBLabelWithIcon>
                          </YBMenuItem>
                        )}
                      </RbacValidator>
                    )}
                    {!universePaused &&
                      isPACollectorEnabled &&
                      ybaToPaServiceDetails?.data?.length > 0 && (
                        <RbacValidator
                          isControl
                          accessRequiredOn={{
                            onResource: uuid,
                            ...(isUniverseRegisteredToPa
                              ? ApiPermissionMap.UNREGISTER_UNIVERSE_FROM_PERF_ADVISOR
                              : ApiPermissionMap.REGISTER_UNIVERSE_TO_PERF_ADVISOR)
                          }}
                        >
                          <YBMenuItem
                            disabled={isPerfMonitoringDisabled}
                            onClick={showEnablePerfAdvisorModal}
                          >
                            <YBLabelWithIcon
                              icon={
                                isUniverseRegisteredToPa
                                  ? 'fa fa-trash-o fa-fw'
                                  : 'fa fa-plus fa-fw'
                              }
                            >
                              {isUniverseRegisteredToPa
                                ? 'Disable Performance Monitoring'
                                : 'Enable Performance Monitoring'}
                            </YBLabelWithIcon>
                          </YBMenuItem>
                        </RbacValidator>
                      )}
                    {(isEmbeddedPAEnabled || isPaOnlineModeEnabled) &&
                      !universePaused &&
                      isUniverseRegisteredToPa && (
                        <RbacValidator
                          isControl
                          accessRequiredOn={{
                            onResource: uuid,
                            ...ApiPermissionMap.REGISTER_UNIVERSE_TO_PERF_ADVISOR
                          }}
                        >
                          <YBMenuItem
                            disabled={isEditPerfMonitoringDisabled}
                            onClick={showEditPerfAdvisorModal}
                          >
                            <YBLabelWithIcon icon="fa fa-pencil fa-fw">
                              Edit Performance Monitoring
                            </YBLabelWithIcon>
                          </YBMenuItem>
                        </RbacValidator>
                      )}
                    <RbacValidator
                      isControl
                      accessRequiredOn={{
                        onResource: uuid,
                        ...ApiPermissionMap.DELETE_UNIVERSE
                      }}
                    >
                      {withDisabledActionTooltip(
                        k8OperatorTooltipTitle,
                        <YBMenuItem
                          onClick={showForceDeleteUniverseModal}
                          availability={getFeatureState(
                            currentCustomer.data.features,
                            'universes.details.overview.deleteUniverse'
                          )}
                          disabled={isDeleteUniverseDisabled}
                        >
                          <YBLabelWithIcon icon="fa fa-trash-o fa-fw">
                            Force Delete Universe
                          </YBLabelWithIcon>
                        </YBMenuItem>
                      )}
                    </RbacValidator>
                  </>
                ),
                [ActionMenu.SECURITY]: (setActiveSubmenu) => (
                  <>
                    <SecurityMenu
                      backToMainMenu={() => setActiveSubmenu(ActionMenu.MORE)}
                      allowedTasks={allowedTasks}
                      showTLSConfigurationModal={showTLSConfigurationModal}
                      editTLSAvailability={editTLSAvailability}
                      showManageKeyModal={showManageKeyModal}
                      manageKeyAvailability={manageKeyAvailability}
                    />
                  </>
                )
              }}
            />
          </DropdownButton>
        </div>
      </div>
    );
    return (
      <Grid id="page-wrapper" fluid={true} className={`universe-details universe-details-new`}>
        {showAlert && (
          <Alert bsStyle={alertType} onDismiss={this.closeAlert}>
            <h4>{alertType === 'success' ? 'Success' : 'Error'}</h4>
            <p>{alertMessage}</p>
          </Alert>
        )}
        {/* UNIVERSE NAME */}
        {currentBreadCrumb}
        <div className="universe-detail-status-container">
          <h2>
            <a href={`/universes/${currentUniverse.data.universeUUID}`}>
              {currentUniverse.data.name}
            </a>
          </h2>
          {universeStatus?.state === UniverseState.PAUSED && (
            <div className="status-container paused">
              <PausedIcon width={24} height={24} />
              {universeStatus.state.text && <span>{universeStatus.state.text}</span>}
            </div>
          )}
        </div>
        <TaskDetailBanner universeUUID={currentUniverse.data.universeUUID} />
        <RollingUpgradeFormContainer
          modalVisible={
            showModal &&
            (visibleModal === 'gFlagsModal' ||
              visibleModal === 'softwareUpgradesModal' ||
              visibleModal === 'vmImageUpgradeModal' ||
              // (visibleModal === 'tlsConfigurationModal' && !isCACertRotationEnabled) ||
              visibleModal === 'rollingRestart' ||
              visibleModal === 'thirdpartyUpgradeModal' ||
              visibleModal === 'systemdUpgrade')
          }
          onHide={closeModal}
        />
        <EditGflagsModal
          open={showModal && visibleModal === 'gFlagsNewModal'}
          onClose={() => {
            closeModal();
            this.props.fetchCustomerTasks();
            this.props.getUniverseInfo(currentUniverse.data.universeUUID);
          }}
          isGFlagMultilineConfEnabled={isGFlagMultilineConfEnabled}
          isNonRestartGFlagUpgradeOptionEnabled={isNonRestartGFlagUpgradeOptionEnabled}
          universeData={currentUniverse.data}
        />
        <UpgradeLinuxVersionModal
          visible={showModal && visibleModal === 'linuxVersionUpgradeModal'}
          onHide={() => {
            closeModal();
          }}
          universeData={currentUniverse.data}
        />
        {showModal &&
          visibleModal === 'softwareUpgradesNewModal' &&
          (isCanaryUpgradeEnabled ? (
            <DbUpgradeModal
              universeUuid={currentUniverse.data.universeUUID}
              modalProps={{
                open: showModal && visibleModal === 'softwareUpgradesNewModal',
                onClose: () => {
                  closeModal();
                  this.props.fetchCustomerTasks();
                  this.props.getUniverseInfo(currentUniverse.data.universeUUID);
                }
              }}
            />
          ) : (
            <LegacyDbUpgradeModal
              open={showModal && visibleModal === 'softwareUpgradesNewModal'}
              onClose={() => {
                closeModal();
                this.props.fetchCustomerTasks();
                this.props.getUniverseInfo(currentUniverse.data.universeUUID);
              }}
              universeData={currentUniverse.data}
            />
          ))}

        {showModal &&
          visibleModal === 'rollbackModal' &&
          (isCanaryUpgradeEnabled ? (
            <DbUpgradeRollBackModal
              modalProps={{
                open: showModal && visibleModal === 'rollbackModal',
                onClose: () => {
                  closeModal();
                  this.props.fetchCustomerTasks();
                  this.props.getUniverseInfo(currentUniverse.data.universeUUID);
                }
              }}
              universeUuid={currentUniverse.data.universeUUID}
            />
          ) : (
            <DBRollbackModal
              open={showModal && visibleModal === 'rollbackModal'}
              onClose={() => {
                closeModal();
                this.props.fetchCustomerTasks();
                this.props.getUniverseInfo(currentUniverse.data.universeUUID);
              }}
              universeData={currentUniverse.data}
            />
          ))}

        <DeleteUniverseContainer
          visible={showModal && visibleModal === 'deleteUniverseModal'}
          onHide={closeModal}
          title="Delete Universe: "
          body="Are you sure you want to delete the universe? You will lose all your data!"
          type="primary"
          showForceDelete={false}
          showDeleteBackups={false}
        />

        <DeleteUniverseContainer
          visible={showModal && visibleModal === 'forceDeleteUniverseModal'}
          onHide={closeModal}
          title="Force Delete Universe: "
          body="Are you sure you want to force delete the universe? You will lose all your data!"
          type="primary"
          showForceDelete={true}
          showDeleteBackups={true}
        />

        <ToggleUniverseStateContainer
          visible={showModal && visibleModal === 'toggleUniverseStateForm'}
          onHide={closeModal}
          title={`${!universePaused ? 'Pause' : 'Resume'} Universe: `}
          type="primary"
          universePaused={universePaused}
        />
        <ToggleBackupStateContainer
          visible={showModal && visibleModal === 'toggleBackupModalForm'}
          onHide={closeModal}
          universe={currentUniverse.data}
          type="primary"
        />
        {showModal && visibleModal === 'tlsConfigurationModal' && (
          <EncryptionInTransit
            open={showModal && visibleModal === 'tlsConfigurationModal'}
            onClose={() => {
              closeModal();
              this.props.getUniverseInfo(currentUniverse.data.universeUUID);
              this.props.fetchCustomerTasks();
            }}
            universe={currentUniverse.data}
            isItKubernetesUniverse={isKubernetesUniverse}
          />
        )}
        {isMKREnabled ? (
          <EncryptionAtRest
            open={showModal && visibleModal === 'manageKeyModal'}
            onClose={() => {
              closeModal();
              this.props.fetchCustomerTasks();
              this.props.getUniverseInfo(currentUniverse.data.universeUUID);
            }}
            universeDetails={currentUniverse.data}
          />
        ) : (
          <EncryptionKeyModalContainer
            modalVisible={showModal && visibleModal === 'manageKeyModal'}
            onHide={closeModal}
            handleSubmitKey={this.handleSubmitManageKey}
            currentUniverse={currentUniverse}
            name={currentUniverse.data.name}
            uuid={currentUniverse.data.universeUUID}
          />
        )}

        <EnableYSQLModal
          open={showModal && visibleModal === 'enableYSQLModal'}
          onClose={() => {
            closeModal();
            this.props.fetchCustomerTasks();
            this.props.getUniverseInfo(currentUniverse.data.universeUUID);
          }}
          enforceAuth={isAuthEnforced}
          universeData={currentUniverse.data}
        />

        <EnableYCQLModal
          open={showModal && visibleModal === 'enableYCQLModal'}
          onClose={() => {
            closeModal();
            this.props.fetchCustomerTasks();
            this.props.getUniverseInfo(currentUniverse.data.universeUUID);
          }}
          enforceAuth={isAuthEnforced}
          universeData={currentUniverse.data}
          isItKubernetesUniverse={isKubernetesUniverse}
        />
        <EnablePerfAdvisorModal
          open={
            showModal &&
            ['enablePerfAdvisorModal', 'editPerfAdvisorModal'].includes(visibleModal)
          }
          paModalIntention={
            visibleModal === 'editPerfAdvisorModal'
              ? PerfAdvisorModalIntention.EDIT_PA_COLLECTOR
              : PerfAdvisorModalIntention.ENABLE_OR_DISABLE_PA_COLLECTOR
          }
          onClose={() => {
            closeModal();
            if (isNonEmptyArray(ybaToPaServiceDetails?.data)) {
              this.props.getUniversePaRegistrationStatus(currentUniverse.data.universeUUID);
            }
          }}
          isEmbeddedPAEnabled={isEmbeddedPAEnabled}
          isPaOnlineModeEnabled={isPaOnlineModeEnabled}
          paUuid={ybaToPaServiceDetails?.data?.[0]?.uuid}
          universeData={currentUniverse.data}
          perfAdvisorStatus={universePaRegistrationStatus}
        />
        {showModal &&
          ['enablePerfMonitoringFeatureModal', 'enableAdvancedObservabilityFeatureModal'].includes(
            visibleModal
          ) && (
            <EnableMonitoringFeatureModal
              open
              feature={
                visibleModal === 'enableAdvancedObservabilityFeatureModal'
                  ? MonitoringFeature.ADVANCED_OBSERVABILITY
                  : MonitoringFeature.PERF_MONITORING
              }
              universeUuid={currentUniverse.data.universeUUID}
              universeName={currentUniverse.data.name}
              paUuid={ybaToPaServiceDetails?.data?.[0]?.uuid}
              onClose={closeModal}
              onLevelApplied={this.onPerfMonitoringLevelApplied}
            />
          )}

        <EditPGCompatibilityModal
          open={showModal && visibleModal === 'enablePGCompatibility'}
          onClose={() => {
            closeModal();
            this.props.fetchCustomerTasks();
            this.props.getUniverseInfo(currentUniverse.data.universeUUID);
          }}
          universeData={currentUniverse.data}
        />

        <EditConnectionPoolModal
          open={showModal && visibleModal === 'enableConnectionPooling'}
          onClose={() => {
            closeModal();
            this.props.fetchCustomerTasks();
            this.props.getUniverseInfo(currentUniverse.data.universeUUID);
          }}
          universeData={currentUniverse.data}
          isItKubernetesUniverse={isKubernetesUniverse}
        />

        <EditMultiTenancyModal
          open={showModal && visibleModal === 'enableMultiTenancy'}
          onClose={() => {
            closeModal();
            this.props.fetchCustomerTasks();
            this.props.getUniverseInfo(currentUniverse.data.universeUUID);
          }}
          universeData={currentUniverse.data}
        />

        {/* Mounted only while open so the toggle re-reads federationConfigured each time. */}
        {showModal && visibleModal === 'crossCloudFederationModal' && (
          <CrossCloudFederationModal
            open
            onClose={() => {
              closeModal();
              this.props.fetchCustomerTasks();
              this.props.getUniverseInfo(currentUniverse.data.universeUUID);
            }}
            universeData={currentUniverse.data}
            provider={provider}
          />
        )}

        <InstallNodeAgentModal
          modalProps={{
            open: showModal && visibleModal === 'installNodeAgentModal',
            onClose: () => {
              closeModal();
              this.props.fetchCustomerTasks();
              this.props.getUniverseInfo(currentUniverse.data.universeUUID);
            }
          }}
          universeUuid={currentUniverse.data.universeUUID}
          isUniverseAction={true}
          isReinstall={!isNodeAgentMissing}
        />

        <UpdateNodeAgentModal
          modalProps={{
            open: showModal && visibleModal === 'updateNodeAgentModal',
            onClose: () => {
              closeModal();
              this.props.fetchCustomerTasks();
              this.props.getUniverseInfo(currentUniverse.data.universeUUID);
            }
          }}
          universeUuid={currentUniverse.data.universeUUID}
          isUniverseAction={true}
        />

        <ReprovisionNodesWithYnpModal
          modalProps={{
            open: showModal && visibleModal === 'reprovisionNodesWithYnpModal',
            onClose: () => {
              closeModal();
              this.props.fetchCustomerTasks();
              this.props.getUniverseInfo(currentUniverse.data.universeUUID);
            }
          }}
          universeUuid={currentUniverse.data.universeUUID}
        />

        {showModal && visibleModal === 'supportBundleModal' && (
          <UniverseSupportBundleModal
            currentUniverse={currentUniverse.data}
            closeModal={closeModal}
          />
        )}
        {isSupportBundleRedesignEnabled(runtimeConfigs?.data?.configEntries) && (
          <SupportBundleReadyWatcher
            universeUuid={currentUniverse.data.universeUUID}
            universeNodeCount={currentUniverse.data.universeDetails?.nodeDetailsSet?.length ?? 0}
          />
        )}

        <Measure onMeasure={this.onResize.bind(this)}>
          <YBTabsWithLinksPanel
            defaultTab={defaultTab}
            activeTab={activeTab}
            routePrefix={`/universes/${currentUniverse.data.universeUUID}/`}
            id={'universe-tab-panel'}
            className={`universe-detail${
              activeTab === 'settings' ? ' universe-detail-settings' : ''
            }${activeTab === 'monitoring' ? ' universe-detail-monitoring' : ''}`}
          >
            {[...tabElements, <div title={actionMenuButtons} />]}
          </YBTabsWithLinksPanel>
        </Measure>
        <SameFeaturesNewHomeModal
          open={
            isTourProgressReady() &&
            // Wait for the flag so the modal does not open as one variant and switch to the other.
            isV2EditUniverseUIEnabled !== undefined &&
            this.state.showSameFeaturesModal &&
            (showAuditLogSection ||
              ((showClassicMetrics || showQueries) &&
                !isTourStepDismissed(TourStep.MonitoringMoved)))
          }
          showAuditLogSection={showAuditLogSection}
          showMetrics={showClassicMetrics}
          showQueries={showQueries}
          onClose={() => {
            if (showAuditLogSection) {
              dismissTourStep(TourStep.BeforeProceed);
            }
            dismissTourStep(TourStep.MonitoringMoved);
            this.setState({ showSameFeaturesModal: false });
          }}
        />
      </Grid>
    );
  }
}

export default withRouter(mouseTrap(UniverseDetail));
