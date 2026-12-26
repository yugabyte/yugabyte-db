// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.backuprestore.ybc;

import static org.hamcrest.CoreMatchers.containsString;
import static org.hamcrest.MatcherAssert.assertThat;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;

import com.yugabyte.yw.common.RemoteTransportSimulator;
import com.yugabyte.yw.common.RemoteTransportSimulator.Transport;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.backuprestore.ybc.YbcProcessHelper.ExtraYbcProcessException;
import com.yugabyte.yw.models.helpers.NodeDetails;
import java.util.Arrays;
import java.util.Collections;
import java.util.List;
import org.junit.Before;
import org.junit.Test;

public class YbcProcessHelperTest {

  private NodeDetails node;

  @Before
  public void setUp() {
    node = new NodeDetails();
    node.nodeName = "yb-n1";
  }

  private static ShellResponse output(String lines) {
    return ShellResponse.create(0, ShellResponse.RUN_COMMAND_OUTPUT_PREFIX + "\n" + lines);
  }

  // runCommand(context, List) and RunNodeCommand send these with useBash=true.
  private static void assertSurvivesAllTransports(List<String> command) {
    for (Transport transport : Transport.values()) {
      assertEquals(
          transport + " corrupted the command",
          command,
          RemoteTransportSimulator.deliverViaRunCommand(transport, command, true /* useBash */));
    }
  }

  @Test
  public void testCommandsSurviveAllTransports() {
    assertSurvivesAllTransports(YbcProcessHelper.killAllCommand("/home/yugabyte"));
    assertSurvivesAllTransports(YbcProcessHelper.killAllCommand("/mnt/yb home"));
    assertSurvivesAllTransports(YbcProcessHelper.waitForSingleCommand(true));
    assertSurvivesAllTransports(YbcProcessHelper.waitForSingleCommand(false));
  }

  @Test
  public void testKillAllDeletesPidFileFirst() {
    String script = YbcProcessHelper.killAllCommand("/home/yugabyte").get(2);
    int rm = script.indexOf("rm -f \"/home/yugabyte/controller/logs/yb-controller.pid\"");
    assertTrue(rm >= 0);
    assertTrue(rm < script.indexOf("kill -TERM"));
    for (String home : Arrays.asList(null, "/home/it's", "/home/$USER", "/a\"b", "/a`b`")) {
      assertThrows(IllegalArgumentException.class, () -> YbcProcessHelper.killAllCommand(home));
    }
  }

  @Test
  public void testPidsAfter() {
    assertEquals(
        Arrays.asList("12", "13"),
        YbcProcessHelper.pidsAfter("YBC_STOPPED:12 13\nYBC_LEFT:", "YBC_STOPPED:"));
    assertEquals(
        Collections.emptyList(),
        YbcProcessHelper.pidsAfter("YBC_STOPPED:12 13\nYBC_LEFT:", "YBC_LEFT:"));
    assertThrows(RuntimeException.class, () -> YbcProcessHelper.pidsAfter("junk", "YBC_PIDS:"));
  }

  @Test
  public void testCheckKillAll() {
    YbcProcessHelper.checkKillAll(node, output("YBC_STOPPED:12 13\nYBC_LEFT:"));
    RuntimeException e =
        assertThrows(
            ExtraYbcProcessException.class,
            () -> YbcProcessHelper.checkKillAll(node, output("YBC_STOPPED:12 13\nYBC_LEFT:13")));
    assertThat(e.getMessage(), containsString("still running on node yb-n1"));
    assertThat(e.getMessage(), containsString("13"));
    e =
        assertThrows(
            RuntimeException.class,
            () -> YbcProcessHelper.checkKillAll(node, ShellResponse.create(1, "ssh failed")));
    assertFalse(e instanceof ExtraYbcProcessException);
  }

  @Test
  public void testCheckSingle() {
    String one = "YBC_PIDS:170\n  170 Tue Dec 15 16:34:52 2026 /home/yugabyte/controller/bin/x";
    YbcProcessHelper.checkSingle(node, output(one), true);
    YbcProcessHelper.checkSingle(node, output(one), false);
    YbcProcessHelper.checkSingle(node, output("YBC_PIDS:"), false);
    RuntimeException e =
        assertThrows(
            RuntimeException.class,
            () -> YbcProcessHelper.checkSingle(node, output("YBC_PIDS:"), true));
    assertFalse(e instanceof ExtraYbcProcessException);
    e =
        assertThrows(
            ExtraYbcProcessException.class,
            () -> YbcProcessHelper.checkSingle(node, output("YBC_PIDS:170 171"), false));
    assertThat(e.getMessage(), containsString("found 2"));
    assertThat(e.getMessage(), containsString("Stop the extra yb-controller-server processes"));
  }
}
