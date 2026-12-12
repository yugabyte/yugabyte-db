/*-------------------------------------------------------------------------
 *
 * libpqwalreceiver.c
 *
 * This file contains the libpq-specific parts of walreceiver. It's
 * loaded as a dynamic module to avoid linking the main server binary with
 * libpq.
 *
 * Apart from walreceiver, the libpq-specific routines are now being used by
 * logical replication workers and slot synchronization.
 *
 * Portions Copyright (c) 2010-2026, PostgreSQL Global Development Group
 *
 *
 * IDENTIFICATION
 *	  src/backend/replication/libpqwalreceiver/libpqwalreceiver.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <unistd.h>
#include <sys/time.h>

#include "common/connect.h"
#include "funcapi.h"
#include "libpq-fe.h"
#include "libpq/libpq-be-fe-helpers.h"
#include "mb/pg_wchar.h"
#include "miscadmin.h"
#include "pgstat.h"
#include "pqexpbuffer.h"
#include "replication/slotsync.h"
#include "replication/walreceiver.h"
#include "storage/latch.h"
#include "utils/builtins.h"
#include "utils/memutils.h"
#include "utils/pg_lsn.h"
#include "utils/tuplestore.h"

/* YB includes */
#include "libpq/pqformat.h"
#include "pg_yb_utils.h"
#include "port/pg_bswap.h"
#include "replication/slot.h"
#include "utils/timestamp.h"

PG_MODULE_MAGIC_EXT(
					.name = "libpqwalreceiver",
					.version = PG_VERSION
);

/* YB: a pull-mode command in flight. */
typedef enum YbPullCmd
{
	YB_PULL_CMD_PEEK,
	YB_PULL_CMD_CONFIRM
} YbPullCmd;

struct WalReceiverConn
{
	/* Current connection to the primary, if any */
	PGconn	   *streamConn;
	/* Used to remember if the connection is logical or physical */
	bool		logical;
	/* Buffer for currently read records */
	char	   *recvBuf;

	/*
	 * YB: pull mode (yb_subscription_pull_mode), see yb_pull_receive.  Polls
	 * and confirmations are in flight in pipeline mode, in send order.
	 */
	bool		yb_pull;
	char	   *yb_pull_slot;	/* quoted literal */
	YbPullCmd	yb_pull_inflight[4];
	int			yb_pull_head;
	int			yb_pull_ninflight;
	bool		yb_pull_peek_inflight;
	int			yb_pull_limit;	/* row limit of the last poll sent, 0 none */
	PGresult   *yb_pull_arrived;	/* a poll received, not yet handed out */
	PGresult   *yb_pull_res;	/* the poll whose rows are handed out */
	int			yb_pull_row;	/* next row of yb_pull_res */
	uint64		yb_pull_safe_time;	/* of yb_pull_res, 0 if none */
	bool		yb_pull_gap;	/* returned 0 before the safe time */
	bool		yb_pull_handed; /* rows handed out since the last safe time */
	bool		yb_pull_idle;	/* the last poll had nothing new */
	XLogRecPtr	yb_pull_seen_lsn;	/* last row of the polls taken */
	XLogRecPtr	yb_pull_repeat_lsn; /* rows of yb_pull_res up to it are repeats */
	int			yb_pull_unconfirmed_rows;	/* taken, past the confirmation */
	XLogRecPtr	yb_pull_confirmed;	/* confirmed, or queued to be */
	XLogRecPtr	yb_pull_confirmed_done; /* confirmed by the publisher */
	bool		yb_pull_confirm_failed; /* retry after the next poll */
	XLogRecPtr	yb_pull_pending_flush;	/* to confirm after the one in flight */
	TimestampTz yb_pull_last_poll;
	StringInfo	yb_pull_msg;	/* the message being handed out */
};

/* Prototypes for interface functions */
static WalReceiverConn *libpqrcv_connect(const char *conninfo,
										 bool replication, bool logical,
										 bool must_use_password,
										 const char *appname, char **err);
static void libpqrcv_check_conninfo(const char *conninfo,
									bool must_use_password);
static char *libpqrcv_get_conninfo(WalReceiverConn *conn);
static void libpqrcv_get_senderinfo(WalReceiverConn *conn,
									char **sender_host, int *sender_port);
static char *libpqrcv_identify_system(WalReceiverConn *conn,
									  TimeLineID *primary_tli,
									  XLogRecPtr *server_lsn);
static char *libpqrcv_get_dbname_from_conninfo(const char *connInfo);
static char *libpqrcv_get_option_from_conninfo(const char *connInfo,
											   const char *keyword);
static int	libpqrcv_server_version(WalReceiverConn *conn);
static void libpqrcv_readtimelinehistoryfile(WalReceiverConn *conn,
											 TimeLineID tli, char **filename,
											 char **content, int *len);
static bool libpqrcv_startstreaming(WalReceiverConn *conn,
									const WalRcvStreamOptions *options);
static void libpqrcv_endstreaming(WalReceiverConn *conn,
								  TimeLineID *next_tli);
static int	libpqrcv_receive(WalReceiverConn *conn, char **buffer,
							 pgsocket *wait_fd);
static void libpqrcv_send(WalReceiverConn *conn, const char *buffer,
						  int nbytes);
static char *libpqrcv_create_slot(WalReceiverConn *conn,
								  const char *slotname,
								  bool temporary,
								  bool two_phase,
								  bool failover,
								  CRSSnapshotAction snapshot_action,
								  XLogRecPtr *lsn);
static void libpqrcv_alter_slot(WalReceiverConn *conn, const char *slotname,
								const bool *failover, const bool *two_phase);
static pid_t libpqrcv_get_backend_pid(WalReceiverConn *conn);
static WalRcvExecResult *libpqrcv_exec(WalReceiverConn *conn,
									   const char *query,
									   const int nRetTypes,
									   const Oid *retTypes);
static void libpqrcv_disconnect(WalReceiverConn *conn);

static WalReceiverFunctionsType PQWalReceiverFunctions = {
	.walrcv_connect = libpqrcv_connect,
	.walrcv_check_conninfo = libpqrcv_check_conninfo,
	.walrcv_get_conninfo = libpqrcv_get_conninfo,
	.walrcv_get_senderinfo = libpqrcv_get_senderinfo,
	.walrcv_identify_system = libpqrcv_identify_system,
	.walrcv_server_version = libpqrcv_server_version,
	.walrcv_readtimelinehistoryfile = libpqrcv_readtimelinehistoryfile,
	.walrcv_startstreaming = libpqrcv_startstreaming,
	.walrcv_endstreaming = libpqrcv_endstreaming,
	.walrcv_receive = libpqrcv_receive,
	.walrcv_send = libpqrcv_send,
	.walrcv_create_slot = libpqrcv_create_slot,
	.walrcv_alter_slot = libpqrcv_alter_slot,
	.walrcv_get_dbname_from_conninfo = libpqrcv_get_dbname_from_conninfo,
	.walrcv_get_backend_pid = libpqrcv_get_backend_pid,
	.walrcv_exec = libpqrcv_exec,
	.walrcv_disconnect = libpqrcv_disconnect
};

/* Prototypes for private functions */
static char *stringlist_to_identifierstr(List *strings);
static void yb_pull_start(WalReceiverConn *conn,
						  const WalRcvStreamOptions *options);
static int	yb_pull_receive(WalReceiverConn *conn, char **buffer,
							pgsocket *wait_fd);
static void yb_pull_send(WalReceiverConn *conn, const char *buffer,
						 int nbytes);

/*
 * Module initialization function
 */
void
_PG_init(void)
{
	if (WalReceiverFunctions != NULL)
		elog(ERROR, "libpqwalreceiver already loaded");
	WalReceiverFunctions = &PQWalReceiverFunctions;
}

/*
 * Establish the connection to the primary server.
 *
 * This function can be used for both replication and regular connections.
 * If it is a replication connection, it could be either logical or physical
 * based on input argument 'logical'.
 *
 * If an error occurs, this function will normally return NULL and set *err
 * to a palloc'ed error message. However, if must_use_password is true and
 * the connection fails to use the password, or if the connection string
 * contains disallowed options, this function will ereport(ERROR). We do this
 * because in that case the error includes a detail and a hint for consistency
 * with other parts of the system, and it's not worth adding the machinery to
 * pass all of those back to the caller just to cover this one case.
 */
