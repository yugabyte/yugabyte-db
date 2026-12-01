
/*
 * Odyssey.
 *
 * Scalable PostgreSQL connection pooler.
 */

#include <kiwi.h>
#include <machinarium.h>
#include <channel_limit.h>
#include <odyssey.h>

/* YB */
#include <fnmatch.h>

typedef struct {
	char *name;
	int id;
} od_log_syslog_facility_t;

static od_log_syslog_facility_t od_log_syslog_facilities[] = {
	{ "daemon", LOG_DAEMON },
	{ "user", LOG_USER },
	{ "local0", LOG_LOCAL0 },
	{ "local1", LOG_LOCAL1 },
	{ "local2", LOG_LOCAL2 },
	{ "local3", LOG_LOCAL3 },
	{ "local4", LOG_LOCAL4 },
	{ "local5", LOG_LOCAL5 },
	{ "local6", LOG_LOCAL6 },
	{ "local7", LOG_LOCAL7 },
	{ NULL, 0 }
};

static int od_log_syslog_level[] = { LOG_INFO, LOG_ERR, LOG_DEBUG, LOG_CRIT,
				     LOG_DEBUG, LOG_DEBUG, LOG_DEBUG };

static char *od_log_level[] = { "info", "error", "debug", "fatal", "debug",
				"debug", "debug" };

od_retcode_t od_logger_init(od_logger_t *logger, od_pid_t *pid)
{
	logger->pid = pid;
	logger->loaded = 0;
	logger->log_debug = 0;
	logger->log_stdout = 1;
	logger->log_syslog = 0;
	logger->format = NULL;
	logger->format_len = 0;
	logger->fd = -1;
	logger->log_dir = NULL;
	logger->next_rotate_timestamp = 0;
	logger->max_log_size = 0;
	logger->current_log_size = 0;
	logger->rotate_interval = 0;
	/* set temporary format */
	od_logger_set_format(logger, "%p %t %l (%c) %h %m\n");

	return OK_RESPONSE;
}

static inline void od_logger(void *arg);

#define OD_LOGGER_TASK_CHANNEL_LIMIT 1 << 8

od_retcode_t od_logger_load(od_logger_t *logger)
{
	// we should do this in separate function, after config read and machinauim initialization
	logger->task_channel = machine_channel_create();
	if (logger->task_channel == NULL) {
		return NOT_OK_RESPONSE;
	}

	machine_channel_assign_limit_policy(logger->task_channel,
					    OD_LOGGER_TASK_CHANNEL_LIMIT,
					    MM_CHANNEL_LIMIT_SOFT);

	char name[32];
	od_snprintf(name, sizeof(name), "logger");
	logger->machine = machine_create(name, od_logger, logger);

	if (logger->machine == -1) {
		machine_channel_free(logger->task_channel);
		return NOT_OK_RESPONSE;
	}

	logger->loaded = 1;
	return OK_RESPONSE;
}

/* 
Best effort log rollover. If the new log file is not ready, we will
be writing to the old log file. We would try for the log rollover to occur
on every log write operation though.
*/
int od_logger_rotate(od_logger_t *logger)
{
	time_t curr_time = time(NULL);
	char file_name[512];
	struct tm *tm = localtime(&curr_time);
	strftime(file_name, sizeof(file_name), "ysql-conn-mgr-%Y-%m-%d_%H%M%S.log", tm);
	snprintf(file_name + strlen(file_name), sizeof(file_name) - strlen(file_name), ".%s", logger->pid->pid_sz);

	char *log_file_path = malloc(strlen(logger->log_dir) + strlen(file_name) + 2);
	if (!log_file_path) {
		return -1;  // Memory allocation failure
	}

	sprintf(log_file_path, "%s/%s", logger->log_dir, file_name);
	int old_fd = logger->fd;
	int new_fd = open(log_file_path, O_RDWR | O_CREAT | O_APPEND, 0644);
	
	if (new_fd > 0) {
		logger->fd = new_fd;
		logger->current_log_size = 0;
	} else {
		free(log_file_path);
		return -1;
	}
	
	if (old_fd > 0) {
		close(old_fd);
	}

	if (logger->rotate_interval > 0) {
		logger->next_rotate_timestamp = curr_time + logger->rotate_interval;
	} else {
		struct tm midnight = *localtime(&curr_time);
		midnight.tm_hour = 0;
		midnight.tm_min = 0;
		midnight.tm_sec = 0;
		midnight.tm_mday++;
		logger->next_rotate_timestamp = mktime(&midnight);
	}

	free(log_file_path);
	return 0;
}

