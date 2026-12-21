/*
 *	check.c
 *
 *	server checks and output routines
 *
 *	Copyright (c) 2010-2026, PostgreSQL Global Development Group
 *	src/bin/pg_upgrade/check.c
 */

#include "postgres_fe.h"

#include "access/multixact.h"
#include "access/transam.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_authid_d.h"
#include "catalog/pg_class_d.h"
#include "fe_utils/string_utils.h"
#include "mb/pg_wchar.h"
#include "pg_upgrade.h"
#include "common/unicode_version.h"

/* YB includes */
#include "lib/stringinfo.h"

static void check_new_cluster_is_empty(void);
static void check_is_install_user(ClusterInfo *cluster);
static void check_for_unsupported_encodings(ClusterInfo *cluster);
static void check_for_connection_status(ClusterInfo *cluster);
static void check_for_prepared_transactions(ClusterInfo *cluster);
static void check_for_isn_and_int8_passing_mismatch(ClusterInfo *cluster);
static void check_for_user_defined_postfix_ops(ClusterInfo *cluster);
static void check_for_incompatible_polymorphics(ClusterInfo *cluster);
static void check_for_tables_with_oids(ClusterInfo *cluster);
static void check_for_not_null_inheritance(ClusterInfo *cluster);
static void check_for_gist_inet_ops(ClusterInfo *cluster);
static void check_for_pg_role_prefix(ClusterInfo *cluster);
static void check_for_new_tablespace_dir(void);
static void check_for_user_defined_encoding_conversions(ClusterInfo *cluster);
static void check_for_unicode_update(ClusterInfo *cluster);
static void check_new_cluster_replication_slots(void);
static void check_new_cluster_subscription_configuration(void);
static void check_old_cluster_for_valid_slots(void);
static void check_old_cluster_subscription_state(void);
static void check_old_cluster_global_names(ClusterInfo *cluster);
static void check_for_oldestxid_consistency(ClusterInfo *cluster);

/* YB functions */
static void yb_check_upgrade_compatibility_guc(PGconn *old_cluster_conn);
static void yb_check_system_databases_exist(PGconn *old_cluster_conn);
static void yb_check_user_attributes(PGconn *old_cluster_conn,
									 const char *user_name,
									 const char **role_attrs);
static void yb_check_yugabyte_user(PGconn *old_cluster_conn);
static void yb_check_old_cluster_user(PGconn *old_cluster_conn);
static void yb_check_invalid_indexes();
static void yb_check_installed_extensions();
static void yb_check_anon_security_labels();
static const char *yb_anon_upgrade_steps(void);
static void yb_check_pgcrypto_schema();
static void yb_check_yb_role_prefix();
static void yb_check_removed_renamed_catalog_acls();
static void yb_check_stale_acl_grantors();
static void yb_check_pg_stat_monitor(void);

#define YB_SUPERUSER  "yb_superuser"

/*
 * DataTypesUsageChecks - definitions of data type checks for the old cluster
 * in order to determine if an upgrade can be performed.  See the comment on
 * data_types_usage_checks below for a more detailed description.
 */
typedef struct
{
	/* Status line to print to the user */
	const char *status;
	/* Filename to store report to */
	const char *report_filename;
	/* Query to extract the oid of the datatype */
	const char *base_query;
	/* Text to store to report in case of error */
	const char *report_text;
	/* The latest version where the check applies */
	int			threshold_version;
	/* A function pointer for determining if the check applies */
	DataTypesUsageVersionCheck version_hook;
} DataTypesUsageChecks;

/*
 * Special values for threshold_version for indicating that a check applies to
 * all versions, or that a custom function needs to be invoked to determine
 * if the check applies.
 */
#define MANUAL_CHECK 1
#define ALL_VERSIONS -1

/*--
 * Data type usage checks. Each check for problematic data type usage is
 * defined in this array with metadata, SQL query for finding the data type
 * and functionality for deciding if the check is applicable to the version
 * of the old cluster. The struct members are described in detail below:
 *
 * status				A oneline string which can be printed to the user to
 *						inform about progress. Should not end with newline.
 * report_filename		The filename in which the list of problems detected by
 *						the check will be printed.
 * base_query			A query which extracts the Oid of the datatype checked
 *						for.
 * report_text			The text which will be printed to the user to explain
 *						what the check did, and why it failed. The text should
 *						end with a newline, and does not need to refer to the
 *						report_filename as that is automatically appended to
 *						the report with the path to the log folder.
 * threshold_version	The major version of PostgreSQL for which to run the
 *						check. Iff the old cluster is less than, or equal to,
 *						the threshold version then the check will be executed.
 *						If the old version is greater than the threshold then
 *						the check is skipped. If the threshold_version is set
 *						to ALL_VERSIONS then it will be run unconditionally,
 *						if set to MANUAL_CHECK then the version_hook function
 *						will be executed in order to determine whether or not
 *						to run.
 * version_hook			A function pointer to a version check function of type
 *						DataTypesUsageVersionCheck which is used to determine
 *						if the check is applicable to the old cluster. If the
 *						version_hook returns true then the check will be run,
 *						else it will be skipped. The function will only be
 *						executed iff threshold_version is set to MANUAL_CHECK.
 */
static DataTypesUsageChecks data_types_usage_checks[] =
{
	/*
	 * Look for composite types that were made during initdb *or* belong to
	 * information_schema; that's important in case information_schema was
	 * dropped and reloaded.
	 *
	 * The cutoff OID here should match the source cluster's value of
	 * FirstNormalObjectId.  We hardcode it rather than using that C #define
	 * because, if that #define is ever changed, our own version's value is
	 * NOT what to use.  Eventually we may need a test on the source cluster's
	 * version to select the correct value.
	 */
	{
		.status = gettext_noop("Checking for system-defined composite types in user tables"),
		.report_filename = "tables_using_composite.txt",
		.base_query =
		"SELECT t.oid FROM pg_catalog.pg_type t "
		"LEFT JOIN pg_catalog.pg_namespace n ON t.typnamespace = n.oid "
		" WHERE typtype = 'c' AND (t.oid < 16384 OR nspname = 'information_schema')",
		.report_text =
		gettext_noop("Your installation contains system-defined composite types in user tables.\n"
					 "These type OIDs are not stable across PostgreSQL versions,\n"
					 "so this cluster cannot currently be upgraded.  You can drop the\n"
					 "problem columns and restart the upgrade.\n"),
		.threshold_version = ALL_VERSIONS
	},

	/*
	 * 9.3 -> 9.4 Fully implement the 'line' data type in 9.4, which
	 * previously returned "not enabled" by default and was only functionally
	 * enabled with a compile-time switch; as of 9.4 "line" has a different
	 * on-disk representation format.
	 */
	{
		.status = gettext_noop("Checking for incompatible \"line\" data type"),
		.report_filename = "tables_using_line.txt",
		.base_query =
		"SELECT 'pg_catalog.line'::pg_catalog.regtype AS oid",
		.report_text =
		gettext_noop("Your installation contains the \"line\" data type in user tables.\n"
					 "This data type changed its internal and input/output format\n"
					 "between your old and new versions so this\n"
					 "cluster cannot currently be upgraded.  You can\n"
					 "drop the problem columns and restart the upgrade.\n"),
		.threshold_version = 903
	},

	/*
	 * pg_upgrade only preserves these system values: pg_class.oid pg_type.oid
	 * pg_enum.oid
	 *
	 * Many of the reg* data types reference system catalog info that is not
	 * preserved, and hence these data types cannot be used in user tables
	 * upgraded by pg_upgrade.
	 */
	{
		.status = gettext_noop("Checking for reg* data types in user tables"),
		.report_filename = "tables_using_reg.txt",

		/*
		 * Note: older servers will not have all of these reg* types, so we
		 * have to write the query like this rather than depending on casts to
		 * regtype.
		 */
		.base_query =
		"SELECT oid FROM pg_catalog.pg_type t "
		"WHERE t.typnamespace = "
		"        (SELECT oid FROM pg_catalog.pg_namespace "
		"         WHERE nspname = 'pg_catalog') "
		"  AND t.typname IN ( "
		/* pg_class.oid is preserved, so 'regclass' is OK */
		"           'regcollation', "
		"           'regconfig', "
		/* pg_database.oid is preserved, so 'regdatabase' is OK */
		"           'regdictionary', "
		"           'regnamespace', "
		"           'regoper', "
		"           'regoperator', "
		"           'regproc', "
		"           'regprocedure' "
		/* pg_authid.oid is preserved, so 'regrole' is OK */
		/* pg_type.oid is (mostly) preserved, so 'regtype' is OK */
		"         )",
		.report_text =
		gettext_noop("Your installation contains one of the reg* data types in user tables.\n"
					 "These data types reference system OIDs that are not preserved by\n"
					 "pg_upgrade, so this cluster cannot currently be upgraded.  You can\n"
					 "drop the problem columns and restart the upgrade.\n"),
		.threshold_version = ALL_VERSIONS
	},

	/*
	 * PG 16 increased the size of the 'aclitem' type, which breaks the
	 * on-disk format for existing data.
	 */
	{
		.status = gettext_noop("Checking for incompatible \"aclitem\" data type"),
		.report_filename = "tables_using_aclitem.txt",
		.base_query =
		"SELECT 'pg_catalog.aclitem'::pg_catalog.regtype AS oid",
		.report_text =
		gettext_noop("Your installation contains the \"aclitem\" data type in user tables.\n"
					 "The internal format of \"aclitem\" changed in PostgreSQL version 16\n"
					 "so this cluster cannot currently be upgraded.  You can drop the\n"
					 "problem columns and restart the upgrade.\n"),
		.threshold_version = 1500
	},

	/*
	 * It's no longer allowed to create tables or views with "unknown"-type
	 * columns.  We do not complain about views with such columns, because
	 * they should get silently converted to "text" columns during the DDL
	 * dump and reload; it seems unlikely to be worth making users do that by
	 * hand.  However, if there's a table with such a column, the DDL reload
	 * will fail, so we should pre-detect that rather than failing
	 * mid-upgrade.  Worse, if there's a matview with such a column, the DDL
	 * reload will silently change it to "text" which won't match the on-disk
	 * storage (which is like "cstring").  So we *must* reject that.
	 */
	{
		.status = gettext_noop("Checking for invalid \"unknown\" user columns"),
		.report_filename = "tables_using_unknown.txt",
		.base_query =
		"SELECT 'pg_catalog.unknown'::pg_catalog.regtype AS oid",
		.report_text =
		gettext_noop("Your installation contains the \"unknown\" data type in user tables.\n"
					 "This data type is no longer allowed in tables, so this cluster\n"
					 "cannot currently be upgraded.  You can drop the problem columns\n"
					 "and restart the upgrade.\n"),
		.threshold_version = 906
	},

	/*
	 * PG 12 changed the 'sql_identifier' type storage to be based on name,
	 * not varchar, which breaks on-disk format for existing data. So we need
	 * to prevent upgrade when used in user objects (tables, indexes, ...). In
	 * 12, the sql_identifier data type was switched from name to varchar,
	 * which does affect the storage (name is by-ref, but not varlena). This
	 * means user tables using sql_identifier for columns are broken because
	 * the on-disk format is different.
	 */
	{
		.status = gettext_noop("Checking for invalid \"sql_identifier\" user columns"),
		.report_filename = "tables_using_sql_identifier.txt",
		.base_query =
		"SELECT 'information_schema.sql_identifier'::pg_catalog.regtype AS oid",
		.report_text =
		gettext_noop("Your installation contains the \"sql_identifier\" data type in user tables.\n"
					 "The on-disk format for this data type has changed, so this\n"
					 "cluster cannot currently be upgraded.  You can drop the problem\n"
					 "columns and restart the upgrade.\n"),
		.threshold_version = 1100
	},

	/*
	 * JSONB changed its storage format during 9.4 beta, so check for it.
	 */
	{
		.status = gettext_noop("Checking for incompatible \"jsonb\" data type in user tables"),
		.report_filename = "tables_using_jsonb.txt",
		.base_query =
		"SELECT 'pg_catalog.jsonb'::pg_catalog.regtype AS oid",
		.report_text =
		gettext_noop("Your installation contains the \"jsonb\" data type in user tables.\n"
					 "The internal format of \"jsonb\" changed during 9.4 beta so this\n"
					 "cluster cannot currently be upgraded.  You can drop the problem \n"
					 "columns and restart the upgrade.\n"),
		.threshold_version = MANUAL_CHECK,
		.version_hook = jsonb_9_4_check_applicable
	},

	/*
	 * PG 12 removed types abstime, reltime, tinterval.
	 */
	{
		.status = gettext_noop("Checking for removed \"abstime\" data type in user tables"),
		.report_filename = "tables_using_abstime.txt",
		.base_query =
		"SELECT 'pg_catalog.abstime'::pg_catalog.regtype AS oid",
		.report_text =
		gettext_noop("Your installation contains the \"abstime\" data type in user tables.\n"
					 "The \"abstime\" type has been removed in PostgreSQL version 12,\n"
					 "so this cluster cannot currently be upgraded.  You can drop the\n"
					 "problem columns, or change them to another data type, and restart\n"
					 "the upgrade.\n"),
		.threshold_version = 1100
	},
	{
		.status = gettext_noop("Checking for removed \"reltime\" data type in user tables"),
		.report_filename = "tables_using_reltime.txt",
		.base_query =
		"SELECT 'pg_catalog.reltime'::pg_catalog.regtype AS oid",
		.report_text =
		gettext_noop("Your installation contains the \"reltime\" data type in user tables.\n"
					 "The \"reltime\" type has been removed in PostgreSQL version 12,\n"
					 "so this cluster cannot currently be upgraded.  You can drop the\n"
					 "problem columns, or change them to another data type, and restart\n"
					 "the upgrade.\n"),
		.threshold_version = 1100
	},
	{
		.status = gettext_noop("Checking for removed \"tinterval\" data type in user tables"),
		.report_filename = "tables_using_tinterval.txt",
		.base_query =
		"SELECT 'pg_catalog.tinterval'::pg_catalog.regtype AS oid",
		.report_text =
		gettext_noop("Your installation contains the \"tinterval\" data type in user tables.\n"
					 "The \"tinterval\" type has been removed in PostgreSQL version 12,\n"
					 "so this cluster cannot currently be upgraded.  You can drop the\n"
					 "problem columns, or change them to another data type, and restart\n"
					 "the upgrade.\n"),
		.threshold_version = 1100
	},

	/* End of checks marker, must remain last */
	{
		NULL, NULL, NULL, NULL, 0, NULL
	}
};

/*
 * Private state for check_for_data_types_usage()'s UpgradeTask.
 */
struct data_type_check_state
{
	DataTypesUsageChecks *check;	/* the check for this step */
	bool		result;			/* true if check failed for any database */
	PQExpBuffer *report;		/* buffer for report on failed checks */
};

/*
 * Returns a palloc'd query string for the data type check, for use by
 * check_for_data_types_usage()'s UpgradeTask.
 */
static char *
data_type_check_query(int checknum)
{
	DataTypesUsageChecks *check = &data_types_usage_checks[checknum];

	return psprintf("WITH RECURSIVE oids AS ( "
	/* start with the type(s) returned by base_query */
					"	%s "
					"	UNION ALL "
					"	SELECT * FROM ( "
	/* inner WITH because we can only reference the CTE once */
					"		WITH x AS (SELECT oid FROM oids) "
	/* domains on any type selected so far */
					"			SELECT t.oid FROM pg_catalog.pg_type t, x WHERE typbasetype = x.oid AND typtype = 'd' "
					"			UNION ALL "
	/* arrays over any type selected so far */
					"			SELECT t.oid FROM pg_catalog.pg_type t, x WHERE typelem = x.oid AND typtype = 'b' "
					"			UNION ALL "
	/* composite types containing any type selected so far */
					"			SELECT t.oid FROM pg_catalog.pg_type t, pg_catalog.pg_class c, pg_catalog.pg_attribute a, x "
					"			WHERE t.typtype = 'c' AND "
					"				  t.oid = c.reltype AND "
					"				  c.oid = a.attrelid AND "
					"				  NOT a.attisdropped AND "
					"				  a.atttypid = x.oid "
					"			UNION ALL "
	/* ranges containing any type selected so far */
					"			SELECT t.oid FROM pg_catalog.pg_type t, pg_catalog.pg_range r, x "
					"			WHERE t.typtype = 'r' AND r.rngtypid = t.oid AND r.rngsubtype = x.oid"
					"	) foo "
					") "
	/* now look for stored columns of any such type */
					"SELECT n.nspname, c.relname, a.attname "
					"FROM	pg_catalog.pg_class c, "
					"		pg_catalog.pg_namespace n, "
					"		pg_catalog.pg_attribute a "
					"WHERE	c.oid = a.attrelid AND "
					"		NOT a.attisdropped AND "
					"		a.atttypid IN (SELECT oid FROM oids) AND "
					"		c.relkind IN ("
					CppAsString2(RELKIND_RELATION) ", "
					CppAsString2(RELKIND_MATVIEW) ", "
					CppAsString2(RELKIND_INDEX) ") AND "
					"		c.relnamespace = n.oid AND "
	/* exclude possible orphaned temp tables */
					"		n.nspname !~ '^pg_temp_' AND "
					"		n.nspname !~ '^pg_toast_temp_' AND "
	/* exclude system catalogs, too */
					"		n.nspname NOT IN ('pg_catalog', 'information_schema')",
					check->base_query);
}

/*
 * Callback function for processing results of queries for
 * check_for_data_types_usage()'s UpgradeTask.  If the query returned any rows
 * (i.e., the check failed), write the details to the report file.
 */
static void
process_data_type_check(DbInfo *dbinfo, PGresult *res, void *arg)
{
	struct data_type_check_state *state = (struct data_type_check_state *) arg;
	int			ntups = PQntuples(res);
	char		output_path[MAXPGPATH];
	int			i_nspname = PQfnumber(res, "nspname");
	int			i_relname = PQfnumber(res, "relname");
	int			i_attname = PQfnumber(res, "attname");
	FILE	   *script = NULL;

	if (ntups == 0)
		return;

	snprintf(output_path, sizeof(output_path), "%s/%s",
			 log_opts.basedir,
			 state->check->report_filename);

	/*
	 * Make sure we have a buffer to save reports to now that we found a first
	 * failing check.
	 */
	if (*state->report == NULL)
		*state->report = createPQExpBuffer();

	/*
	 * If this is the first time we see an error for the check in question
	 * then print a status message of the failure.
	 */
	if (!state->result)
	{
		pg_log(PG_REPORT, "failed check: %s", _(state->check->status));
		appendPQExpBuffer(*state->report, "\n%s\n%s\n    %s\n",
						  _(state->check->report_text),
						  _("A list of the problem columns is in the file:"),
						  output_path);
	}
	state->result = true;

	if ((script = fopen_priv(output_path, "a")) == NULL)
		pg_fatal("could not open file \"%s\": %m", output_path);

	yb_fprintf_and_log(script, "In database: %s\n", dbinfo->db_name);

	for (int rowno = 0; rowno < ntups; rowno++)
		yb_fprintf_and_log(script, "  %s.%s.%s\n",
						   PQgetvalue(res, rowno, i_nspname),
						   PQgetvalue(res, rowno, i_relname),
						   PQgetvalue(res, rowno, i_attname));

	fclose(script);
}

/*
 * check_for_data_types_usage()
 *	Detect whether there are any stored columns depending on given type(s)
 *
 * If so, write a report to the given file name and signal a failure to the
 * user.
 *
 * The checks to run are defined in a DataTypesUsageChecks structure where
 * each check has a metadata for explaining errors to the user, a base_query,
 * a report filename and a function pointer hook for validating if the check
 * should be executed given the cluster at hand.
 *
 * base_query should be a SELECT yielding a single column named "oid",
 * containing the pg_type OIDs of one or more types that are known to have
 * inconsistent on-disk representations across server versions.
 *
 * We check for the type(s) in tables, matviews, and indexes, but not views;
 * there's no storage involved in a view.
 */
