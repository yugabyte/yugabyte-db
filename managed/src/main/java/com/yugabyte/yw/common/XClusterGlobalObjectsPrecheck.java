// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common;

import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.INTERNAL_SERVER_ERROR;

import com.fasterxml.jackson.databind.JsonNode;
import com.google.common.annotations.VisibleForTesting;
import com.google.inject.Inject;
import com.google.inject.Singleton;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.CommonUtils;
import com.yugabyte.yw.models.helpers.NodeDetails;
import java.io.IOException;
import java.util.ArrayList;
import java.util.Collection;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.TreeMap;
import java.util.TreeSet;
import java.util.stream.Collectors;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.lang3.StringUtils;
import play.libs.Json;

/**
 * Verifies, before an xCluster config in automatic DDL mode is set up, that the YSQL global objects
 * of the source universe also exist on the target universe.
 *
 * <p>Roles and tablespaces belong to the universe, not to a database: xCluster does not replicate
 * them, and the full copy that bootstraps replication (a backup and restore of the databases) does
 * not carry them over either. In automatic DDL mode the target universe replays each DDL as the
 * role that ran it on the source universe. A DDL run by a role the target lacks, or one that names
 * a tablespace the target lacks, therefore fails on the target and holds up replication.
 *
 * <p>The check goes one way: everything on the source must exist on the target. Roles and
 * tablespaces that exist only on the target are allowed, because the target universe can also serve
 * databases that are not part of this replication.
 */
@Slf4j
@Singleton
public class XClusterGlobalObjectsPrecheck {

  // Roles and tablespaces live in shared catalogs, so any database returns the same rows;
  // template1 exists on every universe.
  private static final String DATABASE = "template1";

  // The query reads two small catalogs. The bound keeps the API request that runs this check short
  // when a node is slow or unreachable.
  @VisibleForTesting static final long QUERY_TIMEOUT_SECS = 30;

  // Upper bound on the names listed per category in the error message; a universe can have
  // thousands of roles.
  @VisibleForTesting static final int MAX_NAMES_LISTED = 10;

  // Built-in roles (pg_*, yb_*) and tablespaces (pg_*) are left out: YBDB creates them itself, and
  // the set differs between YBDB versions. Each role comes with what decides whether a DDL it
  // runs is allowed: the superuser attribute and the roles it is a direct member of.
  @VisibleForTesting
  static final String GLOBAL_OBJECTS_QUERY =
      "SELECT jsonb_build_object("
          + "'roles', (SELECT coalesce(jsonb_agg(jsonb_build_object("
          + "'name', r.rolname, 'superuser', r.rolsuper, 'memberOf', "
          + "(SELECT coalesce(jsonb_agg(g.rolname), '[]'::jsonb)"
          + " FROM pg_catalog.pg_auth_members m"
          + " JOIN pg_catalog.pg_roles g ON g.oid = m.roleid WHERE m.member = r.oid)"
          + ")), '[]'::jsonb)"
          + " FROM pg_catalog.pg_roles r WHERE left(r.rolname, 3) NOT IN ('pg_', 'yb_')), "
          + "'tablespaces', (SELECT coalesce(jsonb_agg(t.spcname), '[]'::jsonb)"
          + " FROM pg_catalog.pg_tablespace t WHERE left(t.spcname, 3) <> 'pg_'))";

  /** A YSQL role with the properties the check compares. */
  @VisibleForTesting
  record Role(boolean superuser, Set<String> memberOf) {}

  /** The global objects of one universe; roles are keyed by role name. */
  @VisibleForTesting
  record GlobalObjects(Map<String, Role> roles, Set<String> tablespaces) {}

  /** What the source universe has and the target universe lacks. All collections are sorted. */
  @VisibleForTesting
  record MissingOnTarget(
      Collection<String> roles,
      Collection<String> superuserRoles,
      Collection<String> roleMemberships,
      Collection<String> tablespaces) {

    boolean isEmpty() {
      return roles.isEmpty()
          && superuserRoles.isEmpty()
          && roleMemberships.isEmpty()
          && tablespaces.isEmpty();
    }
  }

  private final NodeUniverseManager nodeUniverseManager;
  private final RuntimeConfGetter confGetter;

  @Inject
  public XClusterGlobalObjectsPrecheck(
      NodeUniverseManager nodeUniverseManager, RuntimeConfGetter confGetter) {
    this.nodeUniverseManager = nodeUniverseManager;
    this.confGetter = confGetter;
  }

