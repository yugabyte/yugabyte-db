/*-------------------------------------------------------------------------
 *
 * postgres.c
 *	  POSTGRES C Backend Interface
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 *
 * IDENTIFICATION
 *	  src/backend/tcop/postgres.c
 *
 * NOTES
 *	  this is the "main" module of the postgres backend and
 *	  hence the main module of the "traffic cop".
 *
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <unistd.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/time.h>

#ifdef USE_VALGRIND
#include <valgrind/valgrind.h>
#endif

#include "access/parallel.h"
#include "access/printtup.h"
#include "access/xact.h"
#include "catalog/pg_type.h"
#include "commands/async.h"
#include "commands/event_trigger.h"
#include "commands/explain_state.h"
#include "commands/prepare.h"
#include "commands/repack.h"
#include "common/pg_prng.h"
#include "jit/jit.h"
#include "libpq/libpq.h"
#include "libpq/pqformat.h"
#include "libpq/pqsignal.h"
#include "mb/pg_wchar.h"
#include "mb/stringinfo_mb.h"
#include "miscadmin.h"
#include "nodes/print.h"
#include "optimizer/optimizer.h"
#include "parser/analyze.h"
#include "parser/parser.h"
#include "pg_trace.h"
#include "pgstat.h"
#include "port/pg_getopt_ctx.h"
#include "postmaster/interrupt.h"
#include "postmaster/postmaster.h"
#include "replication/logicallauncher.h"
#include "replication/logicalworker.h"
#include "replication/slotsync.h"
#include "replication/slot.h"
#include "replication/walsender.h"
#include "rewrite/rewriteHandler.h"
#include "storage/bufmgr.h"
#include "storage/ipc.h"
#include "storage/fd.h"
#include "storage/pmsignal.h"
#include "storage/proc.h"
#include "storage/procsignal.h"
#include "storage/shmem_internal.h"
#include "storage/sinval.h"
#include "storage/standby.h"
#include "tcop/backend_startup.h"
#include "tcop/fastpath.h"
#include "tcop/pquery.h"
#include "tcop/tcopprot.h"
#include "tcop/utility.h"
#include "utils/guc_hooks.h"
#include "utils/injection_point.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/ps_status.h"
#include "utils/snapmgr.h"
#include "utils/timeout.h"
#include "utils/timestamp.h"
#include "utils/varlena.h"

/* YB includes */
#include "catalog/storage.h"
#include "catalog/yb_catalog_version.h"
#include "commands/explain.h"
#include "commands/portalcmds.h"
#include "common/pg_yb_conn_mgr_protocol.h"
#include "executor/executor.h"
#include "executor/spi.h"
#include "libpq/auth.h"
#include "libpq/hba.h"
#include "libpq/yb_pqcomm_extensions.h"
#include "pg_yb_utils.h"
#include "replication/walsender_private.h"
#include "utils/builtins.h"
#include "utils/catcache.h"
#include "utils/guc_tables.h"
#include "utils/inval.h"
#include "utils/rel.h"
#include "utils/relcache.h"
#include "utils/syscache.h"
#include "utils/wait_event.h"
#include "yb/yql/pggate/ybc_dist_trace.h"
#include "yb/yql/pggate/ybc_gflags.h"
#include "yb/yql/pggate/ybc_pggate.h"
#include "yb_ash.h"
#include "yb_dist_trace.h"
#include "yb_tcmalloc_utils.h"
#include "yb_ysql_conn_mgr_helper.h"
#include <arpa/inet.h>

/* ----------------
 *		global variables
 * ----------------
 */
const char *debug_query_string; /* client-supplied query string */

/* Note: whereToSendOutput is initialized for the bootstrap/standalone case */
CommandDest whereToSendOutput = DestDebug;

/* flag for logging end of session */
bool		Log_disconnections = false;

int			log_statement = LOGSTMT_NONE;

/* wait N seconds to allow attach from a debugger */
int			PostAuthDelay = 0;

/* Time between checks that the client is still connected. */
int			client_connection_check_interval = 0;

/* flags for non-system relation kinds to restrict use */
int			restrict_nonsystem_relation_kind;

/*
 * Include signal sender PID/UID in the server log when available
 * (SA_SIGINFO). The caller must supply the already-captured pid and uid
 * values.
 */
#define ERRDETAIL_SIGNAL_SENDER(pid, uid) \
	((pid) == 0 ? 0 : \
	 errdetail_log("Signal sent by PID %d, UID %d.", (int) (pid), (int) (uid)))

/* ----------------
 *		private typedefs etc
 * ----------------
 */

/* type of argument for bind_param_error_callback */
typedef struct BindParamCbData
{
	const char *portalName;
	int			paramno;		/* zero-based param number, or -1 initially */
	const char *paramval;		/* textual input string, if available */
} BindParamCbData;

/* ----------------
 *		private variables
 * ----------------
 */

/*
 * Flag to keep track of whether we have started a transaction.
 * For extended query protocol this has to be remembered across messages.
 */
static bool xact_started = false;

/*
 * Flag to indicate that we are doing the outer loop's read-from-client,
 * as opposed to any random read from client that might happen within
 * commands like COPY FROM STDIN.
 */
static bool DoingCommandRead = false;

/*
 * Flags to implement skip-till-Sync-after-error behavior for messages of
 * the extended query protocol.
 */
static bool doing_extended_query_message = false;
static bool ignore_till_sync = false;

/*
 * If an unnamed prepared statement exists, it's stored here.
 * We keep it separate from the hashtable kept by commands/prepare.c
 * in order to reduce overhead for short-lived queries.
 */
static CachedPlanSource *unnamed_stmt_psrc = NULL;

/* assorted command-line switches */
static const char *userDoption = NULL;	/* -D switch */
static bool EchoQuery = false;	/* -E switch */
static bool UseSemiNewlineNewline = false;	/* -j switch */

/* reused buffer to pass to SendRowDescriptionMessage() */
static MemoryContext row_description_context = NULL;
static StringInfoData row_description_buf;

/* YB: Flag to mark cache as invalid if discovered within a txn block. */
static bool yb_need_cache_refresh = false;

/*
 * YB: whether or not we are executing a multi-statement query received via
 * simple query protocol
 */
static bool yb_is_multi_statement_query = false;

/*
 * Whether the transaction snapshot already existed when the current statement
 * began, i.e. an earlier statement of the transaction block took it. Captured
 * by the statement's first protocol message (Query, or Parse/Bind in the
 * extended protocol) because Parse and Bind take the snapshot themselves for
 * analysis and parameter evaluation. A REPEATABLE READ / SERIALIZABLE retry
 * takes a new snapshot, which is only sound while no earlier statement used
 * the old one.
 */
static bool yb_xact_snapshot_preexisted = false;
static bool yb_xact_snapshot_captured = false;

/*
 * YB: template1's shared catalog version at which, and the time when, this auth
 * passthrough control backend started its auth catalog table prefetcher.  The
 * version is YB_CATCACHE_VERSION_UNINITIALIZED when the prefetcher is stopped.
 * Only consulted while prefetching is started.
 */
static uint64_t yb_auth_cat_table_prefetch_shared_version = YB_CATCACHE_VERSION_UNINITIALIZED;
static TimestampTz yb_auth_cat_table_prefetch_time = 0;

static long YbNumCatalogCacheRefreshes = 0;
static long YbNumCatalogCacheDeltaRefreshes = 0;

static long YbNumHintCacheRefreshes = 0;
/*
 * Connections that started from a catalog version this node already had a prefetch cached at,
 * rather than fetching the catalog from the master leader.
 */
static long YbNumStaleCatalogPrefetches = 0;
static long YbNumHintCacheHits = 0;
static long YbNumHintCacheMisses = 0;

/*
 * YB: String constants used for redacting text after the password token in
 * CREATE/ALTER ROLE commands.
 */
#define YB_TOKEN_PASSWORD "password"
#define YB_TOKEN_REDACTED "<REDACTED>"

/* ----------------------------------------------------------------
 *		decls for routines only used in this file
 * ----------------------------------------------------------------
 */
static int	InteractiveBackend(StringInfo inBuf);
static int	interactive_getc(void);
static int	SocketBackend(StringInfo inBuf);
static int	ReadCommand(StringInfo inBuf);
static void forbidden_in_wal_sender(char firstchar);
static bool check_log_statement(List *stmt_list);
static int	errdetail_execute(List *raw_parsetree_list);
static int	errdetail_params(ParamListInfo params);
static void bind_param_error_callback(void *arg);
static void start_xact_command(void);
static void finish_xact_command(void);
static bool IsTransactionExitStmt(Node *parsetree);
static bool IsTransactionExitStmtList(List *pstmts);
static bool IsTransactionStmtList(List *pstmts);
static void drop_unnamed_stmt(void);
static void ProcessRecoveryConflictInterrupts(void);
static void ProcessRecoveryConflictInterrupt(RecoveryConflictReason reason);
static void report_recovery_conflict(RecoveryConflictReason reason);
static void log_disconnections(int code, Datum arg);
static void enable_statement_timeout(void);
static void disable_statement_timeout(void);

static void yb_start_xact_command_internal(bool yb_skip_read_committed_internal_savepoint);
static void yb_abort_xact_command(void);
static void yb_capture_xact_snapshot_state(void);
static bool yb_stmt_has_internal_savepoint(void);

static YbTraceparentResult YbExtractTraceParentFromComment(const char *query, char *traceparent_out);
static YbcOtelSpanContext yb_maybe_start_trace_root_span(const char *query_string, bool is_query_string_redacted, YbcOtelSpanContext comment_span_ctx, bool sample);

/* ----------------------------------------------------------------
 *		infrastructure for valgrind debugging
 * ----------------------------------------------------------------
 */
#ifdef USE_VALGRIND
/* This variable should be set at the top of the main loop. */
static unsigned int old_valgrind_error_count;

/*
 * If Valgrind detected any errors since old_valgrind_error_count was updated,
 * report the current query as the cause.  This should be called at the end
 * of message processing.
 */
static void
valgrind_report_error_query(const char *query)
{
	unsigned int valgrind_error_count = VALGRIND_COUNT_ERRORS;

	if (unlikely(valgrind_error_count != old_valgrind_error_count) &&
		query != NULL)
		VALGRIND_PRINTF("Valgrind detected %u error(s) during execution of \"%s\"\n",
						valgrind_error_count - old_valgrind_error_count,
						query);
}

#else							/* !USE_VALGRIND */
#define valgrind_report_error_query(query) ((void) 0)
#endif							/* USE_VALGRIND */


/* ----------------------------------------------------------------
 *		routines to obtain user input
 * ----------------------------------------------------------------
 */

/* ----------------
 *	InteractiveBackend() is called for user interactive connections
 *
 *	the string entered by the user is placed in its parameter inBuf,
 *	and we act like a Q message was received.
 *
 *	EOF is returned if end-of-file input is seen; time to shut down.
 * ----------------
 */

static int
InteractiveBackend(StringInfo inBuf)
{
	int			c;				/* character read from getc() */

	/*
	 * display a prompt and obtain input from the user
	 */
	printf("backend> ");
	fflush(stdout);

	resetStringInfo(inBuf);

	/*
	 * Read characters until EOF or the appropriate delimiter is seen.
	 */
	while ((c = interactive_getc()) != EOF)
	{
		if (c == '\n')
		{
			if (UseSemiNewlineNewline)
			{
				/*
				 * In -j mode, semicolon followed by two newlines ends the
				 * command; otherwise treat newline as regular character.
				 */
				if (inBuf->len > 1 &&
					inBuf->data[inBuf->len - 1] == '\n' &&
					inBuf->data[inBuf->len - 2] == ';')
				{
					/* might as well drop the second newline */
					break;
				}
			}
			else
			{
				/*
				 * In plain mode, newline ends the command unless preceded by
				 * backslash.
				 */
				if (inBuf->len > 0 &&
					inBuf->data[inBuf->len - 1] == '\\')
				{
					/* discard backslash from inBuf */
					inBuf->data[--inBuf->len] = '\0';
					/* discard newline too */
					continue;
				}
				else
				{
					/* keep the newline character, but end the command */
					appendStringInfoChar(inBuf, '\n');
					break;
				}
			}
		}

		/* Not newline, or newline treated as regular character */
		appendStringInfoChar(inBuf, (char) c);
	}

	/* No input before EOF signal means time to quit. */
	if (c == EOF && inBuf->len == 0)
		return EOF;

	/*
	 * otherwise we have a user query so process it.
	 */

	/* Add '\0' to make it look the same as message case. */
	appendStringInfoChar(inBuf, (char) '\0');

	/*
	 * if the query echo flag was given, print the query..
	 */
	if (EchoQuery)
		printf("statement: %s\n", inBuf->data);
	fflush(stdout);

	return PqMsg_Query;
}

/*
 * interactive_getc -- collect one character from stdin
 *
 * Even though we are not reading from a "client" process, we still want to
 * respond to signals, particularly SIGTERM/SIGQUIT.
 */
static int
interactive_getc(void)
{
	int			c;

	/*
	 * This will not process catchup interrupts or notifications while
	 * reading. But those can't really be relevant for a standalone backend
	 * anyway. To properly handle SIGTERM there's a hack in die() that
	 * directly processes interrupts at this stage...
	 */
	CHECK_FOR_INTERRUPTS();

	c = getc(stdin);

	ProcessClientReadInterrupt(false);

	return c;
}

/* ----------------
 *	SocketBackend()		Is called for frontend-backend connections
 *
 *	Returns the message type code, and loads message body data into inBuf.
 *
 *	EOF is returned if the connection is lost.
 * ----------------
 */
static int
SocketBackend(StringInfo inBuf)
{
	int			qtype;
	int			maxmsglen;

	/*
	 * Get message type code from the frontend.
	 */
	HOLD_CANCEL_INTERRUPTS();
	pq_startmsgread();
	qtype = pq_getbyte();

	if (qtype == EOF)			/* frontend disconnected */
	{
		if (IsTransactionState())
			ereport(COMMERROR,
					(errcode(ERRCODE_CONNECTION_FAILURE),
					 errmsg("unexpected EOF on client connection with an open transaction")));
		else
		{
			/*
			 * Can't send DEBUG log messages to client at this point. Since
			 * we're disconnecting right away, we don't need to restore
			 * whereToSendOutput.
			 */
			whereToSendOutput = DestNone;
			ereport(DEBUG1,
					(errcode(ERRCODE_CONNECTION_DOES_NOT_EXIST),
					 errmsg_internal("unexpected EOF on client connection")));
		}
		return qtype;
	}

	/*
	 * Validate message type code before trying to read body; if we have lost
	 * sync, better to say "command unknown" than to run out of memory because
	 * we used garbage as a length word.  We can also select a type-dependent
	 * limit on what a sane length word could be.  (The limit could be chosen
	 * more granularly, but it's not clear it's worth fussing over.)
	 *
	 * This also gives us a place to set the doing_extended_query_message flag
	 * as soon as possible.
	 */
	switch (qtype)
	{
		case PqMsg_Query:
			maxmsglen = PQ_LARGE_MESSAGE_LIMIT;
			doing_extended_query_message = false;
			break;

		case PqMsg_FunctionCall:
			maxmsglen = PQ_LARGE_MESSAGE_LIMIT;
			doing_extended_query_message = false;
			break;

		case PqMsg_Terminate:
			maxmsglen = PQ_SMALL_MESSAGE_LIMIT;
			doing_extended_query_message = false;
			ignore_till_sync = false;
			break;

		case YbConnMgr_Parse:
			if (!YbIsClientYsqlConnMgr())
				ereport(FATAL,
						(errcode(ERRCODE_PROTOCOL_VIOLATION),
						 errmsg("invalid frontend message type %d", qtype)));
			pg_fallthrough;
		case PqMsg_Bind:
		case PqMsg_Parse:
			maxmsglen = PQ_LARGE_MESSAGE_LIMIT;
			doing_extended_query_message = true;
			break;

		case PqMsg_Close:
		case PqMsg_Describe:
		case PqMsg_Execute:
		case PqMsg_Flush:
			maxmsglen = PQ_SMALL_MESSAGE_LIMIT;
			doing_extended_query_message = true;
			break;

		case PqMsg_Sync:
			maxmsglen = PQ_SMALL_MESSAGE_LIMIT;
			/* stop any active skip-till-Sync */
			ignore_till_sync = false;
			/* mark not-extended, so that a new error doesn't begin skip */
			doing_extended_query_message = false;
			break;

		case PqMsg_CopyData:
			maxmsglen = PQ_LARGE_MESSAGE_LIMIT;
			doing_extended_query_message = false;
			break;

		case PqMsg_CopyDone:
		case PqMsg_CopyFail:
			maxmsglen = PQ_SMALL_MESSAGE_LIMIT;
			doing_extended_query_message = false;
			break;

		case YbConnMgr_AuthPassthroughRequest:
			maxmsglen = PQ_SMALL_MESSAGE_LIMIT;
			if (!YbIsClientYsqlConnMgr())
				ereport(FATAL,
						(errcode(ERRCODE_PROTOCOL_VIOLATION),
						 errmsg("invalid frontend message type %d", qtype)));
			break;

		case YbConnMgr_SetSessionParameter:
			maxmsglen = PQ_SMALL_MESSAGE_LIMIT;
			if (!YbIsClientYsqlConnMgr())
				ereport(FATAL,
						(errcode(ERRCODE_PROTOCOL_VIOLATION),
						 errmsg("invalid frontend message type %d", qtype)));
			break;

		case YbConnMgr_GucState:
			maxmsglen = PQ_LARGE_MESSAGE_LIMIT;
			if (!YbIsClientYsqlConnMgr())
				ereport(FATAL,
						(errcode(ERRCODE_PROTOCOL_VIOLATION),
						 errmsg("invalid frontend message type %d", qtype)));
			doing_extended_query_message = false;
			break;

		case YbConnMgr_ResetGucDefaults:
			maxmsglen = PQ_SMALL_MESSAGE_LIMIT;
			if (!YbIsClientYsqlConnMgr())
				ereport(FATAL,
						(errcode(ERRCODE_PROTOCOL_VIOLATION),
						 errmsg("invalid frontend message type %d", qtype)));
			doing_extended_query_message = false;
			break;

		case YbConnMgr_ThrowError:
			maxmsglen = PQ_SMALL_MESSAGE_LIMIT;
			if (!YbIsClientYsqlConnMgr())
				ereport(FATAL,
						(errcode(ERRCODE_PROTOCOL_VIOLATION),
						 errmsg("invalid frontend message type %d", qtype)));
			doing_extended_query_message = true;
			break;

		default:

			/*
			 * Otherwise we got garbage from the frontend.  We treat this as
			 * fatal because we have probably lost message boundary sync, and
			 * there's no good way to recover.
			 */
			ereport(FATAL,
					(errcode(ERRCODE_PROTOCOL_VIOLATION),
					 errmsg("invalid frontend message type %d", qtype)));
			maxmsglen = 0;		/* keep compiler quiet */
			break;
	}

	/*
	 * In protocol version 3, all frontend messages have a length word next
	 * after the type code; we can read the message contents independently of
	 * the type.
	 */
	if (pq_getmessage(inBuf, maxmsglen))
		return EOF;				/* suitable message already logged */

	if (IsYugaByteEnabled())
	{
		switch (qtype)
		{
			case 'E':
				switch (yb_pg_batch_detection_mechanism)
				{
					case ASSUME_ALL_BATCH_EXECUTIONS:
						YbSetIsBatchedExecution(true);
						break;
					case DETECT_BY_PEEKING:
						if (!YbIsBatchedExecution() &&
							yb_pq_peekbyte_no_msg_reading_status_check() != 'S')
							YbSetIsBatchedExecution(true);
						break;
				}
				break;
			case 'S':
				YbSetIsBatchedExecution(false);
				break;
			default:
				break;
		}
	}

	RESUME_CANCEL_INTERRUPTS();

	return qtype;
}

/* ----------------
 *		ReadCommand reads a command from either the frontend or
 *		standard input, places it in inBuf, and returns the
 *		message type code (first byte of the message).
 *		EOF is returned if end of file.
 * ----------------
 */
static int
ReadCommand(StringInfo inBuf)
{
	int			result;

	if (whereToSendOutput == DestRemote)
		result = SocketBackend(inBuf);
	else
		result = InteractiveBackend(inBuf);
	return result;
}

/*
 * ProcessClientReadInterrupt() - Process interrupts specific to client reads
 *
 * This is called just before and after low-level reads.
 * 'blocked' is true if no data was available to read and we plan to retry,
 * false if about to read or done reading.
 *
 * Must preserve errno!
 */
void
ProcessClientReadInterrupt(bool blocked)
{
	int			save_errno = errno;

	if (DoingCommandRead)
	{
		/* Check for general interrupts that arrived before/while reading */
		CHECK_FOR_INTERRUPTS();

		/* Process sinval catchup interrupts, if any */
		if (catchupInterruptPending)
			ProcessCatchupInterrupt();

		/* Process notify interrupts, if any */
		if (notifyInterruptPending)
			ProcessNotifyInterrupt(true);
	}
	else if (ProcDiePending)
	{
		/*
		 * We're dying.  If there is no data available to read, then it's safe
		 * (and sane) to handle that now.  If we haven't tried to read yet,
		 * make sure the process latch is set, so that if there is no data
		 * then we'll come back here and die.  If we're done reading, also
		 * make sure the process latch is set, as we might've undesirably
		 * cleared it while reading.
		 */
		if (blocked)
			CHECK_FOR_INTERRUPTS();
		else
			SetLatch(MyLatch);
	}

	errno = save_errno;
}

/*
 * ProcessClientWriteInterrupt() - Process interrupts specific to client writes
 *
 * This is called just before and after low-level writes.
 * 'blocked' is true if no data could be written and we plan to retry,
 * false if about to write or done writing.
 *
 * Must preserve errno!
 */
void
ProcessClientWriteInterrupt(bool blocked)
{
	int			save_errno = errno;

	if (ProcDiePending)
	{
		/*
		 * We're dying.  If it's not possible to write, then we should handle
		 * that immediately, else a stuck client could indefinitely delay our
		 * response to the signal.  If we haven't tried to write yet, make
		 * sure the process latch is set, so that if the write would block
		 * then we'll come back here and die.  If we're done writing, also
		 * make sure the process latch is set, as we might've undesirably
		 * cleared it while writing.
		 */
		if (blocked)
		{
			/*
			 * Don't mess with whereToSendOutput if ProcessInterrupts wouldn't
			 * service ProcDiePending.
			 */
			if (InterruptHoldoffCount == 0 && CritSectionCount == 0)
			{
				/*
				 * We don't want to send the client the error message, as a)
				 * that would possibly block again, and b) it would likely
				 * lead to loss of protocol sync because we may have already
				 * sent a partial protocol message.
				 */
				if (whereToSendOutput == DestRemote)
					whereToSendOutput = DestNone;

				CHECK_FOR_INTERRUPTS();
			}
		}
		else
			SetLatch(MyLatch);
	}

	errno = save_errno;
}

/*
 * Do raw parsing (only).
 *
 * A list of parsetrees (RawStmt nodes) is returned, since there might be
 * multiple commands in the given string.
 *
 * NOTE: for interactive queries, it is important to keep this routine
 * separate from the analysis & rewrite stages.  Analysis and rewriting
 * cannot be done in an aborted transaction, since they require access to
 * database tables.  So, we rely on the raw parser to determine whether
 * we've seen a COMMIT or ABORT command; when we are in abort state, other
 * commands are not processed any further than the raw parse stage.
 */
List *
pg_parse_query(const char *query_string)
{
	List	   *raw_parsetree_list;

	TRACE_POSTGRESQL_QUERY_PARSE_START(query_string);
	YB_DIST_TRACE_START_SPAN("parse");

	if (log_parser_stats)
		ResetUsage();

	raw_parsetree_list = raw_parser(query_string, RAW_PARSE_DEFAULT);

	if (log_parser_stats)
		ShowUsage("PARSER STATISTICS");

#ifdef DEBUG_NODE_TESTS_ENABLED

	/* Optional debugging check: pass raw parsetrees through copyObject() */
	if (Debug_copy_parse_plan_trees)
	{
		List	   *new_list = copyObject(raw_parsetree_list);

		/* This checks both copyObject() and the equal() routines... */
		if (!equal(new_list, raw_parsetree_list))
			elog(WARNING, "copyObject() failed to produce an equal raw parse tree");
		else
			raw_parsetree_list = new_list;
	}

	/*
	 * Optional debugging check: pass raw parsetrees through
	 * outfuncs/readfuncs
	 */
	if (Debug_write_read_parse_plan_trees)
	{
		char	   *str = nodeToStringWithLocations(raw_parsetree_list);
		List	   *new_list = stringToNodeWithLocations(str);

		pfree(str);
		/* This checks both outfuncs/readfuncs and the equal() routines... */
		if (!equal(new_list, raw_parsetree_list))
			elog(WARNING, "outfuncs/readfuncs failed to produce an equal raw parse tree");
		else
			raw_parsetree_list = new_list;
	}

#endif							/* DEBUG_NODE_TESTS_ENABLED */

	YB_DIST_TRACE_END_SPAN();
	TRACE_POSTGRESQL_QUERY_PARSE_DONE(query_string);

	if (Debug_print_raw_parse)
		elog_node_display(LOG, "raw parse tree", raw_parsetree_list,
						  Debug_pretty_print);

	return raw_parsetree_list;
}

static bool
yb_skip_read_committed_internal_savepoint(CommandTag command_tag)
{
	/*
	 * In the common case, when a "BEGIN;" statement is issued, an internal save point is not
	 * registered because we are in the TBLOCK_DEFAULT state (when calling StartTransactionCommand).
	 * However, we explicitly chose to add a check to skip for "BEGIN;" because there can be cases
	 * when a "BEGIN;" is called while a transaction block is already in progress and hence we are not
	 * in TBLOCK_DEFAULT state. We want to skip registering an internal savepoint in such situations
	 * too.
	 */

	bool		skip = (command_tag == CMDTAG_SET ||
						command_tag == CMDTAG_BEGIN ||
						command_tag == CMDTAG_START_TRANSACTION ||
						command_tag == CMDTAG_RELEASE ||
						command_tag == CMDTAG_SAVEPOINT);

	elog(DEBUG2, "YB: Skip rc sub-txn: %d, command tag: %s", skip, GetCommandTagName(command_tag));
	return skip;
}

/*
 * Given a raw parsetree (gram.y output), and optionally information about
 * types of parameter symbols ($n), perform parse analysis and rule rewriting.
 *
 * A list of Query nodes is returned, since either the analyzer or the
 * rewriter might expand one query to several.
 *
 * NOTE: for reasons mentioned above, this must be separate from raw parsing.
 */
List *
pg_analyze_and_rewrite_fixedparams(RawStmt *parsetree,
								   const char *query_string,
								   const Oid *paramTypes,
								   int numParams,
								   QueryEnvironment *queryEnv)
{
	Query	   *query;
	List	   *querytree_list;

	TRACE_POSTGRESQL_QUERY_REWRITE_START(query_string);
	YB_DIST_TRACE_START_SPAN("rewrite");

	/*
	 * (1) Perform parse analysis.
	 */
	if (log_parser_stats)
		ResetUsage();

	query = parse_analyze_fixedparams(parsetree, query_string, paramTypes, numParams,
									  queryEnv);

	if (log_parser_stats)
		ShowUsage("PARSE ANALYSIS STATISTICS");

	/*
	 * (2) Rewrite the queries, as necessary
	 */
	querytree_list = pg_rewrite_query(query);

	YB_DIST_TRACE_END_SPAN();
	TRACE_POSTGRESQL_QUERY_REWRITE_DONE(query_string);

	return querytree_list;
}

/*
 * Do parse analysis and rewriting.  This is the same as
 * pg_analyze_and_rewrite_fixedparams except that it's okay to deduce
 * information about $n symbol datatypes from context.
 */
List *
pg_analyze_and_rewrite_varparams(RawStmt *parsetree,
								 const char *query_string,
								 Oid **paramTypes,
								 int *numParams,
								 QueryEnvironment *queryEnv)
{
	Query	   *query;
	List	   *querytree_list;

	TRACE_POSTGRESQL_QUERY_REWRITE_START(query_string);
	YB_DIST_TRACE_START_SPAN("rewrite");

	/*
	 * (1) Perform parse analysis.
	 */
	if (log_parser_stats)
		ResetUsage();

	query = parse_analyze_varparams(parsetree, query_string, paramTypes, numParams,
									queryEnv);

	/*
	 * Check all parameter types got determined.
	 */
	for (int i = 0; i < *numParams; i++)
	{
		Oid			ptype = (*paramTypes)[i];

		if (ptype == InvalidOid || ptype == UNKNOWNOID)
			ereport(ERROR,
					(errcode(ERRCODE_INDETERMINATE_DATATYPE),
					 errmsg("could not determine data type of parameter $%d",
							i + 1)));
	}

	if (log_parser_stats)
		ShowUsage("PARSE ANALYSIS STATISTICS");

	/*
	 * (2) Rewrite the queries, as necessary
	 */
	querytree_list = pg_rewrite_query(query);

	YB_DIST_TRACE_END_SPAN();
	TRACE_POSTGRESQL_QUERY_REWRITE_DONE(query_string);

	return querytree_list;
}

/*
 * Do parse analysis and rewriting.  This is the same as
 * pg_analyze_and_rewrite_fixedparams except that, instead of a fixed list of
 * parameter datatypes, a parser callback is supplied that can do
 * external-parameter resolution and possibly other things.
 */
List *
pg_analyze_and_rewrite_withcb(RawStmt *parsetree,
							  const char *query_string,
							  ParserSetupHook parserSetup,
							  void *parserSetupArg,
							  QueryEnvironment *queryEnv)
{
	Query	   *query;
	List	   *querytree_list;

	TRACE_POSTGRESQL_QUERY_REWRITE_START(query_string);
	YB_DIST_TRACE_START_SPAN("rewrite");

	/*
	 * (1) Perform parse analysis.
	 */
	if (log_parser_stats)
		ResetUsage();

	query = parse_analyze_withcb(parsetree, query_string, parserSetup, parserSetupArg,
								 queryEnv);

	if (log_parser_stats)
		ShowUsage("PARSE ANALYSIS STATISTICS");

	/*
	 * (2) Rewrite the queries, as necessary
	 */
	querytree_list = pg_rewrite_query(query);

	YB_DIST_TRACE_END_SPAN();
	TRACE_POSTGRESQL_QUERY_REWRITE_DONE(query_string);

	return querytree_list;
}

/*
 * Perform rewriting of a query produced by parse analysis.
 *
 * Note: query must just have come from the parser, because we do not do
 * AcquireRewriteLocks() on it.
 */
List *
pg_rewrite_query(Query *query)
{
	List	   *querytree_list;

	if (Debug_print_parse)
		elog_node_display(LOG, "parse tree", query,
						  Debug_pretty_print);

	if (log_parser_stats)
		ResetUsage();

	if (query->commandType == CMD_UTILITY)
	{
		/* don't rewrite utilities, just dump 'em into result list */
		querytree_list = list_make1(query);
	}
	else
	{
		/* rewrite regular queries */
		querytree_list = QueryRewrite(query);
	}

	if (log_parser_stats)
		ShowUsage("REWRITER STATISTICS");

#ifdef DEBUG_NODE_TESTS_ENABLED

	/* Optional debugging check: pass querytree through copyObject() */
	if (Debug_copy_parse_plan_trees)
	{
		List	   *new_list;

		new_list = copyObject(querytree_list);
		/* This checks both copyObject() and the equal() routines... */
		if (!equal(new_list, querytree_list))
			elog(WARNING, "copyObject() failed to produce an equal rewritten parse tree");
		else
			querytree_list = new_list;
	}

	/* Optional debugging check: pass querytree through outfuncs/readfuncs */
	if (Debug_write_read_parse_plan_trees)
	{
		List	   *new_list = NIL;
		ListCell   *lc;

		foreach(lc, querytree_list)
		{
			Query	   *curr_query = lfirst_node(Query, lc);
			char	   *str = nodeToStringWithLocations(curr_query);
			Query	   *new_query = stringToNodeWithLocations(str);

			/*
			 * queryId is not saved in stored rules, but we must preserve it
			 * here to avoid breaking pg_stat_statements.
			 */
			new_query->queryId = curr_query->queryId;

			new_list = lappend(new_list, new_query);
			pfree(str);
		}

		/* This checks both outfuncs/readfuncs and the equal() routines... */
		if (!equal(new_list, querytree_list))
			elog(WARNING, "outfuncs/readfuncs failed to produce an equal rewritten parse tree");
		else
			querytree_list = new_list;
	}

#endif							/* DEBUG_NODE_TESTS_ENABLED */

	if (Debug_print_rewritten)
		elog_node_display(LOG, "rewritten parse tree", querytree_list,
						  Debug_pretty_print);

	return querytree_list;
}


/*
 * Generate a plan for a single already-rewritten query.
 * This is a thin wrapper around planner() and takes the same parameters.
 */
PlannedStmt *
pg_plan_query(Query *querytree, const char *query_string, int cursorOptions,
			  ParamListInfo boundParams, ExplainState *es)
{
	PlannedStmt *plan;

	/* Utility commands have no plans. */
	if (querytree->commandType == CMD_UTILITY)
		return NULL;

	/* Planner must have a snapshot in case it calls user-defined functions. */
	Assert(ActiveSnapshotSet());

	TRACE_POSTGRESQL_QUERY_PLAN_START();
	YB_DIST_TRACE_START_SPAN("plan");

	if (log_planner_stats)
		ResetUsage();

	/* call the optimizer */
	plan = planner(querytree, query_string, cursorOptions, boundParams, es);

	if (log_planner_stats)
		ShowUsage("PLANNER STATISTICS");

#ifdef DEBUG_NODE_TESTS_ENABLED

	/* Optional debugging check: pass plan tree through copyObject() */
	if (Debug_copy_parse_plan_trees)
	{
		PlannedStmt *new_plan = copyObject(plan);

		/*
		 * equal() currently does not have routines to compare Plan nodes, so
		 * don't try to test equality here.  Perhaps fix someday?
		 */
#ifdef NOT_USED
		/* This checks both copyObject() and the equal() routines... */
		if (!equal(new_plan, plan))
			elog(WARNING, "copyObject() failed to produce an equal plan tree");
		else
#endif
			plan = new_plan;
	}

	/* Optional debugging check: pass plan tree through outfuncs/readfuncs */
	if (Debug_write_read_parse_plan_trees)
	{
		char	   *str;
		PlannedStmt *new_plan;

		str = nodeToStringWithLocations(plan);
		new_plan = stringToNodeWithLocations(str);
		pfree(str);

		/*
		 * equal() currently does not have routines to compare Plan nodes, so
		 * don't try to test equality here.  Perhaps fix someday?
		 */
#ifdef NOT_USED
		/* This checks both outfuncs/readfuncs and the equal() routines... */
		if (!equal(new_plan, plan))
			elog(WARNING, "outfuncs/readfuncs failed to produce an equal plan tree");
		else
#endif
			plan = new_plan;
	}

#endif							/* DEBUG_NODE_TESTS_ENABLED */

	/*
	 * Print plan if debugging.
	 */
	if (Debug_print_plan)
		elog_node_display(LOG, "plan", plan, Debug_pretty_print);

	YB_DIST_TRACE_END_SPAN();
	TRACE_POSTGRESQL_QUERY_PLAN_DONE();

	return plan;
}

/*
 * Generate plans for a list of already-rewritten queries.
 *
 * For normal optimizable statements, invoke the planner.  For utility
 * statements, just make a wrapper PlannedStmt node.
 *
 * The result is a list of PlannedStmt nodes.
 */
List *
pg_plan_queries(List *querytrees, const char *query_string, int cursorOptions,
				ParamListInfo boundParams)
{
	List	   *stmt_list = NIL;
	ListCell   *query_list;

	foreach(query_list, querytrees)
	{
		Query	   *query = lfirst_node(Query, query_list);
		PlannedStmt *stmt;

		if (query->commandType == CMD_UTILITY)
		{
			/* Utility commands require no planning. */
			stmt = makeNode(PlannedStmt);
			stmt->commandType = CMD_UTILITY;
			stmt->canSetTag = query->canSetTag;
			stmt->utilityStmt = query->utilityStmt;
			stmt->stmt_location = query->stmt_location;
			stmt->stmt_len = query->stmt_len;
			stmt->queryId = query->queryId;
			stmt->planOrigin = PLAN_STMT_INTERNAL;
		}
		else
		{
			stmt = pg_plan_query(query, query_string, cursorOptions,
								 boundParams, NULL);
		}

		stmt_list = lappend(stmt_list, stmt);
	}

	return stmt_list;
}

