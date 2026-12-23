package com.yugabyte.yw.common;

import static com.yugabyte.yw.common.RedactingService.SECRET_REPLACEMENT;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.ArgumentMatchers.argThat;
import static play.mvc.Http.Status.INTERNAL_SERVER_ERROR;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.ObjectMapper;
import com.fasterxml.jackson.databind.node.ArrayNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.jayway.jsonpath.JsonPath;
import com.yugabyte.yw.commissioner.tasks.LdapUnivSync;
import com.yugabyte.yw.common.RedactingService.RedactionTarget;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.forms.LdapUnivSyncFormData;
import java.nio.charset.StandardCharsets;
import java.util.Base64;
import java.util.List;
import java.util.Map;
import java.util.Set;
import org.junit.Test;
import org.mockito.MockedStatic;
import org.mockito.Mockito;
import play.libs.Json;

public class RedactingServiceTest {

  private final ObjectMapper mapper = Json.mapper();

  @Test
  public void testFilterSecretFieldsForLogs() {
    ObjectNode jsonNode = getJsonNode();
    JsonNode redactedJson =
        RedactingService.filterSecretFields(jsonNode, RedactionTarget.LOGS, null, null, true);

    assertEquals(SECRET_REPLACEMENT, redactedJson.get("ysqlPassword").asText());
    assertEquals("Test Name", redactedJson.get("name").asText());
    assertEquals(SECRET_REPLACEMENT, redactedJson.get("ysqlCurrentPassword").asText());
    assertEquals(SECRET_REPLACEMENT, redactedJson.get("awsAccessKeyID").asText());

    JsonNode details = redactedJson.get("details");
    assertEquals(
        SECRET_REPLACEMENT, details.get("cloudInfo").get("aws").get("awsAccessKeySecret").asText());
    assertEquals("test_project", details.get("cloudInfo").get("gcp").get("gceProject").asText());
    assertEquals(
        SECRET_REPLACEMENT,
        details.get("cloudInfo").get("gcp").get("gceApplicationCredentials").asText());
    assertEquals(
        SECRET_REPLACEMENT,
        details.get("cloudInfo").get("oci").get("ociPrivateKeyContent").asText());
    assertEquals(
        SECRET_REPLACEMENT,
        details.get("cloudInfo").get("oci").get("OCI_PRIVATE_KEY_CONTENT").asText());
    assertEquals(
        SECRET_REPLACEMENT, details.get("cloudInfo").get("oci").get("ociFingerprint").asText());
    assertEquals(
        SECRET_REPLACEMENT, details.get("cloudInfo").get("oci").get("OCI_FINGERPRINT").asText());
  }

  @Test
  public void testFilterSecretFieldsForApis() {
    ObjectNode jsonNode = getJsonNode();
    JsonNode redactedJson =
        RedactingService.filterSecretFields(jsonNode, RedactionTarget.APIS, null, null, true);

    assertEquals(SECRET_REPLACEMENT, redactedJson.get("ysqlPassword").asText());
    assertEquals("Test Name", redactedJson.get("name").asText());
    assertEquals(SECRET_REPLACEMENT, redactedJson.get("ysqlCurrentPassword").asText());
    assertEquals("AW*************ID", redactedJson.get("awsAccessKeyID").asText());

    JsonNode details = redactedJson.get("details");
    assertEquals(
        "AWS_ACCESS_KEY_SECRET",
        details.get("cloudInfo").get("aws").get("awsAccessKeySecret").asText());
    assertEquals("test_project", details.get("cloudInfo").get("gcp").get("gceProject").asText());
    assertEquals(
        "Test_Credentials",
        details.get("cloudInfo").get("gcp").get("gceApplicationCredentials").asText());
    assertEquals(
        "-----BEGIN PRIVATE KEY-----\nabc\n-----END PRIVATE KEY-----",
        details.get("cloudInfo").get("oci").get("ociPrivateKeyContent").asText());
    assertEquals(
        "-----BEGIN PRIVATE KEY-----\ndef\n-----END PRIVATE KEY-----",
        details.get("cloudInfo").get("oci").get("OCI_PRIVATE_KEY_CONTENT").asText());
    assertEquals(
        "11:22:33:44:55:66:77:88:99:aa:bb:cc:dd:ee:ff:00",
        details.get("cloudInfo").get("oci").get("ociFingerprint").asText());
    assertEquals(
        "aa:bb:cc:dd:ee:ff:00:11:22:33:44:55:66:77:88:99",
        details.get("cloudInfo").get("oci").get("OCI_FINGERPRINT").asText());
  }

  @Test
  public void testApiYcqlLdapBindPasswdRedactionFollowsGflagsSensitiveDataConfig() {
    ObjectNode jsonNode = mapper.createObjectNode();
    jsonNode.put("ycql_ldap_bind_passwd", "ycql-secret");
    jsonNode.put("ysqlPassword", "ysql-secret");

    JsonNode disabled =
        RedactingService.filterSecretFields(jsonNode, RedactionTarget.APIS, null, null, false);
    assertEquals("ycql-secret", disabled.get("ycql_ldap_bind_passwd").asText());
    assertEquals(SECRET_REPLACEMENT, disabled.get("ysqlPassword").asText());

    JsonNode enabled =
        RedactingService.filterSecretFields(jsonNode, RedactionTarget.APIS, null, null, true);
    assertEquals(SECRET_REPLACEMENT, enabled.get("ycql_ldap_bind_passwd").asText());
    assertEquals(SECRET_REPLACEMENT, enabled.get("ysqlPassword").asText());
  }

  /** The create and edit requests of an Aeon integration carry its service key into the audit. */
  @Test
  public void testAeonServiceKeyIsRedactedForLogs() {
    ObjectNode jsonNode = mapper.createObjectNode();
    jsonNode.put("name", "aeon-prod");
    jsonNode.put("service_key", "eyJhbGciOi.payload.signature");

    JsonNode redacted =
        RedactingService.filterSecretFields(jsonNode, RedactionTarget.LOGS, null, null, false);
    assertEquals(SECRET_REPLACEMENT, redacted.get("service_key").asText());
    assertEquals("aeon-prod", redacted.get("name").asText());
  }

  @Test
  public void testLogsYcqlLdapBindPasswdRedactionIgnoresApiConfig() {
    ObjectNode jsonNode = mapper.createObjectNode();
    jsonNode.put("ycql_ldap_bind_passwd", "ycql-secret");

    JsonNode redacted =
        RedactingService.filterSecretFields(jsonNode, RedactionTarget.LOGS, null, null, false);
    assertEquals(SECRET_REPLACEMENT, redacted.get("ycql_ldap_bind_passwd").asText());
  }

  @Test
  public void testStorageRedactionKeepsSensitiveGFlags() {
    String hba =
        "host all all 0.0.0.0/0 ldap ldapserver=ldap.example.com ldapbindpasswd=hba-secret";
    ObjectNode gflags = mapper.createObjectNode();
    gflags.put("ycql_ldap_bind_passwd", "ycql-ldap-secret");
    gflags.put("ysql_hba_conf_csv", hba);
    ObjectNode userIntent = mapper.createObjectNode();
    userIntent.put("ysqlPassword", "ysql-secret");
    userIntent.put("ycqlPassword", "ycql-secret");
    userIntent.set("tserverGFlags", gflags);
    userIntent
        .putObject("specificGFlags")
        .putObject("perProcessFlags")
        .putObject("value")
        .set("TSERVER", gflags.deepCopy());
    ObjectNode details = mapper.createObjectNode();
    details.putArray("clusters").addObject().set("userIntent", userIntent);

    // Runs without an injector, so this also fails if storage redaction starts reading runtime
    // config.
    JsonNode stored = RedactingService.filterSecretFieldsForStorage(details);
    JsonNode storedIntent = stored.at("/clusters/0/userIntent");
    assertEquals(SECRET_REPLACEMENT, storedIntent.get("ysqlPassword").asText());
    assertEquals(SECRET_REPLACEMENT, storedIntent.get("ycqlPassword").asText());
    for (JsonNode storedGFlags :
        List.of(
            storedIntent.get("tserverGFlags"),
            storedIntent.at("/specificGFlags/perProcessFlags/value/TSERVER"))) {
      assertEquals("ycql-ldap-secret", storedGFlags.get("ycql_ldap_bind_passwd").asText());
      assertEquals(hba, storedGFlags.get("ysql_hba_conf_csv").asText());
    }
    assertEquals("ysql-secret", details.at("/clusters/0/userIntent/ysqlPassword").asText());

    // The same gflags are redacted for API responses.
    JsonNode api =
        RedactingService.filterSecretFields(details, RedactionTarget.APIS, null, null, true);
    JsonNode apiGFlags = api.at("/clusters/0/userIntent/tserverGFlags");
    assertEquals(SECRET_REPLACEMENT, apiGFlags.get("ycql_ldap_bind_passwd").asText());
    assertFalse(apiGFlags.get("ysql_hba_conf_csv").asText().contains("hba-secret"));
  }

  @Test
  public void testStorageAndApiRedactionRedactLdapUnivSyncDbuserPassword() {
    LdapUnivSyncFormData formData = new LdapUnivSyncFormData();
    formData.setTargetApi(LdapUnivSyncFormData.TargetApi.ysql);
    formData.setDbUser("yugabyte");
    formData.setDbuserPassword("db-secret");
    LdapUnivSync.Params params = new LdapUnivSync.Params();
    params.ldapUnivSyncFormData = formData;
    JsonNode paramsJson = Json.toJson(params);

    JsonNode stored = RedactingService.filterSecretFieldsForStorage(paramsJson);
    assertEquals(SECRET_REPLACEMENT, stored.at("/ldapUnivSyncFormData/dbuserPassword").asText());
    assertEquals("yugabyte", stored.at("/ldapUnivSyncFormData/dbUser").asText());

    JsonNode api =
        RedactingService.filterSecretFields(paramsJson, RedactionTarget.APIS, null, null, false);
    assertEquals(SECRET_REPLACEMENT, api.at("/ldapUnivSyncFormData/dbuserPassword").asText());
  }

