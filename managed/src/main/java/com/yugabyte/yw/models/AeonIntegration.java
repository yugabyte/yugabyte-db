// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.models;

import com.fasterxml.jackson.annotation.JsonIgnore;
import com.yugabyte.yw.models.helpers.aeon.AeonIngestKey;
import io.ebean.ExpressionList;
import io.ebean.Finder;
import io.ebean.Model;
import io.ebean.annotation.DbJson;
import io.ebean.annotation.Encrypted;
import jakarta.persistence.Entity;
import jakarta.persistence.EnumType;
import jakarta.persistence.Enumerated;
import jakarta.persistence.Id;
import jakarta.persistence.Table;
import java.util.ArrayList;
import java.util.Date;
import java.util.List;
import java.util.Optional;
import java.util.UUID;
import lombok.Data;
import lombok.EqualsAndHashCode;
import lombok.ToString;

/**
 * A connection to a YugabyteDB Anywhere integration in YugabyteDB Aeon (YBM).
 *
 * <p>The customer creates the integration in YBM and pastes its service key and YBM's URL here. YBA
 * uses the service key to mint the integration keys its collectors push data to YBM with, and
 * rotates them. A universe registered in connected mode names the integration as its destination.
 *
 * <p>The API calls YBM directly; what involves collectors - pushing the integration, revoking a key
 * once every collector has its replacement, removing a deleted integration - is done by {@code
 * PACollectorSync}.
 */
@Data
@EqualsAndHashCode(callSuper = false)
@Entity
@Table(name = "aeon_integration")
public class AeonIntegration extends Model {

  public enum State {
    ACTIVE,
    /** Its keys are revoked; the row goes once it is off every collector. */
    DELETING
  }

  @Id private UUID uuid;

  private UUID customerUUID;

  private String name;

  /** YBM's base URL, such as https://cloud.yugabyte.com. */
  private String ybmUrl;

  /** Where collectors push to: YBM's ingest endpoint unless set otherwise, as BYOC does. */
  private String ingestUrl;

  /**
   * How often the DB nodes of the universes sending through this integration are scraped for it, in
   * seconds. A universe records what its nodes were last given in {@code
   * paMetricsScrapeIntervalSec}.
   */
  private int metricsScrapeIntervalSec = DEFAULT_METRICS_SCRAPE_INTERVAL_SEC;

  public static final int DEFAULT_METRICS_SCRAPE_INTERVAL_SEC = 30;

  @Encrypted @ToString.Exclude @JsonIgnore private String serviceKey;

  // Read from the service key's token.
  private UUID ybmAccountId;
  private UUID ybmProjectId;
  private UUID ybmIntegrationId;

  /**
   * The keys YBA holds, in the order they were minted. The last is the one collectors are given;
   * any other is on its way out and is revoked once every collector has the newest.
   */
  @DbJson @Encrypted @ToString.Exclude private List<AeonIngestKey> ingestKeys = new ArrayList<>();

  @Enumerated(EnumType.STRING)
  private State state = State.ACTIVE;

  /** Why the last attempt to bring the integration up to date failed; cleared when one succeeds. */
  private String lastError;

  private Date lastErrorTime;

  private Date createTime;

  private Date updateTime;

  @JsonIgnore
  public boolean isDeleting() {
    return state == State.DELETING;
  }

  @JsonIgnore
  public Optional<AeonIngestKey> currentKey() {
    // By position, not creation time: two keys minted within the same second carry the same time.
    return ingestKeys == null || ingestKeys.isEmpty()
        ? Optional.empty()
        : Optional.of(ingestKeys.get(ingestKeys.size() - 1));
  }

  /** The keys other than the current one. */
  @JsonIgnore
  public List<AeonIngestKey> retiringKeys() {
    Optional<AeonIngestKey> current = currentKey();
    return ingestKeys == null
        ? List.of()
        : ingestKeys.stream().filter(k -> current.map(c -> c != k).orElse(true)).toList();
  }

  private static final Finder<UUID, AeonIntegration> find =
      new Finder<UUID, AeonIntegration>(AeonIntegration.class) {};

  public static ExpressionList<AeonIntegration> createQuery() {
    return find.query().where();
  }

  public static Optional<AeonIntegration> get(UUID customerUuid, UUID uuid) {
    return createQuery().eq("customerUUID", customerUuid).idEq(uuid).findOneOrEmpty();
  }

  public static List<AeonIntegration> list(UUID customerUuid) {
    return createQuery().eq("customerUUID", customerUuid).orderBy("name").findList();
  }
}
