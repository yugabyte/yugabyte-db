/*
 * Copyright 2024 YugabyteDB, Inc. and Contributors
 *
 * Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
 * may not use this file except in compliance with the License. You
 * may obtain a copy of the License at
 *
 * http://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt
 */
package api.v2.utils;

import com.fasterxml.jackson.core.JsonProcessingException;
import com.fasterxml.jackson.databind.DeserializationFeature;
import com.fasterxml.jackson.databind.JsonDeserializer;
import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.ObjectMapper;
import com.fasterxml.jackson.databind.SerializationFeature;
import com.fasterxml.jackson.databind.module.SimpleModule;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.RedactingService;
import com.yugabyte.yw.common.RedactingService.RedactionTarget;
import com.yugabyte.yw.common.audit.AuditService;
import com.yugabyte.yw.common.idempotency.IdempotencyService;
import com.yugabyte.yw.models.helpers.CommonUtils;
import jakarta.inject.Inject;
import lombok.extern.slf4j.Slf4j;
import play.libs.Json;
import play.mvc.Http;
import play.mvc.Result;

@Slf4j
public class ApiControllerUtils {
  private final AuditService auditService;

  // Field-injected so that the generated *ImpInterface constructors, and every controller
  // implementation calling them, stay unchanged.
  @Inject private IdempotencyService idempotencyService;

  @Inject
  public ApiControllerUtils(AuditService auditService) {
    this.auditService = auditService;
  }

  /**
   * Runs an operation marked {@code x-yba-api-idempotent} in the spec, honouring the request's
   * {@code Idempotency-Key} header. Called by the generated code.
   */
  protected Result idempotent(Http.Request request, IdempotencyService.ResultSupplier operation)
      throws Exception {
    if (idempotencyService == null) {
      // A controller implementation built by hand in a unit test, outside Guice.
      return operation.get();
    }
    return idempotencyService.execute(request, operation);
  }

  public static final String AUDIT_QUERY_PARAMS_FIELD = "query_params";

  /**
   * Returns the audit payload with a query parameter marked {@code x-yba-api-audit-param} added
   * under {@value #AUDIT_QUERY_PARAMS_FIELD}. Called by the generated code. A null or false value
   * is left out, so a boolean flag shows up only on requests that turned it on, not on every
   * request that got the spec default. Query parameters go in their own object because a body field
   * can share the name (UniverseSoftwareUpgradeStart has a deprecated run_only_prechecks). The
   * request's parsed body is never modified.
   */
  public static JsonNode withAuditParam(JsonNode payload, String name, Object value) {
    if (value == null || Boolean.FALSE.equals(value)) {
      return payload;
    }
    ObjectNode result;
    if (payload == null || payload.isNull() || payload.isMissingNode()) {
      result = Json.newObject();
    } else if (payload instanceof ObjectNode objectPayload) {
      result = objectPayload.deepCopy();
    } else {
      result = Json.newObject();
      result.set("body", payload);
    }
    JsonNode existing = result.get(AUDIT_QUERY_PARAMS_FIELD);
    ObjectNode queryParams =
        existing instanceof ObjectNode existingParams ? existingParams : Json.newObject();
    queryParams.set(name, Json.toJson(value));
    result.set(AUDIT_QUERY_PARAMS_FIELD, queryParams);
    return result;
  }

  protected ObjectMapper mapper =
      Json.mapper()
          .copy()
          .configure(DeserializationFeature.FAIL_ON_UNKNOWN_PROPERTIES, false)
          .configure(SerializationFeature.FAIL_ON_EMPTY_BEANS, false)
          .configure(SerializationFeature.WRITE_DATES_AS_TIMESTAMPS, false);

  protected <T> void registerDeserializer(Class<T> type, JsonDeserializer<? extends T> deser) {
    SimpleModule module = new SimpleModule();
    module.addDeserializer(type, deser);
    mapper.registerModule(module);
  }

  /*
   * Convenience method to convert a given bean to a target type. Assumes the two classes are bean mappable.
   */
  protected <S, T> T convert(
      S source, Class<T> targetClassType, JsonDeserializer<? extends T> deser) {
    T target;
    try {
      if (deser != null) {
        registerDeserializer(targetClassType, deser);
      }
      target = mapper.readValue(mapper.writeValueAsString(source), targetClassType);
    } catch (Exception e) {
      log.error("Failed at creating target type", e);
      throw new PlatformServiceException(Http.Status.BAD_REQUEST, "Failed at creating target type");
    }
    return target;
  }

  protected AuditService auditService() {
    return auditService;
  }

  /**
   * A response as the v2 API returns it, with its secrets redacted the way PlatformResults.withData
   * redacts v1 responses. The generated controllers serialize responses unredacted, gflags
   * included.
   */
  public JsonNode toRedactedJson(Object response) {
    return toRedactedJson(response, RedactingService.isGFlagsSensitiveDataApiRedactionEnabled());
  }

  /**
   * @param redactGFlags whether sensitive gflag values and Kubernetes overrides are redacted too,
   *     as API responses are unless yb.api.enable_gflags_sensitive_data_redaction is off
   */
  public JsonNode toRedactedJson(Object response, boolean redactGFlags) {
    return RedactingService.filterSecretFields(
        mapper.valueToTree(response),
        RedactionTarget.APIS,
        /* ybSoftwareVersion */ null,
        /* gFlagsValidation */ null,
        redactGFlags);
  }

  /** Pretty print a json serializable object for logging, with secrets redacted. */
  protected String prettyPrint(Object obj) {
    try {
      ObjectNode objNode = CommonUtils.maskConfig((ObjectNode) Json.toJson(obj));
      JsonNode redacted = RedactingService.filterSecretFields(objNode, RedactionTarget.LOGS);
      return mapper.writerWithDefaultPrettyPrinter().writeValueAsString(redacted);
    } catch (JsonProcessingException e) {
      log.error("Failed at pretty printing object", e);
      throw new PlatformServiceException(
          Http.Status.BAD_REQUEST, "Failed at pretty printing object");
    }
  }
}
