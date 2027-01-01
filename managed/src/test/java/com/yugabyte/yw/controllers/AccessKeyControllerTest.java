// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.controllers;

import static com.yugabyte.yw.common.AssertHelper.assertAuditEntry;
import static com.yugabyte.yw.common.AssertHelper.assertBadRequest;
import static com.yugabyte.yw.common.AssertHelper.assertErrorNodeValue;
import static com.yugabyte.yw.common.AssertHelper.assertErrorResponse;
import static com.yugabyte.yw.common.AssertHelper.assertInternalServerError;
import static com.yugabyte.yw.common.AssertHelper.assertOk;
import static com.yugabyte.yw.common.AssertHelper.assertPlatformException;
import static com.yugabyte.yw.common.AssertHelper.assertUnauthorizedNoException;
import static com.yugabyte.yw.common.AssertHelper.assertValue;
import static com.yugabyte.yw.common.TestHelper.createTempFile;
import static org.hamcrest.CoreMatchers.allOf;
import static org.hamcrest.CoreMatchers.containsString;
import static org.hamcrest.CoreMatchers.equalTo;
import static org.hamcrest.CoreMatchers.notNullValue;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThat;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.doThrow;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;
import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.CONFLICT;
import static play.mvc.Http.Status.FORBIDDEN;
import static play.mvc.Http.Status.INTERNAL_SERVER_ERROR;
import static play.test.Helpers.contentAsString;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.node.ArrayNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.google.common.collect.ImmutableList;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.commissioner.tasks.params.RotateAccessKeyParams;
import com.yugabyte.yw.common.AccessManager;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.rbac.Permission;
import com.yugabyte.yw.common.rbac.PermissionInfo.Action;
import com.yugabyte.yw.common.rbac.PermissionInfo.ResourceType;
import com.yugabyte.yw.controllers.handlers.AccessKeyHandler;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.models.AccessKey;
import com.yugabyte.yw.models.AccessKey.KeyInfo;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.FileData;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.Users;
import com.yugabyte.yw.models.helpers.TaskType;
import com.yugabyte.yw.models.rbac.ResourceGroup;
import com.yugabyte.yw.models.rbac.ResourceGroup.ResourceDefinition;
import com.yugabyte.yw.models.rbac.Role;
import com.yugabyte.yw.models.rbac.Role.RoleType;
import com.yugabyte.yw.models.rbac.RoleBinding;
import com.yugabyte.yw.models.rbac.RoleBinding.RoleBindingType;
import java.io.File;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.nio.file.attribute.PosixFilePermissions;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashSet;
import java.util.List;
import java.util.UUID;
import lombok.extern.slf4j.Slf4j;
import org.apache.pekko.stream.javadsl.FileIO;
import org.apache.pekko.stream.javadsl.Source;
import org.apache.pekko.util.ByteString;
import org.junit.Assume;
import org.junit.Before;
import org.junit.Ignore;
import org.junit.Test;
import org.mockito.ArgumentCaptor;
import org.mockito.InjectMocks;
import org.mockito.MockitoAnnotations;
import play.libs.Json;
import play.mvc.Http;
import play.mvc.Result;

@Slf4j
public class AccessKeyControllerTest extends FakeDBApplication {

  Provider defaultProvider;
  Customer defaultCustomer;
  Users defaultUser;
  Region defaultRegion;
  Role role;
  ResourceDefinition rd1;
  @InjectMocks private AccessKeyHandler accessKeyHandler;

  static final Integer SSH_PORT = 12345;
  static final String DEFAULT_SUDO_SSH_USER = "ssh-user";

  Permission permission1 = new Permission(ResourceType.OTHER, Action.CREATE);
  Permission permission2 = new Permission(ResourceType.OTHER, Action.READ);
  Permission permission3 = new Permission(ResourceType.OTHER, Action.UPDATE);
  Permission permission4 = new Permission(ResourceType.OTHER, Action.DELETE);

  @Before
  public void before() {
    MockitoAnnotations.initMocks(this);
    defaultCustomer = ModelFactory.testCustomer();
    defaultUser = ModelFactory.testUser(defaultCustomer, Users.Role.Admin);
    defaultProvider = ModelFactory.onpremProvider(defaultCustomer);
    defaultRegion = Region.create(defaultProvider, "us-west-2", "us-west-2", "yb-image");
    role =
        Role.create(
            defaultCustomer.getUuid(),
            "FakeRole1",
            "testDescription",
            RoleType.Custom,
            new HashSet<>(Arrays.asList(permission1, permission2, permission3, permission4)));
    rd1 =
        ResourceDefinition.builder()
            .resourceType(ResourceType.OTHER)
            .resourceUUIDSet(new HashSet<>(Arrays.asList(defaultCustomer.getUuid())))
            .build();
    when(mockFileHelperService.createTempFile(anyString(), anyString()))
        .thenAnswer(
            i -> {
              String fileName = i.getArgument(0);
              String fileExtension = i.getArgument(1);
              return Files.createTempFile(Paths.get("/tmp"), fileName, fileExtension);
            });
  }

