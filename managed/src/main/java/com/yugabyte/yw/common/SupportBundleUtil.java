/*
 * Copyright 2022 YugabyteDB, Inc. and Contributors
 *
 * Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
 * may not use this file except in compliance with the License. You
 * may obtain a copy of the License at
 *
 * https://github.com/YugaByte/yugabyte-db/blob/master/licenses/
 * POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt
 */
package com.yugabyte.yw.common;

import static com.yugabyte.yw.common.Util.getDataDirectoryPath;

import com.fasterxml.jackson.databind.JsonNode;
import com.google.common.annotations.VisibleForTesting;
import com.google.inject.Inject;
import com.google.inject.Singleton;
import com.typesafe.config.Config;
import com.yugabyte.yw.common.KubernetesManager.RoleData;
import com.yugabyte.yw.common.RedactingService.RedactionTarget;
import com.yugabyte.yw.common.gflags.GFlagsValidation;
import com.yugabyte.yw.common.utils.Pair;
import com.yugabyte.yw.controllers.handlers.UniverseInfoHandler;
import com.yugabyte.yw.forms.UniverseResp;
import com.yugabyte.yw.models.Alert;
import com.yugabyte.yw.models.Audit;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.HighAvailabilityConfig;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.RuntimeConfigEntry;
import com.yugabyte.yw.models.ScopedRuntimeConfig;
import com.yugabyte.yw.models.SupportBundle;
import com.yugabyte.yw.models.SupportBundleV2;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.Users;
import com.yugabyte.yw.models.XClusterConfig;
import com.yugabyte.yw.models.XClusterNamespaceConfig;
import com.yugabyte.yw.models.XClusterTableConfig;
import com.yugabyte.yw.models.YugawareProperty;
import com.yugabyte.yw.models.configs.CustomerConfig;
import com.yugabyte.yw.models.filters.AlertFilter;
import com.yugabyte.yw.models.helpers.CloudInfoInterface;
import com.yugabyte.yw.models.helpers.CommonUtils;
import com.yugabyte.yw.models.helpers.NodeDetails;
import io.ebean.PagedList;
import java.io.File;
import java.io.IOException;
import java.nio.charset.Charset;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.text.DateFormat;
import java.text.ParseException;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Comparator;
import java.util.Date;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Optional;
import java.util.Set;
import java.util.UUID;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import java.util.stream.Collectors;
import java.util.stream.Stream;
import lombok.AllArgsConstructor;
import lombok.Data;
import lombok.ToString;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.collections4.ListUtils;
import org.apache.commons.io.FileUtils;
import org.apache.commons.lang3.exception.ExceptionUtils;
import org.apache.commons.lang3.time.DateUtils;
import org.joda.time.DateTime;
import play.libs.Json;

@Slf4j
@Singleton
public class SupportBundleUtil {

  public static final String kubectlOutputFormat = "yaml";
  private static final String[] LOG_FILE_DATE_FORMATS = {
    "yyyyMMdd-HHmmss", "yyyy-MM-dd_HHmmss", "yyyy-MM-dd", "yyyyMMdd"
  };

  @Inject private GFlagsValidation gFlagsValidation;

  public Date getDateNDaysAgo(Date currDate, int days) {
    Date dateNDaysAgo = new DateTime(currDate).minusDays(days).toDate();
    return dateNDaysAgo;
  }

  public Date getDateNDaysAfter(Date currDate, int days) {
    Date dateNDaysAgo = new DateTime(currDate).plusDays(days).toDate();
    return dateNDaysAgo;
  }

  public Date getTodaysDate() throws ParseException {
    SimpleDateFormat sdf = new SimpleDateFormat("yyyy-MM-dd");
    Date dateToday = sdf.parse(sdf.format(new Date()));
    return dateToday;
  }

  /**
   * Truncates a date to midnight local time. Needed when comparing a caller-supplied instant
   * against dates parsed out of log file names, which carry no time of day.
   */
  public Date getDateWithoutTime(Date date) {
    return new DateTime(date).withTimeAtStartOfDay().toDate();
  }

  public Date getDateFromBundleFileName(String fileName) throws ParseException {
    SimpleDateFormat bundleSdf = new SimpleDateFormat("yyyyMMddHHmmss.SSS");
    SimpleDateFormat newSdf = new SimpleDateFormat("yyyy-MM-dd");

    String[] fileNameSplit = fileName.split("-");
    String fileDateStr = fileNameSplit[fileNameSplit.length - 2];
    return newSdf.parse(newSdf.format(bundleSdf.parse(fileDateStr)));
  }

  public boolean isValidDate(Date date) {
    return date != null;
  }

  // Checks if a given date is between 2 other given dates (startDate and endDate both inclusive)
  public boolean checkDateBetweenDates(Date dateToCheck, Date startDate, Date endDate) {
    return !dateToCheck.before(startDate) && !dateToCheck.after(endDate);
  }

  // Checks if the startDate is before the endDate
  public boolean checkDatesValid(Date startDate, Date endDate) {
    return startDate.before(endDate);
  }

  public Date getDateNMinutesAgo(Date date, int minutes) {
    Date dateNMinutesAgo = new DateTime(date).minusMinutes(minutes).toDate();
    return dateNMinutesAgo;
  }

  /**
   * Simplified the following 4 cases to extract appropriate start and end date 1. If both of the
   * dates are given and valid 2. If only the start date is valid, filter from startDate till the
   * end 3. If only the end date is valid, filter from the beginning till endDate 4. Default : If no
   * dates are specified, download all the files from last n days
   *
   * <p>Start and end instants from the caller are preserved (including time-of-day). When neither
   * date is set, the range ends at the current time and starts at {@code default_date_range} days
   * before that instant.
   */
  public Pair<Date, Date> getValidStartAndEndDates(Config config, Date sDate, Date eDate)
      throws Exception {
    Date startDate, endDate;
    boolean startDateIsValid = isValidDate(sDate);
    boolean endDateIsValid = isValidDate(eDate);
    int default_date_range = config.getInt("yb.support_bundle.default_date_range");
    if (!startDateIsValid && !endDateIsValid) {
      endDate = new Date();
      startDate = getDateNDaysAgo(endDate, default_date_range);
    } else {
      endDate = endDateIsValid ? eDate : new Date();
      startDate = startDateIsValid ? sDate : getDateNDaysAgo(endDate, default_date_range);
    }
    return new Pair<Date, Date>(startDate, endDate);
  }

