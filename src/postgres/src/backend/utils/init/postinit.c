/*-------------------------------------------------------------------------
 *
 * postinit.c
 *	  postgres initialization utilities
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 *
 * IDENTIFICATION
 *	  src/backend/utils/init/postinit.c
 *
 * The following only applies to changes made to this file as part of
 * YugabyteDB development.
 *
 * Portions Copyright (c) YugabyteDB, Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License"); you
 * may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or
 * implied.  See the License for the specific language governing
 * permissions and limitations under the License.
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <ctype.h>
#include <fcntl.h>
#include <unistd.h>

#include "access/genam.h"
#include "access/heapam.h"
#include "access/htup_details.h"
#include "access/session.h"
#include "access/tableam.h"
#include "access/xact.h"
#include "access/xlog.h"
#include "access/xloginsert.h"
#include "catalog/namespace.h"
#include "catalog/pg_authid.h"
#include "catalog/pg_collation.h"
#include "catalog/pg_database.h"
#include "catalog/pg_db_role_setting.h"
#include "catalog/pg_tablespace.h"
#include "libpq/auth.h"
#include "libpq/libpq-be.h"
#include "mb/pg_wchar.h"
#include "miscadmin.h"
#include "pgstat.h"
#include "port/pg_bitutils.h"
#include "postmaster/autovacuum.h"
#include "postmaster/postmaster.h"
#include "replication/slot.h"
#include "replication/slotsync.h"
#include "replication/walsender.h"
#include "storage/aio_subsys.h"
#include "storage/bufmgr.h"
#include "storage/fd.h"
#include "storage/ipc.h"
#include "storage/lmgr.h"
#include "storage/proc.h"
#include "storage/procarray.h"
#include "storage/procnumber.h"
#include "storage/procsignal.h"
#include "storage/sinvaladt.h"
#include "storage/smgr.h"
#include "storage/sync.h"
#include "tcop/backend_startup.h"
#include "tcop/tcopprot.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/guc_hooks.h"
#include "utils/injection_point.h"
#include "utils/memutils.h"
#include "utils/pg_locale.h"
#include "utils/portal.h"
#include "utils/ps_status.h"
#include "utils/snapmgr.h"
#include "utils/syscache.h"
#include "utils/timeout.h"

/* YB includes */
#include "catalog/pg_auth_members.h"
#include "catalog/pg_yb_catalog_version.h"
#include "catalog/pg_yb_logical_client_version.h"
#include "catalog/pg_yb_profile.h"
#include "catalog/pg_yb_role_profile.h"
#include "catalog/pg_yb_tablegroup.h"
#include "catalog/yb_catalog_version.h"
#include "catalog/yb_logical_client_version.h"
#include "commands/dbcommands.h"
#include "utils/catcache.h"
#include "utils/yb_inheritscache.h"
#include "yb/yql/pggate/ybc_gflags.h"
#include "yb_ash.h"
#include <poll.h>

/* has this backend called EmitConnectionWarnings()? */
static bool ConnectionWarningsEmitted;

typedef struct ConnectionWarning
{
	char	   *message;
	char	   *detail;
	ConnectionWarningFilter filter;
} ConnectionWarning;

/* warnings to send via EmitConnectionWarnings() */
static List *ConnectionWarnings;

static HeapTuple GetDatabaseTuple(const char *dbname);
static HeapTuple GetDatabaseTupleByOid(Oid dboid);
static void PerformAuthentication(Port *port);
static void CheckMyDatabase(const char *name, bool am_superuser, bool override_allow_connections);
static void ShutdownPostgres(int code, Datum arg);
static void StatementTimeoutHandler(void);
static void LockTimeoutHandler(void);
static void IdleInTransactionSessionTimeoutHandler(void);
static void TransactionTimeoutHandler(void);
static void IdleSessionTimeoutHandler(void);
static void IdleStatsUpdateTimeoutHandler(void);
static void ClientCheckTimeoutHandler(void);
static bool ThereIsAtLeastOneRole(void);
static void process_startup_options(Port *port, bool am_superuser);
static void process_settings(Oid databaseid, Oid roleid);
static void EmitConnectionWarnings(void);

/* YB functions */
static void YbEmitAuthPassthroughConnectionWarnings(void);
static void YbPresetDatabaseCollation(HeapTuple tuple);
static void YbEnableStartupClientConnectionCheck(void);
static void YbDisableStartupClientConnectionCheck(void);
static void YbCheckClientConnectionFromSignalHandler(void);

static long YbNumAuthorizedConnections = 0L;

/*
 * Set while InitPostgres runs with the client connection check armed; see
 * YbEnableStartupClientConnectionCheck.
 */
static volatile sig_atomic_t yb_startup_client_connection_check = false;

/*** InitPostgres support ***/


/*
 * GetDatabaseTuple -- fetch the pg_database row for a database
 *
 * This is used during backend startup when we don't yet have any access to
 * system catalogs in general.  In the worst case, we can seqscan pg_database
 * using nothing but the hard-wired descriptor that relcache.c creates for
 * pg_database.  In more typical cases, relcache.c was able to load
 * descriptors for both pg_database and its indexes from the shared relcache
 * cache file, and so we can do an indexscan.  criticalSharedRelcachesBuilt
 * tells whether we got the cached descriptors.
 */
static HeapTuple
GetDatabaseTuple(const char *dbname)
{
	HeapTuple	tuple;
	Relation	relation;
	SysScanDesc scan;
	ScanKeyData key[1];

	/*
	 * form a scan key
	 */
	ScanKeyInit(&key[0],
				Anum_pg_database_datname,
				BTEqualStrategyNumber, F_NAMEEQ,
				CStringGetDatum(dbname));

	/*
	 * Open pg_database and fetch a tuple.  Force heap scan if we haven't yet
	 * built the critical shared relcache entries (i.e., we're starting up
	 * without a shared relcache cache file).
	 */
	relation = table_open(DatabaseRelationId, AccessShareLock);
	scan = systable_beginscan(relation, DatabaseNameIndexId,
							  criticalSharedRelcachesBuilt,
							  NULL,
							  1, key);

	tuple = systable_getnext(scan);

	/* Must copy tuple before releasing buffer */
	if (HeapTupleIsValid(tuple))
		tuple = heap_copytuple(tuple);

	/* all done */
	systable_endscan(scan);
	table_close(relation, AccessShareLock);

	return tuple;
}

/*
 * GetDatabaseTupleByOid -- as above, but search by database OID
 */
static HeapTuple
GetDatabaseTupleByOid(Oid dboid)
{
	HeapTuple	tuple;
	Relation	relation;
	SysScanDesc scan;
	ScanKeyData key[1];

	/*
	 * form a scan key
	 */
	ScanKeyInit(&key[0],
				Anum_pg_database_oid,
				BTEqualStrategyNumber, F_OIDEQ,
				ObjectIdGetDatum(dboid));

	/*
	 * Open pg_database and fetch a tuple.  Force heap scan if we haven't yet
	 * built the critical shared relcache entries (i.e., we're starting up
	 * without a shared relcache cache file).
	 */
	relation = table_open(DatabaseRelationId, AccessShareLock);
	scan = systable_beginscan(relation, DatabaseOidIndexId,
							  criticalSharedRelcachesBuilt,
							  NULL,
							  1, key);

	tuple = systable_getnext(scan);

	/* Must copy tuple before releasing buffer */
	if (HeapTupleIsValid(tuple))
		tuple = heap_copytuple(tuple);

	/* all done */
	systable_endscan(scan);
	table_close(relation, AccessShareLock);

	return tuple;
}


/*
 * PerformAuthentication -- authenticate a remote client
 *
 * returns: nothing.  Will not return at all if there's any failure.
 */
static void
PerformAuthentication(Port *port)
{
	/* This should be set already, but let's make sure */
	ClientAuthInProgress = true;	/* limit visibility of log messages */

	/*
	 * In EXEC_BACKEND case, we didn't inherit the contents of pg_hba.conf
	 * etcetera from the postmaster, and have to load them ourselves.
	 *
	 * FIXME: [fork/exec] Ugh.  Is there a way around this overhead?
	 */
#ifdef EXEC_BACKEND

	/*
	 * load_hba() and load_ident() want to work within the PostmasterContext,
	 * so create that if it doesn't exist (which it won't).  We'll delete it
	 * again later, in PostgresMain.
	 */
	if (PostmasterContext == NULL)
		PostmasterContext = AllocSetContextCreate(TopMemoryContext,
												  "Postmaster",
												  ALLOCSET_DEFAULT_SIZES);

	if (!load_hba(NULL /* yb_validate_conf_file */ ))
	{
		/*
		 * It makes no sense to continue if we fail to load the HBA file,
		 * since there is no way to connect to the database in this case.
		 */
		ereport(FATAL,
		/* translator: %s is a configuration file */
				(errmsg("could not load %s", HbaFileName)));
	}

	if (!load_ident(NULL, NULL /* yb_validate_conf_file */ ))
	{
		/*
		 * It is ok to continue if we fail to load the IDENT file, although it
		 * means that you cannot log in using any of the authentication
		 * methods that need a user name mapping. load_ident() already logged
		 * the details of error to the log.
		 */
	}
#endif

	/* Capture authentication start time for logging */
	conn_timing.auth_start = GetCurrentTimestamp();

	/*
	 * Set up a timeout in case a buggy or malicious client fails to respond
	 * during authentication.  Since we're inside a transaction and might do
	 * database access, we have to use the statement_timeout infrastructure.
	 */
	enable_timeout_after(STATEMENT_TIMEOUT, AuthenticationTimeout * 1000);

	/*
	 * Now perform authentication exchange.
	 */
	set_ps_display("authentication");
	ClientAuthentication(port); /* might not return, if failure */

	/*
	 * Done with authentication.  Disable the timeout, and log if needed.
	 */
	disable_timeout(STATEMENT_TIMEOUT, false);

	/* Capture authentication end time for logging */
	conn_timing.auth_end = GetCurrentTimestamp();

	if (log_connections & LOG_CONNECTION_AUTHORIZATION)
	{
		StringInfoData logmsg;

		initStringInfo(&logmsg);
		if (am_walsender)
			appendStringInfo(&logmsg, _("replication connection authorized: user=%s"),
							 port->user_name);
		else
			appendStringInfo(&logmsg, _("connection authorized: user=%s"),
							 port->user_name);
		if (!am_walsender)
			appendStringInfo(&logmsg, _(" database=%s"), port->database_name);

		if (port->application_name != NULL)
			appendStringInfo(&logmsg, _(" application_name=%s"),
							 port->application_name);

#ifdef USE_SSL
		if (port->ssl_in_use)
			appendStringInfo(&logmsg, _(" SSL enabled (protocol=%s, cipher=%s, bits=%d)"),
							 be_tls_get_version(port),
							 be_tls_get_cipher(port),
							 be_tls_get_cipher_bits(port));
#endif
#ifdef ENABLE_GSS
		if (port->gss)
		{
			const char *princ = be_gssapi_get_princ(port);

			if (princ)
				appendStringInfo(&logmsg,
								 _(" GSS (authenticated=%s, encrypted=%s, delegated_credentials=%s, principal=%s)"),
								 be_gssapi_get_auth(port) ? _("yes") : _("no"),
								 be_gssapi_get_enc(port) ? _("yes") : _("no"),
								 be_gssapi_get_delegation(port) ? _("yes") : _("no"),
								 princ);
			else
				appendStringInfo(&logmsg,
								 _(" GSS (authenticated=%s, encrypted=%s, delegated_credentials=%s)"),
								 be_gssapi_get_auth(port) ? _("yes") : _("no"),
								 be_gssapi_get_enc(port) ? _("yes") : _("no"),
								 be_gssapi_get_delegation(port) ? _("yes") : _("no"));
		}
#endif

		ereport(LOG, errmsg_internal("%s", logmsg.data));
		pfree(logmsg.data);
	}

	if (IsYugaByteEnabled())
		YbNumAuthorizedConnections++;

	set_ps_display("startup");

	ClientAuthInProgress = false;	/* client_min_messages is active now */
}

