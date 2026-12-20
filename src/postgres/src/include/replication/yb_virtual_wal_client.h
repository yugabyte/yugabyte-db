/*--------------------------------------------------------------------------------------------------
 *
 * yb_virtual_wal_client.h
 *	  prototypes for yb_virtual_wal_client.c.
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
 * src/include/replication/yb_virtual_wal_client.h
 *
 *--------------------------------------------------------------------------------------------------
 */

#ifndef YB_VIRTUAL_WAL_CLIENT_H
#define YB_VIRTUAL_WAL_CLIENT_H

#include "c.h"

#include "access/xlogreader.h"
#include "nodes/pg_list.h"
#include "replication/yb_virtual_wal_client_typedefs.h"
#include "utils/palloc.h"
#include "yb/yql/pggate/ybc_pg_typedefs.h"

extern void YBCInitVirtualWal(List *yb_publication_names);
extern void YBCValidateBoundPublication(List *yb_publication_names);
extern void YBCDestroyVirtualWal();
extern MemoryContext YBCGetDecodeRecordContext(void);
extern void YBCGetTableHashRange(List **options);

extern YbVirtualWalRecord *YBXLogReadRecord(XLogReaderState *state,
											List *publication_names,
											char **errormsg);
extern YbVirtualWalRecord *YBCReadRecord(List *publication_names);

extern XLogRecPtr YBCGetFlushRecPtr(void);

extern bool YBCHasCachedRecord(void);

extern void YbCheckReplicaIdentityForPlugin(Oid table_oid, char identity);

extern XLogRecPtr YBCCalculatePersistAndGetRestartLSN(XLogRecPtr confirmed_flush);

extern void YBCTrackFilteredTransaction(XLogRecPtr commit_lsn);
extern void YBCTrackSkippedTransaction(TransactionId xid);

extern const uint32_t *YBCGetAbortedSubtxnSet(const char *docdb_txn_id,
											  int *size);
extern void YBCDropAbortedSubtxnSets(uint64_t commit_time_ht);

extern void YbVirtualWalAddTrafficSent(Size bytes);
extern XLogRecPtr YbVirtualWalCaughtUpLsn(void);

#endif
