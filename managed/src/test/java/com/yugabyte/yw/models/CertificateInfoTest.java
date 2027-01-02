// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.models;

import static com.yugabyte.yw.common.ModelFactory.createUniverse;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotEquals;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.Mockito.spy;
import static play.mvc.Http.Status.BAD_REQUEST;

import com.fasterxml.jackson.databind.JsonNode;
import com.typesafe.config.Config;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.common.DeltaEvaluator;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.NodeDetailsArrayComparator;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.Util.UniverseDetailSubset;
import com.yugabyte.yw.common.certmgmt.CertificateHelper;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.models.helpers.StateTransitionDetails;
import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Set;
import java.util.UUID;
import org.apache.commons.io.FileUtils;
import org.junit.After;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.junit.MockitoJUnitRunner;
import play.libs.Json;

@RunWith(MockitoJUnitRunner.class)
public class CertificateInfoTest extends FakeDBApplication {

  private Customer customer;
  private CertificateHelper certificateHelper;

  private final List<String> certList = Arrays.asList("test_cert1", "test_cert2", "test_cert3");
  private final List<UUID> certIdList = new ArrayList<>();

  private final String TMP_CERTS_PATH = "/tmp/" + getClass().getSimpleName() + "/certs";

  @Before
  public void setUp() {
    customer = ModelFactory.testCustomer();
    certificateHelper = new CertificateHelper(app.injector().instanceOf(RuntimeConfGetter.class));
    Config spyConf = spy(app.config());
    for (String cert : certList) {
      certIdList.add(certificateHelper.createRootCA(spyConf, cert, customer.getUuid()));
    }
  }

  @After
  public void tearDown() throws IOException {
    FileUtils.deleteDirectory(new File(TMP_CERTS_PATH));
  }