void
YbCollectCommitStats(DestReceiver *receiver, int16 *format)
{
	Portal		yb_portal;

	/*
	 * Printing commit stats may involve catalog lookups. Start a no-op txn
	 * to facilitate this.
	 */
	yb_start_xact_command_internal(yb_skip_read_committed_internal_savepoint(CMDTAG_EXPLAIN));

	/*
	 * Create a portal to publish the stats. The portal cannot be "started" as
	 * no query will be run in it.
	 */
	yb_portal = CreatePortal("YB_COMMIT_STATS", false /* allowDup */ , false /* dupSilent */ );
	SetRemoteDestReceiverParams(receiver, yb_portal);
	PortalSetResultFormat(yb_portal, 1, format);
	YbExplainCommitStats(receiver);

	/* Finally, destroy the receiver */
	receiver->rDestroy(receiver);

	/*
	 * PortalDrop() refuses portals that are still being set up, and this one
	 * never goes through PortalStart(). Mark it ready so it can be dropped.
	 */
	yb_portal->status = PORTAL_READY;
	PortalDrop(yb_portal, false);

	/* Commit the no-op transaction */
	finish_xact_command();
}

static bool
YbShouldCollectCommitStats(CommandTag command_tag, bool is_implict_block,
						   bool is_last_stmt_in_block)
{
	/*
	 * A query may be executed within the following transaction contexts:
	 * 1. Outside of an explicit transaction block with autocommit turned off -
	 *    the statement is not committed, so no stats need to be collected.
	 * 2. As a single statement outside an explicit transaction block, with
	 *    autocommit turned on - the statement is committed automatically, so
	 *    commit stats should be collected if the statement is an EXPLAIN.
	 * 3. As part of a multi-statement query outside an explicit transaction
	 *    block, with autocommit turned on - commit stats should be collected
	 *    only for the last statement in the block if it is an EXPLAIN.
	 * 4. Inside an explicit transaction block - commit stats need not be
	 *    collected as the last statement in the block will always be a
	 *    COMMIT/ABORT statement which cannot be invoked with EXPLAIN.
	 *
	 * Notes:
	 *  - Postgres does not provide an API to detect when autocommit is turned
	 *    off. So, this is determined at the time of EXPLAINing the stats by
	 *    checking if any stats have been collected (that is if any stats are
	 *    non-zero).
	 *  - When a multi-statement query uses the simple query protocol, the
	 *    client encloses the statements with an implicit BEGIN and COMMIT.
	 *    However, unlike an explicit transaction block, we know that the
	 *    transaction is about to be imminently committed, so we can enable
	 *    commit stats collection for the last statement in the block.
	 *  - The EXPLAIN options (which determine whether commit stats are to be
	 *    displayed) is parsed downstream. So, it is possible this function
	 *    evaluates to true and commit stats are not requested. The EXPLAIN
	 *    module is responsible for handling this case.
	 */

	if (command_tag != CMDTAG_EXPLAIN)
		return false;

	/* Single statement outside an explicit transaction block */
	if (!IsTransactionBlock())
		return true;

	/* Last statement in a multi-statement query outside a transaction block */
	if (is_implict_block && is_last_stmt_in_block)
		return true;

	/* Inside an explicit transaction block */
	return false;
}

static void
YbDistTraceSetQueryIdToRootSpan(List *querytree_list)
{
	ListCell *lc;
	foreach(lc, querytree_list)
	{
		Query *q = lfirst_node(Query, lc);
		if (q->queryId != UINT64CONST(0))
		{
			YBCDistTraceSetCurrSpanAttrUint64("query.id", q->queryId);
			break;
		}
	}
}

/*
 * yb_maybe_start_trace_root_span
 *
 * Start a distributed trace root span for the extended query protocol if tracing
 * is enabled and no root span is currently active. The traceparent is taken
 * from the yb_dist_tracecontext GUC, else from comment_span_ctx, else extracted
 * from a SQL comment in the query string (and returned so Parse can keep it).
 * A traceparent with the sampled flag clear (-00) means the caller is not
 * tracing: nothing is started. With no traceparent, the span is sampled if
 * sample is set.
 *
 * Called from the first extended protocol message handler in a cycle
 * (Parse, Bind, or Execute).
 */
static YbcOtelSpanContext
yb_maybe_start_trace_root_span(const char *query_string, bool is_query_string_redacted,
							   YbcOtelSpanContext comment_span_ctx, bool sample)
{
	if (!YBCIsDistTraceEnabled() || !YBCIsOtelScopeStackEmpty())
		return NULL;

	char		traceparent[YB_TRACEPARENT_VALUE_LEN + 1] = {0};
	YbcOtelSpanContext span_ctx = NULL;
	YbcOtelSpanContext guc_span_ctx = yb_guc_remote_span_ctx;

	/*
	 * YB: query_string may be NULL for protocol messages that don't carry a
	 * query (e.g. Close, Describe, Flush, Sync). YBCDistTraceStartRootSpan
	 * requires a non-NULL query pointer (DCHECK / string_view), so we use an
	 * empty string in that case.
	 */
	const char *redacted_query_string =
		query_string == NULL ? ""
							 : is_query_string_redacted ? query_string
														: YbRedactPasswordIfExists(query_string,
																				   CMDTAG_UNKNOWN);

	if (!comment_span_ctx)
	{
		YbTraceparentResult tp_result =
			YbExtractTraceParentFromComment(redacted_query_string, traceparent);

		if (tp_result == YB_TRACEPARENT_OK)
		{
			comment_span_ctx = YBCGetValidSpanContext(traceparent);

			if (!comment_span_ctx)
				ereport(WARNING,
						(errmsg("traceparent format is invalid")));
		}
		else if (tp_result != YB_TRACEPARENT_NO_COMMENT &&
				 tp_result != YB_TRACEPARENT_NO_FIELD)
			ereport(WARNING,
					(errmsg("traceparent comment parsing failed: %s",
							YbGetTraceparentResultErrmsg(tp_result))));
	}

	/* YB: GUC traceparent is higher priority over SQL comment traceparent. */
	if (guc_span_ctx)
	{
		if (comment_span_ctx)
			ereport(WARNING,
					(errmsg("yb_dist_tracecontext GUC takes priority; "
							"skipping SQL comment traceparent")));
		span_ctx = guc_span_ctx;
	}
	else
		span_ctx = comment_span_ctx;

	if (span_ctx)
	{
		/* The caller is not tracing this request (flags 00): honour it. */
		if (!YBCIsSpanContextSampled(span_ctx))
			return comment_span_ctx;
	}
	else
	{
		/* No traceparent: sampling mints a fresh trace. */
		if (!sample || yb_dist_trace_sample_rate <= 0)
			return comment_span_ctx;
		/* Skip tserver internal connections, which conn-mgr backends are not. */
		if (MyProcPort && MyProcPort->yb_is_tserver_auth_method &&
			!YbIsClientYsqlConnMgr())
			return comment_span_ctx;
		/* One draw per cycle: a dropped Bind must not let Execute re-roll. */
		if (!YBCDistTraceClaimSampleDraw() ||
			pg_prng_double(&pg_global_prng_state) >= yb_dist_trace_sample_rate)
			return comment_span_ctx;
	}

	/*
	 * YB: Start a root span. The scope is owned by the otel_scope_stack
	 * in ybc_dist_trace.cc. On error, YBCDistTraceClearStack (called at the top
	 * of the main loop) cleans up any orphaned scopes.
	 */
	YBCDistTraceStartRootSpan(redacted_query_string, span_ctx, MyDatabaseId, GetUserId());
	return comment_span_ctx;
}

/*
 * exec_simple_query
 *
 * Execute a "simple Query" protocol message.
 */
static void
exec_simple_query(const char *query_string, CommandTag yb_command_tag)
{
	CommandDest dest = whereToSendOutput;
	MemoryContext oldcontext;
	List	   *parsetree_list;
	ListCell   *parsetree_item;
	bool		save_log_statement_stats = log_statement_stats;
	bool		was_logged = false;
	bool		use_implicit_block;
	char		msec_str[32];

	const char *yb_redacted_query_string;

	/*
	 * Report query to various monitoring facilities.
	 */
	debug_query_string = query_string;

	yb_redacted_query_string = YbRedactPasswordIfExists(query_string,
														yb_command_tag);
	pgstat_report_activity(STATE_RUNNING, yb_redacted_query_string);

	TRACE_POSTGRESQL_QUERY_START(query_string);

	yb_maybe_start_trace_root_span(yb_redacted_query_string, true, NULL, true);

	/*
	 * We use save_log_statement_stats so ShowUsage doesn't report incorrect
	 * results because ResetUsage wasn't called.
	 */
	if (save_log_statement_stats)
		ResetUsage();

	/*
	 * Start up a transaction command.  All queries generated by the
	 * query_string will be in this same command block, *unless* we find a
	 * BEGIN/COMMIT/ABORT statement; we have to force a new xact command after
	 * one of those, else bad things will happen in xact.c. (Note that this
	 * will normally change current memory context.)
	 */
	yb_start_xact_command_internal(yb_skip_read_committed_internal_savepoint(yb_command_tag));

	/*
	 * Zap any pre-existing unnamed statement.  (While not strictly necessary,
	 * it seems best to define simple-Query mode as if it used the unnamed
	 * statement and portal; this ensures we recover any storage used by prior
	 * unnamed operations.)
	 */
	drop_unnamed_stmt();

	/*
	 * Switch to appropriate context for constructing parsetrees.
	 */
	oldcontext = MemoryContextSwitchTo(MessageContext);

	/*
	 * Do basic parsing of the query or queries (this should be safe even if
	 * we are in aborted transaction state!)
	 */
	parsetree_list = pg_parse_query(query_string);

	/* Log immediately if dictated by log_statement */
	if (check_log_statement(parsetree_list))
	{
		ereport(LOG,
				(errmsg("statement: %s", yb_redacted_query_string),
				 errhidestmt(true),
				 errdetail_execute(parsetree_list)));
		was_logged = true;
	}

	/*
	 * Switch back to transaction context to enter the loop.
	 */
	MemoryContextSwitchTo(oldcontext);

	/*
	 * For historical reasons, if multiple SQL statements are given in a
	 * single "simple Query" message, we execute them as a single transaction,
	 * unless explicit transaction control commands are included to make
	 * portions of the list be separate transactions.  To represent this
	 * behavior properly in the transaction machinery, we use an "implicit"
	 * transaction block.
	 */
	use_implicit_block = (list_length(parsetree_list) > 1);
	yb_is_multi_statement_query = use_implicit_block;

	/*
	 * Run through the raw parsetree(s) and process each one.
	 */
	foreach(parsetree_item, parsetree_list)
	{
		RawStmt    *parsetree = lfirst_node(RawStmt, parsetree_item);
		bool		snapshot_set = false;
		CommandTag	commandTag;
		QueryCompletion qc;
		MemoryContext per_parsetree_context = NULL;
		List	   *querytree_list,
				   *plantree_list;
		Portal		portal;
		DestReceiver *receiver;
		int16		format;
		const char *cmdtagname;
		size_t		cmdtaglen;
		bool		yb_collect_commit_stats = false;

		pgstat_report_query_id(0, true);
		pgstat_report_plan_id(0, true);

		/*
		 * Get the command name for use in status display (it also becomes the
		 * default completion tag, in PortalDefineQuery).  Set ps_status and
		 * do any special start-of-SQL-command processing needed by the
		 * destination.
		 */
		commandTag = CreateCommandTag(parsetree->stmt);
		cmdtagname = GetCommandTagNameAndLen(commandTag, &cmdtaglen);

		set_ps_display_with_len(cmdtagname, cmdtaglen);

		BeginCommand(commandTag, dest);

		/*
		 * If we are in an aborted transaction, reject all commands except
		 * COMMIT/ABORT.  It is important that this test occur before we try
		 * to do parse analysis, rewrite, or planning, since all those phases
		 * try to do database accesses, which may fail in abort state. (It
		 * might be safe to allow some additional utility commands in this
		 * state, but not many...)
		 */
		if (IsAbortedTransactionBlockState() &&
			!IsTransactionExitStmt(parsetree->stmt))
			ereport(ERROR,
					(errcode(ERRCODE_IN_FAILED_SQL_TRANSACTION),
					 errmsg("current transaction is aborted, "
							"commands ignored until end of transaction block")));

		/*
		 * YB: Reject the statement while the catalog is unreadable as of
		 * yb_read_time; only SET/RESET yb_read_time and SHOW get through.
		 */
		YbCheckReadTimeTooOld(parsetree->stmt);

		/* Make sure we are in a transaction command */
		yb_start_xact_command_internal(yb_skip_read_committed_internal_savepoint(commandTag));

		/*
		 * If using an implicit transaction block, and we're not already in a
		 * transaction block, start an implicit block to force this statement
		 * to be grouped together with any following ones.  (We must do this
		 * each time through the loop; otherwise, a COMMIT/ROLLBACK in the
		 * list would cause later statements to not be grouped.)
		 */
		if (use_implicit_block)
			BeginImplicitTransactionBlock();

		/* If we got a cancel signal in parsing or prior command, quit */
		CHECK_FOR_INTERRUPTS();

		/*
		 * Set up a snapshot if parse analysis/planning will need one.
		 */
		if (analyze_requires_snapshot(parsetree))
		{
			PushActiveSnapshot(GetTransactionSnapshot());
			snapshot_set = true;
		}

		/*
		 * OK to analyze, rewrite, and plan this query.
		 *
		 * Switch to appropriate context for constructing query and plan trees
		 * (these can't be in the transaction context, as that will get reset
		 * when the command is COMMIT/ROLLBACK).  If we have multiple
		 * parsetrees, we use a separate context for each one, so that we can
		 * free that memory before moving on to the next one.  But for the
		 * last (or only) parsetree, just use MessageContext, which will be
		 * reset shortly after completion anyway.  In event of an error, the
		 * per_parsetree_context will be deleted when MessageContext is reset.
		 */
		if (lnext(parsetree_list, parsetree_item) != NULL)
		{
			per_parsetree_context =
				AllocSetContextCreate(MessageContext,
									  "per-parsetree message context",
									  ALLOCSET_DEFAULT_SIZES);
			oldcontext = MemoryContextSwitchTo(per_parsetree_context);
		}
		else
			oldcontext = MemoryContextSwitchTo(MessageContext);

		querytree_list = pg_analyze_and_rewrite_fixedparams(parsetree, query_string,
															NULL, 0, NULL);

		if (YBCIsDistTraceEnabled() && YBCDistTraceIsRootSpan())
			YbDistTraceSetQueryIdToRootSpan(querytree_list);

		plantree_list = pg_plan_queries(querytree_list, query_string,
										CURSOR_OPT_PARALLEL_OK, NULL);

		/*
		 * Done with the snapshot used for parsing/planning.
		 *
		 * While it looks promising to reuse the same snapshot for query
		 * execution (at least for simple protocol), unfortunately it causes
		 * execution to use a snapshot that has been acquired before locking
		 * any of the tables mentioned in the query.  This creates user-
		 * visible anomalies, so refrain.  Refer to
		 * https://postgr.es/m/flat/5075D8DF.6050500@fuzzy.cz for details.
		 */
		if (snapshot_set)
			PopActiveSnapshot();

		/* If we got a cancel signal in analysis or planning, quit */
		CHECK_FOR_INTERRUPTS();

		/*
		 * Create unnamed portal to run the query or queries in. If there
		 * already is one, silently drop it.
		 */
		portal = CreatePortal("", true, true);
		/* Don't display the portal in pg_cursors */
		portal->visible = false;

		/*
		 * We don't have to copy anything into the portal, because everything
		 * we are passing here is in MessageContext or the
		 * per_parsetree_context, and so will outlive the portal anyway.
		 */
		PortalDefineQuery(portal,
						  NULL,
						  query_string,
						  commandTag,
						  plantree_list,
						  NULL);

		/*
		 * Start the portal.  No parameters here.
		 */
		/* YB: the execute span covers PortalStart (ExecutorStart) as well as PortalRun. */
		YB_DIST_TRACE_START_SPAN("execute");
		PortalStart(portal, NULL, 0, InvalidSnapshot);

		/*
		 * Select the appropriate output format: text unless we are doing a
		 * FETCH from a binary cursor.  (Pretty grotty to have to do this here
		 * --- but it avoids grottiness in other places.  Ah, the joys of
		 * backward compatibility...)
		 */
		format = 0;				/* TEXT is default */
		if (IsA(parsetree->stmt, FetchStmt))
		{
			FetchStmt  *stmt = (FetchStmt *) parsetree->stmt;

			if (!stmt->ismove)
			{
				Portal		fportal = GetPortalByName(stmt->portalname);

				if (PortalIsValid(fportal) &&
					(fportal->cursorOptions & CURSOR_OPT_BINARY))
					format = 1; /* BINARY */
			}
		}
		PortalSetResultFormat(portal, 1, &format);

		/*
		 * Now we can create the destination receiver object.
		 */
		receiver = CreateDestReceiver(dest);
		if (dest == DestRemote)
			SetRemoteDestReceiverParams(receiver, portal);

		/*
		 * Switch back to transaction context for execution.
		 */
		MemoryContextSwitchTo(oldcontext);

		yb_collect_commit_stats =
			YbShouldCollectCommitStats(yb_command_tag,
									   use_implicit_block,
									   (lnext(parsetree_list, parsetree_item) == NULL));

		if (yb_collect_commit_stats)
			YbToggleCommitStatsCollection(true);

		/*
		 * Run the portal to completion, and then drop it (and the receiver).
		 */
		(void) PortalRun(portal,
						 FETCH_ALL,
						 true,	/* always top level */
						 receiver,
						 receiver,
						 &qc);
		YB_DIST_TRACE_END_SPAN();

		/*
		 * YB: The receiver is allocated in the MessageContext and needs to
		 * outlive the current transaction if commit stats need to be collected.
		 * We will use the same receiver to publish the commit stats.
		 */
		if (!yb_collect_commit_stats)
			receiver->rDestroy(receiver);

		PortalDrop(portal, false);

		if (lnext(parsetree_list, parsetree_item) == NULL)
		{
			/*
			 * If this is the last parsetree of the query string, close down
			 * transaction statement before reporting command-complete.  This
			 * is so that any end-of-transaction errors are reported before
			 * the command-complete message is issued, to avoid confusing
			 * clients who will expect either a command-complete message or an
			 * error, not one and then the other.  Also, if we're using an
			 * implicit transaction block, we must close that out first.
			 */
			if (use_implicit_block)
				EndImplicitTransactionBlock();
			finish_xact_command();

			if (yb_collect_commit_stats)
			{
				/* Note that this will also drop the receiver */
				YbCollectCommitStats(receiver, &format);
				YbToggleCommitStatsCollection(false);
			}
		}
		else if (IsA(parsetree->stmt, TransactionStmt))
		{
			/*
			 * If this was a transaction control statement, commit it. We will
			 * start a new xact command for the next command.
			 */
			finish_xact_command();
		}
		else
		{
			/*
			 * We had better not see XACT_FLAGS_NEEDIMMEDIATECOMMIT set if
			 * we're not calling finish_xact_command().  (The implicit
			 * transaction block should have prevented it from getting set.)
			 */
			Assert(!(MyXactFlags & XACT_FLAGS_NEEDIMMEDIATECOMMIT));

			/*
			 * We need a CommandCounterIncrement after every query, except
			 * those that start or end a transaction block.
			 */
			CommandCounterIncrement();

			/*
			 * Disable statement timeout between queries of a multi-query
			 * string, so that the timeout applies separately to each query.
			 * (Our next loop iteration will start a fresh timeout.)
			 */
			disable_statement_timeout();
		}

		/*
		 * Tell client that we're done with this query.  Note we emit exactly
		 * one EndCommand report for each raw parsetree, thus one for each SQL
		 * command the client sent, regardless of rewriting. (But a command
		 * aborted by error will not send an EndCommand report at all.)
		 */
		EndCommand(&qc, dest, false);

		/* Now we may drop the per-parsetree context, if one was created. */
		if (per_parsetree_context)
			MemoryContextDelete(per_parsetree_context);
	}							/* end loop over parsetrees */

	/*
	 * Close down transaction statement, if one is open.  (This will only do
	 * something if the parsetree list was empty; otherwise the last loop
	 * iteration already did it.)
	 */
	finish_xact_command();

	/*
	 * If there were no parsetrees, return EmptyQueryResponse message.
	 */
	if (!parsetree_list)
		NullCommand(dest);

	/*
	 * Emit duration logging if appropriate.
	 */
	switch (check_log_duration(msec_str, was_logged))
	{
		case 1:
			ereport(LOG,
					(errmsg("duration: %s ms", msec_str),
					 errhidestmt(true)));
			break;
		case 2:
			ereport(LOG,
					(errmsg("duration: %s ms  statement: %s",
							msec_str, yb_redacted_query_string),
					 errhidestmt(true),
					 errdetail_execute(parsetree_list)));
			break;
	}

	if (save_log_statement_stats)
		ShowUsage("QUERY STATISTICS");

	YbDistTraceEndOpenNodeSpans();
	YB_DIST_TRACE_END_SPAN();
	TRACE_POSTGRESQL_QUERY_DONE(query_string);

	debug_query_string = NULL;
}

static void
yb_send_yb_parse_complete(const char *yb_echo, int yb_echo_len)
{
	StringInfoData buf;

	pq_beginmessage(&buf, '6');
	pq_sendbytes(&buf, yb_echo, yb_echo_len);
	pq_endmessage(&buf);
}

/*
 * exec_parse_message
 *
 * Execute a "Parse" protocol message.
 */
static void
exec_parse_message(const char *query_string,	/* string to execute */
				   const char *stmt_name,	/* name for prepared stmt */
				   Oid *paramTypes, /* parameter types */
				   int numParams,	/* number of parameters */
				   CommandDest yb_output_dest, /* where to send output */
				   const char *yb_echo,
				   int yb_echo_len)
{
	MemoryContext unnamed_stmt_context = NULL;
	MemoryContext oldcontext;
	List	   *parsetree_list;
	RawStmt    *raw_parse_tree;
	List	   *querytree_list;
	CachedPlanSource *psrc;
	bool		is_named;
	bool		save_log_statement_stats = log_statement_stats;
	char		msec_str[32];

	const char *yb_redacted_query_string;
	CommandTag	yb_command_tag;
	YbcOtelSpanContext yb_comment_span_ctx;

	uint64		yb_msg_query_id = YbAshGetConstQueryId();

	/*
	 * Report query to various monitoring facilities.
	 */
	debug_query_string = query_string;

	/* Use YbParseCommandTag to suppress error warnings. */
	yb_command_tag = YbParseCommandTag(query_string);
	yb_redacted_query_string = YbRedactPasswordIfExists(query_string,
														yb_command_tag);
	pgstat_report_activity(STATE_RUNNING, yb_redacted_query_string);
	yb_capture_xact_snapshot_state();

	/*
	 * YB: Drain any deferred query_id from the previous message so it is not
	 * attributed to the catalog reads in pg_analyze_and_rewrite below. The
	 * real query_id is pushed later by yb_ash's post_parse_analyze hook.
	 */
	YbAshSetQueryPlanPairForMessage(yb_msg_query_id);

	set_ps_display("PARSE");

	/* YB: Start the extended query protocol root span and ext.parse child. */
	yb_comment_span_ctx = yb_maybe_start_trace_root_span(yb_redacted_query_string, true,
														 NULL, true);
	YB_DIST_TRACE_START_SPAN("ext.parse");

	if (save_log_statement_stats)
		ResetUsage();

	ereport(DEBUG2,
			(errmsg_internal("parse %s: %s",
							 *stmt_name ? stmt_name : "<unnamed>",
							 yb_redacted_query_string)));

	/*
	 * Start up a transaction command so we can run parse analysis etc. (Note
	 * that this will normally change current memory context.) Nothing happens
	 * if we are already in one.  This also arms the statement timeout if
	 * necessary.
	 */
	yb_start_xact_command_internal(yb_skip_read_committed_internal_savepoint(yb_command_tag));

	/*
	 * Switch to appropriate context for constructing parsetrees.
	 *
	 * We have two strategies depending on whether the prepared statement is
	 * named or not.  For a named prepared statement, we do parsing in
	 * MessageContext and copy the finished trees into the prepared
	 * statement's plancache entry; then the reset of MessageContext releases
	 * temporary space used by parsing and rewriting. For an unnamed prepared
	 * statement, we assume the statement isn't going to hang around long, so
	 * getting rid of temp space quickly is probably not worth the costs of
	 * copying parse trees.  So in this case, we create the plancache entry's
	 * query_context here, and do all the parsing work therein.
	 */
	is_named = (stmt_name[0] != '\0');
	if (is_named)
	{
		/* Named prepared statement --- parse in MessageContext */
		oldcontext = MemoryContextSwitchTo(MessageContext);
	}
	else
	{
		/* Unnamed prepared statement --- release any prior unnamed stmt */
		drop_unnamed_stmt();
		/* Create context for parsing */
		unnamed_stmt_context =
			AllocSetContextCreate(MessageContext,
								  "unnamed prepared statement",
								  ALLOCSET_DEFAULT_SIZES);
		oldcontext = MemoryContextSwitchTo(unnamed_stmt_context);
	}

	/*
	 * Do basic parsing of the query or queries (this should be safe even if
	 * we are in aborted transaction state!)
	 */
	parsetree_list = pg_parse_query(query_string);

	/*
	 * We only allow a single user statement in a prepared statement. This is
	 * mainly to keep the protocol simple --- otherwise we'd need to worry
	 * about multiple result tupdescs and things like that.
	 */
	if (list_length(parsetree_list) > 1)
		ereport(ERROR,
				(errcode(ERRCODE_SYNTAX_ERROR),
				 errmsg("cannot insert multiple commands into a prepared statement")));

	if (parsetree_list != NIL)
	{
		bool		snapshot_set = false;

		raw_parse_tree = linitial_node(RawStmt, parsetree_list);

		/*
		 * If we are in an aborted transaction, reject all commands except
		 * COMMIT/ROLLBACK.  It is important that this test occur before we
		 * try to do parse analysis, rewrite, or planning, since all those
		 * phases try to do database accesses, which may fail in abort state.
		 * (It might be safe to allow some additional utility commands in this
		 * state, but not many...)
		 */
		if (IsAbortedTransactionBlockState() &&
			!IsTransactionExitStmt(raw_parse_tree->stmt))
			ereport(ERROR,
					(errcode(ERRCODE_IN_FAILED_SQL_TRANSACTION),
					 errmsg("current transaction is aborted, "
							"commands ignored until end of transaction block")));

		/* YB: same treatment while the catalog is unreadable as of yb_read_time */
		YbCheckReadTimeTooOld(raw_parse_tree->stmt);

		/*
		 * Create the CachedPlanSource before we do parse analysis, since it
		 * needs to see the unmodified raw parse tree.
		 */
		psrc = CreateCachedPlan(raw_parse_tree, query_string,
								CreateCommandTag(raw_parse_tree->stmt));

		/*
		 * Set up a snapshot if parse analysis will need one.
		 */
		if (analyze_requires_snapshot(raw_parse_tree))
		{
			PushActiveSnapshot(GetTransactionSnapshot());
			snapshot_set = true;
		}

		/*
		 * Analyze and rewrite the query.  Note that the originally specified
		 * parameter set is not required to be complete, so we have to use
		 * pg_analyze_and_rewrite_varparams().
		 */
		querytree_list = pg_analyze_and_rewrite_varparams(raw_parse_tree,
														  query_string,
														  &paramTypes,
														  &numParams,
														  NULL);

		/* Done with the snapshot used for parsing */
		if (snapshot_set)
			PopActiveSnapshot();
	}
	else
	{
		/* Empty input string.  This is legal. */
		raw_parse_tree = NULL;
		psrc = CreateCachedPlan(raw_parse_tree, query_string,
								CMDTAG_UNKNOWN);
		querytree_list = NIL;
	}

	/*
	 * CachedPlanSource must be a direct child of MessageContext before we
	 * reparent unnamed_stmt_context under it, else we have a disconnected
	 * circular subgraph.  Klugy, but less so than flipping contexts even more
	 * above.
	 */
	if (unnamed_stmt_context)
		MemoryContextSetParent(psrc->context, MessageContext);

	/* Finish filling in the CachedPlanSource */
	CompleteCachedPlan(psrc,
					   querytree_list,
					   unnamed_stmt_context,
					   paramTypes,
					   numParams,
					   NULL,
					   NULL,
					   CURSOR_OPT_PARALLEL_OK,	/* allow parallel mode */
					   true);	/* fixed result */

	/* YB: Keep the comment traceparent with the plan for later cycles. */
	if (yb_comment_span_ctx)
	{
		MemoryContext yb_oldcontext = MemoryContextSwitchTo(psrc->context);

		psrc->yb_comment_span_ctx = YBCCopySpanContext(yb_comment_span_ctx);
		MemoryContextSwitchTo(yb_oldcontext);
	}

	/* If we got a cancel signal during analysis, quit */
	CHECK_FOR_INTERRUPTS();

	if (is_named)
	{
		/*
		 * Store the query as a prepared statement.
		 */
		StorePreparedStatement(stmt_name, psrc, false);
	}
	else
	{
		/*
		 * We just save the CachedPlanSource into unnamed_stmt_psrc.
		 */
		SaveCachedPlan(psrc);
		unnamed_stmt_psrc = psrc;
	}

	MemoryContextSwitchTo(oldcontext);

	/*
	 * We do NOT close the open transaction command here; that only happens
	 * when the client sends Sync.  Instead, do CommandCounterIncrement just
	 * in case something happened during parse/plan.
	 */
	CommandCounterIncrement();

	/*
	 * Send ParseComplete.
	 *
	 * YB: Send a custom packet as requested by Connection Manager.
	 */

	if (yb_output_dest == DestRemote)
	{
		if (YbIsClientYsqlConnMgr())
			yb_send_yb_parse_complete(yb_echo, yb_echo_len);
		else
			pq_putemptymessage(PqMsg_ParseComplete);
	}
	/*
	 * Emit duration logging if appropriate.
	 */
	switch (check_log_duration(msec_str, false))
	{
		case 1:
			ereport(LOG,
					(errmsg("duration: %s ms", msec_str),
					 errhidestmt(true)));
			break;
		case 2:
			ereport(LOG,
					(errmsg("duration: %s ms  parse %s: %s",
							msec_str,
							*stmt_name ? stmt_name : "<unnamed>",
							yb_redacted_query_string),
					 errhidestmt(true)));
			break;
	}

	if (save_log_statement_stats)
		ShowUsage("PARSE MESSAGE STATISTICS");

	YB_DIST_TRACE_END_SPAN(); /* ext.parse */

	YbAshResetQueryPlanPairForMessage(yb_msg_query_id);

	debug_query_string = NULL;
}

/*
 * exec_bind_message
 *
 * Process a "Bind" message to create a portal from a prepared statement
 */
