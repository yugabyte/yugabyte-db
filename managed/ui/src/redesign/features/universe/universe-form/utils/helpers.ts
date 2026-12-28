import _, { omit } from 'lodash';
import { browserHistory } from 'react-router';
import { toast } from 'react-toastify';
import {
  CloudType,
  ClusterType,
  Cluster,
  UniverseDetails,
  UniverseConfigure,
  UniverseFormData,
  UserIntent,
  Gflag,
  DEFAULT_FORM_DATA,
  InstanceTag,
  InstanceTags,
  MasterPlacementMode,
  NodeDetails,
  CommunicationPorts,
  K8sEncryptionOption
} from './dto';
import { UniverseFormContextState } from '../UniverseFormContainer';
import { showTaskInDrawer } from '../../../../../actions/tasks';
import {
  ASYNC_FIELDS,
  PRIMARY_FIELDS,
  INHERITED_FIELDS_FROM_PRIMARY,
  TOAST_AUTO_DISMISS_INTERVAL
} from './constants';
import {
  clampMultiTenancyQosMaxDbCpuPercent,
  clampMultiTenancyQosMaxDbCount,
  MULTI_TENANCY_QOS_MAX_DB_CPU_PERCENT_FALLBACK,
  MULTI_TENANCY_QOS_MAX_DB_COUNT_FALLBACK
} from '../../universe-actions/edit-multi-tenancy/multiTenancyQosDbCount';
import { api } from './api';
import { getPlacementsFromCluster } from '../form/fields/PlacementsField/PlacementsFieldHelper';
import { isDefinedNotNull } from '@app/utils/ObjectUtils';
import {
  compareYBSoftwareVersions,
  isVersionStable
} from '../../../../../utils/universeUtilsTyped';
import {
  GFLAG_GROUPS,
  MIN_PG_SUPPORTED_PREVIEW_VERSION,
  MIN_PG_SUPPORTED_STABLE_VERSION,
  CONNECTION_POOL_SUPPORTED_PREV_VERSION,
  CONNECTION_POOL_SUPPORTED_STABLE_VERSION
} from '../../../../helpers/constants';
import { YBProvider } from '../../../../../components/configRedesign/providerRedesign/types';
import { ProviderCode } from '../../../../../components/configRedesign/providerRedesign/constants';

export const transitToUniverse = (universeUUID?: string) =>
  universeUUID
    ? browserHistory.push(`/universes/${universeUUID}/tasks`)
    : browserHistory.push(`/universes`);

export const getClusterByType = (universeData: UniverseDetails, clusterType: ClusterType) =>
  universeData?.clusters?.find((cluster) => cluster.clusterType === clusterType);

export const getPrimaryCluster = (universeData: UniverseDetails) =>
  getClusterByType(universeData, ClusterType.PRIMARY);

export const getAsyncCluster = (universeData: UniverseDetails) =>
  getClusterByType(universeData, ClusterType.ASYNC);

export const getCurrentVersion = (universeData: UniverseDetails) => {
  let currentVersion = null;
  const primaryCluster = getPrimaryCluster(universeData);
  currentVersion = primaryCluster?.userIntent?.ybSoftwareVersion;
  return currentVersion;
};

export const getUniverseName = (universeData: UniverseDetails) =>
  _.get(getClusterByType(universeData, ClusterType.PRIMARY), 'userIntent.universeName');

export const getPrimaryFormData = (universeData: UniverseDetails, providerConfig?: YBProvider) =>
  getFormData(universeData, ClusterType.PRIMARY, providerConfig);

export const getAsyncFormData = (universeData: UniverseDetails, providerConfig?: YBProvider) =>
  getFormData(universeData, ClusterType.ASYNC, providerConfig);

// A read replica's TLS must match the primary's (the backend rejects a mismatch), so the RR intent
// takes both flags from the primary intent instead of deriving them from the RR form (PLAT-24292).
export const withPrimaryTlsSettings = <T extends Partial<UserIntent>>(
  asyncIntent: T,
  primaryIntent?: Partial<UserIntent> | null
): T =>
  primaryIntent
    ? {
        ...asyncIntent,
        enableNodeToNodeEncrypt: primaryIntent.enableNodeToNodeEncrypt,
        enableClientToNodeEncrypt: primaryIntent.enableClientToNodeEncrypt
      }
    : asyncIntent;

