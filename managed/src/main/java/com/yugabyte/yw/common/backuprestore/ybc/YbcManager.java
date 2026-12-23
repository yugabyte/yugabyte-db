// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.backuprestore.ybc;

import static play.mvc.Http.Status.BAD_REQUEST;

import com.google.common.annotations.VisibleForTesting;
import com.google.common.collect.ImmutableSet;
import com.google.inject.Inject;
import com.google.inject.Singleton;
import com.google.protobuf.Descriptors.FieldDescriptor;
import com.yugabyte.yw.cloud.PublicCloudConstants.Architecture;
import com.yugabyte.yw.cloud.PublicCloudConstants.OsType;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.commissioner.tasks.subtasks.AnsibleConfigureServers;
import com.yugabyte.yw.common.FileHelperService;
import com.yugabyte.yw.common.KubernetesManagerFactory;
import com.yugabyte.yw.common.NFSUtil;
import com.yugabyte.yw.common.NodeManager;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.ReleaseManager;
import com.yugabyte.yw.common.RetryTaskUntilCondition;
import com.yugabyte.yw.common.StorageUtilFactory;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.certmgmt.RpcClientCert;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.ProviderConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.customer.config.CustomerConfigService;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.common.gflags.GFlagsValidation;
import com.yugabyte.yw.common.services.YbcClientService;
import com.yugabyte.yw.common.utils.Pair;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UpgradeTaskParams.UpgradeTaskSubType;
import com.yugabyte.yw.forms.UpgradeTaskParams.UpgradeTaskType;
import com.yugabyte.yw.forms.YbcThrottleParameters;
import com.yugabyte.yw.forms.YbcThrottleParametersResponse;
import com.yugabyte.yw.forms.YbcThrottleParametersResponse.PresetThrottleValues;
import com.yugabyte.yw.forms.ybc.YbcGflags;
import com.yugabyte.yw.models.Backup;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.Restore;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.Universe.UniverseUpdater;
import com.yugabyte.yw.models.configs.CustomerConfig;
import com.yugabyte.yw.models.configs.data.CustomerConfigData;
import com.yugabyte.yw.models.helpers.NodeDetails;
import java.lang.reflect.Field;
import java.nio.file.Files;
import java.nio.file.Path;
import java.time.Duration;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.Comparator;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Optional;
import java.util.Random;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.CancellationException;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;
import java.util.function.Predicate;
import java.util.function.Supplier;
import java.util.regex.Matcher;
import java.util.stream.Collectors;
import javax.annotation.Nullable;
import org.apache.commons.collections4.CollectionUtils;
import org.apache.commons.lang3.StringUtils;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.client.YbcClient;
import org.yb.ybc.BackupServiceNfsDirDeleteRequest;
import org.yb.ybc.BackupServiceNfsDirDeleteResponse;
import org.yb.ybc.BackupServiceTaskAbortRequest;
import org.yb.ybc.BackupServiceTaskAbortResponse;
import org.yb.ybc.BackupServiceTaskCreateRequest;
import org.yb.ybc.BackupServiceTaskCreateResponse;
import org.yb.ybc.BackupServiceTaskDeleteRequest;
import org.yb.ybc.BackupServiceTaskDeleteResponse;
import org.yb.ybc.BackupServiceTaskEnabledFeaturesRequest;
import org.yb.ybc.BackupServiceTaskEnabledFeaturesResponse;
import org.yb.ybc.BackupServiceTaskResultRequest;
import org.yb.ybc.BackupServiceTaskResultResponse;
import org.yb.ybc.BackupServiceValidateCloudConfigRequest;
import org.yb.ybc.BackupServiceValidateCloudConfigResponse;
import org.yb.ybc.CloudStoreConfig;
import org.yb.ybc.ControllerFlagsGetRequest;
import org.yb.ybc.ControllerFlagsGetResponse;
import org.yb.ybc.ControllerFlagsSetRequest;
import org.yb.ybc.ControllerFlagsSetResponse;
import org.yb.ybc.ControllerObjectTaskDiskFlags;
import org.yb.ybc.ControllerObjectTaskThrottleParameters;
import org.yb.ybc.ControllerStatus;
import org.yb.ybc.NonRestartSettableControllerFlags;
import org.yb.ybc.PingRequest;
import org.yb.ybc.PingResponse;

@Singleton
public class YbcManager {

  private static final Logger LOG = LoggerFactory.getLogger(YbcManager.class);

  private final YbcClientService ybcClientService;
  private final CustomerConfigService customerConfigService;
  private final RuntimeConfGetter confGetter;
  private final ReleaseManager releaseManager;
  private final NodeManager nodeManager;
  private final KubernetesManagerFactory kubernetesManagerFactory;
  private final FileHelperService fileHelperService;
  private final StorageUtilFactory storageUtilFactory;
  private final GFlagsValidation gFlagsValidation;

  private static final int WAIT_EACH_ATTEMPT_MS = 5000;
  private static final int WAIT_EACH_SHORT_ATTEMPT_MS = 2000;
  private static final int MAX_SHORT_RETRIES = 10;
  // YB-Controller sets a success marker download task to OK shortly before it moves the task to
  // TASK_COMPLETE, and returns the marker only from that stage on. Polls that get OK without the
  // marker are repeated up to this many times; past that, the marker file itself is taken as empty.
  // Kept short because the restore preflight API waits for the download on a request thread.
  @VisibleForTesting static final int MAX_POLLS_OK_WITHOUT_MARKER = 5;
  private static final int MAX_NUM_RETRIES = 20;
  private static final long INITIAL_SLEEP_TIME_IN_MS = 1000L;
  private static final long INCREMENTAL_SLEEP_TIME_IN_MS = 2000L;

  @Inject
  public YbcManager(
      YbcClientService ybcClientService,
      CustomerConfigService customerConfigService,
      RuntimeConfGetter confGetter,
      ReleaseManager releaseManager,
      NodeManager nodeManager,
      KubernetesManagerFactory kubernetesManagerFactory,
      FileHelperService fileHelperService,
      StorageUtilFactory storageUtilFactory,
      GFlagsValidation gFlagsValidation) {
    this.ybcClientService = ybcClientService;
    this.customerConfigService = customerConfigService;
    this.confGetter = confGetter;
    this.releaseManager = releaseManager;
    this.nodeManager = nodeManager;
    this.kubernetesManagerFactory = kubernetesManagerFactory;
    this.fileHelperService = fileHelperService;
    this.storageUtilFactory = storageUtilFactory;
    this.gFlagsValidation = gFlagsValidation;
  }

  /* --- Throttle parameter methods start --- */

  // Enum for YBC throttle param type.
  private enum ThrottleParamType {
    // List containing the throttle params for this param type.
    CONCURRENCY_PARAM(
        GFlagsUtil.YBC_MAX_CONCURRENT_DOWNLOADS, GFlagsUtil.YBC_MAX_CONCURRENT_UPLOADS),
    NUM_OBJECTS_PARAM(GFlagsUtil.YBC_PER_DOWNLOAD_OBJECTS, GFlagsUtil.YBC_PER_UPLOAD_OBJECTS),
    DISK_IO_READ_PARAM(GFlagsUtil.YBC_DISK_READ_BYTES_PER_SECOND),
    DISK_IO_WRITE_PARAM(GFlagsUtil.YBC_DISK_WRITE_BYTES_PER_SECOND);

    private final String[] throttleParamsTypeFlag;

    ThrottleParamType(String... throttleParamsTypeFlag) {
      this.throttleParamsTypeFlag = throttleParamsTypeFlag;
    }

    public ImmutableSet<String> throttleTypeFlags() {
      return ImmutableSet.copyOf(throttleParamsTypeFlag);
    }

    public static ThrottleParamType throttleFlagType(String throttleFlag) {
      return Arrays.stream(ThrottleParamType.values())
          .filter(tP -> tP.throttleTypeFlags().contains(throttleFlag))
          .findFirst()
          .get();
    }
  }

