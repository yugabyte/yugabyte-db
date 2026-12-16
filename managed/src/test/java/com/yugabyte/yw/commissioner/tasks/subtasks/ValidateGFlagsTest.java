// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks;

import static org.hamcrest.MatcherAssert.assertThat;
import static org.hamcrest.Matchers.containsString;
import static org.hamcrest.Matchers.not;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyList;
import static org.mockito.ArgumentMatchers.anyMap;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.lenient;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;
import static play.mvc.Http.Status.BAD_REQUEST;

import com.google.common.net.HostAndPort;
import com.yugabyte.yw.cloud.PublicCloudConstants;
import com.yugabyte.yw.commissioner.AbstractTaskBase;
import com.yugabyte.yw.commissioner.tasks.CommissionerBaseTest;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.NodeUniverseContext;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.gflags.GFlagDetails;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.CloudSpecificInfo;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.junit.MockitoJUnitRunner;
import org.yb.client.YBClientApi;

@RunWith(MockitoJUnitRunner.class)
public class ValidateGFlagsTest extends CommissionerBaseTest {

  private Universe defaultUniverse;
  private YBClientApi mockClient;
  private AvailabilityZone az1;
  private AvailabilityZone az2;

  @Before
  public void setUp() throws Exception {
    defaultCustomer = ModelFactory.testCustomer();
    defaultUniverse = ModelFactory.createUniverse(defaultCustomer.getId());

    Region region = Region.create(defaultProvider, "region-1", "Region 1", "yb-image-1");
    az1 = AvailabilityZone.createOrThrow(region, "az-1", "AZ 1", "subnet-1");
    az2 = AvailabilityZone.createOrThrow(region, "az-2", "AZ 2", "subnet-2");

    UniverseDefinitionTaskParams.UserIntent userIntent =
        defaultUniverse.getUniverseDetails().getPrimaryCluster().userIntent;
    DeviceInfo deviceInfo = new DeviceInfo();
    deviceInfo.numVolumes = 1;
    deviceInfo.volumeSize = 100;
    deviceInfo.mountPoints = "/mnt/d0";
    deviceInfo.storageType = PublicCloudConstants.StorageType.GP2;
    userIntent.deviceInfo = deviceInfo;
    defaultUniverse.save();

    mockClient = mock(YBClientApi.class);
    lenient().when(mockYBClient.getUniverseClient(any())).thenReturn(mockClient);
    lenient()
        .when(
            mockGFlagsValidation.validateGFlagsViaRpc(
                any(YBClientApi.class), any(HostAndPort.class), anyMap(), any(ServerType.class)))
        .thenReturn(new HashMap<>());
  }

  // Testing that for 2 AZs each having 1 master and 1 tserver, validation was called 4 times.
  @Test
  public void testValidationCountForTwoAZs() throws Exception {
    UniverseDefinitionTaskParams details = defaultUniverse.getUniverseDetails();
    details.getPrimaryCluster().userIntent.ybSoftwareVersion = "2025.1.0.0-b168";
    details.nodeDetailsSet.clear();
    details.nodeDetailsSet.add(createNode("node-1", az1, true, true));
    details.nodeDetailsSet.add(createNode("node-2", az2, true, true));
    defaultUniverse.setUniverseDetails(details);
    defaultUniverse.save();

    ValidateGFlags.Params params = new ValidateGFlags.Params();
    params.setUniverseUUID(defaultUniverse.getUniverseUUID());
    params.ybSoftwareVersion = "2025.1.0.0-b168";
    params.useCLIBinary = true;

    ValidateGFlags task = AbstractTaskBase.createTask(ValidateGFlags.class);
    task.initialize(params);
    task.run();

    verify(mockNodeUniverseManager, times(4))
        .runCommand(any(NodeUniverseContext.class), anyList(), eq(false));
    verify(mockGFlagsValidation, never())
        .validateGFlagsViaRpc(
            any(YBClientApi.class), any(HostAndPort.class), anyMap(), any(ServerType.class));
  }