  private Result getAccessKey(UUID providerUUID, String keyCode, Users user) {
    String uri =
        "/api/customers/"
            + defaultCustomer.getUuid()
            + "/providers/"
            + providerUUID
            + "/access_keys/"
            + keyCode;
    return doRequestWithAuthToken("GET", uri, user.createAuthToken());
  }

  private Result getAccessKey(UUID providerUUID, String keyCode) {
    String uri =
        "/api/customers/"
            + defaultCustomer.getUuid()
            + "/providers/"
            + providerUUID
            + "/access_keys/"
            + keyCode;
    return doRequestWithAuthToken("GET", uri, defaultUser.createAuthToken());
  }

  private Result listAccessKey(UUID providerUUID) {
    String uri =
        "/api/customers/"
            + defaultCustomer.getUuid()
            + "/providers/"
            + providerUUID
            + "/access_keys";
    return doRequestWithAuthToken("GET", uri, defaultUser.createAuthToken());
  }

  private Result listAccessKeyForAllProviders() {
    String uri = "/api/customers/" + defaultCustomer.getUuid() + "/access_keys";
    return doRequestWithAuthToken("GET", uri, defaultUser.createAuthToken());
  }

  private Result createAccessKey(
      UUID providerUUID, String keyCode, boolean uploadFile, boolean useRawString) {
    return createAccessKey(
        providerUUID,
        keyCode,
        uploadFile,
        useRawString,
        defaultRegion,
        true,
        true,
        false,
        false,
        Collections.emptyList());
  }

  private Result createAccessKey(
      UUID providerUUID,
      String keyCode,
      boolean uploadFile,
      boolean useRawString,
      Region region,
      boolean airGapInstall,
      boolean passwordlessSudoAccess,
      boolean skipProvisioning,
      boolean setUpChrony,
      List<String> ntpServers) {
    return createAccessKey(
        providerUUID,
        keyCode,
        uploadFile,
        useRawString,
        region,
        airGapInstall,
        passwordlessSudoAccess,
        skipProvisioning,
        setUpChrony,
        ntpServers,
        true,
        null);
  }

  private Result createAccessKey(
      UUID providerUUID,
      String keyCode,
      boolean uploadFile,
      boolean useRawString,
      Region region,
      boolean airGapInstall,
      boolean passwordlessSudoAccess,
      boolean skipProvisioning,
      boolean setUpChrony,
      List<String> ntpServers,
      boolean showSetUpChrony,
      Integer expirationThresholdDays) {
    String uri =
        "/api/customers/"
            + defaultCustomer.getUuid()
            + "/providers/"
            + providerUUID
            + "/access_keys";

    if (uploadFile) {
      List<Http.MultipartFormData.Part<Source<ByteString, ?>>> bodyData = new ArrayList<>();
      if (keyCode != null) {
        bodyData.add(new Http.MultipartFormData.DataPart("keyCode", keyCode));
        bodyData.add(
            new Http.MultipartFormData.DataPart("regionUUID", region.getUuid().toString()));
        bodyData.add(new Http.MultipartFormData.DataPart("keyType", "PRIVATE"));
        bodyData.add(new Http.MultipartFormData.DataPart("sshUser", "ssh-user"));
        bodyData.add(new Http.MultipartFormData.DataPart("sshPort", SSH_PORT.toString()));
        bodyData.add(new Http.MultipartFormData.DataPart("airGapInstall", "false"));
        String tmpFile = createTempFile("PRIVATE KEY DATA");
        Source<ByteString, ?> keyFile = FileIO.fromFile(new File(tmpFile));
        bodyData.add(
            new Http.MultipartFormData.FilePart<>(
                "keyFile", "test.pem", "application/octet-stream", keyFile));
      }

      return doRequestWithAuthTokenAndMultipartData(
          "POST", uri, defaultUser.createAuthToken(), bodyData, mat);
    } else {
      ObjectNode bodyJson = Json.newObject();
      if (keyCode != null) {
        bodyJson.put("keyCode", keyCode);
        bodyJson.put("regionUUID", region.getUuid().toString());
      }
      if (useRawString) {
        bodyJson.put("keyType", AccessManager.KeyType.PRIVATE.toString());
        bodyJson.put("keyContent", "PRIVATE KEY DATA");
      }
      bodyJson.put("airGapInstall", airGapInstall);
      bodyJson.put("sshUser", DEFAULT_SUDO_SSH_USER);
      bodyJson.put("sshPort", SSH_PORT);
      bodyJson.put("passwordlessSudoAccess", passwordlessSudoAccess);
      bodyJson.put("skipProvisioning", skipProvisioning);
      bodyJson.put("setUpChrony", setUpChrony);
      bodyJson.put("showSetUpChrony", showSetUpChrony);
      bodyJson.put("expirationThresholdDays", expirationThresholdDays);
      if (ntpServers != null) {
        ArrayNode arrayNode = Json.newArray();
        for (String server : ntpServers) {
          arrayNode.add(server);
        }
        bodyJson.putArray("ntpServers").addAll(arrayNode);
      }
      return doRequestWithAuthTokenAndBody("POST", uri, defaultUser.createAuthToken(), bodyJson);
    }
  }