void
YbLogAuthPassthroughConnReceived(struct Port *port)
{
	/*
	 * YB: Now we issue the Log_connections message, if wanted.
	 * Conn Mgr does not provide the port number, so we only log the host.
	 */

	if (log_connections)
		ereport(LOG,
				(errmsg("connection received (Auth Passthrough): host=%s",
						port->remote_host)));
}

/*
 * YbLogAuthPassthroughConnAuthenticated -- post-authentication bookkeeping
 * for connections authenticated via the auth passthrough path.
 *
 * Mirrors the logging and counter updates done in PerformAuthentication(),
 * adapted for logical connections through the connection manager.
 */
void
YbLogAuthPassthroughConnAuthenticated(Port *port)
{
	Assert(YbIsAuthPassthroughInProgress(port));
	/*
	 * YB: SSL details are not available for logical connections, so we only
	 * log that SSL is enabled on the CM-client side. Similarly, GSS is not
	 * supported with Connection Manager, so we don't log that either.
	 */
	if (log_connections)
	{
		StringInfoData logmsg;

		initStringInfo(&logmsg);
		if (am_walsender)
			appendStringInfo(&logmsg,
							 _("replication connection authorized: user=%s"),
							 port->user_name);
		else
			appendStringInfo(&logmsg, _("connection authorized: user=%s"),
							 port->user_name);
		if (!am_walsender)
			appendStringInfo(&logmsg, _(" database=%s"),
							 port->database_name);

		if (port->application_name != NULL)
			appendStringInfo(&logmsg, _(" application_name=%s"),
							 port->application_name);

		if (port->yb_is_ssl_enabled_in_logical_conn)
			appendStringInfo(&logmsg, _(" SSL enabled"));

		appendStringInfo(&logmsg, _(" (via Auth Passthrough)"));

		ereport(LOG, errmsg_internal("%s", logmsg.data));
		pfree(logmsg.data);
	}

	YbNumAuthorizedConnections++;
}

static int
YbHandleAuthPassthroughFailureAndGetElevel()
{
	Assert(YbIsAuthPassthroughInProgress(MyProcPort));

	MyProcPort->yb_has_auth_passthrough_finished = true;
	YbSendFatalForLogicalConnectionPacket();

	return YbAuthFailedErrorLevel(true /* auth_passthrough */ );
}

/*
 * YB: This function is essentially a copy of the first half of CheckMyDatabase.
 * This is used in the Auth Passthrough mode of Connection Manager to performs
 * checks on db CONNECT privileges during authentication, while avoiding
 * changing other state on the control backend.
 * This functions checks:
 *   1) Whether the supplied dbname matches the dboid
 *   2) Whether the database is accepting connections
 *   3) Whether the user has login privileges for this db
 *   4) Whether there is any collation version mismatch for the target db.
 *
 * Finally, we do update the client and server encoding GUCs but skip modifying
 * the lc_collate and lc_ctype GUCs (these will be set on the txn backend) to
 * avoid unnecessary state changes on the control backend as these will be done
 * on the appropriate transactional backend when the client fires a query.
 */
void
YbCheckMyDatabase(const char *name, bool am_superuser,
				  bool override_allow_connections, Oid db_oid)
{
	Assert(YbIsAuthPassthroughInProgress(MyProcPort));

	HeapTuple	tup;
	Form_pg_database dbform;
	Datum		datum;
	bool		isnull;
	char	   *collate;
	char	   *iculocale;

	/*
	 * YB: Connection Manager Authentication Passthrough mode specific:
	 * Flush cached pg_database entries.  The control backend tracks its own
	 * database's catalog version, so it never sees invalidations triggered by
	 * DDL in other databases (e.g. ALTER DATABASE ... REFRESH COLLATION
	 * VERSION).  Since we may be looking up any database here, a stale entry
	 * would silently return outdated attribute values.
	 */
	CatalogCacheFlushCatalog(DatabaseRelationId);

	/*
	 * The caller resolves the name with missing_ok, so an unknown database
	 * arrives here as InvalidOid.  Report it as InitPostgres does.
	 */
	if (!OidIsValid(db_oid))
	{
		ereport(YbHandleAuthPassthroughFailureAndGetElevel(),
				(errcode(ERRCODE_UNDEFINED_DATABASE),
				 errmsg("database \"%s\" does not exist", name)));
		return;
	}

	/* Fetch our pg_database row normally, via syscache */
	tup = SearchSysCache1(DATABASEOID, ObjectIdGetDatum(db_oid));
	if (!HeapTupleIsValid(tup))
	{
		elog(YbHandleAuthPassthroughFailureAndGetElevel(),
			 "cache lookup failed for database %u", db_oid);
		return;
	}
	dbform = (Form_pg_database) GETSTRUCT(tup);

	/* This recheck is strictly paranoia */
	if (strcmp(name, NameStr(dbform->datname)) != 0)
	{
		ereport(YbHandleAuthPassthroughFailureAndGetElevel(),
				(errcode(ERRCODE_UNDEFINED_DATABASE),
				 errmsg("database \"%s\" has disappeared from pg_database", name),
				 errdetail("Database OID %u now seems to belong to \"%s\".", db_oid,
						   NameStr(dbform->datname))));

		ReleaseSysCache(tup);
		return;
	}

	/*
	 * Check permissions to connect to the database.
	 *
	 * These checks are not enforced when in standalone mode, so that there is
	 * a way to recover from disabling all access to all databases, for
	 * example "UPDATE pg_database SET datallowconn = false;".
	 */
	if (IsUnderPostmaster)
	{
		/*
		 * Check that the database is currently allowing connections.
		 * (Background processes can override this test and the next one by
		 * setting override_allow_connections.)
		 */
		if (!dbform->datallowconn && !override_allow_connections)
		{
			ereport(YbHandleAuthPassthroughFailureAndGetElevel(),
					(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
					 errmsg("database \"%s\" is not currently accepting "
							"connections",
							name)));

			ReleaseSysCache(tup);
			return;
		}

		/*
		 * Check privilege to connect to the database.  (The am_superuser test
		 * is redundant, but since we have the flag, might as well check it
		 * and save a few cycles.)
		 */
		if (!am_superuser && !override_allow_connections &&
			object_aclcheck(DatabaseRelationId, db_oid, GetUserId(), ACL_CONNECT) !=
			ACLCHECK_OK)
		{
			ereport(YbHandleAuthPassthroughFailureAndGetElevel(),
					(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
					 errmsg("permission denied for database \"%s\"", name),
					 errdetail("User does not have CONNECT privilege.")));

			ReleaseSysCache(tup);
			return;
		}

		/*
		 * Check connection limit for this database.  We enforce the limit
		 * only for regular backends, since other process types have their own
		 * PGPROC pools.
		 *
		 * There is a race condition here --- we create our PGPROC before
		 * checking for other PGPROCs.  If two backends did this at about the
		 * same time, they might both think they were over the limit, while
		 * ideally one should succeed and one fail.  Getting that to work
		 * exactly seems more trouble than it is worth, however; instead we
		 * just document that the connection limit is approximate.
		 */
		if (dbform->datconnlimit >= 0 && AmRegularBackendProcess() &&
			!am_superuser && CountDBConnections(db_oid) > dbform->datconnlimit)
		{
			ereport(YbHandleAuthPassthroughFailureAndGetElevel(),
					(errcode(ERRCODE_TOO_MANY_CONNECTIONS),
					 errmsg("too many connections for database \"%s\"", name)));

			ReleaseSysCache(tup);
			return;
		}
	}

	/*
	 * OK, we're golden.  Next to-do item is to save the encoding info out of
	 * the pg_database tuple.
	 *
	 * YB: Ideally, during an Auth Passthrough authentication, GUC modifications
	 * need to:
	 *   - Set the current value of the GUC (change visible on calling SHOW)
	 *   - Be reported to the client *only if* they were
	 *       - set by the client (startup packet); or
	 *       - marked to be reported by default (GUC_REPORT).
	 *   - Not set the GUC default (GUC sources >= PGC_S_INTERACTIVE)
	 *
	 * However, here we make an exception to the last rule as this setting is
	 * done for every authentication before any text encoding conversion is
	 * done. Conversely, these encoding set calls need to be here because both
	 * these vars are GUC_REPORT, and will always be reported back to the
	 * client.
	 *
	 * Thus, every incoming client sees the encoding set for their supplied db
	 * only (or encoding set via startup packet, if suppliec).
	 */
	SetDatabaseEncoding(dbform->encoding);
	/* Record it as a GUC internal option, too */
	SetConfigOption("server_encoding", GetDatabaseEncodingName(), PGC_INTERNAL,
					PGC_S_DYNAMIC_DEFAULT);
	/* If we have no other source of client_encoding, use server encoding */
	SetConfigOption("client_encoding", GetDatabaseEncodingName(), PGC_BACKEND,
					PGC_S_DYNAMIC_DEFAULT);

	/*
	 * Check collation version.  See similar code in CheckMyDatabase() and
	 * pg_newlocale_from_collation().  Note that here we warn instead of error
	 * in any case, so that we don't prevent connecting.
	 */
	datum = SysCacheGetAttr(DATABASEOID, tup, Anum_pg_database_datcollate,
							&isnull);
	Assert(!isnull);
	collate = TextDatumGetCString(datum);

	if (dbform->datlocprovider == COLLPROVIDER_LIBC)
		iculocale = NULL;
	else
	{
		datum = SysCacheGetAttrNotNull(DATABASEOID, tup,
									   Anum_pg_database_datlocale);
		iculocale = TextDatumGetCString(datum);
	}

	datum = SysCacheGetAttr(DATABASEOID, tup, Anum_pg_database_datcollversion,
							&isnull);
	if (!isnull)
	{
		char	   *actual_versionstr;
		char	   *collversionstr;

		collversionstr = TextDatumGetCString(datum);

		actual_versionstr = get_collation_actual_version(dbform->datlocprovider,
														  dbform->datlocprovider == COLLPROVIDER_LIBC ? collate : iculocale);
		if (!actual_versionstr)
			/* should not happen */
			elog(WARNING,
				 "database \"%s\" has no actual collation version, but a version was recorded",
				 name);
		else if (strcmp(actual_versionstr, collversionstr) != 0)
			ereport(WARNING,
					(errmsg("database \"%s\" has a collation version mismatch",
							name),
					 errdetail("The database was created using collation version %s, "
							   "but the operating system provides version %s.",
							   collversionstr, actual_versionstr),
					 errhint("Rebuild all objects in this database that use the default collation and run "
							 "ALTER DATABASE %s REFRESH COLLATION VERSION, "
							 "or build PostgreSQL with the right library version.",
							 quote_identifier(name))));
	}

	ReleaseSysCache(tup);
}

