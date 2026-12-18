// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.models.helpers;

import io.swagger.annotations.ApiModel;
import io.swagger.annotations.ApiModelProperty;
import java.util.Objects;
import java.util.UUID;

@ApiModel(description = "Volume encryption settings for AWS EBS volumes")
public class CloudVolumeEncryption {
  // We currently support enabling volume encryption for AWS EBS volumes only.
  @ApiModelProperty(value = "To enable volume encryption or not")
  public boolean enableVolumeEncryption;

  @ApiModelProperty(value = "KMS config UUID to be used for volume encryption")
  public UUID kmsConfigUUID;

  @Override
  public CloudVolumeEncryption clone() {
    CloudVolumeEncryption result = new CloudVolumeEncryption();
    result.enableVolumeEncryption = enableVolumeEncryption;
    result.kmsConfigUUID = kmsConfigUUID;
    return result;
  }

  @Override
  public boolean equals(Object o) {
    if (this == o) return true;
    if (o == null || getClass() != o.getClass()) return false;
    CloudVolumeEncryption that = (CloudVolumeEncryption) o;
    return enableVolumeEncryption == that.enableVolumeEncryption
        && Objects.equals(kmsConfigUUID, that.kmsConfigUUID);
  }

  @Override
  public int hashCode() {
    return Objects.hash(enableVolumeEncryption, kmsConfigUUID);
  }

  @Override
  public String toString() {
    return "CloudVolumeEncryption{enableVolumeEncryption="
        + enableVolumeEncryption
        + ", kmsConfigUUID="
        + kmsConfigUUID
        + "}";
  }
}