  public List<String> sortDatesWithPattern(List<String> datesList, String sdfPattern) {
    // Sort the list of dates based on the given 'SimpleDateFormat' pattern
    List<String> sortedList = new ArrayList<String>(datesList);
    Collections.sort(
        sortedList,
        new Comparator<String>() {
          DateFormat f = new SimpleDateFormat(sdfPattern);

          @Override
          public int compare(String o1, String o2) {
            try {
              return f.parse(o1).compareTo(f.parse(o2));
            } catch (ParseException e) {
              return 0;
            }
          }
        });

    return sortedList;
  }

  /**
   * Filter and return only the strings which match given regex patterns.
   *
   * @param list original list of paths
   * @param regexList list of regex strings to match against
   * @return list of paths after regex filtering
   */
  public List<String> filterList(List<String> list, List<String> regexList) {
    return filterListByPatterns(list, compileRegexPatterns(regexList));
  }

  /**
   * Filter and return only the strings which match any precompiled regex pattern.
   *
   * @param list original list of paths
   * @param patterns list of precompiled regex patterns to match against
   * @return list of paths after regex filtering
   */
  private List<String> filterListByPatterns(List<String> list, List<Pattern> patterns) {
    List<String> result = new ArrayList<String>();
    for (String entry : list) {
      for (Pattern pattern : patterns) {
        if (pattern.matcher(entry).matches()) {
          result.add(entry);
        }
      }
    }
    return result;
  }

  /**
   * Compiles a list of regex strings into reusable {@link Pattern} instances.
   *
   * @param regexList list of regex strings
   * @return list of compiled regex patterns
   */
  private List<Pattern> compileRegexPatterns(List<String> regexList) {
    List<Pattern> patterns = new ArrayList<>(regexList.size());
    for (String regex : regexList) {
      patterns.add(Pattern.compile(regex));
    }
    return patterns;
  }

  private String extractFileTypeFromFileNameAndPatterns(
      String fileName, List<Pattern> filePatterns) {
    String fileType = "";
    try {
      for (Pattern filePattern : filePatterns) {
        Matcher fileNameMatcher = filePattern.matcher(fileName);
        if (fileNameMatcher.matches()) {
          fileType = fileNameMatcher.group(1);
          return fileType;
        }
      }
    } catch (Exception e) {
      log.error(
          "Could not extract file type from file name '{}' and regex pattern list '{}'.",
          fileName,
          filePatterns);
    }
    return fileType;
  }

  private Date extractDateTimeFromFileNameAndPatterns(String fileName, List<Pattern> filePatterns) {
    Date fileDate = new Date(0);
    try {
      for (Pattern filePattern : filePatterns) {
        Matcher fileNameMatcher = filePattern.matcher(fileName);
        if (fileNameMatcher.matches()) {
          for (int groupIndex = 1; groupIndex <= fileNameMatcher.groupCount(); ++groupIndex) {
            try {
              String fileDateString = fileNameMatcher.group(groupIndex);
              fileDate = DateUtils.parseDate(fileDateString, LOG_FILE_DATE_FORMATS);
              return fileDate;
            } catch (Exception e) {
              // Do nothing and skip.
              // We don't want to log this because it pollutes the logs.
            }
          }
        }
      }
    } catch (Exception e) {
      log.error(
          "Could not extract date from file name '{}' and regex pattern list '{}'.",
          fileName,
          filePatterns);
    }
    return fileDate;
  }

  // Gets the path to "yb-data/" folder on the node (Ex: "/mnt/d0", "/mnt/disk0")
  public String getDataDirPath(
      Universe universe, NodeDetails node, NodeUniverseManager nodeUniverseManager, Config config) {

    return getDataDirectoryPath(universe, node, config);
  }

  public void deleteFile(Path filePath) {
    if (FileUtils.deleteQuietly(new File(filePath.toString()))) {
      log.info("Successfully deleted file with path: {}", filePath);
    } else {
      log.info("Failed to delete file with path: {}", filePath);
    }
  }

  public void deleteSupportBundle(SupportBundle supportBundle) {
    // Delete the actual archive file
    Path supportBundlePath = supportBundle.getPathObject();
    if (supportBundlePath != null) {
      deleteFile(supportBundlePath);
    }
    // Deletes row from the support_bundle db table
    SupportBundle.delete(supportBundle.getBundleUUID());
  }

  public void deleteSupportBundleV2(SupportBundleV2 supportBundle) {
    Path supportBundlePath = supportBundle.getPathObject();
    if (supportBundlePath != null) {
      deleteFile(supportBundlePath);
    }
    SupportBundleV2.delete(supportBundle.getBundleUUID());
  }

  /**
   * Uses capturing groups in regex pattern for easy retrieval of the file type. File type is
   * considered to be the first capturing group in the file name regex. Used to segregate files
   * based on master, tserver, WARNING, INFO, postgresql, controller, etc.
   *
   * <p>Example: If file name =
   * "/mnt/disk0/yb-data/yb-data/tserver/logs/postgresql-2026-05-06_091713.log", Then file type =
   * "/mnt/disk0/yb-data/yb-data/tserver/logs/postgresql-"
   *
   * @param fileName the entire file name or path
   * @param fileRegexList list of regex strings to match against any of them
   * @return the file type string
   */
  public String extractFileTypeFromFileNameAndRegex(String fileName, List<String> fileRegexList) {
    return extractFileTypeFromFileNameAndPatterns(fileName, compileRegexPatterns(fileRegexList));
  }

