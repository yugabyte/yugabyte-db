// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.controllers;

import static com.yugabyte.yw.common.AssertHelper.assertBadRequest;
import static com.yugabyte.yw.common.AssertHelper.assertForbidden;
import static com.yugabyte.yw.common.AssertHelper.assertOk;
import static com.yugabyte.yw.common.AssertHelper.assertPlatformException;
import static com.yugabyte.yw.common.AssertHelper.assertUnauthorized;
import static com.yugabyte.yw.common.AssertHelper.assertUnauthorizedNoException;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.junit.Assert.fail;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyList;
import static org.mockito.Mockito.lenient;
import static play.mvc.Http.Status.BAD_REQUEST;
import static play.test.Helpers.contentAsString;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.node.ArrayNode;
import com.google.common.collect.ImmutableMap;
import com.google.common.collect.ImmutableSet;
import com.google.common.collect.Lists;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.common.ConfigHelper;
import com.yugabyte.yw.common.ConfigHelper.ConfigType;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.NodeAgentClient;
import com.yugabyte.yw.common.NodeAgentManager;
import com.yugabyte.yw.common.ShellProcessContext;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.config.impl.RuntimeConfig;
import com.yugabyte.yw.common.config.impl.SettableRuntimeConfigFactory;
import com.yugabyte.yw.common.rbac.Permission;
import com.yugabyte.yw.common.rbac.PermissionInfo.Action;
import com.yugabyte.yw.common.rbac.PermissionInfo.ResourceType;
import com.yugabyte.yw.controllers.JWTVerifier.ClientType;
import com.yugabyte.yw.controllers.handlers.NodeAgentHandler;
import com.yugabyte.yw.forms.NodeAgentForm;
import com.yugabyte.yw.forms.NodeInstanceFormData;
import com.yugabyte.yw.forms.NodeInstanceFormData.NodeInstanceData;
import com.yugabyte.yw.models.AccessKey;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.InstanceType.InstanceTypeDetails;
import com.yugabyte.yw.models.NodeAgent;
import com.yugabyte.yw.models.NodeAgent.ArchType;
import com.yugabyte.yw.models.NodeAgent.OSType;
import com.yugabyte.yw.models.NodeAgent.State;
import com.yugabyte.yw.models.NodeInstance;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.Users;
import com.yugabyte.yw.models.filters.NodeAgentFilter;
import com.yugabyte.yw.models.helpers.NodeConfig;
import com.yugabyte.yw.models.rbac.ResourceGroup;
import com.yugabyte.yw.models.rbac.ResourceGroup.ResourceDefinition;
import com.yugabyte.yw.models.rbac.Role;
import com.yugabyte.yw.models.rbac.Role.RoleType;
import com.yugabyte.yw.models.rbac.RoleBinding;
import com.yugabyte.yw.models.rbac.RoleBinding.RoleBindingType;
import io.jsonwebtoken.Jwts;
import io.jsonwebtoken.SignatureAlgorithm;
import java.nio.file.Path;
import java.time.Duration;
import java.time.Instant;
import java.util.Arrays;
import java.util.Date;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.internal.util.collections.Sets;
import org.mockito.junit.MockitoJUnitRunner;
import play.libs.Json;
import play.mvc.Http;
import play.mvc.Result;

@RunWith(MockitoJUnitRunner.class)
public class NodeAgentControllerTest extends FakeDBApplication {
  private NodeAgentHandler nodeAgentHandler;
  private NodeAgentManager nodeAgentManager;
  private SettableRuntimeConfigFactory runtimeConfigFactory;
  private ConfigHelper configHelper;
  private Customer customer;
  private Provider provider;
  private Region region;
  private AvailabilityZone zone;
  private Users user;
  private Role role;
  private ResourceDefinition rd1;

  Permission permission1 = new Permission(ResourceType.OTHER, Action.READ);
  Permission permission2 = new Permission(ResourceType.UNIVERSE, Action.READ);

