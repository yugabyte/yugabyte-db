// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.ObjectMapper;
import com.google.common.collect.ImmutableList;
import com.google.common.collect.ImmutableMap;
import com.google.common.collect.Sets;
import com.google.inject.Inject;
import com.typesafe.config.Config;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.common.RedactingService.RedactionTarget;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.helm.HelmUtils;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ExposingServiceState;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import io.fabric8.kubernetes.api.model.LoadBalancerIngress;
import io.fabric8.kubernetes.api.model.Namespace;
import io.fabric8.kubernetes.api.model.Node;
import io.fabric8.kubernetes.api.model.ObjectMeta;
import io.fabric8.kubernetes.api.model.PersistentVolumeClaim;
import io.fabric8.kubernetes.api.model.Pod;
import io.fabric8.kubernetes.api.model.PodCondition;
import io.fabric8.kubernetes.api.model.PodStatus;
import io.fabric8.kubernetes.api.model.Quantity;
import io.fabric8.kubernetes.api.model.Secret;
import io.fabric8.kubernetes.api.model.Service;
import io.fabric8.kubernetes.api.model.events.v1.Event;
import io.fabric8.kubernetes.api.model.storage.StorageClass;
import java.io.BufferedWriter;
import java.io.File;
import java.io.FileWriter;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.time.Duration;
import java.util.Collection;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Map.Entry;
import java.util.Optional;
import java.util.Set;
import java.util.UUID;
import java.util.function.BiFunction;
import java.util.stream.Collectors;
import javax.annotation.Nullable;
import lombok.AllArgsConstructor;
import lombok.Data;
import lombok.ToString;
import org.apache.commons.collections4.CollectionUtils;
import org.apache.commons.lang3.StringUtils;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yaml.snakeyaml.Yaml;

public abstract class KubernetesManager {

  @Inject ReleaseManager releaseManager;

  @Inject ShellProcessHandler shellProcessHandler;

  @Inject RuntimeConfGetter confGetter;

  @Inject Config appConfig;

  @Inject FileHelperService fileHelperService;

  public static final Logger LOG = LoggerFactory.getLogger(KubernetesManager.class);

  private static final String LEGACY_HELM_CHART_FILENAME = "yugabyte-2.7-helm-legacy.tar.gz";

  private static final long DEFAULT_TIMEOUT_SECS = 300;

  private static final long DEFAULT_HELM_TEMPLATE_TIMEOUT_SECS = 1;

  private static final long HELM_UNINSTALL_RETRY = 5;

  // 'info.status' reported by 'helm status -o json' for a release helm considers healthy.
  private static final String HELM_STATUS_DEPLOYED = "deployed";

  protected BiFunction<ObjectMeta, Boolean, ServerType> serverTypeLabelConverter =
      (oM, newNamingStyle) ->
          oM.getLabels().get(newNamingStyle ? "app.kubernetes.io/name" : "app").equals("yb-tserver")
              ? ServerType.TSERVER
              : ServerType.MASTER;

  /* helm interface */
  public void helmInstall(
      UUID universeUUID,
      String ybSoftwareVersion,
      Map<String, String> config,
      UUID providerUUID,
      String helmReleaseName,
      String namespace,
      String overridesFile) {
    helmInstall(
        universeUUID,
        ybSoftwareVersion,
        config,
        providerUUID,
        helmReleaseName,
        namespace,
        overridesFile,
        null /* postRendererPath */);
  }

  public void helmInstall(
      UUID universeUUID,
      String ybSoftwareVersion,
      Map<String, String> config,
      UUID providerUUID,
      String helmReleaseName,
      String namespace,
      String overridesFile,
      @Nullable String postRendererPath) {
    helmInstall(
        universeUUID,
        ybSoftwareVersion,
        config,
        providerUUID,
        helmReleaseName,
        namespace,
        overridesFile,
        postRendererPath,
        true /* waitForReady */);
  }