  // Test for API responses YSQL HBA conf csv parsing and redaction through regexes
  @Test
  public void testFilterSecretFieldsApisYsqlHbaConfLdapbindpasswd() {
    ObjectNode root = mapper.createObjectNode();
    String hbaEarlyPasswd =
        "\"host all all 0.0.0.0/0 ldap ldapbindpasswd=\"\"Two Word Secret\"\""
            + " ldapbinddn=\"\"CN=x,DC=y\"\" ldapserver=ldap.example.com ldaptls=0\"";
    root.put("ysql_hba_conf_csv", hbaEarlyPasswd);
    JsonNode out =
        RedactingService.filterSecretFields(root, RedactionTarget.APIS, null, null, true);
    assertEquals(
        hbaEarlyPasswd.replace("Two Word Secret", SECRET_REPLACEMENT),
        out.get("ysql_hba_conf_csv").asText());

    // Unquoted, the password ends at the space and Postgres rejects the line, so the rest of the
    // line is hidden too.
    root.put(
        "ysql_hba_conf_csv",
        "host all all 0.0.0.0/0 ldap ldapbindpasswd=Two Word Secret ldaptls=0,local all all trust");
    out = RedactingService.filterSecretFields(root, RedactionTarget.APIS, null, null, true);
    assertEquals(
        "host all all 0.0.0.0/0 ldap ldapbindpasswd=REDACTED,local all all trust",
        out.get("ysql_hba_conf_csv").asText());

    // Password last on the line (still under ysql_hba_conf_csv)
    ObjectNode root2 = mapper.createObjectNode();
    String hbaPasswdLast =
        "host all all 0.0.0.0/0 ldap ldapserver=h ldapbinddn=\"\"CN=u\"\" ldapbindpasswd=LastOnly";
    root2.put("ysql_hba_conf_csv", hbaPasswdLast);
    JsonNode out2 =
        RedactingService.filterSecretFields(root2, RedactionTarget.APIS, null, null, true);
    String redacted2 = out2.get("ysql_hba_conf_csv").asText();
    assertFalse(redacted2.contains("LastOnly"));
    assertTrue(redacted2.contains("ldapserver=h"));
    assertTrue(redacted2.contains("ldapbinddn"));
  }

  /**
   * Doubled-quote hba must not use the unquoted ldapbindpasswd path (no double REDACTED fragments).
   */
  @Test
  public void testApiYsqlHbaDoubledQuoteLdapbindpasswdStable() {
    ObjectNode root = mapper.createObjectNode();
    String hba =
        "host all all 0.0.0.0/0 ldap ldapserver=s ldapbinddn=\"\"CN=x\"\""
            + " ldapbindpasswd=\"\"myRealSecret\"\" ldapsearchattribute=\"\"all\"\" ldaptls=0";
    root.put("ysql_hba_conf_csv", hba);
    JsonNode out =
        RedactingService.filterSecretFields(root, RedactionTarget.APIS, null, null, true);
    String redacted = out.get("ysql_hba_conf_csv").asText();
    assertFalse(redacted.contains("myRealSecret"));
    assertTrue(redacted.contains("ldapbindpasswd=\"\"" + SECRET_REPLACEMENT + "\"\""));
    assertFalse(
        "Corrupted double-redaction fragment",
        redacted.contains("REDACTED\"REDACTED") || redacted.contains("REDACTED\"REDACTED\"\""));

    ObjectNode again = mapper.createObjectNode();
    again.put("ysql_hba_conf_csv", redacted);
    JsonNode out2 =
        RedactingService.filterSecretFields(again, RedactionTarget.APIS, null, null, true);
    String secondPass = out2.get("ysql_hba_conf_csv").asText();
    assertTrue(secondPass.contains("ldapbindpasswd=\"\"" + SECRET_REPLACEMENT + "\"\""));
    assertFalse(secondPass.contains("REDACTED\"REDACTED"));
  }

  @Test
  public void testPrivateKeyObfuscation() {
    JsonNode formData =
        new ObjectMapper()
            .createObjectNode()
            .put("certStart", "1658833887000")
            .put("customServerCertData.serverCertContent", "...")
            .put("certType", "CustomServerCert")
            .put("customServerCertData.serverKeyContent", "to-be-redacted")
            .put("certContent", "...")
            .put("certExpiry", "1690369886000")
            .put("label", "b4hmtemimzdr5eslzbv2kxz6z4-fbLbNlu8");
    JsonNode redacted =
        RedactingService.filterSecretFields(formData, RedactionTarget.LOGS, null, null, true);
    assertEquals(
        SECRET_REPLACEMENT, redacted.get("customServerCertData.serverKeyContent").asText());
    assertEquals(SECRET_REPLACEMENT, redacted.get("certContent").asText());
  }

  @Test
  public void testDoubleEscapedJsonRedaction() {
    String doubleEscapedJson =
        "\"universeDetailsJson\":\"{\\\"tserverGFlags\\\":{\\\"ycql_ldap_bind_passwd\\\":\\\"password321\\\",\\\"ysql_hba_conf_csv\\\":\\\"\\\\\\\"ldapbinddn=admint\\\\\\\",\\\\\\\"ldapbindpasswd=REDACTED\\\\\\\",\\\\\\\"ldapBindPassword=REDACTED\\\\\\\"\\\"}}\"";

    String redacted = RedactingService.redactSensitiveInfoInString(doubleEscapedJson);

    assertNotNull(redacted);
    assertTrue(redacted.length() > 0);
    assertFalse(redacted.contains("password321"));
    assertFalse(redacted.contains("secret123"));
    assertTrue(redacted.contains("ycql_ldap_bind_passwd"));
    assertTrue(redacted.contains("REDACTED"));
  }

  @Test
  public void testAllLdapPasswordRegexPatterns() {
    // Pattern 1: Escaped quotes within JSON strings (ysql_hba_conf_csv format)
    String escapedQuotesJson = "\"ysql_hba_conf_csv\":\"\\\"ldapbindpasswd=secret123\\\"\"";
    String redacted1 = RedactingService.redactSensitiveInfoInString(escapedQuotesJson);
    assertFalse(redacted1.contains("secret123"));
    assertTrue(redacted1.contains("REDACTED"));

    // Pattern 2: JSON field format "pattern": "value"
    String jsonFieldFormat =
        "\"ycql_ldap_bind_passwd\":\"password1\",\"ldapbindpasswd\":\"password321\"";
    String redacted2 = RedactingService.redactSensitiveInfoInString(jsonFieldFormat);
    assertFalse(redacted2.contains("password1"));
    assertFalse(redacted2.contains("password321"));
    assertTrue(redacted2.contains("REDACTED"));

    // JSON string values may contain escaped quotes (\"); [^"]+ used to stop early and leak tails.
    String jsonWithEscapedQuotesInPassword =
        "\"ycql_ldap_bind_passwd\":\"h*Y(^979hAB%$|~\\\"\\\"abc\\\"\\\"`P-=/.,;\","
            + "\"other\":\"x\"";
    String redactedEscapedInJson =
        RedactingService.redactSensitiveInfoInString(jsonWithEscapedQuotesInPassword);
    assertFalse(redactedEscapedInJson.contains("979hAB"));
    assertFalse(redactedEscapedInJson.contains("abc"));
    assertTrue(redactedEscapedInJson.contains("\"ycql_ldap_bind_passwd\":\"REDACTED\""));

    // Pattern 2a: Double-escaped JSON format within stringified JSON
    String doubleEscapedFormat =
        "\"universeDetailsJson\":\"{\\\"tserverGFlags\\\":{\\\"ycql_ldap_bind_passwd\\\":\\\"testpass\\\"}}\"";
    String redacted2a = RedactingService.redactSensitiveInfoInString(doubleEscapedFormat);
    assertFalse(redacted2a.contains("testpass"));
    assertTrue(redacted2a.contains("REDACTED"));

    // Pattern 2b: JSON field format "pattern": value (without quotes)
    String jsonFieldNoQuotes = "\"ycql_ldap_bind_passwd\":12345,\"ldapbindpasswd\":67890}";
    String redacted2b = RedactingService.redactSensitiveInfoInString(jsonFieldNoQuotes);
    assertFalse(redacted2b.contains("12345"));
    assertFalse(redacted2b.contains("67890"));
    assertTrue(redacted2b.contains("REDACTED"));

    // Pattern 3: Regular quotes within CSV strings
    String csvFormat = "\"ldapbindpasswd=pass123\"";
    String redacted3 = RedactingService.redactSensitiveInfoInString(csvFormat);
    assertFalse(redacted3.contains("pass123"));
    assertTrue(redacted3.contains("REDACTED"));

    // Pattern 4: Unquoted values (standalone)
    String unquotedFormat = "ldapbindpasswd=standalone123";
    String redacted4 = RedactingService.redactSensitiveInfoInString(unquotedFormat);
    assertFalse(redacted4.contains("standalone123"));
    assertTrue(redacted4.contains("REDACTED"));

    // Pattern 5: Conf file format (pattern=value)
    String confFormat = "ycql_ldap_bind_passwd=confpass123\nldapbindpasswd=confpass456";
    String redacted5 = RedactingService.redactSensitiveInfoInString(confFormat);
    assertFalse(redacted5.contains("confpass123"));
    assertFalse(redacted5.contains("confpass456"));
    assertTrue(redacted5.contains("REDACTED"));

    // Pattern 6: Quoted format (pattern="value")
    String quotedFormat =
        "ycql_ldap_bind_passwd=\"quotedpass123\"\nldapbindpasswd=\"quotedpass456\"";
    String redacted6 = RedactingService.redactSensitiveInfoInString(quotedFormat);
    assertFalse(redacted6.contains("quotedpass123"));
    assertFalse(redacted6.contains("quotedpass456"));
    assertTrue(redacted6.contains("REDACTED"));

    // Pattern 7: CLI flag format (--pattern, value)
    String cliFlagFormat = "--ycql_ldap_bind_passwd, secret456 --some_other_flag, 123";
    String cliFlagFormat_1 = "'--ycql_ldap_bind_passwd', 'secret456', '--some_other_flag', '123'";
    String redacted7 = RedactingService.redactSensitiveInfoInString(cliFlagFormat);
    String redacted7_1 = RedactingService.redactSensitiveInfoInString(cliFlagFormat_1);
    assertFalse(redacted7.contains("secret456"));
    assertFalse(redacted7_1.contains("secret456"));
    assertTrue(redacted7.contains("REDACTED"));
    assertTrue(redacted7_1.contains("REDACTED"));
    assertTrue(redacted7.contains("--ycql_ldap_bind_passwd, REDACTED"));
    assertTrue(redacted7.contains("--some_other_flag, 123"));
    assertTrue(redacted7_1.contains("'--ycql_ldap_bind_passwd', REDACTED"));
    assertTrue(redacted7_1.contains("'--some_other_flag', '123'"));

    // CLI value may contain commas, '=', '`', ';' — must not stop at first comma.
    String cliFlagWithCommaInPassword =
        "--ycql_ldap_bind_passwd, h*Y(^979hAB%$|~`P-=/.,;, --webserver_port, 9000";
    String redactedCommaPwd =
        RedactingService.redactSensitiveInfoInString(cliFlagWithCommaInPassword);
    assertFalse(redactedCommaPwd.contains("h*Y(^979"));
    assertFalse(redactedCommaPwd.contains("979hAB"));
    assertTrue(redactedCommaPwd.contains("--ycql_ldap_bind_passwd, REDACTED"));
    assertTrue(redactedCommaPwd.contains("--webserver_port, 9000"));

    // Comma-separated gflags line (not --flag, value): password may contain "" and commas; do not
    // stop at the first " or comma.
    String commaSeparatedGflags =
        "rpc_throttle_threshold_bytes=1048569,"
            + " ycql_ldap_bind_passwd=h*Y(^979hAB%$|~\"\"abc\"\"`P-=/.,;, webserver_port=9000";
    String redactedGflagLine = RedactingService.redactSensitiveInfoInString(commaSeparatedGflags);
    assertFalse(redactedGflagLine.contains("979hAB"));
    assertFalse(redactedGflagLine.contains("\"\"abc\"\""));
    assertTrue(redactedGflagLine.contains("ycql_ldap_bind_passwd=REDACTED"));
    assertTrue(redactedGflagLine.contains("webserver_port=9000"));

    String commaSeparatedNoSpaceAfterComma =
        "ycql_ldap_bind_passwd=secret,with,commas,webserver_port=9000";
    String redactedNoSpace =
        RedactingService.redactSensitiveInfoInString(commaSeparatedNoSpaceAfterComma);
    assertFalse(redactedNoSpace.contains("secret,with,commas"));
    assertTrue(redactedNoSpace.contains("ycql_ldap_bind_passwd=REDACTED"));
    assertTrue(redactedNoSpace.contains("webserver_port=9000"));

    // Pattern 8: ysql_hba_conf_csv with CSV double-quote escaping (real-world UI input)
    // This tests the exact format: ldapbinddn=""value"" ldapbindpasswd=password
    // ldapbasedn=""value""
    String csvDoubleQuoteEscaped =
        "\"host all all 0.0.0.0/0 ldap ldapserver=ldap.example.com ldapport=389 "
            + "ldapbinddn=\"\"cn=admin,dc=example,dc=com\"\" "
            + "ldapbindpasswd=MyPassword123 "
            + "ldapbasedn=\"\"dc=example,dc=com\"\" ldapsearchattribute=uid\"";
    String redacted8 = RedactingService.redactSensitiveInfoInString(csvDoubleQuoteEscaped);
    // Free text has nothing to tell where the password ends, so the rest of the line goes too.
    assertEquals(
        csvDoubleQuoteEscaped.substring(0, csvDoubleQuoteEscaped.indexOf("MyPassword123"))
            + SECRET_REPLACEMENT,
        redacted8);
    // A gflag line is redacted like the gflag value.
    String gflagLine = "--ysql_hba_conf_csv=" + csvDoubleQuoteEscaped;
    assertEquals(
        gflagLine.replace("MyPassword123", SECRET_REPLACEMENT),
        RedactingService.redactSensitiveInfoInString(gflagLine));
  }

