// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.supportbundle;

import com.typesafe.config.Config;
import com.yugabyte.yw.models.RuntimeConfigEntry;
import com.yugabyte.yw.models.ScopedRuntimeConfig;
import lombok.Value;
import org.apache.commons.lang3.StringUtils;

/**
 * Names of YBA's application log files, built from the logging config that logback.xml names them
 * with: the live {@code <prefix>application.log} and archives {@code
 * <prefix>application-log-<rollover pattern>.<index>.gz}.
 */
@Value
public class ApplicationLogFileNames {

  public static final String REGEX_PATTERN_KEY = "yb.support_bundle.application_logs_regex_pattern";
  public static final String SDF_PATTERN_KEY = "yb.support_bundle.application_logs_sdf_pattern";
  private static final String FILE_NAME_PREFIX_KEY = "yb.logging.fileNamePrefix";
  private static final String ROLLOVER_PATTERN_KEY = "yb.logging.rollover_pattern";
  // logback.xml's default when no rollover pattern is set.
  private static final String DEFAULT_ROLLOVER_PATTERN = "yyyy-MM-dd";

  String liveLogName;
  // Matches the archive names, which sdfPattern then dates.
  String archiveRegex;
  String archiveSdfPattern;

  /**
   * Reads the names from the global runtime config. The support bundle regex and SDF keys predate
   * the prefix and rollover pattern settings; each still wins when it has been set explicitly.
   */
  public static ApplicationLogFileNames fromConfig(Config globalConf) {
    String prefix = StringUtils.defaultString(globalConf.getString(FILE_NAME_PREFIX_KEY));
    String rolloverPattern =
        StringUtils.defaultIfBlank(
            globalConf.getString(ROLLOVER_PATTERN_KEY), DEFAULT_ROLLOVER_PATTERN);
    String archiveStem = prefix + "application-log-";
    String archiveRegex =
        isOverridden(REGEX_PATTERN_KEY)
            ? globalConf.getString(REGEX_PATTERN_KEY)
            : escapeRegex(archiveStem) + dateRegex(rolloverPattern) + "(\\.\\d+)?(\\.gz)?";
    String archiveSdfPattern =
        isOverridden(SDF_PATTERN_KEY)
            ? globalConf.getString(SDF_PATTERN_KEY)
            : "'" + archiveStem.replace("'", "''") + "'" + rolloverPattern;
    return new ApplicationLogFileNames(prefix + "application.log", archiveRegex, archiveSdfPattern);
  }

  private static boolean isOverridden(String key) {
    return RuntimeConfigEntry.maybeGet(ScopedRuntimeConfig.GLOBAL_SCOPE_UUID, key).isPresent();
  }

  /**
   * A regex for the dates a SimpleDateFormat pattern writes, with each run of pattern letters taken
   * as digits. Text fields such as MMM are not matched.
   */
  private static String dateRegex(String sdfPattern) {
    StringBuilder regex = new StringBuilder();
    int i = 0;
    while (i < sdfPattern.length()) {
      char c = sdfPattern.charAt(i);
      if (c == '\'') {
        int end = sdfPattern.indexOf('\'', i + 1);
        if (end < 0) {
          end = sdfPattern.length();
        }
        // Quoted text is literal, and an empty pair stands for a quote.
        regex.append(escapeRegex(end == i + 1 ? "'" : sdfPattern.substring(i + 1, end)));
        i = end + 1;
      } else if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
        while (i < sdfPattern.length() && Character.isLetter(sdfPattern.charAt(i))) {
          i++;
        }
        regex.append("\\d+");
      } else {
        regex.append(escapeRegex(String.valueOf(c)));
        i++;
      }
    }
    return regex.toString();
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