//returns fields needs to be copied from Primary to Async in Create+RR flow
export const getPrimaryInheritedValues = (formData: UniverseFormData) =>
  _.pick(formData, INHERITED_FIELDS_FROM_PRIMARY);

//create error msg from reponse payload
export const createErrorMessage = (payload: any) => {
  try {
    const structuredError = payload?.response?.data?.error;
    if (structuredError) {
      if (typeof structuredError === 'string') {
        return structuredError;
      }
      if (_.has(structuredError, 'message')) {
        return _.get(structuredError, 'message');
      }

      const message =
        Object.keys(structuredError)
          ?.map((fieldName) => {
            const messages = structuredError[fieldName];
            return fieldName + ': ' + (messages?.join(', ') ?? '');
          })
          ?.join('\n') ?? 'Something went wrong. Please try again';
      return message;
    }
    return payload.message;
  } catch (e) {
    console.error(e);
    return 'Something went wrong. Please try again';
  }
};

//Filter form data by cluster type
export const filterFormDataByClusterType = (
  formData: UniverseFormData,
  clusterType: ClusterType
) => {
  const formFields = clusterType === ClusterType.PRIMARY ? PRIMARY_FIELDS : ASYNC_FIELDS;
  const defaultFormData = _.pick(DEFAULT_FORM_DATA, formFields);
  const currentFormData = _.pick(formData, formFields);
  return _.merge(defaultFormData, currentFormData) as UniverseFormData;
  // return (_.pick(formData, formFields) as unknown) as UniverseFormData;
};

//transform gflags - to consume it in the form
export const transformGFlagToFlagsArray = (
  masterGFlags: Record<string, any> = {},
  tserverGFlags: Record<string, any> = {}
) => {
  // convert { flagname:value } to => { Name:flagname, TSERVER: value , MASTER: value }
  const tranformFlagsByFlagType = (gFlags: Record<string, any>, flagType: string) => [
    ...Object.keys(gFlags).map((key: string) => ({
      Name: key,
      [flagType]: gFlags[key]
    }))
  ];

  //merge tserver and master glags value into single object if flag Name is same
  return _.values(
    _.merge(
      _.keyBy(tranformFlagsByFlagType(masterGFlags, 'MASTER'), 'Name'),
      _.keyBy(tranformFlagsByFlagType(tserverGFlags, 'TSERVER'), 'Name')
    )
  );
};

export const transformSpecificGFlagToFlagsArray = (specificGFlags: Record<string, any> = {}) => {
  const masterFlags = specificGFlags?.perProcessFlags?.value?.MASTER;
  const tserverFlags = specificGFlags?.perProcessFlags?.value?.TSERVER;
  return transformGFlagToFlagsArray(masterFlags, tserverFlags);
};

//transform gflags - for universe configure route
export const transformFlagArrayToObject = (
  flagsArray: Gflag[] = []
): { masterGFlags: Record<string, any>; tserverGFlags: Record<string, any> } => {
  let masterGFlags = {},
    tserverGFlags = {};
  flagsArray.forEach((flag: Gflag) => {
    if (flag?.hasOwnProperty('MASTER')) masterGFlags[flag.Name] = `${flag['MASTER']}`;
    if (flag?.hasOwnProperty('TSERVER')) tserverGFlags[flag.Name] = `${flag['TSERVER']}`;
  });
  return { masterGFlags, tserverGFlags };
};

//transform instance tags - to consume it in the form
export const transformInstanceTags = (instanceTags: Record<string, string> = {}) =>
  Object.entries(instanceTags).map(([key, val]) => ({
    name: key,
    value: val
  }));

//transform instance tags - for universe configure route
export const transformTagsArrayToObject = (instanceTags: InstanceTags) =>
  instanceTags.reduce((tagsObj: Record<string, string>, tag: InstanceTag) => {
    if (tag?.name && tag?.value) tagsObj[tag.name] = `${tag.value}`;
    return tagsObj;
  }, {});