  private Result deleteAccessKey(UUID providerUUID, String keyCode) {
    String uri =
        "/api/customers/"
            + defaultCustomer.getUuid()
            + "/providers/"
            + providerUUID
            + "/access_keys/"
            + keyCode;
    return doRequestWithAuthToken("DELETE", uri, defaultUser.createAuthToken());
  }

  @Test
  public void testGetAccessKeyWithInvalidProviderUUID() {
    UUID invalidProviderUUID = UUID.randomUUID();
    Result result = assertPlatformException(() -> getAccessKey(invalidProviderUUID, "foo"));
    assertBadRequest(result, "Invalid Provider UUID: " + invalidProviderUUID);
    assertAuditEntry(0, defaultCustomer.getUuid());
  }

  @Test
  public void testGetAccessKeyWithInvalidKeyCode() {
    Result result = assertPlatformException(() -> getAccessKey(defaultProvider.getUuid(), "foo"));
    assertEquals(BAD_REQUEST, result.status());
    assertBadRequest(result, "KeyCode not found: foo");
    assertAuditEntry(0, defaultCustomer.getUuid());
  }

  @Test
  public void testGetAccessKeyWithValidKeyCode() {
    AccessKey accessKey =
        AccessKey.create(defaultProvider.getUuid(), "foo", new AccessKey.KeyInfo());
    Result result = getAccessKey(defaultProvider.getUuid(), accessKey.getKeyCode());
    JsonNode json = Json.parse(contentAsString(result));
    assertOk(result);
    JsonNode idKey = json.get("idKey");
    assertValue(idKey, "keyCode", accessKey.getKeyCode());
    assertValue(idKey, "providerUUID", accessKey.getProviderUUID().toString());
    assertAuditEntry(0, defaultCustomer.getUuid());
  }

  @Test
  public void testGetAccessKeyWithValidKeyCodeUsingNewRbacAuthzWithNoPermissions() {
    mutableConfigFactory.globalRuntimeConf().setValue("yb.rbac.use_new_authz", "true");
    AccessKey accessKey =
        AccessKey.create(defaultProvider.getUuid(), "foo", new AccessKey.KeyInfo());
    Result result =
        getAccessKey(
            defaultProvider.getUuid(),
            accessKey.getKeyCode(),
            ModelFactory.testUser(
                defaultCustomer, "test2@gmail.com", com.yugabyte.yw.models.Users.Role.ConnectOnly));
    assertUnauthorizedNoException(result, "Unable to authorize user");
  }

  @Test
  public void testGetAccessKeyWithValidKeyCodeUsingNewRbacAuthzWithPermissions() {
    mutableConfigFactory.globalRuntimeConf().setValue("yb.rbac.use_new_authz", "true");
    ResourceGroup rG = new ResourceGroup(new HashSet<>(Arrays.asList(rd1)));
    RoleBinding.create(defaultUser, RoleBindingType.Custom, role, rG);
    AccessKey accessKey =
        AccessKey.create(defaultProvider.getUuid(), "foo", new AccessKey.KeyInfo());
    Result result = getAccessKey(defaultProvider.getUuid(), accessKey.getKeyCode());
    assertOk(result);
    JsonNode json = Json.parse(contentAsString(result));
    JsonNode idKey = json.get("idKey");
    assertValue(idKey, "keyCode", accessKey.getKeyCode());
    assertValue(idKey, "providerUUID", accessKey.getProviderUUID().toString());
    assertAuditEntry(0, defaultCustomer.getUuid());
  }

  @Test
  public void testGetAccessKeyWithValidKeyCodeUsingNewRbacAuthzWithIncorrectPermissions() {
    mutableConfigFactory.globalRuntimeConf().setValue("yb.rbac.use_new_authz", "true");
    Role role1 =
        Role.create(
            defaultCustomer.getUuid(),
            "FakeRole2",
            "testDescription",
            RoleType.Custom,
            new HashSet<>(Arrays.asList(permission1, permission3, permission4)));
    ResourceGroup rG = new ResourceGroup(new HashSet<>(Arrays.asList(rd1)));
    Users newUser =
        ModelFactory.testUser(
            defaultCustomer, "test2@gmail.com", com.yugabyte.yw.models.Users.Role.ConnectOnly);
    RoleBinding.create(newUser, RoleBindingType.Custom, role1, rG);
    AccessKey accessKey =
        AccessKey.create(defaultProvider.getUuid(), "foo", new AccessKey.KeyInfo());
    Result result = getAccessKey(defaultProvider.getUuid(), accessKey.getKeyCode(), newUser);
    assertUnauthorizedNoException(result, "Unable to authorize user");
  }

  @Test
  public void testListAccessKeyWithInvalidProviderUUID() {
    UUID invalidProviderUUID = UUID.randomUUID();
    Result result = assertPlatformException(() -> listAccessKey(invalidProviderUUID));
    assertBadRequest(result, "Invalid Provider UUID: " + invalidProviderUUID);
    assertAuditEntry(0, defaultCustomer.getUuid());
  }

