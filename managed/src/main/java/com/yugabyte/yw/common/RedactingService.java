// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common;

import static play.mvc.Http.Status.INTERNAL_SERVER_ERROR;

import com.fasterxml.jackson.core.JsonProcessingException;
import com.fasterxml.jackson.core.io.JsonStringEncoder;
import com.fasterxml.jackson.databind.DeserializationFeature;
import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.ObjectReader;
import com.fasterxml.jackson.databind.node.ArrayNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.fasterxml.jackson.databind.node.TextNode;
import com.google.common.annotations.VisibleForTesting;
import com.google.common.collect.ImmutableList;
import com.jayway.jsonpath.DocumentContext;
import com.jayway.jsonpath.JsonPath;
import com.jayway.jsonpath.PathNotFoundException;
import com.yugabyte.yw.common.audit.AuditService;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfigCache;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.common.gflags.GFlagsValidation;
import com.yugabyte.yw.common.inject.StaticInjectorHolder;
import com.yugabyte.yw.models.TelemetryProvider;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.telemetry.TelemetryProviderConfig;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Base64;
import java.util.Collection;
import java.util.Collections;
import java.util.Comparator;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.CopyOnWriteArraySet;
import java.util.concurrent.atomic.AtomicLong;
import java.util.function.UnaryOperator;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import java.util.stream.Collectors;
import javax.inject.Singleton;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.lang3.StringUtils;
import play.libs.Json;

@Singleton
@Slf4j
public class RedactingService {

  public static final String SECRET_REPLACEMENT = "REDACTED";
  public static final List<String> SECRET_PATHS_FOR_APIS =
      ImmutableList.of(
          "$..ysqlPassword",
          "$..ycqlPassword",
          "$..ysqlAdminPassword",
          "$..ycqlAdminPassword",
          "$..ysqlCurrAdminPassword",
          "$..ycqlCurrAdminPassword",
          "$..ycqlNewPassword",
          "$..ysqlNewPassword",
          "$..ycqlCurrentPassword",
          "$..ysqlCurrentPassword",
          "$..sshPrivateKeyContent",
          "$..dbuserPassword",
          "$..catalogUpgradePassword");

  private static final String YCQL_LDAP_BIND_PASSWD = "ycql_ldap_bind_passwd";
  private static final String YCQL_LDAP_BIND_PASSWD_PATH = "$.." + YCQL_LDAP_BIND_PASSWD;

  public static final List<String> SECRET_QUERY_PARAMS_FOR_LOGS =
      ImmutableList.of(/* SAS Token */ "sig");

  public static final List<String> SECRET_PATHS_FOR_LOGS =
      ImmutableList.<String>builder()
          .addAll(SECRET_PATHS_FOR_APIS)
          .add(YCQL_LDAP_BIND_PASSWD_PATH)
          .add("$..password")
          .add("$..confirmPassword")
          .add("$..newPassword")
          .add("$..currentPassword")
          .add("$..['config.AWS_ACCESS_KEY_ID']")
          .add("$..['config.AWS_SECRET_ACCESS_KEY']")
          .add("$..config.accessKey")
          .add("$..config.secretKey")
          // Datadog API key
          .add("$..config.apiKey")
          // GCP private key
          .add("$..['config.config_file_contents.private_key_id']")
          .add("$..['config.config_file_contents.private_key']")
          .add("$..config_file_contents.private_key")
          .add("$..config_file_contents.private_key_id")
          .add("$..config.private_key_id")
          .add("$..config.private_key")
          .add("$..credentials.private_key_id")
          .add("$..credentials.private_key")
          .add("$..credentialsString")
          .add("$..GCP_CONFIG.private_key_id")
          .add("$..GCP_CONFIG.private_key")
          .add("$..gceApplicationCredentialsPath")
          .add("$..gceApplicationCredentials")
          // Azure client secret
          .add("$..AZURE_CLIENT_SECRET")
          .add("$..CLIENT_SECRET")
          .add("$..azuClientSecret")
          // OCI private key and fingerprint
          .add("$..ociPrivateKeyContent")
          .add("$..OCI_PRIVATE_KEY_CONTENT")
          .add("$..ociFingerprint")
          .add("$..OCI_FINGERPRINT")
          // Kubernetes secrets
          .add("$..KUBECONFIG_PULL_SECRET_CONTENT")
          .add("$..KUBECONFIG_CONTENT")
          .add("$..kubeConfigContent")
          .add("$..kubernetesPullSecretContent")
          // onprem and certificate private keys
          .add("$..keyContent")
          .add("$..certContent")
          .add("$..key_content")
          .add("$..cert_content")
          .add("$..customServerCertData")
          .add("$..['customServerCertData.serverKeyContent']")
          // S3 storage credentials
          .add("$..AWS_ACCESS_KEY_ID")
          .add("$..AWS_SECRET_ACCESS_KEY")
          .add("$..awsAccessKeyID")
          .add("$..awsAccessKeySecret")
          // GCS storage credentials
          .add("$..GCS_CREDENTIALS_JSON")
          // Azure storage credentials
          .add("$..AZURE_STORAGE_SAS_TOKEN")
          // OCI S3-compatible storage credentials
          .add("$..OCI_S3_ACCESS_KEY_ID")
          .add("$..OCI_S3_SECRET_ACCESS_KEY")
          // v2 storage config credentials (S3, GCS, Azure, OCI)
          .add("$..access_key_id")
          .add("$..secret_access_key")
          .add("$..credentials_json")
          .add("$..sas_token")
          // SmartKey API key
          .add("$..api_key")
          // SMTP password
          .add("$..smtpPassword")
          // Hashicorp token
          .add("$..HC_VAULT_TOKEN")
          .add("$..vaultToken")
          // Hashicorp RoleID
          .add("$..HC_VAULT_ROLE_ID")
          .add("$..vaultRoleID")
          // Hashicorp SecretID
          .add("$..HC_VAULT_SECRET_ID")
          .add("$..vaultSecretID")
          .add("$..token")
          // Custom hooks
          .add("$..hook.hookText")
          .add("$..hook.runtimeArgs")
          // LDAP - DB Universe Sync
          .add("$..ldapBindPassword")
          // HA Config
          .add("$..cluster_key")
          // CipherTrust creds
          .add("$..REFRESH_TOKEN")
          .add("$..PASSWORD")
          // Dynatrace API token
          .add("$..apiToken")
          // Alert channel token auth and Slack/webhook URLs
          .add("$..tokenValue")
          .add("$..webhookUrl")
          // OTLP headers: names are user-chosen, so every value
          .add("$..config.headers.*")
          // YugabyteDB Aeon service key of an Aeon integration
          .add("$..service_key")
          .build();

  // List of json paths to any secret fields we want to redact.
  // More on json path format can be found here: https://goessner.net/articles/JsonPath/
  public static final List<JsonPath> SECRET_JSON_PATHS_APIS =
      SECRET_PATHS_FOR_APIS.stream().map(JsonPath::compile).collect(Collectors.toList());

  private static final JsonPath YCQL_LDAP_BIND_PASSWD_JSON_PATH =
      JsonPath.compile(YCQL_LDAP_BIND_PASSWD_PATH);

  public static Set<JsonPath> SECRET_JSON_PATHS_LOGS =
      new CopyOnWriteArraySet<>(
          SECRET_PATHS_FOR_LOGS.stream().map(JsonPath::compile).collect(Collectors.toList()));

  /**
   * Adds the sensitive gflag paths ({@code $..name}) of a release to {@link
   * #SECRET_JSON_PATHS_LOGS}, each also with dashes for underscores. A JSON path matches a name
   * only as spelled, and log redaction without a DB version knows these gflags only by these paths.
   */
  public static void addSensitiveGFlagPathsForLogs(Collection<String> paths) {
    for (String path : paths) {
      SECRET_JSON_PATHS_LOGS.add(JsonPath.compile(path));
      String dashed = path.replace('_', '-');
      if (!dashed.equals(path)) {
        SECRET_JSON_PATHS_LOGS.add(JsonPath.compile(dashed));
      }
    }
  }

  private static final String REDACTED_PAYLOAD_KEY = "_redactedPayload";

  // Kubernetes overrides YAML text: the v1 userIntent and KubernetesOverridesUpgradeParams, node
  // details (the node's live helm values or its stored overrides), and the v2 ClusterProviderSpec.
  private static final Set<String> K8S_OVERRIDES_FIELDS =
      Set.of("universeOverrides", "helm_overrides", "kubernetesOverrides");
  // The same, per AZ. userIntentOverrides.azOverrides shares the name but holds objects.
  private static final Set<String> K8S_AZ_OVERRIDES_FIELDS =
      Set.of("azOverrides", "az_helm_overrides");

  /** Value fields of a gflag change in audit details: {"name": ..., "old": ..., "new": ...}. */
  private static final List<String> GFLAG_CHANGE_FIELDS = List.of("old", "new", "default");

  /** Returns a placeholder ObjectNode when redaction fails. */
  private static ObjectNode redactionParseErrorFallback(String redactedPayload) {
    ObjectNode fallback = Json.mapper().createObjectNode();
    fallback.put("_redactionParseError", true);
    fallback.put(REDACTED_PAYLOAD_KEY, redactedPayload);
    return fallback;
  }

