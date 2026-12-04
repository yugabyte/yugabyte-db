// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.controllers;

import com.google.common.collect.ImmutableList;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.models.NodeAgent;
import com.yugabyte.yw.rbac.handlers.RequestPaths;
import java.net.URI;
import java.net.URISyntaxException;
import java.util.List;
import java.util.Objects;
import java.util.Optional;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import lombok.extern.slf4j.Slf4j;
import play.mvc.Http;
import play.mvc.Http.Status;

/**
 * Limits requests authenticated with a node agent token to the endpoints the node agent calls,
 * scoped to the agent's own customer, node agent UUID and node IP. The token's user claim is
 * otherwise trusted, so without this a token signed with one agent's key could call any API. The
 * zone and provider UUIDs in these routes are checked against the customer by their controllers.
 */
@Slf4j
public final class NodeAgentJwtAuthorizer {
  // Every allowed route is under the customer path. The rest of the path is matched per route.
  private static final Pattern CUSTOMER_PATH =
      Pattern.compile("^/api(?:/v1)?/customers/(?<customer>[^/]+)(?<rest>/.*)$");

  // Limited routes allowed with the node agent principal.
  private static final List<Route> ALLOWED_ROUTES =
      ImmutableList.of(
          new Route("PUT", "/node_agents/(?<agent>[^/]+)/state"),
          new Route("DELETE", "/node_agents/(?<agent>[^/]+)"),
          // The agent looks itself up by IP to check that its keys work.
          new Route("GET", "/node_agents", true /* requiresNodeIpQuery */),
          new Route("GET", "/providers/[^/]+"),
          new Route("GET", "/providers/[^/]+/instance_types/[^/]+"),
          // Node IPs in the bodies are checked by NodeInstanceController.
          new Route("POST", "/zones/[^/]+/nodes/validate"),
          new Route("POST", "/zones/[^/]+/nodes"),
          new Route("DELETE", "/providers/[^/]+/instances/(?<ip>[^/]+)"));

  private NodeAgentJwtAuthorizer() {}

  /** Throws FORBIDDEN unless the request is one the given node agent may make. */
  public static void authorize(Http.Request request, NodeAgent nodeAgent) {
    String method = request.method();
    String path = request.path();
    Matcher customerMatcher = CUSTOMER_PATH.matcher(path);
    if (customerMatcher.matches()
        && nodeAgent
            .getCustomerUuid()
            .equals(RequestPaths.parseUuid(customerMatcher.group("customer")))) {
      String rest = customerMatcher.group("rest");
      for (Route route : ALLOWED_ROUTES) {
        Matcher matcher = route.matchRoute(request, rest);
        if (matcher == null) {
          // Not a targeted route.
          continue;
        }
        if (!route.method.equals(method) || !matcher.matches()) {
          continue;
        }
        if (route.isAllowed(matcher, request, nodeAgent)) {
          return;
        }
        break;
      }
    }
    log.warn(
        "Rejected node agent token request {} {} from node agent {}",
        method,
        path,
        nodeAgent.getUuid());
    throw new PlatformServiceException(Status.FORBIDDEN, "Forbidden");
  }

  private static class Route {
    private final String method;
    private final Pattern pattern;
    private final boolean hasAgentGroup;
    private final boolean hasIpGroup;
    private final boolean requiresNodeIpQuery;

    Route(String method, String pathRegex) {
      this(method, pathRegex, false);
    }

    Route(String method, String pathRegex, boolean requiresNodeIpQuery) {
      this.method = method;
      this.pattern = Pattern.compile("^" + pathRegex + "$");
      this.hasAgentGroup = pathRegex.contains("(?<agent>");
      this.hasIpGroup = pathRegex.contains("(?<ip>");
      this.requiresNodeIpQuery = requiresNodeIpQuery;
    }

    Matcher matchRoute(Http.Request request, String customerPathSuffix) {
      Matcher matcher = pattern.matcher(customerPathSuffix);
      if (method.equals(request.method()) && matcher.matches()) {
        return matcher;
      }
      return null;
    }

    boolean isAllowed(Matcher matcher, Http.Request request, NodeAgent nodeAgent) {
      if (hasAgentGroup
          && !nodeAgent.getUuid().equals(RequestPaths.parseUuid(matcher.group("agent")))) {
        return false;
      }
      if (hasIpGroup
          && !Objects.equals(nodeAgent.getIp(), decodePathSegment(matcher.group("ip")))) {
        return false;
      }
      if (requiresNodeIpQuery) {
        Optional<String> nodeIp = request.queryString("nodeIp");
        return nodeIp.isPresent() && Objects.equals(nodeAgent.getIp(), nodeIp.get());
      }
      return true;
    }
  }

  // Decodes an undecoded path segment the way Play's router decodes a ":param" value, or returns
  // null if it is malformed.
  private static String decodePathSegment(String rawSegment) {
    try {
      return new URI("/" + rawSegment).getPath().substring(1);
    } catch (URISyntaxException e) {
      return null;
    }
  }
}