  /**
   * Uses capturing groups in regex pattern for easier retrieval of necessary info. Extracts the
   * timestamp from the filename capture in formats "yyyyMMdd-HHmmss" (master/tserver and
   * yb-controller logs, e.g. {@code yb-controller-server...log.INFO.20260511-094842}),
   * "yyyy-MM-dd_HHmmss" (postgresql and connection manager logs, e.g. {@code
   * postgresql-2026-05-06_091713.log}, {@code ysql-conn-mgr-2024-12-24_065828.log}), "yyyy-MM-dd",
   * or "yyyyMMdd". The full time-of-day from the capture is preserved when present.
   *
   * @param fileName the entire file name or path
   * @param fileRegexList list of regex strings to match against any of them
   * @return the parsed {@link Date} from the file name regex group
   */
  public Date extractDateFromFileNameAndRegex(String fileName, List<String> fileRegexList) {
    return extractDateTimeFromFileNameAndRegex(fileName, fileRegexList);
  }

  /**
   * Extracts the timestamp from the filename capture; same behavior as {@link
   * #extractDateFromFileNameAndRegex} and kept for call sites that name this explicitly.
   *
   * @param fileName the entire file name or path
   * @param fileRegexList list of regex strings to match against
   * @return the parsed {@link Date} from the file name regex group
   */
  public Date extractDateTimeFromFileNameAndRegex(String fileName, List<String> fileRegexList) {
    return extractDateTimeFromFileNameAndPatterns(fileName, compileRegexPatterns(fileRegexList));
  }

  /**
   * Filters a list of log file paths with regex pattern/s and between given start and end dates.
   *
   * <p>Core logic for a loose bound filtering based on dates (little bit tricky): Gets all the
   * files which have logs for requested time period, even when partial log statements present in
   * the file before the start date. Example: Assume log files are as follows (d1 = day 1, d2 = day
   * 2, ... in sorted order) => d1.gz, d2.gz, d5.gz => And user requested {startDate = d3, endDate =
   * d6} => Output files will be: {d2.gz, d5.gz} Due to d2.gz having all the logs from d2-d4,
   * therefore overlapping with given startDate
   *
   * @param logFilePaths list of file paths to filter and retrieve.
   * @param fileRegexList list of regex strings to match against.
   * @param startDate the start date to filter from (inclusive).
   * @param endDate the end date to filter till (inclusive).
   * @return list of paths after filtering based on dates.
   * @throws ParseException when a date cannot be parsed from a matching file name
   */
  public List<String> filterFilePathsBetweenDates(
      List<String> logFilePaths, List<String> fileRegexList, Date startDate, Date endDate)
      throws ParseException {
    return filterFilePathsBetweenDatesByPatterns(
        logFilePaths, compileRegexPatterns(fileRegexList), startDate, endDate);
  }

  /**
   * Filters a list of log file paths by precompiled regex patterns and between given start and end
   * dates.
   *
   * @param logFilePaths list of file paths to filter and retrieve.
   * @param filePatterns list of precompiled regex patterns to match against.
   * @param startDate the start date to filter from (inclusive).
   * @param endDate the end date to filter till (inclusive).
   * @return list of paths after filtering based on dates.
   * @throws ParseException when a date cannot be parsed from a matching file name
   */
  private List<String> filterFilePathsBetweenDatesByPatterns(
      List<String> logFilePaths, List<Pattern> filePatterns, Date startDate, Date endDate)
      throws ParseException {

    // Final filtered log paths
    List<String> filteredLogFilePaths = new ArrayList<>();

    // Initial filtering of the file names based on regex
    logFilePaths = filterListByPatterns(logFilePaths, filePatterns);

    // Map of the <fileType, List<filePath>>
    // This is required so that we can filter each type of file according to start and end dates.
    // Example of map:
    // {"/mnt/d0/master/logs/log.INFO." :
    //    ["/mnt/d0/master/logs/log.INFO.20221120-000000.log.gz",
    //     "/mnt/d0/master/logs/log.INFO.20221121-000000.log"]}
    // The reason we don't use a map of <fileType, List<Date>> is because we need to return the
    // entire path.
    Map<String, List<String>> fileTypeToDate =
        logFilePaths.stream()
            .collect(
                Collectors.groupingBy(
                    p -> extractFileTypeFromFileNameAndPatterns(p, filePatterns)));
    Map<String, Date> cachedPaths = new HashMap<>();

    // Loop through each file type
    for (String fileType : fileTypeToDate.keySet()) {
      // Sort the files in descending order of extracted date
      Collections.sort(
          fileTypeToDate.get(fileType),
          new Comparator<String>() {
            @Override
            public int compare(String path1, String path2) {
              Date date1 =
                  cachedPaths.computeIfAbsent(
                      path1, k -> extractDateTimeFromFileNameAndPatterns(k, filePatterns));
              Date date2 =
                  cachedPaths.computeIfAbsent(
                      path2, k -> extractDateTimeFromFileNameAndPatterns(k, filePatterns));
              return date2.compareTo(date1);
            }
          });

      // Filter file paths according to start and end dates
      // Add filtered date paths to final list
      for (String filePathToCheck : fileTypeToDate.get(fileType)) {
        Date dateToCheck =
            cachedPaths.computeIfAbsent(
                filePathToCheck, k -> extractDateTimeFromFileNameAndPatterns(k, filePatterns));
        if (checkDateBetweenDates(dateToCheck, startDate, endDate)) {
          filteredLogFilePaths.add(filePathToCheck);
        }
        // This is required to collect extra log/s before the start date for partial overlap
        else if (dateToCheck.before(startDate)) {
          filteredLogFilePaths.add(filePathToCheck);
          break;
        }
      }
    }
    return filteredLogFilePaths;
  }

  /**
   * Ensures that all directories exist along the given path by creating them if absent.
   *
   * @param dirPath the path to create directories.
   * @return the Path object of the original path.
   * @throws IOException if not able to create / access the files properly.
   */
  public Path createDirectories(String dirPath) throws IOException {
    return Files.createDirectories(Paths.get(dirPath));
  }

  /**
   * Logs error encountered while getting any k8s support bundle file to the local target file
   * location
   *
   * @param errorMessage Error message to be written to the file
   * @param e Exception which caused the error
   * @param localFilePath target file to which the error has to be written
   */
  public void logK8sError(String errorMessage, Exception e, String localFilePath) {
    log.error(errorMessage, e);

    String fileErrorMessage =
        errorMessage + System.lineSeparator() + ExceptionUtils.getStackTrace(e);
    // The exception message can quote the failed command's output.
    writeKubectlOutputToFile(fileErrorMessage, localFilePath);
  }