static WalReceiverConn *
libpqrcv_connect(const char *conninfo, bool replication, bool logical,
				 bool must_use_password, const char *appname, char **err)
{
	WalReceiverConn *conn;
	const char *keys[6];
	const char *vals[6];
	int			i = 0;
	char	   *options_val = NULL;
	bool		allow_unsafe_opts = false;

	/*
	 * Re-validate connection string. The validation already happened at DDL
	 * time, but the subscription owner may have changed. If we don't recheck
	 * with the correct must_use_password, it's possible that the connection
	 * will obtain the password from a different source, such as PGPASSFILE or
	 * PGPASSWORD.
	 */
	libpqrcv_check_conninfo(conninfo, must_use_password);

	if (!must_use_password)
	{
		/*
		 * CVE-2026-14661: Generally speaking, we want to protect any callers
		 * of walrcv_connect() from connection options that could allow
		 * elevation of privileges. But we also want to avoid restricting
		 * primary_conninfo, which the DBA should have broad control over.
		 *
		 * For back branches, we detect that case in two ways: either the
		 * conninfo pointer we were given is literally the primary_conninfo
		 * GUC variable, or the WAL receiver is starting physical replication.
		 *
		 * This exception isn't granted if must_use_password is true, since we
		 * don't know if unsafe options might allow that restriction to be
		 * bypassed in other ways. (At time of writing, there are no callers
		 * in core Postgres that use PrimaryConnInfo in combination with
		 * must_use_password.)
		 */
		if (conninfo == PrimaryConnInfo ||
			(AmWalReceiverProcess() && replication && !logical))
			allow_unsafe_opts = true;
	}

	/* Final security check on the proxied connection options. */
	if (!allow_unsafe_opts)
		libpqsrv_check_proxy_conninfo(conninfo);

	/*
	 * We use the expand_dbname parameter to process the connection string (or
	 * URI), and pass some extra options.
	 */
	keys[i] = "dbname";
	vals[i] = conninfo;

	/* We can not have logical without replication */
	Assert(replication || !logical);

	if (replication)
	{
		/* YB: pull mode polls over an ordinary connection, not a walsender. */
		if (!(logical && yb_walrcv_connect_pull))
		{
			keys[++i] = "replication";
			vals[i] = logical ? "database" : "true";
		}

		if (logical)
		{
			char	   *opt = NULL;

			/* Tell the publisher to translate to our encoding */
			keys[++i] = "client_encoding";
			vals[i] = GetDatabaseEncodingName();

			/*
			 * Force assorted GUC parameters to settings that ensure that the
			 * publisher will output data values in a form that is unambiguous
			 * to the subscriber.  (We don't want to modify the subscriber's
			 * GUC settings, since that might surprise user-defined code
			 * running in the subscriber, such as triggers.)  This should
			 * match what pg_dump does.
			 */
			opt = libpqrcv_get_option_from_conninfo(conninfo, "options");
			options_val = psprintf("%s -c datestyle=ISO -c intervalstyle=postgres -c extra_float_digits=3",
								   (opt == NULL) ? "" : opt);

			/*
			 * YB: the publisher refuses the SQL decoding functions while the
			 * catalog version check is on.  A poll that never catches up must
			 * fail as a silent walsender would.
			 */
			if (yb_walrcv_connect_pull)
				options_val = psprintf("%s -c yb_disable_catalog_version_check=on -c statement_timeout=%d",
									   options_val, wal_receiver_timeout);
			keys[++i] = "options";
			vals[i] = options_val;
			if (opt != NULL)
				pfree(opt);
		}
		else
		{
			/*
			 * The database name is ignored by the server in replication mode,
			 * but specify "replication" for .pgpass lookup.
			 */
			keys[++i] = "dbname";
			vals[i] = "replication";
		}
	}

	keys[++i] = "fallback_application_name";
	vals[i] = appname;

	keys[++i] = NULL;
	vals[i] = NULL;

	Assert(i < lengthof(keys));

	conn = palloc0_object(WalReceiverConn);
	conn->streamConn =
		libpqsrv_connect_params_start(keys, vals,
									   /* expand_dbname = */ true);
	PQsetNoticeReceiver(conn->streamConn, libpqsrv_notice_receiver,
						"received message via replication");
	libpqsrv_connect_complete(conn->streamConn,
							  WAIT_EVENT_LIBPQWALRECEIVER_CONNECT);

	if (options_val != NULL)
		pfree(options_val);

	if (PQstatus(conn->streamConn) != CONNECTION_OK)
		goto bad_connection_errmsg;

	if (must_use_password && !PQconnectionUsedPassword(conn->streamConn))
	{
		libpqsrv_disconnect(conn->streamConn);
		pfree(conn);

		ereport(ERROR,
				(errcode(ERRCODE_S_R_E_PROHIBITED_SQL_STATEMENT_ATTEMPTED),
				 errmsg("password is required"),
				 errdetail("Non-superuser cannot connect if the server does not request a password."),
				 errhint("Target server's authentication method must be changed, or set password_required=false in the subscription parameters.")));
	}

	/*
	 * Set always-secure search path for the cases where the connection is
	 * used to run SQL queries, so malicious users can't get control.
	 */
	if (!replication || logical)
	{
		PGresult   *res;

		res = libpqsrv_exec(conn->streamConn,
							ALWAYS_SECURE_SEARCH_PATH_SQL,
							WAIT_EVENT_LIBPQWALRECEIVER_RECEIVE);
		if (PQresultStatus(res) != PGRES_TUPLES_OK)
		{
			PQclear(res);
			*err = psprintf(_("could not clear search path: %s"),
							pchomp(PQerrorMessage(conn->streamConn)));
			goto bad_connection;
		}
		PQclear(res);
	}

	conn->logical = logical;
	conn->yb_pull = logical && yb_walrcv_connect_pull;

	return conn;

	/* error path, using libpq's error message */
bad_connection_errmsg:
	*err = pchomp(PQerrorMessage(conn->streamConn));

	/* error path, error already set */
bad_connection:
	libpqsrv_disconnect(conn->streamConn);
	pfree(conn);
	return NULL;
}

/*
 * Validate connection info string.
 *
 * If the connection string can't be parsed, this function will raise
 * an error. If must_use_password is true, the function raises an error
 * if no password is provided in the connection string. In any other case
 * it successfully completes.
 *
 * CVE-2026-14661: We don't check for unsafe options here; instead we defer to
 * libpqrcv_connect() to keep dump/restore from failing. That's not the
 * greatest UX, and it'd be good to improve this after the initial fix lands.
 */
static void
libpqrcv_check_conninfo(const char *conninfo, bool must_use_password)
{
	PQconninfoOption *opts = NULL;
	PQconninfoOption *opt;
	char	   *err = NULL;

	opts = PQconninfoParse(conninfo, &err);
	if (opts == NULL)
	{
		/* The error string is malloc'd, so we must free it explicitly */
		char	   *errcopy = err ? pstrdup(err) : "out of memory";

		PQfreemem(err);
		ereport(ERROR,
				(errcode(ERRCODE_SYNTAX_ERROR),
				 errmsg("invalid connection string syntax: %s", errcopy)));
	}

	if (must_use_password)
	{
		bool		uses_password = false;

		for (opt = opts; opt->keyword != NULL; ++opt)
		{
			/* Ignore connection options that are not present. */
			if (opt->val == NULL)
				continue;

			if (strcmp(opt->keyword, "password") == 0 && opt->val[0] != '\0')
			{
				uses_password = true;
				break;
			}
		}

		if (!uses_password)
		{
			/* malloc'd, so we must free it explicitly */
			PQconninfoFree(opts);

			ereport(ERROR,
					(errcode(ERRCODE_S_R_E_PROHIBITED_SQL_STATEMENT_ATTEMPTED),
					 errmsg("password is required"),
					 errdetail("Non-superusers must provide a password in the connection string.")));
		}
	}

	PQconninfoFree(opts);
}

/*
 * Return a user-displayable conninfo string.  Any security-sensitive fields
 * are obfuscated.
 */