  // Test that nodes with null cloudInfo and null cloudInfo.private_ip are skipped during gflags
  // validation.
  @Test
  public void testValidationSkippedForNodeWithNullCloudInfo() throws Exception {
    UniverseDefinitionTaskParams details = defaultUniverse.getUniverseDetails();
    UniverseDefinitionTaskParams.Cluster primaryCluster = details.getPrimaryCluster();
    primaryCluster.userIntent.ybSoftwareVersion = "2025.1.0.0-b168";
    details.nodeDetailsSet.clear();

    NodeDetails node1 = new NodeDetails();
    node1.nodeName = "node-1";
    node1.azUuid = az1.getUuid();
    node1.placementUuid = primaryCluster.uuid;
    node1.isMaster = true;
    node1.isTserver = true;
    node1.cloudInfo = null;

    NodeDetails node2 = new NodeDetails();
    node2.nodeName = "node-2";
    node2.azUuid = az2.getUuid();
    node2.placementUuid = primaryCluster.uuid;
    node2.isMaster = true;
    node2.isTserver = true;
    node2.cloudInfo = new CloudSpecificInfo();
    node2.cloudInfo.private_ip = null;

    details.nodeDetailsSet.add(node1);
    details.nodeDetailsSet.add(node2);
    defaultUniverse.setUniverseDetails(details);
    defaultUniverse.save();

    ValidateGFlags.Params params = new ValidateGFlags.Params();
    params.setUniverseUUID(defaultUniverse.getUniverseUUID());
    params.ybSoftwareVersion = "2025.1.0.0-b168";
    params.useCLIBinary = true;

    ValidateGFlags task = AbstractTaskBase.createTask(ValidateGFlags.class);
    task.initialize(params);
    task.run();

    verify(mockNodeUniverseManager, never())
        .runCommand(any(NodeUniverseContext.class), anyList(), eq(false));
    verify(mockGFlagsValidation, never())
        .validateGFlagsViaRpc(
            any(YBClientApi.class), any(HostAndPort.class), anyMap(), any(ServerType.class));
  }

  // Sample negative case - exception should be thrown by subtask if invalid gflag was given.
  @Test
  public void testValidationFailsWithInvalidGFlags() throws Exception {
    UniverseDefinitionTaskParams details = defaultUniverse.getUniverseDetails();
    details.getPrimaryCluster().userIntent.ybSoftwareVersion = "2025.1.0.0-b168";
    details.nodeDetailsSet.clear();
    details.nodeDetailsSet.add(createNode("node-1", az1, true, false));
    defaultUniverse.setUniverseDetails(details);
    defaultUniverse.save();

    when(mockNodeUniverseManager.runCommand(any(NodeUniverseContext.class), anyList(), eq(false)))
        .thenReturn(ShellResponse.create(1, "ERROR invalid gflag"));

    ValidateGFlags.Params params = new ValidateGFlags.Params();
    params.setUniverseUUID(defaultUniverse.getUniverseUUID());
    params.ybSoftwareVersion = "2025.1.0.0-b168";
    params.useCLIBinary = true;

    ValidateGFlags task = AbstractTaskBase.createTask(ValidateGFlags.class);
    task.initialize(params);

    PlatformServiceException exception =
        assertThrows(PlatformServiceException.class, () -> task.run());
    assertEquals(BAD_REQUEST, exception.getHttpStatus());
    assertThat(exception.getMessage(), containsString("ERROR invalid gflag"));
  }

  // The DB's own flag checks abort with a glog FATAL line instead of gflags' "ERROR" line. That is
  // still a rejected flag, and the user must see the reason.
  @Test
  public void testValidationFailsWithDbFatalFlagCheck() throws Exception {
    setUpSingleNodeUniverse();
    when(mockNodeUniverseManager.runCommand(any(NodeUniverseContext.class), anyList(), eq(false)))
        .thenReturn(ShellResponse.create(134, PREVIEW_FLAG_ABORT_OUTPUT));

    PlatformServiceException exception =
        assertThrows(PlatformServiceException.class, () -> createCliTask().run());

    assertEquals(BAD_REQUEST, exception.getHttpStatus());
    assertThat(exception.getMessage(), containsString("GFlags validation failed"));
    assertThat(exception.getMessage(), containsString("Invalid gflags detected on node 'node-1'"));
    assertThat(
        exception.getMessage(),
        containsString(
            "Flag 'ysql_pack_inserted_value' protects a feature that is currently in"
                + " preview"));
    assertThat(exception.getMessage(), not(containsString("InitGoogleLogging")));
  }

