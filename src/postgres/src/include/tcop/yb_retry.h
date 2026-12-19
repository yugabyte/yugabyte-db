/*-------------------------------------------------------------------------
 *
 * yb_retry.h
 *	  YugabyteDB query-layer retries of statements that fail with a
 *	  retryable transaction error.
 *
 * Copyright (c) YugabyteDB, Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or
 * implied. See the License for the specific language governing
 * permissions and limitations under the License.
 *
 * src/include/tcop/yb_retry.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef YB_RETRY_H
#define YB_RETRY_H

#include "datatype/timestamp.h"
#include "lib/stringinfo.h"
#include "nodes/pg_list.h"
#include "tcop/cmdtag.h"
#include "tcop/dest.h"
#include "utils/elog.h"
#include "utils/palloc.h"

typedef struct YBTaggedQueryString
{
	const char *query_string;
	CommandTag	command_tag;
} YBTaggedQueryString;

/*
 * Data needed to restart a query (plaintext or portal) after its execution failed.
 *
 * Note that in case of a portal query, it refers to values from portal's memory context,
 * so it's only valid as long as the portal exists.
 */
typedef struct YBQueryRetryData
{
	const char *portal_name;	/* '\0' for unnamed portal, NULL if not a
								 * portal */
	YBTaggedQueryString query;
} YBQueryRetryData;

extern void yb_exec_simple_query_with_catalog_retry(const char *query_string);
extern void yb_exec_execute_message_with_catalog_retry(const char *portal_name,
													   int max_rows);
extern void YBPrepareCacheRefreshIfNeeded(ErrorData *edata,
										  bool consider_retry,
										  bool is_dml,
										  bool *need_retry);
extern bool yb_is_dml_command(const char *query_string);

/* The copy of the transaction's messages that a retry replays. */
extern void YbRecordInputMessage(int qtype, StringInfo msg, bool extended);
extern bool YbReadReplayedMessage(StringInfo inBuf, int *qtype, bool *extended);
extern bool YbIsReplaying(void);
extern void YbReplayStatementFinished(void);
extern bool YbTakeReplayRequest(void);
extern TimestampTz YbReplayStatementDeadline(void);
extern TimestampTz YbReplayTransactionDeadline(void);
extern void YbAbortForReplay(void);
extern void YbApplyRetryStartTimestamp(void);
extern void YbReplayTransactionEnding(void);

/* Set by postgres.c for each simple-protocol message. */
extern bool yb_is_multi_statement_query;

/* Defined in postgres.c. */
extern bool xact_started;
extern bool doing_extended_query_message;
extern bool ignore_till_sync;
extern bool yb_need_cache_refresh;
extern struct CachedPlanSource *unnamed_stmt_psrc;
extern void exec_parse_message(const char *query_string,
							   const char *stmt_name,
							   Oid *paramTypes,
							   int numParams,
							   CommandDest yb_output_dest,
							   const char *yb_echo,
							   int yb_echo_len);
extern void YBStopAuthPrefetcherAndRefreshCache(uint64_t catalog_master_version,
												bool is_retry);
extern void exec_simple_query(const char *query_string, CommandTag yb_command_tag);
extern void exec_execute_message(const char *portal_name, long max_rows);
extern List *yb_parse_query_silently(const char *query_string);
extern bool YBTableSchemaVersionMismatchError(ErrorData *edata, char **table_id);

#endif							/* YB_RETRY_H */
