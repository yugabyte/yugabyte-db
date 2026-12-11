// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.cloud;

import static play.mvc.Http.Status.BAD_GATEWAY;

import com.yugabyte.yw.common.PlatformServiceException;
import java.util.ArrayList;
import java.util.Collection;
import java.util.Collections;
import java.util.Comparator;
import java.util.List;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.CompletionException;
import java.util.concurrent.Executor;
import java.util.concurrent.RejectedExecutionException;
import java.util.function.Function;
import java.util.function.Supplier;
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

  /** Why one list of the network details could not be read. */
  @Value
  class ListError {
    public static final String PERMISSION_DENIED = "permission_denied";
    public static final String NOT_FOUND = "not_found";

    String code;
    String message;
  }

  /** A bounded, sorted list. When error is set, the list could not be read and is empty. */
  @Value
  class Page<T> {
    List<T> items;
    boolean truncated;
    ListError error;

    /**
     * Sorts the items and keeps the first {@link #MAX_RESULTS}. Callers stop reading the cloud once
     * they hold more than {@link #MAX_RESULTS} items, so a larger input means truncated.
     */
    public static <T> Page<T> of(Collection<T> items, Function<T, String> sortKey) {
      List<T> sorted = new ArrayList<>(items);
      sorted.sort(Comparator.comparing(sortKey, Comparator.nullsLast(Comparator.naturalOrder())));
      boolean truncated = sorted.size() > MAX_RESULTS;
      return new Page<>(truncated ? sorted.subList(0, MAX_RESULTS) : sorted, truncated, null);
    }

    /** The list of a resource type that the cloud doesn't have. */
    public static <T> Page<T> empty() {
      return new Page<>(Collections.emptyList(), false, null);
    }

    public static <T> Page<T> failed(ListError error) {
      return new Page<>(Collections.emptyList(), false, error);
    }
  }

  /** A network with its subnets, security groups and firewall tags. */
  @Value
  class NetworkDetails {
    Network network;
    Page<Subnet> subnets;
    Page<SecurityGroup> securityGroups;
    Page<String> firewallTags;
  }

  Page<Network> listNetworks(Scope scope);

  /**
   * Reads the network, then its lists. Throws a 404 PlatformServiceException when the network
   * doesn't exist, and a 502 one when it can't be read. A list that the identity may not read, or
   * that the cloud reports missing, comes back with an error and the other lists are returned.
   */
  NetworkDetails getNetworkDetails(Scope scope, String networkId);

  /** Reads one list of the network details. */
  interface ListRead<T> {
    Page<T> read() throws Exception;
  }

  /**
   * Starts a list read on the executor. A failure that classify maps to a ListError becomes a page
   * with that error; other failures complete the future exceptionally, for {@link #await}.
   */
  static <T> CompletableFuture<Page<T>> readAsync(
      Executor executor, ListRead<T> read, Function<Exception, ListError> classify) {
    Supplier<Page<T>> task =
        () -> {
          try {
            return read.read();
          } catch (PlatformServiceException e) {
            throw e;
          } catch (Exception e) {
            ListError error = classify.apply(e);
            if (error != null) {
              return Page.failed(error);
            }
            throw new CompletionException(e);
          }
        };
    try {
      return CompletableFuture.supplyAsync(task, executor);
    } catch (RejectedExecutionException e) {
      // The pool is busy: read on the request thread.
      CompletableFuture<Page<T>> result = new CompletableFuture<>();
      try {
        result.complete(task.get());
      } catch (RuntimeException failure) {
        result.completeExceptionally(failure);
      }
      return result;
    }
  }

  /** Waits for every read, so that none outlives the client that the caller closes next. */
  static void awaitAll(CompletableFuture<?>... reads) {
    try {
      CompletableFuture.allOf(reads).join();
    } catch (CompletionException e) {
      // Each read's own failure is reported by await.
    }
  }

  /**
   * The result of a finished read. Rethrows a PlatformServiceException, and maps any other failure
   * with cloudError.
   */
  static <T> Page<T> await(
      CompletableFuture<Page<T>> read, Function<Exception, PlatformServiceException> cloudError) {
    try {
      return read.join();
    } catch (CompletionException e) {
      Throwable cause = e.getCause();
      if (cause instanceof PlatformServiceException) {
        throw (PlatformServiceException) cause;
      }
      if (cause instanceof Exception) {
        throw cloudError.apply((Exception) cause);
      }
      throw e;
    }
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
