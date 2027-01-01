// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.config.impl;

import static com.yugabyte.yw.models.ScopedRuntimeConfig.GLOBAL_SCOPE_UUID;
import static play.mvc.Http.Status.BAD_REQUEST;

import com.typesafe.config.Config;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.config.CustomerConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfigPreChangeValidator;
import com.yugabyte.yw.models.AeonIntegration;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.PerfAdvisorEndpoint;
import com.yugabyte.yw.models.RuntimeConfigEntry;
import java.util.List;
import java.util.UUID;
import java.util.stream.Collectors;
import javax.inject.Inject;
import javax.inject.Singleton;

/**
 * Connected mode can only be turned off for a customer that has no Aeon integrations and no Perf
 * Advisor Endpoints. The flag gates managing them, so with it off they could not be removed, and
 * the sync loops keep serving what is registered whatever the flag says.
 */
@Singleton
public class EnablePaOnlineModeValidator implements RuntimeConfigPreChangeValidator {

  @Inject private Config staticConfig;

  @Override
  public String getKeyPath() {
    return CustomerConfKeys.enablePaOnlineMode.getKey();
  }

  @Override
  public void validateConfigCustomer(
      Customer customer, UUID scopeUUID, String path, String newValue) {
    if (!Boolean.parseBoolean(newValue)) {
      check(List.of(customer));
    }
  }

  @Override
  public void validateConfigGlobal(UUID scopeUUID, String path, String newValue) {
    if (Boolean.parseBoolean(newValue)) {
      return;
    }
    // The customers that follow the global value: those with no value of their own.
    check(
        Customer.getAll().stream()
            .filter(c -> RuntimeConfigEntry.maybeGet(c.getUuid(), path).isEmpty())
            .collect(Collectors.toList()));
  }

  @Override
  public void validateDeleteConfig(UUID scopeUUID, String path) {
    if (GLOBAL_SCOPE_UUID.equals(scopeUUID)) {
      // The global value falls back to application.conf.
      validateConfigGlobal(scopeUUID, path, String.valueOf(staticConfig.getBoolean(path)));
      return;
    }
    Customer customer = Customer.get(scopeUUID);
    if (customer != null) {
      // The customer's value falls back to the global one.
      String fallback =
          RuntimeConfigEntry.maybeGet(GLOBAL_SCOPE_UUID, path)
              .map(RuntimeConfigEntry::getValue)
              .orElseGet(() -> String.valueOf(staticConfig.getBoolean(path)));
      validateConfigCustomer(customer, scopeUUID, path, fallback);
    }
  }

  private void check(List<Customer> customers) {
    List<String> inUse =
        customers.stream()
            .filter(
                c ->
                    !AeonIntegration.list(c.getUuid()).isEmpty()
                        || PerfAdvisorEndpoint.createQuery()
                            .eq("customerUUID", c.getUuid())
                            .exists())
            .map(Customer::getName)
            .collect(Collectors.toList());
    if (!inUse.isEmpty()) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          getKeyPath()
              + " cannot be turned off while Aeon integrations or Perf Advisor Endpoints exist."
              + " Delete them first. Customers that have them: "
              + inUse);
    }
  }
}
