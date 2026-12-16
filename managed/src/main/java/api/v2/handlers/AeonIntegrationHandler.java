// Copyright (c) YugabyteDB, Inc.

package api.v2.handlers;

import api.v2.mappers.AeonIntegrationMapper;
import api.v2.models.AeonIntegrationSpec;
import com.google.inject.Inject;
import com.yugabyte.yw.common.aeon.AeonIntegrationService;
import com.yugabyte.yw.models.AeonIntegration;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.PerfAdvisorEndpoint;
import java.util.List;
import java.util.UUID;

public class AeonIntegrationHandler {

  @Inject private AeonIntegrationService service;

  public List<api.v2.models.AeonIntegration> list(UUID cUUID) {
    prepare(cUUID);
    return service.list(cUUID).stream().map(this::toV2).toList();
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

  public void delete(UUID cUUID, UUID aiUUID) {
    prepare(cUUID);
    service.delete(cUUID, aiUUID);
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
    PerfAdvisorEndpoint endpoint = service.endpointOf(integration);
    return AeonIntegrationMapper.INSTANCE.toV2(
        integration,
        AeonIntegrationService.ingestUrl(integration),
        endpoint == null ? null : endpoint.getUuid());
  }
}