/*
 * CheckMyDatabase -- fetch information from the pg_database entry for our DB
 */
static void
CheckMyDatabase(const char *name, bool am_superuser, bool override_allow_connections)
{
	HeapTuple	tup;
	Form_pg_database dbform;
	Datum		datum;
	bool		isnull;
	char	   *collate;
	char	   *ctype;

	/* Fetch our pg_database row normally, via syscache */
	tup = SearchSysCache1(DATABASEOID, ObjectIdGetDatum(MyDatabaseId));
	if (!HeapTupleIsValid(tup))
		elog(ERROR, "cache lookup failed for database %u", MyDatabaseId);
	dbform = (Form_pg_database) GETSTRUCT(tup);

	/* This recheck is strictly paranoia */
	if (strcmp(name, NameStr(dbform->datname)) != 0)
		ereport(FATAL,
				(errcode(ERRCODE_UNDEFINED_DATABASE),
				 errmsg("database \"%s\" has disappeared from pg_database",
						name),
				 errdetail("Database OID %u now seems to belong to \"%s\".",
						   MyDatabaseId, NameStr(dbform->datname))));

	/*
	 * Check permissions to connect to the database.
	 *
	 * These checks are not enforced when in standalone mode, so that there is
	 * a way to recover from disabling all access to all databases, for
	 * example "UPDATE pg_database SET datallowconn = false;".
	 */
	if (IsUnderPostmaster)
	{
		/*
		 * Check that the database is currently allowing connections.
		 * (Background processes can override this test and the next one by
		 * setting override_allow_connections.)
		 */
		if (!dbform->datallowconn && !override_allow_connections)
			ereport(FATAL,
					(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
					 errmsg("database \"%s\" is not currently accepting connections",
							name)));

		/*
		 * Check privilege to connect to the database.  (The am_superuser test
		 * is redundant, but since we have the flag, might as well check it
		 * and save a few cycles.)
		 */
		if (!am_superuser && !override_allow_connections &&
			object_aclcheck(DatabaseRelationId, MyDatabaseId, GetUserId(),
							ACL_CONNECT) != ACLCHECK_OK)
			ereport(FATAL,
					(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
					 errmsg("permission denied for database \"%s\"", name),
					 errdetail("User does not have CONNECT privilege.")));

		/*
		 * Check connection limit for this database.  We enforce the limit
		 * only for regular backends, since other process types have their own
		 * PGPROC pools.
		 *
		 * There is a race condition here --- we create our PGPROC before
		 * checking for other PGPROCs.  If two backends did this at about the
		 * same time, they might both think they were over the limit, while
		 * ideally one should succeed and one fail.  Getting that to work
		 * exactly seems more trouble than it is worth, however; instead we
		 * just document that the connection limit is approximate.
		 */
		if (dbform->datconnlimit >= 0 &&
			AmRegularBackendProcess() &&
			!am_superuser &&
			CountDBConnections(MyDatabaseId) > dbform->datconnlimit)
			ereport(FATAL,
					(errcode(ERRCODE_TOO_MANY_CONNECTIONS),
					 errmsg("too many connections for database \"%s\"",
							name)));
	}

	/*
	 * OK, we're golden.  Next to-do item is to save the encoding info out of
	 * the pg_database tuple.
	 */
	SetDatabaseEncoding(dbform->encoding);
	/* Record it as a GUC internal option, too */
	SetConfigOption("server_encoding", GetDatabaseEncodingName(),
					PGC_INTERNAL, PGC_S_DYNAMIC_DEFAULT);
	/* If we have no other source of client_encoding, use server encoding */
	SetConfigOption("client_encoding", GetDatabaseEncodingName(),
					PGC_BACKEND, PGC_S_DYNAMIC_DEFAULT);

	/* assign locale variables */
	datum = SysCacheGetAttrNotNull(DATABASEOID, tup, Anum_pg_database_datcollate);
	collate = TextDatumGetCString(datum);
	datum = SysCacheGetAttrNotNull(DATABASEOID, tup, Anum_pg_database_datctype);
	ctype = TextDatumGetCString(datum);

	if (pg_perm_setlocale(LC_COLLATE, collate) == NULL)
		ereport(FATAL,
				(errmsg("database locale is incompatible with operating system"),
				 errdetail("The database was initialized with LC_COLLATE \"%s\", "
						   " which is not recognized by setlocale().", collate),
				 errhint("Recreate the database with another locale or install the missing locale.")));

	if (pg_perm_setlocale(LC_CTYPE, ctype) == NULL)
		ereport(FATAL,
				(errmsg("database locale is incompatible with operating system"),
				 errdetail("The database was initialized with LC_CTYPE \"%s\", "
						   " which is not recognized by setlocale().", ctype),
				 errhint("Recreate the database with another locale or install the missing locale.")));

	init_database_collation();

	/*
	 * Check collation version.  See similar code in
	 * pg_newlocale_from_collation().  Note that here we warn instead of error
	 * in any case, so that we don't prevent connecting.
	 */
	datum = SysCacheGetAttr(DATABASEOID, tup, Anum_pg_database_datcollversion,
							&isnull);
	if (!isnull)
	{
		char	   *actual_versionstr;
		char	   *collversionstr;
		char	   *locale;

		collversionstr = TextDatumGetCString(datum);

		if (dbform->datlocprovider == COLLPROVIDER_LIBC)
			locale = collate;
		else
		{
			datum = SysCacheGetAttrNotNull(DATABASEOID, tup, Anum_pg_database_datlocale);
			locale = TextDatumGetCString(datum);
		}

		actual_versionstr = get_collation_actual_version(dbform->datlocprovider, locale);
		if (!actual_versionstr)
			/* should not happen */
			elog(WARNING,
				 "database \"%s\" has no actual collation version, but a version was recorded",
				 name);
		else if (strcmp(actual_versionstr, collversionstr) != 0)
			ereport(WARNING,
					(errmsg("database \"%s\" has a collation version mismatch",
							name),
					 errdetail("The database was created using collation version %s, "
							   "but the operating system provides version %s.",
							   collversionstr, actual_versionstr),
					 errhint("Rebuild all objects in this database that use the default collation and run "
							 "ALTER DATABASE %s REFRESH COLLATION VERSION, "
							 "or build PostgreSQL with the right library version.",
							 quote_identifier(name))));
	}

	ReleaseSysCache(tup);
}


/*
 * pg_split_opts -- split a string of options and append it to an argv array
 *
 * The caller is responsible for ensuring the argv array is large enough.  The
 * maximum possible number of arguments added by this routine is
 * (strlen(optstr) + 1) / 2.
 *
 * Because some option values can contain spaces we allow escaping using
 * backslashes, with \\ representing a literal backslash.
 */
void
pg_split_opts(char **argv, int *argcp, const char *optstr)
{
	StringInfoData s;

	initStringInfo(&s);

	while (*optstr)
	{
		bool		last_was_escape = false;

		resetStringInfo(&s);

		/* skip over leading space */
		while (isspace((unsigned char) *optstr))
			optstr++;

		if (*optstr == '\0')
			break;

		/*
		 * Parse a single option, stopping at the first space, unless it's
		 * escaped.
		 */
		while (*optstr)
		{
			if (isspace((unsigned char) *optstr) && !last_was_escape)
				break;

			if (!last_was_escape && *optstr == '\\')
				last_was_escape = true;
			else
			{
				last_was_escape = false;
				appendStringInfoChar(&s, *optstr);
			}

			optstr++;
		}

		/* now store the option in the next argv[] position */
		argv[(*argcp)++] = pstrdup(s.data);
	}

	pfree(s.data);
}

/*
 * Initialize MaxBackends value from config options.
 *
 * This must be called after modules have had the chance to alter GUCs in
 * shared_preload_libraries and before shared memory size is determined.
 *
 * Note that in EXEC_BACKEND environment, the value is passed down from
 * postmaster to subprocesses via BackendParameters in SubPostmasterMain; only
 * postmaster itself and processes not under postmaster control should call
 * this.
 */
void
InitializeMaxBackends(void)
{
	Assert(MaxBackends == 0);

	/* Note that this does not include "auxiliary" processes */
	MaxBackends = MaxConnections + autovacuum_worker_slots +
		max_worker_processes + max_wal_senders + NUM_SPECIAL_WORKER_PROCS;

	if (MaxBackends > MAX_BACKENDS)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("too many server processes configured"),
				 errdetail("\"max_connections\" (%d) plus \"autovacuum_worker_slots\" (%d) plus \"max_worker_processes\" (%d) plus \"max_wal_senders\" (%d) must be less than %d.",
						   MaxConnections, autovacuum_worker_slots,
						   max_worker_processes, max_wal_senders,
						   MAX_BACKENDS - (NUM_SPECIAL_WORKER_PROCS - 1))));
}