  // Used to redact root CA keys in the helm values
  // Regex pattern to match "<Any_String>key: <Base64_encoded_string>"
  private static final String KEY_REGEX = "(.*key):\\s+(\\S+)";
  private static final Pattern KEY_SEARCH_PATTERN = Pattern.compile(KEY_REGEX);

  public static JsonNode filterSecretFields(JsonNode input, RedactionTarget target) {
    return filterSecretFields(input, target, null, null);
  }

  public static JsonNode filterSecretFields(
      JsonNode input,
      RedactionTarget target,
      String ybSoftwareVersion,
      GFlagsValidation gFlagsValidation) {
    return filterSecretFields(
        input,
        target,
        ybSoftwareVersion,
        gFlagsValidation,
        target == RedactionTarget.APIS && isGFlagsSensitiveDataApiRedactionEnabled());
  }

  /**
   * Redacts JSON that YBA persists and reads back to act on: universe details and task params.
   * Stored gflags are what gets written to server.conf, and what a task retry re-applies, so only
   * {@link #SECRET_PATHS_FOR_APIS} apply here and the gflags-sensitive-data API redaction never
   * does, whatever its runtime config says.
   */
  public static JsonNode filterSecretFieldsForStorage(JsonNode input) {
    return filterSecretFields(
        input,
        RedactionTarget.APIS,
        /* ybSoftwareVersion */ null,
        /* gFlagsValidation */ null,
        /* enableGFlagsSensitiveDataApiRedaction */ false);
  }

  public static boolean isGFlagsSensitiveDataApiRedactionEnabled() {
    return StaticInjectorHolder.injector()
        .instanceOf(RuntimeConfigCache.class)
        .getBoolean(GlobalConfKeys.enableGFlagsSensitiveDataApiRedaction.getKey());
  }

  public static JsonNode filterSecretFields(
      JsonNode input,
      RedactionTarget target,
      String ybSoftwareVersion,
      GFlagsValidation gFlagsValidation,
      boolean enableGFlagsSensitiveDataApiRedaction) {
    if (input == null) {
      return null;
    }

    DocumentContext context = JsonPath.parse(input.deepCopy(), AuditService.JSONPATH_CONFIG);

    switch (target) {
      case APIS:
        SECRET_JSON_PATHS_APIS.forEach(path -> redactJsonPath(context, path));
        if (enableGFlagsSensitiveDataApiRedaction) {
          redactJsonPath(context, YCQL_LDAP_BIND_PASSWD_JSON_PATH);
        }
        break;
      case LOGS:
        SECRET_JSON_PATHS_LOGS.forEach(
            path -> {
              try {
                // ysql_hba_conf_csv is redacted field-by-field (ldapbindpasswd only), not
                // wholesale.
                if (GFlagsUtil.canonicalGFlagName(path.getPath()).contains("ysql_hba_conf_csv")) {
                  return;
                }
                context.set(path, SECRET_REPLACEMENT);
              } catch (PathNotFoundException e) {
                log.trace("skip redacting secret path {} - not present", path.getPath());
              }
            });
        break;
      default:
        throw new IllegalArgumentException("Target " + target.name() + " is not supported");
    }

    JsonNode afterJsonPath = context.json();

    if (target == RedactionTarget.LOGS) {
      return redactSensitiveGFlagFieldsInPlace(afterJsonPath, ybSoftwareVersion, gFlagsValidation);
    }

    if (target == RedactionTarget.APIS) {
      if (enableGFlagsSensitiveDataApiRedaction) {
        try {
          afterJsonPath =
              redactAuditAdditionalDetailsOrThrow(afterJsonPath, null, gFlagsValidation);
          afterJsonPath = redactLdapBindPasswdInYsqlHbaConf(afterJsonPath);
        } catch (Exception e) {
          log.error("Gflags sensitive data API redaction failed; redacting the whole values.", e);
          try {
            redactSensitiveGFlagValuesWhole(
                afterJsonPath, wholeValueFallbackGFlags(null, gFlagsValidation));
          } catch (RuntimeException e2) {
            log.error("Redacting the whole values failed too; failing the request.", e2);
            throw new PlatformServiceException(
                INTERNAL_SERVER_ERROR, "Could not redact sensitive data in the response.");
          }
        }
        // Outside the try, which skips the rest of the redaction on any exception.
        redactKubernetesOverrides(afterJsonPath);
      }
    }

    return afterJsonPath;
  }

  private static void redactJsonPath(DocumentContext context, JsonPath path) {
    try {
      context.set(path, SECRET_REPLACEMENT);
    } catch (PathNotFoundException e) {
      log.trace("skip redacting secret path {} - not present", path.getPath());
    }
  }

  public static JsonNode redactSensitiveGFlagFields(JsonNode input) {
    return redactSensitiveGFlagFields(input, null, null);
  }

  /**
   * Redacts sensitive gflags in a JSON tree: values of fields named after them, ysql_hba_conf_csv
   * values, and text values that mention them. Returns a redacted copy.
   */
  public static JsonNode redactSensitiveGFlagFields(
      JsonNode input, String ybSoftwareVersion, GFlagsValidation gFlagsValidation) {
    if (input == null || input.isMissingNode() || input.isNull()) {
      return input;
    }
    return redactSensitiveGFlagFieldsInPlace(input.deepCopy(), ybSoftwareVersion, gFlagsValidation);
  }

  private static JsonNode redactSensitiveGFlagFieldsInPlace(
      JsonNode input, String ybSoftwareVersion, GFlagsValidation gFlagsValidation) {
    if (input == null || input.isMissingNode() || input.isNull()) {
      return input;
    }
    try {
      redactAuditAdditionalDetailsOrThrow(input, null, gFlagsValidation);
      return redactTree(input, sensitiveNames(ybSoftwareVersion, gFlagsValidation));
    } catch (Exception e) {
      log.warn("Failed to apply sensitive gflag redaction; returning a string-redacted copy: ", e);
      try {
        // The audit job saves this, so keep what the string scan can redact. Gflag change values
        // are out of its reach; the additionalDetails rule replaces a copy that names LDAP gflags.
        return redactAuditAdditionalDetails(
            redactionParseErrorFallback(
                redactSensitiveInfoInString(input.toString(), ybSoftwareVersion, gFlagsValidation)),
            null,
            gFlagsValidation);
      } catch (Exception e2) {
        log.warn("String redaction after sensitive gflag redaction failure also failed: ", e2);
        return redactionParseErrorFallback(SECRET_REPLACEMENT);
      }
    }
  }

  private static JsonNode redactTree(JsonNode node, Set<String> names) {
    if (node.isTextual()) {
      return TextNode.valueOf(redactTextValue(node.asText(), names));
    }
    if (node.isObject()) {
      ObjectNode object = (ObjectNode) node;
      boolean hbaChange =
          GFlagsUtil.YSQL_HBA_CONF_CSV.equals(
              GFlagsUtil.canonicalGFlagName(object.path("name").asText()));
      List<String> fieldNames = new ArrayList<>();
      object.fieldNames().forEachRemaining(fieldNames::add);
      for (String name : fieldNames) {
        JsonNode value = object.get(name);
        String canonicalName = GFlagsUtil.canonicalGFlagName(name);
        if (names.contains(canonicalName)) {
          if (!value.isNull()) {
            object.put(name, SECRET_REPLACEMENT);
          }
        } else if (value.isTextual()) {
          String text = value.asText();
          String redacted =
              GFlagsUtil.YSQL_HBA_CONF_CSV.equals(canonicalName)
                      || (hbaChange && GFLAG_CHANGE_FIELDS.contains(name))
                  ? HbaConfRedactor.redact(text)
                  : redactTextValue(text, names);
          if (!redacted.equals(text)) {
            object.put(name, redacted);
          }
        } else if (value.isContainerNode()) {
          redactTree(value, names);
        }
      }
    } else if (node.isArray()) {
      ArrayNode array = (ArrayNode) node;
      for (int i = 0; i < array.size(); i++) {
        JsonNode element = array.get(i);
        if (element.isTextual()) {
          String text = element.asText();
          String redacted = redactTextValue(text, names);
          if (!redacted.equals(text)) {
            array.set(i, TextNode.valueOf(redacted));
          }
        } else if (element.isContainerNode()) {
          redactTree(element, names);
        }
      }
    }
    return node;
  }

  /** A text value holding serialized JSON is redacted as a tree; any other as free text. */
  private static String redactTextValue(String text, Set<String> names) {
    // JSON in the text matches field names by canonical name, so a mixed spelling must get there.
    if (!mentionsSecret(GFlagsUtil.canonicalGFlagName(text), names)) {
      return text;
    }
    String trimmed = text.trim();
    if (trimmed.startsWith("{") || trimmed.startsWith("[")) {
      try {
        // Trailing text would otherwise be dropped silently.
        ObjectReader reader =
            Json.mapper().reader().with(DeserializationFeature.FAIL_ON_TRAILING_TOKENS);
        JsonNode parsed = reader.readTree(text);
        if (parsed != null && parsed.isContainerNode()) {
          return redactTree(parsed, names).toString();
        }
      } catch (JsonProcessingException e) {
        log.trace("Text value is not JSON; redacting it as text");
      } catch (RuntimeException e) {
        log.warn("Failed to redact the JSON in a text value; redacting it as text: ", e);
      }
    }
    return redactSensitiveInfoInString(text, names);
  }