  /**
   * Installs the release. With waitForReady false, helm returns once the resources are created
   * instead of waiting for every pod to become Ready; the caller then owns the readiness wait.
   */
  public void helmInstall(
      UUID universeUUID,
      String ybSoftwareVersion,
      Map<String, String> config,
      UUID providerUUID,
      String helmReleaseName,
      String namespace,
      String overridesFile,
      @Nullable String postRendererPath,
      boolean waitForReady) {

    String helmPackagePath = this.getHelmPackagePath(ybSoftwareVersion);

    // A release may already exist here when a task that got aborted or failed mid-way is retried.
    // Tearing it down and reinstalling is only safe while the release is in a state helm cannot
    // converge on its own. A healthy 'deployed' release may be serving live masters/tservers that
    // are already part of the quorum -- 'helm uninstall --wait' would delete those pods. Converge
    // it with 'helm upgrade' instead, which is a no-op when nothing changed. See PLAT-22307.
    Optional<String> releaseStatus = getHelmReleaseStatus(config, helmReleaseName, namespace);
    if (releaseStatus.isPresent() && HELM_STATUS_DEPLOYED.equals(releaseStatus.get())) {
      LOG.info(
          "Helm release {} in namespace {} is already deployed, upgrading it in place instead of"
              + " reinstalling",
          helmReleaseName,
          namespace);
      helmUpgrade(
          universeUUID,
          ybSoftwareVersion,
          config,
          helmReleaseName,
          namespace,
          overridesFile,
          postRendererPath,
          waitForReady);
      return;
    }

    int currentTry = 0;
    boolean helmReleaseExists = false;
    // Helm uninstall can fail or timeout.
    // Error occurred. Code: 1. Output: Error: uninstallation
    // completed with 1 error(s): context deadline exceeded
    // This block does a retry with a generous timeout to give it time to finish
    while (currentTry < HELM_UNINSTALL_RETRY) {
      helmReleaseExists = helmReleaseExists(config, helmReleaseName, namespace);

      if (helmReleaseExists) {
        // The release exists but is not in a healthy deployed state (failed, pending-*, unknown),
        // so it cannot be converged with an upgrade. Uninstall it and install from scratch.
        LOG.info(
            "Helm release {} in namespace {} is in state '{}', uninstalling it before reinstalling",
            helmReleaseName,
            namespace,
            releaseStatus.orElse("unknown"));
        List<String> deleteCmd =
            ImmutableList.of(
                "helm",
                "uninstall",
                helmReleaseName,
                "--namespace",
                namespace,
                "--timeout",
                getTimeout(universeUUID),
                "--wait");
        ShellResponse responseDelete = execCommand(config, deleteCmd);
        responseDelete.processErrors();
      } else {
        // Release does not exist, exit the loop
        break;
      }

      currentTry++;
    }

    if (helmReleaseExists) {
      String message =
          String.format(
              "Failed to delete Helm release %s after %d attempts",
              helmReleaseName, HELM_UNINSTALL_RETRY);
      LOG.error(message);
      throw new RuntimeException(message);
    }

    // If the release does not exist or was successfully deleted, proceed with installation
    String labelsFlag = extractAndFormatCommonLabels(overridesFile);
    ImmutableList.Builder<String> commandBuilder =
        ImmutableList.<String>builder()
            .add(
                "helm",
                "install",
                helmReleaseName,
                helmPackagePath,
                "--debug",
                "--namespace",
                namespace)
            .add("-f", overridesFile);
    if (labelsFlag != null && !labelsFlag.isEmpty()) {
      commandBuilder.add("--labels", labelsFlag);
    }
    if (StringUtils.isNotBlank(postRendererPath)) {
      commandBuilder.add("--post-renderer", postRendererPath);
    }
    commandBuilder.add("--timeout", getTimeout(universeUUID));
    if (waitForReady) {
      commandBuilder.add("--wait");
    }
    List<String> commandList = commandBuilder.build();
    ShellResponse response = execCommand(config, commandList);
    processHelmResponse(config, helmReleaseName, namespace, response);
  }

  // Log a diff before applying helm upgrade.
  public void diff(Map<String, String> config, String inputYamlFilePath) {
    List<String> diffCommandList =
        ImmutableList.of("kubectl", "diff", "--server-side=false", "-f", inputYamlFilePath);
    ShellResponse response = execCommand(config, diffCommandList);
    if (response != null && !response.isSuccess()) {
      LOG.error(
          "kubectl diff failed with response {}",
          RedactingService.redactShellProcessOutput(
              response.toString(), RedactionTarget.HELM_VALUES));
    }
  }

  public String helmTemplate(
      UUID universeUuid,
      String ybSoftwareVersion,
      Map<String, String> config,
      String helmReleaseName,
      String namespace,
      String overridesFile) {
    return helmTemplate(
        universeUuid,
        ybSoftwareVersion,
        config,
        helmReleaseName,
        namespace,
        overridesFile,
        null /* postRendererPath */);
  }

  public String helmTemplate(
      UUID universeUuid,
      String ybSoftwareVersion,
      Map<String, String> config,
      String helmReleaseName,
      String namespace,
      String overridesFile,
      @Nullable String postRendererPath) {
    String helmPackagePath = this.getHelmPackagePath(ybSoftwareVersion);

    Path tempOutputFile = fileHelperService.createTempFile("helm-template", ".output");
    String tempOutputPath = tempOutputFile.toAbsolutePath().toString();
    ImmutableList.Builder<String> templateCommandBuilder =
        ImmutableList.<String>builder()
            .add(
                "helm",
                "template",
                helmReleaseName,
                helmPackagePath,
                "-f",
                overridesFile,
                "--namespace",
                namespace,
                "--timeout",
                getTimeout(universeUuid),
                "--is-upgrade",
                "--no-hooks",
                "--skip-crds");
    if (StringUtils.isNotBlank(postRendererPath)) {
      templateCommandBuilder.add("--post-renderer", postRendererPath);
    }
    List<String> templateCommandList = templateCommandBuilder.build();

    ShellResponse response = execCommand(config, templateCommandList);
    if (response != null && !response.isSuccess()) {
      try {
        String templateOutput = Files.readAllLines(tempOutputFile).get(0);
        LOG.error("Output from the template command {}", templateOutput);
      } catch (Exception ex) {
        LOG.error("Got exception in reading template output {}", ex.getMessage());
      }
      return null;
    } else {
      LOG.info("Writing template output to file: {}", tempOutputPath);
      try (BufferedWriter writer = new BufferedWriter(new FileWriter(tempOutputPath))) {
        writer.write(response.getMessage());
      } catch (IOException e) {
        LOG.error("Got exception in writing template output {}", e.getMessage());
      }
    }
    // Success case return the output file path.
    return tempOutputPath;
  }

  public void helmResume(
      UUID universeUuid,
      String ybSoftwareVersion,
      Map<String, String> config,
      String helmReleaseName,
      String namespace) {

    String helmPackagePath = this.getHelmPackagePath(ybSoftwareVersion);
    List<String> commandList =
        ImmutableList.of(
            "helm",
            "upgrade",
            "--install",
            helmReleaseName,
            helmPackagePath,
            "--debug",
            "--reuse-values",
            "--namespace",
            namespace,
            "--timeout",
            getTimeout(universeUuid),
            "--wait");
    ShellResponse response = execCommand(config, commandList);
    processHelmResponse(config, helmReleaseName, namespace, response);
  }

