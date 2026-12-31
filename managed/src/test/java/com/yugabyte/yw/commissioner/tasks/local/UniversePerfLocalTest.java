// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.local;

import static com.yugabyte.yw.common.AssertHelper.assertOk;
import static com.yugabyte.yw.common.Util.YUGABYTE_DB;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertTrue;
import static play.test.Helpers.contentAsString;

import com.fasterxml.jackson.databind.JsonNode;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.FakeApiHelper;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import java.time.Duration;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.stream.Collectors;
import lombok.extern.slf4j.Slf4j;
import org.junit.Test;
import play.libs.Json;
import play.mvc.Result;

@Slf4j
public class UniversePerfLocalTest extends LocalProviderUniverseTestBase {

  @Test
  public void testQueryDistributionWithDedicatedMasters() throws InterruptedException {
    UniverseDefinitionTaskParams.UserIntent userIntent = getDefaultUserIntent();
    ApiUtils.configureDedicatedMasterFields(userIntent);
    Universe universe = createUniverse(userIntent);
    List<NodeDetails> tservers = universe.getTServersInPrimaryCluster();
    assertEquals(3, tservers.size());
    assertEquals(3, universe.getMasters().size());
    assertTrue(universe.getMasters().stream().noneMatch(n -> n.isTserver));

    // Give one tserver's pg_stat_statements rows that the API counts.
    NodeDetails queried = tservers.get(0);
    // A new master leader rejects table creation until the tservers heartbeat to it.
    doWithRetry(
        Duration.ofSeconds(2),
        Duration.ofSeconds(60),
        () -> runYsql(universe, queried, "CREATE TABLE perf_test (id int PRIMARY KEY)"));
    runYsql(universe, queried, "INSERT INTO perf_test VALUES (1), (2)");
    runYsql(universe, queried, "SELECT * FROM perf_test");

    Result result =
        FakeApiHelper.doRequestWithAuthToken(
            app,
            "GET",
            "/api/customers/"
                + customer.getUuid()
                + "/universes/"
                + universe.getUniverseUUID()
                + "/query_distribution_suggestions",
            user.createAuthToken());

    // Master-only nodes run no YSQL: querying them would fail the whole call.
    assertOk(result);
    Map<String, JsonNode> detailsByNode = new HashMap<>();
    Json.parse(contentAsString(result))
        .get("details")
        .forEach(detail -> detailsByNode.put(detail.get("node").asText(), detail));
    assertEquals(
        tservers.stream().map(n -> n.nodeName).collect(Collectors.toSet()), detailsByNode.keySet());
    JsonNode queriedDetail = detailsByNode.get(queried.nodeName);
    assertTrue(queriedDetail.toString(), queriedDetail.get("numInsert").asInt() >= 1);
    assertTrue(queriedDetail.toString(), queriedDetail.get("numSelect").asInt() >= 1);
  }

  private void runYsql(Universe universe, NodeDetails node, String statement) {
    ShellResponse response =
        localNodeUniverseManager.runYsqlCommand(node, universe, YUGABYTE_DB, statement, 10);
    if (!response.isSuccess()) {
      throw new RuntimeException(response.getMessage());
    }
  }
}
