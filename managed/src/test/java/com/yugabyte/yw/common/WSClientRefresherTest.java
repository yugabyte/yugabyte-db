// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertTrue;

import com.yugabyte.yw.common.certmgmt.castore.CustomCAStoreManager;
import com.yugabyte.yw.common.certmgmt.castore.YBATrustStoreManager;
import com.yugabyte.yw.models.Customer;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.security.KeyStore;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import org.junit.Before;
import org.junit.Test;

public class WSClientRefresherTest extends FakeDBApplication {

  private static final String WS_CLIENT = "yb.ws";
  private static final char[] TRUSTSTORE_PASSWORD = "global-truststore-password".toCharArray();

  private final Path storageDir = createStorageDir();
  private Customer customer;
  private WSClientRefresher wsClientRefresher;
  private CustomCAStoreManager customCAStoreManager;

  private static Path createStorageDir() {
    try {
      return Files.createTempDirectory("ws-client-refresher-test-");
    } catch (IOException e) {
      throw new RuntimeException(e);
    }
  }

  private Path trustStoreHome() {
    return storageDir.resolve("certs/trust-store");
  }

  // Starts as a YBA upgraded from 2024.2 with an empty legacy trust store, the state deleting the
  // last custom CA left there.
  @Override
  protected play.Application provideApplication() {
    try {
      Files.createDirectories(trustStoreHome());
      KeyStore legacyStore = KeyStore.getInstance("PKCS12");
      legacyStore.load(null, TRUSTSTORE_PASSWORD);
      try (FileOutputStream out =
          new FileOutputStream(
              trustStoreHome()
                  .resolve(YBATrustStoreManager.PKCS12_TRUSTSTORE_FILE_NAME)
                  .toFile())) {
        legacyStore.store(out, TRUSTSTORE_PASSWORD);
      }
    } catch (Exception e) {
      throw new RuntimeException(e);
    }
    Map<String, Object> additionalConfiguration = new HashMap<>();
    additionalConfiguration.put("yb.storage.path", storageDir.toString());
    return provideApplication(additionalConfiguration);
  }

  @Before
  public void setUp() {
    customer = ModelFactory.testCustomer();
    wsClientRefresher = app.injector().instanceOf(WSClientRefresher.class);
    customCAStoreManager = app.injector().instanceOf(CustomCAStoreManager.class);
  }

  private int trustStoreSize() throws Exception {
    KeyStore trustStore = KeyStore.getInstance("BCFKS");
    try (FileInputStream in =
        new FileInputStream(
            trustStoreHome().resolve(YBATrustStoreManager.BCFKS_TRUSTSTORE_FILE_NAME).toFile())) {
      trustStore.load(in, TRUSTSTORE_PASSWORD);
    }
    return trustStore.size();
  }

  @Test
  public void testClientWithEmptyMigratedTrustStore() throws Exception {
    assertNotNull(wsClientRefresher.getClient(WS_CLIENT));
    assertEquals(0, trustStoreSize());
    assertEquals(List.of(), customCAStoreManager.getYBAJavaKeyStoreConfig());
  }

  @Test
  public void testClientAfterDeletingTheLastCA() throws Exception {
    String storagePath = storageDir.toString();
    UUID certId =
        customCAStoreManager.addCACert(
            customer.getUuid(),
            "root",
            TestUtils.readResource("certs/fips/root-sha256.crt"),
            storagePath);
    assertEquals(1, customCAStoreManager.getYBAJavaKeyStoreConfig().size());
    wsClientRefresher.refreshWsClient(WS_CLIENT);
    assertNotNull(wsClientRefresher.getClient(WS_CLIENT));

    assertTrue(customCAStoreManager.deleteCA(customer.getUuid(), certId, storagePath));
    wsClientRefresher.refreshWsClient(WS_CLIENT);
    assertNotNull(wsClientRefresher.getClient(WS_CLIENT));
    assertEquals(0, trustStoreSize());
    assertEquals(List.of(), customCAStoreManager.getYBAJavaKeyStoreConfig());
  }
}