  // A binary that could not run is not a flag error, but its output must still reach the task
  // error instead of only the YBA log.
  @Test
  public void testCliRunFailureKeepsCauseInTaskError() throws Exception {
    setUpSingleNodeUniverse();
    when(mockNodeUniverseManager.runCommand(any(NodeUniverseContext.class), anyList(), eq(false)))
        .thenReturn(
            ShellResponse.create(126, "/home/yugabyte/master/bin/yb-master: Permission denied"));

    PlatformServiceException exception =
        assertThrows(PlatformServiceException.class, () -> createCliTask().run());

    assertEquals(BAD_REQUEST, exception.getHttpStatus());
    assertThat(
        exception.getMessage(),
        containsString("Failed to validate gflags in one or more AZs in cluster"));
    assertThat(exception.getMessage(), containsString("node 'node-1' (exit code 126)"));
    assertThat(exception.getMessage(), containsString("Permission denied"));
    assertThat(exception.getMessage(), not(containsString("Invalid gflags")));
  }

  @Test
  public void testRpcFailureKeepsCauseInTaskError() throws Exception {
    setUpSingleNodeUniverse();
    when(mockGFlagsValidation.validateGFlagsViaRpc(
            any(YBClientApi.class), any(HostAndPort.class), anyMap(), any(ServerType.class)))
        .thenThrow(new RuntimeException("Connection refused"));

    ValidateGFlags.Params params = new ValidateGFlags.Params();
    params.setUniverseUUID(defaultUniverse.getUniverseUUID());
    params.ybSoftwareVersion = "2026.2.0.0-b1";
    params.useCLIBinary = false;
    ValidateGFlags task = AbstractTaskBase.createTask(ValidateGFlags.class);
    task.initialize(params);

    PlatformServiceException exception =
        assertThrows(PlatformServiceException.class, () -> task.run());

    assertEquals(BAD_REQUEST, exception.getHttpStatus());
    assertThat(
        exception.getMessage(),
        containsString("Failed to validate gflags with YBClient: Connection refused"));
  }

  // The per-AZ cause goes into the persisted task error, so it must be redacted even on paths that
  // don't redact their own messages.
  @Test
  public void testAzFailureMessageIsRedacted() throws Exception {
    setUpSingleNodeUniverse();
    when(mockGFlagsValidation.validateGFlagsViaRpc(
            any(YBClientApi.class), any(HostAndPort.class), anyMap(), any(ServerType.class)))
        .thenThrow(new RuntimeException("Bad request: ldapbindpasswd=secret123"));

    ValidateGFlags.Params params = new ValidateGFlags.Params();
    params.setUniverseUUID(defaultUniverse.getUniverseUUID());
    params.ybSoftwareVersion = "2026.2.0.0-b1";
    params.useCLIBinary = false;
    ValidateGFlags task = AbstractTaskBase.createTask(ValidateGFlags.class);
    task.initialize(params);

    PlatformServiceException exception =
        assertThrows(PlatformServiceException.class, () -> task.run());

    assertThat(exception.getMessage(), containsString("Failed to validate gflags with YBClient"));
    assertThat(exception.getMessage(), not(containsString("secret123")));
  }

