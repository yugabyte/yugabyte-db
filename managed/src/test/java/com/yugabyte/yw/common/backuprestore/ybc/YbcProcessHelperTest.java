// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.backuprestore.ybc;

import static org.hamcrest.CoreMatchers.containsString;
import static org.hamcrest.MatcherAssert.assertThat;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertThrows;

import com.yugabyte.yw.common.ShellResponse;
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

  // node agent and ssh.py join argv with spaces and wrap an element that contains a space in single
  // quotes, without escaping the ones inside. Only the script after bash -c may contain spaces.
  private static void assertTransportSafe(List<String> command) {
    assertEquals(3, command.size());
    assertEquals(Arrays.asList("bash", "-c"), command.subList(0, 2));
    assertFalse(command.get(2).contains("'"));
  }

  @Test
  public void testCommandsSurviveTransportQuoting() {
    assertTransportSafe(YbcProcessHelper.killAllCommand());
    assertTransportSafe(YbcProcessHelper.waitForSingleCommand(true));
    assertTransportSafe(YbcProcessHelper.waitForSingleCommand(false));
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
            RuntimeException.class,
            () -> YbcProcessHelper.checkKillAll(node, output("YBC_STOPPED:12 13\nYBC_LEFT:13")));
    assertThat(e.getMessage(), containsString("still running on node yb-n1"));
    assertThat(e.getMessage(), containsString("13"));
    assertThrows(
        RuntimeException.class,
        () -> YbcProcessHelper.checkKillAll(node, ShellResponse.create(1, "ssh failed")));
  }

  @Test
  public void testCheckSingle() {
    String one = "YBC_PIDS:170\n  170 Tue Dec 15 16:34:52 2026 /home/yugabyte/controller/bin/x";
    YbcProcessHelper.checkSingle(node, output(one), true);
    YbcProcessHelper.checkSingle(node, output(one), false);
    YbcProcessHelper.checkSingle(node, output("YBC_PIDS:"), false);
    assertThrows(
        RuntimeException.class,
        () -> YbcProcessHelper.checkSingle(node, output("YBC_PIDS:"), true));
    RuntimeException e =
        assertThrows(
            RuntimeException.class,
            () -> YbcProcessHelper.checkSingle(node, output("YBC_PIDS:170 171"), false));
    assertThat(e.getMessage(), containsString("found 2"));
  }
}