  public void helmUpgrade(
      UUID universeUuid,
      String ybSoftwareVersion,
      Map<String, String> config,
      String helmReleaseName,
      String namespace,
      String overridesFile) {
    helmUpgrade(
        universeUuid,
        ybSoftwareVersion,
        config,
        helmReleaseName,
        namespace,
        overridesFile,
        null /* postRendererPath */);
  }

  public void helmUpgrade(
      UUID universeUuid,
      String ybSoftwareVersion,
      Map<String, String> config,
      String helmReleaseName,
      String namespace,
      String overridesFile,
      @Nullable String postRendererPath) {
    helmUpgrade(
        universeUuid,
        ybSoftwareVersion,
        config,
        helmReleaseName,
        namespace,
        overridesFile,
        postRendererPath,
        true /* waitForReady */);
  }

  public void helmUpgrade(
      UUID universeUuid,
      String ybSoftwareVersion,
      Map<String, String> config,
      String helmReleaseName,
      String namespace,
      String overridesFile,
      @Nullable String postRendererPath,
      boolean waitForReady) {
    String helmPackagePath = this.getHelmPackagePath(ybSoftwareVersion);

    // Capture the diff what is going to be upgraded.
    String helmTemplatePath =
        helmTemplate(
            universeUuid,
            ybSoftwareVersion,
            config,
            helmReleaseName,
            namespace,
            overridesFile,
            postRendererPath);
    if (helmTemplatePath != null) {
      diff(config, helmTemplatePath);
    } else {
      LOG.error("Error in helm template generation");
    }

    String labelsFlag = extractAndFormatCommonLabels(overridesFile);
    ImmutableList.Builder<String> commandBuilder =
        ImmutableList.<String>builder()
            .add("helm", "upgrade", helmReleaseName, helmPackagePath, "--debug")
            .add("-f", overridesFile)
            .add("--namespace", namespace);
    if (labelsFlag != null && !labelsFlag.isEmpty()) {
      commandBuilder.add("--labels", labelsFlag);
    }
    if (StringUtils.isNotBlank(postRendererPath)) {
      commandBuilder.add("--post-renderer", postRendererPath);
    }
    commandBuilder.add("--timeout", getTimeout(universeUuid));
    if (waitForReady) {
      commandBuilder.add("--wait");
    }
    List<String> commandList = commandBuilder.build();
    ShellResponse response = execCommand(config, commandList);
    processHelmResponse(config, helmReleaseName, namespace, response);
  }

  /**
   * Returns whether a helm release with exactly this name exists in the namespace.
   *
   * <p>'helm list --short' prints one release name per line, so the output must be matched line by
   * line. A substring match reports release 'yb-az1' as present when only 'yb-az10' is deployed.
   *
   * @param config the kubeconfig environment for the AZ
   * @param helmReleaseName the release to look for
   * @param namespace the namespace to list releases in
   * @return true if a release named helmReleaseName exists
   */
  public boolean helmReleaseExists(
      Map<String, String> config, String helmReleaseName, String namespace) {
    List<String> listCmd = ImmutableList.of("helm", "list", "--short", "--namespace", namespace);
    ShellResponse responseList = execCommand(config, listCmd);
    responseList.processErrors();

    String output = responseList.getMessage();
    LOG.info("helm list command output: {}", output);

    return output.lines().map(String::trim).anyMatch(helmReleaseName::equals);
  }

  /**
   * Returns the 'info.status' helm reports for a release, e.g. 'deployed', 'failed',
   * 'pending-install'.
   *
   * @param config the kubeconfig environment for the AZ
   * @param helmReleaseName the release to query
   * @param namespace the namespace the release lives in
   * @return the status, or empty if the release does not exist or its status could not be read
   */
  public Optional<String> getHelmReleaseStatus(
      Map<String, String> config, String helmReleaseName, String namespace) {
    List<String> commandList =
        ImmutableList.of("helm", "status", helmReleaseName, "-n", namespace, "-o", "json");
    ShellResponse response = execCommand(config, commandList, false);
    if (response == null || !response.isSuccess()) {
      // Also the expected path when the release simply does not exist yet.
      LOG.debug(
          "Could not get helm status for release {} in namespace {}: {}",
          helmReleaseName,
          namespace,
          response == null ? "no response" : response.getMessage());
      return Optional.empty();
    }
    try {
      ObjectMapper mapper = new ObjectMapper();
      JsonNode statusJson = mapper.readTree(response.getMessage());
      String status = statusJson.path("info").path("status").asText();
      return StringUtils.isBlank(status) ? Optional.empty() : Optional.of(status);
    } catch (Exception e) {
      LOG.error("Error parsing helm status response for release {}", helmReleaseName, e);
      return Optional.empty();
    }
  }

  public void checkAndRecoverFromHelmPendingState(
      Map<String, String> config, String helmReleaseName, String namespace) {
    List<String> commandList =
        ImmutableList.of("helm", "status", helmReleaseName, "-n", namespace, "-o", "json");
    ShellResponse response = execCommand(config, commandList, false);
    if (response != null && response.isSuccess()) {
      try {
        ObjectMapper mapper = new ObjectMapper();
        JsonNode statusJson = mapper.readTree(response.getMessage());
        String status = statusJson.path("info").path("status").asText();
        String currentVersion = statusJson.path("version").asText();
        LOG.info(
            "Helm release {} status: {}, current version: {}",
            helmReleaseName,
            status,
            currentVersion);

        if (status.startsWith("pending-")) {
          LOG.info(
              "Helm release {} is stuck in {} state, triggering recovery mechanism",
              helmReleaseName,
              status);
          handleStuckHelmUpgrade(config, helmReleaseName, namespace, currentVersion);
        }
      } catch (Exception e) {
        LOG.error("Error parsing helm status response for release {}", helmReleaseName, e);
      }
    } else {
      LOG.warn(
          "Failed to get helm status for release {}: {}", helmReleaseName, response.getMessage());
    }
  }

