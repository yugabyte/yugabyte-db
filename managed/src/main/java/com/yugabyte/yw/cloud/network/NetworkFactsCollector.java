// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.cloud.network;

import com.yugabyte.yw.models.Provider;
import javax.annotation.Nullable;

/** Reads the subnets, inbound rules and routes of a provider's network from one cloud. */
public interface NetworkFactsCollector {

  /**
   * @param provider the provider, not saved, as the validate-only API builds it
   * @param hostIp the YBA host's private address, or null when unknown: then the facts have no host
   *     routes
   */
  NetworkFacts collect(Provider provider, @Nullable Ipv4Cidr hostIp);
}
