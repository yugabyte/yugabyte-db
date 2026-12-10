// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.cloud.gcp;

import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.NOT_FOUND;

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
import com.google.inject.Singleton;
import com.yugabyte.yw.cloud.CloudAPI;
import com.yugabyte.yw.cloud.CloudNetworkLookup;
import com.yugabyte.yw.common.PlatformServiceException;
import java.io.IOException;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Objects;
import java.util.TreeSet;
import lombok.extern.slf4j.Slf4j;

/**
 * Lists the networks, subnets and firewall target tags of a GCP project with the YBA host identity.
 * GCP networks are global, so the region only filters.
 */
@Slf4j
@Singleton
public class GCPNetworkLookup implements CloudNetworkLookup {
  private static final long PAGE_SIZE = 500;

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
            List<String> cidrs = new ArrayList<>();
            if (n.getIPv4Range() != null) {
              // A legacy network has one range and no subnets.
              cidrs.add(n.getIPv4Range());
            }
            networks.add(new Network(n.getName(), n.getName(), cidrs, null, null));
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
  public Page<Subnet> listSubnets(Scope scope, String networkId) {
    String project = requireProject(scope);
    String region = scope.getRegion();
    try {
      Compute compute = compute();
      String networkUrl = requireNetwork(compute, project, networkId);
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
    } catch (IOException e) {
      throw cloudError("subnets", e);
    }
  }

  @Override
  public Page<String> listFirewallTags(Scope scope, String networkId) {
    String project = requireProject(scope);
    try {
      Compute compute = compute();
      String networkUrl = requireNetwork(compute, project, networkId);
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
          if (networkUrl.equals(f.getNetwork())) {
            orEmpty(f.getTargetTags()).stream().filter(Objects::nonNull).forEach(tags::add);
          }
        }
        token = resp.getNextPageToken();
      } while (token != null && !CloudNetworkLookup.isFull(tags));
      return Page.of(tags, t -> t);
    } catch (IOException e) {
      throw cloudError("firewall rules", e);
    }
  }

  private static String requireProject(Scope scope) {
    if (scope.getProject() == null || scope.getProject().isBlank()) {
      throw new PlatformServiceException(
          BAD_REQUEST, "project is required for GCP when YBA does not run on GCP");
    }
    return scope.getProject();
  }

  /** Returns the self link of the network, which subnets and firewall rules refer to. */
  private static String requireNetwork(Compute compute, String project, String network)
      throws IOException {
    try {
      return compute.networks().get(project, network).execute().getSelfLink();
    } catch (GoogleJsonResponseException e) {
      if (e.getStatusCode() == NOT_FOUND) {
        throw new PlatformServiceException(
            NOT_FOUND, "Network " + network + " not found in project " + project);
      }
      throw e;
    }
  }

  private static boolean hasSubnetIn(
      com.google.api.services.compute.model.Network network, String region) {
    String segment = "/regions/" + region + "/";
    return orEmpty(network.getSubnetworks()).stream().anyMatch(url -> url.contains(segment));
  }

  private static <T> List<T> orEmpty(List<T> list) {
    return list == null ? Collections.emptyList() : list;
  }

  private static PlatformServiceException cloudError(String what, IOException e) {
    log.warn("GCP lookup of {} failed", what, e);
    return CloudNetworkLookup.cloudError("GCP", what, e);
  }
}