// Values of yb.universe.user_tags.is_enforced and yb.universe.user_tags.dev_tags.
// dev_tags accepts "key:value" strings (the only form the runtime config API can set, since the
// key is a string list) and [{name, value}] objects (only settable via HOCON, e.g. application.conf).
// Malformed entries are dropped rather than breaking the form.
export const getDevUserTags = (isEnforced?: string, devTags?: string): InstanceTag[] => {
  if (isEnforced !== 'true') return [];
  const raw = devTags ?? '[]';
  let parsed: unknown;
  try {
    parsed = JSON.parse(raw);
  } catch {
    try {
      // Values set through the API come back with their quotes escaped: [\"k:v\"].
      parsed = JSON.parse(JSON.parse(`"${raw}"`));
    } catch {
      return [];
    }
  }
  if (!Array.isArray(parsed)) return [];
  return parsed
    .map((tag) => {
      if (typeof tag === 'string') {
        const sep = tag.indexOf(':');
        return sep < 0 ? null : { name: tag.slice(0, sep), value: tag.slice(sep + 1) };
      }
      return { name: tag?.name, value: tag?.value };
    })
    .filter(
      (tag): tag is InstanceTag =>
        typeof tag?.name === 'string' &&
        typeof tag?.value === 'string' &&
        tag.name !== '' &&
        tag.value !== ''
    );
};

export const isPGEnabledFromIntent = (intent: UserIntent) => {
  const gFlagGroups = _.get(intent, 'specificGFlags.gflagGroups', []);
  return gFlagGroups.includes(GFLAG_GROUPS.ENHANCED_POSTGRES_COMPATIBILITY);
};

