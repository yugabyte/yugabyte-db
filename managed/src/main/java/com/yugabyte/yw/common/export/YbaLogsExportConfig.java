// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.export;

import com.yugabyte.yw.models.helpers.exporters.UniverseExporterConfig;
import java.util.ArrayList;
import java.util.List;
import lombok.Data;

@Data
public class YbaLogsExportConfig {
  private List<YbaLogSource> sources = new ArrayList<>();
  private List<UniverseExporterConfig> exporters = new ArrayList<>();
}