  public void handleStuckHelmUpgrade(
      Map<String, String> config, String helmReleaseName, String namespace, String currentVersion) {
    LOG.info(
        "Handling stuck helm upgrade for release {} in namespace {}", helmReleaseName, namespace);

    String secretName = "sh.helm.release.v1." + helmReleaseName + ".v" + currentVersion;
    String storagePath = AppConfigHelper.getStoragePath();
    File backupDir = new File(storagePath, "helm-backups");
    if (!backupDir.exists()) {
      backupDir.mkdirs();
    }
    String backupFileName =
        new File(backupDir, secretName + "-backup-" + System.currentTimeMillis() + ".yaml")
            .getAbsolutePath();

    try {
      LOG.info("Backing up helm version secret: {} to file: {}", secretName, backupFileName);
      List<String> getSecretCommand =
          ImmutableList.of("kubectl", "get", "secret", secretName, "-n", namespace, "-o", "yaml");
      ShellResponse getResponse = execCommand(config, getSecretCommand);
      if (getResponse != null && getResponse.isSuccess()) {
        try (BufferedWriter writer = new BufferedWriter(new FileWriter(backupFileName))) {
          writer.write(getResponse.getMessage());
        }
        LOG.info(
            "Successfully backed up helm version secret: {} to file: {}",
            secretName,
            backupFileName);
      } else {
        LOG.warn(
            "Failed to get helm version secret for backup: {}. Response: {}. Skipping deletion.",
            secretName,
            getResponse != null ? getResponse.getMessage() : "null response");
        return;
      }
      LOG.info("Deleting helm version secret: {} in namespace: {}", secretName, namespace);
      List<String> deleteSecretCommand =
          ImmutableList.of(
              "kubectl",
              "delete",
              "secret",
              secretName,
              "-n",
              namespace,
              "--ignore-not-found=true");
      ShellResponse response = execCommand(config, deleteSecretCommand);
      if (response != null && response.isSuccess()) {
        LOG.info(
            "Successfully deleted helm version secret: {}. Backup available at: {}",
            secretName,
            backupFileName);
      } else {
        LOG.warn(
            "Failed to delete helm version secret: {}. Response: {}",
            secretName,
            response != null ? response.getMessage() : "null response");
      }
    } catch (Exception e) {
      LOG.error("Error handling helm version secret: {}", secretName, e);
    }
  }

  public void helmDelete(Map<String, String> config, String helmReleaseName, String namespace) {
    List<String> commandList = ImmutableList.of("helm", "delete", helmReleaseName, "-n", namespace);
    execCommand(config, commandList);
  }

  public String helmShowValues(String ybSoftwareVersion, Map<String, String> config) {
    String helmPackagePath = this.getHelmPackagePath(ybSoftwareVersion);
    List<String> commandList = ImmutableList.of("helm", "show", "values", helmPackagePath);
    LOG.info(String.join(" ", commandList));
    ShellResponse response = execCommand(config, commandList, false);
    if (response != null) {
      if (response.getCode() != ShellResponse.ERROR_CODE_SUCCESS) {
        throw new RuntimeException(response.getMessage());
      }
      return response.getMessage();
    }
    return null;
  }

  // userMap - user provided yaml. valuesMap - chart's values yaml.
  // Return userMap keys which are not in valuesMap.
  // It doesn't check if returnred keys are actually not present in chart templates.
  private Set<String> getUknownKeys(Map<String, Object> userMap, Map<String, Object> valuesMap) {
    return Sets.difference(userMap.keySet(), valuesMap.keySet());
  }

  // Returns values we applied. Excludes values.yaml entries unless they were overriden.
  public String getOverridenHelmReleaseValues(
      String namespace, String helmReleaseName, Map<String, String> config) {
    List<String> commandList =
        ImmutableList.of("helm", "get", "values", helmReleaseName, "-n", namespace, "-o", "yaml");
    LOG.info(String.join(" ", commandList));
    ShellResponse response = execCommand(config, commandList);
    if (response != null) {
      if (response.getCode() != ShellResponse.ERROR_CODE_SUCCESS) {
        throw new RuntimeException(response.getMessage());
      }
      return response.getMessage();
    }
    LOG.error(
        String.format(
            "Helm get values response is null for helm release: %s in namespace: %s",
            helmReleaseName, namespace));
    throw new RuntimeException("Helm get values response is null");
  }

  private Set<String> getNullValueKeys(Map<String, String> userMap) {
    return userMap.entrySet().stream()
        .filter(e -> e.getValue() == null)
        .map(Map.Entry::getKey)
        .collect(Collectors.toSet());
  }

