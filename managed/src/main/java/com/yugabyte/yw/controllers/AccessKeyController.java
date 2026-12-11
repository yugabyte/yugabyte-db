// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.controllers;

import static com.yugabyte.yw.forms.PlatformResults.YBPSuccess.withMessage;

import com.fasterxml.jackson.databind.JsonNode;
import com.google.inject.Inject;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.annotations.BlockYnpManagedProvider;
import com.yugabyte.yw.common.rbac.PermissionInfo.Action;
import com.yugabyte.yw.common.rbac.PermissionInfo.ResourceType;
import com.yugabyte.yw.controllers.handlers.AccessKeyHandler;
import com.yugabyte.yw.forms.AccessKeyFormData;
import com.yugabyte.yw.forms.PlatformResults;
import com.yugabyte.yw.forms.PlatformResults.YBPSuccess;
import com.yugabyte.yw.models.AccessKey;
import com.yugabyte.yw.models.Audit;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.common.YbaApi;
import com.yugabyte.yw.models.common.YbaApi.YbaApiVisibility;
import com.yugabyte.yw.rbac.annotations.AuthzPath;
import com.yugabyte.yw.rbac.annotations.PermissionAttribute;
import com.yugabyte.yw.rbac.annotations.RequiredPermissionOnResource;
import com.yugabyte.yw.rbac.annotations.Resource;
import com.yugabyte.yw.rbac.enums.SourceType;
import io.swagger.annotations.Api;
import io.swagger.annotations.ApiImplicitParam;
import io.swagger.annotations.ApiImplicitParams;
import io.swagger.annotations.ApiOperation;
import io.swagger.annotations.Authorization;
import java.util.List;
import java.util.Objects;
import java.util.UUID;
import java.util.stream.Collectors;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import play.mvc.Http;
import play.mvc.Result;

@Api(
    value = "Access Keys",
    authorizations = @Authorization(AbstractPlatformController.API_KEY_AUTH))
public class AccessKeyController extends AuthenticatedController {

  @Inject AccessKeyHandler accessKeyHandler;

  public static final Logger LOG = LoggerFactory.getLogger(AccessKeyController.class);

  @ApiOperation(value = "Get an access key", response = AccessKey.class)
  @AuthzPath({
    @RequiredPermissionOnResource(
        requiredPermission =
            @PermissionAttribute(resourceType = ResourceType.OTHER, action = Action.READ),
        resourceLocation = @Resource(path = Util.CUSTOMERS, sourceType = SourceType.ENDPOINT))
  })
  public Result index(UUID customerUUID, UUID providerUUID, String keyCode) {
    Customer.getOrBadRequest(customerUUID);
    Provider.getOrBadRequest(customerUUID, providerUUID);

    AccessKey accessKey = AccessKey.getOrBadRequest(providerUUID, keyCode);
    accessKey.mergeProviderDetails();
    return PlatformResults.withData(accessKey);
  }

  @ApiOperation(
      value = "List access keys for a specific provider",
      response = AccessKey.class,
      responseContainer = "List")
  @AuthzPath({
    @RequiredPermissionOnResource(
        requiredPermission =
            @PermissionAttribute(resourceType = ResourceType.OTHER, action = Action.READ),
        resourceLocation = @Resource(path = Util.CUSTOMERS, sourceType = SourceType.ENDPOINT))
  })
  public Result list(UUID customerUUID, UUID providerUUID) {
    Customer.getOrBadRequest(customerUUID);
    Provider.getOrBadRequest(customerUUID, providerUUID);

    List<AccessKey> accessKeys;
    accessKeys = AccessKey.getAll(providerUUID);
    accessKeys.forEach(AccessKey::mergeProviderDetails);
    return PlatformResults.withData(accessKeys);
  }

  @ApiOperation(
      value = "List access keys for all providers of a customer",
      response = AccessKey.class,
      responseContainer = "List")
  @AuthzPath({
    @RequiredPermissionOnResource(
        requiredPermission =
            @PermissionAttribute(resourceType = ResourceType.OTHER, action = Action.READ),
        resourceLocation = @Resource(path = Util.CUSTOMERS, sourceType = SourceType.ENDPOINT))
  })
  public Result listAllForCustomer(UUID customerUUID) {
    Customer.getOrBadRequest(customerUUID);
    List<UUID> providerUUIDs =
        Provider.getAll(customerUUID).stream()
            .map(provider -> provider.getUuid())
            .collect(Collectors.toList());
    List<AccessKey> accessKeys = AccessKey.getByProviderUuids(providerUUIDs);
    accessKeys.forEach(AccessKey::mergeProviderDetails);
    return PlatformResults.withData(accessKeys);
  }

