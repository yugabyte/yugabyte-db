/*
 * Copyright 2019 YugabyteDB, Inc. and Contributors
 *
 * Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
 * may not use this file except in compliance with the License. You
 * may obtain a copy of the License at
 *
 * http://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt
 */

package com.yugabyte.yw.cloud;

import static com.yugabyte.yw.cloud.PublicCloudConstants.GP2_SIZE;
import static com.yugabyte.yw.cloud.PublicCloudConstants.GP3_PIOPS;
import static com.yugabyte.yw.cloud.PublicCloudConstants.GP3_SIZE;
import static com.yugabyte.yw.cloud.PublicCloudConstants.GP3_THROUGHPUT;
import static com.yugabyte.yw.cloud.PublicCloudConstants.IO1_PIOPS;
import static com.yugabyte.yw.cloud.PublicCloudConstants.IO1_SIZE;
import static com.yugabyte.yw.cloud.PublicCloudConstants.IO2_PIOPS;
import static com.yugabyte.yw.cloud.PublicCloudConstants.IO2_SIZE;

import com.typesafe.config.Config;
import com.yugabyte.yw.cloud.oci.OCIPriceUtil;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.common.AWSUtil;
import com.yugabyte.yw.common.AZUtil;
import com.yugabyte.yw.common.GCPUtil;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.utils.Pair;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.InstanceTypeKey;
import com.yugabyte.yw.models.PriceComponent;
import com.yugabyte.yw.models.PriceComponentKey;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.ProviderAndRegion;
import io.swagger.annotations.ApiModelProperty;
import java.util.ArrayList;
import java.util.Collection;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Map;
import java.util.Objects;
import java.util.Optional;
import java.util.Set;
import java.util.UUID;
import java.util.function.Function;
import java.util.stream.Collectors;
import lombok.Value;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;

public class UniverseResourceDetails {
  public static final int MIB_IN_GIB = 1024;
  public static final String GP3_FREE_PIOPS_PARAM = "yb.aws.storage.gp3_free_piops";
  public static final String GP3_FREE_THROUGHPUT_PARAM = "yb.aws.storage.gp3_free_throughput";
  public static final Logger LOG = LoggerFactory.getLogger(UniverseResourceDetails.class);
  private static final double EPSILON = 1E-6;

  @ApiModelProperty(value = "Price per hour")
  public double pricePerHour = 0;

  @ApiModelProperty(value = "EBS price per hour")
  public double ebsPricePerHour = 0;

  @ApiModelProperty(value = "Numbers of cores")
  public double numCores = 0;

  @ApiModelProperty(value = "Memory GB")
  public double memSizeGB = 0;

  @ApiModelProperty(value = "Volume count")
  public int volumeCount = 0;

  @ApiModelProperty(value = "Volume in GB")
  public int volumeSizeGB = 0;

  @ApiModelProperty(value = "Numbers of node")
  public int numNodes = 0;

  @ApiModelProperty(value = "gp3 free piops")
  public int gp3FreePiops;

  @ApiModelProperty(value = "gp3 free throughput")
  public int gp3FreeThroughput;

  @ApiModelProperty(value = "Azs")
  public HashSet<String> azList = new HashSet<>();

  @ApiModelProperty(value = "Known pricing info")
  public boolean pricingKnown = true;

  public void addCostPerHour(double price) {
    pricePerHour += price;
  }

  public void addEBSCostPerHour(double ebsPrice) {
    ebsPricePerHour += ebsPrice;
  }

  public void addVolumeCount(double volCount) {
    volumeCount += volCount;
  }

  public void addMemSizeGB(double memSize) {
    memSizeGB += memSize;
  }

  public void addVolumeSizeGB(double volSize) {
    volumeSizeGB += volSize;
  }

  public void addAz(String azName) {
    azList.add(azName);
  }

  public void addNumCores(double cores) {
    numCores += cores;
  }

  public void addNumNodes(int numNodes) {
    this.numNodes += numNodes;
  }

  public void setPricingKnown(boolean val) {
    pricingKnown = val;
  }