static char *
libpqrcv_get_conninfo(WalReceiverConn *conn)
{
	PQconninfoOption *conn_opts;
	PQconninfoOption *conn_opt;
	PQExpBufferData buf;
	char	   *retval;

	Assert(conn->streamConn != NULL);

	initPQExpBuffer(&buf);
	conn_opts = PQconninfo(conn->streamConn);

	if (conn_opts == NULL)
		ereport(ERROR,
				(errcode(ERRCODE_OUT_OF_MEMORY),
				 errmsg("could not parse connection string: %s",
						_("out of memory"))));

	/* build a clean connection string from pieces */
	for (conn_opt = conn_opts; conn_opt->keyword != NULL; conn_opt++)
	{
		bool		obfuscate;

		/* Skip debug and empty options */
		if (strchr(conn_opt->dispchar, 'D') ||
			conn_opt->val == NULL ||
			conn_opt->val[0] == '\0')
			continue;

		/* Obfuscate security-sensitive options */
		obfuscate = strchr(conn_opt->dispchar, '*') != NULL;

		appendPQExpBuffer(&buf, "%s%s=%s",
						  buf.len == 0 ? "" : " ",
						  conn_opt->keyword,
						  obfuscate ? "********" : conn_opt->val);
	}

	PQconninfoFree(conn_opts);

	retval = PQExpBufferDataBroken(buf) ? NULL : pstrdup(buf.data);
	termPQExpBuffer(&buf);
	return retval;
}

/*
 * Provides information of sender this WAL receiver is connected to.
 */
static void
libpqrcv_get_senderinfo(WalReceiverConn *conn, char **sender_host,
						int *sender_port)
{
	char	   *ret = NULL;

	*sender_host = NULL;
	*sender_port = 0;

	Assert(conn->streamConn != NULL);

	ret = PQhost(conn->streamConn);
	if (ret && strlen(ret) != 0)
		*sender_host = pstrdup(ret);

	ret = PQport(conn->streamConn);
	if (ret && strlen(ret) != 0)
		*sender_port = atoi(ret);
}

/*
 * Check that primary's system identifier matches ours, and fetch the current
 * timeline ID of the primary.
 */
static char *
libpqrcv_identify_system(WalReceiverConn *conn, TimeLineID *primary_tli,
						 XLogRecPtr *server_lsn)
{
	PGresult   *res;
	char	   *primary_sysid;

	/*
	 * Get the system identifier and timeline ID as a DataRow message from the
	 * primary server.
	 */
	res = libpqsrv_exec(conn->streamConn,
						"IDENTIFY_SYSTEM",
						WAIT_EVENT_LIBPQWALRECEIVER_RECEIVE);
	if (PQresultStatus(res) != PGRES_TUPLES_OK)
		ereport(ERROR,
				(errcode(ERRCODE_PROTOCOL_VIOLATION),
				 errmsg("could not receive database system identifier and timeline ID from "
						"the primary server: %s",
						pchomp(PQerrorMessage(conn->streamConn)))));

	/*
	 * IDENTIFY_SYSTEM returns 3 columns in 9.3 and earlier, and 4 columns in
	 * 9.4 and onwards.
	 */
	if (PQnfields(res) < 3 || PQntuples(res) != 1)
		ereport(ERROR,
				(errcode(ERRCODE_PROTOCOL_VIOLATION),
				 errmsg("invalid response from primary server"),
				 errdetail("Could not identify system: got %d rows and %d fields, expected %d rows and %d or more fields.",
						   PQntuples(res), PQnfields(res), 1, 3)));
	primary_sysid = pstrdup(PQgetvalue(res, 0, 0));
	*primary_tli = pg_strtoint32(PQgetvalue(res, 0, 1));

	/* Column 2 is the server's current WAL flush position */
	if (server_lsn)
	{
		uint32		hi,
					lo;

		if (sscanf(PQgetvalue(res, 0, 2), "%X/%X", &hi, &lo) != 2)
			ereport(ERROR,
					(errcode(ERRCODE_PROTOCOL_VIOLATION),
					 errmsg("could not parse WAL location \"%s\"",
							PQgetvalue(res, 0, 2))));
		*server_lsn = ((uint64) hi) << 32 | lo;
	}

	PQclear(res);

	return primary_sysid;
}

/*
 * Thin wrapper around libpq to obtain server version.
 */
static int
libpqrcv_server_version(WalReceiverConn *conn)
{
	return PQserverVersion(conn->streamConn);
}

/*
 * Get database name from the primary server's conninfo.
 *
 * If dbname is not found in connInfo, return NULL value.
 */
static char *
libpqrcv_get_dbname_from_conninfo(const char *connInfo)
{
	return libpqrcv_get_option_from_conninfo(connInfo, "dbname");
}

/*
 * Get the value of the option with the given keyword from the primary
 * server's conninfo.
 *
 * If the option is not found in connInfo, return NULL value.
 */
static char *
libpqrcv_get_option_from_conninfo(const char *connInfo, const char *keyword)
{
	PQconninfoOption *opts;
	char	   *option = NULL;
	char	   *err = NULL;

	opts = PQconninfoParse(connInfo, &err);
	if (opts == NULL)
	{
		/* The error string is malloc'd, so we must free it explicitly */
		char	   *errcopy = err ? pstrdup(err) : "out of memory";

		PQfreemem(err);
		ereport(ERROR,
				(errcode(ERRCODE_SYNTAX_ERROR),
				 errmsg("invalid connection string syntax: %s", errcopy)));
	}

	for (PQconninfoOption *opt = opts; opt->keyword != NULL; ++opt)
	{
		/*
		 * If the same option appears multiple times, then the last one will
		 * be returned
		 */
		if (strcmp(opt->keyword, keyword) == 0 && opt->val &&
			*opt->val)
		{
			if (option)
				pfree(option);

			option = pstrdup(opt->val);
		}
	}

	PQconninfoFree(opts);
	return option;
}

/*
 * Append a suitably-quoted identifier or string literal to buf.
 * "quote" should be either a double-quote or single-quote character.
 *
 * Caution: this quoting logic is sufficient for identifiers and literals
 * in the replication grammar, but not always in regular SQL.  Specifically,
 * it'd fail for a string literal if standard_conforming_strings is off.
 */
static void
appendQuotedString(StringInfo buf, const char *str, char quote)
{
	appendStringInfoChar(buf, quote);
	while (*str)
	{
		char		c = *str++;

		if (c == quote)
			appendStringInfoChar(buf, c);
		appendStringInfoChar(buf, c);
	}
	appendStringInfoChar(buf, quote);
}

#define appendQuotedIdentifier(b, s)	appendQuotedString(b, s, '"')
#define appendQuotedLiteral(b, s)		appendQuotedString(b, s, '\'')

/*
 * Start streaming WAL data from given streaming options.
 *
 * Returns true if we switched successfully to copy-both mode. False
 * means the server received the command and executed it successfully, but
 * didn't switch to copy-mode.  That means that there was no WAL on the
 * requested timeline and starting point, because the server switched to
 * another timeline at or before the requested starting point. On failure,
 * throws an ERROR.
 */