static void
exec_bind_message(StringInfo input_message)
{
	const char *portal_name;
	const char *stmt_name;
	int			numPFormats;
	int16	   *pformats = NULL;
	int			numParams;
	int			numRFormats;
	int16	   *rformats = NULL;
	CachedPlanSource *psrc;
	CachedPlan *cplan;
	Portal		portal;
	char	   *query_string;
	char	   *saved_stmt_name;
	ParamListInfo params;
	MemoryContext oldContext;
	bool		save_log_statement_stats = log_statement_stats;
	bool		snapshot_set = false;
	char		msec_str[32];
	ParamsErrorCbData params_data;
	ErrorContextCallback params_errcxt;
	ListCell   *lc;

	const char *yb_redacted_query_string;
	uint64		yb_msg_query_id = YbAshGetConstQueryId();

	yb_capture_xact_snapshot_state();

	/* Get the fixed part of the message */
	portal_name = pq_getmsgstring(input_message);
	stmt_name = pq_getmsgstring(input_message);

	ereport(DEBUG2,
			(errmsg_internal("bind %s to %s",
							 *portal_name ? portal_name : "<unnamed>",
							 *stmt_name ? stmt_name : "<unnamed>")));

	/* Find prepared statement */
	if (stmt_name[0] != '\0')
	{
		PreparedStatement *pstmt;

		pstmt = FetchPreparedStatement(stmt_name, true);
		psrc = pstmt->plansource;
	}
	else
	{
		/* special-case the unnamed statement */
		psrc = unnamed_stmt_psrc;
		if (!psrc)
			ereport(ERROR,
					(errcode(ERRCODE_UNDEFINED_PSTATEMENT),
					 errmsg("unnamed prepared statement does not exist")));
	}

	/*
	 * Report query to various monitoring facilities.
	 */
	debug_query_string = psrc->query_string;

	yb_redacted_query_string = YbRedactPasswordIfExists(psrc->query_string,
														psrc->commandTag);
	pgstat_report_activity(STATE_RUNNING, yb_redacted_query_string);

	foreach(lc, psrc->query_list)
	{
		Query	   *query = lfirst_node(Query, lc);

		if (query->queryId != INT64CONST(0))
		{
			pgstat_report_query_id(query->queryId, false);
			yb_msg_query_id = query->queryId;
			break;
		}
	}

	/* YB: Drain any deferred query_id and push this Bind's cached id. */
	YbAshSetQueryPlanPairForMessage(yb_msg_query_id);

	set_ps_display("BIND");

	/*
	 * YB: Start root span if this is the first extended protocol message
	 * (e.g. named prepared statement reuse without a preceding Parse).
	 */
	yb_maybe_start_trace_root_span(yb_redacted_query_string, true,
								   psrc->yb_comment_span_ctx, true);
	YB_DIST_TRACE_START_SPAN("ext.bind");

	if (save_log_statement_stats)
		ResetUsage();

	/*
	 * Start up a transaction command so we can call functions etc. (Note that
	 * this will normally change current memory context.) Nothing happens if
	 * we are already in one.  This also arms the statement timeout if
	 * necessary.
	 */
	yb_start_xact_command_internal(yb_skip_read_committed_internal_savepoint(psrc->commandTag));

	/* Switch back to message context */
	MemoryContextSwitchTo(MessageContext);

	/* Get the parameter format codes */
	numPFormats = pq_getmsgint(input_message, 2);
	if (numPFormats > 0)
	{
		pformats = palloc_array(int16, numPFormats);
		for (int i = 0; i < numPFormats; i++)
			pformats[i] = pq_getmsgint(input_message, 2);
	}

	/* Get the parameter value count */
	numParams = pq_getmsgint(input_message, 2);

	if (numPFormats > 1 && numPFormats != numParams)
		ereport(ERROR,
				(errcode(ERRCODE_PROTOCOL_VIOLATION),
				 errmsg("bind message has %d parameter formats but %d parameters",
						numPFormats, numParams)));

	if (numParams != psrc->num_params)
		ereport(ERROR,
				(errcode(ERRCODE_PROTOCOL_VIOLATION),
				 errmsg("bind message supplies %d parameters, but prepared statement \"%s\" requires %d",
						numParams, stmt_name, psrc->num_params)));

	/*
	 * If we are in aborted transaction state, the only portals we can
	 * actually run are those containing COMMIT or ROLLBACK commands. We
	 * disallow binding anything else to avoid problems with infrastructure
	 * that expects to run inside a valid transaction.  We also disallow
	 * binding any parameters, since we can't risk calling user-defined I/O
	 * functions.
	 */
	if (IsAbortedTransactionBlockState() &&
		(!(psrc->raw_parse_tree &&
		   IsTransactionExitStmt(psrc->raw_parse_tree->stmt)) ||
		 numParams != 0))
		ereport(ERROR,
				(errcode(ERRCODE_IN_FAILED_SQL_TRANSACTION),
				 errmsg("current transaction is aborted, "
						"commands ignored until end of transaction block")));

	/* YB: same treatment while the catalog is unreadable as of yb_read_time */
	if (psrc->raw_parse_tree)
		YbCheckReadTimeTooOld(psrc->raw_parse_tree->stmt);

	/*
	 * Create the portal.  Allow silent replacement of an existing portal only
	 * if the unnamed portal is specified.
	 */
	if (portal_name[0] == '\0')
		portal = CreatePortal(portal_name, true, true);
	else
		portal = CreatePortal(portal_name, false, false);

	INJECTION_POINT("bind-portal-created", NULL);

	/*
	 * Prepare to copy stuff into the portal's memory context.  We do all this
	 * copying first, because it could possibly fail (out-of-memory) and we
	 * don't want a failure to occur between GetCachedPlan and
	 * PortalDefineQuery; that would result in leaking our plancache refcount.
	 */
	oldContext = MemoryContextSwitchTo(portal->portalContext);

	/* Copy the plan's query string into the portal */
	query_string = pstrdup(psrc->query_string);

	/* Likewise make a copy of the statement name, unless it's unnamed */
	if (stmt_name[0])
		saved_stmt_name = pstrdup(stmt_name);
	else
		saved_stmt_name = NULL;

	/*
	 * Set a snapshot if we have parameters to fetch (since the input
	 * functions might need it) or the query isn't a utility command (and
	 * hence could require redoing parse analysis and planning).  We keep the
	 * snapshot active till we're done, so that plancache.c doesn't have to
	 * take new ones.
	 */
	if (numParams > 0 ||
		(psrc->raw_parse_tree &&
		 analyze_requires_snapshot(psrc->raw_parse_tree)))
	{
		PushActiveSnapshot(GetTransactionSnapshot());
		snapshot_set = true;
	}

	/*
	 * Fetch parameters, if any, and store in the portal's memory context.
	 */
	if (numParams > 0)
	{
		char	  **knownTextValues = NULL; /* allocate on first use */
		BindParamCbData one_param_data;

		/*
		 * Set up an error callback so that if there's an error in this phase,
		 * we can report the specific parameter causing the problem.
		 */
		one_param_data.portalName = portal->name;
		one_param_data.paramno = -1;
		one_param_data.paramval = NULL;
		params_errcxt.previous = error_context_stack;
		params_errcxt.callback = bind_param_error_callback;
		params_errcxt.arg = &one_param_data;
		error_context_stack = &params_errcxt;

		params = makeParamList(numParams);

		for (int paramno = 0; paramno < numParams; paramno++)
		{
			Oid			ptype = psrc->param_types[paramno];
			int32		plength;
			Datum		pval;
			bool		isNull;
			StringInfoData pbuf;
			char		csave;
			int16		pformat;

			one_param_data.paramno = paramno;
			one_param_data.paramval = NULL;

			plength = pq_getmsgint(input_message, 4);
			isNull = (plength == -1);

			if (!isNull)
			{
				char	   *pvalue;

				/*
				 * Rather than copying data around, we just initialize a
				 * StringInfo pointing to the correct portion of the message
				 * buffer.  We assume we can scribble on the message buffer to
				 * add a trailing NUL which is required for the input function
				 * call.
				 */
				pvalue = unconstify(char *, pq_getmsgbytes(input_message, plength));
				csave = pvalue[plength];
				pvalue[plength] = '\0';
				initReadOnlyStringInfo(&pbuf, pvalue, plength);
			}
			else
			{
				pbuf.data = NULL;	/* keep compiler quiet */
				csave = 0;
			}

			if (numPFormats > 1)
				pformat = pformats[paramno];
			else if (numPFormats > 0)
				pformat = pformats[0];
			else
				pformat = 0;	/* default = text */

			if (pformat == 0)	/* text mode */
			{
				Oid			typinput;
				Oid			typioparam;
				char	   *pstring;

				getTypeInputInfo(ptype, &typinput, &typioparam);

				/*
				 * We have to do encoding conversion before calling the
				 * typinput routine.
				 */
				if (isNull)
					pstring = NULL;
				else
					pstring = pg_client_to_server(pbuf.data, plength);

				/* Now we can log the input string in case of error */
				one_param_data.paramval = pstring;

				pval = OidInputFunctionCall(typinput, pstring, typioparam, -1);

				one_param_data.paramval = NULL;

				/*
				 * If we might need to log parameters later, save a copy of
				 * the converted string in MessageContext; then free the
				 * result of encoding conversion, if any was done.
				 */
				if (pstring)
				{
					if (log_parameter_max_length_on_error != 0)
					{
						MemoryContext oldcxt;

						oldcxt = MemoryContextSwitchTo(MessageContext);

						if (knownTextValues == NULL)
							knownTextValues = palloc0_array(char *, numParams);

						if (log_parameter_max_length_on_error < 0)
							knownTextValues[paramno] = pstrdup(pstring);
						else
						{
							/*
							 * We can trim the saved string, knowing that we
							 * won't print all of it.  But we must copy at
							 * least two more full characters than
							 * BuildParamLogString wants to use; otherwise it
							 * might fail to include the trailing ellipsis.
							 */
							knownTextValues[paramno] =
								pnstrdup(pstring,
										 log_parameter_max_length_on_error
										 + 2 * MAX_MULTIBYTE_CHAR_LEN);
						}

						MemoryContextSwitchTo(oldcxt);
					}
					if (pstring != pbuf.data)
						pfree(pstring);
				}
			}
			else if (pformat == 1)	/* binary mode */
			{
				Oid			typreceive;
				Oid			typioparam;
				StringInfo	bufptr;

				/*
				 * Call the parameter type's binary input converter
				 */
				getTypeBinaryInputInfo(ptype, &typreceive, &typioparam);

				if (isNull)
					bufptr = NULL;
				else
					bufptr = &pbuf;

				pval = OidReceiveFunctionCall(typreceive, bufptr, typioparam, -1);

				/* Trouble if it didn't eat the whole buffer */
				if (!isNull && pbuf.cursor != pbuf.len)
					ereport(ERROR,
							(errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
							 errmsg("incorrect binary data format in bind parameter %d",
									paramno + 1)));
			}
			else
			{
				ereport(ERROR,
						(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						 errmsg("unsupported format code: %d",
								pformat)));
				pval = 0;		/* keep compiler quiet */
			}

			/* Restore message buffer contents */
			if (!isNull)
				pbuf.data[plength] = csave;

			params->params[paramno].value = pval;
			params->params[paramno].isnull = isNull;

			/*
			 * We mark the params as CONST.  This ensures that any custom plan
			 * makes full use of the parameter values.
			 */
			params->params[paramno].pflags = PARAM_FLAG_CONST;
			params->params[paramno].ptype = ptype;
		}

		/* Pop the per-parameter error callback */
		error_context_stack = error_context_stack->previous;

		/*
		 * Once all parameters have been received, prepare for printing them
		 * in future errors, if configured to do so.  (This is saved in the
		 * portal, so that they'll appear when the query is executed later.)
		 */
		if (log_parameter_max_length_on_error != 0)
			params->paramValuesStr =
				BuildParamLogString(params,
									knownTextValues,
									log_parameter_max_length_on_error);
	}
	else
		params = NULL;

	/* Done storing stuff in portal's context */
	MemoryContextSwitchTo(oldContext);

	/*
	 * Set up another error callback so that all the parameters are logged if
	 * we get an error during the rest of the BIND processing.
	 */
	params_data.portalName = portal->name;
	params_data.params = params;
	params_errcxt.previous = error_context_stack;
	params_errcxt.callback = ParamsErrorCallback;
	params_errcxt.arg = &params_data;
	error_context_stack = &params_errcxt;

	/* Get the result format codes */
	numRFormats = pq_getmsgint(input_message, 2);
	if (numRFormats > 0)
	{
		rformats = palloc_array(int16, numRFormats);
		for (int i = 0; i < numRFormats; i++)
			rformats[i] = pq_getmsgint(input_message, 2);
	}

	pq_getmsgend(input_message);

	/*
	 * Obtain a plan from the CachedPlanSource.  Any cruft from (re)planning
	 * will be generated in MessageContext.  The plan refcount will be
	 * assigned to the Portal, so it will be released at portal destruction.
	 */
	cplan = GetCachedPlan(psrc, params, NULL, NULL);

	/*
	 * Now we can define the portal.
	 *
	 * DO NOT put any code that could possibly throw an error between the
	 * above GetCachedPlan call and here.
	 */
	PortalDefineQuery(portal,
					  saved_stmt_name,
					  query_string,
					  psrc->commandTag,
					  cplan->stmt_list,
					  cplan);

	INJECTION_POINT("bind-portal-defined", NULL);

	/* Portal is defined, set the plan ID based on its contents. */
	foreach(lc, portal->stmts)
	{
		PlannedStmt *plan = lfirst_node(PlannedStmt, lc);

		if (plan->planId != INT64CONST(0))
		{
			pgstat_report_plan_id(plan->planId, false);
			break;
		}
	}

	/*
	 * YB: A named portal can outlive its prepared statement (DEALLOCATE with
	 * the portal still open), so it gets its own copy, like sourceText.
	 */
	if (psrc->yb_comment_span_ctx)
	{
		MemoryContext yb_oldcontext = MemoryContextSwitchTo(portal->portalContext);

		portal->yb_comment_span_ctx = YBCCopySpanContext(psrc->yb_comment_span_ctx);
		MemoryContextSwitchTo(yb_oldcontext);
	}

	/* Done with the snapshot used for parameter I/O and parsing/planning */
	if (snapshot_set)
		PopActiveSnapshot();

	/*
	 * YB: Pop the Bind-phase query_id before PortalStart so that
	 * ExecutorStart (called inside PortalStart) correctly picks up the
	 * deferred-pop mechanism and stores the resolved plan_id rather than
	 * the placeholder 0 that was pushed at the top of exec_bind_message.
	 */
	YbAshResetQueryPlanPairForMessage(yb_msg_query_id);

	/*
	 * And we're ready to start portal execution.
	 */
	PortalStart(portal, params, 0, InvalidSnapshot);

	/*
	 * Apply the result format requests to the portal.
	 */
	PortalSetResultFormat(portal, numRFormats, rformats);

	/*
	 * Done binding; remove the parameters error callback.  Entries emitted
	 * later determine independently whether to log the parameters or not.
	 */
	error_context_stack = error_context_stack->previous;

	/*
	 * Send BindComplete.
	 */
	if (whereToSendOutput == DestRemote)
		pq_putemptymessage(PqMsg_BindComplete);

	/*
	 * Emit duration logging if appropriate.
	 */
	switch (check_log_duration(msec_str, false))
	{
		case 1:
			ereport(LOG,
					(errmsg("duration: %s ms", msec_str),
					 errhidestmt(true)));
			break;
		case 2:
			ereport(LOG,
					(errmsg("duration: %s ms  bind %s%s%s: %s",
							msec_str,
							*stmt_name ? stmt_name : "<unnamed>",
							*portal_name ? "/" : "",
							*portal_name ? portal_name : "",
							yb_redacted_query_string),
					 errhidestmt(true),
					 errdetail_params(params)));
			break;
	}

	if (save_log_statement_stats)
		ShowUsage("BIND MESSAGE STATISTICS");

	valgrind_report_error_query(debug_query_string);

	YB_DIST_TRACE_END_SPAN(); /* ext.bind */

	debug_query_string = NULL;
}

/*
 * exec_execute_message
 *
 * Process an "Execute" message for a portal
 */
static void
exec_execute_message(const char *portal_name, long max_rows)
{
	CommandDest dest;
	DestReceiver *receiver;
	Portal		portal;
	bool		completed;
	QueryCompletion qc;
	const char *sourceText;
	const char *prepStmtName;
	ParamListInfo portalParams;
	bool		save_log_statement_stats = log_statement_stats;
	bool		is_xact_command;
	bool		execute_is_fetch;
	bool		was_logged = false;
	char		msec_str[32];
	ParamsErrorCbData params_data;
	ErrorContextCallback params_errcxt;
	const char *cmdtagname;
	size_t		cmdtaglen;
	ListCell   *lc;

	/* Adjust destination to tell printtup.c what to do */
	dest = whereToSendOutput;
	if (dest == DestRemote)
		dest = DestRemoteExecute;

	portal = GetPortalByName(portal_name);
	if (!PortalIsValid(portal))
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_CURSOR),
				 errmsg("portal \"%s\" does not exist", portal_name)));

	/*
	 * If the original query was a null string, just return
	 * EmptyQueryResponse.
	 */
	if (portal->commandTag == CMDTAG_UNKNOWN)
	{
		Assert(portal->stmts == NIL);
		NullCommand(dest);
		return;
	}

	/* Does the portal contain a transaction command? */
	is_xact_command = IsTransactionStmtList(portal->stmts);

	/*
	 * We must copy the sourceText and prepStmtName into MessageContext in
	 * case the portal is destroyed during finish_xact_command.  We do not
	 * make a copy of the portalParams though, preferring to just not print
	 * them in that case.
	 */
	sourceText = pstrdup(portal->sourceText);
	if (portal->prepStmtName)
		prepStmtName = pstrdup(portal->prepStmtName);
	else
		prepStmtName = "<unnamed>";
	portalParams = portal->portalParams;

	/*
	 * Report query to various monitoring facilities.
	 */
	debug_query_string = sourceText;

	pgstat_report_activity(STATE_RUNNING, sourceText);

	foreach(lc, portal->stmts)
	{
		PlannedStmt *stmt = lfirst_node(PlannedStmt, lc);

		if (stmt->queryId != INT64CONST(0))
		{
			pgstat_report_query_id(stmt->queryId, false);
			break;
		}
	}

	foreach(lc, portal->stmts)
	{
		PlannedStmt *stmt = lfirst_node(PlannedStmt, lc);

		if (stmt->planId != INT64CONST(0))
		{
			pgstat_report_plan_id(stmt->planId, false);
			break;
		}
	}

	cmdtagname = GetCommandTagNameAndLen(portal->commandTag, &cmdtaglen);

	set_ps_display_with_len(cmdtagname, cmdtaglen);

	/* YB: Start root span if this is the first extended protocol message. */
	yb_maybe_start_trace_root_span(sourceText, false, portal->yb_comment_span_ctx, true);
	YB_DIST_TRACE_START_SPAN("ext.execute");

	if (save_log_statement_stats)
		ResetUsage();

	BeginCommand(portal->commandTag, dest);

	/*
	 * Create dest receiver in MessageContext (we don't want it in transaction
	 * context, because that may get deleted if portal contains VACUUM).
	 */
	receiver = CreateDestReceiver(dest);
	if (dest == DestRemoteExecute)
		SetRemoteDestReceiverParams(receiver, portal);

	/*
	 * Ensure we are in a transaction command (this should normally be the
	 * case already due to prior BIND).
	 */
	yb_start_xact_command_internal(yb_skip_read_committed_internal_savepoint(portal->commandTag));

	/*
	 * YB: in a pipeline, the command started above stays open until Sync, so
	 * the internal savepoint pushed with it is shared by every Execute of the
	 * batch, and is missing altogether when the first statement's tag skipped
	 * it. A retry would then roll back the wrong subtransaction, so give each
	 * Execute its own savepoint.
	 */
	if (YbUsesInternalStatementSavepoint() && IsTransactionBlock() &&
		!IsAbortedTransactionBlockState())
		YbReplaceInternalStatementSavepoint(!yb_skip_read_committed_internal_savepoint(portal->commandTag));

	/*
	 * If we re-issue an Execute protocol request against an existing portal,
	 * then we are only fetching more rows rather than completely re-executing
	 * the query from the start. atStart is never reset for a v3 portal, so we
	 * are safe to use this check.
	 */
	execute_is_fetch = !portal->atStart;

	/* Log immediately if dictated by log_statement */
	if (check_log_statement(portal->stmts))
	{
		ereport(LOG,
				(errmsg("%s %s%s%s: %s",
						execute_is_fetch ?
						_("execute fetch from") :
						_("execute"),
						prepStmtName,
						*portal_name ? "/" : "",
						*portal_name ? portal_name : "",
						sourceText),
				 errhidestmt(true),
				 errdetail_params(portalParams)));
		was_logged = true;
	}

	/*
	 * If we are in aborted transaction state, the only portals we can
	 * actually run are those containing COMMIT or ROLLBACK commands.
	 */
	if (IsAbortedTransactionBlockState() &&
		!IsTransactionExitStmtList(portal->stmts))
		ereport(ERROR,
				(errcode(ERRCODE_IN_FAILED_SQL_TRANSACTION),
				 errmsg("current transaction is aborted, "
						"commands ignored until end of transaction block")));

	/* Check for cancel signal before we start execution */
	CHECK_FOR_INTERRUPTS();

	/*
	 * Okay to run the portal.  Set the error callback so that parameters are
	 * logged.  The parameters must have been saved during the bind phase.
	 */
	params_data.portalName = portal->name;
	params_data.params = portalParams;
	params_errcxt.previous = error_context_stack;
	params_errcxt.callback = ParamsErrorCallback;
	params_errcxt.arg = &params_data;
	error_context_stack = &params_errcxt;

	if (max_rows <= 0)
		max_rows = FETCH_ALL;

	YB_DIST_TRACE_START_SPAN("execute");
	completed = PortalRun(portal,
						  max_rows,
						  true, /* always top level */
						  receiver,
						  receiver,
						  &qc);
	YB_DIST_TRACE_END_SPAN();

	receiver->rDestroy(receiver);

	/* Done executing; remove the params error callback */
	error_context_stack = error_context_stack->previous;

	if (completed)
	{
		if (is_xact_command || (MyXactFlags & XACT_FLAGS_NEEDIMMEDIATECOMMIT))
		{
			/*
			 * If this was a transaction control statement, commit it.  We
			 * will start a new xact command for the next command (if any).
			 * Likewise if the statement required immediate commit.  Without
			 * this provision, we wouldn't force commit until Sync is
			 * received, which creates a hazard if the client tries to
			 * pipeline immediate-commit statements.
			 */
			finish_xact_command();

			/*
			 * These commands typically don't have any parameters, and even if
			 * one did we couldn't print them now because the storage went
			 * away during finish_xact_command.  So pretend there were none.
			 */
			portalParams = NULL;
		}
		else
		{
			/*
			 * We need a CommandCounterIncrement after every query, except
			 * those that start or end a transaction block.
			 */
			CommandCounterIncrement();

			/*
			 * Set XACT_FLAGS_PIPELINING whenever we complete an Execute
			 * message without immediately committing the transaction.
			 */
			MyXactFlags |= XACT_FLAGS_PIPELINING;

			/*
			 * Disable statement timeout whenever we complete an Execute
			 * message.  The next protocol message will start a fresh timeout.
			 */
			disable_statement_timeout();
		}

		/* Send appropriate CommandComplete to client */
		EndCommand(&qc, dest, false);
	}
	else
	{
		/* Portal run not complete, so send PortalSuspended */
		if (whereToSendOutput == DestRemote)
			pq_putemptymessage(PqMsg_PortalSuspended);

		/*
		 * Set XACT_FLAGS_PIPELINING whenever we suspend an Execute message,
		 * too.
		 */
		MyXactFlags |= XACT_FLAGS_PIPELINING;
	}

	/*
	 * Emit duration logging if appropriate.
	 */
	switch (check_log_duration(msec_str, was_logged))
	{
		case 1:
			ereport(LOG,
					(errmsg("duration: %s ms", msec_str),
					 errhidestmt(true)));
			break;
		case 2:
			ereport(LOG,
					(errmsg("duration: %s ms  %s %s%s%s: %s",
							msec_str,
							execute_is_fetch ?
							_("execute fetch from") :
							_("execute"),
							prepStmtName,
							*portal_name ? "/" : "",
							*portal_name ? portal_name : "",
							sourceText),
					 errhidestmt(true),
					 errdetail_params(portalParams)));
			break;
	}

	if (save_log_statement_stats)
		ShowUsage("EXECUTE MESSAGE STATISTICS");

	valgrind_report_error_query(debug_query_string);

	YbDistTraceEndOpenNodeSpans();
	YB_DIST_TRACE_END_SPAN(); /* ext.execute */

	debug_query_string = NULL;
}

/*
 * check_log_statement
 *		Determine whether command should be logged because of log_statement
 *
 * stmt_list can be either raw grammar output or a list of planned
 * statements
 */
static bool
check_log_statement(List *stmt_list)
{
	ListCell   *stmt_item;

	if (log_statement == LOGSTMT_NONE)
		return false;
	if (log_statement == LOGSTMT_ALL)
		return true;

	/* Else we have to inspect the statement(s) to see whether to log */
	foreach(stmt_item, stmt_list)
	{
		Node	   *stmt = (Node *) lfirst(stmt_item);

		if (GetCommandLogLevel(stmt) <= log_statement)
			return true;
	}

	return false;
}

/*
 * check_log_duration
 *		Determine whether current command's duration should be logged
 *		We also check if this statement in this transaction must be logged
 *		(regardless of its duration).
 *
 * Returns:
 *		0 if no logging is needed
 *		1 if just the duration should be logged
 *		2 if duration and query details should be logged
 *
 * If logging is needed, the duration in msec is formatted into msec_str[],
 * which must be a 32-byte buffer.
 *
 * was_logged should be true if caller already logged query details (this
 * essentially prevents 2 from being returned).
 */
int
check_log_duration(char *msec_str, bool was_logged)
{
	if (log_duration || log_min_duration_sample >= 0 ||
		log_min_duration_statement >= 0 || xact_is_sampled)
	{
		long		secs;
		int			usecs;
		int			msecs;
		bool		exceeded_duration;
		bool		exceeded_sample_duration;
		bool		in_sample = false;

		TimestampDifference(GetCurrentStatementStartTimestamp(),
							GetCurrentTimestamp(),
							&secs, &usecs);
		msecs = usecs / 1000;

		/*
		 * This odd-looking test for log_min_duration_* being exceeded is
		 * designed to avoid integer overflow with very long durations: don't
		 * compute secs * 1000 until we've verified it will fit in int.
		 */
		exceeded_duration = (log_min_duration_statement == 0 ||
							 (log_min_duration_statement > 0 &&
							  (secs > log_min_duration_statement / 1000 ||
							   secs * 1000 + msecs >= log_min_duration_statement)));

		exceeded_sample_duration = (log_min_duration_sample == 0 ||
									(log_min_duration_sample > 0 &&
									 (secs > log_min_duration_sample / 1000 ||
									  secs * 1000 + msecs >= log_min_duration_sample)));

		/*
		 * Do not log if log_statement_sample_rate = 0. Log a sample if
		 * log_statement_sample_rate <= 1 and avoid unnecessary PRNG call if
		 * log_statement_sample_rate = 1.
		 */
		if (exceeded_sample_duration)
			in_sample = log_statement_sample_rate != 0 &&
				(log_statement_sample_rate == 1 ||
				 pg_prng_double(&pg_global_prng_state) <= log_statement_sample_rate);

		if (exceeded_duration || in_sample || log_duration || xact_is_sampled)
		{
			snprintf(msec_str, 32, "%ld.%03d",
					 secs * 1000 + msecs, usecs % 1000);
			if ((exceeded_duration || in_sample || xact_is_sampled) && !was_logged)
				return 2;
			else
				return 1;
		}
	}

	return 0;
}

/*
 * errdetail_execute
 *
 * Add an errdetail() line showing the query referenced by an EXECUTE, if any.
 * The argument is the raw parsetree list.
 */
static int
errdetail_execute(List *raw_parsetree_list)
{
	ListCell   *parsetree_item;

	foreach(parsetree_item, raw_parsetree_list)
	{
		RawStmt    *parsetree = lfirst_node(RawStmt, parsetree_item);

		if (IsA(parsetree->stmt, ExecuteStmt))
		{
			ExecuteStmt *stmt = (ExecuteStmt *) parsetree->stmt;
			PreparedStatement *pstmt;

			pstmt = FetchPreparedStatement(stmt->name, false);
			if (pstmt)
			{
				errdetail("prepare: %s", pstmt->plansource->query_string);
				return 0;
			}
		}
	}

	return 0;
}

/*
 * errdetail_params
 *
 * Add an errdetail() line showing bind-parameter data, if available.
 * Note that this is only used for statement logging, so it is controlled
 * by log_parameter_max_length not log_parameter_max_length_on_error.
 */
static int
errdetail_params(ParamListInfo params)
{
	if (params && params->numParams > 0 && log_parameter_max_length != 0)
	{
		char	   *str;

		str = BuildParamLogString(params, NULL, log_parameter_max_length);
		if (str && str[0] != '\0')
			errdetail("Parameters: %s", str);
	}

	return 0;
}

/*
 * errdetail_recovery_conflict
 *
 * Add an errdetail() line showing conflict source.
 */
static int
errdetail_recovery_conflict(RecoveryConflictReason reason)
{
	switch (reason)
	{
		case RECOVERY_CONFLICT_BUFFERPIN:
			errdetail("User was holding shared buffer pin for too long.");
			break;
		case RECOVERY_CONFLICT_LOCK:
			errdetail("User was holding a relation lock for too long.");
			break;
		case RECOVERY_CONFLICT_TABLESPACE:
			errdetail("User was or might have been using tablespace that must be dropped.");
			break;
		case RECOVERY_CONFLICT_SNAPSHOT:
			errdetail("User query might have needed to see row versions that must be removed.");
			break;
		case RECOVERY_CONFLICT_LOGICALSLOT:
			errdetail("User was using a logical replication slot that must be invalidated.");
			break;
		case RECOVERY_CONFLICT_STARTUP_DEADLOCK:
			errdetail("User transaction caused deadlock with recovery.");
			break;
		case RECOVERY_CONFLICT_BUFFERPIN_DEADLOCK:
			errdetail("User transaction caused buffer deadlock with recovery.");
			break;
		case RECOVERY_CONFLICT_DATABASE:
			errdetail("User was connected to a database that must be dropped.");
			break;
	}

	return 0;
}

/*
 * bind_param_error_callback
 *
 * Error context callback used while parsing parameters in a Bind message
 */
static void
bind_param_error_callback(void *arg)
{
	BindParamCbData *data = (BindParamCbData *) arg;
	StringInfoData buf;
	char	   *quotedval;

	if (data->paramno < 0)
		return;

	/* If we have a textual value, quote it, and trim if necessary */
	if (data->paramval)
	{
		initStringInfo(&buf);
		appendStringInfoStringQuoted(&buf, data->paramval,
									 log_parameter_max_length_on_error);
		quotedval = buf.data;
	}
	else
		quotedval = NULL;

	if (data->portalName && data->portalName[0] != '\0')
	{
		if (quotedval)
			errcontext("portal \"%s\" parameter $%d = %s",
					   data->portalName, data->paramno + 1, quotedval);
		else
			errcontext("portal \"%s\" parameter $%d",
					   data->portalName, data->paramno + 1);
	}
	else
	{
		if (quotedval)
			errcontext("unnamed portal parameter $%d = %s",
					   data->paramno + 1, quotedval);
		else
			errcontext("unnamed portal parameter $%d",
					   data->paramno + 1);
	}

	if (quotedval)
		pfree(quotedval);
}

/*
 * exec_describe_statement_message
 *
 * Process a "Describe" message for a prepared statement
 */
static void
exec_describe_statement_message(const char *stmt_name)
{
	CachedPlanSource *psrc;
	uint64		yb_msg_query_id = YbAshGetConstQueryId();

	/*
	 * Start up a transaction command. (Note that this will normally change
	 * current memory context.) Nothing happens if we are already in one.
	 */
	yb_start_xact_command_internal(true /* yb_skip_read_committed_internal_savepoint */ );

	/* Switch back to message context */
	MemoryContextSwitchTo(MessageContext);

	/* Find prepared statement */
	if (stmt_name[0] != '\0')
	{
		PreparedStatement *pstmt;

		pstmt = FetchPreparedStatement(stmt_name, true);
		psrc = pstmt->plansource;
	}
	else
	{
		/* special-case the unnamed statement */
		psrc = unnamed_stmt_psrc;
		if (!psrc)
			ereport(ERROR,
					(errcode(ERRCODE_UNDEFINED_PSTATEMENT),
					 errmsg("unnamed prepared statement does not exist")));
	}

	/* Prepared statements shouldn't have changeable result descs */
	Assert(psrc->fixed_result);

	/*
	 * If we are in aborted transaction state, we can't run
	 * SendRowDescriptionMessage(), because that needs catalog accesses.
	 * Hence, refuse to Describe statements that return data.  (We shouldn't
	 * just refuse all Describes, since that might break the ability of some
	 * clients to issue COMMIT or ROLLBACK commands, if they use code that
	 * blindly Describes whatever it does.)  We can Describe parameters
	 * without doing anything dangerous, so we don't restrict that.
	 */
	if (IsAbortedTransactionBlockState() &&
		psrc->resultDesc)
		ereport(ERROR,
				(errcode(ERRCODE_IN_FAILED_SQL_TRANSACTION),
				 errmsg("current transaction is aborted, "
						"commands ignored until end of transaction block")));

	/* YB: same treatment while the catalog is unreadable as of yb_read_time */
	if (psrc->raw_parse_tree)
		YbCheckReadTimeTooOld(psrc->raw_parse_tree->stmt);

	if (whereToSendOutput != DestRemote)
		return;					/* can't actually do anything... */

	{
		ListCell   *lc;

		foreach(lc, psrc->query_list)
		{
			Query	   *query = lfirst_node(Query, lc);

			if (query->queryId != UINT64CONST(0))
			{
				yb_msg_query_id = query->queryId;
				break;
			}
		}
	}

	/* YB: Drain any deferred query_id and push this Describe's cached id. */
	YbAshSetQueryPlanPairForMessage(yb_msg_query_id);

	/*
	 * First describe the parameters...
	 */
	pq_beginmessage_reuse(&row_description_buf, PqMsg_ParameterDescription);
	pq_sendint16(&row_description_buf, psrc->num_params);

	for (int i = 0; i < psrc->num_params; i++)
	{
		Oid			ptype = psrc->param_types[i];

		pq_sendint32(&row_description_buf, (int) ptype);
	}
	pq_endmessage_reuse(&row_description_buf);

	/*
	 * Next send RowDescription or NoData to describe the result...
	 */
	if (psrc->resultDesc)
	{
		List	   *tlist;

		/* Get the plan's primary targetlist */
		tlist = CachedPlanGetTargetList(psrc, NULL);

		SendRowDescriptionMessage(&row_description_buf,
								  psrc->resultDesc,
								  tlist,
								  NULL);
	}
	else
		pq_putemptymessage(PqMsg_NoData);

	YbAshResetQueryPlanPairForMessage(yb_msg_query_id);
}

/*
 * exec_describe_portal_message
 *
 * Process a "Describe" message for a portal
 */
static void
exec_describe_portal_message(const char *portal_name)
{
	Portal		portal;
	uint64		yb_msg_query_id = YbAshGetConstQueryId();

	/*
	 * Start up a transaction command. (Note that this will normally change
	 * current memory context.) Nothing happens if we are already in one.
	 */
	yb_start_xact_command_internal(true /* yb_skip_read_committed_internal_savepoint */ );

	/* Switch back to message context */
	MemoryContextSwitchTo(MessageContext);

	portal = GetPortalByName(portal_name);
	if (!PortalIsValid(portal))
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_CURSOR),
				 errmsg("portal \"%s\" does not exist", portal_name)));

	/*
	 * If we are in aborted transaction state, we can't run
	 * SendRowDescriptionMessage(), because that needs catalog accesses.
	 * Hence, refuse to Describe portals that return data.  (We shouldn't just
	 * refuse all Describes, since that might break the ability of some
	 * clients to issue COMMIT or ROLLBACK commands, if they use code that
	 * blindly Describes whatever it does.)
	 */
	if (IsAbortedTransactionBlockState() &&
		portal->tupDesc)
		ereport(ERROR,
				(errcode(ERRCODE_IN_FAILED_SQL_TRANSACTION),
				 errmsg("current transaction is aborted, "
						"commands ignored until end of transaction block")));

	if (whereToSendOutput != DestRemote)
		return;					/* can't actually do anything... */

	{
		ListCell   *lc;

		foreach(lc, portal->stmts)
		{
			PlannedStmt *stmt = lfirst_node(PlannedStmt, lc);

			if (stmt->queryId != UINT64CONST(0))
			{
				yb_msg_query_id = stmt->queryId;
				break;
			}
		}
	}

	/* YB: Drain any deferred query_id and push this Describe's cached id. */
	YbAshSetQueryPlanPairForMessage(yb_msg_query_id);

	if (portal->tupDesc)
		SendRowDescriptionMessage(&row_description_buf,
								  portal->tupDesc,
								  FetchPortalTargetList(portal),
								  portal->formats);
	else
		pq_putemptymessage(PqMsg_NoData);

	YbAshResetQueryPlanPairForMessage(yb_msg_query_id);
}


/*
 * Convenience routines for starting/committing a single command.
 */
static void
start_xact_command(void)
{
	yb_start_xact_command_internal(false /* yb_skip_read_committed_internal_savepoint */ );
}

static void
yb_start_xact_command_internal(bool yb_skip_read_committed_internal_savepoint)
{
	if (!xact_started)
	{
		YBStartTransactionCommandInternal(yb_skip_read_committed_internal_savepoint);

		xact_started = true;
	}
	else if (MyXactFlags & XACT_FLAGS_PIPELINING)
	{
		/*
		 * When the first Execute message is completed, following commands
		 * will be done in an implicit transaction block created via
		 * pipelining. The transaction state needs to be updated to an
		 * implicit block if we're not already in a transaction block (like
		 * one started by an explicit BEGIN).
		 */
		BeginImplicitTransactionBlock();
	}

	/*
	 * Start statement timeout if necessary.  Note that this'll intentionally
	 * not reset the clock on an already started timeout, to avoid the timing
	 * overhead when start_xact_command() is invoked repeatedly, without an
	 * interceding finish_xact_command() (e.g. parse/bind/execute).  If that's
	 * not desired, the timeout has to be disabled explicitly.
	 */
	enable_statement_timeout();

	/* Start timeout for checking if the client has gone away if necessary. */
	if (client_connection_check_interval > 0 &&
		IsUnderPostmaster &&
		MyProcPort &&
		!get_timeout_active(CLIENT_CONNECTION_CHECK_TIMEOUT))
		enable_timeout_after(CLIENT_CONNECTION_CHECK_TIMEOUT,
							 client_connection_check_interval);
}

static void
finish_xact_command(void)
{
	/* cancel active statement timeout after each command */
	disable_statement_timeout();

	if (xact_started)
	{
		CommitTransactionCommand();

#ifdef MEMORY_CONTEXT_CHECKING
		/* Check all memory contexts that weren't freed during commit */
		/* (those that were, were checked before being deleted) */
		MemoryContextCheck(TopMemoryContext);
#endif

#ifdef SHOW_MEMORY_STATS
		/* Print mem stats after each commit for leak tracking */
		MemoryContextStats(TopMemoryContext);
#endif

		xact_started = false;
	}
}

/*
 * YB: Use this function to cleanly abort a txn, similar to finish_xact_command.
 * Used in the Authentication Passthrough mode of Connection Manager to reset
 * control backend state.
 */
static void
yb_abort_xact_command(void)
{
	/* cancel active statement timeout after each command */
	disable_statement_timeout();

	if (xact_started)
	{
		AbortCurrentTransaction();

#ifdef MEMORY_CONTEXT_CHECKING
		/* Check all memory contexts that weren't freed during commit */
		/* (those that were, were checked before being deleted) */
		MemoryContextCheck(TopMemoryContext);
#endif

#ifdef SHOW_MEMORY_STATS
		/* Print mem stats after each commit for leak tracking */
		MemoryContextStats(TopMemoryContext);
#endif

		xact_started = false;
	}
}

/*
 * Convenience routines for checking whether a statement is one of the
 * ones that we allow in transaction-aborted state.
 */

/* Test a bare parsetree */
static bool
IsTransactionExitStmt(Node *parsetree)
{
	if (parsetree && IsA(parsetree, TransactionStmt))
	{
		TransactionStmt *stmt = (TransactionStmt *) parsetree;

		if (stmt->kind == TRANS_STMT_COMMIT ||
			stmt->kind == TRANS_STMT_PREPARE ||
			stmt->kind == TRANS_STMT_ROLLBACK ||
			stmt->kind == TRANS_STMT_ROLLBACK_TO)
			return true;
	}
	return false;
}

/* Test a list that contains PlannedStmt nodes */
static bool
IsTransactionExitStmtList(List *pstmts)
{
	if (list_length(pstmts) == 1)
	{
		PlannedStmt *pstmt = linitial_node(PlannedStmt, pstmts);

		if (pstmt->commandType == CMD_UTILITY &&
			IsTransactionExitStmt(pstmt->utilityStmt))
			return true;
	}
	return false;
}

/* Test a list that contains PlannedStmt nodes */
static bool
IsTransactionStmtList(List *pstmts)
{
	if (list_length(pstmts) == 1)
	{
		PlannedStmt *pstmt = linitial_node(PlannedStmt, pstmts);

		if (pstmt->commandType == CMD_UTILITY &&
			IsA(pstmt->utilityStmt, TransactionStmt))
			return true;
	}
	return false;
}

/* Release any existing unnamed prepared statement */
static void
drop_unnamed_stmt(void)
{
	/* paranoia to avoid a dangling pointer in case of error */
	if (unnamed_stmt_psrc)
	{
		CachedPlanSource *psrc = unnamed_stmt_psrc;

		unnamed_stmt_psrc = NULL;
		DropCachedPlan(psrc);
	}
}


/* --------------------------------
 *		signal handler routines used in PostgresMain()
 * --------------------------------
 */

/*
 * quickdie() occurs when signaled SIGQUIT by the postmaster.
 *
 * Either some backend has bought the farm, or we've been told to shut down
 * "immediately"; so we need to stop what we're doing and exit.
 */