  /** Whether text names a secret: one of names, or an ldapbindpasswd of ysql_hba_conf_csv. */
  static boolean mentionsSecret(String text, Collection<String> names) {
    return HbaConfRedactor.mentionsLdapBindPasswd(text) || names.stream().anyMatch(text::contains);
  }

  /** Redacts all sensitive field values (LDAP passwords, sensitive gflags) found in a string. */
  public static String redactSensitiveInfoInString(String input) {
    return redactSensitiveInfoInString(input, null, null);
  }

  public static String redactSensitiveInfoInString(
      String input, String ybSoftwareVersion, GFlagsValidation gFlagsValidation) {
    if (input == null) {
      return null;
    }
    return redactSensitiveInfoInString(input, sensitiveNames(ybSoftwareVersion, gFlagsValidation));
  }

  private static String redactSensitiveInfoInString(String input, Set<String> names) {
    String output = input;
    for (String pattern : spellingsIn(input, names)) {
      output = redactPatternOccurrences(pattern, output);
      output = redactYamlKeyValue(output, pattern, SECRET_REPLACEMENT);
    }
    return output;
  }

  /**
   * The names text holds, each under every spelling of it there. The text scans match a name only
   * as spelled, and gflags reads any dash in a flag name as an underscore.
   */
  private static Set<String> spellingsIn(String text, Set<String> names) {
    String canonicalText = GFlagsUtil.canonicalGFlagName(text);
    Set<String> spellings = new HashSet<>();
    for (String name : names) {
      String canonicalName = GFlagsUtil.canonicalGFlagName(name);
      if (canonicalName.indexOf('_') < 0) {
        spellings.add(name);
        continue;
      }
      for (int i = canonicalText.indexOf(canonicalName);
          i >= 0;
          i = canonicalText.indexOf(canonicalName, i + 1)) {
        spellings.add(text.substring(i, i + canonicalName.length()));
      }
    }
    return spellings;
  }

  /**
   * Names whose values are secrets, apart from ysql_hba_conf_csv, which keeps all but them. A field
   * or map key, also in JSON held in a text value, is matched by its {@link
   * GFlagsUtil#canonicalGFlagName}, and a text scan by {@link #spellingsIn}, so both cover a name
   * spelled with any mix of dashes and underscores.
   */
  static Set<String> sensitiveNames(String ybSoftwareVersion, GFlagsValidation gFlagsValidation) {
    Set<String> names = new HashSet<>();
    names.add("ldapbindpasswd");
    names.add("ldapBindPassword");
    names.add("ycql_ldap_bind_passwd");
    names.add("ldapServiceAccountPassword");
    if (gFlagsValidation != null && ybSoftwareVersion != null) {
      try {
        for (String gflag : getSensitiveGflagsForRedaction(ybSoftwareVersion, gFlagsValidation)) {
          if (!gflag.equals(GFlagsUtil.YSQL_HBA_CONF_CSV)) {
            names.add(gflag);
          }
        }
      } catch (Exception e) {
        log.warn("Exception in sensitive gflags processing: ", e);
      }
    }
    return names;
  }

  /** Redacts a gflag map before it is logged or shown. */
  public static Map<String, String> redactGFlags(
      Map<String, String> gflags, String ybSoftwareVersion, GFlagsValidation gFlagsValidation) {
    Set<String> names = sensitiveNames(ybSoftwareVersion, gFlagsValidation);
    Map<String, String> redacted = new LinkedHashMap<>();
    gflags.forEach((name, value) -> redacted.put(name, redactGFlag(name, value, names)));
    return redacted;
  }

  /** Redacts the {@code --name=value} gflag arguments of a command before it is logged. */
  public static List<String> redactGFlagCommand(
      List<String> command, String ybSoftwareVersion, GFlagsValidation gFlagsValidation) {
    Set<String> names = sensitiveNames(ybSoftwareVersion, gFlagsValidation);
    List<String> redacted = new ArrayList<>(command.size());
    for (String arg : command) {
      int eq = arg.indexOf('=');
      if (arg.startsWith("--") && eq > 2) {
        redacted.add(
            arg.substring(0, eq + 1)
                + redactGFlag(arg.substring(2, eq), arg.substring(eq + 1), names));
      } else {
        redacted.add(redactSensitiveInfoInString(arg, names));
      }
    }
    return redacted;
  }

  private static String redactGFlag(String name, String value, Set<String> names) {
    if (value == null) {
      return null;
    }
    String canonicalName = GFlagsUtil.canonicalGFlagName(name);
    if (GFlagsUtil.YSQL_HBA_CONF_CSV.equals(canonicalName)) {
      return HbaConfRedactor.redact(value);
    }
    if (names.contains(canonicalName)) {
      return SECRET_REPLACEMENT;
    }
    return redactSensitiveInfoInString(value, names);
  }

  /**
   * Routes a single field name through all applicable string-scan redaction helpers. ldapbindpasswd
   * is redacted to the end of the line, since its value may be quoted or escaped any number of
   * ways. All other patterns go through the JSON, assignment, CLI-flag, Python-dict and
   * flag-rejection redactors.
   */
  private static String redactPatternOccurrences(String pattern, String output) {
    if ("ldapbindpasswd".equals(pattern)) {
      return HbaConfRedactor.redactFreeText(output);
    }
    if (!output.contains(pattern)) {
      return output;
    }
    output = redactStandardJsonQuotedStringValue(output, pattern, SECRET_REPLACEMENT);
    output = redactJsonBareValue(output, pattern, SECRET_REPLACEMENT);
    output = redactBackslashEscapedJsonQuotedKeyValue(output, pattern, SECRET_REPLACEMENT);
    output = redactKeyEqualsValue(output, pattern, SECRET_REPLACEMENT);
    output = redactCliFlagValue(output, pattern, SECRET_REPLACEMENT);
    output = redactPythonDictValue(output, pattern, SECRET_REPLACEMENT);
    output = redactFlagRejectionValue(output, pattern, SECRET_REPLACEMENT);
    return output;
  }

  /**
   * Redacts the quoted value in a flag rejection that names field, such as gflags' {@code ERROR:
   * failed validation of new value '<value>' for flag '<field>'} or {@code illegal value '<value>'
   * specified for <type> flag '<field>'}. A yb-server binary prints these when it rejects its
   * command line (yb-server --version in ValidateGFlags), and only the DB's own validator line
   * masks a sensitive value there. The value may contain quotes, so the redaction runs from the
   * first "value '" on the line to the last rejection naming field, and can cover text in between.
   */
  private static String redactFlagRejectionValue(String input, String field, String replacement) {
    if (!input.contains("flag '" + field + "'")) {
      return input;
    }
    Pattern rejection =
        Pattern.compile(
            "(value ')[^\\n]*(' (?:specified )?for (?:\\S+ )?flag '" + Pattern.quote(field) + "')");
    return rejection.matcher(input).replaceAll("$1" + Matcher.quoteReplacement(replacement) + "$2");
  }

  /** Linear scan for "field": "value" redaction; avoids stack-heavy regex on huge strings. */
  private static String redactStandardJsonQuotedStringValue(
      String input, String field, String replacement) {
    String keyQuoted = "\"" + field + "\"";
    int from = 0;
    StringBuilder out = new StringBuilder(input.length());
    while (from < input.length()) {
      int keyIdx = input.indexOf(keyQuoted, from);
      if (keyIdx < 0) {
        out.append(input, from, input.length());
        break;
      }
      // Substrings like \"ycql_ldap_bind_passwd\" inside a larger JSON string are not object keys;
      // treating them as keys drops the real closing quote and breaks Json.parse.
      if (!isStructuralJsonObjectKeyQuote(input, keyIdx)) {
        out.append(input, from, keyIdx + 1);
        from = keyIdx + 1;
        continue;
      }
      out.append(input, from, keyIdx);
      int p = keyIdx + keyQuoted.length();
      while (p < input.length() && Character.isWhitespace(input.charAt(p))) {
        p++;
      }
      if (p >= input.length() || input.charAt(p) != ':') {
        out.append(input.charAt(keyIdx));
        from = keyIdx + 1;
        continue;
      }
      p++;
      while (p < input.length() && Character.isWhitespace(input.charAt(p))) {
        p++;
      }
      if (p >= input.length() || input.charAt(p) != '"') {
        int next = keyIdx + keyQuoted.length();
        out.append(input, keyIdx, next);
        from = next;
        continue;
      }
      int valueContentStart = p + 1;
      int closingQuote = indexOfUnescapedDoubleQuote(input, valueContentStart);
      if (closingQuote < 0) {
        out.append(input, keyIdx, input.length());
        break;
      }
      out.append(input, keyIdx, p + 1);
      out.append(replacement);
      out.append('"');
      from = closingQuote + 1;
    }
    return out.toString();
  }

  /**
   * True if this double-quote starts an object key in raw JSON, not an escaped quote inside a
   * string value.
   */
  private static boolean isStructuralJsonObjectKeyQuote(String s, int quoteIdx) {
    if (quoteIdx < 0 || quoteIdx >= s.length() || s.charAt(quoteIdx) != '"') {
      return false;
    }
    if (isBackslashEscapedDoubleQuote(s, quoteIdx)) {
      return false;
    }
    int i = quoteIdx - 1;
    while (i >= 0 && Character.isWhitespace(s.charAt(i))) {
      i--;
    }
    if (i < 0) {
      return true;
    }
    char c = s.charAt(i);
    return c == '{' || c == ',' || c == '[';
  }