static bool
libpqrcv_startstreaming(WalReceiverConn *conn,
						const WalRcvStreamOptions *options)
{
	StringInfoData cmd;
	PGresult   *res;

	Assert(options->logical == conn->logical);
	Assert(options->slotname || !options->logical);

	if (conn->yb_pull)
	{
		yb_pull_start(conn, options);
		return true;
	}

	initStringInfo(&cmd);

	/* Build the command. */
	appendStringInfoString(&cmd, "START_REPLICATION");
	if (options->slotname != NULL)
	{
		appendStringInfoString(&cmd, " SLOT ");
		appendQuotedIdentifier(&cmd, options->slotname);
	}

	if (options->logical)
		appendStringInfoString(&cmd, " LOGICAL");

	appendStringInfo(&cmd, " %X/%08X", LSN_FORMAT_ARGS(options->startpoint));

	/*
	 * Additional options are different depending on if we are doing logical
	 * or physical replication.
	 */
	if (options->logical)
	{
		char	   *pubnames_str;
		List	   *pubnames;

		appendStringInfoString(&cmd, " (");

		appendStringInfo(&cmd, "proto_version '%u'",
						 options->proto.logical.proto_version);

		if (options->proto.logical.streaming_str)
		{
			appendStringInfoString(&cmd, ", streaming ");
			appendQuotedLiteral(&cmd, options->proto.logical.streaming_str);
		}

		if (options->proto.logical.twophase &&
			PQserverVersion(conn->streamConn) >= 150000)
			appendStringInfoString(&cmd, ", two_phase 'on'");

		if (options->proto.logical.origin &&
			PQserverVersion(conn->streamConn) >= 160000)
		{
			appendStringInfoString(&cmd, ", origin ");
			appendQuotedLiteral(&cmd, options->proto.logical.origin);
		}

		pubnames = options->proto.logical.publication_names;
		pubnames_str = stringlist_to_identifierstr(pubnames);
		appendStringInfoString(&cmd, ", publication_names ");
		appendQuotedLiteral(&cmd, pubnames_str);
		pfree(pubnames_str);

		if (options->proto.logical.binary &&
			PQserverVersion(conn->streamConn) >= 140000)
			appendStringInfoString(&cmd, ", binary 'true'");

		appendStringInfoChar(&cmd, ')');
	}
	else
		appendStringInfo(&cmd, " TIMELINE %u",
						 options->proto.physical.startpointTLI);

	/* Start streaming. */
	res = libpqsrv_exec(conn->streamConn,
						cmd.data,
						WAIT_EVENT_LIBPQWALRECEIVER_RECEIVE);
	pfree(cmd.data);

	if (PQresultStatus(res) == PGRES_COMMAND_OK)
	{
		PQclear(res);
		return false;
	}
	else if (PQresultStatus(res) != PGRES_COPY_BOTH)
		ereport(ERROR,
				(errcode(ERRCODE_PROTOCOL_VIOLATION),
				 errmsg("could not start WAL streaming: %s",
						pchomp(PQerrorMessage(conn->streamConn)))));
	PQclear(res);
	return true;
}

/*
 * Stop streaming WAL data. Returns the next timeline's ID in *next_tli, as
 * reported by the server, or 0 if it did not report it.
 */
static void
libpqrcv_endstreaming(WalReceiverConn *conn, TimeLineID *next_tli)
{
	PGresult   *res;

	if (conn->yb_pull)
	{
		*next_tli = 0;
		return;
	}

	/*
	 * Send copy-end message.  As in libpqsrv_exec, this could theoretically
	 * block, but the risk seems small.
	 */
	if (PQputCopyEnd(conn->streamConn, NULL) <= 0 ||
		PQflush(conn->streamConn))
		ereport(ERROR,
				(errcode(ERRCODE_CONNECTION_FAILURE),
				 errmsg("could not send end-of-streaming message to primary: %s",
						pchomp(PQerrorMessage(conn->streamConn)))));

	*next_tli = 0;

	/*
	 * After COPY is finished, we should receive a result set indicating the
	 * next timeline's ID, or just CommandComplete if the server was shut
	 * down.
	 *
	 * If we had not yet received CopyDone from the backend, PGRES_COPY_OUT is
	 * also possible in case we aborted the copy in mid-stream.
	 */
	res = libpqsrv_get_result(conn->streamConn,
							  WAIT_EVENT_LIBPQWALRECEIVER_RECEIVE);
	if (PQresultStatus(res) == PGRES_TUPLES_OK)
	{
		/*
		 * Read the next timeline's ID. The server also sends the timeline's
		 * starting point, but it is ignored.
		 */
		if (PQnfields(res) < 2 || PQntuples(res) != 1)
			ereport(ERROR,
					(errcode(ERRCODE_PROTOCOL_VIOLATION),
					 errmsg("unexpected result set after end-of-streaming")));
		*next_tli = pg_strtoint32(PQgetvalue(res, 0, 0));
		PQclear(res);

		/* the result set should be followed by CommandComplete */
		res = libpqsrv_get_result(conn->streamConn,
								  WAIT_EVENT_LIBPQWALRECEIVER_RECEIVE);
	}
	else if (PQresultStatus(res) == PGRES_COPY_OUT)
	{
		PQclear(res);

		/* End the copy */
		if (PQendcopy(conn->streamConn))
			ereport(ERROR,
					(errcode(ERRCODE_CONNECTION_FAILURE),
					 errmsg("error while shutting down streaming COPY: %s",
							pchomp(PQerrorMessage(conn->streamConn)))));

		/* CommandComplete should follow */
		res = libpqsrv_get_result(conn->streamConn,
								  WAIT_EVENT_LIBPQWALRECEIVER_RECEIVE);
	}

	if (PQresultStatus(res) != PGRES_COMMAND_OK)
		ereport(ERROR,
				(errcode(ERRCODE_PROTOCOL_VIOLATION),
				 errmsg("error reading result of streaming command: %s",
						pchomp(PQerrorMessage(conn->streamConn)))));
	PQclear(res);

	/* Verify that there are no more results */
	res = libpqsrv_get_result(conn->streamConn,
							  WAIT_EVENT_LIBPQWALRECEIVER_RECEIVE);
	if (res != NULL)
		ereport(ERROR,
				(errcode(ERRCODE_PROTOCOL_VIOLATION),
				 errmsg("unexpected result after CommandComplete: %s",
						pchomp(PQerrorMessage(conn->streamConn)))));
}

/*
 * Fetch the timeline history file for 'tli' from primary.
 */
static void
libpqrcv_readtimelinehistoryfile(WalReceiverConn *conn,
								 TimeLineID tli, char **filename,
								 char **content, int *len)
{
	PGresult   *res;
	char		cmd[64];

	Assert(!conn->logical);

	/*
	 * Request the primary to send over the history file for given timeline.
	 */
	snprintf(cmd, sizeof(cmd), "TIMELINE_HISTORY %u", tli);
	res = libpqsrv_exec(conn->streamConn,
						cmd,
						WAIT_EVENT_LIBPQWALRECEIVER_RECEIVE);
	if (PQresultStatus(res) != PGRES_TUPLES_OK)
		ereport(ERROR,
				(errcode(ERRCODE_PROTOCOL_VIOLATION),
				 errmsg("could not receive timeline history file from "
						"the primary server: %s",
						pchomp(PQerrorMessage(conn->streamConn)))));
	if (PQnfields(res) != 2 || PQntuples(res) != 1)
		ereport(ERROR,
				(errcode(ERRCODE_PROTOCOL_VIOLATION),
				 errmsg("invalid response from primary server"),
				 errdetail("Expected 1 tuple with 2 fields, got %d tuples with %d fields.",
						   PQntuples(res), PQnfields(res))));
	*filename = pstrdup(PQgetvalue(res, 0, 0));

	*len = PQgetlength(res, 0, 1);
	*content = palloc(*len);
	memcpy(*content, PQgetvalue(res, 0, 1), *len);
	PQclear(res);
}

/*
 * Disconnect connection to primary, if any.
 */
static void
libpqrcv_disconnect(WalReceiverConn *conn)
{
	PQclear(conn->yb_pull_res);
	PQclear(conn->yb_pull_arrived);
	libpqsrv_disconnect(conn->streamConn);
	PQfreemem(conn->recvBuf);
	pfree(conn);
}

/*
 * Receive a message available from XLOG stream.
 *
 * Returns:
 *
 *	 If data was received, returns the length of the data. *buffer is set to
 *	 point to a buffer holding the received message. The buffer is only valid
 *	 until the next libpqrcv_* call.
 *
 *	 If no data was available immediately, returns 0, and *wait_fd is set to a
 *	 socket descriptor which can be waited on before trying again.
 *
 *	 -1 if the server ended the COPY.
 *
 * ereports on error.
 */
