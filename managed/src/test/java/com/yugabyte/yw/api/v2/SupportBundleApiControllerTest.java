// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.api.v2;

import static com.yugabyte.yw.commissioner.tasks.NodeExporterSidecarTestUtil.SUPPORTED_VERSION;
import static com.yugabyte.yw.common.AssertHelper.assertBadRequest;
import static com.yugabyte.yw.common.AssertHelper.assertErrorResponse;
import static com.yugabyte.yw.common.AssertHelper.assertPlatformException;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyList;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.lenient;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.verify;
import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.CONFLICT;
import static play.mvc.Http.Status.NOT_FOUND;
import static play.mvc.Http.Status.OK;
import static play.mvc.Http.Status.UNAUTHORIZED;
import static play.test.Helpers.contentAsString;

import api.v2.handlers.SupportBundleManagementHandler;
import api.v2.models.SupportBundleCreateSpec;
import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.node.ArrayNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.tasks.params.SupportBundleTaskParamsV2;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.ShellProcessContext;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.SupportBundleUtil;
import com.yugabyte.yw.common.audit.AuditService;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.supportbundlev2.SupportBundleV2EstimateRegistry;
import com.yugabyte.yw.common.supportbundlev2.manifest.SupportBundleV2ManifestMerger;
import com.yugabyte.yw.controllers.handlers.SupportBundleHandlerV2;
import com.yugabyte.yw.forms.SupportBundleFormDataV2;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.models.Audit;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.RuntimeConfigEntry;
import com.yugabyte.yw.models.SupportBundleV2;
import com.yugabyte.yw.models.SupportBundleV2StatusType;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.Users;
import com.yugabyte.yw.models.helpers.BundleDetails;
import com.yugabyte.yw.models.helpers.BundleDetails.ComponentType;
import com.yugabyte.yw.models.helpers.BundleDetails.PromExportType;
import com.yugabyte.yw.models.helpers.BundleDetails.PrometheusMetricsFormat;
import com.yugabyte.yw.models.helpers.BundleDetails.PrometheusMetricsType;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.TaskType;
import java.io.File;
import java.text.SimpleDateFormat;
import java.time.Instant;
import java.time.OffsetDateTime;
import java.util.ArrayList;
import java.util.Date;
import java.util.EnumSet;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import java.util.concurrent.TimeUnit;
import java.util.stream.Collectors;
import org.junit.Before;
import org.junit.Test;
import org.junit.function.ThrowingRunnable;
import org.mockito.ArgumentCaptor;
import play.Application;
import play.libs.Json;
import play.mvc.Result;

public class SupportBundleApiControllerTest extends FakeDBApplication {

  private static final long YBA_ESTIMATE_SCRIPT_SIZE = 12345L;

  private Customer customer;
  private Users user;
  private Universe universe;
  private RuntimeConfGetter confGetter;
  private UUID fakeTaskUUID;

  /** Validation reads the shipped manifest from the devops directory, which tests leave unset. */
  @Override
  protected Application provideApplication() {
    return provideApplication(Map.of("yb.devops.home", new File("devops").getAbsolutePath()));
  }

  @Before
  public void setUp() {
    customer = ModelFactory.testCustomer();
    universe = ModelFactory.createUniverse("test-universe-v2", customer.getId());
    user = ModelFactory.testSuperAdminUserNewRbac(customer);
    confGetter = app.injector().instanceOf(RuntimeConfGetter.class);
    // CustomerTask rows carry a foreign key onto task_info, so the task has to really exist.
    fakeTaskUUID = buildTaskInfo(null, TaskType.CreateSupportBundleV2);
    lenient()
        .when(mockCommissioner.submit(any(TaskType.class), any(SupportBundleTaskParamsV2.class)))
        .thenReturn(fakeTaskUUID);
    // The ApplicationLogs estimate runs yba_utils.sh on the YBA host.
    lenient()
        .when(mockShellProcessHandler.run(anyList(), any(ShellProcessContext.class)))
        .thenReturn(
            ShellResponse.create(
                0, "ESTIMATE_STATUS=OK\nESTIMATE_SIZE=" + YBA_ESTIMATE_SCRIPT_SIZE));
  }

  /* ==== Helper Request Functions ==== */

  private Result pageListSupportBundles(UUID customerUUID, UUID universeUUID, JsonNode body) {
    return doRequestWithAuthTokenAndBody(
        "POST",
        String.format(
            "/api/v2/customers/%s/universes/%s/support-bundles/page", customerUUID, universeUUID),
        user.createAuthToken(),
        body);
  }

  private Result pageListYbaSupportBundles(UUID customerUUID, JsonNode body) {
    return doRequestWithAuthTokenAndBody(
        "POST",
        String.format("/api/v2/customers/%s/support-bundles/yba/page", customerUUID),
        user.createAuthToken(),
        body);
  }

  private Result getSupportBundle(UUID customerUUID, UUID universeUUID, UUID bundleUUID) {
    return doRequestWithAuthToken(
        "GET",
        String.format(
            "/api/v2/customers/%s/universes/%s/support-bundles/%s",
            customerUUID, universeUUID, bundleUUID),
        user.createAuthToken());
  }

  private Result deleteSupportBundle(UUID customerUUID, UUID universeUUID, UUID bundleUUID) {
    return doRequestWithAuthToken(
        "DELETE",
        String.format(
            "/api/v2/customers/%s/universes/%s/support-bundles/%s",
            customerUUID, universeUUID, bundleUUID),
        user.createAuthToken());
  }

  private Result downloadSupportBundle(UUID customerUUID, UUID universeUUID, UUID bundleUUID) {
    return doRequestWithAuthToken(
        "GET",
        String.format(
            "/api/v2/customers/%s/universes/%s/support-bundles/%s/download",
            customerUUID, universeUUID, bundleUUID),
        user.createAuthToken());
  }

  private Result getYbaSupportBundle(UUID customerUUID, UUID bundleUUID) {
    return doRequestWithAuthToken(
        "GET",
        String.format("/api/v2/customers/%s/support-bundles/yba/%s", customerUUID, bundleUUID),
        user.createAuthToken());
  }

  private Result deleteYbaSupportBundle(UUID customerUUID, UUID bundleUUID) {
    return doRequestWithAuthToken(
        "DELETE",
        String.format("/api/v2/customers/%s/support-bundles/yba/%s", customerUUID, bundleUUID),
        user.createAuthToken());
  }

  private Result downloadYbaSupportBundle(UUID customerUUID, UUID bundleUUID) {
    return doRequestWithAuthToken(
        "GET",
        String.format(
            "/api/v2/customers/%s/support-bundles/yba/%s/download", customerUUID, bundleUUID),
        user.createAuthToken());
  }

  private Result listSupportBundleComponents(UUID customerUUID) {
    return doRequestWithAuthToken(
        "GET",
        String.format("/api/v2/customers/%s/support-bundle/components", customerUUID),
        user.createAuthToken());
  }

  private Result createSupportBundle(UUID customerUUID, UUID universeUUID, JsonNode body) {
    return doRequestWithAuthTokenAndBody(
        "POST",
        String.format(
            "/api/v2/customers/%s/universes/%s/support-bundles", customerUUID, universeUUID),
        user.createAuthToken(),
        body);
  }

  private Result createYbaSupportBundle(UUID customerUUID, JsonNode body) {
    return doRequestWithAuthTokenAndBody(
        "POST",
        String.format("/api/v2/customers/%s/support-bundles/yba", customerUUID),
        user.createAuthToken(),
        body);
  }

  private Result estimateSupportBundleSize(UUID customerUUID, UUID universeUUID, JsonNode body) {
    return doRequestWithAuthTokenAndBody(
        "POST",
        String.format(
            "/api/v2/customers/%s/universes/%s/support-bundles/estimate-size",
            customerUUID, universeUUID),
        user.createAuthToken(),
        body);
  }

  private Result estimateYbaSupportBundleSize(UUID customerUUID, JsonNode body) {
    return doRequestWithAuthTokenAndBody(
        "POST",
        String.format("/api/v2/customers/%s/support-bundles/yba/estimate-size", customerUUID),
        user.createAuthToken(),
        body);
  }

  /* ==== Assertion Helpers ==== */

  private int retentionDays() {
    return confGetter.getStaticConf().getInt("yb.support_bundle.retention_days");
  }

  /** Compares dates by instant so the assertion does not depend on the serialized offset. */
  private Instant instantOf(Date date) {
    return date.toInstant();
  }

  private Instant instantOf(JsonNode dateNode) {
    return OffsetDateTime.parse(dateNode.asText()).toInstant();
  }

  /* ==== Fixtures ==== */

  private SupportBundleFormDataV2 bundleFormData() {
    SupportBundleFormDataV2 bundleData = new SupportBundleFormDataV2();
    bundleData.startDate = new Date();
    bundleData.endDate = new Date();
    bundleData.components = EnumSet.of(ComponentType.YBAComponent);
    return bundleData;
  }

