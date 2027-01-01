// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.api.v2;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.fasterxml.jackson.databind.JsonNode;
import com.yugabyte.yba.v2.client.ApiClient;
import com.yugabyte.yba.v2.client.ApiException;
import com.yugabyte.yba.v2.client.Configuration;
import com.yugabyte.yba.v2.client.api.ProviderApi;
import com.yugabyte.yba.v2.client.models.AwsProviderNetworkRegion;
import com.yugabyte.yba.v2.client.models.AwsProviderNetworkSpec;
import com.yugabyte.yba.v2.client.models.AwsProviderNetworkZone;
import com.yugabyte.yba.v2.client.models.ProviderNetworkCloud;
import com.yugabyte.yba.v2.client.models.ProviderNetworkSpec;
import com.yugabyte.yba.v2.client.models.ProviderValidation;
import com.yugabyte.yba.v2.client.models.ProviderValidationCheck;
import com.yugabyte.yba.v2.client.models.ProviderValidationPorts;
import com.yugabyte.yba.v2.client.models.ProviderValidationSpec;
import com.yugabyte.yba.v2.client.models.ProviderValidationState;
import com.yugabyte.yba.v2.client.models.YBATask;
import com.yugabyte.yw.cloud.network.ProviderNetworkFinding;
import com.yugabyte.yw.cloud.network.ProviderNetworkFinding.Check;
import com.yugabyte.yw.commissioner.tasks.ValidateProvider;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.forms.ITaskParams;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Users;
import com.yugabyte.yw.models.helpers.TaskType;
import java.util.List;
import java.util.UUID;
import org.junit.Before;
import org.junit.Test;
import org.mockito.ArgumentCaptor;
import play.libs.Json;

public class ProviderValidationApiTest extends FakeDBApplication {

  private Customer customer;
  private ProviderApi providerApi;

  @Before
  public void setUp() {
    customer = ModelFactory.testCustomer();
    Users user = ModelFactory.testUser(customer);
    ApiClient v2Client = Configuration.getDefaultApiClient();
    String basePath = String.format("http://localhost:%d/api/v2", port);
    v2Client =
        v2Client.setBasePath(basePath).addDefaultHeader("X-AUTH-TOKEN", user.createAuthToken());
    Configuration.setDefaultApiClient(v2Client);
    providerApi = new ProviderApi();
    when(mockCommissioner.submit(eq(TaskType.ValidateProvider), any(ITaskParams.class)))
        // CustomerTask rows carry a foreign key onto task_info, so the task has to really exist,
        // with the params, as the commissioner saves them.
        .thenAnswer(
            invocation -> {
              UUID taskUUID = buildTaskInfo(null, TaskType.ValidateProvider);
              TaskInfo taskInfo = TaskInfo.getOrBadRequest(taskUUID);
              taskInfo.setTaskParams(Json.toJson(invocation.getArgument(1, ITaskParams.class)));
              taskInfo.update();
              return taskUUID;
            });
  }

  private static ProviderValidationSpec awsSpec(String... regions) {
    AwsProviderNetworkSpec aws =
        new AwsProviderNetworkSpec().cloud(ProviderNetworkCloud.ProviderNetworkCloudAws);
    for (String region : regions) {
      aws.addRegionsItem(
          new AwsProviderNetworkRegion()
              .code(region)
              .vpcId("vpc-1")
              .securityGroupIds(List.of("sg-1"))
              .zones(
                  List.of(
                      new AwsProviderNetworkZone()
                          .code(region + "a")
                          .subnetId("subnet-" + region))));
    }
    return new ProviderValidationSpec().network(new ProviderNetworkSpec(aws));
  }

  private ValidateProvider.Params submittedParams(int submits) {
    ArgumentCaptor<ITaskParams> params = ArgumentCaptor.forClass(ITaskParams.class);
    verify(mockCommissioner, times(submits))
        .submit(eq(TaskType.ValidateProvider), params.capture());
    return (ValidateProvider.Params) params.getValue();
  }

  /** Sets the task's state and the result it keeps in its params, as the task does. */
  private void finishTask(
      UUID taskUUID, TaskInfo.State state, List<ProviderNetworkFinding> errors) {
    TaskInfo taskInfo = TaskInfo.getOrBadRequest(taskUUID);
    ValidateProvider.Params params = submittedParams(1);
    params.result = new ValidateProvider.Result();
    params.result.errors.addAll(errors);
    params.result.warnings.add("YBA does not run on aws");
    taskInfo.setTaskParams(Json.toJson(params));
    taskInfo.setTaskState(state);
    taskInfo.update();
  }

  @Test
  public void validateSubmitsATask() throws ApiException {
    ProviderValidationSpec spec =
        awsSpec("us-west-2").ports(new ProviderValidationPorts().ysql(5434));
    YBATask task = providerApi.validateProvider(customer.getUuid(), spec, null);
    assertNotNull(task.getTaskUuid());
    assertNull(task.getResourceUuid());

    ValidateProvider.Params params = submittedParams(1);
    assertEquals(customer.getUuid(), params.customerUUID);
    JsonNode network = params.spec.get("network");
    assertEquals("AWS", network.get("cloud").asText());
    assertEquals(
        "subnet-us-west-2",
        network.get("regions").get(0).get("zones").get(0).get("subnet_id").asText());
    assertEquals(5434, params.spec.get("ports").get("ysql").asInt());

    CustomerTask customerTask = CustomerTask.findByTaskUUID(task.getTaskUuid());
    assertEquals(CustomerTask.TargetType.Provider, customerTask.getTargetType());
    assertEquals(CustomerTask.TaskType.Validate, customerTask.getType());
  }