/*
 * Initialize the number of fast-path lock slots in PGPROC.
 *
 * This must be called after modules have had the chance to alter GUCs in
 * shared_preload_libraries and before shared memory size is determined.
 */
void
InitializeFastPathLocks(void)
{
	/* Should be initialized only once. */
	Assert(FastPathLockGroupsPerBackend == 0);

	/*
	 * Based on the max_locks_per_transaction GUC, as that's a good indicator
	 * of the expected number of locks, figure out the value for
	 * FastPathLockGroupsPerBackend.  This must be a power-of-two.  We cap the
	 * value at FP_LOCK_GROUPS_PER_BACKEND_MAX and insist the value is at
	 * least 1.
	 *
	 * The default max_locks_per_transaction = 128 means 8 groups by default.
	 */
	FastPathLockGroupsPerBackend =
		Max(Min(pg_nextpower2_32(max_locks_per_xact) / FP_LOCK_SLOTS_PER_GROUP,
				FP_LOCK_GROUPS_PER_BACKEND_MAX), 1);

	/* Validate we did get a power-of-two */
	Assert(FastPathLockGroupsPerBackend ==
		   pg_nextpower2_32(FastPathLockGroupsPerBackend));
}

/*
 * Early initialization of a backend (either standalone or under postmaster).
 * This happens even before InitPostgres.
 *
 * This is separate from InitPostgres because it is also called by auxiliary
 * processes, such as the background writer process, which may not call
 * InitPostgres at all.
 */
void
BaseInit(void)
{
	Assert(MyProc != NULL);

	/*
	 * Initialize our input/output/debugging file descriptors.
	 */
	DebugFileOpen();

	/*
	 * Initialize file access. Done early so other subsystems can access
	 * files.
	 */
	InitFileAccess();

	/*
	 * Initialize statistics reporting. This needs to happen early to ensure
	 * that pgstat's shutdown callback runs after the shutdown callbacks of
	 * all subsystems that can produce stats (like e.g. transaction commits
	 * can).
	 */
	pgstat_initialize();

	/*
	 * Initialize AIO before infrastructure that might need to actually
	 * execute AIO.
	 */
	pgaio_init_backend();

	/* Do local initialization of storage and buffer managers */
	InitSync();
	smgrinit();
	InitBufferManagerAccess();

	/*
	 * Initialize temporary file access after pgstat, so that the temporary
	 * file shutdown hook can report temporary file statistics.
	 */
	InitTemporaryFileAccess();

	/*
	 * Initialize local buffers for WAL record construction, in case we ever
	 * try to insert XLOG.
	 */
	InitXLogInsert();

	/* Initialize lock manager's local structs */
	InitLockManagerAccess();

	/*
	 * Initialize replication slots after pgstat. The exit hook might need to
	 * drop ephemeral slots, which in turn triggers stats reporting.
	 */
	ReplicationSlotInitialize();
}


/* --------------------------------
 * InitPostgres
 *		Initialize POSTGRES.
 *
 * Parameters:
 *	in_dbname, dboid: specify database to connect to, as described below
 *	username, useroid: specify role to connect as, as described below
 *	flags:
 *	  - INIT_PG_LOAD_SESSION_LIBS to honor [session|local]_preload_libraries.
 *	  - INIT_PG_OVERRIDE_ALLOW_CONNS to connect despite !datallowconn.
 *	  - INIT_PG_OVERRIDE_ROLE_LOGIN to connect despite !rolcanlogin.
 *	out_dbname: optional output parameter, see below; pass NULL if not used
 *
 * The database can be specified by name, using the in_dbname parameter, or by
 * OID, using the dboid parameter.  Specify NULL or InvalidOid respectively
 * for the unused parameter.  If dboid is provided, the actual database
 * name can be returned to the caller in out_dbname.  If out_dbname isn't
 * NULL, it must point to a buffer of size NAMEDATALEN.
 *
 * Similarly, the role can be passed by name, using the username parameter,
 * or by OID using the useroid parameter.
 *
 * In bootstrap mode the database and username parameters are NULL/InvalidOid.
 * The autovacuum launcher process doesn't specify these parameters either,
 * because it only goes far enough to be able to read pg_database; it doesn't
 * connect to any particular database.  An autovacuum worker specifies a
 * database but not a username; conversely, a physical walsender specifies
 * username but not database.
 *
 * By convention, INIT_PG_LOAD_SESSION_LIBS should be passed in "flags" in
 * "interactive" sessions (including standalone backends), but not in
 * background processes such as autovacuum.  Note in particular that it
 * shouldn't be true in parallel worker processes; those have another
 * mechanism for replicating their leader's set of loaded libraries.
 *
 * We expect that InitProcess() was already called, so we already have a
 * PGPROC struct ... but it's not completely filled in yet.
 *
 * YB extension: yb_session_id. If greater than zero, connect local YbSession
 * to existing YBClientSession instance in TServer, rather than requesting new.
 * Helpful to initialize background worker backends that need to share state.
 *
 * Note:
 *		Be very careful with the order of calls in the InitPostgres function.
 * --------------------------------
 */
void
InitPostgres(const char *in_dbname, Oid dboid,
			 const char *username, Oid useroid,
			 uint32 flags,
			 char *out_dbname)
{
	YbInitPostgres(in_dbname, dboid, username, useroid,
				   flags, out_dbname, NULL);
}