  /** Odd number of backslashes before " means the quote is escaped inside a JSON string. */
  private static boolean isBackslashEscapedDoubleQuote(String s, int quoteIdx) {
    int backslashes = 0;
    for (int i = quoteIdx - 1; i >= 0 && s.charAt(i) == '\\'; i--) {
      backslashes++;
    }
    return (backslashes & 1) == 1;
  }

  /** Redacts backslash-escaped JSON key/value pairs in host strings and logs; linear scan. */
  private static String redactBackslashEscapedJsonQuotedKeyValue(
      String input, String field, String replacement) {
    String escapedKey = "\\\"" + field + "\\\"";
    int from = 0;
    StringBuilder out = new StringBuilder(input.length());
    while (from < input.length()) {
      int keyIdx = input.indexOf(escapedKey, from);
      if (keyIdx < 0) {
        out.append(input, from, input.length());
        break;
      }
      out.append(input, from, keyIdx);
      int p = keyIdx + escapedKey.length();
      while (p < input.length() && Character.isWhitespace(input.charAt(p))) {
        p++;
      }
      if (p >= input.length() || input.charAt(p) != ':') {
        out.append(input.charAt(keyIdx));
        from = keyIdx + 1;
        continue;
      }
      p++;
      while (p < input.length() && Character.isWhitespace(input.charAt(p))) {
        p++;
      }
      if (p + 1 >= input.length() || input.charAt(p) != '\\' || input.charAt(p + 1) != '"') {
        out.append(input.charAt(keyIdx));
        from = keyIdx + 1;
        continue;
      }
      int valueContentStart = p + 2;
      int closingBackslash =
          indexOfClosingBackslashQuoteInEscapedJsonString(input, valueContentStart);
      if (closingBackslash < 0) {
        out.append(input, keyIdx, input.length());
        break;
      }
      out.append(input, keyIdx, valueContentStart);
      out.append(replacement);
      from = closingBackslash + 2;
    }
    return out.toString();
  }

  /** Closing backslash-quote index for an escaped JSON string value starting at start. */
  private static int indexOfClosingBackslashQuoteInEscapedJsonString(String s, int start) {
    int i = start;
    int n = s.length();
    while (i < n) {
      if (s.charAt(i) == '\\' && i + 1 < n && s.charAt(i + 1) == '"') {
        int after = i + 2;
        while (after < n && Character.isWhitespace(s.charAt(after))) {
          after++;
        }
        if (after >= n) {
          return i;
        }
        char c = s.charAt(after);
        if (c == '}' || c == ',' || c == ']' || c == '"') {
          return i;
        }
        i += 2;
        continue;
      }
      i++;
    }
    return -1;
  }

  private static int indexOfUnescapedDoubleQuote(String s, int start) {
    int i = start;
    while (i < s.length()) {
      char c = s.charAt(i);
      if (c == '"') {
        return i;
      }
      if (c == '\\' && i + 1 < s.length()) {
        i += 2;
        continue;
      }
      i++;
    }
    return -1;
  }

  private static boolean isFlagNameStart(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
  }

  private static boolean isFlagNameChar(char c) {
    return isFlagNameStart(c) || (c >= '0' && c <= '9');
  }

  /** Redacts "field": bareValue where the value is not a JSON string (e.g. a bare number). */
  private static String redactJsonBareValue(String input, String field, String replacement) {
    String keyQuoted = "\"" + field + "\"";
    if (!input.contains(keyQuoted)) {
      return input;
    }
    int n = input.length();
    int from = 0;
    StringBuilder out = new StringBuilder(n);
    while (true) {
      int keyIdx = input.indexOf(keyQuoted, from);
      if (keyIdx < 0) {
        out.append(input, from, n);
        break;
      }
      if (!isStructuralJsonObjectKeyQuote(input, keyIdx)) {
        out.append(input, from, keyIdx + 1);
        from = keyIdx + 1;
        continue;
      }
      int p = keyIdx + keyQuoted.length();
      while (p < n && Character.isWhitespace(input.charAt(p))) {
        p++;
      }
      if (p >= n || input.charAt(p) != ':') {
        out.append(input, from, keyIdx + keyQuoted.length());
        from = keyIdx + keyQuoted.length();
        continue;
      }
      p++;
      while (p < n && Character.isWhitespace(input.charAt(p))) {
        p++;
      }
      if (p >= n || input.charAt(p) == '"') {
        // Quoted value - handled by redactStandardJsonQuotedStringValue; skip here.
        out.append(input, from, keyIdx + keyQuoted.length());
        from = keyIdx + keyQuoted.length();
        continue;
      }
      char vc = input.charAt(p);
      if (vc == ',' || vc == '}' || vc == ']') {
        // Empty / structural delimiter - nothing to redact.
        out.append(input, from, keyIdx + keyQuoted.length());
        from = keyIdx + keyQuoted.length();
        continue;
      }
      // Non-quoted value: consume until a JSON structural delimiter or whitespace.
      int vend = p;
      while (vend < n
          && input.charAt(vend) != ','
          && input.charAt(vend) != '}'
          && input.charAt(vend) != ']'
          && !Character.isWhitespace(input.charAt(vend))) {
        vend++;
      }
      out.append(input, from, p);
      out.append(replacement);
      from = vend;
    }
    return out.toString();
  }

  /**
   * Redacts field=value wherever it appears. Handles unquoted values, CSV-quoted ("value"), and
   * escaped-quoted (\"value\") forms. Unquoted values end at a newline, backslash, lone quote, or
   * comma followed by the next key name.
   */
  private static String redactKeyEqualsValue(String input, String field, String replacement) {
    String needle = field + "=";
    int pos = input.indexOf(needle);
    if (pos < 0) {
      return input;
    }
    StringBuilder out = new StringBuilder(input.length());
    int from = 0;
    while (pos >= 0) {
      out.append(input, from, pos + needle.length());
      int vs = pos + needle.length();
      if (vs >= input.length()) {
        from = vs;
        break;
      }
      char c = input.charAt(vs);
      int ve;
      if (c == '"') {
        // CSV-quoted value: "value" (handles "" as escaped ")
        ve = scanPastCsvQuotedValue(input, vs + 1);
        out.append('"').append(replacement).append('"');
      } else if (c == '\\' && vs + 1 < input.length() && input.charAt(vs + 1) == '"') {
        // Escaped-quoted value: \"value\" (handles \"\" as escaped ")
        ve = scanPastEscapedCsvQuotedValue(input, vs + 2);
        out.append("\\\"").append(replacement).append("\\\"");
      } else {
        // Unquoted value
        ve = findUnquotedValueEnd(input, vs);
        out.append(replacement);
      }
      from = ve;
      pos = input.indexOf(needle, from);
    }
    out.append(input, from, input.length());
    return out.toString();
  }

  /** Returns the index after the closing " of a CSV-quoted value; treats "" as a literal ". */
  private static int scanPastCsvQuotedValue(String s, int start) {
    for (int i = start, n = s.length(); i < n; ) {
      if (s.charAt(i) == '"') {
        if (i + 1 < n && s.charAt(i + 1) == '"') {
          i += 2; // "" is a literal "
        } else {
          return i + 1;
        }
      } else {
        i++;
      }
    }
    return s.length();
  }

  /**
   * Returns the index after the closing \" of an escaped-CSV-quoted value; treats \"\" as a literal
   * ".
   */
  private static int scanPastEscapedCsvQuotedValue(String s, int start) {
    for (int i = start, n = s.length(); i < n; ) {
      if (s.charAt(i) == '\\' && i + 1 < n && s.charAt(i + 1) == '"') {
        if (i + 2 < n && s.charAt(i + 2) == '\\' && i + 3 < n && s.charAt(i + 3) == '"') {
          i += 4; // \"\" is a literal "
        } else {
          return i + 2;
        }
      } else {
        i++;
      }
    }
    return s.length();
  }

  /**
   * Returns the end of an unquoted value after key=. Stops at a newline or lone " followed by a
   * JSON structural delimiter. A doubled "" is treated as an embedded literal quote and skipped. A
   * backslash is treated as a literal character (not a stop) so passwords like pass\word are fully
   * consumed; the " check handles JSON-embedded context without needing the backslash stop. A comma
   * followed by an identifier of 3+ chars and "=" signals the next key (conf file or Combined
   * gflags format). A comma followed by "--" signals the next CLI flag (command arrays). The 3+
   * char minimum for identifiers prevents DN components (OU=, DC=, CN=) from being mistaken for key
   * boundaries when redacting fields like ycql_ldap_bind_dn.
   */
  private static int findUnquotedValueEnd(String s, int start) {
    int n = s.length();
    for (int i = start; i < n; i++) {
      char c = s.charAt(i);
      if (c == '\n' || c == '\r') {
        return i;
      }
      if (c == '"') {
        if (i + 1 < n && s.charAt(i + 1) == '"') {
          i++; // "" is an embedded quote - skip both and continue
          continue;
        }
        // Only treat " as a JSON string boundary when followed by a JSON structural delimiter.
        // A " inside a conf-file or log-line password (e.g. h*Y"abc"P) is a literal character.
        char next = i + 1 < n ? s.charAt(i + 1) : 0;
        if (next == '}' || next == ',' || next == ']' || next == ':' || next == 0) {
          return i;
        }
        if (Character.isWhitespace(next)) {
          int j = i + 2;
          while (j < n && Character.isWhitespace(s.charAt(j))) j++;
          char lookahead = j < n ? s.charAt(j) : 0;
          if (lookahead == '}'
              || lookahead == ','
              || lookahead == ']'
              || lookahead == ':'
              || lookahead == 0) {
            return i;
          }
        }
        continue; // literal " in the value
      }
      if (c == ',') {
        int j = i + 1;
        while (j < n && Character.isWhitespace(s.charAt(j))) {
          j++;
        }
        // Stop at ", identifier=" where the identifier is 3+ chars (conf file / Combined gflags).
        // The 3+ minimum avoids stopping at 2-char DN components like OU=, DC=, CN=.
        if (j < n && isFlagNameStart(s.charAt(j))) {
          int k = j + 1;
          while (k < n && isFlagNameChar(s.charAt(k))) {
            k++;
          }
          if (k - j >= 3 && k < n && s.charAt(k) == '=') {
            return i;
          }
        }
        // Stop at ", --" - CLI flag array boundary (e.g. --version command logging).
        if (j + 1 < n && s.charAt(j) == '-' && s.charAt(j + 1) == '-') {
          return i;
        }
      }
    }
    return n;
  }

