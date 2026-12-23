// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.models.helpers;

import static play.mvc.Http.Status.BAD_REQUEST;

import com.yugabyte.yw.cloud.PublicCloudConstants;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.inject.StaticInjectorHolder;
import com.yugabyte.yw.common.kms.util.KeyProvider;
import com.yugabyte.yw.common.utils.Pair;
import com.yugabyte.yw.models.KmsConfig;
import io.swagger.annotations.ApiModel;
import io.swagger.annotations.ApiModelProperty;
import java.util.Objects;
import org.apache.commons.lang3.StringUtils;

@ApiModel(description = "Device information")
public class DeviceInfo {

  // The size of each volume in each instance (if specified).
  @ApiModelProperty(
      value =
          "The size of each volume in each instance. "
              + "Could be modified in payload for /resize_node API call")
  public Integer volumeSize;

  // Number of volumes to be mounted on this instance at the default path (if specified).
  @ApiModelProperty(value = "Number of volumes to be mounted on this instance at the default path")
  public Integer numVolumes;

  // Desired Iops for the volumes mounted on this instance (if specified).
  @ApiModelProperty(value = "Desired IOPS for the volumes mounted on this instance")
  public Integer diskIops;

  // Desired throughput for the volumes mounted on this instance (if specified).
  @ApiModelProperty(value = "Desired throughput for the volumes mounted on this instance")
  public Integer throughput;

  // Name of storage class (if specified)
  @ApiModelProperty(value = "Name of the storage class")
  public String storageClass = "";

  // Comma separated list of mount points for the devices in each instance (if specified).
  @ApiModelProperty(value = "Comma-separated list of mount points for the devices in each instance")
  public String mountPoints;

  // The type of storage used for this instance (null if instance volume type is not EBS).
  @ApiModelProperty(value = "Storage type used for this instance")
  public PublicCloudConstants.StorageType storageType;

  // This field is only used for AWS EBS volumes currently.
  @ApiModelProperty(value = "Volume encryption settings for AWS EBS volumes")
  public CloudVolumeEncryption cloudVolumeEncryption;

  @Override
  public String toString() {
    StringBuilder sb = new StringBuilder("DeviceInfo: ");
    sb.append("volSize=").append(volumeSize);
    sb.append(", numVols=").append(numVolumes);
    sb.append(", mountPoints=").append(mountPoints);
    // Print every field compared by equals(), including the ones the storage type does not
    // provision: omitting them makes an equals() mismatch look like two identical objects.
    sb.append(", storageClass=").append(storageClass);
    if (diskIops != null) {
      sb.append(", iops=").append(diskIops);
    }
    if (throughput != null) {
      sb.append(", throughput=").append(throughput);
    }
    if (storageType != null) {
      sb.append(", storageType=").append(storageType);
    }
    if (cloudVolumeEncryption != null) {
      sb.append(", cloudVolumeEncryption=").append(cloudVolumeEncryption);
    }
    return sb.toString();
  }

  public void validate() {
    checkVolumeBaseInfo();
    checkDiskIops();
    checkThroughput();
    checkVolumeEncryption();
  }

  public DeviceInfo clone() {
    DeviceInfo result = new DeviceInfo();
    result.storageType = storageType;
    result.numVolumes = numVolumes;
    result.mountPoints = mountPoints;
    result.volumeSize = volumeSize;
    result.diskIops = diskIops;
    result.storageClass = storageClass;
    result.throughput = throughput;
    result.cloudVolumeEncryption =
        cloudVolumeEncryption == null ? null : cloudVolumeEncryption.clone();
    return result;
  }

  public void mergeDeviceInfo(DeviceInfo other) {
    if (other.storageType != null) {
      this.storageType = other.storageType;
    }
    if (other.numVolumes != null) {
      this.numVolumes = other.numVolumes;
    }
    if (other.mountPoints != null) {
      this.mountPoints = other.mountPoints;
    }
    if (other.volumeSize != null) {
      this.volumeSize = other.volumeSize;
    }
    if (other.diskIops != null) {
      this.diskIops = other.diskIops;
    }
    if (StringUtils.isNotBlank(other.storageClass)) {
      this.storageClass = other.storageClass;
    }
    if (other.throughput != null) {
      this.throughput = other.throughput;
    }
    if (other.cloudVolumeEncryption != null) {
      this.cloudVolumeEncryption = other.cloudVolumeEncryption.clone();
    }
  }

  public void unsetFields(DeviceInfo other) {
    if (other.storageType != null) {
      this.storageType = null;
    }
    if (other.numVolumes != null) {
      this.numVolumes = null;
    }
    if (other.mountPoints != null) {
      this.mountPoints = null;
    }
    if (other.volumeSize != null) {
      this.volumeSize = null;
    }
    if (other.diskIops != null) {
      this.diskIops = null;
    }
    if (StringUtils.isNotBlank(other.storageClass)) {
      this.storageClass = "";
    }
    if (other.throughput != null) {
      this.throughput = null;
    }
    if (other.cloudVolumeEncryption != null) {
      this.cloudVolumeEncryption = null;
    }
  }

  public boolean allNull() {
    return this.storageType == null
        && this.numVolumes == null
        && this.mountPoints == null
        && this.volumeSize == null
        && this.diskIops == null
        && StringUtils.isBlank(this.storageClass)
        && this.throughput == null
        && this.cloudVolumeEncryption == null;
  }