  @Test
  public void testSupportBundleUniverseDetailsJsonRedaction() {
    String universeDetailsJson =
        "{\"tserverGFlags\":{\"ycql_ldap_bind_passwd\":\"password1\",\"ysql_hba_conf_csv\":\"\\\"ldapbinddn=admint\\\",\\\"ldapbindpasswd=REDACTED\\\",\\\"ldapBindPassword=REDACTED\\\"\"}}";

    String jsonWithUniverseDetails =
        "\"universeDetailsJson\":\"" + universeDetailsJson.replace("\"", "\\\"") + "\"";
    String redacted = RedactingService.redactSensitiveInfoInString(jsonWithUniverseDetails);

    assertFalse(redacted.contains("password1"));
    assertFalse(redacted.contains("secret123"));
    assertTrue(redacted.contains("REDACTED"));
    assertTrue(redacted.contains("ycql_ldap_bind_passwd"));

    String redactedDirect = RedactingService.redactSensitiveInfoInString(universeDetailsJson);
    assertFalse(redactedDirect.contains("password1"));
    assertTrue(redactedDirect.contains("REDACTED"));
  }

  @Test
  public void testMixedContentRedaction() {
    String mixedContent =
        "{\"config\":\"ldapbindpasswd=mixed123\",\"gflags\":{\"ycql_ldap_bind_passwd\":\"mixed456\"}}";

    String redacted = RedactingService.redactSensitiveInfoInString(mixedContent);

    assertFalse(redacted.contains("mixed123"));
    assertFalse(redacted.contains("mixed456"));
    assertTrue(redacted.contains("REDACTED"));
  }

  @Test
  public void testLdapBindPasswdDoubleDoubleQuotesInYsqlHbaConfCsv() {
    // PostgreSQL hba / ysql_hba_conf_csv often wraps LDAP attribute values as ""..."" .
    String hbaCsv =
        "host all all 0.0.0.0/0 ldap ldapserver=server.server.com ldapbasedn=\"\"OU=TRY,DC=try\""
            + " ldapbinddn=\"\"CN=user,OU=TRY,DC=try\"\""
            + " ldapbindpasswd=\"\")L=1AW*&@|~]))\"\""
            + " ldapsearchattribute=\"\"all\"\" ldaptls=0";
    String redacted = RedactingService.redactSensitiveInfoInString(hbaCsv);
    assertFalse(redacted.contains(")L=1AW*&@|~]))"));
    assertTrue(redacted.endsWith(" ldapbindpasswd=" + SECRET_REPLACEMENT));
    assertTrue(redacted.contains("OU=TRY")); // non-secret doubled-quote fields unchanged
  }

  /** Password with embedded quotes encoded as doubled CSV. */
  @Test
  public void testLdapBindPasswdWithEmbeddedQuotesDoubledCsv() {
    // Logical password: p"a"ss; hba encodes each " as ""
    String hba =
        "host all all 0.0.0.0/0 ldap ldapbindpasswd=\"\"p\"\"a\"\"ss\"\" ldapsearchattribute=x";
    String redacted = RedactingService.redactSensitiveInfoInString(hba);
    assertEquals("host all all 0.0.0.0/0 ldap ldapbindpasswd=" + SECRET_REPLACEMENT, redacted);
  }

  @Test
  public void testLdapBindPasswdSingleQuotedWithCsvEscapedQuotes() {
    // Logical password p"a"ss between one pair of outer double quotes
    String hba = "host all all 0.0.0.0/0 ldap ldapbindpasswd=\"p\"\"a\"\"ss\" ldapport=636";
    String redacted = RedactingService.redactSensitiveInfoInString(hba);
    assertEquals("host all all 0.0.0.0/0 ldap ldapbindpasswd=" + SECRET_REPLACEMENT, redacted);
  }

  @Test
  public void testLdapBindPasswdUnquotedWithCommasAndTrailingQuoteChars() {
    String pwd = "h*Y(^979hAB%$|~abc`P-=/.,;'";
    String hba =
        "host all all 0.0.0.0/0 ldap ldapserver=server.server.com ldapbinddn=\"\"CN=u\"\" "
            + "ldapbindpasswd="
            + pwd
            + " ldapsearchattribute=\"\"all\"\" ldaptls=0";
    String redacted = RedactingService.redactSensitiveInfoInString(hba);
    assertEquals(
        "host all all 0.0.0.0/0 ldap ldapserver=server.server.com ldapbinddn=\"\"CN=u\"\" "
            + "ldapbindpasswd="
            + SECRET_REPLACEMENT,
        redacted);
  }

  /** Comma in unquoted password must not eat the next record (hostssl, hostnossl, ...). */
  @Test
  public void testLdapBindPasswdUnquotedCommaThenHostsslRecordBoundary() {
    String pwd = "a,b";
    String hba =
        "host all all 0.0.0.0/0 ldap ldapbindpasswd=" + pwd + ",hostssl all all 127.0.0.1/32 trust";
    // The comma splits the CSV field, and b becomes a line of its own that isn't a rule.
    assertEquals(
        "host all all 0.0.0.0/0 ldap ldapbindpasswd=REDACTED,REDACTED,"
            + "hostssl all all 127.0.0.1/32 trust",
        RedactingService.redactAllLdapBindPasswdHbaFormattedValues(hba));
  }

  @Test
  public void testLdapBindPasswdEscapedDoubleDoubleQuotes() {
    // As it appears inside a JSON string (one backslash before each quote).
    String jsonEscaped =
        "host all yugabyte all ldap ldapbindpasswd=\\\"\\\"secretPwd123\\\"\\\" ldaptls=0";
    String redacted = RedactingService.redactSensitiveInfoInString(jsonEscaped);
    assertEquals("host all yugabyte all ldap ldapbindpasswd=" + SECRET_REPLACEMENT, redacted);
  }

  @Test
  public void testLdapBindPasswdDeepEscapedDoubleDoubleQuotes() {
    // Nested JSON: each \" from the inner string becomes \\\" in the outer string.
    String deep =
        "e,DC=two,DC=three ldapbindpasswd=\\\\\"\\\\\"nestedSecret\\\\\"\\\\\" ldapport=696";
    String redacted = RedactingService.redactSensitiveInfoInString(deep);
    assertEquals("e,DC=two,DC=three ldapbindpasswd=" + SECRET_REPLACEMENT, redacted);
  }

  /** JSON is redacted as a tree, so it stays valid and only the password is hidden. */
  @Test
  public void testRedactLdapInJsonEscapedDoubleQuotesStillParses() {
    String json =
        "{\"clusters\":[{\"userIntent\":{\"tserverGFlags\":{\"ysql_hba_conf_csv\":\"host all"
            + " ldapbindpasswd=\\\"\\\"secret123\\\"\\\"\"}}}]}";
    JsonNode redacted = RedactingService.redactSensitiveGFlagFields(Json.parse(json));
    assertEquals(
        "host all ldapbindpasswd=\"\"" + SECRET_REPLACEMENT + "\"\"",
        redacted.at("/clusters/0/userIntent/tserverGFlags/ysql_hba_conf_csv").asText());
  }

  /** Deep JSON escaping of doubled-csv hba inside ysql_hba_conf_csv still redacts and parses. */
  @Test
  public void testRedactLdapDoubleEmbeddedInJsonStringStillParses() {
    String innerEscapedPair = "\\" + "\"" + "\\" + "\"";
    String hbaValue =
        "local trust,ldapbindpasswd="
            + innerEscapedPair
            + ")L=1AW*&@|~]))"
            + innerEscapedPair
            + " ldapsearchattribute=x";
    StringBuilder json = new StringBuilder("{\"ysql_hba_conf_csv\":\"");
    for (char c : hbaValue.toCharArray()) {
      if (c == '\\') {
        json.append("\\\\");
      } else if (c == '"') {
        json.append("\\\"");
      } else {
        json.append(c);
      }
    }
    json.append("\"}");
    String jsonStr = json.toString();

    JsonNode redacted = RedactingService.redactSensitiveGFlagFields(Json.parse(jsonStr));
    assertEquals(
        "local trust,ldapbindpasswd=" + SECRET_REPLACEMENT + " ldapsearchattribute=x",
        redacted.get("ysql_hba_conf_csv").asText());
  }

