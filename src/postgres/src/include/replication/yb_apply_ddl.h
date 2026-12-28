/*-------------------------------------------------------------------------
 *
 * yb_apply_ddl.h
 *	  Replay of DDL that a logical replication publisher queued in
 *	  yb_xcluster_ddl_replication.ddl_queue.
 *
 * Copyright (c) YugabyteDB, Inc.
 *
 * src/include/replication/yb_apply_ddl.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef YB_APPLY_DDL_H
#define YB_APPLY_DDL_H

#include "executor/tuptable.h"
#include "nodes/primnodes.h"
#include "replication/logicalrelation.h"

typedef struct YbReplicatedDdl YbReplicatedDdl;

extern bool YbSubscribesDdlQueueWithoutCopy(const RangeVar *rv);
extern bool YbIsReplicatedDdlQueue(const LogicalRepRelation *remoterel);
extern YbReplicatedDdl *YbReadReplicatedDdl(LogicalRepRelMapEntry *rel,
											TupleTableSlot *slot);
extern bool YbReplicatedDdlChangesSchema(YbReplicatedDdl *ddl);
extern void YbBuildReplicatedIndexOnline(YbReplicatedDdl *ddl);
extern void YbExecuteReplicatedDdl(YbReplicatedDdl *ddl, Oid subid);
extern YbReplicatedDdl *YbReadDeletedDdl(LogicalRepRelMapEntry *rel,
										 TupleTableSlot *slot);
extern void YbForgetReplicatedDdl(YbReplicatedDdl *ddl);
extern bool YbReplicatedDdlDropsSync(Oid subid, Oid relid, char state);
extern bool YbIsReplayingDdl(void);

#endif							/* YB_APPLY_DDL_H */