  @Before
  public void setup() {
    customer = ModelFactory.testCustomer();
    provider = ModelFactory.onpremProvider(customer);
    nodeAgentHandler = app.injector().instanceOf(NodeAgentHandler.class);
    nodeAgentManager = app.injector().instanceOf(NodeAgentManager.class);
    runtimeConfigFactory = app.injector().instanceOf(SettableRuntimeConfigFactory.class);
    configHelper = app.injector().instanceOf(ConfigHelper.class);
    nodeAgentHandler.enableConnectionValidation(false);
    RuntimeConfig<Provider> providerConfig = runtimeConfigFactory.forProvider(provider);
    String nodeAgentConfig = "yb.node_agent.preflight_checks.";
    providerConfig.setValue(nodeAgentConfig + "min_python_version", "2.7");
    providerConfig.setValue(nodeAgentConfig + "min_tmp_dir_space_mb", "100");
    providerConfig.setValue(nodeAgentConfig + "user", "fakeUser");
    providerConfig.setValue(nodeAgentConfig + "user_group", "fakeGroup");
    providerConfig.setValue(nodeAgentConfig + "min_prometheus_space_gb", "10");
    providerConfig.setValue(nodeAgentConfig + "min_home_dir_space_gb", "20");
    region = Region.create(provider, "region-1", "Region 1", "yb-image-1");
    zone = AvailabilityZone.createOrThrow(region, "az-1", "AZ 1", "subnet-1");
    user = ModelFactory.testUser(customer);
    AccessKey.KeyInfo keyInfo = new AccessKey.KeyInfo();
    keyInfo.publicKey = "/path/to/public.key";
    keyInfo.privateKey = "/path/to/private.key";
    keyInfo.sshPort = 22;
    AccessKey.create(provider.getUuid(), "access-code1", keyInfo);
    InstanceType.upsert(
        provider.getUuid(),
        "c5.xlarge",
        1 /* cores */,
        2.0 /* mem in GB */,
        new InstanceTypeDetails());
    ShellResponse response = ShellResponse.create(0, "{}");
    // Lenient because only some tests run a shell command.
    lenient()
        .when(mockShellProcessHandler.run(anyList(), any(ShellProcessContext.class)))
        .thenReturn(response);
    configHelper.loadConfigToDB(ConfigType.SoftwareVersion, ImmutableMap.of("version", "2.16.0.0"));
    role =
        Role.create(
            customer.getUuid(),
            "FakeRole1",
            "testDescription",
            RoleType.Custom,
            new HashSet<>(Arrays.asList(permission1)));
    rd1 =
        ResourceDefinition.builder()
            .resourceType(ResourceType.OTHER)
            .resourceUUIDSet(new HashSet<>(Arrays.asList(customer.getUuid())))
            .build();
  }

  private Result downloadNodeAgent(String downloadType, String os, String arch, String authToken) {
    String endpoint =
        String.format(
            "/api/node_agents/download?downloadType=%s&os=%s&arch=%s", downloadType, os, arch);
    return doRequestWithAuthToken("GET", endpoint, authToken);
  }

  private Result registerNodeAgent(NodeAgentForm formData) {
    return doRequestWithAuthTokenAndBody(
        "POST",
        "/api/customers/" + customer.getUuid() + "/node_agents",
        user.createAuthToken(),
        Json.toJson(formData));
  }

  private Result getNodeAgent(UUID nodeAgentUuid, String jwt) {
    return doRequestWithJWT(
        "GET", "/api/customers/" + customer.getUuid() + "/node_agents/" + nodeAgentUuid, jwt);
  }

  private Result listNodeAgents() {
    return doRequestWithAuthToken(
        "GET", "/api/customers/" + customer.getUuid() + "/node_agents", user.createAuthToken());
  }

  private Result updateNodeState(UUID nodeAgentUuid, NodeAgentForm formData, String jwt) {
    String uri =
        "/api/customers/" + customer.getUuid() + "/node_agents/" + nodeAgentUuid + "/state";
    return doRequestWithJWTAndBody("PUT", uri, jwt, Json.toJson(formData));
  }

  private Result createNode(UUID zoneUuid, NodeInstanceData details, String jwt) {
    String uri = "/api/customers/" + customer.getUuid() + "/zones/" + zoneUuid + "/nodes";
    NodeInstanceFormData formData = new NodeInstanceFormData();
    formData.nodes = Lists.newArrayList(details);
    return doRequestWithJWTAndBody("POST", uri, jwt, Json.toJson(formData));
  }

  private Result unregisterNodeAgent(UUID nodeAgentUuid, String jwt) {
    return doRequestWithJWT(
        "DELETE", "/api/customers/" + customer.getUuid() + "/node_agents/" + nodeAgentUuid, jwt);
  }

