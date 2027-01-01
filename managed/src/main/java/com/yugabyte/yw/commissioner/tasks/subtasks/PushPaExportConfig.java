/*
 * Copyright 2026 YugabyteDB, Inc. and Contributors
 *
 * Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
 * may not use this file except in compliance with the License. You
 * may obtain a copy of the License at
 *
 * http://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt
 */

package com.yugabyte.yw.commissioner.tasks.subtasks;

import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase;
import com.yugabyte.yw.common.aeon.AeonIntegrationService;
import com.yugabyte.yw.common.pa.PerfAdvisorEndpointService;
import com.yugabyte.yw.common.pa.PerfAdvisorService;
import com.yugabyte.yw.forms.UniverseTaskParams;
import com.yugabyte.yw.models.AeonIntegration;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.PACollector;
import com.yugabyte.yw.models.PerfAdvisorEndpoint;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.aeon.AeonIngestKey;
import java.util.Objects;
import java.util.UUID;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;

/**
 * Puts the universe's destination - a Perf Advisor Endpoint or an Aeon integration - on the
 * collector as its export config, before the universe that needs it is registered - the collector
 * rejects a connected-mode registration that names a destination it has never heard of.
 *
 * <p>Separate from the registration subtask because its failures are a different kind: an
 * unreachable destination, a name a Perf Advisor operator already used, a rejected credential. The
 * task drawer should say which of the two steps failed.
 */
@Slf4j
public class PushPaExportConfig extends UniverseTaskBase {

  private final PerfAdvisorService perfAdvisorService;
  private final PerfAdvisorEndpointService endpointService;
  private final AeonIntegrationService aeonIntegrationService;

  /** A rotation takes the sync loop minutes, so a third push meeting a fourth key won't happen. */
  private static final int MAX_PUSHES = 3;

  @Inject
  protected PushPaExportConfig(
      BaseTaskDependencies baseTaskDependencies,
      PerfAdvisorService perfAdvisorService,
      PerfAdvisorEndpointService endpointService,
      AeonIntegrationService aeonIntegrationService) {
    super(baseTaskDependencies);
    this.perfAdvisorService = perfAdvisorService;
    this.endpointService = endpointService;
    this.aeonIntegrationService = aeonIntegrationService;
  }

  public static class Params extends UniverseTaskParams {
    public UUID paCollectorUuid;

    /** One of the two is set. */
    public UUID paEndpointUuid;

    public UUID aeonIntegrationUuid;
  }

  @Override
  protected Params taskParams() {
    return (Params) taskParams;
  }

  @Override
  public void run() {
    try {
      log.info("Running {}", getName());

      Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
      Customer customer = Customer.get(universe.getCustomerId());

      PACollector collector =
          perfAdvisorService.getOrBadRequest(customer.getUuid(), taskParams().paCollectorUuid);
      if (taskParams().aeonIntegrationUuid != null) {
        AeonIntegration integration =
            aeonIntegrationService.getForRegistration(
                customer.getUuid(), taskParams().aeonIntegrationUuid);
        // The sync loop may rotate the key while this push is on its way, and its own push of the
        // new key may land first. This push would then leave the collector the old key, which the
        // sync loop revokes while it counts the collector as current. So push again until the key
        // read after a push is the key pushed.
        for (int push = 1; ; push++) {
          aeonIntegrationService.push(collector, integration);
          AeonIntegration now =
              aeonIntegrationService.getForRegistration(
                  customer.getUuid(), taskParams().aeonIntegrationUuid);
          if (Objects.equals(currentKeyId(integration), currentKeyId(now)) || push >= MAX_PUSHES) {
            break;
          }
          integration = now;
        }
        log.info(
            "Pushed Aeon integration {} to collector {}",
            integration.getUuid(),
            collector.getUuid());
        return;
      }
      PerfAdvisorEndpoint endpoint =
          endpointService.getOrBadRequest(customer.getUuid(), taskParams().paEndpointUuid);

      endpointService.push(collector, endpoint);
      log.info(
          "Pushed Perf Advisor Endpoint {} to collector {}",
          endpoint.getUuid(),
          collector.getUuid());
    } catch (Exception e) {
      String msg = getName() + " failed with exception " + e.getMessage();
      log.warn(msg, e);
      throw new RuntimeException(msg, e);
    }
  }

  private static UUID currentKeyId(AeonIntegration integration) {
    return integration.currentKey().map(AeonIngestKey::getId).orElse(null);
  }
}