void
quickdie(SIGNAL_ARGS)
{
	sigaddset(&BlockSig, SIGQUIT);	/* prevent nested calls */
	sigprocmask(SIG_SETMASK, &BlockSig, NULL);

	/*
	 * Prevent interrupts while exiting; though we just blocked signals that
	 * would queue new interrupts, one may have been pending.  We don't want a
	 * quickdie() downgraded to a mere query cancel.
	 */
	HOLD_INTERRUPTS();

	/*
	 * If we're aborting out of client auth, don't risk trying to send
	 * anything to the client; we will likely violate the protocol, not to
	 * mention that we may have interrupted the guts of OpenSSL or some
	 * authentication library.
	 */
	if (ClientAuthInProgress && whereToSendOutput == DestRemote)
		whereToSendOutput = DestNone;

#ifndef THREAD_SANITIZER		/* YB: ereport is not async-signal safe, as
								 * mentioned below */
	/*
	 * Notify the client before exiting, to give a clue on what happened.
	 *
	 * It's dubious to call ereport() from a signal handler.  It is certainly
	 * not async-signal safe.  But it seems better to try, than to disconnect
	 * abruptly and leave the client wondering what happened.  It's remotely
	 * possible that we crash or hang while trying to send the message, but
	 * receiving a SIGQUIT is a sign that something has already gone badly
	 * wrong, so there's not much to lose.  Assuming the postmaster is still
	 * running, it will SIGKILL us soon if we get stuck for some reason.
	 *
	 * One thing we can do to make this a tad safer is to clear the error
	 * context stack, so that context callbacks are not called.  That's a lot
	 * less code that could be reached here, and the context info is unlikely
	 * to be very relevant to a SIGQUIT report anyway.
	 */
	error_context_stack = NULL;

	/*
	 * When responding to a postmaster-issued signal, we send the message only
	 * to the client; sending to the server log just creates log spam, plus
	 * it's more code that we need to hope will work in a signal handler.
	 *
	 * Ideally these should be ereport(FATAL), but then we'd not get control
	 * back to force the correct type of process exit.
	 */
	switch (GetQuitSignalReason())
	{
		case PMQUIT_NOT_SENT:
			/* YB handle SIGTERM for pg_cron */
			if (postgres_signal_arg == SIGTERM)
			{
				/*
				 * pg_cron uses quickdie for not only SIGQUIT handler but also
				 * SIGTERM handler to avoid stuck process.  SIGTERM is received
				 * when tserver tries to kill PG during shutdown.
				 */
				ereport(WARNING_CLIENT_ONLY,
						(errcode(ERRCODE_ADMIN_SHUTDOWN),
						 errmsg("terminating connection due to shutdown command")));
			}
			else
			{
				/* Hmm, SIGQUIT arrived out of the blue */
				ereport(WARNING,
						(errcode(ERRCODE_ADMIN_SHUTDOWN),
						 errmsg("terminating connection because of unexpected SIGQUIT signal")));
			}					/* YB */
			break;
		case PMQUIT_FOR_CRASH:
			/* A crash-and-restart cycle is in progress */
			ereport(WARNING_CLIENT_ONLY,
					(errcode(ERRCODE_CRASH_SHUTDOWN),
					 errmsg("terminating connection because of crash of another server process"),
					 errdetail("The postmaster has commanded this server process to roll back"
							   " the current transaction and exit, because another"
							   " server process exited abnormally and possibly corrupted"
							   " shared memory."),
					 errhint("In a moment you should be able to reconnect to the"
							 " database and repeat your command.")));
			break;
		case PMQUIT_FOR_STOP:
			/* Immediate-mode stop */
			ereport(WARNING_CLIENT_ONLY,
					(errcode(ERRCODE_ADMIN_SHUTDOWN),
					 errmsg("terminating connection due to immediate shutdown command")));
			break;
	}
#endif							/* YB: THREAD_SANITIZER */

	/*
	 * We DO NOT want to run proc_exit() or atexit() callbacks -- we're here
	 * because shared memory may be corrupted, so we don't want to try to
	 * clean up our transaction.  Just nail the windows shut and get out of
	 * town.  The callbacks wouldn't be safe to run from a signal handler,
	 * anyway.
	 *
	 * Note we do _exit(2) not _exit(0).  This is to force the postmaster into
	 * a system reset cycle if someone sends a manual SIGQUIT to a random
	 * backend.  This is necessary precisely because we don't clean up our
	 * shared memory state.  (The "dead man switch" mechanism in pmsignal.c
	 * should ensure the postmaster sees this as a crash, too, but no harm in
	 * being doubly sure.)
	 */
	_exit(2);
}

/*
 * Shutdown signal from postmaster: abort transaction and exit
 * at soonest convenient time
 */
void
die(SIGNAL_ARGS)
{
	/* Don't joggle the elbow of proc_exit */
	if (!proc_exit_inprogress)
	{
		InterruptPending = true;
		ProcDiePending = true;

		/*
		 * Record who sent the signal.  Will be 0 on platforms without
		 * SA_SIGINFO, which is fine -- ProcessInterrupts() checks for that.
		 * Only set on the first SIGTERM so we report the original sender.
		 */
		if (ProcDieSenderPid == 0)
		{
			ProcDieSenderPid = pg_siginfo->pid;
			ProcDieSenderUid = pg_siginfo->uid;
		}
	}

	if (IsYugaByteEnabled())
		YBCInterruptPgGate();

	/* for the cumulative stats system */
	pgStatSessionEndCause = DISCONNECT_KILLED;

	/* If we're still here, waken anything waiting on the process latch */
	SetLatch(MyLatch);

	/*
	 * If we're in single user mode, we want to quit immediately - we can't
	 * rely on latches as they wouldn't work when stdin/stdout is a file.
	 * Rather ugly, but it's unlikely to be worthwhile to invest much more
	 * effort just for the benefit of single user mode.
	 */
	if (DoingCommandRead && whereToSendOutput != DestRemote)
		ProcessInterrupts();
}

/*
 * Query-cancel signal from postmaster: abort current transaction
 * at soonest convenient time
 */
void
StatementCancelHandler(SIGNAL_ARGS)
{
	/*
	 * Don't joggle the elbow of proc_exit
	 */
	if (!proc_exit_inprogress)
	{
		InterruptPending = true;
		QueryCancelPending = true;
	}

	/* If we're still here, waken anything waiting on the process latch */
	SetLatch(MyLatch);
}

/* signal handler for floating point exception */
void
FloatExceptionHandler(SIGNAL_ARGS)
{
	/* We're not returning, so no need to save errno */
	ereport(ERROR,
			(errcode(ERRCODE_FLOATING_POINT_EXCEPTION),
				errmsg("floating-point exception"),
				errdetail("An invalid floating-point operation was signaled. "
						"This probably means an out-of-range result or an "
						"invalid operation, such as division by zero."),
				errbacktrace()));
}

void
YbCriticalSignalHandler(SIGNAL_ARGS)
{
	/* reset to default handler */
	pqsignal(postgres_signal_arg, PG_SIG_DFL);

	ereport(LOG,
			(errcode(ERRCODE_INTERNAL_ERROR),
				errmsg("received critical signal %d", postgres_signal_arg),
				errdetail("The backend received signal %d.", postgres_signal_arg),
				errbacktrace()));

	/* route to default handler */
	raise(postgres_signal_arg);
}

/*
 * Tell the next CHECK_FOR_INTERRUPTS() to process recovery conflicts.  Runs
 * in a SIGUSR1 handler.
 */
void
HandleRecoveryConflictInterrupt(void)
{
	if (pg_atomic_read_u32(&MyProc->pendingRecoveryConflicts) != 0)
		InterruptPending = true;
	/* latch will be set by procsignal_sigusr1_handler */
}

/*
 * Check one individual conflict reason.
 */
static void
ProcessRecoveryConflictInterrupt(RecoveryConflictReason reason)
{
	switch (reason)
	{
		case RECOVERY_CONFLICT_STARTUP_DEADLOCK:

			/*
			 * The startup process is waiting on a lock held by us, and has
			 * requested us to check if it is a deadlock (i.e. the deadlock
			 * timeout expired).
			 *
			 * If we aren't waiting for a lock we can never deadlock.
			 */
			if (GetAwaitedLock() == NULL)
				return;

			/* Set the flag so that ProcSleep() will check for deadlocks. */
			CheckDeadLockAlert();
			return;

		case RECOVERY_CONFLICT_BUFFERPIN_DEADLOCK:

			/*
			 * The startup process is waiting on a buffer pin, and has
			 * requested us to check if there is a deadlock involving the pin.
			 *
			 * If we're not waiting on a lock, there can be no deadlock.
			 */
			if (GetAwaitedLock() == NULL)
				return;

			/*
			 * If we're not holding the buffer pin, also no deadlock. (The
			 * startup process doesn't know who's holding the pin, and sends
			 * this signal to *all* backends, so this is the common case.)
			 */
			if (!HoldingBufferPinThatDelaysRecovery())
				return;

			/*
			 * Otherwise, we probably have a deadlock.  Unfortunately the
			 * normal deadlock detector doesn't know about buffer pins, so we
			 * cannot perform comprehensively deadlock check.  Instead, we
			 * just assume that it is a deadlock if the above two conditions
			 * are met.  In principle this can lead to false positives, but
			 * it's rare in practice because sessions in a hot standby server
			 * rarely hold locks that can block other backends.
			 */
			report_recovery_conflict(reason);
			return;

		case RECOVERY_CONFLICT_BUFFERPIN:

			/*
			 * Someone is holding a buffer pin that the startup process is
			 * waiting for, and it got tired of waiting.  If that's us, error
			 * out to release the pin.
			 */
			if (!HoldingBufferPinThatDelaysRecovery())
				return;

			report_recovery_conflict(reason);
			return;

		case RECOVERY_CONFLICT_LOCK:
		case RECOVERY_CONFLICT_TABLESPACE:
		case RECOVERY_CONFLICT_SNAPSHOT:

			/*
			 * If we aren't in a transaction any longer then ignore.
			 */
			if (!IsTransactionOrTransactionBlock())
				return;

			report_recovery_conflict(reason);
			return;

		case RECOVERY_CONFLICT_LOGICALSLOT:
			report_recovery_conflict(reason);
			return;

		case RECOVERY_CONFLICT_DATABASE:

			/* The database is being dropped; terminate the session */
			report_recovery_conflict(reason);
			return;
	}
	elog(FATAL, "unrecognized conflict mode: %d", (int) reason);
}

/*
 * This transaction or session is conflicting with recovery and needs to be
 * killed.  Roll back the transaction, if that's sufficient, or terminate the
 * connection, or do nothing if we're already in an aborted state.
 */
static void
report_recovery_conflict(RecoveryConflictReason reason)
{
	bool		fatal;

	if (reason == RECOVERY_CONFLICT_DATABASE)
	{
		/* note: no hint about reconnecting, and different errcode */
		pgstat_report_recovery_conflict(reason);
		ereport(FATAL,
				(errcode(ERRCODE_DATABASE_DROPPED),
				 errmsg("terminating connection due to conflict with recovery"),
				 errdetail_recovery_conflict(reason)));
	}
	if (reason == RECOVERY_CONFLICT_LOGICALSLOT)
	{
		/*
		 * RECOVERY_CONFLICT_LOGICALSLOT is a special case that always throws
		 * an ERROR (ie never promotes to FATAL), though it still has to
		 * respect QueryCancelHoldoffCount, so it shares this code path.
		 * Logical decoding slots are only acquired while performing logical
		 * decoding.  During logical decoding no user controlled code is run.
		 * During [sub]transaction abort, the slot is released.  Therefore
		 * user controlled code cannot intercept an error before the
		 * replication slot is released.
		 */
		fatal = false;
	}
	else
	{
		fatal = IsSubTransaction();
	}

	/*
	 * If we're not in a subtransaction then we are OK to throw an ERROR to
	 * resolve the conflict.
	 *
	 * XXX other times that we can throw just an ERROR *may* be
	 * RECOVERY_CONFLICT_LOCK if no locks are held in parent transactions
	 *
	 * RECOVERY_CONFLICT_SNAPSHOT if no snapshots are held by parent
	 * transactions and the transaction is not transaction-snapshot mode
	 *
	 * RECOVERY_CONFLICT_TABLESPACE if no temp files or cursors open in parent
	 * transactions
	 */
	if (!fatal)
	{
		/*
		 * If we already aborted then we no longer need to cancel.  We do this
		 * here since we do not wish to ignore aborted subtransactions, which
		 * must cause FATAL, currently.
		 */
		if (IsAbortedTransactionBlockState())
			return;

		/*
		 * If a recovery conflict happens while we are waiting for input from
		 * the client, the client is presumably just sitting idle in a
		 * transaction, preventing recovery from making progress.  We'll drop
		 * through to the FATAL case below to dislodge it, in that case.
		 */
		if (!DoingCommandRead)
		{
			/* Avoid losing sync in the FE/BE protocol. */
			if (QueryCancelHoldoffCount != 0)
			{
				/*
				 * Re-arm and defer this interrupt until later.  See similar
				 * code in ProcessInterrupts().
				 */
				(void) pg_atomic_fetch_or_u32(&MyProc->pendingRecoveryConflicts, (1 << reason));
				InterruptPending = true;
				return;
			}

			/*
			 * We are cleared to throw an ERROR.  Either it's the logical slot
			 * case, or we have a top-level transaction that we can abort and
			 * a conflict that isn't inherently non-retryable.
			 */
			LockErrorCleanup();
			pgstat_report_recovery_conflict(reason);
			ereport(ERROR,
					(errcode(ERRCODE_T_R_SERIALIZATION_FAILURE),
					 errmsg("canceling statement due to conflict with recovery"),
					 errdetail_recovery_conflict(reason)));
		}
	}

	/*
	 * We couldn't resolve the conflict with ERROR, so terminate the whole
	 * session.
	 */
	pgstat_report_recovery_conflict(reason);
	ereport(FATAL,
			(errcode(ERRCODE_T_R_SERIALIZATION_FAILURE),
			 errmsg("terminating connection due to conflict with recovery"),
			 errdetail_recovery_conflict(reason),
			 errhint("In a moment you should be able to reconnect to the"
					 " database and repeat your command.")));
}

/*
 * Check each possible recovery conflict reason.
 */
static void
ProcessRecoveryConflictInterrupts(void)
{
	uint32		pending;

	/*
	 * We don't need to worry about joggling the elbow of proc_exit, because
	 * proc_exit_prepare() holds interrupts, so ProcessInterrupts() won't call
	 * us.
	 */
	Assert(!proc_exit_inprogress);
	Assert(InterruptHoldoffCount == 0);

	/* Are any recovery conflict pending? */
	pending = pg_atomic_read_membarrier_u32(&MyProc->pendingRecoveryConflicts);
	if (pending == 0)
		return;

	/*
	 * Check the conflicts one by one, clearing each flag only before
	 * processing the particular conflict.  This ensures that if multiple
	 * conflicts are pending, we come back here to process the remaining
	 * conflicts, if an error is thrown during processing one of them.
	 */
	for (RecoveryConflictReason reason = 0;
		 reason < NUM_RECOVERY_CONFLICT_REASONS;
		 reason++)
	{
		if ((pending & (1 << reason)) != 0)
		{
			/* clear the flag */
			(void) pg_atomic_fetch_and_u32(&MyProc->pendingRecoveryConflicts, ~(1 << reason));

			ProcessRecoveryConflictInterrupt(reason);
		}
	}
}

/*
 * ProcessInterrupts: out-of-line portion of CHECK_FOR_INTERRUPTS() macro
 *
 * If an interrupt condition is pending, and it's safe to service it,
 * then clear the flag and accept the interrupt.  Called only when
 * InterruptPending is true.
 *
 * Note: if INTERRUPTS_CAN_BE_PROCESSED() is true, then ProcessInterrupts
 * is guaranteed to clear the InterruptPending flag before returning.
 * (This is not the same as guaranteeing that it's still clear when we
 * return; another interrupt could have arrived.  But we promise that
 * any pre-existing one will have been serviced.)
 */
void
ProcessInterrupts(void)
{
	/* OK to accept any interrupts now? */
	if (InterruptHoldoffCount != 0 || CritSectionCount != 0)
		return;
	InterruptPending = false;

	if (ProcDiePending)
	{
		int			sender_pid = ProcDieSenderPid;
		int			sender_uid = ProcDieSenderUid;

		ProcDiePending = false;
		ProcDieSenderPid = 0;
		ProcDieSenderUid = 0;
		QueryCancelPending = false; /* ProcDie trumps QueryCancel */
		LockErrorCleanup();
		/* As in quickdie, don't risk sending to client during auth */
		if (ClientAuthInProgress && whereToSendOutput == DestRemote)
			whereToSendOutput = DestNone;
		if (ClientAuthInProgress)
			ereport(FATAL,
					(errcode(ERRCODE_QUERY_CANCELED),
					 errmsg("canceling authentication due to timeout")));
		else if (AmAutoVacuumWorkerProcess())
			ereport(FATAL,
					(errcode(ERRCODE_ADMIN_SHUTDOWN),
					 errmsg("terminating autovacuum process due to administrator command"),
					 ERRDETAIL_SIGNAL_SENDER(sender_pid, sender_uid)));
		else if (IsLogicalWorker())
			ereport(FATAL,
					(errcode(ERRCODE_ADMIN_SHUTDOWN),
					 errmsg("terminating logical replication worker due to administrator command"),
					 ERRDETAIL_SIGNAL_SENDER(sender_pid, sender_uid)));
		else if (IsLogicalLauncher())
		{
			ereport(DEBUG1,
					(errmsg_internal("logical replication launcher shutting down"),
					 ERRDETAIL_SIGNAL_SENDER(sender_pid, sender_uid)));

			/*
			 * The logical replication launcher can be stopped at any time.
			 * Use exit status 1 so the background worker is restarted.
			 */
			proc_exit(1);
		}
		else if (AmWalReceiverProcess())
			ereport(FATAL,
					(errcode(ERRCODE_ADMIN_SHUTDOWN),
					 errmsg("terminating walreceiver process due to administrator command"),
					 ERRDETAIL_SIGNAL_SENDER(sender_pid, sender_uid)));
		else if (AmBackgroundWorkerProcess())
			ereport(FATAL,
					(errcode(ERRCODE_ADMIN_SHUTDOWN),
					 errmsg("terminating background worker \"%s\" due to administrator command",
							MyBgworkerEntry->bgw_type),
					 ERRDETAIL_SIGNAL_SENDER(sender_pid, sender_uid)));
		else if (AmIoWorkerProcess())
		{
			ereport(DEBUG1,
					(errmsg_internal("io worker shutting down due to administrator command"),
					 ERRDETAIL_SIGNAL_SENDER(sender_pid, sender_uid)));

			proc_exit(0);
		}
		else
			ereport(FATAL,
					(errcode(ERRCODE_ADMIN_SHUTDOWN),
					 errmsg("terminating connection due to administrator command"),
					 ERRDETAIL_SIGNAL_SENDER(sender_pid, sender_uid)));
	}

	if (CheckClientConnectionPending)
	{
		CheckClientConnectionPending = false;

		/*
		 * Check for lost connection and re-arm, if still configured, but not
		 * if we've arrived back at DoingCommandRead state.  We don't want to
		 * wake up idle sessions, and they already know how to detect lost
		 * connections.
		 */
		if (!DoingCommandRead && client_connection_check_interval > 0)
		{
			if (!pq_check_connection())
				ClientConnectionLost = true;
			else
				enable_timeout_after(CLIENT_CONNECTION_CHECK_TIMEOUT,
									 client_connection_check_interval);
		}
	}

	if (ClientConnectionLost)
	{
		QueryCancelPending = false; /* lost connection trumps QueryCancel */
		LockErrorCleanup();
		/* don't send to client, we already know the connection to be dead. */
		whereToSendOutput = DestNone;
		ereport(FATAL,
				(errcode(ERRCODE_CONNECTION_FAILURE),
				 errmsg("connection to client lost")));
	}

	/*
	 * Don't allow query cancel interrupts while reading input from the
	 * client, because we might lose sync in the FE/BE protocol.  (Die
	 * interrupts are OK, because we won't read any further messages from the
	 * client in that case.)
	 *
	 * See similar logic in ProcessRecoveryConflictInterrupts().
	 */
	if (QueryCancelPending && QueryCancelHoldoffCount != 0)
	{
		/*
		 * Re-arm InterruptPending so that we process the cancel request as
		 * soon as we're done reading the message.  (XXX this is seriously
		 * ugly: it complicates INTERRUPTS_CAN_BE_PROCESSED(), and it means we
		 * can't use that macro directly as the initial test in this function,
		 * meaning that this code also creates opportunities for other bugs to
		 * appear.)
		 */
		InterruptPending = true;
	}
	else if (QueryCancelPending)
	{
		bool		lock_timeout_occurred;
		bool		stmt_timeout_occurred;

		QueryCancelPending = false;

		/*
		 * If LOCK_TIMEOUT and STATEMENT_TIMEOUT indicators are both set, we
		 * need to clear both, so always fetch both.
		 */
		lock_timeout_occurred = get_timeout_indicator(LOCK_TIMEOUT, true);
		stmt_timeout_occurred = get_timeout_indicator(STATEMENT_TIMEOUT, true);

		/*
		 * If both were set, we want to report whichever timeout completed
		 * earlier; this ensures consistent behavior if the machine is slow
		 * enough that the second timeout triggers before we get here.  A tie
		 * is arbitrarily broken in favor of reporting a lock timeout.
		 */
		if (lock_timeout_occurred && stmt_timeout_occurred &&
			get_timeout_finish_time(STATEMENT_TIMEOUT) < get_timeout_finish_time(LOCK_TIMEOUT))
			lock_timeout_occurred = false;	/* report stmt timeout */

		if (lock_timeout_occurred)
		{
			LockErrorCleanup();
			ereport(ERROR,
					(errcode(ERRCODE_LOCK_NOT_AVAILABLE),
					 errmsg("canceling statement due to lock timeout")));
		}
		if (stmt_timeout_occurred)
		{
			LockErrorCleanup();
			ereport(ERROR,
					(errcode(ERRCODE_QUERY_CANCELED),
					 errmsg("canceling statement due to statement timeout")));
		}
		if (AmAutoVacuumWorkerProcess())
		{
			LockErrorCleanup();
			ereport(ERROR,
					(errcode(ERRCODE_QUERY_CANCELED),
					 errmsg("canceling autovacuum task")));
		}

		/*
		 * If we are reading a command from the client, just ignore the cancel
		 * request --- sending an extra error message won't accomplish
		 * anything.  Otherwise, go ahead and throw the error.
		 */
		if (!DoingCommandRead)
		{
			LockErrorCleanup();
			ereport(ERROR,
					(errcode(ERRCODE_QUERY_CANCELED),
					 errmsg("canceling statement due to user request")));
		}
	}

	if (pg_atomic_read_u32(&MyProc->pendingRecoveryConflicts) != 0)
		ProcessRecoveryConflictInterrupts();

	if (IdleInTransactionSessionTimeoutPending)
	{
		/*
		 * If the GUC has been reset to zero, ignore the signal.  This is
		 * important because the GUC update itself won't disable any pending
		 * interrupt.  We need to unset the flag before the injection point,
		 * otherwise we could loop in interrupts checking.
		 */
		IdleInTransactionSessionTimeoutPending = false;
		if (IdleInTransactionSessionTimeout > 0)
		{
			INJECTION_POINT("idle-in-transaction-session-timeout", NULL);
			ereport(FATAL,
					(errcode(ERRCODE_IDLE_IN_TRANSACTION_SESSION_TIMEOUT),
					 errmsg("terminating connection due to idle-in-transaction timeout")));
		}
	}

	if (TransactionTimeoutPending)
	{
		/* As above, ignore the signal if the GUC has been reset to zero. */
		TransactionTimeoutPending = false;
		if (TransactionTimeout > 0)
		{
			INJECTION_POINT("transaction-timeout", NULL);
			ereport(FATAL,
					(errcode(ERRCODE_TRANSACTION_TIMEOUT),
					 errmsg("terminating connection due to transaction timeout")));
		}
	}

	if (IdleSessionTimeoutPending)
	{
		/* As above, ignore the signal if the GUC has been reset to zero. */
		IdleSessionTimeoutPending = false;
		if (IdleSessionTimeout > 0)
		{
			INJECTION_POINT("idle-session-timeout", NULL);
			ereport(FATAL,
					(errcode(ERRCODE_IDLE_SESSION_TIMEOUT),
					 errmsg("terminating connection due to idle-session timeout")));
		}
	}

	/*
	 * If there are pending stats updates and we currently are truly idle
	 * (matching the conditions in PostgresMain(), report stats now.
	 */
	if (IdleStatsUpdateTimeoutPending &&
		DoingCommandRead && !IsTransactionOrTransactionBlock())
	{
		IdleStatsUpdateTimeoutPending = false;
		pgstat_report_stat(true);
	}

	if (ProcSignalBarrierPending)
		ProcessProcSignalBarrier();

	if (ParallelMessagePending)
		ProcessParallelMessages();

	if (LogMemoryContextPending)
		ProcessLogMemoryContextInterrupt();

	if (YbLogCatcacheStatsPending)
		YbProcessLogCatcacheStatsInterrupt();

	if (LogHeapSnapshotPending)
		ProcessLogHeapSnapshotInterrupt();

	if (ParallelApplyMessagePending)
		ProcessParallelApplyMessages();

	if (SlotSyncShutdownPending)
		ProcessSlotSyncMessage();

	if (RepackMessagePending)
		ProcessRepackMessages();
}

/*
 * GUC check_hook for client_connection_check_interval
 */
bool
check_client_connection_check_interval(int *newval, void **extra, GucSource source)
{
	if (!WaitEventSetCanReportClosed() && *newval != 0)
	{
		GUC_check_errdetail("\"client_connection_check_interval\" must be set to 0 on this platform.");
		return false;
	}
	return true;
}

/*
 * GUC check_hook for log_parser_stats, log_planner_stats, log_executor_stats
 *
 * This function and check_log_stats interact to prevent their variables from
 * being set in a disallowed combination.  This is a hack that doesn't really
 * work right; for example it might fail while applying pg_db_role_setting
 * values even though the final state would have been acceptable.  However,
 * since these variables are legacy settings with little production usage,
 * we tolerate that.
 */
bool
check_stage_log_stats(bool *newval, void **extra, GucSource source)
{
	if (*newval && log_statement_stats)
	{
		GUC_check_errdetail("Cannot enable parameter when \"log_statement_stats\" is true.");
		return false;
	}
	return true;
}

/*
 * GUC check_hook for log_statement_stats
 */
bool
check_log_stats(bool *newval, void **extra, GucSource source)
{
	if (*newval &&
		(log_parser_stats || log_planner_stats || log_executor_stats))
	{
		GUC_check_errdetail("Cannot enable \"log_statement_stats\" when "
							"\"log_parser_stats\", \"log_planner_stats\", "
							"or \"log_executor_stats\" is true.");
		return false;
	}
	return true;
}

/* GUC assign hook for transaction_timeout */
void
assign_transaction_timeout(int newval, void *extra)
{
	if (IsTransactionState())
	{
		/*
		 * If transaction_timeout GUC has changed within the transaction block
		 * enable or disable the timer correspondingly.
		 */
		if (newval > 0 && !get_timeout_active(TRANSACTION_TIMEOUT))
			enable_timeout_after(TRANSACTION_TIMEOUT, newval);
		else if (newval <= 0 && get_timeout_active(TRANSACTION_TIMEOUT))
			disable_timeout(TRANSACTION_TIMEOUT, false);
	}
}

/*
 * GUC check_hook for restrict_nonsystem_relation_kind
 */
bool
check_restrict_nonsystem_relation_kind(char **newval, void **extra, GucSource source)
{
	char	   *rawstring;
	List	   *elemlist;
	ListCell   *l;
	int			flags = 0;

	/* Need a modifiable copy of string */
	rawstring = pstrdup(*newval);

	if (!SplitIdentifierString(rawstring, ',', &elemlist))
	{
		/* syntax error in list */
		GUC_check_errdetail("List syntax is invalid.");
		pfree(rawstring);
		list_free(elemlist);
		return false;
	}

	foreach(l, elemlist)
	{
		char	   *tok = (char *) lfirst(l);

		if (pg_strcasecmp(tok, "view") == 0)
			flags |= RESTRICT_RELKIND_VIEW;
		else if (pg_strcasecmp(tok, "foreign-table") == 0)
			flags |= RESTRICT_RELKIND_FOREIGN_TABLE;
		else
		{
			GUC_check_errdetail("Unrecognized key word: \"%s\".", tok);
			pfree(rawstring);
			list_free(elemlist);
			return false;
		}
	}

	pfree(rawstring);
	list_free(elemlist);

	/* Save the flags in *extra, for use by the assign function */
	*extra = guc_malloc(LOG, sizeof(int));
	if (!*extra)
		return false;
	*((int *) *extra) = flags;

	return true;
}

/*
 * GUC assign_hook for restrict_nonsystem_relation_kind
 */
void
assign_restrict_nonsystem_relation_kind(const char *newval, void *extra)
{
	int		   *flags = (int *) extra;

	restrict_nonsystem_relation_kind = *flags;
}

/*
 * set_debug_options --- apply "-d N" command line option
 *
 * -d is not quite the same as setting log_min_messages because it enables
 * other output options.
 */
void
set_debug_options(int debug_flag, GucContext context, GucSource source)
{
	if (debug_flag > 0)
	{
		char		debugstr[64];

		sprintf(debugstr, "debug%d", debug_flag);
		SetConfigOption("log_min_messages", debugstr, context, source);
	}
	else
		SetConfigOption("log_min_messages", "notice", context, source);

	if (debug_flag >= 1 && context == PGC_POSTMASTER)
	{
		SetConfigOption("log_connections", "all", context, source);
		SetConfigOption("log_disconnections", "true", context, source);
	}
	if (debug_flag >= 2)
		SetConfigOption("log_statement", "all", context, source);
	if (debug_flag >= 3)
	{
		SetConfigOption("debug_print_raw_parse", "true", context, source);
		SetConfigOption("debug_print_parse", "true", context, source);
	}
	if (debug_flag >= 4)
		SetConfigOption("debug_print_plan", "true", context, source);
	if (debug_flag >= 5)
		SetConfigOption("debug_print_rewritten", "true", context, source);
}


bool
set_plan_disabling_options(const char *arg, GucContext context, GucSource source)
{
	const char *tmp = NULL;

	switch (arg[0])
	{
		case 's':				/* seqscan */
			tmp = "enable_seqscan";
			break;
		case 'i':				/* indexscan */
			tmp = "enable_indexscan";
			break;
		case 'o':				/* indexonlyscan */
			tmp = "enable_indexonlyscan";
			break;
		case 'b':				/* bitmapscan */
			tmp = "enable_bitmapscan";
			break;
		case 't':				/* tidscan */
			tmp = "enable_tidscan";
			break;
		case 'n':				/* nestloop */
			tmp = "enable_nestloop";
			break;
		case 'm':				/* mergejoin */
			tmp = "enable_mergejoin";
			break;
		case 'h':				/* hashjoin */
			tmp = "enable_hashjoin";
			break;
	}
	if (tmp)
	{
		SetConfigOption(tmp, "false", context, source);
		return true;
	}
	else
		return false;
}


const char *
get_stats_option_name(const char *arg)
{
	switch (arg[0])
	{
		case 'p':
			if (arg[1] == 'a')	/* "parser" */
				return "log_parser_stats";
			else if (arg[1] == 'l') /* "planner" */
				return "log_planner_stats";
			break;

		case 'e':				/* "executor" */
			return "log_executor_stats";
			break;
	}

	return NULL;
}


/* ----------------------------------------------------------------
 * process_postgres_switches
 *	   Parse command line arguments for backends
 *
 * This is called twice, once for the "secure" options coming from the
 * postmaster or command line, and once for the "insecure" options coming
 * from the client's startup packet.  The latter have the same syntax but
 * may be restricted in what they can do.
 *
 * argv[0] is ignored in either case (it's assumed to be the program name).
 *
 * ctx is PGC_POSTMASTER for secure options, PGC_BACKEND for insecure options
 * coming from the client, or PGC_SU_BACKEND for insecure options coming from
 * a superuser client.
 *
 * If a database name is present in the command line arguments, it's
 * returned into *dbname (this is allowed only if *dbname is initially NULL).
 * ----------------------------------------------------------------
 */
void
process_postgres_switches(int argc, char *argv[], GucContext ctx,
						  const char **dbname)
{
	bool		secure = (ctx == PGC_POSTMASTER);
	int			errs = 0;
	GucSource	gucsource;
	int			flag;
	pg_getopt_ctx optctx;

	if (secure)
	{
		gucsource = PGC_S_ARGV; /* switches came from command line */

		/* Ignore the initial --single argument, if present */
		if (argc > 1 && strcmp(argv[1], "--single") == 0)
		{
			argv++;
			argc--;
		}
	}
	else
	{
		gucsource = PGC_S_CLIENT;	/* switches came from client */
	}

	/*
	 * Parse command-line options.  CAUTION: keep this in sync with
	 * postmaster/postmaster.c (the option sets should not conflict) and with
	 * the common help() function in main/main.c.
	 */
	pg_getopt_start(&optctx, argc, argv, "B:bC:c:D:d:EeFf:h:ijk:lN:nOPp:r:S:sTt:v:W:-:");

	/*
	 * Turn this off because it's either printed to stderr and not the log
	 * where we'd want it, or argv[0] is now "--single", which would make for
	 * a weird error message.  We print our own error message below.
	 */
	optctx.opterr = 0;

	while ((flag = pg_getopt_next(&optctx)) != -1)
	{
		switch (flag)
		{
			case 'B':
				SetConfigOption("shared_buffers", optctx.optarg, ctx, gucsource);
				break;

			case 'b':
				/* Undocumented flag used for binary upgrades */
				if (secure)
				{				/* YB */
					IsBinaryUpgrade = true;
					YBCSetBinaryUpgrade(true);
				}				/* YB */
				break;

			case 'C':
				/* ignored for consistency with the postmaster */
				break;

			case '-':

				/*
				 * Error if the user misplaced a special must-be-first option
				 * for dispatching to a subprogram.  parse_dispatch_option()
				 * returns DISPATCH_POSTMASTER if it doesn't find a match, so
				 * error for anything else.
				 */
				if (parse_dispatch_option(optctx.optarg) != DISPATCH_POSTMASTER)
					ereport(ERROR,
							(errcode(ERRCODE_SYNTAX_ERROR),
							 errmsg("--%s must be first argument", optctx.optarg)));

				pg_fallthrough;
			case 'c':
				{
					char	   *name,
							   *value;

					ParseLongOption(optctx.optarg, &name, &value);
					if (!value)
					{
						if (flag == '-')
							ereport(ERROR,
									(errcode(ERRCODE_SYNTAX_ERROR),
									 errmsg("--%s requires a value",
											optctx.optarg)));
						else
							ereport(ERROR,
									(errcode(ERRCODE_SYNTAX_ERROR),
									 errmsg("-c %s requires a value",
											optctx.optarg)));
					}

					/*
					 * YB: In connection manager auth, "options" always comes
					 * from the logical client, so it must not set a parameter
					 * reserved for the connection manager.  In auth
					 * passthrough this runs on the shared control backend, so
					 * fail only the logical connection, as a failed auth
					 * does, and skip the parameter.
					 * YbAuthPassthroughSetupGUCAndReport() then skips the
					 * rest of the setup.
					 */
					if (YbIsPerformingConnMgrAuth() &&
						YbIsConnMgrReservedStartupParameter(name))
					{
						bool		yb_auth_passthrough =
							YbIsAuthPassthroughInProgress(MyProcPort);

						/* In auth passthrough, report only the first one. */
						if (!yb_auth_passthrough ||
							!MyProcPort->yb_has_auth_passthrough_finished)
						{
							if (yb_auth_passthrough)
							{
								YbSendFatalForLogicalConnectionPacket();
								MyProcPort->yb_has_auth_passthrough_finished = true;
							}
							ereport(YbAuthFailedErrorLevel(yb_auth_passthrough),
									(errcode(ERRCODE_PROTOCOL_VIOLATION),
									 errmsg("startup parameter \"%s\" is "
											"reserved for the connection "
											"manager", name)));
						}
						pfree(name);
						pfree(value);
						break;
					}

					SetConfigOption(name, value, ctx, gucsource);
					pfree(name);
					pfree(value);
					break;
				}

			case 'D':
				if (secure)
					userDoption = strdup(optctx.optarg);
				break;

			case 'd':
				set_debug_options(atoi(optctx.optarg), ctx, gucsource);
				break;

			case 'E':
				if (secure)
					EchoQuery = true;
				break;

			case 'e':
				SetConfigOption("datestyle", "euro", ctx, gucsource);
				break;

			case 'F':
				SetConfigOption("fsync", "false", ctx, gucsource);
				break;

			case 'f':
				if (!set_plan_disabling_options(optctx.optarg, ctx, gucsource))
					errs++;
				break;

			case 'h':
				SetConfigOption("listen_addresses", optctx.optarg, ctx, gucsource);
				break;

			case 'i':
				SetConfigOption("listen_addresses", "*", ctx, gucsource);
				break;

			case 'j':
				if (secure)
					UseSemiNewlineNewline = true;
				break;

			case 'k':
				SetConfigOption("unix_socket_directories", optctx.optarg, ctx, gucsource);
				break;

			case 'l':
				SetConfigOption("ssl", "true", ctx, gucsource);
				break;

			case 'N':
				SetConfigOption("max_connections", optctx.optarg, ctx, gucsource);
				break;

			case 'n':
				/* ignored for consistency with postmaster */
				break;

			case 'O':
				SetConfigOption("allow_system_table_mods", "true", ctx, gucsource);
				break;

			case 'P':
				SetConfigOption("ignore_system_indexes", "true", ctx, gucsource);
				break;

			case 'p':
				SetConfigOption("port", optctx.optarg, ctx, gucsource);
				break;

			case 'r':
				/* send output (stdout and stderr) to the given file */
				if (secure)
					strlcpy(OutputFileName, optctx.optarg, MAXPGPATH);
				break;

			case 'S':
				SetConfigOption("work_mem", optctx.optarg, ctx, gucsource);
				break;

			case 's':
				SetConfigOption("log_statement_stats", "true", ctx, gucsource);
				break;

			case 'T':
				/* ignored for consistency with the postmaster */
				break;

			case 't':
				{
					const char *tmp = get_stats_option_name(optctx.optarg);

					if (tmp)
						SetConfigOption(tmp, "true", ctx, gucsource);
					else
						errs++;
					break;
				}

			case 'v':

				/*
				 * -v is no longer used in normal operation, since
				 * FrontendProtocol is already set before we get here. We keep
				 * the switch only for possible use in standalone operation,
				 * in case we ever support using normal FE/BE protocol with a
				 * standalone backend.
				 */
				if (secure)
					FrontendProtocol = (ProtocolVersion) atoi(optctx.optarg);
				break;

			case 'W':
				SetConfigOption("post_auth_delay", optctx.optarg, ctx, gucsource);
				break;

			default:
				errs++;
				break;
		}

		if (errs)
			break;
	}

	/*
	 * Optional database name should be there only if *dbname is NULL.
	 */
	if (!errs && dbname && *dbname == NULL && argc - optctx.optind >= 1)
		*dbname = strdup(argv[optctx.optind++]);

	if (errs || argc != optctx.optind)
	{
		if (errs)
			optctx.optind--;	/* complain about the previous argument */

		/*
		 * YB: In auth passthrough, raise an ERROR so that only the logical
		 * connection fails, see YbAuthPassthroughSetupLogicalClient().
		 */
		if (YbIsAuthPassthroughInProgress(MyProcPort))
			ereport(ERROR,
					errcode(ERRCODE_SYNTAX_ERROR),
					errmsg("invalid command-line argument for server process: %s", argv[optctx.optind]),
					errhint("Try \"%s --help\" for more information.", progname));

		/* spell the error message a bit differently depending on context */
		if (IsUnderPostmaster)
			ereport(FATAL,
					errcode(ERRCODE_SYNTAX_ERROR),
					errmsg("invalid command-line argument for server process: %s", argv[optctx.optind]),
					errhint("Try \"%s --help\" for more information.", progname));
		else
			ereport(FATAL,
					errcode(ERRCODE_SYNTAX_ERROR),
					errmsg("%s: invalid command-line argument: %s",
						   progname, argv[optctx.optind]),
					errhint("Try \"%s --help\" for more information.", progname));
	}
}

