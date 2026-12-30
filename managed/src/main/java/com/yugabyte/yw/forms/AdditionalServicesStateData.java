// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.forms;

import com.fasterxml.jackson.annotation.JsonIgnore;
import com.yugabyte.yw.models.common.YbaApi;
import com.yugabyte.yw.models.common.YbaApi.YbaApiVisibility;
import io.swagger.annotations.ApiModel;
import io.swagger.annotations.ApiModelProperty;
import java.util.Map;
import java.util.UUID;
import java.util.function.Consumer;
import lombok.AllArgsConstructor;
import lombok.Data;
import org.apache.commons.lang3.StringUtils;

@ApiModel(description = "Additional services state")
@Data
public class AdditionalServicesStateData {
  @Data
  @ApiModel(description = "State for earlyoom service")
  public static class EarlyoomConfig {

    @ApiModelProperty private Integer availMemoryTermPercent;

    @ApiModelProperty private Integer availMemoryKillPercent;

    @ApiModelProperty private Integer availMemoryTermKb;

    @ApiModelProperty private Integer availMemoryKillKb;

    @ApiModelProperty private Integer reportInterval;

    @ApiModelProperty private String preferPattern;

    @ApiModelProperty private Boolean sigkillOnly;
  }

  @Data
  @ApiModel
  @AllArgsConstructor
  public static class PerProviderState {
    @ApiModelProperty private EarlyoomConfig config;

    @ApiModelProperty private boolean earlyoomEnabled;
  }

  @ApiModelProperty("Configuration for earlyoom service.")
  private EarlyoomConfig earlyoomConfig;

  @ApiModelProperty private boolean earlyoomEnabled;

  // Jackson sets this through setEarlyoomEnabled only when a request includes earlyoomEnabled. A
  // request that omits it deserializes earlyoomEnabled as false, which is not a user opt-out. An
  // explicit "earlyoomEnabled": null also calls the setter (with false), so it counts as an
  // explicit false, i.e. an opt-out.
  @JsonIgnore
  @ApiModelProperty(hidden = true)
  private transient boolean earlyoomEnabledSet;

  // Set by YBA, never taken from a request. Tells a user opt-out apart from a universe created
  // while enable_earlyoom_by_default was off: both store earlyoomEnabled = false, but only the
  // latter may get earlyoom on OS upgrade.
  @ApiModelProperty(
      value = "YbaApi Internal. Earlyoom was disabled by the user",
      accessMode = ApiModelProperty.AccessMode.READ_ONLY)
  @YbaApi(visibility = YbaApiVisibility.INTERNAL, sinceYBAVersion = "2026.2.0.0")
  private boolean earlyoomDisabledByUser;

  @ApiModelProperty("Configuration per provider")
  private Map<UUID, PerProviderState> perProviderConfig;

  public void setEarlyoomEnabled(boolean earlyoomEnabled) {
    this.earlyoomEnabled = earlyoomEnabled;
    this.earlyoomEnabledSet = true;
  }

  /**
   * Parse earlyoom config from command line args used for configuration.
   *
   * @param args Command line args used for earlyoom configuration.
   * @param ignoreErrors Whether to ignore errors during conversion (use default values instead)
   * @return
   */
  public static EarlyoomConfig fromArgs(String args, boolean ignoreErrors) {
    EarlyoomConfig result = new EarlyoomConfig();
    if (args == null) {
      return result;
    }
    String[] split = args.split(" ");
    for (int i = 0; i < split.length; i++) {
      String key = split[i];
      if (key.startsWith("-")) {
        String value = "";
        if (i < split.length - 1 && !split[i + 1].startsWith("-")) {
          value = split[++i];
        }
        if (key.equals("--prefer")) {
          result.setPreferPattern(value.replaceAll("'", ""));
        } else if (key.equals("-M")) {
          String[] spl = value.split(",");
          parseInt("available memory term kb", spl[0], result::setAvailMemoryTermKb, ignoreErrors);
          if (spl.length > 1) {
            parseInt(
                "available memory kill kb", spl[1], result::setAvailMemoryKillKb, ignoreErrors);
          }
        } else if (key.equals("-m")) {
          String[] spl = value.split(",");
          parseInt(
              "available memory term percent",
              spl[0],
              result::setAvailMemoryTermPercent,
              ignoreErrors);
          if (spl.length > 1) {
            parseInt(
                "available memory kill percent",
                spl[1],
                result::setAvailMemoryKillPercent,
                ignoreErrors);
          }
        } else if (key.equals("-r")) {
          parseInt("report interval", value, result::setReportInterval, ignoreErrors);
        } else if (key.equals("-K")) {
          result.setSigkillOnly(true);
        }
      }
    }
    return result;
  }

  public static String toArgs(EarlyoomConfig config) {
    StringBuilder sb = new StringBuilder();
    appendIfPresent(sb, " -M", config.getAvailMemoryTermKb(), config.getAvailMemoryKillKb());
    appendIfPresent(
        sb, " -m", config.getAvailMemoryTermPercent(), config.getAvailMemoryKillPercent());
    if (StringUtils.isNotEmpty(config.getPreferPattern())) {
      sb.append(" --prefer '").append(config.getPreferPattern()).append("'");
    }
    if (config.getReportInterval() != null && config.getReportInterval() > 0) {
      sb.append(" -r ").append(config.getReportInterval());
    }
    if (config.getSigkillOnly() != null && config.getSigkillOnly().booleanValue()) {
      sb.append(" -K");
    }
    return sb.toString().trim();
  }

  private static void appendIfPresent(
      StringBuilder sb, String key, Integer value0, Integer value1) {
    int val0 = value0 == null ? 0 : value0;
    int val1 = value1 == null ? 0 : value1;
    if (val0 > 0 || val1 > 0) {
      sb.append(key).append(" ").append(val0 == 0 ? "" : String.valueOf(val0));
      if (val1 > 0) {
        sb.append(",").append(val1);
      }
    }
  }

  private static void parseInt(
      String key, String val, Consumer<Integer> setter, boolean ignoreErrors) {
    try {
      setter.accept(Integer.parseInt(val));
    } catch (Exception e) {
      if (!ignoreErrors) {
        throw new IllegalArgumentException("Failed to convert " + key + ": value = " + val);
      }
    }
  }
}
