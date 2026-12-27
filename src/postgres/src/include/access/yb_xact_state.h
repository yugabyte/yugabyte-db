/*-------------------------------------------------------------------------
 *
 * yb_xact_state.h
 *	  The YugabyteDB part of the state of the current transaction.
 *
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
 * License for the specific language governing permissions and limitations
 * under the License.
 *
 * src/include/access/yb_xact_state.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef YB_XACT_STATE_H
#define YB_XACT_STATE_H

#include "storage/proc.h"
#include "yb/yql/pggate/util/ybc_util.h"
#include "yb/yql/pggate/ybc_pg_typedefs.h"

extern const YbcPgTxnState *YbGetXactState(void);

/* Transitions */
extern bool YbXactStateBegin(void);
extern void YbXactStateRetry(void);
extern YbcStatus YbCommitPlainTransaction(const YbcPgDdlCommitInfo *ddl_commit_info);
extern YbcStatus YbAbortPlainTransaction(void);
extern void YbXactStateSetActiveSubTransaction(SubTransactionId id);

/* Characteristics */
extern void YbXactStateSetIsolationLevel(int pggate_isolation_level);
extern void YbXactStateSetReadOnly(bool read_only);
extern void YbXactStateSetDeferrable(bool deferrable);
extern void YbXactStateSetFollowerReads(bool enabled, int32_t staleness_ms);
extern void YbXactStateSetClampUncertaintyWindow(bool clamp);

/* Read points */
extern void YbXactStateEnsureReadPoint(void);
extern YbcReadPointHandle YbXactStateNewReadPoint(bool is_catalog_snapshot);
extern void YbXactStateSwitchReadPoint(YbcReadPointHandle read_point);

/* Called by pggate through YbcPgCallbacks */
extern void YbXactStateRecordOperation(const YbcPgTxnOpNeeds *needs);
extern void YbXactStateNextSerialNo(void);
extern YbcReadTimeSource YbXactStateGetReadTimeSource(bool is_catalog_snapshot,
													  bool needed_before_response);

/* Parallel workers */
extern void YbXactStateSetParallelLeader(PGPROC *leader);
extern void YbXactStateDump(YbcPgSessionState *session_state);
extern void YbXactStateRestore(const YbcPgSessionState *session_state);

#endif							/* YB_XACT_STATE_H */