  private NodeAgentForm testNodeAgentForm(String name, String ip) {
    NodeAgentForm formData = new NodeAgentForm();
    formData.name = name;
    formData.ip = ip;
    formData.version = "2.16.0.0";
    formData.osType = OSType.LINUX.name();
    formData.archType = ArchType.AMD64.name();
    formData.home = "/home/yugabyte/node-agent";
    return formData;
  }

  private NodeAgent registerTestNodeAgent(String name, String ip) {
    Result result = registerNodeAgent(testNodeAgentForm(name, ip));
    assertOk(result);
    return Json.fromJson(Json.parse(contentAsString(result)), NodeAgent.class);
  }

  private List<Map<String, Object>> joinResultsForIp(String ip) {
    return NodeAgent.getJoinResults(
        customer.getUuid(), NodeAgentFilter.builder().nodeIps(ImmutableSet.of(ip)).build());
  }

  // Signs a token with the claims the node agent uses (node-agent util.GenerateJWT).
  private String createNodeAgentToken(UUID nodeAgentUuid, UUID userUuid) {
    Instant now = Instant.now();
    return createNodeAgentToken(
        nodeAgentUuid, userUuid, Date.from(now), Date.from(now.plus(Duration.ofMinutes(10))));
  }

  private String createNodeAgentToken(
      UUID nodeAgentUuid, UUID userUuid, Date issuedAt, Date expiration) {
    return Jwts.builder()
        .setIssuer(NodeAgentClient.YBA_TOKEN_ISSUER)
        .setSubject(ClientType.NODE_AGENT.name())
        .setIssuedAt(issuedAt)
        .setExpiration(expiration)
        .claim(JWTVerifier.CLIENT_ID_CLAIM.toString(), nodeAgentUuid.toString())
        .claim(JWTVerifier.USER_ID_CLAIM.toString(), userUuid.toString())
        .signWith(NodeAgentManager.getNodeAgentPrivateKey(nodeAgentUuid), SignatureAlgorithm.RS256)
        .compact();
  }

  // Registers a node agent at 10.20.30.40 and marks it ready.
  private NodeAgent registerReadyNodeAgent() {
    NodeAgentForm formData = new NodeAgentForm();
    formData.name = "test";
    formData.ip = "10.20.30.40";
    formData.version = "2.12.0";
    formData.osType = OSType.LINUX.name();
    formData.archType = ArchType.AMD64.name();
    formData.home = "/home/yugabyte/node-agent";
    Result result = registerNodeAgent(formData);
    assertOk(result);
    UUID nodeAgentUuid =
        Json.fromJson(Json.parse(contentAsString(result)), NodeAgent.class).getUuid();
    NodeAgent nodeAgent = NodeAgent.getOrBadRequest(customer.getUuid(), nodeAgentUuid);
    nodeAgent.saveState(State.READY);
    return nodeAgent;
  }

  private void assertForbiddenRequest(String method, String uri, String jwt) {
    Result result = assertPlatformException(() -> doRequestWithJWT(method, uri, jwt));
    assertForbidden(result, "Forbidden");
  }