static void
check_for_data_types_usage(ClusterInfo *cluster)
{
	PQExpBuffer report = NULL;
	DataTypesUsageChecks *tmp = data_types_usage_checks;
	int			n_data_types_usage_checks = 0;
	UpgradeTask *task = upgrade_task_create();
	char	  **queries = NULL;
	struct data_type_check_state *states;

	prep_status("Checking data type usage");

	/* Gather number of checks to perform */
	while (tmp->status != NULL)
	{
		n_data_types_usage_checks++;
		tmp++;
	}

	/* Allocate memory for queries and for task states */
	queries = pg_malloc0_array(char *, n_data_types_usage_checks);
	states = pg_malloc0_array(struct data_type_check_state, n_data_types_usage_checks);

	for (int i = 0; i < n_data_types_usage_checks; i++)
	{
		DataTypesUsageChecks *check = &data_types_usage_checks[i];

		if (check->threshold_version == MANUAL_CHECK)
		{
			Assert(check->version_hook);

			/*
			 * Make sure that the check applies to the current cluster version
			 * and skip it if not.
			 */
			if (!check->version_hook(cluster))
				continue;
		}
		else if (check->threshold_version != ALL_VERSIONS)
		{
			if (GET_MAJOR_VERSION(cluster->major_version) > check->threshold_version)
				continue;
		}
		else
			Assert(check->threshold_version == ALL_VERSIONS);

		queries[i] = data_type_check_query(i);

		states[i].check = check;
		states[i].report = &report;

		upgrade_task_add_step(task, queries[i], process_data_type_check,
							  true, &states[i]);
	}

	/*
	 * Connect to each database in the cluster and run all defined checks
	 * against that database before trying the next one.
	 */
	upgrade_task_run(task, cluster);
	upgrade_task_free(task);

	if (report)
	{
		yb_fatal("Data type checks failed: %s", report->data);
		destroyPQExpBuffer(report);
	}
	else
	{
		/* YB: yb_fatal() returns in --check mode, so report ok only here. */
		check_ok();
	}

	for (int i = 0; i < n_data_types_usage_checks; i++)
	{
		if (queries[i])
			pg_free(queries[i]);
	}
	pg_free(queries);
	pg_free(states);
}

/*
 * fix_path_separator
 * For non-Windows, just return the argument.
 * For Windows convert any forward slash to a backslash
 * such as is suitable for arguments to builtin commands
 * like RMDIR and DEL.
 */
static char *
fix_path_separator(char *path)
{
#ifdef WIN32

	char	   *result;
	char	   *c;

	result = pg_strdup(path);

	for (c = result; *c != '\0'; c++)
		if (*c == '/')
			*c = '\\';

	return result;
#else

	return path;
#endif
}

void
output_check_banner(void)
{
	if (user_opts.live_check)
	{
		pg_log(PG_REPORT,
			   "Performing Consistency Checks on Old Live Server\n"
			   "------------------------------------------------");
	}
	else
	{
		pg_log(PG_REPORT,
			   "Performing Consistency Checks\n"
			   "-----------------------------");
	}
}


void
check_and_dump_old_cluster(void)
{
	/* -- OLD -- */

	if (!is_yugabyte_enabled() && !user_opts.live_check)
		start_postmaster(&old_cluster, true);

	if (is_yugabyte_enabled())
	{
		PGconn	   *old_cluster_conn = connectToServer(&old_cluster, "template1");

		/*
		 * --check can be run any time before the upgrade. Upgrade Compatibility
		 * GUC is only required to be set during the actual upgrade.
		 */
		if (!user_opts.check)
			yb_check_upgrade_compatibility_guc(old_cluster_conn);

		yb_check_old_cluster_user(old_cluster_conn);
		yb_check_yugabyte_user(old_cluster_conn);
		yb_check_system_databases_exist(old_cluster_conn);

		PQfinish(old_cluster_conn);
	}

	/*
	 * First check that all databases allow connections since we'll otherwise
	 * fail in later stages.
	 */
	check_for_connection_status(&old_cluster);

	/*
	 * Check for encodings that are no longer supported.
	 */
	check_for_unsupported_encodings(&old_cluster);

	/*
	 * Validate database, user, role and tablespace names from the old
	 * cluster. No need to check in 19 or newer as newline and carriage return
	 * are not allowed at the creation time of the object.
	 */
	if (GET_MAJOR_VERSION(old_cluster.major_version) < 1900)
		check_old_cluster_global_names(&old_cluster);

	/*
	 * Extract a list of databases, tables, and logical replication slots from
	 * the old cluster.
	 */
	get_db_rel_and_slot_infos(&old_cluster);

	/* YB: Enable these checks and other functions to initialize new node */
	if (!is_yugabyte_enabled())
		/* Yugabyte does not support tablespace directories */
		init_tablespaces();

	get_loadable_libraries();


	/*
	 * Check for various failure cases
	 */
	if (!is_yugabyte_enabled())
		/* In Yugabyte this is handled by yb_check_yugabyte_user */
		check_is_install_user(&old_cluster);
	if (!is_yugabyte_enabled())
		/* Yugabyte does not support prepared transactions, see #1125 */
		check_for_prepared_transactions(&old_cluster);
	if (!is_yugabyte_enabled())
		/* YB: there is no clog or multixact data to protect */
		check_for_oldestxid_consistency(&old_cluster);
	if (!is_yugabyte_enabled())
		/* YB: See comment above call to check_cluster_compatibility */
		check_for_isn_and_int8_passing_mismatch(&old_cluster);

	if (GET_MAJOR_VERSION(old_cluster.major_version) >= 1700)
	{
		/*
		 * Logical replication slots can be migrated since PG17. See comments
		 * in get_db_rel_and_slot_infos().
		 */
		check_old_cluster_for_valid_slots();

		/*
		 * Subscriptions and their dependencies can be migrated since PG17.
		 * Before that the logical slots are not upgraded, so we will not be
		 * able to upgrade the logical replication clusters completely.
		 */
		get_subscription_info(&old_cluster);
		check_old_cluster_subscription_state();
	}

	check_for_data_types_usage(&old_cluster);

	/*
	 * Unicode updates can affect some objects that use expressions with
	 * functions dependent on Unicode.
	 */
	check_for_unicode_update(&old_cluster);

	/*
	 * PG 14 changed the function signature of encoding conversion functions.
	 * Conversions from older versions cannot be upgraded automatically
	 * because the user-defined functions used by the encoding conversions
	 * need to be changed to match the new signature.
	 */
	if (!is_yugabyte_enabled() && GET_MAJOR_VERSION(old_cluster.major_version) <= 1300)
		/*
		 * CREATE CONVERSION is not supported by YB,
		 * cannot have user-defined encoding conversions.
		 */
		check_for_user_defined_encoding_conversions(&old_cluster);

	/*
	 * Pre-PG 14 allowed user defined postfix operators, which are not
	 * supported anymore.  Verify there are none, iff applicable.
	 */
	if (GET_MAJOR_VERSION(old_cluster.major_version) <= 1300)
		check_for_user_defined_postfix_ops(&old_cluster);

	/*
	 * PG 14 changed polymorphic functions from anyarray to
	 * anycompatiblearray.
	 */
	if (GET_MAJOR_VERSION(old_cluster.major_version) <= 1300)
		check_for_incompatible_polymorphics(&old_cluster);

	/*
	 * Pre-PG 12 allowed tables to be declared WITH OIDS, which is not
	 * supported anymore. Verify there are none, iff applicable.
	 * In Yugabyte, this was not allowed.
	 */
	if (!is_yugabyte_enabled() && GET_MAJOR_VERSION(old_cluster.major_version) <= 1100)
		check_for_tables_with_oids(&old_cluster);

	/*
	 * Pre-PG 18 allowed child tables to omit not-null constraints that their
	 * parents columns have, but schema restore fails for them.  Verify there
	 * are none, iff applicable.
	 */
	if (GET_MAJOR_VERSION(old_cluster.major_version) <= 1800)
		check_for_not_null_inheritance(&old_cluster);

	/*
	 * The btree_gist extension contains gist_inet_ops and gist_cidr_ops
	 * opclasses that do not reliably give correct answers.  We want to
	 * deprecate and eventually remove those, and as a first step v19 marks
	 * them not-opcdefault and instead marks the replacement in-core opclass
	 * "inet_ops" as opcdefault.  That creates a problem for pg_upgrade: in
	 * versions where those opclasses were marked opcdefault, pg_dump will
	 * dump indexes using them with no explicit opclass specification, so that
	 * restore would create them using the inet_ops opclass.  That would be
	 * incompatible with what's actually in the on-disk files.  So refuse to
	 * upgrade if there are any such indexes.
	 */
	if (GET_MAJOR_VERSION(old_cluster.major_version) <= 1800)
		check_for_gist_inet_ops(&old_cluster);

	/*
	 * Pre-PG 10 allowed tables with 'unknown' type columns and non WAL logged
	 * hash indexes
	 */
	/* These checks are irrelevant for Yugabyte (Pre-PG11 checks) */
	if (!is_yugabyte_enabled() && GET_MAJOR_VERSION(old_cluster.major_version) <= 906)
	{
		if (user_opts.check)
			old_9_6_invalidate_hash_indexes(&old_cluster, true);
	}

	/* 9.5 and below should not have roles starting with pg_ */
	if (!is_yugabyte_enabled() && GET_MAJOR_VERSION(old_cluster.major_version) <= 905)
		check_for_pg_role_prefix(&old_cluster);

	yb_check_invalid_indexes();
	yb_check_pg_stat_monitor();
	yb_check_installed_extensions();
	if (GET_MAJOR_VERSION(old_cluster.major_version) <= 1100)
		yb_check_anon_security_labels();
	yb_check_pgcrypto_schema();
	yb_check_yb_role_prefix();
	yb_check_removed_renamed_catalog_acls();
	yb_check_stale_acl_grantors();

	if (yb_has_check_fatal)
		pg_fatal("%s", "");

	/*
	 * While not a check option, we do this now because this is the only time
	 * the old server is running.
	 */
	if (!user_opts.check)
		generate_old_dump();

	if (!is_yugabyte_enabled() && !user_opts.live_check)
		stop_postmaster(false);
}


void
check_new_cluster(void)
{
	get_db_rel_and_slot_infos(&new_cluster);

	check_new_cluster_is_empty();

	check_loadable_libraries();

	switch (user_opts.transfer_mode)
	{
		case TRANSFER_MODE_CLONE:
			check_file_clone();
			break;
		case TRANSFER_MODE_COPY:
			break;
		case TRANSFER_MODE_COPY_FILE_RANGE:
			check_copy_file_range();
			break;
		case TRANSFER_MODE_LINK:
			check_hard_link(TRANSFER_MODE_LINK);
			break;
		case TRANSFER_MODE_SWAP:

			/*
			 * We do the hard link check for --swap, too, since it's an easy
			 * way to verify the clusters are in the same file system.  This
			 * allows us to take some shortcuts in the file synchronization
			 * step.  With some more effort, we could probably support the
			 * separate-file-system use case, but this mode is unlikely to
			 * offer much benefit if we have to copy the files across file
			 * system boundaries.
			 */
			check_hard_link(TRANSFER_MODE_SWAP);

			/*
			 * There are a few known issues with using --swap to upgrade from
			 * versions older than 10.  For example, the sequence tuple format
			 * changed in v10, and the visibility map format changed in 9.6.
			 * While such problems are not insurmountable (and we may have to
			 * deal with similar problems in the future, anyway), it doesn't
			 * seem worth the effort to support swap mode for upgrades from
			 * long-unsupported versions.
			 */
			if (GET_MAJOR_VERSION(old_cluster.major_version) < 1000)
				pg_fatal("Swap mode can only upgrade clusters from PostgreSQL version %s and later.",
						 "10");

			break;
	}

	check_is_install_user(&new_cluster);

	check_for_prepared_transactions(&new_cluster);

	check_for_new_tablespace_dir();

	check_new_cluster_replication_slots();

	check_new_cluster_subscription_configuration();
}


void
report_clusters_compatible(void)
{
	if (user_opts.check)
	{
		pg_log(PG_REPORT, "\n*Clusters are compatible*");
		/* stops new cluster */
		stop_postmaster(false);

		cleanup_output_dirs();
		exit(0);
	}

	pg_log(PG_REPORT, "\n"
		   "If pg_upgrade fails after this point, you must re-initdb the\n"
		   "new cluster before continuing.");
}


void
issue_warnings_and_set_wal_level(void)
{
	/*
	 * We unconditionally start/stop the new server because pg_resetwal -o set
	 * wal_level to 'minimum'.  If the user is upgrading standby servers using
	 * the rsync instructions, they will need pg_upgrade to write its final
	 * WAL record showing wal_level as 'replica'.
	 */
	start_postmaster(&new_cluster, true);

	/* Reindex hash indexes for old < 10.0 */
	if (GET_MAJOR_VERSION(old_cluster.major_version) <= 906)
		old_9_6_invalidate_hash_indexes(&new_cluster, false);

	report_extension_updates(&new_cluster);

	stop_postmaster(false);
}


void
output_completion_banner(char *deletion_script_file_name)
{
	PQExpBufferData user_specification;

	initPQExpBuffer(&user_specification);
	if (os_info.user_specified)
	{
		appendPQExpBufferStr(&user_specification, "-U ");
		appendShellString(&user_specification, os_info.user);
		appendPQExpBufferChar(&user_specification, ' ');
	}

	pg_log(PG_REPORT,
		   "Some statistics are not transferred by pg_upgrade.\n"
		   "Once you start the new server, consider running these two commands:\n"
		   "    %s/vacuumdb %s--all --analyze-in-stages --missing-stats-only\n"
		   "    %s/vacuumdb %s--all --analyze-only",
		   new_cluster.bindir, user_specification.data,
		   new_cluster.bindir, user_specification.data);

	if (deletion_script_file_name)
		pg_log(PG_REPORT,
			   "Running this script will delete the old cluster's data files:\n"
			   "    %s",
			   deletion_script_file_name);
	else
		pg_log(PG_REPORT,
			   "Could not create a script to delete the old cluster's data files\n"
			   "because user-defined tablespaces or the new cluster's data directory\n"
			   "exist in the old cluster directory.  The old cluster's contents must\n"
			   "be deleted manually.");

	termPQExpBuffer(&user_specification);
}


void
check_cluster_versions(void)
{
	prep_status("Checking cluster versions");

	/* cluster versions should already have been obtained */
	Assert(old_cluster.major_version != 0);
	Assert(new_cluster.major_version != 0);

	/*
	 * We allow upgrades from/to the same major version for alpha/beta
	 * upgrades
	 */

	if (GET_MAJOR_VERSION(old_cluster.major_version) < 902)
		pg_fatal("This utility can only upgrade from PostgreSQL version %s and later.",
				 "9.2");

	/* Only current PG version is supported as a target */
	if (GET_MAJOR_VERSION(new_cluster.major_version) != GET_MAJOR_VERSION(PG_VERSION_NUM))
		pg_fatal("This utility can only upgrade to PostgreSQL version %s.",
				 PG_MAJORVERSION);

	/*
	 * We can't allow downgrading because we use the target pg_dump, and
	 * pg_dump cannot operate on newer database versions, only current and
	 * older versions.
	 */
	if (old_cluster.major_version > new_cluster.major_version)
		pg_fatal("This utility cannot be used to downgrade to older major PostgreSQL versions.");

	/* Ensure binaries match the designated data directories */
	if (GET_MAJOR_VERSION(old_cluster.major_version) !=
		GET_MAJOR_VERSION(old_cluster.bin_version))
		pg_fatal("Old cluster data and binary directories are from different major versions.");
	if (GET_MAJOR_VERSION(new_cluster.major_version) !=
		GET_MAJOR_VERSION(new_cluster.bin_version))
		pg_fatal("New cluster data and binary directories are from different major versions.");

	/*
	 * Since from version 18, newly created database clusters always have
	 * 'signed' default char-signedness, it makes less sense to use
	 * --set-char-signedness option for upgrading from version 18 or later.
	 * Users who want to change the default char signedness of the new
	 * cluster, they can use pg_resetwal manually before the upgrade.
	 */
	if (GET_MAJOR_VERSION(old_cluster.major_version) >= 1800 &&
		user_opts.char_signedness != -1)
		pg_fatal("The option %s cannot be used for upgrades from PostgreSQL %s and later.",
				 "--set-char-signedness", "18");

	check_ok();
}

void
yb_check_cluster_versions(void)
{
	if (!user_opts.check)
		return;

	prep_status("Checking cluster versions");

	/* cluster versions should already have been obtained */
	Assert(old_cluster.major_version != 0);

	if (GET_MAJOR_VERSION(old_cluster.major_version) != 1500)
		pg_fatal("This version of the utility can only be used for checking "
				 "YSQL version 15. The cluster is currently on YSQL version %s",
				 old_cluster.major_version_str);

	check_ok();
}

void
check_cluster_compatibility(void)
{
	/* get/check pg_control data of servers */
	get_control_data(&old_cluster);
	get_control_data(&new_cluster);
	check_control_data(&old_cluster.controldata, &new_cluster.controldata);

	if (user_opts.live_check && old_cluster.port == new_cluster.port)
		pg_fatal("When checking a live server, "
				 "the old and new port numbers must be different.");
}


static void
check_new_cluster_is_empty(void)
{
	int			dbnum;

	for (dbnum = 0; dbnum < new_cluster.dbarr.ndbs; dbnum++)
	{
		int			relnum;
		RelInfoArr *rel_arr = &new_cluster.dbarr.dbs[dbnum].rel_arr;

		for (relnum = 0; relnum < rel_arr->nrels;
			 relnum++)
		{
			/* pg_largeobject and its index should be skipped */
			if (strcmp(rel_arr->rels[relnum].nspname, "pg_catalog") != 0)
				pg_fatal("New cluster database \"%s\" is not empty: found relation \"%s.%s\"",
						 new_cluster.dbarr.dbs[dbnum].db_name,
						 rel_arr->rels[relnum].nspname,
						 rel_arr->rels[relnum].relname);
		}
	}
}

/*
 * A previous run of pg_upgrade might have failed and the new cluster
 * directory recreated, but they might have forgotten to remove
 * the new cluster's tablespace directories.  Therefore, check that
 * new cluster tablespace directories do not already exist.  If
 * they do, it would cause an error while restoring global objects.
 * This allows the failure to be detected at check time, rather than
 * during schema restore.
 */
static void
check_for_new_tablespace_dir(void)
{
	int			tblnum;
	char		new_tablespace_dir[MAXPGPATH];

	prep_status("Checking new cluster tablespace directories");

	for (tblnum = 0; tblnum < new_cluster.num_tablespaces; tblnum++)
	{
		struct stat statbuf;

		snprintf(new_tablespace_dir, MAXPGPATH, "%s%s",
				 new_cluster.tablespaces[tblnum],
				 new_cluster.tablespace_suffix);

		if (stat(new_tablespace_dir, &statbuf) == 0 || errno != ENOENT)
			pg_fatal("new cluster tablespace directory already exists: \"%s\"",
					 new_tablespace_dir);
	}

	check_ok();
}

/*
 * create_script_for_old_cluster_deletion()
 *
 *	This is particularly useful for tablespace deletion.
 */