  public void addPrice(
      Collection<NodeDetails> nodes, UniverseDefinitionTaskParams params, Context context) {
    // Calculate price
    double hourlyPrice = 0.0;
    double hourlyEBSPrice = 0.0;
    Map<UUID, UUID> providerUUIDByAZ = new HashMap<>();

    Map<Pair<String, String>, Double> spotPrices = new HashMap<>();
    for (NodeDetails nodeDetails : nodes) {
      Cluster cluster = params.getClusterByUuid(nodeDetails.placementUuid);
      // Additional caching for the case if node has incorrect az, so that we will not end up with
      // db query per node.
      UUID providerUUID =
          providerUUIDByAZ.computeIfAbsent(nodeDetails.azUuid, cluster::getProviderUUIDByAZ);
      Provider provider = context.getProvider(providerUUID);
      UserIntent userIntent = cluster.userIntent;

      Region region = context.getRegion(provider.getUuid(), nodeDetails.cloudInfo.region);

      if (region == null) {
        continue;
      }
      String instanceType = userIntent.getInstanceTypeForNode(nodeDetails);

      // OCI prices are meter rates (OCPU/memory/block), not per-shape SKUs.
      if (provider.getCloudCode().equals(Common.CloudType.oci)) {
        if (!params.universePaused && !context.isNodeCounted(nodeDetails)) {
          continue;
        }
        OciNodePrice ociNodePrice =
            computeOciNodePrice(context, nodeDetails, userIntent, provider, region, instanceType);
        if (!ociNodePrice.pricingKnown) {
          setPricingKnown(false);
        }
        hourlyEBSPrice += ociNodePrice.storagePricePerHour;
        if (!params.universePaused) {
          hourlyPrice += ociNodePrice.instancePricePerHour;
        }
        continue;
      }

      PriceComponent instancePrice =
          context.getPriceComponent(provider.getUuid(), region.getCode(), instanceType);
      if (instancePrice == null) {
        continue;
      }
      if (Math.abs(instancePrice.getPriceDetails().pricePerHour - 0) < EPSILON) {
        setPricingKnown(false);
      }
      // If the universe is paused, proceed to calculate the storage cost.
      if (!params.universePaused && !context.isNodeCounted(nodeDetails)) {
        continue;
      }

      DeviceInfo deviceInfo = userIntent.evaluateDeviceInfoForNode(nodeDetails);

      // Add price of volumes if necessary
      // TODO: Remove aws check once GCP volumes are decoupled from "EBS" designation
      // TODO(wesley): gcp options?
      if (deviceInfo.storageType != null && provider.getCloudCode().equals(Common.CloudType.aws)) {
        Integer numVolumes = deviceInfo.numVolumes;
        Integer diskIops = deviceInfo.diskIops;
        Integer volumeSize = deviceInfo.volumeSize;
        Integer throughput = deviceInfo.throughput;
        Integer billedDiskIops = null;
        Integer billedThroughput = null;
        PriceComponent sizePrice = null;
        PriceComponent piopsPrice = null;
        PriceComponent mibpsPrice = null;
        switch (deviceInfo.storageType) {
          case IO1:
            piopsPrice = PriceComponent.get(provider.getUuid(), region.getCode(), IO1_PIOPS);
            sizePrice = PriceComponent.get(provider.getUuid(), region.getCode(), IO1_SIZE);
            billedDiskIops = diskIops;
            break;
          case IO2:
            piopsPrice = PriceComponent.get(provider.getUuid(), region.getCode(), IO2_PIOPS);
            sizePrice = PriceComponent.get(provider.getUuid(), region.getCode(), IO2_SIZE);
            billedDiskIops = diskIops;
            break;
          case GP2:
            sizePrice = PriceComponent.get(provider.getUuid(), region.getCode(), GP2_SIZE);
            break;
          case GP3:
            piopsPrice = PriceComponent.get(provider.getUuid(), region.getCode(), GP3_PIOPS);
            sizePrice = PriceComponent.get(provider.getUuid(), region.getCode(), GP3_SIZE);
            mibpsPrice = PriceComponent.get(provider.getUuid(), region.getCode(), GP3_THROUGHPUT);
            billedDiskIops = diskIops > gp3FreePiops ? diskIops - gp3FreePiops : null;
            billedThroughput =
                throughput > gp3FreeThroughput ? throughput - gp3FreeThroughput : null;
            break;
          default:
            break;
        }
        if (sizePrice != null) {
          hourlyEBSPrice += (numVolumes * (volumeSize * sizePrice.getPriceDetails().pricePerHour));
        }
        if (piopsPrice != null && billedDiskIops != null) {
          hourlyEBSPrice +=
              (numVolumes * (billedDiskIops * piopsPrice.getPriceDetails().pricePerHour));
        }
        if (mibpsPrice != null && billedThroughput != null) {
          hourlyEBSPrice +=
              (numVolumes
                  * (billedThroughput * mibpsPrice.getPriceDetails().pricePerHour / MIB_IN_GIB));
        }
      }
      if (!params.universePaused) {
        // Node is in Stopped state when universe is paused and when node processes are stopped
        // - and we need to distinguish between the two.
        if (!userIntent.useSpotInstance) {
          hourlyPrice += instancePrice.getPriceDetails().pricePerHour;
        } else {
          if (userIntent.spotPrice > 0.0) {
            hourlyPrice += userIntent.spotPrice;
          } else {
            Pair<String, String> spotPair;
            Double spotPrice;
            switch (provider.getCloudCode()) {
              case aws:
                spotPair = new Pair<String, String>(nodeDetails.getZone(), instanceType);
                spotPrice =
                    spotPrices.computeIfAbsent(
                        spotPair,
                        pair -> {
                          return AWSUtil.getAwsSpotPrice(
                              pair.getFirst(),
                              pair.getSecond(),
                              provider.getUuid().toString(),
                              nodeDetails.getRegion());
                        });
                break;
              case gcp:
                spotPair = new Pair<String, String>(nodeDetails.getRegion(), instanceType);
                spotPrice =
                    spotPrices.computeIfAbsent(
                        spotPair,
                        pair -> {
                          return GCPUtil.getGcpSpotPrice(pair.getFirst(), pair.getSecond());
                        });
                break;
              case azu:
                spotPair = new Pair<String, String>(nodeDetails.getRegion(), instanceType);
                spotPrice =
                    spotPrices.computeIfAbsent(
                        spotPair,
                        pair -> {
                          return AZUtil.getAzuSpotPrice(pair.getFirst(), pair.getSecond());
                        });
                break;
              default:
                spotPrice = Double.NaN;
            }
            hourlyPrice +=
                (!spotPrice.equals(Double.NaN)
                    ? spotPrice
                    : instancePrice.getPriceDetails().pricePerHour);
          }
        }
      }
    }
    hourlyPrice += hourlyEBSPrice;

    // Add price to details
    addCostPerHour(Double.parseDouble(String.format("%.4f", hourlyPrice)));
    addEBSCostPerHour(Double.parseDouble(String.format("%.4f", hourlyEBSPrice)));
  }