  public enum KubernetesResourceType {
    PODS,
    CONFIGMAPS,
    SERVICES,
    STATEFULSETS,
    PERSISTENTVOLUMECLAIMS,
    SECRETS,
    EVENTS,
    STORAGECLASS
  }

  @Data
  @AllArgsConstructor
  public static class OverriddenRuntimeConfig {
    public String key;
    public String value;
    public String scopeType;
    public UUID scopeUuid;
    public String scopeName;
  }

  @Data
  @AllArgsConstructor
  private static class ScopeInfo {
    private String scopeType;
    private String scopeName;
  }

  @Data
  @ToString(includeFieldNames = true)
  @AllArgsConstructor
  public static class KubernetesCluster {
    public String clusterName;
    public Map<String, String> config;
    public Map<String, String> namespaceToAzNameMap;

    /**
     * Checks if the list of KubernetesCluster objects contains a cluster with a given name.
     *
     * @param kubernetesClusters the list of k8s clusters objects.
     * @param clusterName the cluster name to check for.
     * @return true if it already exists, else false.
     */
    public static boolean listContainsClusterName(
        List<KubernetesCluster> kubernetesClusters, String clusterName) {
      return kubernetesClusters.stream()
          .map(KubernetesCluster::getClusterName)
          .filter(clusterName::equals)
          .findFirst()
          .isPresent();
    }

    /**
     * Returns the Kubernetes cluster object with a given name.
     *
     * @param kubernetesClusters the list of k8s clusters objects.
     * @param clusterName the cluster name to check for.
     * @return the kubernetes cluster object if it exists in the list, else null;
     * @throws Exception when multiple kubernetes clusters exist with the same name.
     */
    public static KubernetesCluster findKubernetesClusterWithName(
        List<KubernetesCluster> kubernetesClusters, String clusterName) throws Exception {
      List<KubernetesCluster> filteredKubernetesClusters =
          kubernetesClusters.stream()
              .filter(kubernetesCluster -> clusterName.equals(kubernetesCluster.getClusterName()))
              .collect(Collectors.toList());
      if (filteredKubernetesClusters == null || filteredKubernetesClusters.size() > 1) {
        throw new Exception("Found multiple kubernetes clusters with same cluster name.");
      }
      if (filteredKubernetesClusters.size() < 1) {
        return null;
      }
      return filteredKubernetesClusters.get(0);
    }

    /**
     * Adds a {namespace : azname} to a kubernetes cluster with the given name in a list of cluster
     * objects.
     *
     * @param kubernetesClusters the list of k8s clusters objects.
     * @param clusterName the cluster name to check for.
     * @param namespace the namespace in the kubernetes cluster to add.
     * @param azName the zone name corresponding to the given namespace to add.
     */
    public static void addNamespaceToKubernetesClusterInList(
        List<KubernetesCluster> kubernetesClusters,
        String clusterName,
        String namespace,
        String azName) {
      for (int i = 0; i < kubernetesClusters.size(); ++i) {
        if (kubernetesClusters.get(i).getClusterName().equals(clusterName)) {
          kubernetesClusters.get(i).namespaceToAzNameMap.put(namespace, azName);
        }
      }
    }
  }

  /**
   * For the metadata JSON, which the tree redaction has already handled; it can still carry the
   * telemetry exporter credentials (PLAT-22613). Raw kubectl/helm output goes through
   * writeKubectlOutputToFile instead, which also redacts the gflags.
   */
  public boolean writeStringToFile(String message, String localFilePath, boolean append) {
    return write(RedactingService.redactTelemetryCredentials(message), localFilePath, append);
  }

  private boolean write(String content, String localFilePath, boolean append) {
    try {
      FileUtils.writeStringToFile(
          new File(localFilePath), content, Charset.forName("UTF-8"), append);
      return true;
    } catch (IOException e) {
      log.error("Failed writing output string to file: ", e);
      return false;
    }
  }

  public boolean writeStringToFile(String message, String localFilePath) {
    return writeStringToFile(message, localFilePath, false);
  }

  /**
   * Writes raw kubectl/helm output, which carries the universe gflags ("helm get values" always,
   * and the pod specs as container args with charts before PLAT-13974) and the telemetry
   * credentials. The gflags are redacted as KubernetesManager redacts kubectl output for the log,
   * with the passes that can run past an unclosed value one line at a time. That redaction cuts an
   * HBA line from ldapbindpasswd to its end, so it is not for the metadata JSON, which the tree
   * redaction has already handled.
   */
  public boolean writeKubectlOutputToFile(String output, String localFilePath) {
    String redacted;
    try {
      // NativeKubernetesManager returns null for these commands; the file is left empty.
      redacted =
          RedactingService.redactTelemetryCredentials(
              RedactingService.redactShellOutput(
                  Objects.toString(output, ""), RedactionTarget.LOGS));
    } catch (RuntimeException e) {
      log.error(
          "Failed to redact the output for {}; leaving it out of the bundle.", localFilePath, e);
      write("Output withheld: redaction failed, see the YBA log.\n", localFilePath, false);
      return false;
    }
    return write(redacted, localFilePath, false);
  }