  @Test
  public void testNodeAgentRegistrationWorkflow() {
    NodeAgentForm formData = new NodeAgentForm();
    formData.name = "test";
    formData.ip = "10.20.30.40";
    formData.version = "2.12.0";
    formData.osType = OSType.LINUX.name();
    formData.archType = ArchType.AMD64.name();
    formData.home = "/home/yugabyte/node-agent";
    // Register the node agent.
    Result result = registerNodeAgent(formData);
    assertOk(result);
    NodeAgent nodeAgent = Json.fromJson(Json.parse(contentAsString(result)), NodeAgent.class);
    assertNotNull(nodeAgent.getUuid());
    UUID nodeAgentUuid = nodeAgent.getUuid();
    nodeAgent = NodeAgent.getOrBadRequest(customer.getUuid(), nodeAgentUuid);
    assertEquals(State.REGISTERING, nodeAgent.getState());
    String jwt = createNodeAgentToken(nodeAgentUuid, user.getUuid());
    result = assertPlatformException(() -> registerNodeAgent(formData));
    assertBadRequest(result, "Node agent is already registered");
    // Report live to the server.
    formData.state = State.READY.name();
    result = updateNodeState(nodeAgentUuid, formData, jwt);
    assertOk(result);
    nodeAgent = NodeAgent.getOrBadRequest(customer.getUuid(), nodeAgentUuid);
    assertEquals(State.READY, nodeAgent.getState());
    NodeInstanceData testNode = new NodeInstanceData();
    testNode.ip = "10.20.30.40";
    testNode.region = region.getCode();
    testNode.zone = zone.getCode();
    testNode.instanceType = "c5.xlarge";
    testNode.sshUser = "ssh-user";
    // Accepted value for NTP_SERVICE_STATUS is "running".
    testNode.nodeConfigs = getTestNodeConfigsSet();
    result = createNode(zone.getUuid(), testNode, jwt);
    assertOk(result);

    NodeConfig pamNode =
        testNode.nodeConfigs.stream()
            .filter(n -> n.type == NodeConfig.Type.PAM_LIMITS_WRITABLE)
            .findFirst()
            .get();
    NodeConfig errCheck = new NodeConfig(NodeConfig.Type.PAM_LIMITS_WRITABLE, "false");
    testNode.nodeConfigs.remove(pamNode);
    testNode.nodeConfigs.add(errCheck);
    // Set an unaccepted value.
    result = assertPlatformException(() -> createNode(zone.getUuid(), testNode, jwt));
    // Missing preflight checks should return an error
    assertEquals(result.status(), BAD_REQUEST);
    result = unregisterNodeAgent(nodeAgentUuid, jwt);
    assertOk(result);
    Path certPath = nodeAgentManager.getNodeAgentBaseCertDirectory(nodeAgent);
    assertTrue(!certPath.toFile().exists());
    result = assertPlatformException(() -> getNodeAgent(nodeAgentUuid, jwt));
    assertUnauthorized(result, "Invalid token");
  }

  // @Test
  // TODO H2 does not support some JSON operators/functions.
  public void testListNodeAgents() {
    NodeAgentForm formData = new NodeAgentForm();
    formData.name = "test1";
    formData.ip = "10.20.30.41";
    // Make this version unmatched.
    formData.version = "2.12.0.0";
    formData.osType = OSType.LINUX.name();
    formData.archType = ArchType.AMD64.name();
    formData.home = "/home/yugabyte/node-agent";
    // Register the node agent.
    Result result = registerNodeAgent(formData);
    assertOk(result);
    formData.name = "test2";
    formData.ip = "10.20.30.42";
    // Make this version match.
    formData.version = "2.16.0.0";
    // Register the node agent.
    result = registerNodeAgent(formData);
    assertOk(result);
    NodeAgent nodeAgent = Json.fromJson(Json.parse(contentAsString(result)), NodeAgent.class);
    // Make this unreachable.
    nodeAgent.updateTimestamp(Date.from(Instant.now().minusSeconds(600)));
    result = listNodeAgents();
    try {
      ArrayNode arrayNode = (ArrayNode) Json.parse(contentAsString(result));
      for (JsonNode node : arrayNode) {
        if (node.get("name").asText().equals("test1")) {
          assertTrue("test1 is expected to be reachable", node.get("reachable").asBoolean());
          assertFalse(
              "test1 is expected to have mismatched version",
              node.get("versionMatched").asBoolean());
        } else {
          assertFalse("test2 is expected to be unreachable", node.get("reachable").asBoolean());
          assertTrue(
              "test2 is expected to have matched version", node.get("versionMatched").asBoolean());
        }
      }
    } catch (Exception e) {
      fail(e.getMessage());
    }
  }

  @Test
  public void testJoinResultsMatchNodeIpsLiterally() {
    NodeAgent nodeAgent1 = registerTestNodeAgent("test1", "10.20.30.41");
    registerTestNodeAgent("test2", "10.20.30.42");
    List<Map<String, Object>> results = joinResultsForIp("10.20.30.41");
    assertEquals(1, results.size());
    assertEquals(nodeAgent1.getUuid(), results.get(0).get("uuid"));
    // Each of these would match every node agent, or fail, if the value were pasted into the SQL.
    for (String ip :
        Arrays.asList(
            "x') or ('1'='1",
            "10.20.30.41' or '1'='1",
            "x') union select uuid, null, name, null, null, null, null, null, null, null"
                + " from node_agent --")) {
      assertTrue("Expected no match for " + ip, joinResultsForIp(ip).isEmpty());
    }
  }