int od_logger_check_rotation(od_logger_t *logger)
{
	time_t curr_time = time(NULL);
	int should_rotate = 0;

    // Check size-based rotation
	if (logger->max_log_size > 0 &&
			logger->current_log_size >= logger->max_log_size) {
		should_rotate = 1; // Rotate due to size
	}

	// Check time-based rotation
	if (curr_time >= logger->next_rotate_timestamp) {
		should_rotate = 1; // Rotate due to time
	}

	return should_rotate;
}

int od_logger_open(od_logger_t *logger)
{
	return od_logger_rotate(logger);
}

int od_logger_reopen(od_logger_t *logger)
{
	return od_logger_open(logger);
}

int od_logger_open_syslog(od_logger_t *logger, char *ident, char *facility)
{
	int facility_id = LOG_DAEMON;
	if (facility) {
		int i = 0;
		od_log_syslog_facility_t *facility_ptr;
		for (;;) {
			facility_ptr = &od_log_syslog_facilities[i];
			if (facility_ptr->name == NULL)
				break;
			if (strcasecmp(facility_ptr->name, facility) == 0) {
				facility_id = facility_ptr->id;
				break;
			}
			i++;
		}
	}
	logger->log_syslog = 1;
	if (ident == NULL)
		ident = "odyssey";
	openlog(ident, 0, facility_id);
	return 0;
}

void od_logger_close(od_logger_t *logger)
{
	if (logger->fd != -1)
		close(logger->fd);
	logger->fd = -1;
}

static char od_logger_escape_tab[256] = {
	['\0'] = '0', ['\t'] = 't',  ['\n'] = 'n',
	['\r'] = 'r', ['\\'] = '\\', ['='] = '='
};

__attribute__((format(printf, 3, 0)))
__attribute__((hot)) static inline int od_logger_escape(char *dest, int size,
							char *fmt, va_list args)
{
	char prefmt[512];
	int prefmt_len;
	prefmt_len = od_vsnprintf(prefmt, sizeof(prefmt), fmt, args);

	char *dst_pos = dest;
	char *dst_end = dest + size;
	char *msg_pos = prefmt;
	char *msg_end = prefmt + prefmt_len;

	while (msg_pos < msg_end) {
		char escaped_char;
		escaped_char = od_logger_escape_tab[(int)*msg_pos];
		if (od_unlikely(escaped_char)) {
			if (od_unlikely((dst_end - dst_pos) < 2))
				break;
			dst_pos[0] = '\\';
			dst_pos[1] = escaped_char;
			dst_pos += 2;
		} else {
			if (od_unlikely((dst_end - dst_pos) < 1))
				break;
			dst_pos[0] = *msg_pos;
			dst_pos += 1;
		}
		msg_pos++;
	}
	return dst_pos - dest;
}