  private long capThrottleValue(
      String throttleParamName, long throttleParamValue, int numCores, Universe universe) {
    ThrottleParamType type = ThrottleParamType.throttleFlagType(throttleParamName);
    switch (type) {
      case CONCURRENCY_PARAM:
      case NUM_OBJECTS_PARAM:
        return Math.min(
            throttleParamValue, getPresetThrottleValues(numCores, type, universe).getMaxValue());
      case DISK_IO_READ_PARAM:
      case DISK_IO_WRITE_PARAM:
      default:
        return throttleParamValue;
    }
  }

  // Provides default values for throttle params based on throttle param type.
  private PresetThrottleValues getPresetThrottleValues(
      int ceilNumCores, ThrottleParamType paramType, Universe universe) {
    switch (paramType) {
      case CONCURRENCY_PARAM:
        return new PresetThrottleValues(
            2 /* defaultValue */, 1 /* minValue */, ceilNumCores + 1 /* maxValue */);
      case NUM_OBJECTS_PARAM:
        return new PresetThrottleValues(
            ceilNumCores / 2 + 1 /* defaultValue */,
            1 /* minValue */,
            ceilNumCores + 1 /* maxValue */);
      case DISK_IO_READ_PARAM:
        return new PresetThrottleValues(
            confGetter.getConfForScope(
                universe, UniverseConfKeys.defaultDiskIoReadBytesPerSecond) /* defaultValue */,
            1024 * 1024 /* minValue: 1MB/s */,
            0 /* maxValue */);
      case DISK_IO_WRITE_PARAM:
        return new PresetThrottleValues(
            confGetter.getConfForScope(
                universe, UniverseConfKeys.defaultDiskIoWriteBytesPerSecond) /* defaultValue */,
            1024 * 1024 /* minValue: 1MB/s */,
            0 /* maxValue */);
      default:
        throw new RuntimeException("Unknown throttle param type");
    }
  }

  public void setThrottleParams(UUID universeUUID, YbcThrottleParameters throttleParams) {
    try {
      Universe universe = Universe.getOrBadRequest(universeUUID);
      Map<String, String> currentYbcFlagsMap =
          new HashMap<>(universe.getUniverseDetails().getPrimaryCluster().userIntent.ybcFlags);

      Map<UUID, List<NodeDetails>> byProvider = Util.splitTserversByProviders(universe);
      byProvider.forEach(
          (providerUUID, nodes) -> {
            setThrottleParamsOnServers(
                universe,
                Provider.getOrBadRequest(providerUUID),
                nodes,
                throttleParams,
                currentYbcFlagsMap);
          });

      // Update universe details with modified values.
      UniverseUpdater updater =
          new UniverseUpdater() {
            @Override
            public void run(Universe universe) {
              UniverseDefinitionTaskParams params = universe.getUniverseDetails();
              params.clusters.forEach(
                  c -> {
                    c.userIntent.ybcFlags = currentYbcFlagsMap;
                  });
              universe.setUniverseDetails(params);
            }
          };
      Universe.saveDetails(universeUUID, updater, false);
    } catch (Exception e) {
      LOG.info(
          "Setting throttle params for universe {} failed with: {}", universeUUID, e.getMessage());
      throw new RuntimeException(e.getMessage());
    }
  }

  private void setThrottleParamsOnServers(
      Universe universe,
      Provider provider,
      List<NodeDetails> nodes,
      YbcThrottleParameters throttleParams,
      Map<String, String> currentYbcFlagsMap) {
    ControllerFlagsSetRequest controllerFlagsSetRequest =
        prepareFlagsSetRequest(universe, provider, nodes, throttleParams, currentYbcFlagsMap);

    // Stream through clusters to set throttle param values.
    universe.getUniverseDetails().clusters.stream()
        .forEach(
            c -> {
              List<NodeDetails> clusterNodes =
                  nodes.stream().filter(n -> n.isInPlacement(c.uuid)).collect(Collectors.toList());
              // On node by node basis set the throttle params.
              setThrottleParamsOnYbcServers(universe, clusterNodes, controllerFlagsSetRequest);
            });
  }

  /**
   * Prepare ControllerFlagsSetRequest and modify the currentYbcFlagsMap with modified gflags.
   *
   * @param universe
   * @param throttleParams
   * @param currentYbcFlagsMap will be modified
   * @return
   */
  public ControllerFlagsSetRequest prepareFlagsSetRequest(
      Universe universe,
      Provider provider,
      List<NodeDetails> nodes,
      YbcThrottleParameters throttleParams,
      Map<String, String> currentYbcFlagsMap) {
    ControllerFlagsSetRequest.Builder controllerFlagsSetterBuilder =
        ControllerFlagsSetRequest.newBuilder();
    controllerFlagsSetterBuilder.setPersistAcrossReboots(true);

    NonRestartSettableControllerFlags.Builder nonRestartSettableControllerFlagsBuilder =
        NonRestartSettableControllerFlags.newBuilder();
    List<String> toRemove = new ArrayList<>();
    Map<String, String> toAddModify = new HashMap<>();
    Map<String, Long> paramsToSet = throttleParams.getThrottleFlagsMap();
    if (throttleParams.resetDefaults) {
      toRemove.addAll(new ArrayList<>(paramsToSet.keySet()));
    }
    // Populate the controller throttle params map with modified throttle param
    // values.
    populateControllerThrottleParamsMap(
        universe,
        provider,
        nodes,
        toAddModify,
        nonRestartSettableControllerFlagsBuilder,
        paramsToSet,
        throttleParams.resetDefaults);

    controllerFlagsSetterBuilder.setFlags(nonRestartSettableControllerFlagsBuilder.build());

    // In-place modify current YBC gflags map
    currentYbcFlagsMap.putAll(toAddModify);
    currentYbcFlagsMap.keySet().removeAll(toRemove);
    return controllerFlagsSetterBuilder.build();
  }