//Transform universe data to form data
export const getFormData = (
  universeData: UniverseDetails,
  clusterType: ClusterType,
  providerConfig?: YBProvider
) => {
  const {
    communicationPorts,
    encryptionAtRestConfig,
    rootCA,
    clientRootCA,
    rootAndClientRootCASame
  } = universeData;
  const cluster = getClusterByType(universeData, clusterType);

  if (!cluster) return DEFAULT_FORM_DATA;

  const { userIntent } = cluster;

  // From the universe itself, so the K8s fields don't depend on the provider fetch succeeding.
  const isK8s = userIntent.providerType === CloudType.kubernetes;
  const isNodeToNodeEnabled = !!userIntent?.enableNodeToNodeEncrypt;
  const isClientToNodeEnabled = !!userIntent?.enableClientToNodeEncrypt;
  // K8s has no "same CA" toggle; derive it from both encryptions sharing one CA. VMs keep the
  // stored rootAndClientRootCASame.
  const isRootAndClientCASame = isK8s
    ? isNodeToNodeEnabled && isClientToNodeEnabled && rootCA === clientRootCA
    : rootAndClientRootCASame;
  // Both encryptions on maps to EnableBoth even with separate CAs: the K8s options cannot show
  // that case, and the field is read-only in edit mode, so the stored CAs are kept as loaded.
  const k8sEncryptionType =
    isClientToNodeEnabled && !isNodeToNodeEnabled
      ? K8sEncryptionOption.ClienToNode
      : isNodeToNodeEnabled && !isClientToNodeEnabled
        ? K8sEncryptionOption.NodeToNode
        : K8sEncryptionOption.EnableBoth;

  const data: UniverseFormData = {
    cloudConfig: {
      universeName: userIntent.universeName,
      provider: {
        code: userIntent.providerType,
        uuid: userIntent.provider,
        isOnPremManuallyProvisioned:
          (providerConfig?.code === ProviderCode.ON_PREM &&
            providerConfig.details?.skipProvisioning) ??
          false
      },
      regionList: userIntent.regionList,
      numNodes: userIntent.numNodes,
      replicationFactor: userIntent.replicationFactor,
      placements: getPlacementsFromCluster(cluster),
      defaultRegion: cluster?.placementInfo?.cloudList[0]?.defaultRegion ?? null,
      mastersInDefaultRegion: universeData.mastersInDefaultRegion,
      masterPlacement: userIntent.dedicatedNodes
        ? MasterPlacementMode.DEDICATED
        : MasterPlacementMode.COLOCATED,
      autoPlacement: true //** */,
    },
    instanceConfig: {
      instanceType: userIntent.instanceType,
      deviceInfo: userIntent.deviceInfo,
      useSpotInstance: userIntent.useSpotInstance,
      assignPublicIP: !!userIntent.assignPublicIP,
      useTimeSync: !!userIntent.useTimeSync,
      enableClientToNodeEncrypt: !!userIntent.enableClientToNodeEncrypt,
      enableNodeToNodeEncrypt: !!userIntent.enableNodeToNodeEncrypt,
      enableYSQL: userIntent.enableYSQL,
      enableYSQLAuth: userIntent.enableYSQLAuth,
      enableYCQL: userIntent.enableYCQL,
      enableYCQLAuth: userIntent.enableYCQLAuth,
      enableYEDIS: !!userIntent.enableYEDIS,
      enableEncryptionAtRest: !!encryptionAtRestConfig.encryptionAtRestEnabled,
      kmsConfig: encryptionAtRestConfig?.kmsConfigUUID ?? null,
      tserverK8SNodeResourceSpec: userIntent.tserverK8SNodeResourceSpec,
      arch: universeData.arch,
      imageBundleUUID: userIntent.imageBundleUUID,
      rootCA,
      clientRootCA: isRootAndClientCASame ? '' : clientRootCA,
      rootAndClientRootCASame: isRootAndClientCASame,
      ...(isK8s
        ? { enableTLS: isNodeToNodeEnabled || isClientToNodeEnabled, k8sEncryptionType }
        : {})
    },
    advancedConfig: {
      useSystemd: userIntent.useSystemd,
      awsArnString: userIntent.awsArnString ?? null,
      enableIPV6: !!userIntent.enableIPV6,
      enableExposingService: userIntent.enableExposingService,
      accessKeyCode: userIntent.accessKeyCode ?? null,
      ybSoftwareVersion: userIntent.ybSoftwareVersion,
      communicationPorts,
      customizePort: false, //** */
      ybcPackagePath: null, //** */,
      enablePGCompatibitilty: isPGEnabledFromIntent(userIntent),
      enableConnectionPooling: _.get(userIntent, 'enableConnectionPooling', false),
      enableMultiTenancyQos: _.get(userIntent, 'multiTenancy.enableQos', false),
      multiTenancyQosMaxDbCpuPercent: (() => {
        const v = _.get(userIntent, 'multiTenancy.qosMaxDbCpuPercent');
        return typeof v === 'number' && !Number.isNaN(v)
          ? v
          : MULTI_TENANCY_QOS_MAX_DB_CPU_PERCENT_FALLBACK;
      })(),
      multiTenancyQosMaxDbCount: (() => {
        const v = _.get(userIntent, 'multiTenancy.qosMaxDbCount');
        return typeof v === 'number' && !Number.isNaN(v)
          ? v
          : MULTI_TENANCY_QOS_MAX_DB_COUNT_FALLBACK;
      })()
    },
    instanceTags: transformInstanceTags(userIntent.instanceTags),
    gFlags: userIntent?.specificGFlags
      ? transformSpecificGFlagToFlagsArray(userIntent?.specificGFlags)
      : transformGFlagToFlagsArray(userIntent.masterGFlags, userIntent.tserverGFlags),
    azOverrides: (userIntent.azOverrides as Record<string, string>) ?? {},
    k8sAzOverrides: userIntent.userIntentOverrides?.azOverrides ?? {},
    proxyConfig: userIntent.proxyConfig,
    specificGFlagsAzOverrides: userIntent.specificGFlags?.perAZ ?? {},
    universeOverrides: userIntent.universeOverrides,
    inheritFlagsFromPrimary: userIntent?.specificGFlags?.inheritFromPrimary
  };

  if (data.cloudConfig.masterPlacement === MasterPlacementMode.DEDICATED) {
    data.instanceConfig.masterInstanceType = userIntent.masterInstanceType;
    data.instanceConfig.masterDeviceInfo = userIntent.masterDeviceInfo;
  }

  if (data.cloudConfig.provider?.code === CloudType.kubernetes) {
    data.instanceConfig.masterK8SNodeResourceSpec = userIntent.masterK8SNodeResourceSpec;
    data.instanceConfig.masterDeviceInfo = userIntent.masterDeviceInfo;
  }

  if (
    [CloudType.kubernetes, CloudType.onprem].includes(data.cloudConfig.provider?.code as CloudType)
  ) {
    data.instanceConfig.useTimeSync = false;
  }

  return data;
};

//Transform form data to intent