  /**
   * Gets the kubernetes service account name from the provider config object. This is a best effort
   * to parse the service account from the kubeconfig user.
   *
   * @param provider the provider object for the universe cluster.
   * @param kubernetesManager the k8s manager object (Shell / Native).
   * @param config tell the k8s manager where kubeconfig is.
   * @return the service account name.
   */
  public String getServiceAccountName(
      Provider provider, KubernetesManager kubernetesManager, Map<String, String> config) {
    String serviceAccountName = "";
    Map<String, String> providerConfig = CloudInfoInterface.fetchEnvVars(provider);
    // If the provider has the KUBECONFIG_SERVICE_ACCOUNT key, we can use it directly. Otherwise,
    // we will attempt to parse the service account from the kubeconfig. Kubeconfigs generated using
    // generate_kubeconfig.py will have a user with the format <service account>-<cluster>.
    if (providerConfig.containsKey("KUBECONFIG_SERVICE_ACCOUNT")) {
      serviceAccountName = providerConfig.get("KUBECONFIG_SERVICE_ACCOUNT");
    } else {
      String username = kubernetesManager.getKubeconfigUser(config);
      String clusterName = kubernetesManager.getKubeconfigCluster(config);

      // Use regex to get the service account from the pattern (service account name)-(clusterName)
      Pattern pattern = Pattern.compile(String.format("^(.*)-%s", clusterName));
      Matcher matcher = pattern.matcher(username);
      if (matcher.find()) {
        serviceAccountName = matcher.group(1);
      }
    }

    return serviceAccountName;
  }

  /**
   * Gets the permissions for all the roles associated with the service account name and saves all
   * the outputs to a directory.
   *
   * @param kubernetesManager the k8s manager object (Shell / Native).
   * @param serviceAccountName the service account name to get permissions for.
   * @param destDir the local directory path to save the commands outputs to.
   */
  public void getServiceAccountPermissionsToFile(
      KubernetesManager kubernetesManager,
      Map<String, String> config,
      String serviceAccountName,
      String destDir,
      UUID universeUUID,
      String universeName) {
    List<RoleData> roleDataList =
        kubernetesManager.getAllRoleDataForServiceAccountName(config, serviceAccountName);
    log.debug(
        String.format(
            "Role data list for service account name '%s' = %s.",
            serviceAccountName, roleDataList.toString()));
    for (RoleData roleData : roleDataList) {
      String localFilePath =
          destDir
              + String.format(
                  "/get_%s_%s_%s.%s",
                  roleData.kind, roleData.name, roleData.namespace, kubectlOutputFormat);
      try {

        String resourceOutput =
            kubernetesManager.getServiceAccountPermissions(config, roleData, kubectlOutputFormat);
        writeKubectlOutputToFile(resourceOutput, localFilePath);
      } catch (Exception e) {
        logK8sError(
            String.format(
                "Error when getting service account permissions for "
                    + "service account '%s' on universe (%s, %s) : ",
                serviceAccountName, universeUUID.toString(), universeName),
            e,
            localFilePath);
      }
    }
  }

  /**
   * Gets the set of all storage class names from all namespaces with master and tserver for a
   * particular kubernetes cluster.
   *
   * @param kubernetesManager the k8s manager object (Shell / Native).
   * @param kubernetesCluster the k8s cluster object.
   * @param isMultiAz if the provider is multi az.
   * @param nodePrefix the node prefix of the universe.
   * @param isReadOnlyUniverseCluster if the universe cluster is a read replica.
   * @return a set of all storage class names
   */
  public Set<String> getAllStorageClassNames(
      String universeName,
      KubernetesManager kubernetesManager,
      KubernetesCluster kubernetesCluster,
      boolean isMultiAz,
      String nodePrefix,
      boolean isReadOnlyUniverseCluster,
      boolean newNamingStyle) {
    Set<String> allStorageClassNames = new HashSet<String>();

    for (Map.Entry<String, String> namespaceToAzName :
        kubernetesCluster.namespaceToAzNameMap.entrySet()) {
      String namespace = namespaceToAzName.getKey();
      String helmReleaseName =
          KubernetesUtil.getHelmReleaseName(
              isMultiAz,
              nodePrefix,
              universeName,
              namespaceToAzName.getValue(),
              isReadOnlyUniverseCluster,
              newNamingStyle);

      String masterStorageClassName =
          kubernetesManager.getStorageClassName(
              kubernetesCluster.config, namespace, helmReleaseName, true, newNamingStyle);
      allStorageClassNames.add(masterStorageClassName);

      String tserverStorageClassName =
          kubernetesManager.getStorageClassName(
              kubernetesCluster.config, namespace, helmReleaseName, false, newNamingStyle);
      allStorageClassNames.add(tserverStorageClassName);
    }

    return allStorageClassNames;
  }

  public void batchWiseDownload(
      UniverseInfoHandler universeInfoHandler,
      Customer customer,
      Universe universe,
      Path bundlePath,
      NodeDetails node,
      Path nodeTargetFile,
      String nodeHomeDir,
      List<String> sourceNodeFiles,
      String componentName,
      boolean skipUntar) {
    // Run command for large number of files in batches.
    List<List<String>> batchesNodeFiles = ListUtils.partition(sourceNodeFiles, 1000);
    int batchIndex = 0;
    for (List<String> batchNodeFiles : batchesNodeFiles) {
      batchIndex++;
      log.debug("Running batch {} for {}.", batchIndex, componentName);
      Path targetFile =
          universeInfoHandler.downloadNodeFile(
              customer, universe, node, nodeHomeDir, batchNodeFiles, nodeTargetFile);
      try {
        if (Files.exists(targetFile)) {
          if (!skipUntar) {
            String archiveName = targetFile.getFileName().toString();
            // Where unGzip writes the tar. It stays there, partly written, if unGzip throws.
            File unZippedFile =
                new File(
                    bundlePath.toAbsolutePath().toString(),
                    archiveName.substring(0, archiveName.length() - 3));
            try {
              unZippedFile =
                  com.yugabyte.yw.common.utils.FileUtils.unGzip(
                      new File(targetFile.toAbsolutePath().toString()),
                      new File(bundlePath.toAbsolutePath().toString()));
              Files.delete(targetFile);
              com.yugabyte.yw.common.utils.FileUtils.unTar(
                  unZippedFile, new File(bundlePath.toAbsolutePath().toString()));
            } finally {
              // A failed extraction leaves the archives and part of the files in the bundle: drop
              // the archives, whose server.conf is unredacted, and redact what was extracted.
              dropArchive(targetFile);
              dropArchive(unZippedFile.toPath());
              redactSensitiveFilesInBundle(bundlePath.toAbsolutePath().toString(), universe);
            }
          }
        } else {
          log.debug(
              "No files exist at the source path '{}' for universe '{}' for component '{}'.",
              nodeHomeDir,
              universe.getName(),
              componentName);
        }
      } catch (Exception e) {
        log.error(
            String.format(
                "Something went wrong while trying to untar the files from "
                    + "component '%s' in the DB node: ",
                componentName),
            e);
      }
      log.debug("Finished running batch {} for {}.", batchIndex, componentName);
    }
  }