  public void populateControllerThrottleParamsMap(
      Universe universe,
      Provider provider,
      List<NodeDetails> tsNodes,
      Map<String, String> toAddModify,
      NonRestartSettableControllerFlags.Builder nonRestartSettableControllerFlagsBuilder,
      Map<String, Long> paramsToSet,
      boolean resetToDefaults) {
    Integer ybcPort = universe.getUniverseDetails().communicationPorts.ybControllerrRpcPort;
    Cluster primaryCluster = universe.getUniverseDetails().getPrimaryCluster();
    List<String> tsIPs =
        tsNodes.stream().map(nD -> nD.cloudInfo.private_ip).collect(Collectors.toList());

    YbcClient ybcClient = null;
    NonRestartSettableControllerFlags currentFlags = null;
    // Get already present throttle values on YBC and add to builder
    try {
      ybcClient = getYbcClient(tsIPs, ybcPort, universe);
      currentFlags = getControllerFlags(ybcClient);
    } finally {
      ybcClientService.closeClient(ybcClient);
    }
    nonRestartSettableControllerFlagsBuilder.mergeFrom(currentFlags);

    int cInstanceTypeCores;
    if (!(Util.isKubernetesBasedUniverse(universe)
        && confGetter.getGlobalConf(GlobalConfKeys.usek8sCustomResources))) {
      cInstanceTypeCores =
          (int)
              Math.ceil(
                  InstanceType.getOrBadRequest(
                          provider.getUuid(), tsNodes.get(0).cloudInfo.instance_type)
                      .getNumCores());
    } else {
      UserIntent.K8SNodeResourceSpec tserverK8SNodeResourceSpec =
          primaryCluster.userIntent.getTserverK8SNodeResourceSpec(provider.getUuid());
      if (tserverK8SNodeResourceSpec != null) {
        cInstanceTypeCores = (int) Math.ceil(tserverK8SNodeResourceSpec.cpuCoreCount);
      } else {
        throw new RuntimeException("Could not determine number of cores based on resource spec");
      }
    }

    // Modify controller flags( only throttling params ) as needed according to new values.
    // Also cap the values to instance type maximum allowed.
    paramsToSet
        .entrySet()
        .forEach(
            e -> {
              String throttleFlag = e.getKey();
              long providedThrottleValue = e.getValue();
              long throttleValue;
              ThrottleParamType type = ThrottleParamType.throttleFlagType(throttleFlag);
              switch (type) {
                case CONCURRENCY_PARAM:
                case NUM_OBJECTS_PARAM:
                  throttleValue =
                      (int)
                          nonRestartSettableControllerFlagsBuilder
                              .getThrottleParams()
                              .getField(
                                  ControllerObjectTaskThrottleParameters.Builder.getDescriptor()
                                      .findFieldByName(throttleFlag));
                  if (resetToDefaults) {
                    throttleValue = 0;
                  } else if (providedThrottleValue > 0) {
                    throttleValue =
                        capThrottleValue(
                            throttleFlag, providedThrottleValue, cInstanceTypeCores, universe);
                    toAddModify.put(throttleFlag, Long.toString(throttleValue));
                  }
                  nonRestartSettableControllerFlagsBuilder
                      .getThrottleParamsBuilder()
                      .setField(
                          ControllerObjectTaskThrottleParameters.Builder.getDescriptor()
                              .findFieldByName(throttleFlag),
                          (int) throttleValue);
                  break;
                case DISK_IO_READ_PARAM:
                case DISK_IO_WRITE_PARAM:
                  throttleValue =
                      (long)
                          nonRestartSettableControllerFlagsBuilder
                              .getDiskFlags()
                              .getField(
                                  ControllerObjectTaskDiskFlags.Builder.getDescriptor()
                                      .findFieldByName(throttleFlag));
                  if (resetToDefaults) {
                    throttleValue =
                        getPresetThrottleValues(cInstanceTypeCores, type, universe)
                            .getDefaultValue();
                  } else if (providedThrottleValue >= 0) {
                    throttleValue =
                        capThrottleValue(
                            throttleFlag, providedThrottleValue, cInstanceTypeCores, universe);
                    toAddModify.put(throttleFlag, Long.toString(throttleValue));
                  }
                  nonRestartSettableControllerFlagsBuilder
                      .getDiskFlagsBuilder()
                      .setField(
                          ControllerObjectTaskDiskFlags.Builder.getDescriptor()
                              .findFieldByName(throttleFlag),
                          throttleValue);
                  break;
                default:
                  throw new RuntimeException("Unknown throttle param type");
              }
            });
  }

  // Iterate through each node and set throttle values.
  public void setThrottleParamsOnYbcServers(
      Universe universe,
      List<NodeDetails> tsNodes,
      ControllerFlagsSetRequest controllerFlagsSetRequest) {
    Integer ybcPort = universe.getUniverseDetails().communicationPorts.ybControllerrRpcPort;
    tsNodes.forEach(
        (n) -> {
          YbcClient client = null;
          try {
            String nodeIp = n.cloudInfo.private_ip;
            if (nodeIp == null || !n.isTserver) {
              return;
            }
            client = ybcClientService.getNewClient(nodeIp, ybcPort, universe);
            ControllerFlagsSetResponse controllerFlagsSetResponse =
                client.controllerFlagsSetRequest(controllerFlagsSetRequest);
            if (controllerFlagsSetResponse != null
                && !controllerFlagsSetResponse.getStatus().getCode().equals(ControllerStatus.OK)) {
              throw new RuntimeException(
                  String.format(
                      "Failed to set throttle params on node %s universe %s with error: %s",
                      nodeIp,
                      universe.getUniverseUUID().toString(),
                      controllerFlagsSetResponse.getStatus()));
            }
          } finally {
            ybcClientService.closeClient(client);
          }
        });
  }

  public YbcThrottleParametersResponse getThrottleParams(UUID universeUUID) {
    YbcClient ybcClient = null;
    try {
      ybcClient = getYbcClient(universeUUID);
      Map<String, Long> currentThrottleParamMap =
          getThrottleParamsAsFieldDescriptor(ybcClient).entrySet().stream()
              .collect(
                  Collectors.toMap(
                      k -> k.getKey().getName(), v -> ((Number) v.getValue()).longValue()));
      YbcThrottleParametersResponse throttleParamsResponse = new YbcThrottleParametersResponse();
      throttleParamsResponse.setThrottleParamsMap(
          getThrottleParamsMap(universeUUID, currentThrottleParamMap));
      return throttleParamsResponse;
    } catch (Exception e) {
      LOG.info(
          "Getting throttle params for universe {} failed with: {}", universeUUID, e.getMessage());
      throw new RuntimeException(e.getMessage());
    } finally {
      ybcClientService.closeClient(ybcClient);
    }
  }

  private Map<String, YbcThrottleParametersResponse.ThrottleParamValue> getThrottleParamsMap(
      UUID universeUUID, Map<String, Long> currentValues) {
    Universe u = Universe.getOrBadRequest(universeUUID);
    NodeDetails n = u.getTServersInPrimaryCluster().get(0);
    int numCores = getCoreCountForTserver(u, n);
    Map<String, YbcThrottleParametersResponse.ThrottleParamValue> throttleParams = new HashMap<>();
    throttleParams.put(
        GFlagsUtil.YBC_MAX_CONCURRENT_DOWNLOADS,
        new YbcThrottleParametersResponse.ThrottleParamValue(
            currentValues.get(GFlagsUtil.YBC_MAX_CONCURRENT_DOWNLOADS).longValue(),
            getPresetThrottleValues(numCores, ThrottleParamType.CONCURRENCY_PARAM, u)));
    throttleParams.put(
        GFlagsUtil.YBC_MAX_CONCURRENT_UPLOADS,
        new YbcThrottleParametersResponse.ThrottleParamValue(
            currentValues.get(GFlagsUtil.YBC_MAX_CONCURRENT_UPLOADS).longValue(),
            getPresetThrottleValues(numCores, ThrottleParamType.CONCURRENCY_PARAM, u)));
    throttleParams.put(
        GFlagsUtil.YBC_PER_DOWNLOAD_OBJECTS,
        new YbcThrottleParametersResponse.ThrottleParamValue(
            currentValues.get(GFlagsUtil.YBC_PER_DOWNLOAD_OBJECTS).longValue(),
            getPresetThrottleValues(numCores, ThrottleParamType.NUM_OBJECTS_PARAM, u)));
    throttleParams.put(
        GFlagsUtil.YBC_PER_UPLOAD_OBJECTS,
        new YbcThrottleParametersResponse.ThrottleParamValue(
            currentValues.get(GFlagsUtil.YBC_PER_UPLOAD_OBJECTS).longValue(),
            getPresetThrottleValues(numCores, ThrottleParamType.NUM_OBJECTS_PARAM, u)));
    throttleParams.put(
        GFlagsUtil.YBC_DISK_READ_BYTES_PER_SECOND,
        new YbcThrottleParametersResponse.ThrottleParamValue(
            currentValues.get(GFlagsUtil.YBC_DISK_READ_BYTES_PER_SECOND).longValue(),
            getPresetThrottleValues(
                0 /* Not applicable */, ThrottleParamType.DISK_IO_READ_PARAM, u)));
    throttleParams.put(
        GFlagsUtil.YBC_DISK_WRITE_BYTES_PER_SECOND,
        new YbcThrottleParametersResponse.ThrottleParamValue(
            currentValues.get(GFlagsUtil.YBC_DISK_WRITE_BYTES_PER_SECOND).longValue(),
            getPresetThrottleValues(
                0 /* Not applicable */, ThrottleParamType.DISK_IO_WRITE_PARAM, u)));
    return throttleParams;
  }

