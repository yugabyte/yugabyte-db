// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks;

import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase;
import com.yugabyte.yw.common.aeon.AeonIntegrationService;
import com.yugabyte.yw.common.aeon.AeonUniverseRegistrar;
import com.yugabyte.yw.forms.UniverseTaskParams;
import com.yugabyte.yw.models.AeonIntegration;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Universe;
import java.util.UUID;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;

/**
 * Registers the universe with YBM through the Aeon integration it is about to send its data to,
 * before its collector is told to send anything. Whatever YBM refuses - the push itself, or a Perf
 * Advisor that cannot take the universe - fails the task here, with YBM's reason, instead of
 * surfacing later as data YBM turns away.
 *
 * <p>The sync loop keeps the registration current afterwards, and deregisters the universe if the
 * task fails after this step.
 */
@Slf4j
public class RegisterUniverseWithAeon extends UniverseTaskBase {

  private final AeonIntegrationService aeonIntegrationService;
  private final AeonUniverseRegistrar registrar;

  @Inject
  protected RegisterUniverseWithAeon(
      BaseTaskDependencies baseTaskDependencies,
      AeonIntegrationService aeonIntegrationService,
      AeonUniverseRegistrar registrar) {
    super(baseTaskDependencies);
    this.aeonIntegrationService = aeonIntegrationService;
    this.registrar = registrar;
  }

  public static class Params extends UniverseTaskParams {
    public UUID aeonIntegrationUuid;
  }

  @Override
  protected Params taskParams() {
    return (Params) taskParams;
  }

  @Override
  public void run() {
    log.info("Running {}", getName());
    Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
    AeonIntegration integration =
        aeonIntegrationService.getForRegistration(
            Customer.get(universe.getCustomerId()).getUuid(), taskParams().aeonIntegrationUuid);
    registrar.registerNow(integration, universe);
    log.info(
        "Registered universe {} with YugabyteDB Aeon through integration {}",
        universe.getUniverseUUID(),
        integration.getUuid());
  }
}
