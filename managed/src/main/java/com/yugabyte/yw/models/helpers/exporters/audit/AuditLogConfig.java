package com.yugabyte.yw.models.helpers.exporters.audit;

import static io.swagger.annotations.ApiModelProperty.AccessMode.READ_WRITE;
import static play.mvc.Http.Status.BAD_REQUEST;

import com.yugabyte.yw.common.PlatformServiceException;
import io.swagger.annotations.ApiModel;
import io.swagger.annotations.ApiModelProperty;
import java.util.List;
import java.util.Objects;
import javax.validation.constraints.NotNull;
import lombok.Data;
import org.apache.commons.collections4.CollectionUtils;

@Data
@ApiModel(description = "Audit Log Configuration")
public class AuditLogConfig {

  @ApiModelProperty(value = "YSQL audit config", accessMode = READ_WRITE)
  private YSQLAuditConfig ysqlAuditConfig;

  @ApiModelProperty(value = "YCQL audit config", accessMode = READ_WRITE)
  private YCQLAuditConfig ycqlAuditConfig;

  @NotNull
  @ApiModelProperty(value = "Universe logs exporter config", accessMode = READ_WRITE)
  private List<UniverseLogsExporterConfig> universeLogsExporterConfig;

  @ApiModelProperty(value = "Universe logs export active", accessMode = READ_WRITE)
  private boolean exportActive = true;

  /**
   * Keeps {@link #exportActive} consistent with the exporter list: export can only be active when
   * at least one exporter is configured. {@code exportActive} is a stored flag (unlike metrics,
   * whose isExportActive() is computed), so without this it can default/persist to true with an
   * empty list and the UI shows "export active" with no exporters. Idempotent; call before
   * persisting.
   */
  public void normalizeExportActive() {
    if (CollectionUtils.isEmpty(universeLogsExporterConfig)) {
      exportActive = false;
    }
  }

  /**
   * Rejects setting a YSQL or YCQL audit log retention period on a Kubernetes universe. Retention
   * is applied by the node agent's log purge script, which pods don't run. A period equal to the
   * stored one passes, so a value accepted before this check doesn't block other audit changes.
   *
   * @param current the stored config, or null for a new universe
   */
  public static void checkLogRetentionSupported(
      AuditLogConfig requested, AuditLogConfig current, boolean kubernetes) {
    if (!kubernetes || requested == null) {
      return;
    }
    if (setsNewRetention(ysqlRetentionDays(requested), ysqlRetentionDays(current))
        || setsNewRetention(ycqlRetentionDays(requested), ycqlRetentionDays(current))) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Audit log retention is not supported for Kubernetes universes.");
    }
  }

  private static boolean setsNewRetention(int requested, int current) {
    return requested > 0 && requested != current;
  }

  private static int ysqlRetentionDays(AuditLogConfig config) {
    return config == null || config.ysqlAuditConfig == null
        ? 0
        : Objects.requireNonNullElse(config.ysqlAuditConfig.getLogRetentionDays(), 0);
  }

  private static int ycqlRetentionDays(AuditLogConfig config) {
    return config == null || config.ycqlAuditConfig == null
        ? 0
        : Objects.requireNonNullElse(config.ycqlAuditConfig.getLogRetentionDays(), 0);
  }
}