  // A flag validator's reason is on the glog ERROR line; gflags' "ERROR:" line names only the flag.
  @Test
  public void testValidationFailsWithValidatorReason() throws Exception {
    setUpSingleNodeUniverse();
    when(mockNodeUniverseManager.runCommand(any(NodeUniverseContext.class), anyList(), eq(false)))
        .thenReturn(ShellResponse.create(1, VALIDATOR_REJECTION_OUTPUT));

    PlatformServiceException exception =
        assertThrows(PlatformServiceException.class, () -> createCliTask().run());

    assertEquals(BAD_REQUEST, exception.getHttpStatus());
    assertThat(exception.getMessage(), containsString("Must be at least 16"));
    assertThat(
        exception.getMessage(),
        containsString("ERROR: failed validation of new value '11' for flag"));
  }

  // One AZ rejects a flag and the other can't run the binary: the rejection must not be dropped.
  @Test
  public void testRejectionKeptWhenAnotherAzFails() throws Exception {
    UniverseDefinitionTaskParams details = defaultUniverse.getUniverseDetails();
    details.getPrimaryCluster().userIntent.ybSoftwareVersion = "2025.1.0.0-b168";
    details.nodeDetailsSet.clear();
    details.nodeDetailsSet.add(createNode("node-1", az1, true, false));
    details.nodeDetailsSet.add(createNode("node-2", az2, true, false));
    defaultUniverse.setUniverseDetails(details);
    defaultUniverse.save();
    when(mockNodeUniverseManager.runCommand(any(NodeUniverseContext.class), anyList(), eq(false)))
        .thenReturn(ShellResponse.create(1, VALIDATOR_REJECTION_OUTPUT))
        .thenReturn(
            ShellResponse.create(126, "/home/yugabyte/master/bin/yb-master: Permission denied"));

    PlatformServiceException exception =
        assertThrows(PlatformServiceException.class, () -> createCliTask().run());

    assertEquals(BAD_REQUEST, exception.getHttpStatus());
    assertThat(exception.getMessage(), containsString("GFlags validation failed"));
    assertThat(exception.getMessage(), containsString("Must be at least 16"));
    assertThat(
        exception.getMessage(),
        containsString("Failed to validate gflags in one or more AZs in cluster"));
    assertThat(exception.getMessage(), containsString("Permission denied"));
  }

  // Without node agent the binary's stderr comes after the whole command, on the traceback's last
  // line. A FATAL first line must still count as a rejection, and the command must not push the
  // reason past the summary's length cap.
  @Test
  public void testSshPreviewFlagAbortIsFlagRejection() throws Exception {
    setUpSingleNodeUniverse();
    when(mockNodeUniverseManager.runCommand(any(NodeUniverseContext.class), anyList(), eq(false)))
        .thenReturn(ShellResponse.create(1, sshFailure(134, PREVIEW_FLAG_ABORT_STDERR)));

    PlatformServiceException exception =
        assertThrows(PlatformServiceException.class, () -> createCliTask().run());

    assertEquals(BAD_REQUEST, exception.getHttpStatus());
    assertThat(exception.getMessage(), containsString("GFlags validation failed"));
    assertThat(
        exception.getMessage(),
        containsString(
            "Flag 'ysql_pack_inserted_value' protects a feature that is currently in preview"));
    assertThat(exception.getMessage(), not(containsString("placeholder_flag")));
    assertThat(exception.getMessage(), not(containsString("Traceback")));
  }

  @Test
  public void testSshRunFailureReportsBinaryExitCodeAndStderr() throws Exception {
    setUpSingleNodeUniverse();
    when(mockNodeUniverseManager.runCommand(any(NodeUniverseContext.class), anyList(), eq(false)))
        .thenReturn(
            ShellResponse.create(
                1,
                sshFailure(126, "bash: /home/yugabyte/master/bin/yb-master: Permission denied\n")));

    PlatformServiceException exception =
        assertThrows(PlatformServiceException.class, () -> createCliTask().run());

    assertThat(
        exception.getMessage(),
        containsString("Failed to validate gflags in one or more AZs in cluster"));
    assertThat(exception.getMessage(), containsString("(exit code 126)"));
    assertThat(exception.getMessage(), containsString("Permission denied"));
    assertThat(exception.getMessage(), not(containsString("placeholder_flag")));
  }