/*
 * Reload the postgres caches and update the cache version.
 * Note: if catalog changes sneaked in since getting the
 * version it is unfortunate but ok. The master version will have
 * changed too (making our version number obsolete) so we will just end
 * up needing to do another cache refresh later.
 * See the comment for yb_catalog_cache_version in 'pg_yb_utils.h' for
 * more details.
 *
 * Must be called with prefetching stopped: otherwise the catalog reads issued
 * here are answered from prefetched rows that can predate the version
 * recorded.  See YBStopAuthPrefetcher().
 */
static void
YBRefreshCache()
{
	YbNumCatalogCacheRefreshes++;
	Assert(OidIsValid(MyDatabaseId));
	Assert(!YBCIsSysTablePrefetchingStarted());

	/*
	 * Check that we are not already inside a transaction or we might end up
	 * leaking cache references for any open relations (i.e. relations in-use by
	 * the current transaction).
	 *
	 * Caller(s) should have already ensured that this is the case.
	 */
	if (xact_started)
	{
		ereport(ERROR,
				(errcode(ERRCODE_INTERNAL_ERROR),
				 errmsg("cannot refresh cache within a transaction")));
	}

	if (yb_debug_log_catcache_events)
	{
		ereport(LOG, (errmsg("refreshing catalog cache.")));
	}

	/*
	 * Get the latest syscatalog version from the master.
	 * Reset the cached version type if needed to force reading catalog version
	 * from the catalog table first.
	 */
	if (yb_catalog_version_type != CATALOG_VERSION_CATALOG_TABLE)
		yb_catalog_version_type = CATALOG_VERSION_UNSET;

	/* Need to execute some (read) queries internally so start a local txn. */
	yb_start_xact_command_internal(true /* yb_skip_read_committed_internal_savepoint */ );

	/* Clear and reload system catalog caches, including all callbacks. */
	ResetCatalogCaches();
	YbRelationCacheInvalidate();
	CallSystemCacheCallbacks();

	YBPreloadRelCache();

	/* Also invalidate the pggate cache. */
	HandleYBStatus(YBCPgInvalidateCache(YbGetCatalogCacheVersion()));

	yb_need_cache_refresh = false;

	finish_xact_command();
}

/*
 * Return value true indicates that an incremental refresh was performed
 */
static bool
YBRefreshCacheWrapperImpl(uint64_t catalog_master_version, bool is_retry,
						  bool full_refresh_allowed)
{
	uint64_t	shared_catalog_version = YbGetSharedCatalogVersion();
	uint64_t	local_catalog_version = YbGetCatalogCacheVersion();
	uint32_t	num_catalog_versions =
		shared_catalog_version - local_catalog_version;
	YbcCatalogMessageLists message_lists = {0};
	const bool	enable_inval_messages = YbIsInvalidationMessageEnabled();

	/* The reason that we need a full catalog cache refresh. */
	int			reason = 0;

	if (YbIsCatalogPinnedToReadTime())
	{
		yb_need_cache_refresh = false;
		return false;
	}

	if (enable_inval_messages)
	{
		if (is_retry &&
			catalog_master_version == YB_CATCACHE_VERSION_UNINITIALIZED)
			catalog_master_version = YbGetMasterCatalogVersion();

		if (shared_catalog_version < catalog_master_version)
		{
			YbUpdateLastKnownCatalogCacheVersion(catalog_master_version);

			/*
			 * This can happen when another session executes many DDLs
			 * in a batch, when we see a new shared catalog version has
			 * arrived in shared memory, master may have got a even newer
			 * version. See comments in YbWaitForSharedCatalogVersionToCatchup
			 * for a scenario that this wait can help.
			 */
			YbWaitForSharedCatalogVersionToCatchup(catalog_master_version);
			shared_catalog_version = YbGetSharedCatalogVersion();
			num_catalog_versions = shared_catalog_version - local_catalog_version;
		}

		if (local_catalog_version == YB_CATCACHE_VERSION_UNINITIALIZED)
			/* catalog cache reset */
			reason = 1;
		else if (num_catalog_versions >
				 *YBCGetGFlags()->ysql_max_invalidation_message_queue_size)
			/* lagging far behind */
			reason = 2;
		else if (num_catalog_versions == 0)
			/* same local catalog version and shared catalog version */
			reason = 3;
		/*
		 * When num_catalog_versions == 0, it means that local_catalog_version
		 * and shared_catalog_version are the same. This can happen when we come
		 * here due to error (e.g., catalog version mismatch) when a master
		 * already has a newer version. It is possible that heartbeat failed
		 * due to network partition and YbWaitForSharedCatalogVersionToCatchup
		 * returns after timeout without shared_catalog_version catching up
		 * catalog_master_version. We cannot do incremental catalog refresh in
		 * this case because tserver does not have the invalidation messages of
		 * catalog_master_version yet.
		 */
		else
		{
			HandleYBStatus(YBCGetTserverCatalogMessageLists(MyDatabaseId,
															local_catalog_version,
															num_catalog_versions,
															&message_lists));
			elog(DEBUG1, "message_lists: num_lists: %u (%" PRIu64 ", %u)",
				 message_lists.num_lists, local_catalog_version,
				 num_catalog_versions);
			if (message_lists.num_lists == 0)
				/* no match found */
				reason = 4;
		}
	}
	if (message_lists.num_lists > 0)
	{
		YbResetNeedInvalidateAllTableCache();
		if (YbApplyInvalidationMessages(&message_lists))
		{
			YbNumCatalogCacheDeltaRefreshes++;
			elog(yb_debug_log_catcache_events ? LOG : DEBUG1,
				 "full cache refresh skipped after applying %d message lists, "
				 "updating local catalog version from %" PRIu64 " to %" PRIu64
				 " for database %u",
				 message_lists.num_lists,
				 local_catalog_version, shared_catalog_version, MyDatabaseId);
			if (full_refresh_allowed)
				YbUpdateCatalogCacheVersion(shared_catalog_version);
			else
				/*
				 * We don't want to update pg_stat_activity catalog version in the
				 * middle of transaction. As of 2026-03-04, if full_refresh_allowed
				 * is false it implies we are in the middle of a transaction. If we
				 * change to allow full refresh in the middle of transaction in the
				 * future, make sure we continue not to update pg_stat_activity
				 * catalog version here.
				 */
				YbUpdateCatalogCacheVersionNoPgStat(shared_catalog_version);
			if (yb_test_delay_after_applying_inval_message_ms > 0)
				pg_usleep(yb_test_delay_after_applying_inval_message_ms * 1000L);
			YbUpdatePggateTableCacheAfterApply();
			yb_need_cache_refresh = false;
			return true;
		}
		/* apply failed */
		reason = 5;
	}

	if (enable_inval_messages)
		/* must have a reason for doing full catalog cache refresh. */
		Assert(reason > 0);
	if (full_refresh_allowed)
	{
		ereport(enable_inval_messages ? LOG : DEBUG1,
				(errmsg("full cache refresh: %d %" PRIu64 " %" PRIu64 " %" PRIu64 " %u %d %d"
						" for database %u",
						message_lists.num_lists, local_catalog_version,
						shared_catalog_version, catalog_master_version,
						num_catalog_versions, is_retry, reason, MyDatabaseId)));
		YbUpdateLastKnownCatalogCacheVersion(shared_catalog_version);
		YBRefreshCache();
	}
	return false;
}

bool
YBRefreshCacheUsingInvalMsgs()
{
	Assert(!YBCIsSysTablePrefetchingStarted());
	return YBRefreshCacheWrapperImpl(YB_CATCACHE_VERSION_UNINITIALIZED,
									 false /* is_retry */ ,
									 false /* full_refresh_allowed */ );
}

static void
YBRefreshCacheWrapper(uint64_t catalog_master_version, bool is_retry)
{
	/*
	 * We should only reach here when prefetching is stopped. In other words, this is
	 * a "safe point".
	 */
	Assert(!YBCIsSysTablePrefetchingStarted());

	yb_refresh_cache_in_progress = true;
	PG_TRY();
	{
		(void) YBRefreshCacheWrapperImpl(catalog_master_version, is_retry, true);
	}
	PG_FINALLY();
	{
		yb_refresh_cache_in_progress = false;
	}
	PG_END_TRY();
}

/*
 * An auth passthrough control backend keeps its auth prefetcher started across
 * authentications, which makes it the only backend that can reach a catalog
 * cache refresh with prefetching started.  Every refresh path that can run
 * there must call this first.
 */
static void
YBStopAuthPrefetcher(void)
{
	if (!YBCIsSysTablePrefetchingStarted())
		return;

	Assert(YbIsAuthPassthroughControlBackend());
	YBCStopSysTablePrefetching();
	yb_auth_cat_table_prefetch_shared_version = YB_CATCACHE_VERSION_UNINITIALIZED;
}

/*
 * For refreshes reachable while an auth passthrough control backend still has
 * its auth prefetcher started.
 */
static void
YBStopAuthPrefetcherAndRefreshCache(uint64_t catalog_master_version, bool is_retry)
{
	YBStopAuthPrefetcher();
	YBRefreshCacheWrapper(catalog_master_version, is_retry);
}

static bool
YBTableSchemaVersionMismatchError(ErrorData *edata, char **table_id)
{
	if (!IsYugaByteEnabled())
		return false;

	const char *table_cache_refresh_search_str = "schema version mismatch for table ";
	char	   *table_to_refresh = strstr(edata->message, table_cache_refresh_search_str);

	if (table_to_refresh)
	{
		table_to_refresh += strlen(table_cache_refresh_search_str);
		const int	size_of_uuid = 16;	/* boost::uuids::uuid::static_size() */
		const int	size_of_hex_uuid = size_of_uuid * 2;

		if (strlen(table_to_refresh) >= size_of_hex_uuid)
		{
			if (table_id)
				*table_id = pnstrdup(table_to_refresh, size_of_hex_uuid);
			return true;
		}
	}
	return false;
}

static void
YBPrepareCacheRefreshIfNeeded(ErrorData *edata,
							  bool consider_retry,
							  bool is_dml,
							  bool *need_retry)
{
	*need_retry = false;

	/*
	 * A retry is only required if the transaction is handled by YugaByte.
	 */
	if (!IsYugaByteEnabled())
		return;

	/*
	 * A non-DDL statement that failed due to transaction conflict does not
	 * require cache refresh.
	 */
	const bool	is_read_restart = edata->sqlerrcode == ERRCODE_YB_RESTART_READ;
	const bool	is_conflict_error = edata->sqlerrcode == ERRCODE_YB_TXN_CONFLICT;
	const bool	is_deadlock_error = edata->sqlerrcode == ERRCODE_YB_DEADLOCK;
	const bool	is_aborted_error = edata->sqlerrcode == ERRCODE_YB_TXN_ABORTED;

	/*
	 * Note that 'is_dml' could be set for a Select operation on a pg_catalog
	 * table. Even if it fails due to conflict, a retry is expected to succeed
	 * without refreshing the cache (as the schema of a PG catalog table cannot
	 * change).
	 */
	if (is_dml && (is_read_restart || is_conflict_error || is_deadlock_error || is_aborted_error))
		return;

	char	   *table_to_refresh = NULL;
	const bool	need_table_cache_refresh = YBTableSchemaVersionMismatchError(edata,
																			 &table_to_refresh);

	/*
	 * Get the latest syscatalog version from the master to check if we need
	 * to refresh the cache.
	 */
	bool		need_global_cache_refresh = false;

	/*
	 * If an operation on the PG catalog has failed at this point, the
	 * below YbGetMasterCatalogVersion() is not expected to succeed either as it
	 * would be using the same transaction as the failed operation.
	*/
	uint64_t	catalog_master_version = YB_CATCACHE_VERSION_UNINITIALIZED;

	if (!yb_non_ddl_txn_for_sys_tables_allowed && YBCIsLegacyModeForCatalogOps())
	{
		YbInvalidateCatalogSnapshot();
		catalog_master_version = YbGetMasterCatalogVersion();

		if (YbGetCatalogCacheVersion() != catalog_master_version)
		{
			need_global_cache_refresh = true;
			YbUpdateLastKnownCatalogCacheVersion(catalog_master_version);
		}
		if (*YBCGetGFlags()->log_ysql_catalog_versions)
		{
			int			elevel = need_global_cache_refresh ? LOG : DEBUG1;

			ereport(elevel,
					(errmsg("%s: got master catalog version: %" PRIu64,
							__func__, catalog_master_version)));
		}
	}
	if (!(need_global_cache_refresh || need_table_cache_refresh))
		return;

	/*
	 * Reset catalog version so that the cache gets marked as invalid and
	 * will be refreshed after the txn ends.
	 */
	if (need_global_cache_refresh)
		yb_need_cache_refresh = true;
	else if (need_table_cache_refresh)
	{
		ereport(LOG,
				(errmsg("invalidating table cache entry %s",
						table_to_refresh)));
		HandleYBStatus(YBCPgInvalidateTableCacheByTableId(table_to_refresh));
	}

	/*
	 * For single-query transactions we abort the current
	 * transaction to undo any already-applied operations
	 * and retry the query.
	 *
	 * For transaction blocks we would have to re-apply
	 * all previous queries and also continue the
	 * transaction for future queries (before commit).
	 * So we just re-throw the error in that case.
	 *
	 * Do not retry statements in a batch for the same reason.
	 *
	 */
	if (consider_retry &&
		!IsTransactionBlock() &&
		!YbIsBatchedExecution() &&
		!YBCGetDisableTransparentCacheRefreshRetry() &&
		!YBIsDataSent())
	{
		YBRestoreOutputBufferPosition();

		/* Clear error state */
		FlushErrorState();

		/*
		 * Make sure debug_query_string gets reset before we possibly clobber
		 * the storage it points at.
		 */
		debug_query_string = NULL;

		/* Abort the transaction and clean up. */
		AbortCurrentTransaction();
		if (am_walsender)
			WalSndErrorCleanup();

		if (MyReplicationSlot != NULL)
			ReplicationSlotRelease();

		ReplicationSlotCleanup(false /* synced_only */ );

		if (doing_extended_query_message)
			ignore_till_sync = true;

		xact_started = false;

		/* Refresh cache now so that the retry uses latest version. */
		if (need_global_cache_refresh)
		{
			YBStopAuthPrefetcherAndRefreshCache(catalog_master_version,
												true /* is_retry */ );
			/* The refresh may have moved past the catalog read time. */
			YbInvalidateCatalogSnapshot();
		}

		*need_retry = true;
	}
	else
	{
		if (need_global_cache_refresh)
		{
			/*
			 * TODO: This error occurs in tablet service when snapshot is outdated.
			 * We should eventually translate this type of error as a retryable error
			 * in the upper layer such as in YBCStatusPgsqlError().
			 */
			bool		isInvalidCatalogSnapshotError;

			isInvalidCatalogSnapshotError =
				strstr(edata->message,
					   "catalog snapshot used for this transaction has been invalidated") != NULL;

			/*
			 * If we got a schema-version-mismatch error while a DDL happened,
			 * this is likely caused by a conflict between the current
			 * transaction and the DDL transaction.
			 */
			if (need_table_cache_refresh || isInvalidCatalogSnapshotError)
			{
				edata->sqlerrcode = ERRCODE_T_R_SERIALIZATION_FAILURE;
			}
			ThrowErrorData(edata);
		}
		else
		{
			/*
			 * We get here if there's a DocDB schema version mismatch
			 * but not a catalog version mismatch. This can happen in several cases:
			 *
			 * 1. The DDL operation may have already incremented the schema version,
			 * so it needs to roll back the change. Even though when yb_ddl_rollback_enabled
			 * is true, DocDB will roll back to the old schema, it does not decrement the
			 * schema version while undoing the failed DDL. Instead it makes another schema
			 * version increment, resulting in two schema version increments. However since
			 * the DDL is aborted, the catalog version is not incremented.
			 *
			 * 2. The DDL has incremented the table schema version and propagated the new schema
			 * to tablet servers, but the DDL itself has not committed and therefore has not
			 * incremented the catalog version.
			 *
			 * 3. This can also happen during certain YB-specific operations,
			 * such as calling set_wal_retention_secs (which happens during
			 * xCluster setup).
			 */
			Assert(need_table_cache_refresh);
			ThrowErrorData(edata);
		}
	}
}

/*
 * Parse query tree via pg_parse_query, suppressing log messages below ERROR level.
 * This is useful e.g. for avoiding "not supported yet and will be ignored" warnings.
 */
static List *
yb_parse_query_silently(const char *query_string)
{
	List	   *parsetree_list;

	int			prev_log_min_messages = log_min_messages[MyBackendType];
	int			prev_client_min_messages = client_min_messages;

	PG_TRY();
	{
		log_min_messages[MyBackendType] = ERROR;
		client_min_messages = ERROR;
		parsetree_list = pg_parse_query(query_string);
		log_min_messages[MyBackendType] = prev_log_min_messages;
		client_min_messages = prev_client_min_messages;
	}
	PG_CATCH();
	{
		log_min_messages[MyBackendType] = prev_log_min_messages;
		client_min_messages = prev_client_min_messages;
		PG_RE_THROW();
	}
	PG_END_TRY();

	return parsetree_list;
}

CommandTag
YbParseCommandTag(const char *query_string)
{
	List	   *parsetree_list = yb_parse_query_silently(query_string);

	if (list_length(parsetree_list) > 0)
	{
		RawStmt    *raw_parse_tree = linitial_node(RawStmt, parsetree_list);

		return CreateCommandTag(raw_parse_tree->stmt);
	}
	else
		return CMDTAG_UNKNOWN;
}

static bool
yb_is_begin_transaction(CommandTag command_tag)
{
	return (command_tag == CMDTAG_BEGIN ||
			command_tag == CMDTAG_START_TRANSACTION);
}

/*
 * Find whether the statement is a SELECT/UPDATE/INSERT/DELETE
 * with minimum parsing.
 * Note: This function will always return false if
 * yb_non_ddl_txn_for_sys_tables_allowed is set to true.
 * If include_explain is true, EXPLAIN of such a statement also counts.
 */
static bool
yb_is_dml_command_ext(const char *query_string, bool include_explain)
{
	if (yb_non_ddl_txn_for_sys_tables_allowed)
	{
		/*
		 * This guc variable is typically used to update the system catalog
		 * directly. Therefore we can assume that the user is running a non-
		 * DML statement.
		*/
		return false;
	}
	if (!query_string)
		return false;

	/*
	 * Detect and return false for replication commands since they are never a
	 * DML. This is needed to avoid parsing replication
	 * commands which have a different grammar (repl_gram.y) and will always
	 * lead to a syntax error.
	 */
	{
		yyscan_t scanner;

		replication_scanner_init(query_string, &scanner);
		if (replication_scanner_is_replication_command(scanner))
		{
			replication_scanner_finish(scanner);
			return false;
		}
	}

	List	   *parsetree_list = yb_parse_query_silently(query_string);

	if (list_length(parsetree_list) == 0)
		return false;

	Node	   *stmt = linitial_node(RawStmt, parsetree_list)->stmt;

	if (include_explain && IsA(stmt, ExplainStmt))
		stmt = ((ExplainStmt *) stmt)->query;

	CommandTag	command_tag = CreateCommandTag(stmt);

	return (command_tag == CMDTAG_DELETE ||
			command_tag == CMDTAG_INSERT ||
			command_tag == CMDTAG_SELECT ||
			command_tag == CMDTAG_UPDATE);
}

static bool
yb_is_dml_command(const char *query_string)
{
	return yb_is_dml_command_ext(query_string, false);
}

/*
 * Only retry supported commands.  EXPLAIN of a DML is retryable too: e.g. it
 * can hit a schema version mismatch while an index drop alters its table.
 */
static bool
yb_check_retry_allowed(const char *query_string)
{
	return yb_is_dml_command_ext(query_string, true);
}

/*
 * YBStopAuthPrefetcherAndRefreshCache() for the refreshes that run between
 * statements: the one before each message and the one deferred to
 * ReadyForQuery.  With
 * yb_read_time set, the refresh reads the catalog as of that time and fails
 * with "Snapshot too old" once it is older than the sys catalog's history
 * cutoff.  Left alone, the failure would repeat before every later statement
 * (or, at ReadyForQuery, before any statement is read at all), RESET
 * yb_read_time included; see yb_read_time_too_old_detail in pg_yb_utils.c.
 */
static void
YbRefreshCacheBetweenStatements(uint64_t catalog_master_version, bool is_retry)
{
	MemoryContext oldcontext = CurrentMemoryContext;

	PG_TRY();
	{
		YBStopAuthPrefetcherAndRefreshCache(catalog_master_version, is_retry);
	}
	PG_CATCH();
	{
		MemoryContextSwitchTo(oldcontext);
		YbHandleReadTimeSnapshotTooOld();
		PG_RE_THROW();
	}
	PG_END_TRY();
}

void
YBCheckSharedCatalogCacheVersion()
{
	/*
	 * We cannot refresh the cache if we are already inside a transaction, so don't
	 * bother checking shared memory.
	 */
	if (IsTransactionOrTransactionBlock())
		return;

	/*
	 * Don't check shared memory if we are in initdb. E.g. during initial system
	 * catalog snapshot creation, tablet servers may not be running.
	 */
	if (YBCIsInitDbModeEnvVarSet())
		return;

	uint64_t	shared_catalog_version = YbGetSharedCatalogVersion();
	const uint64_t local_catalog_version = YbGetCatalogCacheVersion();
	const bool	need_global_cache_refresh = (local_catalog_version <
											 shared_catalog_version);

	if (*YBCGetGFlags()->log_ysql_catalog_versions)
	{
		int			elevel = need_global_cache_refresh ? LOG : DEBUG1;

		ereport(elevel,
				(errmsg("%s: got tserver catalog version: %" PRIu64,
						__func__, shared_catalog_version)));
	}
	if (need_global_cache_refresh)
		YbRefreshCacheBetweenStatements(YB_CATCACHE_VERSION_UNINITIALIZED,
										false /* is_retry */ );
	else
	{
		yb_pgstat_set_catalog_version(local_catalog_version);
		if (yb_test_preload_catalog_tables)
		{
			YBStopAuthPrefetcher();
			YBRefreshCache();
		}
	}
}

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

static bool
YBIsDmlCommandTag(CommandTag command_tag)
{
	return (command_tag == CMDTAG_UPDATE ||
			command_tag == CMDTAG_INSERT ||
			command_tag == CMDTAG_DELETE);
}

static bool
YBIsTransactionControlCommandTag(CommandTag command_tag)
{
	return (command_tag == CMDTAG_COMMIT ||
			command_tag == CMDTAG_ROLLBACK ||
			command_tag == CMDTAG_COMMIT_PREPARED ||
			command_tag == CMDTAG_ROLLBACK_PREPARED ||
			command_tag == CMDTAG_BEGIN ||
			command_tag == CMDTAG_START_TRANSACTION ||
			command_tag == CMDTAG_SAVEPOINT ||
			command_tag == CMDTAG_RELEASE);
}

typedef enum YbRetryKind
{
	YB_RETRY_NONE,
	YB_RETRY_STATEMENT,			/* retry just the statement (inside a
								 * transaction block, under its internal
								 * savepoint) */
	YB_RETRY_STATEMENT_NEW_TXN, /* the same, on a new YB transaction: the
								 * old one was aborted (kAborted/kDeadlock) */
	YB_RETRY_TRANSACTION,		/* restart the whole transaction */
} YbRetryKind;

/*
 * Records whether a portal from an earlier statement in this transaction is
 * still open. This is relevant in determining whether the transaction can be
 * retried. This is recorded before the first attempt because portals the failed
 * attempt itself created (PL/pgSQL loops and cursors) must be dropped by the
 * restart and not block it.
 */
static bool yb_open_portal_at_stmt_start = false;

/*
 * Design/rationale for query-layer retries: see the README in this directory.
 */
static YbRetryKind
yb_is_retry_possible(ErrorData *edata, int attempt,
					 const YBQueryRetryData *retry_data)
{
	CommandTag	command_tag;
	YbRetryKind retry_kind = YB_RETRY_NONE;

	if (yb_debug_log_internal_restarts)
		ereport(LOG,
				(errmsg("error details: edata->message=%s, edata->filename=%s, "
						"edata->lineno=%d, edata->sqlerrcode=%s",
						edata->message, edata->filename, edata->lineno,
						unpack_sql_state(edata->sqlerrcode)),
				 edata->detail ? errdetail("%s", edata->detail) : 0,
				 edata->detail_log ? errdetail_log("%s", edata->detail_log) : 0,
				 edata->hint ? errhint("%s", edata->hint) : 0,
				 edata->context ? errcontext("%s", edata->context) : 0));

	if (!IsYugaByteEnabled())
	{
		if (yb_debug_log_internal_restarts)
			elog(LOG, "query layer retry isn't possible, YB is not enabled");
		return YB_RETRY_NONE;
	}

	/*
	 * kConflict and kReadRestartRequired are retried inside a transaction
	 * block by undoing and retrying just the statement that failed, and
	 * outside one by restarting the whole transaction.
	 */
	bool		is_read_restart_error = edata->sqlerrcode == ERRCODE_YB_RESTART_READ;
	bool		is_conflict_error = edata->sqlerrcode == ERRCODE_YB_TXN_CONFLICT;

	/*
	 * kDeadlock and kAborted leave the YB transaction aborted, so the retry
	 * needs a new one: inside a block the statement is undone the same way
	 * and re-run on a new YB transaction, which is only sound while nothing
	 * earlier in the block did an operation in the old one (gated below).
	 */
	bool		is_deadlock_error = edata->sqlerrcode == ERRCODE_YB_DEADLOCK;
	bool		is_aborted_error = edata->sqlerrcode == ERRCODE_YB_TXN_ABORTED;

	if (!is_read_restart_error && !is_conflict_error && !is_deadlock_error && !is_aborted_error)
	{
		if (yb_debug_log_internal_restarts)
			elog(LOG, "query layer retry isn't possible, txn error isn't one of "
				 "kConflict/kReadRestart/kDeadlock/kAborted");
		return YB_RETRY_NONE;
	}

	/*
	 * Under the internal per-statement savepoint (every isolation level with
	 * yb_enable_savepoint_based_txn_retry, READ COMMITTED always) only the
	 * statement is retried.
	 */
	if (!yb_stmt_has_internal_savepoint())
		retry_kind = YB_RETRY_TRANSACTION;
	else if (is_conflict_error || is_read_restart_error)
		retry_kind = YB_RETRY_STATEMENT;
	else
		retry_kind = YB_RETRY_STATEMENT_NEW_TXN;

	/* Only one of detail_log or detail can be set */
	if (edata->detail_log)
		edata->detail_log = psprintf("%s [%s]", edata->detail_log,
									 yb_fetch_effective_transaction_isolation_level());
	else if (edata->detail)
		edata->detail = psprintf("%s [%s]", edata->detail,
								 yb_fetch_effective_transaction_isolation_level());

	if (yb_is_multi_statement_query)
	{
		const char *retry_err = ("query layer retries aren't supported for "
								 "multi-statement queries issued via the "
								 "simple query protocol, upvote github issue "
								 "#21833 if you want this");

		edata->message = psprintf("%s (%s)", edata->message, retry_err);
		if (yb_debug_log_internal_restarts)
			elog(LOG, "%s", retry_err);
		return YB_RETRY_NONE;
	}

	/*
	 * When retrying read committed transactions with best-effort in case of deadlock/ abort errors,
	 * note that we can't rollback and retry just the current statement as we do in read committed for
	 * kReadRestart and kConflict errors (see yb_attempt_to_retry_on_error()). There are 2 reasons
	 * for this:
	 *
	 * 1) The txn has already been aborted (directly or for breaking the deadlock).
	 * 2) For deadlock errors, even if we were to somehow ensure in docdb that the transaction is not
	 *    aborted but just removed from the wait queue to avoid (1), we can't differentiate if locks
	 *    acquired by this transaction that are part of the deadlock cycle were acquired in a previous
	 *    statement or the current statement. If acquired in a previous statement, retrying the
	 *    current statement is of no use. If acquired in the current statement, a restart could help
	 *    in resolving the deadlock since the acquired locks would be released in the retry.
	 *
	 * So the retry of a kDeadlock/kAborted error needs a new YB transaction,
	 * and that is only possible while no earlier statement of the block did
	 * anything in the old one: YBIsDataSent() is false (and, for a batch, the
	 * command-id check below). Inside a block the statement itself is still
	 * undone through its internal savepoint (YB_RETRY_STATEMENT_NEW_TXN), the
	 * whole transaction is restarted only outside one.
	 */
	if (retry_kind == YB_RETRY_STATEMENT_NEW_TXN && YBIsDataSent())
	{
		const char *retry_err = psprintf("query layer retry isn't possible, the "
										 "transaction was aborted%s and some data "
										 "was already sent to the user",
										 (is_deadlock_error ?
										  " to break a deadlock cycle" : ""));

		edata->message = psprintf("%s (%s)", edata->message, retry_err);
		if (yb_debug_log_internal_restarts)
			elog(LOG, "%s", retry_err);
		return YB_RETRY_NONE;
	}

	/*
	 * This check is not strictly necessary.
	 * However, recommend read committed isolation level when
	 * increasing ysql_output_buffer_size is ineffective.
	 *
	 * This scenario is retryable if isolation is read committed instead.
	 */
	if (!IsYBReadCommitted() && YBIsDataSent() && !YBIsDataSentForCurrQuery())
	{
		const char *retry_err = "";

		retry_err = psprintf("query layer retry isn't possible because "
							 "this is not the first command in the "
							 "transaction. Consider using READ COMMITTED "
							 "isolation level.");
		edata->message = psprintf("%s (%s)", edata->message, retry_err);
		if (yb_debug_log_internal_restarts)
			elog(LOG, "%s", retry_err);
		return YB_RETRY_NONE;
	}

	/*
	 * In REPEATABLE READ and SERIALIZABLE isolation levels, retrying involves restarting the whole
	 * transaction. So, we can only retry if no data has been sent to the external client as part of
	 * the current transaction.
	 *
	 * In READ COMMITTED, we can perform retries even if data has been sent as part of the txn, but
	 * not if data has been sent as part of the current query. This is because in RC, we just have
	 * to retry the query, and not the whole transaction.
	 */
	if ((!IsYBReadCommitted() && YBIsDataSent()) ||
		(IsYBReadCommitted() && YBIsDataSentForCurrQuery()))
	{
		const char *retry_err = ("query layer retry isn't possible because "
								 "data was already transferred, consider increasing "
								 "the tserver gflag ysql_output_buffer_size");

		edata->message = psprintf("%s (%s)", edata->message, retry_err);
		if (yb_debug_log_internal_restarts)
			elog(LOG, "%s", retry_err);
		return YB_RETRY_NONE;
	}

	/*
	 * In batch processing using the extended query protocol, YBIsDataSent() /
	 * YBIsDataSentForCurrQuery() can be false even if earlier mutation statements have been
	 * processed. Unless it's the first statement of the batch, we cannot retry the current
	 * statement. If we do, we will lose the mutations from earlier statements (this is true
	 * irrespective of whether the retry is done by restarting the whole transaaction in RR/SR
	 * isolation, or by rolling back to the previous internal savepoint in RC).
	 */
	if (YbIsBatchedExecution() && (GetCurrentCommandId(false) > FirstCommandId))
	{
		const char *retry_err = ("query layer retries aren't supported when "
								 "executing non-first statement in batch, "
								 "will be unable to replay earlier commands");

		edata->message = psprintf("%s (%s)", edata->message, retry_err);
		if (yb_debug_log_internal_restarts)
			elog(LOG, "%s", retry_err);
		return YB_RETRY_NONE;
	}

	/*
	 * A transaction restart drops all of the transaction's portals, since their
	 * resource owners are freed. Portals opened by an earlier statement could
	 * still be executed later in the transaction, so refuse to restart the
	 * transaction rather than lose them.
	 *
	 * TODO(#36726): in READ COMMITTED, the refusal passes the original error,
	 * typically a serialization failure (40001), on to the application.
	 * PostgreSQL never raises that error in READ COMMITTED: a statement that
	 * hits a concurrently updated row re-reads it and continues. YSQL keeps
	 * that guarantee by retrying such errors itself (#37968), so READ
	 * COMMITTED applications are usually written without retry logic, and
	 * this error reaches the user as a failure.
	 */
	if (yb_open_portal_at_stmt_start && retry_kind != YB_RETRY_STATEMENT)
	{
		const char *retry_err = ("query layer retry isn't possible because "
								 "a portal or cursor opened by an earlier "
								 "statement would not survive the "
								 "transaction restart");

		edata->message = psprintf("%s (%s)", edata->message, retry_err);
		if (yb_debug_log_internal_restarts)
			elog(LOG, "%s", retry_err);
		return YB_RETRY_NONE;
	}

	/*
	 * A REPEATABLE READ / SERIALIZABLE statement retry inside a block takes a
	 * new transaction snapshot (YbForgetTransactionSnapshot). That is only
	 * sound while nothing before this statement used the old one. The checks
	 * above don't see a read: in a batch, a SELECT or DECLARE CURSOR flushes
	 * nothing and advances no command id, yet its rows are in the reply at
	 * the old read point and a cursor keeps reading at it.
	 */
	if (yb_stmt_has_internal_savepoint() && IsolationUsesXactSnapshot() &&
		yb_xact_snapshot_preexisted)
	{
		const char *retry_err = ("query layer retry isn't possible because "
								 "an earlier statement of the transaction "
								 "already used its snapshot");

		edata->message = psprintf("%s (%s)", edata->message, retry_err);
		if (yb_debug_log_internal_restarts)
			elog(LOG, "%s", retry_err);
		return YB_RETRY_NONE;
	}

	/*
	 * If a non-atomic (in-procedure) COMMIT has been executed during this
	 * top-level query (e.g., inside a CALL or DO block), we cannot safely
	 * retry. Retrying would re-execute the entire CALL/DO from the beginning,
	 * but the already-committed work would persist, potentially leading to
	 * duplicate inserts or other incorrect behavior.
	 *
	 * The GUC yb_enable_retry_after_non_atomic_commit can be set to true to
	 * revert to the old behavior if a customer depends on it.
	 */
	if (yb_is_non_atomic_commit_done && !yb_enable_retry_after_non_atomic_commit)
	{
		const char *retry_err = ("query layer retry isn't possible because "
								 "a COMMIT has already been executed inside "
								 "the stored procedure or DO block. Retrying "
								 "would re-execute already-committed work. "
								 "Set yb_enable_retry_after_non_atomic_commit "
								 "to true to override.");

		edata->message = psprintf("%s (%s)", edata->message, retry_err);
		if (yb_debug_log_internal_restarts)
			elog(LOG, "%s", retry_err);
		return YB_RETRY_NONE;
	}

	/*
	 * Inside a transaction block, if the current statement is a DDL, then we
	 * don't support retrying it, if transactional DDL is enabled. This is
	 * because we don't support savepoint rollback for DDLs, so we can't rely
	 * on that mechanism to perform statement level retries.
	 */
	if (yb_stmt_has_internal_savepoint() &&
		YBIsDdlTransactionBlockEnabled() &&
		YBIsCurrentStmtDdl())
	{
		const char *retry_err = ("query layer retry isn't possible because "
								 "retrying DDL statements is not supported "
								 "inside a transaction block when "
								 "transactional DDL is enabled. If object "
								 "locking is enabled, kConflict and "
								 "kReadRestart errors won't occur.");

		edata->message = psprintf("%s (%s)", edata->message, retry_err);
		if (yb_debug_log_internal_restarts)
			elog(LOG, "%s", retry_err);
		return YB_RETRY_NONE;
	}

	if (attempt >= yb_max_query_layer_retries)
	{
		const char *retry_err = psprintf("yb_max_query_layer_retries set to %d are exhausted",
										 yb_max_query_layer_retries);

		edata->message = psprintf("%s (%s)", edata->message, retry_err);
		if (yb_debug_log_internal_restarts)
			elog(LOG, "%s", retry_err);
		return YB_RETRY_NONE;
	}

	if (!retry_data)
	{
		const char *retry_err = ("query layer retry isn't possible because "
								 "the retry data is missing");

		edata->message = psprintf("%s (%s)", edata->message, retry_err);
		if (yb_debug_log_internal_restarts)
			elog(LOG, "%s", retry_err);
		return YB_RETRY_NONE;
	}

	/* can only restart SELECT queries */
	if (!retry_data->query.query_string)
	{
		const char *retry_err = ("query layer retry isn't possible because "
								 "the query string is missing");

		edata->message = psprintf("%s (%s)", edata->message, retry_err);
		if (yb_debug_log_internal_restarts)
			elog(LOG, "%s", retry_err);
		return YB_RETRY_NONE;
	}

	command_tag = retry_data->query.command_tag;

	/*
	 * EXECUTE and EXPLAIN only wrap another statement, and retriability is a
	 * property of that statement, so resolve the tag down to it. For EXPLAIN
	 * without ANALYZE the wrapped statement never runs, so deciding by its tag
	 * is conservative.
	 */
	if (command_tag == CMDTAG_EXECUTE || command_tag == CMDTAG_EXPLAIN)
	{
		List	   *parsetree_list = yb_parse_query_silently(retry_data->query.query_string);
		Node	   *stmt;

		if (parsetree_list == NIL)
		{
			const char *retry_err = psprintf("query layer retry isn't possible because "
											 "the %s command could not be parsed",
											 GetCommandTagName(command_tag));

			edata->message = psprintf("%s (%s)", edata->message, retry_err);
			if (yb_debug_log_internal_restarts)
				elog(LOG, "%s", retry_err);
			return YB_RETRY_NONE;
		}

		/* Multi-statement queries were rejected above. */
		Assert(list_length(parsetree_list) == 1);
		stmt = linitial_node(RawStmt, parsetree_list)->stmt;
		Assert(stmt != NULL);

		/* EXPLAIN EXECUTE has both wrappers, so peel EXPLAIN off first. */
		if (IsA(stmt, ExplainStmt))
		{
			stmt = ((ExplainStmt *) stmt)->query;
			Assert(stmt != NULL);
		}

		if (IsA(stmt, ExecuteStmt))
		{
			PreparedStatement *prepared_stmt =
				FetchPreparedStatement(((ExecuteStmt *) stmt)->name,
									   false /* throwError */ );

			if (prepared_stmt == NULL)
			{
				const char *retry_err = ("query layer retry isn't possible because "
										 "the prepared statement for the EXECUTE "
										 "command could not be found");

				edata->message = psprintf("%s (%s)", edata->message, retry_err);
				if (yb_debug_log_internal_restarts)
					elog(LOG, "%s", retry_err);
				return YB_RETRY_NONE;
			}
			command_tag = prepared_stmt->plansource->commandTag;
		}
		else
		{
			/* EXPLAIN of a statement other than EXECUTE. */
			command_tag = CreateCommandTag(stmt);
		}
	}

	/*
	 * NB: command_tag comes from the raw parse tree, so all SELECT variants
	 * (including FOR UPDATE/SHARE/...) arrive here as plain CMDTAG_SELECT.
	 */
	bool		is_read = command_tag == CMDTAG_SELECT;
	bool		is_dml = YBIsDmlCommandTag(command_tag);

	if (command_tag == CMDTAG_COPY || command_tag == CMDTAG_COPY_FROM ||
		command_tag == CMDTAG_ANALYZE ||
		YBIsTransactionControlCommandTag(command_tag))
	{
		const char *retry_err = psprintf("query layer retries not possible for %s commands",
										 GetCommandTagName(command_tag));

		edata->message = psprintf("%s (%s)", edata->message, retry_err);
		if (yb_debug_log_internal_restarts)
			elog(LOG, "%s", retry_err);

		return YB_RETRY_NONE;
	}

	/*
	 * Supported retries:
	 *
	 * 1. READ COMMITTED:
	 *    a. kConflict/kDeadlock/kAborted: any command tag retried (historical
	 *       RC behavior).
	 *    b. kReadRestart: SELECT/INSERT/UPDATE/DELETE, plus CALL/DO whose
	 *       body ran only the same four statements or nested CALL/DO
	 *       (extendable via yb_extra_commands_to_retry_in_proc). Other
	 *       top-level tags are retried only if listed in
	 *       yb_extra_commands_to_retry.
	 *
	 * EXECUTE and EXPLAIN are resolved above to the tag of the statement they
	 * wrap, so they follow that statement's rule rather than their own.
	 *
	 * 2. REPEATABLE READ / SERIALIZABLE:
	 *    For all error kinds, only SELECT/INSERT/UPDATE/DELETE retry by
	 *    default. CALL/DO and other tags retry only if listed in
	 *    yb_extra_commands_to_retry; when CALL/DO is opted in, the
	 *    proc-retriability gate still applies (body must be safe to
	 *    re-execute, tracked by SPI as YbProcRetryBlocked()).
	 */
	if (command_tag == CMDTAG_CALL || command_tag == CMDTAG_DO)
	{
		bool		rc_carveout = (IsYBReadCommitted() && !is_read_restart_error);
		bool		opted_in = (yb_extra_commands_to_retry != NULL &&
								yb_extra_commands_to_retry[command_tag]);

		if (!IsYBReadCommitted() && !opted_in)
		{
			const char *retry_err = psprintf("query layer retry isn't possible because "
											 "retry of %s has not been validated.",
											 GetCommandTagName(command_tag));

			edata->message = psprintf("%s (%s)", edata->message, retry_err);
			if (yb_debug_log_internal_restarts)
				elog(LOG, "%s", retry_err);
			return YB_RETRY_NONE;
		}

		if (!rc_carveout && YbProcRetryBlocked())
		{
			const char *stmt_kind = (command_tag == CMDTAG_CALL ?
									 "CALL" : "DO block");
			const char *user_err = psprintf("query layer retry isn't possible because the "
											"%s executed a statement whose retry behavior "
											"has not been validated.",
											stmt_kind);

			edata->message = psprintf("%s (%s)", edata->message, user_err);
			if (yb_debug_log_internal_restarts)
				elog(LOG, "%s", user_err);
			return YB_RETRY_NONE;
		}
	}
	else if (!(is_read || is_dml))
	{
		bool		rc_carveout = (IsYBReadCommitted() && !is_read_restart_error);
		bool		opted_in = (yb_extra_commands_to_retry != NULL &&
								yb_extra_commands_to_retry[command_tag]);

		if (!rc_carveout && !opted_in)
		{
			const char *retry_err = psprintf("query layer retry isn't possible because "
											 "retry of %s has not been validated.",
											 GetCommandTagName(command_tag));

			edata->message = psprintf("%s (%s)", edata->message, retry_err);
			if (yb_debug_log_internal_restarts)
				elog(LOG, "%s", retry_err);
			return YB_RETRY_NONE;
		}
	}

	/*
	 * A write that skipped the intents DB cannot be undone by rolling back to
	 * an internal savepoint or by restarting the transaction, so it blocks a
	 * retry whatever the statement is. It is checked last because it is a
	 * property of the transaction rather than of this statement: a statement
	 * that is already unretriable for a reason of its own - its command tag,
	 * the retry limit, data already sent to the client - reports that reason,
	 * which tells the user more than the fastpath write does.
	 */
	if (YBHasSkippedIntentsWrite())
	{
		const char *retry_err = ("query layer retry isn't possible because "
								 "we have skipped intents write");

		edata->message = psprintf("%s (%s)", edata->message, retry_err);
		if (yb_debug_log_internal_restarts)
			elog(LOG, "%s", retry_err);
		return YB_RETRY_NONE;
	}

	/*
	 * With transactional DDL, a statement whose transaction changed the catalog
	 * can't be retried, except within a transaction block whose statements run
	 * under the internal savepoint. That is a statement whose transaction has
	 * DDL transaction state: a DDL, a statement that runs one (such as a DO
	 * block or a function call), or one that registers a catalog change
	 * through YBAddDdlTxnState without a DDL statement (such as the statistics
	 * restore functions, or a write to the hint table, whose trigger bumps the
	 * catalog version).
	 *
	 * Outside a transaction block, and in a REPEATABLE READ or SERIALIZABLE
	 * block without the internal savepoint (yb_enable_savepoint_based_txn_retry
	 * off), the retry (yb_restart_transaction) starts a new DocDB transaction
	 * without aborting the PG-side transaction, and no internal subtransaction
	 * is open for it to roll back. So nothing discards the relcache and
	 * catcache entries built from the failed attempt's catalog changes, which
	 * DocDB has discarded, and the re-run can write inconsistent catalog
	 * entries (#37717) or fail on other state the failed attempt left behind.
	 * With the internal savepoint, the statement runs in an internal
	 * subtransaction, and both retry paths roll it back first
	 * (yb_restart_current_stmt, and YBCRestartWriteTransaction in
	 * yb_restart_transaction), which discards the statement's own PG-side
	 * state; a commit-time error there comes from a COMMIT statement, which is
	 * never retried. Catalog changes from an earlier statement of a block were
	 * not covered when kDeadlock or kAborted restarted the whole transaction
	 * (#37930); with the internal savepoint such a retry is refused above
	 * once anything was sent for the block or a batch moved the command id.
	 *
	 * YBIsCurrentStmtDdl() is not enough: it is cleared once the DDL statement
	 * finishes, before the rest of the statement and before the commit, and
	 * the error may come from either. Nor is
	 * YBGetDdlUseRegularTransactionBlock() alone: the DDL transaction state is
	 * cleared before the commit RPC, so it misses an error from that RPC;
	 * YBIsDdlTxnBlockCommitInProgress() covers that window.
	 *
	 * Like the skipped-intents check above, this is a property of the
	 * transaction, so it comes after the statement's own reasons.
	 */
	if (YBIsDdlTransactionBlockEnabled() &&
		!yb_stmt_has_internal_savepoint() &&
		(YBGetDdlUseRegularTransactionBlock() ||
		 YBIsDdlTxnBlockCommitInProgress()))
	{
		const char *retry_err = ("query layer retry isn't possible because "
								 "the statement changed the catalog (for "
								 "example, it ran DDL), and retrying it would "
								 "redo that without aborting the failed "
								 "attempt");

		edata->message = psprintf("%s (%s)", edata->message, retry_err);
		if (yb_debug_log_internal_restarts)
			elog(LOG, "%s", retry_err);
		return YB_RETRY_NONE;
	}

	return retry_kind;
}

