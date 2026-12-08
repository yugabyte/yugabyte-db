// Copyright (c) YugabyteDB, Inc.

package api.v2.utils;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertSame;
import static org.junit.Assert.assertTrue;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import org.junit.Test;
import play.libs.Json;

public class ApiControllerUtilsTest {

  @Test
  public void testWithAuditParamUnsetKeepsPayload() {
    ObjectNode body = Json.newObject().put("version", "1.0");
    assertSame(body, ApiControllerUtils.withAuditParam(body, "run_only_prechecks", null));
  }

  @Test
  public void testWithAuditParamFalseKeepsPayload() {
    ObjectNode body = Json.newObject().put("version", "1.0");
    assertSame(body, ApiControllerUtils.withAuditParam(body, "run_only_prechecks", false));
  }

  @Test
  public void testWithAuditParamKeepsBodyFieldOfSameName() {
    ObjectNode body = Json.newObject().put("run_only_prechecks", false);
    JsonNode payload = ApiControllerUtils.withAuditParam(body, "run_only_prechecks", true);
    assertFalse(payload.get("run_only_prechecks").asBoolean());
    assertTrue(payload.get("query_params").get("run_only_prechecks").asBoolean());
    // The request's parsed body is not modified.
    assertFalse(body.has("query_params"));
  }

  @Test
  public void testWithAuditParamWithoutBody() {
    JsonNode payload = ApiControllerUtils.withAuditParam(null, "run_only_prechecks", true);
    assertEquals(Json.parse("{\"query_params\":{\"run_only_prechecks\":true}}"), payload);
  }

  @Test
  public void testWithAuditParamNonObjectBody() {
    JsonNode body = Json.parse("[1,2]");
    JsonNode payload = ApiControllerUtils.withAuditParam(body, "run_only_prechecks", true);
    assertEquals(body, payload.get("body"));
    assertTrue(payload.get("query_params").get("run_only_prechecks").asBoolean());
  }

  @Test
  public void testWithAuditParamMultipleParams() {
    JsonNode payload = ApiControllerUtils.withAuditParam(null, "a", true);
    payload = ApiControllerUtils.withAuditParam(payload, "b", "x");
    assertEquals(Json.parse("{\"a\":true,\"b\":\"x\"}"), payload.get("query_params"));
  }
}