  // Checks if override keys are present in values.yaml in the chart.
  // Runs helm template.
  // Returns set of error strings.
  public Set<String> validateOverrides(
      String ybSoftwareVersion,
      Map<String, String> config,
      String namespace,
      Map<String, Object> universeOverrides,
      Map<String, Object> azOverrides,
      String azCode) {
    Set<String> errorsSet = new HashSet<>();
    Map<String, Object> universeOverridesCopy = new HashMap<>();
    Map<String, Object> azOverridesCopy = new HashMap<>();
    ObjectMapper mapper = new ObjectMapper();
    String universeOverridesString = "", azOverridesString = "";
    try {
      universeOverridesString = mapper.writeValueAsString(universeOverrides);
      universeOverridesCopy = mapper.readValue(universeOverridesString, Map.class);
      azOverridesString = mapper.writeValueAsString(azOverrides);
      azOverridesCopy = mapper.readValue(azOverridesString, Map.class);
    } catch (IOException e) {
      LOG.error(
          String.format(
              "Error in writing overrides map to string or string to map: "
                  + "universe overrides: %s, azOverrides: %s",
              universeOverrides, azOverrides),
          e);
      errorsSet.add("Error parsing one of the overrides");
      return errorsSet;
    }
    // TODO optimise this step. It is called for every AZ.
    String helmPackagePath, helmValuesStr;
    try {
      helmPackagePath = this.getHelmPackagePath(ybSoftwareVersion);
      helmValuesStr = helmShowValues(ybSoftwareVersion, null);
    } catch (Exception e) {
      String errMsg = String.format("Helm package/values fetch failed: %s", e.getMessage());
      LOG.error("Error during validation : failed to get helm package path: ", e);
      errorsSet.add(errMsg);
      return errorsSet;
    }
    Map<String, Object> helmValues = HelmUtils.convertYamlToMap(helmValuesStr);
    Map<String, String> flatUnivOverrides = HelmUtils.flattenMap(universeOverridesCopy);
    Map<String, String> flatAZOverrides = HelmUtils.flattenMap(azOverridesCopy);

    Set<String> universeOverridesUnknownKeys = getUknownKeys(universeOverridesCopy, helmValues);
    Set<String> universeOverridesNullValueKeys = getNullValueKeys(flatUnivOverrides);
    Set<String> azOverridesUnknownKeys = getUknownKeys(azOverridesCopy, helmValues);
    Set<String> azOverridesNullValueKeys = getNullValueKeys(flatAZOverrides);

    if (universeOverridesUnknownKeys.size() != 0) {
      errorsSet.add(
          String.format(
              "Unknown keys found in universe overrides: %s.", universeOverridesUnknownKeys));
    }
    if (universeOverridesNullValueKeys.size() != 0) {
      errorsSet.add(
          String.format(
              "Found null values in universe overrides, "
                  + "please double check if this is intentional: %s.",
              universeOverridesNullValueKeys));
    }

    if (azOverridesUnknownKeys.size() != 0) {
      errorsSet.add(
          String.format(
              "%s: Unknown keys found in az overrides: %s.", azCode, azOverridesUnknownKeys));
    }
    if (azOverridesNullValueKeys.size() != 0) {
      errorsSet.add(
          String.format(
              "%s: Found null values in az overrides, "
                  + "please double check if this is intentional: %s.",
              azCode, azOverridesNullValueKeys));
    }

    HelmUtils.mergeYaml(universeOverridesCopy, azOverridesCopy);
    String mergedOverrides = writeTempYaml(List.of(universeOverridesCopy), "values");

    List<String> commandList =
        ImmutableList.of(
            "helm",
            "template",
            "yb-validate-k8soverrides" /* dummy name */,
            "--debug",
            helmPackagePath,
            "-f",
            mergedOverrides,
            "--namespace",
            namespace,
            "--timeout",
            String.valueOf(DEFAULT_HELM_TEMPLATE_TIMEOUT_SECS) + "s",
            "--wait");
    // TODO some gflags have precedence over overrides. We need to add them here. Don't know the
    // order yet.
    ShellResponse response = execCommand(config, commandList);
    if (!response.isSuccess()) {
      // result.extractRunCommandOutput() is not working. We always get "Invalid command output"
      String helmError = response.message;
      // Most helm errors start with "Error:""
      String helmErrorPrefix = "Error:";
      int errorIndex = helmError.indexOf(helmErrorPrefix);
      if (errorIndex != -1) {
        errorsSet.add(helmError.substring(errorIndex + helmErrorPrefix.length()));
      } else {
        errorsSet.add(String.format("%s: %s", azCode, response.message));
      }
    }
    return errorsSet;
  }

  /* helm helpers */

  /**
   * Extracts commonLabels from the helm overrides file and formats them for helm --labels flag.
   * Returns null if no commonLabels are found.
   *
   * @param overridesFile Path to the helm overrides YAML file
   * @return Formatted labels string (key1=value1,key2=value2) or null if no labels found
   */
  private String extractAndFormatCommonLabels(String overridesFile) {
    if (overridesFile == null || overridesFile.isEmpty()) {
      return null;
    }
    try {
      String yamlContent = Files.readString(Path.of(overridesFile));
      Map<String, Object> overrides = new Yaml().load(yamlContent);
      Map<String, String> commonLabels = KubernetesUtil.getCommonLabels(overrides);
      if (commonLabels.isEmpty()) {
        return null;
      }
      // Format as key1=value1,key2=value2
      return commonLabels.entrySet().stream()
          .map(entry -> entry.getKey() + "=" + entry.getValue())
          .collect(Collectors.joining(","));
    } catch (Exception e) {
      LOG.warn(
          "Error extracting commonLabels from overrides file {}: {}",
          overridesFile,
          e.getMessage());
      return null;
    }
  }

  /** Writes the YAML documents to a new temp file and returns its path. */
  protected String writeTempYaml(List<?> docs, String namePrefix) {
    try {
      Path tempFile = fileHelperService.createTempFile(namePrefix, ".yml");
      try (BufferedWriter bw = new BufferedWriter(new FileWriter(tempFile.toFile()))) {
        new Yaml().dumpAll(docs.iterator(), bw);
      }
      return tempFile.toAbsolutePath().toString();
    } catch (IOException e) {
      LOG.error(e.getMessage());
      throw new RuntimeException("Error writing " + namePrefix + " YAML file.", e);
    }
  }