  /**
   * Passwords containing literal double-quote characters must be fully redacted even when the field
   * appears in conf-file format (key=value, no surrounding JSON quotes).
   */
  /**
   * In CLI command-array logging ([--flag=val, --flag=val, ...]) the next item starts with "--",
   * not an identifier. Without a ", --" stop the scanner consumes all subsequent flags.
   */
  @Test
  public void testYcqlLdapBindPasswdInCliArrayFormatDoesNotConsumeNextFlags() {
    // Simulates: [..., --ycql_ldap_bind_passwd=secret, --webserver_port=9000, ...]
    String cliArray =
        "[--cql_proxy_bind_address=10.0.0.1:9042, "
            + "--ycql_ldap_bind_passwd=h*Y(^979hAB%$|~\"abc\"`P-=/.,;'123, "
            + "--webserver_port=9000, "
            + "--ysql_hba_conf_csv=local all yugabyte trust]";
    String redacted = RedactingService.redactSensitiveInfoInString(cliArray);
    assertFalse("Password must be fully redacted", redacted.contains("979hAB"));
    assertFalse(redacted.contains("abc"));
    assertTrue(redacted.contains(SECRET_REPLACEMENT));
    // Subsequent flags must NOT be consumed into the redacted value.
    assertTrue("webserver_port must survive", redacted.contains("--webserver_port=9000"));
    assertTrue(
        "ysql_hba_conf_csv must survive", redacted.contains("--ysql_hba_conf_csv=local all"));
  }

  @Test
  public void testSensitiveFlagRejectionValueRedacted() {
    // yb-tserver --version output: gflags prints the raw value of a flag it rejects.
    String output =
        "E1215 11:25:45.414842 11482 common_flags.cc:249] Invalid value '11' for flag"
            + " 'rpc_throttle_threshold_bytes': Must be at least 16\n"
            + "ERROR: failed validation of new value 's3cr'et' for flag 'ycql_ldap_bind_passwd'\n"
            + "ERROR: illegal value 'p4ss' specified for string flag 'ycql-ldap-bind-passwd'\n"
            + "ERROR: failed validation of new value '11' for flag"
            + " 'rpc_throttle_threshold_bytes'\n";
    String redacted = RedactingService.redactSensitiveInfoInString(output);
    assertEquals(
        "E1215 11:25:45.414842 11482 common_flags.cc:249] Invalid value '11' for flag"
            + " 'rpc_throttle_threshold_bytes': Must be at least 16\n"
            + "ERROR: failed validation of new value 'REDACTED' for flag 'ycql_ldap_bind_passwd'\n"
            + "ERROR: illegal value 'REDACTED' specified for string flag 'ycql-ldap-bind-passwd'\n"
            + "ERROR: failed validation of new value '11' for flag"
            + " 'rpc_throttle_threshold_bytes'\n",
        redacted);
  }

  @Test
  public void testFlagRejectionRedactionCoversTextBeforeSensitiveRejection() {
    // Summarized output joins lines, so a non-sensitive rejection can precede the sensitive one.
    String summary =
        "ERROR: failed validation of new value '11' for flag 'rpc_throttle_threshold_bytes'"
            + " ERROR: failed validation of new value 'secret' for flag 'ycql_ldap_bind_passwd'";
    String redacted = RedactingService.redactSensitiveInfoInString(summary);
    assertFalse(redacted.contains("secret"));
    assertEquals(
        "ERROR: failed validation of new value 'REDACTED' for flag 'ycql_ldap_bind_passwd'",
        redacted);
  }

  @Test
  public void testYcqlLdapBindPasswdWithEmbeddedQuotesInConfFormat() {
    // Password with embedded " chars in conf-file format (as seen in server logs).
    String confLine =
        "rpc_bind_addresses=10.0.0.1:9100,"
            + " ycql_ldap_bind_passwd=h*Y(^979hAB%$|~\"abc\"`P-=/.,;'123, webserver_port=9000";
    String redacted = RedactingService.redactSensitiveInfoInString(confLine);
    assertFalse("Password with embedded quotes must be fully redacted", redacted.contains("abc"));
    assertFalse(redacted.contains("979hAB"));
    assertTrue(redacted.contains(SECRET_REPLACEMENT));
    assertTrue(redacted.contains("rpc_bind_addresses=10.0.0.1:9100"));
    assertTrue(redacted.contains("webserver_port=9000"));

    // Same password at end of string (no trailing comma).
    String confLineEnd = "ycql_ldap_bind_passwd=h*Y(^979hAB%$|~\"abc\"`P-=/.,;'123";
    String redactedEnd = RedactingService.redactSensitiveInfoInString(confLineEnd);
    assertFalse(redactedEnd.contains("abc"));
    assertTrue(redactedEnd.contains(SECRET_REPLACEMENT));

    // JSON key-value form must still redact correctly (regression guard).
    String jsonForm = "{\"ycql_ldap_bind_passwd\":\"simplepass\"}";
    String redactedJson = RedactingService.redactSensitiveInfoInString(jsonForm);
    assertFalse(redactedJson.contains("simplepass"));
    assertTrue(redactedJson.contains(SECRET_REPLACEMENT));
  }

  @Test
  public void testEdgeCasesAndBoundaries() {
    // Test edge cases and boundary conditions

    // Empty strings
    String empty = "";
    String redactedEmpty = RedactingService.redactSensitiveInfoInString(empty);
    assertEquals(empty, redactedEmpty);

    // Strings with no LDAP passwords
    String noLdap = "{\"name\":\"test\",\"value\":123}";
    String redactedNoLdap = RedactingService.redactSensitiveInfoInString(noLdap);
    assertEquals(noLdap, redactedNoLdap);

    // Free text can't tell an option name from a longer word, so any ldapbindpasswd counts.
    String partialMatch = "ldapbindpasswd_partial=value";
    String redactedPartial = RedactingService.redactSensitiveInfoInString(partialMatch);
    assertEquals("ldapbindpasswd" + SECRET_REPLACEMENT, redactedPartial);
  }

  @Test
  public void testJsonPathRedactionWithLdapPasswords() {
    // Test that JSONPath redaction works correctly with LDAP passwords
    ObjectNode jsonNode = mapper.createObjectNode();
    jsonNode.put("ycql_ldap_bind_passwd", "jsonpath123"); // Should be redacted by JSONPath
    jsonNode.put("config", "ldapbindpasswd=regex123"); // Should be redacted by regex

    JsonNode redacted =
        RedactingService.filterSecretFields(jsonNode, RedactionTarget.LOGS, null, null, true);

    assertNotNull(redacted);
    String redactedString = redacted.toString();
    assertFalse(redactedString.contains("jsonpath123"));
    assertFalse(redactedString.contains("regex123"));
    assertTrue(redactedString.contains("REDACTED"));
  }

  @Test
  public void testShellProcessHandlerLogsRedaction() {
    // Test that logs of the form (item={'key': 'ycql_ldap_bind_passwd', 'value': 'password'}) gets
    // redacted
    String logLineFromShell =
        "ok: [SERVER_ID] => (item={'key': 'ycql_ldap_bind_passwd', 'value': 'passw123'})";
    String redactedLogLine = RedactingService.redactSensitiveInfoInString(logLineFromShell);
    assertFalse(redactedLogLine.contains("passw123"));
    assertTrue(redactedLogLine.contains("REDACTED"));
  }

  private static final String YAML_OVERRIDES =
      "gflags:\n"
          + "  tserver:\n"
          + "    ycql_ldap_bind_passwd: plainSecret\n"
          + "      foldedSecret\n"
          + "    webserver_port: 9100\n"
          + "  master:\n"
          + "    ycql_ldap_bind_passwd: \"dq \\\"Secret\\\"\"\n"
          + "    ldapBindPassword: 'sq ''Secret'''\n"
          + "    ldapServiceAccountPassword: |\n"
          + "      blockSecret\n"
          + "      blockSecret2\n"
          + "    ysql_enable_auth: true\n"
          + "  - ycql_ldap_bind_passwd:\n"
          + "      nextLineSecret\n"
          + "    ysql_hba_conf_csv: \"host all all 0.0.0.0/0 ldap ldapbindpasswd=hbaSecret"
          + " ldapserver=ldap.example.com\"\n";

  private static final String YAML_OVERRIDES_REDACTED =
      "gflags:\n"
          + "  tserver:\n"
          + "    ycql_ldap_bind_passwd: "
          + SECRET_REPLACEMENT
          + "\n"
          + "    webserver_port: 9100\n"
          + "  master:\n"
          + "    ycql_ldap_bind_passwd: \""
          + SECRET_REPLACEMENT
          + "\"\n"
          + "    ldapBindPassword: '"
          + SECRET_REPLACEMENT
          + "'\n"
          + "    ldapServiceAccountPassword: "
          + SECRET_REPLACEMENT
          + "\n"
          + "    ysql_enable_auth: true\n"
          + "  - ycql_ldap_bind_passwd: "
          + SECRET_REPLACEMENT
          + "\n"
          + "    ysql_hba_conf_csv: \"host all all 0.0.0.0/0 ldap ldapbindpasswd="
          + SECRET_REPLACEMENT
          + "\n";

  @Test
  public void testRedactsYamlKeyValue() {
    assertEquals(
        YAML_OVERRIDES_REDACTED, RedactingService.redactSensitiveInfoInString(YAML_OVERRIDES));
    assertEquals(
        YAML_OVERRIDES_REDACTED,
        RedactingService.redactSensitiveInfoInString(YAML_OVERRIDES_REDACTED));
    // The backslash and n are part of the password, not a line break.
    assertEquals(
        "    ycql_ldap_bind_passwd: " + SECRET_REPLACEMENT,
        RedactingService.redactSensitiveInfoInString("    ycql_ldap_bind_passwd: before\\nafter"));
  }

  @Test(timeout = 10_000)
  public void testYamlRedactionStaysLinearWithManyValuesOnOneLine() {
    StringBuilder line = new StringBuilder();
    for (int i = 0; i < 40_000; i++) {
      line.append("ycql_ldap_bind_passwd: \"v\" ");
    }
    assertFalse(RedactingService.redactSensitiveInfoInString(line.toString()).contains("\"v\""));
  }

  @Test
  public void testLogsRedactionRedactsYamlOverridesInsideJson() {
    ObjectNode payload = Json.newObject();
    payload.put("universeOverrides", YAML_OVERRIDES);
    payload.putObject("azOverrides").put("az-1", "ycql_ldap_bind_passwd: azSecret");
    payload.put("upgradeOption", "Rolling");

    JsonNode redacted =
        RedactingService.filterSecretFields(payload, RedactionTarget.LOGS, null, null, false);

    assertFalse(redacted.has("_redactionParseError"));
    assertEquals(YAML_OVERRIDES_REDACTED, redacted.get("universeOverrides").asText());
    assertEquals(
        "ycql_ldap_bind_passwd: " + SECRET_REPLACEMENT,
        redacted.get("azOverrides").get("az-1").asText());
    assertEquals("Rolling", redacted.get("upgradeOption").asText());
  }

