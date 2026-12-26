// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.mockStatic;

import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.models.helpers.CrossCloudFederationDirections;
import com.yugabyte.yw.models.helpers.CrossCloudFederationTarget;
import java.util.Arrays;
import java.util.List;
import org.junit.Test;
import org.mockito.MockedStatic;

public class ManageCloudFederationSelectTargetTest {

  private static final String AUDIENCE = "//iam.googleapis.com/projects/1/providers/a";
  private static final CrossCloudFederationTarget GCS =
      CrossCloudFederationTarget.of(CloudType.gcp, AUDIENCE, null);
  private static final CrossCloudFederationTarget S3 =
      CrossCloudFederationTarget.of(CloudType.aws, AUDIENCE, "arn:aws:iam::123456789012:role/r");
  // No source can federate to Azure yet.
  private static final CrossCloudFederationTarget AZURE =
      CrossCloudFederationTarget.of(CloudType.azu, AUDIENCE, null);
  // An aws entry with no role to assume is unusable.
  private static final CrossCloudFederationTarget NO_ROLE =
      CrossCloudFederationTarget.of(CloudType.aws, AUDIENCE, null);

  /** {@code fixed}: the provider names the node's cloud; otherwise it was detected (on-prem). */
  private static CloudType select(
      CloudType source, boolean fixed, CrossCloudFederationTarget... targets) {
    List<CrossCloudFederationTarget> selected =
        ManageCloudFederation.selectTargets("node-1", source, fixed, Arrays.asList(targets));
    assertTrue(selected.toString(), selected.size() <= 1);
    return selected.isEmpty() ? null : selected.get(0).targetCloud;
  }

  private static void assertFails(
      String expected, CloudType source, boolean fixed, CrossCloudFederationTarget... targets) {
    String message =
        assertThrows(IllegalStateException.class, () -> select(source, fixed, targets))
            .getMessage();
    assertTrue(message, message.contains(expected));
  }

  @Test
  public void testEachNodeTakesTheReachableEntryForAnotherCloud() {
    assertEquals(CloudType.gcp, select(CloudType.aws, false, GCS));
    assertEquals(CloudType.aws, select(CloudType.gcp, false, S3));
    assertEquals(CloudType.gcp, select(CloudType.aws, true, GCS, S3));
    assertEquals(CloudType.aws, select(CloudType.gcp, true, GCS, S3));
    // An unreachable or unusable entry beside it is dropped, not chosen.
    assertEquals(CloudType.gcp, select(CloudType.aws, false, AZURE, GCS));
    assertEquals(CloudType.aws, select(CloudType.gcp, false, AZURE, S3));
    assertEquals(CloudType.gcp, select(CloudType.aws, false, null, GCS));
  }

  @Test
  public void testNodeTakesEveryTargetItCanReach() {
    // No cloud pair in the list gives one node two targets yet.
    try (MockedStatic<CrossCloudFederationDirections> directions =
        mockStatic(CrossCloudFederationDirections.class)) {
      directions
          .when(() -> CrossCloudFederationDirections.isSource(CloudType.oci))
          .thenReturn(true);
      directions
          .when(() -> CrossCloudFederationDirections.isSupported(eq(CloudType.oci), any()))
          .thenReturn(true);
      assertEquals(
          Arrays.asList(GCS, S3),
          ManageCloudFederation.selectTargets(
              "node-1", CloudType.oci, true, Arrays.asList(GCS, S3)));
    }
  }

  @Test
  public void testNodeWithNothingToFederateIsSkipped() {
    assertNull(select(CloudType.aws, false, S3));
    assertNull(select(CloudType.gcp, false, GCS));
    assertNull(select(CloudType.aws, true, S3));
    // Not a federation source: real hardware, or a cloud no pair starts from yet.
    assertNull(select(CloudType.onprem, false, GCS, S3));
    assertNull(select(CloudType.kubernetes, false, GCS, S3));
    assertNull(select(CloudType.azu, false, GCS, S3));
    // An on-prem node whose cloud has no pair to a target is skipped: the provider spans clouds.
    assertNull(select(CloudType.aws, false, AZURE));
    assertTrue(ManageCloudFederation.selectTargets("node-1", CloudType.aws, false, null).isEmpty());
    assertNull(select(CloudType.aws, false));
    assertNull(select(CloudType.gcp, false, NO_ROLE));
    assertNull(select(CloudType.gcp, false, null, NO_ROLE));
  }