/*
 * Collect data necessary for yb_attempt_to_retry_on_error invocation.
 */
static YBQueryRetryData *
yb_collect_portal_restart_data(const char *portal_name)
{
	Portal		portal = GetPortalByName(portal_name);

	if (!PortalIsValid(portal))
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_CURSOR),
				 errmsg("portal \"%s\" does not exist", portal_name)));

	Assert(!strcmp(portal->name, portal_name));

	YBQueryRetryData *result = palloc(sizeof(YBQueryRetryData));

	result->portal_name = portal->name;
	result->query.query_string = portal->sourceText;
	result->query.command_tag = portal->commandTag;
	return result;
}

/*
 * The next two functions yb_clear_portal_before_restart and
 * yb_restart_portal_after_clear performs portal restart and prepares it for
 * re-execution.
 *
 * This allows us to reuse portal's MemoryContext, which contains,
 * among other things, bound variables.
 * Some of them might be pointers to a memory within the same context
 * (e.g. arrays), so it's important to preserve the context as-is instead of
 * e.g. copying it into a fresh portal.
 *
 * Our goal is to emulate what would PortalDrop + CreatePortal do,
 * but instead of actually destroying/creating a portal, we're going to
 * reuse an existing one.
 *
 * The yb_clear_portal_before_restart function is a selective copy-paste from
 * PortalDrop routine.
 * Original comments are preserved, even though some of the described use cases
 * are not applicable here.
 */
static void
yb_clear_portal_before_restart(Portal portal)
{
	Assert((portal) != NULL);
	Assert(!portal->portalPinned);
	Assert(portal->status != PORTAL_ACTIVE);

	if (yb_debug_log_internal_restarts)
		elog(LOG, "Restarting portal %s for retry", portal->name);

	/*
	 * Allow portalcmds.c to clean up the state it knows about, in particular
	 * shutting down the executor if still active.  This step potentially runs
	 * user-defined code so failure has to be expected.  It's the cleanup
	 * hook's responsibility to not try to do that more than once, in the case
	 * that failure occurs and then we come back to drop the portal again
	 * during transaction abort.
	 *
	 * Note: in most paths of control, this will have been done already in
	 * MarkPortalDone or MarkPortalFailed.  We're just making sure.
	 */
	if ((portal->cleanup) != NULL)
	{
		portal->cleanup(portal);
		portal->cleanup = NULL;
	}

	/*
	 * If portal has a snapshot protecting its data, release that.  This needs
	 * a little care since the registration will be attached to the portal's
	 * resowner; if the portal failed, we will already have released the
	 * resowner (and the snapshot) during transaction abort.
	 */
	if (portal->holdSnapshot)
	{
		if (portal->resowner)
			UnregisterSnapshotFromOwner(portal->holdSnapshot,
										portal->resowner);
		portal->holdSnapshot = NULL;
	}

	/*
	 * Release any resources still attached to the portal.  There are several
	 * cases being covered here:
	 *
	 * Top transaction commit (indicated by isTopCommit): normally we should
	 * do nothing here and let the regular end-of-transaction resource
	 * releasing mechanism handle these resources too.  However, if we have a
	 * FAILED portal (eg, a cursor that got an error), we'd better clean up
	 * its resources to avoid resource-leakage warning messages.
	 *
	 * Sub transaction commit: never comes here at all, since we don't kill
	 * any portals in AtSubCommit_Portals().
	 *
	 * Main or sub transaction abort: we will do nothing here because
	 * portal->resowner was already set NULL; the resources were already
	 * cleaned up in transaction abort.
	 *
	 * Ordinary portal drop: must release resources.  However, if the portal
	 * is not FAILED then we do not release its locks.  The locks become the
	 * responsibility of the transaction's ResourceOwner (since it is the
	 * parent of the portal's owner) and will be released when the transaction
	 * eventually ends.
	 */
	if (portal->resowner)
	{
		bool		isCommit = (portal->status != PORTAL_FAILED);

		ResourceOwnerRelease(portal->resowner,
							 RESOURCE_RELEASE_BEFORE_LOCKS,
							 isCommit, false);
		ResourceOwnerRelease(portal->resowner,
							 RESOURCE_RELEASE_LOCKS,
							 isCommit, false);
		ResourceOwnerRelease(portal->resowner,
							 RESOURCE_RELEASE_AFTER_LOCKS,
							 isCommit, false);
		ResourceOwnerDelete(portal->resowner);
	}
	portal->resowner = NULL;

	/*
	 * Delete tuplestore if present.  We should do this even under error
	 * conditions; since the tuplestore would have been using cross-
	 * transaction storage, its temp files need to be explicitly deleted.
	 */
	if (portal->holdStore)
	{
		MemoryContext oldcontext;

		oldcontext = MemoryContextSwitchTo(portal->holdContext);
		tuplestore_end(portal->holdStore);
		MemoryContextSwitchTo(oldcontext);
		portal->holdStore = NULL;
	}

	/* delete tuplestore storage, if any */
	if (portal->holdContext)
	{
		MemoryContextDelete(portal->holdContext);
		portal->holdContext = NULL;
	}

	/*
	 * Release child memory contexts (e.g. executor state) from the
	 * previous execution attempt.  The portal's own portalContext is
	 * preserved so that bound parameters survive the restart, but the
	 * children hold executor state that will be recreated by PortalStart
	 * during re-execution.  Without this, each transparent transaction
	 * restart leaks the old EState and its YB-side objects (PgDml,
	 * PgDocOp, DocResultStream, RefCntBuffers), causing multi-GB memory
	 * bloat on large-table UPDATEs that hit repeated read-restart
	 * conflicts.
	 */
	MemoryContextDeleteChildren(portal->portalContext);

	/*
	 * Fully detach portal from transaction to keep it alive in case of
	 * transaction restart
	 */
	portal->createSubid = InvalidSubTransactionId;
	portal->activeSubid = InvalidSubTransactionId;
}

/*
 * The yb_restart_portal_after_clear is a selective copy-paste from CreatePortal
 * routine.
 */
static void
yb_restart_portal_after_clear(Portal portal)
{
	Assert((portal) != NULL);

	/* create a resource owner for the portal */
	portal->resowner = ResourceOwnerCreate(CurTransactionResourceOwner,
										   "Portal");

	/* initialize portal fields that don't start off zero */
	portal->status = PORTAL_NEW;
	portal->cleanup = PortalCleanup;
	portal->createSubid = GetCurrentSubTransactionId();
	portal->activeSubid = portal->createSubid;
	portal->strategy = PORTAL_MULTI_QUERY;
	portal->cursorOptions = CURSOR_OPT_NO_SCROLL;
	portal->atStart = true;
	portal->atEnd = true;		/* disallow fetches until query is set */
	portal->visible = true;
	portal->creation_time = GetCurrentStatementStartTimestamp();

	/* -------------------------------------------------------------------------
	 * YB NOTE:
	 *
	 * Now that our portal looks like a fresh one, time to prepare and start it.
	 */

	/*
	 * No need for GetCachedPlan + PortalDefineQuery routine, everything is in
	 * place already.
	 *
	 * But we would still need to acquire all necessary object locks again.
	 */
	YBAcquireExecutorLocksForRetry(portal->stmts);
	portal->status = PORTAL_DEFINED;
	PortalStart(portal, portal->portalParams, 0 /* eflags */ , InvalidSnapshot);

	/*
	 * no need to call PortalSetResultFormat either - formats array is already
	 * set
	 */
}

static long
yb_get_sleep_usecs_on_txn_conflict(int attempt)
{
	/* Use exponential backoff to calculate the sleep duration. */
	if (!*YBCGetGFlags()->ysql_sleep_before_retry_on_txn_conflict)
		return 0;

	/*
	 * While the guc variables are being changed, RetryMaxBackoffMsecs can be
	 * smaller than RetryMinBackoffMsecs. Return RetryMaxBackoffMsecs in this
	 * case.
	 */
	if (RetryMaxBackoffMsecs <= RetryMinBackoffMsecs)
		return RetryMaxBackoffMsecs;

	if (RetryMaxBackoffMsecs == 0 || RetryMinBackoffMsecs == 0)
		return 0;

	return (long) (PowerWithUpperLimit(RetryBackoffMultiplier, attempt,
									   1.0 * RetryMaxBackoffMsecs / RetryMinBackoffMsecs) *
				   RetryMinBackoffMsecs * 1000);
}

static void
yb_maybe_sleep_on_txn_conflict(int attempt)
{
	if (YBIsWaitQueueEnabled())
		return;

	/*
	 * If transactions are leveraging the wait queue based infrastructure for
	 * blocking semantics on conflicts, they need not sleep with exponential
	 * backoff between retries. The wait queues ensure that the transaction's
	 * read/ write rpc which faced a kConflict error is unblocked only when all
	 * conflicting transactions have ended (either committed or aborted).
	 */
	pgstat_report_wait_start(WAIT_EVENT_YB_TXN_CONFLICT_BACKOFF);
	pg_usleep(yb_get_sleep_usecs_on_txn_conflict(attempt));
	pgstat_report_wait_end();
}

static void
yb_restart_current_stmt(int attempt, bool is_read_restart, bool new_txn)
{
	if (yb_debug_log_internal_restarts)
		elog(LOG, "Rolling back and retrying current statement%s. Sub-txn id: %d to %d",
			 new_txn ? " on a new YB transaction" : "",
			 GetCurrentSubTransactionId(), GetCurrentSubTransactionId() + 1);

	/*
	 * TODO(Piyush): Perform foreign key reference cacahe cleanup
	 * and create tests that would fail without this.
	 */

	/*
	 * Rollback to the internal savepoint that was started for this statement
	 * (YBStartTransactionCommandInternal, exec_execute_message).
	 */

	/* TODO(read committed): remove this once the feature is GA */
	Assert(!strcmp(GetCurrentTransactionName(),
				   YB_READ_COMMITTED_INTERNAL_SUB_TXN_NAME));
	RollbackAndReleaseCurrentSubTransaction();

	/*
	 * The YB transaction is gone after kAborted/kDeadlock (its subtransaction
	 * rollback above is a no-op on the aborted transaction). Replace it before
	 * the new savepoint is registered: recreating resets pggate's active
	 * subtransaction id, and the retry must run under the savepoint's id.
	 * The PG transaction and anything before this statement stay as they are,
	 * which the gates in yb_is_retry_possible guarantee did nothing in the old
	 * YB transaction. The priority is kept for Fail-on-Conflict.
	 */
	if (new_txn)
		YBCRecreateTransaction();

	YbBeginInternalSubTransactionForReadCommittedStatement();

	/*
	 * In REPEATABLE READ and SERIALIZABLE the transaction snapshot taken by
	 * the failed attempt is pinned to the read point the retry moves away
	 * from, and a subtransaction abort keeps it (as ROLLBACK TO SAVEPOINT
	 * must). Forget it so the retry takes a new one; nothing before this
	 * statement used it, or the retry would have been refused.
	 */
	if (IsolationUsesXactSnapshot())
		YbForgetTransactionSnapshot();

	if (new_txn)
	{
		Assert(!is_read_restart);
		yb_maybe_sleep_on_txn_conflict(attempt);
	}
	else if (is_read_restart)
	{
		HandleYBStatus(YBCPgRestartReadPoint());
	}
	else
	{
		HandleYBStatus(YBCPgResetTransactionReadPoint(false));
		yb_maybe_sleep_on_txn_conflict(attempt);
	}
}

static void
yb_restart_transaction(int attempt, bool is_read_restart)
{
	if (yb_debug_log_internal_restarts)
		elog(LOG, "Restarting transaction");

	/*
	 * Clean up pending deletes from the failed attempt. Since we are restarting
	 * the transaction from the beginning, any physical files scheduled for deletion
	 * (atCommit=true) should be forgotten, and any physical files created
	 * (atCommit=false) should be deleted.
	 */
	smgrDoPendingDeletes(false);

	/*
	 * The txn might or might not have performed writes. Reset the state in
	 * either case to avoid checking/tracking if a write could have been
	 * performed.
	 *
	 * TODO (#28196): Explore if we can do a full reset of the PG-side transaction state.
	 */
	YBCRestartWriteTransaction();

	if (is_read_restart)
	{
		YBCRestartTransaction();
	}
	else
	{
		/*
		 * Retry the transaction by recreating the YB state for the transaction without
		 * changing/ resetting the Pg-side transaction. This call preserves the priority of the current
		 * YB transaction so that when we retry, we re-use the same priority for the new YB transaction.
		 * Note that priorities are only used for Fail-on-Conflict concurrency control mode.
		 */
		YBCRecreateTransaction();

		/*
		 * YBCRestartWriteTransaction() above already rolled back any open
		 * PG-side subtransactions, including the per-statement RC internal
		 * subtxn. With the YB-side transaction recreated, re-register a fresh
		 * RC internal subtxn so the subsequent retry attempt has the savepoint
		 * the statement-undo path (yb_restart_current_stmt) expects.
		 */
		if (IsTransactionBlock() && IsYBReadCommitted())
			YbBeginInternalSubTransactionForReadCommittedStatement();

		yb_maybe_sleep_on_txn_conflict(attempt);
	}
}

static void
yb_prepare_transaction_for_retry(int attempt, bool is_read_restart, YbRetryKind retry_kind)
{
	Assert(retry_kind != YB_RETRY_NONE);

	if (retry_kind != YB_RETRY_TRANSACTION)
	{
		/*
		 * Inside a transaction block the failed statement is undone by rolling
		 * back to the internal savepoint registered before it, and re-run on
		 * the same YB transaction at a new read point, or on a new YB
		 * transaction when kAborted/kDeadlock ended the old one.
		 */
		yb_restart_current_stmt(attempt, is_read_restart,
								retry_kind == YB_RETRY_STATEMENT_NEW_TXN);
	}
	else
	{
		/*
		 * In this case the txn is restarted, which can be done since we haven't
		 * executed even the first statement fully and no data has been sent to
		 * the client.
		 */
		yb_restart_transaction(attempt, is_read_restart);
	}
}

static bool
yb_is_retryable_error(YbTxnError kind)
{
	if (kind == YB_TXN_CONFLICT || kind == YB_TXN_RESTART_READ ||
		kind == YB_TXN_DEADLOCK || kind == YB_TXN_ABORTED)
		return true;

	return false;
}

static void
yb_perform_retry_on_error(int attempt, ErrorData *edata,
						  const char *portal_name, YbRetryKind retry_kind)
{
	if (yb_debug_log_internal_restarts)
		ereport(LOG, (errmsg("performing query layer retry, attempt number %d", attempt)));

	YbTxnError txn_error_kind = YbSqlErrorCodeToTransactionError(edata->sqlerrcode);

	if (!yb_is_retryable_error(txn_error_kind))
	{
		Assert(false);
		elog(ERROR, "unexpected txn error code: %d", edata->sqlerrcode);
	}

	YbIncrementRetryCount(txn_error_kind);

	Portal		portal = portal_name ? GetPortalByName(portal_name) : NULL;

	if (portal)
	{
		yb_clear_portal_before_restart(portal);
		/*
		 * Portal is fully detached from current transaction now. It is
		 * necessary to manually drop it in case of error happening prior to
		 * the call of the yb_restart_portal_after_clear function.
		 */
	}

	PG_TRY();
	{
		yb_prepare_transaction_for_retry(attempt, txn_error_kind == YB_TXN_RESTART_READ,
										 retry_kind);
	}
	PG_CATCH();
	{
		/*
		 * Paranoid check that portal was not removed by the transaction
		 * restart routines.
		 */
		Assert(!portal || GetPortalByName(portal_name) == portal);

		if (portal && !portal->autoHeld && !portal->portalPinned)
			PortalDrop(portal, /* isTopCommit */ false);

		PG_RE_THROW();
	}
	PG_END_TRY();

	if (portal)
	{
		/*
		 * Paranoid check that portal was not removed by the transaction
		 * restart routines.
		 */
		Assert(GetPortalByName(portal_name) == portal);
		yb_restart_portal_after_clear(portal);
	}
	YBRestoreOutputBufferPosition();
	/* Presence of triggers pushes additional snapshots. Pop all of them. */
	PopAllActiveSnapshots();
}

/*
 * Process an error that happened during execution with expected expected
 * retriable errors. Prepares the re-execution if an error is restartable,
 * otherwise - rethrows the error.
 */
static void
yb_attempt_to_retry_on_error(int attempt, const YBQueryRetryData *retry_data,
							 MemoryContext exec_context)
{
	/*
	 * Switch the context back to the original one when server started
	 * processing user request.
	 */
	MemoryContextSwitchTo(exec_context);
	ErrorData  *edata = CopyErrorData();

	YbRetryKind retry_kind = yb_is_retry_possible(edata, attempt, retry_data);

	if (retry_kind != YB_RETRY_NONE)
	{
		/*
		 * We shouldn't be retrying schema version mismatches here.
		 * Those are handled separately in YBPrepareCacheRefreshIfNeeded.
		 */
		Assert(!YBTableSchemaVersionMismatchError(edata, NULL));

		FlushErrorState();
		yb_perform_retry_on_error(attempt, edata, retry_data->portal_name,
								  retry_kind);
	}
	else
	{
		/* if we shouldn't restart - propagate the error */
		ReThrowError(edata);
	}
}

typedef void (*YBFunctor) (const void *);

static void
yb_exec_query_wrapper_one_attempt(MemoryContext exec_context,
								  const YBQueryRetryData *retry_data,
								  YBFunctor functor,
								  const void *functor_context,
								  int attempt,
								  bool *retry)
{
	int			pending_notifies_mark = YbPendingNotifiesMark();

	elog(DEBUG2, "yb_exec_query_wrapper attempt %d for %s", attempt, retry_data->query.query_string);
	YBSaveOutputBufferPosition(!yb_is_begin_transaction(retry_data->query.command_tag));
	PG_TRY();
	{
		(*functor) (functor_context);
		/*
			* Stop retrying if successful. Note, break or return could not be
			* used here, they would prevent PG_END_TRY();
			*/
		*retry = false;
	}
	PG_CATCH();
	{
		YBResetOperationsBuffering();
		if (IsInParallelMode())
			YbClearParallelContexts();
		YBResetOperationTracking();
		yb_attempt_to_retry_on_error(attempt, retry_data, exec_context);
		YbRollbackPendingNotifiesTo(pending_notifies_mark);
	}
	PG_END_TRY();
}

/*
 * The query-layer retry loop. Design/rationale: see the README in this directory.
 */
static void
yb_exec_query_wrapper(MemoryContext exec_context,
					  const YBQueryRetryData *retry_data,
					  YBFunctor functor,
					  const void *functor_context)
{
	bool		retry = true;

	/*
	 * Resets the retry counter after each query execution.
	 * This is done to avoid the retry counts from being carried over to the next query.
	 * The retry counts are accumulated per query within pg_stat_statements.
	 */
	YbResetRetryCounts();

	if (IsYugaByteEnabled())
		YBCPgResetRetryReadLimitCaps();

	/*
	 * Reset the flag that tracks whether a non-atomic (in-procedure) COMMIT
	 * has been executed. This flag is set in _SPI_commit() and checked in
	 * yb_is_retry_possible() to prevent unsafe retries of CALL/DO statements
	 * that have already committed work.
	 */
	yb_is_non_atomic_commit_done = false;

	yb_open_portal_at_stmt_start = YbHasOpenPortal(retry_data->portal_name);

	for (int attempt = 0; retry; ++attempt)
	{
		yb_exec_query_wrapper_one_attempt(exec_context, retry_data, functor,
										  functor_context, attempt, &retry);
	}

	/* The next statement's first message captures afresh. */
	yb_xact_snapshot_captured = false;
}

/*
 * Record whether the transaction snapshot existed before the current
 * statement, at its first protocol message. Later messages of the same
 * statement (Bind after Parse) keep the first capture.
 */
static void
yb_capture_xact_snapshot_state(void)
{
	if (yb_xact_snapshot_captured)
		return;
	yb_xact_snapshot_preexisted = FirstSnapshotSet;
	yb_xact_snapshot_captured = true;
}

/*
 * Whether the current statement runs under the internal per-statement
 * savepoint, i.e. it can be undone by rolling that savepoint back. Decided
 * from the transaction state, not from yb_enable_savepoint_based_txn_retry:
 * the statement may have changed the GUC.
 */
static bool
yb_stmt_has_internal_savepoint(void)
{
	const char *cur_transaction_name = GetCurrentTransactionName();

	return IsTransactionBlock() && cur_transaction_name &&
		strcmp(cur_transaction_name, YB_READ_COMMITTED_INTERNAL_SUB_TXN_NAME) == 0;
}

static void
yb_exec_simple_query_impl(const void *query_arg)
{
	const YBTaggedQueryString *query = query_arg;

	exec_simple_query(query->query_string, query->command_tag);
}

/*
 * Wraps exec_simple_query, attempting to transparently do restarts when possible.
 * Accepts execution memory context to revert to in case of an error.
 */
static void
yb_exec_simple_query(const char *query_string, MemoryContext exec_context)
{
	YBQueryRetryData retry_data = {
		.portal_name = "",		/* unnamed portal is used in simple query
								 * protocol */
		.query = {
			.query_string = query_string,
			.command_tag = YbParseCommandTag(query_string),
		},
	};

	yb_xact_snapshot_captured = false;
	yb_capture_xact_snapshot_state();
	yb_exec_query_wrapper(exec_context, &retry_data,
						  &yb_exec_simple_query_impl, &retry_data.query);

	/*
	 * Fetch the updated session execution stats at the end of each query, so
	 * that stats don't accumulate across queries. The stats collected here
	 * typically correspond to completed flushes, reads associated with triggers
	 * etc.
	 */
	YbRefreshSessionStatsDuringExecution();
}

typedef struct YBExecuteMessageFunctorContext
{
	const char *portal_name;
	long		max_rows;
} YBExecuteMessageFunctorContext;

static void
yb_exec_execute_message_impl(const void *raw_ctx)
{
	const YBExecuteMessageFunctorContext *ctx = (const YBExecuteMessageFunctorContext *) (raw_ctx);

	exec_execute_message(ctx->portal_name, ctx->max_rows);
}

/*
 * Wraps exec_execute_message, attempting to transparently do restarts when possible.
 * Accepts execution memory context to revert to in case of an error.
 */
static void
yb_exec_execute_message(long max_rows,
						const YBQueryRetryData *restart_data,
						MemoryContext exec_context)
{
	YBExecuteMessageFunctorContext ctx = {
		.portal_name = restart_data->portal_name,
		.max_rows = max_rows
	};

	yb_exec_query_wrapper(exec_context, restart_data,
						  &yb_exec_execute_message_impl, &ctx);
}

static void
yb_report_cache_version_restart(const char *query, ErrorData *edata)
{
	ereport(LOG,
			(errmsg("restarting statement due to catalog version mismatch"),
			 errdetail("Query: %s\nError: %s",
					   query,
					   edata->message)));
}

/*
 * PostgresSingleUserMain
 *     Entry point for single user mode. argc/argv are the command line
 *     arguments to be used.
 *
 * Performs single user specific setup then calls PostgresMain() to actually
 * process queries. Single user mode specific setup should go here, rather
 * than PostgresMain() or InitPostgres() when reasonably possible.
 */
void
PostgresSingleUserMain(int argc, char *argv[],
					   const char *username)
{
	const char *dbname = NULL;

	Assert(!IsUnderPostmaster);

	/* Initialize startup process environment. */
	InitStandaloneProcess(argv[0]);

	/*
	 * Set default values for command-line options.
	 */
	InitializeGUCOptions();

	/*
	 * Parse command-line options.
	 */
	process_postgres_switches(argc, argv, PGC_POSTMASTER, &dbname);

	/* Must have gotten a database name, or have a default (the username) */
	if (dbname == NULL)
	{
		dbname = username;
		if (dbname == NULL)
			ereport(FATAL,
					(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
					 errmsg("%s: no database nor user name specified",
							progname)));
	}

	/* Acquire configuration parameters */
	if (!SelectConfigFiles(userDoption, progname))
		proc_exit(1);

	/*
	 * Validate we have been given a reasonable-looking DataDir and change
	 * into it.
	 */
	checkDataDir();
	ChangeToDataDir();

	/*
	 * Create lockfile for data directory.
	 */
	CreateDataDirLockFile(false);

	/* read control file (error checking and contains config ) */
	LocalProcessControlFile(false);

	/* Register the shared memory needs of all core subsystems. */
	RegisterBuiltinShmemCallbacks();

	/*
	 * process any libraries that should be preloaded at postmaster start
	 */
	process_shared_preload_libraries();

	/* Initialize MaxBackends */
	InitializeMaxBackends();

	/*
	 * We don't need postmaster child slots in single-user mode, but
	 * initialize them anyway to avoid having special handling.
	 */
	InitPostmasterChildSlots();

	/* Initialize size of fast-path lock cache. */
	InitializeFastPathLocks();

	/*
	 * Also call any legacy shmem request hooks that might'be been installed
	 * by preloaded libraries.
	 *
	 * Note: this must be done before ShmemCallRequestCallbacks(), because the
	 * hooks may request LWLocks with RequestNamedLWLockTranche(), which in
	 * turn affects the size of the LWLock array calculated in lwlock.c.
	 */
	process_shmem_requests();

	/*
	 * Before computing the total size needed, give all subsystems, including
	 * add-ins, a chance to chance to adjust their requested shmem sizes.
	 */
	ShmemCallRequestCallbacks();

	/*
	 * Now that loadable modules have had their chance to request additional
	 * shared memory, determine the value of any runtime-computed GUCs that
	 * depend on the amount of shared memory required.
	 */
	InitializeShmemGUCs();

	/*
	 * Now that modules have been loaded, we can process any custom resource
	 * managers specified in the wal_consistency_checking GUC.
	 */
	InitializeWalConsistencyChecking();

	/*
	 * Create shared memory etc.  (Nothing's really "shared" in single-user
	 * mode, but we must have these data structures anyway.)
	 */
	CreateSharedMemoryAndSemaphores();

	/*
	 * Estimate number of openable files.  This must happen after setting up
	 * semaphores, because on some platforms semaphores count as open files.
	 */
	set_max_safe_fds();

	/*
	 * Remember stand-alone backend startup time,roughly at the same point
	 * during startup that postmaster does so.
	 */
	PgStartTime = GetCurrentTimestamp();

	/*
	 * Create a per-backend PGPROC struct in shared memory. We must do this
	 * before we can use LWLocks.
	 */
	InitProcess();

	/*
	 * Now that sufficient infrastructure has been initialized, PostgresMain()
	 * can do the rest.
	 */
	PostgresMain(dbname, username);
}