  private static OciNodePrice computeOciNodePrice(
      Context context,
      NodeDetails nodeDetails,
      UserIntent userIntent,
      Provider provider,
      Region region,
      String instanceTypeCode) {
    OciNodePrice result = new OciNodePrice();
    String family = OCIPriceUtil.familyFromShape(instanceTypeCode);
    if (family == null) {
      LOG.warn("No OCI pricing family mapping for shape {}", instanceTypeCode);
      result.pricingKnown = false;
      return result;
    }

    PriceComponent ocpuRate =
        context.getPriceComponent(
            provider.getUuid(), region.getCode(), OCIPriceUtil.ocpuComponentCode(family));
    PriceComponent memoryRate =
        context.getPriceComponent(
            provider.getUuid(), region.getCode(), OCIPriceUtil.memoryComponentCode(family));
    if (ocpuRate == null) {
      LOG.warn(
          "Missing OCI OCPU meter {} for region {}",
          OCIPriceUtil.ocpuComponentCode(family),
          region.getCode());
      result.pricingKnown = false;
      return result;
    }

    InstanceType instanceType = context.getInstanceType(provider.getUuid(), instanceTypeCode);
    if (instanceType == null) {
      result.pricingKnown = false;
      return result;
    }

    double ocpus = instanceType.getNumCores() != null ? instanceType.getNumCores() : 0.0;
    double memGb = instanceType.getMemSizeGB() != null ? instanceType.getMemSizeGB() : 0.0;
    double memPricePerHour = memoryRate != null ? memoryRate.getPriceDetails().pricePerHour : 0.0;
    result.instancePricePerHour =
        ocpus * ocpuRate.getPriceDetails().pricePerHour + memGb * memPricePerHour;

    // NVMe is a compute meter (stops with the instance). Families without the meter include the
    // drives in the OCPU rate.
    double nvmeTb = OCIPriceUtil.nvmeTerabytes(instanceType);
    if (nvmeTb > 0) {
      PriceComponent nvmeRate =
          context.getPriceComponent(
              provider.getUuid(), region.getCode(), OCIPriceUtil.nvmeComponentCode(family));
      if (nvmeRate != null) {
        result.instancePricePerHour += nvmeTb * nvmeRate.getPriceDetails().pricePerHour;
      }
    }

    DeviceInfo deviceInfo = userIntent.evaluateDeviceInfoForNode(nodeDetails);
    if (deviceInfo != null
        && deviceInfo.storageType != null
        && deviceInfo.storageType.getCloudType() == Common.CloudType.oci) {
      PriceComponent storageRate =
          context.getPriceComponent(
              provider.getUuid(), region.getCode(), OCIPriceUtil.blockStorageComponentCode());
      PriceComponent vpuRate =
          context.getPriceComponent(
              provider.getUuid(), region.getCode(), OCIPriceUtil.blockVpuComponentCode());
      if (storageRate == null || vpuRate == null) {
        result.pricingKnown = false;
      } else {
        int numVolumes = deviceInfo.numVolumes != null ? deviceInfo.numVolumes : 0;
        int volumeSize = deviceInfo.volumeSize != null ? deviceInfo.volumeSize : 0;
        int vpusPerGb = OCIPriceUtil.vpusPerGb(deviceInfo.storageType);
        result.storagePricePerHour +=
            numVolumes * volumeSize * storageRate.getPriceDetails().pricePerHour;
        result.storagePricePerHour +=
            numVolumes * volumeSize * vpusPerGb * vpuRate.getPriceDetails().pricePerHour;
      }
    }
    return result;
  }