  public void downloadNodeLevelComponent(
      UniverseInfoHandler universeInfoHandler,
      Customer customer,
      Universe universe,
      Path bundlePath,
      NodeDetails node,
      String nodeHomeDir,
      List<String> sourceNodeFiles,
      String componentName,
      boolean skipUntar)
      throws Exception {
    if (node == null) {
      String errMsg =
          String.format(
              "Wrongly called downloadNodeLevelComponent() "
                  + "from '%s' with node = null, on universe = '%s'.",
              componentName, universe.getName());
      throw new RuntimeException(errMsg);
    }

    // Get target file path
    String nodeName = node.getNodeName();
    Path nodeTargetFile = Paths.get(bundlePath.toString(), componentName + ".tar.gz");

    log.debug(
        "Gathering '{}' for node: '{}', source path: '{}', target path: '{}'.",
        componentName,
        nodeName,
        nodeHomeDir,
        nodeTargetFile);

    // Download all logs batch wise
    batchWiseDownload(
        universeInfoHandler,
        customer,
        universe,
        bundlePath,
        node,
        nodeTargetFile,
        nodeHomeDir,
        sourceNodeFiles,
        componentName,
        skipUntar);
  }

  public void ignoreExceptions(Runnable r) {
    try {
      r.run();
    } catch (Exception e) {
      log.error("Error while trying to collect YBA Metadata subcomponent: ", e);
    }
  }

  public void saveMetadata(Customer customer, String destDir, JsonNode jsonData, String fileName) {
    // Declare file path.
    String metadataFilePath = Paths.get(destDir, fileName).toString();

    // Save the collected metadata to above file.
    writeStringToFile(jsonData.toPrettyString(), metadataFilePath);
    log.info(
        "Gathered '{}' data for customer '{}', at path '{}'.",
        fileName,
        customer.getUuid(),
        metadataFilePath);
  }

  public void getCustomerMetadata(Customer customer, String destDir) {
    // Gather metadata.
    JsonNode jsonData =
        RedactingService.filterSecretFields(Json.toJson(customer), RedactionTarget.LOGS);

    // Save the above collected metadata.
    saveMetadata(customer, destDir, jsonData, "customer.json");
  }

  public void getYugawarePropertyMetadata(Customer customer, String destDir) {
    // Gather metadata.
    List<YugawareProperty> yugawareProperties = YugawareProperty.getAll();
    JsonNode jsonData =
        RedactingService.filterSecretFields(Json.toJson(yugawareProperties), RedactionTarget.LOGS);

    // Save the above collected metadata.
    saveMetadata(customer, destDir, jsonData, "yugaware_property.json");
  }

  public void getUniversesMetadata(Customer customer, String destDir) {
    // Gather metadata.
    List<UniverseResp> universes =
        customer.getUniverses().stream().map(u -> new UniverseResp(u)).collect(Collectors.toList());
    JsonNode jsonData =
        RedactingService.filterSecretFields(Json.toJson(universes), RedactionTarget.LOGS);

    // Save the above collected metadata.
    saveMetadata(customer, destDir, jsonData, "universes.json");
  }

  public void getProvidersMetadata(Customer customer, String destDir) {
    // Gather metadata.
    List<Provider> providers = Provider.getAll(customer.getUuid());
    providers.forEach(CloudInfoInterface::mayBeMassageResponse);
    JsonNode jsonData =
        RedactingService.filterSecretFields(Json.toJson(providers), RedactionTarget.LOGS);

    // Save the above collected metadata.
    saveMetadata(customer, destDir, jsonData, "providers.json");
  }

  public void getUsersMetadata(Customer customer, String destDir) {
    // Gather metadata.
    List<Users> users = Users.getAll(customer.getUuid());
    JsonNode jsonData =
        RedactingService.filterSecretFields(Json.toJson(users), RedactionTarget.LOGS);

    // Save the above collected metadata.
    saveMetadata(customer, destDir, jsonData, "users.json");
  }

  public void getCustomerConfigsMetadata(Customer customer, String destDir) {
    // Gather metadata.
    List<CustomerConfig> customerConfigs = CustomerConfig.getAll(customer.getUuid());
    JsonNode jsonData =
        RedactingService.filterSecretFields(Json.toJson(customerConfigs), RedactionTarget.LOGS);

    // Save the above collected metadata.
    saveMetadata(customer, destDir, jsonData, "customer_configs.json");
  }

  public void getTaskMetadata(Customer customer, String destDir, Date startDate, Date endDate) {
    // Gather metadata for customer_task table.
    int pageSize = 10, pageIndex = 0;
    PagedList<CustomerTask> pagedList;
    do {
      pagedList =
          CustomerTask.find
              .query()
              .where()
              .eq("customer_uuid", customer.getUuid())
              .ge("create_time", startDate)
              .le("create_time", endDate)
              .setFirstRow(pageIndex++ * pageSize)
              .setMaxRows(pageSize)
              .findPagedList();
      List<CustomerTask> list = pagedList.getList();
      JsonNode jsonData =
          RedactingService.filterSecretFields(Json.toJson(list), RedactionTarget.LOGS);
      writeStringToFile(
          jsonData.toPrettyString(), Paths.get(destDir, "customer_task.json").toString(), true);
      // For each task, add its subtaks.
      for (CustomerTask task : list) {
        getTaskInfo(task.getTaskUUID(), destDir);
      }
    } while (pagedList.hasNext());
  }

  public void getInstanceTypeMetadata(Customer customer, String destDir) {
    // Gather metadata.
    Set<UUID> providerUUIDs =
        Provider.getAll(customer.getUuid()).stream()
            .map(Provider::getUuid)
            .collect(Collectors.toSet());
    List<InstanceType> instanceTypes =
        InstanceType.getAllInstanceTypes().stream()
            .filter(it -> providerUUIDs.contains(it.getProvider().getUuid()))
            .collect(Collectors.toList());
    JsonNode jsonData =
        RedactingService.filterSecretFields(Json.toJson(instanceTypes), RedactionTarget.LOGS);

    // Save the above collected metadata.
    saveMetadata(customer, destDir, jsonData, "instance_type.json");
  }