/* ----------------------------------------------------------------
 * PostgresMain
 *	   postgres main loop -- all backends, interactive or otherwise loop here
 *
 * dbname is the name of the database to connect to, username is the
 * PostgreSQL user name to be used for the session.
 *
 * NB: Single user mode specific setup should go to PostgresSingleUserMain()
 * if reasonably possible.
 * ----------------------------------------------------------------
 */
void
PostgresMain(const char *dbname, const char *username)
{
	sigjmp_buf	local_sigjmp_buf;

	/* these must be volatile to ensure state is preserved across longjmp: */
	volatile bool send_ready_for_query = true;
	volatile bool idle_in_transaction_timeout_enabled = false;
	volatile bool idle_session_timeout_enabled = false;

	Assert(dbname != NULL);
	Assert(username != NULL);

	Assert(GetProcessingMode() == InitProcessing);

	/*
	 * YB: TODO(neil) Once we have our system DB, remove the following code. It
	 * is a hack to help us getting by for now.
	 */
	if (strcmp(dbname, "template0") == 0 || strcmp(dbname, "template1") == 0)
		YbSetConnectedToTemplateDb();

	/*
	 * Set up signal handlers.  (InitPostmasterChild or InitStandaloneProcess
	 * has already set up BlockSig and made that the active signal mask.)
	 *
	 * Note that postmaster blocked all signals before forking child process,
	 * so there is no race condition whereby we might receive a signal before
	 * we have set up the handler.
	 *
	 * Also note: it's best not to use any signals that are SIG_IGNored in the
	 * postmaster.  If such a signal arrives before we are able to change the
	 * handler to non-SIG_IGN, it'll get dropped.  Instead, make a dummy
	 * handler in the postmaster to reserve the signal. (Of course, this isn't
	 * an issue for signals that are locally generated, such as SIGALRM and
	 * SIGPIPE.)
	 */
	if (am_walsender)
		WalSndSignals();
	else
	{
		pqsignal(SIGHUP, SignalHandlerForConfigReload);
		pqsignal(SIGINT, StatementCancelHandler);	/* cancel current query */
		pqsignal(SIGTERM, die); /* cancel current query and exit */

		/*
		 * In a postmaster child backend, replace SignalHandlerForCrashExit
		 * with quickdie, so we can tell the client we're dying.
		 *
		 * In a standalone backend, SIGQUIT can be generated from the keyboard
		 * easily, while SIGTERM cannot, so we make both signals do die()
		 * rather than quickdie().
		 */
		if (IsUnderPostmaster)
			pqsignal(SIGQUIT, quickdie);	/* hard crash time */
		else
			pqsignal(SIGQUIT, die); /* cancel current query and exit */
		InitializeTimeouts();	/* establishes SIGALRM handler */

		/*
		 * Ignore failure to write to frontend. Note: if frontend closes
		 * connection, we will notice it and exit cleanly when control next
		 * returns to outer loop.  This seems safer than forcing exit in the
		 * midst of output during who-knows-what operation...
		 */
		pqsignal(SIGPIPE, PG_SIG_IGN);
		pqsignal(SIGUSR1, procsignal_sigusr1_handler);
		pqsignal(SIGUSR2, PG_SIG_IGN);
		pqsignal(SIGFPE, FloatExceptionHandler);
		pqsignal(SIGSEGV, YbCriticalSignalHandler);
		pqsignal(SIGABRT, YbCriticalSignalHandler);
		/*
		 * Reset some signals that are accepted by postmaster but not by
		 * backend
		 */
		pqsignal(SIGCHLD, PG_SIG_DFL);	/* system() requires this on some
										 * platforms */
	}

	/* Early initialization */
	BaseInit();

	/* We need to allow SIGINT, etc during the initial transaction */
	sigprocmask(SIG_SETMASK, &UnBlockSig, NULL);

	/*
	 * Generate a random cancel key, if this is a backend serving a
	 * connection. InitPostgres() will advertise it in shared memory.
	 */
	Assert(MyCancelKeyLength == 0);
	if (whereToSendOutput == DestRemote)
	{
		int			len;

		len = (MyProcPort == NULL || MyProcPort->proto >= PG_PROTOCOL(3, 2))
			? MAX_CANCEL_KEY_LENGTH : 4;
		if (!pg_strong_random(&MyCancelKey, len))
		{
			ereport(ERROR,
					(errcode(ERRCODE_INTERNAL_ERROR),
					 errmsg("could not generate random cancel key")));
		}
		MyCancelKeyLength = len;
	}

	/*
	 * General initialization.
	 *
	 * NOTE: if you are tempted to add code in this vicinity, consider putting
	 * it inside InitPostgres() instead.  In particular, anything that
	 * involves database access should be there, not here.
	 *
	 * Honor session_preload_libraries if not dealing with a WAL sender.
	 */
	InitPostgres(dbname, InvalidOid,	/* database to connect to */
				 username, InvalidOid,	/* role to connect as */
				 (!am_walsender) ? INIT_PG_LOAD_SESSION_LIBS : 0,
				 NULL);			/* no out_dbname */

	/*
	 * If the PostmasterContext is still around, recycle the space; we don't
	 * need it anymore after InitPostgres completes.
	 * YB note: PostmasterContext is required in case of connections created by
	 * Ysql Connection Manager for `Authentication Passthrough`, so it shouldn't
	 * be deleted in this case.
	 */
	if (PostmasterContext && !YbIsClientYsqlConnMgr())
	{
		MemoryContextDelete(PostmasterContext);
		PostmasterContext = NULL;
	}

	SetProcessingMode(NormalProcessing);

	/*
	 * Now all GUC states are fully set up.  Report them to client if
	 * appropriate.
	 */
	BeginReportingGUCOptions();

	/*
	 * YB: The authentication backend is only responsible for authentication
	 * and sending initial GUC options.
	 */
	if (yb_is_auth_backend)
	{
		/*
		 * Send a dummy READY_FOR_QUERY packet to the connection manager to
		 * indicate that the auth backend is done.
		 */
		ReadyForQuery(whereToSendOutput);

		/*
		 * Reset whereToSendOutput to prevent ereport from attempting
		 * to send any more messages to client.
		 */
		if (whereToSendOutput == DestRemote)
			whereToSendOutput = DestNone;

		proc_exit(0);
	}

	YbReleaseFreeMemoryAfterStartup();

	/*
	 * Also set up handler to log session end; we have to wait till now to be
	 * sure Log_disconnections has its final value.
	 */
	if (IsUnderPostmaster && Log_disconnections)
		on_proc_exit(log_disconnections, 0);

	YbSetupHeapSnapshotProcExit();

	pgstat_report_connect(MyDatabaseId);

	/* Perform initialization specific to a WAL sender process. */
	if (am_walsender)
		InitWalSender();

	/*
	 * Send this backend's cancellation info to the frontend.
	 */
	if (whereToSendOutput == DestRemote)
	{
		StringInfoData buf;

		Assert(MyCancelKeyLength > 0);
		pq_beginmessage(&buf, PqMsg_BackendKeyData);
		pq_sendint32(&buf, (int32) MyProcPid);

		pq_sendbytes(&buf, MyCancelKey, MyCancelKeyLength);
		pq_endmessage(&buf);
		/* Need not flush since ReadyForQuery will do it. */
	}

	/* Welcome banner for standalone case */
	if (whereToSendOutput == DestDebug)
		printf("\nPostgreSQL stand-alone backend %s\n", PG_VERSION);

	/*
	 * Create the memory context we will use in the main loop.
	 *
	 * MessageContext is reset once per iteration of the main loop, ie, upon
	 * completion of processing of each command message from the client.
	 */
	MessageContext = AllocSetContextCreate(TopMemoryContext,
										   "MessageContext",
										   ALLOCSET_DEFAULT_SIZES);

	/*
	 * Create memory context and buffer used for RowDescription messages. As
	 * SendRowDescriptionMessage(), via exec_describe_statement_message(), is
	 * frequently executed for every single statement, we don't want to
	 * allocate a separate buffer every time.
	 */
	row_description_context = AllocSetContextCreate(TopMemoryContext,
													"RowDescriptionContext",
													ALLOCSET_DEFAULT_SIZES);
	MemoryContextSwitchTo(row_description_context);
	initStringInfo(&row_description_buf);
	MemoryContextSwitchTo(TopMemoryContext);

	/* Fire any defined login event triggers, if appropriate */
	EventTriggerOnLogin();

	/*
	 * POSTGRES main processing loop begins here
	 *
	 * If an exception is encountered, processing resumes here so we abort the
	 * current transaction and start a new one.
	 *
	 * You might wonder why this isn't coded as an infinite loop around a
	 * PG_TRY construct.  The reason is that this is the bottom of the
	 * exception stack, and so with PG_TRY there would be no exception handler
	 * in force at all during the CATCH part.  By leaving the outermost setjmp
	 * always active, we have at least some chance of recovering from an error
	 * during error recovery.  (If we get into an infinite loop thereby, it
	 * will soon be stopped by overflow of elog.c's internal state stack.)
	 *
	 * Note that we use sigsetjmp(..., 1), so that this function's signal mask
	 * (to wit, UnBlockSig) will be restored when longjmp'ing to here.  This
	 * is essential in case we longjmp'd out of a signal handler on a platform
	 * where that leaves the signal blocked.  It's not redundant with the
	 * unblock in AbortTransaction() because the latter is only called if we
	 * were inside a transaction.
	 */

	if (sigsetjmp(local_sigjmp_buf, 1) != 0)
	{
		/*
		 * NOTE: if you are tempted to add more code in this if-block,
		 * consider the high probability that it should be in
		 * AbortTransaction() instead.  The only stuff done directly here
		 * should be stuff that is guaranteed to apply *only* for outer-level
		 * error recovery, such as adjusting the FE/BE protocol status.
		 */

		/* Since not using PG_TRY, must reset error stack by hand */
		error_context_stack = NULL;

		/* Prevent interrupts while cleaning up */
		HOLD_INTERRUPTS();

		/*
		 * Forget any pending QueryCancel request, since we're returning to
		 * the idle loop anyway, and cancel any active timeout requests.  (In
		 * future we might want to allow some timeout requests to survive, but
		 * at minimum it'd be necessary to do reschedule_timeouts(), in case
		 * we got here because of a query cancel interrupting the SIGALRM
		 * interrupt handler.)	Note in particular that we must clear the
		 * statement and lock timeout indicators, to prevent any future plain
		 * query cancels from being misreported as timeouts in case we're
		 * forgetting a timeout cancel.
		 */
		disable_all_timeouts(false);	/* do first to avoid race condition */
		QueryCancelPending = false;
		idle_in_transaction_timeout_enabled = false;
		idle_session_timeout_enabled = false;

		/* Not reading from the client anymore. */
		DoingCommandRead = false;

		/* Make sure libpq is in a good state */
		pq_comm_reset();

		/* Report the error to the client and/or server log */
		EmitErrorReport();

		/*
		 * If Valgrind noticed something during the erroneous query, print the
		 * query string, assuming we have one.
		 */
		valgrind_report_error_query(debug_query_string);

		/*
		 * Make sure debug_query_string gets reset before we possibly clobber
		 * the storage it points at.
		 */
		debug_query_string = NULL;

		/*
		 * Abort the current transaction in order to recover.
		 */
		AbortCurrentTransaction();

		if (am_walsender)
			WalSndErrorCleanup();

		PortalErrorCleanup();

		/*
		 * We can't release replication slots inside AbortTransaction() as we
		 * need to be able to start and abort transactions while having a slot
		 * acquired. But we never need to hold them across top level errors,
		 * so releasing here is fine. There also is a before_shmem_exit()
		 * callback ensuring correct cleanup on FATAL errors.
		 */
		if (MyReplicationSlot != NULL)
			ReplicationSlotRelease();

		/* We also want to cleanup temporary slots on error. */
		ReplicationSlotCleanup(false);

		jit_reset_after_error();

		/*
		 * Now return to normal top-level context and clear ErrorContext for
		 * next time.
		 */
		MemoryContextSwitchTo(MessageContext);
		FlushErrorState();

		/*
		 * If we were handling an extended-query-protocol message, initiate
		 * skip till next Sync.  This also causes us not to issue
		 * ReadyForQuery (until we get Sync).
		 */
		if (doing_extended_query_message)
			ignore_till_sync = true;

		/* We don't have a transaction command open anymore */
		xact_started = false;

		/*
		 * If an error occurred while we were reading a message from the
		 * client, we have potentially lost track of where the previous
		 * message ends and the next one begins.  Even though we have
		 * otherwise recovered from the error, we cannot safely read any more
		 * messages from the client, so there isn't much we can do with the
		 * connection anymore.
		 */
		if (pq_is_reading_msg())
			ereport(FATAL,
					(errcode(ERRCODE_PROTOCOL_VIOLATION),
					 errmsg("terminating connection because protocol synchronization was lost")));

		/* Now we can allow interrupts again */
		RESUME_INTERRUPTS();
	}

	/* We can now handle ereport(ERROR) */
	PG_exception_stack = &local_sigjmp_buf;

	if (!ignore_till_sync)
		send_ready_for_query = true;	/* initially, or after error */

	/*
	 * YB: Refresh the session stats accumulated during catalog cache
	 * prefetching.
	 */
	YbRefreshSessionStatsDuringExecution();

	/*
	 * Non-error queries loop here.
	 */

	for (;;)
	{
		int			firstchar;
		StringInfoData input_message;

		/*
		 * At top of loop, reset extended-query-message flag, so that any
		 * errors encountered in "idle" state don't provoke skip.
		 */
		doing_extended_query_message = false;

		/*
		 * For valgrind reporting purposes, the "current query" begins here.
		 */
#ifdef USE_VALGRIND
		old_valgrind_error_count = VALGRIND_COUNT_ERRORS;
#endif

		/*
		 * Release storage left over from prior query cycle, and create a new
		 * query input buffer in the cleared MessageContext.
		 */
		MemoryContextSwitchTo(MessageContext);
		MemoryContextReset(MessageContext);

		initStringInfo(&input_message);

		/*
		 * Also consider releasing our catalog snapshot if any, so that it's
		 * not preventing advance of global xmin while we wait for the client.
		 */
		InvalidateCatalogSnapshotConditionally();

		/*
		 * (1) If we've reached idle state, tell the frontend we're ready for
		 * a new query.
		 *
		 * Note: this includes fflush()'ing the last of the prior output.
		 *
		 * This is also a good time to flush out collected statistics to the
		 * cumulative stats system, and to update the PS stats display.  We
		 * avoid doing those every time through the message loop because it'd
		 * slow down processing of batched messages, and because we don't want
		 * to report uncommitted updates (that confuses autovacuum).  The
		 * notification processor wants a call too, if we are not in a
		 * transaction block.
		 *
		 * Also, if an idle timeout is enabled, start the timer for that.
		 */
		if (send_ready_for_query)
		{
			if (IsAbortedTransactionBlockState())
			{
				set_ps_display("idle in transaction (aborted)");
				pgstat_report_activity(STATE_IDLEINTRANSACTION_ABORTED, NULL);

				/* Start the idle-in-transaction timer */
				if (IdleInTransactionSessionTimeout > 0
					&& (IdleInTransactionSessionTimeout < TransactionTimeout || TransactionTimeout == 0))
				{
					idle_in_transaction_timeout_enabled = true;
					enable_timeout_after(IDLE_IN_TRANSACTION_SESSION_TIMEOUT,
										 IdleInTransactionSessionTimeout);
				}
			}
			else if (IsTransactionOrTransactionBlock())
			{
				set_ps_display("idle in transaction");
				pgstat_report_activity(STATE_IDLEINTRANSACTION, NULL);

				/* Start the idle-in-transaction timer */
				if (IdleInTransactionSessionTimeout > 0
					&& (IdleInTransactionSessionTimeout < TransactionTimeout || TransactionTimeout == 0))
				{
					idle_in_transaction_timeout_enabled = true;
					enable_timeout_after(IDLE_IN_TRANSACTION_SESSION_TIMEOUT,
										 IdleInTransactionSessionTimeout);
				}
			}
			else
			{
				long		stats_timeout;

				if (yb_need_cache_refresh)
					YbRefreshCacheBetweenStatements(YB_CATCACHE_VERSION_UNINITIALIZED,
													true /* is_retry */ );

				/*
				 * Process incoming notifies (including self-notifies), if
				 * any, and send relevant messages to the client.  Doing it
				 * here helps ensure stable behavior in tests: if any notifies
				 * were received during the just-finished transaction, they'll
				 * be seen by the client before ReadyForQuery is.
				 */
				if (notifyInterruptPending)
					ProcessNotifyInterrupt(false);

				/*
				 * Check if we need to report stats. If pgstat_report_stat()
				 * decides it's too soon to flush out pending stats / lock
				 * contention prevented reporting, it'll tell us when we
				 * should try to report stats again (so that stats updates
				 * aren't unduly delayed if the connection goes idle for a
				 * long time). We only enable the timeout if we don't already
				 * have a timeout in progress, because we don't disable the
				 * timeout below. enable_timeout_after() needs to determine
				 * the current timestamp, which can have a negative
				 * performance impact. That's OK because pgstat_report_stat()
				 * won't have us wake up sooner than a prior call.
				 */
				stats_timeout = pgstat_report_stat(false);
				if (stats_timeout > 0)
				{
					if (!get_timeout_active(IDLE_STATS_UPDATE_TIMEOUT))
						enable_timeout_after(IDLE_STATS_UPDATE_TIMEOUT,
											 stats_timeout);
				}
				else
				{
					/* all stats flushed, no need for the timeout */
					if (get_timeout_active(IDLE_STATS_UPDATE_TIMEOUT))
						disable_timeout(IDLE_STATS_UPDATE_TIMEOUT, false);
				}

				set_ps_display("idle");
				pgstat_report_activity(STATE_IDLE, NULL);

				/* Start the idle-session timer */
				if (IdleSessionTimeout > 0)
				{
					idle_session_timeout_enabled = true;
					enable_timeout_after(IDLE_SESSION_TIMEOUT,
										 IdleSessionTimeout);
				}

				if (IsYugaByteEnabled())
					yb_pgstat_set_has_catalog_version(false);
			}

			/* Report any recently-changed GUC options */
			ReportChangedGUCOptions();

			/*
			 * The first time this backend is ready for query, log the
			 * durations of the different components of connection
			 * establishment and setup.
			 */
			if (conn_timing.ready_for_use == TIMESTAMP_MINUS_INFINITY &&
				(log_connections & LOG_CONNECTION_SETUP_DURATIONS) &&
				IsExternalConnectionBackend(MyBackendType))
			{
				uint64		total_duration,
							fork_duration,
							auth_duration;

				conn_timing.ready_for_use = GetCurrentTimestamp();

				total_duration =
					TimestampDifferenceMicroseconds(conn_timing.socket_create,
													conn_timing.ready_for_use);
				fork_duration =
					TimestampDifferenceMicroseconds(conn_timing.fork_start,
													conn_timing.fork_end);
				auth_duration =
					TimestampDifferenceMicroseconds(conn_timing.auth_start,
													conn_timing.auth_end);

				ereport(LOG,
						errmsg("connection ready: setup total=%.3f ms, fork=%.3f ms, authentication=%.3f ms",
							   (double) total_duration / NS_PER_US,
							   (double) fork_duration / NS_PER_US,
							   (double) auth_duration / NS_PER_US));
			}

			/*
			 * YB: The server must respond with a ReadyForQuery message when it's
			 * ready to accept new queries. This is a good place to unset
			 * ASH metadata because here we are sure that the previous request
			 * has been completely processed by the server.
			 */
			if (IsYugaByteEnabled() && yb_enable_ash && MyProc->yb_is_ash_metadata_set)
			{
				YbAshUnsetMetadata();
				MyProc->yb_is_ash_metadata_set = false;
			}

			ReadyForQuery(whereToSendOutput);
			send_ready_for_query = false;

			/*
			 * YB: ReadyForQuery flushed the reply, so the client does not
			 * wait for the release.
			 */
			if (IsYugaByteEnabled())
				YbReleaseTCMallocMemoryAfterStatement();

			yb_refresh_stats_before_exec = true;

			YbToggleSessionStatsTimer(yb_enable_pg_stat_statements_rpc_stats);

			YBCDistTraceClearStack();
		}

		/*
		 * (2) Allow asynchronous signals to be executed immediately if they
		 * come in while we are waiting for client input. (This must be
		 * conditional since we don't want, say, reads on behalf of COPY FROM
		 * STDIN doing the same thing.)
		 */
		DoingCommandRead = true;

		/*
		 * (3) read a command (loop blocks here)
		 */
		firstchar = ReadCommand(&input_message);

		/*
		 * (4) turn off the idle-in-transaction and idle-session timeouts if
		 * active.  We do this before step (5) so that any last-moment timeout
		 * is certain to be detected in step (5).
		 *
		 * At most one of these timeouts will be active, so there's no need to
		 * worry about combining the timeout.c calls into one.
		 */
		if (idle_in_transaction_timeout_enabled)
		{
			disable_timeout(IDLE_IN_TRANSACTION_SESSION_TIMEOUT, false);
			idle_in_transaction_timeout_enabled = false;
		}
		if (idle_session_timeout_enabled)
		{
			disable_timeout(IDLE_SESSION_TIMEOUT, false);
			idle_session_timeout_enabled = false;
		}

		/*
		 * (5) disable async signal conditions again.
		 *
		 * Query cancel is supposed to be a no-op when there is no query in
		 * progress, so if a query cancel arrived while we were idle, just
		 * reset QueryCancelPending. ProcessInterrupts() has that effect when
		 * it's called when DoingCommandRead is set, so check for interrupts
		 * before resetting DoingCommandRead.
		 */
		CHECK_FOR_INTERRUPTS();
		DoingCommandRead = false;

		/*
		 * YB: A single TCP packet from the client might contain a series of messages -
		 * parse, bind, describe, execute and sync. We only want to set the metadata
		 * once during this process.
		 */
		if (IsYugaByteEnabled() && yb_enable_ash && !MyProc->yb_is_ash_metadata_set)
		{
			YbAshSetMetadata();
			MyProc->yb_is_ash_metadata_set = true;
		}

		/*
		 * (6) check for any other interesting events that happened while we
		 * slept.
		 */
		if (ConfigReloadPending)
		{
			ConfigReloadPending = false;

			/*
			 * YB: Check whether this is a Conn Mgr "Control Backend", as
			 * control backends need to update their SIGHUP LCVs in tandem with
			 * the postmaster process (for this, they need to be identified as
			 * control backends before calling `ProcessConfigFile`).
			 * We don't care about the actual GUC setting changed or its value
			 * as these will be correctly set on transactional backends with
			 * matching Logical Client Version
			 * (Final LCV = catalog_table_LCV + SIGHUP_LCV).
			 */

			ProcessConfigFile(PGC_SIGHUP);

			if (YbIsAuthPassthroughControlBackend())
			{
				/*
				 * YB: Unlike regular backends, which authenticate exactly once
				 * right after fork, the Auth Passthrough control backend
				 * re-authenticates every logical client over its lifetime. It
				 * must therefore pick up pg_hba.conf / pg_ident.conf changes on
				 * SIGHUP the same way the postmaster does; otherwise it keeps
				 * using the stale rules inherited at fork time. Failures are
				 * logged and the old rules retained (non-fatal) so a malformed
				 * file does not tear down the pooler's control backend.
				 */
				if (!load_hba(NULL /* yb_validate_conf_file */ ))
					ereport(LOG,
					/* translator: %s is a configuration file */
							(errmsg("%s was not reloaded", "pg_hba.conf")));

				if (!load_ident(NULL, NULL /* yb_validate_conf_file */ ))
					ereport(LOG,
							(errmsg("%s was not reloaded", "pg_ident.conf")));

				if (yb_conn_mgr_sighup_had_backend_guc_change)
				{
					yb_conn_mgr_sighup_logical_client_version++;
					yb_conn_mgr_sighup_had_backend_guc_change = false;
				}
			}
		}

		/*
		 * (7) process the command.  But ignore it if we're skipping till
		 * Sync.
		 */
		if (ignore_till_sync && firstchar != EOF)
			continue;

		if (IsYugaByteEnabled())
		{
			yb_pgstat_set_has_catalog_version(true);
			/*
			 * TODO: Pg doesn't reset the catalog snapshot at the start of each new query. Remove this
			 * call in YSQL too when we have object locking enabled.
			 */
			YbInvalidateCatalogSnapshot();
			/* Before the catalog version check; see yb_origination_time. */
			if (!IsTransactionOrTransactionBlock())
				YbRefreshOriginationTime();
			YBCheckSharedCatalogCacheVersion();
			YBCRefreshClusterReplicationInfo();
			yb_run_with_explain_analyze = false;
			if (IsYsqlUpgrade &&
				yb_catalog_version_type != CATALOG_VERSION_CATALOG_TABLE)
				yb_catalog_version_type = CATALOG_VERSION_UNSET;
			yb_is_multi_statement_query = false;
			/* New Query => Did not sent any data for the current query. */
			YBMarkDataNotSentForCurrQuery();
			/* Unclamp uncertainty window at the start of each new query. */
			YBCPgSetClampUncertaintyWindow(false);
		}

		switch (firstchar)
		{
			case PqMsg_Query:
				{
					const char *query_string;

					/*
					 * YB: Send YbQueryAck packet to ConnMgr so it can keep
					 * track of unnamed prepared statement deallocation
					 */
					if (YbIsClientYsqlConnMgr() && whereToSendOutput == DestRemote)
						pq_putemptymessage('8');

					/* Set statement_timestamp() */
					SetCurrentStatementStartTimestamp();

					query_string = pq_getmsgstring(&input_message);
					pq_getmsgend(&input_message);
					MemoryContext yb_oldcontext = CurrentMemoryContext;

					/* YB: attempt transparent retry on error */
					PG_TRY();
					{
						if (am_walsender)
						{
							if (!exec_replication_command(query_string))
								yb_exec_simple_query(query_string,
													 yb_oldcontext);
						}
						else
							yb_exec_simple_query(query_string, yb_oldcontext);
					}
					PG_CATCH();
					{
						/* Get error data */
						ErrorData  *edata;
						MemoryContext errorcontext = MemoryContextSwitchTo(yb_oldcontext);

						edata = CopyErrorData();

						bool		need_retry = false;

						YBPrepareCacheRefreshIfNeeded(edata,
													  yb_check_retry_allowed(query_string),
													  yb_is_dml_command(query_string),
													  &need_retry);

						if (need_retry)
						{
							PG_TRY();
							{
								if (!am_walsender || !exec_replication_command(query_string))
								{
									if (yb_debug_log_internal_restarts)
									{
										yb_report_cache_version_restart(query_string, edata);
									}
									/*
									 * Free edata before restarting, in other branches
									 * the memory context will get reset after anyway.
									 */
									FreeErrorData(edata);
									yb_exec_simple_query(query_string,
														 yb_oldcontext);
								}
							}
							PG_CATCH();
							{
								errorcontext = MemoryContextSwitchTo(yb_oldcontext);
								edata = CopyErrorData();
								MemoryContextSwitchTo(errorcontext);
								ThrowErrorData(edata);
							}
							PG_END_TRY();
						}
						else
						{
							MemoryContextSwitchTo(errorcontext);
							ThrowErrorData(edata);
						}
					}			/* YB */
					PG_END_TRY();

					valgrind_report_error_query(query_string);

					send_ready_for_query = true;
				}
				break;

			case YbConnMgr_Parse:
				if (!YbIsClientYsqlConnMgr())
					ereport(FATAL,
							(errcode(ERRCODE_PROTOCOL_VIOLATION),
							 errmsg("invalid frontend message type %d",
									firstchar)));
				pg_fallthrough;
			case PqMsg_Parse:
				{
					const char *stmt_name;
					const char *query_string;
					int			numParams;
					Oid		   *paramTypes = NULL;

					/* YB: Extra info passed in YbParse packet */
					int			yb_parse_type = -1;
					const char *yb_echo = NULL;
					int			yb_echo_len = 0;

					forbidden_in_wal_sender(firstchar);

					/* Set statement_timestamp() */
					SetCurrentStatementStartTimestamp();

					/* YB: Get info from YbParse packet */
					if (firstchar == YbConnMgr_Parse)
					{
						yb_parse_type = pq_getmsgbyte(&input_message);
						yb_echo = input_message.data;
						yb_echo_len = input_message.len;
					}
					else if (YbIsClientYsqlConnMgr())
						ereport(FATAL,
								(errcode(ERRCODE_PROTOCOL_VIOLATION),
								 errmsg("invalid frontend message type %d",
										firstchar)));

					/* YB: The stmt_name is read here for both 'p' and 'P'. */
					stmt_name = pq_getmsgstring(&input_message);

					/*
					 * YB: Force and Redeploy parse types don't throw an error
					 * if prepared statement already exists. Also, ForceParse
					 * will also drop the prepared statement if invalid
					 */
					if (stmt_name[0] != '\0' &&
						(yb_parse_type == YB_PARSE_FORCE ||
						 yb_parse_type == YB_PARSE_REDEPLOY))
					{
						if (yb_parse_type == YB_PARSE_FORCE)
						{
							yb_start_xact_command_internal(false /* yb_skip_read_committed_internal_savepoint */ );
							YbDropProtoPrepStmtIfInvalid(FetchPreparedStatement(stmt_name, false));
						}

						if (FetchPreparedStatement(stmt_name, false) != NULL)
						{
							if (whereToSendOutput == DestRemote)
								yb_send_yb_parse_complete(yb_echo, yb_echo_len);
							break;
						}
						elog(DEBUG1, "prepared statement \"%s\" does not exist, creating it",
							 stmt_name);
					}

					query_string = pq_getmsgstring(&input_message);
					numParams = pq_getmsgint(&input_message, 2);
					if (numParams > 0)
					{
						paramTypes = palloc_array(Oid, numParams);
						for (int i = 0; i < numParams; i++)
							paramTypes[i] = pq_getmsgint(&input_message, 4);
					}
					/*
					 * YB: Discard orig_name sent by ConnMgr in YbParse packet.
					 * This is echo'd back to ConnMgr through yb_echo
					 */
					if (firstchar == YbConnMgr_Parse)
						(void) pq_getmsgstring(&input_message);
					pq_getmsgend(&input_message);

					MemoryContext yb_oldcontext = CurrentMemoryContext;

					PG_TRY();
					{
						exec_parse_message(query_string, stmt_name,
										   paramTypes, numParams,
										   whereToSendOutput,
										   yb_echo, yb_echo_len);
					}
					PG_CATCH();
					{
						/* Get error data */
						ErrorData  *edata;
						MemoryContext errorcontext = MemoryContextSwitchTo(yb_oldcontext);

						/*
						 * YB: Tell ConnMgr before anything below can throw
						 * again: yb_is_dml_command() re-parses query_string,
						 * so a syntax error would be raised a second time and
						 * skip the rest of this block.
						 */
						if (YbIsClientYsqlConnMgr() &&
							whereToSendOutput == DestRemote &&
							yb_echo != NULL && stmt_name[0] == '\0')
						{
							StringInfoData yb_buf;

							pq_beginmessage(&yb_buf, '6');
							pq_sendbyte(&yb_buf, YB_UNNAMED_PARSE_FAILED);
							pq_sendbytes(&yb_buf, yb_echo + 1, yb_echo_len - 1);
							pq_endmessage(&yb_buf);
							pq_flush();
						}

						edata = CopyErrorData();

						/*
						 * TODO Cannot retry parse statements yet (without
						 * aborting the followup bind/execute.
						 */
						bool		need_retry = false;

						YBPrepareCacheRefreshIfNeeded(edata,
													  false /* consider_retry */ ,
													  yb_is_dml_command(query_string),
													  &need_retry);
						MemoryContextSwitchTo(errorcontext);
						ThrowErrorData(edata);

					}
					PG_END_TRY();

					valgrind_report_error_query(query_string);
				}
				break;

			case PqMsg_Bind:
				forbidden_in_wal_sender(firstchar);

				/* Set statement_timestamp() */
				SetCurrentStatementStartTimestamp();

				/*
				 * this message is complex enough that it seems best to put
				 * the field extraction out-of-line
				 */
				exec_bind_message(&input_message);

				/* exec_bind_message does valgrind_report_error_query */
				break;

			case PqMsg_Execute:
				{
					const char *portal_name;
					int			max_rows;

					forbidden_in_wal_sender(firstchar);

					/* Set statement_timestamp() */
					SetCurrentStatementStartTimestamp();

					portal_name = pq_getmsgstring(&input_message);
					max_rows = pq_getmsgint(&input_message, 4);
					pq_getmsgend(&input_message);

					MemoryContext oldcontext = CurrentMemoryContext;
					const YBQueryRetryData *retry_data = yb_collect_portal_restart_data(portal_name);

					PG_TRY();
					{
						yb_exec_execute_message(max_rows, retry_data,
												oldcontext);
					}
					PG_CATCH();
					{
						/*
						 * Get error data. Original error will be thrown in 2 cases:
						 * - query can't be restarted transparently
						 * - original error is "schema version mismatch for table"
						 *   and restarting will raise an error (workaround for #6982)
						 */
						MemoryContext errorcontext = MemoryContextSwitchTo(oldcontext);
						ErrorData  *edata = CopyErrorData();

						/*
						 * The portal recreation logic is restored to the pre-#2216 state
						 * (it was reworked in #4254).
						 */
						Portal		old_portal = GetPortalByName(portal_name);

						/*
						 * TODO Do not support retrying for prepared statements
						 * yet. (i.e. if portal is named or has params).
						 */
						bool		can_retry = (IsYugaByteEnabled() &&
												 old_portal &&
												 portal_name[0] == '\0' &&
												 !old_portal->portalParams &&
												 yb_check_retry_allowed(retry_data->query.query_string));


						/* Stuff we might need for retrying below */
						char	   *query_string = NULL;
						int			nformats = 0;
						int16	   *formats = NULL;

						if (can_retry)
						{
							/*
							 * Copy the data needed to retry before transaction
							 * abort cleans it up.
							 */
							query_string = pstrdup(retry_data->query.query_string);

							if (old_portal->formats)
							{
								nformats = old_portal->tupDesc->natts;
								formats = (int16 *) palloc(nformats * sizeof(int16));
								memcpy(formats,
									   old_portal->formats,
									   nformats * sizeof(int16));
							}
						}

						bool		need_retry = false;

						/*
						 * Execute may have been partially applied so need to
						 * cleanup (and restart) the transaction.
						 */
						YBPrepareCacheRefreshIfNeeded(edata, can_retry,
													  yb_is_dml_command(query_string),
													  &need_retry);

						if (need_retry && can_retry)
						{
							PG_TRY();
							{
								if (yb_debug_log_internal_restarts)
								{
									yb_report_cache_version_restart(query_string, edata);
								}
								FreeErrorData(edata);
								/*
								 * 1. Redo Parse: Create Cached stmt (no
								 * output)
								 */
								exec_parse_message(query_string,
												   portal_name,
												   NULL /* param_types */ ,
												   0 /* num_params */ ,
												   DestNone,
												   NULL /* yb_echo */ ,
												   0 /* yb_echo_len */ );

								/* 2. Redo the Bind step */
								Portal		portal;

								/* Create portal */
								portal = CreatePortal(portal_name, true, true);

								/* Set portal data */
								MemoryContext oldContext;

								oldContext =
									MemoryContextSwitchTo(portal->portalContext);
								char	   *stmt_name;

								if (portal_name[0])
									stmt_name = pstrdup(portal_name);
								else
									stmt_name = NULL;
								query_string = pstrdup(query_string);

								/* TODO params are none for now (see above) */
								ParamListInfo params = NULL;

								MemoryContextSwitchTo(oldContext);

								CachedPlan *cplan = GetCachedPlan(unnamed_stmt_psrc,
																  params,
																  false,
																  NULL);

								PortalDefineQuery(portal,
												  stmt_name,
												  query_string,
												  unnamed_stmt_psrc->commandTag,
												  cplan->stmt_list,
												  cplan);

								/* Start portal */
								PortalStart(portal, params, 0, InvalidSnapshot);
								/* Set the output format */
								PortalSetResultFormat(portal, nformats, formats);

								/* Now ready to retry the execute step. */
								yb_exec_execute_message(max_rows,
														retry_data,
														CurrentMemoryContext);
							}
							PG_CATCH();
							{
								errorcontext = MemoryContextSwitchTo(oldcontext);
								edata = CopyErrorData();
								MemoryContextSwitchTo(errorcontext);
								ThrowErrorData(edata);
							}
							PG_END_TRY();
						}
						else
						{
							MemoryContextSwitchTo(errorcontext);
							ThrowErrorData(edata);
						}
					}
					PG_END_TRY();

					/* yb_exec_execute_message does valgrind_report_error_query */
				}
				break;

			case PqMsg_FunctionCall:
				forbidden_in_wal_sender(firstchar);

				/* Set statement_timestamp() */
				SetCurrentStatementStartTimestamp();

				/* Report query to various monitoring facilities. */
				pgstat_report_activity(STATE_FASTPATH, NULL);
				set_ps_display("<FASTPATH>");

				/* start an xact for this function invocation */
				start_xact_command();

				/*
				 * Note: we may at this point be inside an aborted
				 * transaction.  We can't throw error for that until we've
				 * finished reading the function-call message, so
				 * HandleFunctionRequest() must check for it after doing so.
				 * Be careful not to do anything that assumes we're inside a
				 * valid transaction here.
				 */

				/* switch back to message context */
				MemoryContextSwitchTo(MessageContext);

				HandleFunctionRequest(&input_message);

				/* commit the function-invocation transaction */
				finish_xact_command();

				valgrind_report_error_query("fastpath function call");

				send_ready_for_query = true;
				break;

			case PqMsg_Close:
				{
					int			close_type;
					const char *close_target;
					bool		yb_skip_close_complete = false;

					yb_maybe_start_trace_root_span(debug_query_string, false, NULL, false);
					YB_DIST_TRACE_START_SPAN("ext.close");

					forbidden_in_wal_sender(firstchar);

					close_type = pq_getmsgbyte(&input_message);
					close_target = pq_getmsgstring(&input_message);
					pq_getmsgend(&input_message);

					switch (close_type)
					{
						case 'S':
							if (close_target[0] != '\0')
								DropPreparedStatement(close_target, false);
							else
							{
								/* special-case the unnamed statement */
								drop_unnamed_stmt();
							}
							break;
						case 'P':
							{
								Portal		portal;

								portal = GetPortalByName(close_target);
								if (PortalIsValid(portal))
									PortalDrop(portal, false);
							}
							break;
						case 's':
							{
								if (YbIsClientYsqlConnMgr())
									break;	/* YB: No-op only return CloseComplete. */
								yb_switch_fallthrough();
							}
						case 'F':
							/* YB: ForceClose, used by ConnMgr only */
							if (YbIsClientYsqlConnMgr())
							{
								if (close_target[0] == '\0')
									ereport(ERROR,
											(errcode(ERRCODE_PROTOCOL_VIOLATION),
											 errmsg("ForceClose of unnamed prep statement is not supported")));

								/*
								 * YB: Force Close does not access catalog cache and hence starting
								 * a transaction is not required here.
								 */
								YbForceDropPreparedStatement(FetchPreparedStatement(close_target, false));

								yb_skip_close_complete = true;
								break;
							}
							yb_switch_fallthrough();
						default:
							ereport(ERROR,
									(errcode(ERRCODE_PROTOCOL_VIOLATION),
									 errmsg("invalid CLOSE message subtype %d",
											close_type)));
							break;
					}

					/*
					 * YB: Close complete needs to be skipped for ForceClose
					 * sent by ConnMgr
					 */
					if (yb_skip_close_complete)
						break;

					if (whereToSendOutput == DestRemote)
						pq_putemptymessage(PqMsg_CloseComplete);

					valgrind_report_error_query("CLOSE message");

					YB_DIST_TRACE_END_SPAN(); /* ext.close */
				}
				break;

			case PqMsg_Describe:
				{
					int			describe_type;
					const char *describe_target;

					forbidden_in_wal_sender(firstchar);

					/* Set statement_timestamp() (needed for xact) */
					SetCurrentStatementStartTimestamp();

					yb_maybe_start_trace_root_span(debug_query_string, false, NULL, false);
					YB_DIST_TRACE_START_SPAN("ext.describe");

					describe_type = pq_getmsgbyte(&input_message);
					describe_target = pq_getmsgstring(&input_message);
					pq_getmsgend(&input_message);

					switch (describe_type)
					{
						case 'S':
							exec_describe_statement_message(describe_target);
							break;
						case 'P':
							exec_describe_portal_message(describe_target);
							break;
						default:
							ereport(ERROR,
									(errcode(ERRCODE_PROTOCOL_VIOLATION),
									 errmsg("invalid DESCRIBE message subtype %d",
											describe_type)));
							break;
					}

					valgrind_report_error_query("DESCRIBE message");

					YB_DIST_TRACE_END_SPAN(); /* ext.describe */
				}
				break;

			case PqMsg_Flush:
				yb_maybe_start_trace_root_span(debug_query_string, false, NULL, false);
				YB_DIST_TRACE_START_SPAN("ext.flush");


				pq_getmsgend(&input_message);
				if (whereToSendOutput == DestRemote)
					pq_flush();

				YB_DIST_TRACE_END_SPAN(); /* ext.flush */
				break;

			case PqMsg_Sync:
				yb_maybe_start_trace_root_span(debug_query_string, false, NULL, false);
				YB_DIST_TRACE_START_SPAN("ext.sync");
				/* YB: a Parse or Bind that failed before Execute left a capture behind. */
				yb_xact_snapshot_captured = false;


				/*
				 * YB: TODO(kramanathan): Display commit stats for the extended
				 * query protocol. (#28409)
				 */
				pq_getmsgend(&input_message);

				/*
				 * YB: On Sync, tell conn mgr (YB_BE_SYNC_ACK 'Y') so it can
				 * reconcile outstanding parse / prep-stmt bookkeeping at this
				 * boundary (before finish_xact_command output). Conn mgr only.
				 */
				if (YbIsClientYsqlConnMgr() &&
					whereToSendOutput == DestRemote)
				{
					pq_putemptymessage('Y');
					pq_flush();
				}

				/*
				 * If pipelining was used, we may be in an implicit
				 * transaction block. Close it before calling
				 * finish_xact_command.
				 */
				EndImplicitTransactionBlock();

				MemoryContext yb_oldcontext = CurrentMemoryContext;

				/* YB: substitute with YB errcode on failure */
				PG_TRY();
				{
					finish_xact_command();
				}
				PG_CATCH();
				{
					MemoryContext errorcontext = MemoryContextSwitchTo(yb_oldcontext);
					ErrorData  *edata = CopyErrorData();

					MemoryContextSwitchTo(errorcontext);
					ThrowErrorData(edata);
				}
				PG_END_TRY();
				valgrind_report_error_query("SYNC message");
				/*
				 * Fetch the updated session execution stats at the end of each query, so
				 * that stats don't accumulate across queries. The stats collected here
				 * typically correspond to completed flushes, reads associated with triggers
				 * etc. This is put here for the extended query protocol where the last
				 * packet is 'S'.
				 */
				YbRefreshSessionStatsDuringExecution();

				send_ready_for_query = true;

				YB_DIST_TRACE_END_SPAN(); /* ext.sync */
				YB_DIST_TRACE_END_SPAN(); /* root query span */
				break;

				/*
				 * PqMsg_Terminate means that the frontend is closing down the
				 * socket. EOF means unexpected loss of frontend connection.
				 * Either way, perform normal shutdown.
				 */
			case EOF:

				/* for the cumulative statistics system */
				pgStatSessionEndCause = DISCONNECT_CLIENT_EOF;

				pg_fallthrough;

			case PqMsg_Terminate:

				/*
				 * Reset whereToSendOutput to prevent ereport from attempting
				 * to send any more messages to client.
				 */
				if (whereToSendOutput == DestRemote)
					whereToSendOutput = DestNone;

				/*
				 * NOTE: if you are tempted to add more code here, DON'T!
				 * Whatever you had in mind to do should be set up as an
				 * on_proc_exit or on_shmem_exit callback, instead. Otherwise
				 * it will fail to be called during other backend-shutdown
				 * scenarios.
				 */
				proc_exit(0);

			case PqMsg_CopyData:
			case PqMsg_CopyDone:
			case PqMsg_CopyFail:

				/*
				 * Accept but ignore these messages, per protocol spec; we
				 * probably got here because a COPY failed, and the frontend
				 * is still sending data.
				 */
				break;

			case YbConnMgr_AuthPassthroughRequest:
				/*
				 * YB: Auth Passthrough Request.
				 * We should have a `startup packet` sent from Connection
				 * manager queued up to be read in the socket buffer as well.
				 * This is to mimic normal startup in order to allow reusing as
				 * much of the original authentication code path as possible.
				 * Authentication wire protocol after this should look exactly
				 * like normal authentication, barring the values/existence of
				 * certain fields in the startup (and subsequent) packets. The
				 * packet types themselves should match the regular pg startup
				 * wire protocol.
				 * Only "Control Backends" are supposed to receive 'A'
				 * authentication request packets (in the Auth Passthrough mode
				 * of Conn Mgr). Conversely, 'A' packets are supposed to be
				 * handled by control backends only.
				 */
				if (YbIsClientYsqlConnMgr() && YbIsAuthPassthroughControlBackend())
				{
					MyProcPort->yb_is_auth_passthrough_req = true;
					MyProcPort->yb_has_auth_passthrough_finished = false;
					MyProcPort->yb_forwarded_cert_parse_failed = false;
					MyProcPort->yb_logical_conn_server_cert_hash_len = 0;

					uint64_t	shared_catalog_version;

					HandleYBStatus(YBCGetSharedCatalogVersion(&shared_catalog_version));

					/*
					 * With yb_read_time set, YbRunWithPrefetcher would bypass
					 * the response cache and read each table at yb_read_time,
					 * so skip the prefetch and use the standard catalog
					 * lookups, as when the response cache is not used for
					 * auth.
					 */
					bool		use_response_cache =
						yb_read_time == 0 &&
						YbUseTserverResponseCacheForAuth(shared_catalog_version);

					int			prefetch_lifetime_ms =
						*YBCGetGFlags()->pg_cache_response_trust_auth_lifetime_limit_ms;
					bool		prefetch_expired =
						TimestampDifferenceExceeds(yb_auth_cat_table_prefetch_time,
												   GetCurrentTimestamp(),
												   prefetch_lifetime_ms);

					/*
					 * A previous auth on this control backend may have left
					 * its prefetcher started.  Reuse its entries only while
					 * template1's shared catalog version, which keys the
					 * response cache entry they came from (see
					 * YbRunWithPrefetcher), is unchanged, and for at most
					 * pg_cache_response_trust_auth_lifetime_limit_ms, the
					 * tserver's lifetime for that entry.  The top-of-loop
					 * version check usually stops the prefetcher first, but
					 * can miss a bump after a full refresh takes master's
					 * version ahead of shared memory.  ALTER DATABASE (other
					 * than RENAME and OWNER TO), and any shared catalog DDL
					 * with ysql_disable_global_impact_ddl_statements, change
					 * prefetched rows without bumping template1's version, so
					 * such a change can take up to about twice the limit to be
					 * seen: the entry may already be nearly the limit old when
					 * prefetched, and is then reused for up to the limit.
					 * Rows already in this backend's catalog caches stay until
					 * its next cache refresh either way.
					 *
					 * YbRunWithPrefetcher reads the version again, so the
					 * entries may be pinned to a newer version than the one
					 * recorded below; the next auth then just prefetches
					 * again.
					 */
					bool		reuse_prefetched_auth_catalog_tables =
						use_response_cache &&
						YBCIsSysTablePrefetchingStarted() &&
						yb_auth_cat_table_prefetch_shared_version == shared_catalog_version &&
						!prefetch_expired;

					if (!reuse_prefetched_auth_catalog_tables)
						YBStopAuthPrefetcher();

					if (!YBCIsSysTablePrefetchingStarted() && use_response_cache)
					{
						/*
						 * Use catalog table entries from the Tserver's response
						 * cache to avoid forwarding an RPC to master for each
						 * catalog table read.
						 * YbPrefetchRequiredData registers (among others)
						 * pg_authid, pg_database, pg_db_role_setting and
						 * pg_yb_logical_client_version catalog tables for
						 * prefetching.
						 * Only "prefetch registered" catalog tables are read
						 * from the Tserver's response cache when prefetching is
						 * started.
						 */
						elog(LOG,
							 "YB auth passthrough: prefetching catalogs at "
							 "shared catalog version %" PRIu64,
							 shared_catalog_version);
						TimestampTz prefetch_time = GetCurrentTimestamp();

						start_xact_command();
						YbPrefetchRequiredData(false);
						finish_xact_command();
						yb_auth_cat_table_prefetch_shared_version = shared_catalog_version;
						yb_auth_cat_table_prefetch_time = prefetch_time;
					}
					else if (reuse_prefetched_auth_catalog_tables)
						elog(DEBUG1,
							 "YB auth passthrough: reusing prefetched auth catalog "
							 "tables at shared catalog version %" PRIu64,
							 shared_catalog_version);

					/* Store a copy of the old context */
					char	   *db_name = MyProcPort->database_name;
					char	   *user_name = MyProcPort->user_name;
					char	   *host = MyProcPort->remote_host;
					const char *authn_id = MyClientConnectionInfo.authn_id;
					sa_family_t conn_type = MyProcPort->raddr.addr.ss_family;
					int			conn_salen = MyProcPort->raddr.salen;
					List	   *guc_options = MyProcPort->guc_options;
					char	   *cmdline_options = MyProcPort->cmdline_options;
					char	   *app_name = MyProcPort->application_name;
					char	   *hostname = MyProcPort->remote_hostname;
					int			hostname_resolv =
						MyProcPort->remote_hostname_resolv;
					int			hostname_errcode =
						MyProcPort->remote_hostname_errcode;

					/*
					 * Clear guc_options sent in startup packet for
					 * control_connection_client/db
					 */
					MyProcPort->guc_options = NIL;
					MyProcPort->cmdline_options = NULL;

					/*
					 * This will be set when authenticating and needs to be
					 * NULL before that
					 */
					MyClientConnectionInfo.authn_id = NULL;

					/*
					 * The startup packet sets application_name only if the
					 * client sent one, and check_hostname() caches the
					 * client's reverse-resolved name and its verdict.  Both
					 * names are allocated in the transaction context below.
					 * Clear them so that each client is logged with its own
					 * application_name and its hostname-based pg_hba rules
					 * are evaluated against its own address, not a previous
					 * client's freed values.
					 */
					MyProcPort->application_name = NULL;
					MyProcPort->remote_hostname = NULL;
					MyProcPort->remote_hostname_resolv = 0;
					MyProcPort->remote_hostname_errcode = 0;
#ifdef USE_SSL
					/*
					 * YB: Reset the TLS connection state of the logical connection.
					 * This is to avoid the certificate of the previous client getting used
					 * by the next client if it throws an error during authentication.
					 */
					be_tls_close(MyProcPort);
#endif
					/*
					 * HARD Code connection type between client and
					 * ysql_conn_mgr to AF_INET (only supported) for
					 * authentication. Also set salen: as physical
					 * connection is a AF_UNIX, also salen is set for
					 * ipv4 address.
					 */
					MyProcPort->raddr.addr.ss_family = AF_INET;
					MyProcPort->raddr.salen = sizeof(struct sockaddr_in);

					/* Update the `remote_host` */
					struct sockaddr_in *ip_address_1;

					ip_address_1 =
						(struct sockaddr_in *) (&MyProcPort->raddr.addr);
					inet_pton(AF_INET, MyProcPort->remote_host,
							  &(ip_address_1->sin_addr));

					/* Start authentication */
					{
						int			rc;

						start_xact_command();
						/*
						 * Parse input to populate MyProcPort with new client
						 * context. Also parse GUC vars. We pass true for the
						 * ssl_done and gss_done args as this negotiation
						 * between conn mgr and the control backend is already
						 * done during control backend startup.
						 */
						rc = YbProcessStartupPacket(MyProcPort,
													true /* ssl_done */ ,
													true /* gss_done */ );
						/*
						 * YB: Unlike auth failure (WARNING, keep alive), a
						 * startup-packet STATUS_ERROR leaves the wire
						 * desynced. Kill this control backend and don't send
						 * any message to client, read ProcessStartupPacket
						 * description. It has already logged the reason.
						 */
						if (rc != STATUS_OK)
						{
							if (whereToSendOutput == DestRemote)
								whereToSendOutput = DestNone;
							proc_exit(0);
						}

						YbLogAuthPassthroughConnReceived(MyProcPort);

						/*
						 * Set up a timeout in case a buggy or malicious client
						 * fails to respond during authentication.  Since we're
						 * inside a transaction and might do database access, we
						 * have to use the statement_timeout infrastructure.
						 */
						enable_timeout_after(STATEMENT_TIMEOUT,
											 AuthenticationTimeout * 1000);

						YbResetAuthPassthroughConnectionWarnings();

						/*
						 * YB: The startup packet may already have failed this
						 * logical connection (a reserved top-level parameter
						 * or a missing end marker).
						 */
						if (!MyProcPort->yb_has_auth_passthrough_finished)
							ClientAuthentication(MyProcPort);

						/*
						 * Done with authentication.  Disable the timeout, and
						 * log if needed.
						 */
						disable_timeout(STATEMENT_TIMEOUT, false);

						/*
						 * Skip these steps if authentication failed. Normally,
						 * the backend would just close by passing an ERROR
						 * level log to ereport, but we pass a WARNING level log
						 * instead, to avoid closing the control backend. Thus,
						 * the subsequent steps need to be manually skipped.
						 */
						if (!MyProcPort->yb_has_auth_passthrough_finished)
						{
							YbLogAuthPassthroughConnAuthenticated(MyProcPort);
							YbAuthPassthroughSetupLogicalClient();
						}

						MyProcPort->yb_has_auth_passthrough_finished = true;
						yb_abort_xact_command();
					}

					/*
					 * NOTE: We don't need to free previous
					 * MyProcPort fields since they should be allocated in the
					 * transaction MemoryContext which has been free'd now
					 */

#ifdef USE_SSL

					/*
					 * Drop the certificate of the client that just
					 * authenticated. This control backend is reused for the
					 * next client, and its own connection to the conn mgr is an
					 * unauthenticated unix socket with no certificate of its
					 * own, so leaving this set would let one client's identity
					 * be seen while authenticating another.
					 */
					be_tls_close(MyProcPort);
#endif

					/* Place back the old context */
					MyProcPort->yb_is_auth_passthrough_req = false;
					MyProcPort->yb_has_auth_passthrough_finished = false;
					MyProcPort->yb_is_ssl_enabled_in_logical_conn = false;
					MyProcPort->yb_forwarded_cert_parse_failed = false;
					MyProcPort->yb_logical_conn_server_cert_hash_len = 0;
					MyProcPort->user_name = user_name;
					MyProcPort->database_name = db_name;
					MyProcPort->remote_host = host;
					MyProcPort->raddr.addr.ss_family = conn_type;
					MyProcPort->raddr.salen = conn_salen;
					MyProcPort->guc_options = guc_options;
					MyProcPort->cmdline_options = cmdline_options;
					MyProcPort->application_name = app_name;
					MyProcPort->remote_hostname = hostname;
					MyProcPort->remote_hostname_resolv = hostname_resolv;
					MyProcPort->remote_hostname_errcode = hostname_errcode;
					inet_pton(AF_INET, MyProcPort->remote_host,
							  &(ip_address_1->sin_addr));

					MyClientConnectionInfo.authn_id = authn_id;

					send_ready_for_query = true;
				}
				else
				{
					ereport(FATAL,
							(errcode(ERRCODE_PROTOCOL_VIOLATION),
							 errmsg("invalid frontend message type %d",
									firstchar)));
				}
				break;

			case YbConnMgr_SetSessionParameter:
				if (YbIsClientYsqlConnMgr())
				{
					start_xact_command();
					YbHandleSetSessionParam(pq_getmsgint(&input_message, 4));
					int			new_shmem_key = yb_logical_client_shmem_key;

					finish_xact_command();

					/*
					 * finish_xact_command() resets the
					 * yb_logical_client_shmem_key value.
					 */
					if (new_shmem_key > 0)
						yb_logical_client_shmem_key = new_shmem_key;

					send_ready_for_query = true;
				}
				else
				{
					ereport(FATAL,
							(errcode(ERRCODE_PROTOCOL_VIOLATION),
							 errmsg("invalid frontend message type %d",
									firstchar)));
				}
				break;

			case YbConnMgr_GucState:
				if (YbIsClientYsqlConnMgr())
				{
					int			subtype = pq_getmsgbyte(&input_message);
					const char *data = input_message.data + input_message.cursor;
					int			len = input_message.len - input_message.cursor;

					start_xact_command();
					if (subtype == 'D')
						YbSetYsqlConnMgrGucDefaults(data, len);
					else if (subtype == 'S')
						YbSetYsqlConnMgrSessionState(data, len);
					else
						ereport(FATAL,
								(errcode(ERRCODE_PROTOCOL_VIOLATION),
								 errmsg("invalid ConnMgr session state message subtype %d",
										subtype)));
					finish_xact_command();
					send_ready_for_query = true;
				}
				else
				{
					ereport(FATAL,
							(errcode(ERRCODE_PROTOCOL_VIOLATION),
							 errmsg("invalid frontend message type %d",
									firstchar)));
				}
				break;

			case YbConnMgr_ResetGucDefaults:
				if (YbIsClientYsqlConnMgr())
				{
					start_xact_command();
					YbResetYsqlConnMgrGucDefaults();
					finish_xact_command();
					send_ready_for_query = true;
				}
				else
				{
					ereport(FATAL,
							(errcode(ERRCODE_PROTOCOL_VIOLATION),
							 errmsg("invalid frontend message type %d",
									firstchar)));
				}
				break;

			case YbConnMgr_ThrowError:
				{
					/*
					 * This packet is used by ConnMgr to send error to client in
					 * the correct place in stream
					 */
					const char *yb_sqlstate;
					const char *yb_message;

					if (!YbIsClientYsqlConnMgr())
						ereport(FATAL,
								(errcode(ERRCODE_PROTOCOL_VIOLATION),
								errmsg("invalid frontend message type %d",
											   firstchar)));

					yb_sqlstate = pq_getmsgstring(&input_message);
					yb_message = pq_getmsgstring(&input_message);
					pq_getmsgend(&input_message);

					if (strlen(yb_sqlstate) != 5)
						ereport(FATAL,
								(errcode(ERRCODE_PROTOCOL_VIOLATION),
										errmsg("invalid sqlstate \"%s\" in "
											   "YbThrowError message",
											   yb_sqlstate)));

					ereport(ERROR,
							(errcode(MAKE_SQLSTATE(yb_sqlstate[0], yb_sqlstate[1],
												   yb_sqlstate[2], yb_sqlstate[3],
												   yb_sqlstate[4])),
							 errmsg("ConnMgr originated error: %s", yb_message)));
					break;

				}


			default:
				ereport(FATAL,
						(errcode(ERRCODE_PROTOCOL_VIOLATION),
						 errmsg("invalid frontend message type %d",
								firstchar)));
		}
	}							/* end of input-reading loop */
}