  /**
   * Redacts --field value in all CLI quoting styles: plain, single-quoted, and
   * escaped-double-quoted.
   */
  private static String redactCliFlagValue(String input, String field, String replacement) {
    if (!input.contains("--" + field)) {
      return input;
    }
    input = redactCliFlagPlain(input, field, replacement);
    input = redactCliFlagSingleQuoted(input, field, replacement);
    input = redactCliFlagEscDblQuoted(input, field, replacement);
    return input;
  }

  /**
   * Redacts plain (unquoted) CLI flags: --field, value or --field value. Stops at the next " --" or
   * ", --". Skips occurrences inside quoted contexts.
   */
  private static String redactCliFlagPlain(String input, String field, String replacement) {
    String token = "--" + field;
    int n = input.length();
    int from = 0;
    StringBuilder out = new StringBuilder(n);
    while (true) {
      int idx = input.indexOf(token, from);
      if (idx < 0) {
        out.append(input, from, n);
        break;
      }
      // Skip occurrences inside quoted contexts (handled by single/esc-dbl variants).
      char before = idx > 0 ? input.charAt(idx - 1) : 0;
      if (before == '\'' || (before == '"' && idx >= 2 && input.charAt(idx - 2) == '\\')) {
        out.append(input, from, idx + 1);
        from = idx + 1;
        continue;
      }
      int p = idx + token.length();
      // Consume optional comma then spaces (separator between flag name and value).
      boolean hasSep = false;
      if (p < n && input.charAt(p) == ',') {
        p++;
        hasSep = true;
      }
      while (p < n && input.charAt(p) == ' ') {
        p++;
        hasSep = true;
      }
      if (!hasSep || p >= n) {
        // No value separator - not a flag=value occurrence; copy flag token and move on.
        out.append(input, from, idx + token.length());
        from = idx + token.length();
        continue;
      }
      int valueEnd = findCliFlagValueEnd(input, p);
      out.append(input, from, idx + token.length());
      out.append(", ").append(replacement);
      from = valueEnd;
    }
    return out.toString();
  }

  /** Returns the start of the next CLI flag separator (" --" or ", --"), or end of string. */
  private static int findCliFlagValueEnd(String s, int start) {
    int n = s.length();
    for (int i = start; i < n; i++) {
      char c = s.charAt(i);
      // " --" or "\n--"
      if ((c == ' ' || c == '\n')
          && i + 2 < n
          && s.charAt(i + 1) == '-'
          && s.charAt(i + 2) == '-') {
        return i;
      }
      // ", --"
      if (c == ',') {
        int j = i + 1;
        while (j < n && s.charAt(j) == ' ') {
          j++;
        }
        if (j + 1 < n && s.charAt(j) == '-' && s.charAt(j + 1) == '-') {
          return i;
        }
      }
    }
    return n;
  }

  /** Redacts single-quoted CLI flags: '--field', 'value'. */
  private static String redactCliFlagSingleQuoted(String input, String field, String replacement) {
    String prefix = "'" + "--" + field + "',";
    if (!input.contains(prefix)) {
      return input;
    }
    int n = input.length();
    int from = 0;
    StringBuilder out = new StringBuilder(n);
    while (true) {
      int idx = input.indexOf(prefix, from);
      if (idx < 0) {
        out.append(input, from, n);
        break;
      }
      out.append(input, from, idx + prefix.length());
      int p = idx + prefix.length();
      while (p < n && input.charAt(p) == ' ') {
        p++;
      }
      if (p < n && input.charAt(p) == '\'') {
        // Skip opening ', find and skip closing '
        int valueEnd = input.indexOf('\'', p + 1);
        if (valueEnd < 0) {
          valueEnd = n - 1;
        }
        out.append(' ').append(replacement);
        from = valueEnd + 1;
      } else {
        // No surrounding quotes - consume until comma or end
        int valueEnd = p;
        while (valueEnd < n && input.charAt(valueEnd) != ',' && input.charAt(valueEnd) != '\'') {
          valueEnd++;
        }
        out.append(' ').append(replacement);
        from = valueEnd;
      }
    }
    return out.toString();
  }

  /** Redacts escaped-double-quoted CLI flags: \"--field\", \"value\". */
  private static String redactCliFlagEscDblQuoted(String input, String field, String replacement) {
    String prefix = "\\\"" + "--" + field + "\\\",";
    if (!input.contains(prefix)) {
      return input;
    }
    int n = input.length();
    int from = 0;
    StringBuilder out = new StringBuilder(n);
    while (true) {
      int idx = input.indexOf(prefix, from);
      if (idx < 0) {
        out.append(input, from, n);
        break;
      }
      out.append(input, from, idx + prefix.length());
      int p = idx + prefix.length();
      while (p < n && input.charAt(p) == ' ') {
        p++;
      }
      if (p + 1 < n && input.charAt(p) == '\\' && input.charAt(p + 1) == '"') {
        // Skip opening \", find closing \"
        int vs = p + 2;
        int ve = vs;
        while (ve + 1 < n && !(input.charAt(ve) == '\\' && input.charAt(ve + 1) == '"')) {
          ve++;
        }
        out.append(' ').append(replacement);
        from = ve + 2;
      } else {
        int valueEnd = p;
        while (valueEnd < n && input.charAt(valueEnd) != ',' && input.charAt(valueEnd) != ' ') {
          valueEnd++;
        }
        out.append(' ').append(replacement);
        from = valueEnd;
      }
    }
    return out.toString();
  }

  /** Redacts the value in Python/repr dict entries: {'key': 'field', 'value': 'secret'}. */
  private static String redactPythonDictValue(String input, String field, String replacement) {
    String keyMarker = "'key': '" + field + "'";
    if (!input.contains(keyMarker)) {
      return input;
    }
    int n = input.length();
    int from = 0;
    StringBuilder out = new StringBuilder(n);
    while (true) {
      int idx = input.indexOf(keyMarker, from);
      if (idx < 0) {
        out.append(input, from, n);
        break;
      }
      int p = idx + keyMarker.length();
      // Skip optional whitespace then comma
      while (p < n && (input.charAt(p) == ' ' || input.charAt(p) == '\t')) {
        p++;
      }
      if (p >= n || input.charAt(p) != ',') {
        out.append(input, from, idx + 1);
        from = idx + 1;
        continue;
      }
      p++; // skip comma
      while (p < n && (input.charAt(p) == ' ' || input.charAt(p) == '\t')) {
        p++;
      }
      // Expect 'value': '
      String valueMarker = "'value': '";
      if (!input.startsWith(valueMarker, p)) {
        out.append(input, from, idx + 1);
        from = idx + 1;
        continue;
      }
      p += valueMarker.length();
      // Find closing '
      int valueEnd = input.indexOf('\'', p);
      if (valueEnd < 0) {
        valueEnd = n;
      }
      out.append(input, from, p);
      out.append(replacement).append('\'');
      from = valueEnd + 1;
    }
    return out.toString();
  }

