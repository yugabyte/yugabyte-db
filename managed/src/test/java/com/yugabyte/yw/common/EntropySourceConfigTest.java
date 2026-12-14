// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import java.nio.file.Files;
import java.nio.file.Path;
import java.security.Security;
import java.time.Duration;
import java.util.Optional;
import org.junit.After;
import org.junit.Before;
import org.junit.Rule;
import org.junit.Test;
import org.junit.rules.TemporaryFolder;

public class EntropySourceConfigTest {

  private static final String OLD_KERNEL = "4.18.0-553.el8_10.x86_64";
  private static final String NEW_KERNEL = "5.14.0-570.el9_6.x86_64";

  @Rule public TemporaryFolder tmp = new TemporaryFolder();

  private String savedStrongAlgorithms;

  @Before
  public void saveStrongAlgorithms() {
    savedStrongAlgorithms = Security.getProperty(EntropySourceConfig.STRONG_ALGORITHMS);
  }

  @After
  public void restoreStrongAlgorithms() {
    Security.setProperty(EntropySourceConfig.STRONG_ALGORITHMS, savedStrongAlgorithms);
  }

  @Test
  public void testDevRandomMayBlock() {
    assertTrue(EntropySourceConfig.devRandomMayBlock("Linux", OLD_KERNEL));
    assertTrue(EntropySourceConfig.devRandomMayBlock("Linux", "5.4.0-216-generic"));
    assertTrue(EntropySourceConfig.devRandomMayBlock("Linux", "3.10.0-1160.el7.x86_64"));
    assertFalse(EntropySourceConfig.devRandomMayBlock("Linux", "5.6.0"));
    assertFalse(EntropySourceConfig.devRandomMayBlock("Linux", NEW_KERNEL));
    assertFalse(EntropySourceConfig.devRandomMayBlock("Linux", "6.8.0-1021-aws"));
    assertFalse(EntropySourceConfig.devRandomMayBlock("Linux", "unknown"));
    assertFalse(EntropySourceConfig.devRandomMayBlock("Mac OS X", "4.0"));
  }

  @Test
  public void testNonFipsUsesNonBlockingSource() {
    EntropySourceConfig.configure(false);
    assertEquals(
        EntropySourceConfig.NON_BLOCKING_STRONG_ALGORITHMS,
        Security.getProperty(EntropySourceConfig.STRONG_ALGORITHMS));
  }

  @Test
  public void testCheckFipsEntropySource() throws Exception {
    Path full = tmp.newFile("random").toPath();
    Files.write(full, new byte[EntropySourceConfig.DEV_RANDOM_PROBE_BYTES]);
    Path missing = tmp.getRoot().toPath().resolve("missing");

    // Kernels from 5.6 are not probed.
    assertEquals(
        Optional.empty(), EntropySourceConfig.checkFipsEntropySource("Linux", NEW_KERNEL, missing));
    // An entropy daemon keeps /dev/random returning data on older kernels.
    assertEquals(
        Optional.empty(), EntropySourceConfig.checkFipsEntropySource("Linux", OLD_KERNEL, full));

    Optional<String> problem =
        EntropySourceConfig.checkFipsEntropySource("Linux", OLD_KERNEL, missing);
    assertTrue(problem.isPresent());
    assertTrue(problem.get(), problem.get().contains("rngd"));
  }

  @Test
  public void testFipsKeepsJdkSource() {
    EntropySourceConfig.configure(true);
    assertEquals(
        savedStrongAlgorithms, Security.getProperty(EntropySourceConfig.STRONG_ALGORITHMS));
  }

  @Test
  public void testDevRandomKeepsUp() throws Exception {
    Path full = tmp.newFile("full").toPath();
    Files.write(full, new byte[64]);
    assertTrue(EntropySourceConfig.devRandomKeepsUp(full, 64, Duration.ofSeconds(5)));
    assertFalse(EntropySourceConfig.devRandomKeepsUp(full, 65, Duration.ofSeconds(5)));

    // Opening a FIFO with no writer blocks, as /dev/random does with an empty pool.
    Path fifo = tmp.getRoot().toPath().resolve("fifo");
    assertEquals(0, new ProcessBuilder("mkfifo", fifo.toString()).start().waitFor());
    assertFalse(EntropySourceConfig.devRandomKeepsUp(fifo, 64, Duration.ofMillis(200)));
  }
}