void
create_script_for_old_cluster_deletion(char **deletion_script_file_name)
{
	FILE	   *script = NULL;
	int			tblnum;
	char		old_cluster_pgdata[MAXPGPATH],
				new_cluster_pgdata[MAXPGPATH];
	char	   *old_tblspc_suffix;

	*deletion_script_file_name = psprintf("%sdelete_old_cluster.%s",
										  SCRIPT_PREFIX, SCRIPT_EXT);

	strlcpy(old_cluster_pgdata, old_cluster.pgdata, MAXPGPATH);
	canonicalize_path(old_cluster_pgdata);

	strlcpy(new_cluster_pgdata, new_cluster.pgdata, MAXPGPATH);
	canonicalize_path(new_cluster_pgdata);

	/* Some people put the new data directory inside the old one. */
	if (path_is_prefix_of_path(old_cluster_pgdata, new_cluster_pgdata))
	{
		pg_log(PG_WARNING,
			   "\nWARNING:  new data directory should not be inside the old data directory, i.e. %s", old_cluster_pgdata);

		/* Unlink file in case it is left over from a previous run. */
		unlink(*deletion_script_file_name);
		pg_free(*deletion_script_file_name);
		*deletion_script_file_name = NULL;
		return;
	}

	/*
	 * Some users (oddly) create tablespaces inside the cluster data
	 * directory.  We can't create a proper old cluster delete script in that
	 * case.
	 */
	for (tblnum = 0; tblnum < new_cluster.num_tablespaces; tblnum++)
	{
		char		new_tablespace_dir[MAXPGPATH];

		strlcpy(new_tablespace_dir, new_cluster.tablespaces[tblnum], MAXPGPATH);
		canonicalize_path(new_tablespace_dir);
		if (path_is_prefix_of_path(old_cluster_pgdata, new_tablespace_dir))
		{
			/* reproduce warning from CREATE TABLESPACE that is in the log */
			pg_log(PG_WARNING,
				   "\nWARNING:  user-defined tablespace locations should not be inside the data directory, i.e. %s", new_tablespace_dir);

			/* Unlink file in case it is left over from a previous run. */
			unlink(*deletion_script_file_name);
			pg_free(*deletion_script_file_name);
			*deletion_script_file_name = NULL;
			return;
		}
	}

	prep_status("Creating script to delete old cluster");

	if ((script = fopen_priv(*deletion_script_file_name, "w")) == NULL)
		pg_fatal("could not open file \"%s\": %m",
				 *deletion_script_file_name);

#ifndef WIN32
	/* add shebang header */
	fprintf(script, "#!/bin/sh\n\n");
#endif

	/* delete old cluster's default tablespace */
	fprintf(script, RMDIR_CMD " %c%s%c\n", PATH_QUOTE,
			fix_path_separator(old_cluster.pgdata), PATH_QUOTE);

	/* delete old cluster's alternate tablespaces */
	old_tblspc_suffix = pg_strdup(old_cluster.tablespace_suffix);
	fix_path_separator(old_tblspc_suffix);
	for (tblnum = 0; tblnum < old_cluster.num_tablespaces; tblnum++)
		fprintf(script, RMDIR_CMD " %c%s%s%c\n", PATH_QUOTE,
				fix_path_separator(old_cluster.tablespaces[tblnum]),
				old_tblspc_suffix, PATH_QUOTE);
	pfree(old_tblspc_suffix);

	fclose(script);

#ifndef WIN32
	if (chmod(*deletion_script_file_name, S_IRWXU) != 0)
		pg_fatal("could not add execute permission to file \"%s\": %m",
				 *deletion_script_file_name);
#endif

	check_ok();
}


/*
 *	check_is_install_user()
 *
 *	Check we are the install user, and that the new cluster
 *	has no other users.
 */
static void
check_is_install_user(ClusterInfo *cluster)
{
	PGresult   *res;
	PGconn	   *conn = connectToServer(cluster, "template1");

	prep_status("Checking database user is the install user");

	/* Can't use pg_authid because only superusers can view it. */
	res = executeQueryOrDie(conn,
							"SELECT rolsuper, oid "
							"FROM pg_catalog.pg_roles "
							"WHERE rolname = current_user "
							"AND rolname !~ '^pg_'");

	/*
	 * We only allow the install user in the new cluster (see comment below)
	 * and we preserve pg_authid.oid, so this must be the install user in the
	 * old cluster too.
	 */
	if (PQntuples(res) != 1 ||
		atooid(PQgetvalue(res, 0, 1)) != BOOTSTRAP_SUPERUSERID)
		pg_fatal("database user \"%s\" is not the install user",
				 os_info.user);

	PQclear(res);

	res = executeQueryOrDie(conn,
							"SELECT COUNT(*) "
							"FROM pg_catalog.pg_roles "
							"WHERE rolname !~ '^pg_'");

	if (PQntuples(res) != 1)
		pg_fatal("could not determine the number of users");

	/*
	 * We only allow the install user in the new cluster because other defined
	 * users might match users defined in the old cluster and generate an
	 * error during pg_dump restore.
	 */
	if (cluster == &new_cluster && strcmp(PQgetvalue(res, 0, 0), "1") != 0)
		pg_fatal("Only the install user can be defined in the new cluster.");

	PQclear(res);

	PQfinish(conn);

	check_ok();
}


/*
 *	check_for_connection_status
 *
 *	Ensure that all non-template0 databases allow connections since they
 *	otherwise won't be restored; and that template0 explicitly doesn't allow
 *	connections since it would make pg_dumpall --globals restore fail.
 */
static void
check_for_connection_status(ClusterInfo *cluster)
{
	int			dbnum;
	PGconn	   *conn_template1;
	PGresult   *dbres;
	int			ntups;
	int			i_datname;
	int			i_datallowconn;
	int			i_datconnlimit;
	FILE	   *script = NULL;
	char		output_path[MAXPGPATH];

	prep_status("Checking database connection settings");

	snprintf(output_path, sizeof(output_path), "%s/%s",
			 log_opts.basedir,
			 "databases_cannot_connect_to.txt");

	conn_template1 = connectToServer(cluster, "template1");

	/* get database names */
	dbres = executeQueryOrDie(conn_template1,
							  "SELECT	datname, datallowconn, datconnlimit "
							  "FROM	pg_catalog.pg_database");

	i_datname = PQfnumber(dbres, "datname");
	i_datallowconn = PQfnumber(dbres, "datallowconn");
	i_datconnlimit = PQfnumber(dbres, "datconnlimit");

	ntups = PQntuples(dbres);
	for (dbnum = 0; dbnum < ntups; dbnum++)
	{
		char	   *datname = PQgetvalue(dbres, dbnum, i_datname);
		char	   *datallowconn = PQgetvalue(dbres, dbnum, i_datallowconn);
		char	   *datconnlimit = PQgetvalue(dbres, dbnum, i_datconnlimit);

		if (strcmp(datname, "template0") == 0)
		{
			/* avoid restore failure when pg_dumpall tries to create template0 */
			if (strcmp(datallowconn, "t") == 0)
				pg_fatal("template0 must not allow connections, "
						 "i.e. its pg_database.datallowconn must be false");
		}
		else
		{
			/*
			 * Avoid datallowconn == false databases from being skipped on
			 * restore, and ensure that no databases are marked invalid with
			 * datconnlimit == -2.
			 */
			if ((strcmp(datallowconn, "f") == 0) || strcmp(datconnlimit, "-2") == 0)
			{
				if (script == NULL && (script = fopen_priv(output_path, "w")) == NULL)
					pg_fatal("could not open file \"%s\": %m", output_path);

				yb_fprintf_and_log(script, "%s\n", datname);
			}
		}
	}

	PQclear(dbres);

	PQfinish(conn_template1);

	if (script)
	{
		fclose(script);
		if (!is_yugabyte_enabled())
			pg_log(PG_REPORT, "fatal");
		yb_fatal("All non-template0 databases must allow connections, i.e. their\n"
				 "pg_database.datallowconn must be true and pg_database.datconnlimit\n"
				 "must not be -2.  Your installation contains non-template0 databases\n"
				 "which cannot be connected to.  Consider allowing connection for all\n"
				 "non-template0 databases or drop the databases which do not allow\n"
				 "connections.  A list of databases with the problem is in the file:\n"
				 "    %s", output_path);
	}
	else
		check_ok();
}


/*
 * check_for_unsupported_encodings()
 */
static void
check_for_unsupported_encodings(ClusterInfo *cluster)
{
	int			i_datname;
	int			i_encoding;
	int			ntups;
	PGresult   *res;
	PGconn	   *conn;
	FILE	   *script = NULL;
	char		output_path[MAXPGPATH];

	prep_status("Checking for unsupported encodings");

	snprintf(output_path, sizeof(output_path), "%s/%s",
			 log_opts.basedir,
			 "databases_unsupported_encoding.txt");

	conn = connectToServer(cluster, "template1");

	res = executeQueryOrDie(conn,
							"SELECT datname, encoding "
							"FROM pg_catalog.pg_database");
	ntups = PQntuples(res);
	i_datname = PQfnumber(res, "datname");
	i_encoding = PQfnumber(res, "encoding");
	for (int rowno = 0; rowno < ntups; rowno++)
	{
		char	   *datname = PQgetvalue(res, rowno, i_datname);
		int			encoding = atoi(PQgetvalue(res, rowno, i_encoding));

		if (!PG_VALID_BE_ENCODING(encoding))
		{
			if (script == NULL && (script = fopen_priv(output_path, "w")) == NULL)
				pg_fatal("could not open file \"%s\": %m", output_path);

			yb_fprintf_and_log(script, "%s\n", datname);
		}
	}
	PQclear(res);
	PQfinish(conn);

	if (script)
	{
		fclose(script);
		if (!is_yugabyte_enabled())
			pg_log(PG_REPORT, "fatal");
		yb_fatal("Your installation contains databases using encodings that are\n"
				 "no longer supported.  Consider dumping and restoring with UTF8.\n"
				 "A list of databases with unsupported encodings is in the file:\n"
				 "    %s", output_path);
	}
	else
		check_ok();
}


/*
 *	check_for_prepared_transactions()
 *
 *	Make sure there are no prepared transactions because the storage format
 *	might have changed.
 */
static void
check_for_prepared_transactions(ClusterInfo *cluster)
{
	PGresult   *res;
	PGconn	   *conn = connectToServer(cluster, "template1");

	prep_status("Checking for prepared transactions");

	res = executeQueryOrDie(conn,
							"SELECT * "
							"FROM pg_catalog.pg_prepared_xacts");

	if (PQntuples(res) != 0)
	{
		if (cluster == &old_cluster)
			pg_fatal("The source cluster contains prepared transactions");
		else
			pg_fatal("The target cluster contains prepared transactions");
	}

	PQclear(res);

	PQfinish(conn);

	check_ok();
}

/*
 * Callback function for processing result of query for
 * check_for_isn_and_int8_passing_mismatch()'s UpgradeTask.  If the query
 * returned any rows (i.e., the check failed), write the details to the report
 * file.
 */
static void
process_isn_and_int8_passing_mismatch(DbInfo *dbinfo, PGresult *res, void *arg)
{
	int			ntups = PQntuples(res);
	int			i_nspname = PQfnumber(res, "nspname");
	int			i_proname = PQfnumber(res, "proname");
	UpgradeTaskReport *report = (UpgradeTaskReport *) arg;

	if (ntups == 0)
		return;

	if (report->file == NULL &&
		(report->file = fopen_priv(report->path, "w")) == NULL)
		pg_fatal("could not open file \"%s\": %m", report->path);

	fprintf(report->file, "In database: %s\n", dbinfo->db_name);

	for (int rowno = 0; rowno < ntups; rowno++)
		fprintf(report->file, "  %s.%s\n",
				PQgetvalue(res, rowno, i_nspname),
				PQgetvalue(res, rowno, i_proname));
}

/*
 *	check_for_isn_and_int8_passing_mismatch()
 *
 *	contrib/isn relies on data type int8, and in 8.4 int8 can now be passed
 *	by value.  The schema dumps the CREATE TYPE PASSEDBYVALUE setting so
 *	it must match for the old and new servers.
 */
static void
check_for_isn_and_int8_passing_mismatch(ClusterInfo *cluster)
{
	UpgradeTask *task;
	UpgradeTaskReport report;
	const char *query = "SELECT n.nspname, p.proname "
		"FROM   pg_catalog.pg_proc p, "
		"       pg_catalog.pg_namespace n "
		"WHERE  p.pronamespace = n.oid AND "
		"       p.probin = '$libdir/isn'";

	prep_status("Checking for contrib/isn with bigint-passing mismatch");

	if (old_cluster.controldata.float8_pass_by_value ==
		new_cluster.controldata.float8_pass_by_value)
	{
		/* no mismatch */
		check_ok();
		return;
	}

	report.file = NULL;
	snprintf(report.path, sizeof(report.path), "%s/%s",
			 log_opts.basedir,
			 "contrib_isn_and_int8_pass_by_value.txt");

	task = upgrade_task_create();
	upgrade_task_add_step(task, query, process_isn_and_int8_passing_mismatch,
						  true, &report);
	upgrade_task_run(task, cluster);
	upgrade_task_free(task);

	if (report.file)
	{
		fclose(report.file);
		pg_log(PG_REPORT, "fatal");
		pg_fatal("Your installation contains \"contrib/isn\" functions which rely on the\n"
				 "bigint data type.  Your old and new clusters pass bigint values\n"
				 "differently so this cluster cannot currently be upgraded.  You can\n"
				 "manually dump databases in the old cluster that use \"contrib/isn\"\n"
				 "facilities, drop them, perform the upgrade, and then restore them.  A\n"
				 "list of the problem functions is in the file:\n"
				 "    %s", report.path);
	}
	else
		check_ok();
}

/*
 * Callback function for processing result of query for
 * check_for_user_defined_postfix_ops()'s UpgradeTask.  If the query returned
 * any rows (i.e., the check failed), write the details to the report file.
 */
static void
process_user_defined_postfix_ops(DbInfo *dbinfo, PGresult *res, void *arg)
{
	UpgradeTaskReport *report = (UpgradeTaskReport *) arg;
	int			ntups = PQntuples(res);
	int			i_oproid = PQfnumber(res, "oproid");
	int			i_oprnsp = PQfnumber(res, "oprnsp");
	int			i_oprname = PQfnumber(res, "oprname");
	int			i_typnsp = PQfnumber(res, "typnsp");
	int			i_typname = PQfnumber(res, "typname");

	if (ntups == 0)
		return;

	if (report->file == NULL &&
		(report->file = fopen_priv(report->path, "w")) == NULL)
		pg_fatal("could not open file \"%s\": %m", report->path);

	fprintf(report->file, "In database: %s\n", dbinfo->db_name);

	for (int rowno = 0; rowno < ntups; rowno++)
		fprintf(report->file, "  (oid=%s) %s.%s (%s.%s, NONE)\n",
				PQgetvalue(res, rowno, i_oproid),
				PQgetvalue(res, rowno, i_oprnsp),
				PQgetvalue(res, rowno, i_oprname),
				PQgetvalue(res, rowno, i_typnsp),
				PQgetvalue(res, rowno, i_typname));
}

/*
 * Verify that no user defined postfix operators exist.
 */
static void
check_for_user_defined_postfix_ops(ClusterInfo *cluster)
{
	UpgradeTaskReport report;
	UpgradeTask *task = upgrade_task_create();
	const char *query;

	/*
	 * The query below hardcodes FirstNormalObjectId as 16384 rather than
	 * interpolating that C #define into the query because, if that #define is
	 * ever changed, the cutoff we want to use is the value used by
	 * pre-version 14 servers, not that of some future version.
	 */
	query = "SELECT o.oid AS oproid, "
		"       n.nspname AS oprnsp, "
		"       o.oprname, "
		"       tn.nspname AS typnsp, "
		"       t.typname "
		"FROM pg_catalog.pg_operator o, "
		"     pg_catalog.pg_namespace n, "
		"     pg_catalog.pg_type t, "
		"     pg_catalog.pg_namespace tn "
		"WHERE o.oprnamespace = n.oid AND "
		"      o.oprleft = t.oid AND "
		"      t.typnamespace = tn.oid AND "
		"      o.oprright = 0 AND "
		"      o.oid >= 16384";

	prep_status("Checking for user-defined postfix operators");

	report.file = NULL;
	snprintf(report.path, sizeof(report.path), "%s/%s",
			 log_opts.basedir,
			 "postfix_ops.txt");

	upgrade_task_add_step(task, query, process_user_defined_postfix_ops,
						  true, &report);
	upgrade_task_run(task, cluster);
	upgrade_task_free(task);

	if (report.file)
	{
		fclose(report.file);
		if (!is_yugabyte_enabled())
			pg_log(PG_REPORT, "fatal");
		yb_fatal("Your installation contains user-defined postfix operators, which are not\n"
				 "supported anymore.  Consider dropping the postfix operators and replacing\n"
				 "them with prefix operators or function calls.\n"
				 "A list of user-defined postfix operators is in the file:\n"
				 "    %s", report.path);
	}
	else
		check_ok();
}

/*
 * Callback function for processing results of query for
 * check_for_incompatible_polymorphics()'s UpgradeTask.  If the query returned
 * any rows (i.e., the check failed), write the details to the report file.
 */
static void
process_incompat_polymorphics(DbInfo *dbinfo, PGresult *res, void *arg)
{
	UpgradeTaskReport *report = (UpgradeTaskReport *) arg;
	int			ntups = PQntuples(res);
	int			i_objkind = PQfnumber(res, "objkind");
	int			i_objname = PQfnumber(res, "objname");

	if (ntups == 0)
		return;

	if (report->file == NULL &&
		(report->file = fopen_priv(report->path, "w")) == NULL)
		pg_fatal("could not open file \"%s\": %m", report->path);

	fprintf(report->file, "In database: %s\n", dbinfo->db_name);

	for (int rowno = 0; rowno < ntups; rowno++)
		fprintf(report->file, "  %s: %s\n",
				PQgetvalue(res, rowno, i_objkind),
				PQgetvalue(res, rowno, i_objname));
}

/*
 *	check_for_incompatible_polymorphics()
 *
 *	Make sure nothing is using old polymorphic functions with
 *	anyarray/anyelement rather than the new anycompatible variants.
 */