  /**
   * Redacts the YAML form field: value, as in Kubernetes overrides and Helm --debug output. A
   * quoted value runs to its closing quote, across line breaks as YAML reads it: bounding it to its
   * line would leak the rest of a value continued on unindented lines, so a quote left open in
   * malformed text takes everything up to the next quote instead. A value that is not quoted runs
   * to the end of its line plus any following lines indented past the key, which covers block
   * scalars, values on the next line and plain scalars folded over several lines. In serialized
   * JSON the line breaks are escaped, so such a value runs to the end of the input.
   * redactSensitiveGFlagFields redacts the parsed string values instead; only its fallback, after
   * the tree walk fails, scans the serialized JSON and redacts too much.
   */
  private static String redactYamlKeyValue(String input, String field, String replacement) {
    String needle = field + ":";
    int pos = input.indexOf(needle);
    if (pos < 0) {
      return input;
    }
    int n = input.length();
    StringBuilder out = new StringBuilder(n);
    int from = 0;
    // Matches only move forward, so the line start is carried along rather than searched back for
    // each match, which is quadratic when one line holds many.
    int lineStart = 0;
    int scanned = 0;
    while (pos >= 0) {
      int next = pos + needle.length();
      if (pos > 0 && isFlagNameChar(input.charAt(pos - 1))) {
        pos = input.indexOf(needle, next);
        continue;
      }
      for (; scanned < pos; scanned++) {
        char ch = input.charAt(scanned);
        if (ch == '\n' || ch == '\r') {
          lineStart = scanned + 1;
        }
      }
      int column = pos - lineStart;
      int vs = next;
      while (vs < n && (input.charAt(vs) == ' ' || input.charAt(vs) == '\t')) {
        vs++;
      }
      if (vs == n || input.charAt(vs) == '\n' || input.charAt(vs) == '\r') {
        // Nothing follows on this line, so the value (if any) is on the lines indented below it.
        int end = yamlIndentedLinesEnd(input, vs, column);
        if (end > vs) {
          out.append(input, from, next).append(' ').append(replacement);
          from = end;
          next = end;
        }
        pos = input.indexOf(needle, next);
        continue;
      }
      char c = input.charAt(vs);
      int end = -1;
      String quote = "";
      if (c == '"') {
        int close = indexOfUnescapedDoubleQuote(input, vs + 1);
        if (close >= 0) {
          end = close + 1;
          quote = "\"";
        }
      } else if (c == '\'') {
        int close = yamlSingleQuoteClose(input, vs + 1);
        if (close >= 0) {
          end = close + 1;
          quote = "'";
        }
      }
      if (end < 0) {
        end = yamlIndentedLinesEnd(input, vs, column);
      }
      out.append(input, from, vs).append(quote).append(replacement).append(quote);
      from = end;
      pos = input.indexOf(needle, end);
    }
    out.append(input, from, n);
    return out.toString();
  }

  private static int yamlLineEnd(String s, int i) {
    while (i < s.length() && s.charAt(i) != '\n' && s.charAt(i) != '\r') {
      i++;
    }
    return i;
  }

  /**
   * End of the line at start and of any following lines indented more than column, skipping blank
   * lines, which a block scalar can hold. HbaConfRedactor.redactFreeText's fold rule differs:
   * ldapbindpasswd sits inside a value, so it measures from the entry that value belongs to, or
   * from the redacted line, and a blank line ends the fold, since the HBA value Helm folds has
   * none.
   */
  private static int yamlIndentedLinesEnd(String s, int start, int column) {
    int n = s.length();
    int end = yamlLineEnd(s, start);
    int lineEnd = end;
    while (lineEnd < n) {
      int lineStart = s.startsWith("\r\n", lineEnd) ? lineEnd + 2 : lineEnd + 1;
      int content = lineStart;
      while (content < n && s.charAt(content) == ' ') {
        content++;
      }
      lineEnd = yamlLineEnd(s, content);
      if (lineEnd > content) {
        if (content - lineStart <= column) {
          break;
        }
        end = lineEnd;
      }
    }
    return end;
  }

  /** Closing quote of a YAML single-quoted value, where '' is a literal quote. */
  private static int yamlSingleQuoteClose(String s, int start) {
    for (int i = start; i < s.length(); i++) {
      if (s.charAt(i) == '\'') {
        if (i + 1 < s.length() && s.charAt(i + 1) == '\'') {
          i++;
          continue;
        }
        return i;
      }
    }
    return -1;
  }

  /**
   * Redacts sensitive gflags in the additionalDetails section of audit entries. If that fails, the
   * values of the sensitive gflags it would have redacted are redacted whole instead, and if that
   * fails too, the whole input is replaced. It never throws.
   */
  public static JsonNode redactAuditAdditionalDetails(
      JsonNode jsonData, Universe universe, GFlagsValidation gFlagsValidation) {
    try {
      return redactAuditAdditionalDetailsOrThrow(jsonData, universe, gFlagsValidation);
    } catch (Exception e) {
      log.error("Error while redacting audit additionalDetails; redacting the whole values.", e);
      try {
        redactSensitiveGFlagValuesWhole(
            jsonData, wholeValueFallbackGFlags(getYbSoftwareVersion(universe), gFlagsValidation));
        redactKubernetesOverrides(jsonData);
        return jsonData;
      } catch (RuntimeException e2) {
        log.error("Redacting the whole values failed too; replacing the audit details.", e2);
        return redactionParseErrorFallback(SECRET_REPLACEMENT);
      }
    }
  }

  @VisibleForTesting
  static JsonNode redactAuditAdditionalDetailsOrThrow(
      JsonNode jsonData, Universe universe, GFlagsValidation gFlagsValidation) {
    if (jsonData == null) {
      return jsonData;
    }
    if (jsonData.isArray()) {
      for (JsonNode auditEntry : jsonData) {
        redactSingleAuditEntry(auditEntry, universe, gFlagsValidation);
      }
    } else if (jsonData.isObject()) {
      redactSingleAuditEntry(jsonData, universe, gFlagsValidation);
    }
    return jsonData;
  }

  private static final Set<String> LDAP_SECRET_GFLAGS =
      Set.of(YCQL_LDAP_BIND_PASSWD, GFlagsUtil.YSQL_HBA_CONF_CSV);

  /** The gflags the precise redaction covers, so the fallback redacts no fewer. */
  private static Set<String> wholeValueFallbackGFlags(
      String ybSoftwareVersion, GFlagsValidation gFlagsValidation) {
    Set<String> names = new HashSet<>(LDAP_SECRET_GFLAGS);
    try {
      names.addAll(getSensitiveGflagsForRedaction(ybSoftwareVersion, gFlagsValidation));
    } catch (RuntimeException e) {
      log.warn("Could not load the release's sensitive gflags; using the LDAP ones.", e);
    }
    return names;
  }

  /**
   * The fallback when the precise redaction of sensitive gflags throws. It replaces with REDACTED,
   * whether the gflag names are spelled with dashes or underscores: the value of a field named
   * after one of the gflags (a state transition delta entry becomes REDACTED whole), the old, new
   * and default values of an audit gflag change, any other text that may hold an ldapbindpasswd,
   * and text that assigns one of the names. Writes restore a whole REDACTED value of a sensitive
   * gflag from the stored one (GFlagsUtil.mergeSensitiveGFlags). It skips Kubernetes overrides:
   * callers run redactKubernetesOverrides after it, whose output
   * KubernetesOverridesRedactor.restore accepts.
   */
  @VisibleForTesting
  static void redactSensitiveGFlagValuesWhole(JsonNode node, Set<String> gflagNames) {
    if (node == null) {
      return;
    }
    if (node.isArray()) {
      ArrayNode array = (ArrayNode) node;
      for (int i = 0; i < array.size(); i++) {
        JsonNode element = array.get(i);
        if (assignsSecret(element, gflagNames)) {
          array.set(i, TextNode.valueOf(SECRET_REPLACEMENT));
        } else {
          redactSensitiveGFlagValuesWhole(element, gflagNames);
        }
      }
      return;
    }
    if (!node.isObject()) {
      return;
    }
    ObjectNode object = (ObjectNode) node;
    // An audit gflag change: {"name": ..., "old": ..., "new": ..., "default": ...}.
    boolean secretChange =
        object.path("name").isTextual()
            && gflagNames.contains(GFlagsUtil.canonicalGFlagName(object.get("name").asText()));
    List<String> fieldNames = new ArrayList<>();
    object.fieldNames().forEachRemaining(fieldNames::add);
    for (String fieldName : fieldNames) {
      JsonNode value = object.get(fieldName);
      if (value == null || value.isNull() || isKubernetesOverrides(fieldName, value)) {
        continue;
      }
      if (gflagNames.contains(GFlagsUtil.canonicalGFlagName(fieldName))
          || (secretChange && GFLAG_CHANGE_FIELDS.contains(fieldName))
          || assignsSecret(value, gflagNames)) {
        object.put(fieldName, SECRET_REPLACEMENT);
      } else {
        redactSensitiveGFlagValuesWhole(value, gflagNames);
      }
    }
  }

  /** Overrides YAML text, or a map of it per AZ; userIntentOverrides.azOverrides holds objects. */
  private static boolean isKubernetesOverrides(String fieldName, JsonNode value) {
    if (K8S_OVERRIDES_FIELDS.contains(fieldName)) {
      return value.isTextual();
    }
    if (K8S_AZ_OVERRIDES_FIELDS.contains(fieldName) && value.isObject()) {
      for (JsonNode azValue : value) {
        if (!azValue.isTextual() && !azValue.isNull()) {
          return false;
        }
      }
      return true;
    }
    return false;
  }

  /**
   * Text that may hold an ldapbindpasswd, or assigns one of the gflag names: an error message or a
   * _redactedPayload can carry the value next to the name. A bare mention of a gflag name, such as
   * the name of an audit gflag change or an undefok list, is kept: the merge restores only the
   * sensitive gflags, so a whole REDACTED value of any other gflag would be applied as sent.
   */
  private static boolean assignsSecret(JsonNode value, Set<String> gflagNames) {
    if (value == null || !value.isTextual()) {
      return false;
    }
    if (HbaConfRedactor.mentionsLdapBindPasswd(value.asText())) {
      return true;
    }
    String text = GFlagsUtil.canonicalGFlagName(value.asText().toLowerCase(Locale.ROOT));
    for (String name : gflagNames) {
      if (assigns(text, name)) {
        return true;
      }
    }
    return false;
  }