static int
libpqrcv_receive(WalReceiverConn *conn, char **buffer,
				 pgsocket *wait_fd)
{
	int			rawlen;

	if (conn->yb_pull)
		return yb_pull_receive(conn, buffer, wait_fd);

	PQfreemem(conn->recvBuf);
	conn->recvBuf = NULL;

	/* Try to receive a CopyData message */
	rawlen = PQgetCopyData(conn->streamConn, &conn->recvBuf, 1);
	if (rawlen == 0)
	{
		/* Try consuming some data. */
		if (PQconsumeInput(conn->streamConn) == 0)
			ereport(ERROR,
					(errcode(ERRCODE_CONNECTION_FAILURE),
					 errmsg("could not receive data from WAL stream: %s",
							pchomp(PQerrorMessage(conn->streamConn)))));

		/* Now that we've consumed some input, try again */
		rawlen = PQgetCopyData(conn->streamConn, &conn->recvBuf, 1);
		if (rawlen == 0)
		{
			/* Tell caller to try again when our socket is ready. */
			*wait_fd = PQsocket(conn->streamConn);
			return 0;
		}
	}
	if (rawlen == -1)			/* end-of-streaming or error */
	{
		PGresult   *res;

		res = libpqsrv_get_result(conn->streamConn,
								  WAIT_EVENT_LIBPQWALRECEIVER_RECEIVE);
		if (PQresultStatus(res) == PGRES_COMMAND_OK)
		{
			PQclear(res);

			/* Verify that there are no more results. */
			res = libpqsrv_get_result(conn->streamConn,
									  WAIT_EVENT_LIBPQWALRECEIVER_RECEIVE);
			if (res != NULL)
			{
				PQclear(res);

				/*
				 * If the other side closed the connection orderly (otherwise
				 * we'd seen an error, or PGRES_COPY_IN) don't report an error
				 * here, but let callers deal with it.
				 */
				if (PQstatus(conn->streamConn) == CONNECTION_BAD)
					return -1;

				ereport(ERROR,
						(errcode(ERRCODE_PROTOCOL_VIOLATION),
						 errmsg("unexpected result after CommandComplete: %s",
								PQerrorMessage(conn->streamConn))));
			}

			return -1;
		}
		else if (PQresultStatus(res) == PGRES_COPY_IN)
		{
			PQclear(res);
			return -1;
		}
		else
			ereport(ERROR,
					(errcode(ERRCODE_PROTOCOL_VIOLATION),
					 errmsg("could not receive data from WAL stream: %s",
							pchomp(PQerrorMessage(conn->streamConn)))));
	}
	if (rawlen < -1)
		ereport(ERROR,
				(errcode(ERRCODE_PROTOCOL_VIOLATION),
				 errmsg("could not receive data from WAL stream: %s",
						pchomp(PQerrorMessage(conn->streamConn)))));

	/* Return received messages to caller */
	*buffer = conn->recvBuf;
	return rawlen;
}

/*
 * Send a message to XLOG stream.
 *
 * ereports on error.
 */
static void
libpqrcv_send(WalReceiverConn *conn, const char *buffer, int nbytes)
{
	if (conn->yb_pull)
	{
		yb_pull_send(conn, buffer, nbytes);
		return;
	}

	if (PQputCopyData(conn->streamConn, buffer, nbytes) <= 0 ||
		PQflush(conn->streamConn))
		ereport(ERROR,
				(errcode(ERRCODE_CONNECTION_FAILURE),
				 errmsg("could not send data to WAL stream: %s",
						pchomp(PQerrorMessage(conn->streamConn)))));
}

/*
 * Create new replication slot.
 * Returns the name of the exported snapshot for logical slot or NULL for
 * physical slot.
 */
static char *
libpqrcv_create_slot(WalReceiverConn *conn, const char *slotname,
					 bool temporary, bool two_phase, bool failover,
					 CRSSnapshotAction snapshot_action, XLogRecPtr *lsn)
{
	PGresult   *res;
	StringInfoData cmd;
	char	   *snapshot;
	int			use_new_options_syntax;

	use_new_options_syntax = (PQserverVersion(conn->streamConn) >= 150000);

	initStringInfo(&cmd);

	appendStringInfoString(&cmd, "CREATE_REPLICATION_SLOT ");
	appendQuotedIdentifier(&cmd, slotname);

	if (temporary)
		appendStringInfoString(&cmd, " TEMPORARY");

	if (conn->logical)
	{
		/*
		 * The plugin named here is the one recorded on the slot, so it also
		 * decides what a later START_REPLICATION decodes with.  pgoutput
		 * rejects replica identity CHANGE, which leaves a subscription unable
		 * to stream such a table at all; yboutput is the same protocol plus
		 * YugabyteDB's replica identities, and omitted columns reach the
		 * subscriber as ordinary unchanged-toast markers.
		 */
		appendStringInfo(&cmd, " LOGICAL %s ",
						 (IsYugaByteEnabled() && yb_subscription_use_yboutput) ?
						 YB_OUTPUT_PLUGIN : PG_OUTPUT_PLUGIN);
		if (use_new_options_syntax)
			appendStringInfoChar(&cmd, '(');
		if (two_phase)
		{
			appendStringInfoString(&cmd, "TWO_PHASE");
			if (use_new_options_syntax)
				appendStringInfoString(&cmd, ", ");
			else
				appendStringInfoChar(&cmd, ' ');
		}

		if (failover)
		{
			appendStringInfoString(&cmd, "FAILOVER");
			if (use_new_options_syntax)
				appendStringInfoString(&cmd, ", ");
			else
				appendStringInfoChar(&cmd, ' ');
		}

		if (use_new_options_syntax)
		{
			switch (snapshot_action)
			{
				case CRS_EXPORT_SNAPSHOT:
					appendStringInfoString(&cmd, "SNAPSHOT 'export'");
					break;
				case CRS_NOEXPORT_SNAPSHOT:
					appendStringInfoString(&cmd, "SNAPSHOT 'nothing'");
					break;
				case CRS_USE_SNAPSHOT:
					appendStringInfoString(&cmd, "SNAPSHOT 'use'");
					break;
			}
		}
		else
		{
			switch (snapshot_action)
			{
				case CRS_EXPORT_SNAPSHOT:
					appendStringInfoString(&cmd, "EXPORT_SNAPSHOT");
					break;
				case CRS_NOEXPORT_SNAPSHOT:
					appendStringInfoString(&cmd, "NOEXPORT_SNAPSHOT");
					break;
				case CRS_USE_SNAPSHOT:
					appendStringInfoString(&cmd, "USE_SNAPSHOT");
					break;
			}
		}

		/*
		 * YB: a HYBRID_TIME slot numbers its LSNs by commit hybrid time, so a
		 * position from one slot means the same on any other slot of the
		 * publisher.  The subscriber's durable progress relies on that.
		 */
		if (yb_walrcv_create_slot_hybrid_time)
			appendStringInfoString(&cmd, use_new_options_syntax ?
								   ", LSN_TYPE 'HYBRID_TIME'" : " HYBRID_TIME");
		yb_walrcv_create_slot_hybrid_time = false;

		if (use_new_options_syntax)
			appendStringInfoChar(&cmd, ')');
	}
	else
	{
		if (use_new_options_syntax)
			appendStringInfoString(&cmd, " PHYSICAL (RESERVE_WAL)");
		else
			appendStringInfoString(&cmd, " PHYSICAL RESERVE_WAL");
	}

	res = libpqsrv_exec(conn->streamConn,
						cmd.data,
						WAIT_EVENT_LIBPQWALRECEIVER_RECEIVE);
	pfree(cmd.data);

	if (PQresultStatus(res) != PGRES_TUPLES_OK)
		ereport(ERROR,
				(errcode(ERRCODE_PROTOCOL_VIOLATION),
				 errmsg("could not create replication slot \"%s\": %s",
						slotname, pchomp(PQerrorMessage(conn->streamConn)))));

	/* CREATE_REPLICATION_SLOT returns a single row with four columns */
	if (PQnfields(res) != 4 || PQntuples(res) != 1)
		ereport(ERROR,
				(errcode(ERRCODE_PROTOCOL_VIOLATION),
				 errmsg("invalid response from primary server"),
				 errdetail("Could not create replication slot \"%s\": got %d rows and %d fields, expected %d rows and %d fields.",
						   slotname, PQntuples(res), PQnfields(res), 1, 4)));

	if (lsn)
		*lsn = DatumGetLSN(DirectFunctionCall1Coll(pg_lsn_in, InvalidOid,
												   CStringGetDatum(PQgetvalue(res, 0, 1))));

	if (!PQgetisnull(res, 0, 2))
		snapshot = pstrdup(PQgetvalue(res, 0, 2));
	else
		snapshot = NULL;

	PQclear(res);

	return snapshot;
}

/*
 * Change the definition of the replication slot.
 */
