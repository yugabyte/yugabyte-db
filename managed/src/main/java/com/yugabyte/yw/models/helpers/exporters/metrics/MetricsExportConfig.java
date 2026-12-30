package com.yugabyte.yw.models.helpers.exporters.metrics;

import static io.swagger.annotations.ApiModelProperty.AccessMode.READ_WRITE;

import com.fasterxml.jackson.annotation.JsonIgnore;
import com.fasterxml.jackson.databind.annotation.JsonDeserialize;
import com.yugabyte.yw.models.helpers.MetricCollectionLevel;
import io.swagger.annotations.ApiModel;
import io.swagger.annotations.ApiModelProperty;
import java.util.EnumSet;
import java.util.List;
import java.util.Set;
import javax.validation.constraints.NotNull;
import lombok.Data;
import org.apache.commons.collections4.CollectionUtils;

@Data
@ApiModel(description = "Metrics Export Configuration")
public class MetricsExportConfig {

  @ApiModelProperty(
      value = "Scrape interval in seconds. Applied on all scrape jobs commonly.",
      accessMode = READ_WRITE,
      example = "30")
  private Integer scrapeIntervalSeconds = 30;

  @ApiModelProperty(
      value = "Scrape timeout in seconds. Applied on all scrape jobs commonly.",
      accessMode = READ_WRITE,
      example = "20")
  private Integer scrapeTimeoutSeconds = 20;

  @ApiModelProperty(
      value = "The level of metrics collection. Allowed values are: ALL, NORMAL, MINIMAL, OFF",
      accessMode = READ_WRITE,
      example = "NORMAL")
  private MetricCollectionLevel collectionLevel = MetricCollectionLevel.NORMAL;

  @ApiModelProperty(
      value =
          "Set of target types to include in scrape configuration. If not specified, all supported"
              + " target types will be included. On Kubernetes universes, NODE_EXPORT scrapes the"
              + " node_exporter sidecar of the pods that run it, and NODE_AGENT_EXPORT is not"
              + " supported, so list the targets explicitly: leaving this field out includes"
              + " NODE_AGENT_EXPORT and the request is rejected.",
      accessMode = READ_WRITE,
      example =
          "[\"MASTER_EXPORT\", \"TSERVER_EXPORT\", \"YSQL_EXPORT\", \"CQL_EXPORT\","
              + " \"NODE_EXPORT\", \"NODE_AGENT_EXPORT\", \"OTEL_EXPORT\"]")
  // EnumSet, not Jackson's default HashSet, so targets read from JSON come back in enum order.
  @JsonDeserialize(as = EnumSet.class)
  private Set<ScrapeConfigTargetType> scrapeConfigTargets =
      EnumSet.allOf(ScrapeConfigTargetType.class);

  @ApiModelProperty(
      value =
          "Scrape YB master, tserver, YSQL and YCQL metrics with show_help. With true, YB sends"
              + " metric type information, so the collector exports counters as monotonic sums."
              + " Set false to keep YB's metric names on OTLP exports to Prometheus, which"
              + " otherwise add a _total suffix to counters. Applies to every exporter on the"
              + " universe; false is rejected while a Dynatrace exporter is configured. Null means"
              + " true.",
      accessMode = READ_WRITE,
      required = false,
      example = "true")
  private Boolean showHelp = true;

  @NotNull
  @ApiModelProperty(
      value =
          "List of universe metrics exporter configurations. If empty, no metrics will be sent"
              + " anywhere.",
      accessMode = READ_WRITE)
  private List<UniverseMetricsExporterConfig> universeMetricsExporterConfig;

  // Null means true. Store it as true so that TelemetryConfig.diff doesn't see a change.
  public void setShowHelp(Boolean showHelp) {
    this.showHelp = showHelp == null || showHelp;
  }

  @JsonIgnore
  public boolean isShowHelpEnabled() {
    return !Boolean.FALSE.equals(showHelp);
  }

  @JsonIgnore
  public boolean isExportActive() {
    return universeMetricsExporterConfig != null
        && CollectionUtils.isNotEmpty(universeMetricsExporterConfig);
  }
}