  // With yb.security.ssh2_enabled the binary's stderr follows the ssh2 exception's type.
  @Test
  public void testSsh2FatalFirstLineIsFlagRejection() throws Exception {
    setUpSingleNodeUniverse();
    when(mockNodeUniverseManager.runCommand(any(NodeUniverseContext.class), anyList(), eq(false)))
        .thenReturn(
            ShellResponse.create(1, sshFailure(1, "Runtime error: " + PREVIEW_FLAG_ABORT_STDERR)));

    PlatformServiceException exception =
        assertThrows(PlatformServiceException.class, () -> createCliTask().run());

    assertThat(exception.getMessage(), containsString("GFlags validation failed"));
    assertThat(exception.getMessage(), containsString("protects a feature"));
  }

  // run_node_action.py exits before running the binary. Its log level ("ERROR:") must not count as
  // a rejection, and its reason comes last, past the summary's length cap.
  @Test
  public void testSshConnectionFailureIsRunFailureWithReason() throws Exception {
    setUpSingleNodeUniverse();
    String output =
        "2026-12-16 09:00:00,000 INFO: Using SSH connection to 10.0.0.1:22 "
            + "x".repeat(1200)
            + "\n"
            + "2026-12-16 09:00:10,000 ERROR: [app] Failed to establish SSH connection to"
            + " 10.0.0.1:22 - timed out\n"
            + "Failed to establish SSH connection to 10.0.0.1:22 - timed out\n";
    when(mockNodeUniverseManager.runCommand(any(NodeUniverseContext.class), anyList(), eq(false)))
        .thenReturn(ShellResponse.create(1, output));

    PlatformServiceException exception =
        assertThrows(PlatformServiceException.class, () -> createCliTask().run());

    assertThat(
        exception.getMessage(),
        containsString("Failed to validate gflags in one or more AZs in cluster"));
    assertThat(exception.getMessage(), not(containsString("Invalid gflags")));
    assertThat(
        exception.getMessage(),
        containsString("Failed to establish SSH connection to 10.0.0.1:22 - timed out"));
  }

  // A kubectl failure must not be taken for a rejection because a flag value holds "ERROR", and
  // kubectl's reason, before the traceback, must reach the error.
  @Test
  public void testKubectlFailureKeepsKubectlReason() throws Exception {
    setUpSingleNodeUniverse();
    when(mockNodeUniverseManager.runCommand(any(NodeUniverseContext.class), anyList(), eq(false)))
        .thenReturn(
            ShellResponse.create(
                1,
                kubectlFailure(
                    1,
                    "error: unable to upgrade connection: container not found"
                        + " (\"yb-tserver\")\n")));

    PlatformServiceException exception =
        assertThrows(PlatformServiceException.class, () -> createCliTask().run());

    assertThat(exception.getMessage(), not(containsString("Invalid gflags")));
    assertThat(exception.getMessage(), containsString("(exit code 1)"));
    assertThat(exception.getMessage(), containsString("container not found"));
    assertThat(exception.getMessage(), not(containsString("placeholder_flag")));
  }

  @Test
  public void testKubectlValidatorRejection() throws Exception {
    setUpSingleNodeUniverse();
    when(mockNodeUniverseManager.runCommand(any(NodeUniverseContext.class), anyList(), eq(false)))
        .thenReturn(
            ShellResponse.create(
                1,
                kubectlFailure(
                    1, VALIDATOR_REJECTION_OUTPUT + "command terminated with exit code 1\n")));

    PlatformServiceException exception =
        assertThrows(PlatformServiceException.class, () -> createCliTask().run());

    assertThat(exception.getMessage(), containsString("GFlags validation failed"));
    assertThat(exception.getMessage(), containsString("Must be at least 16"));
    assertThat(exception.getMessage(), not(containsString("placeholder_flag")));
  }