static void
InitPostgresImpl(const char *in_dbname, Oid dboid,
				 const char *username, Oid useroid,
				 uint32 flags,
				 char *out_dbname,
				 const YbcPgInitPostgresInfo *yb_init_info,
				 bool *yb_sys_table_prefetching_started)
{
	bool		bootstrap = IsBootstrapProcessingMode();
	bool		am_superuser;
	char	   *fullpath;
	char		dbname[NAMEDATALEN];
	int			nfree = 0;

	elog(DEBUG3, "InitPostgres");

	/*
	 * Add my PGPROC struct to the ProcArray.
	 *
	 * Once I have done this, I am visible to other backends!
	 */
	InitProcessPhase2();

	/* Initialize status reporting */
	pgstat_beinit();

	/*
	 * And initialize an entry in the PgBackendStatus array.  That way, if
	 * LWLocks or third-party authentication should happen to hang, it is
	 * possible to retrieve some information about what is going on.
	 */
	if (!bootstrap)
	{
		pgstat_bestart_initial();
		INJECTION_POINT("init-pre-auth", NULL);
	}

	/*
	 * Initialize my entry in the shared-invalidation manager's array of
	 * per-backend data.
	 */
	SharedInvalBackendInit(false);

	ProcSignalInit(MyCancelKey, MyCancelKeyLength);

	/*
	 * Also set up timeout handlers needed for backend operation.  We need
	 * these in every case except bootstrap.
	 */
	if (!bootstrap)
	{
		RegisterTimeout(DEADLOCK_TIMEOUT, CheckDeadLockAlert);
		RegisterTimeout(STATEMENT_TIMEOUT, StatementTimeoutHandler);
		RegisterTimeout(LOCK_TIMEOUT, LockTimeoutHandler);
		RegisterTimeout(IDLE_IN_TRANSACTION_SESSION_TIMEOUT,
						IdleInTransactionSessionTimeoutHandler);
		RegisterTimeout(TRANSACTION_TIMEOUT, TransactionTimeoutHandler);
		RegisterTimeout(IDLE_SESSION_TIMEOUT, IdleSessionTimeoutHandler);
		RegisterTimeout(CLIENT_CONNECTION_CHECK_TIMEOUT, ClientCheckTimeoutHandler);
		RegisterTimeout(IDLE_STATS_UPDATE_TIMEOUT,
						IdleStatsUpdateTimeoutHandler);
	}

	YbMyProcState->initialization_completed = true;

	/*
	 * If this is either a bootstrap process or a standalone backend, start up
	 * the XLOG machinery, and register to have it closed down at exit. In
	 * other cases, the startup process is responsible for starting up the
	 * XLOG machinery, and the checkpointer for closing it down.
	 */
	if (!IsUnderPostmaster)
	{
		/*
		 * We don't yet have an aux-process resource owner, but StartupXLOG
		 * and ShutdownXLOG will need one.  Hence, create said resource owner
		 * (and register a callback to clean it up after ShutdownXLOG runs).
		 */
		CreateAuxProcessResourceOwner();

		StartupXLOG();
		/* Release (and warn about) any buffer pins leaked in StartupXLOG */
		ReleaseAuxProcessResources(true);
		/* Reset CurrentResourceOwner to nothing for the moment */
		CurrentResourceOwner = NULL;

		/*
		 * Use before_shmem_exit() so that ShutdownXLOG() can rely on DSM
		 * segments etc to work (which in turn is required for pgstats).
		 */
		before_shmem_exit(pgstat_before_server_shutdown, 0);
		before_shmem_exit(ShutdownXLOG, 0);
	}

	/*
	 * Initialize the process-local logical info WAL logging state.
	 *
	 * This must be called after ProcSignalInit() so that the process can
	 * participate in procsignal-based barriers that update this state.
	 * Furthermore, in !IsUnderPostmaster cases, this must occur after
	 * StartupXLOG() where the shared state is first established.
	 */
	InitializeProcessXLogLogicalInfo();

	/*
	 * Initialize the relation cache and the system catalog caches.  Note that
	 * no catalog access happens here; we only set up the hashtable structure.
	 * We must do this before starting a transaction because transaction abort
	 * would try to touch these hashtables.
	 */
	RelationCacheInitialize();
	InitCatalogCache();
	InitPlanCache();

	if (YBIsEnabledInPostgresEnvVar())
		YbInitPgInheritsCache();

	/* Initialize portal manager */
	EnablePortalManager();

	/*
	 * YB: Set client_addr and client_host in ASH metadata which will remain
	 * constant throughout the session. We don't want to do this during
	 * bootstrap because it won't have client address anyway.
	 */
	if (YbAshIsClientAddrSet())
		YbAshSetOneTimeMetadata();

	/* Connect to YugaByte cluster. */
	YBInitPostgresBackend("postgres", yb_init_info);

	/* YB: Disabled by YbInitPostgres. */
	if (IsUnderPostmaster)
		YbEnableStartupClientConnectionCheck();

	if (!bootstrap && MyProcPort != NULL &&
		MyProcPort->yb_dist_traceparent != NULL &&
		MyProcPort->yb_dist_traceparent[0] != '\0')
	{
		char		tracecontext[YB_TRACEPARENT_KEY_PREFIX_LEN +
								 2 * YB_TRACEPARENT_QUOTE_LEN +
								 YB_TRACEPARENT_VALUE_LEN + 1];

		snprintf(tracecontext, sizeof(tracecontext),
				 YB_TRACEPARENT_KEY_PREFIX "'%s'",
				 MyProcPort->yb_dist_traceparent);

		/* Warn instead of failing the connection when the value is rejected. */
		(void) set_config_option_ext("yb_dist_tracecontext", tracecontext,
									 PGC_BACKEND, PGC_S_SESSION,
									 BOOTSTRAP_SUPERUSERID, GUC_ACTION_SET,
									 true /* changeVal */ , WARNING,
									 false /* is_reload */ );
	}

	if (IsYugaByteEnabled() && !bootstrap)
	{
		HandleYBStatus(YBCPgTableExists(Template1DbOid,
										YbRoleProfileRelationId,
										&YbLoginProfileCatalogsExist));

		/*
		 * TODO (dmitry): Next call of the YBIsDBCatalogVersionMode function
		 * is kind of a hack and must be removed. This function is called
		 * before starting prefetching because for now switching into DB
		 * catalog version mode is impossible in case prefething is started.
		 */
		YBIsDBCatalogVersionMode();
		uint64_t	shared_catalog_version;

		HandleYBStatus(YBCGetSharedCatalogVersion(&shared_catalog_version));
		if (YbUseTserverResponseCacheForAuth(shared_catalog_version))
		{
			/*
			 * Serve the connection-auth prefetch from the tserver response
			 * cache. For scalability we key the cache on the shared memory
			 * catalog version (an approximation of the latest master catalog
			 * version) instead of calling YbGetMasterCatalogVersion(), avoiding
			 * one master RPC per connection. Treats connection manager auth
			 * backends and regular backends uniformly when
			 * ysql_enable_read_request_cache_for_connection_auth is set.
			 */
			YbcPgLastKnownCatalogVersionInfo catalog_version =
				(YbcPgLastKnownCatalogVersionInfo)
			{
				.version = shared_catalog_version,
				.version_read_time = {},
				.is_db_catalog_version_mode = YBIsDBCatalogVersionMode(),
			};

			YBCStartSysTablePrefetching(Template1DbOid,
										catalog_version,
										YB_YQL_PREFETCHER_TRUST_CACHE_AUTH,
										YbAuthPrefetchKind(), false, false);
		}
		else
			YBCStartSysTablePrefetchingNoCache(YbAuthPrefetchKind(), false);
		YbRegisterSysTableForPrefetching(AuthIdRelationId); /* pg_authid */
		YbRegisterSysTableForPrefetching(DatabaseRelationId);	/* pg_database */

		if (*YBCGetGFlags()->ysql_enable_profile && YbLoginProfileCatalogsExist)
		{
			YbRegisterSysTableForPrefetching(YbProfileRelationId);	/* pg_yb_profile */
			YbRegisterSysTableForPrefetching(YbRoleProfileRelationId);	/* pg_yb_role_profile */
		}
		YbTryRegisterCatalogVersionTableForPrefetching();

		/*
		 * YB: We prefetch the Logical Client Version table for all backends
		 * as the LCV will be queried during backend startup.
		 */
		YbTryRegisterLogicalClientVersionTableForPrefetching();

		/* Not a connection start's large set, so this records no catalog version. */
		HandleYBStatus(YBCPrefetchRegisteredSysTables(false /* completes_connection_prefetch */ ));
		/*
		 * If per database catalog version mode is enabled, this will load the
		 * catalog version of template1. It is fine because at this time we
		 * only read shared relations and therefore can use any database OID.
		 * We will update yb_catalog_cache_version to match MyDatabaseId once
		 * the latter is resolved so we will never use the catalog version of
		 * template1 to query relations that are private to MyDatabaseId.
		 */
		YbUpdateCatalogCacheVersion(YbGetMasterCatalogVersion());
	}
	/*
	 * Load relcache entries for the shared system catalogs.  This must create
	 * at least entries for pg_database and catalogs used for authentication.
	 */
	RelationCacheInitializePhase2();

	/*
	 * Set up process-exit callback to do pre-shutdown cleanup.  This is one
	 * of the first before_shmem_exit callbacks we register; thus, this will
	 * be one of the last things we do before low-level modules like the
	 * buffer manager begin to close down.  We need to have this in place
	 * before we begin our first transaction --- if we fail during the
	 * initialization transaction, as is entirely possible, we need the
	 * AbortTransaction call to clean up.
	 */
	before_shmem_exit(ShutdownPostgres, 0);

	/* The autovacuum launcher is done here */
	if (AmAutoVacuumLauncherProcess())
	{
		/* fill in the remainder of this entry in the PgBackendStatus array */
		pgstat_bestart_final();

		return;
	}

	/*
	 * Start a new transaction here before first access to db.
	 */
	if (!bootstrap)
	{
		/* statement_timestamp must be set for timeouts to work correctly */
		SetCurrentStatementStartTimestamp();
		StartTransactionCommand();

		/*
		 * transaction_isolation will have been set to the default by the
		 * above.  If the default is "serializable", and we are in hot
		 * standby, we will fail if we don't change it to something lower.
		 * Fortunately, "read committed" is plenty good enough.
		 */
		XactIsoLevel = XACT_READ_COMMITTED;

		/*
		 * YB: Preload the pg_authid catalog caches (by-name AUTHNAME and by-OID
		 * AUTHOID) before client authentication.  Authentication reads pg_authid
		 * by role name to fetch the stored password, and backend startup then
		 * reads it again by role OID for session-user setup and the superuser
		 * check.  Both happen before the regular catalog cache preload, so
		 * without this they incur a catalog cache miss on every new connection.
		 * pg_authid is a shared catalog that is already prefetched at backend
		 * startup (see YbRegisterSysTableForPrefetching above), so a single scan
		 * populates both caches from already-fetched data and adds no master
		 * read.
		 */
		if (IsYugaByteEnabled() &&
			*YBCGetGFlags()->ysql_preload_pg_authid_for_auth)
			YbPreloadCatalogCache(AUTHOID, AUTHNAME);
	}

	/*
	 * Perform client authentication if necessary, then figure out our
	 * postgres user ID, and see if we are a superuser.
	 *
	 * In standalone mode, autovacuum worker processes and slot sync worker
	 * process, we use a fixed ID, otherwise we figure it out from the
	 * authenticated user name.
	 */
	if (bootstrap || AmAutoVacuumWorkerProcess() || AmLogicalSlotSyncWorkerProcess())
	{
		InitializeSessionUserIdStandalone();
		am_superuser = true;
	}
	else if (!IsUnderPostmaster)
	{
		InitializeSessionUserIdStandalone();
		am_superuser = true;
		if (!ThereIsAtLeastOneRole())
			ereport(WARNING,
					(errcode(ERRCODE_UNDEFINED_OBJECT),
					 errmsg("no roles are defined in this database system"),
					 errhint("You should immediately run CREATE USER \"%s\" SUPERUSER;.",
							 username != NULL ? username : "postgres")));
	}
	else if (AmBackgroundWorkerProcess())
	{
		if (username == NULL && !OidIsValid(useroid))
		{
			InitializeSessionUserIdStandalone();
			am_superuser = true;
		}
		else
		{
			InitializeSessionUserId(username, useroid,
									(flags & INIT_PG_OVERRIDE_ROLE_LOGIN) != 0);
			am_superuser = superuser();
		}
	}
	else
	{
		/* normal multiuser case */
		Assert(MyProcPort != NULL);
		PerformAuthentication(MyProcPort);
		InitializeSessionUserId(username, useroid, false);
		/* ensure that auth_method is actually valid, aka authn_id is not NULL */
		if (MyClientConnectionInfo.authn_id)
			InitializeSystemUser(MyClientConnectionInfo.authn_id,
								 hba_authname(MyClientConnectionInfo.auth_method));
		am_superuser = superuser();

		/*
		 * In YSQL upgrade mode (uses tserver auth method), we allow connecting to
		 * databases with disabled connections (normally it's just template0).
		 */
		if (IsYugaByteEnabled() && MyProcPort->yb_is_tserver_auth_method)
			flags |= INIT_PG_OVERRIDE_ALLOW_CONNS;
	}

	/* Report any SSL/GSS details for the session. */
	if (MyProcPort != NULL)
	{
		Assert(!bootstrap);

		pgstat_bestart_security();
	}

	/*
	 * Binary upgrades only allowed super-user connections
	 */
	if (IsBinaryUpgrade && !am_superuser)
	{
		ereport(FATAL,
				(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
				 errmsg("must be superuser to connect in binary upgrade mode")));
	}

	/*
	 * The last few regular connection slots are reserved for superusers and
	 * roles with privileges of pg_use_reserved_connections.  We do not apply
	 * these limits to background processes, since they all have their own
	 * pools of PGPROC slots.
	 *
	 * Note: At this point, the new backend has already claimed a proc struct,
	 * so we must check whether the number of free slots is strictly less than
	 * the reserved connection limits.
	 */
	if (AmRegularBackendProcess() && !am_superuser &&
		(SuperuserReservedConnections + ReservedConnections) > 0 &&
		!HaveNFreeProcs(SuperuserReservedConnections + ReservedConnections, &nfree))
	{
		if (nfree < SuperuserReservedConnections)
			ereport(FATAL,
					(errcode(ERRCODE_TOO_MANY_CONNECTIONS),
					 errmsg("remaining connection slots are reserved for roles with the %s attribute",
							"SUPERUSER")));

		if (!has_privs_of_role(GetUserId(), ROLE_PG_USE_RESERVED_CONNECTIONS))
			ereport(FATAL,
					(errcode(ERRCODE_TOO_MANY_CONNECTIONS),
					 errmsg("remaining connection slots are reserved for roles with privileges of the \"%s\" role",
							"pg_use_reserved_connections")));
	}

	/* Check replication permissions needed for walsender processes. */
	if (am_walsender)
	{
		Assert(!bootstrap);

		if (!has_rolreplication(GetUserId()))
			ereport(FATAL,
					(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
					 errmsg("permission denied to start WAL sender"),
					 errdetail("Only roles with the %s attribute may start a WAL sender process.",
							   "REPLICATION")));
	}

	/*
	 * If this is a plain walsender only supporting physical replication, we
	 * don't want to connect to any particular database. Just finish the
	 * backend startup by processing any options from the startup packet, and
	 * we're done.
	 */
	if (am_walsender && !am_db_walsender)
	{
		/* process any options passed in the startup packet */
		if (MyProcPort != NULL)
			process_startup_options(MyProcPort, am_superuser);

		/* Apply PostAuthDelay as soon as we've read all options */
		if (PostAuthDelay > 0)
			pg_usleep(PostAuthDelay * 1000000L);

		/* initialize client encoding */
		InitializeClientEncoding();

		/* fill in the remainder of this entry in the PgBackendStatus array */
		pgstat_bestart_final();

		/* close the transaction we started above */
		CommitTransactionCommand();

		/* send any WARNINGs we've accumulated during initialization */
		EmitConnectionWarnings();

		return;
	}

	/*
	 * Set up the global variables holding database id and default tablespace.
	 * But note we won't actually try to touch the database just yet.
	 *
	 * We take a shortcut in the bootstrap case, otherwise we have to look up
	 * the db's entry in pg_database.
	 */
	if (bootstrap)
	{
		dboid = Template1DbOid;
		MyDatabaseTableSpace = DEFAULTTABLESPACE_OID;
	}
	else if (in_dbname != NULL)
	{
		HeapTuple	tuple;
		Form_pg_database dbform;

		tuple = GetDatabaseTuple(in_dbname);
		if (!HeapTupleIsValid(tuple))
			ereport(FATAL,
					(errcode(ERRCODE_UNDEFINED_DATABASE),
					 errmsg("database \"%s\" does not exist", in_dbname)));
		dbform = (Form_pg_database) GETSTRUCT(tuple);
		dboid = dbform->oid;
	}
	else if (!OidIsValid(dboid))
	{
		/*
		 * If this is a background worker not bound to any particular
		 * database, we're done now.  Everything that follows only makes sense
		 * if we are bound to a specific database.  We do need to close the
		 * transaction we started before returning.
		 */
		if (!bootstrap)
		{
			pgstat_bestart_final();
			CommitTransactionCommand();
		}
		return;
	}

	/*
	 * Now, take a writer's lock on the database we are trying to connect to.
	 * If there is a concurrently running DROP DATABASE on that database, this
	 * will block us until it finishes (and has committed its update of
	 * pg_database).
	 *
	 * Note that the lock is not held long, only until the end of this startup
	 * transaction.  This is OK since we will advertise our use of the
	 * database in the ProcArray before dropping the lock (in fact, that's the
	 * next thing to do).  Anyone trying a DROP DATABASE after this point will
	 * see us in the array once they have the lock.  Ordering is important for
	 * this because we don't want to advertise ourselves as being in this
	 * database until we have the lock; otherwise we create what amounts to a
	 * deadlock with CountOtherDBBackends().
	 *
	 * Note: use of RowExclusiveLock here is reasonable because we envision
	 * our session as being a concurrent writer of the database.  If we had a
	 * way of declaring a session as being guaranteed-read-only, we could use
	 * AccessShareLock for such sessions and thereby not conflict against
	 * CREATE DATABASE.
	 */
	if (!bootstrap)
		LockSharedObject(DatabaseRelationId, dboid, 0, RowExclusiveLock);

	/*
	 * Recheck pg_database to make sure the target database hasn't gone away.
	 * If there was a concurrent DROP DATABASE, this ensures we will die
	 * cleanly without creating a mess.
	 */
	if (!bootstrap)
	{
		HeapTuple	tuple;
		Form_pg_database datform;

		tuple = GetDatabaseTupleByOid(dboid);
		if (HeapTupleIsValid(tuple))
			datform = (Form_pg_database) GETSTRUCT(tuple);

		if (!HeapTupleIsValid(tuple) ||
			(in_dbname && namestrcmp(&datform->datname, in_dbname)))
		{
			if (in_dbname)
				ereport(FATAL,
						(errcode(ERRCODE_UNDEFINED_DATABASE),
						 errmsg("database \"%s\" does not exist", in_dbname),
						 errdetail("It seems to have just been dropped or renamed.")));
			else
				ereport(FATAL,
						(errcode(ERRCODE_UNDEFINED_DATABASE),
						 errmsg("database %u does not exist", dboid)));
		}

		strlcpy(dbname, NameStr(datform->datname), sizeof(dbname));

		if (database_is_invalid_form(datform))
		{
			ereport(FATAL,
					errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
					errmsg("cannot connect to invalid database \"%s\"", dbname),
					errhint("Use DROP DATABASE to drop invalid databases."));
		}

		MyDatabaseTableSpace = datform->dattablespace;
		MyDatabaseHasLoginEventTriggers = datform->dathasloginevt;
		/* pass the database name back to the caller */
		if (out_dbname)
			strcpy(out_dbname, dbname);
	}

	/*
	 * Now that we rechecked, we are certain to be connected to a database and
	 * thus can set MyDatabaseId.
	 *
	 * It is important that MyDatabaseId only be set once we are sure that the
	 * target database can no longer be concurrently dropped or renamed.  For
	 * example, without this guarantee, pgstat_update_dbstats() could create
	 * entries for databases that were just dropped in the pgstat shutdown
	 * callback, which could confuse other code paths like the autovacuum
	 * scheduler.
	 */
	MyDatabaseId = dboid;

	if (IsYugaByteEnabled())
	{
		YBCSetupPgBackendCgroup(MyDatabaseId);
		YBCPgSetConnectedDatabaseOid(MyDatabaseId);
	}

	/*
	 * YB: Classify before publishing databaseId, so that the in-use check of
	 * DROP and RENAME DATABASE never takes a starting pooled server for a
	 * session.
	 */
	MyProc->yb_is_conn_mgr_pooled_server =
		YbIsConnMgrPooledServerStartup(MyProcPort);

	/*
	 * Now we can mark our PGPROC entry with the database ID.
	 *
	 * We assume this is an atomic store so no lock is needed; though actually
	 * things would work fine even if it weren't atomic.  Anyone searching the
	 * ProcArray for this database's ID should hold the database lock, so they
	 * would not be executing concurrently with this store.  A process looking
	 * for another database's ID could in theory see a chance match if it read
	 * a partially-updated databaseId value; but as long as all such searches
	 * wait and retry, as in CountOtherDBBackends(), they will certainly see
	 * the correct value on their next try.
	 */
	MyProc->databaseId = MyDatabaseId;

	if (MyDatabaseId != Template1DbOid && YBIsDBCatalogVersionMode())
	{
		/*
		 * Here we assume that the entire table pg_yb_catalog_version is
		 * prefetched. Note that in this case YbGetMasterCatalogVersion()
		 * returns the prefetched catalog version of MyDatabaseId which is
		 * consistent with all the other tables that are prefetched.
		 */
		uint64_t	master_catalog_version = YbGetMasterCatalogVersion();

		Assert(master_catalog_version > YB_CATCACHE_VERSION_UNINITIALIZED);
		YbUpdateCatalogCacheVersion(master_catalog_version);
	}

	if (IsYugaByteEnabled() && !bootstrap)
	{
		HeapTuple	tuple;
		Form_pg_database datform;

		tuple = GetDatabaseTupleByOid(dboid);
		Assert(HeapTupleIsValid(tuple));
		datform = (Form_pg_database) GETSTRUCT(tuple);

		SetDatabaseEncoding(datform->encoding);
		YbPresetDatabaseCollation(tuple);
		if (yb_enable_ash)
			YbAshSetDatabaseId(MyDatabaseId);
	}

	/* YB: Set LCV cache version as sum of global and local LCV */
	if (YBIsDBLogicalClientVersionMode())
	{
		uint64_t	global_logical_client_version =
			YbGetMasterLogicalClientVersion();

		elog(DEBUG1,
			 "global_logical_client_version = %" PRIu64
			 ", sighup_logical_client_version = %" PRIu64,
			 global_logical_client_version,
			 yb_conn_mgr_sighup_logical_client_version);
		YbSetLogicalClientCacheVersion(global_logical_client_version
									   + yb_conn_mgr_sighup_logical_client_version);
	}

	/*
	 * We established a catalog snapshot while reading pg_authid and/or
	 * pg_database; but until we have set up MyDatabaseId, we won't react to
	 * incoming sinval messages for unshared catalogs, so we won't realize it
	 * if the snapshot has been invalidated.  Assume it's no good anymore.
	 */
	InvalidateCatalogSnapshot();
	if (IsYugaByteEnabled() && YBCIsSysTablePrefetchingStarted())
		YBCStopSysTablePrefetching();

	/* No local physical path for the database in YugaByte mode */
	if (!IsYugaByteEnabled())
	{
		/*
		 * Now we should be able to access the database directory safely. Verify
		 * it's there and looks reasonable.
		 */
		fullpath = GetDatabasePath(MyDatabaseId, MyDatabaseTableSpace);

		if (!bootstrap)
		{
			if (access(fullpath, F_OK) == -1)
			{
				if (errno == ENOENT)
					ereport(FATAL,
							(errcode(ERRCODE_UNDEFINED_DATABASE),
							 errmsg("database \"%s\" does not exist",
									dbname),
							 errdetail("The database subdirectory \"%s\" is missing.",
									   fullpath)));
				else
					ereport(FATAL,
							(errcode_for_file_access(),
							 errmsg("could not access directory \"%s\": %m",
									fullpath)));
			}

			ValidatePgVersion(fullpath);
		}

		SetDatabasePath(fullpath);
		pfree(fullpath);
	}

	/*
	 * It's now possible to do real access to the system catalogs.
	 *
	 * Load relcache entries for the system catalogs.  This must create at
	 * least the minimum set of "nailed-in" cache entries.
	 */

	/*
	 * YB: See if tablegroup catalog exists - needs to happen before cache
	 * fully initialized.
	 */
	if (IsYugaByteEnabled() && !bootstrap)
		HandleYBStatus(YBCPgTableExists(MyDatabaseId, YbTablegroupRelationId,
										&YbTablegroupCatalogExists));

	/*
	 * YB: Test-only delay after the database recheck and before
	 * RelationCacheInitializePhase3, so that a test can drop the database in
	 * between. The test waits for the log line to know the delay has begun.
	 */
	if (IsYugaByteEnabled() &&
		*YBCGetGFlags()->TEST_ysql_delay_before_relcache_init_phase3_ms > 0)
	{
		uint32_t	delay_ms = *YBCGetGFlags()->TEST_ysql_delay_before_relcache_init_phase3_ms;

		ereport(LOG,
				(errmsg("delaying %u ms before RelationCacheInitializePhase3 "
						"for database %u", delay_ms, MyDatabaseId)));
		pg_usleep(delay_ms * 1000L);
	}

	RelationCacheInitializePhase3();

	/* Before anything below reads the catalog for a decision that lasts the session. */
	YbFinishStaleCatalogPrefetch();

	/*
	 * YB: am_superuser comes from the pg_authid row read before
	 * authentication.  If a DDL committed while the client was
	 * authenticating, the catalog cache preload in
	 * RelationCacheInitializePhase3 replaced that row, so look again before
	 * the database and startup-option checks below use it.
	 */
	if (IsYugaByteEnabled() && MyProcPort != NULL)
		am_superuser = superuser();

	/*
	 * YB: Also cache whether the database is colocated for optimization
	 * purposes.
	 */
	if (IsYugaByteEnabled() && !IsBootstrapProcessingMode())
	{
		MyDatabaseColocated = YbIsDatabaseColocated(MyDatabaseId, &MyColocatedDatabaseLegacy);
	}

	/* set up ACL framework (so CheckMyDatabase can check permissions) */
	initialize_acl();

	/*
	 * Re-read the pg_database row for our database, check permissions and set
	 * up database-specific GUC settings.  We can't do this until all the
	 * database-access infrastructure is up.  (Also, it wants to know if the
	 * user is a superuser, so the above stuff has to happen first.)
	 */
	if (!bootstrap)
		CheckMyDatabase(dbname, am_superuser,
						(flags & INIT_PG_OVERRIDE_ALLOW_CONNS) != 0);

	/*
	 * YB: We are done with the authentication. Now we can send the db oid to
	 * the connection, process the startup options and return.
	 *
	 * This block of code must be after the values of global variables such as
	 * MyDatabaseId are set, since YbCreateClientIdWithDatabaseOid relies on it.
	 */
	if (yb_is_auth_backend)
	{
		/*
		 * Initialize the client id and also send the db oid back to the
		 * connection manager.
		 */
		YbCreateClientIdWithDatabaseOid(MyDatabaseId);

		/*
		 * Process any options passed in the startup packet. This is important
		 * to do here since this is what sets the GUC values sent to the client.
		 */
		if (MyProcPort != NULL)
			process_startup_options(MyProcPort, am_superuser);

		if (YBIsDBLogicalClientVersionMode())
			YbSendLogicalClientCacheVersionToFrontend();

		/* Process pg_db_role_setting options */
		process_settings(MyDatabaseId, GetSessionUserId());

		/* close the transaction we started above */
		CommitTransactionCommand();

		/*
		 * The auth-backend is only responsible for authentication, so we skip
		 * the remaining steps below.
		 */
		return;
	}

	/*
	 * Now process any command-line switches and any additional GUC variable
	 * settings passed in the startup packet.   We couldn't do this before
	 * because we didn't know if client is a superuser.
	 */
	if (MyProcPort != NULL)
		process_startup_options(MyProcPort, am_superuser);

	/* Process pg_db_role_setting options */
	process_settings(MyDatabaseId, GetSessionUserId());

	/* Apply PostAuthDelay as soon as we've read all options */
	if (PostAuthDelay > 0)
		pg_usleep(PostAuthDelay * 1000000L);

	/*
	 * Initialize various default states that can't be set up until we've
	 * selected the active user and gotten the right GUC settings.
	 */

	/* set default namespace search path */
	InitializeSearchPath();

	/* initialize client encoding */
	InitializeClientEncoding();

	/* Initialize this backend's session state. */
	InitializeSession();

	/*
	 * If this is an interactive session, load any libraries that should be
	 * preloaded at backend start.  Since those are determined by GUCs, this
	 * can't happen until GUC settings are complete, but we want it to happen
	 * during the initial transaction in case anything that requires database
	 * access needs to be done.
	 */
	if ((flags & INIT_PG_LOAD_SESSION_LIBS) != 0)
		process_session_preload_libraries();

	/* fill in the remainder of this entry in the PgBackendStatus array */
	if (!bootstrap)
		pgstat_bestart_final();

	/* close the transaction we started above */
	if (!bootstrap)
		CommitTransactionCommand();

	/* send any WARNINGs we've accumulated during initialization */
	EmitConnectionWarnings();
}