  @VisibleForTesting
  protected NonRestartSettableControllerFlags getControllerFlags(YbcClient ybcClient) {
    try {
      ControllerFlagsGetRequest controllerFlagsGetRequest =
          ControllerFlagsGetRequest.getDefaultInstance();
      ControllerFlagsGetResponse controllerFlagsGetResponse =
          ybcClient.controllerFlagsGetRequest(controllerFlagsGetRequest);
      if (controllerFlagsGetResponse == null) {
        throw new RuntimeException("Get throttle parameters: No response from YB-Controller");
      }
      if (!controllerFlagsGetResponse.getStatus().getCode().equals(ControllerStatus.OK)) {
        throw new RuntimeException(
            String.format(
                "Getting throttle params failed with exception: %s",
                controllerFlagsGetResponse.getStatus()));
      }
      return controllerFlagsGetResponse.getFlags();
    } catch (Exception e) {
      LOG.info("Fetching throttle params failed");
      throw new RuntimeException(e.getMessage());
    }
  }

  private Map<FieldDescriptor, Object> getThrottleParamsAsFieldDescriptor(YbcClient ybcClient) {
    NonRestartSettableControllerFlags throttleParams = getControllerFlags(ybcClient);
    Map<FieldDescriptor, Object> flags = new HashMap<>();
    throttleParams.getThrottleParams().getDescriptorForType().getFields().stream()
        .forEach(fD -> flags.put(fD, throttleParams.getThrottleParams().getField(fD)));
    throttleParams.getDiskFlags().getDescriptorForType().getFields().stream()
        .forEach(fD -> flags.put(fD, throttleParams.getDiskFlags().getField(fD)));
    return flags;
  }

  /* --- Throttle parameter methods end --- */

  public boolean deleteNfsDirectory(Backup backup) {
    YbcClient ybcClient = null;
    try {
      ybcClient = getYbcClient(backup.getUniverseUUID());
      CustomerConfigData configData =
          customerConfigService
              .getOrBadRequest(backup.getCustomerUUID(), backup.getBackupInfo().storageConfigUUID)
              .getDataObject();
      List<BackupServiceNfsDirDeleteRequest> nfsDirDeleteRequests =
          ((NFSUtil) storageUtilFactory.getStorageUtil("NFS"))
              .getBackupServiceNfsDirDeleteRequest(backup.getBackupParamsCollection(), configData);
      for (BackupServiceNfsDirDeleteRequest nfsDirDeleteRequest : nfsDirDeleteRequests) {
        BackupServiceNfsDirDeleteResponse nfsDirDeleteResponse =
            ybcClient.backupServiceNfsDirDelete(nfsDirDeleteRequest);
        if (!nfsDirDeleteResponse.getStatus().getCode().equals(ControllerStatus.OK)) {
          LOG.error(
              "Nfs Dir deletion for backup {} failed with error: {}.",
              backup.getBackupUUID(),
              nfsDirDeleteResponse.getStatus().getErrorMessage());
          return false;
        }
      }
    } catch (Exception e) {
      LOG.error("Backup {} deletion failed with error: {}", backup.getBackupUUID(), e.getMessage());
      return false;
    } finally {
      ybcClientService.closeClient(ybcClient);
    }
    LOG.debug("Nfs dir for backup {} is successfully deleted.", backup.getBackupUUID());
    return true;
  }

  public void abortBackupTask(
      UUID customerUUID, UUID backupUUID, String taskID, YbcClient ybcClient) {
    Backup backup = Backup.getOrBadRequest(customerUUID, backupUUID);
    try {
      BackupServiceTaskAbortRequest abortTaskRequest =
          BackupServiceTaskAbortRequest.newBuilder().setTaskId(taskID).build();
      BackupServiceTaskAbortResponse abortTaskResponse =
          ybcClient.backupServiceTaskAbort(abortTaskRequest);
      if (!abortTaskResponse.getStatus().getCode().equals(ControllerStatus.OK)) {
        LOG.error(
            "Aborting backup {} task errored out with {}.",
            backup.getBackupUUID(),
            abortTaskResponse.getStatus().getErrorMessage());
        return;
      }
      BackupServiceTaskResultRequest taskResultRequest =
          BackupServiceTaskResultRequest.newBuilder().setTaskId(taskID).build();
      BackupServiceTaskResultResponse taskResultResponse =
          ybcClient.backupServiceTaskResult(taskResultRequest);
      if (!taskResultResponse.getTaskStatus().equals(ControllerStatus.ABORT)) {
        LOG.error(
            "Aborting backup {} task errored out and is in {} state.",
            backup.getBackupUUID(),
            taskResultResponse.getTaskStatus());
        return;
      } else {
        LOG.info(
            "Backup {} task is successfully aborted on Yb-controller.", backup.getBackupUUID());
        deleteYbcBackupTask(taskID, ybcClient);
      }
    } catch (Exception e) {
      LOG.error(
          "Backup {} task abort failed with error: {}.", backup.getBackupUUID(), e.getMessage());
    }
  }

  public void abortRestoreTask(
      UUID customerUUID, UUID restoreUUID, String taskID, YbcClient ybcClient) {
    Optional<Restore> optionalRestore = Restore.fetchRestore(restoreUUID);
    if (!optionalRestore.isPresent()) {
      throw new PlatformServiceException(
          BAD_REQUEST, String.format("Invalid restore UUID: %s", restoreUUID));
    }
    Restore restore = optionalRestore.get();
    try {
      BackupServiceTaskAbortRequest abortTaskRequest =
          BackupServiceTaskAbortRequest.newBuilder().setTaskId(taskID).build();
      BackupServiceTaskAbortResponse abortTaskResponse =
          ybcClient.backupServiceTaskAbort(abortTaskRequest);
      if (!abortTaskResponse.getStatus().getCode().equals(ControllerStatus.OK)) {
        LOG.error(
            "Aborting restore {} task errored out with {}.",
            restore.getRestoreUUID(),
            abortTaskResponse.getStatus().getErrorMessage());
        return;
      }
      BackupServiceTaskResultRequest taskResultRequest =
          BackupServiceTaskResultRequest.newBuilder().setTaskId(taskID).build();
      BackupServiceTaskResultResponse taskResultResponse =
          ybcClient.backupServiceTaskResult(taskResultRequest);
      if (!taskResultResponse.getTaskStatus().equals(ControllerStatus.ABORT)) {
        LOG.error(
            "Aborting restore {} task errored out and is in {} state.",
            restore.getRestoreUUID(),
            taskResultResponse.getTaskStatus());
        return;
      } else {
        LOG.info(
            "Restore {} task is successfully aborted on Yb-controller.", restore.getRestoreUUID());
        deleteYbcBackupTask(taskID, ybcClient);
      }
    } catch (Exception e) {
      LOG.error(
          "Restore {} task abort failed with error: {}.", restore.getRestoreUUID(), e.getMessage());
    }
  }

  public void deleteYbcBackupTask(String taskID, YbcClient ybcClient) {
    try {
      BackupServiceTaskResultRequest taskResultRequest =
          BackupServiceTaskResultRequest.newBuilder().setTaskId(taskID).build();
      BackupServiceTaskResultResponse taskResultResponse =
          ybcClient.backupServiceTaskResult(taskResultRequest);
      if (taskResultResponse.getTaskStatus().equals(ControllerStatus.NOT_FOUND)) {
        return;
      }
      BackupServiceTaskDeleteRequest taskDeleteRequest =
          BackupServiceTaskDeleteRequest.newBuilder().setTaskId(taskID).build();
      BackupServiceTaskDeleteResponse taskDeleteResponse = null;
      int numRetries = 0;
      while (numRetries < MAX_SHORT_RETRIES) {
        taskDeleteResponse = ybcClient.backupServiceTaskDelete(taskDeleteRequest);
        if (!taskDeleteResponse.getStatus().getCode().equals(ControllerStatus.IN_PROGRESS)) {
          break;
        }
        Thread.sleep(WAIT_EACH_ATTEMPT_MS);
        numRetries++;
      }
      if (!taskDeleteResponse.getStatus().getCode().equals(ControllerStatus.OK)) {
        LOG.error(
            "Deleting task {} errored out and is in {} state.",
            taskID,
            taskDeleteResponse.getStatus());
        return;
      }
      LOG.info("Task {} is successfully deleted on Yb-controller.", taskID);
    } catch (Exception e) {
      LOG.error("Task {} deletion failed with error: {}", taskID, e.getMessage());
    }
  }