__attribute__((format(printf, 6, 0)))
__attribute__((hot)) static inline int
od_logger_format(od_logger_t *logger, od_logger_level_t level, char *context,
		 od_client_t *client, od_server_t *server, char *fmt,
		 va_list args, char *output, int output_len)
{
	char *dst_pos = output;
	char *dst_end = output + output_len;
	char *format_pos = logger->format;
	char *format_end = logger->format + logger->format_len;
	char peer[128];

	int len;
	while (format_pos < format_end) {
		if (*format_pos == '\\') {
			format_pos++;
			if (od_unlikely(format_pos == format_end))
				break;
			if (od_unlikely((dst_end - dst_pos) < 1))
				break;
			switch (*format_pos) {
			case '\\':
				dst_pos[0] = '\\';
				dst_pos += 1;
				break;
			case 'n':
				dst_pos[0] = '\n';
				dst_pos += 1;
				break;
			case 't':
				dst_pos[0] = '\t';
				dst_pos += 1;
				break;
			case 'r':
				dst_pos[0] = '\r';
				dst_pos += 1;
				break;
			default:
				if (od_unlikely((dst_end - dst_pos) < 2))
					break;
				dst_pos[0] = '\\';
				dst_pos[1] = *format_pos;
				dst_pos += 2;
				break;
			}
		} else if (*format_pos == '%') {
			format_pos++;
			if (od_unlikely(format_pos == format_end))
				break;
			switch (*format_pos) {
			/* unixtime */
			case 'n': {
				time_t tm = time(NULL);
				len = od_snprintf(dst_pos, dst_end - dst_pos,
						  "%lu", tm);
				dst_pos += len;
				break;
			}
			/* timestamp */
			case 't': {
				struct timeval tv;
				gettimeofday(&tv, NULL);
				/*
				 * YB NOTE: We've changed the logging format here to match the format used
				 * by PG. This helps correlated logs across the connection manager and PG
				 * backends.
				*/
				struct tm tm;
				len = strftime(dst_pos, dst_end - dst_pos,
					       "%Y-%m-%d %H:%M:%S",
					       gmtime_r(&tv.tv_sec, &tm));
				dst_pos += len;
				len = od_snprintf(dst_pos, dst_end - dst_pos,
						  ".%03d UTC",
						  (signed)(tv.tv_usec / 1000));
				dst_pos += len;
				break;
			}
			/* millis */
			case 'e': {
				struct timeval tv;
				gettimeofday(&tv, NULL);
				len = od_snprintf(dst_pos, dst_end - dst_pos,
						  "%03d",
						  (signed)tv.tv_usec / 1000);
				dst_pos += len;
				break;
			}
			/* pid */
			case 'p':
				len = od_snprintf(dst_pos, dst_end - dst_pos,
						  "%s", logger->pid->pid_sz);
				dst_pos += len;
				break;
			/* client id */
			case 'i':
				if (client && client->id.id_prefix != NULL) {
					len = od_snprintf(
						dst_pos, dst_end - dst_pos,
						"%s%.*s", client->id.id_prefix,
						(signed)sizeof(client->id.id),
						client->id.id);
					dst_pos += len;
					break;
				}
				len = od_snprintf(dst_pos, dst_end - dst_pos,
						  "none");
				dst_pos += len;
				break;
			/* server id */
			case 's':
				if (server && server->id.id_prefix != NULL) {
					len = od_snprintf(
						dst_pos, dst_end - dst_pos,
						"%s%.*s", server->id.id_prefix,
						(signed)sizeof(server->id.id),
						server->id.id);
					dst_pos += len;
					break;
				}
				len = od_snprintf(dst_pos, dst_end - dst_pos,
						  "none");
				dst_pos += len;
				break;
			/* backend pid */
			case 'b':
				if (server && server->key.key_pid != 0) {
					len = od_snprintf(dst_pos, dst_end - dst_pos,
							  "%" PRIu32,
							  server->key.key_pid);
					dst_pos += len;
					break;
				}
				len = od_snprintf(dst_pos, dst_end - dst_pos,
						  "none");
				dst_pos += len;
				break;
			/* user name */
			case 'u':
				if (client && client->startup.user.value_len) {
					len = od_snprintf(
						dst_pos, dst_end - dst_pos,
						"%s",
						client->startup.user.value);
					dst_pos += len;
					break;
				}
				len = od_snprintf(dst_pos, dst_end - dst_pos,
						  "none");
				dst_pos += len;
				break;
			/* database name */
			case 'd':
				if (client &&
				    client->startup.database.value_len) {
					len = od_snprintf(
						dst_pos, dst_end - dst_pos,
						"%s",
						client->startup.database.value);
					dst_pos += len;
					break;
				}
				len = od_snprintf(dst_pos, dst_end - dst_pos,
						  "none");
				dst_pos += len;
				break;
			/* context */
			case 'c':
				len = od_snprintf(dst_pos, dst_end - dst_pos,
						  "%s", context);
				dst_pos += len;
				break;
			/* level */
			case 'l':
				len = od_snprintf(dst_pos, dst_end - dst_pos,
						  "%s", od_log_level[level]);
				dst_pos += len;
				break;
			/* message */
			case 'm':
				len = od_vsnprintf(dst_pos, dst_end - dst_pos,
						   fmt, args);
				dst_pos += len;
				break;
			/* message (escaped) */
			case 'M':
				len = od_logger_escape(
					dst_pos, dst_end - dst_pos, fmt, args);
				dst_pos += len;
				break;
			/* server host */
			case 'H':
				if (client && client->route) {
					od_route_t *route_ref = client->route;
					len = od_snprintf(
						dst_pos, dst_end - dst_pos,
						"%s",
						route_ref->rule->storage->host);
					dst_pos += len;
					break;
				}
				len = od_snprintf(dst_pos, dst_end - dst_pos,
						  "none");
				dst_pos += len;
				break;
			/* client host */
			case 'h':
				if (client && client->io.io) {
					od_getpeername(client->io.io, peer,
						       sizeof(peer), 1, 0);
					len = od_snprintf(dst_pos,
							  dst_end - dst_pos,
							  "%s", peer);
					dst_pos += len;
					break;
				}
				len = od_snprintf(dst_pos, dst_end - dst_pos,
						  "none");
				dst_pos += len;
				break;
			/* client port */
			case 'r':
				if (client && client->io.io) {
					od_getpeername(client->io.io, peer,
						       sizeof(peer), 0, 1);
					len = od_snprintf(dst_pos,
							  dst_end - dst_pos,
							  "%s", peer);
					dst_pos += len;
					break;
				}
				len = od_snprintf(dst_pos, dst_end - dst_pos,
						  "none");
				dst_pos += len;
				break;
			case '%':
				if (od_unlikely((dst_end - dst_pos) < 1))
					break;
				dst_pos[0] = '%';
				dst_pos += 1;
				break;
			default:
				if (od_unlikely((dst_end - dst_pos) < 2))
					break;
				dst_pos[0] = '%';
				dst_pos[1] = *format_pos;
				dst_pos += 2;
				break;
			}
		} else {
			if (od_unlikely((dst_end - dst_pos) < 1))
				break;
			dst_pos[0] = *format_pos;
			dst_pos += 1;
		}
		format_pos++;
	}
	return dst_pos - output;
}