static void
YbEnsureSysTablePrefetchingStopped()
{
	if (IsYugaByteEnabled() && YBCIsSysTablePrefetchingStarted())
		YBCStopSysTablePrefetching();
}

void
YbInitPostgres(const char *in_dbname, Oid dboid,
			   const char *username, Oid useroid,
			   uint32 flags,
			   char *out_dbname, const YbcPgInitPostgresInfo *yb_init_info)
{
	bool		sys_table_prefetching_started = false;

	PG_TRY();
	{
		InitPostgresImpl(in_dbname, dboid, username, useroid,
						 flags, out_dbname, yb_init_info, &sys_table_prefetching_started);
	}
	PG_CATCH();
	{
		YbDisableStartupClientConnectionCheck();
		YbEnsureSysTablePrefetchingStopped();
		YBCUpdateInitPostgresMetrics();
		PG_RE_THROW();
	}
	PG_END_TRY();
	YbDisableStartupClientConnectionCheck();
	YbEnsureSysTablePrefetchingStopped();
	YBCUpdateInitPostgresMetrics();
}

/*
 * PG's client_connection_check_interval normally applies only after the
 * backend has initialized.  In YB, initialization RPCs such as the catalog
 * preload can take a while, so this check honors the GUC during those RPCs
 * too.  They run before the per-database and per-role values of
 * client_connection_check_interval are loaded, so only the server-wide
 * setting (ysql_pg_conf_csv) is respected here.
 */