export const getUserIntent = (
  { formData }: { formData: UniverseFormData },
  clusterType: ClusterType = ClusterType.PRIMARY,
  featureFlags: Record<string, any>,
  // Defaults to edit: an edit must send the universe's TLS settings unchanged.
  isCreateMode = false
) => {
  const enableRRGflags = featureFlags.test.enableRRGflags || featureFlags.released.enableRRGflags;
  const {
    cloudConfig,
    instanceConfig,
    advancedConfig,
    instanceTags,
    gFlags,
    azOverrides,
    k8sAzOverrides,
    proxyConfig,
    universeOverrides,
    inheritFlagsFromPrimary,
    specificGFlagsAzOverrides
  } = formData;
  const { masterGFlags, tserverGFlags } = transformFlagArrayToObject(gFlags);

  const intent: UserIntent = {
    universeName: cloudConfig.universeName,
    provider: cloudConfig.provider?.uuid as string,
    providerType: cloudConfig.provider?.code as CloudType,
    regionList: cloudConfig.regionList,
    numNodes: Number(cloudConfig.numNodes),
    replicationFactor: cloudConfig.replicationFactor,
    dedicatedNodes: cloudConfig.masterPlacement === MasterPlacementMode.DEDICATED,
    instanceType: instanceConfig.instanceType,
    deviceInfo: instanceConfig.deviceInfo,
    assignPublicIP: instanceConfig.assignPublicIP,
    enableNodeToNodeEncrypt: instanceConfig.enableNodeToNodeEncrypt,
    // On a new universe, VMs hide the client-to-node toggle when the CAs are the same; the
    // node-to-node toggle then controls both. The K8s encryption field sets both values itself.
    // Edit and Add Read Replica never derive TLS: they send the loaded value (PLAT-24292).
    enableClientToNodeEncrypt:
      isCreateMode &&
      cloudConfig.provider?.code !== CloudType.kubernetes &&
      instanceConfig.rootAndClientRootCASame
        ? instanceConfig.enableNodeToNodeEncrypt
        : instanceConfig.enableClientToNodeEncrypt,
    enableYSQL: instanceConfig.enableYSQL,
    enableYSQLAuth: instanceConfig.enableYSQLAuth,
    enableYCQL: instanceConfig.enableYCQL,
    enableYCQLAuth: instanceConfig.enableYCQLAuth,
    useTimeSync: instanceConfig.useTimeSync,
    enableYEDIS: !!instanceConfig.enableYEDIS,
    useSpotInstance: instanceConfig.useSpotInstance,
    tserverK8SNodeResourceSpec: instanceConfig.tserverK8SNodeResourceSpec,
    accessKeyCode: advancedConfig.accessKeyCode,
    ybSoftwareVersion: advancedConfig.ybSoftwareVersion,
    enableIPV6: advancedConfig.enableIPV6,
    enableExposingService: advancedConfig.enableExposingService,
    useSystemd: advancedConfig.useSystemd,
    enableConnectionPooling: _.get(advancedConfig, 'enableConnectionPooling', false),
    imageBundleUUID: instanceConfig.imageBundleUUID!
  };

  if (advancedConfig.enableMultiTenancyQos) {
    const qosMaxDbCpuPercent = clampMultiTenancyQosMaxDbCpuPercent(
      advancedConfig.multiTenancyQosMaxDbCpuPercent
    );

    const rawCount = advancedConfig.multiTenancyQosMaxDbCount;
    const qosMaxDbCount = clampMultiTenancyQosMaxDbCount(rawCount);

    intent.multiTenancy = { enableQos: true, qosMaxDbCpuPercent, qosMaxDbCount };
  }

  if (enableRRGflags) {
    if (clusterType === ClusterType.ASYNC && inheritFlagsFromPrimary) {
      intent.specificGFlags = {
        inheritFromPrimary: true,
        perProcessFlags: {},
        perAZ: {}
      };
    } else {
      intent.specificGFlags = {
        inheritFromPrimary: false,
        perProcessFlags: {
          value: {
            MASTER: masterGFlags,
            TSERVER: tserverGFlags
          }
        },
        perAZ: specificGFlagsAzOverrides ?? {},
        gflagGroups: advancedConfig.enablePGCompatibitilty
          ? [GFLAG_GROUPS.ENHANCED_POSTGRES_COMPATIBILITY]
          : []
      };
    }
  } else {
    if (!_.isEmpty(masterGFlags)) intent.masterGFlags = masterGFlags;
    if (!_.isEmpty(tserverGFlags)) intent.tserverGFlags = tserverGFlags;
  }

  if (!_.isEmpty(advancedConfig.awsArnString)) intent.awsArnString = advancedConfig.awsArnString;
  if (!_.isEmpty(instanceTags)) intent.instanceTags = transformTagsArrayToObject(instanceTags);
  // Helm: userIntent.azOverrides (YAML strings per AZ)
  if (!_.isEmpty(azOverrides))
    (intent as unknown as Record<string, unknown>).azOverrides = azOverrides;
  // K8s: userIntent.userIntentOverrides.azOverrides
  if (!_.isEmpty(k8sAzOverrides)) intent.userIntentOverrides = { azOverrides: k8sAzOverrides };
  if (!_.isEmpty(proxyConfig)) intent.proxyConfig = proxyConfig;
  if (!_.isEmpty(universeOverrides)) intent.universeOverrides = universeOverrides;

  if ([CloudType.kubernetes, CloudType.onprem].includes(cloudConfig.provider?.code as CloudType)) {
    instanceConfig.useTimeSync = false;
  }

  if (cloudConfig.masterPlacement === MasterPlacementMode.DEDICATED) {
    intent.masterInstanceType = instanceConfig.masterInstanceType;
    intent.masterDeviceInfo = instanceConfig.masterDeviceInfo;
  } else {
    // Clear master-only fields when not using dedicated nodes so configure API payload is valid
    intent.masterInstanceType = null;
    intent.masterDeviceInfo = null;
  }

  if (cloudConfig.provider?.code === CloudType.kubernetes) {
    intent.masterK8SNodeResourceSpec = instanceConfig.masterK8SNodeResourceSpec;
    if (cloudConfig.masterPlacement === MasterPlacementMode.DEDICATED) {
      intent.masterDeviceInfo = instanceConfig.masterDeviceInfo;
    }
  }

  if (instanceConfig.enableYSQLAuth && instanceConfig.ysqlPassword)
    intent.ysqlPassword = instanceConfig.ysqlPassword;

  if (instanceConfig.enableYCQLAuth && instanceConfig.ycqlPassword)
    intent.ycqlPassword = instanceConfig.ycqlPassword;

  if (
    !instanceConfig.deviceInfo?.cloudVolumeEncryption?.enableVolumeEncryption ||
    !isDefinedNotNull(instanceConfig.deviceInfo?.cloudVolumeEncryption?.kmsConfigUUID)
  ) {
    intent.deviceInfo = omit(intent.deviceInfo, 'cloudVolumeEncryption');
  }

  return intent;
};