  @Test
  public void testAuditAdditionalDetailsGflagsRedaction() {
    // Test redaction of sensitive gflags in audit additionalDetails section
    // This is the structure returned by the audit API for GFlags upgrade tasks
    ObjectNode auditEntry = mapper.createObjectNode();
    ObjectNode additionalDetails = mapper.createObjectNode();
    ObjectNode gflags = mapper.createObjectNode();

    // Create tserver gflags array with sensitive flag
    ObjectNode sensitiveFlag = mapper.createObjectNode();
    sensitiveFlag.put("name", "ycql_ldap_bind_passwd");
    sensitiveFlag.putNull("old");
    sensitiveFlag.put("new", "test1231");
    sensitiveFlag.put("default", "");

    ObjectNode normalFlag = mapper.createObjectNode();
    normalFlag.put("name", "some_normal_flag");
    normalFlag.put("old", "oldvalue");
    normalFlag.put("new", "newvalue");
    normalFlag.put("default", "defaultvalue");

    gflags.putArray("tserver").add(sensitiveFlag).add(normalFlag);
    gflags.putArray("master");
    additionalDetails.set("gflags", gflags);

    ObjectNode readonlyGflags = mapper.createObjectNode();
    ObjectNode readonlySensitive = mapper.createObjectNode();
    readonlySensitive.put("name", "ycql_ldap_bind_passwd");
    readonlySensitive.putNull("old");
    readonlySensitive.put("new", "readonly-secret");
    readonlySensitive.put("default", "");
    ObjectNode readonlyNormal = mapper.createObjectNode();
    readonlyNormal.put("name", "rpc_throttle_threshold_bytes");
    readonlyNormal.putNull("old");
    readonlyNormal.put("new", "1048569");
    readonlyNormal.put("default", "1048576");
    readonlyGflags.putArray("tserver").add(readonlySensitive).add(readonlyNormal);
    readonlyGflags.putArray("master");
    additionalDetails.set("readonly_cluster_gflags", readonlyGflags);

    auditEntry.set("additionalDetails", additionalDetails);

    // Test single audit entry (non-array case)
    JsonNode redacted = RedactingService.redactAuditAdditionalDetails(auditEntry, null, null);

    // Verify the sensitive flag values are redacted
    JsonNode redactedTserverFlags = redacted.get("additionalDetails").get("gflags").get("tserver");
    JsonNode redactedSensitiveFlag = redactedTserverFlags.get(0);
    assertEquals("ycql_ldap_bind_passwd", redactedSensitiveFlag.get("name").asText());
    assertEquals(SECRET_REPLACEMENT, redactedSensitiveFlag.get("new").asText());
    // null values should remain null (not be redacted)
    assertTrue(redactedSensitiveFlag.get("old").isNull());
    // Empty string should NOT be redacted (it means "no value", not a hidden secret)
    assertEquals("", redactedSensitiveFlag.get("default").asText());

    // Verify the normal flag values are NOT redacted
    JsonNode redactedNormalFlag = redactedTserverFlags.get(1);
    assertEquals("some_normal_flag", redactedNormalFlag.get("name").asText());
    assertEquals("oldvalue", redactedNormalFlag.get("old").asText());
    assertEquals("newvalue", redactedNormalFlag.get("new").asText());
    assertEquals("defaultvalue", redactedNormalFlag.get("default").asText());

    JsonNode redactedReadonly =
        redacted.get("additionalDetails").get("readonly_cluster_gflags").get("tserver");
    assertEquals(SECRET_REPLACEMENT, redactedReadonly.get(0).get("new").asText());
    assertEquals("1048569", redactedReadonly.get(1).get("new").asText());
  }

  @Test
  public void testAuditAdditionalDetailsGflagsRedactionArray() {
    // Test redaction when input is an array of audit entries
    ObjectNode auditEntry1 = mapper.createObjectNode();
    ObjectNode additionalDetails1 = mapper.createObjectNode();
    ObjectNode gflags1 = mapper.createObjectNode();

    ObjectNode sensitiveFlag1 = mapper.createObjectNode();
    sensitiveFlag1.put("name", "ycql_ldap_bind_passwd");
    sensitiveFlag1.put("old", "oldpassword");
    sensitiveFlag1.put("new", "newpassword");
    gflags1.putArray("tserver").add(sensitiveFlag1);
    additionalDetails1.set("gflags", gflags1);
    auditEntry1.set("additionalDetails", additionalDetails1);

    // Create array of audit entries
    JsonNode auditArray = mapper.createArrayNode().add(auditEntry1);

    JsonNode redacted = RedactingService.redactAuditAdditionalDetails(auditArray, null, null);

    // Verify the sensitive flag values are redacted
    JsonNode redactedEntry = redacted.get(0);
    JsonNode redactedFlag =
        redactedEntry.get("additionalDetails").get("gflags").get("tserver").get(0);
    assertEquals("ycql_ldap_bind_passwd", redactedFlag.get("name").asText());
    assertEquals(SECRET_REPLACEMENT, redactedFlag.get("old").asText());
    assertEquals(SECRET_REPLACEMENT, redactedFlag.get("new").asText());
  }

  @Test
  public void testFilterSecretFieldsForLogsRedactsBareAuditGFlagChanges() {
    ObjectNode details = Json.newObject();
    ArrayNode tserver = details.putObject("gflags").putArray("tserver");
    tserver
        .addObject()
        .put("name", "ycql_ldap_bind_passwd")
        .put("old", "oldSecret")
        .put("new", "newSecret")
        .put("default", "defaultSecret");
    tserver
        .addObject()
        .put("name", "ysql_hba_conf_csv")
        .put("old", "host all all 0.0.0.0/0 ldap ldapbindpasswd=oldHba ldaptls=0")
        .put("new", "host all all 0.0.0.0/0 ldap ldapbindpasswd=newHba ldaptls=0");
    tserver.addObject().put("name", "webserver_port").put("old", "9000").put("new", "9100");
    details
        .putObject("readonly_cluster_gflags")
        .putArray("master")
        .addObject()
        .put("name", "ycql_ldap_bind_passwd")
        .putNull("old")
        .put("new", "readReplicaSecret");
    ObjectNode original = details.deepCopy();

    JsonNode redacted =
        RedactingService.filterSecretFields(details, RedactionTarget.LOGS, null, null, true);

    assertEquals(original, details);
    JsonNode ycql = redacted.get("gflags").get("tserver").get(0);
    assertEquals(SECRET_REPLACEMENT, ycql.get("old").asText());
    assertEquals(SECRET_REPLACEMENT, ycql.get("new").asText());
    assertEquals(SECRET_REPLACEMENT, ycql.get("default").asText());
    JsonNode hba = redacted.get("gflags").get("tserver").get(1);
    assertEquals(
        "host all all 0.0.0.0/0 ldap ldapbindpasswd=" + SECRET_REPLACEMENT + " ldaptls=0",
        hba.get("old").asText());
    assertEquals(
        "host all all 0.0.0.0/0 ldap ldapbindpasswd=" + SECRET_REPLACEMENT + " ldaptls=0",
        hba.get("new").asText());
    assertEquals(
        original.get("gflags").get("tserver").get(2), redacted.get("gflags").get("tserver").get(2));
    JsonNode readReplicaYcql = redacted.get("readonly_cluster_gflags").get("master").get(0);
    assertTrue(readReplicaYcql.get("old").isNull());
    assertEquals(SECRET_REPLACEMENT, readReplicaYcql.get("new").asText());
  }

  @Test
  public void testFilterSecretFieldsForLogsReplacesFallbackNamingLdapGFlag() {
    for (String name :
        List.of(
            "ycql_ldap_bind_passwd",
            "ysql_hba_conf_csv",
            "ycql-ldap-bind-passwd",
            "ysql-hba-conf-csv")) {
      ObjectNode fallback =
          Json.newObject()
              .put("_redactionParseError", true)
              .put(
                  "_redactedPayload",
                  "{\"gflags\":{\"tserver\":[{\"name\":\"" + name + "\",\"old\":\"secret\"");
      assertEquals(
          SECRET_REPLACEMENT,
          RedactingService.filterSecretFields(fallback, RedactionTarget.LOGS, null, null, true)
              .get("_redactedPayload")
              .asText());
    }

    ObjectNode otherFallback =
        Json.newObject()
            .put("_redactionParseError", true)
            .put("_redactedPayload", "{\"gflags\":{\"tserver\":[{\"name\":\"webserver_port\"");
    assertEquals(
        otherFallback,
        RedactingService.filterSecretFields(otherFallback, RedactionTarget.LOGS, null, null, true));
  }

  /** gflags reads a dash in a flag name as an underscore, so these name the same secrets. */
  @Test
  public void testSensitiveGFlagNamesWithDashes() {
    String hba = "host all all 0.0.0.0/0 ldap ldapbindpasswd=dummy-hba-pw ldaptls=0";
    String redactedHba =
        "host all all 0.0.0.0/0 ldap ldapbindpasswd=" + SECRET_REPLACEMENT + " ldaptls=0";

    ObjectNode gflags =
        Json.newObject()
            .put("ycql-ldap-bind-passwd", "dummy-ycql-pw")
            .put("ycql_ldap-bind_passwd", "dummy-mixed-pw")
            .put("ysql-hba-conf-csv", hba)
            .put("webserver-port", "9000");
    ObjectNode details = Json.newObject();
    ArrayNode changes = details.putObject("gflags").putArray("tserver");
    changes.addObject().put("name", "ycql-ldap-bind-passwd").put("new", "dummy-ycql-pw");
    changes.addObject().put("name", "ysql-hba-conf-csv").put("new", hba);
    changes.addObject().put("name", "webserver-port").put("new", "9000");
    for (RedactionTarget target : List.of(RedactionTarget.APIS, RedactionTarget.LOGS)) {
      JsonNode redacted = RedactingService.filterSecretFields(gflags, target, null, null, true);
      assertEquals(
          target.name(), SECRET_REPLACEMENT, redacted.get("ycql-ldap-bind-passwd").asText());
      assertEquals(
          target.name(), SECRET_REPLACEMENT, redacted.get("ycql_ldap-bind_passwd").asText());
      assertEquals(target.name(), redactedHba, redacted.get("ysql-hba-conf-csv").asText());
      assertEquals(target.name(), "9000", redacted.get("webserver-port").asText());

      JsonNode redactedChanges =
          RedactingService.filterSecretFields(details, target, null, null, true)
              .get("gflags")
              .get("tserver");
      assertEquals(target.name(), SECRET_REPLACEMENT, redactedChanges.get(0).get("new").asText());
      assertEquals(target.name(), redactedHba, redactedChanges.get(1).get("new").asText());
      assertEquals(target.name(), "9000", redactedChanges.get(2).get("new").asText());
    }

    assertEquals(
        Map.of(
            "ycql-ldap-bind-passwd", SECRET_REPLACEMENT,
            "ysql-hba-conf-csv", redactedHba,
            "webserver-port", "9000"),
        RedactingService.redactGFlags(
            Map.of(
                "ycql-ldap-bind-passwd", "dummy-ycql-pw",
                "ysql-hba-conf-csv", hba,
                "webserver-port", "9000"),
            null,
            null));
    assertEquals(
        List.of(
            "yb-tserver",
            "--ycql_ldap-bind_passwd=" + SECRET_REPLACEMENT,
            "--ysql-hba-conf-csv=" + redactedHba),
        RedactingService.redactGFlagCommand(
            List.of(
                "yb-tserver",
                "--ycql_ldap-bind_passwd=dummy-ycql-pw",
                "--ysql-hba-conf-csv=" + hba),
            null,
            null));
    String text = "--ycql-ldap-bind-passwd=dummy-ycql-pw\n--webserver-port=9000";
    assertEquals(
        "--ycql-ldap-bind-passwd=" + SECRET_REPLACEMENT + "\n--webserver-port=9000",
        RedactingService.redactSensitiveInfoInString(text));
    assertEquals(
        "--ycql-ldap-bind-passwd=" + SECRET_REPLACEMENT + "\n--webserver-port=9000",
        RedactingService.redactShellProcessOutput(text, RedactionTarget.LOGS));
  }

