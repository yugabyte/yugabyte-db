// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.models.configs.validators;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertThrows;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyInt;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.mockConstruction;
import static org.mockito.Mockito.when;

import com.yugabyte.yw.cloud.azu.AZUResourceGroupApiClient;
import com.yugabyte.yw.common.BeanValidator;
import com.yugabyte.yw.common.ConfigHelper;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.ProviderDetails;
import com.yugabyte.yw.models.helpers.provider.AzureCloudInfo;
import org.junit.Before;
import org.junit.Test;
import org.mockito.MockedConstruction;

/** The credential errors of the Azure validator, with and without a client id and tenant id. */
public class AzureProviderValidatorTest extends FakeDBApplication {

  private AzureProviderValidator validator;
  private Provider provider;

  @Before
  public void setUp() {
    RuntimeConfGetter confGetter = mock(RuntimeConfGetter.class);
    when(confGetter.getGlobalConf(GlobalConfKeys.enableAzureProviderValidation)).thenReturn(true);
    validator =
        new AzureProviderValidator(
            confGetter, app.injector().instanceOf(BeanValidator.class), mock(ConfigHelper.class));
    provider = ModelFactory.azuProvider(ModelFactory.testCustomer());
    ProviderDetails details = provider.getDetails();
    details.setCloudInfo(new ProviderDetails.CloudInfo());
    AzureCloudInfo info = new AzureCloudInfo();
    // No client id, client secret or tenant id: the host's managed identity.
    info.setAzuSubscriptionId("sub-1");
    info.setAzuRG("rg-1");
    details.getCloudInfo().setAzu(info);
  }

  private PlatformServiceException failWith(String message) {
    try (MockedConstruction<AZUResourceGroupApiClient> ignored =
        mockConstruction(
            AZUResourceGroupApiClient.class,
            (client, context) ->
                when(client.getResourceManager(any(), anyInt()))
                    .thenThrow(new RuntimeException(message)))) {
      return assertThrows(PlatformServiceException.class, () -> validator.validate(provider));
    }
  }

  @Test
  public void subscriptionErrorWithoutClientIdIsAFieldError() {
    PlatformServiceException e = failWith("SubscriptionNotFound: no such subscription");
    assertNotNull(e.getContentJson().get("error"));
    assertEquals(
        "Subscription ID not found!",
        e.getContentJson()
            .get("error")
            .get("$.details.cloudInfo.azu.azuSubscriptionId")
            .get(0)
            .asText());
  }

  @Test
  public void tenantErrorWithoutTenantIdIsAFieldError() {
    PlatformServiceException e = failWith("Invalid tenant id");
    assertNotNull(
        e.getContentJson().get("error").get("$.details.cloudInfo.azu.azuTenantId"));
  }
}