static void
check_for_incompatible_polymorphics(ClusterInfo *cluster)
{
	PQExpBufferData old_polymorphics;
	UpgradeTask *task = upgrade_task_create();
	UpgradeTaskReport report;
	char	   *query;

	prep_status("Checking for incompatible polymorphic functions");

	report.file = NULL;
	snprintf(report.path, sizeof(report.path), "%s/%s",
			 log_opts.basedir,
			 "incompatible_polymorphics.txt");

	/* The set of problematic functions varies a bit in different versions */
	initPQExpBuffer(&old_polymorphics);

	appendPQExpBufferStr(&old_polymorphics,
						 "'array_append(anyarray,anyelement)'"
						 ", 'array_cat(anyarray,anyarray)'"
						 ", 'array_prepend(anyelement,anyarray)'");

	if (GET_MAJOR_VERSION(cluster->major_version) >= 903)
		appendPQExpBufferStr(&old_polymorphics,
							 ", 'array_remove(anyarray,anyelement)'"
							 ", 'array_replace(anyarray,anyelement,anyelement)'");

	if (GET_MAJOR_VERSION(cluster->major_version) >= 905)
		appendPQExpBufferStr(&old_polymorphics,
							 ", 'array_position(anyarray,anyelement)'"
							 ", 'array_position(anyarray,anyelement,integer)'"
							 ", 'array_positions(anyarray,anyelement)'"
							 ", 'width_bucket(anyelement,anyarray)'");

	/*
	 * The query below hardcodes FirstNormalObjectId as 16384 rather than
	 * interpolating that C #define into the query because, if that #define is
	 * ever changed, the cutoff we want to use is the value used by
	 * pre-version 14 servers, not that of some future version.
	 */

	/* Aggregate transition functions */
	query = psprintf("SELECT 'aggregate' AS objkind, p.oid::regprocedure::text AS objname "
					 "FROM pg_proc AS p "
					 "JOIN pg_aggregate AS a ON a.aggfnoid=p.oid "
					 "JOIN pg_proc AS transfn ON transfn.oid=a.aggtransfn "
					 "WHERE p.oid >= 16384 "
					 "AND a.aggtransfn = ANY(ARRAY[%s]::regprocedure[]) "
					 "AND a.aggtranstype = ANY(ARRAY['anyarray', 'anyelement']::regtype[]) "

	/* Aggregate final functions */
					 "UNION ALL "
					 "SELECT 'aggregate' AS objkind, p.oid::regprocedure::text AS objname "
					 "FROM pg_proc AS p "
					 "JOIN pg_aggregate AS a ON a.aggfnoid=p.oid "
					 "JOIN pg_proc AS finalfn ON finalfn.oid=a.aggfinalfn "
					 "WHERE p.oid >= 16384 "
					 "AND a.aggfinalfn = ANY(ARRAY[%s]::regprocedure[]) "
					 "AND a.aggtranstype = ANY(ARRAY['anyarray', 'anyelement']::regtype[]) "

	/* Operators */
					 "UNION ALL "
					 "SELECT 'operator' AS objkind, op.oid::regoperator::text AS objname "
					 "FROM pg_operator AS op "
					 "WHERE op.oid >= 16384 "
					 "AND oprcode = ANY(ARRAY[%s]::regprocedure[]) "
					 "AND oprleft = ANY(ARRAY['anyarray', 'anyelement']::regtype[])",
					 old_polymorphics.data,
					 old_polymorphics.data,
					 old_polymorphics.data);

	upgrade_task_add_step(task, query, process_incompat_polymorphics,
						  true, &report);
	upgrade_task_run(task, cluster);
	upgrade_task_free(task);

	if (report.file)
	{
		fclose(report.file);
		if (!is_yugabyte_enabled())
			pg_log(PG_REPORT, "fatal");
		yb_fatal("Your installation contains user-defined objects that refer to internal\n"
				 "polymorphic functions with arguments of type \"anyarray\" or \"anyelement\".\n"
				 "These user-defined objects must be dropped before upgrading and restored\n"
				 "afterwards, changing them to refer to the new corresponding functions with\n"
				 "arguments of type \"anycompatiblearray\" and \"anycompatible\".\n"
				 "A list of the problematic objects is in the file:\n"
				 "    %s", report.path);
	}
	else
		check_ok();

	termPQExpBuffer(&old_polymorphics);
	pg_free(query);
}

/*
 * Callback function for processing results of query for
 * check_for_tables_with_oids()'s UpgradeTask.  If the query returned any rows
 * (i.e., the check failed), write the details to the report file.
 */
static void
process_with_oids_check(DbInfo *dbinfo, PGresult *res, void *arg)
{
	UpgradeTaskReport *report = (UpgradeTaskReport *) arg;
	int			ntups = PQntuples(res);
	int			i_nspname = PQfnumber(res, "nspname");
	int			i_relname = PQfnumber(res, "relname");

	if (ntups == 0)
		return;

	if (report->file == NULL &&
		(report->file = fopen_priv(report->path, "w")) == NULL)
		pg_fatal("could not open file \"%s\": %m", report->path);

	fprintf(report->file, "In database: %s\n", dbinfo->db_name);

	for (int rowno = 0; rowno < ntups; rowno++)
		fprintf(report->file, "  %s.%s\n",
				PQgetvalue(res, rowno, i_nspname),
				PQgetvalue(res, rowno, i_relname));
}

/*
 * Verify that no tables are declared WITH OIDS.
 */
static void
check_for_tables_with_oids(ClusterInfo *cluster)
{
	UpgradeTaskReport report;
	UpgradeTask *task = upgrade_task_create();
	const char *query = "SELECT n.nspname, c.relname "
		"FROM   pg_catalog.pg_class c, "
		"       pg_catalog.pg_namespace n "
		"WHERE  c.relnamespace = n.oid AND "
		"       c.relhasoids AND"
		"       n.nspname NOT IN ('pg_catalog')";

	prep_status("Checking for tables WITH OIDS");

	report.file = NULL;
	snprintf(report.path, sizeof(report.path), "%s/%s",
			 log_opts.basedir,
			 "tables_with_oids.txt");

	upgrade_task_add_step(task, query, process_with_oids_check,
						  true, &report);
	upgrade_task_run(task, cluster);
	upgrade_task_free(task);

	if (report.file)
	{
		fclose(report.file);
		pg_log(PG_REPORT, "fatal");
		pg_fatal("Your installation contains tables declared WITH OIDS, which is not\n"
				 "supported anymore.  Consider removing the oid column using\n"
				 "    ALTER TABLE ... SET WITHOUT OIDS;\n"
				 "A list of tables with the problem is in the file:\n"
				 "    %s", report.path);
	}
	else
		check_ok();
}

/*
 * Callback function for processing results of query for
 * check_for_not_null_inheritance.
 */
static void
process_inconsistent_notnull(DbInfo *dbinfo, PGresult *res, void *arg)
{
	UpgradeTaskReport *report = (UpgradeTaskReport *) arg;
	int			ntups = PQntuples(res);
	int			i_nspname = PQfnumber(res, "nspname");
	int			i_relname = PQfnumber(res, "relname");
	int			i_attname = PQfnumber(res, "attname");

	if (ntups == 0)
		return;

	if (report->file == NULL &&
		(report->file = fopen_priv(report->path, "w")) == NULL)
		pg_fatal("could not open file \"%s\": %m", report->path);

	yb_fprintf_and_log(report->file, "In database: %s\n", dbinfo->db_name);

	for (int rowno = 0; rowno < ntups; rowno++)
	{
		yb_fprintf_and_log(report->file, "  %s.%s.%s\n",
						   PQgetvalue(res, rowno, i_nspname),
						   PQgetvalue(res, rowno, i_relname),
						   PQgetvalue(res, rowno, i_attname));
	}
}

/*
 * check_for_not_null_inheritance()
 *
 * An attempt to create child tables lacking not-null constraints that are
 * present in their parents errors out.  This can no longer occur since 18,
 * but previously there were various ways for that to happen.  Check that
 * the cluster to be upgraded doesn't have any of those problems.
 */
static void
check_for_not_null_inheritance(ClusterInfo *cluster)
{
	UpgradeTaskReport report;
	UpgradeTask *task;
	const char *query;

	prep_status("Checking for not-null constraint inconsistencies");

	report.file = NULL;
	snprintf(report.path, sizeof(report.path), "%s/%s",
			 log_opts.basedir,
			 "not_null_inconsistent_columns.txt");

	query = "SELECT nspname, cc.relname, ac.attname "
		"FROM pg_catalog.pg_inherits i, pg_catalog.pg_attribute ac, "
		"     pg_catalog.pg_attribute ap, pg_catalog.pg_class cc, "
		"     pg_catalog.pg_namespace nc "
		"WHERE cc.oid = ac.attrelid AND i.inhrelid = ac.attrelid "
		"      AND i.inhparent = ap.attrelid AND ac.attname = ap.attname "
		"      AND cc.relnamespace = nc.oid "
		"      AND ap.attnum > 0 and ap.attnotnull AND NOT ac.attnotnull";

	task = upgrade_task_create();
	upgrade_task_add_step(task, query,
						  process_inconsistent_notnull,
						  true, &report);
	upgrade_task_run(task, cluster);
	upgrade_task_free(task);

	if (report.file)
	{
		fclose(report.file);
		if (!is_yugabyte_enabled())
			pg_log(PG_REPORT, "fatal");
		yb_fatal("Your installation contains inconsistent NOT NULL constraints.\n"
				 "If the parent column(s) are NOT NULL, then the child column must\n"
				 "also be marked NOT NULL, or the upgrade will fail.\n"
				 "You can fix this by running\n"
				 "    ALTER TABLE tablename ALTER column SET NOT NULL;\n"
				 "on each column listed in the file:\n"
				 "    %s", report.path);
	}
	else
		check_ok();
}

/*
 * Callback function for processing results of query for
 * check_for_gist_inet_ops()'s UpgradeTask.  If the query returned any rows
 * (i.e., the check failed), write the details to the report file.
 */
static void
process_gist_inet_ops_check(DbInfo *dbinfo, PGresult *res, void *arg)
{
	UpgradeTaskReport *report = (UpgradeTaskReport *) arg;
	int			ntups = PQntuples(res);
	int			i_nspname = PQfnumber(res, "nspname");
	int			i_relname = PQfnumber(res, "relname");

	if (ntups == 0)
		return;

	if (report->file == NULL &&
		(report->file = fopen_priv(report->path, "w")) == NULL)
		pg_fatal("could not open file \"%s\": %m", report->path);

	yb_fprintf_and_log(report->file, "In database: %s\n", dbinfo->db_name);

	for (int rowno = 0; rowno < ntups; rowno++)
		yb_fprintf_and_log(report->file, "  %s.%s\n",
						   PQgetvalue(res, rowno, i_nspname),
						   PQgetvalue(res, rowno, i_relname));
}

/*
 * Verify that no indexes use gist_inet_ops/gist_cidr_ops, unless the
 * opclasses have been changed to not-opcdefault (which would allow
 * the old server to dump the index definitions with explicit opclasses).
 */
static void
check_for_gist_inet_ops(ClusterInfo *cluster)
{
	UpgradeTaskReport report;
	UpgradeTask *task = upgrade_task_create();
	const char *query = "SELECT nc.nspname, cc.relname "
		"FROM   pg_catalog.pg_opclass oc, pg_catalog.pg_index i, "
		"       pg_catalog.pg_class cc, pg_catalog.pg_namespace nc "
		"WHERE  oc.opcmethod = " CppAsString2(GIST_AM_OID)
		"       AND oc.opcname IN ('gist_inet_ops', 'gist_cidr_ops')"
		"       AND oc.opcdefault"
		"       AND oc.oid = any(i.indclass)"
		"       AND i.indexrelid = cc.oid AND cc.relnamespace = nc.oid";

	prep_status("Checking for uses of gist_inet_ops/gist_cidr_ops");

	report.file = NULL;
	snprintf(report.path, sizeof(report.path), "%s/%s",
			 log_opts.basedir,
			 "gist_inet_ops.txt");

	upgrade_task_add_step(task, query, process_gist_inet_ops_check,
						  true, &report);
	upgrade_task_run(task, cluster);
	upgrade_task_free(task);

	if (report.file)
	{
		fclose(report.file);
		if (!is_yugabyte_enabled())
			pg_log(PG_REPORT, "fatal");
		yb_fatal("Your installation contains indexes that use the btree_gist extension's\n"
				 "gist_inet_ops or gist_cidr_ops operator classes, which cannot be\n"
				 "binary-upgraded.  Replace them with indexes that use the built-in GiST\n"
				 "inet_ops operator class.\n"
				 "A list of indexes with the problem is in the file:\n"
				 "    %s", report.path);
	}
	else
		check_ok();
}

/*
 * check_for_pg_role_prefix()
 *
 *	Versions older than 9.6 should not have any pg_* roles
 */
static void
check_for_pg_role_prefix(ClusterInfo *cluster)
{
	PGresult   *res;
	PGconn	   *conn = connectToServer(cluster, "template1");
	int			ntups;
	int			i_roloid;
	int			i_rolname;
	FILE	   *script = NULL;
	char		output_path[MAXPGPATH];

	prep_status("Checking for roles starting with \"pg_\"");

	snprintf(output_path, sizeof(output_path), "%s/%s",
			 log_opts.basedir,
			 "pg_role_prefix.txt");

	res = executeQueryOrDie(conn,
							"SELECT oid AS roloid, rolname "
							"FROM pg_catalog.pg_roles "
							"WHERE rolname ~ '^pg_'");

	ntups = PQntuples(res);
	i_roloid = PQfnumber(res, "roloid");
	i_rolname = PQfnumber(res, "rolname");
	for (int rowno = 0; rowno < ntups; rowno++)
	{
		if (script == NULL && (script = fopen_priv(output_path, "w")) == NULL)
			pg_fatal("could not open file \"%s\": %m", output_path);
		fprintf(script, "%s (oid=%s)\n",
				PQgetvalue(res, rowno, i_rolname),
				PQgetvalue(res, rowno, i_roloid));
	}

	PQclear(res);

	PQfinish(conn);

	if (script)
	{
		fclose(script);
		pg_log(PG_REPORT, "fatal");
		pg_fatal("Your installation contains roles starting with \"pg_\".\n"
				 "\"pg_\" is a reserved prefix for system roles.  The cluster\n"
				 "cannot be upgraded until these roles are renamed.\n"
				 "A list of roles starting with \"pg_\" is in the file:\n"
				 "    %s", output_path);
	}
	else
		check_ok();
}

/*
 * Callback function for processing results of query for
 * check_for_user_defined_encoding_conversions()'s UpgradeTask.  If the query
 * returned any rows (i.e., the check failed), write the details to the report
 * file.
 */
static void
process_user_defined_encoding_conversions(DbInfo *dbinfo, PGresult *res, void *arg)
{
	UpgradeTaskReport *report = (UpgradeTaskReport *) arg;
	int			ntups = PQntuples(res);
	int			i_conoid = PQfnumber(res, "conoid");
	int			i_conname = PQfnumber(res, "conname");
	int			i_nspname = PQfnumber(res, "nspname");

	if (ntups == 0)
		return;

	if (report->file == NULL &&
		(report->file = fopen_priv(report->path, "w")) == NULL)
		pg_fatal("could not open file \"%s\": %m", report->path);

	fprintf(report->file, "In database: %s\n", dbinfo->db_name);

	for (int rowno = 0; rowno < ntups; rowno++)
		fprintf(report->file, "  (oid=%s) %s.%s\n",
				PQgetvalue(res, rowno, i_conoid),
				PQgetvalue(res, rowno, i_nspname),
				PQgetvalue(res, rowno, i_conname));
}

/*
 * Verify that no user-defined encoding conversions exist.
 */
static void
check_for_user_defined_encoding_conversions(ClusterInfo *cluster)
{
	UpgradeTaskReport report;
	UpgradeTask *task = upgrade_task_create();
	const char *query;

	prep_status("Checking for user-defined encoding conversions");

	report.file = NULL;
	snprintf(report.path, sizeof(report.path), "%s/%s",
			 log_opts.basedir,
			 "encoding_conversions.txt");

	/*
	 * The query below hardcodes FirstNormalObjectId as 16384 rather than
	 * interpolating that C #define into the query because, if that #define is
	 * ever changed, the cutoff we want to use is the value used by
	 * pre-version 14 servers, not that of some future version.
	 */
	query = "SELECT c.oid as conoid, c.conname, n.nspname "
		"FROM pg_catalog.pg_conversion c, "
		"     pg_catalog.pg_namespace n "
		"WHERE c.connamespace = n.oid AND "
		"      c.oid >= 16384";

	upgrade_task_add_step(task, query,
						  process_user_defined_encoding_conversions,
						  true, &report);
	upgrade_task_run(task, cluster);
	upgrade_task_free(task);

	if (report.file)
	{
		fclose(report.file);
		pg_log(PG_REPORT, "fatal");
		pg_fatal("Your installation contains user-defined encoding conversions.\n"
				 "The conversion function parameters changed in PostgreSQL version 14\n"
				 "so this cluster cannot currently be upgraded.  You can remove the\n"
				 "encoding conversions in the old cluster and restart the upgrade.\n"
				 "A list of user-defined encoding conversions is in the file:\n"
				 "    %s", report.path);
	}
	else
		check_ok();
}

/*
 * Callback function for processing results of query for
 * check_for_unicode_update()'s UpgradeTask.  If the query returned any rows
 * (i.e., the check failed), write the details to the report file.
 */
static void
process_unicode_update(DbInfo *dbinfo, PGresult *res, void *arg)
{
	UpgradeTaskReport *report = (UpgradeTaskReport *) arg;
	int			ntups = PQntuples(res);
	int			i_reloid = PQfnumber(res, "reloid");
	int			i_nspname = PQfnumber(res, "nspname");
	int			i_relname = PQfnumber(res, "relname");

	if (ntups == 0)
		return;

	if (report->file == NULL &&
		(report->file = fopen_priv(report->path, "w")) == NULL)
		pg_fatal("could not open file \"%s\": %m", report->path);

	fprintf(report->file, "In database: %s\n", dbinfo->db_name);

	for (int rowno = 0; rowno < ntups; rowno++)
		fprintf(report->file, "  (oid=%s) %s.%s\n",
				PQgetvalue(res, rowno, i_reloid),
				PQgetvalue(res, rowno, i_nspname),
				PQgetvalue(res, rowno, i_relname));
}

/*
 * Check if the Unicode version built into Postgres changed between the old
 * cluster and the new cluster.
 */
static bool
unicode_version_changed(ClusterInfo *cluster)
{
	PGconn	   *conn_template1 = connectToServer(cluster, "template1");
	PGresult   *res;
	char	   *old_unicode_version;
	bool		unicode_updated;

	res = executeQueryOrDie(conn_template1, "SELECT unicode_version()");
	old_unicode_version = PQgetvalue(res, 0, 0);
	unicode_updated = (strcmp(old_unicode_version, PG_UNICODE_VERSION) != 0);

	PQclear(res);
	PQfinish(conn_template1);

	return unicode_updated;
}

/*
 * check_for_unicode_update()
 *
 * Check if the version of Unicode in the old server and the new server
 * differ. If so, check for indexes, partitioned tables, or constraints that
 * use expressions with functions dependent on Unicode behavior.
 */
