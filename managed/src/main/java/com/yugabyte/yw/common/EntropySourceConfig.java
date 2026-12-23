// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common;

import java.io.InputStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.security.Security;
import java.time.Duration;
import java.util.Optional;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.TimeUnit;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import lombok.extern.slf4j.Slf4j;

/**
 * Picks where BouncyCastle FIPS seeds its DRBG from. The JVM runs with
 * -Dorg.bouncycastle.native.cpu_variant=java (build.sbt), so BouncyCastle never reads RDSEED, which
 * fails on hosts where it is exhausted, and seeds from SecureRandom.getInstanceStrong() instead. On
 * Linux that reads /dev/random, which blocks while the entropy pool is low on kernels before 5.6
 * unless something such as rngd keeps the pool filled.
 */
@Slf4j
public class EntropySourceConfig {

  static final String STRONG_ALGORITHMS = "securerandom.strongAlgorithms";
  // Reads /dev/urandom, which never blocks.
  static final String NON_BLOCKING_STRONG_ALGORITHMS = "NativePRNGNonBlocking:SUN";

  // Twice the 4096-bit pool of kernels before 5.6, so it only completes in time if something
  // refills the pool. yba-ctl's fips-kernel preflight check reads the same amount.
  static final int DEV_RANDOM_PROBE_BYTES = 1024;
  static final Duration DEV_RANDOM_PROBE_TIMEOUT = Duration.ofSeconds(5);

  private static final Pattern KERNEL_VERSION = Pattern.compile("^(\\d+)\\.(\\d+)");

  /**
   * Must run before the BouncyCastle FIPS provider is created. Outside FIPS mode seeds come from
   * /dev/urandom. FIPS mode keeps the JDK's /dev/random and refuses to start where it cannot keep
   * up.
   */
  public static void configure(boolean fipsEnabled) {
    if (!fipsEnabled) {
      Security.setProperty(STRONG_ALGORITHMS, NON_BLOCKING_STRONG_ALGORITHMS);
      log.info("Seeding SecureRandom from {}", NON_BLOCKING_STRONG_ALGORITHMS);
      return;
    }
    checkFipsEntropySource()
        .ifPresent(
            problem -> {
              throw new IllegalStateException(problem);
            });
  }

  /**
   * Why /dev/random cannot seed the FIPS module on this host, if it cannot. YBAUpgradePrecheck runs
   * it too, so an upgrade fails before the new version refuses to start.
   */
  public static Optional<String> checkFipsEntropySource() {
    return checkFipsEntropySource(
        System.getProperty("os.name"), System.getProperty("os.version"), Paths.get("/dev/random"));
  }

  static Optional<String> checkFipsEntropySource(String osName, String osVersion, Path devRandom) {
    if (!devRandomMayBlock(osName, osVersion)
        || devRandomKeepsUp(devRandom, DEV_RANDOM_PROBE_BYTES, DEV_RANDOM_PROBE_TIMEOUT)) {
      return Optional.empty();
    }
    return Optional.of(
        "FIPS mode on Linux kernel "
            + osVersion
            + " needs an entropy daemon such as rngd (rng-tools) or haveged, or kernel 5.6 or"
            + " later: "
            + devRandom
            + ", which seeds the FIPS module, did not return "
            + DEV_RANDOM_PROBE_BYTES
            + " bytes within "
            + DEV_RANDOM_PROBE_TIMEOUT.toSeconds()
            + "s");
  }

  /** True for Linux kernels before 5.6, whose /dev/random blocks while the entropy pool is low. */
  static boolean devRandomMayBlock(String osName, String osVersion) {
    if (!"Linux".equals(osName) || osVersion == null) {
      return false;
    }
    Matcher m = KERNEL_VERSION.matcher(osVersion);
    if (!m.find()) {
      log.warn("Cannot parse kernel version {}", osVersion);
      return false;
    }
    int major = Integer.parseInt(m.group(1));
    int minor = Integer.parseInt(m.group(2));
    return major < 5 || (major == 5 && minor < 6);
  }

  /** Whether the device returns the given number of bytes before the timeout. */
  static boolean devRandomKeepsUp(Path device, int bytes, Duration timeout) {
    // A read that never completes stays blocked; a daemon thread doesn't hold up shutdown.
    CompletableFuture<Boolean> read = new CompletableFuture<>();
    Thread reader =
        new Thread(
            () -> {
              try (InputStream in = Files.newInputStream(device)) {
                read.complete(in.readNBytes(bytes).length == bytes);
              } catch (Exception e) {
                read.completeExceptionally(e);
              }
            },
            "dev-random-probe");
    reader.setDaemon(true);
    reader.start();
    try {
      return read.get(timeout.toMillis(), TimeUnit.MILLISECONDS);
    } catch (Exception e) {
      log.warn("{} did not return {} bytes within {}: {}", device, bytes, timeout, e.toString());
      return false;
    }
  }
}