  // TODO: Move this endpoint under region since this api is per region
  @ApiOperation(
      nickname = "createAccesskey",
      value = "Create/Upload Access Key for onprem provider region - deprecated",
      notes =
          "<b style=\"color:#ff0000\">Deprecated since YBA version 2.20.0.0.</b></p>"
              + "Use /api/v1/customers/{cUUID}/provider/{pUUID}/edit instead"
              + " for adding the key",
      response = AccessKey.class)
  @ApiImplicitParams(
      @ApiImplicitParam(
          name = "AccessKeyFormData",
          paramType = "body",
          dataType = "com.yugabyte.yw.forms.AccessKeyFormData",
          required = true))
  @AuthzPath({
    @RequiredPermissionOnResource(
        requiredPermission =
            @PermissionAttribute(resourceType = ResourceType.OTHER, action = Action.CREATE),
        resourceLocation = @Resource(path = Util.CUSTOMERS, sourceType = SourceType.ENDPOINT))
  })
  @Deprecated
  @YbaApi(visibility = YbaApiVisibility.DEPRECATED, sinceYBAVersion = "2.20.0.0")
  @BlockYnpManagedProvider(operation = "Adding an access key")
  public Result create(UUID customerUUID, UUID providerUUID, Http.Request request) {
    final Provider provider = Provider.getOrBadRequest(providerUUID);
    AccessKeyFormData formData =
        formFactory
            .getFormDataOrBadRequest(request, AccessKeyFormData.class)
            .get()
            .setOrValidateRequestDataWithExistingKey(provider);
    AccessKey accessKey = accessKeyHandler.create(customerUUID, provider, formData, request.body());
    auditService()
        .createAuditEntryWithReqBody(
            request,
            Audit.TargetType.AccessKey,
            Objects.toString(accessKey.getIdKey(), null),
            Audit.ActionType.Create);
    return PlatformResults.withData(accessKey);
  }

  @ApiOperation(
      nickname = "editAccesskey",
      notes = "WARNING: This is a preview API that could change.",
      value = "Modify the existing access Key",
      response = AccessKey.class)
  @ApiImplicitParams(
      @ApiImplicitParam(
          name = "accesskey",
          value = "access key edit form data",
          paramType = "body",
          dataType = "com.yugabyte.yw.models.AccessKey",
          required = true))
  @AuthzPath({
    @RequiredPermissionOnResource(
        requiredPermission =
            @PermissionAttribute(resourceType = ResourceType.OTHER, action = Action.UPDATE),
        resourceLocation = @Resource(path = Util.CUSTOMERS, sourceType = SourceType.ENDPOINT))
  })
  @YbaApi(visibility = YbaApiVisibility.PREVIEW, sinceYBAVersion = "2.20.0.0")
  @BlockYnpManagedProvider(operation = "Editing an access key")
  public Result edit(UUID customerUUID, UUID providerUUID, String keyCode, Http.Request request) {
    // As part of access key edit we will be creating a new access key
    // so that if the old key is associated with some universes remains
    // functional by the time we shift completely to start using new generated keys.

    final Provider provider = Provider.getOrBadRequest(providerUUID);
    JsonNode requestBody = request.body().asJson();
    AccessKey accessKey = formFactory.getFormDataOrBadRequest(requestBody, AccessKey.class);

    AccessKey newAccessKey = accessKeyHandler.edit(customerUUID, provider, accessKey, keyCode);
    auditService()
        .createAuditEntryWithReqBody(
            request,
            Audit.TargetType.AccessKey,
            Objects.toString(newAccessKey.getIdKey(), null),
            Audit.ActionType.Edit);
    return PlatformResults.withData(newAccessKey);
  }

  @ApiOperation(
      nickname = "delete_accesskey",
      value = "Delete an access key",
      response = YBPSuccess.class)
  @AuthzPath({
    @RequiredPermissionOnResource(
        requiredPermission =
            @PermissionAttribute(resourceType = ResourceType.OTHER, action = Action.DELETE),
        resourceLocation = @Resource(path = Util.CUSTOMERS, sourceType = SourceType.ENDPOINT))
  })
  @BlockYnpManagedProvider(operation = "Deleting an access key")
  public Result delete(UUID customerUUID, UUID providerUUID, String keyCode, Http.Request request) {
    Customer customer = Customer.getOrBadRequest(customerUUID);
    Provider.getOrBadRequest(customerUUID, providerUUID);
    AccessKey accessKey = AccessKey.getOrBadRequest(providerUUID, keyCode);
    long universesUsingKey = countUniversesUsingKey(customer, providerUUID, keyCode);
    if (universesUsingKey > 0) {
      throw new PlatformServiceException(
          FORBIDDEN,
          String.format(
              "Cannot delete access key %s: %d universe(s) use it", keyCode, universesUsingKey));
    }
    // A rotation installs its new key on the nodes and removes the old one before any universe
    // names the new key, so no key of the provider can be told unused until the rotation ends.
    if (TaskInfo.hasIncompleteAccessKeyRotation(providerUUID)) {
      throw new PlatformServiceException(
          CONFLICT,
          String.format(
              "Cannot delete access key %s: an access key rotation on the provider is in progress",
              keyCode));
    }

    LOG.info(
        "Deleting access key {} for customer {}, provider {}", keyCode, customerUUID, providerUUID);

    accessKeyHandler.delete(accessKey);
    auditService()
        .createAuditEntry(
            request,
            Audit.TargetType.AccessKey,
            Objects.toString(accessKey.getIdKey(), null),
            Audit.ActionType.Delete);
    return withMessage("Deleted KeyCode: " + keyCode);
  }

  // A provider keeps its old keys after RotateAccessKey, so whether a key can be deleted depends on
  // the clusters that name it, not on whether the provider has universes.
  private static long countUniversesUsingKey(Customer customer, UUID providerUUID, String keyCode) {
    return customer.getUniversesForProvider(providerUUID).stream()
        .filter(
            universe ->
                universe.getUniverseDetails().clusters.stream()
                    .filter(c -> c.userIntent.getAllProviderUUIDs().contains(providerUUID))
                    .anyMatch(
                        c ->
                            keyCode.equals(c.userIntent.getAccessKeyCodeForProvider(providerUUID))))
        .count();
  }
}