static void
check_for_unicode_update(ClusterInfo *cluster)
{
	UpgradeTaskReport report;
	UpgradeTask *task;
	const char *query;

	/*
	 * The builtin provider did not exist prior to version 17. While there are
	 * still problems that could potentially be caught from earlier versions,
	 * such as an index on NORMALIZE(), we don't check for that here.
	 */
	if (GET_MAJOR_VERSION(cluster->major_version) < 1700)
		return;

	prep_status("Checking for objects affected by Unicode update");

	if (!unicode_version_changed(cluster))
	{
		check_ok();
		return;
	}

	report.file = NULL;
	snprintf(report.path, sizeof(report.path), "%s/%s",
			 log_opts.basedir,
			 "unicode_dependent_rels.txt");

	query =
	/* collations that use built-in Unicode for character semantics */
		"WITH collations(collid) AS ( "
		"  SELECT oid FROM pg_collation "
		"  WHERE collprovider='b' AND colllocale IN ('C.UTF-8','PG_UNICODE_FAST') "
	/* include default collation, if appropriate */
		"  UNION "
		"  SELECT 'pg_catalog.default'::regcollation FROM pg_database "
		"  WHERE datname = current_database() AND "
		"  datlocprovider='b' AND datlocale IN ('C.UTF-8','PG_UNICODE_FAST') "
		"), "
	/* functions that use built-in Unicode */
		"functions(procid) AS ( "
		"  SELECT proc.oid FROM pg_proc proc "
		"  WHERE proname IN ('normalize','unicode_assigned','unicode_version','is_normalized') AND "
		"        pronamespace='pg_catalog'::regnamespace "
		"), "
	/* operators that use the input collation for character semantics */
		"coll_operators(operid, procid, collid) AS ( "
		"  SELECT oper.oid, oper.oprcode, collid FROM pg_operator oper, collations "
		"  WHERE oprname IN ('~', '~*', '!~', '!~*', '~~*', '!~~*') AND "
		"        oprnamespace='pg_catalog'::regnamespace AND "
		"        oprright='pg_catalog.text'::pg_catalog.regtype "
		"), "
	/* functions that use the input collation for character semantics */
		"coll_functions(procid, collid) AS ( "
		"  SELECT proc.oid, collid FROM pg_proc proc, collations "
		"  WHERE pronamespace='pg_catalog'::regnamespace AND "
		"        ((proname IN ('lower','initcap','upper','casefold') AND "
		"          pronargs = 1 AND "
		"          proargtypes[0] = 'pg_catalog.text'::pg_catalog.regtype) OR "
		"         (proname = 'substring' AND pronargs = 2 AND "
		"          proargtypes[0] = 'pg_catalog.text'::pg_catalog.regtype AND "
		"          proargtypes[1] = 'pg_catalog.text'::pg_catalog.regtype) OR "
		"         proname LIKE 'regexp_%') "
	/* include functions behind the operators listed above */
		"  UNION "
		"  SELECT procid, collid FROM coll_operators "
		"), "

	/*
	 * Generate patterns to search a pg_node_tree for the above functions and
	 * operators.
	 */
		"patterns(p) AS ( "
		"  SELECT '{FUNCEXPR :funcid ' || procid::text || '[ }]' FROM functions "
		"  UNION "
		"  SELECT '{OPEXPR :opno ' || operid::text || ' (:\\w+ \\w+ )*' || "
		"         ':inputcollid ' || collid::text || '[ }]' FROM coll_operators "
		"  UNION "
		"  SELECT '{FUNCEXPR :funcid ' || procid::text || ' (:\\w+ \\w+ )*' || "
		"         ':inputcollid ' || collid::text || '[ }]' FROM coll_functions "
		") "

	/*
	 * Match the patterns against expressions used for relation contents.
	 */
		"SELECT reloid, relkind, nspname, relname "
		"  FROM ( "
		"    SELECT conrelid "
		"    FROM pg_constraint, patterns WHERE conbin::text ~ p "
		"  UNION "
		"    SELECT indexrelid "
		"    FROM pg_index, patterns WHERE indexprs::text ~ p OR indpred::text ~ p "
		"  UNION "
		"    SELECT partrelid "
		"    FROM pg_partitioned_table, patterns WHERE partexprs::text ~ p "
		"  UNION "
		"    SELECT ev_class "
		"    FROM pg_rewrite, pg_class, patterns "
		"    WHERE ev_class = pg_class.oid AND relkind = 'm' AND ev_action::text ~ p"
		"  ) s(reloid), pg_class c, pg_namespace n, pg_database d "
		"  WHERE s.reloid = c.oid AND c.relnamespace = n.oid AND "
		"        d.datname = current_database() AND "
		"        d.encoding = pg_char_to_encoding('UTF8');";

	task = upgrade_task_create();
	upgrade_task_add_step(task, query,
						  process_unicode_update,
						  true, &report);
	upgrade_task_run(task, cluster);
	upgrade_task_free(task);

	if (report.file)
	{
		fclose(report.file);
		report_status(PG_WARNING, "warning");
		pg_log(PG_WARNING, "Your installation contains relations that might be affected by a new version of Unicode.\n"
			   "A list of potentially-affected relations is in the file:\n"
			   "    %s", report.path);
	}
	else
		check_ok();
}

/*
 * check_new_cluster_replication_slots()
 *
 * Validate the new cluster's readiness for migrating replication slots:
 * - Ensures no existing logical replication slots in the new cluster when
 *   migrating logical slots.
 * - Ensure conflict detection slot does not exist in the new cluster when
 *   migrating subscriptions with retain_dead_tuples enabled.
 * - Ensure that the parameter settings in the new cluster necessary for
 *   creating slots are sufficient.
 */
static void
check_new_cluster_replication_slots(void)
{
	PGresult   *res;
	PGconn	   *conn;
	int			nslots_on_old;
	int			nslots_on_new;
	int			rdt_slot_on_new;
	int			max_replication_slots;
	char	   *output_plugin_libraries;
	char	   *wal_level;
	int			i_nslots_on_new;
	int			i_rdt_slot_on_new;

	/*
	 * Logical slots can be migrated since PG17 and a physical slot
	 * CONFLICT_DETECTION_SLOT can be migrated since PG19.
	 */
	if (GET_MAJOR_VERSION(old_cluster.major_version) <= 1600)
		return;

	nslots_on_old = count_old_cluster_logical_slots();

	/*
	 * Quick return if there are no slots to be migrated and no subscriptions
	 * have the retain_dead_tuples option enabled.
	 */
	if (nslots_on_old == 0 && !old_cluster.sub_retain_dead_tuples)
		return;

	conn = connectToServer(&new_cluster, "template1");

	prep_status("Checking new cluster replication slots");

	res = executeQueryOrDie(conn, "SELECT %s AS nslots_on_new, %s AS rdt_slot_on_new "
							"FROM pg_catalog.pg_replication_slots",
							nslots_on_old > 0
							? "COUNT(*) FILTER (WHERE slot_type = 'logical' AND temporary IS FALSE)"
							: "0",
							old_cluster.sub_retain_dead_tuples
							? "COUNT(*) FILTER (WHERE slot_name = 'pg_conflict_detection')"
							: "0");

	if (PQntuples(res) != 1)
		pg_fatal("could not count the number of replication slots");

	i_nslots_on_new = PQfnumber(res, "nslots_on_new");
	i_rdt_slot_on_new = PQfnumber(res, "rdt_slot_on_new");

	nslots_on_new = atoi(PQgetvalue(res, 0, i_nslots_on_new));

	if (nslots_on_new)
	{
		Assert(nslots_on_old);
		pg_fatal("expected 0 logical replication slots but found %d",
				 nslots_on_new);
	}

	rdt_slot_on_new = atoi(PQgetvalue(res, 0, i_rdt_slot_on_new));

	if (rdt_slot_on_new)
	{
		Assert(old_cluster.sub_retain_dead_tuples);
		pg_fatal("replication slot \"%s\" already exists in the new cluster", "pg_conflict_detection");
	}

	PQclear(res);

	res = executeQueryOrDie(conn, "SELECT setting FROM pg_settings "
							"WHERE name IN ('wal_level', 'output_plugin_libraries', 'max_replication_slots') "
							"ORDER BY name DESC;");

	if (PQntuples(res) != 3)
		pg_fatal("could not determine parameter settings on new cluster");

	wal_level = PQgetvalue(res, 0, 0);

	if ((nslots_on_old > 0 || old_cluster.sub_retain_dead_tuples) &&
		strcmp(wal_level, "minimal") == 0)
		pg_fatal("\"wal_level\" must be \"replica\" or \"logical\" but is set to \"%s\"",
				 wal_level);

	output_plugin_libraries = PQgetvalue(res, 1, 0);

	/*
	 * Make sure the output_plugin_libraries setting covers all plugins needed
	 * by any migrated slots.
	 */
	if (nslots_on_old > 0)
	{
		char	   *guc_copy = pg_strdup(output_plugin_libraries);
		char	  **allowed_plugins;
		char		output_path[MAXPGPATH];
		FILE	   *script = NULL;

		if (!SplitGUCList(guc_copy, ',', &allowed_plugins))
		{
			/*
			 * Should not happen. (Frontend and backend GUC_LIST_QUOTE parsing
			 * have to remain compatible for pg_dump at minimum.)
			 */
			pg_fatal("could not parse \"output_plugin_libraries\" setting '%s'",
					 output_plugin_libraries);
		}

		snprintf(output_path, sizeof(output_path), "%s/%s",
				 log_opts.basedir,
				 "disallowed_output_plugins.txt");

		for (int dbnum = 0; dbnum < old_cluster.dbarr.ndbs; dbnum++)
		{
			LogicalSlotInfoArr *slot_arr = &old_cluster.dbarr.dbs[dbnum].slot_arr;

			for (int slotnum = 0; slotnum < slot_arr->nslots; slotnum++)
			{
				LogicalSlotInfo *slot = &slot_arr->slots[slotnum];
				bool		allowed = false;

				/*
				 * We expect the output_plugin_libraries length to be small in
				 * practice; O(n*m) shouldn't be a problem here.
				 */
				for (char **p = allowed_plugins; *p; p++)
				{
					if (strcmp(slot->plugin, *p) == 0)
					{
						allowed = true;
						break;
					}
				}

				if (!allowed)
				{
					if (script == NULL &&
						(script = fopen_priv(output_path, "w")) == NULL)
						pg_fatal("could not open file \"%s\": %m", output_path);

					fprintf(script, "The slot \"%s\" uses plugin \"%s\"\n",
							slot->slotname, slot->plugin);
				}
			}
		}

		if (script)
		{
			fclose(script);

			pg_log(PG_REPORT, "fatal");
			pg_fatal("Your installation contains logical replication slots with plugins\n"
					 "that are not allowed by the new cluster's output_plugin_libraries\n"
					 "setting. You can add trusted plugins to output_plugin_libraries\n"
					 "and/or remove affected slots, and then restart the upgrade.\n"
					 "A list of the problematic slots is in the file:\n"
					 "    %s", output_path);
		}

		pg_free(allowed_plugins);
		pg_free(guc_copy);
	}

	max_replication_slots = atoi(PQgetvalue(res, 2, 0));

	if (old_cluster.sub_retain_dead_tuples &&
		nslots_on_old + 1 > max_replication_slots)
		pg_fatal("\"max_replication_slots\" (%d) must be greater than or equal to the number of "
				 "logical replication slots in the old cluster plus one additional slot required "
				 "for retaining conflict detection information (%d)",
				 max_replication_slots, nslots_on_old + 1);

	if (nslots_on_old > max_replication_slots)
		pg_fatal("\"max_replication_slots\" (%d) must be greater than or equal to the number of "
				 "logical replication slots (%d) in the old cluster",
				 max_replication_slots, nslots_on_old);

	PQclear(res);
	PQfinish(conn);

	check_ok();
}

/*
 * check_new_cluster_subscription_configuration()
 *
 * Verify that the max_active_replication_origins configuration specified is
 * enough for creating the subscriptions. This is required to create the
 * replication origin for each subscription.
 */
static void
check_new_cluster_subscription_configuration(void)
{
	PGresult   *res;
	PGconn	   *conn;
	int			max_active_replication_origins;

	/* Subscriptions and their dependencies can be migrated since PG17. */
	if (GET_MAJOR_VERSION(old_cluster.major_version) < 1700)
		return;

	/* Quick return if there are no subscriptions to be migrated. */
	if (old_cluster.nsubs == 0)
		return;

	prep_status("Checking new cluster configuration for subscriptions");

	conn = connectToServer(&new_cluster, "template1");

	res = executeQueryOrDie(conn, "SELECT setting FROM pg_settings "
							"WHERE name = 'max_active_replication_origins';");

	if (PQntuples(res) != 1)
		pg_fatal("could not determine parameter settings on new cluster");

	max_active_replication_origins = atoi(PQgetvalue(res, 0, 0));
	if (old_cluster.nsubs > max_active_replication_origins)
		pg_fatal("\"max_active_replication_origins\" (%d) must be greater than or equal to the number of "
				 "subscriptions (%d) in the old cluster",
				 max_active_replication_origins, old_cluster.nsubs);

	PQclear(res);
	PQfinish(conn);

	check_ok();
}

/*
 * check_old_cluster_for_valid_slots()
 *
 * Verify that all the logical slots are valid and have consumed all the WAL
 * before shutdown.
 */
static void
check_old_cluster_for_valid_slots(void)
{
	char		output_path[MAXPGPATH];
	FILE	   *script = NULL;

	prep_status("Checking logical replication slots");

	snprintf(output_path, sizeof(output_path), "%s/%s",
			 log_opts.basedir,
			 "invalid_logical_slots.txt");

	for (int dbnum = 0; dbnum < old_cluster.dbarr.ndbs; dbnum++)
	{
		LogicalSlotInfoArr *slot_arr = &old_cluster.dbarr.dbs[dbnum].slot_arr;

		for (int slotnum = 0; slotnum < slot_arr->nslots; slotnum++)
		{
			LogicalSlotInfo *slot = &slot_arr->slots[slotnum];

			/* Is the slot usable? */
			if (slot->invalid)
			{
				if (script == NULL &&
					(script = fopen_priv(output_path, "w")) == NULL)
					pg_fatal("could not open file \"%s\": %m", output_path);

				fprintf(script, "The slot \"%s\" is invalid\n",
						slot->slotname);

				continue;
			}

			/*
			 * Do additional check to ensure that all logical replication
			 * slots have consumed all the WAL before shutdown.
			 *
			 * Note: This can be satisfied only when the old cluster has been
			 * shut down, so we skip this for live checks.
			 */
			if (!user_opts.live_check && !slot->caught_up)
			{
				if (script == NULL &&
					(script = fopen_priv(output_path, "w")) == NULL)
					pg_fatal("could not open file \"%s\": %m", output_path);

				fprintf(script,
						"The slot \"%s\" has not consumed the WAL yet\n",
						slot->slotname);
			}

			/*
			 * The name "pg_conflict_detection" (defined as
			 * CONFLICT_DETECTION_SLOT) has been reserved for logical
			 * replication conflict detection slot since PG19.
			 */
			if (strcmp(slot->slotname, "pg_conflict_detection") == 0)
			{
				if (script == NULL &&
					(script = fopen_priv(output_path, "w")) == NULL)
					pg_fatal("could not open file \"%s\": %m", output_path);

				fprintf(script,
						"The slot name \"%s\" is reserved\n",
						slot->slotname);
			}
		}
	}

	if (script)
	{
		fclose(script);

		pg_log(PG_REPORT, "fatal");
		pg_fatal("Your installation contains logical replication slots that cannot be upgraded.\n"
				 "You can remove invalid slots and/or consume the pending WAL for other slots,\n"
				 "and then restart the upgrade.\n"
				 "A list of the problematic slots is in the file:\n"
				 "    %s", output_path);
	}

	check_ok();
}

/*
 * Callback function for processing results of query for
 * check_old_cluster_subscription_state()'s UpgradeTask.  If the query returned
 * any rows (i.e., the check failed), write the details to the report file.
 */
static void
process_old_sub_state_check(DbInfo *dbinfo, PGresult *res, void *arg)
{
	UpgradeTaskReport *report = (UpgradeTaskReport *) arg;
	int			ntups = PQntuples(res);
	int			i_srsubstate = PQfnumber(res, "srsubstate");
	int			i_subname = PQfnumber(res, "subname");
	int			i_nspname = PQfnumber(res, "nspname");
	int			i_relname = PQfnumber(res, "relname");

	if (ntups == 0)
		return;

	if (report->file == NULL &&
		(report->file = fopen_priv(report->path, "w")) == NULL)
		pg_fatal("could not open file \"%s\": %m", report->path);

	for (int i = 0; i < ntups; i++)
		fprintf(report->file, "The table sync state \"%s\" is not allowed for database:\"%s\" subscription:\"%s\" schema:\"%s\" relation:\"%s\"\n",
				PQgetvalue(res, i, i_srsubstate),
				dbinfo->db_name,
				PQgetvalue(res, i, i_subname),
				PQgetvalue(res, i, i_nspname),
				PQgetvalue(res, i, i_relname));
}

/*
 * check_old_cluster_subscription_state()
 *
 * Verify that the replication origin corresponding to each of the
 * subscriptions are present and each of the subscribed tables is in
 * 'i' (initialize) or 'r' (ready) state.
 */
static void
check_old_cluster_subscription_state(void)
{
	UpgradeTask *task = upgrade_task_create();
	UpgradeTaskReport report;
	const char *query;
	PGresult   *res;
	PGconn	   *conn;
	int			ntup;

	prep_status("Checking subscription state");

	report.file = NULL;
	snprintf(report.path, sizeof(report.path), "%s/%s",
			 log_opts.basedir,
			 "subs_invalid.txt");

	/*
	 * Check that all the subscriptions have their respective replication
	 * origin.  This check only needs to run once.
	 */
	conn = connectToServer(&old_cluster, old_cluster.dbarr.dbs[0].db_name);
	res = executeQueryOrDie(conn,
							"SELECT d.datname, s.subname "
							"FROM pg_catalog.pg_subscription s "
							"LEFT OUTER JOIN pg_catalog.pg_replication_origin o "
							"	ON o.roname = 'pg_' || s.oid "
							"INNER JOIN pg_catalog.pg_database d "
							"	ON d.oid = s.subdbid "
							"WHERE o.roname IS NULL;");
	ntup = PQntuples(res);
	for (int i = 0; i < ntup; i++)
	{
		if (report.file == NULL &&
			(report.file = fopen_priv(report.path, "w")) == NULL)
			pg_fatal("could not open file \"%s\": %m", report.path);
		fprintf(report.file, "The replication origin is missing for database:\"%s\" subscription:\"%s\"\n",
				PQgetvalue(res, i, 0),
				PQgetvalue(res, i, 1));
	}
	PQclear(res);
	PQfinish(conn);

	/*
	 * We don't allow upgrade if there is a risk of dangling slot or origin
	 * corresponding to initial sync after upgrade.
	 *
	 * A slot/origin not created yet refers to the 'i' (initialize) state,
	 * while 'r' (ready) state refers to a slot/origin created previously but
	 * already dropped. These states are supported for pg_upgrade. The other
	 * states listed below are not supported:
	 *
	 * a) SUBREL_STATE_DATASYNC: A relation upgraded while in this state would
	 * retain a replication slot and origin. The sync worker spawned after the
	 * upgrade cannot drop them because the subscription ID used for the slot
	 * and origin name no longer matches.
	 *
	 * b) SUBREL_STATE_SYNCDONE: A relation upgraded while in this state would
	 * retain the replication origin when there is a failure in tablesync
	 * worker immediately after dropping the replication slot in the
	 * publisher.
	 *
	 * c) SUBREL_STATE_FINISHEDCOPY: A tablesync worker spawned to work on a
	 * relation upgraded while in this state would expect an origin ID with
	 * the OID of the subscription used before the upgrade, causing it to
	 * fail.
	 *
	 * d) SUBREL_STATE_SYNCWAIT, SUBREL_STATE_CATCHUP and
	 * SUBREL_STATE_UNKNOWN: These states are not stored in the catalog, so we
	 * need not allow these states.
	 */
	query = "SELECT r.srsubstate, s.subname, n.nspname, c.relname "
		"FROM pg_catalog.pg_subscription_rel r "
		"LEFT JOIN pg_catalog.pg_subscription s"
		"   ON r.srsubid = s.oid "
		"LEFT JOIN pg_catalog.pg_class c"
		"   ON r.srrelid = c.oid "
		"LEFT JOIN pg_catalog.pg_namespace n"
		"   ON c.relnamespace = n.oid "
		"WHERE r.srsubstate NOT IN ('i', 'r') "
		"ORDER BY s.subname";

	upgrade_task_add_step(task, query, process_old_sub_state_check,
						  true, &report);

	upgrade_task_run(task, &old_cluster);
	upgrade_task_free(task);

	if (report.file)
	{
		fclose(report.file);
		pg_log(PG_REPORT, "fatal");
		pg_fatal("Your installation contains subscriptions without origin or having relations not in i (initialize) or r (ready) state.\n"
				 "You can allow the initial sync to finish for all relations and then restart the upgrade.\n"
				 "A list of the problematic subscriptions is in the file:\n"
				 "    %s", report.path);
	}
	else
		check_ok();
}

/*
 * check_old_cluster_global_names()
 *
 * Raise an error if any database, role, or tablespace name contains a newline
 * or carriage return character.  Such names are not allowed in v19 and later.
 */
