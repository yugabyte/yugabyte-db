// Copyright (c) YugabyteDB, Inc.
package api.v2.mappers;

import api.v2.models.CloudSpecificInfo;
import api.v2.models.ClusterGFlags;
import api.v2.models.EncryptionAtRestInfo;
import api.v2.models.EncryptionAtRestSpec;
import api.v2.models.EncryptionInTransitSpec;
import api.v2.models.NodeDetails;
import api.v2.models.NodeDetails.MasterStateEnum;
import api.v2.models.UniverseCreateSpec;
import api.v2.models.UniverseEditSpec;
import api.v2.models.UniverseInfo;
import api.v2.models.UniverseSettings;
import api.v2.models.UniverseSpec;
import api.v2.models.XClusterInfo;
import api.v2.models.YCQLSpec;
import api.v2.models.YSQLSpec;
import api.v2.models.YbSoftwareDetails;
import com.yugabyte.yw.cloud.PublicCloudConstants.Architecture;
import com.yugabyte.yw.common.gflags.GFlagGroup.GroupName;
import com.yugabyte.yw.forms.CertsRotateParams;
import com.yugabyte.yw.forms.EncryptionAtRestConfig;
import com.yugabyte.yw.forms.ExportTelemetryConfigParams;
import com.yugabyte.yw.forms.FinalizeUpgradeParams;
import com.yugabyte.yw.forms.GFlagsUpgradeParams;
import com.yugabyte.yw.forms.KubernetesGFlagsUpgradeParams;
import com.yugabyte.yw.forms.KubernetesOverridesUpgradeParams;
import com.yugabyte.yw.forms.MetricsExportConfigParams;
import com.yugabyte.yw.forms.MigrateKubernetesNamingStyleParams;
import com.yugabyte.yw.forms.ProxyConfigUpdateParams;
import com.yugabyte.yw.forms.QueryLogConfigParams;
import com.yugabyte.yw.forms.ResizeNodeParams;
import com.yugabyte.yw.forms.RestartTaskParams;
import com.yugabyte.yw.forms.RollbackUpgradeParams;
import com.yugabyte.yw.forms.SoftwareUpgradeParams;
import com.yugabyte.yw.forms.SystemdUpgradeParams;
import com.yugabyte.yw.forms.ThirdpartySoftwareUpgradeParams;
import com.yugabyte.yw.forms.TlsToggleParams;
import com.yugabyte.yw.forms.UniverseConfigureTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UpgradeTaskParams;
import com.yugabyte.yw.forms.VMImageUpgradeParams;
import com.yugabyte.yw.models.helpers.NodeDetails.MasterState;
import com.yugabyte.yw.models.helpers.TaskType;
import java.util.List;
import org.mapstruct.BeanMapping;
import org.mapstruct.Context;
import org.mapstruct.DecoratedWith;
import org.mapstruct.InheritConfiguration;
import org.mapstruct.InheritInverseConfiguration;
import org.mapstruct.Mapper;
import org.mapstruct.Mapping;
import org.mapstruct.MappingTarget;
import org.mapstruct.NullValueMappingStrategy;
import org.mapstruct.ValueMapping;
import org.mapstruct.ValueMappings;
import org.mapstruct.control.DeepClone;
import org.mapstruct.factory.Mappers;
import play.mvc.Http.Request;

@DecoratedWith(UniverseDefinitionTaskParamsDecorator.class)
@Mapper(
    config = CentralConfig.class,
    mappingControl = DeepClone.class,
    uses = {
      ClusterMapper.class,
      UserMapper.class,
      DateTimeMapper.class,
      CommunicationPortsMapper.class
    })
public interface UniverseDefinitionTaskParamsMapper {
  public static UniverseDefinitionTaskParamsMapper INSTANCE =
      Mappers.getMapper(UniverseDefinitionTaskParamsMapper.class);

  @Mapping(target = "allProviderUUIDs", ignore = true)
  @Mapping(target = "allCloudTypes", ignore = true)
  @Mapping(target = "allImageBundles", ignore = true)
  @Mapping(target = "providerProxyConfigs", ignore = true)
  @Mapping(target = "AZProxyConfigMap", ignore = true)
  public UniverseDefinitionTaskParams.UserIntent userIntentToUserIntent(
      UniverseDefinitionTaskParams.UserIntent userIntent, @Context Request request);

