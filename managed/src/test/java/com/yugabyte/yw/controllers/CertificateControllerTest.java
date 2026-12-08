// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.controllers;

import static com.yugabyte.yw.common.AssertHelper.assertAuditEntry;
import static com.yugabyte.yw.common.AssertHelper.assertBadRequest;
import static com.yugabyte.yw.common.AssertHelper.assertPlatformException;
import static com.yugabyte.yw.common.TestHelper.createTempFile;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotEquals;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertTrue;
import static org.mockito.Mockito.spy;
import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.OK;
import static play.test.Helpers.contentAsString;

import com.fasterxml.jackson.core.type.TypeReference;
import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.typesafe.config.Config;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.TestHelper;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.certmgmt.CertConfigType;
import com.yugabyte.yw.common.certmgmt.CertificateHelper;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.impl.SettableRuntimeConfigFactory;
import com.yugabyte.yw.forms.CertificateParams;
import com.yugabyte.yw.models.CertificateInfo;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Users;
import com.yugabyte.yw.models.extended.CertificateInfoExt;
import java.io.File;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Paths;
import java.security.KeyPair;
import java.security.NoSuchAlgorithmException;
import java.security.cert.X509Certificate;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Date;
import java.util.List;
import java.util.UUID;
import org.apache.commons.io.FileUtils;
import org.junit.After;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.junit.MockitoJUnitRunner;
import play.libs.Json;
import play.mvc.Result;

@RunWith(MockitoJUnitRunner.class)
public class CertificateControllerTest extends FakeDBApplication {
  private Customer customer;
  private Users user;
  private final List<String> test_certs = Arrays.asList("test_cert1", "test_cert2", "test_cert3");
  private final List<UUID> test_certs_uuids = new ArrayList<>();
  private Config spyConf;
  private CertificateHelper certificateHelper;

  @Before
  public void setUp() {
    customer = ModelFactory.testCustomer();
    user = ModelFactory.testUser(customer);
    certificateHelper = new CertificateHelper(app.injector().instanceOf(RuntimeConfGetter.class));
    spyConf = spy(app.config());
    for (String cert : test_certs) {
      test_certs_uuids.add(certificateHelper.createRootCA(spyConf, cert, customer.getUuid()));
    }
  }

  @After
  public void tearDown() throws IOException {
    FileUtils.deleteDirectory(new File("/tmp/" + getClass().getSimpleName() + "/certs"));
  }

  private Result listCertificates(UUID customerUUID) {
    String uri = "/api/customers/" + customerUUID + "/certificates";
    return doRequestWithAuthToken("GET", uri, user.createAuthToken());
  }

  private Result uploadCertificate(UUID customerUUID, ObjectNode bodyJson) {
    String uri = "/api/customers/" + customerUUID + "/certificates";
    return doRequestWithAuthTokenAndBody("POST", uri, user.createAuthToken(), bodyJson);
  }

  private Result updateCertificate(UUID customerUUID, UUID rootUUID, ObjectNode bodyJson) {
    String uri =
        "/api/customers/" + customerUUID + "/certificates/" + rootUUID + "/update_empty_cert";
    return doRequestWithAuthTokenAndBody("POST", uri, user.createAuthToken(), bodyJson);
  }

  private Result getCertificate(UUID customerUUID, String label) {
    String uri = "/api/customers/" + customerUUID + "/certificates/" + label;
    return doRequestWithAuthToken("GET", uri, user.createAuthToken());
  }

  private Result deleteCertificate(UUID customerUUID, UUID certUUID) {
    String uri = "/api/customers/" + customerUUID + "/certificates/" + certUUID.toString();
    return doRequestWithAuthToken("DELETE", uri, user.createAuthToken());
  }

  private Result createClientCertificate(UUID customerUUID, UUID rootUUID, ObjectNode bodyJson) {
    String uri = "/api/customers/" + customerUUID + "/certificates/" + rootUUID;
    return doRequestWithAuthTokenAndBody("POST", uri, user.createAuthToken(), bodyJson);
  }