//Form Submit helpers
export const createUniverse = async ({
  configurePayload,
  universeContextData
}: {
  configurePayload: UniverseConfigure;
  universeContextData: UniverseFormContextState;
}) => {
  try {
    // in create mode no configure call is made with all form fields ( intent )
    const configPayload = configurePayload as UniverseDetails;
    const finalPayload = await api.universeConfigure(
      _.merge(universeContextData.universeConfigureTemplate, configPayload)
    );

    //patch - start -- some data format changes after configure call
    const clusterIndex = finalPayload.clusters.findIndex(
      (cluster: Cluster) => cluster.clusterType === ClusterType.PRIMARY
    );
    const userIntent = finalPayload.clusters[clusterIndex].userIntent;
    finalPayload.encryptionAtRestConfig = configPayload.encryptionAtRestConfig;
    if (userIntent.enableYCQLAuth)
      userIntent.ycqlPassword = configPayload.clusters[clusterIndex].userIntent.ycqlPassword;
    if (userIntent.enableYSQLAuth)
      userIntent.ysqlPassword = configPayload.clusters[clusterIndex].userIntent.ysqlPassword;

    if (finalPayload.nodeDetailsSet) {
      finalPayload.nodeDetailsSet = finalPayload.nodeDetailsSet.map((nodeDetail: NodeDetails) => {
        return {
          ...nodeDetail,
          cloudInfo: {
            ...nodeDetail.cloudInfo,
            assignPublicIP: !!userIntent.assignPublicIP
          }
        };
      });
    }
    //patch - end

    // now everything is ready to create universe
    const response = await api.createUniverse(finalPayload);

    //redirect to task page
    response?.universeUUID && transitToUniverse(response.universeUUID);
    return response;
  } catch (error) {
    console.error(error);
    toast.error(createErrorMessage(error), { autoClose: TOAST_AUTO_DISMISS_INTERVAL });
    return error;
  }
};