  @Test
  public void testNodeAgentTokenLimitedToAgentRoutes() {
    NodeAgent nodeAgent = registerReadyNodeAgent();
    String jwt = createNodeAgentToken(nodeAgent.getUuid(), user.getUuid());
    String customerPath = "/api/customers/" + customer.getUuid();
    String v1CustomerPath = "/api/v1/customers/" + customer.getUuid();
    // Routes the node agent calls, for its own customer, UUID and node IP.
    assertOk(doRequestWithJWT("GET", customerPath + "/providers/" + provider.getUuid(), jwt));
    assertOk(doRequestWithJWT("GET", v1CustomerPath + "/node_agents?nodeIp=10.20.30.40", jwt));
    // Routes the node agent does not call.
    assertForbiddenRequest("GET", customerPath + "/providers", jwt);
    // Static routes that share the shape of an allowed route.
    assertForbiddenRequest("GET", customerPath + "/providers/suggested_kubernetes_config", jwt);
    assertForbiddenRequest("GET", customerPath + "/universes", jwt);
    assertForbiddenRequest("GET", customerPath + "/node_agents/" + nodeAgent.getUuid(), jwt);
    // Agent routes, but for another node agent, node IP or customer.
    assertForbiddenRequest(
        "PUT", customerPath + "/node_agents/" + UUID.randomUUID() + "/state", jwt);
    assertForbiddenRequest("DELETE", customerPath + "/node_agents/" + UUID.randomUUID(), jwt);
    assertForbiddenRequest("GET", v1CustomerPath + "/node_agents?nodeIp=10.20.30.41", jwt);
    assertForbiddenRequest("GET", v1CustomerPath + "/node_agents", jwt);
    assertForbiddenRequest(
        "DELETE",
        customerPath + "/providers/" + provider.getUuid() + "/instances/10.20.30.41",
        jwt);
    Customer otherCustomer = ModelFactory.testCustomer("tc2", "Test Customer 2");
    assertForbiddenRequest(
        "GET",
        "/api/customers/" + otherCustomer.getUuid() + "/providers/" + provider.getUuid(),
        jwt);
  }

  @Test
  public void testNodeAgentTokenForOtherCustomerUserRejected() {
    NodeAgent nodeAgent = registerReadyNodeAgent();
    Customer otherCustomer = ModelFactory.testCustomer("tc2", "Test Customer 2");
    Users otherUser =
        ModelFactory.testUser(otherCustomer, "other@customer.com", Users.Role.SuperAdmin);
    String jwt = createNodeAgentToken(nodeAgent.getUuid(), otherUser.getUuid());
    assertForbiddenRequest(
        "GET", "/api/customers/" + customer.getUuid() + "/providers/" + provider.getUuid(), jwt);
  }

  @Test
  public void testNodeAgentTokenClaimsValidated() {
    NodeAgent nodeAgent = registerReadyNodeAgent();
    String uri = "/api/customers/" + customer.getUuid() + "/providers/" + provider.getUuid();
    Instant now = Instant.now();
    Date expiration = Date.from(now.plus(Duration.ofMinutes(10)));
    for (String jwt :
        Arrays.asList(
            // Longer than the default yb.node_agent.server.max_token_lifetime (15 minutes).
            createNodeAgentToken(
                nodeAgent.getUuid(),
                user.getUuid(),
                Date.from(now),
                Date.from(now.plus(Duration.ofMinutes(15)).plusSeconds(1))),
            createNodeAgentToken(nodeAgent.getUuid(), user.getUuid(), null, expiration),
            createNodeAgentToken(nodeAgent.getUuid(), user.getUuid(), Date.from(now), null))) {
      Result result = assertPlatformException(() -> doRequestWithJWT("GET", uri, jwt));
      assertUnauthorized(result, "Invalid token");
    }
  }

  @Test
  public void testNodeAgentTokenMaxLifetimeFromConfig() {
    NodeAgent nodeAgent = registerReadyNodeAgent();
    String uri = "/api/customers/" + customer.getUuid() + "/providers/" + provider.getUuid();
    Instant now = Instant.now();
    // A 15-minute token, the default limit, is accepted.
    assertOk(
        doRequestWithJWT(
            "GET",
            uri,
            createNodeAgentToken(
                nodeAgent.getUuid(),
                user.getUuid(),
                Date.from(now),
                Date.from(now.plus(Duration.ofMinutes(15))))));
    // A 10-minute token, as node agents sign, is accepted with the default.
    String jwt =
        createNodeAgentToken(
            nodeAgent.getUuid(),
            user.getUuid(),
            Date.from(now),
            Date.from(now.plus(Duration.ofMinutes(10))));
    assertOk(doRequestWithJWT("GET", uri, jwt));
    mutableConfigFactory
        .globalRuntimeConf()
        .setValue("yb.node_agent.server.max_token_lifetime", "5 minutes");
    Result result = assertPlatformException(() -> doRequestWithJWT("GET", uri, jwt));
    assertUnauthorized(result, "Invalid token");
  }