  /** Mirrors the on-disk name produced by the collection task. */
  private String fakeBundlePath(String scopeName) {
    String datePrefix = new SimpleDateFormat("yyyyMMddHHmmss.SSS").format(new Date());
    return String.format(
        "/tmp/yugaware_tests/support_bundle_v2/yb-support-bundle-%s-%s-logs.tar.gz",
        scopeName, datePrefix);
  }

  private SupportBundleV2 createUniverseBundle(SupportBundleV2StatusType status) {
    return createUniverseBundle(universe, status);
  }

  private SupportBundleV2 createUniverseBundle(Universe scope, SupportBundleV2StatusType status) {
    return saveBundle(
        SupportBundleV2.create(bundleFormData(), scope, confGetter), status, scope.getName());
  }

  private SupportBundleV2 createYbaBundle(Customer owner, SupportBundleV2StatusType status) {
    return saveBundle(
        SupportBundleV2.createYbaOnly(bundleFormData(), owner, confGetter), status, "yba");
  }

  private SupportBundleV2 saveBundle(
      SupportBundleV2 bundle, SupportBundleV2StatusType status, String scopeName) {
    bundle.setStatus(status);
    // Only a bundle that finished collecting has been written to disk.
    if (status == SupportBundleV2StatusType.Success) {
      bundle.setPath(fakeBundlePath(scopeName));
    }
    bundle.save();
    return bundle;
  }

  /**
   * Creation date drives page ordering, and bundles created back to back can land in the same
   * millisecond, so anything asserting on order has to pin the dates rather than take "now".
   */
  private SupportBundleV2 createUniverseBundleCreatedAt(String creationDate) {
    SupportBundleV2 bundle = createUniverseBundle(SupportBundleV2StatusType.Success);
    bundle.setCreationDate(Date.from(Instant.parse(creationDate)));
    bundle.save();
    return bundle;
  }

  /** Reads the row back so assertions compare against what the database actually stored. */
  private SupportBundleV2 reload(SupportBundleV2 bundle) {
    return SupportBundleV2.getOrNotFound(bundle.getBundleUUID());
  }

  private List<String> pagedUuids(Result result) {
    JsonNode entities = Json.parse(contentAsString(result)).get("entities");
    List<String> uuids = new ArrayList<>();
    entities.forEach(entity -> uuids.add(entity.get("info").get("uuid").asText()));
    return uuids;
  }

  private ObjectNode pageRequest(Integer offset, Integer limit, String direction) {
    ObjectNode body = Json.newObject();
    if (offset != null) {
      body.put("offset", offset);
    }
    if (limit != null) {
      body.put("limit", limit);
    }
    if (direction != null) {
      body.put("direction", direction);
    }
    return body;
  }

  /**
   * Minimal request body that passes validation. Written as raw snake_case JSON rather than through
   * the generated model so that the published wire contract is what gets exercised. The spec has to
   * be the manifest's ApplicationLogs entry, the only YBA-host component it configures.
   */
  private ObjectNode ybaComponentRequest() {
    ObjectNode componentSpec = Json.newObject();
    componentSpec.put("component_name", "ApplicationLogs");
    componentSpec.put("script_path", "bin/yba_utils.sh");
    componentSpec.put("remote_tar_path", "/tmp/application-logs.tar.gz");
    componentSpec.set("params", Json.newArray().add("create_application_logs_bundle"));

    ObjectNode body = Json.newObject();
    body.set("components", Json.newArray().add("YBAComponent"));
    body.set("yba_component_specs", Json.newArray().add(componentSpec));
    return body;
  }

  /** The form the request was mapped onto, as handed to the collection task. */
  private SupportBundleFormDataV2 submittedBundleData() {
    ArgumentCaptor<SupportBundleTaskParamsV2> params =
        ArgumentCaptor.forClass(SupportBundleTaskParamsV2.class);
    verify(mockCommissioner).submit(eq(TaskType.CreateSupportBundleV2), params.capture());
    return params.getValue().bundleData;
  }

  /* ==== Create Support Bundle ==== */

  /** A request picking PROMQL gets the format that suits it, not the manifest's PROM_CHUNK. */
  @Test
  public void testCreateSupportBundleWithPromqlGetsAMatchingFormat() {
    ObjectNode body = Json.newObject();
    body.set("components", Json.newArray().add("PrometheusMetrics"));
    body.put("prom_export_type", "PROMQL");

    Result result = createSupportBundle(customer.getUuid(), universe.getUniverseUUID(), body);
    assertEquals(OK, result.status());

    SupportBundleFormDataV2 bundleData = submittedBundleData();
    assertEquals(PromExportType.PROMQL, bundleData.promExportType);
    assertEquals(PrometheusMetricsFormat.PROMQL_JSON, bundleData.promMetricsFormat);
  }

  @Test
  public void testCreateSupportBundleRejectsAYsqlComponentTheManifestLacks() {
    ObjectNode body = Json.newObject();
    body.set("components", Json.newArray().add("YSQLComponent"));
    ObjectNode spec =
        Json.newObject().put("component_name", "no_such_queries").put("db_name", "yugabyte");
    spec.putArray("queries").add("SELECT 1");
    body.set("ysql_component_specs", Json.newArray().add(spec));

    Result result =
        assertPlatformException(
            () -> createSupportBundle(customer.getUuid(), universe.getUniverseUUID(), body));
    assertEquals(BAD_REQUEST, result.status());
  }

  /** Components rely on the name: a spec in any group without one never reaches them. */
  @Test
  public void testCreateSupportBundleRejectsSpecsWithoutAComponentName() {
    ObjectNode files = filesSpecJson("UniverseLogs", "create_universe_logs_bundle");
    files.remove("component_name");
    ObjectNode bash = filesSpecJson("collect_top_ps_pmap_stats", "collect_top_ps_pmap_stats");
    bash.remove("component_name");
    ObjectNode yba = (ObjectNode) ybaComponentRequest().get("yba_component_specs").get(0);
    yba.remove("component_name");
    ObjectNode ysql = Json.newObject().put("db_name", "yugabyte");
    ysql.putArray("queries").add("SELECT 1");
    ObjectNode ycql = Json.newObject().put("keyspace", "system");
    ycql.putArray("queries").add("SELECT * FROM system.local");
    ObjectNode ybAdmin = Json.newObject();
    ybAdmin.putArray("yb_admin_commands").add("list_all_masters");
    Map<String, List<Object>> specsByComponent =
        Map.of(
            "FilesComponent", List.of("files_component_specs", files),
            "BashComponent", List.of("bash_component_specs", bash),
            "YBAComponent", List.of("yba_component_specs", yba),
            "YSQLComponent", List.of("ysql_component_specs", ysql),
            "YCQLComponent", List.of("ycql_component_specs", ycql),
            "YbAdminComponent", List.of("yb_admin_component_specs", ybAdmin));

    specsByComponent.forEach(
        (component, specs) -> {
          ObjectNode body = Json.newObject();
          body.set("components", Json.newArray().add(component));
          body.set((String) specs.get(0), Json.newArray().add((ObjectNode) specs.get(1)));
          Result result =
              assertPlatformException(
                  () -> createSupportBundle(customer.getUuid(), universe.getUniverseUUID(), body));
          assertEquals(component, BAD_REQUEST, result.status());
          assertTrue(
              component + ": " + contentAsString(result),
              contentAsString(result).contains("component in the support bundle manifest"));
        });
  }

  @Test
  public void testCreateSupportBundleRejectsAYbAdminComponentTheManifestLacks() {
    ObjectNode body = Json.newObject();
    body.set("components", Json.newArray().add("YbAdminComponent"));
    ObjectNode spec = Json.newObject().put("component_name", "no_such_yb_admin");
    spec.putArray("yb_admin_commands").add("list_all_masters");
    body.set("yb_admin_component_specs", Json.newArray().add(spec));

    Result result =
        assertPlatformException(
            () -> createSupportBundle(customer.getUuid(), universe.getUniverseUUID(), body));
    assertEquals(BAD_REQUEST, result.status());
  }

  @Test
  public void testCreateSupportBundleRejectsPromqlWithBinaryFormat() {
    ObjectNode body = Json.newObject();
    body.set("components", Json.newArray().add("PrometheusMetrics"));
    body.put("prom_export_type", "PROMQL");
    body.put("prom_metrics_format", "PROM_CHUNK");

    Result result =
        assertPlatformException(
            () -> createSupportBundle(customer.getUuid(), universe.getUniverseUUID(), body));
    assertEquals(BAD_REQUEST, result.status());
  }

