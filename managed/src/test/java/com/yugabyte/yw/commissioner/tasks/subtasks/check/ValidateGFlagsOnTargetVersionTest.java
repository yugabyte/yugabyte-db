// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks.check;

import static org.hamcrest.MatcherAssert.assertThat;
import static org.hamcrest.Matchers.containsString;
import static org.hamcrest.Matchers.hasItem;
import static org.hamcrest.Matchers.not;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyBoolean;
import static org.mockito.ArgumentMatchers.anyList;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.ArgumentMatchers.argThat;
import static org.mockito.Mockito.atLeastOnce;
import static org.mockito.Mockito.doThrow;
import static org.mockito.Mockito.lenient;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;

import com.google.common.collect.ImmutableMap;
import com.yugabyte.yw.commissioner.AbstractTaskBase;
import com.yugabyte.yw.commissioner.tasks.CommissionerBaseTest;
import com.yugabyte.yw.commissioner.tasks.subtasks.ValidateGFlags;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.NodeUniverseContext;
import com.yugabyte.yw.common.ReleaseContainer;
import com.yugabyte.yw.common.ReleaseManager;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.gflags.SpecificGFlags;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.Universe;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.stream.Collectors;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.junit.MockitoJUnitRunner;

@RunWith(MockitoJUnitRunner.class)
public class ValidateGFlagsOnTargetVersionTest extends CommissionerBaseTest {

  private static final String VERSION = "2026.2.0.0-b1";
  private static final String PACKAGE = "yugabyte-" + VERSION + "-linux-x86_64";
  private static final String VM_INSTALL_DIR = "/home/yugabyte/yb-software/" + PACKAGE;
  private static final String REJECTION =
      "F0101 00:00:00.000000 12345 flags.cc:700] Flag 'flag_a' conflicts with flag 'flag_b'\n";

  private final List<List<String>> commands = new ArrayList<>();
  private final Set<String> commandNodes = new HashSet<>();
  private ShellResponse probeResponse = output("not-usable");
  private ShellResponse dfResponse = df(50_000_000);
  private ShellResponse masterResponse = output("version " + VERSION);
  private ShellResponse tserverResponse = output("version " + VERSION);

  @Before
  public void setUp() {
    ReleaseManager.ReleaseMetadata metadata =
        ReleaseManager.ReleaseMetadata.create(VERSION)
            .withFilePath("/releases/" + PACKAGE + ".tar.gz");
    lenient()
        .when(mockReleaseManager.getReleaseByVersion(anyString()))
        .thenReturn(
            new ReleaseContainer(metadata, mockCloudUtilFactory, mockConfig, mockReleasesUtils));
    lenient().when(mockNodeUniverseManager.getYbHomeDir(any(), any())).thenReturn("/home/yugabyte");
    lenient()
        .when(mockNodeUniverseManager.runCommand(any(NodeUniverseContext.class), anyList()))
        .thenAnswer(i -> respond(i.getArgument(0), i.getArgument(1)));
    lenient()
        .when(
            mockNodeUniverseManager.runCommand(
                any(NodeUniverseContext.class), anyList(), anyBoolean()))
        .thenAnswer(i -> respond(i.getArgument(0), i.getArgument(1)));
    lenient()
        .when(
            mockKubernetesManager.executeCommandInPodContainer(
                any(), any(), any(), any(), anyList()))
        .thenAnswer(
            i -> {
              List<String> command = i.getArgument(4);
              return command.contains("uname") ? "x86_64\n" : "";
            });
  }

  private static ShellResponse output(String message) {
    return ShellResponse.create(0, ShellResponse.RUN_COMMAND_OUTPUT_PREFIX + "\n" + message);
  }

  private static ShellResponse df(long freeKb) {
    return output(String.valueOf(freeKb));
  }

  private ShellResponse respond(NodeUniverseContext context, List<String> command) {
    commands.add(command);
    commandNodes.add(context.getNode().nodeName);
    if (command.get(0).equals("bash")) {
      return probeResponse;
    }
    if (command.get(0).equals("/bin/bash") && command.get(2).startsWith("df ")) {
      return dfResponse;
    }
    if (command.get(0).endsWith("/yb-master")) {
      return masterResponse;
    }
    if (command.get(0).endsWith("/yb-tserver")) {
      return tserverResponse;
    }
    return output("");
  }

