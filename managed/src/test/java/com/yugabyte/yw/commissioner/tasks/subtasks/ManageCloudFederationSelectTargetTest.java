// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;

import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.models.helpers.CrossCloudFederationTarget;
import java.util.Arrays;
import org.junit.Test;

public class ManageCloudFederationSelectTargetTest {

  private static final String AUDIENCE = "//iam.googleapis.com/projects/1/providers/a";
  private static final CrossCloudFederationTarget GCS =
      CrossCloudFederationTarget.of(CloudType.gcp, AUDIENCE, null);
  private static final CrossCloudFederationTarget S3 =
      CrossCloudFederationTarget.of(CloudType.aws, AUDIENCE, "arn:aws:iam::123456789012:role/r");
  private static final CrossCloudFederationTarget OCI =
      CrossCloudFederationTarget.of(CloudType.oci, AUDIENCE, null);
  // An aws entry with no role to assume is unusable.
  private static final CrossCloudFederationTarget NO_ROLE =
      CrossCloudFederationTarget.of(CloudType.aws, AUDIENCE, null);

  /** {@code fixed}: the provider names the node's cloud (AWS, GCP, OCI); else it was detected. */
  private static CloudType select(
      CloudType source, boolean fixed, CrossCloudFederationTarget... targets) {
    CrossCloudFederationTarget target =
        ManageCloudFederation.selectTarget("node-1", source, fixed, Arrays.asList(targets));
    return target == null ? null : target.targetCloud;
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
    assertEquals(CloudType.gcp, select(CloudType.oci, false, GCS));
    assertEquals(CloudType.gcp, select(CloudType.oci, true, GCS));
    assertEquals(CloudType.gcp, select(CloudType.aws, false, GCS, S3));
    assertEquals(CloudType.aws, select(CloudType.gcp, false, GCS, S3));
    // An unreachable or unusable entry beside it is dropped, not chosen.
    assertEquals(CloudType.gcp, select(CloudType.oci, false, S3, GCS));
    assertEquals(CloudType.gcp, select(CloudType.aws, false, OCI, GCS));
    assertEquals(CloudType.aws, select(CloudType.gcp, false, OCI, S3));
    assertEquals(CloudType.gcp, select(CloudType.aws, false, null, GCS));
  }

  @Test
  public void testNodeWithNothingToFederateIsSkipped() {
    assertNull(select(CloudType.aws, false, S3));
    assertNull(select(CloudType.gcp, false, GCS));
    assertNull(select(CloudType.aws, true, S3));
    assertNull(select(CloudType.onprem, false, GCS, S3));
    assertNull(select(CloudType.kubernetes, false, GCS, S3));
    assertNull(select(CloudType.azu, false, GCS, S3));
    // A detected cloud with no direction to a target is skipped: on-prem providers span clouds.
    assertNull(select(CloudType.oci, false, S3));
    assertNull(select(CloudType.aws, false, OCI));
    assertNull(select(CloudType.gcp, false, OCI));
    assertNull(ManageCloudFederation.selectTarget("node-1", CloudType.aws, false, null));
    assertNull(select(CloudType.aws, false));
    assertNull(select(CloudType.oci, true));
    assertNull(select(CloudType.gcp, false, NO_ROLE));
    assertNull(select(CloudType.gcp, false, null, NO_ROLE));
  }

  @Test
  public void testFailsRatherThanGuessOrLeaveANodeWithoutCredentials() {
    // A provider that names the node's cloud can never serve an unsupported target.
    assertFails("cannot federate to [aws]", CloudType.oci, true, S3);
    assertFails("cannot federate to [aws]", CloudType.oci, true, S3, GCS);
    assertFails("cannot federate to [oci]", CloudType.aws, true, OCI, GCS);
    assertFails("node-1: the cloud it runs on could not be determined", null, false, GCS, S3);
    assertFails(
        "more than one federated target it can use (gcp, gcp)", CloudType.aws, false, GCS, GCS);
  }
}