  @InheritConfiguration(name = "defaultMapping")
  public UniverseConfigureTaskParams toUniverseConfigureTaskParams(
      UniverseDefinitionTaskParams source, @Context Request request);

  @InheritConfiguration(name = "defaultMapping")
  public GFlagsUpgradeParams toGFlagsUpgradeParams(
      UniverseDefinitionTaskParams source, @Context Request request);

  @InheritConfiguration(name = "defaultMapping")
  public KubernetesGFlagsUpgradeParams toKubernetesGFlagsUpgradeParams(
      UniverseDefinitionTaskParams source, @Context Request request);

  @InheritConfiguration(name = "defaultMapping")
  public SoftwareUpgradeParams toSoftwareUpgradeParams(
      UniverseDefinitionTaskParams source, @Context Request request);

  @InheritConfiguration(name = "defaultMapping")
  public RollbackUpgradeParams toRollbackUpgradeParams(
      UniverseDefinitionTaskParams source, @Context Request request);

  @InheritConfiguration(name = "defaultMapping")
  public FinalizeUpgradeParams toFinalizeUpgradeParams(
      UniverseDefinitionTaskParams source, @Context Request request);

  @InheritConfiguration(name = "defaultMapping")
  public ThirdpartySoftwareUpgradeParams toThirdpartySoftwareUpgradeParams(
      UniverseDefinitionTaskParams source, @Context Request request);

  @InheritConfiguration(name = "defaultMapping")
  public MigrateKubernetesNamingStyleParams toMigrateKubernetesNamingStyleParams(
      UniverseDefinitionTaskParams source, @Context Request request);

  @InheritConfiguration(name = "defaultMapping")
  public UpgradeTaskParams toUpgradeTaskParams(
      UniverseDefinitionTaskParams source, @Context Request request);

  @InheritConfiguration(name = "defaultMapping")
  public RestartTaskParams toRestartTaskParams(
      UniverseDefinitionTaskParams source, @Context Request request);

  @InheritConfiguration(name = "defaultMapping")
  public SystemdUpgradeParams toSystemdUpgradeParams(
      UniverseDefinitionTaskParams source, @Context Request request);

  @InheritConfiguration(name = "defaultMapping")
  public TlsToggleParams toTlsToggleParams(
      UniverseDefinitionTaskParams source, @Context Request request);

  @InheritConfiguration(name = "defaultMapping")
  public CertsRotateParams toCertsRotateParams(
      UniverseDefinitionTaskParams source, @Context Request request);

  @InheritConfiguration(name = "defaultMapping")
  public KubernetesOverridesUpgradeParams toKubernetesOverridesUpgradeParams(
      UniverseDefinitionTaskParams source, @Context Request request);

  @InheritConfiguration(name = "defaultMapping")
  public QueryLogConfigParams toQueryLogConfigParams(
      UniverseDefinitionTaskParams source, @Context Request request);

  @InheritConfiguration(name = "defaultMapping")
  public MetricsExportConfigParams toMetricsExportConfigParams(
      UniverseDefinitionTaskParams source, @Context Request request);

  @InheritConfiguration(name = "defaultMapping")
  public ExportTelemetryConfigParams toExportTelemetryConfigParams(
      UniverseDefinitionTaskParams source, @Context Request request);

  @InheritConfiguration(name = "defaultMapping")
  public ResizeNodeParams toResizeNodeParams(
      UniverseDefinitionTaskParams source, @Context Request request);

  @InheritConfiguration(name = "defaultMapping")
  public ProxyConfigUpdateParams toProxyConfigUpdateParams(
      UniverseDefinitionTaskParams source, @Context Request request);

  @InheritConfiguration(name = "defaultMapping")
  public VMImageUpgradeParams toVMImageUpgradeParams(
      UniverseDefinitionTaskParams source, @Context Request request);

  @Mapping(target = "spec", source = ".")
  UniverseCreateSpec toV2UniverseCreateSpec(UniverseDefinitionTaskParams v1UniverseTaskParams);

  @Mapping(target = "overridePrebuiltAmiDbVersion", source = "overridePrebuiltAmiDBVersion")
  @Mapping(target = "encryptionAtRestSpec", source = "encryptionAtRestConfig")
  @Mapping(target = "encryptionInTransitSpec", source = ".")
  @Mapping(target = "networkingSpec.communicationPorts", source = "communicationPorts")
  @Mapping(target = "universeSettings", source = "universeSettings")
  @Mapping(target = "ysql", source = ".")
  @Mapping(target = "ycql", source = ".")
  UniverseSpec toV2UniverseSpec(UniverseDefinitionTaskParams v1UniverseTaskParams);