  // The master step rejects a flag and the tserver step in the same AZ throws.
  @Test
  public void testMasterRejectionKeptWhenTserverStepFails() throws Exception {
    UniverseDefinitionTaskParams details = defaultUniverse.getUniverseDetails();
    details.getPrimaryCluster().userIntent.ybSoftwareVersion = "2025.1.0.0-b168";
    details.nodeDetailsSet.clear();
    details.nodeDetailsSet.add(createNode("node-1", az1, true, true));
    defaultUniverse.setUniverseDetails(details);
    defaultUniverse.save();
    when(mockNodeUniverseManager.runCommand(any(NodeUniverseContext.class), anyList(), eq(false)))
        .thenReturn(ShellResponse.create(1, VALIDATOR_REJECTION_OUTPUT))
        .thenThrow(new RuntimeException("Connection timed out"));

    PlatformServiceException exception =
        assertThrows(PlatformServiceException.class, () -> createCliTask().run());

    assertThat(exception.getMessage(), containsString("GFlags validation failed"));
    assertThat(exception.getMessage(), containsString("Must be at least 16"));
    assertThat(exception.getMessage(), containsString("Connection timed out"));
  }

  // gflags' "ERROR:" line carries the raw value even for a sensitive_info flag.
  @Test
  public void testSensitiveFlagRejectionValueIsRedacted() throws Exception {
    setUpSingleNodeUniverse();
    when(mockNodeUniverseManager.runCommand(any(NodeUniverseContext.class), anyList(), eq(false)))
        .thenReturn(
            ShellResponse.create(
                1,
                "E0101 00:00:00.000000 12345 flags.cc:900] Invalid value '***' for flag"
                    + " 'ycql_ldap_bind_passwd': Bad value\n"
                    + "ERROR: failed validation of new value 'secret123' for flag"
                    + " 'ycql_ldap_bind_passwd'\n"));

    PlatformServiceException exception =
        assertThrows(PlatformServiceException.class, () -> createCliTask().run());

    assertEquals(BAD_REQUEST, exception.getHttpStatus());
    assertThat(exception.getMessage(), not(containsString("secret123")));
    assertThat(
        exception.getMessage(),
        containsString("failed validation of new value 'REDACTED' for flag"));
  }

  @Test
  public void testIsFlagRejection() {
    assertTrue(ValidateGFlags.isFlagRejection(PREVIEW_FLAG_ABORT_OUTPUT));
    assertTrue(
        ValidateGFlags.isFlagRejection(
            "E0101 00:00:00.000000 12345 common_flags.cc:249] Invalid value '11' for flag 'x'"));
    assertTrue(ValidateGFlags.isFlagRejection("ERROR: unknown command line flag 'foo'"));
    assertFalse(
        ValidateGFlags.isFlagRejection("ssh: connect to host 192.0.2.1: Connection refused"));
    // A Python log level is not gflags' "ERROR:" line.
    assertFalse(
        ValidateGFlags.isFlagRejection(
            "2026-12-16 09:00:10,000 ERROR: [app] Failed to establish SSH connection"));
    assertFalse(ValidateGFlags.isFlagRejection("Foo 12:00:00.1 bar.cc:1] not fatal"));
    // glog INFO and WARNING lines are not rejections.
    assertFalse(
        ValidateGFlags.isFlagRejection(
            "W0101 00:00:00.000000 12345 flags.cc:1] Logging before InitGoogleLogging()"));
    assertFalse(
        ValidateGFlags.isFlagRejection("I0101 00:00:00.000000 12345 server.cc:1] Starting"));
    // Only a full glog timestamp counts, not text that happens to start with E or F and digits.
    assertFalse(ValidateGFlags.isFlagRejection("E1234 is not a log line"));
    assertFalse(ValidateGFlags.isFlagRejection("F0101 00:00:00 missing microseconds"));
    assertFalse(ValidateGFlags.isFlagRejection(""));
    assertFalse(ValidateGFlags.isFlagRejection(null));
  }

