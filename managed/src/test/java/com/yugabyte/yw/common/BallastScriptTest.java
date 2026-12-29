// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;
import static org.junit.Assume.assumeTrue;

import java.io.File;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.attribute.PosixFilePermissions;
import java.util.ArrayList;
import java.util.List;
import org.apache.commons.lang3.SystemUtils;
import org.junit.Before;
import org.junit.Rule;
import org.junit.Test;
import org.junit.rules.TemporaryFolder;

/** Runs the real script, which needs GNU coreutils and fallocate, so only on Linux. */
public class BallastScriptTest {

  private static final String FILE_NAME = "EMERGENCY_BALLAST.delete-only-per-runbook";
  private static final long MIB = 1024 * 1024;

  @Rule public TemporaryFolder tmp = new TemporaryFolder();

  private Path disk0;
  private Path disk1;
  private Path stubs;

  private static class Result {
    int code;
    String output;
  }

  @Before
  public void setUp() throws IOException {
    assumeTrue(SystemUtils.IS_OS_LINUX);
    disk0 = tmp.newFolder("d0").toPath();
    disk1 = tmp.newFolder("d1").toPath();
    stubs = tmp.newFolder("stubs").toPath();
  }

  private Result run(String... args) throws Exception {
    List<String> command = new ArrayList<>(List.of("/bin/bash", "devops/bin/ballast.sh"));
    command.addAll(List.of(args));
    ProcessBuilder pb = new ProcessBuilder(command).redirectErrorStream(true);
    pb.environment().put("PATH", stubs + File.pathSeparator + System.getenv("PATH"));
    Process process = pb.start();
    Result result = new Result();
    result.output =
        new String(process.getInputStream().readAllBytes(), StandardCharsets.UTF_8).trim();
    result.code = process.waitFor();
    return result;
  }

  private void stubFallocate(String body) throws IOException {
    stub("fallocate", body);
  }

  /** Allocates the given size for real and then fails, like a disk that fills up midway. */
  private void stubFallocateFailingAfter(long bytes) throws IOException {
    stubFallocate("PATH=${PATH#*:} fallocate -l " + bytes + " \"$3\"; echo no space >&2; exit 1");
  }

  private void stub(String command, String body) throws IOException {
    Path stub = stubs.resolve(command);
    Files.writeString(stub, "#!/bin/bash\n" + body + "\n");
    assertTrue(stub.toFile().setExecutable(true));
  }

  private static Path ballast(Path disk) {
    return disk.resolve(FILE_NAME);
  }

  private static long allocated(Path file) throws IOException {
    Process process = new ProcessBuilder("stat", "-c", "%b", file.toString()).start();
    String blocks = new String(process.getInputStream().readAllBytes(), StandardCharsets.UTF_8);
    return Long.parseLong(blocks.trim()) * 512;
  }

  private static void createSparse(Path file, long size) throws IOException {
    try (RandomAccessFile raf = new RandomAccessFile(file.toFile(), "rw")) {
      raf.setLength(size);
    }
  }

  private static void assertBallast(Path disk, long size) throws IOException {
    Path file = ballast(disk);
    assertEquals(size, Files.size(file));
    assertTrue(allocated(file) >= size);
    assertEquals("rw-------", PosixFilePermissions.toString(Files.getPosixFilePermissions(file)));
  }

  @Test
  public void testDisksPrintsTotalAndAvailable() throws Exception {
    Result result = run("disks", disk0.toString(), disk1.toString());

    assertEquals(result.output, 0, result.code);
    String[] lines = result.output.split("\n");
    assertEquals(2, lines.length);
    assertTrue(lines[0], lines[0].matches("DISK " + disk0 + " [1-9]\\d* \\d+"));
    assertTrue(lines[1], lines[1].matches("DISK " + disk1 + " [1-9]\\d* \\d+"));
  }

  @Test
  public void testCreateGrowAndShrink() throws Exception {
    Result result = run("ensure", disk0 + "=" + 4 * MIB);
    assertEquals(result.output, 0, result.code);
    assertEquals("OK " + disk0 + " created " + 4 * MIB, result.output);
    assertBallast(disk0, 4 * MIB);

    result = run("ensure", disk0 + "=" + 6 * MIB);
    assertEquals("OK " + disk0 + " grown " + 6 * MIB, result.output);
    assertBallast(disk0, 6 * MIB);

    result = run("ensure", disk0 + "=" + 2 * MIB);
    assertEquals("OK " + disk0 + " shrunk " + 2 * MIB, result.output);
    assertBallast(disk0, 2 * MIB);
  }

