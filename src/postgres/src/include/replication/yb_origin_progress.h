/*-------------------------------------------------------------------------
 *
 * yb_origin_progress.h
 *	  Replication origin progress in yb_system.pg_yb_replication_origin_progress.
 *
 * Copyright (c) YugabyteDB, Inc.
 *
 * src/include/replication/yb_origin_progress.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef YB_ORIGIN_PROGRESS_H
#define YB_ORIGIN_PROGRESS_H

#include "access/xlogdefs.h"
#include "replication/origin.h"

extern bool YbReadOriginProgress(ReplOriginId roident, XLogRecPtr *remote_lsn);
extern void YbWriteOriginProgress(ReplOriginId roident, XLogRecPtr remote_lsn);
extern void YbDeleteOriginProgress(ReplOriginId roident);

#endif							/* YB_ORIGIN_PROGRESS_H */