  @Test
  public void regionListedTwiceIsRefused() {
    ApiException e =
        assertThrows(
            ApiException.class,
            () ->
                providerApi.validateProvider(
                    customer.getUuid(), awsSpec("us-west-2", "us-west-2"), null));
    assertEquals(400, e.getCode());
    JsonNode error = Json.parse(e.getResponseBody()).get("error");
    assertEquals("PROVIDER_SPEC_INVALID", error.get("code").asText());
    assertTrue(error.get("errors").has("network.regions[1].code"));
    verify(mockCommissioner, never()).submit(eq(TaskType.ValidateProvider), any());
  }

  @Test
  public void runningValidation() throws ApiException {
    YBATask task = providerApi.validateProvider(customer.getUuid(), awsSpec("us-west-2"), null);
    ProviderValidation validation =
        providerApi.getProviderValidation(customer.getUuid(), task.getTaskUuid());
    assertEquals(
        ProviderValidationState.ProviderValidationStateRunning, validation.getInfo().getState());
    assertEquals(task.getTaskUuid(), validation.getInfo().getUuid());
    assertTrue(validation.getInfo().getErrors().isEmpty());
    assertEquals(
        "vpc-1",
        validation
            .getSpec()
            .getNetwork()
            .getAwsProviderNetworkSpec()
            .getRegions()
            .get(0)
            .getVpcId());
  }

  @Test
  public void failedValidationHasErrorsByField() throws ApiException {
    YBATask task = providerApi.validateProvider(customer.getUuid(), awsSpec("us-west-2"), null);
    finishTask(
        task.getTaskUuid(),
        TaskInfo.State.Failure,
        List.of(
            new ProviderNetworkFinding(
                "network.regions[0].security_group_ids", Check.PORT, "port 5433 is closed")));
    ProviderValidation validation =
        providerApi.getProviderValidation(customer.getUuid(), task.getTaskUuid());
    assertEquals(
        ProviderValidationState.ProviderValidationStateFailed, validation.getInfo().getState());
    assertEquals(1, validation.getInfo().getErrors().size());
    assertEquals(
        "network.regions[0].security_group_ids",
        validation.getInfo().getErrors().get(0).getField());
    assertEquals(
        ProviderValidationCheck.ProviderValidationCheckPort,
        validation.getInfo().getErrors().get(0).getCheck());
    assertEquals(List.of("YBA does not run on aws"), validation.getInfo().getWarnings());
  }

  @Test
  public void passedValidation() throws ApiException {
    YBATask task = providerApi.validateProvider(customer.getUuid(), awsSpec("us-west-2"), null);
    finishTask(task.getTaskUuid(), TaskInfo.State.Success, List.of());
    ProviderValidation validation =
        providerApi.getProviderValidation(customer.getUuid(), task.getTaskUuid());
    assertEquals(
        ProviderValidationState.ProviderValidationStatePassed, validation.getInfo().getState());
    assertTrue(validation.getInfo().getErrors().isEmpty());
  }

  @Test
  public void validationThatEndedWithoutAResultFails() throws ApiException {
    YBATask task = providerApi.validateProvider(customer.getUuid(), awsSpec("us-west-2"), null);
    TaskInfo taskInfo = TaskInfo.getOrBadRequest(task.getTaskUuid());
    taskInfo.setTaskState(TaskInfo.State.Failure);
    taskInfo.update();
    ProviderValidation validation =
        providerApi.getProviderValidation(customer.getUuid(), task.getTaskUuid());
    assertEquals(
        ProviderValidationState.ProviderValidationStateFailed, validation.getInfo().getState());
    assertEquals(
        ProviderValidationCheck.ProviderValidationCheckInternal,
        validation.getInfo().getErrors().get(0).getCheck());
  }

  @Test
  public void unknownValidationIs404() {
    ApiException e =
        assertThrows(
            ApiException.class,
            () -> providerApi.getProviderValidation(customer.getUuid(), UUID.randomUUID()));
    assertEquals(404, e.getCode());
  }

  @Test
  public void otherTaskIs404() {
    UUID other = buildTaskInfo(null, TaskType.ValidateStorageConfig);
    CustomerTask.create(
        customer,
        other,
        other,
        CustomerTask.TargetType.CustomerConfiguration,
        CustomerTask.TaskType.Validate,
        "nfs");
    ApiException e =
        assertThrows(
            ApiException.class, () -> providerApi.getProviderValidation(customer.getUuid(), other));
    assertEquals(404, e.getCode());
  }

  @Test
  public void otherCustomersValidationIsNotFound() throws ApiException {
    YBATask task = providerApi.validateProvider(customer.getUuid(), awsSpec("us-west-2"), null);
    Customer other = ModelFactory.testCustomer("tc2", "Other Customer");
    Users otherUser = ModelFactory.testUser(other, "other@customer.com", Users.Role.SuperAdmin);
    ApiClient client =
        Configuration.getDefaultApiClient()
            .addDefaultHeader("X-AUTH-TOKEN", otherUser.createAuthToken());
    ApiException e =
        assertThrows(
            ApiException.class,
            () ->
                new ProviderApi(client).getProviderValidation(other.getUuid(), task.getTaskUuid()));
    assertEquals(404, e.getCode());
  }
}