  @Test
  public void testStaleNodeAgentClaimsDroppedOnAuthentication() {
    // A caller not wrapped in TokenAuthenticator (for example /register) can leave node agent
    // claims on the worker thread. The next authentication must not inherit them.
    RequestContext.put(JWTVerifier.CLIENT_TYPE_CLAIM, JWTVerifier.ClientType.NODE_AGENT);
    RequestContext.put(JWTVerifier.CLIENT_ID_CLAIM, UUID.randomUUID());
    try {
      TokenAuthenticator tokenAuthenticator = app.injector().instanceOf(TokenAuthenticator.class);
      Http.Request request =
          new Http.RequestBuilder()
              .header(TokenAuthenticator.AUTH_TOKEN_HEADER, user.createAuthToken())
              .build();
      assertEquals(
          user.getUuid(), tokenAuthenticator.getCurrentAuthenticatedUser(request).getUuid());
      assertNull(RequestContext.getIfPresent(JWTVerifier.CLIENT_TYPE_CLAIM));
      assertNull(RequestContext.getIfPresent(JWTVerifier.CLIENT_ID_CLAIM));
    } finally {
      RequestContext.clean(TokenAuthenticator.AUTH_KEYS);
    }
  }

  @Test
  public void testJoinResultsBindAllFilters() {
    registerTestNodeAgent("test1", "10.20.30.41");
    NodeAgentFilter filter =
        NodeAgentFilter.builder()
            .nodeIps(ImmutableSet.of("10.20.30.41", "10.20.30.42"))
            .cloudType(CloudType.onprem)
            .providerUuid(provider.getUuid())
            .regionUuid(region.getUuid())
            .zoneUuid(zone.getUuid())
            .universeUuid(UUID.randomUUID())
            .build();
    // The agent is not in any universe, so nothing matches, but every binding must be valid.
    assertTrue(NodeAgent.getJoinResults(customer.getUuid(), filter).isEmpty());
    // Another customer's agents are never returned.
    assertTrue(
        NodeAgent.getJoinResults(
                UUID.randomUUID(),
                NodeAgentFilter.builder().nodeIps(ImmutableSet.of("10.20.30.41")).build())
            .isEmpty());
  }

  @Test
  public void testNodeAgentTokenCannotAddOtherNode() {
    NodeAgent nodeAgent = registerReadyNodeAgent();
    String jwt = createNodeAgentToken(nodeAgent.getUuid(), user.getUuid());
    NodeInstanceData otherNode = new NodeInstanceData();
    otherNode.ip = "10.20.30.41";
    otherNode.region = region.getCode();
    otherNode.zone = zone.getCode();
    otherNode.instanceType = "c5.xlarge";
    otherNode.sshUser = "ssh-user";
    otherNode.nodeConfigs = getTestNodeConfigsSet();
    Result result = assertPlatformException(() -> createNode(zone.getUuid(), otherNode, jwt));
    assertForbidden(result, "Forbidden");
    assertTrue(NodeInstance.listByZone(zone.getUuid(), null).isEmpty());
  }

  @Test
  public void testNodeAgentTokenRejectedForOtherCustomerZoneAndProvider() {
    NodeAgent nodeAgent = registerReadyNodeAgent();
    String jwt = createNodeAgentToken(nodeAgent.getUuid(), user.getUuid());
    Customer otherCustomer = ModelFactory.testCustomer("tc2", "Test Customer 2");
    Provider otherProvider = ModelFactory.onpremProvider(otherCustomer);
    Region otherRegion = Region.create(otherProvider, "region-2", "Region 2", "yb-image-1");
    AvailabilityZone otherZone =
        AvailabilityZone.createOrThrow(otherRegion, "az-2", "AZ 2", "subnet-2");
    NodeInstanceData node = new NodeInstanceData();
    node.ip = nodeAgent.getIp();
    node.region = otherRegion.getCode();
    node.zone = otherZone.getCode();
    node.instanceType = "c5.xlarge";
    node.sshUser = "ssh-user";
    node.nodeConfigs = getTestNodeConfigsSet();
    // The path names this agent's customer, but the zone and provider belong to another one.
    Result result = assertPlatformException(() -> createNode(otherZone.getUuid(), node, jwt));
    assertBadRequest(result, "Invalid AvailabilityZone UUID");
    assertTrue(NodeInstance.listByZone(otherZone.getUuid(), null).isEmpty());
    String uri =
        "/api/customers/"
            + customer.getUuid()
            + "/providers/"
            + otherProvider.getUuid()
            + "/instances/"
            + nodeAgent.getIp();
    result = assertPlatformException(() -> doRequestWithJWT("DELETE", uri, jwt));
    assertBadRequest(result, "Invalid Provider UUID");
  }