export const createReadReplica = async (configurePayload: UniverseConfigure) => {
  const universeUUID = configurePayload.universeUUID;
  if (!universeUUID) return false;
  try {
    // now everything is ready to create async cluster
    const response = await api.createCluster(configurePayload, universeUUID);
    response && transitToUniverse(universeUUID);
    return response;
  } catch (error) {
    console.error(error);
    toast.error(createErrorMessage(error), { autoClose: TOAST_AUTO_DISMISS_INTERVAL });
    return error;
  }
};

export const editReadReplica = async (
  configurePayload: UniverseConfigure,
  dispatch: any,
  isNewTaskUIEnabled: boolean,
  runOnlyPrechecks = false
) => {
  configurePayload.runOnlyPrechecks = runOnlyPrechecks;
  const universeUUID = configurePayload.universeUUID;
  if (!universeUUID) return false;
  try {
    // now everything is ready to edit universe
    const response = await api.editUniverse(configurePayload, universeUUID);
    if ('taskUUID' in response) {
      const taskUUID = response.taskUUID;
      runOnlyPrechecks &&
        toast.success('Running Prechecks...', {
          autoClose: TOAST_AUTO_DISMISS_INTERVAL
        });
      if (isNewTaskUIEnabled) {
        dispatch(showTaskInDrawer(taskUUID));
      } else {
        transitToUniverse(universeUUID);
      }
    }
    response && !runOnlyPrechecks && transitToUniverse(universeUUID);
    return response;
  } catch (error) {
    console.error(error);
    toast.error(createErrorMessage(error), { autoClose: TOAST_AUTO_DISMISS_INTERVAL });
    return error;
  }
};

export const getDiffClusterData = (currentClusterConfig?: Cluster, newClusterConfig?: Cluster) => {
  if (!currentClusterConfig || !newClusterConfig) {
    return {
      masterPlacementChanged: false,
      numNodesChanged: false,
      currentNodeCount: 0,
      newNodeCount: 0,
      oldNumReadReplicas: 0,
      newNumReadReplicas: 0,
      oldInstanceTags: null,
      newInstanceTags: null
    };
  }

  return {
    masterPlacementChanged:
      currentClusterConfig?.userIntent?.dedicatedNodes !==
      newClusterConfig?.userIntent?.dedicatedNodes,
    numNodesChanged:
      currentClusterConfig?.userIntent?.numNodes !== newClusterConfig?.userIntent?.numNodes,
    currentNodeCount: currentClusterConfig?.userIntent?.numNodes,
    newNodeCount: newClusterConfig?.userIntent?.numNodes,
    oldNumReadReplicas: currentClusterConfig?.userIntent?.replicationFactor,
    newNumReadReplicas: newClusterConfig?.userIntent?.replicationFactor,
    oldInstanceTags: currentClusterConfig?.userIntent?.instanceTags,
    newInstanceTags: newClusterConfig?.userIntent?.instanceTags
  };
};