  @InheritConfiguration(name = "defaultMapping")
  @InheritInverseConfiguration(name = "toV2UniverseSpec")
  UniverseDefinitionTaskParams toV1UniverseDefinitionTaskParams(UniverseSpec universeSpec);

  // This mapping is overridden in the Decorator, and only that version is used.
  @InheritInverseConfiguration(name = "toV2UniverseCreateSpec")
  UniverseDefinitionTaskParams toV1UniverseDefinitionTaskParamsFromCreateSpec(
      UniverseCreateSpec universeCreateSpec);

  @Mapping(target = "universeSettings", source = "universeSettings")
  UniverseDefinitionTaskParams toV1UniverseDefinitionTaskParamsFromEditSpec(
      UniverseEditSpec universeEditSpec,
      @MappingTarget UniverseDefinitionTaskParams v1UniverseDefinitionTaskParams);

  @Mapping(target = "universeUuid", source = "universeUUID")
  @Mapping(target = "updatingTaskUuid", source = "updatingTaskUUID")
  @Mapping(target = "encryptionAtRestInfo", source = "encryptionAtRestConfig")
  @Mapping(target = "ybaUrl", source = "platformUrl")
  @Mapping(target = "previousYbSoftwareDetails", source = "prevYBSoftwareConfig")
  @Mapping(target = "previousTaskUuid", source = "previousTaskUUID")
  UniverseInfo toV2UniverseInfo(UniverseDefinitionTaskParams v1UniverseTaskParams);

  // below methods are used implicitly to generate other mapping

  // These fields are computable, so omitting them in mapper.
  @Mapping(target = "sourceXClusterConfigs", ignore = true)
  @Mapping(target = "targetXClusterConfigs", ignore = true)
  UniverseDefinitionTaskParams.XClusterInfo toXClusterInfo(
      UniverseDefinitionTaskParams.XClusterInfo source, @Context Request request);

  @Mapping(target = "sourceXClusterConfigs", ignore = true)
  @Mapping(target = "targetXClusterConfigs", ignore = true)
  XClusterInfo toV2XClusterInfo(UniverseDefinitionTaskParams.XClusterInfo source);

  UniverseSettings toV2UniverseSettings(
      UniverseDefinitionTaskParams.UniverseSettings universeSettings);

  UniverseDefinitionTaskParams.UniverseSettings toV1UniverseSettings(
      UniverseSettings universeSettings);

  @ValueMappings({
    @ValueMapping(target = "X86_64", source = "x86_64"),
    @ValueMapping(target = "AARCH64", source = "aarch64")
  })
  UniverseCreateSpec.ArchEnum toV2CreateSpecArch(Architecture arch);

  @InheritInverseConfiguration(name = "toV2CreateSpecArch")
  Architecture toV1Arch(UniverseCreateSpec.ArchEnum arch);

  @ValueMappings({
    @ValueMapping(target = "X86_64", source = "x86_64"),
    @ValueMapping(target = "AARCH64", source = "aarch64")
  })
  UniverseInfo.ArchEnum toV2UniverseInfoArch(Architecture arch);

  @InheritInverseConfiguration(name = "toV2UniverseInfoArch")
  Architecture toV1ArchFromInfo(UniverseInfo.ArchEnum arch);

  @Mapping(target = "kmsConfigUuid", source = "kmsConfigUUID")
  EncryptionAtRestSpec toV2EncryptionAtRestSpec(EncryptionAtRestConfig v1EncryptionAtRestConfig);

  @InheritInverseConfiguration
  @Mapping(target = "type", constant = "DATA_KEY")
  @Mapping(
      target = "opType",
      expression =
          "java(v2EncryptionAtRestSpec.getKmsConfigUuid() != null ?"
              + " com.yugabyte.yw.forms.EncryptionAtRestConfig.OpType.ENABLE :"
              + " com.yugabyte.yw.forms.EncryptionAtRestConfig.OpType.UNDEFINED)")
  @BeanMapping(nullValueMappingStrategy = NullValueMappingStrategy.RETURN_DEFAULT)
  EncryptionAtRestConfig toV1EncryptionAtRestConfig(EncryptionAtRestSpec v2EncryptionAtRestSpec);