  private static final class OciNodePrice {
    double instancePricePerHour;
    double storagePricePerHour;
    boolean pricingKnown = true;
  }

  /**
   * Computes the estimated price and the CPU, memory, storage, IOPS and throughput used by a
   * universe.
   *
   * @param providerUUID if present, only nodes of this provider are counted.
   * @param nodes the nodes to count resources for.
   * @param params the universe's definition, which supplies clusters and placement.
   * @param context the runtime config and the cached provider and instance type lookups.
   * @param priceForAllNodes if true, the node count and price cover the whole universe, regardless
   *     of {@code nodes}. If false, the price covers only {@code nodes}, and the node count only
   *     the clusters they belong to. Most v1 flows pass true.
   * @return the resources and estimated price of the counted nodes.
   */
  public static UniverseResourceDetails create(
      Optional<UUID> providerUUID,
      Collection<NodeDetails> nodes,
      UniverseDefinitionTaskParams params,
      Context context,
      boolean priceForAllNodes) {
    UniverseResourceDetails details = new UniverseResourceDetails();
    details.gp3FreePiops = context.getConfig().getInt(GP3_FREE_PIOPS_PARAM);
    details.gp3FreeThroughput = context.getConfig().getInt(GP3_FREE_THROUGHPUT_PARAM);
    if (nodes == null) {
      nodes = new ArrayList<>();
    }
    if (!priceForAllNodes) {
      Set<UUID> clusterUUIDs = nodes.stream().map(n -> n.placementUuid).collect(Collectors.toSet());
      for (Cluster cluster : params.clusters) {
        if (!clusterUUIDs.contains(cluster.uuid)) {
          continue;
        }
        PlacementInfo overallPlacement = cluster.getOverallPlacement();
        if (overallPlacement != null) {
          overallPlacement
              .azInfoStream()
              .filter(az -> providerUUID.isEmpty() || providerUUID.get().equals(az.cloud.uuid))
              .mapToInt(az -> az.placementAZ.numNodesInAZ)
              .forEach(num -> details.numNodes += num);
        }
      }
    } else {
      for (Cluster cluster : params.clusters) {
        details.addNumNodes(cluster.userIntent.numNodes);
      }
    }
    Collection<NodeDetails> providerNodes = new ArrayList<>();
    boolean isK8s = Util.isKubernetesBasedUniverse(params);
    Map<UUID, UUID> providerUUIDByAZ = new HashMap<>();
    for (NodeDetails node : nodes) {
      Cluster cluster = params.getClusterByUuid(node.placementUuid);
      // Additional caching for the case if node has incorrect az, so that we will not end up with
      // db query per node.
      UUID nodeProviderUUID =
          providerUUIDByAZ.computeIfAbsent(node.azUuid, cluster::getProviderUUIDByAZ);

      if (providerUUID.isPresent() && !Objects.equals(providerUUID.get(), nodeProviderUUID)) {
        continue;
      }
      providerNodes.add(node);
      UserIntent userIntent = cluster.userIntent;
      Provider provider = context.getProvider(nodeProviderUUID);
      if (node.isActive()) {
        DeviceInfo deviceInfo = userIntent.evaluateDeviceInfoForNode(node);
        if (deviceInfo != null && deviceInfo.volumeSize != null && deviceInfo.numVolumes != null) {
          details.addVolumeCount(deviceInfo.numVolumes);
          details.addVolumeSizeGB(deviceInfo.volumeSize * deviceInfo.numVolumes);

          if (deviceInfo.diskIops != null) {
            details.gp3FreePiops = deviceInfo.diskIops;
          }
          if (deviceInfo.throughput != null) {
            details.gp3FreeThroughput = deviceInfo.throughput;
          }
        }
        if (node.cloudInfo != null && node.cloudInfo.az != null) {
          details.addAz(node.cloudInfo.az);
          // If we have resource spec use that.
          UserIntent.K8SNodeResourceSpec tserverK8SNodeResourceSpec = isK8s ?
              userIntent.getTserverK8SNodeResourceSpec(provider.getUuid()) : null;
          if (tserverK8SNodeResourceSpec != null) {
            if (node.isTserver) {
              details.addMemSizeGB(tserverK8SNodeResourceSpec.memoryGib);
              details.addNumCores(tserverK8SNodeResourceSpec.cpuCoreCount);
            }
            // Check for master and add its resources too
            UserIntent.K8SNodeResourceSpec masterK8SNodeResourceSpec =
                userIntent.getMasterK8SNodeResourceSpec(provider.getUuid());
            if (masterK8SNodeResourceSpec != null) {
              if (node.isMaster) {
                details.addMemSizeGB(masterK8SNodeResourceSpec.memoryGib);
                details.addNumCores(masterK8SNodeResourceSpec.cpuCoreCount);
              }
            }
          } else {
            if (node.cloudInfo.instance_type != null) {
              InstanceType instanceType =
                  context.getInstanceType(provider.getUuid(), node.cloudInfo.instance_type);
              if (instanceType == null) {
                LOG.error(
                    "Couldn't find instance type "
                        + node.cloudInfo.instance_type
                        + " for provider "
                        + provider.getCloudCode());
              } else {
                details.addMemSizeGB(instanceType.getMemSizeGB());
                details.addNumCores(instanceType.getNumCores());
              }
            }
          }
        }
      }
    }
    // V1 API usually uses all the nodes for price calculation,
    // but for V2 API we take only passed nodes into account.
    details.addPrice(priceForAllNodes ? params.nodeDetailsSet : providerNodes, params, context);
    return details;
  }

