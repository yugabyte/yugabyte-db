// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.logging;

import ch.qos.logback.classic.spi.ILoggingEvent;
import ch.qos.logback.core.filter.Filter;
import ch.qos.logback.core.spi.FilterReply;
import lombok.Setter;

/**
 * Denies audit entries unless {@code allow} is set. Not a Janino expression in logback.xml: logback
 * 1.5.13+ ignores those with only a warning, which lets every entry through.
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
