// Copyright (c) YugabyteDB, Inc.
package api.v2.mappers;

import api.v2.models.Universe;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.inject.StaticInjectorHolder;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseResp;
import java.time.ZoneOffset;
import play.libs.Json;

public abstract class UniverseRespDecorator implements UniverseRespMapper {
  private final UniverseRespMapper delegate;

  public UniverseRespDecorator(UniverseRespMapper delegate) {
    this.delegate = delegate;
  }

  @Override
  public Universe toV2Universe(
      com.yugabyte.yw.forms.UniverseResp v1UniverseResp, com.yugabyte.yw.models.Universe universe) {
    Universe v2Universe = delegate.toV2Universe(v1UniverseResp, universe);
    if (v1UniverseResp == null) {
      return v2Universe;
    }

    // v1UniverseResp shows provider specifications as v1 does, which hides the provider_specs of a
    // single-provider cluster that uses them and depends on yb.multicloud.enabled. Both conversions
    // only touch clusters with exactly one specification, so the copy is skipped without one: the
    // UI polls this endpoint.
    if (universe != null && hasSingleProviderSpecification(universe)) {
      UniverseDefinitionTaskParams details =
          Json.fromJson(
              Json.toJson(universe.getUniverseDetails()), UniverseDefinitionTaskParams.class);
      UniverseResp.copyClusterRegions(universe.getUniverseDetails(), details);
      Util.convertSingleProviderSpecsToOldSchemaForV2(
          StaticInjectorHolder.injector().instanceOf(RuntimeConfGetter.class), details);
      v2Universe.setSpec(UniverseDefinitionTaskParamsMapper.INSTANCE.toV2UniverseSpec(details));
    }
    // Fill out the rest of the universe info field using top-level properties from v1 UniverseResp.
    v2Universe.getSpec().setName(v1UniverseResp.name);
    delegate.fillV2UniverseInfoFromV1UniverseResp(v1UniverseResp, v2Universe.getInfo());
    // Same source as v1 UniverseResp.platformVersion (injected since platformVersion is no longer
    // in universe details).
    v2Universe.getInfo().setPlatformVersion(v1UniverseResp.platformVersion);
    // Use the platformUrl already resolved on the v1 wrapper (which prefers the local HA instance
    // address) so ybaUrl matches the YBA serving the request after any switchover.
    if (v1UniverseResp.universeDetails != null) {
      v2Universe.getInfo().setYbaUrl(v1UniverseResp.universeDetails.getPlatformUrl());
    }
    // Creation date is not mapped by fillV2UniverseInfoFromV1UniverseResp as v1UniverseResp returns
    // the date as a string. To avoid parsing the date string and assuming some specific locale,
    // we just set the date directly from the Date object.
    if (universe != null) {
      v2Universe
          .getInfo()
          .setCreationDate(universe.getCreationDate().toInstant().atOffset(ZoneOffset.UTC));
    }
    return v2Universe;
  }

  private static boolean hasSingleProviderSpecification(com.yugabyte.yw.models.Universe universe) {
    return universe.getUniverseDetails().clusters.stream()
        .anyMatch(
            c ->
                c.userIntent.providerSpecifications != null
                    && c.userIntent.providerSpecifications.size() == 1);
  }
}