  @Test
  public void testSummarizeBinaryOutput() {
    assertEquals(
        "F0101 00:00:00.000000 12345 flags.cc:700] Check failed: _s.ok() Bad status: Invalid"
            + " argument (yb/util/flags/flags.cc:886): Flag 'ysql_pack_inserted_value'"
            + " protects a feature that is currently in preview. In order for it to be modified,"
            + " you must acknowledge the risks by adding 'ysql_pack_inserted_value' to"
            + " the flag 'allowed_preview_flags_csv'",
        ValidateGFlags.summarizeBinaryOutput(PREVIEW_FLAG_ABORT_OUTPUT));
    assertEquals(
        "E0101 00:00:00.000000 12345 common_flags.cc:249] Invalid value '11' for flag"
            + " 'rpc_throttle_threshold_bytes': Must be at least 16 ERROR: failed validation of"
            + " new value '11' for flag 'rpc_throttle_threshold_bytes'",
        ValidateGFlags.summarizeBinaryOutput(VALIDATOR_REJECTION_OUTPUT));
    assertEquals(
        "line one line two", ValidateGFlags.summarizeBinaryOutput("line one\n  line two\n"));
    assertEquals("(no output)", ValidateGFlags.summarizeBinaryOutput(""));
    String longOutput = "ERROR: " + "x".repeat(5000);
    assertEquals(1000, ValidateGFlags.summarizeBinaryOutput(longOutput).length());
    // Without ERROR/FATAL lines, the end of the output is kept.
    String longPlain = "start " + "x".repeat(5000) + " reason at the end";
    String plainSummary = ValidateGFlags.summarizeBinaryOutput(longPlain);
    assertEquals(1000, plainSummary.length());
    assertTrue(plainSummary.endsWith("reason at the end"));
  }

  @Test
  public void testAppendGflagCliArgNonBoolUsesEqualsFormWithEmptyValue() {
    List<String> cmd = new ArrayList<>();
    GFlagDetails meta = new GFlagDetails();
    meta.type = "string";
    ValidateGFlags.appendGflagCliArg(cmd, "my_string_flag", "", meta);
    assertEquals("--my_string_flag=", cmd.get(0));
  }

  @Test
  public void testAppendGflagCliArgBoolOneAndZeroUseGflagsForms() {
    GFlagDetails boolMeta = new GFlagDetails();
    boolMeta.type = "bool";

    List<String> cmdTrue = new ArrayList<>();
    ValidateGFlags.appendGflagCliArg(cmdTrue, "enable_feature", "1", boolMeta);
    assertEquals("--enable_feature", cmdTrue.get(0));

    List<String> cmdFalse = new ArrayList<>();
    ValidateGFlags.appendGflagCliArg(cmdFalse, "enable_feature", "0", boolMeta);
    assertEquals("--noenable_feature", cmdFalse.get(0));
  }

  private static final String PREVIEW_FLAG_ABORT_STDERR =
      "F0101 00:00:00.000000 12345 flags.cc:700] Check failed: _s.ok() Bad status: Invalid"
          + " argument (yb/util/flags/flags.cc:886): Flag 'ysql_pack_inserted_value' protects a"
          + " feature that is currently in preview.\n"
          + "*** Check failure stack trace: ***\n";

  // What ShellProcessHandler returns when run_node_action.py's SSH command fails: its log lines
  // and traceback (stderr), ending in YBOpsRuntimeError's message with the binary's stderr.
  private static String sshFailure(int exitCode, String binaryStderr) {
    String command =
        "/home/yugabyte/tserver/bin/yb-tserver --version --ysql_pack_inserted_value=true"
            + " --placeholder_flag="
            + "v".repeat(1200);
    return "2026-12-16 09:00:00,000 INFO: Using SSH connection to 10.0.0.1:22\n"
        + "2026-12-16 09:00:00,100 INFO: Executing command "
        + command
        + "\n"
        + "Traceback (most recent call last):\n"
        + "  File \"/opt/yugabyte/devops/bin/run_node_action.py\", line 82, in"
        + " handle_run_command\n"
        + "    output = client.check_exec_command(args.command, **kwargs)\n"
        + "  File \"/opt/yugabyte/devops/opscli/ybops/utils/remote_shell.py\", line 258, in"
        + " check_exec_command\n"
        + "    raise YBOpsRuntimeError('Remote command \\'{}\\' failed with error code {}: {}'"
        + ".format(\n"
        + "ybops.common.exceptions.YBOpsRuntimeError: Runtime error: Remote command 'b'"
        + command
        + "'' failed with error code "
        + exitCode
        + ": "
        + binaryStderr;
  }

