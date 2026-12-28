// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.cloud.gcp;

import static com.yugabyte.yw.cloud.CloudNetworkLookup.await;
import static com.yugabyte.yw.cloud.CloudNetworkLookup.awaitAll;
import static com.yugabyte.yw.cloud.CloudNetworkLookup.readAsync;
import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.FORBIDDEN;
import static play.mvc.Http.Status.NOT_FOUND;

import com.google.api.client.googleapis.json.GoogleJsonError;
import com.google.api.client.googleapis.json.GoogleJsonResponseException;
import com.google.api.services.compute.Compute;
import com.google.api.services.compute.model.Firewall;
import com.google.api.services.compute.model.FirewallList;
import com.google.api.services.compute.model.NetworkList;
import com.google.api.services.compute.model.Subnetwork;
import com.google.api.services.compute.model.SubnetworkAggregatedList;
import com.google.api.services.compute.model.SubnetworkList;
import com.google.api.services.compute.model.SubnetworksScopedList;
import com.google.common.annotations.VisibleForTesting;
import com.google.inject.Inject;
import com.google.inject.Singleton;
import com.yugabyte.yw.cloud.CloudAPI;
import com.yugabyte.yw.cloud.CloudLookupExecutor;
import com.yugabyte.yw.cloud.CloudNetworkLookup;
import com.yugabyte.yw.common.PlatformServiceException;
import java.io.IOException;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Objects;
import java.util.Set;
import java.util.TreeSet;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.Executor;
import lombok.extern.slf4j.Slf4j;

/**
 * Lists the networks, subnets and firewall target tags of a GCP project with the YBA host identity.
 * GCP networks are global, so the region only filters.
 */
@Slf4j
@Singleton
public class GCPNetworkLookup implements CloudNetworkLookup {
  private static final long PAGE_SIZE = 500;
  private static final Set<String> PERMISSION_REASONS =
      Set.of("forbidden", "insufficientPermissions");

  private final Executor executor;

  @Inject
  public GCPNetworkLookup(CloudLookupExecutor executor) {
    this((Executor) executor);
  }

  @VisibleForTesting
  GCPNetworkLookup(Executor executor) {
    this.executor = executor;
  }

  @VisibleForTesting
  protected Compute compute() {
    return GCPProjectApiClient.buildHostComputeClient();
  }

  @Override
  public Page<Network> listNetworks(Scope scope) {
    String project = requireProject(scope);
    String region = scope.getRegion();
    try {
      Compute compute = compute();
      List<Network> networks = new ArrayList<>();
      String token = null;
      do {
        NetworkList resp =
            compute.networks().list(project).setMaxResults(PAGE_SIZE).setPageToken(token).execute();
        for (com.google.api.services.compute.model.Network n : orEmpty(resp.getItems())) {
          if (region == null || hasSubnetIn(n, region)) {
            networks.add(toNetwork(n));
          }
        }
        token = resp.getNextPageToken();
      } while (token != null && !CloudNetworkLookup.isFull(networks));
      return Page.of(networks, Network::getId);
    } catch (IOException e) {
      throw cloudError("networks", e);
    }
  }

  @Override
  public NetworkDetails getNetworkDetails(Scope scope, String networkId) {
    String project = requireProject(scope);
    try {
      Compute compute = compute();
      com.google.api.services.compute.model.Network n = requireNetwork(compute, project, networkId);
      String networkUrl = n.getSelfLink();
      CompletableFuture<Page<Subnet>> subnets =
          readAsync(
              executor,
              () -> listSubnets(compute, project, scope.getRegion(), networkUrl),
              GCPNetworkLookup::listError);
      CompletableFuture<Page<String>> tags =
          readAsync(
              executor,
              () -> listFirewallTags(compute, project, networkUrl),
              GCPNetworkLookup::listError);
      awaitAll(subnets, tags);
      return new NetworkDetails(
          toNetwork(n),
          await(subnets, e -> cloudError("subnets", e)),
          Page.empty(),
          await(tags, e -> cloudError("firewall rules", e)));
    } catch (IOException e) {
      throw cloudError("network", e);
    }
  }

