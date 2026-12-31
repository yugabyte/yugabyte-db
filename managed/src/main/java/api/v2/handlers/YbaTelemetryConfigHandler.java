// Copyright (c) YugabyteDB, Inc.

package api.v2.handlers;

import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.NOT_FOUND;

import api.v2.mappers.YbaTelemetryConfigMapper;
import com.google.inject.Inject;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.audit.otel.YbaOtelCollectorSync;
import com.yugabyte.yw.common.export.YbaLogSource;
import com.yugabyte.yw.common.export.YbaLogsExportConfig;
import com.yugabyte.yw.models.TelemetryProvider;
import com.yugabyte.yw.models.YbaTelemetryConfig;
import com.yugabyte.yw.models.helpers.TelemetryProviderService;
import com.yugabyte.yw.models.helpers.exporters.UniverseExporterConfig;
import com.yugabyte.yw.models.helpers.telemetry.ProviderType;
import java.util.EnumSet;
import java.util.HashSet;
import java.util.Set;
import java.util.UUID;

public class YbaTelemetryConfigHandler {

  /** The others need credential files or a profile, which the collector next to YBA has none of. */
  private static final Set<ProviderType> LOG_PROVIDERS =
      EnumSet.of(ProviderType.DATA_DOG, ProviderType.SPLUNK, ProviderType.LOKI, ProviderType.OTLP);

  @Inject private TelemetryProviderService telemetryProviderService;
  @Inject private YbaOtelCollectorSync ybaOtelCollectorSync;

  public api.v2.models.YbaTelemetryConfig get() {
    YbaTelemetryConfig config = YbaTelemetryConfig.get();
    YbaLogsExportConfig logs = config.getLogsExportConfig();
    if (logs != null) {
      // Deleting a customer deletes its providers, which the sync then skips.
      logs.getExporters()
          .removeIf(exporter -> telemetryProviderService.get(exporter.getExporterUuid()) == null);
      if (logs.getExporters().isEmpty()) {
        config.setLogsExportConfig(null);
      }
    }
    return toV2(config);
  }

  /** The PA sync writes it to the collector on its next tick, on each instance of an HA pair. */
  public api.v2.models.YbaTelemetryConfig set(api.v2.models.YbaTelemetryConfig request) {
    YbaLogsExportConfig logs =
        YbaTelemetryConfigMapper.INSTANCE.toV1(request.getLogsExportConfig());
    if (logs != null) {
      validate(logs);
    }
    YbaTelemetryConfig config = YbaTelemetryConfig.get();
    config.setLogsExportConfig(logs);
    config.save();
    return toV2(config);
  }

  private void validate(YbaLogsExportConfig logs) {
    for (YbaLogSource source : logs.getSources()) {
      if (source == null || ybaOtelCollectorSync.logFile(source).isEmpty()) {
        throw new PlatformServiceException(
            BAD_REQUEST, "This YBA cannot export the logs of " + source);
      }
    }
    Set<UUID> exporters = new HashSet<>();
    for (UniverseExporterConfig exporter : logs.getExporters()) {
      if (exporter == null) {
        throw new PlatformServiceException(BAD_REQUEST, "An exporter cannot be null");
      }
      UUID uuid = exporter.getExporterUuid();
      TelemetryProvider provider = telemetryProviderService.get(uuid);
      if (provider == null) {
        throw new PlatformServiceException(NOT_FOUND, "No telemetry provider with UUID " + uuid);
      }
      ProviderType type = provider.getConfig().getType();
      if (!LOG_PROVIDERS.contains(type)) {
        throw new PlatformServiceException(
            BAD_REQUEST, "YBA's logs cannot be exported to a provider of type " + type);
      }
      if (!exporters.add(uuid)) {
        throw new PlatformServiceException(BAD_REQUEST, "Duplicate exporter " + uuid);
      }
    }
  }

  private static api.v2.models.YbaTelemetryConfig toV2(YbaTelemetryConfig config) {
    return new api.v2.models.YbaTelemetryConfig()
        .logsExportConfig(YbaTelemetryConfigMapper.INSTANCE.toV2(config.getLogsExportConfig()));
  }
}