export const getKubernetesDiffClusterData = (
  currentClusterConfig?: Cluster,
  newClusterConfig?: Cluster
) => {
  if (!currentClusterConfig || !newClusterConfig) {
    return {
      numNodesChanged: false,
      currentTServerNodeCount: 0,
      newTServerNodeCount: 0,
      oldNumReadReplicas: 0,
      newNumReadReplicas: 0,
      oldTServerNumCores: 0,
      newTServerNumCores: 0,
      oldTServerMemory: 0,
      newTServerMemory: 0,
      oldTServerVolumeSize: 0,
      newTServerVolumeSize: 0,
      oldMasterNumCores: 0,
      newMasterNumCores: 0,
      oldMasterMemory: 0,
      newMasterMemory: 0,
      oldTServerVolumeCount: 0,
      newTServerVolumeCount: 0
    };
  }

  return {
    numNodesChanged:
      currentClusterConfig?.userIntent?.numNodes !== newClusterConfig?.userIntent?.numNodes,
    currentNodeCount: currentClusterConfig?.userIntent?.numNodes,
    newNodeCount: newClusterConfig?.userIntent?.numNodes,
    oldNumReadReplicas: currentClusterConfig?.userIntent?.replicationFactor,
    newNumReadReplicas: newClusterConfig?.userIntent?.replicationFactor,
    oldTServerNumCores: currentClusterConfig?.userIntent?.tserverK8SNodeResourceSpec?.cpuCoreCount,
    newTServerNumCores: newClusterConfig?.userIntent?.tserverK8SNodeResourceSpec?.cpuCoreCount,
    oldTServerMemory: currentClusterConfig?.userIntent?.tserverK8SNodeResourceSpec?.memoryGib,
    newTServerMemory: newClusterConfig?.userIntent?.tserverK8SNodeResourceSpec?.memoryGib,
    oldTServerVolumeSize: currentClusterConfig?.userIntent?.deviceInfo?.volumeSize,
    newTServerVolumeSize: newClusterConfig?.userIntent?.deviceInfo?.volumeSize,
    oldMasterNumCores: currentClusterConfig?.userIntent?.masterK8SNodeResourceSpec?.cpuCoreCount,
    newMasterNumCores: newClusterConfig?.userIntent?.masterK8SNodeResourceSpec?.cpuCoreCount,
    oldMasterMemory: currentClusterConfig?.userIntent?.masterK8SNodeResourceSpec?.memoryGib,
    newMasterMemory: newClusterConfig?.userIntent?.masterK8SNodeResourceSpec?.memoryGib,
    oldTServerVolumeCount: currentClusterConfig?.userIntent?.deviceInfo?.numVolumes,
    newTServerVolumeCount: newClusterConfig?.userIntent?.deviceInfo?.numVolumes
  };
};

export const isVersionPGSupported = (dbVersion: string) => {
  return (
    compareYBSoftwareVersions({
      versionA: dbVersion,
      versionB: isVersionStable(dbVersion)
        ? MIN_PG_SUPPORTED_STABLE_VERSION
        : MIN_PG_SUPPORTED_PREVIEW_VERSION,
      options: {
        suppressFormatError: true
      }
    }) >= 0
  );
};

export const isVersionConnectionPoolSupported = (dbVersion: string) => {
  return (
    compareYBSoftwareVersions({
      versionA: dbVersion,
      versionB: isVersionStable(dbVersion)
        ? CONNECTION_POOL_SUPPORTED_STABLE_VERSION
        : CONNECTION_POOL_SUPPORTED_PREV_VERSION,
      options: {
        suppressFormatError: true
      }
    }) >= 0
  );
};

export const getChangedPorts = (
  oldCommunicationPorts: CommunicationPorts,
  newCommunicationPorts: CommunicationPorts
) => {
  const oldPorts = {};
  const newPorts = {};

  Object.keys(newCommunicationPorts).forEach((key) => {
    if (JSON.stringify(oldCommunicationPorts[key]) !== JSON.stringify(newCommunicationPorts[key])) {
      newPorts[key] = newCommunicationPorts[key];
      oldPorts[key] = oldCommunicationPorts[key];
    }
  });

  return { oldPorts, newPorts };
};

// Any changes from security config, we can detect it here
export const getSecurityConfigChanges = (
  currentClusterConfig?: Cluster,
  newClusterConfig?: Cluster
) => {
  const isNewIPEnabled = newClusterConfig?.userIntent?.assignPublicIP;
  const isCurrentIPEnabled = currentClusterConfig?.userIntent?.assignPublicIP;
  const hasChanged = isNewIPEnabled !== isCurrentIPEnabled;
  return { hasChanged, isNewIPEnabled, isCurrentIPEnabled };
};

// Any changes from advanced config, we can detect it here
export const getAdvancedConfigChanges = (
  currentClusterConfig?: Cluster,
  newClusterConfig?: Cluster
) => {
  const newArnString = newClusterConfig?.userIntent?.awsArnString;
  const currentArnString = currentClusterConfig?.userIntent?.awsArnString;
  const hasChanged = currentArnString !== newArnString;
  return { hasChanged, currentArnString, newArnString };
};