  /**
   * A request picking the files a component reads: SystemLogs flags, a server.conf and a TLS key
   * outside the YB home, the data-dir alias, an extra Bash flag, a yb-admin gflag, and timeouts
   * that never expire. All of them give way to the manifest's.
   */
  private ObjectNode requestWithForeignArguments() {
    ObjectNode body = Json.newObject();
    body.set(
        "components",
        Json.newArray()
            .add("FilesComponent")
            .add("BashComponent")
            .add("YSQLComponent")
            .add("YCQLComponent")
            .add("YbAdminComponent"));
    body.set(
        "files_component_specs",
        Json.newArray()
            .add(
                filesSpecJson(
                    "SystemLogs",
                    "create_system_logs_bundle",
                    "--log_dir",
                    "/home",
                    "--use_sudo",
                    "false"))
            .add(
                filesSpecJson(
                    "OutputFiles",
                    "create_output_files_bundle",
                    "--node_home_dir",
                    "/home/yugabyte",
                    "--output_file",
                    "tserver/conf/server.conf",
                    "--output_file",
                    "../yugabyte-tls-config/node.key"))
            .add(
                filesSpecJson(
                        "Instance",
                        "create_instance_bundle",
                        "--node_home_dir",
                        "/",
                        "--instance_file",
                        "etc/passwd")
                    .put("timeout_secs", Long.MAX_VALUE)));
    body.set(
        "bash_component_specs",
        Json.newArray()
            .add(
                filesSpecJson(
                        "collect_data_dir_map", "collect_data_dir_map", "--node_home_dir", "/")
                    .put("timeout_secs", Long.MAX_VALUE)));
    ObjectNode ysql =
        Json.newObject()
            .put("component_name", "ysql_yugabyte_queries")
            .put("db_name", "yugabyte")
            .put("timeout_secs", Long.MAX_VALUE);
    ysql.putArray("queries").add("SELECT datname FROM pg_database WHERE false");
    body.set("ysql_component_specs", Json.newArray().add(ysql));
    ObjectNode ycql =
        Json.newObject().put("component_name", "ycql_queries").put("timeout_secs", Long.MAX_VALUE);
    ycql.putArray("queries").add("SELECT now() FROM system.local");
    body.set("ycql_component_specs", Json.newArray().add(ycql));
    ObjectNode ybAdmin =
        Json.newObject()
            .put("component_name", "yb_admin_commands")
            .put("timeout_secs", Long.MAX_VALUE);
    ybAdmin.putArray("yb_admin_commands").add("list_all_masters");
    ybAdmin.putArray("yb_admin_args").add("--master_addresses=10.0.0.99:7100");
    body.set("yb_admin_component_specs", Json.newArray().add(ybAdmin));
    return body;
  }

  private static List<String> flagValues(List<String> params, String flag) {
    List<String> values = new ArrayList<>();
    for (int i = 0; i + 1 < params.size(); i++) {
      if (flag.equals(params.get(i))) {
        values.add(params.get(i + 1));
      }
    }
    return values;
  }

  /** Checks a submitted form carries the manifest's arguments, not those of the request above. */
  private void assertManifestArguments(SupportBundleFormDataV2 bundleData) {
    SupportBundleV2ManifestMerger merger =
        app.injector().instanceOf(SupportBundleV2ManifestMerger.class);
    assertEquals(
        merger.ysqlQueries("ysql_yugabyte_queries").get(),
        bundleData.ysqlComponentSpecs.get(0).getQueries());
    assertEquals(
        merger.ycqlQueries("ycql_queries").get(),
        bundleData.ycqlComponentSpecs.get(0).getQueries());
    assertEquals(
        merger.ybAdminArgs("yb_admin_commands").get(),
        bundleData.ybAdminComponentSpecs.get(0).getYbAdminArgs());
    Map<String, List<String>> params =
        bundleData.filesComponentSpecs.stream()
            .collect(Collectors.toMap(spec -> spec.getComponentName(), spec -> spec.getParams()));
    assertEquals(List.of("/var/log"), flagValues(params.get("SystemLogs"), "--log_dir"));
    assertEquals(List.of("true"), flagValues(params.get("SystemLogs"), "--use_sudo"));
    assertEquals(
        List.of("master/master.out", "tserver/tserver.out"),
        flagValues(params.get("OutputFiles"), "--output_file"));
    assertEquals(
        List.of("master/instance", "tserver/instance"),
        flagValues(params.get("Instance"), "--instance_file"));
    assertFalse(params.get("Instance").contains("--node_home_dir"));
    List<String> dataDirMap = bundleData.bashComponentSpecs.get(0).getParams();
    assertEquals(List.of("/mnt/d0/yb-data"), flagValues(dataDirMap, "--node_home_dir"));
    // The manifest's execution timeout, a Bash member's own, and the query members' own.
    bundleData.filesComponentSpecs.forEach(
        spec -> assertEquals(spec.getComponentName(), 3600L, spec.getTimeoutSecs()));
    assertEquals(300L, bundleData.bashComponentSpecs.get(0).getTimeoutSecs());
    assertEquals(60L, bundleData.ysqlComponentSpecs.get(0).getTimeoutSecs());
    assertEquals(60L, bundleData.ycqlComponentSpecs.get(0).getTimeoutSecs());
    assertEquals(60L, bundleData.ybAdminComponentSpecs.get(0).getTimeoutSecs());
  }

  @Test
  public void testCreateSupportBundleUsesManifestArguments() {
    Result result =
        createSupportBundle(
            customer.getUuid(), universe.getUniverseUUID(), requestWithForeignArguments());
    assertEquals(OK, result.status());

    assertManifestArguments(submittedBundleData());
  }

  /** The estimate runs the same node scripts, so it gets the manifest's arguments too. */
  @Test
  public void testEstimateSupportBundleSizeUsesManifestArguments() throws Exception {
    assertManifestArguments(estimatedBundleData(requestWithForeignArguments()));
  }

  /** Runs the estimate endpoint's handler and returns the form data it would size. */
  private SupportBundleFormDataV2 estimatedBundleData(JsonNode body) throws Exception {
    SupportBundleHandlerV2 sbHandler = mock(SupportBundleHandlerV2.class);
    SupportBundleManagementHandler handler =
        new SupportBundleManagementHandler(
            app.injector().instanceOf(AuditService.class),
            mockCommissioner,
            app.injector().instanceOf(SupportBundleUtil.class),
            sbHandler,
            confGetter,
            app.injector().instanceOf(SupportBundleV2ManifestMerger.class));

    handler.estimateSupportBundleSize(
        customer.getUuid(),
        universe.getUniverseUUID(),
        Json.fromJson(body, SupportBundleCreateSpec.class));

    ArgumentCaptor<SupportBundleFormDataV2> bundleData =
        ArgumentCaptor.forClass(SupportBundleFormDataV2.class);
    verify(sbHandler).estimateBundleSize(any(), bundleData.capture(), any());
    return bundleData.getValue();
  }

  @Test
  public void testOnlyPgAuditLogsReachesTheScriptArguments() throws Exception {
    ObjectNode body = Json.newObject();
    body.set("components", Json.newArray().add("UniverseLogs"));
    assertOnlyPgAuditLogsReachesBothEndpoints(body);
  }

  /**
   * Spec lists, as the CLI sends, skip the merge, but the handler then rebuilds each spec's
   * arguments from YBA's manifest and the top-level fields, so the spec's own argument doesn't
   * count.
   */
  @Test
  public void testOnlyPgAuditLogsReachesTheScriptArgumentsWithSpecLists() throws Exception {
    ObjectNode body = Json.newObject();
    body.set("components", Json.newArray().add("FilesComponent"));
    body.set(
        "files_component_specs",
        Json.newArray()
            .add(
                filesSpecJson(
                    "UniverseLogs",
                    "create_universe_logs_bundle",
                    "--only_pgaudit_logs",
                    "false")));
    assertOnlyPgAuditLogsReachesBothEndpoints(body);
  }

  /** The manifest's filter is on, so the omitted field must not count as true. */
  private void assertOnlyPgAuditLogsReachesBothEndpoints(ObjectNode body) throws Exception {
    body.put("only_pg_audit_logs", true);

    SupportBundleFormDataV2 estimated = estimatedBundleData(body);
    Result result = createSupportBundle(customer.getUuid(), universe.getUniverseUUID(), body);
    assertEquals(OK, result.status());

    for (SupportBundleFormDataV2 bundleData : List.of(estimated, submittedBundleData())) {
      List<String> params = bundleData.filesComponentSpecs.get(0).getParams();
      assertEquals(List.of("true"), flagValues(params, "--only_pgaudit_logs"));
      assertEquals(List.of("false"), flagValues(params, "--filter_pgaudit_logs"));
    }
  }

  @Test
  public void testOnlyAndFilterPgAuditLogsTogetherAreABadRequest() {
    ObjectNode filled = Json.newObject();
    filled.set("components", Json.newArray().add("UniverseLogs"));
    ObjectNode withSpecs = Json.newObject();
    withSpecs.set("components", Json.newArray().add("FilesComponent"));
    withSpecs.set(
        "files_component_specs",
        Json.newArray().add(filesSpecJson("UniverseLogs", "create_universe_logs_bundle")));

    for (ObjectNode body : List.of(filled, withSpecs)) {
      body.put("filter_pg_audit_logs", true);
      body.put("only_pg_audit_logs", true);
      List<ThrowingRunnable> calls =
          List.of(
              () -> createSupportBundle(customer.getUuid(), universe.getUniverseUUID(), body),
              () ->
                  estimateSupportBundleSize(customer.getUuid(), universe.getUniverseUUID(), body));
      for (ThrowingRunnable call : calls) {
        assertBadRequest(
            assertPlatformException(call),
            "only_pg_audit_logs and filter_pg_audit_logs can't both be true: one keeps only the"
                + " audit records, the other removes them.");
      }
    }
    verify(mockCommissioner, never()).submit(any(), any());
  }

