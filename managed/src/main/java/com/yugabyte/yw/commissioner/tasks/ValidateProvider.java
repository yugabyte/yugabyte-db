// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import api.v2.handlers.ProviderValidationErrors;
import api.v2.mappers.ProviderValidationMapper;
import api.v2.models.ProviderValidationSpec;
import com.fasterxml.jackson.databind.JsonNode;
import com.google.inject.Inject;
import com.yugabyte.yw.cloud.CloudAPI;
import com.yugabyte.yw.cloud.network.NetworkPorts;
import com.yugabyte.yw.cloud.network.ProviderNetworkFinding;
import com.yugabyte.yw.cloud.network.ProviderNetworkFinding.Check;
import com.yugabyte.yw.cloud.network.ProviderNetworkValidator;
import com.yugabyte.yw.commissioner.AbstractTaskBase;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.TaskExecutionException;
import com.yugabyte.yw.forms.AbstractTaskParams;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.helpers.YBAError.Code;
import com.yugabyte.yw.models.helpers.provider.ProviderValidator;
import java.util.ArrayList;
import java.util.List;
import java.util.UUID;
import lombok.extern.slf4j.Slf4j;
import play.libs.Json;

/**
 * Validates a provider's network for the v2 validate-only provider API, and saves nothing. It runs
 * the checks of the v1 provider create with validate=true (the cloud's credentials check and
 * provider validator), and the network checks of {@link ProviderNetworkValidator}. They call the
 * cloud, which is why they run in a task rather than on the request.
 *
 * <p>The result, with an error for each spec field, is kept in the task params ({@link
 * Params#result}), which the v2 getProviderValidation reads. The task fails when there is an error.
 * The spec has no secrets: YBA reaches the cloud with the YBA host's identity.
 */
@Slf4j
public class ValidateProvider extends AbstractTaskBase {

  private final ProviderValidator providerValidator;
  private final ProviderNetworkValidator networkValidator;
  private final CloudAPI.Factory cloudAPIFactory;

  @Inject
  public ValidateProvider(
      BaseTaskDependencies baseTaskDependencies,
      ProviderValidator providerValidator,
      ProviderNetworkValidator networkValidator,
      CloudAPI.Factory cloudAPIFactory) {
    super(baseTaskDependencies);
    this.providerValidator = providerValidator;
    this.networkValidator = networkValidator;
    this.cloudAPIFactory = cloudAPIFactory;
  }

  public static class Params extends AbstractTaskParams {
    public UUID customerUUID;

    // The v2 ProviderValidationSpec, as JSON.
    public JsonNode spec;

    // Set when the checks have run.
    public Result result;
  }

  /** The result of the checks. */
  public static class Result {
    public List<ProviderNetworkFinding> errors = new ArrayList<>();
    public List<String> warnings = new ArrayList<>();
  }

  public Params params() {
    return (Params) taskParams;
  }

  @Override
  public void run() {
    ProviderValidationSpec spec = Json.fromJson(params().spec, ProviderValidationSpec.class);
    Result result = new Result();
    try {
      check(spec, result);
    } catch (RuntimeException e) {
      log.error("Provider validation failed to run", e);
      result.errors.add(
          new ProviderNetworkFinding(
              "", Check.INTERNAL, "The validation failed to run: " + e.getMessage()));
    }
    params().result = result;
    saveResult();
    if (!result.errors.isEmpty()) {
      ProviderNetworkFinding first = result.errors.get(0);
      throw new TaskExecutionException(
          Code.INTERNAL_ERROR,
          String.format(
              "PROVIDER_VALIDATION_FAILED: %d check(s) failed, the first: %s%s. Read them all"
                  + " with getProviderValidation.",
              result.errors.size(),
              first.field().isEmpty() ? "" : first.field() + ": ",
              first.message()));
    }
  }

  /**
   * Saves the params, with the result, in task_info, through the running task's TaskInfo: the
   * executor writes that bean again when the task ends.
   */
  void saveResult() {
    getRunnableTask().setTaskParams(Json.toJson(params()));
  }

  private void check(ProviderValidationSpec spec, Result result) {
    NetworkPorts ports = ProviderValidationMapper.toNetworkPorts(spec.getPorts());
    Provider provider =
        ProviderValidationMapper.toV1Provider(
            params().customerUUID, spec.getNetwork(), ports.ssh());
    // As the v1 create does before it validates.
    CloudAPI cloudAPI = cloudAPIFactory.get(provider.getCode());
    if (cloudAPI != null) {
      String credsError = null;
      try {
        if (!cloudAPI.isValidCreds(provider)) {
          credsError =
              String.format(
                  "The identity of the YBA host has no access to %s, or YBA could not use it",
                  provider.getCode().toUpperCase());
        }
      } catch (PlatformServiceException e) {
        credsError = e.getUserVisibleMessage();
      }
      if (credsError != null) {
        // The other checks would fail the same way.
        result.errors.add(new ProviderNetworkFinding("", Check.PROVIDER, credsError));
        return;
      }
    }
    try {
      providerValidator.validate(provider, null /* existing provider */);
    } catch (PlatformServiceException e) {
      boolean internal = e.getHttpStatus() >= 500;
      for (ProviderNetworkFinding finding : ProviderValidationErrors.fromV1(e, spec.getNetwork())) {
        result.errors.add(
            internal
                ? new ProviderNetworkFinding(finding.field(), Check.INTERNAL, finding.message())
                : finding);
      }
    }
    result.errors.addAll(networkValidator.validate(provider, ports, result.warnings));
  }
}