  /**
   * A universe state transition delta holds a changed gflag's old and new values in an object. API
   * redaction redacts ldapbindpasswd in each, however ysql_hba_conf_csv is spelled.
   */
  @Test
  public void testHbaDeltaValuesForApisWithAnySpelling() {
    String oldHba = "host all all 0.0.0.0/0 ldap ldapbindpasswd=dummy-old-pw ldaptls=0";
    String newHba = "host all all 0.0.0.0/0 ldap ldapbindpasswd=dummy-new-pw ldaptls=1";
    for (String name : List.of("ysql_hba_conf_csv", "ysql-hba-conf-csv", "ysql_hba-conf_csv")) {
      ObjectNode delta = Json.newObject();
      delta
          .putObject("tserverGFlags")
          .putObject(name)
          .put("$oldValue", oldHba)
          .put("$newValue", newHba)
          .put("$deltaType", "REPLACE");
      JsonNode values =
          RedactingService.filterSecretFields(delta, RedactionTarget.APIS, null, null, true)
              .get("tserverGFlags")
              .get(name);
      assertEquals(
          name,
          "host all all 0.0.0.0/0 ldap ldapbindpasswd=" + SECRET_REPLACEMENT + " ldaptls=0",
          values.get("$oldValue").asText());
      assertEquals(
          name,
          "host all all 0.0.0.0/0 ldap ldapbindpasswd=" + SECRET_REPLACEMENT + " ldaptls=1",
          values.get("$newValue").asText());
      assertEquals(name, "REPLACE", values.get("$deltaType").asText());
    }
  }

  /** Text matches a gflag name spelled with any mix of dashes and underscores. */
  @Test
  public void testSensitiveGFlagMixedSpellingInText() {
    String text =
        "--ycql_ldap-bind_passwd=dummy-mixed-pw\n"
            + "--ycql-ldap_bind-passwd=\"dummy-quoted-pw\"\n"
            + "{\"ycql_ldap-bind_passwd\":\"dummy-json-pw\"}\n"
            + "ycql-ldap-bind_passwd: dummy-yaml-pw\n"
            + "--webserver-port=9000";
    String want =
        "--ycql_ldap-bind_passwd="
            + SECRET_REPLACEMENT
            + "\n--ycql-ldap_bind-passwd=\""
            + SECRET_REPLACEMENT
            + "\"\n{\"ycql_ldap-bind_passwd\":\""
            + SECRET_REPLACEMENT
            + "\"}\nycql-ldap-bind_passwd: "
            + SECRET_REPLACEMENT
            + "\n--webserver-port=9000";
    assertEquals(want, RedactingService.redactSensitiveInfoInString(text));
    assertEquals(want, RedactingService.redactShellProcessOutput(text, RedactionTarget.LOGS));
  }

  /** JSON held in a text value matches a gflag name in any spelling, as the tree around it does. */
  @Test
  public void testSensitiveGFlagMixedSpellingInJsonText() {
    ObjectNode payload =
        Json.newObject()
            .put(
                "details",
                "{\"ycql_ldap-bind_passwd\":\"dummy-mixed-pw\",\"webserver_port\":\"9000\"}");
    JsonNode embedded =
        Json.parse(
            RedactingService.filterSecretFields(payload, RedactionTarget.LOGS, null, null, true)
                .get("details")
                .asText());
    assertEquals(SECRET_REPLACEMENT, embedded.get("ycql_ldap-bind_passwd").asText());
    assertEquals("9000", embedded.get("webserver_port").asText());
  }

  /** Log redaction without a DB version knows a release's sensitive gflags by JSON path. */
  @Test
  public void testReleaseSensitiveGFlagPathsMatchDashedNames() {
    Set<JsonPath> before = Set.copyOf(RedactingService.SECRET_JSON_PATHS_LOGS);
    try {
      RedactingService.addSensitiveGFlagPathsForLogs(Set.of("$..release_secret_flag"));
      ObjectNode gflags =
          Json.newObject()
              .put("release_secret_flag", "dummy-pw")
              .put("release-secret-flag", "dummy-pw")
              .put("webserver-port", "9000");
      JsonNode redacted =
          RedactingService.filterSecretFields(gflags, RedactionTarget.LOGS, null, null, true);
      assertEquals(SECRET_REPLACEMENT, redacted.get("release_secret_flag").asText());
      assertEquals(SECRET_REPLACEMENT, redacted.get("release-secret-flag").asText());
      assertEquals("9000", redacted.get("webserver-port").asText());
    } finally {
      RedactingService.SECRET_JSON_PATHS_LOGS.retainAll(before);
    }
  }

  @Test
  public void testFilterSecretFieldsForLogsKeepsStringRedactedCopyOnFailure() {
    ObjectNode payload =
        Json.newObject()
            .put("note", "keep")
            .put(
                "ysql_hba_conf_csv", "host all all 0.0.0.0/0 ldap ldapbindpasswd=secret ldaptls=1");
    try (MockedStatic<HbaConfRedactor> redactor =
        Mockito.mockStatic(HbaConfRedactor.class, Mockito.CALLS_REAL_METHODS)) {
      redactor.when(() -> HbaConfRedactor.redact(anyString())).thenThrow(new RuntimeException());
      assertEquals(
          "{\"note\":\"keep\",\"ysql_hba_conf_csv\":\"host all all 0.0.0.0/0 ldap ldapbindpasswd="
              + SECRET_REPLACEMENT,
          RedactingService.filterSecretFields(payload, RedactionTarget.LOGS, null, null, true)
              .get("_redactedPayload")
              .asText());
    }
  }

  /** Verifies ldapbindpasswd redaction for various password shapes and API JSON responses. */
  @Test
  public void testLdapBindPasswdRedactVariousPasswordPatterns() {
    String[] doubledCsvPasswords = {
      "h*Y(^979hAB%$|~\"abc\"`P-=/.,;'",
      "Xv|k)=4#|Z{n1Q@rp",
      "cost$1\\2",
      "",
      "a",
      "weird\"pwd\"",
      "Two Word Secret",
      "\t",
      "\\\\",
      "密码🔐",
      "\"\"",
      "a,b,cd",
      "h*Y(^979hAB%$|~\"\"abc\"\"`P-=/.,;’",
      "line1\nline2",
    };

    for (String password : doubledCsvPasswords) {
      String encoded = "\"\"" + password.replace("\"", "\"\"") + "\"\"";
      String hba =
          "host all all 0.0.0.0/0 ldap ldapserver=s.example.com ldapbindpasswd="
              + encoded
              + " ldapport=389 ldaptls=0";

      String redacted = RedactingService.redactAllLdapBindPasswdHbaFormattedValues(hba);
      assertTrue(
          "redacted hba must contain placeholder: " + safePreview(password),
          redacted.contains(SECRET_REPLACEMENT));
    }

    // Unquoted hba (no spaces/commas that break the unquoted lexer in this line).
    String[] unquotedSafe = {"Xv|k)=4#|Z{n1Q@rp", "simpleAlnum9", "p\"q"};
    for (String password : unquotedSafe) {
      String hba = "host ldap ldapbindpasswd=" + password + " ldapport=1 ldaptls=0";
      String redacted = RedactingService.redactAllLdapBindPasswdHbaFormattedValues(hba);
      assertTrue(redacted.contains(SECRET_REPLACEMENT));
    }

    // API-shaped JSON: ysql_hba_conf_csv must redact and remain valid JSON.
    String tricky = doubledCsvPasswords[0];
    String encodedTricky = "\"\"" + tricky.replace("\"", "\"\"") + "\"\"";
    String hbaForJson =
        "host all all 0.0.0.0/0 ldap ldapbindpasswd=" + encodedTricky + " ldapport=1";
    ObjectNode root = mapper.createObjectNode();
    root.put("ysql_hba_conf_csv", hbaForJson);
    JsonNode out =
        RedactingService.filterSecretFields(root, RedactionTarget.APIS, null, null, true);
    String redactedCsv = out.get("ysql_hba_conf_csv").asText();
    assertFalse(redactedCsv.contains(tricky));
    assertTrue(redactedCsv.contains(SECRET_REPLACEMENT));
    root.put("ysql_hba_conf_csv", redactedCsv);
    Json.parse(root.toString());

    // ycql_ldap_bind_passwd in JSON (gflag-style) must redact without leaving secrets in the text.
    for (String pwd :
        new String[] {
          "h*Y(^979hAB%$|~\"abc\"`P-=/.,;'", "Xv|k)=4#|Z{n1Q@rp", "cost$1\\2",
        }) {
      ObjectNode gflagJson = mapper.createObjectNode();
      gflagJson.put("ycql_ldap_bind_passwd", pwd);
      gflagJson.put("webserver_port", "9000");
      String raw = gflagJson.toString();
      String redactedJson = RedactingService.redactSensitiveInfoInString(raw);
      assertFalse(
          "ycql JSON redaction leaked password: " + safePreview(pwd), redactedJson.contains(pwd));
      assertTrue(redactedJson.contains(SECRET_REPLACEMENT));
      assertTrue(redactedJson.contains("webserver_port"));
      Json.parse(redactedJson);
    }
  }

  /**
   * Passwords containing literal backslashes (e.g. cost$1\2) must be fully redacted. Previously the
   * scanner stopped at the backslash and left the tail of the password visible in logs.
   */
  @Test
  public void testYcqlLdapBindPasswdWithLiteralBackslashIsFullyRedacted() {
    // Conf-file / Combined-gflags format: key=value pairs separated by ", name=".
    String confLine =
        "cql_proxy_bind_address=10.0.0.1:9042, "
            + "ycql_ldap_bind_passwd=cost$1\\2secret, "
            + "webserver_port=9000";
    String redacted = RedactingService.redactSensitiveInfoInString(confLine);
    assertFalse(
        "Backslash-containing password must be fully redacted", redacted.contains("2secret"));
    assertFalse(redacted.contains("cost$1"));
    assertTrue(redacted.contains(SECRET_REPLACEMENT));
    assertTrue("Non-sensitive flags must survive", redacted.contains("webserver_port=9000"));

    // JSON gflag value with a backslash in the password.
    ObjectNode gflagJson = mapper.createObjectNode();
    gflagJson.put("ycql_ldap_bind_passwd", "cost$1\\2secret");
    gflagJson.put("webserver_port", "9000");
    String rawJson = gflagJson.toString();
    String redactedJson = RedactingService.redactSensitiveInfoInString(rawJson);
    assertFalse(redactedJson.contains("2secret"));
    assertFalse(redactedJson.contains("cost$1"));
    assertTrue(redactedJson.contains(SECRET_REPLACEMENT));
    assertTrue(redactedJson.contains("webserver_port"));
  }

