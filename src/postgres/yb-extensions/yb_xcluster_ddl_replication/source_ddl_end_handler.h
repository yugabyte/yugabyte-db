/*-----------------------------------------------------------------------------
 * Copyright (c) YugabyteDB, Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License"); you may not
 * use this file except in compliance with the License.  You may obtain a copy
 * of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS, WITHOUT
 * WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.  See the
 * License for the specific language governing permissions and limitations under
 * the License.
 *
 *-----------------------------------------------------------------------------
 */

#ifndef YB_XCLUSTER_DDL_REPLICATION_SOURCE_DDL_END
#define YB_XCLUSTER_DDL_REPLICATION_SOURCE_DDL_END

#include "postgres.h"

#include "tcop/cmdtag.h"
#include "utils/jsonb.h"

extern bool IsPassThroughDdlCommandSupported(CommandTag command_tag);

/*
 * Iterate over pg_catalog.pg_event_trigger_ddl_commands() and process each base
 * command (a single query may be composed of multiple base commands).
 *
 * There are three return cases for this function:
 * 1. The DDL contains some unsupported command - This function throws an error
 *    which aborts the transaction.  Under logical replication capture it
 *    records the reason with RecordUnsupportedDdl() and returns true instead.
 * 2. The DDL is valid but does not need to be replicated (eg all the objects in
 *    the DDL are temp) - This function returns false.
 * 3. The DDL is valid and should be replicated - This function returns true.
 */
extern bool ProcessSourceEventTriggerDDLCommands(JsonbInState *state);

/*
 * Same as above but for pg_catalog.pg_event_trigger_dropped_objects().
 */
extern bool ProcessSourceEventTriggerDroppedObjects(CommandTag tag);

/*
 * Retrieve and store the OID of the table that is about to be rewritten.
 */
extern Oid	ProcessSourceEventTriggerTableRewrite();

extern void ClearRewrittenTableOidList();

/*
 * Records the analyzed relation in the ddl_queue entry being built, and returns
 * the ANALYZE statement naming it (or NULL if the relation has gone away).
 */
extern char *PushAnalyzedRelation(JsonbInState *state, Oid relid);

/*
 * Capture for a logical replication subscriber rather than an xCluster target
 * (yb_xcluster_ddl_replication.capture_for_logical_replication).  A statement
 * the subscriber cannot replay runs on the publisher anyway; its queue entry
 * carries the reason and the subscriber stops there.
 */
extern bool IsLogicalReplicationCapture(void);
extern void RecordUnsupportedDdl(const char *reason);

/*
 * Adds to a queue entry what the subscriber needs to run a CREATE TABLE AS that
 * has not created its table yet.
 */
extern void PushTableToCreate(JsonbInState *state, char *nspname, char *relname);

#endif
