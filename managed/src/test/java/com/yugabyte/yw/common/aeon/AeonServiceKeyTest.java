// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.aeon;

import static org.hamcrest.MatcherAssert.assertThat;
import static org.hamcrest.Matchers.containsString;
import static org.hamcrest.Matchers.equalTo;
import static org.junit.Assert.assertThrows;

import com.fasterxml.jackson.databind.node.ObjectNode;
import java.util.UUID;
import org.junit.Test;
import play.libs.Json;

public class AeonServiceKeyTest {

  private final UUID account = UUID.randomUUID();
  private final UUID project = UUID.randomUUID();
  private final UUID integration = UUID.randomUUID();

  @Test
  public void testReadsTheAccountProjectAndIntegration() {
    AeonServiceKey key =
        AeonServiceKey.parse(AeonTestTokens.serviceKey(account, project, integration));

    assertThat(key, equalTo(new AeonServiceKey(account, project, integration)));
  }

  @Test
  public void testSurroundingWhitespaceFromAPasteIsIgnored() {
    AeonServiceKey key =
        AeonServiceKey.parse(
            "  " + AeonTestTokens.serviceKey(account, project, integration) + "\n");

    assertThat(key.integrationId(), equalTo(integration));
  }

  /** An account's ordinary API key names no project or integration, so YBA cannot use it. */
  @Test
  public void testAnApiKeyWithoutAnIntegrationIsRefused() {
    ObjectNode claims = Json.newObject();
    claims.put("accountId", account.toString());

    IllegalArgumentException e =
        assertThrows(
            IllegalArgumentException.class,
            () -> AeonServiceKey.parse(AeonTestTokens.token(claims)));

    assertThat(e.getMessage(), containsString("YugabyteDB Anywhere integration"));
  }

  @Test
  public void testAnotherKindOfIntegrationIsRefused() {
    ObjectNode claims = Json.newObject();
    claims.put("accountId", account.toString());
    claims.put("projectId", project.toString());
    claims.put("integrationType", "SOMETHING_ELSE");
    claims.put("integrationId", integration.toString());

    assertThrows(
        IllegalArgumentException.class, () -> AeonServiceKey.parse(AeonTestTokens.token(claims)));
  }

  /** The list YBM's first drafts used; no released YBM writes it. */
  @Test
  public void testTheOldIntegrationListIsNotRead() {
    ObjectNode claims = Json.newObject();
    claims.put("accountId", account.toString());
    claims.put("projectId", project.toString());
    claims.putArray("integrations").add("YBA_INTEGRATION:" + integration);

    assertThrows(
        IllegalArgumentException.class, () -> AeonServiceKey.parse(AeonTestTokens.token(claims)));
  }

  @Test
  public void testSomethingThatIsNotATokenIsRefused() {
    for (String notAToken : new String[] {"", "abc", "a.b.c", "a.%%%.c"}) {
      IllegalArgumentException e =
          assertThrows(IllegalArgumentException.class, () -> AeonServiceKey.parse(notAToken));
      assertThat(e.getMessage(), containsString("not a YugabyteDB Aeon service key"));
    }
  }
}
