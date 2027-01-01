// Copyright (c) YugabyteDB, Inc.

package api.v2.handlers;

import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.NOT_FOUND;

import api.v2.mappers.ProviderValidationMapper;
import api.v2.models.AwsProviderNetworkRegion;
import api.v2.models.AwsProviderNetworkSpec;
import api.v2.models.AwsProviderNetworkZone;
import api.v2.models.AzuProviderNetworkRegion;
import api.v2.models.AzuProviderNetworkSpec;
import api.v2.models.AzuProviderNetworkZone;
import api.v2.models.GcpProviderNetworkRegion;
import api.v2.models.GcpProviderNetworkSpec;
import api.v2.models.ProviderNetworkSpec;
import api.v2.models.ProviderValidation;
import api.v2.models.ProviderValidationInfo;
import api.v2.models.ProviderValidationPorts;
import api.v2.models.ProviderValidationSpec;
import api.v2.models.ProviderValidationState;
import api.v2.models.YBATask;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.google.inject.Inject;
import com.google.inject.Singleton;
import com.yugabyte.yw.cloud.network.ProviderNetworkFinding;
import com.yugabyte.yw.cloud.network.ProviderNetworkFinding.Check;
import com.yugabyte.yw.commissioner.Commissioner;
import com.yugabyte.yw.commissioner.tasks.ValidateProvider;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.helpers.TaskType;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.function.Function;
import org.apache.commons.lang3.StringUtils;
import play.libs.Json;

/**
 * The v2 validate-only provider API. validateProvider checks the spec on the request and submits a
 * {@link ValidateProvider} task, which calls the cloud and saves nothing; the validation's UUID is
 * the task's. getProviderValidation reads the task's state and the result it keeps in its params.
 */
@Singleton
public class ProviderValidationHandler {

  public static final String SPEC_INVALID = "PROVIDER_SPEC_INVALID";

  private final Commissioner commissioner;

  @Inject
  public ProviderValidationHandler(Commissioner commissioner) {
    this.commissioner = commissioner;
  }

  public YBATask validateProvider(UUID cUUID, ProviderValidationSpec spec) {
    Customer customer = Customer.getOrNotFound(cUUID);
    checkSpec(spec);
    ValidateProvider.Params params = new ValidateProvider.Params();
    params.customerUUID = cUUID;
    params.spec = Json.toJson(spec);
    UUID taskUUID = commissioner.submit(TaskType.ValidateProvider, params);
    // The validation has no resource of its own: its UUID is the task's.
    CustomerTask.create(
        customer,
        taskUUID,
        taskUUID,
        CustomerTask.TargetType.Provider,
        CustomerTask.TaskType.Validate,
        ProviderValidationMapper.PROVIDER_NAME);
    return new YBATask().taskUuid(taskUUID);
  }

  public ProviderValidation getProviderValidation(UUID cUUID, UUID vUUID) {
    Customer.getOrNotFound(cUUID);
    CustomerTask customerTask = CustomerTask.findByTaskUUID(vUUID);
    TaskInfo taskInfo = TaskInfo.maybeGet(vUUID).orElse(null);
    if (customerTask == null
        || !cUUID.equals(customerTask.getCustomerUUID())
        || taskInfo == null
        || taskInfo.getTaskType() != TaskType.ValidateProvider) {
      throw new PlatformServiceException(
          NOT_FOUND, "No provider validation " + vUUID + " for customer " + cUUID);
    }
    ValidateProvider.Params params =
        Json.fromJson(taskInfo.getTaskParams(), ValidateProvider.Params.class);
    ProviderValidationInfo info = new ProviderValidationInfo().uuid(vUUID);
    info.setErrors(new ArrayList<>());
    info.setWarnings(new ArrayList<>());
    switch (taskInfo.getTaskState()) {
      case Success:
        info.setState(ProviderValidationState.ProviderValidationStatePassed);
        break;
      case Failure:
      case Aborted:
      case Abort:
      case Unknown:
        info.setState(ProviderValidationState.ProviderValidationStateFailed);
        break;
      default:
        info.setState(ProviderValidationState.ProviderValidationStateRunning);
    }
    if (params.result != null) {
      info.setErrors(ProviderValidationMapper.toV2Errors(params.result.errors));
      info.setWarnings(params.result.warnings);
    } else if (info.getState() == ProviderValidationState.ProviderValidationStateFailed) {
      // The task ended before the checks did, e.g. on a YBA restart.
      info.addErrorsItem(
          ProviderValidationMapper.toV2Error(
              new ProviderNetworkFinding(
                  "",
                  Check.INTERNAL,
                  StringUtils.defaultIfEmpty(
                      taskInfo.getErrorMessage(), "The validation did not finish"))));
    }
    ProviderValidationSpec spec = Json.fromJson(params.spec, ProviderValidationSpec.class);
    return new ProviderValidation().spec(spec).info(info);
  }

