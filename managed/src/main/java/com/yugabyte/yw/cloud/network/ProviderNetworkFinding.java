// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.cloud.network;

/**
 * A failed check of a provider network.
 *
 * @param field path of the field of the v2 ProviderValidationSpec the error is about; empty for the
 *     whole provider
 * @param check the kind of check
 * @param message what is wrong
 */
public record ProviderNetworkFinding(String field, Check check, String message) {

  /** Kinds of checks, as in the v2 ProviderValidationCheck. */
  public enum Check {
    PROVIDER,
    PORT,
    CIDR_OVERLAP,
    YBA_CONNECTION,
    INTERNAL
  }
}