  /**
   * The name used with a value: followed by = or : (a flag, YAML), by a quote, escaped or not
   * (JSON, a Python dict), or as a command-line flag followed by more text. text is canonical, so
   * -- is spelled __.
   */
  private static boolean assigns(String text, String name) {
    for (int i = text.indexOf(name); i >= 0; i = text.indexOf(name, i + 1)) {
      int j = i + name.length();
      while (j < text.length()
          && (Character.isWhitespace(text.charAt(j)) || text.charAt(j) == '\\')) {
        j++;
      }
      if (j < text.length()
          && ("=:\"'".indexOf(text.charAt(j)) >= 0 || text.startsWith("__", i - 2))) {
        return true;
      }
    }
    return false;
  }

  private static void redactSingleAuditEntry(
      JsonNode auditEntry, Universe universe, GFlagsValidation gFlagsValidation) {
    if (auditEntry == null || !auditEntry.isObject()) {
      return;
    }
    // Audit API responses wrap the details in the audit entry; audit writes and the audit job pass
    // them bare.
    JsonNode additionalDetails =
        auditEntry.has("additionalDetails") ? auditEntry.get("additionalDetails") : auditEntry;
    if (additionalDetails == null || !additionalDetails.isObject()) {
      return;
    }
    if (additionalDetails.has("gflags")) {
      redactGflagsSection(additionalDetails.get("gflags"), universe, gFlagsValidation);
    }
    if (additionalDetails.has("readonly_cluster_gflags")) {
      redactGflagsSection(
          additionalDetails.get("readonly_cluster_gflags"), universe, gFlagsValidation);
    }
    // A parse-error fallback holds the gflag changes only as text, where neither the redaction
    // above nor the string scan reliably finds their values.
    String fallbackPayload =
        GFlagsUtil.canonicalGFlagName(additionalDetails.path(REDACTED_PAYLOAD_KEY).asText());
    if (fallbackPayload.contains("\"name\":\"ycql_ldap_bind_passwd\"")
        || fallbackPayload.contains("\"name\":\"ysql_hba_conf_csv\"")) {
      ((ObjectNode) additionalDetails).put(REDACTED_PAYLOAD_KEY, SECRET_REPLACEMENT);
    }
  }

  /** Redacts every ldapbindpasswd value in a ysql_hba_conf_csv value, keeping everything else. */
  public static String redactAllLdapBindPasswdHbaFormattedValues(String input) {
    return HbaConfRedactor.redact(input);
  }

  /**
   * Redacts the LDAP secrets in Kubernetes overrides in API response JSON. The redactor hides
   * overrides it can't redact whole instead of throwing, and nothing else here throws, so no
   * exception leaves overrides unredacted.
   */
  private static void redactKubernetesOverrides(JsonNode node) {
    if (node == null) {
      return;
    }
    if (node.isObject()) {
      ObjectNode objNode = (ObjectNode) node;
      objNode
          .fieldNames()
          .forEachRemaining(
              fieldName -> {
                JsonNode fieldValue = objNode.get(fieldName);
                if (fieldValue.isTextual() && K8S_OVERRIDES_FIELDS.contains(fieldName)) {
                  objNode.put(fieldName, KubernetesOverridesRedactor.redact(fieldValue.asText()));
                } else if (fieldValue.isObject() && K8S_AZ_OVERRIDES_FIELDS.contains(fieldName)) {
                  ObjectNode azs = (ObjectNode) fieldValue;
                  azs.fieldNames()
                      .forEachRemaining(
                          az -> {
                            JsonNode azValue = azs.get(az);
                            if (azValue.isTextual()) {
                              azs.put(az, KubernetesOverridesRedactor.redact(azValue.asText()));
                            } else {
                              redactKubernetesOverrides(azValue);
                            }
                          });
                } else {
                  redactKubernetesOverrides(fieldValue);
                }
              });
    } else if (node.isArray()) {
      node.forEach(RedactingService::redactKubernetesOverrides);
    }
  }

  /**
   * Redacts ldapbindpasswd within ysql_hba_conf_csv fields in API response JSON, and the values of
   * ycql_ldap_bind_passwd spelled with dashes, which the JSON path doesn't match.
   */
  private static JsonNode redactLdapBindPasswdInYsqlHbaConf(JsonNode input) {
    if (input == null) {
      return input;
    }
    redactLdapBindPasswdRecursive(input);
    return input;
  }

  private static void redactLdapBindPasswdRecursive(JsonNode node) {
    if (node == null) {
      return;
    }
    if (node.isObject()) {
      ObjectNode objNode = (ObjectNode) node;
      node.fieldNames()
          .forEachRemaining(
              fieldName -> {
                JsonNode fieldValue = objNode.get(fieldName);
                if (fieldValue == null) {
                  return;
                }
                String canonicalName = GFlagsUtil.canonicalGFlagName(fieldName);
                if (canonicalName.equals(YCQL_LDAP_BIND_PASSWD)) {
                  if (!fieldValue.isNull()) {
                    objNode.put(fieldName, SECRET_REPLACEMENT);
                  }
                } else if (canonicalName.equals(GFlagsUtil.YSQL_HBA_CONF_CSV)) {
                  if (fieldValue.isTextual()) {
                    objNode.put(
                        fieldName, redactAllLdapBindPasswdHbaFormattedValues(fieldValue.asText()));
                  } else if (fieldValue.isObject()) {
                    // A universe state transition delta holds the old and new values in an object.
                    ObjectNode values = (ObjectNode) fieldValue;
                    values
                        .fieldNames()
                        .forEachRemaining(
                            name -> {
                              JsonNode value = values.get(name);
                              if (value.isTextual()) {
                                values.put(
                                    name,
                                    redactAllLdapBindPasswdHbaFormattedValues(value.asText()));
                              }
                            });
                  }
                } else if (fieldValue.isObject() || fieldValue.isArray()) {
                  redactLdapBindPasswdRecursive(fieldValue);
                }
              });
    } else if (node.isArray()) {
      for (JsonNode element : node) {
        redactLdapBindPasswdRecursive(element);
      }
    }
  }

  public static void redactGflagsSection(JsonNode gflags) {
    redactGflagsSection(gflags, null, null);
  }

  /** Redacts sensitive gflags in the gflags section for both master and tserver process types. */
  public static void redactGflagsSection(
      JsonNode gflags, Universe universe, GFlagsValidation gFlagsValidation) {
    if (gflags == null) {
      return;
    }
    String ybSoftwareVersion = getYbSoftwareVersion(universe);
    Set<String> sensitiveGflags =
        getSensitiveGflagsForRedaction(ybSoftwareVersion, gFlagsValidation);

    for (String gflagType : new String[] {"tserver", "master"}) {
      if (gflags.has(gflagType) && gflags.get(gflagType).isArray()) {
        for (JsonNode flag : gflags.get(gflagType)) {
          if (flag != null && flag.has("name")) {
            String flagName = GFlagsUtil.canonicalGFlagName(flag.get("name").asText());
            // Since we had excluded ysql_hba_conf_csv from sensitive gflags, manually added in
            // condition.
            if (sensitiveGflags.contains(flagName)
                || flagName.equals(GFlagsUtil.YSQL_HBA_CONF_CSV)) {
              ObjectNode flagNode = (ObjectNode) flag;
              for (String field : GFLAG_CHANGE_FIELDS) {
                if (flag.has(field)) {
                  JsonNode fieldValue = flag.get(field);
                  if (!fieldValue.isNull()
                      && !(fieldValue.isTextual() && fieldValue.asText().isEmpty())) {
                    if (flagName.equals(GFlagsUtil.YSQL_HBA_CONF_CSV)) {
                      // ysql_hba_conf_csv is redacted field-by-field (ldapbindpasswd only).
                      flagNode.put(field, HbaConfRedactor.redact(fieldValue.asText()));
                    } else {
                      flagNode.put(field, SECRET_REPLACEMENT);
                    }
                  }
                }
              }
            }
          }
        }
      }
    }
  }

  public static Set<String> getSensitiveGflagsForRedaction(
      String ybSoftwareVersion, GFlagsValidation gFlagsValidation) {
    Set<String> allSensitiveGflags = new HashSet<>();

    try {
      Set<String> jsonPaths = getSensitiveJsonPathsForVersion(ybSoftwareVersion, gFlagsValidation);
      if (jsonPaths != null) {
        for (String jsonPath : jsonPaths) {
          if (jsonPath.startsWith("$..")) {
            String gflagName = jsonPath.substring(3);
            allSensitiveGflags.add(gflagName);
          }
        }
      }
    } catch (Exception e) {
      log.warn("Error getting sensitive gflags from GFlagsValidation: ", e);
    }

    // Fallback to hardcoded LDAP gflag
    if (allSensitiveGflags.isEmpty()) {
      allSensitiveGflags.add("ycql_ldap_bind_passwd");
    }

    log.debug(
        "Found {} sensitive gflags for redaction: {}",
        allSensitiveGflags.size(),
        allSensitiveGflags);
    return allSensitiveGflags;
  }

  private static Set<String> getSensitiveJsonPathsForVersion(
      String ybSoftwareVersion, GFlagsValidation gFlagsValidation) {
    try {
      if (gFlagsValidation == null) {
        log.debug("GFlagsValidation is null, cannot get sensitive json paths");
        return null;
      }
      return gFlagsValidation.getSensitiveJsonPathsForVersion(ybSoftwareVersion);
    } catch (Exception e) {
      log.warn("Error getting sensitive gflags for version {}: ", ybSoftwareVersion, e);
      return null;
    }
  }

