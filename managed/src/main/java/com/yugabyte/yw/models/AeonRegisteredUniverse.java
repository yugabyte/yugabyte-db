// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.models;

import io.ebean.Finder;
import io.ebean.Model;
import jakarta.persistence.Entity;
import jakarta.persistence.Id;
import jakarta.persistence.Table;
import java.util.Date;
import java.util.List;
import java.util.UUID;
import lombok.Data;
import lombok.EqualsAndHashCode;
import lombok.experimental.Accessors;

/**
 * A universe YBA has registered with YBM through an Aeon integration. The row outlives the
 * universe's use of the integration, and the universe itself, until YBM has deregistered it.
 */
@Data
@Accessors(chain = true)
@EqualsAndHashCode(callSuper = false)
@Entity
@Table(name = "aeon_registered_universe")
public class AeonRegisteredUniverse extends Model {

  @Id private UUID universeUuid;

  private UUID integrationUuid;

  private Date registerTime;

  private static final Finder<UUID, AeonRegisteredUniverse> find =
      new Finder<>(AeonRegisteredUniverse.class) {};

  public static List<AeonRegisteredUniverse> listFor(UUID integrationUuid) {
    return find.query().where().eq("integrationUuid", integrationUuid).findList();
  }

  public static AeonRegisteredUniverse get(UUID universeUuid) {
    return find.byId(universeUuid);
  }
}