  @Test
  public void testSparseFileFailsVerification() throws Exception {
    // Succeeds but reserves nothing, as on a filesystem that doesn't really preallocate.
    stubFallocate("truncate -s \"$2\" \"$3\"");

    Result result = run("ensure", disk0 + "=" + 4 * MIB);

    assertEquals(1, result.code);
    assertTrue(result.output, result.output.contains("reserves 0 of " + 4 * MIB + " bytes"));
  }

  @Test
  public void testExistingSparseFileIsFilled() throws Exception {
    createSparse(ballast(disk0), 4 * MIB);
    assertEquals(0, allocated(ballast(disk0)));

    Result result = run("ensure", disk0 + "=" + 4 * MIB);

    assertEquals(result.output, 0, result.code);
    assertBallast(disk0, 4 * MIB);
  }

  @Test
  public void testRerunAllocatesOnlyTheMissingDisk() throws Exception {
    String realFallocate = "PATH=${PATH#*:} exec fallocate \"$@\"";
    stubFallocate(
        "[[ $3 == " + disk1 + "/* ]] && { echo no space >&2; exit 1; }\n" + realFallocate);
    String[] args = {"ensure", disk0 + "=" + 4 * MIB, disk1 + "=" + 4 * MIB};

    Result result = run(args);
    assertEquals(1, result.code);
    assertTrue(result.output, result.output.contains("OK " + disk0 + " created"));
    assertTrue(result.output, result.output.contains("FAILED " + disk1 + ": "));
    assertBallast(disk0, 4 * MIB);
    assertFalse(Files.exists(ballast(disk1)));

    // Any attempt to allocate on the finished disk now fails the run.
    stubFallocate("[[ $3 == " + disk0 + "/* ]] && exit 1\n" + realFallocate);
    result = run(args);
    assertEquals(result.output, 0, result.code);
    assertTrue(result.output, result.output.contains("OK " + disk0 + " unchanged"));
    assertTrue(result.output, result.output.contains("OK " + disk1 + " created"));
    assertBallast(disk1, 4 * MIB);
  }

  @Test
  public void testFailedAllocationGivesTheSpaceBack() throws Exception {
    assertEquals(0, run("ensure", disk0 + "=" + 2 * MIB).code);
    long before = allocated(ballast(disk0));
    stubFallocateFailingAfter(3 * MIB);

    assertEquals(1, run("ensure", disk0 + "=" + 4 * MIB, disk1 + "=" + 4 * MIB).code);

    assertBallast(disk0, 2 * MIB);
    assertEquals(before, allocated(ballast(disk0)));
    assertFalse(Files.exists(ballast(disk1)));
  }

  @Test
  public void testFailedFillOfSparseFileGivesTheSpaceBack() throws Exception {
    createSparse(ballast(disk0), 4 * MIB);
    // Shrunk to the target first, which leaves a sparse file of the right size.
    createSparse(ballast(disk1), 6 * MIB);
    stubFallocateFailingAfter(3 * MIB);

    assertEquals(1, run("ensure", disk0 + "=" + 4 * MIB, disk1 + "=" + 4 * MIB).code);

    assertFalse(Files.exists(ballast(disk0)));
    assertFalse(Files.exists(ballast(disk1)));
  }

  @Test
  public void testFailedUndoIsReported() throws Exception {
    stubFallocateFailingAfter(3 * MIB);
    stub("rm", "echo read-only >&2; exit 1");

    Result result = run("ensure", disk0 + "=" + 4 * MIB);

    assertEquals(1, result.code);
    assertTrue(result.output, result.output.contains("no space"));
    assertTrue(result.output, result.output.contains("cannot undo: read-only"));
  }

  @Test
  public void testShrinkOfSparseFileIsReportedAsShrunk() throws Exception {
    createSparse(ballast(disk0), 6 * MIB);

    Result result = run("ensure", disk0 + "=" + 4 * MIB);

    assertEquals("OK " + disk0 + " shrunk " + 4 * MIB, result.output);
    assertBallast(disk0, 4 * MIB);
  }

  @Test
  public void testNotEnoughSpaceLeavesTheDiskAlone() throws Exception {
    Result result = run("ensure", disk0 + "=" + Long.MAX_VALUE / 2);

    assertEquals(1, result.code);
    assertTrue(result.output, result.output.contains("are available"));
    assertFalse(Files.exists(ballast(disk0)));
  }

  @Test
  public void testLinksAreRefused() throws Exception {
    Path other = tmp.newFile("other").toPath();
    Files.createSymbolicLink(ballast(disk0), other);
    Files.createLink(ballast(disk1), other);

    Result result = run("ensure", disk0 + "=" + 4 * MIB, disk1 + "=" + 4 * MIB);

    assertEquals(1, result.code);
    assertTrue(result.output, result.output.contains("FAILED " + disk0));
    assertTrue(result.output, result.output.contains("FAILED " + disk1));
    assertEquals(0, Files.size(other));
  }
}
