/*
 * Copyright 2021 YugabyteDB, Inc. and Contributors
 *
 * Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
 * may not use this file except in compliance with the License. You
 * may obtain a copy of the License at
 *
 * http://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt
 */
package com.yugabyte.yw.common.alerts.impl;

import com.yugabyte.yw.common.AlertTemplate;
import com.yugabyte.yw.common.config.ConfKeyInfo;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.operator.utils.KubernetesEnvironmentVariables;
import com.yugabyte.yw.metrics.MetricQueryHelper;
import com.yugabyte.yw.models.*;
import com.yugabyte.yw.models.AlertConfiguration.Severity;
import com.yugabyte.yw.models.AlertConfiguration.TargetType;
import com.yugabyte.yw.models.common.Condition;
import com.yugabyte.yw.models.common.Unit;
import com.yugabyte.yw.models.helpers.KnownAlertLabels;
import java.text.DecimalFormat;
import java.util.*;
import javax.inject.Inject;
import javax.inject.Singleton;
import lombok.Data;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.lang3.StringUtils;
import org.yaml.snakeyaml.LoaderOptions;
import org.yaml.snakeyaml.Yaml;
import org.yaml.snakeyaml.constructor.Constructor;
import play.Environment;

@Singleton
@Slf4j
public class AlertTemplateService {

  private static final String QUERY_THRESHOLD_PLACEHOLDER = "{{ query_threshold }}";
  private static final String QUERY_CONDITION_PLACEHOLDER = "{{ query_condition }}";
  private static final DecimalFormat THRESHOLD_FORMAT = new DecimalFormat("0.#");

  Map<AlertTemplate, AlertTemplateDescription> templateDescriptionMap;

  @Inject
  public AlertTemplateService(Environment environment) {
    Yaml yaml = new Yaml(new Constructor(AlertTemplateDescriptionMap.class, new LoaderOptions()));
    AlertTemplateDescriptionMap map =
        yaml.load(environment.resourceAsStream("alert/alert_templates.yml"));
    templateDescriptionMap = map.getTemplates();
  }

  public AlertTemplateDescription getTemplateDescription(AlertTemplate template) {
    return templateDescriptionMap.get(template);
  }

  @Data
  public static class DefaultThreshold {
    String paramName;
    Double threshold;
  }

  @Data
  public static class TestAlertSettings {
    List<Label> additionalLabels = new ArrayList<>();
    String customMessage;
    boolean generateValueFromThreshold = true;
    double customValue = 1D;
  }

  @Data
  public static class Label {
    private String name;
    private String value;
  }

  /**
   * Environments where an alert template is applicable. Used to skip templates that depend on
   * metrics not available in the current YBA deployment type (for example container-only K8s
   * metrics on a VM install, or node-exporter VM metrics on a K8s install), or on the universe's
   * type.
   */
  public enum ApplicableEnvironment {
    ANY,
    VM,
    K8S;

    public boolean matches(boolean isKubernetes) {
      switch (this) {
        case ANY:
          return true;
        case VM:
          return !isKubernetes;
        case K8S:
          return isKubernetes;
      }
      return true;
    }
  }

  @Data
  public static class AlertTemplateDescription {
    String name;
    String description;
    String queryTemplate;
    String summaryTemplate;
    int defaultDurationSec;
    boolean createForNewCustomer;
    boolean skipSourceLabels;
    Map<Severity, DefaultThreshold> defaultThresholdMap;
    TargetType targetType;
    Condition defaultThresholdCondition;
    Unit defaultThresholdUnit;
    double thresholdMinValue;
    double thresholdMaxValue = Double.MAX_VALUE;
    boolean thresholdReadOnly;
    boolean thresholdConditionReadOnly = true;
    String thresholdUnitName = "";
    ApplicableEnvironment applicableEnvironment = ApplicableEnvironment.ANY;
    ApplicableEnvironment universeType = ApplicableEnvironment.ANY;
    TestAlertSettings testAlertSettings = new TestAlertSettings();
    Map<String, String> labels = new HashMap<>();
    Map<String, String> annotations = new HashMap<>();
    Map<String, String> parameters = new HashMap<>();

    /**
     * @return true when this template is applicable to the current YBA deployment type (VM / K8s).
     *     Templates marked {@link ApplicableEnvironment#ANY} are always applicable.
     */
    public boolean isApplicableToCurrentEnvironment() {
      return applicableEnvironment.matches(
          KubernetesEnvironmentVariables.isYbaRunningInKubernetes());
    }