  private Universe createVmUniverse(Map<String, String> tserverGFlags) {
    UserIntent userIntent = ApiUtils.getDefaultUserIntent(defaultProvider);
    userIntent.specificGFlags = SpecificGFlags.construct(ImmutableMap.of(), tserverGFlags);
    Universe universe = ModelFactory.createUniverse(defaultCustomer.getId());
    return Universe.saveDetails(
        universe.getUniverseUUID(), ApiUtils.mockUniverseUpdater(userIntent, true));
  }

  private Universe createK8sUniverse() {
    kubernetesProvider.setConfigMap(ImmutableMap.of("KUBECONFIG", "test"));
    kubernetesProvider.save();
    Region region = Region.create(kubernetesProvider, "region-1", "Region 1", "default-image");
    AvailabilityZone.createOrThrow(region, "az-1", "AZ 1", "subnet-1");
    InstanceType instanceType =
        InstanceType.upsert(
            kubernetesProvider.getUuid(),
            "c3.xlarge",
            10,
            5.5,
            new InstanceType.InstanceTypeDetails());
    UserIntent userIntent = ApiUtils.getTestUserIntent(region, kubernetesProvider, instanceType, 3);
    Universe universe = ModelFactory.createUniverse(defaultCustomer.getId());
    Universe.saveDetails(
        universe.getUniverseUUID(),
        ApiUtils.mockUniverseUpdaterForK8sEdit(userIntent, "demo-universe", true, false));
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    universe.updateConfig(
        ImmutableMap.of(Universe.HELM2_LEGACY, Universe.HelmLegacy.V3.toString()));
    universe.save();
    return universe;
  }

  private void runCheck(Universe universe) {
    ValidateGFlags.Params params = new ValidateGFlags.Params();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.ybSoftwareVersion = VERSION;
    params.useCLIBinary = true;
    ValidateGFlagsOnTargetVersion task =
        AbstractTaskBase.createTask(ValidateGFlagsOnTargetVersion.class);
    task.initialize(params);
    task.run();
  }

  private List<List<String>> commandsOf(String executable) {
    return commands.stream().filter(c -> c.get(0).equals(executable)).collect(Collectors.toList());
  }

  // The node agent keeps the downloaded package under releases/<version>.
  private void assertPackageDeleted() {
    List<List<String>> finds = commandsOf("find");
    assertEquals(1, finds.size());
    assertThat(finds.get(0), hasItem("/home/yugabyte/releases"));
    assertThat(finds.get(0), hasItem(PACKAGE + ".tar.gz"));
    assertThat(finds.get(0), hasItem("-delete"));
  }

  @Test
  public void testRejectionFailsWithDbMessage() {
    tserverResponse = ShellResponse.create(134, REJECTION);
    Universe universe = createVmUniverse(ImmutableMap.of("flag_a", "1"));

    RuntimeException e = assertThrows(RuntimeException.class, () -> runCheck(universe));

    assertThat(e.getMessage(), containsString("DB version " + VERSION + " does not accept"));
    assertThat(e.getMessage(), containsString("Flag 'flag_a' conflicts with flag 'flag_b'"));
    // Removed before the download, and again after the check failed.
    assertEquals(2, commandsOf("rm").size());
    assertThat(commandsOf("rm").get(1), hasItem(VM_INSTALL_DIR));
    assertPackageDeleted();
  }

  @Test
  public void testAllFlagsRunOnOneNodeWithTargetBinaries() {
    Universe universe = createVmUniverse(ImmutableMap.of("flag_a", "1"));

    runCheck(universe);

    verify(mockNodeAgentClient, times(1)).runDownloadSoftware(any(), any(), any());
    assertEquals("Nodes used", 1, commandNodes.size());
    assertPackageDeleted();
    assertTrue(!commandsOf(VM_INSTALL_DIR + "/bin/yb-master").isEmpty());
    List<List<String>> tserverCommands = commandsOf(VM_INSTALL_DIR + "/bin/yb-tserver");
    assertTrue(!tserverCommands.isEmpty());
    for (List<String> command : tserverCommands) {
      assertThat(command, hasItem("--version"));
      assertThat(command, hasItem("--flag_a=1"));
    }
  }

  @Test
  public void testUndefokFlagsAreChecked() {
    Universe universe =
        createVmUniverse(ImmutableMap.of("new_preview_flag", "1", "undefok", "new_preview_flag"));

    runCheck(universe);

    for (List<String> command : commandsOf(VM_INSTALL_DIR + "/bin/yb-tserver")) {
      assertThat(command, hasItem("--new_preview_flag=1"));
      assertThat(command, hasItem("--undefok=new_preview_flag"));
    }
  }