static void
libpqrcv_alter_slot(WalReceiverConn *conn, const char *slotname,
					const bool *failover, const bool *two_phase)
{
	StringInfoData cmd;
	PGresult   *res;

	initStringInfo(&cmd);
	appendStringInfoString(&cmd, "ALTER_REPLICATION_SLOT ");
	appendQuotedIdentifier(&cmd, slotname);
	appendStringInfoString(&cmd, " ( ");

	if (failover)
		appendStringInfo(&cmd, "FAILOVER %s",
						 *failover ? "true" : "false");

	if (failover && two_phase)
		appendStringInfoString(&cmd, ", ");

	if (two_phase)
		appendStringInfo(&cmd, "TWO_PHASE %s",
						 *two_phase ? "true" : "false");

	appendStringInfoString(&cmd, " );");

	res = libpqsrv_exec(conn->streamConn, cmd.data,
						WAIT_EVENT_LIBPQWALRECEIVER_RECEIVE);
	pfree(cmd.data);

	if (PQresultStatus(res) != PGRES_COMMAND_OK)
		ereport(ERROR,
				(errcode(ERRCODE_PROTOCOL_VIOLATION),
				 errmsg("could not alter replication slot \"%s\": %s",
						slotname, pchomp(PQerrorMessage(conn->streamConn)))));

	PQclear(res);
}

/*
 * Return PID of remote backend process.
 */
static pid_t
libpqrcv_get_backend_pid(WalReceiverConn *conn)
{
	return PQbackendPID(conn->streamConn);
}

/*
 * Convert tuple query result to tuplestore.
 */
static void
libpqrcv_processTuples(PGresult *pgres, WalRcvExecResult *walres,
					   const int nRetTypes, const Oid *retTypes)
{
	int			tupn;
	int			coln;
	int			nfields = PQnfields(pgres);
	HeapTuple	tuple;
	AttInMetadata *attinmeta;
	MemoryContext rowcontext;
	MemoryContext oldcontext;

	/* Make sure we got expected number of fields. */
	if (nfields != nRetTypes)
		ereport(ERROR,
				(errcode(ERRCODE_PROTOCOL_VIOLATION),
				 errmsg("invalid query response"),
				 errdetail("Expected %d fields, got %d fields.",
						   nRetTypes, nfields)));

	walres->tuplestore = tuplestore_begin_heap(true, false, work_mem);

	/* Create tuple descriptor corresponding to expected result. */
	walres->tupledesc = CreateTemplateTupleDesc(nRetTypes);
	for (coln = 0; coln < nRetTypes; coln++)
		TupleDescInitEntry(walres->tupledesc, (AttrNumber) coln + 1,
						   PQfname(pgres, coln), retTypes[coln], -1, 0);
	TupleDescFinalize(walres->tupledesc);
	attinmeta = TupleDescGetAttInMetadata(walres->tupledesc);

	/* No point in doing more here if there were no tuples returned. */
	if (PQntuples(pgres) == 0)
		return;

	/* Create temporary context for local allocations. */
	rowcontext = AllocSetContextCreate(CurrentMemoryContext,
									   "libpqrcv query result context",
									   ALLOCSET_DEFAULT_SIZES);

	/* Process returned rows. */
	for (tupn = 0; tupn < PQntuples(pgres); tupn++)
	{
		char	   *cstrs[MaxTupleAttributeNumber];

		CHECK_FOR_INTERRUPTS();

		/* Do the allocations in temporary context. */
		oldcontext = MemoryContextSwitchTo(rowcontext);

		/*
		 * Fill cstrs with null-terminated strings of column values.
		 */
		for (coln = 0; coln < nfields; coln++)
		{
			if (PQgetisnull(pgres, tupn, coln))
				cstrs[coln] = NULL;
			else
				cstrs[coln] = PQgetvalue(pgres, tupn, coln);
		}

		/* Convert row to a tuple, and add it to the tuplestore */
		tuple = BuildTupleFromCStrings(attinmeta, cstrs);
		tuplestore_puttuple(walres->tuplestore, tuple);

		/* Clean up */
		MemoryContextSwitchTo(oldcontext);
		MemoryContextReset(rowcontext);
	}

	MemoryContextDelete(rowcontext);
}

/*
 * Public interface for sending generic queries (and commands).
 *
 * This can only be called from process connected to database.
 */
static WalRcvExecResult *
libpqrcv_exec(WalReceiverConn *conn, const char *query,
			  const int nRetTypes, const Oid *retTypes)
{
	PGresult   *pgres = NULL;
	WalRcvExecResult *walres = palloc0_object(WalRcvExecResult);
	char	   *diag_sqlstate;

	if (MyDatabaseId == InvalidOid)
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("the query interface requires a database connection")));

	pgres = libpqsrv_exec(conn->streamConn,
						  query,
						  WAIT_EVENT_LIBPQWALRECEIVER_RECEIVE);

	switch (PQresultStatus(pgres))
	{
		case PGRES_TUPLES_OK:
		case PGRES_SINGLE_TUPLE:
		case PGRES_TUPLES_CHUNK:
			walres->status = WALRCV_OK_TUPLES;
			libpqrcv_processTuples(pgres, walres, nRetTypes, retTypes);
			break;

		case PGRES_COPY_IN:
			walres->status = WALRCV_OK_COPY_IN;
			break;

		case PGRES_COPY_OUT:
			walres->status = WALRCV_OK_COPY_OUT;
			break;

		case PGRES_COPY_BOTH:
			walres->status = WALRCV_OK_COPY_BOTH;
			break;

		case PGRES_COMMAND_OK:
			walres->status = WALRCV_OK_COMMAND;
			break;

			/* Empty query is considered error. */
		case PGRES_EMPTY_QUERY:
			walres->status = WALRCV_ERROR;
			walres->err = _("empty query");
			break;

		case PGRES_PIPELINE_SYNC:
		case PGRES_PIPELINE_ABORTED:
			walres->status = WALRCV_ERROR;
			walres->err = _("unexpected pipeline mode");
			break;

		case PGRES_NONFATAL_ERROR:
		case PGRES_FATAL_ERROR:
		case PGRES_BAD_RESPONSE:
			walres->status = WALRCV_ERROR;
			walres->err = pchomp(PQerrorMessage(conn->streamConn));
			diag_sqlstate = PQresultErrorField(pgres, PG_DIAG_SQLSTATE);
			if (diag_sqlstate)
				walres->sqlstate = MAKE_SQLSTATE(diag_sqlstate[0],
												 diag_sqlstate[1],
												 diag_sqlstate[2],
												 diag_sqlstate[3],
												 diag_sqlstate[4]);
			break;
	}

	PQclear(pgres);

	return walres;
}

/*
 * Given a List of strings, return it as single comma separated
 * string, quoting identifiers as needed.
 *
 * This is essentially the reverse of SplitIdentifierString.
 *
 * The caller should pfree the result.
 */
static char *
stringlist_to_identifierstr(List *strings)
{
	ListCell   *lc;
	StringInfoData res;
	bool		first = true;

	initStringInfo(&res);

	foreach(lc, strings)
	{
		char	   *val = strVal(lfirst(lc));

		if (first)
			first = false;
		else
			appendStringInfoChar(&res, ',');
		appendQuotedIdentifier(&res, val);
	}

	return res.data;
}

/*
 * YB: pull mode (yb_subscription_pull_mode).
 *
 * Polls run peek_binary_changes, which leaves the slot where it was: a poll
 * returns everything after the slot's confirmed position, so it repeats what
 * was handed out but not yet confirmed.  Those rows are dropped here by LSN,
 * which the virtual WAL assigns in the order it ships transactions.  That lets
 * the next poll be sent as soon as the previous one's rows arrive, so the
 * publisher decodes it while the apply worker applies them.  A confirmation is
 * get_binary_changes up to the flush position; get is not used to poll since it
 * confirms what it returns before the subscriber has committed it.
 *
 * The connection is in pipeline mode, each command followed by its own sync,
 * and receive never blocks: a result is taken once it has arrived.
 */

#define YB_PULL_PEEK "yb_pull_peek"
#define YB_PULL_CONFIRM "yb_pull_confirm"

static uint64
yb_pull_get_uint64(PGresult *res, int row, int col)
{
	uint64		v;

	if (PQgetlength(res, row, col) != sizeof(v))
		ereport(ERROR,
				(errcode(ERRCODE_PROTOCOL_VIOLATION),
				 errmsg("unexpected field length %d in a replication slot poll",
						PQgetlength(res, row, col))));
	memcpy(&v, PQgetvalue(res, row, col), sizeof(v));
	return pg_ntoh64(v);
}