  private static String getYbSoftwareVersion(Universe universe) {
    if (universe == null) {
      log.debug("Universe is null, cannot get software version");
      return null;
    }
    try {
      return universe.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion;
    } catch (Exception e) {
      log.warn("Error getting YB software version from universe: ", e);
      return null;
    }
  }

  public static boolean isGFlagRedacted(String value) {
    return value != null && value.contains(RedactingService.SECRET_REPLACEMENT);
  }

  public static String redactString(String input) {
    String length = ((Integer) input.length()).toString();
    String regex = "(.){" + length + "}";
    String output = input.replaceAll(regex, SECRET_REPLACEMENT);
    return output;
  }

  public static String redactQueryParams(String input) {
    String output = input;
    for (String param : SECRET_QUERY_PARAMS_FOR_LOGS) {
      if (!output.contains(param + "=")) {
        continue;
      }
      String regex = "([?&]" + param + "=)([^&]+)";
      String replacement = "$1" + SECRET_REPLACEMENT;
      output = output.replaceAll(regex, replacement);
    }
    return output;
  }

  public static String redactrootCAKeys(String input) {
    // KEY_REGEX backtracks from every position of a line, so skip text it can't match.
    if (!input.contains("key:")) {
      return input;
    }
    String output = input;
    Matcher matcher = KEY_SEARCH_PATTERN.matcher(input);
    if (matcher.find()) {
      String base64String = matcher.group(2);
      if (isBase64Encoded(base64String)) {
        String redactedString = "$1: " + SECRET_REPLACEMENT;
        output = output.replaceAll(KEY_REGEX, redactedString);
      }
    }
    return output;
  }

  /** Shorter values are too likely to occur by chance to replace everywhere. */
  private static final int MIN_REDACTED_VALUE_LENGTH = 6;

  private static final AtomicLong telemetrySecretsVersion = new AtomicLong();
  private static volatile List<String> telemetrySecretForms;

  /**
   * Redacts the credentials of every telemetry provider by value, so they are caught in whatever
   * shape they are rendered: helm values, manifests, pod specs, base64-encoded Secrets.
   */
  public static String redactTelemetryCredentials(String input) {
    if (StringUtils.isEmpty(input)) {
      return input;
    }
    return replaceAll(input, telemetrySecretForms());
  }

  /** Called whenever a telemetry provider is saved or deleted. */
  public static void invalidateTelemetrySecrets() {
    telemetrySecretsVersion.incrementAndGet();
    telemetrySecretForms = null;
  }

  /** For unit tests without the DB. */
  @VisibleForTesting
  static void setTelemetrySecretsForTesting(List<String> secrets) {
    telemetrySecretForms = secrets == null ? null : secretForms(secrets);
  }

  private static List<String> telemetrySecretForms() {
    List<String> forms = telemetrySecretForms;
    if (forms != null) {
      return forms;
    }
    long version = telemetrySecretsVersion.get();
    List<String> secrets = new ArrayList<>();
    try {
      for (TelemetryProvider provider : TelemetryProvider.getAll()) {
        if (provider.getConfig() != null) {
          secrets.addAll(provider.getConfig().secretValues());
        }
      }
    } catch (RuntimeException e) {
      log.warn("Could not load telemetry provider credentials for redaction", e);
      return Collections.emptyList();
    }
    forms = secretForms(secrets);
    // Not cached if a provider changed while loading, so the change is not lost.
    if (telemetrySecretsVersion.get() == version) {
      telemetrySecretForms = forms;
    }
    return forms;
  }

  /** Replaces every occurrence of the given secrets, in the forms they are rendered in. */
  public static String redactValues(String input, Collection<String> secrets) {
    return StringUtils.isEmpty(input) ? input : replaceAll(input, secretForms(secrets));
  }

  /**
   * Each secret as is, base64-encoded (Secret data, Basic auth) and JSON-escaped. Longest first, so
   * a secret that contains another is replaced whole.
   */
  private static List<String> secretForms(Collection<String> secrets) {
    Set<String> forms = new HashSet<>();
    for (String value : secrets) {
      // Telemetry credentials are rendered without line breaks.
      for (String secret : new String[] {value, TelemetryProviderConfig.removeLineBreaks(value)}) {
        if (secret == null || secret.length() < MIN_REDACTED_VALUE_LENGTH) {
          continue;
        }
        forms.add(secret);
        forms.add(Base64.getEncoder().encodeToString(secret.getBytes(StandardCharsets.UTF_8)));
        forms.add(new String(JsonStringEncoder.getInstance().quoteAsString(secret)));
      }
    }
    return forms.stream()
        .sorted(Comparator.comparingInt(String::length).reversed())
        .collect(Collectors.toList());
  }

  private static String replaceAll(String input, List<String> forms) {
    String output = input;
    for (String form : forms) {
      output = output.replace(form, SECRET_REPLACEMENT);
    }
    return output;
  }

  public static String redactShellProcessOutput(String input, RedactionTarget target) {
    try {
      return redactShellOutput(input, target);
    } catch (RuntimeException e) {
      log.error("Error redacting shell process output", e);
      // Callers log the result, so log none of it rather than all of it unredacted.
      return SECRET_REPLACEMENT;
    }
  }

  /** redactShellProcessOutput for a caller that must know when the redaction fails. */
  static String redactShellOutput(String input, RedactionTarget target) {
    String output = input;
    // Redact based on target
    switch (target) {
      case QUERY_PARAMS:
        if (SECRET_QUERY_PARAMS_FOR_LOGS.stream().anyMatch(p -> input.contains(p + "="))) {
          output = redactEachLine(output, RedactingService::redactQueryParams);
        }
        break;
      case HELM_VALUES:
        if (output.contains("key:")) {
          output = redactEachLine(output, RedactingService::redactrootCAKeys);
        }
        output = redactTelemetryCredentials(output);
        break;
      default:
        break;
    }
    Set<String> names = spellingsIn(output, sensitiveNames(null, null));
    // YAML values and the ldapbindpasswd text Helm folds continue on the lines below their key,
    // so these passes see the whole output. They run first: redactFreeText only follows a fold
    // from a line it redacts itself.
    output = HbaConfRedactor.redactFreeText(output);
    for (String name : names) {
      output = redactYamlKeyValue(output, name, SECRET_REPLACEMENT);
    }
    // The other passes run one line at a time. For ldapbindpasswd, redactPatternOccurrences is
    // redactFreeText again, so it is left out.
    String redacted = output;
    List<String> lineNames =
        names.stream()
            .filter(name -> !name.equals("ldapbindpasswd") && redacted.contains(name))
            .collect(Collectors.toList());
    if (lineNames.isEmpty()) {
      return redacted;
    }
    return redactLinesContaining(
        redacted,
        lineNames,
        line -> {
          String l = line;
          for (String name : lineNames) {
            l = redactPatternOccurrences(name, l);
          }
          return l;
        });
  }

  /**
   * For passes that must not run past a line end: redactrootCAKeys checks only its first match, and
   * its regex and redactQueryParams run to the end of their input when a value isn't closed. Passes
   * that change only lines holding a marker use redactLinesContaining.
   */
  private static String redactEachLine(String input, UnaryOperator<String> redact) {
    return Arrays.stream(input.split("\n", -1)).map(redact).collect(Collectors.joining("\n"));
  }

  /**
   * redactEachLine for a pass that leaves a line without any of the markers as it is: only the
   * lines holding one are split out, so a multi-MB command output is not turned into a list of
   * every line.
   */
  private static String redactLinesContaining(
      String input, List<String> markers, UnaryOperator<String> redact) {
    // The next occurrence of each marker, found again only once the scan has passed it.
    int[] next = new int[markers.size()];
    for (int i = 0; i < markers.size(); i++) {
      next[i] = input.indexOf(markers.get(i));
    }
    StringBuilder out = null;
    int copied = 0;
    int lineStart = 0;
    while (lineStart <= input.length()) {
      int at = -1;
      for (int i = 0; i < markers.size(); i++) {
        if (next[i] >= 0 && next[i] < lineStart) {
          next[i] = input.indexOf(markers.get(i), lineStart);
        }
        if (next[i] >= 0 && (at < 0 || next[i] < at)) {
          at = next[i];
        }
      }
      if (at < 0) {
        break;
      }
      int start = input.lastIndexOf('\n', at - 1) + 1;
      int end = input.indexOf('\n', at);
      end = end < 0 ? input.length() : end;
      String line = input.substring(start, end);
      String redacted = redact.apply(line);
      if (!redacted.equals(line)) {
        if (out == null) {
          out = new StringBuilder(input.length());
        }
        out.append(input, copied, start).append(redacted);
        copied = end;
      }
      lineStart = end + 1;
    }
    return out == null ? input : out.append(input, copied, input.length()).toString();
  }

  private static boolean isBase64Encoded(String str) {
    try {
      Base64.getDecoder().decode(str);
      return true;
    } catch (IllegalArgumentException e) {
      return false;
    }
  }

  public enum RedactionTarget {
    LOGS,
    APIS,
    QUERY_PARAMS,
    HELM_VALUES;
  }
}
