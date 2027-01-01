// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.cloud.network;

import java.util.Optional;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import javax.annotation.Nullable;

/** An IPv4 CIDR block, such as 10.0.1.0/24. A plain address is a /32. */
public final class Ipv4Cidr {

  private static final Pattern CIDR =
      Pattern.compile("^(\\d{1,3})\\.(\\d{1,3})\\.(\\d{1,3})\\.(\\d{1,3})(?:/(\\d{1,2}))?$");

  public static final Ipv4Cidr ANY = new Ipv4Cidr(0L, 0);

  private final long first;
  private final int prefix;

  private Ipv4Cidr(long address, int prefix) {
    this.prefix = prefix;
    this.first = address & mask(prefix);
  }

  /** The block, or empty for a value that isn't an IPv4 address or CIDR (e.g. an IPv6 one). */
  public static Optional<Ipv4Cidr> parse(@Nullable String value) {
    if (value == null) {
      return Optional.empty();
    }
    Matcher m = CIDR.matcher(value.trim());
    if (!m.matches()) {
      return Optional.empty();
    }
    long address = 0;
    for (int i = 1; i <= 4; i++) {
      int octet = Integer.parseInt(m.group(i));
      if (octet > 255) {
        return Optional.empty();
      }
      address = (address << 8) | octet;
    }
    int prefix = m.group(5) == null ? 32 : Integer.parseInt(m.group(5));
    if (prefix > 32) {
      return Optional.empty();
    }
    return Optional.of(new Ipv4Cidr(address, prefix));
  }

  private static long mask(int prefix) {
    return prefix == 0 ? 0L : (0xFFFFFFFFL << (32 - prefix)) & 0xFFFFFFFFL;
  }

  private long last() {
    return first | (~mask(prefix) & 0xFFFFFFFFL);
  }

  /** Whether every address of {@code other} is in this block. */
  public boolean contains(Ipv4Cidr other) {
    return other.first >= first && other.last() <= last();
  }

  /** Whether this block and {@code other} have an address in common. */
  public boolean overlaps(Ipv4Cidr other) {
    return first <= other.last() && other.first <= last();
  }

  @Override
  public boolean equals(Object o) {
    return o instanceof Ipv4Cidr
        && ((Ipv4Cidr) o).first == first
        && ((Ipv4Cidr) o).prefix == prefix;
  }

  @Override
  public int hashCode() {
    return Long.hashCode(first) * 31 + prefix;
  }

  @Override
  public String toString() {
    return String.format(
            "%d.%d.%d.%d",
            (first >> 24) & 255, (first >> 16) & 255, (first >> 8) & 255, first & 255)
        + "/"
        + prefix;
  }
}
