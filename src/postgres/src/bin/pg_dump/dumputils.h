/*-------------------------------------------------------------------------
 *
 * Utility routines for SQL dumping
 *
 * Basically this is stuff that is useful in both pg_dump and pg_dumpall.
 *
 *
 * Portions Copyright (c) 1996-2022, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * src/bin/pg_dump/dumputils.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef DUMPUTILS_H
#define DUMPUTILS_H

#include "libpq-fe.h"
#include "pqexpbuffer.h"

/*
 * Preferred strftime(3) format specifier for printing timestamps in pg_dump
 * and friends.
 *
 * We don't print the timezone on Windows, because the names are long and
 * localized, which means they may contain characters in various random
 * encodings; this has been seen to cause encoding errors when reading the
 * dump script.  Think not to get around that by using %z, because
 * (1) %z is not portable to pre-C99 systems, and
 * (2) %z doesn't actually act differently from %Z on Windows anyway.
 */
#ifndef WIN32
#define PGDUMP_STRFTIME_FMT  "%Y-%m-%d %H:%M:%S %Z"
#else
#define PGDUMP_STRFTIME_FMT  "%Y-%m-%d %H:%M:%S"
#endif

#define YB_SUPERUSER "yb_superuser"

/*
 * YB: conditions that --include-yb-metadata output tests at restore time.  The
 * restore turns roles or tablespaces off by setting yb_restore.use_roles or
 * yb_restore.use_tablespaces to false, for example with PGOPTIONS.  A plain
 * script also copies the psql variables use_roles and use_tablespaces into
 * these settings.  An unset setting reads as NULL, which means true.
 */
#define YB_USE_ROLES_COND \
	"coalesce(current_setting('yb_restore.use_roles', true), 'true')::boolean"
#define YB_USE_TABLESPACES_COND \
	"coalesce(current_setting('yb_restore.use_tablespaces', true), 'true')::boolean"

extern char *sanitize_line(const char *str, bool want_hyphen);
extern bool buildACLCommands(PGconn *yb_conn,
							 const char *name, const char *subname, const char *nspname,
							 const char *type, const char *acls, const char *baseacls,
							 const char *owner, const char *prefix, int remoteVersion,
							 bool yb_dump_role_checks,
							 const char *yb_guard_cond, PQExpBuffer sql);
extern bool buildDefaultACLCommands(PGconn *yb_conn,
									const char *type, const char *nspname,
									const char *acls, const char *acldefault,
									const char *owner,
									int remoteVersion,
									bool yb_dump_role_checks,
									const char *yb_guard_cond,
									PQExpBuffer sql);

extern void quoteAclUserName(PQExpBuffer output, const char *input);

extern void buildShSecLabelQuery(const char *catalog_name,
								 Oid objectId, PQExpBuffer sql);
extern void emitShSecLabels(PGconn *conn, PGresult *res,
							PQExpBuffer buffer, const char *objtype, const char *objname,
							const char *yb_indent);

extern bool variable_is_guc_list_quote(const char *name);

extern bool SplitGUCList(char *rawstring, char separator,
						 char ***namelist);

extern void makeAlterConfigCommand(PGconn *conn, const char *configitem,
								   const char *type, const char *name,
								   const char *type2, const char *name2,
								   bool yb_dump_role_checks,
								   const char *yb_guard_cond, PQExpBuffer buf);

extern void YBWwrapInRoleChecks(PGconn *conn,
								PQExpBuffer sql, const char *op_name,
								const char *role_name1, const char *role_name2,
								const char *role_name3, PQExpBuffer result,
								const char *yb_guard_cond);

extern char *generate_restrict_key(void);
extern bool valid_restrict_key(const char *restrict_key);

/* YB declarations */
extern void ybAppendUnrestrict(PQExpBuffer buf, const char *restrict_key);
extern void ybAppendRestrict(PQExpBuffer buf, const char *restrict_key);
extern void ybAppendGuardedSql(PQExpBuffer buf, const char *guard_cond,
							   const char *check_cond, const char *skip_message,
							   const char *sql);
extern void ybAppendPsqlMetaLiteral(PQExpBuffer buf, const char *str);

#endif							/* DUMPUTILS_H */