  @Mapping(target = "encryptionAtRestStatus", source = "encryptionAtRestEnabled")
  EncryptionAtRestInfo toV2EncryptionAtRestInfo(EncryptionAtRestConfig v1EncryptionAtRestConfig);

  // copy EIT from primary cluster to top-level in v2
  default EncryptionInTransitSpec toV2EncryptionInTransitSpec(
      UniverseDefinitionTaskParams universeDetails) {
    UserIntent primaryUserIntent = universeDetails.getPrimaryCluster().userIntent;
    return new EncryptionInTransitSpec()
        .enableNodeToNodeEncrypt(primaryUserIntent.enableNodeToNodeEncrypt)
        .enableClientToNodeEncrypt(primaryUserIntent.enableClientToNodeEncrypt)
        .useNodeToNodeClientCerts(primaryUserIntent.useNodeToNodeClientCerts)
        .rootCa(universeDetails.rootCA)
        .clientRootCa(universeDetails.getClientRootCA())
        .rootAndClientRootCaSame(universeDetails.rootAndClientRootCASame);
  }

  default YSQLSpec toV2YsqlSpec(UniverseDefinitionTaskParams universeDetails) {
    UserIntent primaryUserIntent = universeDetails.getPrimaryCluster().userIntent;
    return new YSQLSpec()
        .enable(primaryUserIntent.enableYSQL)
        .enableAuth(primaryUserIntent.enableYSQLAuth)
        .password(primaryUserIntent.ysqlPassword)
        .enableConnectionPooling(primaryUserIntent.enableConnectionPooling);
  }

  default YCQLSpec toV2YcqlSpec(UniverseDefinitionTaskParams universeDetails) {
    UserIntent primaryUserIntent = universeDetails.getPrimaryCluster().userIntent;
    return new YCQLSpec()
        .enable(primaryUserIntent.enableYCQL)
        .enableAuth(primaryUserIntent.enableYCQLAuth)
        .password(primaryUserIntent.ycqlPassword);
  }

  String taskTypeEnumString(TaskType taskType);

  @ValueMappings({
    @ValueMapping(target = "READY", source = "Ready"),
    @ValueMapping(target = "UPGRADING", source = "Upgrading"),
    @ValueMapping(target = "UPGRADEFAILED", source = "UpgradeFailed"),
    @ValueMapping(target = "PREFINALIZE", source = "PreFinalize"),
    @ValueMapping(target = "FINALIZING", source = "Finalizing"),
    @ValueMapping(target = "FINALIZEFAILED", source = "FinalizeFailed"),
    @ValueMapping(target = "ROLLINGBACK", source = "RollingBack"),
    @ValueMapping(target = "ROLLBACKFAILED", source = "RollbackFailed"),
    @ValueMapping(target = "PAUSED", source = "Paused")
  })
  UniverseInfo.SoftwareUpgradeStateEnum mapSoftwareUpgradeState(
      UniverseDefinitionTaskParams.SoftwareUpgradeState state);

  @ValueMappings({
    @ValueMapping(target = "NONE", source = "None"),
    @ValueMapping(target = "TOSTART", source = "ToStart"),
    @ValueMapping(target = "CONFIGURED", source = "Configured"),
    @ValueMapping(target = "TOSTOP", source = "ToStop")
  })
  MasterStateEnum mapMasterState(MasterState state);

  @Mapping(target = "disksAreMountedByUuid", source = "disksAreMountedByUUID")
  NodeDetails toV2NodeDetails(com.yugabyte.yw.models.helpers.NodeDetails v1NodeDetails);

  @Mapping(target = "assignPublicIp", source = "assignPublicIP")
  @Mapping(target = "instanceType", source = "instance_type")
  @Mapping(target = "mountRoots", source = "mount_roots")
  @Mapping(target = "privateDns", source = "private_dns")
  @Mapping(target = "privateIp", source = "private_ip")
  @Mapping(target = "publicDns", source = "public_dns")
  @Mapping(target = "publicIp", source = "public_ip")
  @Mapping(target = "rootVolume", source = "root_volume")
  @Mapping(target = "secondaryPrivateIp", source = "secondary_private_ip")
  @Mapping(target = "secondarySubnetId", source = "secondary_subnet_id")
  @Mapping(target = "subnetId", source = "subnet_id")
  CloudSpecificInfo toV2CloudSpecificInfo(
      com.yugabyte.yw.models.helpers.CloudSpecificInfo cloudSpecificInfo);