  public String downloadSuccessMarker(
      BackupServiceTaskCreateRequest downloadSuccessMarkerRequest,
      UUID universeUUID,
      String taskID) {
    YbcClient ybcClient = null;
    try {
      ybcClient = getYbcClient(universeUUID);
      return downloadSuccessMarker(downloadSuccessMarkerRequest, taskID, ybcClient);
    } finally {
      if (ybcClient != null) {
        ybcClientService.closeClient(ybcClient);
      }
    }
  }

  /** Returns the success marker of a backup. Throws when YB-Controller doesn't return it. */
  public String downloadSuccessMarker(
      BackupServiceTaskCreateRequest downloadSuccessMarkerRequest,
      String taskID,
      YbcClient ybcClient) {
    try {
      BackupServiceTaskCreateResponse downloadSuccessMarkerResponse =
          ybcClient.restoreNamespace(downloadSuccessMarkerRequest);
      if (downloadSuccessMarkerResponse == null) {
        throw new RuntimeException(
            "No response from YB-Controller for the download success marker request");
      }
      ControllerStatus createStatus = downloadSuccessMarkerResponse.getStatus().getCode();
      // EXISTS means an earlier submit of this same task id already registered the task on
      // YB-Controller. YbcClient retries UNAVAILABLE/DEADLINE_EXCEEDED internally, so the same
      // request can reach the server more than once, and the result of the already registered
      // task is still fetchable.
      if (!(createStatus.equals(ControllerStatus.OK)
          || createStatus.equals(ControllerStatus.EXISTS))) {
        throw new RuntimeException(
            String.format(
                "Failed to send download success marker request, failure status: %s",
                createStatus.name()));
      }
      BackupServiceTaskResultRequest downloadSuccessMarkerResultRequest =
          BackupServiceTaskResultRequest.newBuilder().setTaskId(taskID).build();
      Integer timeoutSecs =
          confGetter.getGlobalConf(GlobalConfKeys.ybcSuccessMarkerDownloadTimeoutSecs);
      // RetryTaskUntilCondition
      AtomicReference<BackupServiceTaskResultResponse> lastResult = new AtomicReference<>();
      AtomicInteger pollsOkWithoutMarker = new AtomicInteger();
      Supplier<BackupServiceTaskResultResponse> dsmResponseSupplier =
          () -> {
            BackupServiceTaskResultResponse dsmResponse =
                ybcClient.backupServiceTaskResult(downloadSuccessMarkerResultRequest);
            if (dsmResponse != null) {
              lastResult.set(dsmResponse);
              if (isOkWithoutMarker(dsmResponse)) {
                pollsOkWithoutMarker.incrementAndGet();
              }
            }
            return dsmResponse;
          };
      // Keep polling until the timeout on a null response, which means the result RPC itself
      // failed, and on OK without the marker for up to MAX_POLLS_OK_WITHOUT_MARKER polls.
      Predicate<BackupServiceTaskResultResponse> stopRetries =
          (dsmResponse) ->
              dsmResponse != null
                  && !(dsmResponse.getTaskStatus().equals(ControllerStatus.IN_PROGRESS)
                      || dsmResponse.getTaskStatus().equals(ControllerStatus.NOT_STARTED)
                      || (isOkWithoutMarker(dsmResponse)
                          && pollsOkWithoutMarker.get() < MAX_POLLS_OK_WITHOUT_MARKER));
      RetryTaskUntilCondition<BackupServiceTaskResultResponse> pollSuccessMarkerDownloadProgress =
          new RetryTaskUntilCondition<>(dsmResponseSupplier, stopRetries);
      boolean downloadCompleted =
          pollSuccessMarkerDownloadProgress.retryUntilCond(
              WAIT_EACH_SHORT_ATTEMPT_MS / 1000, timeoutSecs);
      if (!downloadCompleted) {
        BackupServiceTaskResultResponse lastSeenResponse = lastResult.get();
        String lastStatus;
        if (lastSeenResponse == null) {
          lastStatus = "no response from YB-Controller";
        } else if (isOkWithoutMarker(lastSeenResponse)) {
          lastStatus = "OK without the marker";
        } else {
          lastStatus = lastSeenResponse.getTaskStatus().name();
        }
        throw new RuntimeException(
            String.format(
                "Timed out after %d seconds waiting for success marker download, last known"
                    + " status: %s",
                timeoutSecs, lastStatus));
      }
      BackupServiceTaskResultResponse downloadSuccessMarkerResultResponse = lastResult.get();
      if (!downloadSuccessMarkerResultResponse.getTaskStatus().equals(ControllerStatus.OK)) {
        throw new RuntimeException(
            String.format(
                "Failed to download success marker, failure status: %s",
                downloadSuccessMarkerResultResponse.getTaskStatus().name()));
      }
      if (isOkWithoutMarker(downloadSuccessMarkerResultResponse)) {
        throw new RuntimeException(
            String.format(
                "YB-Controller reported the success marker download as done %d times without"
                    + " returning the marker, the marker file in storage may be empty",
                MAX_POLLS_OK_WITHOUT_MARKER));
      }
      LOG.info("Task {} on YB-Controller to fetch success marker is successful", taskID);
      return downloadSuccessMarkerResultResponse.getMetadataJson();
    } catch (CancellationException ce) {
      LOG.warn("Task {} on YB-Controller to fetch success marker was aborted.", taskID);
      // Rethrown with a non-null message, callers inspect the cancellation message.
      throw new CancellationException(
          String.format("Success marker download aborted for task %s", taskID));
    } catch (RuntimeException e) {
      LOG.error(
          "Task {} on YB-Controller to fetch success marker failed. Error: {}",
          taskID,
          e.getMessage(),
          e);
      throw e;
    } finally {
      // A task left registered on YB-Controller makes every subsequent attempt with the same
      // task id fail with EXISTS, so clean up on all paths.
      deleteYbcBackupTask(taskID, ybcClient);
    }
  }

  private static boolean isOkWithoutMarker(BackupServiceTaskResultResponse dsmResponse) {
    return dsmResponse.getTaskStatus().equals(ControllerStatus.OK)
        && StringUtils.isBlank(dsmResponse.getMetadataJson());
  }

  public BackupServiceTaskEnabledFeaturesResponse getEnabledBackupFeatures(UUID universeUUID) {
    YbcClient ybcClient = null;
    try {
      ybcClient = getYbcClient(universeUUID);
      return ybcClient.backupServiceTaskEnabledFeatures(
          BackupServiceTaskEnabledFeaturesRequest.getDefaultInstance());
    } catch (Exception e) {
      throw new RuntimeException(
          String.format(
              "Unable to fetch enabled backup features for Universe %s", universeUUID.toString()));
    } finally {
      ybcClientService.closeClient(ybcClient);
    }
  }

  /**
   * Validate Cloud config on YBC server. If YBC server is unavailable, it logs a warning message.
   *
   * @param nodeIP Use this node ip to create YBC client
   * @param universe The universe
   * @param csConfig The cloud store config to validate
   */
  public void validateCloudConfigIgnoreIfYbcUnavailable(
      String nodeIP, Universe universe, CloudStoreConfig csConfig) {
    int ybcPort = universe.getUniverseDetails().communicationPorts.ybControllerrRpcPort;
    YbcClient ybcClient = null;
    try {
      ybcClient = getYbcClient(nodeIP, ybcPort, universe);
    } catch (Exception e) {
      LOG.warn("Cannot check cloud config on node {} as YBC server is not available.", nodeIP);
      return;
    }
    try {
      validateCloudConfigWithClient(nodeIP, ybcClient, csConfig);
    } finally {
      ybcClientService.closeClient(ybcClient);
    }
  }

