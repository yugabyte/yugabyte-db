// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.cloud.azu;

import com.google.inject.Singleton;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.helpers.provider.AzureCloudInfo;

@Singleton
public class AZUClientFactory {
  public AZUResourceGroupApiClient getClient(Provider provider) {
    return new AZUResourceGroupApiClient(provider.getDetails().getCloudInfo().getAzu());
  }

  /**
   * Client for a subscription with the identity of the YBA host: its managed identity, or the
   * AZURE_* environment variables.
   */
  public AZUResourceGroupApiClient getHostClient(String subscriptionId) {
    return new AZUResourceGroupApiClient(
        AzureCloudInfo.builder().azuSubscriptionId(subscriptionId).build());
  }
}
