// Copyright (c) YugabyteDB, Inc.
package api.v2.mappers;

import api.v2.models.UniverseEditGFlags;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.common.gflags.SpecificGFlags;
import com.yugabyte.yw.common.gflags.SpecificGFlags.PerProcessFlags;
import com.yugabyte.yw.forms.GFlagsUpgradeParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ClusterType;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import javax.annotation.Nullable;
import org.mapstruct.Mapper;
import org.mapstruct.Mapping;
import org.mapstruct.MappingTarget;
import org.mapstruct.factory.Mappers;
import play.mvc.Http.Status;

@Mapper(uses = UpgradeOptionEnumMapper.class, config = CentralConfig.class)
public interface UniverseEditGFlagsMapper {
  UniverseEditGFlagsMapper INSTANCE = Mappers.getMapper(UniverseEditGFlagsMapper.class);

  @Mapping(target = "sleepAfterTServerRestartMillis", source = "sleepAfterTserverRestartMillis")
  @Mapping(target = "clusters", source = "source")
  GFlagsUpgradeParams copyToV1GFlagsUpgradeParams(
      UniverseEditGFlags source, @MappingTarget GFlagsUpgradeParams target);

  default List<Cluster> updateClusterGFlags(
      UniverseEditGFlags source, @MappingTarget List<Cluster> targetClusters) {
    if (source.getUniverseGflags() == null) {
      return targetClusters;
    }

    SpecificGFlags primaryGFlags =
        targetClusters.stream()
            .filter(c -> c.clusterType == ClusterType.PRIMARY)
            .findFirst()
            .map(c -> c.userIntent.specificGFlags)
            .orElse(null);
    source
        .getUniverseGflags()
        .forEach(
            (clusterUuid, clusterGFlags) -> {
              Cluster cluster =
                  targetClusters.stream()
                      .filter(c -> c.uuid.equals(UUID.fromString(clusterUuid)))
                      .findAny()
                      .orElse(null);
              if (cluster == null) {
                throw new PlatformServiceException(
                    Status.NOT_FOUND, "Cluster ID not found " + clusterUuid);
              }

              SpecificGFlags current =
                  GFlagsUtil.areGflagsInheritedFromPrimary(cluster)
                      ? primaryGFlags
                      : cluster.userIntent.specificGFlags;
              SpecificGFlags updatedGFlags =
                  current == null ? new SpecificGFlags() : current.clone();
              updatedGFlags.setInheritFromPrimary(false);
              updatedGFlags.setPerProcessFlags(
                  updatePerProcessFlags(
                      updatedGFlags.getPerProcessFlags(),
                      clusterGFlags.getMaster(),
                      clusterGFlags.getTserver()));
              if (clusterGFlags.getAzGflags() != null) {
                clusterGFlags
                    .getAzGflags()
                    .forEach(
                        (azUuid, azGFlags) -> {
                          UUID uuid = UUID.fromString(azUuid);
                          updatedGFlags
                              .getPerAZ()
                              .put(
                                  uuid,
                                  updatePerProcessFlags(
                                      updatedGFlags.getPerAZ().get(uuid),
                                      azGFlags.getMaster(),
                                      azGFlags.getTserver()));
                        });
              }
              if (clusterGFlags.getGflagGroups() != null) {
                updatedGFlags.setGflagGroups(
                    UniverseDefinitionTaskParamsMapper.INSTANCE.mapGroupNameList(
                        clusterGFlags.getGflagGroups()));
              }
              cluster.userIntent.specificGFlags = updatedGFlags;
            });
    return targetClusters;
  }

  private static PerProcessFlags updatePerProcessFlags(
      @Nullable PerProcessFlags flags,
      @Nullable Map<String, String> master,
      @Nullable Map<String, String> tserver) {
    PerProcessFlags updatedFlags = flags == null ? new PerProcessFlags() : flags;
    if (master != null) {
      updatedFlags.value.put(ServerType.MASTER, new HashMap<>(master));
    }
    if (tserver != null) {
      updatedFlags.value.put(ServerType.TSERVER, new HashMap<>(tserver));
    }
    return updatedFlags;
  }
}
