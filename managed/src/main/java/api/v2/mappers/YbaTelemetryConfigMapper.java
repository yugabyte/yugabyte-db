// Copyright (c) YugabyteDB, Inc.

package api.v2.mappers;

import api.v2.models.YbaLogsExportSpec;
import com.yugabyte.yw.common.export.YbaLogSource;
import com.yugabyte.yw.common.export.YbaLogsExportConfig;
import org.mapstruct.EnumMapping;
import org.mapstruct.Mapper;
import org.mapstruct.MappingConstants;
import org.mapstruct.factory.Mappers;

@Mapper(config = CentralConfig.class)
public interface YbaTelemetryConfigMapper {
  YbaTelemetryConfigMapper INSTANCE = Mappers.getMapper(YbaTelemetryConfigMapper.class);

  YbaLogsExportConfig toV1(YbaLogsExportSpec spec);

  YbaLogsExportSpec toV2(YbaLogsExportConfig config);

  @EnumMapping(
      nameTransformationStrategy = MappingConstants.STRIP_PREFIX_TRANSFORMATION,
      configuration = "YBA_LOG_SOURCE_")
  YbaLogSource toV1(api.v2.models.YbaLogSource source);

  @EnumMapping(
      nameTransformationStrategy = MappingConstants.PREFIX_TRANSFORMATION,
      configuration = "YBA_LOG_SOURCE_")
  api.v2.models.YbaLogSource toV2(YbaLogSource source);
}