static void
yb_pull_error(WalReceiverConn *conn, PGresult *res)
{
	char	   *err = pchomp(res ? PQresultErrorMessage(res) :
							 PQerrorMessage(conn->streamConn));

	PQclear(res);
	ereport(ERROR,
			(errcode(ERRCODE_CONNECTION_FAILURE),
			 errmsg("could not poll replication slot %s on the publisher: %s",
					conn->yb_pull_slot, err)));
}

/* Wait for a command sent before pipeline mode is entered. */
static PGresult *
yb_pull_finish(WalReceiverConn *conn, ExecStatusType expect)
{
	PGresult   *res = NULL;
	PGresult   *next;

	while ((next = libpqsrv_get_result(conn->streamConn,
									   WAIT_EVENT_LIBPQWALRECEIVER_RECEIVE)) != NULL)
	{
		PQclear(res);
		res = next;
	}
	if (PQresultStatus(res) != expect)
		yb_pull_error(conn, res);
	return res;
}

static PGresult *
yb_pull_exec(WalReceiverConn *conn, const char *query, ExecStatusType expect)
{
	if (!PQsendQueryParams(conn->streamConn, query, 0, NULL, NULL, NULL, NULL,
						   1 /* binary results */ ))
		yb_pull_error(conn, NULL);
	return yb_pull_finish(conn, expect);
}

static void
yb_pull_send_cmd(WalReceiverConn *conn, YbPullCmd cmd, const char *param)
{
	const char *stmt = cmd == YB_PULL_CMD_PEEK ? YB_PULL_PEEK : YB_PULL_CONFIRM;

	Assert(conn->yb_pull_ninflight < lengthof(conn->yb_pull_inflight));
	if (!PQsendQueryPrepared(conn->streamConn, stmt, 1, &param, NULL, NULL,
							 1 /* binary results */ ) ||
		!PQpipelineSync(conn->streamConn))
		yb_pull_error(conn, NULL);
	conn->yb_pull_inflight[(conn->yb_pull_head + conn->yb_pull_ninflight) %
						   lengthof(conn->yb_pull_inflight)] = cmd;
	conn->yb_pull_ninflight++;
	if (cmd == YB_PULL_CMD_PEEK)
		conn->yb_pull_peek_inflight = true;
}

static void yb_pull_confirm(WalReceiverConn *conn, XLogRecPtr flush);

/*
 * Take the results that have arrived, without waiting.  Each command yields
 * its result, a NULL, then its sync.
 */
static void
yb_pull_collect(WalReceiverConn *conn)
{
	if (PQconsumeInput(conn->streamConn) == 0)
		ereport(ERROR,
				(errcode(ERRCODE_CONNECTION_FAILURE),
				 errmsg("lost the connection to the publisher: %s",
						pchomp(PQerrorMessage(conn->streamConn)))));

	while (conn->yb_pull_ninflight > 0 && !PQisBusy(conn->streamConn))
	{
		YbPullCmd	cmd = conn->yb_pull_inflight[conn->yb_pull_head];
		PGresult   *res;
		const char *sqlstate;
		MemoryContext oldcxt;

		/*
		 * A backend PGresult is freed with the memory context current when it
		 * is fetched, and a peek result is kept across messages
		 * (yb_pull_arrived, then yb_pull_res) until PQclear.
		 */
		oldcxt = MemoryContextSwitchTo(TopMemoryContext);
		res = PQgetResult(conn->streamConn);
		MemoryContextSwitchTo(oldcxt);

		if (res == NULL)
			continue;
		switch (PQresultStatus(res))
		{
			case PGRES_TUPLES_OK:
				if (cmd == YB_PULL_CMD_PEEK)
				{
					Assert(conn->yb_pull_arrived == NULL);
					conn->yb_pull_arrived = res;
				}
				else
				{
					PQclear(res);
					conn->yb_pull_confirmed_done = conn->yb_pull_confirmed;
				}
				break;
			case PGRES_PIPELINE_SYNC:
				PQclear(res);
				conn->yb_pull_head = (conn->yb_pull_head + 1) %
					lengthof(conn->yb_pull_inflight);
				conn->yb_pull_ninflight--;
				if (cmd == YB_PULL_CMD_PEEK)
				{
					conn->yb_pull_peek_inflight = false;
					if (conn->yb_pull_pending_flush > conn->yb_pull_confirmed)
						yb_pull_confirm(conn, conn->yb_pull_pending_flush);
				}
				else if (conn->yb_pull_confirm_failed)
					conn->yb_pull_confirm_failed = false;
				else if (conn->yb_pull_pending_flush > conn->yb_pull_confirmed)
					yb_pull_confirm(conn, conn->yb_pull_pending_flush);
				break;
			case PGRES_FATAL_ERROR:

				/*
				 * The slot is held by a session that has not finished yet,
				 * typically the poll a previous apply worker left in flight
				 * when it exited.  Not an apply error: try again later, the
				 * poll after the interval and the confirmation after it.
				 */
				sqlstate = PQresultErrorField(res, PG_DIAG_SQLSTATE);
				if (sqlstate && strcmp(sqlstate, "55006") == 0)
				{
					elog(DEBUG1, "replication slot %s is in use, will retry: %s",
						 conn->yb_pull_slot, pchomp(PQresultErrorMessage(res)));
					PQclear(res);
					if (cmd == YB_PULL_CMD_PEEK)
					{
						conn->yb_pull_idle = true;
						conn->yb_pull_last_poll = GetCurrentTimestamp();
					}
					else
					{
						conn->yb_pull_pending_flush =
							Max(conn->yb_pull_pending_flush, conn->yb_pull_confirmed);
						conn->yb_pull_confirmed = conn->yb_pull_confirmed_done;
						conn->yb_pull_confirm_failed = true;
					}
					break;
				}
				yb_pull_error(conn, res);
				break;
			default:
				yb_pull_error(conn, res);
		}
	}
}

/* Send the next poll if one is due and none is in flight or waiting. */
static void
yb_pull_maybe_poll(WalReceiverConn *conn)
{
	char		limit[32];
	int			max = yb_subscription_pull_max_changes;

	if (conn->yb_pull_peek_inflight || conn->yb_pull_arrived)
		return;
	if (conn->yb_pull_idle &&
		!TimestampDifferenceExceeds(conn->yb_pull_last_poll,
									GetCurrentTimestamp(),
									yb_subscription_pull_interval_ms))
		return;

	/*
	 * The rows handed out but not confirmed come back first: ask for that many
	 * more, or a poll could hold nothing new.
	 */
	if (max > 0)
	{
		conn->yb_pull_limit = max + conn->yb_pull_unconfirmed_rows;
		snprintf(limit, sizeof(limit), "%d", conn->yb_pull_limit);
	}
	else
		conn->yb_pull_limit = 0;
	yb_pull_send_cmd(conn, YB_PULL_CMD_PEEK, max > 0 ? limit : NULL);
	conn->yb_pull_last_poll = GetCurrentTimestamp();
}

/* Make the poll that has arrived the one being handed out. */
static void
yb_pull_take_arrived(WalReceiverConn *conn)
{
	PGresult   *res = conn->yb_pull_arrived;
	int			n = PQntuples(res);
	int			data_rows = 0;
	int			row;

	conn->yb_pull_arrived = NULL;
	conn->yb_pull_res = res;
	conn->yb_pull_row = 0;
	conn->yb_pull_gap = false;
	conn->yb_pull_safe_time = 0;
	conn->yb_pull_idle = true;
	conn->yb_pull_repeat_lsn = conn->yb_pull_seen_lsn;
	for (row = 0; row < n; row++)
	{
		if (PQgetisnull(res, row, 1))
			conn->yb_pull_safe_time = yb_pull_get_uint64(res, row, 2);
		else
		{
			XLogRecPtr	lsn = yb_pull_get_uint64(res, row, 0);

			data_rows++;
			if (lsn > conn->yb_pull_seen_lsn)
			{
				conn->yb_pull_seen_lsn = lsn;
				conn->yb_pull_unconfirmed_rows++;
				conn->yb_pull_idle = false;
			}
		}
	}

	/*
	 * Every commit at or before the hybrid time read ahead of the peek is in
	 * the result, unless the row limit cut the peek short.
	 */
	if (conn->yb_pull_limit > 0 && data_rows >= conn->yb_pull_limit)
		conn->yb_pull_safe_time = 0;
}

