// Copyright (c) YugabyteDB, Inc.

package api.v2.mappers;

import api.v2.models.AeonIngestKeyInfo;
import api.v2.models.AeonIntegrationInfo;
import api.v2.models.AeonIntegrationSpec;
import com.yugabyte.yw.common.aeon.AeonIntegrationService;
import com.yugabyte.yw.models.AeonIntegration;
import com.yugabyte.yw.models.helpers.aeon.AeonIngestKey;
import java.time.OffsetDateTime;
import java.util.Date;
import java.util.List;
import java.util.UUID;

/** Written by hand: the spec is a record and the info is assembled from several sources. */
public final class AeonIntegrationMapper {

  public static final AeonIntegrationMapper INSTANCE = new AeonIntegrationMapper();

  private static final DateTimeMapper DATES = new DateTimeMapper();

  private AeonIntegrationMapper() {}

  public AeonIntegrationService.Spec toSpec(AeonIntegrationSpec spec) {
    return new AeonIntegrationService.Spec(
        spec.getName(),
        spec.getYbmUrl(),
        spec.getIngestUrl(),
        spec.getServiceKey(),
        spec.getMetricsScrapeIntervalSec());
  }

  /** The integration as v2 returns it. The service key and the keys' tokens are never included. */
  public api.v2.models.AeonIntegration toV2(AeonIntegration integration, List<UUID> universeUuids) {
    AeonIntegrationSpec spec = new AeonIntegrationSpec();
    spec.setName(integration.getName());
    spec.setYbmUrl(integration.getYbmUrl());
    spec.setIngestUrl(integration.getIngestUrl());
    spec.setMetricsScrapeIntervalSec(integration.getMetricsScrapeIntervalSec());

    AeonIngestKey current = integration.currentKey().orElse(null);
    List<AeonIngestKey> keys =
        integration.getIngestKeys() == null ? List.of() : integration.getIngestKeys();
    AeonIntegrationInfo info = new AeonIntegrationInfo();
    info.setUuid(integration.getUuid());
    info.setCustomerUuid(integration.getCustomerUUID());
    info.setYbmAccountId(integration.getYbmAccountId());
    info.setYbmProjectId(integration.getYbmProjectId());
    info.setYbmIntegrationId(integration.getYbmIntegrationId());
    info.setUniverseUuids(universeUuids);
    info.setIngestKeys(
        keys.stream()
            .map(
                key ->
                    new AeonIngestKeyInfo()
                        .id(key.getId())
                        .createTime(toOffsetDateTime(key.getCreateTime()))
                        .expiryTime(toOffsetDateTime(key.getExpiryTime()))
                        .current(key == current))
            .toList());
    info.setState(AeonIntegrationInfo.StateEnum.fromValue(integration.getState().name()));
    info.setLastError(integration.getLastError());
    info.setLastErrorTime(toOffsetDateTime(integration.getLastErrorTime()));
    info.setCreateTime(toOffsetDateTime(integration.getCreateTime()));
    info.setUpdateTime(toOffsetDateTime(integration.getUpdateTime()));

    api.v2.models.AeonIntegration result = new api.v2.models.AeonIntegration();
    result.setSpec(spec);
    result.setInfo(info);
    return result;
  }

  private static OffsetDateTime toOffsetDateTime(Date date) {
    return DATES.toOffsetDateTime(date);
  }
}
