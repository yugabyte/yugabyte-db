// Copyright (c) YugabyteDB, Inc.

package api.v2.handlers;

import api.v2.mappers.AeonIntegrationMapper;
import api.v2.models.AeonIntegrationSpec;
import com.google.inject.Inject;
import com.yugabyte.yw.common.aeon.AeonIntegrationService;
import com.yugabyte.yw.models.AeonIntegration;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Universe;
import java.util.List;
import java.util.Map;
import java.util.UUID;

public class AeonIntegrationHandler {

  @Inject private AeonIntegrationService service;

  public List<api.v2.models.AeonIntegration> list(UUID cUUID) {
    prepare(cUUID);
    Map<UUID, List<Universe>> universes = service.universesByIntegration(cUUID);
    return service.list(cUUID).stream()
        .map(i -> toV2(i, universes.getOrDefault(i.getUuid(), List.of())))
        .toList();
  }

  public api.v2.models.AeonIntegration get(UUID cUUID, UUID aiUUID) {
    prepare(cUUID);
    return toV2(service.getOrNotFound(cUUID, aiUUID));
  }

  public api.v2.models.AeonIntegration create(UUID cUUID, AeonIntegrationSpec spec) {
    prepare(cUUID);
    return toV2(service.create(cUUID, AeonIntegrationMapper.INSTANCE.toSpec(spec)));
  }

  public api.v2.models.AeonIntegration edit(UUID cUUID, UUID aiUUID, AeonIntegrationSpec spec) {
    prepare(cUUID);
    return toV2(service.update(cUUID, aiUUID, AeonIntegrationMapper.INSTANCE.toSpec(spec)));
  }

  public void delete(UUID cUUID, UUID aiUUID, Boolean force) {
    prepare(cUUID);
    service.delete(cUUID, aiUUID, Boolean.TRUE.equals(force));
  }

  public api.v2.models.AeonIntegration rotateKey(UUID cUUID, UUID aiUUID) {
    prepare(cUUID);
    return toV2(service.rotateNow(cUUID, aiUUID));
  }

  private void prepare(UUID cUUID) {
    Customer.getOrBadRequest(cUUID);
    service.checkEnabled(cUUID);
  }

  private api.v2.models.AeonIntegration toV2(AeonIntegration integration) {
    return toV2(integration, service.universesUsing(integration));
  }

  private static api.v2.models.AeonIntegration toV2(
      AeonIntegration integration, List<Universe> universesUsing) {
    return AeonIntegrationMapper.INSTANCE.toV2(
        integration, universesUsing.stream().map(Universe::getUniverseUUID).toList());
  }
}