  @ValueMappings({
    @ValueMapping(target = "TOBEADDED", source = "ToBeAdded"),
    @ValueMapping(target = "INSTANCECREATED", source = "InstanceCreated"),
    @ValueMapping(target = "SERVERSETUP", source = "ServerSetup"),
    @ValueMapping(target = "TOJOINCLUSTER", source = "ToJoinCluster"),
    @ValueMapping(target = "REPROVISIONING", source = "Reprovisioning"),
    @ValueMapping(target = "PROVISIONED", source = "Provisioned"),
    @ValueMapping(target = "SOFTWAREINSTALLED", source = "SoftwareInstalled"),
    @ValueMapping(target = "UPGRADESOFTWARE", source = "UpgradeSoftware"),
    @ValueMapping(target = "UPGRADEMASTERSOFTWARE", source = "UpgradeMasterSoftware"),
    @ValueMapping(target = "ROLLBACKUPGRADE", source = "RollbackUpgrade"),
    @ValueMapping(target = "FINALIZEUPGRADE", source = "FinalizeUpgrade"),
    @ValueMapping(target = "UPDATEGFLAGS", source = "UpdateGFlags"),
    @ValueMapping(target = "LIVE", source = "Live"),
    @ValueMapping(target = "STOPPING", source = "Stopping"),
    @ValueMapping(target = "STARTING", source = "Starting"),
    @ValueMapping(target = "STOPPED", source = "Stopped"),
    @ValueMapping(target = "UNREACHABLE", source = "Unreachable"),
    @ValueMapping(target = "METRICSUNAVAILABLE", source = "MetricsUnavailable"),
    @ValueMapping(target = "TOBEREMOVED", source = "ToBeRemoved"),
    @ValueMapping(target = "REMOVING", source = "Removing"),
    @ValueMapping(target = "REMOVED", source = "Removed"),
    @ValueMapping(target = "ADDING", source = "Adding"),
    @ValueMapping(target = "BEINGDECOMMISSIONED", source = "BeingDecommissioned"),
    @ValueMapping(target = "DECOMMISSIONED", source = "Decommissioned"),
    @ValueMapping(target = "UPDATECERT", source = "UpdateCert"),
    @ValueMapping(target = "TOGGLETLS", source = "ToggleTls"),
    @ValueMapping(target = "CONFIGUREDBAPIS", source = "ConfigureDBApis"),
    @ValueMapping(target = "RESIZING", source = "Resizing"),
    @ValueMapping(target = "SYSTEMDUPGRADE", source = "SystemdUpgrade"),
    @ValueMapping(target = "TERMINATING", source = "Terminating"),
    @ValueMapping(target = "TERMINATED", source = "Terminated"),
    @ValueMapping(target = "REBOOTING", source = "Rebooting"),
    @ValueMapping(target = "HARDREBOOTING", source = "HardRebooting"),
    @ValueMapping(target = "VMIMAGEUPGRADE", source = "VMImageUpgrade"),
    @ValueMapping(target = "INSTANCESTOPPING", source = "InstanceStopping"),
    @ValueMapping(target = "INSTANCESTOPPED", source = "InstanceStopped")
  })
  NodeDetails.StateEnum toV2NodeState(
      com.yugabyte.yw.models.helpers.NodeDetails.NodeState v1NodeState);

  @Mapping(target = "ybSoftwareVersion", source = "softwareVersion")
  YbSoftwareDetails toV2SoftwareDetails(
      UniverseDefinitionTaskParams.PrevYBSoftwareConfig prevYBSoftwareConfig);

  ClusterGFlags.GflagGroupsEnum mapGflagGroupsEnum(GroupName groupName);

  GroupName mapGroupName(ClusterGFlags.GflagGroupsEnum gflagGroupsEnum);

  default List<ClusterGFlags.GflagGroupsEnum> mapGflagGroupsList(List<GroupName> groupNames) {
    if (groupNames == null) {
      return null;
    }
    return groupNames.stream()
        .map(this::mapGflagGroupsEnum)
        .collect(java.util.stream.Collectors.toList());
  }

  default List<GroupName> mapGroupNameList(List<ClusterGFlags.GflagGroupsEnum> gflagGroupsEnums) {
    if (gflagGroupsEnums == null) {
      return null;
    }
    return gflagGroupsEnums.stream()
        .map(this::mapGroupName)
        .collect(java.util.stream.Collectors.toList());
  }
}