  /**
   * Passwords that contain DN-component-like substrings (e.g. ",OU=x,DC=y") must be fully redacted.
   * Previously the scanner stopped at the first ",OU=" or ",DC=" (treating the 2-char identifier as
   * a key boundary) and leaked the rest of the password. The fix requires at least 3 chars before
   * "=" to count as a key boundary, excluding all standard 2-char DN component codes (OU, DC, CN,
   * etc.) while still stopping at real gflag names like "webserver_port". Note: ycql_ldap_bind_dn
   * itself benefits from the same fix at runtime when GFlagsValidation provides it as a sensitive
   * field; here we verify the scanner logic via ycql_ldap_bind_passwd.
   */
  @Test
  public void testPasswordContainingDnComponentsIsFullyRedacted() {
    // Simulate a password that looks like a Distinguished Name value with short name= segments.
    String dnPassword = "yugabyte123,OU=SA,OU=CROW,DC=try,DC=one,DC=two,DC=three";

    // Combined gflags conf format — scanner must cross every ",OU=" and ",DC=" without stopping.
    String confLine =
        "cql_proxy_bind_address=10.0.0.1:9042, "
            + "ycql_ldap_bind_passwd="
            + dnPassword
            + ", webserver_port=9000";
    String redacted = RedactingService.redactSensitiveInfoInString(confLine);
    assertFalse("Password start must be redacted", redacted.contains("yugabyte123"));
    assertFalse("OU= component inside password must not leak", redacted.contains("OU=SA"));
    assertFalse("DC= component inside password must not leak", redacted.contains("DC=try"));
    assertTrue(redacted.contains(SECRET_REPLACEMENT));
    assertTrue("Non-sensitive gflags must survive", redacted.contains("webserver_port=9000"));

    // CLI array format (--version command logging).
    String cliArray =
        "[--cql_proxy_bind_address=10.0.0.1:9042, "
            + "--ycql_ldap_bind_passwd="
            + dnPassword
            + ", --webserver_port=9000]";
    String redactedCli = RedactingService.redactSensitiveInfoInString(cliArray);
    assertFalse(redactedCli.contains("yugabyte123"));
    assertFalse(redactedCli.contains("OU=SA"));
    assertTrue(redactedCli.contains(SECRET_REPLACEMENT));
    assertTrue(redactedCli.contains("--webserver_port=9000"));
  }

  private static String safePreview(String password) {
    if (password.length() <= 24) {
      return password.replace("\n", "\\n").replace("\r", "\\r");
    }
    return password.substring(0, 24).replace("\n", "\\n") + "...";
  }

  private ObjectNode getJsonNode() {
    ObjectNode jsonNode = mapper.createObjectNode();
    jsonNode.put("name", "Test Name");
    jsonNode.put("ysqlPassword", "YSQL#123");
    jsonNode.put("ysqlCurrentPassword", "YSQL$123");
    ObjectNode details = mapper.createObjectNode();
    ObjectNode cloudInfo = mapper.createObjectNode();
    ObjectNode aws = mapper.createObjectNode();
    aws.put("awsAccessKeySecret", "AWS_ACCESS_KEY_SECRET");
    ObjectNode gcp = mapper.createObjectNode();
    gcp.put("gceProject", "test_project");
    gcp.put("gceApplicationCredentials", "Test_Credentials");
    ObjectNode oci = mapper.createObjectNode();
    oci.put("ociPrivateKeyContent", "-----BEGIN PRIVATE KEY-----\nabc\n-----END PRIVATE KEY-----");
    oci.put(
        "OCI_PRIVATE_KEY_CONTENT", "-----BEGIN PRIVATE KEY-----\ndef\n-----END PRIVATE KEY-----");
    oci.put("ociFingerprint", "11:22:33:44:55:66:77:88:99:aa:bb:cc:dd:ee:ff:00");
    oci.put("OCI_FINGERPRINT", "aa:bb:cc:dd:ee:ff:00:11:22:33:44:55:66:77:88:99");
    cloudInfo.set("aws", aws);
    cloudInfo.set("gcp", gcp);
    cloudInfo.set("oci", oci);
    details.set("cloudInfo", cloudInfo);
    jsonNode.set("details", details);
    jsonNode.put("awsAccessKeyID", "AW*************ID");

    return jsonNode;
  }

  @Test
  public void testRedactValuesCoversRenderedForms() {
    String secret = "s3cr3t\"with\\quote";
    String base64 = Base64.getEncoder().encodeToString(secret.getBytes(StandardCharsets.UTF_8));
    String input =
        "token: "
            + secret
            + "\nenvValue: "
            + base64
            + "\n{\"password\":\"s3cr3t\\\"with\\\\quote\"}\nsite: datadoghq.com";
    String redacted = RedactingService.redactValues(input, List.of(secret));
    assertEquals(
        "token: REDACTED\nenvValue: REDACTED\n{\"password\":\"REDACTED\"}\nsite: datadoghq.com",
        redacted);
  }

  @Test
  public void testRedactValuesReplacesContainingSecretWhole() {
    String input = "Authorization: Basic dXNlcjpwYXNzd29yZDE= password: password1";
    assertEquals(
        "Authorization: Basic REDACTED password: REDACTED",
        RedactingService.redactValues(input, List.of("password1", "user:password1")));
  }

  @Test
  public void testRedactValuesCoversStrippedCredential() {
    assertEquals(
        "token: REDACTED",
        RedactingService.redactValues("token: apikey123", List.of("apikey123\n")));
  }

  @Test
  public void testRedactValuesIgnoresShortValues() {
    String input = "key: abc, other: abc";
    assertEquals(input, RedactingService.redactValues(input, List.of("abc")));
  }

  private static final String K8S_OVERRIDES =
      "gflags:\n  tserver:\n    ycql_ldap_bind_passwd: dummy-bind-pass\n";
  private static final String K8S_OVERRIDES_REDACTED =
      "gflags:\n  tserver:\n    ycql_ldap_bind_passwd: " + SECRET_REPLACEMENT + "\n";

  @Test
  public void testFilterSecretFieldsApisRedactsKubernetesOverrides() {
    ObjectNode userIntent = mapper.createObjectNode();
    userIntent.put("universeOverrides", K8S_OVERRIDES);
    userIntent.putObject("azOverrides").put("az-1", K8S_OVERRIDES).putNull("az-2");
    // userIntentOverrides.azOverrides shares the name but holds objects, which are still searched.
    userIntent
        .putObject("userIntentOverrides")
        .putObject("azOverrides")
        .putObject("8d6f9c2e-0000-0000-0000-000000000000")
        .put("instanceType", "c5.large")
        .put("ysql_hba_conf_csv", "host all all 0.0.0.0/0 ldap ldapbindpasswd=dummy-hba-pass");
    ObjectNode universe = mapper.createObjectNode();
    universe
        .putObject("universeDetails")
        .putArray("clusters")
        .addObject()
        .set("userIntent", userIntent);
    ObjectNode v2Provider =
        universe.putObject("spec").putArray("clusters").addObject().putObject("provider_spec");
    v2Provider.put("helm_overrides", K8S_OVERRIDES);
    v2Provider.putObject("az_helm_overrides").put("az-1", K8S_OVERRIDES);
    ObjectNode root = mapper.createObjectNode();
    root.putArray("universes").add(universe);
    root.putObject("node").put("kubernetesOverrides", K8S_OVERRIDES);
    // KubernetesOverridesUpgradeParams, as task details show them.
    root.putObject("taskParams")
        .put("universeOverrides", K8S_OVERRIDES)
        .putObject("azOverrides")
        .put("az-1", K8S_OVERRIDES);
    String noSecrets = "tserver:\n  podLabels:\n    env: test\n";
    root.put("helm_overrides", noSecrets);

    JsonNode out =
        RedactingService.filterSecretFields(root, RedactionTarget.APIS, null, null, true);
    assertFalse(out.toString(), out.toString().contains("dummy-"));
    JsonNode outIntent = out.at("/universes/0/universeDetails/clusters/0/userIntent");
    assertEquals(K8S_OVERRIDES_REDACTED, outIntent.get("universeOverrides").asText());
    assertEquals(K8S_OVERRIDES_REDACTED, outIntent.at("/azOverrides/az-1").asText());
    assertTrue(outIntent.at("/azOverrides/az-2").isNull());
    assertEquals(
        "c5.large",
        outIntent
            .at("/userIntentOverrides/azOverrides")
            .elements()
            .next()
            .get("instanceType")
            .asText());
    JsonNode outV2 = out.at("/universes/0/spec/clusters/0/provider_spec");
    assertEquals(K8S_OVERRIDES_REDACTED, outV2.get("helm_overrides").asText());
    assertEquals(K8S_OVERRIDES_REDACTED, outV2.at("/az_helm_overrides/az-1").asText());
    assertEquals(K8S_OVERRIDES_REDACTED, out.at("/node/kubernetesOverrides").asText());
    assertEquals(K8S_OVERRIDES_REDACTED, out.at("/taskParams/universeOverrides").asText());
    assertEquals(K8S_OVERRIDES_REDACTED, out.at("/taskParams/azOverrides/az-1").asText());
    assertEquals(noSecrets, out.get("helm_overrides").asText());

    // With the gflags sensitive data API redaction off, as the restore on writes is.
    assertEquals(
        root, RedactingService.filterSecretFields(root, RedactionTarget.APIS, null, null, false));
  }

  @Test
  public void testFilterSecretFieldsApisHidesKubernetesOverridesTheRedactorHides() {
    ObjectNode root = mapper.createObjectNode();
    root.put(
        "universeOverrides",
        "x: &pw dummy-bind-pass\n" + K8S_OVERRIDES.replace("dummy-bind-pass", "*pw"));
    JsonNode out =
        RedactingService.filterSecretFields(root, RedactionTarget.APIS, null, null, true);
    assertEquals(SECRET_REPLACEMENT, out.get("universeOverrides").asText());
  }

  @Test
  public void testFilterSecretFieldsApisHidesKubernetesOverridesWhoseRedactionFails() {
    String overrides =
        "gflags:\n  master:\n    ysql_hba_conf_csv: host all all 0.0.0.0/0 ldap"
            + " ldapbindpasswd=dummy-hba-pass\n    note: response-redaction-fails\n";
    ObjectNode root = mapper.createObjectNode();
    root.put("universeOverrides", overrides);
    root.putObject("azOverrides").put("az-1", overrides).put("az-2", "x: y\n");
    try (MockedStatic<HbaConfRedactor> hba =
        Mockito.mockStatic(HbaConfRedactor.class, Mockito.CALLS_REAL_METHODS)) {
      hba.when(() -> HbaConfRedactor.redact(anyString())).thenThrow(new IllegalStateException());
      JsonNode out =
          RedactingService.filterSecretFields(root, RedactionTarget.APIS, null, null, true);
      assertEquals(SECRET_REPLACEMENT, out.get("universeOverrides").asText());
      assertEquals(SECRET_REPLACEMENT, out.at("/azOverrides/az-1").asText());
      assertEquals("x: y\n", out.at("/azOverrides/az-2").asText());
    }
  }