  /**
   * Fails when a YSQL role, role membership, superuser attribute or tablespace of the source
   * universe is missing on the target universe, or when either universe cannot be queried. It
   * changes nothing on the universes, and does nothing when the check is disabled on the source
   * universe through {@link UniverseConfKeys#xClusterAutomaticDdlGlobalObjectsCheckEnabled}.
   *
   * @throws PlatformServiceException with BAD_REQUEST and the list of missing objects, or with
   *     INTERNAL_SERVER_ERROR when the global objects of a universe cannot be fetched
   */
  public void verifyGlobalObjectsExistOnTarget(Universe sourceUniverse, Universe targetUniverse) {
    if (!confGetter.getConfForScope(
        sourceUniverse, UniverseConfKeys.xClusterAutomaticDdlGlobalObjectsCheckEnabled)) {
      log.info(
          "Skipping the global objects check between source universe {} and target universe {}"
              + " because {} is false on the source universe",
          sourceUniverse.getUniverseUUID(),
          targetUniverse.getUniverseUUID(),
          UniverseConfKeys.xClusterAutomaticDdlGlobalObjectsCheckEnabled.getKey());
      return;
    }

    MissingOnTarget missingOnTarget =
        findMissingOnTarget(fetchGlobalObjects(sourceUniverse), fetchGlobalObjects(targetUniverse));
    if (missingOnTarget.isEmpty()) {
      log.info(
          "All YSQL roles and tablespaces of source universe {} exist on target universe {}",
          sourceUniverse.getUniverseUUID(),
          targetUniverse.getUniverseUUID());
      return;
    }
    // The error message lists only the first names of each category; the log has all of them.
    log.error(
        "YSQL global objects of source universe {} that are missing on target universe {}: {}",
        sourceUniverse.getUniverseUUID(),
        targetUniverse.getUniverseUUID(),
        missingOnTarget);
    throw new PlatformServiceException(
        BAD_REQUEST, buildErrorMessage(missingOnTarget, sourceUniverse, targetUniverse));
  }

  @VisibleForTesting
  static MissingOnTarget findMissingOnTarget(GlobalObjects source, GlobalObjects target) {
    Set<String> missingRoles = new TreeSet<>(source.roles().keySet());
    missingRoles.removeAll(target.roles().keySet());

    List<String> superuserRoles = new ArrayList<>();
    List<String> roleMemberships = new ArrayList<>();
    // TreeMap: report the roles in a stable order.
    new TreeMap<>(source.roles())
        .forEach(
            (roleName, sourceRole) -> {
              Role targetRole = target.roles().get(roleName);
              if (targetRole == null) {
                // Already reported as a missing role.
                return;
              }
              if (sourceRole.superuser() && !targetRole.superuser()) {
                superuserRoles.add(roleName);
              }
              Set<String> missingGroups = new TreeSet<>(sourceRole.memberOf());
              missingGroups.removeAll(targetRole.memberOf());
              // A group that is missing altogether is already reported as a missing role.
              missingGroups.removeAll(missingRoles);
              missingGroups.forEach(group -> roleMemberships.add(roleName + " in " + group));
            });

    Set<String> missingTablespaces = new TreeSet<>(source.tablespaces());
    missingTablespaces.removeAll(target.tablespaces());

    return new MissingOnTarget(missingRoles, superuserRoles, roleMemberships, missingTablespaces);
  }

  @VisibleForTesting
  static String buildErrorMessage(
      MissingOnTarget missingOnTarget, Universe sourceUniverse, Universe targetUniverse) {
    String source = String.format("source universe '%s'", sourceUniverse.getName());
    String target = String.format("target universe '%s'", targetUniverse.getName());

    List<String> findings = new ArrayList<>();
    addFinding(findings, "roles", missingOnTarget.roles());
    addFinding(findings, "superuser attribute of roles", missingOnTarget.superuserRoles());
    addFinding(findings, "role memberships", missingOnTarget.roleMemberships());
    addFinding(findings, "tablespaces", missingOnTarget.tablespaces());

    return String.format(
        "xCluster in automatic mode does not replicate YSQL global objects, and it applies each"
            + " schema change on the %2$s as the role that ran it on the %1$s. The following exist"
            + " on the %1$s and are missing on the %2$s: %3$s. Create them on the %2$s and try"
            + " again. To skip this verification, set the runtime config %4$s to false on the"
            + " %1$s.",
        source,
        target,
        String.join("; ", findings),
        UniverseConfKeys.xClusterAutomaticDdlGlobalObjectsCheckEnabled.getKey());
  }