  /**
   * Validate Cloud store config credentials on YBC server. Throws exception on failure.
   *
   * @param nodeIP The node ip on which YBC client is created
   * @param csConfig The cloud store config to validate
   */
  public void validateCloudConfigWithClient(
      String nodeIP, YbcClient ybcClient, CloudStoreConfig csConfig) {
    try {
      BackupServiceValidateCloudConfigRequest validationRequest =
          BackupServiceValidateCloudConfigRequest.newBuilder().setCsConfig(csConfig).build();
      BackupServiceValidateCloudConfigResponse validationResponse =
          ybcClient.backupServiceValidateCloudConfig(validationRequest);
      if (validationResponse != null) {
        if (validationResponse.getStatus().getCode().equals(ControllerStatus.OK)) {
          LOG.debug("Cloud config validation successful on node {}", nodeIP);
        } else {
          throw new RuntimeException(
              String.format(
                  "Validating cloud config  on node %s failed with status code: %s error: %s",
                  nodeIP,
                  validationResponse.getStatus().getCode(),
                  validationResponse.getStatus().getErrorMessage()));
        }
      } else {
        throw new RuntimeException(
            String.format("Cloud config validation on node %s returned null response.", nodeIP));
      }
    } catch (Exception e) {
      throw new RuntimeException(e);
    }
  }

  public String getStableYbcVersion() {
    return confGetter.getGlobalConf(GlobalConfKeys.ybcStableVersion);
  }

  /**
   * @param universe
   * @param node
   * @return pair of string containing osType and archType of ybc-server-package
   */
  public Pair<String, String> getYbcPackageDetailsForNode(Universe universe, NodeDetails node) {
    Cluster nodeCluster = universe.getCluster(node.placementUuid);
    String ybSoftwareVersion = nodeCluster.userIntent.ybSoftwareVersion;
    Architecture arch = universe.getUniverseDetails().arch;
    String ybServerPackage =
        nodeManager.getYbServerPackageName(
            ybSoftwareVersion, getFirstRegion(universe, Objects.requireNonNull(nodeCluster)), arch);
    return Util.getYbcPackageDetailsFromYbServerPackage(ybServerPackage);
  }

  /**
   * @param universe
   * @param node
   * @param ybcVersion
   * @return Temp location of ybc server package on a DB node.
   */
  public String getYbcPackageTmpLocation(Universe universe, NodeDetails node, String ybcVersion) {
    Pair<String, String> ybcPackageDetails = getYbcPackageDetailsForNode(universe, node);
    String customTmpDirectory = GFlagsUtil.getCustomTmpDirectory(confGetter, node, universe);
    return String.format(
        "%s/ybc-%s-%s-%s.tar.gz",
        customTmpDirectory,
        ybcVersion,
        ybcPackageDetails.getFirst(),
        ybcPackageDetails.getSecond());
  }

  /**
   * @param universe
   * @param node
   * @param ybcVersion
   * @return complete file path of ybc server package present in YBA node.
   */
  public String getYbcServerPackageForNode(Universe universe, NodeDetails node, String ybcVersion) {
    Pair<String, String> ybcPackageDetails = getYbcPackageDetailsForNode(universe, node);
    ReleaseManager.ReleaseMetadata releaseMetadata =
        releaseManager.getYbcReleaseByVersion(
            ybcVersion, ybcPackageDetails.getFirst(), ybcPackageDetails.getSecond());
    Architecture arch = universe.getUniverseDetails().arch;
    String ybcServerPackage;
    if (arch != null) {
      ybcServerPackage = releaseMetadata.getFilePath(arch);
    } else {
      ybcServerPackage =
          releaseMetadata.getFilePath(
              getFirstRegion(
                  universe, Objects.requireNonNull(universe.getCluster(node.placementUuid))));
    }
    if (StringUtils.isBlank(ybcServerPackage)) {
      throw new RuntimeException("Ybc package cannot be empty.");
    }
    Matcher matcher = NodeManager.YBC_PACKAGE_PATTERN.matcher(ybcServerPackage);
    boolean matches = matcher.matches();
    if (!matches) {
      throw new RuntimeException(
          String.format(
              "Ybc package: %s does not follow the format required: %s",
              ybcServerPackage, NodeManager.YBC_PACKAGE_REGEX));
    }
    return ybcServerPackage;
  }

  // Ping check for YbcClient.
  public boolean ybcPingCheck(String nodeIp, Universe universe, int port) {
    YbcClient ybcClient = null;
    try {
      ybcClient = ybcClientService.getNewClient(nodeIp, port, universe);
      return ybcPingCheck(ybcClient);
    } finally {
      try {
        ybcClientService.closeClient(ybcClient);
      } catch (Exception e) {
      }
    }
  }

  public boolean ybcPingCheck(YbcClient ybcClient) {
    if (ybcClient == null) {
      return false;
    }
    try {
      long pingSeq = new Random().nextInt();
      PingResponse pingResponse =
          ybcClient.ping(PingRequest.newBuilder().setSequence(pingSeq).build());
      if (pingResponse != null && pingResponse.getSequence() == pingSeq) {
        return true;
      }
      return false;
    } catch (Exception e) {
      return false;
    }
  }

  /**
   * Return YBC client and corresponding node-ip pair if available. If enablePreference is set, the
   * order of trying nodes with YBC ping check is pre-defined. The highest preference is given to
   * master leader, followed by same AZ nodes, followed by same region nodes.
   *
   * @param universeUUID The universe UUID
   * @param enablePreference If trying nodes for YBC ping check should be based on preference
   * @return The YBC client - node_ip pair
   */
  public Pair<YbcClient, String> getAvailableYbcClientIpPair(
      UUID universeUUID, boolean enablePreference) {
    Universe universe = Universe.getOrBadRequest(universeUUID);
    if (enablePreference) {
      List<String> nodeIPsWithPreference = getPreferenceBasedYBCNodeIPsList(universe);
      int ybcPort = universe.getUniverseDetails().communicationPorts.ybControllerrRpcPort;
      return getAvailableYbcClientIpPair(nodeIPsWithPreference, ybcPort, universe);
    } else {
      return getAvailableYbcClientIpPair(universe, null);
    }
  }

  /**
   * Returns a YbcClient <-> node-ip pair if available, after doing a ping check. If
   * nodeIPListOverride provided in params is non-null, will attempt to create client with only that
   * node-ip. Throws RuntimeException if client creation fails.
   *
   * @param universeUUID
   * @param nodeIPListOverride
   */
  public Pair<YbcClient, String> getAvailableYbcClientIpPair(
      UUID universeUUID, @Nullable List<String> nodeIPListOverride) {
    Universe universe = Universe.getOrBadRequest(universeUUID);
    return getAvailableYbcClientIpPair(universe, nodeIPListOverride);
  }

  public Pair<YbcClient, String> getAvailableYbcClientIpPair(
      Universe universe, @Nullable List<String> nodeIPListOverride) {
    int ybcPort = universe.getUniverseDetails().communicationPorts.ybControllerrRpcPort;
    List<String> nodeIPs = new ArrayList<>();
    if (CollectionUtils.isNotEmpty(nodeIPListOverride)) {
      nodeIPs = nodeIPListOverride;
    } else {
      nodeIPs.addAll(
          universe.getRunningTserversInPrimaryCluster().stream()
              .map(nD -> nD.cloudInfo.private_ip)
              .collect(Collectors.toList()));
    }
    return getAvailableYbcClientIpPair(nodeIPs, ybcPort, universe);
  }