  private void processHelmResponse(
      Map<String, String> config, String universePrefix, String namespace, ShellResponse response) {

    if (response != null && !response.isSuccess()) {

      try {
        List<Event> events = getEvents(config, namespace);

        LOG.info("Events in namespace {} : \n {} ", namespace, toReadableString(events));
      } catch (Exception ex) {
        LOG.warn("Ignoring error listing events in namespace {}: {}", namespace, ex);
      }
      String message;
      List<Pod> pods = getPodInfos(config, universePrefix, namespace);
      for (Pod pod : pods) {
        String podStatus = pod.getStatus().getPhase();
        if (!podStatus.equals("Running")) {
          for (PodCondition condition : pod.getStatus().getConditions()) {
            if (condition.getStatus().equals("False")) {
              message = condition.getMessage();
              throw new RuntimeException(message);
            }
          }
        }
      }
      String helmErrorMessage = null;
      String[] lines = response.getMessage().split("\\r?\\n");
      for (String line : lines) {
        if (line.contains("INSTALLATION FAILED") || line.contains("UPGRADE FAILED")) {
          helmErrorMessage += line;
          helmErrorMessage += "\n";
          break;
        }
      }

      if (pods.isEmpty()) {
        message = "No pods even scheduled. Previous step(s) incomplete";
      } else {
        message = "Pods are ready. Services still not running";
      }
      // Add helm error message to the exception message if it was found.
      if (StringUtils.isNotBlank(helmErrorMessage)) {
        helmErrorMessage = "HELM ERROR: " + helmErrorMessage;
        message += "\n" + helmErrorMessage;
      }
      throw new RuntimeException(message);
    }
  }

  public Long getTimeoutSecs(UUID universeUuid) {
    Long timeout =
        confGetter.getConfForScope(
            Universe.getOrBadRequest(universeUuid), UniverseConfKeys.helmTimeoutSecs);
    if (timeout == null || timeout == 0) {
      timeout = DEFAULT_TIMEOUT_SECS;
    }
    return timeout;
  }

  public String getTimeout(UUID universeUuid) {
    return String.valueOf(getTimeoutSecs(universeUuid)) + "s";
  }

  private ShellResponse execCommand(
      Map<String, String> config, List<String> command, boolean logCmdOutput) {
    String description = String.join(" ", command);
    RedactionTarget target = RedactionTarget.HELM_VALUES;
    return shellProcessHandler.run(command, config, logCmdOutput, description, target);
  }

  private ShellResponse execCommand(Map<String, String> config, List<String> command) {
    return execCommand(config, command, true);
  }

  public String getHelmPackagePath(String ybSoftwareVersion) {
    String helmPackagePath = null;

    // Get helm package filename from release metadata.
    ReleaseContainer release = releaseManager.getReleaseByVersion(ybSoftwareVersion);
    if (release != null) {
      helmPackagePath = release.getHelmChart();
    }

    if (helmPackagePath == null || helmPackagePath.isEmpty()) {
      // TODO: The "legacy" helm chart is included in the yugaware container build to ensure that
      // universes deployed using previous versions of the platform (that did not use versioned
      // helm charts) will still be usable after upgrading to newer versions of the platform (that
      // use versioned helm charts). We can (and should) remove this special case once all customers
      // that use the k8s provider have upgraded their platforms and universes to versions > 2.7.
      if (Util.compareYbVersions(ybSoftwareVersion, "2.8.0.0") < 0) {
        helmPackagePath =
            new File(appConfig.getString("yb.helm.packagePath"), LEGACY_HELM_CHART_FILENAME)
                .toString();
      } else {
        throw new RuntimeException("Helm Package path not found for release: " + ybSoftwareVersion);
      }
    }

    // Ensure helm package file actually exists.
    File helmPackage = new File(helmPackagePath);
    if (!helmPackage.exists()) {
      throw new RuntimeException("Helm Package file not found: " + helmPackagePath);
    }

    return helmPackagePath;
  }

  /* kubernetes helpers */

  protected static String getIp(Service service) {
    if (service.getStatus() != null
        && service.getStatus().getLoadBalancer() != null
        && service.getStatus().getLoadBalancer().getIngress() != null
        && !service.getStatus().getLoadBalancer().getIngress().isEmpty()) {
      LoadBalancerIngress ingress = service.getStatus().getLoadBalancer().getIngress().get(0);
      if (ingress.getHostname() != null) {
        return ingress.getHostname();
      }
      if (ingress.getIp() != null) {
        return ingress.getIp();
      }
    }

    if (service.getSpec() != null && service.getSpec().getClusterIP() != null) {
      return service.getSpec().getClusterIP();
    }
    return null;
  }

  private String toReadableString(Event event) {
    return event.getAdditionalProperties().getOrDefault("firstTimestamp", "null first ts")
        + " , "
        + event.getAdditionalProperties().getOrDefault("lastTimestamp", "null last ts")
        + " , "
        + event.getAdditionalProperties().getOrDefault("message", "null msg")
        + " , "
        + event.getAdditionalProperties().getOrDefault("involvedObject", "null obj");
  }

  private String toReadableString(List<Event> events) {
    return events.stream().map(x -> toReadableString(x)).collect(Collectors.joining("\n"));
  }

