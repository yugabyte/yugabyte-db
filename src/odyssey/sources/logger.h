#ifndef ODYSSEY_LOGGER_H
#define ODYSSEY_LOGGER_H

/*
 * Odyssey.
 *
 * Scalable PostgreSQL connection pooler.
 */

#define OD_LOGLINE_MAXLEN 1024

typedef struct od_logger od_logger_t;

/*
 * YB: YB_OD_QUERY and YB_OD_SESSION print at the same verbosity ("debug") as
 * OD_DEBUG, but are gated independently by log_query/log_session instead
 * of log_debug, so they never enable (or get enabled by) unrelated
 * od_debug() call sites elsewhere in the codebase.
 */
typedef enum { OD_LOG, OD_ERROR, OD_DEBUG, OD_FATAL, YB_OD_QUERY, YB_OD_SESSION, YB_OD_VLOG } od_logger_level_t;

struct od_logger {
	od_pid_t *pid;
	/* YB: Use _Atomic type to support config reload */
	_Atomic int log_debug;
	int log_stdout;
	int log_syslog;
	char *format;
	int format_len;

	int fd;
	char *log_dir;
	int current_log_size;
	int max_log_size;
	int rotate_interval;
	time_t next_rotate_timestamp;

	int loaded;
	int64_t machine;
	/* makes sence only with use_asynclog option on */
	machine_channel_t *task_channel;
};

extern od_retcode_t od_logger_init(od_logger_t *, od_pid_t *);
extern od_retcode_t od_logger_load(od_logger_t *logger);

static inline void od_logger_set_debug(od_logger_t *logger, int enable)
{
	logger->log_debug = enable;
}

static inline void od_logger_set_stdout(od_logger_t *logger, int enable)
{
	logger->log_stdout = enable;
}

static inline void od_logger_set_format(od_logger_t *logger, char *format)
{
	logger->format = format;
	logger->format_len = strlen(format);
}

static inline void od_logger_set_dir(od_logger_t *logger, char *dir)
{
	logger->log_dir = dir;
}

static inline void od_logger_set_max_size(od_logger_t *logger, int max_size)
{
	logger->max_log_size = max_size;
}

static inline void od_logger_set_rotate_interval(od_logger_t *logger, int rotate_interval)
{
	logger->rotate_interval = rotate_interval;
}

extern int od_logger_open(od_logger_t *);
extern int od_logger_reopen(od_logger_t *);
extern int od_logger_open_syslog(od_logger_t *, char *, char *);
extern void od_logger_close(od_logger_t *);
extern void od_logger_write(od_logger_t *, od_logger_level_t, char *, void *,
			    void *, char *, va_list)
	__attribute__((format(printf, 6, 0)));
extern void od_logger_write_plain(od_logger_t *, od_logger_level_t, char *,
				  void *, void *, char *);

__attribute__((format(printf, 5, 6)))
static inline void od_log(od_logger_t *logger, char *context, void *client,
			  void *server, char *fmt, ...)
{
	va_list args;
	va_start(args, fmt);
	od_logger_write(logger, OD_LOG, context, client, server, fmt, args);
	va_end(args);
}

/*
 * YB: Query logs are gated by log_query at the
 * call site (including the existing per-route rule fallback), so these
 * wrappers don't re-check any flag here.
 */
__attribute__((format(printf, 5, 6)))
static inline void yb_od_query(od_logger_t *logger, char *context, void *client,
			    void *server, char *fmt, ...)
{
	va_list args;
	va_start(args, fmt);
	od_logger_write(logger, YB_OD_QUERY, context, client, server, fmt, args);
	va_end(args);
}

/*
 * YB: Session logs are gated by log_session at the
 * call site (including the existing per-route rule fallback), so these
 * wrappers don't re-check any flag here.
 */
__attribute__((format(printf, 5, 6)))
static inline void yb_od_session(od_logger_t *logger, char *context, void *client,
			      void *server, char *fmt, ...)
{
	va_list args;
	va_start(args, fmt);
	od_logger_write(logger, YB_OD_SESSION, context, client, server, fmt, args);
	va_end(args);
}

__attribute__((format(printf, 5, 6)))
static inline void od_debug(od_logger_t *logger, char *context, void *client,
			    void *server, char *fmt, ...)
{
	va_list args;
	va_start(args, fmt);
	od_logger_write(logger, OD_DEBUG, context, client, server, fmt, args);
	va_end(args);
}

__attribute__((format(printf, 5, 6)))
static inline void od_error(od_logger_t *logger, char *context, void *client,
			    void *server, char *fmt, ...)
{
	va_list args;
	va_start(args, fmt);
	od_logger_write(logger, OD_ERROR, context, client, server, fmt, args);
	va_end(args);
}

__attribute__((format(printf, 5, 6)))
static inline void od_fatal(od_logger_t *logger, char *context, void *client,
			    void *server, char *fmt, ...)
{
	va_list args;
	va_start(args, fmt);
	od_logger_write(logger, OD_FATAL, context, client, server, fmt, args);
	va_end(args);
	exit(1);
}

/*
 * YB: VLOG-style debug logging. yb_od_vlog(N, ...) logs when the verbosity of
 * the calling source file is at least N: its yb_log_vmodule entry if one
 * matches, else yb_log_verbosity. It is gated independently of log_debug, and
 * the message arguments are evaluated only when the line is logged.
 */
typedef struct {
	const char *file;
	_Atomic int verbosity;
	_Atomic unsigned int epoch;
} yb_od_vlog_site_t;

extern _Atomic unsigned int yb_od_vlog_epoch;

extern int yb_od_vlog_validate_vmodule(const char *vmodule);
extern int yb_od_vlog_configure(int verbosity, const char *vmodule);
extern int yb_od_vlog_site_resolve(yb_od_vlog_site_t *site);
extern void yb_od_vlog_write(od_logger_t *, const char *file, int line,
			     void *client, void *server, char *fmt, ...)
	__attribute__((format(printf, 6, 7)));

__attribute__((unused)) static yb_od_vlog_site_t yb_od_vlog_site = {
	__BASE_FILE__, 0, 0
};

static inline int yb_od_vlog_site_verbosity(yb_od_vlog_site_t *site)
{
	if (od_unlikely(site->epoch != yb_od_vlog_epoch))
		return yb_od_vlog_site_resolve(site);
	return site->verbosity;
}

#define YB_OD_VLOG_IS_ON(verbosity) \
	((verbosity) <= yb_od_vlog_site_verbosity(&yb_od_vlog_site))

#define yb_od_vlog(verbosity, logger, client, server, ...)               \
	do {                                                             \
		if (od_unlikely(YB_OD_VLOG_IS_ON(verbosity)))            \
			yb_od_vlog_write(logger, __FILE__, __LINE__,     \
					 client, server, __VA_ARGS__);   \
	} while (0)

#endif /* ODYSSEY_LOGGER_H */
