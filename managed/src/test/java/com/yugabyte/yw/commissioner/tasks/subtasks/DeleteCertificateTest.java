package com.yugabyte.yw.commissioner.tasks.subtasks;

import static com.yugabyte.yw.common.TestHelper.createTempFile;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import com.yugabyte.yw.commissioner.AbstractTaskBase;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.certmgmt.CertConfigType;
import com.yugabyte.yw.common.config.RuntimeConfigFactory;
import com.yugabyte.yw.models.CertificateInfo;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Universe;
import java.io.File;
import java.io.IOException;
import java.security.NoSuchAlgorithmException;
import java.util.Date;
import java.util.UUID;
import org.junit.After;
import org.junit.Before;
import org.junit.Rule;
import org.junit.Test;
import org.junit.rules.TemporaryFolder;
import org.junit.runner.RunWith;
import org.mockito.Mock;
import org.mockito.junit.MockitoJUnitRunner;

@RunWith(MockitoJUnitRunner.class)
public class DeleteCertificateTest extends FakeDBApplication {
  private Customer defaultCustomer;
  private CertificateInfo usedCertificateInfo, unusedCertificateInfo;
  private Universe universe;
  private File usedCertFolder, unusedCertFolder;

  @Rule public TemporaryFolder tempFolder = new TemporaryFolder();

  @Mock private BaseTaskDependencies baseTaskDependencies;
  @Mock private RuntimeConfigFactory runtimeConfigFactory;

  private DeleteCertificate.Params params;
  private DeleteCertificate task;

  @Before
  public void setUp() throws IOException, NoSuchAlgorithmException {
    defaultCustomer = ModelFactory.testCustomer();
    usedCertificateInfo = createCertificateInfo("used");
    usedCertFolder = new File(usedCertificateInfo.getCertificate()).getParentFile();
    universe = ModelFactory.createUniverse(defaultCustomer.getId(), usedCertificateInfo.getUuid());

    unusedCertificateInfo = createCertificateInfo("unused");
    unusedCertFolder = new File(unusedCertificateInfo.getCertificate()).getParentFile();

    params = new DeleteCertificate.Params();
    params.customerUUID = defaultCustomer.getUuid();
    task = AbstractTaskBase.createTask(DeleteCertificate.class);
  }

  private CertificateInfo createCertificateInfo(String label)
      throws IOException, NoSuchAlgorithmException {
    UUID certUuid = UUID.randomUUID();
    File certFolder = tempFolder.newFolder(certUuid.toString());
    return CertificateInfo.create(
        certUuid,
        defaultCustomer.getUuid(),
        label,
        new Date(),
        new Date(),
        "",
        createTempFile(certFolder.getPath(), "ca.crt", "test data"),
        CertConfigType.SelfSigned);
  }

  @After
  public void tearDown() {
    universe.delete();
    defaultCustomer.delete();
    usedCertificateInfo.delete();
    unusedCertificateInfo.delete();
  }

  @Test
  public void testDeleteCertificateInUse() {
    params.certUUID = usedCertificateInfo.getUuid();
    task.initialize(params);
    task.run();
    assertTrue(usedCertFolder.exists());
  }

  @Test
  public void testDeleteCertificateNotInUse() {
    params.certUUID = unusedCertificateInfo.getUuid();
    task.initialize(params);
    task.run();
    assertFalse(unusedCertFolder.exists());
    assertTrue(usedCertFolder.exists());
  }
}