static void
yb_pull_start(WalReceiverConn *conn, const WalRcvStreamOptions *options)
{
	MemoryContext oldcxt = MemoryContextSwitchTo(TopMemoryContext);
	char	   *lit;
	char	   *pubnames;
	StringInfoData opts;
	char	   *query;
	PGresult   *res;

	lit = PQescapeLiteral(conn->streamConn, options->slotname,
						  strlen(options->slotname));
	pubnames = stringlist_to_identifierstr(options->proto.logical.publication_names);
	if (!lit || !pubnames)
		yb_pull_error(conn, NULL);
	conn->yb_pull_slot = pstrdup(lit);
	PQfreemem(lit);
	lit = PQescapeLiteral(conn->streamConn, pubnames, strlen(pubnames));
	if (!lit)
		yb_pull_error(conn, NULL);

	initStringInfo(&opts);
	appendStringInfo(&opts, "'proto_version', '%u', 'publication_names', %s",
					 options->proto.logical.proto_version, lit);
	PQfreemem(lit);
	pfree(pubnames);
	if (options->proto.logical.streaming_str)
		appendStringInfo(&opts, ", 'streaming', '%s'",
						 options->proto.logical.streaming_str);
	if (options->proto.logical.twophase)
		appendStringInfoString(&opts, ", 'two_phase', 'on'");
	if (options->proto.logical.binary)
		appendStringInfoString(&opts, ", 'binary', 'true'");
	conn->yb_pull_msg = makeStringInfo();
	MemoryContextSwitchTo(oldcxt);

	/*
	 * The peek's row limit depends on the hybrid time, so that it is read
	 * before the peek starts; it comes back as the last row, with a null xid.
	 */
	query = psprintf("WITH t AS MATERIALIZED "
					 "(SELECT pg_catalog.yb_get_current_hybrid_time_lsn() AS ht) "
					 "SELECT c.lsn, c.xid, c.data FROM t, "
					 "pg_catalog.pg_logical_slot_peek_binary_changes(%s, NULL, "
					 "$1::int4 + 0 * (t.ht %% 2)::int4, %s) c "
					 "UNION ALL SELECT NULL, NULL, pg_catalog.int8send(t.ht) FROM t",
					 conn->yb_pull_slot, opts.data);
	if (!PQsendPrepare(conn->streamConn, YB_PULL_PEEK, query, 0, NULL))
		yb_pull_error(conn, NULL);
	PQclear(yb_pull_finish(conn, PGRES_COMMAND_OK));
	pfree(query);

	query = psprintf("SELECT count(*) FROM "
					 "pg_catalog.pg_logical_slot_get_binary_changes(%s, $1::pg_lsn, NULL, %s)",
					 conn->yb_pull_slot, opts.data);
	if (!PQsendPrepare(conn->streamConn, YB_PULL_CONFIRM, query, 0, NULL))
		yb_pull_error(conn, NULL);
	PQclear(yb_pull_finish(conn, PGRES_COMMAND_OK));
	pfree(query);
	pfree(opts.data);

	/*
	 * Confirming a position at or before the slot's own would move it back,
	 * so start from what the slot has.
	 */
	query = psprintf("SELECT confirmed_flush_lsn FROM pg_catalog.pg_replication_slots "
					 "WHERE slot_name = %s", conn->yb_pull_slot);
	res = yb_pull_exec(conn, query, PGRES_TUPLES_OK);
	pfree(query);
	if (PQntuples(res) != 1)
	{
		PQclear(res);
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_OBJECT),
				 errmsg("replication slot %s does not exist on the publisher",
						conn->yb_pull_slot)));
	}
	conn->yb_pull_confirmed = PQgetisnull(res, 0, 0) ? InvalidXLogRecPtr :
		yb_pull_get_uint64(res, 0, 0);
	conn->yb_pull_confirmed_done = conn->yb_pull_confirmed;
	PQclear(res);

	if (!PQenterPipelineMode(conn->streamConn))
		yb_pull_error(conn, NULL);
	conn->yb_pull_idle = false;
}

static int
yb_pull_receive(WalReceiverConn *conn, char **buffer, pgsocket *wait_fd)
{
	StringInfo	msg = conn->yb_pull_msg;
	PGresult   *res;

	*wait_fd = PQsocket(conn->streamConn);

	for (;;)
	{
		if (conn->yb_pull_res == NULL)
		{
			yb_pull_collect(conn);
			if (conn->yb_pull_arrived == NULL)
			{
				yb_pull_maybe_poll(conn);
				return 0;
			}
			yb_pull_take_arrived(conn);
			/* Overlap: the publisher decodes the next poll during apply. */
			yb_pull_maybe_poll(conn);
		}

		res = conn->yb_pull_res;
		while (conn->yb_pull_row < PQntuples(res))
		{
			int			row = conn->yb_pull_row++;
			XLogRecPtr	lsn;

			if (PQgetisnull(res, row, 1))
				continue;
			/*
			 * Rows of one transaction can share an LSN, so compare with the
			 * earlier polls only: a poll holds whole transactions.
			 */
			lsn = yb_pull_get_uint64(res, row, 0);
			if (lsn <= conn->yb_pull_repeat_lsn)
				continue;

			conn->yb_pull_handed = true;
			resetStringInfo(msg);
			pq_sendbyte(msg, 'w');
			pq_sendint64(msg, lsn);
			pq_sendint64(msg, lsn);
			pq_sendint64(msg, GetCurrentTimestamp());
			appendBinaryStringInfo(msg, PQgetvalue(res, row, 2),
								   PQgetlength(res, row, 2));
			*buffer = msg->data;
			return msg->len;
		}

		/*
		 * The safe time, as a keepalive that asks for no reply and reports no
		 * position of its own.  The apply worker takes a keepalive's time only
		 * between batches and closes a batch when nothing more is available, so
		 * report that once first.
		 */
		if (conn->yb_pull_safe_time != 0)
		{
			if (conn->yb_pull_handed && !conn->yb_pull_gap)
			{
				conn->yb_pull_gap = true;
				SetLatch(MyLatch);
				return 0;
			}
			resetStringInfo(msg);
			pq_sendbyte(msg, 'k');
			pq_sendint64(msg, InvalidXLogRecPtr);
			pq_sendint64(msg, (int64) conn->yb_pull_safe_time);
			pq_sendbyte(msg, 0);
			conn->yb_pull_safe_time = 0;
			conn->yb_pull_handed = false;
			*buffer = msg->data;
			return msg->len;
		}

		PQclear(res);
		conn->yb_pull_res = NULL;
	}
}

static void
yb_pull_confirm(WalReceiverConn *conn, XLogRecPtr flush)
{
	char		lsn[32];

	snprintf(lsn, sizeof(lsn), "%X/%X", LSN_FORMAT_ARGS(flush));
	yb_pull_send_cmd(conn, YB_PULL_CMD_CONFIRM, lsn);
	conn->yb_pull_confirmed = flush;
	if (flush >= conn->yb_pull_seen_lsn)
		conn->yb_pull_unconfirmed_rows = 0;
}

/*
 * Only a standby status update has a pull-mode equivalent: confirming its
 * flush position.  One confirmation is in flight at a time; a position that
 * arrives meanwhile is sent when it completes.
 */
static void
yb_pull_send(WalReceiverConn *conn, const char *buffer, int nbytes)
{
	XLogRecPtr	flush;
	int			i;

	if (nbytes < 1 + 2 * sizeof(int64) || buffer[0] != 'r')
		return;
	memcpy(&flush, buffer + 1 + sizeof(int64), sizeof(flush));
	flush = pg_ntoh64(flush);
	if (flush <= conn->yb_pull_confirmed)
		return;
	for (i = 0; i < conn->yb_pull_ninflight; i++)
		if (conn->yb_pull_inflight[(conn->yb_pull_head + i) %
								   lengthof(conn->yb_pull_inflight)] ==
			YB_PULL_CMD_CONFIRM)
		{
			conn->yb_pull_pending_flush = Max(conn->yb_pull_pending_flush, flush);
			return;
		}
	yb_pull_confirm(conn, flush);
}