  /**
   * Checks if the given kubeConfig points to the same Kubernetes cluster where YBA is running. This
   * is done by checking existance of the YBA pod in the given cluster.
   *
   * @param kubeConfig the kubeConfig of the cluster to check.
   * @return true if it is home cluster, false if pod is not found.
   */
  public boolean isHomeCluster(String kubeConfig) {
    if (StringUtils.isBlank(kubeConfig)) {
      return true;
    }

    String ns = getPlatformNamespace();
    String podName = getPlatformPodName();

    // TODO(bhavin192): verify the .metadata.uid of the pod object to
    // ensure it is the same pod.
    // Map<String, String> homeConfig = ImmutableMap.of("KUBECONFIG", "");
    // Pod homePod = k8s.getPodObject(homeConfig, ns, podName);

    Map<String, String> config = ImmutableMap.of("KUBECONFIG", kubeConfig);
    try {
      getPodObject(config, ns, podName);
    } catch (RuntimeException e) {
      if (e.getMessage().contains("Error from server (NotFound): namespaces")
          || e.getMessage().contains("Error from server (NotFound): pods")) {
        return false;
      }
      throw e;
    }
    return true;
  }

  public String getKubernetesServiceIPPort(ServerType type, Universe universe) {
    Set<String> allIPs = new HashSet<>();
    UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
    UniverseDefinitionTaskParams.Cluster primary = universeDetails.getPrimaryCluster();
    // If no service is exposed, fail early.
    if (primary.userIntent.enableExposingService == ExposingServiceState.UNEXPOSED) {
      return null;
    }
    Provider provider = Util.getSingleProvider(primary);

    if (provider.getCloudCode() != Common.CloudType.kubernetes) {
      return null;
    } else {
      PlacementInfo pi = universeDetails.getPrimaryCluster().getOverallPlacement();

      boolean isMultiAz = PlacementInfoUtil.isMultiAZ(provider);
      Map<UUID, Map<String, String>> azToConfig = KubernetesUtil.getConfigPerAZ(pi);

      for (Entry<UUID, Map<String, String>> entry : azToConfig.entrySet()) {
        UUID azUUID = entry.getKey();
        String azName = isMultiAz ? AvailabilityZone.get(azUUID).getCode() : null;

        Map<String, String> config = entry.getValue();

        String namespace =
            KubernetesUtil.getKubernetesNamespace(
                isMultiAz,
                universeDetails.nodePrefix,
                azName,
                config,
                universeDetails.useNewHelmNamingStyle,
                false);

        String helmReleaseName =
            KubernetesUtil.getHelmReleaseName(
                isMultiAz,
                universeDetails.nodePrefix,
                universe.getName(),
                azName,
                false,
                universeDetails.useNewHelmNamingStyle);

        Set<String> ips =
            getPreferredServiceIP(
                config,
                helmReleaseName,
                namespace,
                type == ServerType.MASTER,
                universe
                    .getConfig()
                    .getOrDefault(Universe.LABEL_K8S_RESOURCES, "false")
                    .equals("true") /* k8sNewLabels */,
                universe.getName());
        if (CollectionUtils.isEmpty(ips)) {
          return null;
        }

        int rpcPort;
        switch (type) {
          case MASTER:
            rpcPort = universeDetails.communicationPorts.masterRpcPort;
            break;
          case YSQLSERVER:
            rpcPort = universeDetails.communicationPorts.ysqlServerRpcPort;
            break;
          case YQLSERVER:
            rpcPort = universeDetails.communicationPorts.yqlServerRpcPort;
            break;
          case REDISSERVER:
            rpcPort = universeDetails.communicationPorts.redisServerRpcPort;
            break;
          default:
            throw new IllegalArgumentException("Unexpected type " + type);
        }
        ips.stream().forEach(ip -> allIPs.add(String.format("%s:%d", ip, rpcPort)));
      }
      return String.join(",", allIPs);
    }
  }

  /* kubernetes interface */

  public abstract void createNamespace(
      Map<String, String> config, String namespace, Map<String, String> labels);

  public abstract void applySecret(
      Map<String, String> config, String namespace, String pullSecret, Map<String, String> labels);

  public abstract Pod getPodObject(Map<String, String> config, String namespace, String podName);

  public abstract String getCloudProvider(Map<String, String> config);

  public abstract List<Pod> getPodInfos(
      Map<String, String> config, String universePrefix, String namespace);

  public abstract List<Service> getServices(
      Map<String, String> config, String universePrefix, String namespace);

  public abstract List<Namespace> getNamespaces(Map<String, String> config);

  public boolean namespaceExists(Map<String, String> config, String namespace) {
    Set<String> namespaceNames =
        getNamespaces(config).stream()
            .map(n -> n.getMetadata().getName())
            .collect(Collectors.toSet());
    return namespaceNames.contains(namespace);
  }

  public abstract boolean dbNamespaceExists(
      Map<String, String> config, String namespace, Map<String, String> labels);

  public abstract PodStatus getPodStatus(
      Map<String, String> config, String namespace, String podName);

  /**
   * @return the first that exists of loadBalancer.hostname, loadBalancer.ip, clusterIp
   */
  public abstract Set<String> getPreferredServiceIP(
      Map<String, String> config,
      String universePrefix,
      String namespace,
      boolean isMaster,
      boolean k8sNewLabels,
      String universeName);

  public abstract List<Node> getNodeInfos(Map<String, String> config);

  public abstract Secret getSecret(
      Map<String, String> config, String secretName, @Nullable String namespace);

  public abstract void updateNumNodes(
      Map<String, String> config,
      String universePrefix,
      String namespace,
      int numNodes,
      boolean newNamingStyle);

  public abstract void PauseAllPodsInRelease(
      Map<String, String> config, String universePrefix, String namespace, boolean newNamingStyle);