typedef struct {
	od_logger_level_t lvl;
	char msg[FLEXIBLE_ARRAY_MEMBER];
} _od_log_entry;

static inline size_t od_log_entry_req_size(size_t msg_len)
{
	return sizeof(od_logger_level_t) +
	       sizeof(char) * (msg_len + /* NULL */ 1);
}

static inline void _od_logger_write(od_logger_t *l, char *data, int len,
				    od_logger_level_t lvl)
{
	int rc;
	if (l->fd != -1) {
		rc = write(l->fd, data, len);
	}
	if (l->log_stdout) {
		rc = write(STDOUT_FILENO, data, len);
	}
	if (l->log_syslog) {
		syslog(od_log_syslog_level[lvl], "%.*s", len, data);
	}
	(void)rc;
}

static inline void od_logger(void *arg)
{
	od_logger_t *logger = arg;

	for (;;) {
		machine_msg_t *msg;
		msg = machine_channel_read(logger->task_channel, UINT32_MAX);
		if (msg == NULL)
			break;

		od_msg_t msg_type;
		msg_type = machine_msg_type(msg);
		switch (msg_type) {
		case OD_MSG_LOG: {
			_od_log_entry *le = machine_msg_data(msg);
			int len = strlen(le->msg);
			if (logger->fd != -1) {
				if (od_logger_check_rotation(logger)) {
					od_logger_rotate(logger);
				}
				if (logger->max_log_size > 0) {
					logger->current_log_size += len;
				}
			}
			_od_logger_write(logger, le->msg, len, le->lvl);			
		} break;
		default: {
			assert(0);
		} break;
		}

		machine_msg_free(msg);
	}
}

