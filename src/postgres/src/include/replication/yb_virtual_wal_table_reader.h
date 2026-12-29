/*--------------------------------------------------------------------------------------------------
 *
 * yb_virtual_wal_table_reader.h
 *        Reads the change stream of a replication slot from a table instead of the CDC service.
 *
 * Copyright (c) YugabyteDB, Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except
 * in compliance with the License.  You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software distributed under the License
 * is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express
 * or implied.  See the License for the specific language governing permissions and limitations
 * under the License.
 *
 * IDENTIFICATION
 *        src/postgres/src/include/replication/yb_virtual_wal_table_reader.h
 *
 *--------------------------------------------------------------------------------------------------
 */

#ifndef YB_VIRTUAL_WAL_TABLE_READER_H
#define YB_VIRTUAL_WAL_TABLE_READER_H

#include "c.h"

#include "access/xlogdefs.h"
#include "yb/yql/pggate/ybc_pggate.h"

/*
 * Start reading at the first commit group whose commit hybrid time is at least
 * resume_commit_time. Only rows of the tables in table_oids are returned. The
 * caller has pinned the catalog at resume_commit_time - 1.
 */
extern void YbTableReaderInit(const Oid *table_oids, int num_tables,
							  XLogRecPtr resume_commit_time);

/* Whether the walsender reads the CDC table. */
extern bool YbTableReaderIsActive(void);

/*
 * The replica identity that a change of the table is decoded with: the one
 * that its images were written with, which is the table's at the change's
 * commit time, in the pinned catalog. Not the slot's, which the images do not
 * follow.
 */
extern char YbTableReaderReplicaIdentity(Oid table_oid);

/*
 * Replaces the tables whose rows are returned, as YbTableReaderInit sets them,
 * and records that the catalog is refreshed to the change.
 */
extern void YbTableReaderSetTables(const Oid *table_oids, int num_tables);

extern void YbTableReaderDestroy(void);

/*
 * Returns the next batch of whole commit groups, each wrapped in BEGIN and
 * COMMIT records, allocated in the current memory context. The batch is empty
 * when nothing new is in the table, or when a second of reading found only
 * changes of other tables. The batch holds the values of its records,
 * which are freed when the memory context it is allocated in is reset. A batch
 * that stops before a change to the catalog of the publication says so as a
 * CDC service response does (needs_publication_table_list_refresh).
 */
extern YbcPgChangeRecordBatch *YbTableReaderGetChanges(void);

/*
 * The commit time of the last change that was read and not returned, because it
 * is not to a table of the publication. Every change up to it has been read.
 * Invalid if there is none.
 */
extern XLogRecPtr YbTableReaderDroppedUpTo(void);

/*
 * The commit hybrid time that the next batch starts at. Every commit group
 * below it has been returned, and none can appear below it any more.
 */
extern XLogRecPtr YbTableReaderNextCommitTime(void);

#endif							/* YB_VIRTUAL_WAL_TABLE_READER_H */