  @Test
  public void testListAccessKeyWithEmptyData() {
    Result result = listAccessKey(defaultProvider.getUuid());
    JsonNode json = Json.parse(contentAsString(result));
    assertOk(result);
    assertEquals(json.size(), 0);
    assertAuditEntry(0, defaultCustomer.getUuid());
  }

  @Test
  public void testListAccessKeyWithValidData() {
    AccessKey.create(defaultProvider.getUuid(), "key-1", new AccessKey.KeyInfo());
    AccessKey.create(defaultProvider.getUuid(), "key-2", new AccessKey.KeyInfo());
    Result result = listAccessKey(defaultProvider.getUuid());
    JsonNode json = Json.parse(contentAsString(result));
    assertOk(result);
    assertEquals(json.size(), 2);
    json.forEach(
        (key) -> {
          assertThat(
              key.get("idKey").get("keyCode").asText(),
              allOf(notNullValue(), containsString("key-")));
          assertThat(
              key.get("idKey").get("providerUUID").asText(),
              allOf(notNullValue(), equalTo(defaultProvider.getUuid().toString())));
        });
    assertAuditEntry(0, defaultCustomer.getUuid());
  }

  @Test
  public void testListForAllProvidersAccessKeyWithEmptyData() {
    Result result = listAccessKeyForAllProviders();
    JsonNode json = Json.parse(contentAsString(result));
    assertOk(result);
    assertEquals(json.size(), 0);
    assertAuditEntry(0, defaultCustomer.getUuid());
  }

  @Test
  public void testListForAllProvidersAccessKeyWithValidData() {
    Provider newProvider = ModelFactory.gcpProvider(defaultCustomer);
    AccessKey.create(defaultProvider.getUuid(), "key-1", new AccessKey.KeyInfo());
    AccessKey.create(defaultProvider.getUuid(), "key-2", new AccessKey.KeyInfo());
    AccessKey.create(newProvider.getUuid(), "key-3", new AccessKey.KeyInfo());
    Result result = listAccessKeyForAllProviders();
    JsonNode json = Json.parse(contentAsString(result));
    assertOk(result);
    assertEquals(json.size(), 3);
    assertAuditEntry(0, defaultCustomer.getUuid());
  }

  @Test
  public void testCreateAccessKeyWithInvalidProviderUUID() {
    Result result =
        assertPlatformException(() -> createAccessKey(UUID.randomUUID(), "foo", false, false));
    assertBadRequest(result, "provider");
    assertAuditEntry(0, defaultCustomer.getUuid());
  }

  @Test
  public void testCreateAccessKeyWithInvalidParams() {
    Result result =
        assertPlatformException(
            () -> createAccessKey(defaultProvider.getUuid(), null, false, false));
    JsonNode node = Json.parse(contentAsString(result));
    assertErrorNodeValue(node, "keyCode", "This field is required");
    assertAuditEntry(0, defaultCustomer.getUuid());
  }

  @Test
  public void testCreateAccessKeyWithZewroRegionProvider() {
    Provider differentProvider =
        ModelFactory.onpremProvider(ModelFactory.testCustomer("fb", "foo@bar.com"));
    Result result =
        assertPlatformException(
            () -> createAccessKey(differentProvider.getUuid(), "key-code", false, false));
    assertInternalServerError(result, "No regions.");
    assertAuditEntry(0, defaultCustomer.getUuid());
  }

  @Test
  public void testCreateAccessKeyInDifferentRegion() {
    when(mockAccessManager.addKey(
            defaultRegion.getUuid(),
            "key-code",
            null,
            DEFAULT_SUDO_SSH_USER,
            SSH_PORT,
            true,
            false,
            false,
            Collections.emptyList(),
            true))
        .thenAnswer(
            invocation ->
                AccessKey.create(defaultProvider.getUuid(), "key-code", new AccessKey.KeyInfo()));
    Result result = createAccessKey(defaultProvider.getUuid(), "key-code", false, false);
    JsonNode json = Json.parse(contentAsString(result));
    assertOk(result);
    assertAuditEntry(1, defaultCustomer.getUuid());
    assertValue(json.get("idKey"), "keyCode", "key-code");
    assertValue(json.get("idKey"), "providerUUID", defaultProvider.getUuid().toString());
  }

  @Test
  public void testCreateAccessKeyWithoutKeyFile() {
    when(mockAccessManager.addKey(
            defaultRegion.getUuid(),
            "key-code-1",
            null,
            DEFAULT_SUDO_SSH_USER,
            SSH_PORT,
            true,
            false,
            false,
            Collections.emptyList(),
            true))
        .thenAnswer(i -> AccessKey.create(defaultProvider.getUuid(), "key-code-1", new KeyInfo()));
    Result result = createAccessKey(defaultProvider.getUuid(), "key-code-1", false, false);
    JsonNode json = Json.parse(contentAsString(result));
    assertOk(result);
    assertAuditEntry(1, defaultCustomer.getUuid());
    assertValue(json.get("idKey"), "keyCode", "key-code-1");
    assertValue(json.get("idKey"), "providerUUID", defaultProvider.getUuid().toString());
  }