  // What ShellProcessHandler returns when run_node_action.py's kubectl exec fails: kubectl's and
  // the binary's stderr, then the CalledProcessError traceback holding the whole command.
  private static String kubectlFailure(int exitCode, String stderr) {
    return "2026-12-16 09:00:00,000 INFO: Running command in pod yb-tserver-0\n"
        + stderr
        + "Traceback (most recent call last):\n"
        + "  File \"/opt/yugabyte/devops/bin/node_client_utils.py\", line 54, in"
        + " check_exec_command\n"
        + "    return subprocess.check_output(cmd, env=self.env_config).decode()\n"
        + "subprocess.CalledProcessError: Command '['kubectl', 'exec', '-n', 'yb', '-c',"
        + " 'yb-tserver', 'yb-tserver-0', '--', '/home/yugabyte/bin/yb-tserver', '--version',"
        + " '--ysql_pg_conf_csv=log_min_messages=ERROR', '--placeholder_flag="
        + "v".repeat(1200)
        + "']' returned non-zero exit status "
        + exitCode
        + ".\n";
  }

  // Output of `yb-tserver --version` with a preview flag missing from allowed_preview_flags_csv.
  private static final String PREVIEW_FLAG_ABORT_OUTPUT =
      "WARNING: Logging before InitGoogleLogging() is written to STDERR\n"
          + "F0101 00:00:00.000000 12345 flags.cc:700] Check failed: _s.ok() Bad status: Invalid"
          + " argument (yb/util/flags/flags.cc:886): Flag 'ysql_pack_inserted_value'"
          + " protects a feature that is currently in preview. In order for it to be modified, you"
          + " must acknowledge the risks by adding 'ysql_pack_inserted_value' to the flag"
          + " 'allowed_preview_flags_csv'\n"
          + "*** Check failure stack trace: ***\n";

  // Output of `yb-tserver --version --rpc_throttle_threshold_bytes=11`.
  private static final String VALIDATOR_REJECTION_OUTPUT =
      "WARNING: Logging before InitGoogleLogging() is written to STDERR\n"
          + "E0101 00:00:00.000000 12345 common_flags.cc:249] Invalid value '11' for flag"
          + " 'rpc_throttle_threshold_bytes': Must be at least 16\n"
          + "ERROR: failed validation of new value '11' for flag 'rpc_throttle_threshold_bytes'\n";

  private void setUpSingleNodeUniverse() {
    UniverseDefinitionTaskParams details = defaultUniverse.getUniverseDetails();
    details.getPrimaryCluster().userIntent.ybSoftwareVersion = "2025.1.0.0-b168";
    details.nodeDetailsSet.clear();
    details.nodeDetailsSet.add(createNode("node-1", az1, true, false));
    defaultUniverse.setUniverseDetails(details);
    defaultUniverse.save();
  }

  private ValidateGFlags createCliTask() {
    ValidateGFlags.Params params = new ValidateGFlags.Params();
    params.setUniverseUUID(defaultUniverse.getUniverseUUID());
    params.ybSoftwareVersion = "2025.1.0.0-b168";
    params.useCLIBinary = true;
    ValidateGFlags task = AbstractTaskBase.createTask(ValidateGFlags.class);
    task.initialize(params);
    return task;
  }

  private NodeDetails createNode(
      String nodeName, AvailabilityZone az, boolean isMaster, boolean isTserver) {
    NodeDetails node = new NodeDetails();
    node.nodeName = nodeName;
    node.azUuid = az.getUuid();
    node.isMaster = isMaster;
    node.isTserver = isTserver;
    node.cloudInfo = new CloudSpecificInfo();
    node.cloudInfo.private_ip = "10.0.0.1";
    node.placementUuid = defaultUniverse.getUniverseDetails().getPrimaryCluster().uuid;
    return node;
  }
}