  public void getHaMetadata(Customer customer, String destDir) {
    // There can be atmost one config.
    Optional<HighAvailabilityConfig> haConf = HighAvailabilityConfig.get();
    if (haConf.isEmpty()) {
      log.info("No HA config present!");
      return;
    }
    JsonNode jsonData =
        RedactingService.filterSecretFields(Json.toJson(haConf.get()), RedactionTarget.LOGS);
    saveMetadata(customer, destDir, jsonData, "high_availability_config.json");
  }

  public void getAuditLogs(
      Customer customer, Universe universe, String destDir, Date startDate, Date endDate) {
    int pageSize = 50, pageIndex = 0;
    PagedList<?> pagedList;
    do {
      pagedList =
          Audit.find
              .query()
              .where()
              .eq("customer_uuid", customer.getUuid())
              .ge("timestamp", startDate)
              .le("timestamp", endDate)
              .setFirstRow(pageIndex++ * pageSize)
              .setMaxRows(pageSize)
              .findPagedList();
      JsonNode jsonData =
          RedactingService.filterSecretFields(
              Json.toJson(pagedList.getList()), RedactionTarget.LOGS);
      jsonData =
          RedactingService.redactAuditAdditionalDetails(jsonData, universe, gFlagsValidation);
      writeStringToFile(
          jsonData.toPrettyString(), Paths.get(destDir, "audit.json").toString(), true);
    } while (pagedList.hasNext());
  }

  public void getXclusterMetadata(Customer customer, String destDir) {
    List<XClusterConfig> xClusterConfigs = XClusterConfig.getAllXClusterConfigs();
    JsonNode jsonData =
        RedactingService.filterSecretFields(Json.toJson(xClusterConfigs), RedactionTarget.LOGS);
    saveMetadata(customer, destDir, jsonData, "xcluster_config.json");

    List<XClusterTableConfig> xClusterTableConfigs = XClusterTableConfig.find.all();
    jsonData =
        RedactingService.filterSecretFields(
            Json.toJson(xClusterTableConfigs), RedactionTarget.LOGS);
    saveMetadata(customer, destDir, jsonData, "xcluster_table_config.json");

    List<XClusterNamespaceConfig> xClusterNamespaceConfigs = XClusterNamespaceConfig.find.all();
    jsonData =
        RedactingService.filterSecretFields(
            Json.toJson(xClusterNamespaceConfigs), RedactionTarget.LOGS);
    saveMetadata(customer, destDir, jsonData, "xcluster_namespace_config.json");
  }

  public void getTaskInfo(UUID parentTaskUUID, String destDir) {
    List<TaskInfo> list = new ArrayList<>();
    // Add parent task first.
    list.add(TaskInfo.getOrBadRequest(parentTaskUUID));
    // Add all subtasks.
    list.addAll(
        TaskInfo.find
            .query()
            .where()
            .eq("parent_uuid", parentTaskUUID)
            .orderBy()
            .asc("position")
            .findList());
    JsonNode jsonData =
        RedactingService.filterSecretFields(Json.toJson(list), RedactionTarget.LOGS);
    writeStringToFile(
        jsonData.toPrettyString(), Paths.get(destDir, "task_info.json").toString(), true);
  }

  /**
   * Returns the software version of a universe
   *
   * @param universe The universe object for which support bundle is created
   * @return The database version string, or null if not available
   */
  private String getYbSoftwareVersion(Universe universe) {
    String ybSoftwareVersion =
        universe.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion;
    return ybSoftwareVersion;
  }

  public void getAlertMetadata(Customer customer, String destDir) {
    // Gather metadata - filter alerts by customer UUID.
    AlertFilter filter = AlertFilter.builder().customerUuid(customer.getUuid()).build();
    List<Alert> alerts = Alert.createQueryByFilter(filter).findList();
    JsonNode jsonData =
        RedactingService.filterSecretFields(Json.toJson(alerts), RedactionTarget.LOGS);

    // Save the above collected metadata.
    saveMetadata(customer, destDir, jsonData, "alert.json");
  }

  public void getRuntimeConfigMetadata(Customer customer, String destDir) {
    Map<UUID, ScopeInfo> scopeInfoByUuid = new HashMap<>();
    Set<UUID> scopeUuids = new HashSet<>();

    scopeUuids.add(ScopedRuntimeConfig.GLOBAL_SCOPE_UUID);
    scopeInfoByUuid.put(ScopedRuntimeConfig.GLOBAL_SCOPE_UUID, new ScopeInfo("GLOBAL", "global"));

    scopeUuids.add(customer.getUuid());
    scopeInfoByUuid.put(customer.getUuid(), new ScopeInfo("CUSTOMER", customer.getName()));

    for (Provider provider : Provider.getAll(customer.getUuid())) {
      scopeUuids.add(provider.getUuid());
      scopeInfoByUuid.put(provider.getUuid(), new ScopeInfo("PROVIDER", provider.getName()));
    }

    for (Universe universe : customer.getUniverses()) {
      scopeUuids.add(universe.getUniverseUUID());
      scopeInfoByUuid.put(
          universe.getUniverseUUID(), new ScopeInfo("UNIVERSE", universe.getName()));
    }

    List<OverriddenRuntimeConfig> entries = new ArrayList<>();
    for (RuntimeConfigEntry entry : RuntimeConfigEntry.getAll(scopeUuids)) {
      ScopeInfo scopeInfo = scopeInfoByUuid.get(entry.getScopeUUID());
      if (scopeInfo == null) {
        log.warn(
            "Skipping runtime config '{}' for unknown scope {}",
            entry.getPath(),
            entry.getScopeUUID());
        continue;
      }
      String value = entry.getValue();
      if (CommonUtils.isSensitiveField(lastRuntimeConfigPathSegment(entry.getPath()))) {
        value = CommonUtils.getEmptiableMaskedValue(entry.getPath(), value);
      }
      entries.add(
          new OverriddenRuntimeConfig(
              entry.getPath(),
              value,
              scopeInfo.getScopeType(),
              entry.getScopeUUID(),
              scopeInfo.getScopeName()));
    }

    JsonNode jsonData =
        RedactingService.filterSecretFields(Json.toJson(entries), RedactionTarget.LOGS);
    saveMetadata(customer, destDir, jsonData, "overridden_runtime_config.json");
  }