  private static void addFinding(List<String> findings, String category, Collection<String> names) {
    if (names.isEmpty()) {
      return;
    }
    String listedNames = names.stream().limit(MAX_NAMES_LISTED).collect(Collectors.joining(", "));
    int notListedCount = names.size() - MAX_NAMES_LISTED;
    findings.add(
        notListedCount > 0
            ? String.format("%s [%s and %d more]", category, listedNames, notListedCount)
            : String.format("%s [%s]", category, listedNames));
  }

  private GlobalObjects fetchGlobalObjects(Universe universe) {
    NodeDetails node;
    try {
      node = CommonUtils.getServerToRunYsqlQuery(universe);
    } catch (IllegalStateException e) {
      log.error("No node to run a YSQL query on in universe {}", universe.getUniverseUUID(), e);
      throw fetchFailure(universe, "it has no live tserver to run a YSQL query on");
    }

    // The runYsqlCommand overload without authEnabled ignores the timeout it is given and uses
    // yb.ysql_timeout_secs. This runs in an API request, so it must not wait that long.
    boolean authEnabled =
        universe.getUniverseDetails().getPrimaryCluster().userIntent.isYSQLAuthEnabled();
    ShellResponse shellResponse =
        nodeUniverseManager.runYsqlCommand(
            node, universe, DATABASE, GLOBAL_OBJECTS_QUERY, QUERY_TIMEOUT_SECS, authEnabled);
    if (shellResponse == null || !shellResponse.isSuccess()) {
      log.error(
          "Fetching the YSQL global objects of universe {} through node {} failed: {}",
          universe.getUniverseUUID(),
          node.nodeName,
          shellResponse == null ? "no response" : shellResponse.code + ":" + shellResponse.message);
      throw fetchFailure(
          universe, String.format("the YSQL query on node %s failed", node.nodeName));
    }

    String json = CommonUtils.extractJsonisedSqlResponse(shellResponse);
    if (StringUtils.isBlank(json)) {
      log.error(
          "The YSQL global objects query on universe {} returned no rows: {}",
          universe.getUniverseUUID(),
          shellResponse.message);
      throw fetchFailure(universe, "the YSQL query returned no result");
    }
    try {
      return parseGlobalObjects(json);
    } catch (IOException | IllegalArgumentException e) {
      log.error(
          "Unable to parse the YSQL global objects of universe {}: {}",
          universe.getUniverseUUID(),
          json,
          e);
      throw fetchFailure(universe, "the result of the YSQL query could not be parsed");
    }
  }

  @VisibleForTesting
  static GlobalObjects parseGlobalObjects(String json) throws IOException {
    JsonNode root = Json.mapper().readTree(json);
    JsonNode rolesNode = root.get("roles");
    JsonNode tablespacesNode = root.get("tablespaces");
    if (rolesNode == null
        || !rolesNode.isArray()
        || tablespacesNode == null
        || !tablespacesNode.isArray()) {
      throw new IllegalArgumentException("roles and tablespaces arrays are expected");
    }

    Map<String, Role> roles = new TreeMap<>();
    for (JsonNode roleNode : rolesNode) {
      Set<String> memberOf = new TreeSet<>();
      roleNode.path("memberOf").forEach(group -> memberOf.add(group.asText()));
      roles.put(
          roleNode.path("name").asText(),
          new Role(roleNode.path("superuser").asBoolean(), memberOf));
    }
    Set<String> tablespaces = new TreeSet<>();
    tablespacesNode.forEach(tablespace -> tablespaces.add(tablespace.asText()));
    return new GlobalObjects(roles, tablespaces);
  }

  private static PlatformServiceException fetchFailure(Universe universe, String reason) {
    return new PlatformServiceException(
        INTERNAL_SERVER_ERROR,
        String.format(
            "Could not verify that the YSQL roles and tablespaces match for xCluster in automatic"
                + " mode: failed to fetch them from universe '%s' because %s. Make sure YSQL is"
                + " available on the universe and try again. To skip this verification, set the"
                + " runtime config %s to false on the source universe.",
            universe.getName(),
            reason,
            UniverseConfKeys.xClusterAutomaticDdlGlobalObjectsCheckEnabled.getKey()));
  }
}
