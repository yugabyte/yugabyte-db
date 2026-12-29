// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.models.helpers.aeon;

import java.util.Date;
import java.util.UUID;
import lombok.Data;
import lombok.ToString;
import lombok.experimental.Accessors;

/**
 * An integration key YBA minted with its Aeon integration's service key, which its collectors
 * present to YBM's ingest endpoint as a bearer token.
 */
@Data
@Accessors(chain = true)
public class AeonIngestKey {
  /** YBM's id of the key, which is also its token's jti. */
  private UUID id;

  @ToString.Exclude private String token;

  private Date createTime;

  /** When YBM stops accepting the key. */
  private Date expiryTime;
}