    public String getQueryWithThreshold(
        AlertConfiguration configuration,
        AlertDefinition definition,
        Severity severity,
        RuntimeConfGetter confGetter) {
      String query =
          queryTemplate.replaceAll("__customerUuid__", definition.getCustomerUUID().toString());
      String universeUuid = definition.getLabelValue(KnownAlertLabels.UNIVERSE_UUID);
      if (StringUtils.isNoneEmpty(universeUuid)) {
        query = query.replaceAll("__universeUuid__", universeUuid);
        if (query.contains("__mountPoints__")) {
          Universe universe = Universe.getOrBadRequest(UUID.fromString(universeUuid));
          query =
              query.replaceAll("__mountPoints__", MetricQueryHelper.getDataMountPoints(universe));
        }
        if (query.contains("__k8sNamespaces__") || query.contains("__k8sPodNames__")) {
          Universe universe = Universe.getOrBadRequest(UUID.fromString(universeUuid));
          for (Map.Entry<String, String> selector :
              MetricQueryHelper.getAlertKubernetesSelectors(universe).entrySet()) {
            query = query.replace(selector.getKey(), selector.getValue());
          }
        }
        if (query.contains("__systemMountPoints__")) {
          Universe universe = Universe.getOrBadRequest(UUID.fromString(universeUuid));
          query =
              query.replaceAll(
                  "__systemMountPoints__",
                  MetricQueryHelper.getOtherMountPoints(confGetter, universe));
        }
      }
      return replaceThresholdAndCondition(
          this, configuration, definition, severity, query, confGetter);
    }

    public static String replaceThresholdAndCondition(
        AlertTemplateDescription templateDescription,
        AlertConfiguration configuration,
        AlertDefinition definition,
        Severity severity,
        String pattern,
        RuntimeConfGetter runtimeConfGetter) {
      AlertConfigurationThreshold threshold = configuration.getThresholds().get(severity);
      String result =
          pattern
              .replace(
                  QUERY_THRESHOLD_PLACEHOLDER, THRESHOLD_FORMAT.format(threshold.getThreshold()))
              .replace(QUERY_CONDITION_PLACEHOLDER, threshold.getCondition().getValue());
      // Substitute K8s pod / namespace / PVC placeholders for PLATFORM alerts that scrape YBA's
      // own containers. When YBA is not running in K8s these placeholders won't appear in the
      // query so this whole block is a no-op.
      if (result.contains("__ybaPodName__")) {
        String ybaPodName = KubernetesEnvironmentVariables.getPodName();
        result = result.replaceAll("__ybaPodName__", ybaPodName != null ? ybaPodName : "");
      }
      if (result.contains("__ybaNamespace__")) {
        String ybaNamespace = KubernetesEnvironmentVariables.getPodNamespace();
        result = result.replaceAll("__ybaNamespace__", ybaNamespace != null ? ybaNamespace : "");
      }
      if (result.contains("__ybaPvcName__")) {
        String ybaPvcName = KubernetesEnvironmentVariables.getPvcName();
        result = result.replaceAll("__ybaPvcName__", ybaPvcName != null ? ybaPvcName : "");
      }
      for (Map.Entry<String, String> params : templateDescription.getParameters().entrySet()) {
        String placeholder = "{{ " + params.getKey() + " }}";
        if (!result.contains(placeholder)) {
          // Skips the universe load for labels and annotations that don't use the parameter.
          continue;
        }
        ConfKeyInfo<String> keyInfo =
            runtimeConfGetter.getConfKeyInfo(params.getValue(), String.class);
        String universeUuid = definition.getLabelValue(KnownAlertLabels.UNIVERSE_UUID);
        if (universeUuid != null) {
          Optional<Universe> universe = Universe.maybeGet(UUID.fromString(universeUuid));
          if (universe.isPresent()) {
            result =
                result.replace(
                    placeholder,
                    String.valueOf(runtimeConfGetter.getConfForScope(universe.get(), keyInfo)));
            continue;
          }
        }
        String customerUuid = definition.getLabelValue(KnownAlertLabels.CUSTOMER_UUID);
        result =
            result.replace(
                placeholder,
                String.valueOf(
                    runtimeConfGetter.getConfForScope(
                        Customer.get(UUID.fromString(customerUuid)), keyInfo)));
      }
      return result;
    }
  }

  @Data
  public static class AlertTemplateDescriptionMap {
    Map<AlertTemplate, AlertTemplateDescription> templates;
  }
}
