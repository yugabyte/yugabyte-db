package com.yugabyte.yw.common.kms.util;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.ArgumentMatchers.isNull;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.when;

import com.fasterxml.jackson.databind.node.ArrayNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.PlatformServiceException;
import java.time.Instant;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.MockedStatic;
import org.mockito.Mockito;
import org.mockito.junit.MockitoJUnitRunner;
import play.libs.Json;
import software.amazon.awssdk.awscore.exception.AwsErrorDetails;
import software.amazon.awssdk.services.kms.KmsClient;
import software.amazon.awssdk.services.kms.model.DescribeKeyRequest;
import software.amazon.awssdk.services.kms.model.DescribeKeyResponse;
import software.amazon.awssdk.services.kms.model.KeyMetadata;
import software.amazon.awssdk.services.kms.model.KeyState;
import software.amazon.awssdk.services.kms.model.KmsException;
import software.amazon.awssdk.services.kms.model.NotFoundException;

@RunWith(MockitoJUnitRunner.class)
public class AwsEARServiceUtilTest extends FakeDBApplication {
  private static final String CMK_ID = "fake-cmk-id";

  @Test
  public void testGetPolicyBase() {
    assertNotNull(AwsEARServiceUtil.getPolicyBase());
  }

  @Test
  public void testBindParamsToPolicy() {
    String userArn = "test_user_arn";
    String rootArn = "test_root_arn";
    ObjectNode policy =
        AwsEARServiceUtil.bindParamsToPolicyBase(
            AwsEARServiceUtil.getPolicyBase(), userArn, rootArn);
    ArrayNode statements = (ArrayNode) policy.get("Statement");
    assertEquals(statements.get(0).get("Principal").get("AWS").asText(), rootArn);
    assertEquals(statements.get(1).get("Principal").get("AWS").asText(), userArn);
  }

  @Test
  public void testUnusableKeyStateMessage() {
    assertNull(message(KeyState.ENABLED));
    assertNull(message(KeyState.CREATING));
    assertNull(message(KeyState.UPDATING));
    assertNull(AwsEARServiceUtil.getUnusableKeyStateMessage(CMK_ID, null));

    String pendingDeletion =
        AwsEARServiceUtil.getUnusableKeyStateMessage(
            CMK_ID,
            KeyMetadata.builder()
                .keyState(KeyState.PENDING_DELETION)
                .deletionDate(Instant.parse("2027-01-01T00:00:00Z"))
                .build());
    assertTrue(pendingDeletion, pendingDeletion.contains("PendingDeletion"));
    assertTrue(pendingDeletion, pendingDeletion.contains("2027-01-01T00:00:00Z"));
    assertTrue(pendingDeletion, pendingDeletion.contains(CMK_ID));

    assertTrue(message(KeyState.PENDING_REPLICA_DELETION).contains("PendingReplicaDeletion"));
    assertTrue(message(KeyState.DISABLED).contains("is disabled"));
    assertTrue(message(KeyState.PENDING_IMPORT).contains("PendingImport"));
    assertTrue(message(KeyState.UNAVAILABLE).contains("Unavailable"));
  }

  @Test
  public void testValidateKeyIsUsable() {
    ObjectNode authConfig = Json.newObject();
    KmsClient client = mock(KmsClient.class);
    try (MockedStatic<AwsEARServiceUtil> util =
        Mockito.mockStatic(AwsEARServiceUtil.class, Mockito.CALLS_REAL_METHODS)) {
      util.when(() -> AwsEARServiceUtil.getKMSClient(isNull(), eq(authConfig))).thenReturn(client);

      // An enabled key passes.
      when(client.describeKey(any(DescribeKeyRequest.class)))
          .thenReturn(describe(KeyState.ENABLED));
      AwsEARServiceUtil.validateKeyIsUsable(authConfig, CMK_ID, true);

      // A key pending deletion fails with a 400 and a readable message.
      when(client.describeKey(any(DescribeKeyRequest.class)))
          .thenReturn(describe(KeyState.PENDING_DELETION));
      PlatformServiceException e =
          assertThrows(
              PlatformServiceException.class,
              () -> AwsEARServiceUtil.validateKeyIsUsable(authConfig, CMK_ID, false));
      assertEquals(400, e.getHttpStatus());
      assertTrue(e.getMessage(), e.getMessage().contains("PendingDeletion"));

      // A missing key fails whatever failOnDescribeError says.
      when(client.describeKey(any(DescribeKeyRequest.class)))
          .thenThrow(NotFoundException.builder().message("not found").build());
      e =
          assertThrows(
              PlatformServiceException.class,
              () -> AwsEARServiceUtil.validateKeyIsUsable(authConfig, CMK_ID, false));
      assertTrue(e.getMessage(), e.getMessage().contains("was not found"));
    }
  }

  @Test
  public void testValidateKeyIsUsableDescribeError() {
    ObjectNode authConfig = Json.newObject();
    KmsClient client = mock(KmsClient.class);
    KmsException accessDenied =
        (KmsException)
            KmsException.builder()
                .awsErrorDetails(
                    AwsErrorDetails.builder().errorCode("AccessDeniedException").build())
                .statusCode(400)
                .build();
    when(client.describeKey(any(DescribeKeyRequest.class))).thenThrow(accessDenied);
    try (MockedStatic<AwsEARServiceUtil> util =
        Mockito.mockStatic(AwsEARServiceUtil.class, Mockito.CALLS_REAL_METHODS)) {
      util.when(() -> AwsEARServiceUtil.getKMSClient(isNull(), eq(authConfig))).thenReturn(client);

      // Before creating a universe key, not being able to describe the key does not block.
      AwsEARServiceUtil.validateKeyIsUsable(authConfig, CMK_ID, false);
      // On refresh it does, as before.
      assertThrows(
          KmsException.class,
          () -> AwsEARServiceUtil.validateKeyIsUsable(authConfig, CMK_ID, true));
    }
  }

  private static String message(KeyState state) {
    return AwsEARServiceUtil.getUnusableKeyStateMessage(
        CMK_ID, KeyMetadata.builder().keyState(state).build());
  }

  private static DescribeKeyResponse describe(KeyState state) {
    return DescribeKeyResponse.builder()
        .keyMetadata(KeyMetadata.builder().keyId(CMK_ID).keyState(state).build())
        .build();
  }
}