  @Test
  public void testCreateAccessKeyWithKeyFile() throws IOException {
    AccessKey.KeyInfo keyInfo = new AccessKey.KeyInfo();
    keyInfo.publicKey = "/path/to/public.key";
    keyInfo.privateKey = "/path/to/private.key";
    ArgumentCaptor<Path> updatedFile = ArgumentCaptor.forClass(Path.class);
    when(mockAccessManager.uploadKeyFile(
            eq(defaultRegion.getUuid()),
            any(Path.class),
            eq("key-code-1"),
            eq(AccessManager.KeyType.PRIVATE),
            eq("ssh-user"),
            eq(SSH_PORT),
            eq(false),
            eq(false),
            eq(false),
            eq(Collections.emptyList()),
            eq(true),
            eq(true),
            eq(false)))
        .thenAnswer(i -> AccessKey.create(defaultProvider.getUuid(), "key-code-1", keyInfo));
    Result result = createAccessKey(defaultProvider.getUuid(), "key-code-1", true, false);
    verify(mockAccessManager, times(1))
        .uploadKeyFile(
            eq(defaultRegion.getUuid()),
            updatedFile.capture(),
            eq("key-code-1"),
            eq(AccessManager.KeyType.PRIVATE),
            eq("ssh-user"),
            eq(SSH_PORT),
            eq(false),
            eq(false),
            eq(false),
            eq(Collections.emptyList()),
            eq(true),
            eq(true),
            eq(false));
    JsonNode json = Json.parse(contentAsString(result));
    assertOk(result);
    assertAuditEntry(1, defaultCustomer.getUuid());
    assertNotNull(json);
    try {
      List<String> lines = Files.readAllLines(updatedFile.getValue());
      assertEquals(1, lines.size());
      assertThat(lines.get(0), allOf(notNullValue(), equalTo("PRIVATE KEY DATA")));
    } catch (IOException e) {
      assertNull(e.getMessage());
    }
  }

  @Test
  public void testCreateAccessKeyWithKeyString() throws IOException {
    AccessKey.KeyInfo keyInfo = new AccessKey.KeyInfo();
    keyInfo.publicKey = "/path/to/public.key";
    keyInfo.privateKey = "/path/to/private.key";
    ArgumentCaptor<Path> updatedFile = ArgumentCaptor.forClass(Path.class);
    when(mockAccessManager.uploadKeyFile(
            eq(defaultRegion.getUuid()),
            any(Path.class),
            eq("key-code-1"),
            eq(AccessManager.KeyType.PRIVATE),
            eq(DEFAULT_SUDO_SSH_USER),
            eq(SSH_PORT),
            eq(true),
            eq(false),
            eq(false),
            eq(Collections.emptyList()),
            eq(true),
            eq(true),
            eq(false)))
        .thenAnswer(i -> AccessKey.create(defaultProvider.getUuid(), "key-code-1", keyInfo));
    Result result = createAccessKey(defaultProvider.getUuid(), "key-code-1", false, true);
    verify(mockAccessManager, times(1))
        .uploadKeyFile(
            eq(defaultRegion.getUuid()),
            updatedFile.capture(),
            eq("key-code-1"),
            eq(AccessManager.KeyType.PRIVATE),
            eq(DEFAULT_SUDO_SSH_USER),
            eq(SSH_PORT),
            eq(true),
            eq(false),
            eq(false),
            eq(Collections.emptyList()),
            eq(true),
            eq(true),
            eq(false));
    JsonNode json = Json.parse(contentAsString(result));
    assertOk(result);
    assertAuditEntry(1, defaultCustomer.getUuid());
    assertNotNull(json);
    try {
      List<String> lines = Files.readAllLines(updatedFile.getValue());
      assertEquals(1, lines.size());
      assertThat(lines.get(0), allOf(notNullValue(), equalTo("PRIVATE KEY DATA")));
    } catch (IOException e) {
      assertNull(e.getMessage());
    }
  }

  @Test
  @Ignore
  public void testCreateAccessKeyWithException() {
    when(mockAccessManager.addKey(
            defaultRegion.getUuid(),
            "key-code-1",
            null,
            DEFAULT_SUDO_SSH_USER,
            SSH_PORT,
            true,
            false,
            false,
            Collections.emptyList(),
            true))
        .thenThrow(new PlatformServiceException(INTERNAL_SERVER_ERROR, "Something went wrong!!"));
    Result result =
        assertPlatformException(
            () -> createAccessKey(defaultProvider.getUuid(), "key-code-1", false, false));
    assertErrorResponse(result, "Something went wrong!!");
    assertAuditEntry(0, defaultCustomer.getUuid());
  }

  @Test
  public void testCreateAccessKeyWithoutPasswordlessSudoAccessSuccess() {
    Provider onpremProvider = ModelFactory.newProvider(defaultCustomer, Common.CloudType.onprem);
    Region onpremRegion = Region.create(onpremProvider, "onprem-a", "onprem-a", "yb-image");
    when(mockAccessManager.addKey(
            onpremRegion.getUuid(),
            "key-code-1",
            null,
            DEFAULT_SUDO_SSH_USER,
            SSH_PORT,
            true,
            false,
            false,
            Collections.emptyList(),
            true))
        .thenAnswer(
            i -> AccessKey.create(onpremProvider.getUuid(), "key-code-1", new AccessKey.KeyInfo()));
    Result result =
        createAccessKey(
            onpremProvider.getUuid(),
            "key-code-1",
            false,
            false,
            onpremRegion,
            true,
            false,
            false,
            false,
            Collections.emptyList());
    assertOk(result);
    assertAuditEntry(1, defaultCustomer.getUuid());
    verify(mockTemplateManager, times(1))
        .createProvisionTemplate(
            AccessKey.getLatestKey(onpremProvider.getUuid()),
            true,
            false,
            true,
            9300,
            "prometheus",
            false,
            Collections.emptyList());
  }