void od_logger_write(od_logger_t *logger, od_logger_level_t level,
		     char *context, void *client, void *server, char *fmt,
		     va_list args)
{
	if (logger->fd == -1 && !logger->log_stdout && !logger->log_syslog)
		return;

	if (level == OD_DEBUG) {
		int is_debug = logger->log_debug;
		if (!is_debug) {
			od_client_t *client_ref = client;
			od_server_t *server_ref = server;
			if (client_ref && client_ref->rule) {
				is_debug = client_ref->rule->log_debug;
			} else if (server_ref && server_ref->route) {
				od_route_t *route = server_ref->route;
				is_debug = route->rule->log_debug;
			}
		}
		if (!is_debug)
			return;
	}

	char output[OD_LOGLINE_MAXLEN];
	int len;
	len = od_logger_format(logger, level, context, client, server, fmt,
			       args, output, sizeof(output));
	if (logger->loaded) {
		/* create new log event and pass it to logger pool */
		machine_msg_t *msg;
		msg = machine_msg_create(od_log_entry_req_size(len));

		machine_msg_set_type(msg, OD_MSG_LOG);
		_od_log_entry *le = machine_msg_data(msg);
		strncpy(le->msg, output, len);
		le->msg[len] = '\0';

		machine_channel_write(logger->task_channel, msg);
	} else {
		_od_logger_write(logger, output, len, level);
	}
}

__attribute__((format(printf, 8, 9))) static int
yb_od_logger_formatf(od_logger_t *logger, od_logger_level_t level,
		     char *context, od_client_t *client, od_server_t *server,
		     char *output, int output_len, char *fmt, ...)
{
	va_list args;
	va_start(args, fmt);
	int len = od_logger_format(logger, level, context, client, server, fmt,
				   args, output, output_len);
	va_end(args);
	return len;
}

extern void od_logger_write_plain(od_logger_t *logger, od_logger_level_t level,
				  char *context, void *client, void *server,
				  char *string)
{
	if (logger->fd == -1 && !logger->log_stdout && !logger->log_syslog)
		return;

	if (level == OD_DEBUG) {
		int is_debug = logger->log_debug;
		if (!is_debug) {
			od_client_t *client_ref = client;
			od_server_t *server_ref = server;
			if (client_ref && client_ref->rule) {
				is_debug = client_ref->rule->log_debug;
			} else if (server_ref && server_ref->route) {
				od_route_t *route = server_ref->route;
				is_debug = route->rule->log_debug;
			}
		}
		if (!is_debug)
			return;
	}

	int len = strlen(string);
	char output[len + OD_LOGLINE_MAXLEN];
	len = yb_od_logger_formatf(logger, level, context, client, server,
				   output, len + 100, "%s", string);

	if (logger->loaded) {
		/* create new log event and pass it to logger pool */
		machine_msg_t *msg;
		msg = machine_msg_create(od_log_entry_req_size(len));

		machine_msg_set_type(msg, OD_MSG_LOG);
		_od_log_entry *le = machine_msg_data(msg);
		strncpy(le->msg, output, len);
		le->msg[len] = '\0';

		machine_channel_write(logger->task_channel, msg);
	} else {
		_od_logger_write(logger, output, len, level);
	}
}

/* YB: state behind yb_od_vlog(), replaced as a whole on config reload */
typedef struct {
	char *pattern;
	int verbosity;
} yb_od_vlog_module_t;

_Atomic unsigned int yb_od_vlog_epoch = 1;

static pthread_mutex_t yb_od_vlog_mu = PTHREAD_MUTEX_INITIALIZER;
static int yb_od_vlog_verbosity = 0;
static yb_od_vlog_module_t *yb_od_vlog_modules = NULL;
static int yb_od_vlog_modules_count = 0;

#define YB_OD_VLOG_MAX_VERBOSITY_DIGITS 9

static void yb_od_vlog_modules_free(yb_od_vlog_module_t *modules, int count)
{
	for (int i = 0; i < count; i++)
		free(modules[i].pattern);
	free(modules);
}

/*
 * Parses "<pattern>=<verbosity>[,...]". With modules == NULL it only
 * validates. A pattern is a glob over [A-Za-z0-9_.-].
 */
