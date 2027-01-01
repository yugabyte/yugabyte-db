/*
 * YB: run_ssl_passphrase_command() and check_ssl_key_file_permissions() for the
 * Connection Manager build of be_tls_init(), compiled from Postgres's own
 * be-secure-common.c.
 *
 * That file is included below unmodified, so it can come from any Postgres
 * source tree of the same major version.  Everything it needs from the backend
 * is supplied here, by macros defined after the Postgres headers: all headers
 * it includes must be listed here too, so that their include guards keep its
 * own #includes from seeing the macros.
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
#include "libpq/libpq.h"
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
 * Error reporting, as in the YB_CONN_MGR block of be-secure-openssl.c: the
 * message goes to the current mm_io_t.  ereport() returns at every level, which
 * is safe because both functions below return right after reporting.
 */

/* Must match YB_MAX_ERROR_MSG_LENGTH in machinarium io.h (cannot include that header). */
#define YB_MAX_ERROR_MSG_LENGTH 1024

extern void yb_pg_tls_report_error(const char *fmt,...) pg_attribute_printf(1, 2);

static __thread char yb_last_msg[YB_MAX_ERROR_MSG_LENGTH];

static int	yb_capture_msg(const char *fmt,...) pg_attribute_printf(1, 2);

/* Appends to yb_last_msg.  Leaves errno alone until %m has been expanded. */
static int
yb_capture_msg(const char *fmt,...)
{
	va_list		ap;
	int			save_errno = errno;
	size_t		used = strlen(yb_last_msg);

	if (used > 0)
	{
		strlcat(yb_last_msg, ": ", sizeof(yb_last_msg));
		used = strlen(yb_last_msg);
	}

	errno = save_errno;
	va_start(ap, fmt);
	vsnprintf(yb_last_msg + used, sizeof(yb_last_msg) - used, fmt, ap);
	va_end(ap);
	return 0;
}

static int
yb_ignore_errcode(int sqlerrcode)
{
	return 0;
}

#undef ereport
#undef errcode
#undef errcode_for_file_access
#undef errmsg
#undef errdetail
#undef errdetail_internal
#undef errcontext

#define errcode(sqlerrcode)			yb_ignore_errcode(sqlerrcode)
#define errcode_for_file_access()	yb_ignore_errcode(0)
#define errmsg						yb_capture_msg
#define errdetail					yb_capture_msg
#define errdetail_internal			yb_capture_msg
#define errcontext					yb_capture_msg

#define ereport(elevel, ...) \
	do { \
		int			_yb_elevel = (elevel); \
\
		yb_last_msg[0] = '\0'; \
		(void) (__VA_ARGS__); \
		if (_yb_elevel >= LOG) \
			yb_pg_tls_report_error("%s", yb_last_msg); \
	} while (0)

/*
 * The pooler links the frontend libpgcommon, where
 * replace_percent_placeholders() calls exit(1) for a placeholder it does not
 * know.  Return NULL for such a command instead; yb_open_pipe_stream() then
 * fails and the caller reports it.
 *
 * Takes one value rather than "...", so that a Postgres version that passes
 * more placeholders fails to compile here.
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
		if (*sp == '\0' ||
			(*sp != '%' && (value == NULL || strchr(letters, *sp) == NULL)))
			return NULL;
	}
	return replace_percent_placeholders(instr, param_name, letters, value);
}

static FILE *
yb_open_pipe_stream(const char *command, const char *mode)
{
	if (command == NULL)
	{
		errno = EINVAL;
		return NULL;
	}
	return popen(command, mode);
}

#define replace_percent_placeholders	yb_replace_percent_placeholders
#define OpenPipeStream					yb_open_pipe_stream
#define ClosePipeStream					pclose

/*
 * Stand-ins for what only load_hosts() needs.  Connection Manager does not read
 * pg_hosts.conf and never calls it.  If it did, open_auth_file() would make it
 * return HOSTSFILE_LOAD_FAILED, so the others are unreachable.
 */
static char yb_hosts_file_name[] = "pg_hosts.conf";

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