  /** Resource estimate for each provider represented by {@code nodes} */
  public static Map<UUID, UniverseResourceDetails> createPerProvider(
      Collection<NodeDetails> nodes, UniverseDefinitionTaskParams params, Context context) {
    Set<UUID> allProviderUUIDs =
        nodes.stream()
            .map(n -> params.getClusterByUuid(n.placementUuid))
            .filter(Objects::nonNull)
            .flatMap(c -> c.userIntent.getAllProviderUUIDs().stream())
            .collect(Collectors.toSet());
    Map<UUID, UniverseResourceDetails> result = new HashMap<>();
    allProviderUUIDs.forEach(
        providerUUID -> {
          result.put(
              providerUUID, create(Optional.of(providerUUID), nodes, params, context, false));
        });
    return result;
  }

  @Value
  public static class Context {
    Config config;
    Map<UUID, Provider> providerMap;
    Map<ProviderAndRegion, Region> regionsMap;
    Map<InstanceTypeKey, InstanceType> instanceTypeMap;
    Map<PriceComponentKey, PriceComponent> priceComponentMap;
    boolean isCreateOrEdit;

    public Context(Config config, Universe universe) {
      this(
          config,
          Customer.get(universe.getCustomerId()),
          Collections.singletonList(universe.getUniverseDetails()));
    }