  @Test
  public void testCreateAccessKeyWithoutPasswordlessSudoAccessError() {
    when(mockAccessManager.addKey(
            defaultRegion.getUuid(),
            "key-code-1",
            null,
            DEFAULT_SUDO_SSH_USER,
            SSH_PORT,
            false,
            false,
            false,
            Collections.emptyList(),
            true))
        .thenAnswer(
            i ->
                AccessKey.create(defaultProvider.getUuid(), "key-code-1", new AccessKey.KeyInfo()));
    doThrow(
            new PlatformServiceException(
                INTERNAL_SERVER_ERROR, "Unable to create access key: key-code-1"))
        .when(mockTemplateManager)
        .createProvisionTemplate(
            any(AccessKey.class),
            eq(false),
            eq(false),
            eq(true),
            eq(9300),
            eq("prometheus"),
            eq(false),
            eq(Collections.emptyList()));
    Result result =
        assertPlatformException(
            () ->
                createAccessKey(
                    defaultProvider.getUuid(),
                    "key-code-1",
                    false,
                    false,
                    defaultRegion,
                    false,
                    false,
                    false,
                    false,
                    Collections.emptyList()));
    assertErrorResponse(result, "Unable to create access key: key-code-1");
    assertAuditEntry(0, defaultCustomer.getUuid());
  }

  @Test
  public void testCreateAccessKeySkipProvisioning() {
    Provider onpremProvider = ModelFactory.newProvider(defaultCustomer, Common.CloudType.onprem);
    Region onpremRegion = Region.create(onpremProvider, "onprem-a", "onprem-a", "yb-image");
    when(mockAccessManager.addKey(
            onpremRegion.getUuid(),
            "key-code-1",
            null,
            DEFAULT_SUDO_SSH_USER,
            SSH_PORT,
            true,
            true,
            false,
            Collections.emptyList(),
            true))
        .thenAnswer(
            invocation ->
                AccessKey.create(onpremProvider.getUuid(), "key-code-1", new AccessKey.KeyInfo()));
    Result result =
        createAccessKey(
            onpremProvider.getUuid(),
            "key-code-1",
            false,
            false,
            onpremRegion,
            true,
            false,
            true,
            false,
            Collections.emptyList());
    assertOk(result);
    assertAuditEntry(1, defaultCustomer.getUuid());
    verify(mockTemplateManager, times(1))
        .createProvisionTemplate(
            AccessKey.getLatestKey(onpremProvider.getUuid()),
            true,
            false,
            true,
            9300,
            "prometheus",
            false,
            Collections.emptyList());
  }

  @Test
  public void testCreateAccessKeySetUpNTP() {
    List<String> serverList = new ArrayList<>();
    serverList.add("0.yb.pool.ntp.org");
    serverList.add("1.yb.pool.ntp.org");
    when(mockAccessManager.addKey(
            defaultRegion.getUuid(),
            "key-code-1",
            null,
            DEFAULT_SUDO_SSH_USER,
            SSH_PORT,
            false,
            false,
            true,
            serverList,
            true))
        .thenAnswer(
            i ->
                AccessKey.create(defaultProvider.getUuid(), "key-code-1", new AccessKey.KeyInfo()));
    Result result =
        createAccessKey(
            defaultProvider.getUuid(),
            "key-code-1",
            false,
            false,
            defaultRegion,
            false,
            false,
            false,
            true,
            serverList);
    assertOk(result);
    assertAuditEntry(1, defaultCustomer.getUuid());
  }

  @Test
  public void testCreateAccessKeySetUpNTPWithList() {
    List<String> serverList = new ArrayList<>();
    serverList.add("0.yb.pool.ntp.org");
    serverList.add("1.yb.pool.ntp.org");
    when(mockAccessManager.addKey(
            defaultRegion.getUuid(),
            "key-code-1",
            null,
            DEFAULT_SUDO_SSH_USER,
            SSH_PORT,
            false,
            false,
            true,
            serverList,
            true))
        .thenAnswer(
            i ->
                AccessKey.create(defaultProvider.getUuid(), "key-code-1", new AccessKey.KeyInfo()));
    Result result =
        createAccessKey(
            defaultProvider.getUuid(),
            "key-code-1",
            false,
            false,
            defaultRegion,
            false,
            false,
            false,
            true,
            serverList);
    assertOk(result);
    assertAuditEntry(1, defaultCustomer.getUuid());
  }