  @Test
  public void testFilterSecretFieldsApisRedactsKubernetesOverridesWhenOtherRedactionFails() {
    ObjectNode root = mapper.createObjectNode();
    root.putObject("gflags")
        .put("ysql_hba_conf_csv", "host all all 0.0.0.0/0 ldap ldapbindpasswd=dummy-hba-pass");
    root.put("universeOverrides", K8S_OVERRIDES);
    root.putObject("azOverrides").put("az-1", K8S_OVERRIDES);
    // The ysql_hba_conf_csv redaction throws, which stops its walk.
    try (MockedStatic<HbaConfRedactor> hba =
        Mockito.mockStatic(HbaConfRedactor.class, Mockito.CALLS_REAL_METHODS)) {
      hba.when(() -> HbaConfRedactor.redact(anyString())).thenThrow(new IllegalStateException());
      JsonNode out =
          RedactingService.filterSecretFields(
              root.deepCopy(), RedactionTarget.APIS, null, null, true);
      assertEquals(K8S_OVERRIDES_REDACTED, out.get("universeOverrides").asText());
      assertEquals(K8S_OVERRIDES_REDACTED, out.at("/azOverrides/az-1").asText());
    }
    // The audit details redaction throws, which skips the rest of the gflags redaction.
    try (MockedStatic<RedactingService> service =
        Mockito.mockStatic(RedactingService.class, Mockito.CALLS_REAL_METHODS)) {
      service
          .when(() -> RedactingService.redactAuditAdditionalDetailsOrThrow(any(), any(), any()))
          .thenThrow(new IllegalStateException());
      JsonNode out =
          RedactingService.filterSecretFields(
              root.deepCopy(), RedactionTarget.APIS, null, null, true);
      assertEquals(K8S_OVERRIDES_REDACTED, out.get("universeOverrides").asText());
      assertEquals(K8S_OVERRIDES_REDACTED, out.at("/azOverrides/az-1").asText());
    }
  }

  // A response with each place an LDAP secret can sit, all spelled with a "dummy-" secret.
  private ObjectNode ldapSecretsEverywhere() {
    ObjectNode root = mapper.createObjectNode();
    ObjectNode gflags = root.putObject("tserverGFlags");
    gflags.put(
        "ysql_hba_conf_csv",
        "host all all 0.0.0.0/0 ldap ldapserver=ldap.example.com ldapbindpasswd=dummy-hba-1");
    gflags.put("ycql-ldap-bind-passwd", "dummy-ycql-1");
    gflags.put("max_log_size", "256");
    gflags.put("undefok", "ycql_ldap_bind_passwd,max_log_size");
    root.putObject("delta")
        .putObject("ysql_hba_conf_csv")
        .put("$oldValue", "host all all all ldap ldapbindpasswd=dummy-hba-2")
        .put("$newValue", "host all all all ldap ldapbindpasswd=dummy-hba-3")
        .put("$deltaType", "REPLACE");
    ArrayNode tserver = root.putObject("gflags").putArray("tserver");
    // The precise pass throws on the HBA change, so only the fallback reaches the next one.
    tserver
        .addObject()
        .put("name", "ysql_hba_conf_csv")
        .put("old", "host all all all ldap ldapbindpasswd=dummy-hba-5")
        .put("new", "host all all all ldap ldapbindpasswd=dummy-hba-6");
    tserver
        .addObject()
        .put("name", "ycql_ldap_bind_passwd")
        .put("old", "dummy-ycql-2")
        .put("new", "dummy-ycql-3");
    tserver.addObject().put("name", "max_log_size").put("old", "256").put("new", "512");
    root.put("error", "Cannot apply host all all all ldap ldapbindpasswd=dummy-hba-4");
    root.put("message", "Invalid flag --ycql-ldap-bind-passwd=dummy-ycql-4");
    root.put("detail", "Bad record: ldap\"bind\"passwd=dummy-hba-7");
    ArrayNode texts = root.putArray("texts");
    texts.add("{\\\"ycql_ldap_bind_passwd\\\":\\\"dummy-ycql-6\\\"}");
    texts.add("ran yb-tserver --ycql-ldap-bind-passwd dummy-ycql-7");
    texts.add("{'key': 'ycql_ldap_bind_passwd', 'value': 'dummy-ycql-8'}");
    root.put("_redactedPayload", "{\"name\":\"ycql_ldap_bind_passwd\",\"new\":\"dummy-ycql-5\"}");
    return root;
  }

  @Test
  public void testApiRedactionRedactsWholeValuesWhenItFails() {
    try (MockedStatic<HbaConfRedactor> hba =
        Mockito.mockStatic(HbaConfRedactor.class, Mockito.CALLS_REAL_METHODS)) {
      hba.when(() -> HbaConfRedactor.redact(anyString())).thenThrow(new IllegalStateException());
      JsonNode out =
          RedactingService.filterSecretFields(
              ldapSecretsEverywhere(), RedactionTarget.APIS, null, null, true);
      assertFalse(out.toString(), out.toString().contains("dummy-"));
      assertEquals(SECRET_REPLACEMENT, out.at("/tserverGFlags/ysql_hba_conf_csv").asText());
      assertEquals(SECRET_REPLACEMENT, out.at("/tserverGFlags/ycql-ldap-bind-passwd").asText());
      assertEquals("256", out.at("/tserverGFlags/max_log_size").asText());
      // Nothing restores a REDACTED undefok, so a bare mention of the name is kept.
      assertEquals("ycql_ldap_bind_passwd,max_log_size", out.at("/tserverGFlags/undefok").asText());
      assertEquals(SECRET_REPLACEMENT, out.at("/delta/ysql_hba_conf_csv").asText());
      assertEquals(SECRET_REPLACEMENT, out.at("/gflags/tserver/1/old").asText());
      assertEquals(SECRET_REPLACEMENT, out.at("/gflags/tserver/1/new").asText());
      assertEquals("ycql_ldap_bind_passwd", out.at("/gflags/tserver/1/name").asText());
      assertEquals("512", out.at("/gflags/tserver/2/new").asText());
      assertEquals(SECRET_REPLACEMENT, out.get("error").asText());
      assertEquals(SECRET_REPLACEMENT, out.get("message").asText());
      assertEquals(SECRET_REPLACEMENT, out.get("detail").asText());
      assertEquals(SECRET_REPLACEMENT, out.get("_redactedPayload").asText());
    }
  }

  @Test
  public void testApiRedactionFailsTheRequestWhenWholeValueRedactionFails() {
    // Both the precise redaction and the whole-value fallback read gflag names through this.
    try (MockedStatic<GFlagsUtil> gflags =
        Mockito.mockStatic(GFlagsUtil.class, Mockito.CALLS_REAL_METHODS)) {
      gflags
          .when(() -> GFlagsUtil.canonicalGFlagName(anyString()))
          .thenThrow(new IllegalStateException());
      PlatformServiceException e =
          assertThrows(
              PlatformServiceException.class,
              () ->
                  RedactingService.filterSecretFields(
                      ldapSecretsEverywhere(), RedactionTarget.APIS, null, null, true));
      assertEquals(INTERNAL_SERVER_ERROR, e.getHttpStatus());
      assertFalse(e.getMessage(), e.getMessage().contains("dummy-"));
    }
  }

  @Test
  public void testAuditAdditionalDetailsRedactsWholeValuesWhenItFails() {
    ObjectNode details = mapper.createObjectNode();
    details
        .putObject("gflags")
        .putArray("tserver")
        .addObject()
        .put("name", "ysql_hba_conf_csv")
        .put("old", "host all all all ldap ldapbindpasswd=dummy-hba-1")
        .put("new", "host all all all ldap ldapbindpasswd=dummy-hba-2");
    try (MockedStatic<HbaConfRedactor> hba =
        Mockito.mockStatic(HbaConfRedactor.class, Mockito.CALLS_REAL_METHODS)) {
      hba.when(() -> HbaConfRedactor.redact(anyString())).thenThrow(new IllegalStateException());
      JsonNode out = RedactingService.redactAuditAdditionalDetails(details, null, null);
      assertFalse(out.toString(), out.toString().contains("dummy-"));
      assertEquals(SECRET_REPLACEMENT, out.at("/gflags/tserver/0/old").asText());
      assertEquals(SECRET_REPLACEMENT, out.at("/gflags/tserver/0/new").asText());
    }
  }

  @Test
  public void testApiWholeValueFallbackLeavesKubernetesOverridesToTheirRedactor() {
    ObjectNode root = mapper.createObjectNode();
    root.putObject("tserverGFlags")
        .put("ysql_hba_conf_csv", "host all all all ldap ldapbindpasswd=dummy-hba-1");
    String overrides =
        "gflags:\n  tserver:\n    ysql_hba_conf_csv: host all all all ldap"
            + " ldapbindpasswd=dummy-hba-ovr\n";
    root.put("universeOverrides", overrides);
    root.putObject("azOverrides").put("az-1", overrides);
    // Only the gflag map's HBA value fails to redact; the overrides redact precisely.
    try (MockedStatic<HbaConfRedactor> hba =
        Mockito.mockStatic(HbaConfRedactor.class, Mockito.CALLS_REAL_METHODS)) {
      hba.when(() -> HbaConfRedactor.redact(argThat(text -> text.contains("dummy-hba-1"))))
          .thenThrow(new IllegalStateException());
      JsonNode out =
          RedactingService.filterSecretFields(root, RedactionTarget.APIS, null, null, true);
      assertFalse(out.toString(), out.toString().contains("dummy-"));
      assertEquals(SECRET_REPLACEMENT, out.at("/tserverGFlags/ysql_hba_conf_csv").asText());
      // Whole REDACTED overrides could not be restored when sent back.
      for (JsonNode redacted : List.of(out.get("universeOverrides"), out.at("/azOverrides/az-1"))) {
        assertTrue(redacted.asText(), redacted.asText().contains("ldapbindpasswd=REDACTED"));
      }
    }
  }

  @Test
  public void testAuditAdditionalDetailsNeverThrows() {
    ObjectNode details = mapper.createObjectNode();
    details
        .putObject("gflags")
        .putArray("tserver")
        .addObject()
        .put("name", "ysql_hba_conf_csv")
        .put("old", "host all all all ldap ldapbindpasswd=dummy-hba-1");
    // Both the precise redaction and the whole-value fallback read gflag names through this.
    try (MockedStatic<GFlagsUtil> gflags =
        Mockito.mockStatic(GFlagsUtil.class, Mockito.CALLS_REAL_METHODS)) {
      gflags
          .when(() -> GFlagsUtil.canonicalGFlagName(anyString()))
          .thenThrow(new IllegalStateException());
      JsonNode out = RedactingService.redactAuditAdditionalDetails(details, null, null);
      assertFalse(out.toString(), out.toString().contains("dummy-"));
    }
  }
}