  public Pair<YbcClient, String> getAvailableYbcClientIpPair(
      List<String> nodeIps, int ybcPort, Universe universe) {
    for (String nodeIp : nodeIps) {
      YbcClient ybcClient = null;
      try {
        ybcClient = ybcClientService.getNewClient(nodeIp, ybcPort, universe);
        if (ybcPingCheck(ybcClient)) {
          return new Pair<YbcClient, String>(ybcClient, nodeIp);
        }
        ybcClient.close();
      } catch (Exception e) {
        if (ybcClient != null) {
          ybcClient.close();
        }
      }
    }
    throw new RuntimeException("YB-Controller servers unavailable");
  }

  public static List<String> getPreferenceBasedYBCNodeIPsList(Universe universe) {
    return getPreferenceBasedYBCNodeIPsList(universe, new HashSet<>());
  }

  public static List<String> getPreferenceBasedYBCNodeIPsList(
      Universe universe, Set<String> excludeNodeIPs) {
    NodeDetails leaderMasterNodeDetails = universe.getMasterLeaderNodeOrThrow();
    List<String> nodesToCheckInPreference = new ArrayList<>();
    String masterLeaderIP = leaderMasterNodeDetails.cloudInfo.private_ip;
    // Add master leader to first preference.
    if (leaderMasterNodeDetails.isTserver && !excludeNodeIPs.contains(masterLeaderIP)) {
      nodesToCheckInPreference.add(masterLeaderIP);
    }

    // Give second preference to same AZ nodes.
    Set<String> sameAZNodes =
        universe.getRunningTserversInPrimaryCluster().stream()
            .filter(
                nD ->
                    !nD.cloudInfo.private_ip.equals(masterLeaderIP)
                        && !excludeNodeIPs.contains(masterLeaderIP)
                        && nD.getAzUuid().equals(leaderMasterNodeDetails.getAzUuid()))
            .map(nD -> nD.cloudInfo.private_ip)
            .collect(Collectors.toSet());
    nodesToCheckInPreference.addAll(sameAZNodes);

    // Give third preference to same region nodes.
    List<String> regionSortedList =
        universe.getRunningTserversInPrimaryCluster().stream()
            .filter(
                nD ->
                    !nD.cloudInfo.private_ip.equals(masterLeaderIP)
                        && !excludeNodeIPs.contains(masterLeaderIP)
                        && !sameAZNodes.contains(nD.cloudInfo.private_ip))
            .sorted(
                Comparator.<NodeDetails, Boolean>comparing(
                        nD -> nD.getRegion().equals(leaderMasterNodeDetails.getRegion()))
                    .reversed())
            .map(nD -> nD.cloudInfo.private_ip)
            .collect(Collectors.toList());
    nodesToCheckInPreference.addAll(regionSortedList);
    return nodesToCheckInPreference;
  }

  public YbcClient getYbcClient(String nodeIp, int ybcPort, Universe universe) {
    return getAvailableYbcClientIpPair(Collections.singletonList(nodeIp), ybcPort, universe)
        .getFirst();
  }

  public YbcClient getYbcClient(List<String> nodeIps, int ybcPort, Universe universe) {
    return getAvailableYbcClientIpPair(nodeIps, ybcPort, universe).getFirst();
  }

  public YbcClient getYbcClient(UUID universeUUID) {
    return getYbcClient(universeUUID, null);
  }

  public YbcClient getYbcClient(UUID universeUUID, String nodeIp) {
    return getAvailableYbcClientIpPair(
            universeUUID, StringUtils.isBlank(nodeIp) ? null : Collections.singletonList(nodeIp))
        .getFirst();
  }

  public YbcClient getYbcClient(Universe universe, String nodeIp) {
    return getAvailableYbcClientIpPair(
            universe, StringUtils.isBlank(nodeIp) ? null : Collections.singletonList(nodeIp))
        .getFirst();
  }

  private Region getFirstRegion(Universe universe, Cluster cluster) {
    Customer customer = Customer.get(universe.getCustomerId());
    UUID providerUuid = UUID.fromString(cluster.userIntent.provider);
    UUID regionUuid = cluster.userIntent.regionList.get(0);
    return Region.getOrBadRequest(customer.getUuid(), providerUuid, regionUuid);
  }

  @VisibleForTesting
  protected int getCoreCountForTserver(Universe u, NodeDetails n) {
    int hardwareConcurrency = 2;
    UserIntent userIntent = u.getUniverseDetails().getClusterByUuid(n.placementUuid).userIntent;
    if (!(Util.isKubernetesBasedUniverse(u)
        && confGetter.getGlobalConf(GlobalConfKeys.usek8sCustomResources))) {
      hardwareConcurrency =
          (int)
              Math.ceil(
                  InstanceType.getOrBadRequest(
                          UUID.fromString(userIntent.provider), n.cloudInfo.instance_type)
                      .getNumCores());
    } else {
      if (userIntent.tserverK8SNodeResourceSpec != null) {
        hardwareConcurrency = (int) Math.ceil(userIntent.tserverK8SNodeResourceSpec.cpuCoreCount);
      } else {
        LOG.warn(
            "Could not determine hardware concurrency based on resource spec, assuming default");
      }
    }
    return hardwareConcurrency;
  }

  public void copyYbcPackagesOnK8s(
      Map<String, String> config,
      Universe universe,
      NodeDetails nodeDetails,
      String ybcSoftwareVersion,
      Map<String, String> ybcGflagsMap) {
    // We will run uname -m to get the architecture of the node
    // Ideally all nodes in the cluster should be same but
    // we may support mixed mode clusters in future
    // This logic should still work for them.
    List<String> unameCommandArgs = Arrays.asList("uname", "-m");
    String architecture =
        kubernetesManagerFactory
            .getManager()
            .executeCommandInPodContainer(
                config,
                nodeDetails.cloudInfo.kubernetesNamespace,
                nodeDetails.cloudInfo.kubernetesPodName,
                "yb-controller",
                unameCommandArgs);
    ReleaseManager.ReleaseMetadata releaseMetadata;
    if ("x86_64".equals(architecture)) {
      releaseMetadata =
          releaseManager.getYbcReleaseByVersion(
              ybcSoftwareVersion,
              OsType.LINUX.toString().toLowerCase(),
              Architecture.x86_64.name().toLowerCase());
    } else if ("aarch64".equals(architecture)) {
      releaseMetadata =
          releaseManager.getYbcReleaseByVersion(
              ybcSoftwareVersion,
              OsType.EL8.toString().toLowerCase(),
              Architecture.aarch64.name().toLowerCase());
    } else {
      throw new RuntimeException("Unsupported architecture: " + architecture);
    }

    String ybcPackage = releaseMetadata.filePath;
    UUID providerUUID =
        UUID.fromString(universe.getCluster(nodeDetails.placementUuid).userIntent.provider);
    Provider provider =
        Provider.get(Customer.get(universe.getCustomerId()).getUuid(), providerUUID);
    boolean listenOnAllInterfaces =
        confGetter.getConfForScope(provider, ProviderConfKeys.ybcListenOnAllInterfacesK8s);
    int hardwareConcurrency = getCoreCountForTserver(universe, nodeDetails);
    Map<String, String> ybcGflags =
        GFlagsUtil.getYbcFlagsForK8s(
            universe,
            nodeDetails.nodeName,
            listenOnAllInterfaces,
            hardwareConcurrency,
            ybcGflagsMap,
            confGetter);
    if (RpcClientCert.isClientCertRequired(universe)) {
      ybcGflags.putIfAbsent(GFlagsUtil.YBC_REQUIRE_CLIENT_CERTIFICATES, "true");
    }
    try {
      Path confFilePath =
          fileHelperService.createTempFile(
              universe.getUniverseUUID().toString() + "_" + nodeDetails.nodeName, ".conf");
      Files.write(
          confFilePath,
          () ->
              ybcGflags.entrySet().stream()
                  .<CharSequence>map(e -> "--" + e.getKey() + "=" + e.getValue())
                  .iterator());
      kubernetesManagerFactory
          .getManager()
          .copyFileToPod(
              config,
              nodeDetails.cloudInfo.kubernetesNamespace,
              nodeDetails.cloudInfo.kubernetesPodName,
              "yb-controller",
              confFilePath.toAbsolutePath().toString(),
              "/mnt/disk0/yw-data/controller/conf/server.conf");
      kubernetesManagerFactory
          .getManager()
          .copyFileToPod(
              config,
              nodeDetails.cloudInfo.kubernetesNamespace,
              nodeDetails.cloudInfo.kubernetesPodName,
              "yb-controller",
              ybcPackage,
              "/mnt/disk0/yw-data/controller/tmp/");
    } catch (Exception ex) {
      LOG.error(ex.getMessage(), ex);
      throw new RuntimeException("Could not upload the ybc contents", ex);
    }
  }