static void
YbEnableStartupClientConnectionCheck(void)
{
	/*
	 * MyProcPort is not set for other types of workers, which don't process
	 * queries.
	 */
	if (!*YBCGetGFlags()->ysql_enable_startup_client_connection_check ||
		client_connection_check_interval <= 0 || MyProcPort == NULL)
		return;

	yb_startup_client_connection_check = true;
	/* Set up a signal handler to fire periodically (SIGALRM). */
	enable_timeout_every(CLIENT_CONNECTION_CHECK_TIMEOUT,
						 TimestampTzPlusMilliseconds(GetCurrentTimestamp(),
													 client_connection_check_interval),
						 client_connection_check_interval);
}

static void
YbDisableStartupClientConnectionCheck(void)
{
	if (!yb_startup_client_connection_check)
		return;

	disable_timeout(CLIENT_CONNECTION_CHECK_TIMEOUT, false);
	yb_startup_client_connection_check = false;
}

/*
 * The goal is to do the same work as pq_check_connection, but in signal
 * context.  pq_check_connection is not safe to run inside a signal handler.
 *
 * On a lost client this does what die() does, but sets ClientConnectionLost
 * instead of ProcDiePending, so that ProcessInterrupts reports the lost
 * client.  Interrupting pggate fails the pending request, and the error path
 * runs CHECK_FOR_INTERRUPTS, which exits with FATAL.  The timer is still armed
 * when InitPostgres exits with FATAL; after proc_exit destroys pggate,
 * IsYugaByteEnabled() returns false.
 */
static void
YbCheckClientConnectionFromSignalHandler(void)
{
	struct pollfd pfd;
	short		hangup_events = POLLHUP | POLLERR;

	if (ClientConnectionLost || proc_exit_inprogress)
		return;

	/*
	 * MyProcPort is non-NULL only in backends started for a client
	 * connection: regular backends and walsenders.  Background workers,
	 * parallel workers and autovacuum have none, so the check is never armed
	 * for them.
	 */
	pfd.fd = MyProcPort->sock;
	/*
	 * POLLRDHUP is a Linux-only flag that captures graceful close of conn. The
	 * other poll flags capture errors on the socket. This means that the
	 * client connection check cannot detect graceful client close on MacOS.
	 */
#ifdef POLLRDHUP
	hangup_events |= POLLRDHUP;
#endif
	pfd.events = hangup_events;
	pfd.revents = 0;
	if (poll(&pfd, 1, 0) > 0 && (pfd.revents & hangup_events) != 0)
	{
		ClientConnectionLost = true;
		InterruptPending = true;


		if (IsYugaByteEnabled())
			YBCInterruptPgGate(); /* abort pending RPCs, if any */

		SetLatch(MyLatch); /* wake up PG waits, if any */
	}
}

/*
 * Check and set database collation once MyDatabaseId is resolved. In YB we
 * need to do this earlier because of prefetching where we may need to
 * compare text values with DEFAULT_COLLATION_OID. For example,
 * CREATE TABLE t1 (a INT, region VARCHAR, c INT, PRIMARY KEY(a, region))
 * PARTITION BY LIST (region), the column region has default collation,
 * which is the collation of the database of t1. During prefetching
 * partition_bounds_create is invoked on t1 to build a list of sorted
 * regions which does text comparisons.
 * This function is adapted from CheckMyDatabase and should be kept in sync.
 */
static void
YbPresetDatabaseCollation(HeapTuple tuple)
{
	Datum		datum;
	bool		isnull;
	char	   *collate;

	/* There is no dbform->datcollate, must get it from tuple */
	datum = SysCacheGetAttr(DATABASEOID, tuple, Anum_pg_database_datcollate, &isnull);
	Assert(!isnull);
	collate = TextDatumGetCString(datum);
	if (pg_perm_setlocale(LC_COLLATE, collate) == NULL)
		ereport(FATAL,
				(errmsg("database locale is incompatible with operating system"),
				 errdetail("The database was initialized with LC_COLLATE \"%s\", "
						   " which is not recognized by setlocale().", collate),
				 errhint("Recreate the database with another locale or install the missing locale.")));
	elog(DEBUG1, "LC_COLLATE of %u is set to %s", MyDatabaseId, collate);
	/*
	 * Do not call init_database_collation here: its syscache lookup would
	 * happen before the relcache is initialized and before the latest catalog
	 * version is resolved. pg_newlocale_from_collation sets up default_locale
	 * on first use instead.
	 */
	yb_default_collation_resolved = true;
}

long
YbGetAuthorizedConnections()
{
	return YbNumAuthorizedConnections;
}

/*
 * YB: Used in Connection Manager with Auth Passthrough mode.
 * Initialise GUC state on the control backend and report GUC vars back to
 * connection manager.
 */
