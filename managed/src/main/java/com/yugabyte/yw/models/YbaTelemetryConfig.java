// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.models;

import com.yugabyte.yw.common.export.YbaLogsExportConfig;
import io.ebean.Finder;
import io.ebean.Model;
import io.ebean.annotation.DbJson;
import jakarta.persistence.Column;
import jakarta.persistence.Entity;
import jakarta.persistence.Id;
import jakarta.persistence.Table;
import java.util.UUID;
import lombok.Getter;
import lombok.Setter;

/** What YBA exports about itself, as ExportTelemetryConfig is for a universe. */
@Entity
@Table(name = "yba_telemetry_config")
@Getter
@Setter
public class YbaTelemetryConfig extends Model {

  private static final int ID = 1;

  private static final Finder<Integer, YbaTelemetryConfig> find =
      new Finder<>(YbaTelemetryConfig.class) {};

  @Id private int id = ID;

  /** Null when no logs are exported. */
  @DbJson
  @Column(name = "logs_export_config")
  private YbaLogsExportConfig logsExportConfig;

  /** The stored config, or an empty one to fill in and save. */
  public static YbaTelemetryConfig get() {
    YbaTelemetryConfig config = find.byId(ID);
    return config != null ? config : new YbaTelemetryConfig();
  }

  public boolean usesExporter(UUID providerUuid) {
    return logsExportConfig != null
        && logsExportConfig.getExporters().stream()
            .anyMatch(exporter -> providerUuid.equals(exporter.getExporterUuid()));
  }
}