  // On a retried upgrade the node may already run the target version from this directory.
  @Test
  public void testExistingInstallIsUsedAndKept() {
    probeResponse = output("usable");
    tserverResponse = ShellResponse.create(134, REJECTION);
    Universe universe = createVmUniverse(ImmutableMap.of("flag_a", "1"));

    RuntimeException e = assertThrows(RuntimeException.class, () -> runCheck(universe));

    assertThat(e.getMessage(), containsString("does not accept"));
    verify(mockNodeAgentClient, never()).runDownloadSoftware(any(), any(), any());
    assertTrue(commandsOf("rm").isEmpty());
    assertTrue(commandsOf("find").isEmpty());
  }

  @Test
  public void testNothingIsRemovedWhenNodeCannotBeProbed() {
    probeResponse = ShellResponse.create(255, "ssh: connect to host: Connection timed out");
    Universe universe = createVmUniverse(ImmutableMap.of("flag_a", "1"));

    RuntimeException e = assertThrows(RuntimeException.class, () -> runCheck(universe));

    assertThat(e.getMessage(), containsString("Could not look for DB software"));
    verify(mockNodeAgentClient, never()).runDownloadSoftware(any(), any(), any());
    assertTrue(commandsOf("rm").isEmpty());
    assertTrue(commandsOf("find").isEmpty());
  }

  @Test
  public void testBinaryThatCannotRunIsNotReportedAsRejection() {
    tserverResponse = ShellResponse.create(127, "yb-tserver: cannot open shared object file");
    Universe universe = createVmUniverse(ImmutableMap.of("flag_a", "1"));

    RuntimeException e = assertThrows(RuntimeException.class, () -> runCheck(universe));

    assertThat(e.getMessage(), containsString("Could not check the universe's gflags"));
    assertThat(e.getMessage(), containsString("yb.skip_runtime_gflag_validation"));
    assertThat(e.getMessage(), not(containsString("does not accept")));
  }

  @Test
  public void testK8sPodWithoutPackageDoesNotBlock() {
    Universe universe = createK8sUniverse();
    doThrow(new RuntimeException("no space left on device"))
        .when(mockKubernetesManager)
        .copyFileToPod(any(), any(), any(), any(), any(), any());

    runCheck(universe);

    assertTrue(commands.stream().noneMatch(c -> c.contains("--version")));
  }

  @Test
  public void testK8sPodLowOnDiskSpaceGetsNoPackage() {
    dfResponse = df(4_000_000);
    Universe universe = createK8sUniverse();

    runCheck(universe);

    verify(mockKubernetesManager, never()).copyFileToPod(any(), any(), any(), any(), any(), any());
    assertTrue(commands.stream().noneMatch(c -> c.contains("--version")));
    // A leftover package may be what fills the disk, so it goes even then.
    verify(mockKubernetesManager, atLeastOnce())
        .executeCommandInPodContainer(
            any(),
            any(),
            any(),
            any(),
            argThat(c -> c.size() == 3 && c.get(2).startsWith("rm -rf ")));
  }

  // A pod never runs from the package, so one found there is left over from an interrupted check.
  @Test
  public void testK8sLeftoverPackageIsReplacedAndRemoved() {
    probeResponse = output("usable");
    Universe universe = createK8sUniverse();

    runCheck(universe);

    verify(mockKubernetesManager, times(1)).copyFileToPod(any(), any(), any(), any(), any(), any());
    verify(mockKubernetesManager, times(2))
        .executeCommandInPodContainer(
            any(),
            any(),
            any(),
            any(),
            argThat(c -> c.size() == 3 && c.get(2).startsWith("rm -rf ")));
  }

  @Test
  public void testK8sRejectionFails() {
    tserverResponse = ShellResponse.create(134, REJECTION);
    Universe universe = createK8sUniverse();

    RuntimeException e = assertThrows(RuntimeException.class, () -> runCheck(universe));

    assertThat(e.getMessage(), containsString("does not accept"));
    assertThat(e.getMessage(), containsString("Flag 'flag_a' conflicts with flag 'flag_b'"));
    assertTrue(
        commands.stream()
            .anyMatch(c -> c.get(0).endsWith("/yw-data/" + PACKAGE + "/bin/yb-tserver")));
  }
}