  private Result getRootCertificate(UUID customerUUID, UUID rootUUID) {
    String uri = "/api/customers/" + customerUUID + "/certificates/" + rootUUID + "/download";
    return doRequestWithAuthToken("GET", uri, user.createAuthToken());
  }

  private Result createSelfSignedCertificate(UUID customerUUID, ObjectNode bodyJson) {
    String uri = "/api/customers/" + customerUUID + "/certificates/create_self_signed_cert";
    return doRequestWithAuthTokenAndBody("POST", uri, user.createAuthToken(), bodyJson);
  }

  @Test
  public void testListCertificates() {
    ModelFactory.createUniverse(customer.getId(), test_certs_uuids.get(0));
    Result result = listCertificates(customer.getUuid());
    JsonNode json = Json.parse(contentAsString(result));
    assertEquals(OK, result.status());
    List<UUID> result_uuids = new ArrayList<>();
    List<String> result_labels = new ArrayList<>();
    List<CertificateInfoExt> certs =
        Json.mapper().convertValue(json, new TypeReference<List<CertificateInfoExt>>() {});
    for (CertificateInfoExt cert : certs) {
      CertificateInfo info = cert.getCertificateInfo();
      if (info.getUuid().toString().equals(test_certs_uuids.get(0).toString())) {
        assertTrue(info.getInUse());
        assertNotEquals(info.getUniverseDetails(), new ArrayList<>());
      } else {
        assertFalse(info.getInUse());
        assertEquals(info.getUniverseDetails(), new ArrayList<>());
      }
      result_uuids.add(info.getUuid());
      result_labels.add(info.getLabel());
      assertEquals(info.getCertType(), CertConfigType.SelfSigned);
    }
    assertEquals(test_certs, result_labels);
    assertEquals(test_certs_uuids, result_uuids);
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testListCertificatesBackwardCompatible() {
    SettableRuntimeConfigFactory configFactory =
        app.injector().instanceOf(SettableRuntimeConfigFactory.class);
    configFactory
        .globalRuntimeConf()
        .setValue(GlobalConfKeys.backwardCompatibleDate.getKey(), "true");

    ModelFactory.createUniverse(customer.getId(), test_certs_uuids.get(0));
    Result result = listCertificates(customer.getUuid());
    JsonNode json = Json.parse(contentAsString(result));
    List<CertificateInfoExt> certs =
        Json.mapper().convertValue(json, new TypeReference<List<CertificateInfoExt>>() {});
    for (CertificateInfoExt cert : certs) {
      assertNotNull(cert.getStartDate());
      assertNotNull(cert.getExpiryDate());
    }
  }

  @Test
  public void testDeleteCertificate() {
    UUID cert_uuid = test_certs_uuids.get(0);
    CertificateInfo certificate = CertificateInfo.getOrBadRequest(cert_uuid);
    Result result = deleteCertificate(customer.getUuid(), cert_uuid);
    assertEquals(OK, result.status());
    assertTrue(Files.notExists(Paths.get(certificate.getCertificate())));
    result = assertPlatformException(() -> CertificateInfo.getOrBadRequest(cert_uuid));
    assertBadRequest(result, "Invalid Cert ID: " + cert_uuid);
    assertAuditEntry(1, customer.getUuid());
  }

  @Test
  public void testDeleteInvalidCertificate() {
    UUID uuid = UUID.randomUUID();
    Result result = assertPlatformException(() -> deleteCertificate(customer.getUuid(), uuid));
    JsonNode json = Json.parse(contentAsString(result));
    assertEquals(BAD_REQUEST, result.status());
  }

  @Test
  public void testGetCertificate() {
    UUID cert_uuid = test_certs_uuids.get(0);
    Result result = getCertificate(customer.getUuid(), test_certs.get(0));
    JsonNode json = Json.parse(contentAsString(result));
    assertEquals(OK, result.status());
    assertEquals(cert_uuid, UUID.fromString(json.asText()));
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testUploadCertificate() throws IOException {
    String cert_content = TestUtils.readResource("platform.dev.crt");
    ObjectNode bodyJson = Json.newObject();
    bodyJson.put("label", "test");
    bodyJson.put("certContent", cert_content);
    bodyJson.put("keyContent", "key_test");
    Date date = new Date();
    bodyJson.put("certStart", date.getTime());
    bodyJson.put("certExpiry", date.getTime());
    bodyJson.put("certType", "SelfSigned");
    Result result = assertPlatformException(() -> uploadCertificate(customer.getUuid(), bodyJson));
    JsonNode json = Json.parse(contentAsString(result));
    assertEquals(BAD_REQUEST, result.status());
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testUploadCertificateNoKeyFail() {
    ObjectNode bodyJson = Json.newObject();
    bodyJson.put("label", "test");
    bodyJson.put("certContent", "cert_test");
    Date date = new Date();
    bodyJson.put("certStart", date.getTime());
    bodyJson.put("certExpiry", date.getTime());
    bodyJson.put("certType", "SelfSigned");
    Result result = assertPlatformException(() -> uploadCertificate(customer.getUuid(), bodyJson));
    assertEquals(BAD_REQUEST, result.status());
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testUploadCustomCertificate() throws IOException {
    String cert_content = TestUtils.readResource("platform.dev.crt");
    ObjectNode bodyJson = Json.newObject();
    bodyJson.put("label", "test");
    bodyJson.put("certContent", cert_content);
    Date date = new Date();
    bodyJson.put("certStart", date.getTime());
    bodyJson.put("certExpiry", date.getTime());
    bodyJson.put("certType", "CustomCertHostPath");
    ObjectNode certJson = Json.newObject();
    certJson.put("rootCertPath", "/tmp/rootCertPath");
    certJson.put("nodeCertPath", "/tmp/nodeCertPath");
    certJson.put("nodeKeyPath", "/tmp/nodeKeyPath");
    bodyJson.set("customCertInfo", certJson);

    Result result = uploadCertificate(customer.getUuid(), bodyJson);
    JsonNode json = Json.parse(contentAsString(result));
    assertEquals(OK, result.status());
    UUID certUUID = UUID.fromString(json.asText());
    CertificateInfo ci = CertificateInfo.get(certUUID);
    assertEquals(ci.getLabel(), "test");
    assertTrue(ci.getCertificate().contains("/tmp"));
    assertEquals(ci.getCertType(), CertConfigType.CustomCertHostPath);
    assertAuditEntry(1, customer.getUuid());
  }

  @Test
  public void testUploadCustomServerCertificate() throws IOException {
    String cert_content = TestUtils.readResource("platform.dev.crt");
    String server_cert_content = TestUtils.readResource("server.dev.crt");
    String server_key_content = TestUtils.readResource("server.dev.key");
    ObjectNode bodyJson = Json.newObject();
    bodyJson.put("label", "test");
    bodyJson.put("certContent", cert_content);
    Date date = new Date();
    bodyJson.put("certStart", date.getTime());
    bodyJson.put("certExpiry", date.getTime());
    bodyJson.put("certType", "CustomServerCert");
    ObjectNode certJson = Json.newObject();
    certJson.put("serverCertContent", server_cert_content);
    certJson.put("serverKeyContent", server_key_content);
    bodyJson.put("customServerCertData", certJson);

    Result result = uploadCertificate(customer.getUuid(), bodyJson);
    JsonNode json = Json.parse(contentAsString(result));
    assertEquals(OK, result.status());
    UUID certUUID = UUID.fromString(json.asText());
    CertificateInfo ci = CertificateInfo.get(certUUID);
    CertificateInfo.CustomServerCertInfo customServerCertInfo = ci.getCustomServerCertInfo();
    assertEquals(ci.getLabel(), "test");
    assertTrue(ci.getCertificate().contains("/tmp"));
    assertTrue(customServerCertInfo.serverCert.contains("/tmp"));
    assertTrue(customServerCertInfo.serverKey.contains("/tmp"));
    assertEquals(ci.getCertType(), CertConfigType.CustomServerCert);
    assertAuditEntry(1, customer.getUuid());
  }

  // ---------------------------------------------------------------------------
  // Root certificate/key upload tests for the three upload-style cert types:
  //   SelfSigned, CustomCertHostPath, CustomServerCert.
  // Each test exercises CertificateController.upload end-to-end (HTTP + DB +
  // on-disk artifacts) and verifies the resulting CertificateInfo row.
  // ---------------------------------------------------------------------------

  @Test
  public void testUploadSelfSignedRootCertificate() throws Exception {
    // Generate a real CA cert + matching private key so the default validation
    // (cert/key match) inside CertificateHelper.uploadRootCA passes.
    KeyPair keyPair = CertificateHelper.getKeyPairObject();
    X509Certificate caCert =
        certificateHelper.generateCACertificate(
            "upload-self-signed-test", keyPair, /*expiryInYear*/ 4);
    String certPem = CertificateHelper.getAsPemString(caCert);
    String keyPem = CertificateHelper.getAsPemString(keyPair.getPrivate());

    ObjectNode bodyJson = Json.newObject();
    bodyJson.put("label", "upload_self_signed_test");
    bodyJson.put("certContent", certPem);
    bodyJson.put("keyContent", keyPem);
    bodyJson.put("certStart", caCert.getNotBefore().getTime());
    bodyJson.put("certExpiry", caCert.getNotAfter().getTime());
    bodyJson.put("certType", CertConfigType.SelfSigned.name());

    Result result = uploadCertificate(customer.getUuid(), bodyJson);
    assertEquals(OK, result.status());

    UUID certUUID = UUID.fromString(Json.parse(contentAsString(result)).asText());
    CertificateInfo ci = CertificateInfo.get(certUUID);
    assertNotNull(ci);
    assertEquals("upload_self_signed_test", ci.getLabel());
    assertEquals(CertConfigType.SelfSigned, ci.getCertType());
    assertFalse(ci.getInUse());
    // Both cert and key files must have been written under the storage path.
    assertNotNull(ci.getCertificate());
    assertNotNull(ci.getPrivateKey());
    assertTrue(Files.exists(Paths.get(ci.getCertificate())));
    assertTrue(Files.exists(Paths.get(ci.getPrivateKey())));
    assertAuditEntry(1, customer.getUuid());
  }

  @Test
  public void testUploadCustomCertHostPathRootCertificate() throws IOException {
    String certContent = TestUtils.readResource("platform.dev.crt");
    ObjectNode bodyJson = Json.newObject();
    Date date = new Date();
    bodyJson.put("label", "upload_custom_host_path_test");
    bodyJson.put("certContent", certContent);
    bodyJson.put("certStart", date.getTime());
    bodyJson.put("certExpiry", date.getTime());
    bodyJson.put("certType", CertConfigType.CustomCertHostPath.name());
    ObjectNode customCertInfo = Json.newObject();
    customCertInfo.put("rootCertPath", "/tmp/rootCertPath");
    customCertInfo.put("nodeCertPath", "/tmp/nodeCertPath");
    customCertInfo.put("nodeKeyPath", "/tmp/nodeKeyPath");
    customCertInfo.put("clientCertPath", "/tmp/clientCertPath");
    customCertInfo.put("clientKeyPath", "/tmp/clientKeyPath");
    bodyJson.set("customCertInfo", customCertInfo);

    Result result = uploadCertificate(customer.getUuid(), bodyJson);
    assertEquals(OK, result.status());

    UUID certUUID = UUID.fromString(Json.parse(contentAsString(result)).asText());
    CertificateInfo ci = CertificateInfo.get(certUUID);
    assertNotNull(ci);
    assertEquals("upload_custom_host_path_test", ci.getLabel());
    assertEquals(CertConfigType.CustomCertHostPath, ci.getCertType());
    assertFalse(ci.getInUse());
    // CustomCertHostPath stores only paths; the round-tripped struct must match
    // exactly what was POSTed.
    CertificateParams.CustomCertInfo persisted = ci.getCustomCertPathParams();
    assertNotNull(persisted);
    assertEquals("/tmp/rootCertPath", persisted.rootCertPath);
    assertEquals("/tmp/nodeCertPath", persisted.nodeCertPath);
    assertEquals("/tmp/nodeKeyPath", persisted.nodeKeyPath);
    assertEquals("/tmp/clientCertPath", persisted.clientCertPath);
    assertEquals("/tmp/clientKeyPath", persisted.clientKeyPath);
    assertAuditEntry(1, customer.getUuid());
  }

  @Test
  public void testUploadCustomServerRootCertificate() throws IOException {
    String certContent = TestUtils.readResource("platform.dev.crt");
    String serverCertContent = TestUtils.readResource("server.dev.crt");
    String serverKeyContent = TestUtils.readResource("server.dev.key");
    ObjectNode bodyJson = Json.newObject();
    Date date = new Date();
    bodyJson.put("label", "upload_custom_server_test");
    bodyJson.put("certContent", certContent);
    bodyJson.put("certStart", date.getTime());
    bodyJson.put("certExpiry", date.getTime());
    bodyJson.put("certType", CertConfigType.CustomServerCert.name());
    ObjectNode serverCertJson = Json.newObject();
    serverCertJson.put("serverCertContent", serverCertContent);
    serverCertJson.put("serverKeyContent", serverKeyContent);
    bodyJson.set("customServerCertData", serverCertJson);

    Result result = uploadCertificate(customer.getUuid(), bodyJson);
    assertEquals(OK, result.status());

    UUID certUUID = UUID.fromString(Json.parse(contentAsString(result)).asText());
    CertificateInfo ci = CertificateInfo.get(certUUID);
    assertNotNull(ci);
    assertEquals("upload_custom_server_test", ci.getLabel());
    assertEquals(CertConfigType.CustomServerCert, ci.getCertType());
    assertFalse(ci.getInUse());
    // The root cert and the server cert+key must all be persisted to disk.
    assertNotNull(ci.getCertificate());
    assertTrue(Files.exists(Paths.get(ci.getCertificate())));
    CertificateInfo.CustomServerCertInfo serverInfo = ci.getCustomServerCertInfo();
    assertNotNull(serverInfo);
    assertNotNull(serverInfo.serverCert);
    assertNotNull(serverInfo.serverKey);
    assertTrue(Files.exists(Paths.get(serverInfo.serverCert)));
    assertTrue(Files.exists(Paths.get(serverInfo.serverKey)));
    assertAuditEntry(1, customer.getUuid());
  }

  @Test
  public void testUpdateCustomCertificate() throws IOException, NoSuchAlgorithmException {
    UUID certUUID = UUID.randomUUID();
    Date date = new Date();
    createTempFile("certificate_controller_test_ca.crt", "test-cert");
    CertificateParams.CustomCertInfo emptyCustomCertPathParams = null;
    CertificateInfo.create(
        certUUID,
        customer.getUuid(),
        "test",
        date,
        date,
        TestHelper.TMP_PATH + "/certificate_controller_test_ca.crt",
        emptyCustomCertPathParams);
    CertificateParams.CustomCertInfo customCertInfo =
        CertificateInfo.get(certUUID).getCustomCertPathParams();
    assertNull(customCertInfo);
    ObjectNode bodyJson = Json.newObject();
    bodyJson.put("label", "test");
    bodyJson.put("certContent", "cert_test");
    bodyJson.put("certStart", date.getTime());
    bodyJson.put("certExpiry", date.getTime());
    bodyJson.put("certType", "CustomCertHostPath");
    ObjectNode certJson = Json.newObject();
    certJson.put("rootCertPath", "/tmp/rootCertPath");
    certJson.put("nodeCertPath", "/tmp/nodeCertPath");
    certJson.put("nodeKeyPath", "/tmp/nodeKeyPath");
    bodyJson.set("customCertInfo", certJson);

    Result result = updateCertificate(customer.getUuid(), certUUID, bodyJson);
    assertEquals(OK, result.status());
    customCertInfo = CertificateInfo.get(certUUID).getCustomCertPathParams();
    assertNotNull(customCertInfo);
  }

  @Test
  public void testUpdateCustomCertificateFailure() throws IOException, NoSuchAlgorithmException {
    UUID certUUID = UUID.randomUUID();
    Date date = new Date();
    CertificateParams.CustomCertInfo customCertInfo = new CertificateParams.CustomCertInfo();
    customCertInfo.rootCertPath = "rootCertPath";
    customCertInfo.nodeCertPath = "nodeCertPath";
    customCertInfo.nodeKeyPath = "nodeKeyPath";
    createTempFile("certificate_controller_test_ca.crt", "test-cert");
    CertificateInfo.create(
        certUUID,
        customer.getUuid(),
        "test",
        date,
        date,
        TestHelper.TMP_PATH + "/certificate_controller_test_ca.crt",
        customCertInfo);
    customCertInfo = CertificateInfo.get(certUUID).getCustomCertPathParams();
    assertNotNull(customCertInfo);

    ObjectNode bodyJson = Json.newObject();
    bodyJson.put("label", "test");
    bodyJson.put("certContent", "cert_test");
    bodyJson.put("certStart", date.getTime());
    bodyJson.put("certExpiry", date.getTime());
    bodyJson.put("certType", "CustomCertHostPath");
    ObjectNode certJson = Json.newObject();
    certJson.put("rootCertPath", "/tmp/rootCertPath");
    certJson.put("nodeCertPath", "/tmp/nodeCertPath");
    certJson.put("nodeKeyPath", "/tmp/nodeKeyPath");
    bodyJson.put("customCertInfo", certJson);

    Result result =
        assertPlatformException(() -> updateCertificate(customer.getUuid(), certUUID, bodyJson));
    assertEquals(BAD_REQUEST, result.status());
  }

  @Test
  public void testCreateClientCertificate() {
    String cert_content = TestUtils.readResource("platform.dev.crt");
    ObjectNode bodyJson = Json.newObject();
    Date date = new Date();
    bodyJson.put("username", "test");
    bodyJson.put("certStart", date.getTime());
    bodyJson.put("certExpiry", date.getTime());
    bodyJson.put("certContent", cert_content);
    UUID rootCA = certificateHelper.createRootCA(spyConf, "test-universe", customer.getUuid());
    Result result = createClientCertificate(customer.getUuid(), rootCA, bodyJson);
    JsonNode json = Json.parse(contentAsString(result));
    assertEquals(OK, result.status());
    String clientCert = json.get("yugabytedb.crt").asText();
    String clientKey = json.get("yugabytedb.key").asText();
    assertNotNull(clientCert);
    assertNotNull(clientKey);
    assertAuditEntry(1, customer.getUuid());
  }

  @Test
  public void testGetRootCertificate() {
    UUID rootCA = certificateHelper.createRootCA(spyConf, "test-universe", customer.getUuid());
    Result result = getRootCertificate(customer.getUuid(), rootCA);
    JsonNode json = Json.parse(contentAsString(result));
    assertEquals(OK, result.status());
    String rootCert = json.get("root.crt").asText();
    assertNotNull(rootCert);
    assertAuditEntry(1, customer.getUuid());
  }

  @Test
  public void testCreateSelfSignedCertificate() {
    ObjectNode bodyJson = Json.newObject();
    bodyJson.put("label", "create_self_signed_cert_test");
    Result result = createSelfSignedCertificate(customer.getUuid(), bodyJson);
    JsonNode json = Json.parse(contentAsString(result));
    assertEquals(OK, result.status());
    UUID certUUID = UUID.fromString(json.asText());
    CertificateInfo ci = CertificateInfo.get(certUUID);
    System.out.println(ci.getLabel());
    assertEquals(ci.getLabel(), "create_self_signed_cert_test");
    assertEquals(ci.getCertType(), CertConfigType.SelfSigned);
    assertAuditEntry(1, customer.getUuid());
  }

  @Test
  public void testCreateCertificateWithDuplicateLabel() {
    // Create a new certificate with label = test_dup_cert
    String cert_content = TestUtils.readResource("platform.dev.crt");
    Date date = new Date();
    ObjectNode certConfig = Json.newObject();
    certConfig.put("label", "test_dup_cert");
    certConfig.put("certContent", cert_content);
    certConfig.put("certStart", date.getTime());
    certConfig.put("certExpiry", date.getTime());
    certConfig.put("certType", "CustomCertHostPath");
    ObjectNode certJson = Json.newObject();
    certJson.put("rootCertPath", "/tmp/rootCertPath");
    certJson.put("nodeCertPath", "/tmp/nodeCertPath");
    certJson.put("nodeKeyPath", "/tmp/nodeKeyPath");
    certConfig.set("customCertInfo", certJson);
    Result result = uploadCertificate(customer.getUuid(), certConfig);
    // Create the same certificate again
    Result createDuplicateCertificateResult =
        assertPlatformException(() -> uploadCertificate(customer.getUuid(), certConfig));
    assertBadRequest(
        createDuplicateCertificateResult, "Certificate with name - test_dup_cert already exists");
  }

  private static final List<String> INVALID_LABELS =
      Arrays.asList("na#b", "na;b", "na'b", "na\"b", "na\nb", "na b", "na$(id)", "na~1", "-na");

  @Test
  public void testValidateCertLabel() {
    String longest = "a".repeat(CertificateHelper.CERT_LABEL_MAX_LENGTH);
    for (String label : Arrays.asList("a", "0", "yb-admin-db", "my_cert.v2", "A-b_c.D", longest)) {
      CertificateHelper.validateCertLabel(label);
    }
    List<String> invalid = new ArrayList<>(INVALID_LABELS);
    invalid.add("");
    invalid.add(longest + "a");
    invalid.add(null);
    for (String label : invalid) {
      Result result = assertPlatformException(() -> CertificateHelper.validateCertLabel(label));
      assertBadRequest(result, "Invalid certificate label");
    }
  }

  @Test
  public void testUploadCertificateWithInvalidLabel() {
    int certCount = CertificateInfo.getAll(customer.getUuid()).size();
    String certContent = TestUtils.readResource("platform.dev.crt");
    Date date = new Date();
    for (String label : INVALID_LABELS) {
      ObjectNode certConfig = Json.newObject();
      certConfig.put("label", label);
      certConfig.put("certContent", certContent);
      certConfig.put("certStart", date.getTime());
      certConfig.put("certExpiry", date.getTime());
      certConfig.put("certType", "CustomCertHostPath");
      ObjectNode certJson = Json.newObject();
      certJson.put("rootCertPath", "/tmp/rootCertPath");
      certJson.put("nodeCertPath", "/tmp/nodeCertPath");
      certJson.put("nodeKeyPath", "/tmp/nodeKeyPath");
      certConfig.set("customCertInfo", certJson);

      Result result =
          assertPlatformException(() -> uploadCertificate(customer.getUuid(), certConfig));

      assertBadRequest(result, "Invalid certificate label");
    }
    assertEquals(certCount, CertificateInfo.getAll(customer.getUuid()).size());
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testCreateSelfSignedCertificateWithInvalidLabel() {
    int certCount = CertificateInfo.getAll(customer.getUuid()).size();
    for (String label : INVALID_LABELS) {
      ObjectNode bodyJson = Json.newObject();
      bodyJson.put("label", label);

      Result result =
          assertPlatformException(() -> createSelfSignedCertificate(customer.getUuid(), bodyJson));

      assertBadRequest(result, "Invalid certificate label");
    }
    assertEquals(certCount, CertificateInfo.getAll(customer.getUuid()).size());
    assertAuditEntry(0, customer.getUuid());
  }
}
