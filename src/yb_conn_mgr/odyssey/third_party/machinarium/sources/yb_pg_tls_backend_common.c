/*
 * YB: run_ssl_passphrase_command() and check_ssl_key_file_permissions() for the
 * Connection Manager build of be_tls_init(), compiled from Postgres's own
 * be-secure-common.c.
 *
 * That file is included below unmodified, so it can come from any Postgres
 * source tree of the same major version.  Everything it needs from the backend
 * is supplied here, by macros defined after the Postgres headers: all headers
 * it includes must be listed here too, so that their include guards keep its
 * own #includes from seeing the macros.  The headers that declare what is
 * replaced below are listed as well.
 */

/*
 * In an assert-enabled Postgres build, Assert() in be-secure-common.c and in
 * the inline functions of the Postgres headers calls ExceptionalCondition(),
 * which only the backend has.  Renamed before the headers so that it covers
 * the inline functions.
 */
#define ExceptionalCondition yb_pg_tls_assert_failed

#include "postgres.h"

#include <sys/stat.h>
#include <unistd.h>

#include "common/percentrepl.h"
#include "common/string.h"
#include "libpq/hba.h"
#include "libpq/libpq.h"
#include "nodes/pg_list.h"
#include "storage/fd.h"
#include "utils/builtins.h"
#include "utils/guc.h"

void
ExceptionalCondition(const char *conditionName, const char *fileName,
					 int lineNumber)
{
	fprintf(stderr, "failed Assert(\"%s\"), File: \"%s\", Line: %d\n",
			conditionName, fileName, lineNumber);
	abort();
}

/*
 * The __typeof__ declarations here and below give each stand-in the type of the
 * Postgres function it replaces, so that a changed signature fails to compile.
 */
static __typeof__(OpenPipeStream) yb_open_pipe_stream;
static __typeof__(ClosePipeStream) yb_close_pipe_stream;

/* The stream run_ssl_passphrase_command() has open, if any. */
static __thread FILE *yb_pipe_stream;

/* Set when yb_replace_percent_placeholders() has rejected the command. */
static __thread bool yb_command_rejected;

static FILE *
yb_open_pipe_stream(const char *command, const char *mode)
{
	if (yb_command_rejected)
	{
		yb_command_rejected = false;
		errno = EINVAL;
		return NULL;
	}
	yb_pipe_stream = popen(command, mode);
	return yb_pipe_stream;
}

static int
yb_close_pipe_stream(FILE *file)
{
	yb_pipe_stream = NULL;
	return pclose(file);
}

/*
 * run_ssl_passphrase_command() leaves the stream open after a read error, for
 * the backend's error cleanup to close.
 */
static void
yb_close_open_pipe_stream(void)
{
	if (yb_pipe_stream != NULL)
		yb_close_pipe_stream(yb_pipe_stream);
}

/* Error reporting.  Replaces ereport() for everything below. */
#define YB_PG_TLS_BEFORE_FINAL_REPORT()	yb_close_open_pipe_stream()
#include "yb_pg_tls_ereport.h"

/*
 * The pooler links the frontend libpgcommon, where
 * replace_percent_placeholders() calls exit(1) for a placeholder it does not
 * know.  Report such a command here instead, as the backend's version does, and
 * make yb_open_pipe_stream() fail without running it.  The result is then a
 * plain copy of the command, because the caller still formats and frees it.
 *
 * Takes one value rather than "...", so that a Postgres version that passes
 * more placeholders fails to compile here.  That is also why it has no
 * __typeof__ declaration.
 */
static char *
yb_replace_percent_placeholders(const char *instr, const char *param_name,
								const char *letters, const char *value)
{
	for (const char *sp = instr; *sp; sp++)
	{
		if (*sp != '%')
			continue;
		sp++;
		if (*sp == '\0')
		{
			ereport(ERROR,
					(errmsg("invalid value for parameter \"%s\": \"%s\"",
							param_name, instr),
					 errdetail("String ends unexpectedly after escape character \"%%\".")));
			yb_command_rejected = true;
			return pstrdup(instr);
		}
		if (*sp != '%' && (value == NULL || strchr(letters, *sp) == NULL))
		{
			ereport(ERROR,
					(errmsg("invalid value for parameter \"%s\": \"%s\"",
							param_name, instr),
					 errdetail("String contains unexpected placeholder \"%%%c\".",
							   *sp)));
			yb_command_rejected = true;
			return pstrdup(instr);
		}
	}
	return replace_percent_placeholders(instr, param_name, letters, value);
}

#define replace_percent_placeholders	yb_replace_percent_placeholders
#define OpenPipeStream					yb_open_pipe_stream
#define ClosePipeStream					yb_close_pipe_stream

/*
 * Stand-ins for what only load_hosts() needs.  Connection Manager does not read
 * pg_hosts.conf and never calls it.  If it did, open_auth_file() would make it
 * return HOSTSFILE_LOAD_FAILED, so the others are unreachable.
 */
static __typeof__(HostsFileName) yb_hosts_file_name = "pg_hosts.conf";

static __typeof__(open_auth_file) yb_open_auth_file;
static __typeof__(tokenize_auth_file) yb_tokenize_auth_file;
static __typeof__(free_auth_file) yb_free_auth_file;
static __typeof__(lappend) yb_lappend;
static __typeof__(parse_bool) yb_parse_bool;

static FILE *
yb_open_auth_file(const char *filename, int elevel, int depth, char **err_msg)
{
	if (err_msg)
		*err_msg = psprintf("\"%s\" is not supported by Connection Manager",
							filename);
	errno = ENOTSUP;
	return NULL;
}

static void
yb_tokenize_auth_file(const char *filename, FILE *file, List **tok_lines,
					  int elevel, int depth)
{
	abort();
}

static void
yb_free_auth_file(FILE *file, int depth)
{
	abort();
}

static List *
yb_lappend(List *list, void *datum)
{
	abort();
}

static bool
yb_parse_bool(const char *value, bool *result)
{
	abort();
}

#define HostsFileName		yb_hosts_file_name
#define open_auth_file		yb_open_auth_file
#define tokenize_auth_file	yb_tokenize_auth_file
#define free_auth_file		yb_free_auth_file
#define lappend				yb_lappend
#define parse_bool			yb_parse_bool

#include "be-secure-common.c"