/*
 * Throw an error if we're a WAL sender process.
 *
 * This is used to forbid anything else than simple query protocol messages
 * in a WAL sender process.  'firstchar' specifies what kind of a forbidden
 * message was received, and is used to construct the error message.
 */
static void
forbidden_in_wal_sender(char firstchar)
{
	if (am_walsender)
	{
		if (firstchar == PqMsg_FunctionCall)
			ereport(ERROR,
					(errcode(ERRCODE_PROTOCOL_VIOLATION),
					 errmsg("fastpath function calls not supported in a replication connection")));
		else
			ereport(ERROR,
					(errcode(ERRCODE_PROTOCOL_VIOLATION),
					 errmsg("extended query protocol not supported in a replication connection")));
	}
}


static struct rusage Save_r;
static struct timeval Save_t;

void
ResetUsage(void)
{
	getrusage(RUSAGE_SELF, &Save_r);
	gettimeofday(&Save_t, NULL);
}

void
ShowUsage(const char *title)
{
	StringInfoData str;
	struct timeval user,
				sys;
	struct timeval elapse_t;
	struct rusage r;

	getrusage(RUSAGE_SELF, &r);
	gettimeofday(&elapse_t, NULL);
	memcpy(&user, &r.ru_utime, sizeof(user));
	memcpy(&sys, &r.ru_stime, sizeof(sys));
	if (elapse_t.tv_usec < Save_t.tv_usec)
	{
		elapse_t.tv_sec--;
		elapse_t.tv_usec += 1000000;
	}
	if (r.ru_utime.tv_usec < Save_r.ru_utime.tv_usec)
	{
		r.ru_utime.tv_sec--;
		r.ru_utime.tv_usec += 1000000;
	}
	if (r.ru_stime.tv_usec < Save_r.ru_stime.tv_usec)
	{
		r.ru_stime.tv_sec--;
		r.ru_stime.tv_usec += 1000000;
	}

	/*
	 * The only stats we don't show here are ixrss, idrss, isrss.  It takes
	 * some work to interpret them, and most platforms don't fill them in.
	 */
	initStringInfo(&str);

	appendStringInfoString(&str, "! system usage stats:\n");
	appendStringInfo(&str,
					 "!\t%ld.%06ld s user, %ld.%06ld s system, %ld.%06ld s elapsed\n",
					 (long) (r.ru_utime.tv_sec - Save_r.ru_utime.tv_sec),
					 (long) (r.ru_utime.tv_usec - Save_r.ru_utime.tv_usec),
					 (long) (r.ru_stime.tv_sec - Save_r.ru_stime.tv_sec),
					 (long) (r.ru_stime.tv_usec - Save_r.ru_stime.tv_usec),
					 (long) (elapse_t.tv_sec - Save_t.tv_sec),
					 (long) (elapse_t.tv_usec - Save_t.tv_usec));
	appendStringInfo(&str,
					 "!\t[%ld.%06ld s user, %ld.%06ld s system total]\n",
					 (long) user.tv_sec,
					 (long) user.tv_usec,
					 (long) sys.tv_sec,
					 (long) sys.tv_usec);
#ifndef WIN32

	/*
	 * The following rusage fields are not defined by POSIX, but they're
	 * present on all current Unix-like systems so we use them without any
	 * special checks.  Some of these could be provided in our Windows
	 * emulation in src/port/win32getrusage.c with more work.
	 */
	appendStringInfo(&str,
					 "!\t%ld kB max resident size\n",
#if defined(__darwin__)
	/* in bytes on macOS */
					 r.ru_maxrss / 1024
#else
	/* in kilobytes on most other platforms */
					 r.ru_maxrss
#endif
		);
	appendStringInfo(&str,
					 "!\t%ld/%ld [%ld/%ld] filesystem blocks in/out\n",
					 r.ru_inblock - Save_r.ru_inblock,
	/* they only drink coffee at dec */
					 r.ru_oublock - Save_r.ru_oublock,
					 r.ru_inblock, r.ru_oublock);
	appendStringInfo(&str,
					 "!\t%ld/%ld [%ld/%ld] page faults/reclaims, %ld [%ld] swaps\n",
					 r.ru_majflt - Save_r.ru_majflt,
					 r.ru_minflt - Save_r.ru_minflt,
					 r.ru_majflt, r.ru_minflt,
					 r.ru_nswap - Save_r.ru_nswap,
					 r.ru_nswap);
	appendStringInfo(&str,
					 "!\t%ld [%ld] signals rcvd, %ld/%ld [%ld/%ld] messages rcvd/sent\n",
					 r.ru_nsignals - Save_r.ru_nsignals,
					 r.ru_nsignals,
					 r.ru_msgrcv - Save_r.ru_msgrcv,
					 r.ru_msgsnd - Save_r.ru_msgsnd,
					 r.ru_msgrcv, r.ru_msgsnd);
	appendStringInfo(&str,
					 "!\t%ld/%ld [%ld/%ld] voluntary/involuntary context switches\n",
					 r.ru_nvcsw - Save_r.ru_nvcsw,
					 r.ru_nivcsw - Save_r.ru_nivcsw,
					 r.ru_nvcsw, r.ru_nivcsw);
#endif							/* !WIN32 */

	/* remove trailing newline */
	if (str.data[str.len - 1] == '\n')
		str.data[--str.len] = '\0';

	ereport(LOG,
			(errmsg_internal("%s", title),
			 errdetail_internal("%s", str.data)));

	pfree(str.data);
}

/*
 * on_proc_exit handler to log end of session
 */
static void
log_disconnections(int code, Datum arg)
{
	Port	   *port = MyProcPort;
	long		secs;
	int			usecs;
	int			msecs;
	int			hours,
				minutes,
				seconds;

	TimestampDifference(MyStartTimestamp,
						GetCurrentTimestamp(),
						&secs, &usecs);
	msecs = usecs / 1000;

	hours = secs / SECS_PER_HOUR;
	secs %= SECS_PER_HOUR;
	minutes = secs / SECS_PER_MINUTE;
	seconds = secs % SECS_PER_MINUTE;

	ereport(LOG,
			(errmsg("disconnection: session time: %d:%02d:%02d.%03d "
					"user=%s database=%s host=%s%s%s",
					hours, minutes, seconds, msecs,
					port->user_name, port->database_name, port->remote_host,
					port->remote_port[0] ? " port=" : "", port->remote_port)));
}

/*
 * Start statement timeout timer, if enabled.
 *
 * If there's already a timeout running, don't restart the timer.  That
 * enables compromises between accuracy of timeouts and cost of starting a
 * timeout.
 */
static void
enable_statement_timeout(void)
{
	/* must be within an xact */
	Assert(xact_started);

	if (StatementTimeout > 0
		&& (StatementTimeout < TransactionTimeout || TransactionTimeout == 0))
	{
		if (!get_timeout_active(STATEMENT_TIMEOUT))
			enable_timeout_after(STATEMENT_TIMEOUT, StatementTimeout);
	}
	else
	{
		if (get_timeout_active(STATEMENT_TIMEOUT))
			disable_timeout(STATEMENT_TIMEOUT, false);
	}
}

/*
 * Disable statement timeout, if active.
 */
static void
disable_statement_timeout(void)
{
	if (get_timeout_active(STATEMENT_TIMEOUT))
		disable_timeout(STATEMENT_TIMEOUT, false);
}

/*
 * Extract trace parent from comment in a query.
 *
 * traceparent_out must point to a buffer of at least
 * YB_TRACEPARENT_VALUE_LEN + 1 bytes.
 *
 * The traceparent comments may appear at the query start or end.
 * If both comment blocks are present and contain traceparent, the one at the start is returned.
 *
 * Parsed (traceparent extracted):
 * "/\*traceparent='00-00000000000000000000000000000009-0000000000000005-01'*\/ SELECT 1;"
 * "SELECT 1 /\*traceparent='00-00000000000000000000000000000009-0000000000000005-01'*\/;"
 *
 * Not parsed (no traceparent extracted)
 * "/\* abc *\/ /\*traceparent='00-00000000000000000000000000000009-0000000000000005-01'*\/ SELECT 1;"
 *   -- leading comment has no traceparent field
 * "SELECT 1 /\*traceparent='00-00000000000000000000000000000009-0000000000000005-01'*\/ /\* abc *\/;"
 *   -- trailing comment has no traceparent field
 *
 * Special case -- leading invalid traceparent takes priority over a valid trailing one;
 * a warning is emitted and the query runs without tracing:
 * "/\*traceparent='INVALID'*\/ SELECT 1 /\*traceparent='00-00000000000000000000000000000009-0000000000000005-01'*\/;"
 */
static YbTraceparentResult
YbExtractTraceParentFromComment(const char *query, char *traceparent_out)
{
	const char *pos;
	const char *end;
	const char *content;
	const char *comment_end;
	YbTraceparentResult result;

	/* Check for a leading block comment. */
	pos = query;
	while (isspace((unsigned char) *pos))
		pos++;

	if (strlen(pos) < YB_TRACEPARENT_KEY_PREFIX_LEN)
		return YB_TRACEPARENT_NO_COMMENT;

	if (pos[0] == '/' && pos[1] == '*')
	{
		content = pos + YB_TRACEPARENT_COMMENT_DELIMITERS_LEN;
		comment_end = strstr(content, "*/");
		if (comment_end)
		{
			result = YbGetTraceparentFromTraceContext(content, comment_end - content,
								  traceparent_out);
			if (result != YB_TRACEPARENT_NO_FIELD)
				return result;
		}
	}

	/* Check for a trailing block comment. */
	end = query + strlen(query);
	while (end > query && (isspace((unsigned char) end[-1]) || end[-1] == ';'))
		end--;

	/*
	 * Require at least 4 chars (the two-char open and two-char close delimiters)
	 * and verify the query ends with the star-slash close delimiter.
	 */
	if (end - query < YB_TRACEPARENT_KEY_PREFIX_LEN || end[-2] != '*' || end[-1] != '/')
		return YB_TRACEPARENT_NO_COMMENT;

	/* Scan backwards to find the slash-star that opens the trailing comment. */
	pos = end - YB_TRACEPARENT_COMMENT_DELIMITERS_LEN; /* points to '*' of closing delimiter */
	while (pos > query)
	{
		pos--;
		if (pos[0] == '/' && pos[1] == '*')
		{
			content = pos + YB_TRACEPARENT_COMMENT_DELIMITERS_LEN;
			result = YbGetTraceparentFromTraceContext(content,
				(end - YB_TRACEPARENT_COMMENT_DELIMITERS_LEN) - content,
				traceparent_out);
			return result != YB_TRACEPARENT_NO_FIELD ? result : YB_TRACEPARENT_NO_COMMENT;
		}
	}

	return YB_TRACEPARENT_NO_COMMENT;
}

/*
 * Redact password, if exists in the query text.
 * Note that this function redacts not just the password token but also everything
 * following the token. Also note that a semi-colon is not added to end of the
 * query text. As an example:
 * 	 CREATE USER test PASSWORD 'pass' NOLOGIN
 * will be redacted to:
 * 	 CREATE USER test PASSWORD <REDACTED>
 */
const char *
YbRedactPasswordIfExists(const char *queryStr, CommandTag commandTag)
{
	char	   *redactedStr;
	char	   *passwordToken;
	int			passwordPos;
	int			strLen;

	/*
	 * We only redact password for CREATE USER / CREATE ROLE / ALTER USER /
	 * ALTER ROLE queries or if the command tag is unknown.
	 */
	if (commandTag != CMDTAG_UNKNOWN &&
		commandTag != CMDTAG_CREATE_ROLE &&
		commandTag != CMDTAG_ALTER_ROLE)
		return queryStr;

	/* Find index of password token. */
	passwordToken = strcasestr(queryStr, YB_TOKEN_PASSWORD);

	/* None exists, so return the unmodified string to the caller. */
	if (!passwordToken)
		return queryStr;

	/* A password exists, so note down the index. */
	passwordPos = (passwordToken - queryStr) + strlen(YB_TOKEN_PASSWORD);

	/*
	 * Copy the query string until the password, accounting for a space char
	 * after the password token and a NULL termination byte at the end.
	 */
	strLen = passwordPos + 1 + strlen(YB_TOKEN_REDACTED);
	redactedStr = palloc(strLen + 1);
	strncpy(redactedStr, queryStr, passwordPos);

	/*
	 * The character after a password token in the original string can be any
	 * kind of whitespace (like a tab or newline). Replace with a space char.
	 */
	redactedStr[passwordPos] = ' ';

	/* And append redacted token. */
	strcpy(redactedStr + passwordPos + 1, YB_TOKEN_REDACTED);
	redactedStr[strLen] = '\0';

	return redactedStr;
}

/*
 * YBHasProcessableAbortInterrupt:
 *
 * Checks for pending interrupts which might abort execution and there are no blockers
 * to process them.
 * See ProcessInterrupts(), INTERRUPTS_CAN_BE_PROCESSED() for details.
 */
bool
YBHasProcessableAbortInterrupt()
{
	if (!INTERRUPTS_PENDING_CONDITION())
		return false;

	if (InterruptHoldoffCount != 0 || CritSectionCount != 0)
		return false;

	if (ProcDiePending)
		return true;

	if (ClientConnectionLost)
		return true;

	if (QueryCancelPending && QueryCancelHoldoffCount == 0)
		return true;

	if (IdleInTransactionSessionTimeoutPending && IdleInTransactionSessionTimeout > 0)
		return true;

	if (IdleSessionTimeoutPending && IdleSessionTimeout > 0)
		return true;

	return false;
}

long
YbGetCatCacheRefreshes()
{
	return YbNumCatalogCacheRefreshes;
}

long
YbGetCatCacheDeltaRefreshes()
{
	return YbNumCatalogCacheDeltaRefreshes;
}

void
YbIncrementCatCacheDeltaRefreshes()
{
	YbNumCatalogCacheDeltaRefreshes++;
}

long
YbGetHintCacheRefreshes()
{
	return YbNumHintCacheRefreshes;
}

long
YbGetStaleCatalogPrefetches()
{
	return YbNumStaleCatalogPrefetches;
}

void
YbIncrementStaleCatalogPrefetches()
{
	YbNumStaleCatalogPrefetches++;
}

long
YbGetHintCacheHits()
{
	return YbNumHintCacheHits;
}

long
YbGetHintCacheMisses()
{
	return YbNumHintCacheMisses;
}

void
YbIncrementHintCacheRefreshes()
{
	YbNumHintCacheRefreshes++;
}

void
YbIncrementHintCacheHits()
{
	YbNumHintCacheHits++;
}

void
YbIncrementHintCacheMisses()
{
	YbNumHintCacheMisses++;
}

/*
 * YB: True from the moment start_xact_command starts a statement's
 * transaction until finish_xact_command or error recovery ends it.
 */
bool
YbIsStatementTransactionStarted(void)
{
	return xact_started;
}
