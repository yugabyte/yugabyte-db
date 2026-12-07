// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.supportbundle;

import com.typesafe.config.Config;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import lombok.Value;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.lang3.StringUtils;

/**
 * Names of YBA's application log files, built from the logging config that logback.xml names them
 * with: the live {@code <prefix>application.log} and archives {@code
 * <prefix>application-log-<rollover pattern>.<index>.gz}.
 */
@Slf4j
@Value
public class ApplicationLogFileNames {

  public static final String REGEX_PATTERN_KEY = "yb.support_bundle.application_logs_regex_pattern";
  public static final String SDF_PATTERN_KEY = "yb.support_bundle.application_logs_sdf_pattern";
  private static final String FILE_NAME_PREFIX_KEY = "yb.logging.fileNamePrefix";
  private static final String ROLLOVER_PATTERN_KEY = "yb.logging.rollover_pattern";
  // logback.xml's default when no rollover pattern is set.
  private static final String DEFAULT_ROLLOVER_PATTERN = "yyyy-MM-dd";
  // Names are built only from what yba_utils.sh can convert to strptime, so that v1 and v2 read
  // the same names: these date fields and separators, and a prefix without ' or %.
  private static final Pattern DATE_FIELD = Pattern.compile("yyyy|MM|dd|HH|mm|ss");
  private static final Pattern SUPPORTED_ROLLOVER_PATTERN =
      Pattern.compile("(?:yyyy|MM|dd|HH|mm|ss|[^A-Za-z'])+");
  private static final String UNSUPPORTED_PREFIX_CHARS = "'%";

  String liveLogName;
  // Matches the archive names, which archiveSdfPattern then dates.
  String archiveRegex;
  String archiveSdfPattern;

  /**
   * Reads the names from the global runtime config. The support bundle regex and SDF keys predate
   * the prefix and rollover pattern settings, so each still wins when overridden, in a config file
   * or through the runtime config API. They are also used when the prefix or rollover pattern can't
   * be converted.
   */
  public static ApplicationLogFileNames fromConfig(Config globalConf) {
    String prefix = StringUtils.defaultString(globalConf.getString(FILE_NAME_PREFIX_KEY));
    String rolloverPattern =
        StringUtils.defaultIfBlank(
            globalConf.getString(ROLLOVER_PATTERN_KEY), DEFAULT_ROLLOVER_PATTERN);
    String liveLogName = prefix + "application.log";
    if (!SUPPORTED_ROLLOVER_PATTERN.matcher(rolloverPattern).matches()
        || StringUtils.containsAny(prefix, UNSUPPORTED_PREFIX_CHARS)) {
      log.warn(
          "Can't build archive names from file name prefix '{}' and rollover pattern '{}';"
              + " matching archives with {}",
          prefix,
          rolloverPattern,
          REGEX_PATTERN_KEY);
      return new ApplicationLogFileNames(
          liveLogName,
          globalConf.getString(REGEX_PATTERN_KEY),
          globalConf.getString(SDF_PATTERN_KEY));
    }
    String archiveStem = prefix + "application-log-";
    String archiveRegex =
        isOverridden(globalConf, REGEX_PATTERN_KEY)
            ? globalConf.getString(REGEX_PATTERN_KEY)
            : escapeRegex(archiveStem) + dateRegex(rolloverPattern) + "(\\.\\d+)?(\\.gz)?";
    String archiveSdfPattern =
        isOverridden(globalConf, SDF_PATTERN_KEY)
            ? globalConf.getString(SDF_PATTERN_KEY)
            : "'" + archiveStem + "'" + rolloverPattern;
    return new ApplicationLogFileNames(liveLogName, archiveRegex, archiveSdfPattern);
  }

  // A value from anywhere but reference.conf: a config file or a runtime config entry.
  private static boolean isOverridden(Config globalConf, String key) {
    return globalConf.hasPath(key)
        && !"reference.conf".equals(globalConf.getValue(key).origin().resource());
  }

  private static String dateRegex(String rolloverPattern) {
    StringBuilder regex = new StringBuilder();
    Matcher field = DATE_FIELD.matcher(rolloverPattern);
    int end = 0;
    while (field.find()) {
      regex.append(escapeRegex(rolloverPattern.substring(end, field.start())));
      regex.append(field.group().length() == 4 ? "\\d{4}" : "\\d{2}");
      end = field.end();
    }
    return regex.append(escapeRegex(rolloverPattern.substring(end))).toString();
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