static int yb_od_vlog_parse_vmodule(const char *vmodule,
				    yb_od_vlog_module_t **modules, int *count)
{
	int capacity = 1;
	for (const char *pos = vmodule; *pos; pos++)
		capacity += (*pos == ',');

	yb_od_vlog_module_t *parsed = NULL;
	int parsed_count = 0;
	if (modules != NULL) {
		parsed = calloc(capacity, sizeof(yb_od_vlog_module_t));
		if (parsed == NULL)
			return -1;
	}

	const char *entry = vmodule;
	while (*entry) {
		const char *entry_end = strchr(entry, ',');
		if (entry_end == NULL)
			entry_end = entry + strlen(entry);
		if (entry_end == entry) {
			entry = *entry_end ? entry_end + 1 : entry_end;
			continue;
		}

		const char *eq = memchr(entry, '=', entry_end - entry);
		if (eq == NULL || eq == entry)
			goto error;
		for (const char *pos = entry; pos < eq; pos++) {
			if (!isalnum((unsigned char)*pos) &&
			    strchr("_.-*?", *pos) == NULL)
				goto error;
		}

		int digits = entry_end - (eq + 1);
		if (digits < 1 || digits > YB_OD_VLOG_MAX_VERBOSITY_DIGITS)
			goto error;
		int verbosity = 0;
		for (const char *pos = eq + 1; pos < entry_end; pos++) {
			if (!isdigit((unsigned char)*pos))
				goto error;
			verbosity = verbosity * 10 + (*pos - '0');
		}

		if (parsed != NULL) {
			parsed[parsed_count].pattern = strndup(entry, eq - entry);
			if (parsed[parsed_count].pattern == NULL)
				goto error;
			parsed[parsed_count].verbosity = verbosity;
			parsed_count++;
		}

		entry = *entry_end ? entry_end + 1 : entry_end;
	}

	if (modules != NULL) {
		*modules = parsed;
		*count = parsed_count;
	}
	return 0;

error:
	if (parsed != NULL)
		yb_od_vlog_modules_free(parsed, parsed_count);
	return -1;
}

int yb_od_vlog_validate_vmodule(const char *vmodule)
{
	return yb_od_vlog_parse_vmodule(vmodule, NULL, NULL);
}

int yb_od_vlog_configure(int verbosity, const char *vmodule)
{
	yb_od_vlog_module_t *modules;
	int count;
	if (yb_od_vlog_parse_vmodule(vmodule ? vmodule : "", &modules,
				     &count) == -1)
		return -1;

	pthread_mutex_lock(&yb_od_vlog_mu);
	yb_od_vlog_module_t *old_modules = yb_od_vlog_modules;
	int old_count = yb_od_vlog_modules_count;
	yb_od_vlog_modules = modules;
	yb_od_vlog_modules_count = count;
	yb_od_vlog_verbosity = verbosity;
	yb_od_vlog_epoch++;
	pthread_mutex_unlock(&yb_od_vlog_mu);

	yb_od_vlog_modules_free(old_modules, old_count);
	return 0;
}

static const char *yb_od_vlog_basename(const char *file)
{
	const char *slash = strrchr(file, '/');
	return slash ? slash + 1 : file;
}

int yb_od_vlog_site_resolve(yb_od_vlog_site_t *site)
{
	char module[128];
	od_snprintf(module, sizeof(module), "%s",
		    yb_od_vlog_basename(site->file));
	char *extension = strrchr(module, '.');
	if (extension != NULL)
		*extension = '\0';

	pthread_mutex_lock(&yb_od_vlog_mu);
	int verbosity = yb_od_vlog_verbosity;
	for (int i = 0; i < yb_od_vlog_modules_count; i++) {
		if (fnmatch(yb_od_vlog_modules[i].pattern, module, 0) == 0) {
			verbosity = yb_od_vlog_modules[i].verbosity;
			break;
		}
	}
	/*
	 * The epoch is stored last: a reader that sees the new epoch must also
	 * see the verbosity resolved for it.
	 */
	site->verbosity = verbosity;
	site->epoch = yb_od_vlog_epoch;
	pthread_mutex_unlock(&yb_od_vlog_mu);

	return verbosity;
}

void yb_od_vlog_write(od_logger_t *logger, const char *file, int line,
		      void *client, void *server, char *fmt, ...)
{
	char context[128];
	od_snprintf(context, sizeof(context), "%s:%d",
		    yb_od_vlog_basename(file), line);

	va_list args;
	va_start(args, fmt);
	od_logger_write(logger, YB_OD_VLOG, context, client, server, fmt, args);
	va_end(args);
}