  @Test
  public void testDeleteReferencedByNodeAgent() {
    UUID certUuid = certIdList.get(0);
    File certFile = new File(CertificateInfo.get(certUuid).getCertificate());
    assertTrue(certFile.exists());
    NodeAgent nodeAgent = new NodeAgent();
    nodeAgent.setIp("10.20.30.40");
    nodeAgent.setName("node-1");
    nodeAgent.setPort(9070);
    nodeAgent.setCustomerUuid(customer.getUuid());
    nodeAgent.setOsType(NodeAgent.OSType.LINUX);
    nodeAgent.setArchType(NodeAgent.ArchType.AMD64);
    nodeAgent.setState(NodeAgent.State.READY);
    nodeAgent.setVersion("2024.2.4.0");
    nodeAgent.setHome("/home/yugabyte/node-agent");
    nodeAgent.setConfig(new NodeAgent.Config());
    nodeAgent.setCertificateUuid(certUuid);
    nodeAgent.save();

    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () -> CertificateInfo.delete(certUuid, customer.getUuid()));
    assertEquals(BAD_REQUEST, e.getHttpStatus());
    assertTrue(e.getMessage(), e.getMessage().contains("referenced by node_agent"));
    assertNotNull(CertificateInfo.get(certUuid));
    assertTrue(certFile.exists());
  }

  @Test
  public void testDeleteUnreferenced() {
    UUID certUuid = certIdList.get(0);
    File certFile = new File(CertificateInfo.get(certUuid).getCertificate());
    CertificateInfo.delete(certUuid, customer.getUuid());
    assertNull(CertificateInfo.get(certUuid));
    assertFalse(certFile.exists());
  }

  @Test
  public void testDeleteTemporaryKeepsOriginalCA() throws Exception {
    CertificateInfo oldCA = CertificateInfo.get(certIdList.get(0));
    File caDir = new File(oldCA.getCertificate()).getParentFile();
    Set<String> caFiles = Set.of(caDir.list());
    File multiCert = new File(caDir, "test.ca.multi.root.crt");
    File multiKey = new File(caDir, "test.ca.multi.root.key.pem");

    // The temporary cert uses the original CA's key at first, and gets its own on Kubernetes.
    for (boolean ownKey : new boolean[] {false, true}) {
      FileUtils.write(multiCert, "certs", StandardCharsets.UTF_8);
      FileData.upsertFileInDB(multiCert.getAbsolutePath());
      CertificateInfo temporaryCA =
          CertificateInfo.createCopy(oldCA, "temporary", multiCert.getAbsolutePath());
      if (ownKey) {
        FileUtils.write(multiKey, "key", StandardCharsets.UTF_8);
        temporaryCA.setPrivateKey(multiKey.getAbsolutePath());
        temporaryCA.update();
      }

      CertificateInfo.delete(temporaryCA.getUuid(), customer.getUuid());

      assertNull(CertificateInfo.get(temporaryCA.getUuid()));
      assertTrue(caDir.exists());
      assertEquals(caFiles, Set.of(caDir.list()));
      assertNull(FileData.getFromFile(FileData.getRelativePath(multiCert.getAbsolutePath())));
      assertNotNull(FileData.getFromFile(FileData.getRelativePath(oldCA.getCertificate())));
    }
  }

  // A Kubernetes rotation copies the old CA before MultiCert gives the copy a file of its own. If
  // it stops in between, the copy still points at the CA's own file.
  @Test
  public void testDeleteLeftoverCopyKeepsCAInUse() throws Exception {
    CertificateInfo rootCA = CertificateInfo.get(certIdList.get(0));
    Universe universe = createUniverse(customer.getId(), rootCA.getUuid());
    UUID copy = CertificateHelper.getTemporaryRootCAUUID(universe);
    assertNotEquals(rootCA.getUuid(), copy);
    assertEquals(rootCA.getCertificate(), CertificateInfo.get(copy).getCertificate());

    CertificateInfo.delete(copy, customer.getUuid());

    assertNull(CertificateInfo.get(copy));
    for (String path : List.of(rootCA.getCertificate(), rootCA.getPrivateKey())) {
      assertTrue(path, new File(path).exists());
      assertNotNull(path, FileData.getFromFile(FileData.getRelativePath(path)));
    }
  }

  // Before a retry reused the temporary cert, each one made another copy with the same file.
  @Test
  public void testDeleteTemporaryKeepsFileOfAnotherTemporary() throws Exception {
    CertificateInfo oldCA = CertificateInfo.get(certIdList.get(0));
    File multiCert =
        new File(new File(oldCA.getCertificate()).getParentFile(), "test.ca.multi.root.crt");
    FileUtils.write(multiCert, "certs", StandardCharsets.UTF_8);
    CertificateInfo inUse =
        CertificateInfo.createCopy(oldCA, "temporary-1", multiCert.getAbsolutePath());
    CertificateInfo leftover =
        CertificateInfo.createCopy(inUse, "temporary-2", multiCert.getAbsolutePath());

    CertificateInfo.delete(leftover.getUuid(), customer.getUuid());
    assertTrue(multiCert.exists());

    CertificateInfo.delete(inUse.getUuid(), customer.getUuid());
    assertFalse(multiCert.exists());
    assertTrue(new File(oldCA.getCertificate()).exists());
  }

  @Test
  public void testGetAllWithNoUniverses() {
    List<CertificateInfo> certificateInfoList = CertificateInfo.getAll(customer.getUuid());
    assertEquals(3, certificateInfoList.size());
    for (CertificateInfo cert : certificateInfoList) {
      assertFalse(cert.getInUse());
      assertEquals(0, cert.getUniverseDetails().size());
      assertNotNull(cert.getStartDateIso());
    }
  }

  @Test
  public void testGetAllWithMultipleUniverses() {
    Universe universe1 =
        createUniverse(
            "Test Universe 1",
            UUID.randomUUID(),
            customer.getId(),
            Common.CloudType.aws,
            null,
            certIdList.get(0));
    createUniverse(
        "Test Universe 2",
        UUID.randomUUID(),
        customer.getId(),
        Common.CloudType.aws,
        null,
        certIdList.get(1));
    createUniverse(
        "Test Universe 3",
        UUID.randomUUID(),
        customer.getId(),
        Common.CloudType.aws,
        null,
        certIdList.get(1));

    List<CertificateInfo> certificateInfoList = CertificateInfo.getAll(customer.getUuid());
    assertEquals(3, certificateInfoList.size());
    for (CertificateInfo cert : certificateInfoList) {
      if (cert.getUuid().equals(certIdList.get(0))) {
        assertTrue(cert.getInUse());
        assertEquals(universe1.getUniverseUUID(), cert.getUniverseDetails().get(0).getUuid());
      } else if (cert.getUuid().equals(certIdList.get(1))) {
        assertTrue(cert.getInUse());
        assertEquals(2, cert.getUniverseDetails().size());
        assertNotEquals(universe1.getUniverseUUID(), cert.getUniverseDetails().get(0).getUuid());
        assertNotEquals(universe1.getUniverseUUID(), cert.getUniverseDetails().get(1).getUuid());
      } else {
        assertFalse(cert.getInUse());
        assertEquals(0, cert.getUniverseDetails().size());
      }
    }
  }

  @Test
  public void testGetAllDuringRootCARotation() {
    UUID temporaryCA = UUID.randomUUID();
    Universe universe =
        createUniverse(
            "Test Universe 1",
            UUID.randomUUID(),
            customer.getId(),
            Common.CloudType.aws,
            null,
            certIdList.get(0));
    UniverseDefinitionTaskParams before = universe.getUniverseDetails();
    UniverseDefinitionTaskParams target =
        Json.fromJson(Json.toJson(before), UniverseDefinitionTaskParams.class);
    target.rootCA = certIdList.get(1);
    JsonNode delta =
        DeltaEvaluator.buildDeltaJsonTree(
            Json.toJson(before), Json.toJson(target), new NodeDetailsArrayComparator());
    Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> {
          UniverseDefinitionTaskParams details = u.getUniverseDetails();
          details.rootCA = temporaryCA;
          u.setUniverseDetails(details);
          u.setStateTransitionDetails(new StateTransitionDetails(true, delta));
        });

    for (CertificateInfo cert : CertificateInfo.getAll(customer.getUuid())) {
      boolean inUse = !cert.getUuid().equals(certIdList.get(2));
      assertEquals(inUse, cert.getInUse());
      assertEquals(
          inUse ? List.of(universe.getUniverseUUID()) : List.of(),
          cert.getUniverseDetails().stream().map(UniverseDetailSubset::getUuid).toList());
    }
  }

  // A rotation that failed on a YBA older than the checkpoint leaves the universe without one.
  @Test
  public void testDeleteOldCAOfRotationWithoutCheckpoint() throws Exception {
    CertificateInfo oldCA = CertificateInfo.get(certIdList.get(0));
    Universe universe = createUniverse(customer.getId(), oldCA.getUuid());
    File multiCert =
        new File(
            new File(oldCA.getCertificate()).getParentFile(),
            oldCA.getUuid() + "." + universe.getUniverseUUID() + ".ca.multi.root.crt");
    FileUtils.write(multiCert, "certs", StandardCharsets.UTF_8);
    CertificateInfo temporaryCA =
        CertificateInfo.createCopy(oldCA, "temporary", multiCert.getAbsolutePath());
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              details.rootCA = temporaryCA.getUuid();
              u.setUniverseDetails(details);
            });
    assertNull(universe.getStateTransitionDetails());

    assertThrows(
        PlatformServiceException.class,
        () -> CertificateInfo.delete(oldCA.getUuid(), customer.getUuid()));
    assertTrue(multiCert.exists());
    for (CertificateInfo cert : CertificateInfo.getAll(customer.getUuid())) {
      assertEquals(cert.getUuid().equals(oldCA.getUuid()), cert.getInUse());
    }
  }

  @Test
  public void testGetAllUniverseDetailsInvocation() {
    createUniverse(
        "Test Universe 1",
        UUID.randomUUID(),
        customer.getId(),
        Common.CloudType.aws,
        null,
        certIdList.get(0));
    createUniverse(
        "Test Universe 2",
        UUID.randomUUID(),
        customer.getId(),
        Common.CloudType.aws,
        null,
        certIdList.get(1));
    createUniverse(
        "Test Universe 3",
        UUID.randomUUID(),
        customer.getId(),
        Common.CloudType.aws,
        null,
        certIdList.get(1));

    List<CertificateInfo> certificateInfoList = CertificateInfo.getAll(customer.getUuid());
    assertEquals(3, certificateInfoList.size());

    for (CertificateInfo cert : certificateInfoList) {
      // If the private fields inUse and universeDetails are not null then
      // universeDetails are already populated and won't lead to individual universe data fetch
      assertNotNull(cert.inUse);
      assertNotNull(cert.universeDetailSubsets);
    }
  }
}
