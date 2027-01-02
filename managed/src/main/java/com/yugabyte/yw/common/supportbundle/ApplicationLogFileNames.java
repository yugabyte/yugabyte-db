// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.supportbundle;

import com.typesafe.config.Config;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import lombok.Value;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.lang3.StringUtils;

/**
 * Names of YBA's application log files under the file name prefix logback.xml writes them with: the
 * live {@code <prefix>application.log} and the daily archives {@code
 * <prefix>application-log-<yyyy-MM-dd>.<index>.gz}.
 */
@Slf4j
@Value
public class ApplicationLogFileNames {

  private static final String LIVE_LOG_NAME = "application.log";
  private static final String ARCHIVE_STEM = "application-log-";
  // yba_utils.sh can't convert ' or % in a prefix to strptime.
  private static final String UNSUPPORTED_PREFIX_CHARS = "'%";

  String liveLogName;
  // Matches the archive names, which archiveSdfPattern then dates.
  String archiveRegex;
  String archiveSdfPattern;

  /**
   * Reads the names from the global runtime config. Archive names come from the support bundle
   * regex and SDF keys, unless a prefix is set and neither key is overridden, in a config file or
   * through the runtime config API.
   */
  public static ApplicationLogFileNames fromConfig(Config globalConf) {
    String regexKey = GlobalConfKeys.supportBundleApplicationLogsRegexPattern.getKey();
    String sdfKey = GlobalConfKeys.supportBundleApplicationLogsSdfPattern.getKey();
    String prefix =
        StringUtils.defaultString(
            globalConf.getString(GlobalConfKeys.applicationLogFileNamePrefix.getKey()));
    if (prefix.contains("/")) {
      // logback writes these logs to another directory, which neither v1 nor v2 bundles read.
      log.warn("Support bundles can't collect application logs with file name prefix '{}'", prefix);
      prefix = "";
    }
    String liveLogName = prefix + LIVE_LOG_NAME;
    boolean useKeys =
        prefix.isEmpty() || isOverridden(globalConf, regexKey) || isOverridden(globalConf, sdfKey);
    if (!useKeys && StringUtils.containsAny(prefix, UNSUPPORTED_PREFIX_CHARS)) {
      log.warn(
          "Can't build archive names from file name prefix '{}'; matching archives with {}",
          prefix,
          regexKey);
      useKeys = true;
    }
    if (useKeys) {
      return new ApplicationLogFileNames(
          liveLogName, globalConf.getString(regexKey), globalConf.getString(sdfKey));
    }
    String archiveStem = prefix + ARCHIVE_STEM;
    return new ApplicationLogFileNames(
        liveLogName,
        escapeRegex(archiveStem) + "\\d{4}-\\d{2}-\\d{2}(\\.\\d+)?(\\.gz)?",
        "'" + archiveStem + "'yyyy-MM-dd");
  }

  // A value from anywhere but reference.conf: a config file or a runtime config entry.
  private static boolean isOverridden(Config globalConf, String key) {
    return globalConf.hasPath(key)
        && !"reference.conf".equals(globalConf.getValue(key).origin().resource());
  }

  // Backslash escapes rather than Pattern.quote, because yba_utils.sh matches with Python's re,
  // which has no \Q...\E.
  private static String escapeRegex(String text) {
    StringBuilder escaped = new StringBuilder();
    for (char c : text.toCharArray()) {
      if (c < 128 && !Character.isLetterOrDigit(c) && c != '_') {
        escaped.append('\\');
      }
      escaped.append(c);
    }
    return escaped.toString();
  }
}