static void
check_old_cluster_global_names(ClusterInfo *cluster)
{
	int			i;
	PGconn	   *conn_template1;
	PGresult   *res;
	int			ntups;
	FILE	   *script = NULL;
	char		output_path[MAXPGPATH];
	int			count = 0;

	prep_status("Checking names of databases, roles, and tablespaces");

	snprintf(output_path, sizeof(output_path), "%s/%s",
			 log_opts.basedir,
			 "db_role_tablespace_invalid_names.txt");

	conn_template1 = connectToServer(cluster, "template1");

	/*
	 * Get database, user/role and tablespace names from cluster.  Can't use
	 * pg_authid because only superusers can view it.
	 */
	res = executeQueryOrDie(conn_template1,
							"SELECT datname AS objname, 'database' AS objtype "
							"FROM pg_catalog.pg_database UNION ALL "
							"SELECT rolname AS objname, 'role' AS objtype "
							"FROM pg_catalog.pg_roles UNION ALL "
							"SELECT spcname AS objname, 'tablespace' AS objtype "
							"FROM pg_catalog.pg_tablespace ORDER BY 2 ");

	ntups = PQntuples(res);
	for (i = 0; i < ntups; i++)
	{
		char	   *objname = PQgetvalue(res, i, 0);
		char	   *objtype = PQgetvalue(res, i, 1);

		/* If name has \n or \r, then report it. */
		if (strpbrk(objname, "\n\r"))
		{
			if (script == NULL && (script = fopen_priv(output_path, "w")) == NULL)
				pg_fatal("could not open file \"%s\": %m", output_path);

			yb_fprintf_and_log(script, "%d : %s name = \"%s\"\n", ++count, objtype, objname);
		}
	}

	PQclear(res);
	PQfinish(conn_template1);

	if (script)
	{
		fclose(script);
		if (!is_yugabyte_enabled())
			pg_log(PG_REPORT, "fatal");
		yb_fatal("Your installation contains databases, roles, or tablespaces with names\n"
				 "with invalid characters (newline or carriage return).  To fix this,\n"
				 "rename these objects.\n"
				 "A list of all objects with invalid names is in the file:\n"
				 "    %s", output_path);
	}
	else
		check_ok();
}

/*
 * check_for_oldestxid_consistency()
 *
 * Check that the oldestXid and oldestMultiXID values in the control file are
 * consistent with the 'datfrozenxid' and 'datminmxid' values in pg_database.
 *
 * The invariant is that all 'datfrozenxid' and 'datminmxid' values must be
 * greater than or equal to the values in the control file.  Otherwise you
 * might already have truncated away clog or multixids that are still needed.
 * If that has happened, we refuse the upgrade and require the administrator
 * to deal with the situation first.
 *
 * One scenario where that is known to happen is if the cluster was upgraded
 * in the past to version 9.3 with a buggy pg_upgrade version that didn't copy
 * the oldestMulti value from the old cluster.  See commit a61daa14d5.
 * That was a long time ago, though, so you're not very likely to encounter
 * that bug in the wild anymore.  Therefore we don't assume that's the cause
 * or try to do anything clever here.  In any case, it's still good to check
 * to prevent further damage.
 */
static void
check_for_oldestxid_consistency(ClusterInfo *cluster)
{
	PGconn	   *conn_template1;
	PGresult   *dbres;
	int			ntups;
	int			i_datname;
	int			i_datfrozenxid;
	int			i_datminmxid;

	/*
	 * Version 9.2 didn't have datminmxid.  We could still cross-check
	 * datfrozenxid, but doesn't seem worth it since we're primarily worried
	 * about the rewriting of the multixact SLRUs losing data if the
	 * oldestMulti is set incorrectly.
	 */
	if (GET_MAJOR_VERSION(old_cluster.major_version) < 903)
		return;

	prep_status("Checking oldestXID and oldestMultiXid consistency");

	conn_template1 = connectToServer(cluster, "template1");

	dbres = executeQueryOrDie(conn_template1,
							  "SELECT datname, datfrozenxid, datminmxid "
							  "FROM	pg_catalog.pg_database");

	i_datname = PQfnumber(dbres, "datname");
	i_datfrozenxid = PQfnumber(dbres, "datfrozenxid");
	i_datminmxid = PQfnumber(dbres, "datminmxid");

	ntups = PQntuples(dbres);
	for (int dbnum = 0; dbnum < ntups; dbnum++)
	{
		char	   *datname = PQgetvalue(dbres, dbnum, i_datname);
		TransactionId datfrozenxid = (TransactionId) str2uint(PQgetvalue(dbres, dbnum, i_datfrozenxid));
		MultiXactId datminmxid = (MultiXactId) str2uint(PQgetvalue(dbres, dbnum, i_datminmxid));

		if (TransactionIdPrecedes(datfrozenxid, cluster->controldata.chkpnt_oldstxid))
		{
			pg_fatal("oldestXID (%u) in the control file is newer than the datfrozenxid (%u) of database \"%s\"",
					 cluster->controldata.chkpnt_oldstxid, datfrozenxid, datname);
		}
		if (MultiXactIdPrecedes(datminmxid, cluster->controldata.chkpnt_oldstMulti))
		{
			pg_fatal("oldestMultiXid (%u) in control file is newer than the datminmxid (%u) of database \"%s\"",
					 cluster->controldata.chkpnt_oldstMulti, datminmxid, datname);
		}
	}

	PQclear(dbres);
	PQfinish(conn_template1);

	check_ok();
}

/*
 * yb_check_upgrade_compatibility_guc()
 *
 * Make sure the yb_major_version_upgrade_compatibility GUC is set to the
 * correct value.
 */
static void
yb_check_upgrade_compatibility_guc(PGconn *old_cluster_conn)
{
	PGresult   *res;

	prep_status("Checking expression pushdown is disabled");

	res = executeQueryOrDie(old_cluster_conn, "SHOW yb_major_version_upgrade_compatibility");

	if (strcmp(PQgetvalue(res, 0, 0), "15"))
		pg_fatal("yb_major_version_upgrade_compatibility must be set to 15");

	PQclear(res);

	check_ok();
}

/*
 * yb_check_system_databases_exist()
 *
 *	All the 3 system database should exist before upgrading
 */
static void
yb_check_system_databases_exist(PGconn *old_cluster_conn)
{
	PGresult   *res;

	prep_status("Checking for all 3 system databases");

	res = executeQueryOrDie(old_cluster_conn,
							"VALUES ('template0'), ('template1'), ('yugabyte') EXCEPT SELECT datname FROM pg_database;");

	if (PQntuples(res) != 0)
		pg_fatal("Missing system database '%s'", PQgetvalue(res, 0, 0));

	PQclear(res);

	check_ok();
}

/*
 * yb_check_user_attributes()
 *
 *	Make sure the user have the required attributes.
 */
static void
yb_check_user_attributes(PGconn *old_cluster_conn, const char *user_name,
						 const char **role_attrs)
{
	PQExpBufferData buf;
	PGresult   *res;
	const char **role_attr;
	bool		first_attribute = true;

	initPQExpBuffer(&buf);
	for (role_attr = role_attrs; *role_attr != NULL; role_attr++)
	{
		if (!first_attribute)
			appendPQExpBufferStr(&buf, ", ");
		first_attribute = false;
		appendPQExpBufferStr(&buf, *role_attr);
	}

	res = executeQueryOrDie(old_cluster_conn,
							"SELECT %s FROM pg_catalog.pg_roles WHERE rolname = '%s'",
							buf.data, user_name);

	if (PQntuples(res) != 1)
		pg_fatal("The '%s' user is missing", user_name);

	for (role_attr = role_attrs; *role_attr != NULL; role_attr++)
	{
		if (strcmp(PQgetvalue(res, 0, PQfnumber(res, *role_attr)), "f") == 0)
			pg_fatal("The '%s' user is missing the '%s' attribute", user_name,
					 *role_attr);
	}

	termPQExpBuffer(&buf);
	PQclear(res);
}

/*
 * yb_check_yugabyte_user()
 *
 *	Make sure yugabyte user has the required attributes.
 */
static void
yb_check_yugabyte_user(PGconn *old_cluster_conn)
{
	static const char *role_attrs[] = {
		"rolsuper",
		"rolinherit",
		"rolcreaterole",
		"rolcreatedb",
		"rolcanlogin",
		"rolreplication",
		"rolbypassrls",
		NULL,
	};

	prep_status("Checking attributes of the 'yugabyte' user");
	yb_check_user_attributes(old_cluster_conn, "yugabyte", role_attrs);
	check_ok();
}

/*
 * yb_check_old_cluster_user()
 *
 *	Make sure user used to dump the old cluster has required attributes.
 */
static void
yb_check_old_cluster_user(PGconn *old_cluster_conn)
{
	static const char *role_attributes[] = {"rolsuper", "rolcanlogin", NULL};

	/* yugabyte user is checked in yb_check_yugabyte_user */
	if (strcmp(old_cluster.yb_user, "yugabyte") == 0)
		return;

	prep_status("Checking attributes of the '%s' user", old_cluster.yb_user);
	yb_check_user_attributes(old_cluster_conn, old_cluster.yb_user,
							 role_attributes);
	check_ok();
}

static void
yb_check_invalid_indexes()
{
	int			dbnum;
	bool		found = false;
	char		output_path[MAXPGPATH];
	FILE	   *script = NULL;

	snprintf(output_path, sizeof(output_path), "%s/%s",
			 log_opts.basedir,
			 "invalid_indexes.txt");

	prep_status("Checking for invalid indexes");

	for (dbnum = 0; dbnum < old_cluster.dbarr.ndbs; dbnum++)
	{
		PGresult   *res;
		int			ntups;
		int			rowno;
		int			i_schemaname;
		int			i_indexname;
		int			i_indexrelid;
		bool		db_used = false;
		DbInfo	   *active_db = &old_cluster.dbarr.dbs[dbnum];
		PGconn	   *conn = connectToServer(&old_cluster, active_db->db_name);

		/*
		 * Query to find invalid indexes that would be excluded by pg_dump.
		 * pg_dump includes indexes WHERE (indisvalid OR relkind='p') AND indisready
		 * So we find the negation, which is:
		 * (NOT indisvalid AND relkind!='p') OR NOT indisready
		 */
		res = executeQueryOrDie(conn,
								"SELECT n.nspname AS schemaname, "
								"       c.relname AS tablename, "
								"       i.relname AS indexname, "
								"       indexrelid "
								"FROM pg_catalog.pg_index x "
								"JOIN pg_catalog.pg_class c ON c.oid = x.indrelid "
								"JOIN pg_catalog.pg_class i ON i.oid = x.indexrelid "
								"JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
								"WHERE (NOT x.indisvalid AND c.relkind != 'p') OR NOT x.indisready "
								"ORDER BY n.nspname, c.relname, i.relname");

		ntups = PQntuples(res);
		i_schemaname = PQfnumber(res, "schemaname");
		i_indexname = PQfnumber(res, "indexname");
		i_indexrelid = PQfnumber(res, "indexrelid");

		for (rowno = 0; rowno < ntups; rowno++)
		{
			const char *schemaname = PQgetvalue(res, rowno, i_schemaname);
			const char *indexname = PQgetvalue(res, rowno, i_indexname);

			found = true;
			if (script == NULL && (script = fopen_priv(output_path, "w")) == NULL)
				pg_fatal("could not open file \"%s\": %s", output_path,
						 strerror(errno));
			if (!db_used)
			{
				yb_fprintf_and_log(script, "In database: %s\n",
								   active_db->db_name);
				db_used = true;
			}
			yb_fprintf_and_log(script, "  %s.%s (oid=%s)\n",
							   PQgetvalue(res, rowno, i_schemaname),
							   PQgetvalue(res, rowno, i_indexname),
							   PQgetvalue(res, rowno, i_indexrelid));
			yb_fprintf_and_log(script, "    \\c %s\n", active_db->db_name);
			yb_fprintf_and_log(script, "    DROP INDEX %s.%s;\n", schemaname, indexname);
		}

		PQclear(res);
		PQfinish(conn);
	}

	if (found)
	{
		yb_fatal("Your installation contains invalid indexes that must be fixed\n"
				 "before upgrading. Invalid indexes are typically created when\n"
				 "CREATE INDEX CONCURRENTLY fails or is interrupted. You can fix\n"
				 "this by dropping the invalid indexes and recreating them if needed.\n"
				 "To find invalid indexes, run\n"
				 "  SELECT i.indexrelid::regclass FROM pg_index i\n"
				 "  JOIN pg_class c ON c.oid = i.indrelid\n"
				 "  WHERE (NOT i.indisvalid AND c.relkind != 'p') OR NOT i.indisready;\n"
				 "in all databases.\n"
				 "A list of invalid indexes and DROP commands is printed above and in the file:\n"
				 "    %s\n\n", output_path);
	}
	else
	{
		check_ok();
	}
}

static void
yb_check_installed_extensions()
{
	int			dbnum;
	bool		found = false;
	bool		anon_found = false;
	StringInfoData error_msg;
	char		output_path[MAXPGPATH];
	FILE	   *script = NULL;

	initStringInfo(&error_msg);
	snprintf(output_path, sizeof(output_path), "%s/%s",
			 log_opts.basedir,
			 "unsupported_extensions.txt");

	prep_status("Checking installed extensions");

	for (dbnum = 0; dbnum < old_cluster.dbarr.ndbs; dbnum++)
	{
		PGresult   *res;
		int			ntups;
		int			rowno;
		int			i_name;
		bool		db_used = false;
		DbInfo	   *active_db = &old_cluster.dbarr.dbs[dbnum];
		PGconn	   *conn = connectToServer(&old_cluster, active_db->db_name);

		/* Find installed extensions not in the allowed list */
		res = executeQueryOrDie(conn,
								"SELECT extname FROM pg_extension WHERE extname NOT IN "
								"('auto_explain',"
								"'file_fdw',"
								"'fuzzystrmatch',"
								"'hstore',"
								"'passwordcheck',"
								"'pgcrypto',"
								"'pg_stat_statements',"
								"'pg_trgm',"
								"'postgres_fdw',"
								"'autoinc',"
								"'insert_username',"
								"'moddatetime',"
								"'refint',"
								"'sslinfo',"
								"'tablefunc',"
								"'uuid-ossp',"
								"'hypopg',"
								"'orafce',"
								"'pgaudit',"
								"'pg_hint_plan',"
								"'hll',"
								"'pg_cron',"
								"'pg_partman',"
								"'plpgsql',"
								"'anon',"
								"'cube',"
								"'earthdistance',"
								"'citext',"
								"'yb_ycql_utils') "
								"AND extname != 'pg_stat_monitor' "
								/*
								 * anon 1.x is a C extension; 2.0 rewrote it on
								 * pgrx with different C symbol names, so its
								 * catalog objects cannot be restored against
								 * the new anon.so.
								 */
								"OR (extname = 'anon' AND "
								"split_part(extversion, '.', 1) IN ('0', '1'))");
		ntups = PQntuples(res);
		i_name = PQfnumber(res, "extname");

		for (rowno = 0; rowno < ntups; rowno++)
		{
			const char *extension_name = PQgetvalue(res, rowno, i_name);

			found = true;
			if (strcmp(extension_name, "anon") == 0)
				anon_found = true;
			if (script == NULL && (script = fopen_priv(output_path, "w")) == NULL)
				pg_fatal("could not open file \"%s\": %s", output_path,
						 strerror(errno));
			if (!db_used)
			{
				yb_fprintf_and_log(script, "In database: %s\n",
								   active_db->db_name);
				db_used = true;
			}
			yb_fprintf_and_log(script, "  %s\n", extension_name);
		}

		PQclear(res);
		PQfinish(conn);
	}

	if (found)
	{
		yb_fatal("Your installation contains extensions that are not compatible\n"
				 "with YSQL major version upgrade. Please uninstall the extensions\n"
				 "using DROP EXTENSION, and reinstall them after the upgrade. A list of\n"
				 "extensions with problems is printed above and in the file:\n"
				 "    %s\n\n%s", output_path,
				 anon_found ? yb_anon_upgrade_steps() : "");
	}
	else
	{
		check_ok();
	}
}

/*
 * The anon 1.x upgrade steps, shared by the extension check and the label
 * check.  Outside --check mode the first refusal ends the run, so each check
 * prints them; in --check mode both refuse in one run, so they are printed
 * only once.  stop_dynamic_masking() finds the masked roles through their
 * MASKED labels, which is why it comes before the labels are removed.
 */
static const char *
yb_anon_upgrade_steps(void)
{
	static bool printed = false;

	if (printed)
		return "";
	printed = true;
	return
		"anon 1.x cannot be upgraded in place. Before the upgrade, in this order:\n"
		"  1. In every database that uses 1.x dynamic masking, run\n"
		"     SELECT anon.stop_dynamic_masking();\n"
		"     If it is skipped, the masking views and the masked roles'\n"
		"     search_path survive the upgrade, and masked roles read unmasked\n"
		"     data. It finds the masked roles through their labels, so run it\n"
		"     before removing any label.\n"
		"  2. Run DROP EXTENSION anon in every database that has it.\n"
		"  3. Remove anon's security labels, which DROP EXTENSION keeps, with the\n"
		"     statements the label check prints and writes to\n"
		"     anon_security_labels.txt. Until all are removed, keep\n"
		"     enable_pg_anonymizer on and every listed provider in\n"
		"     anon.masking_policies (masking policies) or\n"
		"     anon.k_anonymity_provider (k-anonymity) in ysql_pg_conf_csv on\n"
		"     every tserver, and restart the tservers after changing it.\n"
		"     anon 1.x registers providers only when its library is loaded,\n"
		"     so SET and ALTER DATABASE do not register them.\n"
		"After the upgrade, run CREATE EXTENSION anon, rewrite rules that call\n"
		"functions 3.x no longer has, run anon_security_labels_restore.txt,\n"
		"grant masked roles SELECT on the tables they read and on anon's fake\n"
		"data tables, and turn on masking with\n"
		"ALTER DATABASE <db> SET anon.transparent_dynamic_masking TO true.\n\n";
}

/*
 * DROP EXTENSION anon keeps anon's security labels, and the binary-upgrade
 * restore sets each one again.  anon checks a rule when its label is set, and
 * anon is not installed yet at that point, so a rule that calls an anon
 * function fails the restore with 'schema "anon" does not exist'.  Labels are
 * not parsed here to find those rules; every label is refused, and the
 * restore file puts them back after the upgrade.  Only PG11 sources are
 * checked.  TODO(#37181): decide whether PG15 sources need it, and the steps
 * yb_anon_upgrade_steps() prints, once postgresql_anonymizer is built on pg19.
 *
 * Every provider is reported: anon 1.x registers one per masking policy plus
 * the k-anonymity provider, and the policies in effect now need not be the
 * ones the labels were created with.  YB ships no other label provider.  The
 * TRUSTED label that anon.init() puts on pg_catalog is skipped, as pg_dump
 * does not dump labels on system schemas.  Labels on members of an extension
 * (such as 1.x's TRUSTED label on schema anon) are skipped too: DROP EXTENSION
 * removes them, and removing them by hand while anon 1.x is installed can fail
 * in its trusted-schema event trigger.  pg_seclabels does not quote column
 * names or providers, so they are quoted here.
 */