  // Deletes the StatefulSets, then the PVCs, labelled with any of the given helm release names.
  public abstract void deleteStorage(
      UUID universeUUID,
      Map<String, String> config,
      Collection<String> helmReleaseNames,
      String namespace);

  public abstract void deleteNamespace(Map<String, String> config, String namespace);

  public abstract void deletePod(Map<String, String> config, String namespace, String podName);

  public abstract List<Event> getEvents(Map<String, String> config, String namespace);

  public abstract boolean deleteStatefulSet(
      Map<String, String> config, String namespace, String stsName);

  // Fetch the StatefulSet(s) matching the given helm release name and app type
  // (yb-master/yb-tserver) and delete them. The actual STS name can carry a non-zero STS index
  // suffix (e.g. after a full move), so resolving the name via labels is more reliable than
  // constructing it. If no matching StatefulSet is found, this is a no-op.
  public abstract void deleteStatefulSet(
      Map<String, String> config,
      String namespace,
      String helmReleaseName,
      String appName,
      boolean newNamingStyle);

  public abstract boolean expandPVC(
      UUID universeUUID,
      Map<String, String> config,
      String namespace,
      String helmReleaseName,
      String appName,
      String newDiskSize,
      boolean newNamingStyle);

  public abstract List<Quantity> getPVCSizeList(
      Map<String, String> config,
      String namespace,
      String helmReleaseName,
      String appName,
      boolean newNamingStyle);

  public abstract List<PersistentVolumeClaim> getPVCs(
      Map<String, String> config,
      String namespace,
      String helmReleaseName,
      String appName,
      boolean newNamingStyle);

  public abstract List<Pod> getPods(
      Map<String, String> config,
      String namespace,
      String helmReleaseName,
      String appName,
      boolean newNamingStyle);

  public abstract void deleteAllServerTypePods(
      Map<String, String> config,
      String namespace,
      ServerType serverType,
      String releaseName,
      boolean newNamingStyle);

  public abstract void copyFileToPod(
      Map<String, String> config,
      String namespace,
      String podName,
      String containerName,
      String srcFilePath,
      String destFilePath);

  public abstract String executeCommandInPodContainer(
      Map<String, String> config,
      String namespace,
      String podName,
      String containerName,
      List<String> commandArgs);

  // Get the name of StorageClass used for master/tserver PVCs.
  public abstract String getStorageClassName(
      Map<String, String> config,
      String namespace,
      String universePrefix,
      boolean forMaster,
      boolean newNamingStyle);

  public abstract boolean storageClassAllowsExpansion(
      Map<String, String> config, String storageClassName);

  public abstract String getCurrentContext(Map<String, String> azConfig);

  public abstract String execCommandProcessErrors(
      Map<String, String> config, List<String> commandList);

  public abstract String getK8sResource(
      Map<String, String> config, String k8sResource, String namespace, String outputFormat);

  public abstract String getEvents(Map<String, String> config, String namespace, String string);

  public abstract String getK8sVersion(Map<String, String> config, String outputFormat);

  public abstract String getPlatformNamespace();

  public abstract String getPlatformPodName();

  public abstract String getHelmValues(
      Map<String, String> config, String namespace, String helmReleaseName, String outputFormat);

  @Data
  @ToString(includeFieldNames = true)
  @AllArgsConstructor
  public static class RoleData {
    public String kind;
    public String name;
    public String namespace;
  }

  public abstract List<RoleData> getAllRoleDataForServiceAccountName(
      Map<String, String> config, String serviceAccountName);

  public abstract String getServiceAccountPermissions(
      Map<String, String> config, RoleData roleData, String outputFormat);

  public abstract String getStorageClass(
      Map<String, String> config, String storageClassName, String outputFormat);

  public abstract StorageClass getStorageClass(Map<String, String> config, String storageClassName);

  public abstract String getKubeconfigUser(Map<String, String> config);

  public abstract String getKubeconfigCluster(Map<String, String> config);

  // Ready means the StatefulSet has exactly replicaCount pods and all of them are ready. Missing
  // status fields parse as -1: Kubernetes omits readyReplicas when it is 0, and older clusters do
  // not report availableReplicas, so either ready count is accepted.
  protected static boolean isStatefulSetReady(Map<String, Integer> status, int replicaCount) {
    return status.get("replicas") == replicaCount
        && (replicaCount == 0
            || status.get("readyReplicas") == replicaCount
            || status.get("availableReplicas") == replicaCount);
  }

  public abstract boolean checkStatefulSetStatus(
      Map<String, String> config, String namespace, String labelSelector, int replicaCount);

  public abstract void deleteUnusedPVCs(
      Map<String, String> config,
      String namespace,
      String helmReleaseName,
      String appName,
      boolean newNamingStyle,
      int replicaCount,
      Duration readyTimeout);

  public abstract boolean resourceExists(
      Map<String, String> config, String resourceType, String resourceName, String namespace);

  public abstract Map<ServerType, String> getServerTypeGflagsChecksumMap(
      String namespace, String helmReleaseName, Map<String, String> config, boolean newNamingStyle);

  public abstract String getCertChecksum(
      String namespace, String helmReleaseName, Map<String, String> config);

  public abstract void deleteNamespacedService(
      Map<String, String> config, String namespace, String universeName);

  public abstract void deleteNamespacedService(
      Map<String, String> config,
      String namespace,
      String universeName,
      @Nullable Set<String> serviceNames);

  public abstract void updateNamespacedServiceOwnership(
      Map<String, String> config, String namespace, String universeName, String ownerReleaseName);

  public abstract List<Service> getNamespacedServices(
      Map<String, String> config, String namespace, String universeName);
}