  /**
   * The checks that need no cloud: regions and zones listed once, ports in range. A failure is a
   * 400 PROVIDER_SPEC_INVALID, with error.errors listing the failures by field.
   */
  static void checkSpec(ProviderValidationSpec spec) {
    Map<String, List<String>> errors = new LinkedHashMap<>();
    ProviderNetworkSpec network = spec.getNetwork();
    if (network == null) {
      errors.computeIfAbsent("network", k -> new ArrayList<>()).add("network is required");
    } else if (network instanceof AwsProviderNetworkSpec aws) {
      checkRegions(errors, aws.getRegions(), AwsProviderNetworkRegion::getCode);
      Set<String> zones = new HashSet<>();
      for (int i = 0; i < size(aws.getRegions()); i++) {
        AwsProviderNetworkRegion region = aws.getRegions().get(i);
        if (region.getSecurityGroupIds() == null
            || region.getSecurityGroupIds().stream().anyMatch(StringUtils::isBlank)) {
          add(errors, regionField(i) + ".security_group_ids", "A security group ID is blank");
        }
        List<AwsProviderNetworkZone> regionZones = region.getZones();
        for (int j = 0; j < size(regionZones); j++) {
          AwsProviderNetworkZone zone = regionZones.get(j);
          checkZone(errors, zones, regionField(i) + ".zones[" + j + "]", zone.getCode());
          if (StringUtils.isBlank(zone.getSubnetId())) {
            add(errors, regionField(i) + ".zones[" + j + "].subnet_id", "subnet_id is required");
          }
        }
      }
    } else if (network instanceof GcpProviderNetworkSpec gcp) {
      checkRegions(errors, gcp.getRegions(), GcpProviderNetworkRegion::getCode);
      for (int i = 0; i < size(gcp.getRegions()); i++) {
        if (StringUtils.isBlank(gcp.getRegions().get(i).getSubnet())) {
          add(errors, regionField(i) + ".subnet", "subnet is required");
        }
      }
    } else if (network instanceof AzuProviderNetworkSpec azu) {
      checkRegions(errors, azu.getRegions(), AzuProviderNetworkRegion::getCode);
      Set<String> zones = new HashSet<>();
      for (int i = 0; i < size(azu.getRegions()); i++) {
        List<AzuProviderNetworkZone> regionZones = azu.getRegions().get(i).getZones();
        for (int j = 0; j < size(regionZones); j++) {
          AzuProviderNetworkZone zone = regionZones.get(j);
          checkZone(errors, zones, regionField(i) + ".zones[" + j + "]", zone.getCode());
          if (StringUtils.isBlank(zone.getSubnet())) {
            add(errors, regionField(i) + ".zones[" + j + "].subnet", "subnet is required");
          }
        }
      }
    }
    checkPorts(errors, spec.getPorts());
    if (!errors.isEmpty()) {
      ObjectNode errorsJson = Json.newObject();
      errors.forEach((field, messages) -> messages.forEach(errorsJson.withArray(field)::add));
      Map.Entry<String, List<String>> first = errors.entrySet().iterator().next();
      ObjectNode error = Json.newObject();
      error.put("code", SPEC_INVALID);
      error.put("message", first.getKey() + ": " + first.getValue().get(0));
      error.set("errors", errorsJson);
      throw new PlatformServiceException(BAD_REQUEST, error);
    }
  }

  private static <R> void checkRegions(
      Map<String, List<String>> errors, List<R> regions, Function<R, String> code) {
    if (regions == null || regions.isEmpty()) {
      add(errors, "network.regions", "At least one region is required");
      return;
    }
    Set<String> seen = new HashSet<>();
    for (int i = 0; i < regions.size(); i++) {
      String c = code.apply(regions.get(i));
      if (StringUtils.isBlank(c)) {
        add(errors, regionField(i) + ".code", "code is required");
      } else if (!seen.add(c)) {
        add(errors, regionField(i) + ".code", "Region " + c + " is listed more than once");
      }
    }
  }

  private static void checkZone(
      Map<String, List<String>> errors, Set<String> seen, String field, String code) {
    if (StringUtils.isBlank(code)) {
      add(errors, field + ".code", "code is required");
    } else if (!seen.add(code)) {
      add(errors, field + ".code", "Zone " + code + " is listed more than once");
    }
  }

  private static void checkPorts(Map<String, List<String>> errors, ProviderValidationPorts ports) {
    if (ports == null) {
      return;
    }
    Map<String, Integer> byName = new LinkedHashMap<>();
    byName.put("ssh", ports.getSsh());
    byName.put("node_agent", ports.getNodeAgent());
    byName.put("master_rpc", ports.getMasterRpc());
    byName.put("tserver_rpc", ports.getTserverRpc());
    byName.put("ysql", ports.getYsql());
    byName.put("ycql", ports.getYcql());
    byName.forEach(
        (name, port) -> {
          if (port != null && (port < 1 || port > 65535)) {
            add(errors, "ports." + name, "A port is from 1 to 65535");
          }
        });
  }

  private static String regionField(int index) {
    return "network.regions[" + index + "]";
  }

  private static int size(List<?> list) {
    return list == null ? 0 : list.size();
  }

  private static void add(Map<String, List<String>> errors, String field, String message) {
    errors.computeIfAbsent(field, k -> new ArrayList<>()).add(message);
  }
}