void
YbAuthPassthroughSetupGUCAndReport(Oid dboid)
{
	/* This function is only for auth passthrough via Connection Manager */
	Assert(YbIsAuthPassthroughInProgress(MyProcPort));

	Assert(OidIsValid(dboid));

	/*
	 * Process any options passed in the startup packet. This is important
	 * to do here since this is what sets the GUC values sent to the client.
	 */
	if (MyProcPort != NULL)
	{
		process_startup_options(MyProcPort, superuser_arg(GetSessionUserId()));

		/*
		 * A reserved name in "options" has failed this logical connection,
		 * see process_postgres_switches().
		 */
		if (MyProcPort->yb_has_auth_passthrough_finished)
			return;
	}

	if (YBIsDBLogicalClientVersionMode())
	{
		uint64_t	global_logical_client_version =
			YbGetMasterLogicalClientVersion();

		elog(DEBUG1,
			"global_logical_client_version = %" PRIu64
			", sighup_logical_client_version = %" PRIu64,
			global_logical_client_version,
			yb_conn_mgr_sighup_logical_client_version);
		YbResetLogicalClientCacheVersion();
		YbSetLogicalClientCacheVersion(global_logical_client_version
									   + yb_conn_mgr_sighup_logical_client_version);
		YbSendLogicalClientCacheVersionToFrontend();
	}

	/* Process pg_db_role_setting options */
	process_settings(dboid, GetSessionUserId());

	YbEmitAuthPassthroughConnectionWarnings();

	BeginReportingGUCOptions();
}

/*
 * Process any command-line switches and any additional GUC variable
 * settings passed in the startup packet.
 */
static void
process_startup_options(Port *port, bool am_superuser)
{
	GucContext	gucctx;
	ListCell   *gucopts;

	gucctx = am_superuser ? PGC_SU_BACKEND : PGC_BACKEND;

	/*
	 * First process any command-line switches that were included in the
	 * startup packet, if we are in a regular backend.
	 */
	if (port->cmdline_options != NULL)
	{
		/*
		 * The maximum possible number of commandline arguments that could
		 * come from port->cmdline_options is (strlen + 1) / 2; see
		 * pg_split_opts().
		 */
		char	  **av;
		int			maxac;
		int			ac;

		maxac = 2 + (strlen(port->cmdline_options) + 1) / 2;

		av = palloc_array(char *, maxac);
		ac = 0;

		av[ac++] = "postgres";

		pg_split_opts(av, &ac, port->cmdline_options);

		av[ac] = NULL;

		Assert(ac < maxac);

		(void) process_postgres_switches(ac, av, gucctx, NULL);
	}

	/*
	 * Process any additional GUC variable settings passed in startup packet.
	 * These are handled exactly like command-line variables.
	 */
	gucopts = list_head(port->guc_options);
	while (gucopts)
	{
		char	   *name;
		char	   *value;

		name = lfirst(gucopts);
		gucopts = lnext(port->guc_options, gucopts);

		value = lfirst(gucopts);
		gucopts = lnext(port->guc_options, gucopts);

		SetConfigOption(name, value, gucctx, PGC_S_CLIENT);
	}
}

/*
 * Load GUC settings from pg_db_role_setting.
 *
 * We try specific settings for the database/role combination, as well as
 * general for this database and for this user.
 */
static void
process_settings(Oid databaseid, Oid roleid)
{
	Relation	relsetting;
	Snapshot	snapshot;

	if (!IsUnderPostmaster)
		return;

	relsetting = table_open(DbRoleSettingRelationId, AccessShareLock);

	/* read all the settings under the same snapshot for efficiency */
	snapshot = RegisterSnapshot(GetCatalogSnapshot(DbRoleSettingRelationId));

	/* Later settings are ignored if set earlier. */
	ApplySetting(snapshot, databaseid, roleid, relsetting, PGC_S_DATABASE_USER);
	ApplySetting(snapshot, InvalidOid, roleid, relsetting, PGC_S_USER);
	ApplySetting(snapshot, databaseid, InvalidOid, relsetting, PGC_S_DATABASE);
	ApplySetting(snapshot, InvalidOid, InvalidOid, relsetting, PGC_S_GLOBAL);

	UnregisterSnapshot(snapshot);
	table_close(relsetting, AccessShareLock);
}

/*
 * Backend-shutdown callback.  Do cleanup that we want to be sure happens
 * before all the supporting modules begin to nail their doors shut via
 * their own callbacks.
 *
 * User-level cleanup, such as temp-relation removal and UNLISTEN, happens
 * via separate callbacks that execute before this one.  We don't combine the
 * callbacks because we still want this one to happen if the user-level
 * cleanup fails.
 */
static void
ShutdownPostgres(int code, Datum arg)
{
	/* Make sure we've killed any active transaction */
	AbortOutOfAnyTransaction();

	/*
	 * User locks are not released by transaction end, so be sure to release
	 * them explicitly.
	 */
	LockReleaseAll(USER_LOCKMETHOD, true);
}


#if defined(ADDRESS_SANITIZER)
static volatile int yb_skip_lsan_check = 0;

int
__lsan_is_turned_off(void)
{
	return yb_skip_lsan_check;
}
#endif

static void
YbKillMe(int sig)
{
#if defined(ADDRESS_SANITIZER)
	yb_skip_lsan_check = 1;
#endif
#ifdef HAVE_SETSID
	/* try to signal whole process group */
	kill(-MyProcPid, sig);
#endif
	kill(MyProcPid, sig);
}

/*
 * STATEMENT_TIMEOUT handler: trigger a query-cancel interrupt.
 */
static void
StatementTimeoutHandler(void)
{
	int			sig = SIGINT;

	/*
	 * During authentication the timeout is used to deal with
	 * authentication_timeout - we want to quit in response to such timeouts.
	 */
	if (ClientAuthInProgress)
		sig = SIGTERM;

	YbKillMe(sig);
}

/*
 * LOCK_TIMEOUT handler: trigger a query-cancel interrupt.
 */
static void
LockTimeoutHandler(void)
{
	YbKillMe(SIGINT);
}

static void
TransactionTimeoutHandler(void)
{
	TransactionTimeoutPending = true;
	InterruptPending = true;
	SetLatch(MyLatch);
}

static void
IdleInTransactionSessionTimeoutHandler(void)
{
	IdleInTransactionSessionTimeoutPending = true;
	InterruptPending = true;
	SetLatch(MyLatch);
}

static void
IdleSessionTimeoutHandler(void)
{
	IdleSessionTimeoutPending = true;
	InterruptPending = true;
	SetLatch(MyLatch);
}

static void
IdleStatsUpdateTimeoutHandler(void)
{
	IdleStatsUpdateTimeoutPending = true;
	InterruptPending = true;
	SetLatch(MyLatch);
}

static void
ClientCheckTimeoutHandler(void)
{
	if (yb_startup_client_connection_check)
	{
		YbCheckClientConnectionFromSignalHandler();
		return;
	}

	CheckClientConnectionPending = true;
	InterruptPending = true;
	SetLatch(MyLatch);
}

/*
 * Returns true if at least one role is defined in this database cluster.
 */
static bool
ThereIsAtLeastOneRole(void)
{
	Relation	pg_authid_rel;
	TableScanDesc scan;
	bool		result;

	pg_authid_rel = table_open(AuthIdRelationId, AccessShareLock);

	scan = table_beginscan_catalog(pg_authid_rel, 0, NULL);
	result = (heap_getnext(scan, ForwardScanDirection) != NULL);

	table_endscan(scan);
	table_close(pg_authid_rel, AccessShareLock);

	return result;
}

/*
 * Stores a warning message to be sent later via EmitConnectionWarnings().
 * Both msg and detail must be non-NULL.  If filter is non-NULL, it is called
 * just before the warning is emitted, after startup and role/database settings
 * have been applied.
 *
 * NB: Caller should ensure the strings are palloc'd in a long-lived context
 * like TopMemoryContext.  This function takes ownership of the strings, which
 * will be pfree'd in EmitConnectionWarnings().
 */
void
StoreConnectionWarning(char *msg, char *detail, ConnectionWarningFilter filter)
{
	MemoryContext oldcontext;
	ConnectionWarning *warning;

	Assert(msg);
	Assert(detail);

	/*
	 * YB: a Connection Manager control backend authenticates a new client
	 * after its own startup emitted its warnings.
	 * YbEmitAuthPassthroughConnectionWarnings() sends those.
	 */
	if (ConnectionWarningsEmitted && !YbIsAuthPassthroughInProgress(MyProcPort))
		elog(ERROR, "StoreConnectionWarning() called after EmitConnectionWarnings()");

	oldcontext = MemoryContextSwitchTo(TopMemoryContext);

	warning = palloc_object(ConnectionWarning);
	warning->message = msg;
	warning->detail = detail;
	warning->filter = filter;
	ConnectionWarnings = lappend(ConnectionWarnings, warning);

	MemoryContextSwitchTo(oldcontext);
}

/*
 * Sends the warning messages saved via StoreConnectionWarning() and frees the
 * strings and lists.
 *
 * NB: This can only be called once per backend.
 */
static void
EmitConnectionWarnings(void)
{
	if (ConnectionWarningsEmitted)
		elog(ERROR, "EmitConnectionWarnings() called more than once");
	else
		ConnectionWarningsEmitted = true;

	foreach_ptr(ConnectionWarning, warning, ConnectionWarnings)
	{
		if (warning->filter == NULL || warning->filter())
			ereport(WARNING,
					(errmsg("%s", warning->message),
					 errdetail("%s", warning->detail)));

		pfree(warning->message);
		pfree(warning->detail);
		pfree(warning);
	}

	list_free(ConnectionWarnings);
	ConnectionWarnings = NIL;
}

/*
 * YB: drop warnings queued by an earlier auth passthrough request on this
 * control backend, e.g. one whose authentication failed.
 */
void
YbResetAuthPassthroughConnectionWarnings(void)
{
	foreach_ptr(ConnectionWarning, warning, ConnectionWarnings)
	{
		pfree(warning->message);
		pfree(warning->detail);
		pfree(warning);
	}

	list_free(ConnectionWarnings);
	ConnectionWarnings = NIL;
}

/*
 * YB: the auth passthrough counterpart of EmitConnectionWarnings(), sent to
 * the client that was just authenticated. Unlike EmitConnectionWarnings(),
 * this runs once per authenticated client.
 */
static void
YbEmitAuthPassthroughConnectionWarnings(void)
{
	foreach_ptr(ConnectionWarning, warning, ConnectionWarnings)
	{
		if (warning->filter == NULL || warning->filter())
			ereport(WARNING,
					(errmsg("%s", warning->message),
					 errdetail("%s", warning->detail)));
	}

	YbResetAuthPassthroughConnectionWarnings();
}
