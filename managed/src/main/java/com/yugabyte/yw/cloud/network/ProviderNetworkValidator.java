// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.cloud.network;

import com.fasterxml.jackson.databind.JsonNode;
import com.google.inject.Inject;
import com.google.inject.Singleton;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.common.CloudQueryHelper;
import com.yugabyte.yw.common.HostCloudDetector;
import com.yugabyte.yw.models.Provider;
import java.util.List;
import java.util.Optional;
import javax.annotation.Nullable;
import lombok.extern.slf4j.Slf4j;

/**
 * Runs the provider network checks of {@link ProviderNetworkChecker} on an AWS, GCP or Azure
 * provider: reads the network with the cloud's {@link NetworkFactsCollector}, and the YBA host's
 * private address from the cloud's instance metadata. The checks from the YBA host need YBA to run
 * on the provider's cloud; otherwise they are skipped with a warning.
 */
@Slf4j
@Singleton
public class ProviderNetworkValidator {

  private final AwsNetworkFactsCollector awsCollector;
  private final GcpNetworkFactsCollector gcpCollector;
  private final AzuNetworkFactsCollector azuCollector;
  private final HostCloudDetector hostCloudDetector;
  private final CloudQueryHelper cloudQueryHelper;

  @Inject
  public ProviderNetworkValidator(
      AwsNetworkFactsCollector awsCollector,
      GcpNetworkFactsCollector gcpCollector,
      AzuNetworkFactsCollector azuCollector,
      HostCloudDetector hostCloudDetector,
      CloudQueryHelper cloudQueryHelper) {
    this.awsCollector = awsCollector;
    this.gcpCollector = gcpCollector;
    this.azuCollector = azuCollector;
    this.hostCloudDetector = hostCloudDetector;
    this.cloudQueryHelper = cloudQueryHelper;
  }

  /** Runs the checks; adds what it couldn't check to {@code warnings}. */
  public List<ProviderNetworkFinding> validate(
      Provider provider, NetworkPorts ports, List<String> warnings) {
    CloudType cloud = provider.getCloudCode();
    NetworkFactsCollector collector =
        switch (cloud) {
          case aws -> awsCollector;
          case gcp -> gcpCollector;
          case azu -> azuCollector;
          default -> throw new IllegalArgumentException("No network checks for " + cloud);
        };
    Ipv4Cidr hostIp = hostIp(cloud, warnings);
    NetworkFacts facts = collector.collect(provider, hostIp);
    return ProviderNetworkChecker.check(facts, ports, hostIp, warnings);
  }

  /** The YBA host's private address, or null, with a warning, when it isn't known. */
  @Nullable
  Ipv4Cidr hostIp(CloudType cloud, List<String> warnings) {
    Optional<CloudType> hostCloud = hostCloudDetector.getHostCloud();
    if (hostCloud.isEmpty() || hostCloud.get() != cloud) {
      warnings.add(
          String.format(
              "YBA does not run on %s (it runs on %s): the checks of the connection from the YBA"
                  + " host were skipped",
              cloud, hostCloud.map(Enum::name).orElse("an unknown cloud")));
      return null;
    }
    String ip = null;
    try {
      JsonNode info = cloudQueryHelper.getCurrentHostInfo(cloud);
      JsonNode node =
          cloud == CloudType.azu
              ? info.path("network")
                  .path("interface")
                  .path(0)
                  .path("ipv4")
                  .path("ipAddress")
                  .path(0)
                  .path("privateIpAddress")
              : info.path("privateIp");
      ip = node.isTextual() ? node.asText() : null;
    } catch (RuntimeException e) {
      log.warn("Failed to read the instance metadata of the YBA host", e);
    }
    Optional<Ipv4Cidr> parsed = Ipv4Cidr.parse(ip);
    if (parsed.isEmpty()) {
      warnings.add(
          "YBA could not read its private address from the instance metadata: the checks of the"
              + " connection from the YBA host were skipped");
      return null;
    }
    return parsed.get();
  }
}