  @Test
  public void testCreateAccessKeySetUpNTPWithoutListOnPrem() {
    Result result =
        assertPlatformException(
            () ->
                createAccessKey(
                    defaultProvider.getUuid(),
                    "key-code-1",
                    false,
                    false,
                    defaultRegion,
                    false,
                    false,
                    false,
                    true,
                    Collections.emptyList()));
    assertBadRequest(result, "NTP servers not provided");
    assertAuditEntry(0, defaultCustomer.getUuid());
  }

  @Test
  public void testCreateAccessKeyWithShowSetUpChronyFalse() {
    List<String> ntpServerList = ImmutableList.of("0.yb.pool.ntp.org", "1.yb.pool.ntp.org");
    when(mockAccessManager.addKey(
            defaultRegion.getUuid(),
            "key-code-1",
            null,
            DEFAULT_SUDO_SSH_USER,
            SSH_PORT,
            false,
            false,
            true,
            ntpServerList,
            false))
        .then(
            invocation ->
                AccessKey.create(defaultProvider.getUuid(), "key-code-1", new AccessKey.KeyInfo()));

    Result result =
        createAccessKey(
            defaultProvider.getUuid(),
            "key-code-1",
            false,
            false,
            defaultRegion,
            false,
            false,
            false,
            true,
            ntpServerList,
            false,
            null);
    assertOk(result);
    assertAuditEntry(1, defaultCustomer.getUuid());
  }

  @Test
  public void testCreateAccessKeyWithExpirationThresholdDays() {
    Integer expirationThresholdDays = 365;
    final String keyCode = "key-code-1";
    when(mockAccessManager.addKey(
            defaultRegion.getUuid(),
            keyCode,
            null,
            DEFAULT_SUDO_SSH_USER,
            SSH_PORT,
            false,
            false,
            false,
            Collections.emptyList(),
            false))
        .thenAnswer(i -> AccessKey.create(defaultProvider.getUuid(), keyCode, new KeyInfo()));
    Result result =
        createAccessKey(
            defaultProvider.getUuid(),
            keyCode,
            false,
            false,
            defaultRegion,
            false,
            false,
            false,
            false,
            Collections.emptyList(),
            false,
            expirationThresholdDays);

    assertOk(result);

    JsonNode json = Json.parse(contentAsString(result));
    AccessKey createdAccessKey = Json.fromJson(json, AccessKey.class);
    assertEquals(
        AccessKey.getLatestKey(defaultProvider.getUuid()).getExpirationDate().toString(),
        createdAccessKey.getExpirationDate().toString());
    assertAuditEntry(1, defaultCustomer.getUuid());
  }

  @Test
  public void testDeleteAccessKeyWithInvalidProviderUUID() {
    UUID invalidProviderUUID = UUID.randomUUID();
    Result result = assertPlatformException(() -> deleteAccessKey(invalidProviderUUID, "foo"));
    assertBadRequest(result, "Invalid Provider UUID: " + invalidProviderUUID);
    assertAuditEntry(0, defaultCustomer.getUuid());
  }

  @Test
  public void testDeleteAccessKeyWithInvalidAccessKeyCode() {
    Result result =
        assertPlatformException(() -> deleteAccessKey(defaultProvider.getUuid(), "foo"));
    assertBadRequest(result, "KeyCode not found: foo");
    assertAuditEntry(0, defaultCustomer.getUuid());
  }

  @Test
  public void testDeleteAccessKeyWithValidAccessKeyCode() {
    KeyInfo keyInfo = new KeyInfo();
    keyInfo.publicKey = createTempFile("PUBLIC-KEY");
    keyInfo.privateKey = createTempFile("PRIVATE-KEY");
    AccessKey accessKey = AccessKey.create(defaultProvider.getUuid(), "key-code-1", keyInfo);

    accessKeyHandler.delete(accessKey);
    assertTrue(Files.notExists(Paths.get(accessKey.getKeyInfo().publicKey)));
    assertTrue(Files.notExists(Paths.get(accessKey.getKeyInfo().privateKey)));
    Result result =
        assertPlatformException(
            () -> AccessKey.getOrBadRequest(defaultProvider.getUuid(), "key-code-1"));
    assertBadRequest(result, "KeyCode not found: key-code-1");
  }

  private AccessKey createAccessKey(String keyCode) {
    KeyInfo keyInfo = new KeyInfo();
    keyInfo.publicKey = createTempFile("PUBLIC-KEY");
    keyInfo.privateKey = createTempFile("PRIVATE-KEY");
    return AccessKey.create(defaultProvider.getUuid(), keyCode, keyInfo);
  }

  // The universe's primary cluster is on defaultProvider and uses the key "demo-access".
  private Universe createUniverse() {
    return ModelFactory.createUniverse(
        "universe-1", defaultCustomer.getId(), Common.CloudType.onprem);
  }

  @Test
  public void testDeleteAccessKeyNotUsedByAnyUniverse() {
    createAccessKey("demo-access");
    AccessKey oldKey = createAccessKey("old-key");
    createUniverse();

    Result result = deleteAccessKey(defaultProvider.getUuid(), "old-key");
    assertOk(result);
    assertNull(AccessKey.get(defaultProvider.getUuid(), "old-key"));
    assertTrue(Files.notExists(Paths.get(oldKey.getKeyInfo().privateKey)));
    assertNotNull(AccessKey.get(defaultProvider.getUuid(), "demo-access"));
    assertAuditEntry(1, defaultCustomer.getUuid());
  }