  @Test
  public void testNodeAgentTokenRoutesUnrestrictedWhenDisabled() {
    mutableConfigFactory.globalRuntimeConf().setValue("yb.node_agent.restrict_jwt_routes", "false");
    NodeAgent nodeAgent = registerReadyNodeAgent();
    String jwt = createNodeAgentToken(nodeAgent.getUuid(), user.getUuid());
    assertOk(doRequestWithJWT("GET", "/api/customers/" + customer.getUuid() + "/providers", jwt));
  }

  @Test
  public void testDownloadNodeAgent() {
    mutableConfigFactory.globalRuntimeConf().setValue("yb.rbac.use_new_authz", "true");
    Users newUser = ModelFactory.testUser(customer, "Fakeemail.com", Users.Role.ConnectOnly);

    ResourceDefinition rD =
        ResourceDefinition.builder()
            .resourceType(ResourceType.OTHER)
            .resourceUUIDSet(new HashSet<>(Arrays.asList(UUID.randomUUID())))
            .build();
    ResourceGroup rG = new ResourceGroup(new HashSet<>(Arrays.asList(rD)));
    RoleBinding.create(newUser, RoleBindingType.Custom, role, rG);
    Result result =
        downloadNodeAgent(
            "INSTALLER",
            OSType.LINUX.toString(),
            ArchType.AMD64.toString(),
            newUser.createAuthToken());
    assertUnauthorizedNoException(result, "Unable to authorize user");

    ResourceGroup rG1 = new ResourceGroup(new HashSet<>(Arrays.asList(rd1)));
    RoleBinding.create(newUser, RoleBindingType.Custom, role, rG1);

    assertThrows(
        RuntimeException.class,
        () ->
            downloadNodeAgent(
                "INSTALLER",
                OSType.LINUX.toString(),
                ArchType.AMD64.toString(),
                newUser.createAuthToken()));
  }

  public Set<NodeConfig> getTestNodeConfigsSet() {
    Set<NodeConfig> nodeConfigs = Sets.newSet();
    nodeConfigs.add(new NodeConfig(NodeConfig.Type.PROMETHEUS_NO_NODE_EXPORTER, "true"));
    nodeConfigs.add(new NodeConfig(NodeConfig.Type.PYTHON_VERSION, "3.0.0"));
    nodeConfigs.add(new NodeConfig(NodeConfig.Type.USER, "fakeUser"));
    nodeConfigs.add(new NodeConfig(NodeConfig.Type.USER_GROUP, "fakeGroup"));
    nodeConfigs.add(new NodeConfig(NodeConfig.Type.INTERNET_CONNECTION, "true"));
    nodeConfigs.add(new NodeConfig(NodeConfig.Type.TMP_DIR_SPACE, "10000"));
    nodeConfigs.add(new NodeConfig(NodeConfig.Type.PROMETHEUS_SPACE, "10000"));
    nodeConfigs.add(new NodeConfig(NodeConfig.Type.PAM_LIMITS_WRITABLE, "true"));
    nodeConfigs.add(new NodeConfig(NodeConfig.Type.HOME_DIR_SPACE, "10000"));
    nodeConfigs.add(new NodeConfig(NodeConfig.Type.SSH_PORT, "{\"54422\":\"true\"}"));
    nodeConfigs.add(
        new NodeConfig(NodeConfig.Type.MOUNT_POINTS_WRITABLE, "{\"/home/yugabyte\":\"true\"}"));
    nodeConfigs.add(new NodeConfig(NodeConfig.Type.NTP_SERVICE_STATUS, "true"));
    nodeConfigs.add(new NodeConfig(NodeConfig.Type.CPU_CORES, "1"));
    nodeConfigs.add(new NodeConfig(NodeConfig.Type.RAM_SIZE, "4096"));
    return nodeConfigs;
  }
}
