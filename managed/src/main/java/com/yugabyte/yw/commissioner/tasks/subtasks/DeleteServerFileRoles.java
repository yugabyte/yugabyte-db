// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks;

import com.google.inject.Inject;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase;
import com.yugabyte.yw.forms.UniverseTaskParams;
import com.yugabyte.yw.models.Universe;
import lombok.extern.slf4j.Slf4j;

/**
 * Deletes the built-in server file roles after a YSQL major upgrade. The new major version's
 * catalog is created with them, so a universe that had them dropped when its DB user was created
 * gets them back.
 */
@Slf4j
public class DeleteServerFileRoles extends UniverseTaskBase {

  // pg_authid is a shared catalog, so any database works; template1 always exists.
  private static final String DB_NAME = "template1";

  @Inject
  protected DeleteServerFileRoles(BaseTaskDependencies baseTaskDependencies) {
    super(baseTaskDependencies);
  }

  public static class Params extends UniverseTaskParams {
    // The ignoreErrors of a SubTaskGroup is not enough: the parent task still fails at the end.
    public boolean ignoreErrors;
  }

  @Override
  protected Params taskParams() {
    return (Params) taskParams;
  }

  @Override
  public void run() {
    Universe universe = getUniverse();
    if (!universe.getUniverseDetails().getPrimaryCluster().userIntent.enableYSQL) {
      log.info(
          "Skipping {} because YSQL is disabled for universe {}",
          getName(),
          universe.getUniverseUUID());
      return;
    }
    try {
      ysqlQueryExecutor.deleteServerFileRoles(universe, DB_NAME);
    } catch (RuntimeException e) {
      if (!taskParams().ignoreErrors) {
        throw e;
      }
      log.error(
          "Ignoring failure to delete the server file roles on universe {}",
          universe.getUniverseUUID(),
          e);
    }
  }
}