  @Override
  public boolean equals(Object o) {
    if (this == o) return true;
    if (o == null || getClass() != o.getClass()) return false;
    DeviceInfo that = (DeviceInfo) o;
    return Objects.equals(volumeSize, that.volumeSize)
        && Objects.equals(numVolumes, that.numVolumes)
        && Objects.equals(diskIops, that.diskIops)
        && Objects.equals(throughput, that.throughput)
        && Objects.equals(mountPoints, that.mountPoints)
        && StringUtils.equals(
            StringUtils.trimToEmpty(storageClass), StringUtils.trimToEmpty(that.storageClass))
        && storageType == that.storageType
        && Objects.equals(enabledVolumeEncryption(), that.enabledVolumeEncryption());
  }

  @Override
  public int hashCode() {
    return Objects.hash(
        volumeSize,
        numVolumes,
        diskIops,
        throughput,
        mountPoints,
        storageType,
        enabledVolumeEncryption());
  }

  // Disabled encryption provisions the same volumes as no encryption settings at all, so the two
  // must compare equal: otherwise an edit that sends an explicit "off" looks like a device change.
  private CloudVolumeEncryption enabledVolumeEncryption() {
    return cloudVolumeEncryption != null && cloudVolumeEncryption.enableVolumeEncryption
        ? cloudVolumeEncryption
        : null;
  }

  private void checkVolumeBaseInfo() {
    RuntimeConfGetter runtimeConfGetter =
        StaticInjectorHolder.injector().instanceOf(RuntimeConfGetter.class);
    int maxVolumeCount = runtimeConfGetter.getGlobalConf(GlobalConfKeys.maxVolumeCount);
    if (volumeSize == null) {
      throw new PlatformServiceException(BAD_REQUEST, "Volume size field is mandatory");
    } else if (volumeSize <= 0) {
      throw new PlatformServiceException(BAD_REQUEST, "Volume size should be positive");
    }

    if (numVolumes == null) {
      throw new PlatformServiceException(BAD_REQUEST, "Number of volumes field is mandatory");
    } else if (numVolumes <= 0) {
      throw new PlatformServiceException(BAD_REQUEST, "Number of volumes should be positive");
    } else if (numVolumes > maxVolumeCount) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Volume number should not exceed maximum limit of " + maxVolumeCount);
    }
  }

  private void checkDiskIops() {
    if (storageType == null) {
      return;
    }
    if (storageType.isIopsProvisioning()) {
      if (diskIops == null) {
        throw new PlatformServiceException(
            BAD_REQUEST, "Disk IOPS is mandatory for " + storageType.name() + " storage");
      }
      Pair<Integer, Integer> iopsRange = storageType.getIopsRange();
      if (diskIops < iopsRange.getFirst() || diskIops > iopsRange.getSecond()) {
        throw new PlatformServiceException(
            BAD_REQUEST,
            String.format(
                "Disk IOPS for storage type %s should be in range [%d, %d]",
                storageType.name(), iopsRange.getFirst(), iopsRange.getSecond()));
      }
    }
  }

  private void checkThroughput() {
    if (storageType == null) {
      return;
    }
    if (storageType.isThroughputProvisioning()) {
      if (throughput == null) {
        throw new PlatformServiceException(
            BAD_REQUEST, "Disk throughput is mandatory for " + storageType.name() + " storage");
      }
      Pair<Integer, Integer> throughputRange = storageType.getThroughputRange();
      if (throughput < throughputRange.getFirst() || throughput > throughputRange.getSecond()) {
        throw new PlatformServiceException(
            BAD_REQUEST,
            String.format(
                "Disk throughput for storage type %s should be in range [%d, %d]",
                storageType.name(), throughputRange.getFirst(), throughputRange.getSecond()));
      }
    }
  }

  private void checkVolumeEncryption() {
    if (cloudVolumeEncryption == null) {
      return;
    }
    // Check runtime conf for volume encryption
    RuntimeConfGetter runtimeConfGetter =
        StaticInjectorHolder.injector().instanceOf(RuntimeConfGetter.class);
    boolean allowCloudVolumeEncryption =
        runtimeConfGetter.getGlobalConf(GlobalConfKeys.allowCloudVolumeEncryption);
    if (!allowCloudVolumeEncryption
        && cloudVolumeEncryption != null
        && cloudVolumeEncryption.enableVolumeEncryption) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Volume encryption runtime config is not enabled. Please turn on runtime config "
              + "'yb.universe.allow_cloud_volume_encryption' to enable volume encryption.");
    }
    if (!Common.CloudType.aws.equals(storageType.getCloudType())) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Volume encryption is currently supported only for AWS EBS volumes");
    }
    if (cloudVolumeEncryption.enableVolumeEncryption
        && cloudVolumeEncryption.kmsConfigUUID == null) {
      throw new PlatformServiceException(
          BAD_REQUEST, "KMS config UUID is required if volume encryption is enabled");
    }
    if (!cloudVolumeEncryption.enableVolumeEncryption
        && cloudVolumeEncryption.kmsConfigUUID != null) {
      throw new PlatformServiceException(
          BAD_REQUEST, "KMS config UUID should not be set when volume encryption is disabled");
    }
    KmsConfig kmsConfig = KmsConfig.getOrBadRequest(cloudVolumeEncryption.kmsConfigUUID);
    if (!KeyProvider.AWS.equals(kmsConfig.getKeyProvider())) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          String.format(
              "KMS config '%s' must be of provider AWS KMS instead of `%s` for volume"
                  + " encryption.",
              cloudVolumeEncryption.kmsConfigUUID, kmsConfig.getKeyProvider()));
    }
  }

  public boolean onlyVolumeSizeChanged(DeviceInfo other) {
    if (this.volumeSize < other.volumeSize) {
      DeviceInfo thisClone = this.clone();
      thisClone.volumeSize = other.volumeSize;
      if (Objects.equals(thisClone, other)) {
        return true;
      }
    }
    return false;
  }
}
