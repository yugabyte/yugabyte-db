/*-------------------------------------------------------------------------
 *
 * yb_retry.h
 *	  YugabyteDB query-layer retries of statements that fail with a
 *	  retryable transaction error.
 *
 * Copyright (c) YugabyteDB, Inc.
 *
 * src/include/tcop/yb_retry.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef YB_RETRY_H
#define YB_RETRY_H

#include "nodes/params.h"
#include "nodes/pg_list.h"
#include "tcop/cmdtag.h"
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
 * Note that in case of a portal query, the query string is in the portal's memory context,
 * so it's only valid as long as the portal exists. A whole-transaction retry that binds the
 * portal again points it at the new portal.
 */
typedef struct YBQueryRetryData
{
	const char *portal_name;	/* '\0' for unnamed portal, NULL if not a
								 * portal */
	YBTaggedQueryString query;
} YBQueryRetryData;

typedef void (*YBFunctor) (const void *);

extern void yb_exec_query_wrapper(MemoryContext exec_context,
								  YBQueryRetryData *retry_data,
								  YBFunctor functor,
								  const void *functor_context);
extern YBQueryRetryData *yb_collect_portal_restart_data(const char *portal_name);

/* Set by postgres.c for each simple-protocol message. */
extern bool yb_is_multi_statement_query;

/* Defined in postgres.c. */
extern List *yb_parse_query_silently(const char *query_string);
extern bool YBTableSchemaVersionMismatchError(ErrorData *edata, char **table_id);
extern struct CachedPlanSource *yb_unnamed_plansource(void);
extern void exec_bind_message(StringInfo input_message);

#endif							/* YB_RETRY_H */
