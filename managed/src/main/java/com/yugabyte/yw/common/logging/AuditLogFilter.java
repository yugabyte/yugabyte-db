// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.logging;

import ch.qos.logback.classic.spi.ILoggingEvent;
import ch.qos.logback.core.filter.Filter;
import ch.qos.logback.core.spi.FilterReply;
import lombok.Setter;

/**
 * Keeps audit entries out of an appender unless {@code allow} is set. A class, because logback no
 * longer evaluates Janino expressions in filters: it only warns, and the filter matches nothing.
 */
@Setter
public class AuditLogFilter extends Filter<ILoggingEvent> {

  private boolean allow;

  @Override
  public FilterReply decide(ILoggingEvent event) {
    return !allow && "audit".equals(event.getMDCPropertyMap().get("logType"))
        ? FilterReply.DENY
        : FilterReply.NEUTRAL;
  }
}
