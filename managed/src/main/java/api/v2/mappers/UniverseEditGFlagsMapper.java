// Copyright (c) YugabyteDB, Inc.
package api.v2.mappers;

import api.v2.models.UniverseEditGFlags;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.gflags.SpecificGFlags;
import com.yugabyte.yw.common.gflags.SpecificGFlags.PerProcessFlags;
import com.yugabyte.yw.forms.GFlagsUpgradeParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import java.util.ArrayList;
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

              SpecificGFlags current = cluster.userIntent.specificGFlags;
              if (current == null || current.isInheritFromPrimary()) {
                current = new SpecificGFlags();
              }
              SpecificGFlags merged = new SpecificGFlags();
              merged.setPerProcessFlags(
                  mergePerProcessFlags(
                      current.getPerProcessFlags(),
                      clusterGFlags.getMaster(),
                      clusterGFlags.getTserver()));
              Map<UUID, PerProcessFlags> perAZ = new HashMap<>();
              if (current.getPerAZ() != null) {
                current
                    .getPerAZ()
                    .forEach((azUuid, flags) -> perAZ.put(azUuid, copyPerProcessFlags(flags)));
              }
              if (clusterGFlags.getAzGflags() != null) {
                clusterGFlags
                    .getAzGflags()
                    .forEach(
                        (azUuid, azGFlags) -> {
                          UUID uuid = UUID.fromString(azUuid);
                          perAZ.put(
                              uuid,
                              mergePerProcessFlags(
                                  perAZ.get(uuid), azGFlags.getMaster(), azGFlags.getTserver()));
                        });
              }
              merged.setPerAZ(perAZ);
              if (clusterGFlags.getGflagGroups() != null) {
                merged.setGflagGroups(
                    UniverseDefinitionTaskParamsMapper.INSTANCE.mapGroupNameList(
                        clusterGFlags.getGflagGroups()));
              } else if (current.getGflagGroups() != null) {
                merged.setGflagGroups(new ArrayList<>(current.getGflagGroups()));
              }
              cluster.userIntent.specificGFlags = merged;
            });
    return targetClusters;
  }

  private static PerProcessFlags mergePerProcessFlags(
      @Nullable PerProcessFlags current,
      @Nullable Map<String, String> master,
      @Nullable Map<String, String> tserver) {
    PerProcessFlags merged = copyPerProcessFlags(current);
    if (master != null) {
      merged.value.put(ServerType.MASTER, new HashMap<>(master));
    }
    if (tserver != null) {
      merged.value.put(ServerType.TSERVER, new HashMap<>(tserver));
    }
    return merged;
  }

  private static PerProcessFlags copyPerProcessFlags(@Nullable PerProcessFlags current) {
    PerProcessFlags copy = new PerProcessFlags();
    if (current != null && current.value != null) {
      current.value.forEach(
          (process, flags) -> {
            if (flags != null) {
              copy.value.put(process, new HashMap<>(flags));
            }
          });
    }
    return copy;
  }
}