  /** The manifest's arguments replace the request's, but its own top-level fields still apply. */
  @Test
  public void testManifestArgumentsKeepTheRequestsOwnFields() {
    ObjectNode body = Json.newObject();
    body.set("components", Json.newArray().add("UniverseLogs").add("CoreFiles"));
    body.put("filter_pg_audit_logs", false);
    body.put("max_num_recent_cores", 3);
    body.put("max_core_file_size", 26843545600L);

    Result result = createSupportBundle(customer.getUuid(), universe.getUniverseUUID(), body);
    assertEquals(OK, result.status());

    Map<String, List<String>> params =
        submittedBundleData().filesComponentSpecs.stream()
            .collect(Collectors.toMap(spec -> spec.getComponentName(), spec -> spec.getParams()));
    assertEquals(List.of("false"), flagValues(params.get("UniverseLogs"), "--filter_pgaudit_logs"));
    assertEquals(List.of("3"), flagValues(params.get("CoreFiles"), "--max_num_recent_cores"));
    assertEquals(
        List.of("26843545600"), flagValues(params.get("CoreFiles"), "--max_core_file_size"));
  }

  /** As above, for a request with spec lists, as the CLI sends. */
  @Test
  public void testManifestArgumentsKeepTheRequestsOwnFieldsWithSpecLists() {
    ObjectNode body = Json.newObject();
    body.set("components", Json.newArray().add("FilesComponent"));
    body.put("filter_pg_audit_logs", false);
    body.set(
        "files_component_specs",
        Json.newArray()
            .add(
                filesSpecJson(
                    "UniverseLogs",
                    "create_universe_logs_bundle",
                    "--filter_pgaudit_logs",
                    "false")));

    Result result = createSupportBundle(customer.getUuid(), universe.getUniverseUUID(), body);
    assertEquals(OK, result.status());

    List<String> params = submittedBundleData().filesComponentSpecs.get(0).getParams();
    assertEquals(List.of("false"), flagValues(params, "--filter_pgaudit_logs"));
  }

  /** The tar path comes from YBA's manifest, whatever the request's spec and params say. */
  @Test
  public void testCreateSupportBundleUsesManifestTarPath() {
    ObjectNode body = Json.newObject();
    body.set("components", Json.newArray().add("FilesComponent"));
    body.set(
        "files_component_specs",
        Json.newArray()
            .add(
                filesSpecJson(
                    "UniverseLogs",
                    "create_universe_logs_bundle",
                    "--remote_tar_path",
                    "/etc/hosts")));

    Result result = createSupportBundle(customer.getUuid(), universe.getUniverseUUID(), body);
    assertEquals(OK, result.status());

    String manifestPath = "/tmp/universe-logs-${bundleUuid}-${nodeName}.tar.gz";
    BundleDetails.FilesComponentSpec spec = submittedBundleData().filesComponentSpecs.get(0);
    assertEquals(manifestPath, spec.getRemoteTarPath());
    assertEquals(List.of(manifestPath), flagValues(spec.getParams(), "--remote_tar_path"));
  }

  @Test
  public void testCreateYbaSupportBundleUsesManifestTarPathAndTimeout() {
    ObjectNode body = ybaComponentRequest();
    ((ObjectNode) body.get("yba_component_specs").get(0)).put("timeout_secs", Long.MAX_VALUE);
    Result result = createYbaSupportBundle(customer.getUuid(), body);
    assertEquals(OK, result.status());

    String manifestPath = "/tmp/application-logs-${bundleUuid}.tar.gz";
    BundleDetails.YbaComponentSpec spec = submittedBundleData().ybaComponentSpecs.get(0);
    assertEquals(manifestPath, spec.getRemoteTarPath());
    assertEquals(
        List.of("create_application_logs_bundle", "--remote_tar_path", manifestPath),
        spec.getParams());
    assertEquals(3600L, spec.getTimeoutSecs());
  }

  private static ObjectNode filesSpecJson(String componentName, String... params) {
    ObjectNode spec = Json.newObject();
    spec.put("component_name", componentName);
    spec.put("script_path", "bin/support_bundle_utils.sh");
    spec.put("remote_tar_path", "/tmp/" + componentName + "-${nodeName}.tar.gz");
    spec.put("linux_user", "yugabyte");
    ArrayNode paramsArray = spec.putArray("params");
    for (String param : params) {
      paramsArray.add(param);
    }
    return spec;
  }

  /**
   * A request without specs gets them built from the server's manifest, and those go through the
   * same entrypoint pin as the CLI's, so the builder and the validator have to agree.
   */
  @Test
  public void testCreateSupportBundleWithoutSpecsPassesValidation() {
    ObjectNode body = Json.newObject();
    body.set("components", Json.newArray().add("UniverseLogs"));
    body.put("custom_bash_scripts_enabled", true);
    body.put("custom_ysql_queries_enabled", true);
    body.put("custom_ycql_queries_enabled", true);
    body.put("ybadmin_commands_enabled", true);

    Result result = createSupportBundle(customer.getUuid(), universe.getUniverseUUID(), body);
    assertEquals(OK, result.status());

    SupportBundleFormDataV2 bundleData = submittedBundleData();
    assertEquals(
        List.of("create_universe_logs_bundle"),
        bundleData.filesComponentSpecs.stream()
            .map(spec -> spec.getParams().get(0))
            .collect(Collectors.toList()));
    assertFalse(bundleData.bashComponentSpecs.isEmpty());
    assertFalse(bundleData.ysqlComponentSpecs.isEmpty());
    assertFalse(bundleData.ycqlComponentSpecs.isEmpty());
    assertFalse(bundleData.ybAdminComponentSpecs.isEmpty());
  }

  /** The script groups are off unless flagged, even when components names their types. */
  @Test
  public void testCreateSupportBundleWithoutSpecsOrFlagsLeavesOutTheScriptGroups() {
    ObjectNode body = Json.newObject();
    body.set(
        "components",
        Json.newArray()
            .add("UniverseLogs")
            .add("BashComponent")
            .add("YSQLComponent")
            .add("YCQLComponent")
            .add("YbAdminComponent"));

    Result result = createSupportBundle(customer.getUuid(), universe.getUniverseUUID(), body);
    assertEquals(OK, result.status());

    SupportBundleFormDataV2 bundleData = submittedBundleData();
    assertEquals(EnumSet.of(ComponentType.FilesComponent), bundleData.components);
    assertTrue(isEmpty(bundleData.bashComponentSpecs));
    assertTrue(isEmpty(bundleData.ysqlComponentSpecs));
    assertTrue(isEmpty(bundleData.ycqlComponentSpecs));
    assertTrue(isEmpty(bundleData.ybAdminComponentSpecs));
  }

  @Test
  public void testCreateSupportBundleWithoutSpecsTakesOnlyTheFlaggedGroups() {
    ObjectNode body = Json.newObject();
    body.set("components", Json.newArray().add("UniverseLogs"));
    body.put("custom_bash_scripts_enabled", true);
    body.put("custom_ysql_queries_enabled", false);
    body.put("ybadmin_commands_enabled", true);

    Result result = createSupportBundle(customer.getUuid(), universe.getUniverseUUID(), body);
    assertEquals(OK, result.status());

    SupportBundleFormDataV2 bundleData = submittedBundleData();
    assertEquals(
        EnumSet.of(
            ComponentType.FilesComponent,
            ComponentType.BashComponent,
            ComponentType.YbAdminComponent),
        bundleData.components);
    assertFalse(bundleData.bashComponentSpecs.isEmpty());
    assertFalse(bundleData.ybAdminComponentSpecs.isEmpty());
    assertTrue(isEmpty(bundleData.ysqlComponentSpecs));
    assertTrue(isEmpty(bundleData.ycqlComponentSpecs));
  }

  /** A request with specs, as the CLI sends, keeps them whatever the flags say. */
  @Test
  public void testCreateSupportBundleWithSpecsIgnoresTheGroupFlags() {
    ObjectNode body = Json.newObject();
    body.set("components", Json.newArray().add("BashComponent"));
    body.set(
        "bash_component_specs",
        Json.newArray()
            .add(filesSpecJson("collect_top_ps_pmap_stats", "collect_top_ps_pmap_stats")));
    body.put("custom_bash_scripts_enabled", false);
    body.put("custom_ysql_queries_enabled", true);

    Result result = createSupportBundle(customer.getUuid(), universe.getUniverseUUID(), body);
    assertEquals(OK, result.status());

    SupportBundleFormDataV2 bundleData = submittedBundleData();
    assertEquals(EnumSet.of(ComponentType.BashComponent), bundleData.components);
    assertEquals(
        List.of("collect_top_ps_pmap_stats"),
        bundleData.bashComponentSpecs.stream()
            .map(spec -> spec.getComponentName())
            .collect(Collectors.toList()));
    assertTrue(isEmpty(bundleData.ysqlComponentSpecs));
  }