  @Test
  public void testDeleteAccessKeyUsedByPrimaryCluster() {
    AccessKey key = createAccessKey("demo-access");
    createUniverse();

    Result result =
        assertPlatformException(() -> deleteAccessKey(defaultProvider.getUuid(), "demo-access"));
    assertEquals(FORBIDDEN, result.status());
    assertErrorResponse(result, "Cannot delete access key demo-access: 1 universe(s) use it");
    assertNotNull(AccessKey.get(defaultProvider.getUuid(), "demo-access"));
    assertTrue(Files.exists(Paths.get(key.getKeyInfo().privateKey)));
    assertAuditEntry(0, defaultCustomer.getUuid());
  }

  @Test
  public void testDeleteAccessKeyUsedByReadReplica() {
    createAccessKey("demo-access");
    createAccessKey("read-replica-key");
    Universe universe = createUniverse();
    Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> {
          UniverseDefinitionTaskParams details = u.getUniverseDetails();
          UserIntent readReplicaIntent = details.getPrimaryCluster().userIntent.clone();
          TestUtils.existingProviderInitializer(readReplicaIntent)
              .setAccessCode("read-replica-key");
          details.upsertCluster(readReplicaIntent, null, null, UUID.randomUUID());
          u.setUniverseDetails(details);
        });

    Result result =
        assertPlatformException(
            () -> deleteAccessKey(defaultProvider.getUuid(), "read-replica-key"));
    assertEquals(FORBIDDEN, result.status());
    assertNotNull(AccessKey.get(defaultProvider.getUuid(), "read-replica-key"));
    assertAuditEntry(0, defaultCustomer.getUuid());
  }

  @Test
  public void testDeleteAccessKeyDuringRotation() {
    createAccessKey("demo-access");
    AccessKey newKey = createAccessKey("new-key");
    Universe universe = createUniverse();
    // No universe names the new key until the rotation's last subtask runs.
    TaskInfo rotation = new TaskInfo(TaskType.RotateAccessKey, null);
    rotation.setOwner("test");
    rotation.setTaskState(TaskInfo.State.Running);
    rotation.setTaskParams(
        Json.toJson(
            new RotateAccessKeyParams(
                defaultCustomer.getUuid(),
                defaultProvider.getUuid(),
                universe.getUniverseUUID(),
                newKey)));
    rotation.save();

    Result result =
        assertPlatformException(() -> deleteAccessKey(defaultProvider.getUuid(), "new-key"));
    assertEquals(CONFLICT, result.status());
    assertNotNull(AccessKey.get(defaultProvider.getUuid(), "new-key"));
    assertAuditEntry(0, defaultCustomer.getUuid());

    rotation.setTaskState(TaskInfo.State.Success);
    rotation.save();
    assertOk(deleteAccessKey(defaultProvider.getUuid(), "new-key"));
    assertNull(AccessKey.get(defaultProvider.getUuid(), "new-key"));
  }

  @Test
  public void testDeleteAccessKeyWithUnsearchableKeyDirectory() throws IOException {
    // Root ignores directory permissions.
    Assume.assumeFalse("root".equals(System.getProperty("user.name")));
    Path keyDir = Files.createTempDirectory("access-key");
    KeyInfo keyInfo = new KeyInfo();
    keyInfo.privateKey = createTempFile(keyDir.toString(), "private.pem", "PRIVATE-KEY");
    AccessKey.create(defaultProvider.getUuid(), "key-code-1", keyInfo);
    // Without search permission on its directory, the key file can be neither stat'd nor deleted.
    Files.setPosixFilePermissions(keyDir, PosixFilePermissions.fromString("rw-------"));
    try {
      Result result =
          assertPlatformException(() -> deleteAccessKey(defaultProvider.getUuid(), "key-code-1"));
      assertBadRequest(result, "Failed to delete");
      assertNotNull(AccessKey.get(defaultProvider.getUuid(), "key-code-1"));
    } finally {
      Files.setPosixFilePermissions(keyDir, PosixFilePermissions.fromString("rwx------"));
    }
    assertTrue(Files.exists(Paths.get(keyInfo.privateKey)));
  }

  @Test
  public void testDeleteAccessKeyWithMissingFile() throws IOException {
    AccessKey key = createAccessKey("key-code-1");
    String privateKey = key.getKeyInfo().privateKey;
    String privateKeyRelativePath = FileData.getRelativePath(privateKey);
    FileData.create(UUID.randomUUID(), privateKeyRelativePath, "pem", "PRIVATE-KEY");
    Files.delete(Paths.get(privateKey));

    Result result = deleteAccessKey(defaultProvider.getUuid(), "key-code-1");
    assertOk(result);
    assertNull(AccessKey.get(defaultProvider.getUuid(), "key-code-1"));
    assertTrue(Files.notExists(Paths.get(key.getKeyInfo().publicKey)));
    assertNull(FileData.getFromFile(privateKeyRelativePath));
  }
}