static void
yb_check_anon_security_labels()
{
	int			dbnum;
	bool		found = false;
	char		output_path[MAXPGPATH];
	char		restore_path[MAXPGPATH];
	FILE	   *script = NULL;
	PQExpBufferData restore;

	snprintf(output_path, sizeof(output_path), "%s/%s",
			 log_opts.basedir,
			 "anon_security_labels.txt");
	snprintf(restore_path, sizeof(restore_path), "%s/%s",
			 log_opts.basedir,
			 "anon_security_labels_restore.txt");
	initPQExpBuffer(&restore);

	prep_status("Checking for anon security labels");

	for (dbnum = 0; dbnum < old_cluster.dbarr.ndbs; dbnum++)
	{
		PGresult   *res;
		int			ntups;
		int			rowno;
		int			i_provider;
		int			i_objtype;
		int			i_objname;
		int			i_label;
		bool		db_used = false;
		DbInfo	   *active_db = &old_cluster.dbarr.dbs[dbnum];
		PGconn	   *conn = connectToServer(&old_cluster, active_db->db_name);

		res = executeQueryOrDie(conn,
								"SELECT pg_catalog.quote_ident(l.provider) AS provider, "
								"l.objtype, "
								"CASE WHEN l.objtype = 'column' THEN "
								"pg_catalog.quote_ident(n.nspname) || '.' || "
								"pg_catalog.quote_ident(c.relname) || '.' || "
								"pg_catalog.quote_ident(a.attname) "
								"ELSE l.objname END AS objname, "
								"pg_catalog.quote_literal(l.label) AS label "
								"FROM pg_catalog.pg_seclabels l "
								"LEFT JOIN pg_catalog.pg_attribute a "
								"ON l.objtype = 'column' AND a.attrelid = l.objoid "
								"AND a.attnum = l.objsubid "
								"LEFT JOIN pg_catalog.pg_class c ON c.oid = a.attrelid "
								"LEFT JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
								"WHERE NOT (l.objtype = 'schema' AND l.objname = 'pg_catalog') "
								"AND NOT EXISTS (SELECT 1 FROM pg_catalog.pg_depend d "
								"WHERE d.classid = l.classoid AND d.objid = l.objoid "
								"AND d.deptype = 'e') "
								/* Labels on shared objects show up in every database. */
								"%s"
								"ORDER BY 1, 2, 3",
								dbnum == 0 ? "" :
								"AND l.objtype NOT IN ('database', 'role', 'subscription', "
								"'tablespace') ");
		ntups = PQntuples(res);
		i_provider = PQfnumber(res, "provider");
		i_objtype = PQfnumber(res, "objtype");
		i_objname = PQfnumber(res, "objname");
		i_label = PQfnumber(res, "label");

		for (rowno = 0; rowno < ntups; rowno++)
		{
			found = true;
			if (script == NULL && (script = fopen_priv(output_path, "w")) == NULL)
				pg_fatal("could not open file \"%s\": %s", output_path,
						 strerror(errno));
			if (!db_used)
			{
				yb_fprintf_and_log(script, dbnum == 0 ?
								   "In database: %s (and shared objects)\n" :
								   "In database: %s\n",
								   active_db->db_name);
				yb_fprintf_and_log(script, "  \\c %s\n", active_db->db_name);
				appendPQExpBuffer(&restore, "\\c %s\n", active_db->db_name);
				db_used = true;
			}
			yb_fprintf_and_log(script, "  SECURITY LABEL FOR %s ON %s %s IS NULL;\n",
							   PQgetvalue(res, rowno, i_provider),
							   PQgetvalue(res, rowno, i_objtype),
							   PQgetvalue(res, rowno, i_objname));
			appendPQExpBuffer(&restore, "SECURITY LABEL FOR %s ON %s %s IS %s;\n",
							  PQgetvalue(res, rowno, i_provider),
							  PQgetvalue(res, rowno, i_objtype),
							  PQgetvalue(res, rowno, i_objname),
							  PQgetvalue(res, rowno, i_label));
		}

		PQclear(res);
		PQfinish(conn);
	}

	if (script)
		fclose(script);

	if (found)
	{
		FILE	   *restore_script;

		if ((restore_script = fopen_priv(restore_path, "w")) == NULL)
			pg_fatal("could not open file \"%s\": %s", restore_path,
					 strerror(errno));
		fputs(restore.data, restore_script);
		fclose(restore_script);

		yb_fatal("Your installation contains security labels from the anon\n"
				 "extension that YSQL major version upgrade cannot restore. They are\n"
				 "not removed by DROP EXTENSION anon. The statements that remove them\n"
				 "are printed above and written to:\n"
				 "    %s\n"
				 "The statements that restore them after the upgrade are in:\n"
				 "    %s\n\n%s", output_path, restore_path,
				 yb_anon_upgrade_steps());
	}
	else
	{
		check_ok();
	}

	termPQExpBuffer(&restore);
}

/*
 * yb_check_pgcrypto_schema()
 *
 * Check that pgcrypto is not installed in the pg_catalog schema.
 * TODO(#37781): remove once pg19 is master; PG15 sources cannot have it.
 */
static void
yb_check_pgcrypto_schema()
{
	int			dbnum;
	bool		found = false;

	prep_status("Checking for extensions in conflicting schemas");

	for (dbnum = 0; dbnum < old_cluster.dbarr.ndbs; dbnum++)
	{
		PGresult   *res;
		int			ntups;
		int			rowno;
		int			i_extname;
		int			i_nspname;
		bool		db_used = false;
		DbInfo	   *active_db = &old_cluster.dbarr.dbs[dbnum];
		PGconn	   *conn = connectToServer(&old_cluster, active_db->db_name);

		/* Find pgcrypto extension installed in pg_catalog schema */
		res = executeQueryOrDie(conn,
								"SELECT e.extname, n.nspname "
								"FROM pg_extension e "
								"JOIN pg_namespace n ON e.extnamespace = n.oid "
								"WHERE e.extname = 'pgcrypto' "
								"AND n.nspname = 'pg_catalog'");
		ntups = PQntuples(res);
		i_extname = PQfnumber(res, "extname");
		i_nspname = PQfnumber(res, "nspname");

		for (rowno = 0; rowno < ntups; rowno++)
		{
			found = true;
			if (!db_used)
			{
				pg_log(PG_REPORT, "In database: %s", active_db->db_name);
				db_used = true;
			}
			pg_log(PG_REPORT, "  %s installed in %s schema",
					PQgetvalue(res, rowno, i_extname),
					PQgetvalue(res, rowno, i_nspname));
		}

		PQclear(res);
		PQfinish(conn);
	}

	if (found)
	{
		yb_fatal("Your installation contains the 'pgcrypto' extension in the\n"
				"conflicting 'pg_catalog' schema. To proceed with the upgrade, please\n"
				"uninstall the extension using DROP EXTENSION, and reinstall it into\n"
				"a different schema (e.g. public).");
	}
	else
	{
		check_ok();
	}
}

/*
 * yb_check_for_yb_role_prefix()
 *
 * Check that no roles start with "yb_" prefix which is reserved for system use
 */
static void
yb_check_yb_role_prefix()
{
	PGresult   *res;
	PGconn	   *conn = connectToServer(&old_cluster, "template1");
	int			ntups;
	int			i_rolname;
	FILE	   *script = NULL;
	char		output_path[MAXPGPATH];
	bool		found = false;

	prep_status("Checking for roles starting with \"yb_\"");

	snprintf(output_path, sizeof(output_path), "%s/%s",
			 log_opts.basedir,
			 "roles_with_yb_prefix.txt");

	/*
	 * Like in the PG code in this file, the query below hardcodes
	 * FirstNormalObjectId as 16384 rather than using that C #define
	 * in the query because, if that #define is ever changed, the cutoff we
	 * want to use is the value used by old version servers, not that of
	 * some future version.
	 */
	res = executeQueryOrDie(conn,
							"SELECT rolname "
							"FROM pg_catalog.pg_roles "
							"WHERE rolname ~ '^yb_' "
							"AND oid >= 16384 "
							"AND rolname != '%s' "
							"ORDER BY rolname",
							YB_SUPERUSER);
	ntups = PQntuples(res);
	i_rolname = PQfnumber(res, "rolname");

	if (ntups > 0)
	{
		found = true;
		if (script == NULL && (script = fopen_priv(output_path, "w")) == NULL)
			pg_fatal("could not open file \"%s\": %s",
					 output_path, strerror(errno));

		yb_fprintf_and_log(script, "Roles with \"yb_\" prefix:\n");
		for (int rowno = 0; rowno < ntups; rowno++)
		{
			yb_fprintf_and_log(script, "  %s\n",
							   PQgetvalue(res, rowno, i_rolname));
		}
		fclose(script);
	}

	PQclear(res);
	PQfinish(conn);

	if (found)
	{
		yb_fatal("Your installation contains roles starting with \"yb_\".\n"
				 "The \"yb_\" prefix is reserved for system use and these roles must be\n"
				 "dropped or renamed before upgrading. A list of the problematic roles\n"
				 "is printed above and in the file:\n"
				 "    %s\n\n", output_path);
	}
	else
		check_ok();
}

/*
 * yb_check_stale_acl_grantors()
 *
 * Check for ACL entries whose grantor is not the current object owner.
 */
static void
yb_check_stale_acl_grantors()
{
	int			dbnum;
	bool		found = false;
	char		output_path[MAXPGPATH];
	FILE	   *script = NULL;

	snprintf(output_path, sizeof(output_path), "%s/%s",
			 log_opts.basedir,
			 "stale_acl_grantors.txt");

	prep_status("Checking for privileges with stale grantors");

	for (dbnum = 0; dbnum < old_cluster.dbarr.ndbs; dbnum++)
	{
		PGresult   *res;
		int			ntups;
		int			rowno;
		int			i_script;
		DbInfo	   *active_db = &old_cluster.dbarr.dbs[dbnum];
		PGconn	   *conn = connectToServer(&old_cluster, active_db->db_name);

		res = executeQueryOrDie(conn,
			"WITH stale AS ( "
			"  SELECT p.oid AS oid, "
			"         '\"' || replace(n.nspname, '\"', '\"\"') || '\".\"' || "
			"         replace(p.proname, '\"', '\"\"') || '\"(' || "
			"         pg_get_function_identity_arguments(p.oid) || ')' AS func, "
			"         '\"' || replace(pg_get_userbyid(p.proowner), '\"', '\"\"') || '\"' AS owner, "
			"         '\"' || replace(pg_get_userbyid(a.grantor), '\"', '\"\"') || '\"' AS grantor, "
			"         CASE WHEN a.grantee = 0 THEN 'PUBLIC' "
			"              ELSE '\"' || replace(pg_get_userbyid(a.grantee), '\"', '\"\"') || '\"' "
			"         END AS grantee, "
			"         a.privilege_type AS priv "
			"  FROM pg_proc p "
			"  JOIN pg_namespace n ON n.oid = p.pronamespace "
			"  CROSS JOIN LATERAL aclexplode(p.proacl) a "
			"  WHERE n.nspname NOT IN ('pg_catalog', 'information_schema') "
			"    AND a.grantor <> p.proowner "
			"), "
			"steps AS ( "

			/* stage 1a: become each stale grantor so we can revoke its grants */
			"  SELECT oid, func, 1 AS stage, grantor AS grp, 0 AS seq, grantor AS tie, "
			"         'ALTER FUNCTION ' || func || ' OWNER TO ' || grantor || ';' AS stmt "
			"    FROM stale GROUP BY oid, func, grantor "

			"  UNION ALL "

			/* stage 1b: revoke what that grantor granted (owner is now the grantor) */
			"  SELECT oid, func, 1, grantor, 1, grantee, "
			"         'REVOKE ALL ON FUNCTION ' || func || ' FROM ' || grantee || ';' "
			"    FROM stale GROUP BY oid, func, grantor, grantee "

			"  UNION ALL "

			/* stage 2: restore the real owner */
			"  SELECT DISTINCT oid, func, 2, '', 0, '', "
			"         'ALTER FUNCTION ' || func || ' OWNER TO ' || owner || ';' "
			"    FROM stale "

			"  UNION ALL "

			/* stage 3: re-grant the preserved privileges from the real owner */
			"  SELECT oid, func, 3, '', 1, grantee || ' ' || priv, "
			"         'GRANT ' || priv || ' ON FUNCTION ' || func || ' TO ' || grantee || ';' "
			"    FROM stale GROUP BY oid, func, grantee, priv "
			") "

			"SELECT string_agg('    ' || stmt, E'\\n' "
			"                  ORDER BY stage, grp, seq, tie) AS script "
			"  FROM steps "
			" GROUP BY oid, func "
			" ORDER BY func"
		);
		ntups = PQntuples(res);
		if (ntups > 0)
		{
			found = true;
			if (script == NULL && (script = fopen_priv(output_path, "w")) == NULL)
				pg_fatal("could not open file \"%s\": %s", output_path,
						strerror(errno));

			i_script = PQfnumber(res, "script");

			yb_fprintf_and_log(script, "In database: %s\n", active_db->db_name);
			yb_fprintf_and_log(script, "    \\c %s\n", active_db->db_name);

			for (rowno = 0; rowno < ntups; rowno++)
				yb_fprintf_and_log(script, "%s\n\n",
								PQgetvalue(res, rowno, i_script));

		}
		PQclear(res);
		PQfinish(conn);
	}

	if (script)
		fclose(script);

	if (found)
	{
		yb_fatal("Your installation contains function privileges whose grantor is not\n"
				 "the current owner. This can happen when function ownership is changed\n"
				 "after privileges were granted (for example, ALTER FUNCTION ... OWNER\n"
				 "TO). These stale ACL entries cause major version upgrade to fail.\n"
				 "To fix, connect to each database listed below and run the commands\n"
				 "printed for each affected function.\n"
				 "A list of affected functions and fix commands is printed above and in\n"
				 "the file:\n"
				 "    %s\n\n", output_path);
	}
	else
	{
		check_ok();
	}
}

/* Closes a parenthesis the caller opens. */
#define YB_ACL_INIT_PRIVS(classoid, objid, objsubid) \
	"      SELECT initprivs FROM pg_init_privs pip\n" \
	"      WHERE pip.objoid = " objid "\n" \
	"        AND pip.classoid = '" classoid "'::regclass\n" \
	"        AND pip.objsubid = " objsubid ")\n"

/* Shared by the detection query and the mitigation UPDATE of every kind. */
#define YB_ACL_SKIP_EXTENSION_OWNED(catalog, objid) \
	"  AND NOT EXISTS (\n" \
	"      SELECT 1 FROM pg_depend d\n" \
	"      WHERE d.classid = '" catalog "'::regclass\n" \
	"        AND d.objid = " objid "\n" \
	"        AND d.objsubid = 0\n" \
	"        AND d.deptype = 'e')\n"

#define YB_ACL_SKIP_IF_INIT_PRIVS_MATCH(aclcol, classoid, objid, objsubid) \
	"  AND " aclcol " IS DISTINCT FROM (\n" \
	YB_ACL_INIT_PRIVS(classoid, objid, objsubid)

/* Both halves for a kind named by a column of its own catalog. %s is the list. */
#define YB_ACL_DETECT_SQL(objexpr, aclcol, catalog, scope, objid, objsubid) \
	"SELECT " objexpr " AS obj,\n" \
	"       array_to_string(" aclcol ", ', ') AS acl\n" \
	"FROM " catalog "\n" \
	"WHERE " scope "\n" \
	"  AND " objexpr " = ANY(%s::text[])\n" \
	YB_ACL_SKIP_EXTENSION_OWNED(catalog, objid) \
	YB_ACL_SKIP_IF_INIT_PRIVS_MATCH(aclcol, catalog, objid, objsubid) \
	"ORDER BY obj"

#define YB_ACL_FIX_SQL(objexpr, aclcol, catalog, scope, objid, objsubid) \
	"    UPDATE " catalog " SET " aclcol " = (\n" \
	YB_ACL_INIT_PRIVS(catalog, objid, objsubid) \
	"    WHERE " scope "\n" \
	"      AND " objexpr " = ANY(%s::text[])\n" \
	YB_ACL_SKIP_EXTENSION_OWNED(catalog, objid) \
	YB_ACL_SKIP_IF_INIT_PRIVS_MATCH(aclcol, catalog, objid, objsubid) \
	"    ;\n"

/* Every function's identity, built once by joining pg_type instead of rendering per row. */
#define YB_ACL_FUNCTION_IDENTS \
	"WITH idents AS (\n" \
	"  SELECT p.oid AS oid,\n" \
	"         p.proname || '(' ||\n" \
	"         coalesce(string_agg(t.typname::text, ', ' ORDER BY a.ord), '') || ')' AS obj\n" \
	"  FROM pg_proc p\n" \
	"  LEFT JOIN LATERAL unnest(p.proargtypes) WITH ORDINALITY AS a(typid, ord) ON true\n" \
	"  LEFT JOIN pg_type t ON t.oid = a.typid\n" \
	"  WHERE p.pronamespace = 'pg_catalog'::regnamespace\n" \
	"  GROUP BY p.oid, p.proname)\n"

/* PG15 objects gone in PG19, keyed on the identity the source renders. */
#define YB_REMOVED_FUNCTIONS \
	/* PG16 made pg_get_publication_tables VARIADIC text[]. */ \
	"\"pg_get_publication_tables(text)\"," \
	/* PG17 moved checkpoint and backend write counters out of pg_stat_bgwriter. */ \
	"\"pg_stat_get_bgwriter_buf_written_checkpoints()\"," \
	"\"pg_stat_get_bgwriter_requested_checkpoints()\"," \
	"\"pg_stat_get_bgwriter_timed_checkpoints()\"," \
	"\"pg_stat_get_buf_fsync_backend()\"," \
	"\"pg_stat_get_buf_written_backend()\"," \
	"\"pg_stat_get_checkpoint_sync_time()\"," \
	"\"pg_stat_get_checkpoint_write_time()\"," \
	/* PG17 changed the interval avg/sum transition state to internal. */ \
	"\"interval_accum(_interval, interval)\"," \
	"\"interval_accum_inv(_interval, interval)\"," \
	"\"interval_avg(_interval)\"," \
	"\"interval_combine(_interval, _interval)\"," \
	/* PG17 added a flush argument to pg_logical_emit_message. */ \
	"\"pg_logical_emit_message(bool, text, bytea)\"," \
	"\"pg_logical_emit_message(bool, text, text)\"," \
	/* PG17 removed adminpack and its compatibility functions. */ \
	"\"pg_read_file_old(text, int8, int8)\"," \
	"\"pg_rotate_logfile_old()\"," \
	/* PG17 added a failover argument before the YB lsn type and ordering mode. */ \
	"\"pg_create_logical_replication_slot(name, name, bool, bool, name, name)\"," \
	/* PG18 added strip_in_arrays to json_strip_nulls and jsonb_strip_nulls. */ \
	"\"json_strip_nulls(json)\"," \
	"\"jsonb_strip_nulls(jsonb)\"," \
	/* PG18 widened the pg_stat_have_stats objid argument to int8. */ \
	"\"pg_stat_have_stats(text, oid, oid)\"," \
	/* PG18 split pg_timezone_abbrevs() into _zone() and _abbrevs(). */ \
	"\"pg_timezone_abbrevs()\"," \
	/* PG19 removed the MULE_INTERNAL encoding and its conversion functions. */ \
	"\"big5_to_mic(int4, int4, cstring, internal, int4, bool)\"," \
	"\"euc_cn_to_mic(int4, int4, cstring, internal, int4, bool)\"," \
	"\"euc_jp_to_mic(int4, int4, cstring, internal, int4, bool)\"," \
	"\"euc_kr_to_mic(int4, int4, cstring, internal, int4, bool)\"," \
	"\"euc_tw_to_mic(int4, int4, cstring, internal, int4, bool)\"," \
	"\"iso_to_mic(int4, int4, cstring, internal, int4, bool)\"," \
	"\"koi8r_to_mic(int4, int4, cstring, internal, int4, bool)\"," \
	"\"latin1_to_mic(int4, int4, cstring, internal, int4, bool)\"," \
	"\"latin2_to_mic(int4, int4, cstring, internal, int4, bool)\"," \
	"\"latin3_to_mic(int4, int4, cstring, internal, int4, bool)\"," \
	"\"latin4_to_mic(int4, int4, cstring, internal, int4, bool)\"," \
	"\"mic_to_big5(int4, int4, cstring, internal, int4, bool)\"," \
	"\"mic_to_euc_cn(int4, int4, cstring, internal, int4, bool)\"," \
	"\"mic_to_euc_jp(int4, int4, cstring, internal, int4, bool)\"," \
	"\"mic_to_euc_kr(int4, int4, cstring, internal, int4, bool)\"," \
	"\"mic_to_euc_tw(int4, int4, cstring, internal, int4, bool)\"," \
	"\"mic_to_iso(int4, int4, cstring, internal, int4, bool)\"," \
	"\"mic_to_koi8r(int4, int4, cstring, internal, int4, bool)\"," \
	"\"mic_to_latin1(int4, int4, cstring, internal, int4, bool)\"," \
	"\"mic_to_latin2(int4, int4, cstring, internal, int4, bool)\"," \
	"\"mic_to_latin3(int4, int4, cstring, internal, int4, bool)\"," \
	"\"mic_to_latin4(int4, int4, cstring, internal, int4, bool)\"," \
	"\"mic_to_sjis(int4, int4, cstring, internal, int4, bool)\"," \
	"\"mic_to_win1250(int4, int4, cstring, internal, int4, bool)\"," \
	"\"mic_to_win1251(int4, int4, cstring, internal, int4, bool)\"," \
	"\"mic_to_win866(int4, int4, cstring, internal, int4, bool)\"," \
	"\"sjis_to_mic(int4, int4, cstring, internal, int4, bool)\"," \
	"\"win1250_to_mic(int4, int4, cstring, internal, int4, bool)\"," \
	"\"win1251_to_mic(int4, int4, cstring, internal, int4, bool)\"," \
	"\"win866_to_mic(int4, int4, cstring, internal, int4, bool)\"," \
	/* PG19 added a pid argument to pg_replication_origin_session_setup. */ \
	"\"pg_replication_origin_session_setup(text)\"" \

