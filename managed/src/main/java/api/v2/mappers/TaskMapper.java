// Copyright (c) YugabyteDB, Inc.

package api.v2.mappers;

import api.v2.models.ExportType;
import api.v2.models.Task;
import api.v2.models.TaskDetails;
import api.v2.models.TaskInfo;
import api.v2.models.TaskSubtaskGroupDetails;
import api.v2.models.TaskVersionNumbers;
import com.fasterxml.jackson.core.type.TypeReference;
import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.ObjectMapper;
import com.yugabyte.yw.forms.CustomerTaskFormData;
import com.yugabyte.yw.models.helpers.exporters.audit.AuditLogConfig;
import com.yugabyte.yw.models.helpers.exporters.metrics.MetricsExportConfig;
import com.yugabyte.yw.models.helpers.exporters.query.QueryLogConfig;
import java.util.ArrayList;
import java.util.List;
import org.mapstruct.AfterMapping;
import org.mapstruct.Mapper;
import org.mapstruct.Mapping;
import org.mapstruct.MappingTarget;
import org.mapstruct.factory.Mappers;

@Mapper(config = CentralConfig.class, uses = DateTimeMapper.class)
public interface TaskMapper {

  TaskMapper INSTANCE = Mappers.getMapper(TaskMapper.class);

  @Mapping(target = "info", source = ".")
  Task toTask(CustomerTaskFormData source);

  @Mapping(target = "uuid", source = "id")
  @Mapping(target = "targetUuid", source = "targetUUID")
  @Mapping(target = "originalTaskUuid", source = "originalTaskUUID")
  @Mapping(target = "details", ignore = true)
  TaskInfo toTaskInfo(CustomerTaskFormData source);

  @AfterMapping
  default void mapDetails(@MappingTarget TaskInfo target, CustomerTaskFormData source) {
    target.setDetails(toTaskDetails(source.details));
  }

  private boolean hasRawJson(JsonNode node, String key) {
    return node.has(key) && !node.get(key).isNull();
  }

  /**
   * Maps internal commissioner task-status JSON (camelCase keys) to v2 {@link TaskDetails}
   * (snake_case API fields with {@code @JsonAlias} for deserialization). Telemetry configs go
   * through the server classes and {@link UserIntentMapper}, as in the GET universe API.
   */
  default TaskDetails toTaskDetails(JsonNode node) {
    if (node == null || node.isNull()) {
      return null;
    }

    ObjectMapper mapper = LenientEnumMapper.get();
    TaskDetails details = new TaskDetails();

    if (hasRawJson(node, "taskDetails")) {
      List<TaskSubtaskGroupDetails> groups =
          mapper.convertValue(node.get("taskDetails"), new TypeReference<>() {});
      details.setTaskDetails(groups);
    }

    if (hasRawJson(node, "versionNumbers")) {
      details.setVersionNumbers(
          mapper.convertValue(node.get("versionNumbers"), TaskVersionNumbers.class));
    }

    if (hasRawJson(node, "softwareUpgradeProgress")) {
      details.setSoftwareUpgradeProgress(
          mapper.convertValue(
              node.get("softwareUpgradeProgress"), api.v2.models.SoftwareUpgradeProgress.class));
    }

    if (hasRawJson(node, "auditLogConfig")) {
      details.setAuditLogConfig(
          UserIntentMapper.INSTANCE.toV2AuditLogConfig(
              mapper.convertValue(node.get("auditLogConfig"), AuditLogConfig.class)));
    }

    if (hasRawJson(node, "queryLogConfig")) {
      details.setQueryLogConfig(
          UserIntentMapper.INSTANCE.toV2QueryLogConfig(
              mapper.convertValue(node.get("queryLogConfig"), QueryLogConfig.class)));
    }

    if (hasRawJson(node, "metricsExportConfig")) {
      details.setMetricsExportConfig(
          UserIntentMapper.INSTANCE.toV2MetricsExportConfig(
              mapper.convertValue(node.get("metricsExportConfig"), MetricsExportConfig.class)));
    }

    if (hasRawJson(node, "modifiedExportTypes")) {
      details.setModifiedExportTypes(publicExportTypes(node.get("modifiedExportTypes")));
    }

    return details;
  }

  // The v2 enum has only the public export types. Internal log types are left out, so that
  // clients generated from the public spec can parse the response.
  private static List<ExportType> publicExportTypes(JsonNode node) {
    List<ExportType> types = new ArrayList<>();
    for (JsonNode value : node) {
      for (ExportType type : ExportType.values()) {
        if (type.toString().equals(value.asText())) {
          types.add(type);
        }
      }
    }
    return types;
  }
}
