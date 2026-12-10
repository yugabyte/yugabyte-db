// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.cloud;

import static play.mvc.Http.Status.BAD_GATEWAY;
import static play.mvc.Http.Status.BAD_REQUEST;

import com.yugabyte.yw.common.PlatformServiceException;
import java.util.ArrayList;
import java.util.Collection;
import java.util.Comparator;
import java.util.List;
import java.util.function.Function;
import lombok.Builder;
import lombok.Value;

/**
 * Read-only lookup of the networks, subnets, security groups and firewall tags of one cloud, with
 * the identity of the YBA host (IAM role, service account or managed identity). No provider or
 * stored credentials are used.
 */
public interface CloudNetworkLookup {

  /** Most items returned by one lookup. The result is marked truncated when the cloud has more. */
  int MAX_RESULTS = 1000;

  /** Where to look. Each cloud uses only the fields that apply to it. */
  @Value
  @Builder
  class Scope {
    String region;
    // GCP
    String project;
    // Azure
    String subscriptionId;
    String resourceGroup;
  }

  @Value
  class Network {
    String id;
    String name;
    List<String> cidrs;
    String region;
    String resourceGroup;
  }

  @Value
  class Subnet {
    String id;
    String name;
    String region;
    String zone;
    String cidr;
  }

  @Value
  class SecurityGroup {
    String id;
    String name;
    String description;
    String region;
    String resourceGroup;
  }

  @Value
  class Page<T> {
    List<T> items;
    boolean truncated;

    /**
     * Sorts the items and keeps the first {@link #MAX_RESULTS}. Callers stop reading the cloud once
     * they hold more than {@link #MAX_RESULTS} items, so a larger input means truncated.
     */
    public static <T> Page<T> of(Collection<T> items, Function<T, String> sortKey) {
      List<T> sorted = new ArrayList<>(items);
      sorted.sort(Comparator.comparing(sortKey, Comparator.nullsLast(Comparator.naturalOrder())));
      boolean truncated = sorted.size() > MAX_RESULTS;
      return new Page<>(truncated ? sorted.subList(0, MAX_RESULTS) : sorted, truncated);
    }
  }

  Page<Network> listNetworks(Scope scope);

  /** Throws a 404 PlatformServiceException when the network doesn't exist. */
  Page<Subnet> listSubnets(Scope scope, String networkId);

  /** Throws a 404 PlatformServiceException when the network doesn't exist. */
  default Page<SecurityGroup> listSecurityGroups(Scope scope, String networkId) {
    throw new PlatformServiceException(BAD_REQUEST, "Security groups are not supported here");
  }

  /** Throws a 404 PlatformServiceException when the network doesn't exist. */
  default Page<String> listFirewallTags(Scope scope, String networkId) {
    throw new PlatformServiceException(BAD_REQUEST, "Firewall tags are not supported here");
  }

  /** True once a lookup holds enough items to know whether the result is truncated. */
  static boolean isFull(Collection<?> items) {
    return items.size() > MAX_RESULTS;
  }

  /** The error for a cloud API call that failed or was refused. */
  static PlatformServiceException cloudError(String cloud, String what, Exception e) {
    return new PlatformServiceException(
        BAD_GATEWAY, String.format("%s lookup of %s failed: %s", cloud, what, e.getMessage()));
  }
}
