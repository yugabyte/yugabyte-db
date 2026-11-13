/*
 * Copyright 2019 YugabyteDB, Inc. and Contributors
 *
 * Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
 * may not use this file except in compliance with the License. You
 * may obtain a copy of the License at
 *
 *     https://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt
 */

package com.yugabyte.yw.cloud.azu;

import com.fasterxml.jackson.databind.JsonNode;
import com.google.common.annotations.VisibleForTesting;
import com.google.inject.Singleton;
import com.yugabyte.yw.cloud.AbstractInitializer;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.InstanceType.BaselineDiskLimit;
import com.yugabyte.yw.models.InstanceType.InstanceTypeDetails;
import com.yugabyte.yw.models.PriceComponent;
import com.yugabyte.yw.models.PriceComponent.PriceDetails;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import java.time.Instant;
import java.time.format.DateTimeFormatter;
import java.util.Collections;
import java.util.Iterator;
import java.util.List;
import java.util.UUID;
import org.apache.commons.collections4.CollectionUtils;
import play.libs.Json;

@Singleton
public class AZUInitializer extends AbstractInitializer {

  private void storeInstancePriceComponents(
      InitializationContext context, String instanceTypeCode, JsonNode instanceTypeToDetailsMap) {
    JsonNode regionToPriceMap = instanceTypeToDetailsMap.get("prices");
    String now = DateTimeFormatter.ISO_INSTANT.format(Instant.now());

    Iterator<String> regionCodeItr = regionToPriceMap.fieldNames();
    while (regionCodeItr.hasNext()) {
      String regionCode = regionCodeItr.next();
      PriceDetails priceDetails = new PriceDetails();
      priceDetails.unit = PriceDetails.Unit.Hours;
      priceDetails.pricePerUnit = regionToPriceMap.get(regionCode).asDouble();
      priceDetails.pricePerHour = priceDetails.pricePerUnit;
      priceDetails.pricePerDay = priceDetails.pricePerHour * 24.0;
      priceDetails.pricePerMonth = priceDetails.pricePerDay * 30.0;
      priceDetails.currency = PriceDetails.Currency.USD;
      priceDetails.effectiveDate = now;

      PriceComponent.upsert(
          context.getProvider().getUuid(), regionCode, instanceTypeCode, priceDetails);
    }
  }

  /**
   * Sets the baseline disk limits from the SKU capabilities UncachedDiskBytesPerSecond and
   * UncachedDiskIOPS. A value that is missing or invalid stays null.
   */
  @VisibleForTesting
  static void setDiskLimits(
      String instanceTypeCode, JsonNode instanceTypeToDetailsMap, InstanceTypeDetails details) {
    try {
      BaselineDiskLimit limits = new BaselineDiskLimit();
      JsonNode bytesPerSecond = instanceTypeToDetailsMap.get("uncachedDiskBytesPerSecond");
      if (bytesPerSecond != null && bytesPerSecond.asLong() > 0) {
        limits.throughputMBps = bytesPerSecond.asLong() / 1_000_000.0;
      }
      JsonNode iops = instanceTypeToDetailsMap.get("uncachedDiskIops");
      if (iops != null && iops.asInt() > 0) {
        limits.iops = iops.asInt();
      }
      if (limits.throughputMBps != null || limits.iops != null) {
        details.baselineDiskLimits = Collections.singletonList(limits);
      }
    } catch (Exception e) {
      LOG.warn("Failed to read disk limits of instance type {}", instanceTypeCode, e);
    }
  }

  /**
   * Fills baseline disk limits on rows that have none, from the SKU listing. Does not upsert
   * instance types or prices.
   */
  public void fillMissingDiskLimits(Provider provider, List<InstanceType> missing) {
    List<Region> regions =
        Region.fetchValidRegions(provider.getCustomerUUID(), provider.getUuid(), 0);
    if (regions.isEmpty()) {
      return;
    }
    // Disk caps are VM-size capabilities. The listing reads them from the first region and
    // price-checks every region it is given.
    JsonNode instanceTypes =
        getCloudQueryHelper()
            .getInstanceTypes(
                Collections.singletonList(regions.get(0)),
                Json.stringify(Json.toJson(provider.getCloudParams())));
    for (InstanceType instanceType : missing) {
      JsonNode node = instanceTypes.get(instanceType.getInstanceTypeCode());
      if (node == null || instanceType.getInstanceTypeDetails() == null) {
        continue;
      }
      InstanceTypeDetails details = instanceType.getInstanceTypeDetails();
      setDiskLimits(instanceType.getInstanceTypeCode(), node, details);
      if (CollectionUtils.isNotEmpty(details.baselineDiskLimits)) {
        instanceType.save();
      }
    }
  }

  /**
   * Entry point to initialize AZU. This will create the various InstanceTypes and their
   * corresponding PriceComponents per Region for AZU.
   *
   * @param customerUUID UUID of the Customer.
   * @param providerUUID UUID of the Customer's configured AZU.
   */
  @Override
  public void initialize(UUID customerUUID, UUID providerUUID) {
    // Validate input
    Customer.getOrBadRequest(customerUUID);
    Provider provider = Provider.getOrBadRequest(customerUUID, providerUUID);
    InitializationContext context = new InitializationContext(provider);

    List<Region> regionList = Region.fetchValidRegions(customerUUID, providerUUID, 0);

    JsonNode instanceTypes =
        getCloudQueryHelper()
            .getInstanceTypes(regionList, Json.stringify(Json.toJson(provider.getCloudParams())));

    Iterator<String> itr = instanceTypes.fieldNames();

    while (itr.hasNext()) {

      String instanceTypeCode = itr.next();
      JsonNode instanceTypeToDetailsMap = instanceTypes.get(instanceTypeCode);

      InstanceTypeDetails instanceTypeDetails = InstanceTypeDetails.createAZUDefault();
      setDiskLimits(instanceTypeCode, instanceTypeToDetailsMap, instanceTypeDetails);

      InstanceType.upsert(
          provider.getUuid(),
          instanceTypeCode,
          instanceTypeToDetailsMap.get("numCores").asInt(),
          instanceTypeToDetailsMap.get("memSizeGb").asDouble(),
          instanceTypeDetails);
      storeInstancePriceComponents(context, instanceTypeCode, instanceTypeToDetailsMap);
    }
  }
}