    public Context(Config config, Customer customer, UniverseDefinitionTaskParams universeParams) {
      this(config, customer, Collections.singletonList(universeParams));
    }

    public Context(
        Config config,
        Customer customer,
        UniverseDefinitionTaskParams universeParams,
        boolean isCreateOrEdit) {
      this(config, customer, Collections.singletonList(universeParams), isCreateOrEdit);
    }

    public Context(
        Config config, Customer customer, Collection<UniverseDefinitionTaskParams> universeParams) {
      this(config, customer, universeParams, false);
    }

    public Context(
        Config config,
        Customer customer,
        Collection<UniverseDefinitionTaskParams> universeParams,
        boolean isCreateOrEdit) {
      this.config = config;
      this.isCreateOrEdit = isCreateOrEdit;
      providerMap =
          Provider.getAll(customer.getUuid()).stream()
              .collect(Collectors.toMap(provider -> provider.getUuid(), Function.identity()));

      Set<InstanceTypeKey> instanceTypes =
          universeParams.stream()
              .filter(ud -> ud.nodeDetailsSet != null)
              .flatMap(
                  ud ->
                      ud.nodeDetailsSet.stream()
                          .filter(nodeDetails -> ud.universePaused || isNodeCounted(nodeDetails))
                          .filter(nodeDetails -> nodeDetails.cloudInfo != null)
                          .filter(nodeDetails -> nodeDetails.cloudInfo.instance_type != null)
                          .map(
                              nodeDetails ->
                                  new InstanceTypeKey()
                                      .setProviderUuid(
                                          ud.searchProviderUUIDByAz(nodeDetails.azUuid))
                                      .setInstanceTypeCode(nodeDetails.cloudInfo.instance_type)))
              .collect(Collectors.toSet());

      instanceTypeMap =
          InstanceType.findByKeys(instanceTypes).stream()
              .collect(Collectors.toMap(InstanceType::getIdKey, Function.identity()));

      Set<ProviderAndRegion> providersAndRegions =
          universeParams.stream()
              .filter(ud -> ud.nodeDetailsSet != null)
              .flatMap(
                  ud ->
                      ud.nodeDetailsSet.stream()
                          .filter(nodeDetails -> ud.universePaused || isNodeCounted(nodeDetails))
                          .filter(nodeDetails -> nodeDetails.cloudInfo != null)
                          .filter(nodeDetails -> nodeDetails.cloudInfo.region != null)
                          .map(
                              nodeDetails ->
                                  new ProviderAndRegion(
                                      ud.searchProviderUUIDByAz(nodeDetails.azUuid),
                                      nodeDetails.getRegion())))
              .collect(Collectors.toSet());

      regionsMap =
          Region.findByKeys(providersAndRegions).stream()
              .collect(Collectors.toMap(ProviderAndRegion::from, Function.identity()));

      priceComponentMap =
          PriceComponent.findByProvidersAndRegions(providersAndRegions).stream()
              .collect(Collectors.toMap(PriceComponent::getIdKey, Function.identity()));
    }

    public Provider getProvider(UUID uuid) {
      return providerMap.get(uuid);
    }

    public Region getRegion(UUID providerUuid, String code) {
      return regionsMap.get(new ProviderAndRegion(providerUuid, code));
    }

    public InstanceType getInstanceType(UUID providerUuid, String code) {
      return instanceTypeMap.get(
          new InstanceTypeKey().setProviderUuid(providerUuid).setInstanceTypeCode(code));
    }

    public PriceComponent getPriceComponent(
        UUID providerUuid, String regionCode, String componentCode) {
      return priceComponentMap.get(
          PriceComponentKey.create(providerUuid, regionCode, componentCode));
    }

    // This method checks only the status of the node.
    // If the universe is paused, it filters out the nodes.
    public boolean isNodeCounted(NodeDetails nodeDetails) {
      if (isCreateOrEdit) {
        // In case we calculate cost for 'to be' universe during create or edit - count nodes,
        // which will be added and avoid counting ones, which are going to be removed.
        return (nodeDetails.isNodeRunning() || nodeDetails.state == NodeState.ToBeAdded)
            && nodeDetails.state != NodeState.ToBeRemoved;
      } else {
        return nodeDetails.isNodeRunning();
      }
    }
  }
}