/* No PG15 pg_catalog relation is gone in PG19. */
#define YB_REMOVED_RELATIONS \
	/* empty: every PG15 relation also exists in PG19 */

/* No PG15 pg_catalog type is gone in PG19, since no relation is gone. */
#define YB_REMOVED_TYPES \
	/* empty: every PG15 type also exists in PG19 */

/* A column grant sets attacl only, so these are not covered by the relation entry. */
#define YB_REMOVED_COLUMNS \
	/* PG17 renamed the ICU locale columns to colllocale and datlocale. */ \
	"\"pg_collation.colliculocale\"," \
	"\"pg_database.daticulocale\"," \
	/* PG17 moved checkpoint and backend write counters out of pg_stat_bgwriter. */ \
	"\"pg_stat_bgwriter.buffers_backend\"," \
	"\"pg_stat_bgwriter.buffers_backend_fsync\"," \
	"\"pg_stat_bgwriter.buffers_checkpoint\"," \
	"\"pg_stat_bgwriter.checkpoint_sync_time\"," \
	"\"pg_stat_bgwriter.checkpoint_write_time\"," \
	"\"pg_stat_bgwriter.checkpoints_req\"," \
	"\"pg_stat_bgwriter.checkpoints_timed\"," \
	/* PG17 renamed the dead tuple counters of pg_stat_progress_vacuum. */ \
	"\"pg_stat_progress_vacuum.max_dead_tuples\"," \
	"\"pg_stat_progress_vacuum.num_dead_tuples\"," \
	/* PG18 removed pg_attribute.attcacheoff. */ \
	"\"pg_attribute.attcacheoff\"," \
	/* PG18 replaced pg_backend_memory_contexts.parent with path. */ \
	"\"pg_backend_memory_contexts.parent\"," \
	/* PG18 moved WAL write and sync counters from pg_stat_wal to pg_stat_io. */ \
	"\"pg_stat_wal.wal_sync\"," \
	"\"pg_stat_wal.wal_sync_time\"," \
	"\"pg_stat_wal.wal_write\"," \
	"\"pg_stat_wal.wal_write_time\"," \
	/* PG19 renamed sync_error_count to sync_table_error_count. */ \
	"\"pg_stat_subscription_stats.sync_error_count\"," \
	/* pg_stat_statements 1.11 (PG17) renamed blk_*_time; YB global views copy those columns. */ \
	"\"gv$pg_stat_statements.blk_read_time\"," \
	"\"gv$pg_stat_statements.blk_write_time\"," \
	"\"pg_stat_statements_with_server_uuid.blk_read_time\"," \
	"\"pg_stat_statements_with_server_uuid.blk_write_time\"" \

typedef struct YbRemovedAclKind
{
	const char *label;			/* printed for each affected object */
	const char *detect_sql;
	const char *fix_sql;
	const char *objects;
} YbRemovedAclKind;

static const YbRemovedAclKind yb_removed_acl_kinds[] = {
	{
		"Function",
		YB_ACL_FUNCTION_IDENTS
		"SELECT i.obj AS obj, array_to_string(p.proacl, ', ') AS acl\n"
		"FROM idents i JOIN pg_proc p ON p.oid = i.oid\n"
		"WHERE i.obj = ANY(%s::text[])\n"
		YB_ACL_SKIP_EXTENSION_OWNED("pg_proc", "p.oid")
		YB_ACL_SKIP_IF_INIT_PRIVS_MATCH("p.proacl", "pg_proc", "p.oid", "0")
		"ORDER BY i.obj",

		"    " YB_ACL_FUNCTION_IDENTS
		"    UPDATE pg_proc SET proacl = (\n"
		YB_ACL_INIT_PRIVS("pg_proc", "pg_proc.oid", "0")
		"    WHERE pg_proc.oid IN (SELECT oid FROM idents WHERE obj = ANY(%s::text[]))\n"
		YB_ACL_SKIP_EXTENSION_OWNED("pg_proc", "pg_proc.oid")
		YB_ACL_SKIP_IF_INIT_PRIVS_MATCH("proacl", "pg_proc", "pg_proc.oid", "0")
		"    ;\n",
		"'{" YB_REMOVED_FUNCTIONS "}'"
	},
	{
		"Relation",
		YB_ACL_DETECT_SQL("relname", "relacl", "pg_class",
						  "relnamespace = 'pg_catalog'::regnamespace",
						  "pg_class.oid", "0"),
		YB_ACL_FIX_SQL("relname", "relacl", "pg_class",
					   "relnamespace = 'pg_catalog'::regnamespace",
					   "pg_class.oid", "0"),
		"'{" YB_REMOVED_RELATIONS "}'"
	},
	{
		"Type",
		YB_ACL_DETECT_SQL("typname", "typacl", "pg_type",
						  "typnamespace = 'pg_catalog'::regnamespace",
						  "pg_type.oid", "0"),
		YB_ACL_FIX_SQL("typname", "typacl", "pg_type",
					   "typnamespace = 'pg_catalog'::regnamespace",
					   "pg_type.oid", "0"),
		"'{" YB_REMOVED_TYPES "}'"
	},

	/* Named from pg_class, so this one cannot use the assembly above. */
	{
		"Column",
		"SELECT c.relname || '.' || a.attname AS obj,\n"
		"       array_to_string(a.attacl, ', ') AS acl\n"
		"FROM pg_class c JOIN pg_attribute a ON a.attrelid = c.oid\n"
		"WHERE c.relnamespace = 'pg_catalog'::regnamespace\n"
		"  AND a.attnum > 0 AND NOT a.attisdropped\n"
		"  AND c.relname || '.' || a.attname = ANY(%s::text[])\n"
		YB_ACL_SKIP_EXTENSION_OWNED("pg_class", "a.attrelid")
		YB_ACL_SKIP_IF_INIT_PRIVS_MATCH("a.attacl", "pg_class", "a.attrelid",
										"a.attnum")
		"ORDER BY obj",

		"    UPDATE pg_attribute a SET attacl = (\n"
		YB_ACL_INIT_PRIVS("pg_class", "a.attrelid", "a.attnum")
		"    WHERE a.attrelid IN (\n"
		"          SELECT c.oid FROM pg_class c\n"
		"          WHERE c.relnamespace = 'pg_catalog'::regnamespace)\n"
		"      AND a.attnum > 0 AND NOT a.attisdropped\n"
		"      AND (SELECT c.relname FROM pg_class c WHERE c.oid = a.attrelid)\n"
		"          || '.' || a.attname = ANY(%s::text[])\n"
		YB_ACL_SKIP_EXTENSION_OWNED("pg_class", "a.attrelid")
		YB_ACL_SKIP_IF_INIT_PRIVS_MATCH("a.attacl", "pg_class", "a.attrelid",
										"a.attnum")
		"    ;\n",

		"'{" YB_REMOVED_COLUMNS "}'"
	}
};

/*
 * yb_check_removed_renamed_catalog_acls()
 *
 * Check for modified ACLs on pg_catalog objects removed or renamed in PG16 to PG19.
 */
static void
yb_check_removed_renamed_catalog_acls()
{
	int			dbnum;
	bool		found = false;
	char		output_path[MAXPGPATH];
	FILE	   *script = NULL;

	snprintf(output_path, sizeof(output_path), "%s/%s",
			 log_opts.basedir,
			 "pg_catalog_removed_object_acls.txt");

	prep_status("Checking for modified ACLs on removed catalog objects");

	for (dbnum = 0; dbnum < old_cluster.dbarr.ndbs; dbnum++)
	{
		DbInfo	   *active_db = &old_cluster.dbarr.dbs[dbnum];
		PGconn	   *conn = connectToServer(&old_cluster, active_db->db_name);
		bool		db_header_printed = false;
		bool		affected[lengthof(yb_removed_acl_kinds)];
		int			kindno;

		for (kindno = 0; kindno < lengthof(yb_removed_acl_kinds); kindno++)
		{
			const YbRemovedAclKind *kind = &yb_removed_acl_kinds[kindno];
			PGresult   *res;
			int			ntups;
			int			rowno;
			int			i_obj;
			int			i_acl;

			affected[kindno] = false;

			res = executeQueryOrDie(conn, kind->detect_sql, kind->objects);

			ntups = PQntuples(res);
			if (ntups > 0)
			{
				found = true;
				affected[kindno] = true;

				if (script == NULL &&
					(script = fopen_priv(output_path, "w")) == NULL)
					pg_fatal("could not open file \"%s\": %s", output_path,
							 strerror(errno));

				if (!db_header_printed)
				{
					yb_fprintf_and_log(script, "In database: %s\n",
									   active_db->db_name);
					db_header_printed = true;
				}

				i_obj = PQfnumber(res, "obj");
				i_acl = PQfnumber(res, "acl");

				for (rowno = 0; rowno < ntups; rowno++)
					yb_fprintf_and_log(script,
									   "    %s: pg_catalog.%s  ACL: %s\n",
									   kind->label,
									   PQgetvalue(res, rowno, i_obj),
									   PQgetvalue(res, rowno, i_acl));
			}

			PQclear(res);
		}

		if (db_header_printed)
		{
			yb_fprintf_and_log(script, "    \\c %s\n", active_db->db_name);
			yb_fprintf_and_log(script, "    SET search_path = pg_catalog;\n");
			yb_fprintf_and_log(script,
							   "    SET yb_non_ddl_txn_for_sys_tables_allowed TO on;\n");

			for (kindno = 0; kindno < lengthof(yb_removed_acl_kinds); kindno++)
			{
				const YbRemovedAclKind *kind = &yb_removed_acl_kinds[kindno];

				if (!affected[kindno])
					continue;
				yb_fprintf_and_log(script, kind->fix_sql, kind->objects);
			}

			yb_fprintf_and_log(script,
							   "    RESET yb_non_ddl_txn_for_sys_tables_allowed;\n");
			yb_fprintf_and_log(script, "    RESET search_path;\n");
			yb_fprintf_and_log(script, "\n");
		}

		PQfinish(conn);
	}

	if (script)
		fclose(script);

	if (found)
	{
		yb_fatal("Your installation contains modified ACL entries on pg_catalog\n"
				 "objects that are removed or renamed in PostgreSQL 19. This can\n"
				 "happen when privileges on those objects are changed (for example,\n"
				 "REVOKE ALL ON ALL FUNCTIONS IN SCHEMA pg_catalog FROM <role>).\n"
				 "These ACL entries cause major version upgrade to fail.\n"
				 "To fix, connect to each database listed below and run the commands\n"
				 "printed for each affected database.\n"
				 "A list of affected objects and fix commands is printed above and in\n"
				 "the file:\n"
				 "    %s\n\n", output_path);
	}
	else
		check_ok();
}

/*
 * yb_check_pg_stat_monitor()
 *
 * YugabyteDB releases based on PG19 or later do not include pg_stat_monitor.
 * Refuse to upgrade if the old cluster uses it in any of three ways:
 *  1. Installed in a database (pg_extension, checked in each database).
 *  2. Named in shared_preload_libraries or session_preload_libraries in the
 *     server settings, which the YB-TServer writes from its ysql_pg_conf_csv
 *     flag.  If we upgrade anyway, that YB-TServer's postgres does not start
 *     (shared_preload_libraries) or refuses every login
 *     (session_preload_libraries).
 *  3. Named in session_preload_libraries set with ALTER ROLE or ALTER
 *     DATABASE (pg_db_role_setting).  If we upgrade anyway, every login the
 *     setting applies to fails, and the catalog upgrade fails if its own
 *     connections are among them.
 */
static void
yb_check_pg_stat_monitor(void)
{
	int			dbnum;
	int			ntups;
	int			rowno;
	bool		found = false;
	char		output_path[MAXPGPATH];
	FILE	   *script = NULL;
	PGconn	   *conn;
	PGresult   *res;

	snprintf(output_path, sizeof(output_path), "%s/%s",
			 log_opts.basedir,
			 "pg_stat_monitor.txt");

	prep_status("Checking for pg_stat_monitor");

	/*
	 * 1. Find the database(s) where pg_stat_monitor is installed.  Each
	 * database has its own pg_extension catalog, so connect to each one and
	 * ask there.
	 */
	for (dbnum = 0; dbnum < old_cluster.dbarr.ndbs; dbnum++)
	{
		DbInfo	   *active_db = &old_cluster.dbarr.dbs[dbnum];

		conn = connectToServer(&old_cluster, active_db->db_name);
		res = executeQueryOrDie(conn,
								"SELECT 1 FROM pg_catalog.pg_extension "
								"WHERE extname = 'pg_stat_monitor'");
		if (PQntuples(res) > 0)
		{
			found = true;
			if (script == NULL && (script = fopen_priv(output_path, "w")) == NULL)
				pg_fatal("could not open file \"%s\": %s", output_path,
						 strerror(errno));
			yb_fprintf_and_log(script, "Installed in database: %s\n",
							   active_db->db_name);
		}
		PQclear(res);
		PQfinish(conn);
	}

	conn = connectToServer(&old_cluster, "template1");

	/*
	 * 2. Find pg_stat_monitor in shared_preload_libraries or
	 * session_preload_libraries in the server settings.  DROP EXTENSION does
	 * not remove it from these settings, so check them too:
	 *  - ysql_pg.conf (pg_file_settings), which the YB-TServer writes from its
	 *    ysql_pg_conf_csv flag;
	 *  - the shared_preload_libraries that postgres loaded when it started
	 *    (current_setting), which can differ from ysql_pg.conf after a flag
	 *    change at runtime.
	 */
	res = executeQueryOrDie(conn,
							"SELECT lower(name), setting "
							"FROM pg_catalog.pg_file_settings "
							"WHERE lower(name) IN ('shared_preload_libraries', "
							"'session_preload_libraries') "
							"AND setting LIKE '%%pg_stat_monitor%%' "
							"UNION "
							"SELECT 'shared_preload_libraries', "
							"current_setting('shared_preload_libraries') "
							"WHERE current_setting('shared_preload_libraries') "
							"LIKE '%%pg_stat_monitor%%' "
							"ORDER BY 1");
	ntups = PQntuples(res);
	for (rowno = 0; rowno < ntups; rowno++)
	{
		found = true;
		if (script == NULL && (script = fopen_priv(output_path, "w")) == NULL)
			pg_fatal("could not open file \"%s\": %s", output_path,
					 strerror(errno));
		yb_fprintf_and_log(script, "Server setting: %s = '%s'\n",
						   PQgetvalue(res, rowno, 0),
						   PQgetvalue(res, rowno, 1));
	}
	PQclear(res);

	/*
	 * 3. Find pg_stat_monitor in session_preload_libraries set for a role or
	 * a database.  For example,
	 *     ALTER ROLE alice SET session_preload_libraries = 'pg_stat_monitor';
	 * makes every login of alice load pg_stat_monitor, and ALTER DATABASE
	 * does the same for every connection to one database.
	 */
	res = executeQueryOrDie(conn,
							"SELECT CASE "
							"WHEN s.setrole = 0 AND s.setdatabase = 0 THEN 'all roles' "
							"WHEN s.setrole = 0 THEN 'database ' || quote_ident(d.datname) "
							"WHEN s.setdatabase = 0 THEN 'role ' || quote_ident(r.rolname) "
							"ELSE 'role ' || quote_ident(r.rolname) || "
							"' in database ' || quote_ident(d.datname) END, "
							"substr(c.cfg, strpos(c.cfg, '=') + 1) "
							"FROM pg_catalog.pg_db_role_setting s "
							"LEFT JOIN pg_catalog.pg_roles r ON r.oid = s.setrole "
							"LEFT JOIN pg_catalog.pg_database d ON d.oid = s.setdatabase, "
							"unnest(s.setconfig) AS c(cfg) "
							"WHERE lower(split_part(c.cfg, '=', 1)) = 'session_preload_libraries' "
							"AND c.cfg LIKE '%%pg_stat_monitor%%' "
							"ORDER BY 1");
	ntups = PQntuples(res);
	for (rowno = 0; rowno < ntups; rowno++)
	{
		found = true;
		if (script == NULL && (script = fopen_priv(output_path, "w")) == NULL)
			pg_fatal("could not open file \"%s\": %s", output_path,
					 strerror(errno));
		yb_fprintf_and_log(script,
						   "Setting for %s: session_preload_libraries = '%s'\n",
						   PQgetvalue(res, rowno, 0),
						   PQgetvalue(res, rowno, 1));
	}
	PQclear(res);
	PQfinish(conn);

	if (script)
		fclose(script);

	if (found)
	{
		yb_fatal("Your installation uses the pg_stat_monitor extension, which the new\n"
				 "version does not include, so it cannot be reinstalled after the\n"
				 "upgrade. Before upgrading, remove every use listed above:\n"
				 "  - Installed in database: run DROP EXTENSION pg_stat_monitor in that\n"
				 "    database.\n"
				 "  - Server setting: in the ysql_pg_conf_csv flag (or the deprecated\n"
				 "    ysql_pg_conf flag) of all YB-TServers and YB-Masters:\n"
				 "      - remove pg_stat_monitor from that setting, or the whole setting\n"
				 "        if pg_stat_monitor is its only library;\n"
				 "      - change the flag where it is stored: the universe's flags in\n"
				 "        YugabyteDB Anywhere, or else, for example, the flagfile. A\n"
				 "        change made only at runtime, or only on the nodes of a\n"
				 "        YugabyteDB Anywhere universe, is lost during the upgrade;\n"
				 "      - restart them.\n"
				 "  - Setting for a role or database: remove pg_stat_monitor from it with\n"
				 "    ALTER ROLE or ALTER DATABASE. If pg_stat_monitor is its only\n"
				 "    library, use RESET: an empty value makes logins fail.\n"
				 "The list is printed above and in the file:\n"
				 "    %s\n\n", output_path);
	}
	else
		check_ok();
}