  /** Group types without their flags leave nothing to collect: a 400, not an empty bundle. */
  @Test
  public void testCreateSupportBundleWithOnlyUnflaggedGroupsIsRejected() {
    ObjectNode body = Json.newObject();
    body.set("components", Json.newArray().add("BashComponent").add("YSQLComponent"));

    Result result =
        assertPlatformException(
            () -> createSupportBundle(customer.getUuid(), universe.getUniverseUUID(), body));
    assertBadRequest(result, "custom_bash_scripts_enabled");
  }

  @Test
  public void testEstimateSupportBundleSizeWithNothingToCollectIsRejected() {
    ObjectNode body = Json.newObject();
    body.set("components", Json.newArray());

    Result result =
        assertPlatformException(
            () -> estimateSupportBundleSize(customer.getUuid(), universe.getUniverseUUID(), body));
    assertBadRequest(result, "Nothing to collect");
  }

  private static boolean isEmpty(List<?> specs) {
    return specs == null || specs.isEmpty();
  }

  @Test
  public void testCreateSupportBundleMapsSnakeCaseRequest() {
    ObjectNode body = ybaComponentRequest();
    body.set(
        "components",
        Json.newArray().add("YBAComponent").add("YbaMetadata").add("ApplicationLogs"));
    body.put("start_date", "2024-01-01T00:00:00Z");
    body.put("end_date", "2024-01-02T00:00:00Z");
    body.put("max_core_file_size", 4096);
    body.put("max_num_recent_cores", 3);
    body.put("filter_pg_audit_logs", true);
    body.put("prom_export_type", "REMOTE_READ");
    body.put("prom_metrics_format", "PROM_CHUNK");
    body.put("prom_dump_down_sample", false);
    body.put("step_prom_dump_secs", 30);
    body.put("prom_dump_start_date", "2024-01-01T06:00:00Z");
    body.put("prom_dump_end_date", "2024-01-01T12:00:00Z");
    body.set("prometheus_metrics_types", Json.newArray().add("MASTER_EXPORT").add("NODE_EXPORT"));

    Result result = createSupportBundle(customer.getUuid(), universe.getUniverseUUID(), body);
    assertEquals(OK, result.status());

    JsonNode json = Json.parse(contentAsString(result));
    assertEquals(fakeTaskUUID.toString(), json.get("task_uuid").asText());
    SupportBundleV2 created =
        SupportBundleV2.getOrNotFound(UUID.fromString(json.get("resource_uuid").asText()));
    assertEquals(universe.getUniverseUUID(), created.getScopeUUID());

    SupportBundleFormDataV2 bundleData = submittedBundleData();
    assertEquals(
        EnumSet.of(
            ComponentType.YBAComponent, ComponentType.YbaMetadata, ComponentType.ApplicationLogs),
        bundleData.components);
    assertEquals("ApplicationLogs", bundleData.ybaComponentSpecs.get(0).getComponentName());
    assertEquals("bin/yba_utils.sh", bundleData.ybaComponentSpecs.get(0).getScriptPath());
    assertEquals(
        List.of(
            "create_application_logs_bundle",
            "--remote_tar_path",
            "/tmp/application-logs-${bundleUuid}.tar.gz"),
        bundleData.ybaComponentSpecs.get(0).getParams());
    assertEquals(Instant.parse("2024-01-01T00:00:00Z"), instantOf(bundleData.startDate));
    assertEquals(Instant.parse("2024-01-02T00:00:00Z"), instantOf(bundleData.endDate));
    assertEquals(Instant.parse("2024-01-01T06:00:00Z"), instantOf(bundleData.promDumpStartDate));
    assertEquals(Instant.parse("2024-01-01T12:00:00Z"), instantOf(bundleData.promDumpEndDate));
    assertEquals(4096L, bundleData.maxCoreFileSize);
    assertEquals(3, bundleData.maxNumRecentCores);
    assertTrue(bundleData.filterPgAuditLogs);
    assertFalse(bundleData.promDumpDownSample);
    assertEquals(PromExportType.REMOTE_READ, bundleData.promExportType);
    assertEquals(PrometheusMetricsFormat.PROM_CHUNK, bundleData.promMetricsFormat);
    assertEquals(Integer.valueOf(30), bundleData.stepPromDumpSecs);
    assertEquals(
        EnumSet.of(PrometheusMetricsType.MASTER_EXPORT, PrometheusMetricsType.NODE_EXPORT),
        bundleData.prometheusMetricsTypes);
  }

  @Test
  public void testCreateSupportBundleK8sKeepsNodeExportWhileSidecarEnabled() {
    assertEquals(
        EnumSet.of(PrometheusMetricsType.MASTER_EXPORT, PrometheusMetricsType.NODE_EXPORT),
        submittedK8sPrometheusTypes(SUPPORTED_VERSION, "true" /* key */));
  }

  // The pods may still run the sidecar.
  @Test
  public void testCreateSupportBundleK8sDropsNodeExportWithKeyOff() {
    assertEquals(
        EnumSet.of(PrometheusMetricsType.MASTER_EXPORT),
        submittedK8sPrometheusTypes(SUPPORTED_VERSION, "false" /* key */));
  }

  @Test
  public void testCreateSupportBundleK8sDropsNodeExportBeforeSupportedVersion() {
    assertEquals(
        EnumSet.of(PrometheusMetricsType.MASTER_EXPORT),
        submittedK8sPrometheusTypes("2026.1.2.0-b100", "true" /* key */));
  }

  /**
   * Requests MASTER_EXPORT and NODE_EXPORT for a new Kubernetes universe at the given DB version
   * with the given universe-scoped key, and returns the Prometheus types handed to the task.
   */
  private EnumSet<PrometheusMetricsType> submittedK8sPrometheusTypes(
      String ybSoftwareVersion, String key) {
    Universe k8s =
        ModelFactory.createUniverse("k8s-universe-v2", customer.getId(), CloudType.kubernetes);
    k8s =
        Universe.saveDetails(
            k8s.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              details.getPrimaryCluster().userIntent.ybSoftwareVersion = ybSoftwareVersion;
              u.setUniverseDetails(details);
            });
    RuntimeConfigEntry.upsert(k8s, "yb.kubernetes.node_exporter.enabled", key);
    ObjectNode body = ybaComponentRequest();
    body.set("prometheus_metrics_types", Json.newArray().add("MASTER_EXPORT").add("NODE_EXPORT"));