  @Test
  public void testFailsRatherThanGuessOrLeaveANodeWithoutCredentials() {
    // A provider that names the node's cloud can never serve an unsupported target.
    assertFails("cannot federate to [azu]", CloudType.aws, true, AZURE, GCS);
    assertFails("cannot federate to [azu]", CloudType.gcp, true, AZURE);
    assertFails("node-1: the cloud it runs on could not be determined", null, false, GCS, S3);
    assertFails(
        "more than one federated target for a cloud (gcp, gcp)", CloudType.aws, false, GCS, GCS);
  }

  @Test
  public void testOciNodeWithoutIdentityDomainFails() {
    String domain = "https://idcs-abc123.identity.oraclecloud.com";
    String message =
        assertThrows(
                IllegalStateException.class,
                () ->
                    ManageCloudFederation.failIfOciNodeHasNoIdentityDomain(
                        "node-1", "my-provider", CloudType.oci, List.of(GCS), null))
            .getMessage();
    assertTrue(message, message.contains("Cloud federation failed on node node-1"));
    assertTrue(message, message.contains("provider my-provider"));
    assertTrue(message, message.contains("no OCI identity domain URL"));
    assertThrows(
        IllegalStateException.class,
        () ->
            ManageCloudFederation.failIfOciNodeHasNoIdentityDomain(
                "node-1", "my-provider", CloudType.oci, List.of(GCS), " "));
    // The URL is needed by an OCI node whatever its target is.
    assertThrows(
        IllegalStateException.class,
        () ->
            ManageCloudFederation.failIfOciNodeHasNoIdentityDomain(
                "node-1", "my-provider", CloudType.oci, List.of(S3), null));
    message =
        assertThrows(
                IllegalStateException.class,
                () ->
                    ManageCloudFederation.failIfOciNodeHasNoIdentityDomain(
                        "node-1", "my-provider", CloudType.oci, List.of(GCS, S3), null))
            .getMessage();
    assertTrue(message, message.contains("its targets (gcp, aws)"));
    // Allowed: the URL is set, or the node is not on OCI.
    ManageCloudFederation.failIfOciNodeHasNoIdentityDomain(
        "node-1", "my-provider", CloudType.oci, List.of(GCS), domain);
    ManageCloudFederation.failIfOciNodeHasNoIdentityDomain(
        "node-1", "my-provider", CloudType.oci, List.of(S3), domain);
    ManageCloudFederation.failIfOciNodeHasNoIdentityDomain(
        "node-1", "my-provider", CloudType.aws, List.of(GCS), null);
  }

  @Test
  public void testAwsNodeUnderGcpTargetForOciNodesFails() {
    String message =
        assertThrows(
                IllegalStateException.class,
                () ->
                    ManageCloudFederation.failIfAwsNodeHasGcpTargetForOciNodes(
                        "node-1", CloudType.aws, GCS, true))
            .getMessage();
    assertTrue(message, message.contains("gcp target is for OCI nodes"));
    // Allowed: an ordinary gcp target, another source, or another target cloud.
    ManageCloudFederation.failIfAwsNodeHasGcpTargetForOciNodes("node-1", CloudType.aws, GCS, false);
    ManageCloudFederation.failIfAwsNodeHasGcpTargetForOciNodes("node-1", CloudType.oci, GCS, true);
    ManageCloudFederation.failIfAwsNodeHasGcpTargetForOciNodes("node-1", CloudType.aws, S3, true);
  }
}