  static String lastRuntimeConfigPathSegment(String path) {
    if (path == null) {
      return "";
    }
    int lastDot = path.lastIndexOf('.');
    return lastDot < 0 ? path : path.substring(lastDot + 1);
  }

  public void gatherAndSaveAllMetadata(
      Customer customer, Universe universe, String destDir, Date startDate, Date endDate) {
    ignoreExceptions(() -> getCustomerMetadata(customer, destDir));
    ignoreExceptions(() -> getUniversesMetadata(customer, destDir));
    ignoreExceptions(() -> getProvidersMetadata(customer, destDir));
    ignoreExceptions(() -> getUsersMetadata(customer, destDir));
    ignoreExceptions(() -> getCustomerConfigsMetadata(customer, destDir));
    ignoreExceptions(() -> getTaskMetadata(customer, destDir, startDate, endDate));
    ignoreExceptions(() -> getInstanceTypeMetadata(customer, destDir));
    ignoreExceptions(() -> getHaMetadata(customer, destDir));
    ignoreExceptions(() -> getXclusterMetadata(customer, destDir));
    ignoreExceptions(() -> getAuditLogs(customer, universe, destDir, startDate, endDate));
    ignoreExceptions(() -> getYugawarePropertyMetadata(customer, destDir));
    ignoreExceptions(() -> getAlertMetadata(customer, destDir));
    ignoreExceptions(() -> getRuntimeConfigMetadata(customer, destDir));
  }

  /**
   * Redacts sensitive information from all relevant files in the support bundle. Handles
   * server.conf files and PostgreSQL log files.
   *
   * @param bundlePath The path to the support bundle directory
   * @param universe The universe object for which support bundle is created
   */
  @VisibleForTesting
  void redactSensitiveFilesInBundle(String bundlePath, Universe universe) {
    try {
      Path bundleDir = Paths.get(bundlePath);
      if (!Files.exists(bundleDir)) {
        return;
      }

      try (Stream<Path> paths = Files.walk(bundleDir)) {
        paths
            .filter(Files::isRegularFile)
            .filter(
                path -> {
                  String fileName = path.getFileName().toString();
                  return fileName.equals("server.conf");
                })
            .forEach(path -> redactSensitiveFile(path, universe));
      }
    } catch (Exception e) {
      // The files after the failure point were never redacted: withhold every server.conf.
      log.error("Failed to redact the server.conf files in {}; withholding them.", bundlePath, e);
      withholdAllServerConfs(new File(bundlePath));
    }
  }

  private static void dropArchive(Path archive) {
    try {
      Files.deleteIfExists(archive);
    } catch (Exception e) {
      log.error("Failed to delete {}; withholding it.", archive, e);
      if (!withholdFile(archive)) {
        deleteFromBundle(archive.getParent().toFile());
      }
    }
  }

  /** Withholds every server.conf under dir; deletes a directory where that can't be done. */
  @VisibleForTesting
  static void withholdAllServerConfs(File dir) {
    boolean withheld = true;
    try {
      File[] children = dir.listFiles();
      if (children == null) {
        withheld = false;
      } else {
        for (File child : children) {
          if (child.isDirectory()) {
            withholdAllServerConfs(child);
          } else if (child.getName().equals("server.conf") && !withholdFile(child.toPath())) {
            withheld = false;
          }
        }
      }
    } catch (Exception e) {
      log.error("Failed to withhold the server.conf files in {}", dir, e);
      withheld = false;
    }
    if (!withheld) {
      deleteFromBundle(dir);
    }
  }

  private static void deleteFromBundle(File dir) {
    log.error("Deleting {} from the bundle: it may hold an unredacted server.conf.", dir);
    try {
      FileUtils.deleteDirectory(dir);
    } catch (Exception e) {
      log.error("Failed to delete {}", dir, e);
    }
  }

  /**
   * Redacts sensitive information from a single file (server.conf or PostgreSQL log).
   *
   * @param filePath The path to the file to redact
   * @param universe The universe object for which support bundle is created
   */
  private void redactSensitiveFile(Path filePath, Universe universe) {
    try {
      String fileName = filePath.getFileName().toString();
      String content = new String(Files.readAllBytes(filePath), StandardCharsets.UTF_8);
      String ybSoftwareVersion = getYbSoftwareVersion(universe);
      String redactedContent =
          RedactingService.redactSensitiveInfoInString(
              content, ybSoftwareVersion, gFlagsValidation);
      Files.write(filePath, redactedContent.getBytes(StandardCharsets.UTF_8));
      log.debug(
          "Redacted sensitive information from file: {} (type: {})",
          filePath,
          fileName.startsWith("postgresql") || fileName.startsWith("filtered_postgresql")
              ? "PostgreSQL log"
              : "server.conf");
    } catch (Exception e) {
      log.error("Failed to redact {}; leaving its contents out of the bundle.", filePath, e);
      if (!withholdFile(filePath)) {
        deleteFromBundle(filePath.getParent().toFile());
      }
    }
  }

  /**
   * Replaces a file that could not be redacted, or deletes it if that fails too. Returns false when
   * the file may still hold its original contents.
   */
  private static boolean withholdFile(Path filePath) {
    try {
      Files.write(
          filePath,
          "Contents withheld: redaction failed, see the YBA log.\n"
              .getBytes(StandardCharsets.UTF_8));
      return true;
    } catch (Exception e) {
      try {
        Files.deleteIfExists(filePath);
        return true;
      } catch (Exception e2) {
        log.error("Failed to withhold or delete unredacted file {}", filePath, e2);
        return false;
      }
    }
  }
}