  public void performActionOnYbcK8sNode(
      Map<String, String> config, NodeDetails nodeDetails, List<String> commandArgs) {
    kubernetesManagerFactory
        .getManager()
        .executeCommandInPodContainer(
            config,
            nodeDetails.cloudInfo.kubernetesNamespace,
            nodeDetails.cloudInfo.kubernetesPodName,
            "yb-controller",
            commandArgs);
  }

  public void waitForYbc(Universe universe, Set<NodeDetails> nodeDetailsSet) {
    waitForYbc(universe, nodeDetailsSet, MAX_NUM_RETRIES);
  }

  public void waitForYbc(Universe universe, Set<NodeDetails> nodeDetailsSet, int numRetries) {
    int ybcPort = universe.getUniverseDetails().communicationPorts.ybControllerrRpcPort;
    String errMsg = "";

    LOG.info("Universe uuid: {}, ybcPort: {} to be used", universe.getUniverseUUID(), ybcPort);
    YbcClient client = null;
    boolean isYbcConfigured = true;
    Random rand = new Random();
    for (NodeDetails node : nodeDetailsSet) {
      String nodeIp = node.cloudInfo.private_ip;
      LOG.info("Node IP: {} to connect to YBC", nodeIp);

      try {
        client = ybcClientService.getNewClient(nodeIp, ybcPort, universe);
        if (client == null) {
          throw new Exception("Could not create Ybc client.");
        }
        LOG.info("Node IP: {} Client created", nodeIp);
        long seqNum = rand.nextInt();
        PingRequest pingReq = PingRequest.newBuilder().setSequence(seqNum).build();
        int numTries = 0;
        do {
          LOG.info("Node IP: {} Making a ping request", nodeIp);
          PingResponse pingResp = client.ping(pingReq);
          if (pingResp != null && pingResp.getSequence() == seqNum) {
            LOG.info("Node IP: {} Ping successful", nodeIp);
            break;
          } else if (pingResp == null) {
            numTries++;
            long waitTimeInMillis =
                INITIAL_SLEEP_TIME_IN_MS + INCREMENTAL_SLEEP_TIME_IN_MS * (numTries - 1);
            LOG.info(
                "Node IP: {} Ping not complete. Sleeping for {} millis", nodeIp, waitTimeInMillis);
            Duration duration = Duration.ofMillis(waitTimeInMillis);
            Thread.sleep(duration.toMillis());
            if (numTries <= numRetries) {
              LOG.info("Node IP: {} Ping not complete. Continuing", nodeIp);
              continue;
            }
          }
          if (numTries > numRetries) {
            LOG.info("Node IP: {} Ping failed. Exceeded max retries", nodeIp);
            errMsg = String.format("Exceeded max retries: %s", numRetries);
            isYbcConfigured = false;
            break;
          } else if (pingResp.getSequence() != seqNum) {
            errMsg =
                String.format(
                    "Returned incorrect seqNum. Expected: %s, Actual: %s",
                    seqNum, pingResp.getSequence());
            isYbcConfigured = false;
            break;
          }
        } while (true);
      } catch (Exception e) {
        LOG.error("{} hit error : {}", "WaitForYbcServer", e.getMessage());
        throw new RuntimeException(e);
      } finally {
        ybcClientService.closeClient(client);
        if (!isYbcConfigured) {
          throw new RuntimeException(
              String.format("Exception in pinging yb-controller server at %s: %s", nodeIp, errMsg));
        }
      }
    }
  }

  public AnsibleConfigureServers.Params getAnsibleConfigureYbcServerTaskParams(
      Universe universe,
      NodeDetails node,
      Map<String, String> gflags,
      UpgradeTaskType type,
      UpgradeTaskSubType subType) {
    UserIntent userIntent =
        universe.getUniverseDetails().getClusterByUuid(node.placementUuid).userIntent;
    AnsibleConfigureServers.Params params = new AnsibleConfigureServers.Params();
    // Add the universe uuid.
    params.setUniverseUUID(universe.getUniverseUUID());
    params.allowInsecure = universe.getUniverseDetails().allowInsecure;
    params.setTxnTableWaitCountFlag = universe.getUniverseDetails().setTxnTableWaitCountFlag;

    UUID custUUID = Customer.get(universe.getCustomerId()).getUuid();
    params.callhomeLevel = CustomerConfig.getCallhomeLevel(custUUID);
    params.rootCA = universe.getUniverseDetails().rootCA;
    params.setClientRootCA(universe.getUniverseDetails().getClientRootCA());
    params.rootAndClientRootCASame = universe.getUniverseDetails().rootAndClientRootCASame;

    // Add testing flag.
    params.itestS3PackagePath = universe.getUniverseDetails().itestS3PackagePath;
    params.gflags = gflags;

    // Set the device information (numVolumes, volumeSize, etc.)
    params.deviceInfo = userIntent.evaluateDeviceInfoForNode(node);
    // Add the node name.
    params.nodeName = node.nodeName;
    // Add the az uuid.
    params.azUuid = node.azUuid;
    // Add in the node placement uuid.
    params.placementUuid = node.placementUuid;
    // Sets the isMaster field
    params.isMaster = node.isMaster;
    params.enableYSQL = userIntent.enableYSQL;
    params.enableConnectionPooling = userIntent.enableConnectionPooling;
    params.enableYCQL = userIntent.enableYCQL;
    params.enableYCQLAuth = userIntent.enableYCQLAuth;
    params.enableYSQLAuth = userIntent.enableYSQLAuth;

    // The software package to install for this cluster.
    params.ybSoftwareVersion = userIntent.ybSoftwareVersion;

    params.instanceType = node.cloudInfo.instance_type;
    params.enableNodeToNodeEncrypt = userIntent.enableNodeToNodeEncrypt;
    params.enableClientToNodeEncrypt = userIntent.enableClientToNodeEncrypt;
    params.enableYEDIS = userIntent.enableYEDIS;

    params.setEnableYbc(universe.getUniverseDetails().isEnableYbc());
    params.setYbcSoftwareVersion(getStableYbcVersion());
    params.installYbc = universe.getUniverseDetails().installYbc;
    params.setYbcInstalled(universe.getUniverseDetails().isYbcInstalled());
    params.ybcGflags = gflags;
    params.type = type;
    params.setProperty("processType", ServerType.CONTROLLER.toString());
    params.setProperty("taskSubType", subType.toString());
    return params;
  }

  public static Map<String, String> convertYbcFlagsToMap(YbcGflags ybcGflags)
      throws IllegalAccessException {
    Map<String, String> map = new HashMap<>();

    Class<?> clazz = ybcGflags.getClass();
    for (Field field : clazz.getDeclaredFields()) {
      if (field.getName().equalsIgnoreCase("ybcGflagsMetadata")) {
        continue;
      }
      field.setAccessible(true);
      String fieldName = field.getName();
      Object value = field.get(ybcGflags);

      if (value != null) {
        map.put(fieldName, value.toString());
      }
    }
    return map;
  }
}
