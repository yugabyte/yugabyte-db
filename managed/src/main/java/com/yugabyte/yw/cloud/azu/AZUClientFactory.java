// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.cloud.azu;

import com.azure.core.http.HttpClient;
import com.azure.core.http.policy.ExponentialBackoffOptions;
import com.azure.core.http.policy.RetryOptions;
import com.azure.core.management.AzureEnvironment;
import com.azure.core.management.profile.AzureProfile;
import com.azure.core.util.HttpClientOptions;
import com.azure.resourcemanager.AzureResourceManager;
import com.google.inject.Singleton;
import com.yugabyte.yw.models.Provider;
import java.time.Duration;

@Singleton
public class AZUClientFactory {
  public AZUResourceGroupApiClient getClient(Provider provider) {
    return new AZUResourceGroupApiClient(provider.getDetails().getCloudInfo().getAzu());
  }

  /**
   * Resource manager for a subscription with the identity of the YBA host: its managed identity, or
   * the AZURE_* environment variables. For lookups in a request, so each HTTP call has 20-second
   * timeouts and is retried once.
   */
  public AzureResourceManager getHostResourceManager(String subscriptionId) {
    Duration timeout = Duration.ofSeconds(20);
    HttpClient httpClient =
        HttpClient.createDefault(
            new HttpClientOptions()
                .setConnectTimeout(timeout)
                .setResponseTimeout(timeout)
                .setReadTimeout(timeout));
    return AzureResourceManager.configure()
        .withHttpClient(httpClient)
        .withRetryOptions(new RetryOptions(new ExponentialBackoffOptions().setMaxRetries(1)))
        .authenticate(
            AZUCloudImpl.getCredsOrFallbackToDefault(null, null, null),
            new AzureProfile(null, subscriptionId, AzureEnvironment.AZURE))
        .withSubscription(subscriptionId);
  }
}
