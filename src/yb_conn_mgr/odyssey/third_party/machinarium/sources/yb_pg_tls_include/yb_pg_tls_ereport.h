/*
 * YB: Error reporting for the Postgres TLS code that Connection Manager
 * compiles: ereport() and what is used inside it.
 *
 * Included by Postgres's be-secure-openssl.c (under YB_CONN_MGR) and by
 * yb_pg_tls_backend_common.c, after all Postgres headers.  Uses only what
 * postgres.h provides.  It has a directory of its own so that the Postgres
 * files do not need the machinarium headers on their include path.
 *
 * The message goes to the current mm_io_t, and an empty one becomes "SSL
 * error".  ereport() returns at every level, so the code after an ERROR or
 * FATAL still runs and may report again.  In the backend such an error would
 * have ended be_tls_init(), so its message is kept against the later ones.
 */
#ifndef YB_PG_TLS_EREPORT_H
#define YB_PG_TLS_EREPORT_H

/*
 * Must match YB_MAX_ERROR_MSG_LENGTH in machinarium's io.h, which cannot be
 * included here.
 */
#define YB_MAX_ERROR_MSG_LENGTH 1024

/*
 * Runs before an ERROR or FATAL is reported.  A file that has something to
 * clean up at that point defines it before including this header.
 */
#ifndef YB_PG_TLS_BEFORE_FINAL_REPORT
#define YB_PG_TLS_BEFORE_FINAL_REPORT() ((void) 0)
#endif

/* Defined in yb_pg_tls_link_support.h. */
extern void yb_pg_tls_report_error(const char *fmt,...) pg_attribute_printf(1, 2);
extern void yb_pg_tls_report_final_error(const char *fmt,...) pg_attribute_printf(1, 2);

/* The message of the ereport() being evaluated. */
static __thread char yb_pg_tls_last_msg[YB_MAX_ERROR_MSG_LENGTH];

/* Separate declaration, because pg_attribute_printf cannot appear on a definition */
static inline int yb_pg_tls_capture_msg(const char *fmt,...) pg_attribute_printf(1, 2);

/* Appends to yb_pg_tls_last_msg. */
static inline int
yb_pg_tls_capture_msg(const char *fmt,...)
{
	va_list		ap;
	int			save_errno = errno;
	size_t		used = strlen(yb_pg_tls_last_msg);

	if (used > 0)
	{
		if (used + 2 < sizeof(yb_pg_tls_last_msg))
		{
			yb_pg_tls_last_msg[used++] = ':';
			yb_pg_tls_last_msg[used++] = ' ';
			yb_pg_tls_last_msg[used] = '\0';
		}
		else
			return -1;
	}

	/*
	 * Defensive: restore errno so %m (via pg_vsnprintf) still reflects the
	 * value at entry, matching errmsg().  The bookkeeping above should not
	 * change errno.
	 */
	errno = save_errno;
	va_start(ap, fmt);
	vsnprintf(yb_pg_tls_last_msg + used, sizeof(yb_pg_tls_last_msg) - used, fmt, ap);
	va_end(ap);
	return 0;
}

static inline int
yb_pg_tls_ignore_errcode(int sqlerrcode)
{
	(void) sqlerrcode;
	return 0;
}

/* Reports yb_pg_tls_last_msg. */
static inline void
yb_pg_tls_finish_report(int elevel)
{
	const char *msg = yb_pg_tls_last_msg[0] ? yb_pg_tls_last_msg : "SSL error";

	if (elevel >= ERROR)
	{
		YB_PG_TLS_BEFORE_FINAL_REPORT();
		yb_pg_tls_report_final_error("%s", msg);
	}
	else if (elevel >= LOG)
		yb_pg_tls_report_error("%s", msg);
}

#undef ereport
#undef errcode
#undef errcode_for_file_access
#undef errmsg
#undef errmsg_internal
#undef errdetail
#undef errdetail_internal
#undef errhint
#undef errcontext

#define errcode(sqlerrcode)			yb_pg_tls_ignore_errcode(sqlerrcode)
#define errcode_for_file_access()	yb_pg_tls_ignore_errcode(0)
#define errmsg						yb_pg_tls_capture_msg
#define errmsg_internal				yb_pg_tls_capture_msg
#define errdetail					yb_pg_tls_capture_msg
#define errdetail_internal			yb_pg_tls_capture_msg
#define errhint						yb_pg_tls_capture_msg
#define errcontext					yb_pg_tls_capture_msg

#define ereport(elevel, ...) \
	do { \
		int			_yb_elevel = (elevel); \
		int			_yb_errno = errno; \
\
		yb_pg_tls_last_msg[0] = '\0'; \
		errno = _yb_errno; \
		(void) (__VA_ARGS__); \
		yb_pg_tls_finish_report(_yb_elevel); \
	} while (0)

#endif							/* YB_PG_TLS_EREPORT_H */