  private static Page<Subnet> listSubnets(
      Compute compute, String project, String region, String networkUrl) throws IOException {
    String filter = "network = \"" + networkUrl + "\"";
    List<Subnet> subnets = new ArrayList<>();
    String token = null;
    do {
      List<Subnetwork> page = new ArrayList<>();
      if (region != null) {
        SubnetworkList resp =
            compute
                .subnetworks()
                .list(project, region)
                .setFilter(filter)
                .setMaxResults(PAGE_SIZE)
                .setPageToken(token)
                .execute();
        page.addAll(orEmpty(resp.getItems()));
        token = resp.getNextPageToken();
      } else {
        SubnetworkAggregatedList resp =
            compute
                .subnetworks()
                .aggregatedList(project)
                .setFilter(filter)
                .setMaxResults(PAGE_SIZE)
                .setPageToken(token)
                .execute();
        if (resp.getItems() != null) {
          for (SubnetworksScopedList scoped : resp.getItems().values()) {
            page.addAll(orEmpty(scoped.getSubnetworks()));
          }
        }
        token = resp.getNextPageToken();
      }
      for (Subnetwork s : page) {
        // The filter runs on the server; this also covers a server that ignores it.
        if (networkUrl.equals(s.getNetwork())) {
          subnets.add(
              new Subnet(
                  s.getName(),
                  s.getName(),
                  CloudAPI.getResourceNameFromResourceUrl(s.getRegion()),
                  null,
                  s.getIpCidrRange()));
        }
      }
    } while (token != null && !CloudNetworkLookup.isFull(subnets));
    return Page.of(subnets, s -> s.getRegion() + "/" + s.getId());
  }

  private static Page<String> listFirewallTags(Compute compute, String project, String networkUrl)
      throws IOException {
    TreeSet<String> tags = new TreeSet<>();
    String token = null;
    do {
      FirewallList resp =
          compute
              .firewalls()
              .list(project)
              .setFilter("network = \"" + networkUrl + "\"")
              .setMaxResults(PAGE_SIZE)
              .setPageToken(token)
              .execute();
      for (Firewall f : orEmpty(resp.getItems())) {
        // A disabled rule opens no traffic, and the provider validation ignores it.
        if (networkUrl.equals(f.getNetwork()) && !Boolean.TRUE.equals(f.getDisabled())) {
          orEmpty(f.getTargetTags()).stream().filter(Objects::nonNull).forEach(tags::add);
        }
      }
      token = resp.getNextPageToken();
    } while (token != null && !CloudNetworkLookup.isFull(tags));
    return Page.of(tags, t -> t);
  }

  /** A permission or not-found error of one list; null for the other failures. */
  private static ListError listError(Exception e) {
    if (e instanceof GoogleJsonResponseException) {
      GoogleJsonResponseException ge = (GoogleJsonResponseException) e;
      String message =
          ge.getDetails() != null && ge.getDetails().getMessage() != null
              ? ge.getDetails().getMessage()
              : ge.getMessage();
      if (ge.getStatusCode() == FORBIDDEN && isPermissionError(ge)) {
        return new ListError(ListError.PERMISSION_DENIED, message);
      }
      if (ge.getStatusCode() == NOT_FOUND) {
        return new ListError(ListError.NOT_FOUND, message);
      }
    }
    return null;
  }

  /**
   * Compute also answers 403 to a rate limit or quota error; only the permission reasons, or a 403
   * without reasons, mean that the identity may not read the list.
   */
  private static boolean isPermissionError(GoogleJsonResponseException e) {
    GoogleJsonError details = e.getDetails();
    if (details == null || details.getErrors() == null || details.getErrors().isEmpty()) {
      return true;
    }
    return details.getErrors().stream()
        .map(GoogleJsonError.ErrorInfo::getReason)
        .anyMatch(PERMISSION_REASONS::contains);
  }

  private static String requireProject(Scope scope) {
    if (scope.getProject() == null || scope.getProject().isBlank()) {
      throw new PlatformServiceException(
          BAD_REQUEST, "The GCP project of the YBA host could not be found: set project");
    }
    return scope.getProject();
  }

  /** Subnets and firewall rules refer to the network by its self link. */
  private static com.google.api.services.compute.model.Network requireNetwork(
      Compute compute, String project, String network) throws IOException {
    try {
      return compute.networks().get(project, network).execute();
    } catch (GoogleJsonResponseException e) {
      if (e.getStatusCode() == NOT_FOUND) {
        throw new PlatformServiceException(
            NOT_FOUND, "Network " + network + " not found in project " + project);
      }
      throw e;
    }
  }

  private static Network toNetwork(com.google.api.services.compute.model.Network n) {
    List<String> cidrs = new ArrayList<>();
    if (n.getIPv4Range() != null) {
      // A legacy network has one range and no subnets.
      cidrs.add(n.getIPv4Range());
    }
    return new Network(n.getName(), n.getName(), cidrs, null, null);
  }

  private static boolean hasSubnetIn(
      com.google.api.services.compute.model.Network network, String region) {
    String segment = "/regions/" + region + "/";
    return orEmpty(network.getSubnetworks()).stream().anyMatch(url -> url.contains(segment));
  }

  private static <T> List<T> orEmpty(List<T> list) {
    return list == null ? Collections.emptyList() : list;
  }

  private static PlatformServiceException cloudError(String what, Exception e) {
    log.warn("GCP lookup of {} failed", what, e);
    return CloudNetworkLookup.cloudError("GCP", what, e);
  }
}