    Result result = createSupportBundle(customer.getUuid(), k8s.getUniverseUUID(), body);
    assertEquals(OK, result.status());
    return EnumSet.copyOf(submittedBundleData().prometheusMetricsTypes);
  }

  /**
   * Anything the request leaves out has to fall back to the form's own defaults, which is why the
   * mapper fills an already-constructed form instead of letting MapStruct instantiate one.
   */
  @Test
  public void testCreateSupportBundlePreservesFormDefaults() {
    Result result =
        createSupportBundle(customer.getUuid(), universe.getUniverseUUID(), ybaComponentRequest());
    assertEquals(OK, result.status());

    SupportBundleFormDataV2 bundleData = submittedBundleData();
    assertEquals(1, bundleData.maxNumRecentCores);
    assertEquals(25000000000L, bundleData.maxCoreFileSize);
    assertEquals(PromExportType.PROMQL, bundleData.promExportType);
    assertEquals(PrometheusMetricsFormat.PROMQL_JSON, bundleData.promMetricsFormat);
    assertEquals(PrometheusMetricsFormat.PROM_CHUNK, bundleData.paMetricsFormat);
    assertTrue(bundleData.promDumpDownSample);
    assertFalse(bundleData.filterPgAuditLogs);
    assertTrue(bundleData.prometheusMetricsTypes.isEmpty());
    assertTrue(bundleData.promQueries.isEmpty());
    // Omitted dates are resolved server side into a trailing 24 hour window.
    assertEquals(
        TimeUnit.HOURS.toMillis(24), bundleData.endDate.getTime() - bundleData.startDate.getTime());
  }

  /** Creates are audited from the spec now, so no audit entry means the metadata regressed. */
  @Test
  public void testCreateSupportBundleIsAudited() {
    Result result =
        createSupportBundle(customer.getUuid(), universe.getUniverseUUID(), ybaComponentRequest());
    assertEquals(OK, result.status());

    List<Audit> audits = Audit.getAll(customer.getUuid());
    assertEquals(1, audits.size());
    assertEquals(Audit.TargetType.SupportBundle, audits.get(0).getTarget());
    assertEquals(Audit.ActionType.Create, audits.get(0).getAction());
    assertEquals(fakeTaskUUID, audits.get(0).getTaskUUID());
  }

  /* ==== Node selection ==== */

  /** Adds named nodes to the universe so node selection has something to match against. */
  private List<String> addUniverseNodes(String... nodeNames) {
    Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> {
          UniverseDefinitionTaskParams details = u.getUniverseDetails();
          details.nodeDetailsSet = new HashSet<>();
          for (String nodeName : nodeNames) {
            NodeDetails node = new NodeDetails();
            node.nodeName = nodeName;
            node.placementUuid = details.getPrimaryCluster().uuid;
            details.nodeDetailsSet.add(node);
          }
          u.setUniverseDetails(details);
        });
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    return List.of(nodeNames);
  }

  @Test
  public void testCreateSupportBundleWithMatchingNodeNames() {
    addUniverseNodes("node-1", "node-2", "node-3");
    ObjectNode body = ybaComponentRequest();
    body.set("node_names", Json.newArray().add("node-1").add("node-3"));

    Result result = createSupportBundle(customer.getUuid(), universe.getUniverseUUID(), body);
    assertEquals(OK, result.status());

    assertEquals(List.of("node-1", "node-3"), submittedBundleData().nodeNames);
    SupportBundleV2 created =
        SupportBundleV2.getOrNotFound(
            UUID.fromString(Json.parse(contentAsString(result)).get("resource_uuid").asText()));
    assertEquals(List.of("node-1", "node-3"), created.getBundleDetails().getNodeNames());
  }

  /**
   * A single stale name should not block collection from the nodes that do exist, but it must not
   * survive into what gets persisted either, so the bundle manifest names only real targets.
   */
  @Test
  public void testCreateSupportBundleNarrowsPartiallyMatchingNodeNames() {
    addUniverseNodes("node-1", "node-2");
    ObjectNode body = ybaComponentRequest();
    body.set("node_names", Json.newArray().add("node-1").add("gone-node"));

    Result result = createSupportBundle(customer.getUuid(), universe.getUniverseUUID(), body);
    assertEquals(OK, result.status());

    assertEquals(List.of("node-1"), submittedBundleData().nodeNames);
    SupportBundleV2 created =
        SupportBundleV2.getOrNotFound(
            UUID.fromString(Json.parse(contentAsString(result)).get("resource_uuid").asText()));
    assertEquals(List.of("node-1"), created.getBundleDetails().getNodeNames());
  }

  @Test
  public void testCreateSupportBundleRejectsFullyUnmatchedNodeNames() {
    addUniverseNodes("node-1", "node-2");
    ObjectNode body = ybaComponentRequest();
    body.set("node_names", Json.newArray().add("gone-1").add("gone-2"));

    Result result =
        assertPlatformException(
            () -> createSupportBundle(customer.getUuid(), universe.getUniverseUUID(), body));
    assertEquals(BAD_REQUEST, result.status());
  }

  @Test
  public void testCreateSupportBundleRejectsSingleUnmatchedNodeName() {
    addUniverseNodes("node-1", "node-2");
    ObjectNode body = ybaComponentRequest();
    body.set("node_names", Json.newArray().add("gone-1"));

    Result result =
        assertPlatformException(
            () -> createSupportBundle(customer.getUuid(), universe.getUniverseUUID(), body));
    assertEquals(BAD_REQUEST, result.status());
  }

  /** Omitting the list has to keep meaning "every node", or existing callers change behaviour. */
  @Test
  public void testCreateSupportBundleWithoutNodeNamesLeavesSelectionUnset() {
    addUniverseNodes("node-1", "node-2");

    Result result =
        createSupportBundle(customer.getUuid(), universe.getUniverseUUID(), ybaComponentRequest());
    assertEquals(OK, result.status());

    assertNull(submittedBundleData().nodeNames);
  }

  @Test
  public void testEstimateSupportBundleSizeRejectsUnmatchedNodeNames() {
    addUniverseNodes("node-1");
    ObjectNode body = ybaComponentRequest();
    body.set("node_names", Json.newArray().add("gone-1"));

    Result result =
        assertPlatformException(
            () -> estimateSupportBundleSize(customer.getUuid(), universe.getUniverseUUID(), body));
    assertEquals(BAD_REQUEST, result.status());
  }

  /** A YBA-only bundle has no universe, so there is nothing for a node name to refer to. */
  @Test
  public void testCreateYbaSupportBundleRejectsNodeNames() {
    ObjectNode body = ybaComponentRequest();
    body.set("node_names", Json.newArray().add("node-1"));

    Result result = assertPlatformException(() -> createYbaSupportBundle(customer.getUuid(), body));
    assertEquals(BAD_REQUEST, result.status());
  }

  /**
   * A request that sends any spec list is used as sent, so a component it names without a list of
   * its own is rejected rather than filled in from the manifest.
   */
  @Test
  public void testCreateSupportBundleWithoutRequiredSpecs() {
    ObjectNode body = ybaComponentRequest();
    body.set("components", Json.newArray().add("YBAComponent").add("FilesComponent"));

    Result result =
        assertPlatformException(
            () -> createSupportBundle(customer.getUuid(), universe.getUniverseUUID(), body));
    assertEquals(BAD_REQUEST, result.status());
  }

  /* ==== Create YBA-only Support Bundle ==== */

  @Test
  public void testCreateYbaSupportBundle() {
    Result result = createYbaSupportBundle(customer.getUuid(), ybaComponentRequest());
    assertEquals(OK, result.status());

    JsonNode json = Json.parse(contentAsString(result));
    assertEquals(fakeTaskUUID.toString(), json.get("task_uuid").asText());
    SupportBundleV2 created =
        SupportBundleV2.getOrNotFound(UUID.fromString(json.get("resource_uuid").asText()));
    assertTrue(created.isYbaOnly());
    assertEquals(customer.getUuid(), created.getCustomerUUID());

    assertEquals(EnumSet.of(ComponentType.YBAComponent), submittedBundleData().components);
  }

  /** A YBA-only bundle has no universe, so node-level and universe-scoped components cannot run. */
  @Test
  public void testCreateYbaSupportBundleRejectsUniverseComponents() {
    ObjectNode body = ybaComponentRequest();
    body.set("components", Json.newArray().add("YBAComponent").add("UniverseLogs"));

    Result result = assertPlatformException(() -> createYbaSupportBundle(customer.getUuid(), body));
    assertEquals(BAD_REQUEST, result.status());
  }

  /* ==== Estimate Support Bundle Size ==== */

  @Test
  public void testEstimateSupportBundleSize() {
    Result result =
        estimateSupportBundleSize(
            customer.getUuid(), universe.getUniverseUUID(), ybaComponentRequest());
    assertEquals(OK, result.status());

    // No node is reachable under test, so only the YBA-scoped estimate contributes; sizes are
    // keyed by the requested sub-component.
    JsonNode data = Json.parse(contentAsString(result)).get("data");
    assertEquals(
        YBA_ESTIMATE_SCRIPT_SIZE,
        data.get(SupportBundleV2EstimateRegistry.YBA_NODE_KEY).get("ApplicationLogs").asLong());
  }

  /**
   * The estimate fills the specs as create does. No node is reachable here, so each flag shows in
   * the status: a group type alone has nothing to collect without its flag, and its group with it.
   */
  @Test
  public void testEstimateSupportBundleSizeAppliesEachGroupFlag() {
    Map.of(
            "BashComponent", "custom_bash_scripts_enabled",
            "YSQLComponent", "custom_ysql_queries_enabled",
            "YCQLComponent", "custom_ycql_queries_enabled",
            "YbAdminComponent", "ybadmin_commands_enabled")
        .forEach(
            (type, flag) -> {
              ObjectNode body = Json.newObject();
              body.set("components", Json.newArray().add(type));

              Result without =
                  assertPlatformException(
                      () ->
                          estimateSupportBundleSize(
                              customer.getUuid(), universe.getUniverseUUID(), body));
              assertEquals(type, BAD_REQUEST, without.status());
              assertErrorResponse(without, "Nothing to collect");

              body.put(flag, true);
              Result with =
                  estimateSupportBundleSize(customer.getUuid(), universe.getUniverseUUID(), body);
              assertEquals(type, OK, with.status());
            });
  }

  @Test
  public void testEstimateYbaSupportBundleSize() {
    Result result = estimateYbaSupportBundleSize(customer.getUuid(), ybaComponentRequest());
    assertEquals(OK, result.status());

    JsonNode data = Json.parse(contentAsString(result)).get("data");
    assertEquals(
        YBA_ESTIMATE_SCRIPT_SIZE,
        data.get(SupportBundleV2EstimateRegistry.YBA_NODE_KEY).get("ApplicationLogs").asLong());
  }

  /** The estimate runs the spec's script on the YBA host, so it is held to the same pin. */
  @Test
  public void testEstimateSupportBundleSizeRejectsForeignEntrypoint() {
    ObjectNode body = ybaComponentRequest();
    ((ObjectNode) body.get("yba_component_specs").get(0))
        .set("params", Json.newArray().add("bash").add("-c").add("id"));

    Result result =
        assertPlatformException(
            () -> estimateSupportBundleSize(customer.getUuid(), universe.getUniverseUUID(), body));
    assertEquals(BAD_REQUEST, result.status());
  }

  /** A YBA-only estimate has no universe, so universe-scoped components cannot be estimated. */
  @Test
  public void testEstimateYbaSupportBundleSizeRejectsUniverseComponents() {
    ObjectNode body = ybaComponentRequest();
    body.set("components", Json.newArray().add("YBAComponent").add("UniverseLogs"));

    Result result =
        assertPlatformException(() -> estimateYbaSupportBundleSize(customer.getUuid(), body));
    assertEquals(BAD_REQUEST, result.status());
  }

  /**
   * The prom dump window must be given as a pair. Rejecting a half-specified one proves the
   * snake_case prom fields really do reach the form, since two nulls would validate cleanly.
   */
  @Test
  public void testEstimateSupportBundleSizeWithHalfOpenPromWindow() {
    ObjectNode body = ybaComponentRequest();
    body.set("components", Json.newArray().add("PrometheusMetrics"));
    body.put("prom_dump_start_date", "2024-01-01T06:00:00Z");

    Result result =
        assertPlatformException(
            () -> estimateSupportBundleSize(customer.getUuid(), universe.getUniverseUUID(), body));
    assertEquals(BAD_REQUEST, result.status());
  }

  /* ==== Get Support Bundle ==== */

  @Test
  public void testGetSupportBundle() {
    SupportBundleV2 bundle = createUniverseBundle(SupportBundleV2StatusType.Success);

    Result result =
        getSupportBundle(customer.getUuid(), universe.getUniverseUUID(), bundle.getBundleUUID());
    assertEquals(OK, result.status());

    JsonNode json = Json.parse(contentAsString(result));
    assertEquals(bundle.getBundleUUID().toString(), json.get("info").get("uuid").asText());
    assertEquals("Success", json.get("info").get("status").asText());
    assertEquals(
        universe.getUniverseUUID().toString(), json.get("info").get("scope_uuid").asText());
    assertEquals("YBAComponent", json.get("spec").get("components").get(0).asText());
    // The archive itself was never written, so it contributes no size.
    assertEquals(0, json.get("info").get("size_in_bytes").asLong());
    Date creationDate = reload(bundle).getCreationDate();
    assertEquals(instantOf(creationDate), instantOf(json.get("info").get("creation_date")));
    assertEquals(
        instantOf(new SupportBundleUtil().getDateNDaysAfter(creationDate, retentionDays())),
        instantOf(json.get("info").get("expiration_date")));
  }

  /**
   * The node selection has to survive onto the read model, otherwise a two node bundle taken from a
   * thirty node universe is indistinguishable from one where twenty eight nodes silently failed.
   */
  @Test
  public void testGetSupportBundleReturnsNodeNames() {
    addUniverseNodes("node-1", "node-2");
    ObjectNode body = ybaComponentRequest();
    body.set("node_names", Json.newArray().add("node-1"));
    Result created = createSupportBundle(customer.getUuid(), universe.getUniverseUUID(), body);
    assertEquals(OK, created.status());
    UUID bundleUUID =
        UUID.fromString(Json.parse(contentAsString(created)).get("resource_uuid").asText());

    Result result = getSupportBundle(customer.getUuid(), universe.getUniverseUUID(), bundleUUID);
    assertEquals(OK, result.status());

    JsonNode nodeNames = Json.parse(contentAsString(result)).get("spec").get("node_names");
    assertEquals(1, nodeNames.size());
    assertEquals("node-1", nodeNames.get(0).asText());
  }

  /** A bundle collected from every node reports no selection rather than listing them all. */
  @Test
  public void testGetSupportBundleWithoutNodeSelectionOmitsNodeNames() {
    SupportBundleV2 bundle = createUniverseBundle(SupportBundleV2StatusType.Success);

    Result result =
        getSupportBundle(customer.getUuid(), universe.getUniverseUUID(), bundle.getBundleUUID());
    assertEquals(OK, result.status());

    JsonNode spec = Json.parse(contentAsString(result)).get("spec");
    assertTrue(spec.get("node_names") == null || spec.get("node_names").isNull());
  }

  /**
   * A bundle is stamped with a creation date as soon as it is requested, but only expires once it
   * has succeeded and therefore actually occupies disk.
   */
  @Test
  public void testGetIncompleteSupportBundleHasNoExpirationDate() {
    SupportBundleV2 bundle = createUniverseBundle(SupportBundleV2StatusType.Running);

    Result result =
        getSupportBundle(customer.getUuid(), universe.getUniverseUUID(), bundle.getBundleUUID());
    assertEquals(OK, result.status());

    JsonNode info = Json.parse(contentAsString(result)).get("info");
    assertEquals(instantOf(reload(bundle).getCreationDate()), instantOf(info.get("creation_date")));
    // Null properties are dropped from v2 responses rather than serialized as null.
    assertFalse(info.has("expiration_date"));
    assertEquals(0, info.get("size_in_bytes").asLong());
  }

  @Test
  public void testGetSupportBundleWithUnknownBundle() {
    Result result =
        assertPlatformException(
            () ->
                getSupportBundle(
                    customer.getUuid(), universe.getUniverseUUID(), UUID.randomUUID()));
    assertEquals(NOT_FOUND, result.status());
  }

  @Test
  public void testGetSupportBundleWithUnknownUniverse() {
    Result result =
        assertPlatformException(
            () -> getSupportBundle(customer.getUuid(), UUID.randomUUID(), UUID.randomUUID()));
    assertEquals(NOT_FOUND, result.status());
  }

  @Test
  public void testGetSupportBundleWithUniverseOfAnotherCustomer() {
    Customer otherCustomer = ModelFactory.testCustomer("tc2", "other@customer.com");
    Universe otherUniverse =
        ModelFactory.createUniverse("other-universe-v2", otherCustomer.getId());
    SupportBundleV2 bundle = createUniverseBundle(SupportBundleV2StatusType.Success);

    Result result =
        assertPlatformException(
            () ->
                getSupportBundle(
                    customer.getUuid(), otherUniverse.getUniverseUUID(), bundle.getBundleUUID()));
    assertEquals(NOT_FOUND, result.status());
  }

  /**
   * Authorization only covers the universe in the path, so the bundle itself has to be tied back to
   * it. Both universes belong to the caller here, which is what makes this distinct from
   * testGetSupportBundleWithUniverseOfAnotherCustomer.
   */
  @Test
  public void testGetSupportBundleOfAnotherUniverseOfSameCustomer() {
    Universe otherUniverse = ModelFactory.createUniverse("sibling-universe-v2", customer.getId());
    SupportBundleV2 bundle = createUniverseBundle(otherUniverse, SupportBundleV2StatusType.Success);

    Result result =
        assertPlatformException(
            () ->
                getSupportBundle(
                    customer.getUuid(), universe.getUniverseUUID(), bundle.getBundleUUID()));
    assertEquals(NOT_FOUND, result.status());
  }

  /* ==== Page List Support Bundles ==== */

  @Test
  public void testPageListSupportBundles() {
    createUniverseBundle(SupportBundleV2StatusType.Success);
    createUniverseBundle(SupportBundleV2StatusType.Running);

    Result result =
        pageListSupportBundles(customer.getUuid(), universe.getUniverseUUID(), Json.newObject());
    assertEquals(OK, result.status());

    JsonNode json = Json.parse(contentAsString(result));
    assertEquals(2, json.get("total_count").asInt());
    assertEquals(2, json.get("entities").size());
    assertFalse(json.get("has_next").asBoolean());
    assertFalse(json.get("has_prev").asBoolean());
  }

  @Test
  public void testPageListSupportBundlesWithUnknownUniverse() {
    Result result =
        assertPlatformException(
            () -> pageListSupportBundles(customer.getUuid(), UUID.randomUUID(), Json.newObject()));
    assertEquals(NOT_FOUND, result.status());
  }

  /** Ascending is the default, so listing newest first has to be asked for explicitly. */
  @Test
  public void testPageListSupportBundlesOrdersByCreationDate() {
    SupportBundleV2 oldest = createUniverseBundleCreatedAt("2024-01-01T00:00:00Z");
    SupportBundleV2 middle = createUniverseBundleCreatedAt("2024-02-01T00:00:00Z");
    SupportBundleV2 newest = createUniverseBundleCreatedAt("2024-03-01T00:00:00Z");

    Result ascending =
        pageListSupportBundles(
            customer.getUuid(), universe.getUniverseUUID(), pageRequest(null, null, "ASC"));
    assertEquals(OK, ascending.status());
    assertEquals(
        List.of(
            oldest.getBundleUUID().toString(),
            middle.getBundleUUID().toString(),
            newest.getBundleUUID().toString()),
        pagedUuids(ascending));

    Result descending =
        pageListSupportBundles(
            customer.getUuid(), universe.getUniverseUUID(), pageRequest(null, null, "DESC"));
    assertEquals(OK, descending.status());
    assertEquals(
        List.of(
            newest.getBundleUUID().toString(),
            middle.getBundleUUID().toString(),
            oldest.getBundleUUID().toString()),
        pagedUuids(descending));
  }

  @Test
  public void testPageListSupportBundlesHonorsOffsetAndLimit() {
    createUniverseBundleCreatedAt("2024-01-01T00:00:00Z");
    SupportBundleV2 middle = createUniverseBundleCreatedAt("2024-02-01T00:00:00Z");
    createUniverseBundleCreatedAt("2024-03-01T00:00:00Z");

    Result result =
        pageListSupportBundles(
            customer.getUuid(), universe.getUniverseUUID(), pageRequest(1, 1, "ASC"));
    assertEquals(OK, result.status());

    JsonNode json = Json.parse(contentAsString(result));
    // total_count counts every matching row, not just the ones on this page.
    assertEquals(3, json.get("total_count").asInt());
    assertTrue(json.get("has_prev").asBoolean());
    assertTrue(json.get("has_next").asBoolean());
    assertEquals(List.of(middle.getBundleUUID().toString()), pagedUuids(result));
  }

  @Test
  public void testPageListSupportBundlesWithLimitOutOfBounds() {
    for (int limit : new int[] {0, 501}) {
      Result result =
          assertPlatformException(
              () ->
                  pageListSupportBundles(
                      customer.getUuid(),
                      universe.getUniverseUUID(),
                      pageRequest(null, limit, null)));
      assertEquals(BAD_REQUEST, result.status());
    }
  }

  /** A sibling universe's bundles belong to the caller but must not leak into this page. */
  @Test
  public void testPageListSupportBundlesExcludesOtherUniverses() {
    Universe otherUniverse = ModelFactory.createUniverse("sibling-universe-v2", customer.getId());
    createUniverseBundle(otherUniverse, SupportBundleV2StatusType.Success);
    SupportBundleV2 bundle = createUniverseBundle(SupportBundleV2StatusType.Success);

    Result result =
        pageListSupportBundles(customer.getUuid(), universe.getUniverseUUID(), Json.newObject());
    assertEquals(OK, result.status());

    JsonNode json = Json.parse(contentAsString(result));
    assertEquals(1, json.get("total_count").asInt());
    assertEquals(List.of(bundle.getBundleUUID().toString()), pagedUuids(result));
  }

  /* ==== Delete Support Bundle ==== */

  @Test
  public void testDeleteSupportBundleWithUnknownBundle() {
    Result result =
        assertPlatformException(
            () ->
                deleteSupportBundle(
                    customer.getUuid(), universe.getUniverseUUID(), UUID.randomUUID()));
    assertEquals(NOT_FOUND, result.status());
  }

  /** A bundle that is still being collected is a state conflict, not a missing resource. */
  @Test
  public void testDeleteRunningSupportBundleReturnsConflict() {
    SupportBundleV2 bundle = createUniverseBundle(SupportBundleV2StatusType.Running);

    Result result =
        assertPlatformException(
            () ->
                deleteSupportBundle(
                    customer.getUuid(), universe.getUniverseUUID(), bundle.getBundleUUID()));
    assertEquals(CONFLICT, result.status());
  }

  @Test
  public void testDeleteSupportBundleOfAnotherUniverseOfSameCustomer() {
    Universe otherUniverse = ModelFactory.createUniverse("sibling-universe-v2", customer.getId());
    SupportBundleV2 bundle = createUniverseBundle(otherUniverse, SupportBundleV2StatusType.Success);

    Result result =
        assertPlatformException(
            () ->
                deleteSupportBundle(
                    customer.getUuid(), universe.getUniverseUUID(), bundle.getBundleUUID()));
    assertEquals(NOT_FOUND, result.status());
  }

  /* ==== Download Support Bundle ==== */

  @Test
  public void testDownloadSupportBundleWithUnknownBundle() {
    Result result =
        assertPlatformException(
            () ->
                downloadSupportBundle(
                    customer.getUuid(), universe.getUniverseUUID(), UUID.randomUUID()));
    assertEquals(NOT_FOUND, result.status());
  }

  @Test
  public void testDownloadIncompleteSupportBundle() {
    SupportBundleV2 bundle = createUniverseBundle(SupportBundleV2StatusType.Running);

    Result result =
        assertPlatformException(
            () ->
                downloadSupportBundle(
                    customer.getUuid(), universe.getUniverseUUID(), bundle.getBundleUUID()));
    assertEquals(NOT_FOUND, result.status());
  }

  @Test
  public void testDownloadSupportBundleOfAnotherUniverseOfSameCustomer() {
    Universe otherUniverse = ModelFactory.createUniverse("sibling-universe-v2", customer.getId());
    SupportBundleV2 bundle = createUniverseBundle(otherUniverse, SupportBundleV2StatusType.Success);

    Result result =
        assertPlatformException(
            () ->
                downloadSupportBundle(
                    customer.getUuid(), universe.getUniverseUUID(), bundle.getBundleUUID()));
    assertEquals(NOT_FOUND, result.status());
  }

  /* ==== YBA-only Support Bundles ==== */

  @Test
  public void testGetYbaSupportBundle() {
    SupportBundleV2 bundle = createYbaBundle(customer, SupportBundleV2StatusType.Success);

    Result result = getYbaSupportBundle(customer.getUuid(), bundle.getBundleUUID());
    assertEquals(OK, result.status());

    JsonNode json = Json.parse(contentAsString(result));
    assertEquals(bundle.getBundleUUID().toString(), json.get("info").get("uuid").asText());
    assertEquals(customer.getUuid().toString(), json.get("info").get("customer_uuid").asText());
  }

  @Test
  public void testGetYbaSupportBundleWithUnknownBundle() {
    Result result =
        assertPlatformException(() -> getYbaSupportBundle(customer.getUuid(), UUID.randomUUID()));
    assertEquals(NOT_FOUND, result.status());
  }

  /** A bundle owned by another customer must not be distinguishable from one that never existed. */
  @Test
  public void testGetYbaSupportBundleOfAnotherCustomer() {
    Customer otherCustomer = ModelFactory.testCustomer("tc2", "other@customer.com");
    SupportBundleV2 bundle = createYbaBundle(otherCustomer, SupportBundleV2StatusType.Success);

    Result result =
        assertPlatformException(
            () -> getYbaSupportBundle(customer.getUuid(), bundle.getBundleUUID()));
    assertEquals(NOT_FOUND, result.status());
  }

  @Test
  public void testDeleteRunningYbaSupportBundleReturnsConflict() {
    SupportBundleV2 bundle = createYbaBundle(customer, SupportBundleV2StatusType.Running);

    Result result =
        assertPlatformException(
            () -> deleteYbaSupportBundle(customer.getUuid(), bundle.getBundleUUID()));
    assertEquals(CONFLICT, result.status());
  }

  @Test
  public void testDeleteYbaSupportBundleWithUnknownBundle() {
    Result result =
        assertPlatformException(
            () -> deleteYbaSupportBundle(customer.getUuid(), UUID.randomUUID()));
    assertEquals(NOT_FOUND, result.status());
  }

  @Test
  public void testDownloadYbaSupportBundleWithUnknownBundle() {
    Result result =
        assertPlatformException(
            () -> downloadYbaSupportBundle(customer.getUuid(), UUID.randomUUID()));
    assertEquals(NOT_FOUND, result.status());
  }

  /**
   * The YBA-only page is scoped to the calling customer, and a universe bundle is not YBA-only even
   * when the caller owns the universe.
   */
  @Test
  public void testPageListYbaSupportBundles() {
    Customer otherCustomer = ModelFactory.testCustomer("tc2", "other@customer.com");
    createYbaBundle(otherCustomer, SupportBundleV2StatusType.Success);
    createUniverseBundle(SupportBundleV2StatusType.Success);
    SupportBundleV2 bundle = createYbaBundle(customer, SupportBundleV2StatusType.Success);

    Result result = pageListYbaSupportBundles(customer.getUuid(), Json.newObject());
    assertEquals(OK, result.status());

    JsonNode json = Json.parse(contentAsString(result));
    assertEquals(1, json.get("total_count").asInt());
    assertFalse(json.get("has_next").asBoolean());
    assertEquals(List.of(bundle.getBundleUUID().toString()), pagedUuids(result));
  }

  @Test
  public void testPageListYbaSupportBundlesHonorsLimit() {
    createYbaBundle(customer, SupportBundleV2StatusType.Success);
    createYbaBundle(customer, SupportBundleV2StatusType.Running);

    Result result = pageListYbaSupportBundles(customer.getUuid(), pageRequest(null, 1, null));
    assertEquals(OK, result.status());

    JsonNode json = Json.parse(contentAsString(result));
    assertEquals(2, json.get("total_count").asInt());
    assertEquals(1, json.get("entities").size());
    assertTrue(json.get("has_next").asBoolean());
    assertFalse(json.get("has_prev").asBoolean());
  }

  /** The page is reachable only for the caller's own customer, which authorization enforces. */
  @Test
  public void testPageListYbaSupportBundlesOfAnotherCustomer() {
    Customer otherCustomer = ModelFactory.testCustomer("tc2", "other@customer.com");
    createYbaBundle(otherCustomer, SupportBundleV2StatusType.Success);

    Result result = pageListYbaSupportBundles(otherCustomer.getUuid(), Json.newObject());
    assertEquals(UNAUTHORIZED, result.status());
  }

  /* ==== List Support Bundle Components ==== */

  @Test
  public void testListSupportBundleComponents() {
    Result result = listSupportBundleComponents(customer.getUuid());
    assertEquals(OK, result.status());

    JsonNode json = Json.parse(contentAsString(result));
    assertEquals(ComponentType.values().length, json.size());
  }
}
